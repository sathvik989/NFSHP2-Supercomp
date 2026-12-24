// H131 R6 (NATIVE_ENGINE_PLAN.md "R6, third part"): the upscalers' plug-in point. The lead's decision (2026-12-09): the
// groundwork only - the inputs an upscaler takes are built (NFS_UPSCALE_INPUTS=1, off by default), the picture is shipped
// and measured at native resolution with no upscaler. One interface, `Upscaler`; the one implementation is `NoUpscaler`
// (a copy at equal sizes, else a bilinear scale). FSR / DLSS / XeSS would each be one more `impl Upscaler` reading the same
// `Inputs`; nothing else in the renderer changes for them.

use crate::abi::NfsRUpscale;
use crate::vk::{self, Vk};
use ash::vk as avk;
use std::ffi::{c_char, c_void};
use std::sync::OnceLock;

/// One image of the inputs: the Vulkan image behind a WGPUTexture (in GENERAL), its size and format.
#[derive(Clone, Copy)]
pub struct Image {
    pub image: avk::Image,
    pub width: u32,
    pub height: u32,
    pub format: avk::Format,
}

/// What an upscaler gets for one picture (render_abi.h NfsRUpscale, resolved to Vulkan images).
pub struct Inputs {
    /// the scene before the HUD: RGBA16F, the GS's colours 0 .. 1 (not HDR: `exposure` is 1), render size
    pub color: Image,
    /// D32F, 0 nearest (1 - GS Z / 2^24), render size
    pub depth: Option<Image>,
    /// RG16F, in render-size samples: previous - now (0 where the point has no previous place); an image of its own size
    /// (the ray tracing pre-pass's: the trace size)
    pub motion: Option<Image>,
    /// R8: the share of the pixel drawn by blended draws (particles, glass, smoke)
    pub reactive: Option<Image>,
    pub render: (u32, u32),
    pub output: (u32, u32),
    /// this picture's sub-pixel offset of the scene in samples (0, 0: jitter off)
    pub jitter: (f32, f32),
    pub exposure: f32,
    /// the history is not this view's (the first picture, a new surface)
    pub reset: bool,
}

/// The plug-in interface: writes `out` (RGBA16F, output size) from the inputs, recording into `cb` outside a render
/// pass; every image is in GENERAL before and after, and the caller has put a barrier before these commands.
pub trait Upscaler: Send + Sync {
    fn name(&self) -> &'static str;
    /// whether it wants the scene jittered (a temporal upscaler does; the renderer's jitter variant is used only then)
    fn wants_jitter(&self) -> bool {
        false
    }
    /// # Safety
    /// `cb` is recording and belongs to the calling thread; the images are alive until the commands have run.
    unsafe fn evaluate(&self, vk: &Vk, cb: avk::CommandBuffer, inputs: &Inputs, out: Image);
}

/// The inputs looked at (NFS_UPSCALER=show-motion | show-reactive): that input scaled over the whole picture instead of the
/// scene - the reactive mask in red, the motion vectors in red / green (what points right / down; the read-out clamps the
/// rest). A second implementation of the interface, for checking the inputs by eye.
pub struct ShowInput {
    motion: bool,
}

impl Upscaler for ShowInput {
    fn name(&self) -> &'static str {
        if self.motion {
            "show-motion"
        } else {
            "show-reactive"
        }
    }

    unsafe fn evaluate(&self, vk: &Vk, cb: avk::CommandBuffer, inputs: &Inputs, out: Image) {
        let Some(src) = (if self.motion { inputs.motion } else { inputs.reactive }) else {
            return NoUpscaler.evaluate(vk, cb, inputs, out);
        };
        let layers = avk::ImageSubresourceLayers { aspect_mask: avk::ImageAspectFlags::COLOR, mip_level: 0, base_array_layer: 0, layer_count: 1 };
        let corner = |i: Image| [avk::Offset3D::default(), avk::Offset3D { x: i.width as i32, y: i.height as i32, z: 1 }];
        let region = avk::ImageBlit { src_subresource: layers, src_offsets: corner(src), dst_subresource: layers, dst_offsets: corner(out) };
        vk.device.cmd_blit_image(cb, src.image, avk::ImageLayout::GENERAL, out.image, avk::ImageLayout::GENERAL, &[region], avk::Filter::NEAREST);
    }
}

/// No upscaler: the scene copied (equal sizes: sample for sample) or scaled with a bilinear filter.
pub struct NoUpscaler;

impl Upscaler for NoUpscaler {
    fn name(&self) -> &'static str {
        "none"
    }

    unsafe fn evaluate(&self, vk: &Vk, cb: avk::CommandBuffer, inputs: &Inputs, out: Image) {
        let layers = avk::ImageSubresourceLayers { aspect_mask: avk::ImageAspectFlags::COLOR, mip_level: 0, base_array_layer: 0, layer_count: 1 };
        let (src, dst) = (inputs.color, out);
        if (src.width, src.height) == (dst.width, dst.height) && src.format == dst.format {
            let region = avk::ImageCopy {
                src_subresource: layers,
                src_offset: avk::Offset3D::default(),
                dst_subresource: layers,
                dst_offset: avk::Offset3D::default(),
                extent: avk::Extent3D { width: src.width, height: src.height, depth: 1 },
            };
            vk.device.cmd_copy_image(cb, src.image, avk::ImageLayout::GENERAL, dst.image, avk::ImageLayout::GENERAL, &[region]);
        } else {
            let corner = |i: Image| [avk::Offset3D::default(), avk::Offset3D { x: i.width as i32, y: i.height as i32, z: 1 }];
            let region = avk::ImageBlit { src_subresource: layers, src_offsets: corner(src), dst_subresource: layers, dst_offsets: corner(dst) };
            vk.device.cmd_blit_image(cb, src.image, avk::ImageLayout::GENERAL, dst.image, avk::ImageLayout::GENERAL, &[region], avk::Filter::LINEAR);
        }
    }
}

static UPSCALER: OnceLock<Box<dyn Upscaler>> = OnceLock::new();

/// The upscaler in use. NFS_UPSCALER names it: "none" (the default) or the two views of the inputs.
pub fn upscaler() -> &'static dyn Upscaler {
    UPSCALER
        .get_or_init(|| {
            match std::env::var("NFS_UPSCALER").as_deref() {
                Ok("show-motion") => return Box::new(ShowInput { motion: true }) as Box<dyn Upscaler>,
                Ok("show-reactive") => return Box::new(ShowInput { motion: false }),
                Ok("") | Ok("none") | Err(_) => {}
                Ok(name) => eprintln!("[render] NFS_UPSCALER={name}: not built (the groundwork has none, show-motion, show-reactive), using none"),
            }
            Box::new(NoUpscaler)
        })
        .as_ref()
}

extern "C" {
    fn ps2vk_texture_image(texture: *mut c_void, image: *mut avk::Image, width: *mut u32, height: *mut u32, format: *mut avk::Format) -> bool;
    fn ps2vk_encoder_raw(encoder: *mut c_void, textures: *const *mut c_void, count: u32) -> avk::CommandBuffer;
}

unsafe fn image(texture: *mut c_void) -> Option<Image> {
    if texture.is_null() {
        return None;
    }
    let mut i = Image { image: avk::Image::null(), width: 0, height: 0, format: avk::Format::UNDEFINED };
    ps2vk_texture_image(texture, &mut i.image, &mut i.width, &mut i.height, &mut i.format).then_some(i)
}

#[no_mangle]
pub extern "C" fn nfs_r_upscaler_name() -> *const c_char {
    match upscaler().name() {
        "none" => c"none".as_ptr(),
        "show-motion" => c"show-motion".as_ptr(),
        "show-reactive" => c"show-reactive".as_ptr(),
        _ => c"?".as_ptr(),
    }
}

#[no_mangle]
pub extern "C" fn nfs_r_upscaler_jitter() -> i32 {
    upscaler().wants_jitter() as i32
}

#[no_mangle]
pub extern "C" fn nfs_r_upscale(inputs: *const NfsRUpscale) -> i32 {
    // SAFETY: the caller's struct, valid during the call (render_abi.h); its size is checked before anything else is read
    let u = unsafe { &*inputs };
    if u.size as usize != std::mem::size_of::<NfsRUpscale>() {
        eprintln!("[render] nfs_r_upscale: the inputs are {} bytes, built with {}: refused", u.size, std::mem::size_of::<NfsRUpscale>());
        return 0;
    }
    unsafe {
        let (Some(color), Some(out)) = (image(u.color), image(u.out)) else { return 0 };
        let inputs = Inputs {
            color,
            depth: image(u.depth),
            motion: image(u.motion),
            reactive: image(u.reactive),
            render: (u.render_w, u.render_h),
            output: (u.out_w, u.out_h),
            jitter: (u.jitter_x, u.jitter_y),
            exposure: u.exposure,
            reset: u.flags & 1 != 0,
        };
        let textures = [u.color, u.depth, u.motion, u.reactive, u.out];
        let cb = ps2vk_encoder_raw(u.encoder, textures.as_ptr(), textures.len() as u32);
        upscaler().evaluate(vk::vk(), cb, &inputs, out);
    }
    1
}

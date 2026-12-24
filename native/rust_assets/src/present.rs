// H42, Track 1 B2 (RUST_RENDERER_DESIGN.md sections 6 / 11): the presenter in Rust, on the runtime's Vulkan device (ash,
// function pointers from the runtime's vkGetInstanceProcAddr; no loader of its own). NFS_PRESENTER=rust: the runtime's
// wgpuSurfaceConfigure hands the VkSurfaceKHR and its configuration here (nfs_present_configure) instead of making a
// swapchain, and the GS backend's hand-overs (ps2vk_present_picture / _blend_picture / ps2vk_blend_alphas /
// ps2vk_display_timing) come to nfs_present_*. This thread owns the swapchain: at every screen refresh it takes the newest
// picture (or the in-between picture the blend clock asks for, H21), copies it onto the swapchain image (the same
// vkCmdBlitImage, linear, as the C++ presenter: the pictures on the screen are the same bytes), presents it with a present
// id, waits for it to be shown (present wait 2, two refreshes at most) and from that keeps the screen's period and the
// phase pictures are handed over at (40 % into a refresh) for the game's clock (host/window.cpp clock_pace). A 1:1 port
// of webgpu_vk.cpp's presenter_loop; the blend clock (H18) is blend.rs (step 3, a 1:1 port of the C++ one).
// Device rules (section 6): every submit and present goes through the runtime (ps2vk_submit / ps2vk_queue_present: its
// queue lock, its one timeline), pictures are in GENERAL, and a picture is held by reference until the GPU is done with
// the copy. Never torn down (the C++ presenter's exit lesson): the thread and its objects live until the process ends.

use crate::blend;
use ash::vk;
use std::ffi::{c_char, c_void};
use std::io::Write;
use std::sync::atomic::{AtomicI64, AtomicU64, Ordering};
use std::sync::{Condvar, Mutex, OnceLock};
use std::time::{Duration, Instant};

// ---------------------------------------------------------------------------------------------------------------------
// the runtime's side (runtime/src/vk/webgpu_vk.cpp, "The device side for the Rust presenter")

#[repr(C)]
struct Handles {
    instance: vk::Instance,
    physical_device: vk::PhysicalDevice,
    device: vk::Device,
    queue: vk::Queue,
    queue_family: u32,
    present_timing: u32,
    get_instance_proc_addr: Option<vk::PFN_vkGetInstanceProcAddr>,
}

extern "C" {
    fn ps2vk_handles(h: *mut Handles);
    pub(crate) fn ps2vk_submit(cbs: *const vk::CommandBuffer, count: u32, wait: vk::Semaphore, wait_stage: vk::PipelineStageFlags2, signal: vk::Semaphore,
                    holds: *const *mut c_void, hold_count: u32) -> u64;
    fn ps2vk_queue_present(info: *const vk::PresentInfoKHR<'_>) -> vk::Result;
    pub(crate) fn ps2vk_completed() -> u64;
    pub(crate) fn ps2vk_wait_serial(serial: u64);
    fn ps2vk_texture_image(t: *mut c_void, image: *mut vk::Image, width: *mut u32, height: *mut u32, format: *mut vk::Format) -> bool;
    fn ps2vk_texture_ref(t: *mut c_void);
    fn ps2vk_texture_release(t: *mut c_void);
    fn ps2vk_now_ns() -> i64;
    fn ps2vk_note_hitch(gap_ms: f64, repeats: u32, skipped: u32);
}

// VK_KHR_present_id2 / present_wait2 are newer than ash 0.38's headers: by hand, from vulkan_core.h (VK_HEADER_VERSION 341)
const STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2: i32 = 1000479000;
const STRUCTURE_TYPE_PRESENT_ID_2: i32 = 1000479001;
const STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_WAIT_2: i32 = 1000480000;
const STRUCTURE_TYPE_PRESENT_WAIT_2_INFO: i32 = 1000480002;
const SWAPCHAIN_CREATE_PRESENT_ID_2: u32 = 0x40;
const SWAPCHAIN_CREATE_PRESENT_WAIT_2: u32 = 0x80;

#[repr(C)]
struct PresentId2 {
    s_type: vk::StructureType,
    p_next: *const c_void,
    swapchain_count: u32,
    p_present_ids: *const u64,
}

#[repr(C)]
struct PresentWait2Info {
    s_type: vk::StructureType,
    p_next: *const c_void,
    present_id: u64,
    timeout: u64,
}

#[repr(C)]
struct SurfaceCapabilitiesSupported {  // VkSurfaceCapabilitiesPresentId2KHR / VkSurfaceCapabilitiesPresentWait2KHR
    s_type: vk::StructureType,
    p_next: *mut c_void,
    supported: vk::Bool32,
}

type WaitForPresent2 = unsafe extern "system" fn(vk::Device, vk::SwapchainKHR, *const PresentWait2Info) -> vk::Result;

pub(crate) struct Vk {
    pub(crate) instance: ash::Instance,
    pub(crate) device: ash::Device,
    pub(crate) physical_device: vk::PhysicalDevice,
    pub(crate) queue_family: u32,
    surface_fn: ash::khr::surface::Instance,
    caps2_fn: ash::khr::get_surface_capabilities2::Instance,
    swapchain_fn: ash::khr::swapchain::Device,
    wait_for_present2: Option<WaitForPresent2>,
}

// SAFETY: the function tables and handles are plain data; the device and instance are the runtime's, valid for the
// whole process; Vulkan's own rules on external synchronisation are kept by the callers (the queue through the runtime)
unsafe impl Send for Vk {}
unsafe impl Sync for Vk {}

static VK: OnceLock<Vk> = OnceLock::new();

pub(crate) fn vk() -> &'static Vk {
    VK.get_or_init(|| unsafe {
        let mut h = Handles {
            instance: vk::Instance::null(),
            physical_device: vk::PhysicalDevice::null(),
            device: vk::Device::null(),
            queue: vk::Queue::null(),
            queue_family: 0,
            present_timing: 0,
            get_instance_proc_addr: None,
        };
        ps2vk_handles(&mut h);
        let entry = ash::Entry::from_static_fn(ash::StaticFn { get_instance_proc_addr: h.get_instance_proc_addr.expect("vkGetInstanceProcAddr") });
        let instance = ash::Instance::load(entry.static_fn(), h.instance);
        let device = ash::Device::load(instance.fp_v1_0(), h.device);
        let wait_for_present2 = if h.present_timing != 0 {
            instance
                .get_device_proc_addr(h.device, b"vkWaitForPresent2KHR\0".as_ptr() as *const c_char)
                .map(|f| std::mem::transmute::<unsafe extern "system" fn(), WaitForPresent2>(f))
        } else {
            None
        };
        Vk {
            surface_fn: ash::khr::surface::Instance::new(&entry, &instance),
            caps2_fn: ash::khr::get_surface_capabilities2::Instance::new(&entry, &instance),
            swapchain_fn: ash::khr::swapchain::Device::new(&instance, &device),
            physical_device: h.physical_device,
            queue_family: h.queue_family,
            instance,
            device,
            wait_for_present2,
        }
    })
}

// ---------------------------------------------------------------------------------------------------------------------
// what the GS backend hands over (under SHARED's lock) and the screen timing it reads back

#[derive(Clone, Copy, PartialEq)]
struct Config {
    surface: vk::SurfaceKHR,
    width: u32,
    height: u32,
    format: vk::Format,
    color_space: vk::ColorSpaceKHR,
    mode: vk::PresentModeKHR,
    images: u32,
}

struct Extra {
    picture: *mut c_void,  // referenced
    tick: u64,
    alpha: f32,
}

struct Shared {
    latest: *mut c_void,  // referenced
    published: u64,
    latest_at: i64,  // steady clock ns (ps2vk_now_ns)
    latest_tick: u64,  // the game tick of `latest` (PS2_SHOWN_LOG)
    extras: Vec<Extra>,
    every_refresh: bool,
    config: Option<Config>,
    config_serial: u64,
    running: bool,
}

// SAFETY: the raw pointers are the runtime's reference-counted textures, only touched through ps2vk_texture_*
unsafe impl Send for Shared {}

static SHARED: Mutex<Shared> = Mutex::new(Shared {
    latest: std::ptr::null_mut(),
    published: 0,
    latest_tick: 0,
    latest_at: 0,
    extras: Vec::new(),
    every_refresh: false,
    config: None,
    config_serial: 0,
    running: false,
});
static WAKE: Condvar = Condvar::new();

const MAX_EXTRAS: usize = 8;

// the screen timing (f64 bits): read by the game's clock (nfs_present_display_timing) and the blend clock (through the runtime)
static PERIOD_MS: AtomicU64 = AtomicU64::new(0);
static PHASE_ERROR_MS: AtomicU64 = AtomicU64::new(0);
static SAMPLES: AtomicU64 = AtomicU64::new(0);
static VBLANK_NS: AtomicI64 = AtomicI64::new(0);

fn load_f64(a: &AtomicU64) -> f64 {
    f64::from_bits(a.load(Ordering::Relaxed))
}

fn env_f64(name: &str) -> Option<f64> {
    std::env::var(name).ok().and_then(|v| v.trim().parse::<f64>().ok())
}

// ---------------------------------------------------------------------------------------------------------------------
// the C ABI (called by the runtime, webgpu_vk.cpp, when NFS_PRESENTER=rust)

/// The surface's configuration (window thread, wgpuSurfaceConfigure: first configure, resizes, fullscreen toggles); the
/// presenter makes the swapchain anew before its next acquire.
#[no_mangle]
pub extern "C" fn nfs_present_configure(surface: vk::SurfaceKHR, width: u32, height: u32, format: vk::Format, color_space: vk::ColorSpaceKHR,
                                        mode: vk::PresentModeKHR, images: u32) {
    let mut s = SHARED.lock().unwrap();
    s.config = Some(Config { surface, width, height, format, color_space, mode, images });
    s.config_serial += 1;
    WAKE.notify_one();
}

/// The GS backend's finished picture of tick `tick` (an offscreen image of the surface's size, in GENERAL).
#[no_mangle]
pub extern "C" fn nfs_present_picture(texture: *mut c_void, tick: u64, tick_ns: i64, previous_tick_ns: i64) {
    let mut s = SHARED.lock().unwrap();
    unsafe {
        // with the picture: the presenter never sees a tick before its picture
        blend::tick(tick, tick_ns, previous_tick_ns, ps2vk_now_ns());
        s.extras.retain(|e| {
            if e.tick >= tick {
                return true;
            }
            ps2vk_texture_release(e.picture);
            false
        });
        ps2vk_texture_ref(texture);
        if !s.latest.is_null() {
            ps2vk_texture_release(s.latest);
        }
        s.latest = texture;
        s.latest_at = ps2vk_now_ns();
    }
    s.latest_tick = tick;
    s.published += 1;
    if !s.running {
        s.running = true;
        std::thread::Builder::new().name("presenter".into()).spawn(presenter_loop).expect("presenter thread");
        if blend::log_on() {
            std::thread::Builder::new().name("blend log".into()).spawn(|| blend::log_loop(screen)).expect("blend log thread");
        }
    }
    WAKE.notify_one();
}

/// An in-between picture (H21): tick `tick` at `alpha` (below 1), handed over before the tick's own picture.
#[no_mangle]
pub extern "C" fn nfs_present_blend_picture(texture: *mut c_void, tick: u64, alpha: f32) {
    let mut s = SHARED.lock().unwrap();
    unsafe {
        if s.extras.len() >= MAX_EXTRAS {
            let e = s.extras.remove(0);
            ps2vk_texture_release(e.picture);
        }
        ps2vk_texture_ref(texture);
    }
    s.extras.push(Extra { picture: texture, tick, alpha });
}

/// Blending is on (ps2vk_blend_alphas was asked): present at every refresh, new tick or not.
#[no_mangle]
pub extern "C" fn nfs_present_every_refresh() {
    let mut s = SHARED.lock().unwrap();
    if !s.every_refresh {
        s.every_refresh = true;
        WAKE.notify_one();
    }
}

// the screen timing for the blend clock
fn screen() -> blend::Screen {
    blend::Screen { samples: SAMPLES.load(Ordering::Relaxed), period_ms: load_f64(&PERIOD_MS), vblank_ns: VBLANK_NS.load(Ordering::Relaxed) }
}

/// For the GS backend, before it draws a tick's in-between pictures: the alphas the refreshes showing that tick are
/// expected to draw (at most `max`); 0: draw none. Blending is on from the first call: present at every refresh.
#[no_mangle]
pub extern "C" fn nfs_present_blend_alphas(tick_ns: i64, previous_tick_ns: i64, alphas: *mut f32, max: i32) -> i32 {
    nfs_present_every_refresh();
    if alphas.is_null() || max <= 0 {
        return 0;
    }
    let out = unsafe { std::slice::from_raw_parts_mut(alphas, max as usize) };
    blend::alphas(&screen(), tick_ns, previous_tick_ns, out) as i32
}

/// For the native renderer, on the presenter thread: the tick and alpha of the refresh being prepared.
#[no_mangle]
pub extern "C" fn nfs_present_blend_target(tick: *mut u64, alpha: *mut f32) -> bool {
    match blend::target() {
        Some((t, a)) => {
            unsafe {
                *tick = t;
                *alpha = a;
            }
            true
        }
        None => false,
    }
}

/// For the game's clock: the screen's period and the smoothed phase error; false until 30 refreshes were timed.
#[no_mangle]
pub extern "C" fn nfs_present_display_timing(period_ms: *mut f64, phase_error_ms: *mut f64) -> bool {
    if SAMPLES.load(Ordering::Relaxed) < 30 {
        return false;
    }
    unsafe {
        *period_ms = load_f64(&PERIOD_MS);
        *phase_error_ms = load_f64(&PHASE_ERROR_MS);
    }
    true
}

// ---------------------------------------------------------------------------------------------------------------------
// the swapchain

#[derive(Default, Clone, Copy)]
struct AcquireSlot {
    semaphore: vk::Semaphore,
    serial: u64,  // the submit that waited for it
}

#[derive(Default)]
struct Swap {
    swapchain: vk::SwapchainKHR,
    config: Option<Config>,
    config_serial: u64,
    width: u32,
    height: u32,
    images: Vec<vk::Image>,
    present_ready: Vec<vk::Semaphore>,  // per image: signalled by the copy's submit
    acquires: Vec<AcquireSlot>,
    next_acquire: usize,
    timing: bool,  // present ids and present waits on this swapchain
    present_id: u64,
    last_serial: u64,  // the last submit that used one of its images
    last_remade: Option<Instant>,
}

fn surface_supports_timing(v: &Vk, surface: vk::SurfaceKHR) -> bool {
    if v.wait_for_present2.is_none() {
        return false;
    }
    let mut wait2 = SurfaceCapabilitiesSupported {
        s_type: vk::StructureType::from_raw(STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_WAIT_2),
        p_next: std::ptr::null_mut(),
        supported: 0,
    };
    let mut id2 = SurfaceCapabilitiesSupported {
        s_type: vk::StructureType::from_raw(STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2),
        p_next: &mut wait2 as *mut _ as *mut c_void,
        supported: 0,
    };
    let mut caps = vk::SurfaceCapabilities2KHR::default();
    caps.p_next = &mut id2 as *mut _ as *mut c_void;
    let info = vk::PhysicalDeviceSurfaceInfo2KHR::default().surface(surface);
    let ok = unsafe { v.caps2_fn.get_physical_device_surface_capabilities2(v.physical_device, &info, &mut caps) }.is_ok();
    ok && id2.supported != 0 && wait2.supported != 0
}

// (Re)makes the swapchain for `config` (the C++ wgpuSurfaceConfigure's swapchain part: the same size rules, image count,
// opaque alpha, present ids and waits when the surface takes them).
fn make_swapchain(v: &Vk, sc: &mut Swap, config: Config, config_serial: u64, why: &str, log: bool) {
    unsafe {
        if sc.last_serial != 0 {
            ps2vk_wait_serial(sc.last_serial);  // the old images' copies (and their semaphores) done
        }
        let caps = match v.surface_fn.get_physical_device_surface_capabilities(v.physical_device, config.surface) {
            Ok(c) => c,
            Err(e) => {
                eprintln!("[presenter] (rust) surface capabilities: {e:?}");
                return;
            }
        };
        let mut images = config.images.max(caps.min_image_count);
        if caps.max_image_count != 0 {
            images = images.min(caps.max_image_count);
        }
        let mut width = config.width.clamp(caps.min_image_extent.width, caps.max_image_extent.width.max(caps.min_image_extent.width));
        let mut height = config.height.clamp(caps.min_image_extent.height, caps.max_image_extent.height.max(caps.min_image_extent.height));
        if caps.current_extent.width != u32::MAX {
            width = caps.current_extent.width;
            height = caps.current_extent.height;
        }
        let mut alpha = vk::CompositeAlphaFlagsKHR::OPAQUE;
        if !caps.supported_composite_alpha.contains(alpha) {
            alpha = vk::CompositeAlphaFlagsKHR::INHERIT;
        }
        let timing = surface_supports_timing(v, config.surface);
        let mut ci = vk::SwapchainCreateInfoKHR::default()
            .surface(config.surface)
            .min_image_count(images)
            .image_format(config.format)
            .image_color_space(config.color_space)
            .image_extent(vk::Extent2D { width, height })
            .image_array_layers(1)
            .image_usage(vk::ImageUsageFlags::COLOR_ATTACHMENT | vk::ImageUsageFlags::TRANSFER_DST)
            .image_sharing_mode(vk::SharingMode::EXCLUSIVE)
            .pre_transform(caps.current_transform)
            .composite_alpha(alpha)
            .present_mode(config.mode)
            .clipped(true)
            .old_swapchain(sc.swapchain);
        if timing {
            ci = ci.flags(vk::SwapchainCreateFlagsKHR::from_raw(SWAPCHAIN_CREATE_PRESENT_ID_2 | SWAPCHAIN_CREATE_PRESENT_WAIT_2));
        }
        let swapchain = match v.swapchain_fn.create_swapchain(&ci, None) {
            Ok(s) => s,
            Err(e) => {
                eprintln!("[presenter] (rust) vkCreateSwapchainKHR: {e:?}");
                return;
            }
        };
        if sc.swapchain != vk::SwapchainKHR::null() {
            v.swapchain_fn.destroy_swapchain(sc.swapchain, None);
        }
        for &s in &sc.present_ready {
            v.device.destroy_semaphore(s, None);
        }
        for a in &sc.acquires {
            v.device.destroy_semaphore(a.semaphore, None);
        }
        let list = v.swapchain_fn.get_swapchain_images(swapchain).unwrap_or_default();
        let new_semaphore = || v.device.create_semaphore(&vk::SemaphoreCreateInfo::default(), None).expect("vkCreateSemaphore");
        sc.present_ready = list.iter().map(|_| new_semaphore()).collect();
        sc.acquires = (0..list.len() + 1).map(|_| AcquireSlot { semaphore: new_semaphore(), serial: 0 }).collect();
        if log {
            eprintln!("[presenter] (rust) swapchain made ({why}): {}x{} -> {width}x{height}, {} images, {:?}, present timing {}", sc.width, sc.height,
                      list.len(), config.mode, if timing { "on" } else { "off" });
        }
        sc.images = list;
        sc.swapchain = swapchain;
        sc.width = width;
        sc.height = height;
        sc.config = Some(config);
        sc.config_serial = config_serial;
        sc.next_acquire = 0;
        sc.timing = timing;
    }
}

// SUBOPTIMAL / OUT_OF_DATE: made again with the last configuration, at most twice a second (H25)
fn remake_swapchain(v: &Vk, sc: &mut Swap, why: &str, log: bool) {
    let now = Instant::now();
    if sc.last_remade.is_some_and(|t| now - t < Duration::from_millis(500)) {
        return;
    }
    sc.last_remade = Some(now);
    if let Some(c) = sc.config {
        make_swapchain(v, sc, c, sc.config_serial, why, log);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// command buffers of the presenter's own pool, back in use once their submit is done

struct Commands {
    pool: vk::CommandPool,
    in_flight: std::collections::VecDeque<(u64, vk::CommandBuffer)>,
}

impl Commands {
    fn new(v: &Vk) -> Self {
        let ci = vk::CommandPoolCreateInfo::default()
            .flags(vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER)
            .queue_family_index(v.queue_family);
        let pool = unsafe { v.device.create_command_pool(&ci, None) }.expect("vkCreateCommandPool");
        Commands { pool, in_flight: Default::default() }
    }

    fn get(&mut self, v: &Vk) -> vk::CommandBuffer {
        unsafe {
            if let Some(&(serial, cb)) = self.in_flight.front() {
                if serial <= ps2vk_completed() {
                    self.in_flight.pop_front();
                    v.device.reset_command_buffer(cb, vk::CommandBufferResetFlags::empty()).expect("vkResetCommandBuffer");
                    return cb;
                }
            }
            let ai = vk::CommandBufferAllocateInfo::default()
                .command_pool(self.pool)
                .level(vk::CommandBufferLevel::PRIMARY)
                .command_buffer_count(1);
            v.device.allocate_command_buffers(&ai).expect("vkAllocateCommandBuffers")[0]
        }
    }
}

// the copy of `picture` (GENERAL) onto the swapchain image, as the C++ presenter records it
fn record_copy(v: &Vk, cb: vk::CommandBuffer, picture: vk::Image, pw: u32, ph: u32, target: vk::Image, tw: u32, th: u32) {
    let d = &v.device;
    unsafe {
        d.begin_command_buffer(cb, &vk::CommandBufferBeginInfo::default().flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT))
            .expect("vkBeginCommandBuffer");
        // after the submit that rendered the picture
        let mb = [vk::MemoryBarrier2::default()
            .src_stage_mask(vk::PipelineStageFlags2::ALL_COMMANDS)
            .src_access_mask(vk::AccessFlags2::MEMORY_WRITE)
            .dst_stage_mask(vk::PipelineStageFlags2::ALL_COMMANDS)
            .dst_access_mask(vk::AccessFlags2::MEMORY_READ | vk::AccessFlags2::MEMORY_WRITE)];
        d.cmd_pipeline_barrier2(cb, &vk::DependencyInfo::default().memory_barriers(&mb));
        let range = vk::ImageSubresourceRange {
            aspect_mask: vk::ImageAspectFlags::COLOR,
            base_mip_level: 0,
            level_count: vk::REMAINING_MIP_LEVELS,
            base_array_layer: 0,
            layer_count: vk::REMAINING_ARRAY_LAYERS,
        };
        let to_dst = [vk::ImageMemoryBarrier2::default()
            .src_stage_mask(vk::PipelineStageFlags2::ALL_TRANSFER)
            .src_access_mask(vk::AccessFlags2::empty())
            .dst_stage_mask(vk::PipelineStageFlags2::ALL_TRANSFER)
            .dst_access_mask(vk::AccessFlags2::TRANSFER_WRITE)
            .old_layout(vk::ImageLayout::UNDEFINED)
            .new_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
            .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
            .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
            .image(target)
            .subresource_range(range)];
        d.cmd_pipeline_barrier2(cb, &vk::DependencyInfo::default().image_memory_barriers(&to_dst));
        let layers = vk::ImageSubresourceLayers { aspect_mask: vk::ImageAspectFlags::COLOR, mip_level: 0, base_array_layer: 0, layer_count: 1 };
        let region = [vk::ImageBlit {
            src_subresource: layers,
            src_offsets: [vk::Offset3D::default(), vk::Offset3D { x: pw as i32, y: ph as i32, z: 1 }],
            dst_subresource: layers,
            dst_offsets: [vk::Offset3D::default(), vk::Offset3D { x: tw as i32, y: th as i32, z: 1 }],
        }];
        d.cmd_blit_image(cb, picture, vk::ImageLayout::GENERAL, target, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &region, vk::Filter::LINEAR);
        let to_present = [vk::ImageMemoryBarrier2::default()
            .src_stage_mask(vk::PipelineStageFlags2::ALL_TRANSFER)
            .src_access_mask(vk::AccessFlags2::TRANSFER_WRITE)
            .dst_stage_mask(vk::PipelineStageFlags2::NONE)
            .dst_access_mask(vk::AccessFlags2::empty())
            .old_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
            .new_layout(vk::ImageLayout::PRESENT_SRC_KHR)
            .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
            .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
            .image(target)
            .subresource_range(range)];
        d.cmd_pipeline_barrier2(cb, &vk::DependencyInfo::default().image_memory_barriers(&to_present));
        d.end_command_buffer(cb).expect("vkEndCommandBuffer");
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// the presenter thread (webgpu_vk.cpp presenter_loop, ported line for line)

fn ms(a: Instant, b: Instant) -> f64 {
    b.saturating_duration_since(a).as_secs_f64() * 1e3
}

#[cfg(target_os = "macos")]
extern "C" {
    fn pthread_set_qos_class_self_np(class: u32, relative: i32) -> i32;
}

fn presenter_loop() {
    #[cfg(target_os = "macos")]
    unsafe { pthread_set_qos_class_self_np(0x21, 0) }; // (QOS_CLASS_USER_INTERACTIVE: the fast cores)
    let v = vk();
    let log = std::env::var_os("PS2_PRESENT_LOG").is_some();
    let present_wait_ms = env_f64("PS2_PRESENT_WAIT_MS").unwrap_or(0.0);
    let acquire_timeout_ns = (env_f64("PS2_ACQUIRE_TIMEOUT_MS").unwrap_or(100.0) * 1e6) as u64;
    // where in a refresh interval pictures should be handed over (0.4: 40 % in); PS2_PHASE_TARGET as in the C++ presenter
    let phase_target = env_f64("PS2_PHASE_TARGET").filter(|t| *t > 0.02 && *t < 0.98).unwrap_or(0.4);
    eprintln!("[presenter] the Rust presenter (H42) runs");
    let mut sc = Swap::default();
    let mut commands = Commands::new(v);
    let (mut shown, mut presents, mut handed, mut unseen) = (0u64, 0u64, 0u64, 0u64);
    let (mut acquire_ms, mut wait_timeouts) = (0.0f64, 0u32);
    let mut since = Instant::now();
    let mut blending = false;  // the last refresh showed an in-between picture: present the next refresh too
    let mut failed = false;  // the last acquire failed: wait for a new picture
    // the screen's timing (the C++ presenter's statics)
    let (mut first_shown, mut last_shown): (Option<Instant>, Option<Instant>) = (None, None);
    let (mut refreshes, mut period) = (0.0f64, 1000.0 / 60.0);
    let mut repeated = false;
    let mut phase_smoothed = 0.0f64;
    let (mut slow_lines, mut slow_since) = (0, Instant::now());
    // H42: a present whose wait timed out is waited for once more before the next one is made (no stacking: with one
    // present queued behind another every following present stays a refresh late), and the per-second counts of what
    // went wrong: acquires that failed (and the last result), presents that did not return SUCCESS, second waits
    let mut late: Option<(vk::SwapchainKHR, u64)> = None;
    let (mut acquire_failed, mut acquire_last, mut present_odd, mut present_last) = (0u32, vk::Result::SUCCESS, 0u32, vk::Result::SUCCESS);
    let (mut late_shown, mut late_lost) = (0u32, 0u32);
    // PS2_SHOWN_LOG=<file> (H125 step 0, the lead's 1 % / 0.1 % lows of the pictures on screen): one line per present - the
    // picture's number, its game tick, n (a new picture) / b (an in-between picture) / r (the same picture again), the moment
    // it was on the screen in ms since the first (the present's return when the screen gives no timing: then the last column is 0)
    let mut shown_log = std::env::var_os("PS2_SHOWN_LOG").and_then(|p| std::fs::File::create(p).ok()).map(std::io::BufWriter::new);
    if let Some(f) = shown_log.as_mut() {
        let _ = writeln!(f, "picture frame kind shown_ms timed");
    }
    let log_start = Instant::now();
    let mut shown_lines = 0u32;
    loop {
        let config;
        let config_serial;
        {
            let s = SHARED.lock().unwrap();
            let s = WAKE
                .wait_while(s, |s| !(s.published != 0 && (s.published != shown || ((blending || s.every_refresh) && !failed))))
                .unwrap();
            config = s.config;
            config_serial = s.config_serial;
        }
        let t_woke = Instant::now();
        let Some(config) = config else {
            shown = SHARED.lock().unwrap().published;  // no surface yet: nothing to present on
            continue;
        };
        if config_serial != sc.config_serial || sc.swapchain == vk::SwapchainKHR::null() {
            let why = if sc.swapchain == vk::SwapchainKHR::null() { "first" } else { "configured" };
            make_swapchain(v, &mut sc, config, config_serial, why, log);
            if sc.swapchain == vk::SwapchainKHR::null() {
                shown = SHARED.lock().unwrap().published;
                failed = true;
                blending = false;
                continue;
            }
        }
        if let Some((swapchain, id)) = late.take() {
            if swapchain == sc.swapchain {
                let info = PresentWait2Info {
                    s_type: vk::StructureType::from_raw(STRUCTURE_TYPE_PRESENT_WAIT_2_INFO),
                    p_next: std::ptr::null(),
                    present_id: id,
                    timeout: (2.5 * load_f64(&PERIOD_MS).max(1000.0 / 60.0) * 1e6) as u64,
                };
                let r = unsafe { (v.wait_for_present2.unwrap())(v.device.handle(), sc.swapchain, &info) };
                if r == vk::Result::SUCCESS {
                    late_shown += 1;
                    last_shown = None;  // its moment is not a refresh's: the period / phase start again from the next one
                } else {
                    late_lost += 1;
                }
            }
        }
        // acquire: the slot's semaphore is free again once the submit that waited for it is done
        let t0 = Instant::now();
        let slot = sc.next_acquire;
        sc.next_acquire = (slot + 1) % sc.acquires.len();
        let gpu_from = Instant::now();
        unsafe {
            if sc.acquires[slot].serial > ps2vk_completed() {
                ps2vk_wait_serial(sc.acquires[slot].serial);
            }
        }
        let acquire_from = Instant::now();
        let acquired = unsafe { v.swapchain_fn.acquire_next_image(sc.swapchain, acquire_timeout_ns, sc.acquires[slot].semaphore, vk::Fence::null()) };
        let t_acquired = Instant::now();
        let (last_gpu_wait_ms, last_acquire_ms) = (ms(gpu_from, acquire_from), ms(acquire_from, t_acquired));
        acquire_ms += ms(t0, t_acquired);
        let (index, suboptimal, status) = match acquired {
            Ok((index, suboptimal)) => (index as usize, suboptimal, if suboptimal { 1000001003 } else { 0 }),
            Err(e) => {
                acquire_failed += 1;
                acquire_last = e;
                if e == vk::Result::ERROR_OUT_OF_DATE_KHR {
                    remake_swapchain(v, &mut sc, "out of date", log);
                }
                shown = SHARED.lock().unwrap().published;  // try again with the next picture
                failed = true;
                blending = false;
                continue;
            }
        };
        // the newest picture now: one may have come while waiting for the image
        let (mut picture, seq, handed_at, picture_tick);
        {
            let s = SHARED.lock().unwrap();
            picture = s.latest;
            seq = s.published;
            picture_tick = s.latest_tick;
            handed_at = s.latest_at;
            unsafe { ps2vk_texture_ref(picture) };
        }
        failed = false;
        handed += seq - shown;
        unseen += if seq != shown { seq - shown - 1 } else { 0 };
        let skipped = if seq != shown { (seq - shown - 1) as u32 } else { 0 };
        // the blend clock: when this refresh will be on the screen (the next vblank after the copy), and the tick / alpha
        // it shows
        let refresh_ms = if SAMPLES.load(Ordering::Relaxed) >= 30 { load_f64(&PERIOD_MS) } else { 1000.0 / 60.0 };
        let refresh_ns = (refresh_ms * 1e6) as i64;
        let vblank = VBLANK_NS.load(Ordering::Relaxed);
        let soon = unsafe { ps2vk_now_ns() } + 500_000;
        let display_ns = if vblank != 0 && soon - vblank < 4 * refresh_ns { vblank + ((soon - vblank) / refresh_ns + 1) * refresh_ns } else { soon + refresh_ns };
        {
            let (valid, tick, alpha) = match blend::prepare(display_ns, refresh_ms) {
                Some((t, a)) => (true, t, a),
                None => (false, 0, 1.0f32),
            };
            // the picture for it: the target tick's in-between picture whose alpha is nearest, if nearer than the tick's
            // own (alpha 1); never another tick's
            blending = false;
            let mut shown_alpha = 1.0f32;
            if valid {
                let s = SHARED.lock().unwrap();
                let mut best: Option<&Extra> = None;
                for e in &s.extras {
                    if e.tick == tick && (e.alpha - alpha).abs() < (best.map_or(1.0, |b| b.alpha) - alpha).abs() {
                        best = Some(e);
                    }
                }
                if let Some(b) = best {
                    if seq == s.published {  // (and the tick's own picture is still the one taken above)
                        unsafe {
                            ps2vk_texture_ref(b.picture);
                            ps2vk_texture_release(picture);
                        }
                        picture = b.picture;
                        shown_alpha = b.alpha;
                        blending = true;
                    }
                }
            }
            blend::presented(blending, (shown_alpha - alpha).abs());
        }
        let t_blended = Instant::now();
        let (mut pimage, mut pw, mut ph, mut pformat) = (vk::Image::null(), 0u32, 0u32, vk::Format::UNDEFINED);
        unsafe { ps2vk_texture_image(picture, &mut pimage, &mut pw, &mut ph, &mut pformat) };
        let cb = commands.get(v);
        record_copy(v, cb, pimage, pw, ph, sc.images[index], sc.width, sc.height);
        let t_lock = Instant::now();
        let holds = [picture];
        let serial = unsafe {
            ps2vk_submit(&cb, 1, sc.acquires[slot].semaphore, vk::PipelineStageFlags2::COLOR_ATTACHMENT_OUTPUT | vk::PipelineStageFlags2::ALL_TRANSFER,
                         sc.present_ready[index], holds.as_ptr(), 1)
        };
        sc.acquires[slot].serial = serial;
        sc.last_serial = serial;
        commands.in_flight.push_back((serial, cb));
        unsafe { ps2vk_texture_release(picture) };  // the submit holds it until the copy is done
        let t_submitted = Instant::now();
        // present, with its id when the swapchain times presents
        let index32 = index as u32;
        let wait_semaphores = [sc.present_ready[index]];
        let swapchains = [sc.swapchain];
        let indices = [index32];
        let mut pi = vk::PresentInfoKHR::default().wait_semaphores(&wait_semaphores).swapchains(&swapchains).image_indices(&indices);
        let mut present_id = 0u64;
        let id2;
        if sc.timing {
            sc.present_id += 1;
            present_id = sc.present_id;
            id2 = PresentId2 {
                s_type: vk::StructureType::from_raw(STRUCTURE_TYPE_PRESENT_ID_2),
                p_next: std::ptr::null(),
                swapchain_count: 1,
                p_present_ids: &present_id,
            };
            pi.p_next = &id2 as *const _ as *const c_void;
        }
        let presented = unsafe { ps2vk_queue_present(&pi) };
        let t_presented = Instant::now();
        if presented != vk::Result::SUCCESS {
            present_odd += 1;
            present_last = presented;
        }
        let remake = suboptimal || presented == vk::Result::SUBOPTIMAL_KHR || presented == vk::Result::ERROR_OUT_OF_DATE_KHR;
        let kind = if seq != shown { 'n' } else if blending { 'b' } else { 'r' };
        shown = seq;
        presents += 1;
        let mut waited = vk::Result::NOT_READY;
        // the moment it is on the screen: the refresh period and the phase the picture came in at. The wait is short
        // (PS2_PRESENT_WAIT_MS): a late or lost present signal must not hold this thread (H25). But longer than two
        // refreshes (2.5): a present shown at the second vblank is reported ~34.6 ms after it was made (H42, X11); with a
        // limit of exactly two the wait timed out, the next present went into the queue behind it, and while blending
        // (a present every refresh) every present stayed one behind: shown two refreshes late, 35 presents a second
        if sc.timing && presented.as_raw() >= 0 {
            let limit_ms = if present_wait_ms > 0.0 { present_wait_ms } else { (2.5 * refresh_ms).max(20.0) };
            let info = PresentWait2Info {
                s_type: vk::StructureType::from_raw(STRUCTURE_TYPE_PRESENT_WAIT_2_INFO),
                p_next: std::ptr::null(),
                present_id,
                timeout: (limit_ms * 1e6) as u64,
            };
            waited = unsafe { (v.wait_for_present2.unwrap())(v.device.handle(), sc.swapchain, &info) };
            if waited == vk::Result::TIMEOUT {
                wait_timeouts += 1;
                late = Some((sc.swapchain, present_id));
            }
            if waited == vk::Result::SUCCESS {
                // the period: all the time since timing began over all the refreshes counted in it; a gap that is not a
                // whole number of refreshes starts again
                let now = Instant::now();
                let shown_ns = unsafe { ps2vk_now_ns() };
                if vblank != 0 && display_ns - vblank < 4 * refresh_ns {
                    blend::predicted(shown_ns, display_ns);
                }
                VBLANK_NS.store(shown_ns, Ordering::Relaxed);
                let delta = last_shown.map_or(0.0, |l| ms(l, now));
                let n = (delta / period).round();
                if last_shown.is_none() || n < 1.0 || n > 4.0 || (delta - n * period).abs() > period * 0.25 {
                    first_shown = Some(now);
                    refreshes = 0.0;
                } else {
                    refreshes += n;
                    if refreshes >= 60.0 {
                        period = ms(first_shown.unwrap(), now) / refreshes;
                    }
                }
                // a visible hitch: the screen showed the old picture again, or a picture was never shown (not across a
                // load or a pause); the picture skipped while catching up right after a repeat is the same hitch
                let repeat = n >= 2.0;
                if refreshes >= 60.0 && delta < 333.0 && (repeat || (skipped != 0 && !repeated)) {
                    unsafe { ps2vk_note_hitch(delta, if repeat { n as u32 - 1 } else { 0 }, skipped) };
                }
                repeated = repeat;
                last_shown = Some(now);
                let slack = (shown_ns - handed_at) as f64 / 1e6;
                let phase = (period - slack % period) % period;  // how far into its interval it was handed over
                let mut error = phase - phase_target * period;
                if error > period / 2.0 {
                    error -= period;
                }
                if error < -period / 2.0 {
                    error += period;
                }
                phase_smoothed = phase_smoothed * 0.9 + error * 0.1;
                PERIOD_MS.store(period.to_bits(), Ordering::Relaxed);
                PHASE_ERROR_MS.store(phase_smoothed.to_bits(), Ordering::Relaxed);
                SAMPLES.fetch_add(1, Ordering::Relaxed);
            }
        }
        if let Some(f) = shown_log.as_mut() {
            let timed = waited == vk::Result::SUCCESS;
            let at = if timed { last_shown.unwrap_or(t_presented) } else { t_presented };
            let _ = writeln!(f, "{} {} {} {:.3} {}", seq, picture_tick, kind, ms(log_start, at), timed as u8);
            shown_lines += 1;
            if shown_lines % 60 == 0 {
                let _ = f.flush();
            }
        }
        if log {
            // the timeline of a refresh that took over 1.5 screen periods (H25): where this thread was
            let now = Instant::now();
            let total = ms(t_woke, now);
            if now - slow_since > Duration::from_secs(1) {
                slow_lines = 0;
                slow_since = now;
            }
            if total > 1.5 * refresh_ms && slow_lines < 20 {
                slow_lines += 1;
                let what = match waited {
                    vk::Result::SUCCESS => "shown".to_string(),
                    vk::Result::TIMEOUT => "timed out".to_string(),
                    vk::Result::NOT_READY => "no present timing".to_string(),
                    r => format!("{r:?}"),  // (the C++ log says "error")
                };
                eprintln!("[presenter] slow refresh {:.1} ms: surface lock {:.1}, acquire {:.1} (GPU done with the slot {:.1}, vkAcquireNextImage {:.1}, {}), blend clock + pick {:.1}, \
                           blit: queue lock {:.1} + submit {:.1}, present {:.1}, present wait {:.1} ({}){}",
                          total, ms(t_woke, t0), ms(t0, t_acquired), last_gpu_wait_ms, last_acquire_ms, status, ms(t_acquired, t_blended), 0.0,
                          ms(t_lock, t_submitted), ms(t_submitted, t_presented), ms(t_presented, now), what,
                          if skipped != 0 { ", pictures skipped meanwhile" } else { "" });
            }
        }
        if remake {
            remake_swapchain(v, &mut sc, if presented == vk::Result::ERROR_OUT_OF_DATE_KHR { "out of date" } else { "suboptimal" }, log);
        }
        if log {
            let now = Instant::now();
            if now - since >= Duration::from_secs(1) {
                eprintln!("[presenter] {} presents, {} pictures handed over, {} never shown; waiting for an image {:.2} ms per present; screen period {:.3} ms, \
                           phase error {:+.2} ms; present waits timed out {} (then shown {}, not {}); acquires failed {} ({:?}); presents not SUCCESS {} ({:?})",
                          presents, handed, unseen, if presents != 0 { acquire_ms / presents as f64 } else { 0.0 }, load_f64(&PERIOD_MS), load_f64(&PHASE_ERROR_MS),
                          wait_timeouts, late_shown, late_lost, acquire_failed, acquire_last, present_odd, present_last);
                late_shown = 0;
                late_lost = 0;
                acquire_failed = 0;
                present_odd = 0;
                presents = 0;
                handed = 0;
                unseen = 0;
                acquire_ms = 0.0;
                since = now;
                wait_timeouts = 0;
            }
        }
    }
}

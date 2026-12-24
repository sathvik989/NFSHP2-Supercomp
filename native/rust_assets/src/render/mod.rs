// H43 (Track 1 C1 + B3 + C2, RUST_RENDERER_DESIGN.md section 5 steps 2-4): the Rust scene renderer. NFS_RENDERER=both:
// the C++ renderer hands each tick's native work over at its display read-out (native/rust_render.hpp: the ops as it
// encoded them, their uniforms / Part records / bones / poly vertices / FogParams, new meshes and textures once per id);
// this renders it on the runtime's device with its own surfaces, pipelines (pipes.rs: the same WGSL, the same SPIR-V,
// the same fixed-function state), meshes and textures (made once per id from the decoded data, B3), reads its picture
// out with the same display kernel and compares it with the C++ picture, word for word, on the GPU.
//
// Order of work inside a tick: the C++ renderer's own (its runs as encoded, its passes: consecutive draws into the same
// colour + Z surfaces share one rendering pass), with a full barrier between passes and dispatches. Every image stays
// in GENERAL. The tick's arrays go into one of three host-visible buffer sets (a set is reused once its submit is done).
// A tick's commands are submitted with the next tick's call: the GS backend submits its batch right after the tick's runs
// are encoded, so they run after the C++ renderer's work of that tick (its picture's copy for the comparison, which is
// then in the same command buffer; GS memory as the C++ reloads saw it, for the reloads).

pub mod abi;
mod gpu;
mod pipes;

use abi::*;
use ash::vk;
use gpu::{full_barrier, to_general, Buffer, Gpu, Image, HOST};
use pipes::Pipes;
use std::collections::HashMap;
use std::sync::{Mutex, OnceLock};
use std::time::Instant;

const DRAW_UNIFORM_SIZE: u64 = 448;
const PART_SIZE: u64 = 112;
const FOG_STRIDE: u64 = 1280;
const POLY_QUADS: u32 = 16384;
const SLOTS: usize = 3;

struct Surface {
    image: Image,
    depth: bool,
    samples: [vk::DescriptorSet; 2],  // [clamp, repeat] (colour surfaces)
}

struct MeshGpu {
    vertices: Buffer,
    indices: Buffer,
}

struct Slot {
    serial: u64,  // the submit that last used this set
    uniforms: Buffer,
    records: Buffer,
    bones: Buffer,
    polys: Buffer,
    fogs: Buffer,
    picture: Buffer,
    result: Buffer,  // host-visible: the comparison's counts
    compare_params: Buffer,
    pool: vk::DescriptorPool,  // this tick's sets, reset when the slot is reused
    draw_set: vk::DescriptorSet,
    // the comparison of this slot's tick, once recorded: its submit, the tick, the words compared
    compare: Option<(u64, u64, u64)>,
}

#[derive(Default)]
struct Stats {
    since: Option<Instant>,
    ticks: u64,
    rendered: u64,
    compared: u64,
    identical: u64,
    differ: u64,
    worst: u64,
    worst_tick: u64,
    skipped: u64,
    bad: u64,
    new_meshes: u64,
    new_textures: u64,
}

// NFS_RENDER_DUMP=<dir> + NFS_RENDER_DUMP_TICKS=<t>,<from>-<to>: for those ticks both pictures and where they differ
// (rust_T.ppm, cpp_T.ppm, diff_T.ppm: differing pixels white over a darkened Rust picture), and a line with the count and
// the bounding box of the differing pixels. Waits for the GPU at each dumped tick (a debugging tool).
struct Dump {
    tick: u64,
    width: u32,
    height: u32,
    host: Buffer,  // Rust picture, then the C++ picture
}

fn dump_settings() -> &'static (String, Vec<(u64, u64)>) {
    static S: OnceLock<(String, Vec<(u64, u64)>)> = OnceLock::new();
    S.get_or_init(|| {
        let dir = std::env::var("NFS_RENDER_DUMP").unwrap_or_default();
        let ticks = std::env::var("NFS_RENDER_DUMP_TICKS").unwrap_or_default();
        let ranges = ticks
            .split(',')
            .filter_map(|p| {
                let mut it = p.trim().splitn(2, '-');
                let a = it.next()?.parse::<u64>().ok()?;
                let b = it.next().and_then(|x| x.parse::<u64>().ok()).unwrap_or(a);
                Some((a, b))
            })
            .collect();
        (dir, ranges)
    })
}

fn write_ppm(path: &str, w: u32, h: u32, rgb: impl Fn(usize) -> [u8; 3]) {
    let mut out = format!("P6\n{w} {h}\n255\n").into_bytes();
    out.reserve(w as usize * h as usize * 3);
    for i in 0..w as usize * h as usize {
        out.extend_from_slice(&rgb(i));
    }
    if let Err(e) = std::fs::write(path, out) {
        eprintln!("[render] dump {path}: {e}");
    }
}

impl Dump {
    fn write(&self, dir: &str) {
        let n = self.width as usize * self.height as usize;
        let words = unsafe { std::slice::from_raw_parts(self.host.mapped as *const u32, 2 * n) };
        let (rust, cpp) = words.split_at(n);
        let px = |w: u32| [w as u8, (w >> 8) as u8, (w >> 16) as u8];
        let (mut count, mut x0, mut y0, mut x1, mut y1) = (0usize, u32::MAX, u32::MAX, 0u32, 0u32);
        for i in 0..n {
            if rust[i] != cpp[i] {
                count += 1;
                let (x, y) = ((i % self.width as usize) as u32, (i / self.width as usize) as u32);
                x0 = x0.min(x);
                y0 = y0.min(y);
                x1 = x1.max(x);
                y1 = y1.max(y);
            }
        }
        let t = self.tick;
        write_ppm(&format!("{dir}/rust_{t}.ppm"), self.width, self.height, |i| px(rust[i]));
        write_ppm(&format!("{dir}/cpp_{t}.ppm"), self.width, self.height, |i| px(cpp[i]));
        write_ppm(&format!("{dir}/diff_{t}.ppm"), self.width, self.height, |i| {
            if rust[i] != cpp[i] {
                [255, 255, 255]
            } else {
                let p = px(rust[i]);
                [p[0] / 4, p[1] / 4, p[2] / 4]
            }
        });
        if count > 0 {
            eprintln!("[render] dump tick {t}: {count} pixels differ, within x {x0}..{x1}, y {y0}..{y1} (of {}x{}) -> {dir}", self.width, self.height);
        } else {
            eprintln!("[render] dump tick {t}: identical -> {dir}");
        }
    }
}

struct Renderer {
    gpu: Gpu,
    pipes: Pipes,
    pools: Vec<vk::DescriptorPool>,  // for sets made once (textures, surfaces)
    surfaces: Vec<Option<Surface>>,
    meshes: HashMap<u64, MeshGpu>,
    textures: HashMap<u64, vk::DescriptorSet>,
    white: vk::DescriptorSet,
    dummy_sample: vk::DescriptorSet,
    dummy_depth: Image,
    poly_indices: Buffer,
    slots: Vec<Slot>,
    next: usize,
    held: Option<(vk::CommandBuffer, usize)>,  // this tick's commands and slot, submitted with the next tick's call
    dump: Option<Dump>,  // NFS_RENDER_DUMP: the pictures of a tick in NFS_RENDER_DUMP_TICKS, copied out with its commands
    stats: Stats,
}

// SAFETY: Vulkan handles and mapped pointers, used only under the renderer's lock
unsafe impl Send for Renderer {}

static RENDERER: OnceLock<Mutex<Option<Renderer>>> = OnceLock::new();

fn renderer() -> &'static Mutex<Option<Renderer>> {
    RENDERER.get_or_init(|| Mutex::new(None))
}

fn put_bytes(gpu: &mut Gpu, cb: &mut vk::CommandBuffer, bytes: &[u8]) -> (vk::Buffer, u64) {
    loop {
        if let Some(r) = gpu.staging.put(bytes) {
            return r;
        }
        // the ring is full of this command buffer's own uploads: send them first
        let full = *cb;
        gpu.submit(full);
        *cb = gpu.begin();
    }
}

impl Renderer {
    fn new(init: &NfsRenderInit) -> Renderer {
        let gpu = Gpu::new();
        let surface_wgsl = unsafe { std::ffi::CStr::from_ptr(init.surface_wgsl) }.to_string_lossy().into_owned();
        let merge_wgsl = unsafe { std::ffi::CStr::from_ptr(init.merge_wgsl) }.to_string_lossy().into_owned();
        let pipes = Pipes::new(&gpu, &surface_wgsl, &merge_wgsl, init.scale);
        let mut r = Renderer {
            pipes,
            pools: Vec::new(),
            surfaces: Vec::new(),
            meshes: HashMap::new(),
            textures: HashMap::new(),
            white: vk::DescriptorSet::null(),
            dummy_sample: vk::DescriptorSet::null(),
            dummy_depth: Image { image: vk::Image::null(), view: vk::ImageView::null(), width: 0, height: 0, format: vk::Format::UNDEFINED },
            poly_indices: Buffer { buffer: vk::Buffer::null(), size: 0, mapped: std::ptr::null_mut() },
            slots: Vec::new(),
            next: 0,
            held: None,
            dump: None,
            stats: Stats::default(),
            gpu,
        };
        let mut cb = r.gpu.begin();
        // the white texture (untextured parts), the dummy surface sample and depth image (as the C++ renderer's)
        r.white = r.make_texture(&mut cb, 1, 1, &[255, 255, 255, 255], &init.white_blend, 1, 0);
        let dummy_color = r.gpu.image(1, 1, vk::Format::R8G8B8A8_UNORM, vk::ImageUsageFlags::SAMPLED | vk::ImageUsageFlags::TRANSFER_DST);
        to_general(&r.gpu.v.device, cb, &dummy_color);
        r.dummy_sample = r.surface_set(dummy_color.view, r.pipes.samplers[1][3]);
        r.dummy_depth = r.gpu.image(1, 1, vk::Format::D32_SFLOAT, vk::ImageUsageFlags::SAMPLED | vk::ImageUsageFlags::DEPTH_STENCIL_ATTACHMENT);
        to_general(&r.gpu.v.device, cb, &r.dummy_depth);
        // ePoly quads: quad q = vertices 4q..4q+3 as two triangles (gpu_renderer.cpp's poly_indices)
        let mut strips: Vec<u16> = Vec::with_capacity(POLY_QUADS as usize * 6);
        for q in 0..POLY_QUADS {
            let b = (q * 4) as u16;
            strips.extend_from_slice(&[b, b + 1, b + 2, b + 2, b + 1, b + 3]);
        }
        let bytes = unsafe { std::slice::from_raw_parts(strips.as_ptr() as *const u8, strips.len() * 2) };
        r.poly_indices = r.upload_buffer(&mut cb, bytes, vk::BufferUsageFlags::INDEX_BUFFER);
        for _ in 0..SLOTS {
            let slot = r.make_slot();
            r.slots.push(slot);
        }
        r.gpu.submit(cb);
        r
    }

    fn pool(&mut self) -> vk::DescriptorPool {
        let sizes = [
            vk::DescriptorPoolSize { ty: vk::DescriptorType::SAMPLED_IMAGE, descriptor_count: 8192 },
            vk::DescriptorPoolSize { ty: vk::DescriptorType::SAMPLER, descriptor_count: 8192 },
            vk::DescriptorPoolSize { ty: vk::DescriptorType::UNIFORM_BUFFER, descriptor_count: 8192 },
            vk::DescriptorPoolSize { ty: vk::DescriptorType::UNIFORM_BUFFER_DYNAMIC, descriptor_count: 256 },
            vk::DescriptorPoolSize { ty: vk::DescriptorType::STORAGE_BUFFER, descriptor_count: 512 },
        ];
        let ci = vk::DescriptorPoolCreateInfo::default().max_sets(8192).pool_sizes(&sizes);
        unsafe { self.gpu.v.device.create_descriptor_pool(&ci, None) }.expect("vkCreateDescriptorPool")
    }

    // a set that lives for the run (textures, surfaces): from the last pool, a new pool when it is full
    fn lasting_set(&mut self, layout: vk::DescriptorSetLayout) -> vk::DescriptorSet {
        for _ in 0..2 {
            if let Some(&pool) = self.pools.last() {
                let layouts = [layout];
                if let Ok(s) = unsafe { self.gpu.v.device.allocate_descriptor_sets(&vk::DescriptorSetAllocateInfo::default().descriptor_pool(pool).set_layouts(&layouts)) } {
                    return s[0];
                }
            }
            let p = self.pool();
            self.pools.push(p);
        }
        panic!("[render] no descriptor set");
    }

    fn surface_set(&mut self, view: vk::ImageView, sampler: vk::Sampler) -> vk::DescriptorSet {
        let set = self.lasting_set(self.pipes.surf_layout);
        let image = [vk::DescriptorImageInfo { sampler: vk::Sampler::null(), image_view: view, image_layout: vk::ImageLayout::GENERAL }];
        let samp = [vk::DescriptorImageInfo { sampler, image_view: vk::ImageView::null(), image_layout: vk::ImageLayout::UNDEFINED }];
        let w = [
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(0).descriptor_type(vk::DescriptorType::SAMPLED_IMAGE).image_info(&image),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(1).descriptor_type(vk::DescriptorType::SAMPLER).image_info(&samp),
        ];
        unsafe { self.gpu.v.device.update_descriptor_sets(&w, &[]) };
        set
    }

    fn upload_buffer(&mut self, cb: &mut vk::CommandBuffer, bytes: &[u8], usage: vk::BufferUsageFlags) -> Buffer {
        let b = self.gpu.buffer(bytes.len() as u64, usage | vk::BufferUsageFlags::TRANSFER_DST, gpu::DEVICE);
        if !bytes.is_empty() {
            let (src, offset) = put_bytes(&mut self.gpu, cb, bytes);
            let region = [vk::BufferCopy { src_offset: offset, dst_offset: 0, size: bytes.len() as u64 }];
            unsafe { self.gpu.v.device.cmd_copy_buffer(*cb, src, b.buffer, &region) };
        }
        b
    }

    // gpu_renderer.cpp make_texture: RGBA8, its BlendU, the sampler [linear][wrap]
    fn make_texture(&mut self, cb: &mut vk::CommandBuffer, w: u32, h: u32, rgba: &[u8], blend: &[f32; 12], linear: u32, wrap: u32) -> vk::DescriptorSet {
        let image = self.gpu.image(w, h, vk::Format::R8G8B8A8_UNORM, vk::ImageUsageFlags::SAMPLED | vk::ImageUsageFlags::TRANSFER_DST);
        to_general(&self.gpu.v.device, *cb, &image);
        let (src, offset) = put_bytes(&mut self.gpu, cb, rgba);
        let region = [vk::BufferImageCopy {
            buffer_offset: offset,
            buffer_row_length: 0,
            buffer_image_height: 0,
            image_subresource: vk::ImageSubresourceLayers { aspect_mask: vk::ImageAspectFlags::COLOR, mip_level: 0, base_array_layer: 0, layer_count: 1 },
            image_offset: vk::Offset3D::default(),
            image_extent: vk::Extent3D { width: w, height: h, depth: 1 },
        }];
        unsafe { self.gpu.v.device.cmd_copy_buffer_to_image(*cb, src, image.image, vk::ImageLayout::GENERAL, &region) };
        let bytes = unsafe { std::slice::from_raw_parts(blend.as_ptr() as *const u8, 48) };
        let ub = self.upload_buffer(cb, bytes, vk::BufferUsageFlags::UNIFORM_BUFFER);
        let set = self.lasting_set(self.pipes.texture_layout);
        let img = [vk::DescriptorImageInfo { sampler: vk::Sampler::null(), image_view: image.view, image_layout: vk::ImageLayout::GENERAL }];
        let samp = [vk::DescriptorImageInfo {
            sampler: self.pipes.samplers[(linear != 0) as usize][(wrap & 3) as usize],
            image_view: vk::ImageView::null(),
            image_layout: vk::ImageLayout::UNDEFINED,
        }];
        let buf = [vk::DescriptorBufferInfo { buffer: ub.buffer, offset: 0, range: 48 }];
        let w_ = [
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(0).descriptor_type(vk::DescriptorType::SAMPLED_IMAGE).image_info(&img),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(1).descriptor_type(vk::DescriptorType::SAMPLER).image_info(&samp),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(2).descriptor_type(vk::DescriptorType::UNIFORM_BUFFER).buffer_info(&buf),
        ];
        unsafe { self.gpu.v.device.update_descriptor_sets(&w_, &[]) };
        set
    }

    fn make_slot(&mut self) -> Slot {
        let host = |g: &mut Gpu, size: u64, usage: vk::BufferUsageFlags| g.buffer(size, usage, HOST);
        let sizes = [
            vk::DescriptorPoolSize { ty: vk::DescriptorType::SAMPLED_IMAGE, descriptor_count: 512 },
            vk::DescriptorPoolSize { ty: vk::DescriptorType::UNIFORM_BUFFER, descriptor_count: 64 },
            vk::DescriptorPoolSize { ty: vk::DescriptorType::UNIFORM_BUFFER_DYNAMIC, descriptor_count: 512 },
            vk::DescriptorPoolSize { ty: vk::DescriptorType::STORAGE_BUFFER, descriptor_count: 512 },
        ];
        let ci = vk::DescriptorPoolCreateInfo::default().max_sets(512).pool_sizes(&sizes);
        let pool = unsafe { self.gpu.v.device.create_descriptor_pool(&ci, None) }.expect("vkCreateDescriptorPool");
        Slot {
            serial: 0,
            uniforms: host(&mut self.gpu, 1 << 20, vk::BufferUsageFlags::UNIFORM_BUFFER),
            records: host(&mut self.gpu, 1 << 20, vk::BufferUsageFlags::STORAGE_BUFFER),
            bones: host(&mut self.gpu, 1 << 16, vk::BufferUsageFlags::STORAGE_BUFFER),
            polys: host(&mut self.gpu, 1 << 20, vk::BufferUsageFlags::VERTEX_BUFFER),
            fogs: host(&mut self.gpu, 64 * FOG_STRIDE, vk::BufferUsageFlags::UNIFORM_BUFFER),
            picture: Buffer { buffer: vk::Buffer::null(), size: 0, mapped: std::ptr::null_mut() },
            result: host(&mut self.gpu, 16, vk::BufferUsageFlags::STORAGE_BUFFER | vk::BufferUsageFlags::TRANSFER_DST),
            compare_params: host(&mut self.gpu, 16, vk::BufferUsageFlags::UNIFORM_BUFFER),
            pool,
            draw_set: vk::DescriptorSet::null(),
            compare: None,
        }
    }

    // a buffer of the slot grown to `bytes` (a new one: the slot is not in use) and the bytes written
    fn fill(gpu: &mut Gpu, b: &mut Buffer, bytes: &[u8], usage: vk::BufferUsageFlags) {
        if (bytes.len() as u64) > b.size {
            *b = gpu.buffer((bytes.len() as u64).next_power_of_two(), usage, HOST);
        }
        if !bytes.is_empty() {
            unsafe { std::ptr::copy_nonoverlapping(bytes.as_ptr(), b.mapped, bytes.len()) };
        }
    }

    fn ensure_surfaces(&mut self, cb: vk::CommandBuffer, list: &[NfsRenderSurface]) {
        for (i, s) in list.iter().enumerate() {
            if i >= self.surfaces.len() {
                self.surfaces.push(None);
            }
            let fits = matches!(&self.surfaces[i], Some(x) if x.image.width == s.width && x.image.height == s.height && x.depth == (s.depth != 0));
            if fits || s.retired != 0 {
                continue;
            }
            let depth = s.depth != 0;
            let (format, usage) = if depth {
                (vk::Format::D32_SFLOAT, vk::ImageUsageFlags::DEPTH_STENCIL_ATTACHMENT | vk::ImageUsageFlags::SAMPLED)
            } else {
                (vk::Format::R16G16B16A16_SFLOAT, vk::ImageUsageFlags::COLOR_ATTACHMENT | vk::ImageUsageFlags::SAMPLED)
            };
            let image = self.gpu.image(s.width, s.height, format, usage | vk::ImageUsageFlags::TRANSFER_DST);
            to_general(&self.gpu.v.device, cb, &image);
            // known contents (0) until the game draws it (the C++ surface starts as GS memory: such ticks are not compared)
            let range = [vk::ImageSubresourceRange { aspect_mask: gpu::aspect_of(format), base_mip_level: 0, level_count: 1, base_array_layer: 0, layer_count: 1 }];
            unsafe {
                if depth {
                    self.gpu.v.device.cmd_clear_depth_stencil_image(cb, image.image, vk::ImageLayout::GENERAL, &vk::ClearDepthStencilValue { depth: 0.0, stencil: 0 }, &range);
                } else {
                    self.gpu.v.device.cmd_clear_color_image(cb, image.image, vk::ImageLayout::GENERAL, &vk::ClearColorValue { float32: [0.0; 4] }, &range);
                }
            }
            let mut samples = [vk::DescriptorSet::null(); 2];
            if !depth {
                samples[0] = self.surface_set(image.view, self.pipes.samplers[1][3]);  // clamp
                samples[1] = self.surface_set(image.view, self.pipes.samplers[1][0]);  // repeat (env maps)
            }
            self.surfaces[i] = Some(Surface { image, depth, samples });
        }
    }

    fn surface(&self, i: i32) -> Option<&Surface> {
        if i < 0 {
            None
        } else {
            self.surfaces.get(i as usize).and_then(|s| s.as_ref())
        }
    }

    fn transient_set(&self, slot: usize, layout: vk::DescriptorSetLayout) -> vk::DescriptorSet {
        let layouts = [layout];
        let ai = vk::DescriptorSetAllocateInfo::default().descriptor_pool(self.slots[slot].pool).set_layouts(&layouts);
        unsafe { self.gpu.v.device.allocate_descriptor_sets(&ai) }.expect("vkAllocateDescriptorSets (tick)")[0]
    }

    fn read_results(&mut self) {
        for s in 0..SLOTS {
            if let Some((serial, tick, _words)) = self.slots[s].compare {
                if serial > self.gpu.completed() {
                    continue;
                }
                let words = unsafe { std::slice::from_raw_parts(self.slots[s].result.mapped as *const u32, 2) };
                let differ = words[0] as u64;
                self.stats.compared += 1;
                if differ == 0 {
                    self.stats.identical += 1;
                } else {
                    self.stats.differ += 1;
                    if differ > self.stats.worst {
                        self.stats.worst = differ;
                        self.stats.worst_tick = tick;
                    }
                }
                self.slots[s].compare = None;
            }
        }
    }

    fn tick(&mut self, t: &NfsRenderTick) {
        let ops = unsafe { slice(t.ops, t.op_count) };
        let parts = unsafe { slice(t.parts, t.part_count) };
        self.submit_held();
        self.read_results();
        // the slot: its last submit (and its comparison) done
        let s = self.next;
        self.next = (self.next + 1) % SLOTS;
        if self.slots[s].serial > self.gpu.completed() {
            self.gpu.wait(self.slots[s].serial);
        }
        if let Some((serial, ..)) = self.slots[s].compare {
            if serial != 0 && serial > self.gpu.completed() {
                self.gpu.wait(serial);
            }
            self.read_results();
            self.slots[s].compare = None;
        }
        unsafe { self.gpu.v.device.reset_descriptor_pool(self.slots[s].pool, vk::DescriptorPoolResetFlags::empty()) }.expect("vkResetDescriptorPool");
        let mut cb = self.gpu.begin();
        // new meshes and textures (B3: once per id)
        for m in unsafe { slice(t.meshes, t.mesh_count) } {
            let vb = unsafe { std::slice::from_raw_parts(m.vertices as *const u8, m.vertex_bytes as usize) };
            let ib = unsafe { std::slice::from_raw_parts(m.indices as *const u8, m.index_bytes as usize) };
            let vertices = self.upload_buffer(&mut cb, vb, vk::BufferUsageFlags::VERTEX_BUFFER);
            let indices = self.upload_buffer(&mut cb, ib, vk::BufferUsageFlags::INDEX_BUFFER);
            self.meshes.insert(m.id, MeshGpu { vertices, indices });
            self.stats.new_meshes += 1;
        }
        for x in unsafe { slice(t.textures, t.texture_count) } {
            let rgba = unsafe { std::slice::from_raw_parts(x.rgba, x.width as usize * x.height as usize * 4) };
            let set = self.make_texture(&mut cb, x.width, x.height, rgba, &x.blend, x.linear, x.wrap);
            self.textures.insert(x.id, set);
            self.stats.new_textures += 1;
        }
        // NFS_RENDER_SYNC_UPLOADS=1 (a test): this tick's uploads finished before anything draws
        static SYNC: OnceLock<bool> = OnceLock::new();
        if *SYNC.get_or_init(|| std::env::var("NFS_RENDER_SYNC_UPLOADS").is_ok_and(|v| v == "1")) && (t.mesh_count > 0 || t.texture_count > 0) {
            let serial = self.gpu.submit(cb);
            self.gpu.wait(serial);
            cb = self.gpu.begin();
        }
        self.ensure_surfaces(cb, unsafe { slice(t.surfaces, t.surface_count) });
        // the tick's arrays into the slot's buffers; the read-out's DisplayParams write the picture from word 0
        let mut fogs = unsafe { slice(t.fogs, t.fog_bytes) }.to_vec();
        for op in ops.iter().filter(|o| o.kind == K_DISPLAY) {
            let at = op.fog as usize + 24;
            if at + 4 <= fogs.len() {
                fogs[at..at + 4].copy_from_slice(&0u32.to_ne_bytes());
            }
        }
        {
            let g = &mut self.gpu;
            let sl = &mut self.slots[s];
            Self::fill(g, &mut sl.uniforms, unsafe { slice(t.uniforms, t.uniform_bytes) }, vk::BufferUsageFlags::UNIFORM_BUFFER);
            Self::fill(g, &mut sl.records, unsafe { slice(t.part_records, (t.part_record_count as u64 * PART_SIZE) as u32) }, vk::BufferUsageFlags::STORAGE_BUFFER);
            let bones = unsafe { std::slice::from_raw_parts(t.bones as *const u8, if t.bones.is_null() { 0 } else { t.bone_count as usize * 64 }) };
            Self::fill(g, &mut sl.bones, if bones.is_empty() { &[0u8; 64] } else { bones }, vk::BufferUsageFlags::STORAGE_BUFFER);
            let polys = unsafe { std::slice::from_raw_parts(t.poly_vertices as *const u8, if t.poly_vertices.is_null() { 0 } else { t.poly_vertex_count as usize * 36 }) };
            Self::fill(g, &mut sl.polys, polys, vk::BufferUsageFlags::VERTEX_BUFFER);
            Self::fill(g, &mut sl.fogs, &fogs, vk::BufferUsageFlags::UNIFORM_BUFFER);
            let picture = t.picture_width as u64 * t.picture_height as u64 * 4;
            if picture > sl.picture.size {
                sl.picture = g.buffer(picture, vk::BufferUsageFlags::STORAGE_BUFFER | vk::BufferUsageFlags::TRANSFER_SRC, gpu::DEVICE);
            }
        }
        // set 0 of the surface draws: DrawU (dynamic offset per draw), Part records, bones
        let draw_set = self.transient_set(s, self.pipes.draw_layout);
        {
            let sl = &self.slots[s];
            let u = [vk::DescriptorBufferInfo { buffer: sl.uniforms.buffer, offset: 0, range: DRAW_UNIFORM_SIZE }];
            let p = [vk::DescriptorBufferInfo { buffer: sl.records.buffer, offset: 0, range: vk::WHOLE_SIZE }];
            let b = [vk::DescriptorBufferInfo { buffer: sl.bones.buffer, offset: 0, range: vk::WHOLE_SIZE }];
            let w = [
                vk::WriteDescriptorSet::default().dst_set(draw_set).dst_binding(0).descriptor_type(vk::DescriptorType::UNIFORM_BUFFER_DYNAMIC).buffer_info(&u),
                vk::WriteDescriptorSet::default().dst_set(draw_set).dst_binding(1).descriptor_type(vk::DescriptorType::STORAGE_BUFFER).buffer_info(&p),
                vk::WriteDescriptorSet::default().dst_set(draw_set).dst_binding(4).descriptor_type(vk::DescriptorType::STORAGE_BUFFER).buffer_info(&b),
            ];
            unsafe { self.gpu.v.device.update_descriptor_sets(&w, &[]) };
        }
        self.slots[s].draw_set = draw_set;
        let empty_set = self.transient_set(s, self.pipes.empty_layout);
        full_barrier(&self.gpu.v.device, cb);  // uploads before use
        let mut bad = 0u64;
        let mut i = 0;
        while i < ops.len() {
            let op = &ops[i];
            match op.kind {
                K_DRAW => {
                    let mut j = i + 1;
                    while j < ops.len() && ops[j].kind == K_DRAW && ops[j].color == op.color && ops[j].zbuf == op.zbuf {
                        j += 1;
                    }
                    bad += self.draw_pass(cb, s, &ops[i..j], parts, empty_set);
                    i = j;
                }
                K_FOG => {
                    bad += self.fog_pass(cb, s, op);
                    i += 1;
                }
                K_DISPLAY => {
                    bad += self.display(cb, s, op, t.picture_width, t.picture_height);
                    i += 1;
                }
                K_RELOAD => {
                    // GS memory as the C++ reload read it (copied right before it), else as it is now
                    let vram = <vk::Buffer as vk::Handle>::from_raw(if op.source.is_null() { t.vram } else { op.source } as u64);
                    let tables = <vk::Buffer as vk::Handle>::from_raw(t.tables as u64);
                    bad += self.reload(cb, s, op, vram, tables, empty_set);
                    i += 1;
                }
                _ => i += 1,  // reloads / resolves / merge path: GS memory (the tick is not comparable when it had them)
            }
        }
        // the comparison, in this tick's own commands: they are submitted with the next tick's call, after the GS
        // backend's batch of this tick (with the C++ picture's copy) went to the queue
        if t.comparable != 0 && !t.cpp_picture.is_null() && bad == 0 {
            self.record_compare(cb, s, t.cpp_picture, t.tick, t.picture_width as u64 * t.picture_height as u64);
        } else {
            self.stats.skipped += 1;
        }
        let (dir, ticks) = dump_settings();
        if !dir.is_empty() && !t.cpp_picture.is_null() && ticks.iter().any(|&(a, b)| t.tick >= a && t.tick <= b) {
            let bytes = t.picture_width as u64 * t.picture_height as u64 * 4;
            let host = self.gpu.buffer(2 * bytes, vk::BufferUsageFlags::TRANSFER_DST, HOST);
            let cpp = <vk::Buffer as vk::Handle>::from_raw(t.cpp_picture as u64);
            let d = &self.gpu.v.device;
            full_barrier(d, cb);
            unsafe {
                d.cmd_copy_buffer(cb, self.slots[s].picture.buffer, host.buffer, &[vk::BufferCopy { src_offset: 0, dst_offset: 0, size: bytes }]);
                d.cmd_copy_buffer(cb, cpp, host.buffer, &[vk::BufferCopy { src_offset: 0, dst_offset: bytes, size: bytes }]);
            }
            self.dump = Some(Dump { tick: t.tick, width: t.picture_width, height: t.picture_height, host });
        }
        self.held = Some((cb, s));
        self.stats.bad += bad;
        self.stats.rendered += 1;
    }

    // the previous tick's commands to the queue (now: after the GS backend's batch of that tick); its comparison's serial
    fn submit_held(&mut self) {
        if let Some((cb, slot)) = self.held.take() {
            let serial = self.gpu.submit(cb);
            if let Some(dump) = self.dump.take() {
                self.gpu.wait(serial);
                dump.write(&dump_settings().0);
            }
            self.slots[slot].serial = serial;
            if let Some((0, tick, words)) = self.slots[slot].compare {
                self.slots[slot].compare = Some((serial, tick, words));
            }
        }
    }

    fn record_compare(&mut self, cb: vk::CommandBuffer, slot: usize, cpp: *mut std::ffi::c_void, tick: u64, words: u64) {
        let d = &self.gpu.v.device;
        let sl = &self.slots[slot];
        if sl.picture.size < words * 4 {
            return;
        }
        unsafe {
            let p = sl.compare_params.mapped as *mut u32;
            *p = words as u32;
            *p.add(1) = 0;
            d.cmd_fill_buffer(cb, sl.result.buffer, 0, 4, 0);
            d.cmd_fill_buffer(cb, sl.result.buffer, 4, 4, u32::MAX);
        }
        full_barrier(d, cb);
        let set = self.transient_set(slot, self.pipes.compare_layout);
        let sl = &self.slots[slot];
        let a = [vk::DescriptorBufferInfo { buffer: sl.picture.buffer, offset: 0, range: words * 4 }];
        let b = [vk::DescriptorBufferInfo { buffer: <vk::Buffer as vk::Handle>::from_raw(cpp as u64), offset: 0, range: words * 4 }];
        let r = [vk::DescriptorBufferInfo { buffer: sl.result.buffer, offset: 0, range: 16 }];
        let p = [vk::DescriptorBufferInfo { buffer: sl.compare_params.buffer, offset: 0, range: 16 }];
        let w = [
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(0).descriptor_type(vk::DescriptorType::STORAGE_BUFFER).buffer_info(&a),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(1).descriptor_type(vk::DescriptorType::STORAGE_BUFFER).buffer_info(&b),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(2).descriptor_type(vk::DescriptorType::STORAGE_BUFFER).buffer_info(&r),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(3).descriptor_type(vk::DescriptorType::UNIFORM_BUFFER).buffer_info(&p),
        ];
        unsafe {
            d.update_descriptor_sets(&w, &[]);
            d.cmd_bind_pipeline(cb, vk::PipelineBindPoint::COMPUTE, self.pipes.compare);
            d.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::COMPUTE, self.pipes.compare_pl, 0, &[set], &[]);
            d.cmd_dispatch(cb, ((words + 63) / 64) as u32, 1, 1);
        }
        full_barrier(d, cb);
        self.slots[slot].compare = Some((0, tick, words));  // its serial filled in at the submit
    }

    fn begin_rendering(&self, cb: vk::CommandBuffer, color: Option<&Surface>, depth: Option<&Surface>) {
        let ca: Vec<vk::RenderingAttachmentInfo> = color
            .map(|c| {
                vk::RenderingAttachmentInfo::default()
                    .image_view(c.image.view)
                    .image_layout(vk::ImageLayout::GENERAL)
                    .load_op(vk::AttachmentLoadOp::LOAD)
                    .store_op(vk::AttachmentStoreOp::STORE)
            })
            .into_iter()
            .collect();
        let da = depth.map(|z| {
            vk::RenderingAttachmentInfo::default()
                .image_view(z.image.view)
                .image_layout(vk::ImageLayout::GENERAL)
                .load_op(vk::AttachmentLoadOp::LOAD)
                .store_op(vk::AttachmentStoreOp::STORE)
        });
        let size = color.or(depth).unwrap();
        let (w, h) = (size.image.width, size.image.height);
        let mut ri = vk::RenderingInfo::default()
            .render_area(vk::Rect2D { offset: vk::Offset2D { x: 0, y: 0 }, extent: vk::Extent2D { width: w, height: h } })
            .layer_count(1)
            .color_attachments(&ca);
        if let Some(da) = da.as_ref() {
            ri = ri.depth_attachment(da);
        }
        let d = &self.gpu.v.device;
        unsafe {
            d.cmd_begin_rendering(cb, &ri);
            // y flipped (WebGPU's clip space is y up), as the backend's set_viewport
            let v = [vk::Viewport { x: 0.0, y: h as f32, width: w as f32, height: -(h as f32), min_depth: 0.0, max_depth: 1.0 }];
            d.cmd_set_viewport(cb, 0, &v);
        }
    }

    fn scissor(&self, cb: vk::CommandBuffer, s: &[u32; 4]) {
        let r = [vk::Rect2D { offset: vk::Offset2D { x: s[0] as i32, y: s[1] as i32 }, extent: vk::Extent2D { width: s[2], height: s[3] } }];
        unsafe { self.gpu.v.device.cmd_set_scissor(cb, 0, &r) };
    }

    // consecutive draws into one colour + Z surface pair: one rendering pass (encode_surface_group / record_surface_draws)
    fn draw_pass(&mut self, cb: vk::CommandBuffer, s: usize, ops: &[NfsRenderOp], parts: &[NfsRenderPart], empty_set: vk::DescriptorSet) -> u64 {
        let first = &ops[0];
        let (Some(color), Some(zbuf)) = (self.surface(first.color), self.surface(first.zbuf)) else { return 1 };
        if color.image.width != zbuf.image.width || color.image.height != zbuf.image.height {
            return 0;  // (attachments_match: the C++ renderer drops such a pass too)
        }
        let pipelines: Vec<vk::Pipeline> = ops.iter().map(|o| self.pipes.surface(&self.gpu, o.pipe)).collect();
        let d = &self.gpu.v.device;
        full_barrier(d, cb);
        let (color, zbuf) = (self.surface(first.color).unwrap(), self.surface(first.zbuf).unwrap());
        self.begin_rendering(cb, Some(color), Some(zbuf));
        let mut bad = 0;
        let mut bound = vk::Pipeline::null();
        let sl = &self.slots[s];
        unsafe {
            d.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::GRAPHICS, self.pipes.surface_pl, 2, &[empty_set], &[]);
        }
        for (k, op) in ops.iter().enumerate() {
            if pipelines[k] != bound {
                unsafe { d.cmd_bind_pipeline(cb, vk::PipelineBindPoint::GRAPHICS, pipelines[k]) };
                bound = pipelines[k];
            }
            self.scissor(cb, &op.scissor);
            let sample = match self.surface(op.tex_surface) {
                Some(x) if !x.depth => x.samples[(op.env != 0) as usize],
                Some(_) => self.dummy_sample,
                None => self.dummy_sample,
            };
            let (vb, ib) = if op.mesh == 0 {
                (sl.polys.buffer, self.poly_indices.buffer)
            } else {
                match self.meshes.get(&op.mesh) {
                    Some(m) => (m.vertices.buffer, m.indices.buffer),
                    None => {
                        bad += 1;
                        continue;
                    }
                }
            };
            unsafe {
                d.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::GRAPHICS, self.pipes.surface_pl, 3, &[sample], &[]);
                d.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::GRAPHICS, self.pipes.surface_pl, 0, &[sl.draw_set], &[op.uniform]);
                d.cmd_bind_vertex_buffers(cb, 0, &[vb], &[0]);
                d.cmd_bind_index_buffer(cb, ib, 0, vk::IndexType::UINT16);
            }
            let range = op.part_begin as usize..(op.part_begin + op.part_count) as usize;
            for (n, p) in parts.get(range).unwrap_or(&[]).iter().enumerate() {
                let tex = if p.texture == 0 {
                    self.white
                } else {
                    match self.textures.get(&p.texture) {
                        Some(&t) => t,
                        None => {
                            bad += 1;
                            continue;
                        }
                    }
                };
                unsafe {
                    d.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::GRAPHICS, self.pipes.surface_pl, 1, &[tex], &[]);
                    d.cmd_draw_indexed(cb, p.index_count, 1, p.first_index, p.base_vertex, op.first_part + n as u32);
                }
            }
        }
        unsafe { d.cmd_end_rendering(cb) };
        bad
    }

    // a reload of a surface from GS memory (encode_op op 0): a full-screen triangle scissored to the stale rows
    fn reload(&mut self, cb: vk::CommandBuffer, s: usize, op: &NfsRenderOp, vram: vk::Buffer, tables: vk::Buffer, empty_set: vk::DescriptorSet) -> u64 {
        let Some(sf) = self.surface(op.surface) else { return 1 };
        if vram == vk::Buffer::null() || tables == vk::Buffer::null() {
            return 1;
        }
        let depth = sf.depth;
        let set = self.transient_set(s, self.pipes.vram_layout);
        let v = [vk::DescriptorBufferInfo { buffer: vram, offset: 0, range: vk::WHOLE_SIZE }];
        let t = [vk::DescriptorBufferInfo { buffer: tables, offset: 0, range: vk::WHOLE_SIZE }];
        let w = [
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(0).descriptor_type(vk::DescriptorType::STORAGE_BUFFER).buffer_info(&v),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(1).descriptor_type(vk::DescriptorType::STORAGE_BUFFER).buffer_info(&t),
        ];
        let d = &self.gpu.v.device;
        unsafe { d.update_descriptor_sets(&w, &[]) };
        full_barrier(d, cb);
        let sf = self.surface(op.surface).unwrap();
        if depth {
            self.begin_rendering(cb, None, Some(sf));
        } else {
            self.begin_rendering(cb, Some(sf), None);
        }
        self.scissor(cb, &op.scissor);
        unsafe {
            d.cmd_bind_pipeline(cb, vk::PipelineBindPoint::GRAPHICS, if depth { self.pipes.reload_depth } else { self.pipes.reload_color });
            d.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::GRAPHICS, self.pipes.reload_pl, 0, &[self.slots[s].draw_set], &[op.uniform]);
            d.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::GRAPHICS, self.pipes.reload_pl, 1, &[empty_set], &[]);
            d.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::GRAPHICS, self.pipes.reload_pl, 2, &[set], &[]);
            d.cmd_draw(cb, 3, 1, 0, 0);
            d.cmd_end_rendering(cb);
        }
        0
    }

    // a fog or clear pass on surfaces (encode_surface_fog)
    fn fog_pass(&mut self, cb: vk::CommandBuffer, s: usize, op: &NfsRenderOp) -> u64 {
        let fog = (op.pipe >> 12) & 1 != 0;
        let (Some(color), Some(zbuf)) = (self.surface(op.color), self.surface(op.zbuf)) else { return 1 };
        if color.image.width != zbuf.image.width || color.image.height != zbuf.image.height {
            return 0;
        }
        let pipeline = self.pipes.fogs(&self.gpu, op.pipe);
        let set = self.transient_set(s, self.pipes.fogs_layout);
        let depth_view = if fog { self.surface(op.zbuf).unwrap().image.view } else { self.dummy_depth.view };
        let sl = &self.slots[s];
        let f = [vk::DescriptorBufferInfo { buffer: sl.fogs.buffer, offset: 0, range: FOG_STRIDE }];
        let img = [vk::DescriptorImageInfo { sampler: vk::Sampler::null(), image_view: depth_view, image_layout: vk::ImageLayout::GENERAL }];
        let w = [
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(2).descriptor_type(vk::DescriptorType::UNIFORM_BUFFER_DYNAMIC).buffer_info(&f),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(3).descriptor_type(vk::DescriptorType::SAMPLED_IMAGE).image_info(&img),
        ];
        let d = &self.gpu.v.device;
        unsafe { d.update_descriptor_sets(&w, &[]) };
        full_barrier(d, cb);
        let (color, zbuf) = (self.surface(op.color).unwrap(), self.surface(op.zbuf).unwrap());
        self.begin_rendering(cb, Some(color), if fog { None } else { Some(zbuf) });  // fog reads the depth image instead
        unsafe {
            d.cmd_bind_pipeline(cb, vk::PipelineBindPoint::GRAPHICS, pipeline);
        }
        self.scissor(cb, &op.scissor);
        unsafe {
            d.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::GRAPHICS, self.pipes.fogs_pl, 0, &[set], &[op.fog]);
            d.cmd_draw(cb, 3, 1, 0, 0);
            d.cmd_end_rendering(cb);
        }
        0
    }

    // the display read-out (encode_op op 2) into the slot's picture, from word 0
    fn display(&mut self, cb: vk::CommandBuffer, s: usize, op: &NfsRenderOp, w: u32, h: u32) -> u64 {
        let Some(surface) = self.surface(op.surface) else { return 1 };
        let view = surface.image.view;
        let set = self.transient_set(s, self.pipes.display_layout);
        let sl = &self.slots[s];
        let img = [vk::DescriptorImageInfo { sampler: vk::Sampler::null(), image_view: view, image_layout: vk::ImageLayout::GENERAL }];
        let f = [vk::DescriptorBufferInfo { buffer: sl.fogs.buffer, offset: 0, range: 32 }];
        let p = [vk::DescriptorBufferInfo { buffer: sl.picture.buffer, offset: 0, range: vk::WHOLE_SIZE }];
        let wr = [
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(8).descriptor_type(vk::DescriptorType::SAMPLED_IMAGE).image_info(&img),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(10).descriptor_type(vk::DescriptorType::UNIFORM_BUFFER_DYNAMIC).buffer_info(&f),
            vk::WriteDescriptorSet::default().dst_set(set).dst_binding(11).descriptor_type(vk::DescriptorType::STORAGE_BUFFER).buffer_info(&p),
        ];
        let d = &self.gpu.v.device;
        unsafe {
            d.update_descriptor_sets(&wr, &[]);
        }
        full_barrier(d, cb);
        unsafe {
            d.cmd_bind_pipeline(cb, vk::PipelineBindPoint::COMPUTE, self.pipes.display);
            d.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::COMPUTE, self.pipes.display_pl, 0, &[set], &[op.fog]);
            d.cmd_dispatch(cb, (w + 7) / 8, (h + 7) / 8, 1);
        }
        0
    }
}

#[no_mangle]
pub extern "C" fn nfs_render_init(init: *const NfsRenderInit) {
    let init = unsafe { &*init };
    let mut r = renderer().lock().unwrap();
    *r = Some(Renderer::new(init));
    eprintln!("[render] the Rust renderer (H43, NFS_RENDERER=both): GS scale {}, surface scale {} x {}; comparing every tick with the C++ picture",
              init.scale, init.surface_scale_x, init.surface_scale_y);
}

#[no_mangle]
pub extern "C" fn nfs_render_tick(tick: *const NfsRenderTick) {
    let t = unsafe { &*tick };
    let mut guard = renderer().lock().unwrap();
    let Some(r) = guard.as_mut() else { return };
    r.stats.ticks += 1;
    r.tick(t);
    let now = Instant::now();
    let since = *r.stats.since.get_or_insert(now);
    if now.duration_since(since).as_secs_f64() >= 1.0 {
        let s = &r.stats;
        eprintln!(
            "[render] frame {}: {} ticks rendered; compared {}: {} identical, {} differ (worst {} words at tick {}); {} not comparable; {} bad references; \
             new {} meshes, {} textures (held {}, {})",
            t.tick, s.rendered, s.compared, s.identical, s.differ, s.worst, s.worst_tick, s.skipped, s.bad, s.new_meshes, s.new_textures, r.meshes.len(),
            r.textures.len()
        );
        r.stats = Stats { since: Some(now), ..Stats::default() };
    }
}

unsafe fn slice<'a, T>(p: *const T, n: u32) -> &'a [T] {
    if p.is_null() || n == 0 {
        &[]
    } else {
        std::slice::from_raw_parts(p, n as usize)
    }
}

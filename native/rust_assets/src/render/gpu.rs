// H43 step 2: the Rust renderer's Vulkan layer on the runtime's device (present.rs's vk(): ash on the runtime's
// vkGetInstanceProcAddr). Memory in blocks per memory type, handed out in order (nothing is freed yet: meshes and textures
// stay for the run, as the C++ renderer's caches mostly do; eviction comes later), buffers and images bound into them, a
// host-visible staging ring for uploads, command buffers recycled by the runtime's timeline. Every submit goes through the
// runtime (ps2vk_submit: its queue lock and timeline).

use crate::present::{ps2vk_completed, ps2vk_submit, ps2vk_wait_serial, vk as device_tables, Vk};
use ash::vk;
use std::collections::VecDeque;

pub struct Gpu {
    pub v: &'static Vk,
    memory: vk::PhysicalDeviceMemoryProperties,
    blocks: Vec<Block>,
    pool: vk::CommandPool,
    in_flight: VecDeque<(u64, vk::CommandBuffer)>,
    pub staging: Staging,
}

struct Block {
    type_index: u32,
    memory: vk::DeviceMemory,
    size: u64,
    used: u64,
    mapped: *mut u8,
}

pub struct Memory {
    pub memory: vk::DeviceMemory,
    pub offset: u64,
    pub mapped: *mut u8,  // host-visible memory: its bytes (null otherwise)
}

#[derive(Clone, Copy)]
pub struct Buffer {
    pub buffer: vk::Buffer,
    pub size: u64,
    pub mapped: *mut u8,
}

#[derive(Clone, Copy)]
pub struct Image {
    pub image: vk::Image,
    pub view: vk::ImageView,
    pub width: u32,
    pub height: u32,
    pub format: vk::Format,
}

// SAFETY: plain handles and pointers into mapped device memory that lives for the whole run; used under the renderer's lock
unsafe impl Send for Gpu {}
unsafe impl Send for Buffer {}

const BLOCK: u64 = 64 << 20;

pub const DEVICE: vk::MemoryPropertyFlags = vk::MemoryPropertyFlags::DEVICE_LOCAL;
pub const HOST: vk::MemoryPropertyFlags = vk::MemoryPropertyFlags::from_raw(
    vk::MemoryPropertyFlags::HOST_VISIBLE.as_raw() | vk::MemoryPropertyFlags::HOST_COHERENT.as_raw(),
);

impl Gpu {
    pub fn new() -> Gpu {
        let v = device_tables();
        let memory = unsafe { v.instance.get_physical_device_memory_properties(v.physical_device) };
        let ci = vk::CommandPoolCreateInfo::default()
            .flags(vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER)
            .queue_family_index(v.queue_family);
        let pool = unsafe { v.device.create_command_pool(&ci, None) }.expect("vkCreateCommandPool");
        let mut gpu = Gpu { v, memory, blocks: Vec::new(), pool, in_flight: VecDeque::new(), staging: Staging::default() };
        gpu.staging = Staging::new(&mut gpu, 64 << 20);
        gpu
    }

    fn type_index(&self, bits: u32, want: vk::MemoryPropertyFlags) -> u32 {
        // the wanted properties; for host memory device-local too when there is such a type (resizable BAR)
        let fits = |i: u32, flags: vk::MemoryPropertyFlags| bits & (1 << i) != 0 && self.memory.memory_types[i as usize].property_flags.contains(flags);
        let n = self.memory.memory_type_count;
        if want == HOST {
            if let Some(i) = (0..n).find(|&i| fits(i, HOST | DEVICE)) {
                return i;
            }
        }
        (0..n).find(|&i| fits(i, want)).expect("no memory type for the renderer")
    }

    pub fn allocate(&mut self, req: vk::MemoryRequirements, want: vk::MemoryPropertyFlags) -> Memory {
        let type_index = self.type_index(req.memory_type_bits, want);
        let host = self.memory.memory_types[type_index as usize].property_flags.contains(vk::MemoryPropertyFlags::HOST_VISIBLE);
        let align = req.alignment.max(256);
        for b in self.blocks.iter_mut().filter(|b| b.type_index == type_index) {
            let at = (b.used + align - 1) / align * align;
            if at + req.size <= b.size {
                b.used = at + req.size;
                return Memory { memory: b.memory, offset: at, mapped: if b.mapped.is_null() { b.mapped } else { unsafe { b.mapped.add(at as usize) } } };
            }
        }
        let size = req.size.max(BLOCK);
        let ai = vk::MemoryAllocateInfo::default().allocation_size(size).memory_type_index(type_index);
        let memory = unsafe { self.v.device.allocate_memory(&ai, None) }.expect("vkAllocateMemory (renderer)");
        let mapped = if host {
            unsafe { self.v.device.map_memory(memory, 0, size, vk::MemoryMapFlags::empty()) }.expect("vkMapMemory") as *mut u8
        } else {
            std::ptr::null_mut()
        };
        self.blocks.push(Block { type_index, memory, size, used: req.size, mapped });
        Memory { memory, offset: 0, mapped }
    }

    pub fn buffer(&mut self, size: u64, usage: vk::BufferUsageFlags, want: vk::MemoryPropertyFlags) -> Buffer {
        let ci = vk::BufferCreateInfo::default().size(size.max(4)).usage(usage).sharing_mode(vk::SharingMode::EXCLUSIVE);
        let buffer = unsafe { self.v.device.create_buffer(&ci, None) }.expect("vkCreateBuffer (renderer)");
        let req = unsafe { self.v.device.get_buffer_memory_requirements(buffer) };
        let m = self.allocate(req, want);
        unsafe { self.v.device.bind_buffer_memory(buffer, m.memory, m.offset) }.expect("vkBindBufferMemory");
        Buffer { buffer, size, mapped: m.mapped }
    }

    pub fn image(&mut self, width: u32, height: u32, format: vk::Format, usage: vk::ImageUsageFlags) -> Image {
        let ci = vk::ImageCreateInfo::default()
            .image_type(vk::ImageType::TYPE_2D)
            .format(format)
            .extent(vk::Extent3D { width: width.max(1), height: height.max(1), depth: 1 })
            .mip_levels(1)
            .array_layers(1)
            .samples(vk::SampleCountFlags::TYPE_1)
            .tiling(vk::ImageTiling::OPTIMAL)
            .usage(usage)
            .sharing_mode(vk::SharingMode::EXCLUSIVE)
            .initial_layout(vk::ImageLayout::UNDEFINED);
        let image = unsafe { self.v.device.create_image(&ci, None) }.expect("vkCreateImage (renderer)");
        let req = unsafe { self.v.device.get_image_memory_requirements(image) };
        let m = self.allocate(req, DEVICE);
        unsafe { self.v.device.bind_image_memory(image, m.memory, m.offset) }.expect("vkBindImageMemory");
        let aspect = aspect_of(format);
        let vi = vk::ImageViewCreateInfo::default()
            .image(image)
            .view_type(vk::ImageViewType::TYPE_2D)
            .format(format)
            .subresource_range(vk::ImageSubresourceRange { aspect_mask: aspect, base_mip_level: 0, level_count: 1, base_array_layer: 0, layer_count: 1 });
        let view = unsafe { self.v.device.create_image_view(&vi, None) }.expect("vkCreateImageView (renderer)");
        Image { image, view, width, height, format }
    }

    /// A command buffer to record into (one whose submit is done, or a new one).
    pub fn begin(&mut self) -> vk::CommandBuffer {
        let d = &self.v.device;
        unsafe {
            let cb = match self.in_flight.front() {
                Some(&(serial, cb)) if serial <= ps2vk_completed() => {
                    self.in_flight.pop_front();
                    d.reset_command_buffer(cb, vk::CommandBufferResetFlags::empty()).expect("vkResetCommandBuffer");
                    cb
                }
                _ => {
                    let ai = vk::CommandBufferAllocateInfo::default().command_pool(self.pool).level(vk::CommandBufferLevel::PRIMARY).command_buffer_count(1);
                    d.allocate_command_buffers(&ai).expect("vkAllocateCommandBuffers")[0]
                }
            };
            d.begin_command_buffer(cb, &vk::CommandBufferBeginInfo::default().flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT))
                .expect("vkBeginCommandBuffer");
            cb
        }
    }

    /// Ends and submits cb on the runtime's queue; its timeline value.
    pub fn submit(&mut self, cb: vk::CommandBuffer) -> u64 {
        unsafe { self.v.device.end_command_buffer(cb) }.expect("vkEndCommandBuffer");
        let serial = unsafe { ps2vk_submit(&cb, 1, vk::Semaphore::null(), vk::PipelineStageFlags2::empty(), vk::Semaphore::null(), std::ptr::null(), 0) };
        self.in_flight.push_back((serial, cb));
        self.staging.submitted(serial);
        serial
    }

    pub fn completed(&self) -> u64 {
        unsafe { ps2vk_completed() }
    }

    pub fn wait(&self, serial: u64) {
        unsafe { ps2vk_wait_serial(serial) }
    }
}

pub fn aspect_of(format: vk::Format) -> vk::ImageAspectFlags {
    if format == vk::Format::D32_SFLOAT {
        vk::ImageAspectFlags::DEPTH
    } else {
        vk::ImageAspectFlags::COLOR
    }
}

/// Every earlier command's writes before every later command (between passes and dispatches: the simple, safe order).
pub fn full_barrier(d: &ash::Device, cb: vk::CommandBuffer) {
    let mb = [vk::MemoryBarrier2::default()
        .src_stage_mask(vk::PipelineStageFlags2::ALL_COMMANDS)
        .src_access_mask(vk::AccessFlags2::MEMORY_WRITE)
        .dst_stage_mask(vk::PipelineStageFlags2::ALL_COMMANDS)
        .dst_access_mask(vk::AccessFlags2::MEMORY_READ | vk::AccessFlags2::MEMORY_WRITE)];
    unsafe { d.cmd_pipeline_barrier2(cb, &vk::DependencyInfo::default().memory_barriers(&mb)) };
}

/// A new image into GENERAL (its only layout here).
pub fn to_general(d: &ash::Device, cb: vk::CommandBuffer, image: &Image) {
    let b = [vk::ImageMemoryBarrier2::default()
        .src_stage_mask(vk::PipelineStageFlags2::ALL_COMMANDS)
        .dst_stage_mask(vk::PipelineStageFlags2::ALL_COMMANDS)
        .dst_access_mask(vk::AccessFlags2::MEMORY_READ | vk::AccessFlags2::MEMORY_WRITE)
        .old_layout(vk::ImageLayout::UNDEFINED)
        .new_layout(vk::ImageLayout::GENERAL)
        .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
        .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
        .image(image.image)
        .subresource_range(vk::ImageSubresourceRange { aspect_mask: aspect_of(image.format), base_mip_level: 0, level_count: 1, base_array_layer: 0, layer_count: 1 })];
    unsafe { d.cmd_pipeline_barrier2(cb, &vk::DependencyInfo::default().image_memory_barriers(&b)) };
}

/// The upload ring: bytes for buffer / image copies, reused once the submit that read them is done.
#[derive(Default)]
pub struct Staging {
    buffer: vk::Buffer,
    mapped: usize,  // (*mut u8 as usize: Default)
    size: u64,
    head: u64,  // positions grow; the ring index is position % size
    tail: u64,  // everything before this is free
    pending: u64,  // the position up to which the next submit uses the ring
    marks: VecDeque<(u64, u64)>,  // (serial, position): free up to position once serial is done
}

impl Staging {
    fn new(gpu: &mut Gpu, size: u64) -> Staging {
        let b = gpu.buffer(size, vk::BufferUsageFlags::TRANSFER_SRC, HOST);
        Staging { buffer: b.buffer, mapped: b.mapped as usize, size, head: 0, tail: 0, pending: 0, marks: VecDeque::new() }
    }

    fn submitted(&mut self, serial: u64) {
        if self.pending != self.tail && self.marks.back().map_or(true, |m| m.1 != self.head) {
            self.marks.push_back((serial, self.head));
        }
    }

    /// Room for `bytes` (aligned to 16), its bytes copied in; (the staging buffer, the offset). Waits for older uploads to
    /// finish when the ring is full; None if bytes does not fit at all.
    pub fn put(&mut self, bytes: &[u8]) -> Option<(vk::Buffer, u64)> {
        let n = (bytes.len() as u64 + 15) / 16 * 16;
        if n > self.size {
            return None;
        }
        loop {
            while let Some(&(serial, pos)) = self.marks.front() {
                if serial > unsafe { ps2vk_completed() } {
                    break;
                }
                self.tail = pos;
                self.marks.pop_front();
            }
            let mut at = self.head;
            if at % self.size + n > self.size {
                at += self.size - at % self.size;  // to the ring's start
            }
            if at + n - self.tail <= self.size {
                let offset = at % self.size;
                unsafe { std::ptr::copy_nonoverlapping(bytes.as_ptr(), (self.mapped as *mut u8).add(offset as usize), bytes.len()) };
                self.head = at + n;
                self.pending = self.head;
                return Some((self.buffer, offset));
            }
            match self.marks.front() {
                Some(&(serial, _)) => unsafe { ps2vk_wait_serial(serial) },
                None => {
                    // everything put so far is in the command buffer being recorded: the caller must submit first
                    return None;
                }
            }
        }
    }
}

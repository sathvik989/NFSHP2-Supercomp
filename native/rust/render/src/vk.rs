// ash on the runtime's device (runtime/src/vk/webgpu_vk.cpp: ps2vk_handles and, for the objects the C++ renderer made
// through webgpu.h, the Vulkan handles behind them - "(H131 R1)" there).

use ash::vk;
use std::ffi::c_void;
use std::sync::OnceLock;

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
    // a chunk of a pass with secondary contents: begun and ended on the recording thread, run by the pass's thread
    pub fn ps2vk_parallel_pass_chunk(main: *mut c_void) -> *mut c_void;
    pub fn ps2vk_parallel_pass_chunk_end(chunk: *mut c_void);
    pub fn ps2vk_parallel_pass_execute(main: *mut c_void, chunks: *const *mut c_void, count: u32);
    pub fn ps2vk_chunk_cb(chunk: *mut c_void) -> vk::CommandBuffer;
    pub fn ps2vk_chunk_use(chunk: *mut c_void, object: *mut c_void);
    pub fn ps2vk_pipeline_handles(pipeline: *mut c_void, vk_pipeline: *mut vk::Pipeline, layout: *mut vk::PipelineLayout, sets: *mut u32);
    pub fn ps2vk_bind_group_set(group: *mut c_void) -> vk::DescriptorSet;
    pub fn ps2vk_buffer(buffer: *mut c_void) -> vk::Buffer;
}

pub struct Vk {
    pub device: ash::Device,
}

// SAFETY: function tables and handles of the runtime's device, valid for the whole process; Vulkan's rules on external
// synchronisation are kept by the callers (a command buffer is recorded by one thread)
unsafe impl Send for Vk {}
unsafe impl Sync for Vk {}

static VK: OnceLock<Vk> = OnceLock::new();

pub fn vk() -> &'static Vk {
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
        Vk { device: ash::Device::load(instance.fp_v1_0(), h.device) }
    })
}

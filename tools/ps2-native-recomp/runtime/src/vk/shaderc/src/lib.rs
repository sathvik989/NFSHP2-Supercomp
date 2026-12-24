//! WGSL -> SPIR-V for the Vulkan backend (runtime/src/vk): naga, the shader compiler inside wgpu, so the shaders are
//! translated exactly as the WebGPU backend translates them. Pipeline-overridable constants (`override SCALE` ...) are
//! resolved here, at pipeline creation, as wgpu does.

use std::ffi::{c_char, CStr};

/// Compiles `source` (NUL-terminated WGSL). `keys`/`values`: `count` override constants. `entry`: the entry point to
/// keep (NUL-terminated). On success returns a malloc'd SPIR-V word array (free with ps2_shaderc_free) and its length
/// in words; on failure returns null and writes a NUL-terminated message into `error` (up to `error_len` bytes).
#[no_mangle]
pub unsafe extern "C" fn ps2_shaderc_compile(
    source: *const c_char,
    keys: *const *const c_char,
    values: *const f64,
    count: usize,
    entry: *const c_char,
    stage: u32, // 0 vertex, 1 fragment, 2 compute
    robust: u32, // bit 0: the device has robustBufferAccess2, bit 1: robustImageAccess (bounds left to the driver, as wgpu)
    words: *mut usize,
    error: *mut c_char,
    error_len: usize,
) -> *mut u32 {
    let fail = |msg: String| {
        if !error.is_null() && error_len > 0 {
            let bytes = msg.as_bytes();
            let n = bytes.len().min(error_len - 1);
            std::ptr::copy_nonoverlapping(bytes.as_ptr(), error as *mut u8, n);
            *error.add(n) = 0;
        }
        std::ptr::null_mut()
    };
    let src = match CStr::from_ptr(source).to_str() {
        Ok(s) => s,
        Err(_) => return fail("source is not UTF-8".into()),
    };
    let entry = CStr::from_ptr(entry).to_string_lossy().into_owned();
    let module = match naga::front::wgsl::parse_str(src) {
        Ok(m) => m,
        Err(e) => return fail(e.emit_to_string(src)),
    };
    let mut validator = naga::valid::Validator::new(naga::valid::ValidationFlags::all(), naga::valid::Capabilities::all());
    let info = match validator.validate(&module) {
        Ok(i) => i,
        Err(e) => return fail(e.emit_to_string(src)),
    };
    let mut constants = naga::back::PipelineConstants::default();
    for i in 0..count {
        constants.insert(CStr::from_ptr(*keys.add(i)).to_string_lossy().into_owned(), *values.add(i));
    }
    let shader_stage = match stage {
        0 => naga::ShaderStage::Vertex,
        1 => naga::ShaderStage::Fragment,
        _ => naga::ShaderStage::Compute,
    };
    // keeps only the entry point, as wgpu does per pipeline
    let (module, info) = match naga::back::pipeline_constants::process_overrides(&module, &info, Some((shader_stage, entry.as_str())), &constants) {
        Ok(r) => r,
        Err(e) => return fail(format!("overrides: {e}")),
    };
    // wgpu-hal's Vulkan options (wgpu-hal 30 vulkan/adapter.rs naga_options), so the SPIR-V is what wgpu makes
    let mut options = naga::back::spv::Options::default();
    options.lang_version = (1, 3);  // wgpu asks 1.6 of a Vulkan 1.3 device; naga then decorates function-local structs, which spirv-val rejects from 1.4 on
    options.flags = naga::back::spv::WriterFlags::LABEL_VARYINGS | naga::back::spv::WriterFlags::FORCE_POINT_SIZE;
    options.bounds_check_policies = naga::proc::BoundsCheckPolicies {
        index: naga::proc::BoundsCheckPolicy::Restrict,
        buffer: if robust & 1 != 0 { naga::proc::BoundsCheckPolicy::Unchecked } else { naga::proc::BoundsCheckPolicy::Restrict },
        image_load: if robust & 2 != 0 { naga::proc::BoundsCheckPolicy::Unchecked } else { naga::proc::BoundsCheckPolicy::Restrict },
        binding_array: naga::proc::BoundsCheckPolicy::Unchecked,
    };
    options.zero_initialize_workgroup_memory = naga::back::spv::ZeroInitializeWorkgroupMemoryMode::Native;
    options.force_loop_bounding = true;
    let pipeline = naga::back::spv::PipelineOptions { shader_stage, entry_point: entry };
    let spv = match naga::back::spv::write_vec(&module, &info, &options, Some(&pipeline)) {
        Ok(v) => v,
        Err(e) => return fail(format!("spv: {e}")),
    };
    let out = libc_malloc(spv.len() * 4) as *mut u32;
    if out.is_null() {
        return fail("out of memory".into());
    }
    std::ptr::copy_nonoverlapping(spv.as_ptr(), out, spv.len());
    *words = spv.len();
    out
}

#[no_mangle]
pub unsafe extern "C" fn ps2_shaderc_free(words: *mut u32) {
    if !words.is_null() {
        libc_free(words as *mut std::ffi::c_void);
    }
}

extern "C" {
    #[link_name = "malloc"]
    fn libc_malloc(size: usize) -> *mut std::ffi::c_void;
    #[link_name = "free"]
    fn libc_free(p: *mut std::ffi::c_void);
}

// the translator's fingerprint (build.rs): part of the name of every SPIR-V file the runtime keeps on disk
#[no_mangle]
pub extern "C" fn ps2_shaderc_fingerprint() -> u64 {
    u64::from_str_radix(env!("PS2_SHADERC_FINGERPRINT"), 16).unwrap_or(0)
}

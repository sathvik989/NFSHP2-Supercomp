// H43 step 2: the Rust renderer's pipelines, made from the C++ renderer's keys (gpu_renderer.cpp surface_pipeline /
// fogs_pipeline, the display read-out) with the state our Vulkan backend gives the same WebGPU descriptors
// (webgpu_vk.cpp wgpuDeviceCreateRenderPipeline: fill, no culling, counter-clockwise front, no depth clamp, one sample,
// dynamic viewport / scissor / blend constants, dynamic rendering), and shaders from the same WGSL through the runtime's
// own compiler with its robustness bits (ps2_shaderc_compile, ps2vk_shader_robust): the same SPIR-V byte for byte.
// Descriptor sets: WGSL group N = set N (naga keeps them), the bindings as the C++ renderer's bind group layouts declare
// them (types as the backend maps them: dynamic uniforms, storage buffers, separate sampled images and samplers).

use super::gpu::Gpu;
use ash::vk;
use std::collections::HashMap;
use std::ffi::{c_char, CString};

extern "C" {
    fn ps2_shaderc_compile(source: *const c_char, keys: *const *const c_char, values: *const f64, count: usize, entry: *const c_char, stage: u32,
                           robust: u32, words: *mut usize, error: *mut c_char, error_len: usize) -> *mut u32;
    fn ps2_shaderc_free(words: *mut u32);
    fn ps2vk_shader_robust() -> u32;
}

pub const VERTEX_STRIDE: u32 = 36;  // solid_geometry.hpp Vertex
const NO_COLOR: u32 = 0x100;  // graphics(): no colour target at all (the depth reload)

pub struct Pipes {
    pub draw_layout: vk::DescriptorSetLayout,     // set 0 of surface draws: DrawU (dynamic), Part records, bones
    pub texture_layout: vk::DescriptorSetLayout,  // set 1: texture, sampler, BlendU
    pub empty_layout: vk::DescriptorSetLayout,    // set 2
    pub surf_layout: vk::DescriptorSetLayout,     // set 3: a surface sampled, its sampler
    pub fogs_layout: vk::DescriptorSetLayout,     // fog / clear passes: FogParams (dynamic), the depth image
    pub display_layout: vk::DescriptorSetLayout,  // the read-out: the surface, DisplayParams (dynamic), the picture
    pub compare_layout: vk::DescriptorSetLayout,  // the comparison: two pictures, the result
    pub vram_layout: vk::DescriptorSetLayout,     // set 2 of reloads: GS memory, its tables
    pub reload_pl: vk::PipelineLayout,
    pub reload_color: vk::Pipeline,
    pub reload_depth: vk::Pipeline,
    pub surface_pl: vk::PipelineLayout,
    pub fogs_pl: vk::PipelineLayout,
    pub display_pl: vk::PipelineLayout,
    pub compare_pl: vk::PipelineLayout,
    pub display: vk::Pipeline,
    pub compare: vk::Pipeline,
    pub samplers: [[vk::Sampler; 4]; 2],  // [linear][clamp S | clamp T << 1], as the C++ renderer's
    surface_wgsl: CString,
    surface: HashMap<u32, vk::Pipeline>,
    fogs: HashMap<u32, vk::Pipeline>,
    modules: HashMap<(bool, String, u32), vk::ShaderModule>,
}

// the comparison (the Rust renderer's own; not in the C++ renderer): words of two pictures that differ, counted
const COMPARE_WGSL: &str = r#"
@group(0) @binding(0) var<storage, read> a: array<u32>;
@group(0) @binding(1) var<storage, read> b: array<u32>;
@group(0) @binding(2) var<storage, read_write> result: array<atomic<u32>, 4>;  // differing words, first differing word, -, -
struct P { words: u32, width: u32, p0: u32, p1: u32 }
@group(0) @binding(3) var<uniform> p: P;
@compute @workgroup_size(64)
fn compare(@builtin(global_invocation_id) id: vec3<u32>) {
    let i = id.x;
    if (i >= p.words) { return; }
    if (a[i] != b[i]) {
        atomicAdd(&result[0], 1u);
        atomicMin(&result[1], i);
    }
}
"#;

fn binding(n: u32, ty: vk::DescriptorType, stages: vk::ShaderStageFlags) -> vk::DescriptorSetLayoutBinding<'static> {
    vk::DescriptorSetLayoutBinding::default().binding(n).descriptor_type(ty).descriptor_count(1).stage_flags(stages)
}

impl Pipes {
    pub fn new(gpu: &Gpu, surface_wgsl: &str, merge_wgsl: &str, scale: u32) -> Pipes {
        let d = &gpu.v.device;
        let vf = vk::ShaderStageFlags::VERTEX | vk::ShaderStageFlags::FRAGMENT;
        let (v, f, c) = (vk::ShaderStageFlags::VERTEX, vk::ShaderStageFlags::FRAGMENT, vk::ShaderStageFlags::COMPUTE);
        let layout = |b: &[vk::DescriptorSetLayoutBinding]| unsafe {
            d.create_descriptor_set_layout(&vk::DescriptorSetLayoutCreateInfo::default().bindings(b), None).expect("vkCreateDescriptorSetLayout")
        };
        use vk::DescriptorType as T;
        let draw_layout = layout(&[binding(0, T::UNIFORM_BUFFER_DYNAMIC, vf), binding(1, T::STORAGE_BUFFER, v), binding(4, T::STORAGE_BUFFER, v)]);
        let texture_layout = layout(&[binding(0, T::SAMPLED_IMAGE, f), binding(1, T::SAMPLER, f), binding(2, T::UNIFORM_BUFFER, f)]);
        let empty_layout = layout(&[]);
        let surf_layout = layout(&[binding(0, T::SAMPLED_IMAGE, f), binding(1, T::SAMPLER, f)]);
        let fogs_layout = layout(&[binding(2, T::UNIFORM_BUFFER_DYNAMIC, f), binding(3, T::SAMPLED_IMAGE, f)]);
        let display_layout = layout(&[binding(8, T::SAMPLED_IMAGE, c), binding(10, T::UNIFORM_BUFFER_DYNAMIC, c), binding(11, T::STORAGE_BUFFER, c)]);
        let compare_layout = layout(&[binding(0, T::STORAGE_BUFFER, c), binding(1, T::STORAGE_BUFFER, c), binding(2, T::STORAGE_BUFFER, c), binding(3, T::UNIFORM_BUFFER, c)]);
        let vram_layout = layout(&[binding(0, T::STORAGE_BUFFER, f), binding(1, T::STORAGE_BUFFER, f)]);
        let pl = |sets: &[vk::DescriptorSetLayout]| unsafe {
            d.create_pipeline_layout(&vk::PipelineLayoutCreateInfo::default().set_layouts(sets), None).expect("vkCreatePipelineLayout")
        };
        let surface_pl = pl(&[draw_layout, texture_layout, empty_layout, surf_layout]);
        let fogs_pl = pl(&[fogs_layout]);
        let display_pl = pl(&[display_layout]);
        let compare_pl = pl(&[compare_layout]);
        let reload_pl = pl(&[draw_layout, empty_layout, vram_layout]);
        let mut samplers = [[vk::Sampler::null(); 4]; 2];
        for linear in 0..2 {
            for wrap in 0..4u32 {
                // as wgpuDeviceCreateSampler makes the C++ renderer's: mipmaps nearest, LOD 0..32, no anisotropy / compare
                let address = |clamp: bool| if clamp { vk::SamplerAddressMode::CLAMP_TO_EDGE } else { vk::SamplerAddressMode::REPEAT };
                let filter = if linear == 1 { vk::Filter::LINEAR } else { vk::Filter::NEAREST };
                let si = vk::SamplerCreateInfo::default()
                    .mag_filter(filter)
                    .min_filter(filter)
                    .mipmap_mode(vk::SamplerMipmapMode::NEAREST)
                    .address_mode_u(address(wrap & 1 != 0))
                    .address_mode_v(address(wrap & 2 != 0))
                    .address_mode_w(vk::SamplerAddressMode::CLAMP_TO_EDGE)
                    .min_lod(0.0)
                    .max_lod(32.0);
                samplers[linear][wrap as usize] = unsafe { d.create_sampler(&si, None) }.expect("vkCreateSampler");
            }
        }
        let mut p = Pipes {
            draw_layout,
            texture_layout,
            empty_layout,
            surf_layout,
            fogs_layout,
            display_layout,
            compare_layout,
            vram_layout,
            reload_pl,
            reload_color: vk::Pipeline::null(),
            reload_depth: vk::Pipeline::null(),
            surface_pl,
            fogs_pl,
            display_pl,
            compare_pl,
            display: vk::Pipeline::null(),
            compare: vk::Pipeline::null(),
            samplers,
            surface_wgsl: CString::new(surface_wgsl).unwrap(),
            surface: HashMap::new(),
            fogs: HashMap::new(),
            modules: HashMap::new(),
        };
        let merge = CString::new(merge_wgsl).unwrap();
        p.display = p.compute(gpu, &merge, "display", &[("SCALE", scale as f64)], display_pl);
        let compare = CString::new(COMPARE_WGSL).unwrap();
        p.compare = p.compute(gpu, &compare, "compare", &[], compare_pl);
        // the reloads (gpu_renderer.cpp init: reload_color writes the colour target whole, reload_depth only depth,
        // compare Always)
        p.reload_color = p.graphics(gpu, "vs_full", "fs_reload_color", false, None, 0xF, None, reload_pl);
        p.reload_depth = p.graphics(gpu, "vs_full", "fs_reload_depth", false, None, NO_COLOR, Some((true, vk::CompareOp::ALWAYS)), reload_pl);
        p
    }

    fn module(&mut self, gpu: &Gpu, source: &CString, surface: bool, entry: &str, stage: u32, constants: &[(&str, f64)]) -> vk::ShaderModule {
        let key = (surface, format!("{entry}{constants:?}"), stage);
        if let Some(&m) = self.modules.get(&key) {
            return m;
        }
        let names: Vec<CString> = constants.iter().map(|(k, _)| CString::new(*k).unwrap()).collect();
        let keys: Vec<*const c_char> = names.iter().map(|n| n.as_ptr()).collect();
        let values: Vec<f64> = constants.iter().map(|(_, v)| *v).collect();
        let entry_c = CString::new(entry).unwrap();
        let mut words = 0usize;
        let mut error = [0 as c_char; 4096];
        let spv = unsafe {
            ps2_shaderc_compile(source.as_ptr(), keys.as_ptr(), values.as_ptr(), keys.len(), entry_c.as_ptr(), stage, ps2vk_shader_robust(), &mut words,
                                error.as_mut_ptr(), error.len())
        };
        if spv.is_null() {
            let msg = unsafe { std::ffi::CStr::from_ptr(error.as_ptr()) }.to_string_lossy();
            panic!("[render] shader {entry}: {msg}");
        }
        let code = unsafe { std::slice::from_raw_parts(spv, words) };
        let m = unsafe { gpu.v.device.create_shader_module(&vk::ShaderModuleCreateInfo::default().code(code), None) }.expect("vkCreateShaderModule");
        unsafe { ps2_shaderc_free(spv) };
        self.modules.insert(key, m);
        m
    }

    fn compute(&mut self, gpu: &Gpu, source: &CString, entry: &str, constants: &[(&str, f64)], layout: vk::PipelineLayout) -> vk::Pipeline {
        let m = self.module(gpu, source, false, entry, 2, constants);
        let name = CString::new(entry).unwrap();
        let stage = vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::COMPUTE).module(m).name(&name);
        let ci = [vk::ComputePipelineCreateInfo::default().stage(stage).layout(layout)];
        unsafe { gpu.v.device.create_compute_pipelines(vk::PipelineCache::null(), &ci, None) }.map_err(|e| e.1).expect("vkCreateComputePipelines")[0]
    }

    #[allow(clippy::too_many_arguments)]
    fn graphics(&mut self, gpu: &Gpu, vs: &str, fs: &str, vertex_input: bool, blend: Option<vk::PipelineColorBlendAttachmentState>, write_mask: u32,
                depth: Option<(bool, vk::CompareOp)>, layout: vk::PipelineLayout) -> vk::Pipeline {
        let source = self.surface_wgsl.clone();
        let vm = self.module(gpu, &source, true, vs, 0, &[]);
        let fm = self.module(gpu, &source, true, fs, 1, &[]);
        let (vn, fname) = (CString::new(vs).unwrap(), CString::new(fs).unwrap());
        let stages = [
            vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::VERTEX).module(vm).name(&vn),
            vk::PipelineShaderStageCreateInfo::default().stage(vk::ShaderStageFlags::FRAGMENT).module(fm).name(&fname),
        ];
        let bindings = [vk::VertexInputBindingDescription { binding: 0, stride: VERTEX_STRIDE, input_rate: vk::VertexInputRate::VERTEX }];
        let attrs = [
            vk::VertexInputAttributeDescription { location: 0, binding: 0, format: vk::Format::R32G32B32_SFLOAT, offset: 0 },
            vk::VertexInputAttributeDescription { location: 1, binding: 0, format: vk::Format::R32G32_SFLOAT, offset: 12 },
            vk::VertexInputAttributeDescription { location: 2, binding: 0, format: vk::Format::R8G8B8A8_UNORM, offset: 20 },
            vk::VertexInputAttributeDescription { location: 3, binding: 0, format: vk::Format::R8G8B8A8_SNORM, offset: 24 },
            vk::VertexInputAttributeDescription { location: 4, binding: 0, format: vk::Format::R32_SFLOAT, offset: 28 },
            vk::VertexInputAttributeDescription { location: 5, binding: 0, format: vk::Format::R32_UINT, offset: 32 },
        ];
        let vi = if vertex_input {
            vk::PipelineVertexInputStateCreateInfo::default().vertex_binding_descriptions(&bindings).vertex_attribute_descriptions(&attrs)
        } else {
            vk::PipelineVertexInputStateCreateInfo::default()
        };
        let ia = vk::PipelineInputAssemblyStateCreateInfo::default().topology(vk::PrimitiveTopology::TRIANGLE_LIST);
        let vp = vk::PipelineViewportStateCreateInfo::default().viewport_count(1).scissor_count(1);
        let rs = vk::PipelineRasterizationStateCreateInfo::default()
            .polygon_mode(vk::PolygonMode::FILL)
            .cull_mode(vk::CullModeFlags::NONE)
            .front_face(vk::FrontFace::COUNTER_CLOCKWISE)
            .line_width(1.0);
        let ms = vk::PipelineMultisampleStateCreateInfo::default().rasterization_samples(vk::SampleCountFlags::TYPE_1);
        let mut ds = vk::PipelineDepthStencilStateCreateInfo::default();
        if let Some((write, op)) = depth {
            ds = ds.depth_test_enable(true).depth_write_enable(write).depth_compare_op(op);
        }
        let mut attachment = blend.unwrap_or_default();
        attachment.color_write_mask = vk::ColorComponentFlags::from_raw(write_mask & 0xF);
        let attachments = [attachment];
        let no_color = write_mask == NO_COLOR;
        let cb = vk::PipelineColorBlendStateCreateInfo::default().attachments(if no_color { &[] } else { &attachments });
        let dynamic = [vk::DynamicState::VIEWPORT, vk::DynamicState::SCISSOR, vk::DynamicState::BLEND_CONSTANTS];
        let dy = vk::PipelineDynamicStateCreateInfo::default().dynamic_states(&dynamic);
        let colors = [vk::Format::R16G16B16A16_SFLOAT];
        let mut ri = vk::PipelineRenderingCreateInfo::default()
            .color_attachment_formats(if no_color { &[] } else { &colors })
            .depth_attachment_format(if depth.is_some() { vk::Format::D32_SFLOAT } else { vk::Format::UNDEFINED });
        let ci = [vk::GraphicsPipelineCreateInfo::default()
            .push_next(&mut ri)
            .stages(&stages)
            .vertex_input_state(&vi)
            .input_assembly_state(&ia)
            .viewport_state(&vp)
            .rasterization_state(&rs)
            .multisample_state(&ms)
            .depth_stencil_state(&ds)
            .color_blend_state(&cb)
            .dynamic_state(&dy)
            .layout(layout)];
        unsafe { gpu.v.device.create_graphics_pipelines(vk::PipelineCache::null(), &ci, None) }.map_err(|e| e.1).expect("vkCreateGraphicsPipelines")[0]
    }

    /// gpu_renderer.cpp surface_pipeline(key)
    pub fn surface(&mut self, gpu: &Gpu, key: u32) -> vk::Pipeline {
        if let Some(&p) = self.surface.get(&key) {
            return p;
        }
        let kind = key & 3;
        let compare = (key >> 2) & 3;
        let alpha_only = kind == 3 && (key >> 14) & 1 != 0;
        let mut blend = vk::PipelineColorBlendAttachmentState::default()
            .blend_enable(true)
            .src_color_blend_factor(vk::BlendFactor::ONE)
            .dst_color_blend_factor(vk::BlendFactor::SRC_ALPHA)
            .color_blend_op(vk::BlendOp::ADD)
            .src_alpha_blend_factor(vk::BlendFactor::ZERO)
            .dst_alpha_blend_factor(vk::BlendFactor::ONE)
            .alpha_blend_op(vk::BlendOp::ADD);
        if kind == 3 && !alpha_only {
            let factors = [vk::BlendFactor::ZERO, vk::BlendFactor::ONE, vk::BlendFactor::DST_ALPHA, vk::BlendFactor::ONE_MINUS_DST_ALPHA];
            blend = blend.src_color_blend_factor(factors[((key >> 9) & 3) as usize]).dst_color_blend_factor(factors[((key >> 11) & 3) as usize]);
        }
        let write_mask = ((key >> 5) & 0xF) & if alpha_only { 0x8 } else { 0xF };
        let blend_entry = if (key >> 20) & 5 != 0 {
            "fs_s_blend_nodepth"
        } else if (key >> 21) & 1 != 0 {
            "fs_s_blend_nosample"
        } else {
            "fs_s_blend"
        };
        let fs = match kind {
            0 => "fs_s_compose",
            1 => blend_entry,
            2 => "fs_s_env",
            _ => {
                if alpha_only {
                    "fs_s_alpha"
                } else {
                    "fs_s_blend_ad"
                }
            }
        };
        let compares = [vk::CompareOp::NEVER, vk::CompareOp::ALWAYS, vk::CompareOp::LESS_OR_EQUAL, vk::CompareOp::LESS];
        let use_blend = if kind != 0 && !alpha_only { Some(blend) } else { None };
        let layout = self.surface_pl;
        let p = self.graphics(gpu, "vs", fs, true, use_blend, write_mask, Some(((key >> 4) & 1 != 0, compares[compare as usize])), layout);
        self.surface.insert(key, p);
        p
    }

    /// gpu_renderer.cpp fogs_pipeline(key): 1 << 12 fog, else a clear (depth compare << 2 | write << 4 | colour mask << 5)
    pub fn fogs(&mut self, gpu: &Gpu, key: u32) -> vk::Pipeline {
        if let Some(&p) = self.fogs.get(&key) {
            return p;
        }
        let fog = (key >> 12) & 1 != 0;
        let blend = vk::PipelineColorBlendAttachmentState::default()
            .blend_enable(true)
            .src_color_blend_factor(vk::BlendFactor::ONE)
            .dst_color_blend_factor(vk::BlendFactor::SRC_ALPHA)
            .color_blend_op(vk::BlendOp::ADD)
            .src_alpha_blend_factor(vk::BlendFactor::ZERO)
            .dst_alpha_blend_factor(vk::BlendFactor::ONE)
            .alpha_blend_op(vk::BlendOp::ADD);
        let compares = [vk::CompareOp::NEVER, vk::CompareOp::ALWAYS, vk::CompareOp::LESS_OR_EQUAL, vk::CompareOp::LESS];
        let write_mask = if fog { 0xF } else { (key >> 5) & 0xF };
        let depth = if fog { None } else { Some(((key >> 4) & 1 != 0, compares[((key >> 2) & 3) as usize])) };
        let layout = self.fogs_pl;
        let p = self.graphics(gpu, "vs_full", if fog { "fs_s_fog" } else { "fs_s_clear" }, false, if fog { Some(blend) } else { None }, write_mask, depth, layout);
        self.fogs.insert(key, p);
        p
    }
}

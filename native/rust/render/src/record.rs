// R1: a group's surface draws recorded in chunks (gpu_renderer.cpp record_surface_draws, as Vulkan calls). The same
// draws in the same order with the same state as the C++ recording; a chunk starts with nothing bound (a secondary
// command buffer inherits no state: the backend's chunk sets the pass's viewport and whole scissor) and binds what each
// draw needs when it differs from what the chunk last bound. Descriptor sets: 0 the DrawU blocks at the draw's dynamic
// offset, 1 a part's texture, 2 the empty set, 3 the sampled surface, and for a traced draw 4 (its tick's TLAS + tables)
// and 5 (the bindless tables); all bound again after a change of pipeline layout, only the sets the layout has (the
// backend's Bindings::flush).

use crate::abi::{NfsRDraw, NfsRPart, NfsRPass};
use crate::vk::*;
use ash::vk;
use std::ffi::c_void;

struct Bound {
    pipeline: *mut c_void,
    layout: vk::PipelineLayout,
    sets: u32,
    sample: *mut c_void,
    texture: *mut c_void,
    env: *mut c_void,
    env_dirty: bool,
    empty_dirty: bool,
    vertices: *mut c_void,
    indices: *mut c_void,
    scissor: [u32; 4],
}

// draws[from .. to) into a new chunk of the pass; returns the chunk (ended)
pub unsafe fn chunk(pass: &NfsRPass, draws: &[NfsRDraw], parts: &[NfsRPart], from: usize, to: usize) -> *mut c_void {
    let dev = &vk().device;
    let chunk = ps2vk_parallel_pass_chunk(pass.main);
    let cb = ps2vk_chunk_cb(chunk);
    let compose = ps2vk_bind_group_set(pass.compose);
    let empty = ps2vk_bind_group_set(pass.empty);
    let bindless = if pass.bindless.is_null() { vk::DescriptorSet::null() } else { ps2vk_bind_group_set(pass.bindless) };
    ps2vk_chunk_use(chunk, pass.compose);
    ps2vk_chunk_use(chunk, pass.empty);
    let mut b = Bound {
        pipeline: std::ptr::null_mut(),
        layout: vk::PipelineLayout::null(),
        sets: 0,
        sample: std::ptr::null_mut(),
        texture: std::ptr::null_mut(),
        env: std::ptr::null_mut(),
        env_dirty: true,
        empty_dirty: true,
        vertices: std::ptr::null_mut(),
        indices: std::ptr::null_mut(),
        scissor: [0, 0, u32::MAX, 0],
    };
    let graphics = vk::PipelineBindPoint::GRAPHICS;
    for d in &draws[from..to] {
        if d.pipeline != b.pipeline {
            let (mut p, mut layout, mut sets) = (vk::Pipeline::null(), vk::PipelineLayout::null(), 0u32);
            ps2vk_pipeline_handles(d.pipeline, &mut p, &mut layout, &mut sets);
            dev.cmd_bind_pipeline(cb, graphics, p);
            ps2vk_chunk_use(chunk, d.pipeline);
            b.pipeline = d.pipeline;
            if layout != b.layout {
                // every set again under the new layout
                (b.layout, b.sets) = (layout, sets);
                b.sample = std::ptr::null_mut();
                b.texture = std::ptr::null_mut();
                b.env_dirty = true;
                b.empty_dirty = true;
            }
        }
        if d.scissor != b.scissor {
            let r = vk::Rect2D { offset: vk::Offset2D { x: d.scissor[0] as i32, y: d.scissor[1] as i32 }, extent: vk::Extent2D { width: d.scissor[2], height: d.scissor[3] } };
            dev.cmd_set_scissor(cb, 0, &[r]);
            b.scissor = d.scissor;
        }
        if b.empty_dirty && b.sets > 2 {
            dev.cmd_bind_descriptor_sets(cb, graphics, b.layout, 2, &[empty], &[]);
            b.empty_dirty = false;
        }
        if d.sample != b.sample && b.sets > 3 {
            dev.cmd_bind_descriptor_sets(cb, graphics, b.layout, 3, &[ps2vk_bind_group_set(d.sample)], &[]);
            ps2vk_chunk_use(chunk, d.sample);
            b.sample = d.sample;
        }
        if !d.env.is_null() && (d.env != b.env || b.env_dirty) && b.sets > 5 {
            dev.cmd_bind_descriptor_sets(cb, graphics, b.layout, 4, &[ps2vk_bind_group_set(d.env)], &[]);
            dev.cmd_bind_descriptor_sets(cb, graphics, b.layout, 5, &[bindless], &[]);
            ps2vk_chunk_use(chunk, d.env);
            ps2vk_chunk_use(chunk, pass.bindless);
            b.env = d.env;
            b.env_dirty = false;
        }
        dev.cmd_bind_descriptor_sets(cb, graphics, b.layout, 0, &[compose], &[d.slot]);
        if d.vertices != b.vertices {
            dev.cmd_bind_vertex_buffers(cb, 0, &[ps2vk_buffer(d.vertices)], &[0]);
            ps2vk_chunk_use(chunk, d.vertices);
            b.vertices = d.vertices;
        }
        if d.indices != b.indices {
            dev.cmd_bind_index_buffer(cb, ps2vk_buffer(d.indices), 0, vk::IndexType::UINT16);
            ps2vk_chunk_use(chunk, d.indices);
            b.indices = d.indices;
        }
        for p in &parts[d.first_part as usize..(d.first_part + d.part_count) as usize] {
            if p.texture != b.texture {
                dev.cmd_bind_descriptor_sets(cb, graphics, b.layout, 1, &[ps2vk_bind_group_set(p.texture)], &[]);
                ps2vk_chunk_use(chunk, p.texture);
                b.texture = p.texture;
            }
            dev.cmd_draw_indexed(cb, p.index_count, 1, p.first_index, p.base_vertex, p.first_instance);
        }
    }
    ps2vk_parallel_pass_chunk_end(chunk);
    chunk
}

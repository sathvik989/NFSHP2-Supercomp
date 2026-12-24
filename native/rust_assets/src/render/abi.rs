// native/rust_render.hpp, mirrored (repr(C), the same field order and sizes).

use std::ffi::{c_char, c_void};

pub const K_DRAW: u32 = 0;
pub const K_FOG: u32 = 1;
pub const K_DISPLAY: u32 = 2;
pub const K_RELOAD: u32 = 3;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct NfsRenderOp {
    pub kind: u32,
    pub pipe: u32,
    pub color: i32,
    pub zbuf: i32,
    pub tex_surface: i32,
    pub surface: i32,
    pub env: u32,
    pub scissor: [u32; 4],
    pub uniform: u32,
    pub fog: u32,
    pub first_part: u32,
    pub part_begin: u32,
    pub part_count: u32,
    pub mesh: u64,
    pub source: *mut c_void,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct NfsRenderPart {
    pub first_index: u32,
    pub index_count: u32,
    pub base_vertex: i32,
    pub pad: u32,
    pub texture: u64,
}

#[repr(C)]
pub struct NfsRenderMesh {
    pub id: u64,
    pub vertices: *const c_void,
    pub vertex_bytes: u32,
    pub index_bytes: u32,
    pub indices: *const u16,
}

#[repr(C)]
pub struct NfsRenderTexture {
    pub id: u64,
    pub width: u32,
    pub height: u32,
    pub rgba: *const u8,
    pub blend: [f32; 12],
    pub linear: u32,
    pub wrap: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct NfsRenderSurface {
    pub depth: u32,
    pub retired: u32,
    pub width: u32,
    pub height: u32,
}

#[repr(C)]
pub struct NfsRenderTick {
    pub tick: u64,
    pub comparable: u32,
    pub op_count: u32,
    pub ops: *const NfsRenderOp,
    pub parts: *const NfsRenderPart,
    pub part_count: u32,
    pub uniform_bytes: u32,
    pub uniforms: *const u8,
    pub part_records: *const u8,
    pub part_record_count: u32,
    pub bone_count: u32,
    pub bones: *const f32,
    pub poly_vertices: *const c_void,
    pub poly_vertex_count: u32,
    pub fog_bytes: u32,
    pub fogs: *const u8,
    pub surfaces: *const NfsRenderSurface,
    pub surface_count: u32,
    pub mesh_count: u32,
    pub meshes: *const NfsRenderMesh,
    pub textures: *const NfsRenderTexture,
    pub texture_count: u32,
    pub picture_width: u32,
    pub picture_height: u32,
    pub cpp_picture: *mut c_void,
    pub cpp_picture_serial: u64,
    pub vram: *mut c_void,
    pub tables: *mut c_void,
}

#[repr(C)]
pub struct NfsRenderInit {
    pub surface_wgsl: *const c_char,
    pub merge_wgsl: *const c_char,
    pub scale: u32,
    pub surface_scale_x: u32,
    pub surface_scale_y: u32,
    pub white_blend: [f32; 12],
}

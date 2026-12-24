// H43 (Track 1 C1 + B3 + C2, RUST_RENDERER_DESIGN.md section 5 steps 2-4): the C ABI between the C++ renderer and the
// Rust scene renderer (native/rust_assets/src/render/). NFS_RENDERER=both: each tick's native work, as the C++ renderer
// encoded it (gpu_renderer.cpp "Rust renderer op list"), handed to Rust as plain data at the tick's display read-out;
// Rust renders it with its own surfaces, pipelines, meshes and textures (made once per id from the decoded data: B3)
// and compares its picture with the C++ one. Everything here is plain data, valid only during the call.
#pragma once

#include <cstdint>

extern "C" {

// An op, in the order the C++ renderer encoded it (its grouping into render passes included: consecutive draws with the
// same colour + Z surfaces share one pass).
enum NfsRenderOpKind : std::uint32_t {
    kNfsOpDraw = 0,     // a surface draw: pipeline `pipe` (surface_pipeline's key), uniforms, parts, mesh / poly vertices
    kNfsOpFog = 1,      // a fog or clear pass on surfaces (fogs_pipeline's key in `pipe`), FogParams at `fog`
    kNfsOpDisplay = 2,  // the display read-out from `surface` (DisplayParams at `fog`): the tick's picture
    kNfsOpReload = 3,   // a reload of `surface` from GS memory (fs_reload_color / _depth with its DrawU at `uniform`)
    kNfsOpResolve = 4,  // a resolve into GS memory (no effect on Rust's surfaces)
    kNfsOpOther = 5,    // merge-path work on GS memory (not comparable)
};

struct NfsRenderOp {
    std::uint32_t kind;
    std::uint32_t pipe;
    std::int32_t color, zbuf, tex_surface, surface;  // surface indices, -1: none
    std::uint32_t env;                               // tex_surface sampled with the repeat sampler (else clamp)
    std::uint32_t scissor[4];                        // x, y, w, h in samples
    std::uint32_t uniform;                           // byte offset of its DrawU in NfsRenderTick::uniforms (draws)
    std::uint32_t fog;                               // byte offset of its FogParams in NfsRenderTick::fogs (fog / display)
    std::uint32_t first_part;                        // its first Part record (instance index) in part_records
    std::uint32_t part_begin, part_count;            // its parts in NfsRenderTick::parts
    std::uint64_t mesh;                              // the mesh id (NfsRenderMesh::id); 0: the tick's poly vertices
    void *source;                                    // reloads: VkBuffer, GS memory as it was right before this reload
};

struct NfsRenderPart {
    std::uint32_t first_index, index_count;
    std::int32_t base_vertex;
    std::uint32_t pad;
    std::uint64_t texture;  // the texture id (NfsRenderTexture::id); 0: white
};

// Sent once per id, the first tick an op uses it (the C++ side keeps the decoded copy alive while Rust may use it).
struct NfsRenderMesh {
    std::uint64_t id;
    const void *vertices;  // Vertex (solid_geometry.hpp, 36 bytes), as the C++ renderer's GPU copy (build_mesh)
    std::uint32_t vertex_bytes;
    std::uint32_t index_bytes;
    const std::uint16_t *indices;
};

struct NfsRenderTexture {
    std::uint64_t id;
    std::uint32_t width, height;
    const std::uint8_t *rgba;  // RGBA8, width * height * 4
    float blend[12];           // BlendU (blend_coefficients)
    std::uint32_t linear;      // bilinear filtering
    std::uint32_t wrap;        // bit 0: clamp S, bit 1: clamp T (else repeat)
};

struct NfsRenderSurface {
    std::uint32_t depth, retired;
    std::uint32_t width, height;  // in samples (GS pixels x the display scale per axis)
};

struct NfsRenderTick {
    std::uint64_t tick;
    std::uint32_t comparable;  // 0: the tick had work Rust does not do yet (merge path)
    std::uint32_t op_count;
    const NfsRenderOp *ops;
    const NfsRenderPart *parts;
    std::uint32_t part_count;
    std::uint32_t uniform_bytes;
    const std::uint8_t *uniforms;     // DrawU blocks, 512 bytes apart (kUniformStride)
    const std::uint8_t *part_records;  // Part records, 112 bytes each (kPartSize)
    std::uint32_t part_record_count;
    std::uint32_t bone_count;
    const float *bones;          // 4x4 matrices (the Part records' flags.z name them: first + 1)
    const void *poly_vertices;   // Vertex
    std::uint32_t poly_vertex_count;
    std::uint32_t fog_bytes;
    const std::uint8_t *fogs;    // FogParams / DisplayParams, 1280 bytes apart (kFogStride)
    const NfsRenderSurface *surfaces;
    std::uint32_t surface_count;
    std::uint32_t mesh_count;
    const NfsRenderMesh *meshes;          // new this tick
    const NfsRenderTexture *textures;     // new this tick
    std::uint32_t texture_count;
    std::uint32_t picture_width, picture_height;  // the read-out's size (pixels: one word each)
    void *cpp_picture;            // VkBuffer: the C++ picture of this tick, copied aside (offset 0), for the comparison
    std::uint64_t cpp_picture_serial;  // 0: the copy is recorded in a GS batch not yet submitted (compared a tick later)
    void *vram, *tables;          // VkBuffers: GS memory and its swizzle tables (reloads read them)
};

// Once, before the first tick: the shader sources (the C++ renderer's, as it compiles them) and the scales.
struct NfsRenderInit {
    const char *surface_wgsl;  // kShader (with NFS_EARLY_Z's changes)
    const char *merge_wgsl;    // kMergeShader (resolve / display)
    std::uint32_t scale;       // the GS backend's scale (the merge shader's SCALE)
    std::uint32_t surface_scale_x, surface_scale_y;
    float white_blend[12];     // the white texture's BlendU (untextured parts)
};

void nfs_render_init(const NfsRenderInit *init);
void nfs_render_tick(const NfsRenderTick *tick);

}  // extern "C"

#pragma once

// H24, the Rust trial: the C ABI of native/rust_assets (a Rust static library built by the recompiler's CMake when cargo
// is there: NFS_RUST_ASSETS_BUILT). Meshes and textures decoded from guest memory on a pool of threads of their own and
// handed to the renderer's callbacks on one upload thread; see native/rust_assets/src/lib.rs.

#include "solid_geometry.hpp"

#include <cstdint>

namespace native {
static_assert(sizeof(Vertex) == 36, "native::Vertex must match rust_assets' decode::Vertex");
}

extern "C" {

struct NfsStrip {
    std::uint32_t texture_info, texture_hash;
    std::int32_t entry;
    const native::Vertex *vertices;
    std::uint32_t vertex_count;
    const std::uint16_t *indices;
    std::uint32_t index_count;
};

struct NfsMesh {
    std::uint32_t solid, name_hash;
    const NfsStrip *strips;
    std::uint32_t strip_count;
    std::uint64_t triangles;
    std::int32_t max_bone;
    std::uint64_t decode_ns;
};

struct NfsTexture {
    std::uint8_t ok;
    std::uint32_t name_hash;
    std::int32_t width, height;
    const std::uint8_t *rgba;
    std::uint64_t rgba_bytes;
    std::uint64_t decode_ns;
};

using NfsMeshDone = void (*)(void *user, std::uint64_t ticket, const NfsMesh *mesh);
using NfsTextureDone = void (*)(void *user, std::uint64_t ticket, const NfsTexture *texture);
using NfsUpload = void (*)(void *user, std::uint64_t ticket);
using NfsSubmit = void (*)(void *user);

struct NfsAssetsHost {
    std::uint8_t *ram, *spr;  // ps2::g_ram, ps2::g_spr
    void *user;
    NfsMeshDone mesh_done;        // on a decode thread, at once: the decoded mesh (its arrays valid during the call)
    NfsTextureDone texture_done;  // the same for a texture (padded to the GS size, the opaque rule applied)
    NfsUpload upload;             // then on the upload thread: make the ticket's GPU copy
    NfsSubmit submit;             // send the queue's pending writes (every 4 MB and when idle)
    std::uint32_t threads;        // decode threads, 0: the library chooses
};

struct NfsAssetsStats {
    std::uint64_t meshes, textures;
    double decode_ms, upload_ms;
    std::uint64_t submits, claimed, queued;
};

bool nfs_assets_start(const NfsAssetsHost *host);
std::uint64_t nfs_assets_mesh(std::uint32_t solid);
std::uint64_t nfs_assets_texture(std::uint32_t texture_info, std::uint8_t alpha);
bool nfs_assets_claim(std::uint64_t ticket);
void nfs_decode_mesh(std::uint32_t solid, NfsMeshDone done, void *user);
void nfs_decode_texture(std::uint32_t texture_info, std::uint8_t alpha, NfsTextureDone done, void *user);
void nfs_assets_stats(NfsAssetsStats *out);
std::uint64_t nfs_assets_waiting();  // jobs waiting now (the counts are not taken)
void nfs_assets_stop();

// H26 #2 stage C (native/rust_assets/src/record.rs): a render pass's surface draws recorded on the crate's threads
struct NfsRecordPart {
    void *texture;  // its bind group (group 1)
    std::uint32_t first_index, index_count;
    std::int32_t base_vertex;
    std::uint32_t first_instance;
};
struct NfsRecordDraw {
    void *pipeline;
    std::uint32_t scissor[4];
    void *sample;  // group 3
    std::uint32_t slot;  // group 0's dynamic offset
    void *vertices, *indices;
    std::uint32_t first_part, part_count;
};
struct NfsRecordApi {
    void *(*chunk_begin)(void *main);
    void (*chunk_end)(void *chunk);
    void (*execute)(void *main, void *const *chunks, std::uint32_t count);
    void (*set_pipeline)(void *pass, void *pipeline);
    void (*set_bind_group)(void *pass, std::uint32_t index, void *group, std::size_t count, const std::uint32_t *offsets);
    void (*set_scissor)(void *pass, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h);
    void (*set_vertex_buffer)(void *pass, std::uint32_t slot, void *buffer, std::uint64_t offset, std::uint64_t size);
    void (*set_index_buffer)(void *pass, void *buffer, std::uint32_t format, std::uint64_t offset, std::uint64_t size);
    void (*draw_indexed)(void *pass, std::uint32_t indices, std::uint32_t instances, std::uint32_t first_index, std::int32_t base_vertex,
                         std::uint32_t first_instance);
    std::uint32_t index_format;
    std::uint64_t whole_size;
};
struct NfsRecordPass {
    void *main;
    const NfsRecordDraw *draws;
    std::uint32_t draw_count;
    const NfsRecordPart *parts;
    std::uint32_t part_count;
    void *empty_group, *compose_group;
};
void nfs_record_pass(const NfsRecordApi *api, const NfsRecordPass *pass, std::uint32_t threads, std::uint32_t chunk);

// H26 #2 stage B (native/rust_assets/src/pack.rs): a model draw's data packed on the builder thread
struct NfsShade {  // GpuDraw::Shade, byte for byte
    std::uint32_t material[16];
    std::uint32_t flags;
    float clip_screen[8];
};
struct NfsPackIn {
    const float *local_clip, *light;
    float env_size[2], env_map[3], vram_texture[5];
    const std::uint32_t *strip_vertices, *strip_indices;
    const std::int32_t *strip_entries;
    std::uint32_t strip_count;
    const std::uint8_t *textured;
    std::uint32_t entry_count;
    const NfsShade *shade;
    std::uint32_t shade_count;
};
struct NfsPackOut {
    float *u;                    // 112
    std::uint32_t (*parts)[4];   // strip_count
    std::uint8_t *records;       // strip_count * 112 (kPartSize)
    std::uint32_t *part_count;
};
void nfs_pack_draw(const NfsPackIn *in, const NfsPackOut *out);
}

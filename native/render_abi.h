/* H131 (native engine phase 5): the C ABI between the C++ side (the hooks, compose_draw, the C++ renderer) and the Rust
 * renderer (native/rust/render). THE ONE DEFINITION: the Rust side's types are generated from this file by bindgen
 * (native/rust/render/build.rs); nfs_r_init compares the version and the sizes both sides were built with and refuses
 * a mismatch (the C++ renderer then draws, as with NFS_RENDERER=cpp). Plain data only: no game pointers, no C++ types;
 * everything is valid only during the call it is passed to. NATIVE_ENGINE_PLAN.md "Phase 5".
 *
 * Version 1 (R1): a group's surface draws, recorded by the Rust workers into the backend's pass with the backend's own
 * objects (webgpu.h handles: the Rust side reads the Vulkan objects behind them through ps2vk_*).
 * Version 2 (R6): the upscalers' plug-in point - NfsRUpscale, nfs_r_upscale (NATIVE_ENGINE_PLAN "R6, third part"). */
#ifndef NFS_RENDER_ABI_H
#define NFS_RENDER_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NFS_RENDER_ABI 2u

/* one indexed draw of a mesh part (record_surface_draws' inner loop) */
typedef struct NfsRPart {
    void *texture;           /* WGPUBindGroup: set 1 */
    uint32_t first_index, index_count;
    int32_t base_vertex;
    uint32_t first_instance; /* its Part record */
} NfsRPart;

/* one queued surface draw (State::Pending as record_surface_draws reads it) */
typedef struct NfsRDraw {
    void *pipeline;          /* WGPURenderPipeline (surface_pipeline of its key, the traced bit resolved) */
    void *sample;            /* WGPUBindGroup: set 3 (the sampled surface, or the dummy) */
    void *vertices, *indices; /* WGPUBuffer; indices are 16-bit */
    void *env;               /* a traced draw: WGPUBindGroup of set 4 (its tick's TLAS + tables); else null */
    uint32_t scissor[4];     /* x, y, w, h in samples */
    uint32_t slot;           /* set 0's dynamic offset (its DrawU) */
    uint32_t first_part, part_count; /* in NfsRPass::parts */
    uint32_t pad;
} NfsRDraw;

/* a group's pass: begun by the C++ side with secondary contents (ps2vk_parallel_pass_begin), ended by it after the call */
typedef struct NfsRPass {
    void *main;              /* WGPURenderPassEncoder */
    const NfsRDraw *draws;
    const NfsRPart *parts;
    uint32_t draw_count, part_count;
    void *compose;           /* WGPUBindGroup: set 0 (the DrawU blocks, dynamic offset) */
    void *empty;             /* WGPUBindGroup: set 2 */
    void *bindless;          /* WGPUBindGroup: set 5 of traced draws (null: none) */
    uint32_t min_chunk;      /* draws: a chunk is at least this many */
    uint32_t pad;
} NfsRPass;

/* The upscalers' inputs for one picture (NFS_UPSCALE_INPUTS=1): the scene before the HUD at the render size, what an
 * upscaler (FSR / DLSS / XeSS) takes beside it, and the picture it writes at the output size; the HUD is drawn on `out`
 * afterwards. Textures are WGPUTexture handles (images in GENERAL; 0: not made); `encoder` the WGPUCommandEncoder whose
 * order the commands go into (ps2vk_encoder_raw). Sizes in samples. */
typedef struct NfsRUpscale {
    uint32_t size;           /* sizeof(NfsRUpscale) as the caller sees it */
    uint32_t flags;          /* bit 0: the history is not this view's (a cut: the first picture, a new surface) */
    void *encoder;
    void *color;             /* the scene, RGBA16F (the GS's colours 0 .. 1, alpha GS alpha / 128), render size */
    void *depth;             /* D32F, 0 nearest: 1 - GS Z / 2^24, render size */
    void *motion;            /* RG16F, in render-size samples: previous - now of the point in the pixel (0 where none); its
                                own size (motion_w x motion_h: the ray tracing pre-pass's, the trace size); or null */
    void *reactive;          /* R8, render size: how much of the pixel came from blended draws (particles, glass, smoke); or null */
    void *out;               /* RGBA16F, output size */
    uint32_t render_w, render_h, out_w, out_h;
    uint32_t motion_w, motion_h;
    float jitter_x, jitter_y; /* this picture's sub-pixel offset of the scene, render-size samples (0: jitter off) */
    float exposure;          /* 1: the game has none */
    float pad;
} NfsRUpscale;
/* whether the upscaler in use wants the scene jittered (a temporal one does; `none` does not) */
int nfs_r_upscaler_jitter(void);

typedef struct NfsRInit {
    uint32_t abi;            /* NFS_RENDER_ABI the caller was built with */
    uint32_t draw_size, part_size, pass_size; /* sizeof of the structs above, as the caller sees them */
    uint32_t threads;        /* worker threads (0: the crate's default) */
} NfsRInit;

/* 1: ready (the workers started); 0: refused (said on stderr) */
int nfs_r_init(const NfsRInit *init);
/* records the pass's draws in chunks on the workers and the calling thread and runs them in order (returns when done) */
void nfs_r_pass(const NfsRPass *pass);
/* the upscaler in use (the one implementation: none - a copy at equal sizes, else a bilinear scale) writes `out` from the
 * inputs. 1: done; 0: refused (a size mismatch of the struct, a missing texture). Callable without nfs_r_init. */
int nfs_r_upscale(const NfsRUpscale *inputs);
/* the upscaler's name (a static string) */
const char *nfs_r_upscaler_name(void);
/* the wall time the calling thread spent in nfs_r_pass waiting for the workers' chunks since the last call, ns */
uint64_t nfs_r_jobs_wait_ns(void);

#ifdef __cplusplus
}
#endif
#endif

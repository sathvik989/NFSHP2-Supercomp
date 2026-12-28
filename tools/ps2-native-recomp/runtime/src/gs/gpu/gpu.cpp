#include "gpu.hpp"
#include "ps2/gpu_access.hpp"
#include "ps2/hitch.hpp"
#include "ps2/rt_stats.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "ps2/tick_clock.hpp"
#include "ps2/video.hpp"

#include <webgpu/webgpu.h>
#ifndef __EMSCRIPTEN__
#include <webgpu/wgpu.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <list>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>

extern const char kGsShader[];
extern const char kBlitShader[];

#include "ps2/input_lag.hpp"
namespace ps2::gs {
std::uint32_t present_frame();  // gs.cpp
void stage_presented();         // gs.cpp
}
namespace ps2::gs {
void swizzle_tables(std::vector<std::uint32_t> &out);
}

namespace ps2::gs::gpu {

namespace {

enum Pipeline { kUpload, kCopyRead, kCopyWrite, kLoadClut, kDisplay, kRaster, kResolve, kSnapshot, kDecode, kPipelines,
                kExternal };  // kExternal: a game port's native work (record_external), param = its value
const char *const kEntryPoints[kPipelines] = {"upload", "copy_read", "copy_write", "load_clut", "display", "raster", "resolve", "snapshot", "decode"};

constexpr std::uint32_t kParamStride = 256;
constexpr std::uint32_t kClutSlots = 2048;
constexpr std::uint32_t kClutEntries = 512;
constexpr std::uint32_t kPrimWords = 28;
constexpr std::uint32_t kSetupWords = 40;  // 25 fields, then the texture, frame and depth formats as the shader needs them (fmt_words)
constexpr std::uint32_t kDecodedWords = 4u << 20;
constexpr std::uint32_t kDecodePrims = 64;

Mode g_mode = Mode::off;
std::uint64_t g_dispatches[kPipelines] = {}, g_submits = 0;

WGPUInstance g_instance = nullptr;
WGPUAdapter g_adapter = nullptr;
WGPUSurface g_surface = nullptr;
WGPUTextureFormat g_surface_format = WGPUTextureFormat_Undefined;
// PS2_HDR=1: the window's pictures are HDR10 (10 bits a channel, BT.2020 primaries, the PQ curve) when the screen offers it. A
// picture handed over by set_display then holds 10-bit PQ words (r | g << 10 | b << 20) instead of 8-bit ones (hdr() tells
// the game port's renderer to write them); the blit unpacks them so and writes them as they are. Pictures from GS memory
// (8-bit) are not converted: a game port without set_display leaves it off.
bool g_hdr = false;
WGPUPresentMode g_present_mode = WGPUPresentMode_Fifo;
std::uint32_t g_frame_latency = 0;  // pictures the swap chain may keep in flight; 0 = the library's default (2)
std::uint32_t g_surface_width = 0, g_surface_height = 0;
WGPURenderPipeline g_blit = nullptr;
WGPUBindGroup g_blit_group = nullptr;
WGPUBuffer g_blit_params = nullptr;
// PS2_BLIT_TEXTURE=1 (H26): the blit reads the picture from 2D r32uint textures (copied from the scratch just before it)
// instead of the row-linear storage buffer: the same words, unpacked the same way, so the same output, but its 4x4 (and
// edge AA) neighbourhoods read with 2D cache locality (at 9x6 the blit was 3.0 ms of the 9 ms a picture)
bool g_blit_texture = false;
WGPURenderPipeline g_blit_tex = nullptr;
// (H133 step 5) the picture at the window's own size, no weave, no look option: each window pixel is one texel of the
// picture - the blit's general path computes exactly that through four reads and two mixes with weights of 0 (0.39 ms a
// picture at 3840 x 2160: 72 registers a lane); this pipeline reads the one texel. The same bytes. PS2_BLIT_PLAIN=0: off
WGPURenderPipeline g_blit_tex_plain = nullptr;
WGPUBindGroupLayout g_blit_tex_layout = nullptr;
WGPUBindGroup g_blit_tex_group = nullptr;
WGPUTexture g_blit_now = nullptr, g_blit_before = nullptr;
// PS2_BLIT_SAMPLED=1 (the default on macOS, 2026-12-19): the looks through the GPU's own bilinear sampler, the picture an rgba8unorm texture of the
// same bytes: the sharp look is 13 samples (the cubic's 4x4 in 9, the four neighbours one each) instead of 16 loads and their blends by hand.
// On the M1 Pro the look was 3.6 of 4.8 ms a picture at 3456 x 2168, with 8.3 to a refresh. Not byte-equal (the sampler's weights have 8
// bits); macos/maths/blit_compare.py says by how much. Not with PS2_HDR (its pixels are packed otherwise).
bool g_blit_sampled = false;
WGPUSampler g_blit_sampler = nullptr;
std::uint32_t g_blit_tex_w = 0, g_blit_tex_h = 0;
std::uint32_t g_blit_cpu[8] = {};  // the params last written to g_blit_params (the copies need them on the CPU)
// PS2_BLIT_TEXTURE=check: every 300th picture the buffer blit is drawn too, into a picture of its own, both read back and
// compared ("[blit check] frame F: N of M bytes differ", must be 0)
bool g_blit_check = false;
struct BlitCheck {
    WGPUTexture old_way = nullptr;
    WGPUTextureView old_view = nullptr;
    WGPUBuffer a = nullptr, b = nullptr;
    std::uint32_t w = 0, h = 0;
    std::uint64_t bytes = 0;
    unsigned long long frame = 0;
    int ready = 0;
    bool busy = false;
} g_blit_checks;

std::uint32_t g_field = 0, g_last_width = 0, g_last_height = 0, g_last_picture_w = 0, g_last_picture_h = 0;
bool g_have_previous = false;
std::uint32_t g_scale = 1, g_copy_words = 1u << 20, g_field_words = 1u << 19;
std::uint32_t g_display_scale = 1;  // PS2_DISPLAY_SCALE: samples per GS pixel of pictures from set_display (default PS2_SCALE)
std::uint32_t g_display_scale_x = 1;  // PS2_DISPLAY_SCALE_X: the same across (default PS2_DISPLAY_SCALE), e.g. wider for 16:9
// (H131 R6) PS2_OUTPUT=<w>x<h>: the size in samples of the PS2's 512 x 444 picture from set_display, any size (3840x2160 is
// 7.5 x 4.86 samples a GS pixel); 0: the whole scales above. picture_size() is the one place a GS size becomes samples.
std::uint32_t g_output_w = 0, g_output_h = 0;
// PS2_RENDER=<w>x<h>: the size the SCENE is drawn at when it is not the picture's (the upscalers' groundwork,
// NFS_UPSCALE_INPUTS=1: the native renderer scales the scene to the picture's size and draws the HUD on that); 0: the picture's
std::uint32_t g_render_w = 0, g_render_h = 0;
constexpr std::uint32_t kPictureW = 512, kPictureH = 444;  // (the game's displayed rectangle: host/window.cpp's auto uses the same)

std::uint32_t field_base(std::uint32_t field) { return g_copy_words + (field & 1u) * g_field_words; }

bool g_timestamps = false;
WGPUQuerySet g_queries = nullptr;
WGPUBuffer g_query_resolve = nullptr, g_query_read = nullptr;
bool g_query_pending = false, g_query_ready = false;
std::uint64_t g_measured_ns = 0, g_measured = 0, g_total_passes = 0;
WGPUDevice g_device = nullptr;
WGPUQueue g_queue = nullptr;
void (*g_pre_submit)() = nullptr;  // ps2/gpu_access.hpp set_pre_submit
void (*g_external)(WGPUCommandEncoder, const std::uint32_t *, std::uint32_t) = nullptr;  // ps2/gpu_access.hpp set_external
void (*g_vram_access)(std::uint64_t, std::uint64_t, bool) = nullptr;
VramAccess g_access = VramAccess::other;  // what the g_vram_access call in progress is for
std::uint32_t g_access_kept = 0;          // and, for a draw's frame write, the bits of each word it leaves (vram_access_kept)

// A draw's FBMSK over columns [x0, x1] as the bits it leaves in each 32-bit word of GS memory. A 16-bit frame's pixels at columns
// 8-15 of every 16 are the words' upper halves, 0-7 the lower ones (how a game reaches one channel of a 32-bit picture).
std::uint32_t kept_bits(std::uint32_t psm, std::uint32_t fbmsk, int x0, int x1) {
    if (psm == 0x00u || psm == 0x30u) return fbmsk;
    if (psm == 0x01u || psm == 0x31u) return fbmsk | 0xFF000000u;
    if (psm != 0x02u && psm != 0x0Au) return 0;
    const std::uint32_t half = ((fbmsk >> 3) & 31u) | ((fbmsk >> 11) & 31u) << 5 | ((fbmsk >> 19) & 31u) << 10 | (fbmsk >> 31) << 15;
    if ((x0 >> 3) != (x1 >> 3)) return half | half << 16;
    return (x0 & 8) ? half << 16 | 0xFFFFu : half | 0xFFFF0000u;
}
void access(VramAccess why, std::uint64_t lo, std::uint64_t hi, bool write) {
    g_access = why;
    g_vram_access(lo, hi, write);
    g_access = VramAccess::other;
}
bool (*g_display_hook)(const DisplayRead &) = nullptr;                                     // ps2/gpu_access.hpp set_display                     // ps2/gpu_access.hpp set_vram_access

// PS2_PASS_STATS=1: per frame (averaged over 120), queue submits, GS compute passes (empty ones apart), dispatches and
// native runs handed to set_external.
struct PassStats {
    bool on = std::getenv("PS2_PASS_STATS") != nullptr;
    std::uint64_t submits = 0, passes = 0, empty = 0, dispatches = 0, runs = 0, from = 0;
    void tick() {
        const std::uint64_t f = frame_count();
        if (f < from + 120) return;
        if (from) {
            const double n = static_cast<double>(f - from);
            std::fprintf(stderr, "[passes] per frame: %.1f submits, %.1f GS passes (%.1f empty), %.1f dispatches, %.1f native runs\n", submits / n, passes / n,
                         empty / n, dispatches / n, runs / n);
        }
        from = f;
        submits = passes = empty = dispatches = runs = 0;
    }
} g_pass_stats;

// H130 (the stall hunt): the pictures in flight on the GPU, bounded (runtime/src/vk, PS2_VK_PICTURES_IN_FLIGHT: there is why).
// The wait for the GPU to be done with an earlier picture comes at a picture's last submit (present() sets g_picture_submit),
// after everything is recorded and right before the queue takes it: with the wait any earlier (before the recording, ~4.7 ms
// on the lead's drive) the GPU stood idle that long every picture. Absent with wgpu-native.
extern "C" __attribute__((weak)) void ps2vk_pictures_in_flight_wait();
bool g_picture_submit = false;
std::int64_t g_picture_wait_ns = 0;  // PS2_PRESENT_STEPS: this picture's wait and vkQueueSubmit

// (H131 the encode stage, NFS_ENCODE_STAGE=1) A picture's submit on a thread of its own: present() hands the batch over
// (the batched GS work with the native runs in it, the picture's view) and returns; the stage thread records it, submits
// and gives the picture to the presenter, while this thread decodes the next picture's GS stream. One picture in the
// stage at most; every other submit (a read-back, a full batch, CLUT work) first waits until the stage is empty, so the
// order on the queue is the order of the GS stream. The thread is the game port's (weak: without it, or unset, as before).
extern "C" __attribute__((weak)) int nfs_r_stage_post(void (*job)(void *), void *context);
extern "C" __attribute__((weak)) void nfs_r_stage_wait();
void *(*g_stage_handover)() = nullptr;  // ps2/gpu_access.hpp set_stage_hooks
void (*g_stage_enter)(void *) = nullptr;
void (*g_stage_leave)() = nullptr;
thread_local bool t_stage = false;  // this thread is the stage's
bool stage_on() {
    static const bool env = os::env("NFS_ENCODE_STAGE") == "1";
    return env && nfs_r_stage_post && nfs_r_stage_wait && g_stage_handover && g_stage_enter && g_stage_leave;
}
void stage_drain() {
    if (t_stage || !stage_on()) return;
    const rt_stats::Scope wait_scope(rt_stats::kStageWait);
    nfs_r_stage_wait();
}

// Every submit of GS work goes through here, so work a game port's native renderer recorded earlier runs first.
void queue_submit(std::size_t count, const WGPUCommandBuffer *commands) {
    stage_drain();
    const rt_stats::Scope rt_scope(rt_stats::kSubmit);  // PS2_RT_STATS
    if (g_pre_submit) g_pre_submit();
    if (g_picture_submit && ps2vk_pictures_in_flight_wait) {
        const auto t0 = std::chrono::steady_clock::now();
        {
            const rt_stats::Scope wait_scope(rt_stats::kInFlightWait);  // (H131: the wait apart from the submit's work)
            ps2vk_pictures_in_flight_wait();
        }
        wgpuQueueSubmit(g_queue, count, commands);
        g_picture_wait_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        if (g_pass_stats.on) ++g_pass_stats.submits, g_pass_stats.tick();
        return;
    }
    wgpuQueueSubmit(g_queue, count, commands);
    if (g_pass_stats.on) ++g_pass_stats.submits, g_pass_stats.tick();
}
WGPUBuffer g_vram = nullptr, g_tables = nullptr, g_params = nullptr, g_data = nullptr, g_clut = nullptr, g_scratch = nullptr, g_readback = nullptr, g_decoded = nullptr;
std::uint32_t g_decoded_used = 0;
bool g_rendered[512] = {};
bool g_decode = true;
std::uint64_t g_params_size = 0, g_data_size = 0;
WGPUBindGroupLayout g_layout = nullptr;
WGPUPipelineLayout g_pipeline_layout = nullptr;
WGPUBindGroup g_group = nullptr;
WGPUComputePipeline g_pipelines[kPipelines] = {};

struct Command {
    Pipeline pipeline;
    std::uint32_t x, y;
    std::uint32_t param;
};

struct CommandInfo {
    std::size_t index;
    std::uint32_t values[8];
};
std::vector<CommandInfo> g_command_info;

// PS2_HITCH_LOG=<ms>: what the graphics chip was given between two pictures (commands and workgroups per kind, bytes of data), kept for the
// last few pictures, so a slow hand-over can say what the chip was busy with (the Intel driver has no timestamp queries here).
struct HitchWork {
    std::uint32_t commands[16] = {};
    std::uint64_t groups[16] = {};
    std::uint64_t arena_bytes = 0;
    std::uint32_t submits = 0;
};
HitchWork g_hitch_now, g_hitch_before[3];

// PS2_GPU_BENCH=<vblank>,<reps>: measuring aid (docs/speed.md, "Measuring the chip"). Keeps the chip work of the frame ending at that vblank, then replays it
// many times from the same starting memory and times it, kind of work by kind of work and drawing run by drawing run.
struct BenchInfo {
    std::size_t index = 0;
    std::uint32_t prims = 0, tiles = 0, entries = 0, snapshot = 0;
    std::uint32_t kinds[4] = {};  // triangles, sprites, lines, points
    std::uint32_t textured = 0, blended = 0, ztest = 0, zwrite = 0, atest = 0, bilinear = 0, fog = 0, date = 0;
    std::uint32_t fpsm = 0, tpsm = 0, setups = 0;
    double area = 0, bbox = 0;  // pixels the shapes cover (triangles: from their area, sprites: the rectangle) and pixels in their bounding boxes
};
struct BenchSubmit {
    std::vector<Command> commands;
    std::vector<std::uint32_t> params, arena;
    std::vector<BenchInfo> info;
};
struct Bench {
    bool configured = false, capturing = false, done = false;
    std::uint64_t vblank = 0, reps = 20;
    std::vector<BenchSubmit> subs;
    WGPUBuffer vram_copy = nullptr;
} g_bench;
std::vector<BenchInfo> g_bench_info;
std::uint64_t g_vblanks = 0;

// PS2_BATCH_LOG=1: once per frame, why the drawing batches ended (docs/speed.md, "The arena dip")
enum Why { kWhyKey, kWhyTexel, kWhyUnder, kWhyOverlap, kWhyZ, kWhyUpload, kWhyClut, kWhyCopy, kWhySize, kWhyFlush, kWhys };
const char *const kWhyName[kWhys] = {"buffers", "texel", "drawn-under", "overlap", "depth", "upload", "palette", "copy", "size", "other"};
Why g_why = kWhyFlush;
std::uint32_t g_why_runs[kWhys] = {}, g_why_prims[kWhys] = {};
const bool g_batch_log = std::getenv("PS2_BATCH_LOG") != nullptr;
const unsigned long long g_batch_log_frame = std::getenv("PS2_BATCH_LOG") ? std::strtoull(std::getenv("PS2_BATCH_LOG"), nullptr, 10) : 0;  // >1: print every "drawn-under" end of that frame
std::FILE *g_profile_out = nullptr;
std::uint64_t g_profile_from = 0, g_profile_to = 0;
WGPUQuerySet g_profile_queries = nullptr;
WGPUBuffer g_profile_resolve = nullptr, g_profile_read = nullptr;

std::vector<Command> g_commands;
std::vector<std::array<std::uint32_t, kParamStride / 4>> g_param_records;
struct Arena {
    std::unique_ptr<std::uint32_t[]> words;
    std::size_t used = 0, capacity = 0;

    std::uint32_t *grow(std::size_t count) {
        if (used + count > capacity) {
            std::size_t next = std::max<std::size_t>(capacity * 2, 1u << 20);
            while (next < used + count) next *= 2;
            auto bigger = std::make_unique_for_overwrite<std::uint32_t[]>(next);
            if (used) std::memcpy(bigger.get(), words.get(), used * 4);
            words = std::move(bigger);
            capacity = next;
        }
        std::uint32_t *at = words.get() + used;
        used += count;
        return at;
    }
    std::size_t size() const { return used; }
    bool empty() const { return !used; }
    void clear() { used = 0; }
    std::uint32_t *data() { return words.get(); }
    std::uint32_t &operator[](std::size_t i) { return words[i]; }
} g_arena;
std::uint32_t g_clut_slot = 0, g_clut_loads = 0, g_texflushes = 0;

struct Image {
    bool active = false;
    std::uint32_t dbp = 0, dbw = 0, dpsm = 0, dsax = 0, dsay = 0, rrw = 0, total = 0, done = 0, bpp = 32, lead_bits = 0, id = 0;
    std::vector<std::uint8_t> pending;
} g_image;
std::uint32_t g_image_ids = 0;

struct Range {
    std::uint64_t lo = ~0ull, hi = 0;
    bool overlaps(std::uint64_t a, std::uint64_t b) const { return lo < b && a < hi; }
    void add(std::uint64_t a, std::uint64_t b) {
        lo = std::min(lo, a);
        hi = std::max(hi, b);
    }
};

struct Batch {
    std::vector<std::uint32_t> prims;
    std::vector<std::uint32_t> setups;
    std::vector<std::uint32_t> boxes;
    std::uint64_t key = ~0ull;
    int minx = 1 << 30, miny = 1 << 30, maxx = -1, maxy = -1;
    std::uint32_t fbp = 0, fbw = 0, fpsm = 0, zbp = 0, zpsm = 0;
    bool zte = false, zwrite = false;
    std::uint32_t texflushes = 0;
    int rx0 = 0, ry0 = 0, rx1 = -2, ry1 = -2;
    Range fb_range, z_range;
} g_batch;

struct SetupCache {
    std::uint32_t generation = ~0u, clut = ~0u;
    std::uint64_t attr = ~0ull;
    std::uint32_t setup[kSetupWords] = {};
    std::uint32_t flags = 0;
    std::uint64_t key = 0;
    Range tex;
} g_setup_cache;

struct PreOp {
    bool clut = false;
    std::uint32_t rec[12] = {};
    Range range;
    std::uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0, image = 0;
};

bool uploads_overlap(const PreOp &a, const PreOp &b) {
    if (a.image && a.image == b.image) return false;
    if (!a.range.overlaps(b.range.lo, b.range.hi)) return false;
    if (a.rec[0] != b.rec[0] || a.rec[1] != b.rec[1] || a.rec[2] != b.rec[2]) return true;
    return a.x0 <= b.x1 && b.x0 <= a.x1 && a.y0 <= b.y1 && b.y0 <= a.y1;
}

// Uploads and CLUT loads run before the pending primitive batch unless they touch memory it reads or writes.
std::vector<PreOp> g_pre;
std::vector<Range> g_batch_reads;

int g_tile = 8;  // pixels along one side of a screen tile (one workgroup of the raster program): 8 was the cheaper of 16, 8 and 4 on the arena and hall test frames; PS2_TILE=4, 8 or 16 to try others
int g_tiles_per_row = 128;
std::vector<std::uint32_t> g_tile_count(128 * 128), g_tile_fill(128 * 128);
std::vector<std::uint32_t> g_touched;

WGPUStringView view(const char *s) { return WGPUStringView{s, WGPU_STRLEN}; }

std::uint32_t bits_per_pixel(std::uint32_t psm) {
    switch (psm) {
    case PSMCT24: case PSMZ24: return 24;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: case PSMT8H: return 8;
    case PSMT4: case PSMT4HL: case PSMT4HH: return 4;
    default: return 32;
    }
}

void page_size(std::uint32_t psm, std::uint32_t &pw, std::uint32_t &ph) {
    switch (psm) {
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: pw = 64; ph = 64; break;
    case PSMT8: pw = 128; ph = 64; break;
    case PSMT4: pw = 128; ph = 128; break;
    default: pw = 64; ph = 32; break;
    }
}

Range region(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1) {
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    const std::uint64_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    const auto page = [&](int x, int y) {
        return static_cast<std::uint64_t>(bp) * 256 + (static_cast<std::uint64_t>(std::max(x, 0)) / pw + static_cast<std::uint64_t>(std::max(y, 0)) / ph * per_row) * 8192;
    };
    Range r;
    r.add(std::min(page(x0, y0), static_cast<std::uint64_t>(bp) * 256), page(x1, y1) + 8192);
    return r;
}

std::uint32_t z_max(std::uint32_t psm) {
    switch (psm) {
    case PSMZ24: return 0xFFFFFFu;
    case PSMZ16: case PSMZ16S: return 0xFFFFu;
    default: return 0xFFFFFFFFu;
    }
}

std::uint32_t f2u(float f) {
    std::uint32_t v;
    std::memcpy(&v, &f, 4);
    return v;
}

std::uint32_t push_params(const std::initializer_list<std::uint32_t> values) {
    std::array<std::uint32_t, kParamStride / 4> record{};
    std::size_t i = 0;
    for (std::uint32_t v : values) record[i++] = v;
    g_param_records.push_back(record);
    return static_cast<std::uint32_t>(g_param_records.size() - 1);
}

void dispatch_linear(Pipeline p, std::uint32_t items, std::uint32_t param) {
    const std::uint32_t groups = (items + 63) / 64;
    if (!groups) return;
    g_commands.push_back({p, std::min(groups, 1024u), (groups + 1023) / 1024, param});
}

constexpr std::uint32_t kCacheWords = 4u << 20;
constexpr std::size_t kCacheMinBytes = 256;

struct CacheEntry {
    std::uint64_t key;
    std::uint32_t offset, words;
    std::size_t bytes;
    std::uint64_t used;
};

WGPUBuffer g_cache = nullptr;
std::vector<std::uint32_t> g_cache_copy;
std::deque<CacheEntry> g_cache_ring;
std::unordered_multimap<std::uint64_t, CacheEntry *> g_cache_index;
std::unordered_map<std::uint64_t, std::uint32_t> g_cache_seen;
std::uint32_t g_cache_head = 0;
std::uint64_t g_serial = 1;

std::uint64_t content_key(const std::uint8_t *p, std::size_t n) {
    std::uint64_t h = static_cast<std::uint64_t>(n) * 0x9E3779B97F4A7C15ull;
    const auto mix = [&h](std::uint64_t v) {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h *= 0xBF58476D1CE4E5B9ull;
    };
    const std::size_t step = std::max<std::size_t>(8, (n / 64) & ~static_cast<std::size_t>(7));
    std::uint64_t v;
    for (std::size_t i = 0; i + 8 <= n; i += step) {
        std::memcpy(&v, p + i, 8);
        mix(v);
    }
    v = 0;
    std::memcpy(&v, p + n - std::min<std::size_t>(n, 8), std::min<std::size_t>(n, 8));
    mix(v);
    return h;
}

bool cache_find(std::uint64_t key, const std::uint8_t *bytes, std::size_t n, std::uint32_t &offset) {
    const auto [first, last] = g_cache_index.equal_range(key);
    for (auto it = first; it != last; ++it) {
        CacheEntry &e = *it->second;
        if (e.bytes != n || std::memcmp(g_cache_copy.data() + e.offset, bytes, n) != 0) continue;
        e.used = g_serial;
        offset = e.offset;
        return true;
    }
    return false;
}

bool cache_insert(std::uint64_t key, const std::uint8_t *bytes, std::size_t n, std::uint32_t &offset) {
    const auto words = static_cast<std::uint32_t>((n + 3) / 4 + 1);
    if (words > kCacheWords / 4) return false;
    const auto evict_front = [] {
        CacheEntry &front = g_cache_ring.front();
        if (front.used == g_serial) return false;
        const auto [first, last] = g_cache_index.equal_range(front.key);
        for (auto it = first; it != last; ++it)
            if (it->second == &front) {
                g_cache_index.erase(it);
                break;
            }
        g_cache_ring.pop_front();
        return true;
    };
    if (g_cache_head + words > kCacheWords) {
        while (!g_cache_ring.empty() && g_cache_ring.front().offset >= g_cache_head)
            if (!evict_front()) return false;
        g_cache_head = 0;
    }
    while (!g_cache_ring.empty() && g_cache_ring.front().offset < g_cache_head + words)
        if (!evict_front()) return false;
    offset = g_cache_head;
    std::uint32_t *to = g_cache_copy.data() + offset;
    to[words - 1] = 0;
    to[words - 2] = 0;
    std::memcpy(to, bytes, n);
    wgpuQueueWriteBuffer(g_queue, g_cache, static_cast<std::uint64_t>(offset) * 4, to, static_cast<std::uint64_t>(words) * 4);
    g_cache_ring.push_back({key, offset, words, n, g_serial});
    g_cache_index.emplace(key, &g_cache_ring.back());
    g_cache_head += words;
    return true;
}

std::uint32_t arena_append(const void *bytes, std::size_t size) {
    const std::uint32_t offset = static_cast<std::uint32_t>(g_arena.size());
    const std::size_t words = (size + 3) / 4 + 1;
    std::uint32_t *to = g_arena.grow(words);
    to[words - 2] = 0;
    to[words - 1] = 0;
    std::memcpy(to, bytes, size);
    return offset;
}

float u2f(std::uint32_t u) {
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

struct Span {
    std::int16_t ty, tx0, tx1;
};
std::vector<Span> g_spans;
std::vector<std::uint32_t> g_span_start;

void add_spans(const std::uint32_t *rec, std::uint32_t lo, std::uint32_t hi) {
    const int sc = static_cast<int>(g_scale);
    const int tx0 = static_cast<int>(lo & 0xFFFFu) * sc / g_tile, ty0 = static_cast<int>(lo >> 16) * sc / g_tile;
    const int tx1 = (static_cast<int>(hi & 0xFFFFu) * sc + sc - 1) / g_tile, ty1 = (static_cast<int>(hi >> 16) * sc + sc - 1) / g_tile;
    const auto whole = [&] {
        for (int ty = ty0; ty <= ty1; ++ty) g_spans.push_back({static_cast<std::int16_t>(ty), static_cast<std::int16_t>(tx0), static_cast<std::int16_t>(tx1)});
    };
    if (rec[1] != 0 || tx1 - tx0 < 2) {
        whole();
        return;
    }
    const double x[3] = {u2f(rec[4]), u2f(rec[6]), u2f(rec[8])}, y[3] = {u2f(rec[5]), u2f(rec[7]), u2f(rec[9])};
    const double inv = u2f(rec[10]);
    static const int kEdges[3][2] = {{1, 2}, {2, 0}, {0, 1}};
    double m[3], q[3];
    int kind[3];
    for (int e = 0; e < 3; ++e) {
        const int a = kEdges[e][0], b = kEdges[e][1];
        const double ca = (y[a] - y[b]) * inv, cb = (x[b] - x[a]) * inv, cc = (x[a] * y[b] - x[b] * y[a]) * inv;
        if (!std::isfinite(ca) || !std::isfinite(cb) || !std::isfinite(cc)) {
            whole();
            return;
        }
        kind[e] = ca > 0.0 ? 1 : ca < 0.0 ? -1 : 0;
        m[e] = kind[e] ? -cb / ca : cb;
        q[e] = kind[e] ? -cc / ca : cc;
    }
    const double span = static_cast<double>(g_tile) / static_cast<double>(sc);
    for (int ty = ty0; ty <= ty1; ++ty) {
        const double y0 = ty * span - 1.0, y1 = (ty + 1) * span + 1.0;
        double left = -1e30, right = 1e30;
        bool empty = false;
        for (int e = 0; e < 3; ++e) {
            const double a0 = m[e] * y0, a1 = m[e] * y1;
            if (kind[e] == 0) empty = empty || std::max(a0, a1) + q[e] < 0.0;
            else if (kind[e] > 0) left = std::max(left, std::min(a0, a1) + q[e]);
            else right = std::min(right, std::max(a0, a1) + q[e]);
        }
        left -= 1.0;
        right += 1.0;
        if (empty || left > right) continue;
        const int rx0 = std::max(tx0, static_cast<int>(std::floor(std::max(left, -1.0) / span)));
        const int rx1 = std::min(tx1, static_cast<int>(std::floor(std::min(right, 4096.0) / span)));
        if (rx0 <= rx1) g_spans.push_back({static_cast<std::int16_t>(ty), static_cast<std::int16_t>(rx0), static_cast<std::int16_t>(rx1)});
    }
}

bool reads_own_word(const std::uint32_t *rec, const std::uint32_t *setup) {
    const std::uint32_t fpsm = setup[3], tpsm = setup[14];
    if (rec[1] != 1 || (setup[0] & (16u | 16384u)) != 16u || setup[12] != setup[1] || setup[13] != setup[2]) return false;
    float f[6], uv[6];
    std::memcpy(f, rec + 4, sizeof f);
    std::memcpy(uv, rec + 15, sizeof uv);
    const float du = (uv[3] - uv[0]) / 16.0f, dv = (uv[4] - uv[1]) / 16.0f;
    if (f[2] == 0.0f || f[3] == 0.0f || std::fabs(du - f[2]) > 0.0005f * std::fabs(f[2]) || std::fabs(dv - f[3]) > 0.0005f * std::fabs(f[3])) return false;
    const int x0 = static_cast<int>(rec[2] & 0xFFFFu), y0 = static_cast<int>(rec[2] >> 16), x1 = static_cast<int>(rec[3] & 0xFFFFu), y1 = static_cast<int>(rec[3] >> 16);
    const auto texel = [](float a, float b, float origin, float span, int p) {
        return static_cast<int>(std::floor((a + (b - a) * ((static_cast<float>(p) - origin) / span)) / 16.0f));
    };
    for (const int y : {y0, y1})
        if (texel(uv[1], uv[4], f[1], f[3], y) != y) return false;
    const int ox = texel(uv[0], uv[3], f[0], f[2], x0) - x0;
    if (texel(uv[0], uv[3], f[0], f[2], x1) - x1 != ox) return false;
    const auto wide = [](std::uint32_t psm) { return psm == PSMCT32 || psm == PSMCT24 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH; };
    if (ox == 0) return tpsm == fpsm || (wide(fpsm) && wide(tpsm));
    const bool half = fpsm == PSMCT16 || fpsm == PSMCT16S;
    return half && tpsm == fpsm && (ox == 8 || ox == -8) && x1 - x0 < 8 && (x0 & 8) == (x1 & 8) && ((x0 ^ 8) == x0 + ox);
}

Range read_range(const std::uint32_t *rec, const std::uint32_t *setup, const Range &whole) {
    if (rec[1] != 1 || !(setup[0] & 16u)) return whole;
    float uv[6];
    std::memcpy(uv, rec + 15, sizeof uv);
    const int u0 = static_cast<int>(std::floor(std::min(uv[0], uv[3]) / 16.0f)) - 1, u1 = static_cast<int>(std::ceil(std::max(uv[0], uv[3]) / 16.0f)) + 1;
    const int v0 = static_cast<int>(std::floor(std::min(uv[1], uv[4]) / 16.0f)) - 1, v1 = static_cast<int>(std::ceil(std::max(uv[1], uv[4]) / 16.0f)) + 1;
    const int tw = std::max(1 << (setup[15] & 0xFFu), static_cast<int>(setup[18] >> 16) + 1), th = std::max(1 << (setup[15] >> 8), static_cast<int>(setup[19] >> 16) + 1);
    if (u0 < 0 || v0 < 0 || u1 >= tw || v1 >= th) return whole;
    return region(setup[12], setup[13], setup[14], u0, v0, u1, v1);
}

Range pages(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1) {
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    const std::uint64_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    const auto page = [&](int x, int y) {
        return static_cast<std::uint64_t>(bp) * 256 + (static_cast<std::uint64_t>(std::max(x, 0)) / pw + static_cast<std::uint64_t>(std::max(y, 0)) / ph * per_row) * 8192;
    };
    Range r;
    r.add(page(x0, y0), page(x1, y1) + 8192);
    return r;
}

void mark_rendered(const Range &r) {
    for (std::uint64_t at = r.lo; at < r.hi; at += 8192) g_rendered[(at >> 13) & 511u] = true;
}

bool rendered(const Range &r) {
    for (std::uint64_t at = r.lo; at < r.hi; at += 8192)
        if (g_rendered[(at >> 13) & 511u]) return true;
    return false;
}

struct Decode {
    std::uint32_t setup, offset, words;
};
std::vector<Decode> g_decodes;

void plan_decodes(std::uint32_t prims) {
    Batch &b = g_batch;
    g_decodes.clear();
    if (!g_decode || prims <= kDecodePrims) return;
    const std::uint32_t setups = static_cast<std::uint32_t>(b.setups.size() / kSetupWords);
    static const int kKey[] = {12, 13, 14, 15, 16, 17, 20, 22};
    for (std::uint32_t i = 0; i < setups; ++i) {
        std::uint32_t *w = b.setups.data() + i * kSetupWords;
        if (!(w[0] & 2u)) continue;
        bool shared = false;
        for (const Decode &d : g_decodes) {
            const std::uint32_t *o = b.setups.data() + d.setup * kSetupWords;
            bool same = (o[0] & 32768u) == (w[0] & 32768u);
            for (int k : kKey) same = same && o[k] == w[k];
            if (same) {
                w[24] = d.offset;
                shared = true;
                break;
            }
        }
        if (shared) continue;
        const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
        const std::uint32_t mu = (w[7] >> 24) & 3u, mv = (w[7] >> 26) & 3u;
        const auto inside = [](std::uint32_t mode, std::uint32_t region, std::uint32_t size) { return mode < 2 || ((region & 0x3FFu) < (1u << size) && (region >> 16) < (1u << size)); };
        if (!inside(mu, w[18], tw) || !inside(mv, w[19], th)) continue;
        const std::uint32_t words = 1u << (tw + th);
        if (g_decoded_used + words > kDecodedWords) continue;
        if (g_scale > 1 && rendered(pages(w[12], w[13], w[14], 0, 0, (1 << tw) - 1, (1 << th) - 1))) continue;
        w[24] = g_decoded_used;
        g_decodes.push_back({i, g_decoded_used, words});
        g_decoded_used += words;
    }
}

std::uint32_t snapshot_batch(std::uint32_t prims, std::uint32_t &lo, std::uint32_t &hi) {
    Batch &b = g_batch;
    lo = hi = 0;
    if (g_batch_reads.empty()) return 0;
    const Range fb = pages(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);
    const Range z = pages(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
    const auto written = [&](const Range &t) { return t.overlaps(fb.lo, fb.hi) || (b.zwrite && t.overlaps(z.lo, z.hi)); };
    bool any = false;
    for (const Range &t : g_batch_reads) any = any || written(t);
    if (!any) return 0;
    Range shared;
    for (std::uint32_t i = 0; i < prims; ++i) {
        const std::uint32_t *rec = b.prims.data() + i * kPrimWords;
        const std::uint32_t *setup = b.setups.data() + rec[0] * kSetupWords;
        if (!(setup[0] & 2u) || reads_own_word(rec, setup)) continue;
        const int tw = std::max(1 << (setup[15] & 0xFFu), static_cast<int>(setup[18] >> 16) + 1), th = std::max(1 << (setup[15] >> 8), static_cast<int>(setup[19] >> 16) + 1);
        const Range t = read_range(rec, setup, region(setup[12], setup[13], setup[14], 0, 0, tw - 1, th - 1));
        for (const Range *w : {&fb, b.zwrite ? &z : nullptr})
            if (w && t.overlaps(w->lo, w->hi)) shared.add(std::max(t.lo, w->lo), std::min(t.hi, w->hi));
    }
    if (shared.lo >= shared.hi) return 0;
    lo = static_cast<std::uint32_t>(std::min<std::uint64_t>(shared.lo, kMemorySize) / 4);
    hi = static_cast<std::uint32_t>(std::min<std::uint64_t>(shared.hi, kMemorySize) / 4);
    if (hi <= lo) return 0;
    const std::uint32_t words = (hi - lo) * g_scale * g_scale;
    dispatch_linear(kSnapshot, words, push_params({lo, words}));
    return words;
}

void note_raster(std::uint32_t prims, std::uint32_t tiles, std::uint32_t entries, std::uint32_t snapshot) {
    if (g_bench.capturing) {
        const Batch &b = g_batch;
        BenchInfo info;
        info.index = g_commands.size();
        info.prims = prims;
        info.tiles = tiles;
        info.entries = entries;
        info.snapshot = snapshot;
        info.setups = static_cast<std::uint32_t>(b.setups.size() / kSetupWords);
        info.fpsm = b.setups[3];
        info.tpsm = b.setups[14];
        for (std::uint32_t i = 0; i < prims; ++i) {
            const std::uint32_t *rec = b.prims.data() + i * kPrimWords;
            const std::uint32_t flags = b.setups[rec[0] * kSetupWords];
            ++info.kinds[rec[1] & 3u];
            const double bw = static_cast<double>((rec[3] & 0xFFFFu) - (rec[2] & 0xFFFFu) + 1), bh = static_cast<double>((rec[3] >> 16) - (rec[2] >> 16) + 1);
            info.bbox += bw * bh;
            info.area += rec[1] == 0 ? std::fabs(0.5 / static_cast<double>(u2f(rec[10]))) : bw * bh;
            info.textured += (flags & 2u) ? 1u : 0u;
            info.blended += (flags & 8u) ? 1u : 0u;
            info.ztest += (flags & 512u) ? 1u : 0u;
            info.zwrite += ((flags & 512u) && !(flags & 32u)) ? 1u : 0u;
            info.atest += (flags & 64u) ? 1u : 0u;
            info.bilinear += ((flags & 2u) && (flags & 16384u)) ? 1u : 0u;
            info.fog += (flags & 4u) ? 1u : 0u;
            info.date += (flags & 128u) ? 1u : 0u;
        }
        g_bench_info.push_back(info);
    }
    if (!g_profile_out) return;
    const Batch &b = g_batch;
    const std::uint32_t *first = b.setups.data();
    std::uint32_t textured = 0;
    for (std::uint32_t i = 0; i < prims; ++i) textured += (b.setups[b.prims[i * kPrimWords] * kSetupWords] & 2u) ? 1u : 0u;
    g_command_info.push_back({g_commands.size(), {prims, tiles, entries, snapshot, b.prims[1], first[3] | (first[14] << 8) | (first[6] << 16), first[0], textured}});
}

void flush_batch() {
    const rt_stats::Scope rt_scope(rt_stats::kGsBatch);  // PS2_RT_STATS
    Batch &b = g_batch;
    if (b.prims.empty()) {
        b.key = ~0ull;
        return;
    }
    const std::uint32_t prims = static_cast<std::uint32_t>(b.prims.size() / kPrimWords);
    g_touched.clear();
    g_spans.clear();
    g_span_start.resize(prims + 1);
    for (std::uint32_t i = 0; i < prims; ++i) {
        g_span_start[i] = static_cast<std::uint32_t>(g_spans.size());
        add_spans(b.prims.data() + i * kPrimWords, b.boxes[i * 2], b.boxes[i * 2 + 1]);
        for (std::size_t k = g_span_start[i]; k < g_spans.size(); ++k) {
            const Span &sp = g_spans[k];
            std::uint32_t t = static_cast<std::uint32_t>(sp.ty * g_tiles_per_row + sp.tx0);
            for (int tx = sp.tx0; tx <= sp.tx1; ++tx, ++t)
                if (!g_tile_count[t]++) g_touched.push_back(t);
        }
    }
    g_span_start[prims] = static_cast<std::uint32_t>(g_spans.size());
    plan_decodes(prims);
    const std::uint32_t prim_offset = arena_append(b.prims.data(), b.prims.size() * 4);
    const std::uint32_t setup_offset = arena_append(b.setups.data(), b.setups.size() * 4);
    for (const Decode &d : g_decodes) dispatch_linear(kDecode, d.words, push_params({setup_offset + d.setup * kSetupWords, d.offset, d.words}));
    std::uint32_t total = 0;
    for (std::uint32_t t : g_touched) total += g_tile_count[t];
    const std::uint32_t tiles = static_cast<std::uint32_t>(g_touched.size());
    const std::uint32_t tile_offset = static_cast<std::uint32_t>(g_arena.size());
    const std::uint32_t list_offset = tile_offset + tiles * 2 + 2;
    const std::uint32_t list_words = (total + 1) / 2;
    std::uint32_t *grown = g_arena.grow(tiles * 2 + 2 + list_words);
    if (list_words) grown[tiles * 2 + 2 + list_words - 1] = 0;
    std::uint32_t cursor = 0;
    for (std::uint32_t i = 0; i < tiles; ++i) {
        const std::uint32_t t = g_touched[i];
        grown[i * 2] = (t % static_cast<std::uint32_t>(g_tiles_per_row)) | ((t / static_cast<std::uint32_t>(g_tiles_per_row)) << 16);
        grown[i * 2 + 1] = cursor;
        g_tile_fill[t] = cursor;
        cursor += g_tile_count[t];
    }
    grown[tiles * 2] = 0;
    grown[tiles * 2 + 1] = cursor;
    auto *halves = reinterpret_cast<unsigned char *>(grown + tiles * 2 + 2);
    for (std::uint32_t i = 0; i < prims; ++i) {
        const auto index = static_cast<std::uint16_t>(i);
        for (std::uint32_t k = g_span_start[i]; k < g_span_start[i + 1]; ++k) {
            const Span &sp = g_spans[k];
            std::uint32_t t = static_cast<std::uint32_t>(sp.ty * g_tiles_per_row + sp.tx0);
            for (int tx = sp.tx0; tx <= sp.tx1; ++tx, ++t) std::memcpy(halves + 2u * g_tile_fill[t]++, &index, 2);
        }
    }
    for (std::uint32_t t : g_touched) g_tile_count[t] = 0;
    std::uint32_t snapshot_lo, snapshot_hi;
    const std::uint32_t snapshot = snapshot_batch(prims, snapshot_lo, snapshot_hi);
    const std::uint32_t param = push_params({tile_offset, prim_offset, setup_offset, tiles, list_offset, snapshot_lo, snapshot_hi});
    note_raster(prims, tiles, total, snapshot);
    if (g_batch_log) {
        if (g_batch_log_frame > 1 && frame_count() == g_batch_log_frame) std::fprintf(stderr, "[break] %s %u\n", kWhyName[g_why], prims);
        ++g_why_runs[g_why];
        g_why_prims[g_why] += prims;
        g_why = kWhyFlush;
    }
    g_commands.push_back({kRaster, std::min(tiles, 1024u), (tiles + 1023) / 1024, param});
    mark_rendered(pages(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy));
    if (b.zwrite) mark_rendered(pages(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy));
    b.prims.clear();
    b.setups.clear();
    b.boxes.clear();
    g_batch_reads.clear();
    b.key = ~0ull;
    b.minx = b.miny = 1 << 30;
    b.maxx = b.maxy = -1;
}

void batch_ranges() {
    Batch &b = g_batch;
    if (b.rx0 == b.minx && b.ry0 == b.miny && b.rx1 == b.maxx && b.ry1 == b.maxy) return;
    b.rx0 = b.minx;
    b.ry0 = b.miny;
    b.rx1 = b.maxx;
    b.ry1 = b.maxy;
    b.fb_range = region(b.fbp, b.fbw, b.fpsm, b.minx, b.miny, b.maxx, b.maxy);
    b.z_range = region(b.zbp, b.fbw, b.zpsm, b.minx, b.miny, b.maxx, b.maxy);
}

bool batch_conflict(const Range &r, bool clut) {
    Batch &b = g_batch;
    if (b.prims.empty()) return false;
    batch_ranges();
    if (b.fb_range.overlaps(r.lo, r.hi)) return true;
    if (b.zte && b.z_range.overlaps(r.lo, r.hi)) return true;
    if (!clut)
        for (const Range &t : g_batch_reads)
            if (t.overlaps(r.lo, r.hi)) return true;
    return false;
}

// H28: PS2_PRE_LOG=1 counts what the uploads and CLUT loads of each emit_pre cost in dispatches (each is one compute
// dispatch with a barrier after it: at 9x6 213 upload and 153 CLUT dispatches per picture, a few microseconds each) and
// what an exact reordering could save, once a second: [pre] ... Counting only, nothing changes.
//   dead: an upload whose pixels a later upload of the same place (base, width, format) all writes again with no CLUT
//   load in between reading them (only CLUT loads read GS memory inside one emit_pre: a draw or anything else that
//   reads it emits first); direct: a CLUT load whose entries all come from one upload in the same emit_pre (its
//   bytes are on the CPU: the entries could be handed over instead of read from GS memory); layered: the dispatches
//   when each op runs in the first upload / CLUT dispatch after the ops it depends on (dead uploads dropped),
//   +direct: the same with the direct CLUT loads reading nothing.
const bool g_pre_log = std::getenv("PS2_PRE_LOG") != nullptr;
struct PreStats {
    std::uint64_t emits = 0, uploads = 0, texels = 0, texels4 = 0, texels8 = 0, cluts = 0, dispatches = 0, dead = 0, dead_texels = 0, direct = 0,
                  layered = 0, layered_direct = 0, frame = 0;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
} g_pre_stats;

// the pixels an upload op writes in whole rows (its first and last rows can be partial)
bool full_rows(const PreOp &o, std::uint32_t &x0, std::uint32_t &y0, std::uint32_t &x1, std::uint32_t &y1) {
    const std::uint32_t rrw = std::max<std::uint32_t>(o.rec[5], 1u), done = o.rec[6], pixels = o.rec[7];
    std::uint32_t first = (done + rrw - 1) / rrw, end = (done + pixels) / rrw;
    if (end <= first) return false;
    x0 = o.rec[3];
    x1 = o.rec[3] + rrw - 1;
    y0 = o.rec[4] + first;
    y1 = o.rec[4] + end - 1;
    return x1 < 2048 && y1 < 2048;
}

bool same_place(const PreOp &a, const PreOp &b) { return a.rec[0] == b.rec[0] && a.rec[1] == b.rec[1] && a.rec[2] == b.rec[2]; }

// the pixel rectangle a CLUT load reads (csm 0: the 16x16 or 8x2 block at 0,0 of a page; csm 1: one row)
void clut_rect(const PreOp &c, std::uint32_t &x0, std::uint32_t &y0, std::uint32_t &x1, std::uint32_t &y1) {
    const bool eight = c.rec[6] != 0;
    if (c.rec[4]) {
        x0 = c.rec[8] * 16;
        x1 = x0 + (eight ? 255 : 15);
        y0 = y1 = c.rec[9];
    } else {
        x0 = y0 = 0;
        x1 = eight ? 15 : 7;
        y1 = eight ? 15 : 1;
    }
}

void pre_stats() {
    PreStats &st = g_pre_stats;
    const std::size_t n = g_pre.size();
    ++st.emits;
    std::vector<char> dead(n, 0), direct(n, 0);
    for (std::size_t k = 0; k < n; ++k) {
        const PreOp &o = g_pre[k];
        if (o.clut) {
            ++st.cluts;
            // direct: the last earlier op touching its range is an upload of the same base and format covering its rect
            std::uint32_t x0, y0, x1, y1;
            clut_rect(o, x0, y0, x1, y1);
            for (std::size_t j = k; j-- > 0;) {
                const PreOp &u = g_pre[j];
                if (u.clut || !u.range.overlaps(o.range.lo, o.range.hi)) continue;
                std::uint32_t ux0, uy0, ux1, uy1;
                if (u.rec[0] == o.rec[2] && u.rec[2] == o.rec[3] && (o.rec[4] == 0 || u.rec[1] == o.rec[7]) && full_rows(u, ux0, uy0, ux1, uy1) &&
                    ux0 <= x0 && x1 <= ux1 && uy0 <= y0 && y1 <= uy1)
                    direct[k] = 1;
                break;
            }
            st.direct += direct[k];
            continue;
        }
        ++st.uploads;
        st.texels += o.rec[7];
        const std::uint32_t bpp = o.rec[10] & 0xFFu;
        if (bpp == 4) st.texels4 += o.rec[7];
        if (bpp == 8) st.texels8 += o.rec[7];
        for (std::size_t j = k + 1; j < n; ++j) {
            const PreOp &l = g_pre[j];
            if (l.clut) {
                if (l.range.overlaps(o.range.lo, o.range.hi)) break;  // read before it is written again
                continue;
            }
            std::uint32_t x0, y0, x1, y1;
            if (same_place(o, l) && full_rows(l, x0, y0, x1, y1) && x0 <= o.x0 && o.x1 <= x1 && y0 <= o.y0 && o.y1 <= y1 && !(o.image && o.image == l.image)) {
                dead[k] = 1;
                break;
            }
        }
        st.dead += dead[k];
        if (dead[k]) st.dead_texels += o.rec[7];
    }
    // the dispatches today (emit_pre's grouping, below)
    for (std::size_t i = 0; i < n;) {
        std::size_t j = i + 1;
        while (j < n && g_pre[j].clut == g_pre[i].clut) {
            bool overlap = false;
            if (!g_pre[i].clut)
                for (std::size_t k = i; k < j && !overlap; ++k) overlap = uploads_overlap(g_pre[k], g_pre[j]);
            if (overlap) break;
            ++j;
        }
        ++st.dispatches;
        i = j;
    }
    // layered: slots alternate upload (even) and CLUT (odd); CLUT loads keep their order (the slot ring)
    for (int with_direct = 0; with_direct < 2; ++with_direct) {
        std::vector<int> slot(n, -1);
        int last_clut = -1, top = -1;
        std::vector<char> used;
        for (std::size_t k = 0; k < n; ++k) {
            const PreOp &o = g_pre[k];
            if (!o.clut && dead[k]) continue;
            int need = o.clut ? last_clut : 0;
            for (std::size_t j = 0; j < k; ++j) {
                if (slot[j] < 0) continue;
                const PreOp &p = g_pre[j];
                bool dep = false;
                if (o.clut) dep = !p.clut && !(with_direct && direct[k]) && p.range.overlaps(o.range.lo, o.range.hi);
                else if (p.clut) dep = !(with_direct && direct[j]) && p.range.overlaps(o.range.lo, o.range.hi);
                else dep = uploads_overlap(p, o);
                if (dep) need = std::max(need, slot[j] + 1);
            }
            int s = std::max(need, 0);
            if ((s & 1) != (o.clut ? 1 : 0)) ++s;
            slot[k] = s;
            if (o.clut) last_clut = s;
            if (static_cast<int>(used.size()) <= s) used.resize(s + 1, 0);
            used[s] = 1;
            top = std::max(top, s);
        }
        std::uint64_t count = 0;
        for (char u : used) count += u;
        (with_direct ? st.layered_direct : st.layered) += count;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - st.since >= std::chrono::seconds(1)) {
        const std::uint64_t f = frame_count(), frames = std::max<std::uint64_t>(1, f - st.frame);
        const double d = static_cast<double>(frames);
        std::fprintf(stderr,
                     "[pre] frame %llu, per frame: %.1f emits, %.1f uploads (%.0f texels, 4-bit %.0f, 8-bit %.0f), %.1f CLUT loads | dispatches %.1f, "
                     "dead uploads %.1f (%.0f texels), direct CLUT loads %.1f, layered %.1f, +direct %.1f\n",
                     static_cast<unsigned long long>(f), st.emits / d, st.uploads / d, st.texels / d, st.texels4 / d, st.texels8 / d, st.cluts / d,
                     st.dispatches / d, st.dead / d, st.dead_texels / d, st.direct / d, st.layered / d, st.layered_direct / d);
        const std::uint64_t keep = f;
        st = PreStats{};
        st.frame = keep;
        st.since = now;
    }
}

void emit_pre() {
    std::size_t i = 0;
    if (g_pre_log && !g_pre.empty()) pre_stats();
    while (i < g_pre.size()) {
        const bool clut = g_pre[i].clut;
        std::size_t j = i + 1;
        while (j < g_pre.size() && g_pre[j].clut == clut) {
            bool overlap = false;
            if (!clut)
                for (std::size_t k = i; k < j && !overlap; ++k) overlap = uploads_overlap(g_pre[k], g_pre[j]);
            if (overlap) break;
            ++j;
        }
        const std::uint32_t count = static_cast<std::uint32_t>(j - i);
        std::uint32_t *records = g_arena.grow(count * 12u);
        const std::uint32_t offset = static_cast<std::uint32_t>(records - g_arena.data());
        std::uint32_t total = 0;
        for (std::size_t k = i; k < j; ++k) {
            std::memcpy(records + (k - i) * 12, g_pre[k].rec, sizeof g_pre[k].rec);
            if (!clut) {
                records[(k - i) * 12 + 11] = total;
                total += g_pre[k].rec[7];
            }
        }
        if (clut) g_commands.push_back({kLoadClut, 1, 1, push_params({offset, count})});
        else dispatch_linear(kUpload, total, push_params({offset, count, total}));
        i = j;
    }
    g_pre.clear();
}

void emit_all() {
    emit_pre();
    flush_batch();
}

void queue_pre(const PreOp &op) {
    g_why = op.clut ? kWhyClut : kWhyUpload;
    if (batch_conflict(op.range, op.clut)) emit_all();
    g_why = kWhyFlush;
    g_pre.push_back(op);
}

void submit(WGPUTextureView present_view);

// (H127, NATIVE_ENGINE_PLAN.md phase 2) Deferred GS-memory writes: with set_defer_writes on (a game port's choice;
// PS2_GS_DEFER=0 never), the image transfers' uploads and the CLUT loads are kept here, in order, with their bytes, instead
// of being dispatched - only the host's GPU work waits; everything the EE sees (the transfer's completion, GIF / path-3
// state, CSR, interrupts) is gs.cpp's and stays as it was. They run (after the batched primitives and pre-ops before them,
// then in their own order) when something touches GS memory they may write: an emulated primitive, a local copy and the
// display read of GS memory (all of them), a download to the EE or native work that names its range (those overlapping it,
// by the GS pages of each op's own layout: region(), and every older op), a state save (all); a state load drops them.
// Dropped unread: an upload whose every GS block (256 bytes, in its own PSM's block layout) newer uploads wrote wholly again
// with no queued CLUT load reading it before (a CLUT load pins the uploads its source blocks hold); every older CLUT load
// when a CT32 8-bit one rewrites the whole CLUT buffer. The bytes go once into a 64 MB ring (an op still queued when it comes round runs first); over
// 16384 ops the oldest half run. In a race the game streams ~2 MB of textures into GS memory a tick that nothing reads (the native renderer
// decodes textures from EE memory): they never run. PS2_GS_DEFER_LOG=1: once a second, what was deferred, dropped and run.
struct Deferred {
    PreOp op;
    std::uint64_t ring = 0, size = 0;    // an upload's data: g_ring from ring (mod its size), size bytes (rec[8] set when it runs)
    std::uint32_t blo = 0, bhi = 0;      // the GS blocks it may write / read: [blo, bhi) (exact within one page, else whole pages)
    std::uint64_t serial = 0;
    std::uint32_t live = 0;              // an upload: its touched blocks not yet wholly written again; a CLUT load: its CLUT units
    std::uint32_t pins = 0;              // queued CLUT loads that read it
    std::vector<std::uint64_t> pinned;   // a CLUT load: the uploads it pins
};
std::list<Deferred> g_deferred;
// serial -> its entry (the low 16 bits; checked against the entry's serial: an op older than 65536 newer ones is not found)
std::vector<std::list<Deferred>::iterator> g_by_serial;
std::vector<bool> g_by_used(65536, false);
// (H127 round 2) the uploads' bytes, written once into a ring: an op still queued when the ring comes round to it runs first
const std::uint64_t kRingBytes = 64ull << 20;
std::vector<std::uint8_t> g_ring;
std::uint64_t g_ring_head = 0;
std::unordered_map<std::uint64_t, std::uint64_t> g_rect_ops;  // (place, rectangle) -> the queued upload last written there
std::vector<std::vector<std::uint64_t>> g_page_owners(512);  // per GS page (8 KB): the queued uploads touching it since it was last wholly written
std::uint64_t g_clut_owner[32] = {};
std::vector<std::uint64_t> g_clut_reader;  // per CLUT slot: the queued CLUT load that starts from it (its rec[0])  // per 32-byte unit of the GS CLUT buffer: the queued CLUT load that wrote it last
std::uint64_t g_deferred_bytes = 0, g_defer_serial = 0;
bool g_defer = false;
const bool g_defer_never = [] { const char *v = std::getenv("PS2_GS_DEFER"); return v && *v == '0'; }();
constexpr std::size_t kDeferMaxOps = 16384;
const bool g_defer_log = [] { const char *v = std::getenv("PS2_GS_DEFER_LOG"); return v && *v == '1'; }();
enum DeferWhy { kDeferDraw, kDeferCopy, kDeferDisplay, kDeferDownload, kDeferExternal, kDeferExternalRange, kDeferState, kDeferCap, kDeferPort, kDeferWhys };
const char *const kDeferWhyName[kDeferWhys] = {"emulated draw", "local copy", "display of GS memory", "download", "native work (all)", "native work (range)",
                                               "state save", "cap", "port"};
struct DeferStats {
    std::uint64_t deferred = 0, dropped = 0, dropped_clut = 0, ran = 0, flushes[kDeferWhys] = {}, ran_by[kDeferWhys] = {}, ns = 0, bytes = 0;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
} g_defer_stats;

std::uint64_t g_dt[6] = {};  // (debugging: defer_body's sections, ns)
void defer_log() {
    if (!g_defer_log) return;
    DeferStats &st = g_defer_stats;
    const auto now = std::chrono::steady_clock::now();
    if (now - st.since < std::chrono::seconds(1)) return;
    std::string line;
    std::uint64_t cluts = 0, live = 0, pinned = 0, psms[64] = {};
    for (const Deferred &d : g_deferred) {
        if (d.op.clut) ++cluts;
        else if (d.live) ++live, ++psms[d.op.rec[2] & 63u];
        else if (d.pins) ++pinned;
    }
    line += " [queue: " + std::to_string(cluts) + " CLUT loads, " + std::to_string(live) + " uploads live (psm";
    for (int k = 0; k < 64; ++k)
        if (psms[k]) line += " " + std::to_string(k) + ":" + std::to_string(psms[k]);
    line += "), " + std::to_string(pinned) + " only pinned]";
    for (int k = 0; k < kDeferWhys; ++k)
        if (st.flushes[k]) line += std::string(" ") + kDeferWhyName[k] + " " + std::to_string(st.flushes[k]) + "x/" + std::to_string(st.ran_by[k]) + " ops;";
    std::fprintf(stderr, "[gs-defer] defer() %.2f ms, %.1f MB copied in the last second (pages %.2f, full %.2f, place %.2f, owners %.2f, copy %.2f, drops %.2f)\n",
                 st.ns / 1e6, st.bytes / 1048576.0, g_dt[0] / 1e6, g_dt[1] / 1e6, g_dt[2] / 1e6, g_dt[3] / 1e6, g_dt[4] / 1e6, g_dt[5] / 1e6);
    for (std::uint64_t &v : g_dt) v = 0;
    std::fprintf(stderr, "[gs-defer] frame %llu, last second: deferred %llu, dropped %llu uploads + %llu CLUT loads, ran %llu, waiting %zu (%.1f MB); ran by:%s\n",
                 static_cast<unsigned long long>(frame_count()), static_cast<unsigned long long>(st.deferred), static_cast<unsigned long long>(st.dropped),
                 static_cast<unsigned long long>(st.dropped_clut), static_cast<unsigned long long>(st.ran), g_deferred.size(),
                 static_cast<double>(g_deferred_bytes) / 1048576.0, line.c_str());
    st = DeferStats{};
    st.since = now;
}

Deferred *defer_find(std::uint64_t serial) {
    const std::size_t k = serial & 0xFFFFu;
    return g_by_used[k] && g_by_serial[k]->serial == serial ? &*g_by_serial[k] : nullptr;
}
void defer_index(std::list<Deferred>::iterator it) {
    if (g_by_serial.empty()) g_by_serial.resize(65536);
    const std::size_t k = it->serial & 0xFFFFu;
    g_by_serial[k] = it, g_by_used[k] = true;
}
void defer_erase(std::list<Deferred>::iterator it) {
    if (!it->op.clut) g_deferred_bytes -= it->size;
    const std::size_t k = it->serial & 0xFFFFu;
    if (g_by_used[k] && g_by_serial[k] == it) g_by_used[k] = false;
    g_deferred.erase(it);
}
std::list<Deferred>::iterator defer_iter(std::uint64_t serial) { return g_by_serial[serial & 0xFFFFu]; }
const int g_defer_drop = [] { const char *v = std::getenv("PS2_GS_DEFER_DROP"); return v && *v ? std::atoi(v) : 3; }();  // (debugging: bit 0 uploads, bit 1 CLUT loads)

// The GS blocks a rectangle of psm pixels from base block bp may touch, as [lo, hi): within one page exactly the block ids
// its block rows / columns reach (gs.cpp's block layouts), else every block of the pages it spans (from bp)
const int kSBlock32[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
const int kSBlockZ32[4][8] = {{24, 25, 28, 29, 8, 9, 12, 13}, {26, 27, 30, 31, 10, 11, 14, 15}, {16, 17, 20, 21, 0, 1, 4, 5}, {18, 19, 22, 23, 2, 3, 6, 7}};
const int kSBlock16[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15}, {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
void block_span(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1,
                std::uint32_t &lo, std::uint32_t &hi) {
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    const std::uint32_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    if (x1 >= 2048 || y1 >= 2048 || x0 > x1 || y0 > y1) { lo = 0, hi = 1u << 30; return; }
    const std::uint32_t first = bp + (x0 / pw + y0 / ph * per_row) * 32, last = bp + (x1 / pw + y1 / ph * per_row) * 32 + 31;
    lo = first, hi = last + 1;
    if (x0 / pw != x1 / pw || y0 / ph != y1 / ph) return;  // several pages: all their blocks
    int bwid = 8, bhgt = 8, cols = 8;
    const int *table = &kSBlock32[0][0];
    switch (psm) {
    case PSMZ32: case PSMZ24: table = &kSBlockZ32[0][0]; break;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: bwid = 16, cols = 4, table = &kSBlock16[0][0]; break;  // (16S / Z16: the span of kBlock16's ids is the same set's)
    case PSMT8: bwid = 16, bhgt = 16; break;
    case PSMT4: bwid = 32, bhgt = 16, cols = 4, table = &kSBlock16[0][0]; break;
    default: break;
    }
    if (psm == PSMCT16S || psm == PSMZ16 || psm == PSMZ16S) return;  // (other layouts: the whole page, conservative)
    int mn = 32, mx = -1;
    for (std::uint32_t by = (y0 % ph) / bhgt; by <= (y1 % ph) / bhgt; ++by)
        for (std::uint32_t bx = (x0 % pw) / bwid; bx <= (x1 % pw) / bwid; ++bx) {
            const int id = table[by * cols + bx];
            mn = std::min(mn, id), mx = std::max(mx, id);
        }
    lo = first + static_cast<std::uint32_t>(mn), hi = first + static_cast<std::uint32_t>(mx) + 1;
}

// The GS pages (8 KB: 512 in GS memory) a rectangle of psm pixels (rows y0..y1, x0..x1) from base block bp reaches (touched)
// and those it writes wholly (full: only with whole rows, a page-aligned base and a format that writes every bit).
void psm_pages(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1,
               bool whole_rows, std::vector<std::uint16_t> &touched, std::vector<std::uint16_t> &full) {
    touched.clear(), full.clear();
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    bool partial = psm == PSMCT24 || psm == PSMZ24 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH;
    switch (psm) {
    case PSMCT32: case PSMCT24: case PSMZ32: case PSMZ24: case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: case PSMT8: case PSMT4:
    case PSMT8H: case PSMT4HL: case PSMT4HH: break;
    default: partial = true; break;
    }
    if (x1 >= 2048 || y1 >= 2048 || x0 > x1 || y0 > y1) {  // (odd: every page, none whole)
        for (std::uint32_t q = 0; q < 512; ++q) touched.push_back(static_cast<std::uint16_t>(q));
        return;
    }
    const std::uint32_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    const bool aligned = (bp & 31u) == 0;
    for (std::uint32_t py = y0 / ph; py <= y1 / ph; ++py)
        for (std::uint32_t px = x0 / pw; px <= x1 / pw; ++px) {
            const std::uint32_t first = bp + (px + py * per_row) * 32;  // its 32 blocks: first .. first + 31
            touched.push_back(static_cast<std::uint16_t>((first >> 5) & 511u));
            if (!aligned) {
                touched.push_back(static_cast<std::uint16_t>(((first >> 5) + 1) & 511u));
                continue;
            }
            if (whole_rows && !partial && px * pw >= x0 && (px + 1) * pw - 1 <= x1 && py * ph >= y0 && (py + 1) * ph - 1 <= y1)
                full.push_back(static_cast<std::uint16_t>((first >> 5) & 511u));
        }
}

// an upload no longer needed: dropped once no queued CLUT load reads it
void defer_maybe_drop(std::uint64_t serial) {
    if (!(g_defer_drop & 1)) return;
    Deferred *d = defer_find(serial);
    if (!d || d->op.clut || d->live || d->pins) return;
    ++g_defer_stats.dropped;
    defer_erase(defer_iter(serial));
}
void defer_unpin(const Deferred &clut) {
    for (std::uint64_t s : clut.pinned) {
        Deferred *d = defer_find(s);
        if (!d) continue;
        if (d->pins) --d->pins;
        defer_maybe_drop(s);
    }
}

// runs the oldest `count` deferred ops (after the pending batch and pre-ops: they came before them)
void defer_run(std::size_t count, DeferWhy why) {
    count = std::min(count, g_deferred.size());
    if (!count) return;
    emit_all();
    ++g_defer_stats.flushes[why];
    g_defer_stats.ran_by[why] += count;
    g_defer_stats.ran += count;
    for (std::size_t k = 0; k < count; ++k) {
        Deferred &d = g_deferred.front();
        if (d.op.clut) {
            if (g_clut_loads + 2 >= kClutSlots) {
                emit_pre();
                submit(nullptr);
            }
            ++g_clut_loads;
            for (std::uint64_t s : d.pinned)  // (the uploads it reads are older: already run)
                if (Deferred *u = defer_find(s); u && u->pins) --u->pins;
        } else {
            d.op.rec[8] = arena_append(g_ring.data() + d.ring % kRingBytes, d.size);
        }
        g_pre.push_back(d.op);
        defer_erase(g_deferred.begin());
    }
    emit_pre();
}
void defer_flush(DeferWhy why) { defer_run(g_deferred.size(), why); }
// the ops up to the last one that may write [lo, hi)
void defer_touch(std::uint64_t lo, std::uint64_t hi, DeferWhy why) {
    std::size_t n = 0, upto = 0;
    for (const Deferred &d : g_deferred) {
        ++n;
        if (!d.op.clut && d.op.range.overlaps(lo, hi)) upto = n;
    }
    defer_run(upto, why);
}

bool full_rows(const PreOp &o, std::uint32_t &x0, std::uint32_t &y0, std::uint32_t &x1, std::uint32_t &y1);
void clut_rect(const PreOp &c, std::uint32_t &x0, std::uint32_t &y0, std::uint32_t &x1, std::uint32_t &y1);
void defer_body(PreOp op, const std::uint8_t *bytes, std::size_t n);
void defer(PreOp op, const std::uint8_t *bytes, std::size_t n) {
    const auto t0 = std::chrono::steady_clock::now();
    defer_body(op, bytes, n);
    g_defer_stats.ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    g_defer_stats.bytes += n;
}
struct DtMark {
    std::chrono::steady_clock::time_point t = std::chrono::steady_clock::now();
    void at(int k) { const auto n = std::chrono::steady_clock::now(); g_dt[k] += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(n - t).count()); t = n; }
};
void defer_body(PreOp op, const std::uint8_t *bytes, std::size_t n) {
    DtMark dt;
    static std::vector<std::uint16_t> touched, full, reach;
    static std::vector<std::uint64_t> superseded;
    Deferred d;
    d.op = op;
    d.serial = ++g_defer_serial;
    superseded.clear();
    if (!op.clut) {
        std::uint32_t fx0, fy0, fx1, fy1;
        const bool whole = full_rows(op, fx0, fy0, fx1, fy1);
        psm_pages(op.rec[0], op.rec[1], op.rec[2], op.x0, op.y0, op.x1, op.y1, false, reach, full);  // its rows (first / last may be partial)
        if (whole) psm_pages(op.rec[0], op.rec[1], op.rec[2], fx0, fy0, fx1, fy1, true, touched, full);
        else full.clear();
        dt.at(0);
        for (std::uint16_t q : full) {  // older uploads' pages wholly written again
            for (std::uint64_t s : g_page_owners[q])
                if (Deferred *o = defer_find(s); o && !o->op.clut && o->live) --o->live, superseded.push_back(s);
            g_page_owners[q].clear();
        }
        // the older upload last written to exactly this place (base, width, format) and rectangle (palettes, small textures:
        // less than a page)
        const auto rect_key = [&](std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
            std::uint64_t h = op.rec[0] | static_cast<std::uint64_t>(op.rec[1]) << 14 | static_cast<std::uint64_t>(op.rec[2]) << 20;
            h = h * 0x9E3779B97F4A7C15ull ^ (x0 | static_cast<std::uint64_t>(y0) << 11 | static_cast<std::uint64_t>(x1) << 22 | static_cast<std::uint64_t>(y1) << 33);
            return h * 0xBF58476D1CE4E5B9ull;
        };
        if (whole && fx0 == op.x0 && fx1 == op.x1 && fy0 == op.y0 && fy1 == op.y1) {
            std::uint64_t &last = g_rect_ops[rect_key(fx0, fy0, fx1, fy1)];
            if (Deferred *o = last ? defer_find(last) : nullptr;
                o && !o->op.clut && o->live && o->op.rec[0] == op.rec[0] && o->op.rec[1] == op.rec[1] && o->op.rec[2] == op.rec[2] &&
                o->op.x0 == fx0 && o->op.x1 == fx1 && o->op.y0 == fy0 && o->op.y1 == fy1 && !(o->op.image && o->op.image == op.image)) {
                o->live = 0;
                superseded.push_back(last);
            }
            last = d.serial;
            if (g_rect_ops.size() > 65536) g_rect_ops.clear();  // (stale keys: only a lost chance to drop)
        }
        std::sort(reach.begin(), reach.end());
        reach.erase(std::unique(reach.begin(), reach.end()), reach.end());
        for (std::uint16_t q : reach) {
            std::vector<std::uint64_t> &owners = g_page_owners[q];
            if (owners.size() > 64) {  // (the gone ones out now and then)
                std::size_t w = 0;
                for (std::uint64_t s : owners)
                    if (defer_find(s)) owners[w++] = s;
                owners.resize(w);
            }
            owners.push_back(d.serial);
        }
        d.live = static_cast<std::uint32_t>(reach.size());
        block_span(op.rec[0], op.rec[1], op.rec[2], op.x0, op.y0, op.x1, op.y1, d.blo, d.bhi);
        dt.at(3);
        if (g_ring.empty()) g_ring.resize(kRingBytes);
        if (g_ring_head % kRingBytes + n > kRingBytes) g_ring_head += kRingBytes - g_ring_head % kRingBytes;  // (never split)
        {  // the ops whose bytes it would overwrite run first (the oldest: ring order is queue order)
            std::size_t k = 0;
            for (const Deferred &o : g_deferred) {
                if (!o.op.clut && o.ring + kRingBytes >= g_ring_head + n) break;
                ++k;
            }
            while (k && !g_deferred.empty()) {  // (CLUT loads before the last such upload run with it)
                auto it = std::next(g_deferred.begin(), static_cast<std::ptrdiff_t>(k - 1));
                if (!it->op.clut) break;
                --k;
            }
            defer_run(k, kDeferCap);
        }
        d.ring = g_ring_head, d.size = n;
        std::memcpy(g_ring.data() + g_ring_head % kRingBytes, bytes, n);
        g_ring_head += n;
        g_deferred_bytes += n;
        g_deferred.push_back(std::move(d));
        defer_index(std::prev(g_deferred.end()));
        dt.at(4);
        for (std::uint64_t s : superseded) defer_maybe_drop(s);
        dt.at(5);
    } else {
        // the CLUT entries it writes, in units of 16 of gs.wgsl load_clut's 512 (a slot: CSM1 4-bit 16 at (CSA & 15) x 16,
        // 8-bit the first 256; CSM2 16 or 256 from CSA x 16, wrapping). A queued CLUT load whose every unit newer ones wrote
        // again is dead: the one after it in the slot ring then starts from its source slot instead (each load copies the
        // whole slot before it first), so the ring ends the same; its pins go
        const std::uint32_t csa = op.rec[5] & 31u;
        std::uint32_t units[32], count = 0;
        if (!op.rec[4]) {
            if (op.rec[6]) for (std::uint32_t u = 0; u < 16; ++u) units[count++] = u;
            else units[count++] = csa & 15u;
        } else {
            for (std::uint32_t u = 0; u < (op.rec[6] ? 16u : 1u); ++u) units[count++] = (csa + u) & 31u;
        }
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint64_t before = g_clut_owner[units[i]];
            g_clut_owner[units[i]] = d.serial;
            Deferred *o = before ? defer_find(before) : nullptr;
            if (!o || !o->op.clut || !o->live || !(g_defer_drop & 2)) continue;
            if (--o->live) continue;
            const std::uint32_t from = o->op.rec[0], to = o->op.rec[1];
            bool relinked = false;  // the next load in the ring (queued: the dead one has newer ones), or this one
            if (Deferred *next = g_clut_reader[to] ? defer_find(g_clut_reader[to]) : nullptr; next && next->op.clut && next->op.rec[0] == to) {
                next->op.rec[0] = from, g_clut_reader[from] = next->serial, g_clut_reader[to] = 0, relinked = true;
            } else if (d.op.rec[0] == to) {
                d.op.rec[0] = from, relinked = true;
            }
            if (!relinked) continue;  // (never: kept, it runs)
            const Deferred dead = std::move(*o);
            defer_erase(defer_iter(before));
            ++g_defer_stats.dropped_clut;
            defer_unpin(dead);
        }
        d.live = count;
        if (g_clut_reader.empty()) g_clut_reader.assign(kClutSlots, 0);
        g_clut_reader[d.op.rec[0]] = d.serial;
        std::uint32_t x0, y0, x1, y1;  // the uploads holding its source pages: pinned until it runs or dies
        clut_rect(op, x0, y0, x1, y1);
        const std::uint32_t cbw = op.rec[4] ? op.rec[7] : 1u;
        psm_pages(op.rec[2], cbw, op.rec[3], x0, y0, x1, y1, false, touched, full);
        std::uint32_t clo, chi;
        block_span(op.rec[2], cbw, op.rec[3], x0, y0, x1, y1, clo, chi);
        for (std::uint16_t q : touched)
            for (std::uint64_t s : g_page_owners[q])
                if (Deferred *u = defer_find(s); u && u->blo < chi && clo < u->bhi)
                    ++u->pins, d.pinned.push_back(s);
        g_deferred.push_back(std::move(d));
        defer_index(std::prev(g_deferred.end()));
    }
    ++g_defer_stats.deferred;
    if (g_deferred.size() > kDeferMaxOps) defer_run(g_deferred.size() - kDeferMaxOps / 2, kDeferCap);  // the oldest, down to half (bytes: the ring)
    defer_log();
}

std::uint64_t queue_upload(const std::uint8_t *bytes, std::size_t size, std::uint32_t lead_bits) {
    Image &im = g_image;
    const std::uint64_t bits = static_cast<std::uint64_t>(size) * 8;
    if (bits <= lead_bits) return 0;
    const std::uint32_t pixels = static_cast<std::uint32_t>(std::min<std::uint64_t>((bits - lead_bits) / im.bpp, im.total - im.done));
    if (!pixels) return 0;
    const std::uint64_t used = lead_bits + static_cast<std::uint64_t>(pixels) * im.bpp;
    PreOp op;
    const auto n = static_cast<std::size_t>((used + 7) / 8);
    std::uint32_t offset = 0, source = 0;
    if (g_defer) {
        const std::uint32_t rec[11] = {im.dbp, im.dbw, im.dpsm, im.dsax, im.dsay, im.rrw, im.done, pixels, 0, lead_bits, im.bpp};
        std::memcpy(op.rec, rec, sizeof rec);
        const std::uint32_t first = im.done / im.rrw, last = (im.done + pixels - 1) / im.rrw;
        op.range = region(im.dbp, im.dbw, im.dpsm, static_cast<int>(im.dsax), static_cast<int>(im.dsay + first), static_cast<int>(im.dsax + im.rrw - 1),
                          static_cast<int>(im.dsay + last));
        op.x0 = im.dsax, op.x1 = im.dsax + im.rrw - 1, op.y0 = im.dsay + first, op.y1 = im.dsay + last;
        op.image = im.id;
        defer(op, bytes, n);
        im.done += pixels;
        return used;
    }
    if (n >= kCacheMinBytes) {
        const std::uint64_t key = content_key(bytes, n);
        bool cached = cache_find(key, bytes, n, offset);
        if (!cached && ++g_cache_seen[key] >= 2) {
            cached = cache_insert(key, bytes, n, offset);
            // The ring cannot evict its oldest entry while the pending submit reads it. A texture drawn every frame
            // is read again before the next insert, so without a submit here the cache would take nothing new
            // once it wraps, and every upload from then on goes through the per-submit buffer.
            if (!cached && !g_cache_ring.empty() && g_cache_ring.front().used == g_serial) {
                emit_all();
                submit(nullptr);
                cached = cache_insert(key, bytes, n, offset);
            }
        }
        if (cached) source = 0x80000000u;
        if (g_cache_seen.size() > 65536) g_cache_seen.clear();
    }
    if (!source) offset = arena_append(bytes, n);
    const std::uint32_t rec[11] = {im.dbp, im.dbw, im.dpsm, im.dsax, im.dsay, im.rrw, im.done, pixels, offset, lead_bits, im.bpp | source};
    std::memcpy(op.rec, rec, sizeof rec);
    const std::uint32_t first = im.done / im.rrw, last = (im.done + pixels - 1) / im.rrw;
    op.range = region(im.dbp, im.dbw, im.dpsm, static_cast<int>(im.dsax), static_cast<int>(im.dsay + first), static_cast<int>(im.dsax + im.rrw - 1),
                      static_cast<int>(im.dsay + last));
    op.x0 = im.dsax;
    op.x1 = im.dsax + im.rrw - 1;
    op.y0 = im.dsay + first;
    op.y1 = im.dsay + last;
    op.image = im.id;
    queue_pre(op);
    im.done += pixels;
    return used;
}

void finish_image_if_done() {
    Image &im = g_image;
    if (im.done < im.total) return;
    im.active = false;
    im.pending.clear();
    const std::uint32_t psm = im.dpsm;
    if (psm != PSMCT32 && psm != PSMCT16 && psm != PSMCT16S && psm != PSMT8 && psm != PSMT4 && psm != PSMZ32 && psm != PSMZ16 && psm != PSMZ16S) return;
    std::uint32_t pw, ph;
    page_size(psm, pw, ph);
    const std::uint32_t per_row = std::max<std::uint32_t>(1, im.dbw * 64 / pw), rows = im.rrw ? im.total / im.rrw : 0;
    for (std::uint32_t py = (im.dsay + ph - 1) / ph; py < (im.dsay + rows) / ph; ++py)
        for (std::uint32_t px = (im.dsax + pw - 1) / pw; px < (im.dsax + im.rrw) / pw; ++px)
            g_rendered[((im.dbp * 256 + (px + py * per_row) * 8192) >> 13) & 511u] = false;
}

void flush_image() {
    Image &im = g_image;
    if (!im.active || im.pending.empty()) return;
    const std::uint64_t used = queue_upload(im.pending.data(), im.pending.size(), im.lead_bits);
    if (!used) return;
    im.pending.erase(im.pending.begin(), im.pending.begin() + static_cast<std::ptrdiff_t>(used / 8));
    im.lead_bits = static_cast<std::uint32_t>(used % 8);
    finish_image_if_done();
}

void flush_all() {
    flush_image();
    emit_all();
}

void on_error(WGPUDevice const *, WGPUErrorType type, WGPUStringView message, void *, void *) {
    std::fprintf(stderr, "[gpu] error %d: %.*s\n", static_cast<int>(type), static_cast<int>(message.length == WGPU_STRLEN ? std::strlen(message.data) : message.length), message.data);
}

void pump() {
#ifdef __EMSCRIPTEN__
    browser_yield();
    wgpuInstanceProcessEvents(g_instance);
#else
    if (g_device) wgpuDevicePoll(g_device, true, nullptr);
    else wgpuInstanceProcessEvents(g_instance);
#endif
}

void wait_until(const bool &flag) {
    while (!flag) pump();
}

WGPUBuffer make_buffer(std::uint64_t size, WGPUBufferUsage usage) {
    WGPUBufferDescriptor d = WGPU_BUFFER_DESCRIPTOR_INIT;
    d.size = size;
    d.usage = usage;
    return wgpuDeviceCreateBuffer(g_device, &d);
}

WGPUBindGroup make_group(WGPUBuffer params, WGPUBuffer data) {
    WGPUBindGroupEntry e[8] = {};
    WGPUBuffer buffers[8] = {g_vram, g_tables, params, data, g_clut, g_scratch, g_cache, g_decoded};
    for (int i = 0; i < 8; ++i) {
        e[i] = WGPU_BIND_GROUP_ENTRY_INIT;
        e[i].binding = static_cast<std::uint32_t>(i);
        e[i].buffer = buffers[i];
        e[i].size = i == 2 ? kParamStride : WGPU_WHOLE_SIZE;
    }
    WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    d.layout = g_layout;
    d.entryCount = 8;
    d.entries = e;
    return wgpuDeviceCreateBindGroup(g_device, &d);
}

void rebuild_group() {
    if (g_group) wgpuBindGroupRelease(g_group);
    g_group = make_group(g_params, g_data);
}

void ensure_capacity(std::size_t arena_words, std::size_t param_count) {
    bool changed = false;
    const std::uint64_t data_bytes = std::max<std::uint64_t>(arena_words * 4, 16);
    if (data_bytes > g_data_size) {
        if (g_data) wgpuBufferRelease(g_data);
        g_data_size = std::max<std::uint64_t>(g_data_size * 2, (data_bytes + (4u << 20) - 1) & ~((4ull << 20) - 1));
        g_data = make_buffer(g_data_size, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
        changed = true;
    }
    const std::uint64_t param_bytes = std::max<std::uint64_t>(param_count, 1) * kParamStride;
    if (param_bytes > g_params_size) {
        if (g_params) wgpuBufferRelease(g_params);
        g_params_size = std::max<std::uint64_t>(g_params_size * 2, std::max<std::uint64_t>(param_bytes, 64 * 1024));
        g_params = make_buffer(g_params_size, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
        changed = true;
    }
    if (changed || !g_group) rebuild_group();
}

void profile_submit() {
    constexpr std::uint32_t kMax = 2048;
    if (!g_profile_queries) {
        WGPUQuerySetDescriptor qd = WGPU_QUERY_SET_DESCRIPTOR_INIT;
        qd.type = WGPUQueryType_Timestamp;
        qd.count = kMax * 2;
        g_profile_queries = wgpuDeviceCreateQuerySet(g_device, &qd);
        g_profile_resolve = make_buffer(kMax * 16, WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc);
        g_profile_read = make_buffer(kMax * 16, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }
    ensure_capacity(g_arena.size(), g_param_records.size());
    wgpuQueueWriteBuffer(g_queue, g_data, 0, g_arena.data(), g_arena.size() * 4);
    wgpuQueueWriteBuffer(g_queue, g_params, 0, g_param_records.data(), g_param_records.size() * kParamStride);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>(g_commands.size(), kMax));
    for (std::uint32_t i = 0; i < g_commands.size(); ++i) {
        const Command &c = g_commands[i];
        if (c.pipeline == kExternal) continue;  // native work is left out of PS2_GPU_PROFILE runs
        WGPUPassTimestampWrites writes = WGPU_PASS_TIMESTAMP_WRITES_INIT;
        writes.querySet = g_profile_queries;
        writes.beginningOfPassWriteIndex = i * 2;
        writes.endOfPassWriteIndex = i * 2 + 1;
        WGPUComputePassDescriptor cd = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
        if (i < n) cd.timestampWrites = &writes;
        WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(enc, &cd);
        wgpuComputePassEncoderSetPipeline(pass, g_pipelines[c.pipeline]);
        const std::uint32_t offset = c.param * kParamStride;
        wgpuComputePassEncoderSetBindGroup(pass, 0, g_group, 1, &offset);
        wgpuComputePassEncoderDispatchWorkgroups(pass, c.x, c.y, 1);
        wgpuComputePassEncoderEnd(pass);
        wgpuComputePassEncoderRelease(pass);
    }
    if (n) {
        wgpuCommandEncoderResolveQuerySet(enc, g_profile_queries, 0, n * 2, g_profile_resolve, 0);
        wgpuCommandEncoderCopyBufferToBuffer(enc, g_profile_resolve, 0, g_profile_read, 0, n * 16);
    }
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    queue_submit(1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    if (n) {
        bool done = false;
        WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        cb.mode = WGPUCallbackMode_AllowProcessEvents;
        cb.callback = [](WGPUMapAsyncStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
        cb.userdata1 = &done;
        wgpuBufferMapAsync(g_profile_read, WGPUMapMode_Read, 0, n * 16, cb);
        wait_until(done);
        const auto *t = static_cast<const std::uint64_t *>(wgpuBufferGetConstMappedRange(g_profile_read, 0, n * 16));
        std::size_t info = 0;
        for (std::uint32_t i = 0; t && i < n; ++i) {
            while (info < g_command_info.size() && g_command_info[info].index < i) ++info;
            std::fprintf(g_profile_out, "%llu %u %s %llu %u %u", static_cast<unsigned long long>(frame_count()), i, kEntryPoints[g_commands[i].pipeline],
                         static_cast<unsigned long long>(t[i * 2 + 1] > t[i * 2] ? t[i * 2 + 1] - t[i * 2] : 0), g_commands[i].x, g_commands[i].y);
            if (info < g_command_info.size() && g_command_info[info].index == i)
                for (std::uint32_t v : g_command_info[info].values) std::fprintf(g_profile_out, " %u", v);
            std::fprintf(g_profile_out, "\n");
        }
        wgpuBufferUnmap(g_profile_read);
    }
    g_commands.clear();
    g_command_info.clear();
    ++g_serial;
    g_param_records.clear();
    g_arena.clear();
    g_decoded_used = 0;
    g_clut_loads = 0;
}

void bench_capture() {
    BenchSubmit &sub = g_bench.subs.emplace_back();
    sub.commands = g_commands;
    sub.params.resize(g_param_records.size() * (kParamStride / 4));
    if (!g_param_records.empty()) std::memcpy(sub.params.data(), g_param_records.data(), g_param_records.size() * kParamStride);
    sub.arena.assign(g_arena.data(), g_arena.data() + g_arena.size());
    sub.info = std::move(g_bench_info);
    g_bench_info.clear();
}

// Browsers copy writes above about 1 MiB through a slower path, so large uploads go in pieces.
using ParamRecords = std::vector<std::array<std::uint32_t, kParamStride / 4>>;
// a batch's submit. The batch is the parameters - NAMED AS THE GLOBALS they are for every caller but the encode stage,
// whose batch was swapped out of them at the hand-over (staged: the per-batch counters were reset there, on the GS thread)
void submit_impl(WGPUTextureView present_view, std::vector<Command> &g_commands, std::vector<CommandInfo> &g_command_info, ParamRecords &g_param_records,
                 Arena &g_arena, bool staged) {
    const rt_stats::Scope rt_scope(rt_stats::kGsEncode);  // PS2_RT_STATS
    if (g_commands.empty() && !present_view) return;
    if (g_bench.capturing) bench_capture();
    if (g_profile_out && !present_view && g_timestamps && frame_count() >= g_profile_from && frame_count() < g_profile_to) {
        profile_submit();
        return;
    }
    ensure_capacity(g_arena.size(), g_param_records.size());
    if (ps2::hitch::on()) {
        for (const Command &c : g_commands) {
            if (c.pipeline == kExternal) continue;
            ++g_hitch_now.commands[c.pipeline];
            g_hitch_now.groups[c.pipeline] += static_cast<std::uint64_t>(c.x) * c.y;
        }
        g_hitch_now.arena_bytes += g_arena.size() * 4;
        ++g_hitch_now.submits;
    }
    wgpuQueueWriteBuffer(g_queue, g_data, 0, g_arena.data(), g_arena.size() * 4);
    wgpuQueueWriteBuffer(g_queue, g_params, 0, g_param_records.data(), g_param_records.size() * kParamStride);
    if (g_query_ready) {
        const void *mapped = wgpuBufferGetConstMappedRange(g_query_read, 0, 16);
        if (mapped) {
            std::uint64_t t[2];
            std::memcpy(t, mapped, sizeof t);
            if (t[1] > t[0]) {
                g_measured_ns += t[1] - t[0];
                ++g_measured;
            }
        }
        wgpuBufferUnmap(g_query_read);
        g_query_ready = g_query_pending = false;
    }
    const bool measure = g_timestamps && !g_query_pending;
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    WGPUPassTimestampWrites writes = WGPU_PASS_TIMESTAMP_WRITES_INIT;
    writes.querySet = g_queries;
    writes.beginningOfPassWriteIndex = 0;
    writes.endOfPassWriteIndex = 1;
    WGPUComputePassDescriptor cd = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
    if (measure) cd.timestampWrites = &writes;
    WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(enc, &cd);
    Pipeline current = kPipelines;
    ++g_submits;
    ++g_total_passes;
    static const unsigned skip = [] {  // PS2_GPU_SKIP=raster,snapshot: leave these kinds of work out (the picture is wrong; only to see what they cost)
        unsigned mask = 0;
        const std::string list = os::env("PS2_GPU_SKIP");
        for (int k = 0; k < kPipelines && !list.empty(); ++k)
            if (list.find(kEntryPoints[k]) != std::string::npos) mask |= 1u << k;
        return mask;
    }();
    std::vector<std::uint32_t> run;
    std::uint32_t in_pass = 0;  // dispatches in the current pass (PS2_PASS_STATS)
    for (std::size_t i = 0; i < g_commands.size(); ++i) {
        const Command &c = g_commands[i];
        if (c.pipeline == kExternal) {  // native work recorded at this point of the GS stream, in its own passes
            run.push_back(c.param);
            if (i + 1 < g_commands.size() && g_commands[i + 1].pipeline == kExternal) continue;  // handed over as one run
            // work independent of GS memory (c.x) waits for the next that is not (or the end): the GS dispatches in
            // between run first, and the native work comes in longer runs that can share passes
            if (c.x) continue;
            if (g_pass_stats.on) ++g_pass_stats.passes, g_pass_stats.empty += in_pass == 0, ++g_pass_stats.runs, in_pass = 0;
            wgpuComputePassEncoderEnd(pass);
            wgpuComputePassEncoderRelease(pass);
            if (g_external) {
                const rt_stats::Scope native(rt_stats::kNativeEncode);
                g_external(enc, run.data(), static_cast<std::uint32_t>(run.size()));
            }
            run.clear();
            pass = wgpuCommandEncoderBeginComputePass(enc, nullptr);
            current = kPipelines;
            continue;
        }
        ++g_dispatches[c.pipeline];
        if (skip & (1u << c.pipeline)) continue;
        if (c.pipeline != current) {
            wgpuComputePassEncoderSetPipeline(pass, g_pipelines[c.pipeline]);
            current = c.pipeline;
        }
        const std::uint32_t offset = c.param * kParamStride;
        wgpuComputePassEncoderSetBindGroup(pass, 0, g_group, 1, &offset);
        wgpuComputePassEncoderDispatchWorkgroups(pass, c.x, c.y, 1);
        if (g_pass_stats.on) ++g_pass_stats.dispatches, ++in_pass;
    }
    if (g_pass_stats.on) ++g_pass_stats.passes, g_pass_stats.empty += in_pass == 0;
    wgpuComputePassEncoderEnd(pass);
    wgpuComputePassEncoderRelease(pass);
    if (!run.empty()) {  // independent native work left at the end
        if (g_pass_stats.on) ++g_pass_stats.runs;
        if (g_external) {
            const rt_stats::Scope native(rt_stats::kNativeEncode);
            g_external(enc, run.data(), static_cast<std::uint32_t>(run.size()));
        }
        run.clear();
    }
    if (measure) {
        wgpuCommandEncoderResolveQuerySet(enc, g_queries, 0, 2, g_query_resolve, 0);
        wgpuCommandEncoderCopyBufferToBuffer(enc, g_query_resolve, 0, g_query_read, 0, 16);
    }
    if (present_view && g_blit_texture) {  // PS2_BLIT_TEXTURE: the picture (and the woven field) into the blit's textures
        const std::uint32_t w = std::max(g_blit_cpu[0], 1u), h = std::max(g_blit_cpu[1], 1u);
        if (w > g_blit_tex_w || h > g_blit_tex_h) {
            if (g_blit_tex_group) wgpuBindGroupRelease(g_blit_tex_group);
            if (g_blit_now) wgpuTextureRelease(g_blit_now), wgpuTextureRelease(g_blit_before);
            g_blit_tex_w = std::max(w, g_blit_tex_w), g_blit_tex_h = std::max(h, g_blit_tex_h);
            WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
            td.size = {g_blit_tex_w, g_blit_tex_h, 1};
            td.format = g_blit_sampled ? WGPUTextureFormat_RGBA8Unorm : WGPUTextureFormat_R32Uint;
            td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
            g_blit_now = wgpuDeviceCreateTexture(g_device, &td);
            g_blit_before = wgpuDeviceCreateTexture(g_device, &td);
            WGPUTextureView now = wgpuTextureCreateView(g_blit_now, nullptr), before = wgpuTextureCreateView(g_blit_before, nullptr);
            WGPUBindGroupEntry e[4] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
            e[0].binding = 0, e[0].textureView = now;
            e[1].binding = 1, e[1].buffer = g_blit_params, e[1].size = 32;
            e[2].binding = 2, e[2].textureView = before;
            e[3].binding = 3, e[3].sampler = g_blit_sampler;
            WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
            bd.layout = g_blit_tex_layout, bd.entryCount = g_blit_sampled ? 4 : 3, bd.entries = e;
            g_blit_tex_group = wgpuDeviceCreateBindGroup(g_device, &bd);
            wgpuTextureViewRelease(now), wgpuTextureViewRelease(before);
        }
        const auto copy = [&](std::uint32_t base, WGPUTexture to) {
            WGPUTexelCopyBufferInfo from = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
            from.buffer = g_scratch;
            from.layout.offset = static_cast<std::uint64_t>(base) * 4;
            from.layout.bytesPerRow = w * 4, from.layout.rowsPerImage = h;
            WGPUTexelCopyTextureInfo into = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
            into.texture = to;
            const WGPUExtent3D size = {w, h, 1};
            wgpuCommandEncoderCopyBufferToTexture(enc, &from, &into, &size);
        };
        copy(g_blit_cpu[2], g_blit_now);
        if (g_blit_cpu[4]) copy(g_blit_cpu[3], g_blit_before);  // weave: the previous field too
    }
    if (present_view) {
        WGPURenderPassColorAttachment color = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
        color.view = present_view;
        color.loadOp = WGPULoadOp_Clear;
        color.storeOp = WGPUStoreOp_Store;
        color.clearValue = WGPUColor{0.0, 0.0, 0.0, 1.0};
        WGPURenderPassDescriptor rd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
        rd.colorAttachmentCount = 1;
        rd.colorAttachments = &color;
        WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rd);
        const float w = static_cast<float>(g_surface_width), h = static_cast<float>(g_surface_height);
        const float aspect = screen_aspect();
        const float vw = std::min(w, h * aspect), vh = vw / aspect;
        wgpuRenderPassEncoderSetViewport(rp, (w - vw) * 0.5f, (h - vh) * 0.5f, vw, vh, 0.0f, 1.0f);
        // (H133 step 5) 1 : 1, one field, no look option: the one-texel pipeline (g_blit_tex_plain)
        const bool plain = g_blit_texture && g_blit_tex_plain && !g_blit_check && g_blit_cpu[4] == 0 && g_blit_cpu[7] == 0 && g_blit_cpu[0] == g_blit_cpu[5] &&
                           g_blit_cpu[1] == g_blit_cpu[6] && vw == static_cast<float>(g_blit_cpu[0]) && vh == static_cast<float>(g_blit_cpu[1]);
        if (static std::uint32_t seen[4] = {}; std::getenv("PS2_BLIT_PLAIN_LOG") && (seen[0] != g_blit_cpu[0] || seen[1] != g_surface_width || seen[2] != g_blit_cpu[7] || seen[3] != g_blit_cpu[4]))
            seen[0] = g_blit_cpu[0], seen[1] = g_surface_width, seen[2] = g_blit_cpu[7], seen[3] = g_blit_cpu[4], std::fprintf(stderr, "[gpu] blit: picture %u x %u, view %g x %g (%u x %u), blend %u, options %u, window %u x %u -> %s\n", g_blit_cpu[0], g_blit_cpu[1], vw, vh, g_blit_cpu[5], g_blit_cpu[6], g_blit_cpu[4], g_blit_cpu[7], g_surface_width, g_surface_height, plain ? "plain" : "general");
        wgpuRenderPassEncoderSetPipeline(rp, plain ? g_blit_tex_plain : g_blit_texture ? g_blit_tex : g_blit);
        wgpuRenderPassEncoderSetBindGroup(rp, 0, g_blit_texture ? g_blit_tex_group : g_blit_group, 0, nullptr);
        wgpuRenderPassEncoderDraw(rp, 3, 1, 0, 0);
        wgpuRenderPassEncoderEnd(rp);
        wgpuRenderPassEncoderRelease(rp);
    }
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    queue_submit(1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    if (measure) {
        g_query_pending = true;
        WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        cb.mode = WGPUCallbackMode_AllowProcessEvents;
        cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *, void *) {
            if (status == WGPUMapAsyncStatus_Success) g_query_ready = true;
            else g_query_pending = false;
        };
        wgpuBufferMapAsync(g_query_read, WGPUMapMode_Read, 0, 16, cb);
    }
#ifdef __EMSCRIPTEN__
    wgpuInstanceProcessEvents(g_instance);
#else
    wgpuDevicePoll(g_device, false, nullptr);
#endif
    g_commands.clear();
    g_command_info.clear();
    g_param_records.clear();
    g_arena.clear();
    if (staged) return;
    ++g_serial;
    g_decoded_used = 0;
    g_clut_loads = 0;
}
// a picture's batch in the encode stage (present())
struct StageJob {
    std::vector<Command> commands;
    std::vector<CommandInfo> info;
    ParamRecords params;
    Arena arena;
    WGPUTextureView view = nullptr;
    WGPUTexture picture = nullptr;
    std::uint64_t tick = 0;
    std::int64_t tick_ns = 0, previous_ns = 0;
    void *token = nullptr;
    std::uint64_t frame = 0;  // PS2_INPUT_LAG: the frame its present was posted at
    bool in_place = false;    // the stage refused it: run on the GS thread (its times stay that thread's)
};
bool g_last_present_staged = false;
void submit(WGPUTextureView present_view = nullptr) {
    stage_drain();
    submit_impl(present_view, g_commands, g_command_info, g_param_records, g_arena, false);
}

void read_back(WGPUBuffer source, std::uint64_t bytes, void *out, std::uint64_t offset = 0) {
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, source, offset, g_readback, 0, bytes);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    queue_submit(1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    bool done = false;
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *flag, void *) {
        if (status != WGPUMapAsyncStatus_Success) std::fprintf(stderr, "[gpu] map failed %d\n", static_cast<int>(status));
        *static_cast<bool *>(flag) = true;
    };
    cb.userdata1 = &done;
    wgpuBufferMapAsync(g_readback, WGPUMapMode_Read, 0, bytes, cb);
    wait_until(done);
    const void *mapped = wgpuBufferGetConstMappedRange(g_readback, 0, bytes);
    if (mapped) std::memcpy(out, mapped, bytes);
    wgpuBufferUnmap(g_readback);
}

void wait_gpu() {
    bool done = false;
    WGPUQueueWorkDoneCallbackInfo cb = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUQueueWorkDoneStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
    cb.userdata1 = &done;
    wgpuQueueOnSubmittedWorkDone(g_queue, cb);
    wait_until(done);
}

void bench_start() {
    const std::uint64_t bytes = static_cast<std::uint64_t>(kMemorySize) * g_scale * g_scale;
    g_bench.vram_copy = make_buffer(bytes, WGPUBufferUsage_CopyDst | WGPUBufferUsage_CopySrc);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, g_vram, 0, g_bench.vram_copy, 0, bytes);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    queue_submit(1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    g_bench.capturing = true;
    g_bench.subs.clear();
    g_bench_info.clear();
    std::fprintf(stderr, "[bench] capturing the chip work of vblank %llu (game frame %llu)\n", static_cast<unsigned long long>(g_bench.vblank),
                 static_cast<unsigned long long>(frame_count()));
}

struct BenchBuffers {
    WGPUBuffer params = nullptr, data = nullptr;
    WGPUBindGroup group = nullptr;
};

// Encodes `reps` copies of the frame (restore memory, then every captured submit as one compute pass) minus the kinds of work in `skip`, submits them all at once and
// returns the milliseconds per copy.
double bench_time(const std::vector<BenchBuffers> &bufs, unsigned skip, unsigned reps, bool restore, int size_filter = 0) {
    const std::uint64_t bytes = static_cast<std::uint64_t>(kMemorySize) * g_scale * g_scale;
    std::vector<WGPUCommandBuffer> cmds;
    for (unsigned r = 0; r < reps; ++r) {
        WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
        if (restore) wgpuCommandEncoderCopyBufferToBuffer(enc, g_bench.vram_copy, 0, g_vram, 0, bytes);
        for (std::size_t i = 0; i < g_bench.subs.size(); ++i) {
            WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(enc, nullptr);
            Pipeline current = kPipelines;
            for (const Command &c : g_bench.subs[i].commands) {
                if (c.pipeline == kExternal || (skip & (1u << c.pipeline))) continue;
                if (size_filter && c.pipeline == kRaster && ((c.x * c.y <= 8u) == (size_filter == 1))) continue;  // 1: leave out the small runs (8 tiles or fewer), 2: leave out the big ones
                if (c.pipeline != current) {
                    wgpuComputePassEncoderSetPipeline(pass, g_pipelines[c.pipeline]);
                    current = c.pipeline;
                }
                const std::uint32_t offset = c.param * kParamStride;
                wgpuComputePassEncoderSetBindGroup(pass, 0, bufs[i].group, 1, &offset);
                wgpuComputePassEncoderDispatchWorkgroups(pass, c.x, c.y, 1);
            }
            wgpuComputePassEncoderEnd(pass);
            wgpuComputePassEncoderRelease(pass);
        }
        cmds.push_back(wgpuCommandEncoderFinish(enc, nullptr));
        wgpuCommandEncoderRelease(enc);
    }
    wait_gpu();
    const auto t0 = std::chrono::steady_clock::now();
    queue_submit(cmds.size(), cmds.data());
    wait_gpu();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    for (WGPUCommandBuffer c : cmds) wgpuCommandBufferRelease(c);
    return ms / reps;
}

// `count` copies of one command, alone in a pass, in one submit: milliseconds for the lot.
double bench_one(const BenchBuffers &buf, const Command &c, unsigned count) {
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(enc, nullptr);
    wgpuComputePassEncoderSetPipeline(pass, g_pipelines[c.pipeline]);
    const std::uint32_t offset = c.param * kParamStride;
    for (unsigned i = 0; i < count; ++i) {
        wgpuComputePassEncoderSetBindGroup(pass, 0, buf.group, 1, &offset);
        wgpuComputePassEncoderDispatchWorkgroups(pass, c.x, c.y, 1);
    }
    wgpuComputePassEncoderEnd(pass);
    wgpuComputePassEncoderRelease(pass);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    wgpuCommandEncoderRelease(enc);
    wait_gpu();
    const auto t0 = std::chrono::steady_clock::now();
    queue_submit(1, &cmd);
    wait_gpu();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    wgpuCommandBufferRelease(cmd);
    return ms;
}

std::uint64_t fnv_hash(const std::vector<std::uint32_t> &words, std::size_t first, std::size_t count) {
    std::uint64_t h = 1469598103934665603ull;
    for (std::size_t i = first; i < first + count && i < words.size(); ++i) {
        h ^= words[i];
        h *= 1099511628211ull;
    }
    return h;
}

void bench_run() {
    g_bench.capturing = false;
    g_bench.done = true;
    if (g_bench.subs.empty()) {
        std::fprintf(stderr, "[bench] no chip work in that frame\n");
        return;
    }
    wait_gpu();
    std::vector<BenchBuffers> bufs;
    std::size_t total_commands = 0;
    std::uint64_t kind_count[kPipelines] = {};
    for (const BenchSubmit &sub : g_bench.subs) {
        BenchBuffers b;
        b.params = make_buffer(std::max<std::uint64_t>(sub.params.size() * 4, kParamStride), WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
        b.data = make_buffer(std::max<std::uint64_t>(sub.arena.size() * 4, 16), WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
        if (!sub.params.empty()) wgpuQueueWriteBuffer(g_queue, b.params, 0, sub.params.data(), sub.params.size() * 4);
        if (!sub.arena.empty()) wgpuQueueWriteBuffer(g_queue, b.data, 0, sub.arena.data(), sub.arena.size() * 4);
        b.group = make_group(b.params, b.data);
        bufs.push_back(b);
        total_commands += sub.commands.size();
        for (const Command &c : sub.commands)
            if (c.pipeline != kExternal) ++kind_count[c.pipeline];
    }
    wait_gpu();
    std::fprintf(stderr, "[bench] %zu submits, %zu commands:", g_bench.subs.size(), total_commands);
    for (int k = 0; k < kPipelines; ++k) std::fprintf(stderr, " %s %llu", kEntryPoints[k], static_cast<unsigned long long>(kind_count[k]));
    std::fprintf(stderr, "\n");
    const unsigned reps = static_cast<unsigned>(g_bench.reps);
    const unsigned all = (1u << kPipelines) - 1;
    struct Variant {
        const char *name;
        unsigned skip;
        bool restore;
        int size_filter = 0;
    };
    const Variant variants[] = {{"restore only", all, true},
                                {"everything", 0, true},
                                {"without raster", 1u << kRaster, true},
                                {"without decode", 1u << kDecode, true},
                                {"without snapshot", 1u << kSnapshot, true},
                                {"without decode and snapshot", (1u << kDecode) | (1u << kSnapshot), true},
                                {"without raster and snapshot", (1u << kRaster) | (1u << kSnapshot), true},
                                {"raster only", all & ~(1u << kRaster), true},
                                {"snapshot only", all & ~(1u << kSnapshot), true},
                                {"decode only", all & ~(1u << kDecode), true},
                                {"upload and clut only", all & ~((1u << kUpload) | (1u << kLoadClut)), true},
                                {"copy and display only", all & ~((1u << kCopyRead) | (1u << kCopyWrite) | (1u << kDisplay)), true},
                                {"raster, big runs only (over 8 tiles)", all & ~(1u << kRaster), true, 1},
                                {"raster, small runs only (8 tiles or fewer)", all & ~(1u << kRaster), true, 2}};
    bench_time(bufs, 0, 3, true);  // warm up
    for (const Variant &v : variants) {
        double best = 1e30;
        for (int trial = 0; trial < 3; ++trial) best = std::min(best, bench_time(bufs, v.skip, reps, v.restore, v.size_filter));
        std::fprintf(stderr, "[bench] %-32s %8.3f ms per frame\n", v.name, best);
    }
    // what one dispatch costs when it does next to nothing: 64 words copied by a snapshot
    {
        BenchBuffers micro;
        micro.params = make_buffer(kParamStride, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
        micro.data = make_buffer(16, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
        const std::uint32_t record[kParamStride / 4] = {0, 64};
        wgpuQueueWriteBuffer(g_queue, micro.params, 0, record, sizeof record);
        micro.group = make_group(micro.params, micro.data);
        const Command tiny{kSnapshot, 1, 1, 0};
        double best = 1e30;
        for (int trial = 0; trial < 5; ++trial) best = std::min(best, bench_one(micro, tiny, 400));
        std::fprintf(stderr, "[bench] tiny dispatch: %.2f us each (400 in a row)\n", best * 1000.0 / 400.0);
        const double one = bench_one(micro, tiny, 1);
        std::fprintf(stderr, "[bench] submit and wait for one tiny dispatch: %.0f us\n", one * 1000.0);
        // per drawing run: the same run 8 times in a row, minus the same number of tiny dispatches
        const unsigned count = 8;
        double base = 1e30;
        for (int trial = 0; trial < 5; ++trial) base = std::min(base, bench_one(micro, tiny, count));
        if (os::env("PS2_GPU_BENCH_DETAIL") != "0")
            for (std::size_t i = 0; i < g_bench.subs.size(); ++i) {
                std::size_t info = 0;
                for (std::size_t n = 0; n < g_bench.subs[i].commands.size(); ++n) {
                    const Command &c = g_bench.subs[i].commands[n];
                    if (c.pipeline != kRaster && c.pipeline != kSnapshot) continue;
                    double t = 1e30;
                    for (int trial = 0; trial < 3; ++trial) t = std::min(t, bench_one(bufs[i], c, count));
                    const double us = std::max(0.0, t - base) * 1000.0 / count;
                    if (c.pipeline == kSnapshot) {
                        std::fprintf(stderr, "[bench-run] %zu.%zu snapshot groups %u us %.1f\n", i, n, c.x * c.y, us);
                        continue;
                    }
                    while (info < g_bench.subs[i].info.size() && g_bench.subs[i].info[info].index < n) ++info;
                    if (info >= g_bench.subs[i].info.size() || g_bench.subs[i].info[info].index != n) continue;
                    const BenchInfo &b = g_bench.subs[i].info[info];
                    std::fprintf(stderr,
                                 "[bench-run] %zu.%zu raster us %.1f tiles %u prims %u entries %u snapshot %u tri %u sprite %u line %u point %u tex %u blend %u ztest %u zwrite %u atest %u bilinear %u fog %u date %u fpsm %u tpsm %u setups %u area %.0f bbox %.0f\n",
                                 i, n, us, b.tiles, b.prims, b.entries, b.snapshot, b.kinds[0], b.kinds[1], b.kinds[2], b.kinds[3], b.textured, b.blended, b.ztest, b.zwrite,
                                 b.atest, b.bilinear, b.fog, b.date, b.fpsm, b.tpsm, b.setups, b.area, b.bbox);
                }
            }
        wgpuBindGroupRelease(micro.group);
        wgpuBufferRelease(micro.params);
        wgpuBufferRelease(micro.data);
    }
    // the memory after one more copy of the frame: a fingerprint to compare builds (and the whole memory in a file if asked for)
    bench_time(bufs, 0, 1, true);
    std::vector<std::uint32_t> vram(static_cast<std::size_t>(kMemorySize / 4) * g_scale * g_scale);
    read_back(g_vram, vram.size() * 4, vram.data());
    std::fprintf(stderr, "[bench] memory after the frame: hash %016llx\n", static_cast<unsigned long long>(fnv_hash(vram, 0, vram.size())));
    if (const std::string path = os::env("PS2_GPU_BENCH_DUMP"); !path.empty()) {
        if (std::FILE *f = os::open(path.c_str(), "wb")) {
            std::fwrite(vram.data(), 4, vram.size(), f);
            std::fclose(f);
        }
    }
    for (BenchBuffers &b : bufs) {
        wgpuBindGroupRelease(b.group);
        wgpuBufferRelease(b.params);
        wgpuBufferRelease(b.data);
    }
}

// The shader's picture of a memory format: base address, pages per row, swizzle table, packed layout bits, pixel mask (what fmt_of in gs.wgsl used to compute per tile pass).
void fmt_words(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t *out) {
    constexpr std::uint32_t kOff32 = 0, kOffZ32 = 2048, kOff16 = 4096, kOff16S = 8192, kOffZ16 = 12288, kOffZ16S = 16384, kOff8 = 20480, kOff4 = 28672;
    std::uint32_t pws = 6, phs = 5, table = kOff32, amask = 0, nbit = 0, fixed = 0, mask = 0xFFFFFFFFu;
    switch (psm) {
    case 0x30: table = kOffZ32; break;
    case 0x31: table = kOffZ32; mask = 0xFFFFFFu; break;
    case 0x01: mask = 0xFFFFFFu; break;
    case 0x02: phs = 6; table = kOff16; amask = 2; mask = 0xFFFFu; break;
    case 0x0A: phs = 6; table = kOff16S; amask = 2; mask = 0xFFFFu; break;
    case 0x32: phs = 6; table = kOffZ16; amask = 2; mask = 0xFFFFu; break;
    case 0x3A: phs = 6; table = kOffZ16S; amask = 2; mask = 0xFFFFu; break;
    case 0x13: pws = 7; phs = 6; table = kOff8; amask = 3; mask = 0xFFu; break;
    case 0x14: pws = 7; phs = 7; table = kOff4; amask = 3; nbit = 1; mask = 0xFu; break;
    case 0x1B: fixed = 24; mask = 0xFFu; break;
    case 0x24: fixed = 24; mask = 0xFu; break;
    case 0x2C: fixed = 28; mask = 0xFu; break;
    default: break;
    }
    out[0] = bp * 256u;
    out[1] = std::max(1u, (bw * 64u) >> pws);
    out[2] = table;
    out[3] = pws | (phs << 4) | (amask << 8) | (nbit << 10) | (fixed << 11);
    out[4] = mask;
}

std::uint32_t make_setup(const State &st, std::uint64_t attr, std::uint32_t *w) {
    const Context &c = st.ctx[(attr >> 9) & 1u];
    std::uint32_t flags = 0;
    if (attr & 0x8u) flags |= 1u;
    if (attr & 0x10u) flags |= 2u;
    if (attr & 0x20u) flags |= 4u;
    if (attr & 0x40u) flags |= 8u;
    if (attr & 0x100u) flags |= 16u;
    if ((c.zbuf >> 32) & 1u) flags |= 32u;
    if (c.test & 1u) flags |= 64u;
    if ((c.test >> 14) & 1u) flags |= 128u;
    if ((c.test >> 15) & 1u) flags |= 256u;
    if ((c.test >> 16) & 1u) flags |= 512u;
    if (st.pabe & 1u) flags |= 1024u;
    if (st.colclamp & 1u) flags |= 2048u;
    if (c.fba & 1u) flags |= 4096u;
    if ((c.tex0 >> 34) & 1u) flags |= 8192u;
    if ((c.tex1 >> 5) & 1u) flags |= 16384u;
    if ((st.texa >> 15) & 1u) flags |= 32768u;
    const std::uint32_t zpsm = 0x30u | (static_cast<std::uint32_t>(c.zbuf >> 24) & 0xFu);
    w[0] = flags;
    w[1] = (static_cast<std::uint32_t>(c.frame) & 0x1FFu) * 32u;
    w[2] = static_cast<std::uint32_t>(c.frame >> 16) & 0x3Fu;
    w[3] = static_cast<std::uint32_t>(c.frame >> 24) & 0x3Fu;
    w[4] = static_cast<std::uint32_t>(c.frame >> 32);
    w[5] = (static_cast<std::uint32_t>(c.zbuf) & 0x1FFu) * 32u;
    w[6] = zpsm;
    w[7] = (static_cast<std::uint32_t>(c.test >> 1) & 7u) | ((static_cast<std::uint32_t>(c.test >> 12) & 3u) << 4) |
           ((static_cast<std::uint32_t>(c.test >> 17) & 3u) << 8) | ((static_cast<std::uint32_t>(c.alpha) & 0xFFu) << 12) |
           ((static_cast<std::uint32_t>(c.tex0 >> 35) & 3u) << 20) | ((static_cast<std::uint32_t>(c.clamp) & 0xFu) << 24) |
           ((static_cast<std::uint32_t>(st.scanmsk) & 3u) << 28);
    w[8] = static_cast<std::uint32_t>(c.test >> 4) & 0xFFu;
    w[9] = static_cast<std::uint32_t>(c.alpha >> 32) & 0xFFu;
    w[10] = (static_cast<std::uint32_t>(c.scissor) & 0x7FFu) | ((static_cast<std::uint32_t>(c.scissor >> 16) & 0x7FFu) << 16);
    w[11] = (static_cast<std::uint32_t>(c.scissor >> 32) & 0x7FFu) | ((static_cast<std::uint32_t>(c.scissor >> 48) & 0x7FFu) << 16);
    w[12] = static_cast<std::uint32_t>(c.tex0) & 0x3FFFu;
    w[13] = static_cast<std::uint32_t>(c.tex0 >> 14) & 0x3Fu;
    w[14] = static_cast<std::uint32_t>(c.tex0 >> 20) & 0x3Fu;
    w[15] = std::min<std::uint32_t>(static_cast<std::uint32_t>(c.tex0 >> 26) & 0xFu, 10u) | (std::min<std::uint32_t>(static_cast<std::uint32_t>(c.tex0 >> 30) & 0xFu, 10u) << 8);
    w[16] = static_cast<std::uint32_t>(c.tex0 >> 51) & 0xFu;
    w[17] = static_cast<std::uint32_t>(c.tex0 >> 56) & 0x1Fu;
    w[18] = (static_cast<std::uint32_t>(c.clamp >> 4) & 0x3FFu) | ((static_cast<std::uint32_t>(c.clamp >> 14) & 0x3FFu) << 16);
    w[19] = (static_cast<std::uint32_t>(c.clamp >> 24) & 0x3FFu) | ((static_cast<std::uint32_t>(c.clamp >> 34) & 0x3FFu) << 16);
    w[20] = (static_cast<std::uint32_t>(st.texa) & 0xFFu) | ((static_cast<std::uint32_t>(st.texa >> 32) & 0xFFu) << 8);
    w[21] = static_cast<std::uint32_t>(st.fogcol) & 0xFFFFFFu;
    w[22] = g_clut_slot;
    w[23] = z_max(zpsm);
    w[24] = 0xFFFFFFFFu;
    fmt_words(w[14], w[12], w[13], w + 25);
    fmt_words(w[3], w[1], w[2], w + 30);
    fmt_words(w[6], w[5], w[2], w + 35);
    return flags;
}

bool texel_rect(const std::uint32_t *setup, const Vertex *v, int count, std::uint32_t prim, bool fst, int rect[4]) {
    const int tw = 1 << (setup[15] & 0xFFu), th = 1 << (setup[15] >> 8);
    float u0 = 1e30f, v0 = 1e30f, u1 = -1e30f, v1 = -1e30f;
    for (int i = 0; i < count; ++i) {
        float u, t;
        if (fst) {
            u = static_cast<float>(v[i].u) / 16.0f;
            t = static_cast<float>(v[i].v) / 16.0f;
        } else {
            const float q = prim == 6 ? v[count - 1].q : v[i].q;
            if (!(q > 0.0f) || !(v[0].q > 0.0f) || !(v[count - 1].q > 0.0f)) return false;
            u = v[i].s / q * static_cast<float>(tw);
            t = v[i].t / q * static_cast<float>(th);
        }
        if (!std::isfinite(u) || !std::isfinite(t)) return false;
        u0 = std::min(u0, u);
        u1 = std::max(u1, u);
        v0 = std::min(v0, t);
        v1 = std::max(v1, t);
    }
    const auto axis = [](std::uint32_t mode, float lo, float hi, int size, std::uint32_t clamp, int &a, int &b) {
        a = static_cast<int>(std::floor(lo)) - 1;
        b = static_cast<int>(std::ceil(hi)) + 1;
        switch (mode) {
        case 0:
            if (a < 0 || b >= size) {
                a = 0;
                b = size - 1;
            }
            return true;
        case 1:
            a = std::clamp(a, 0, size - 1);
            b = std::clamp(b, 0, size - 1);
            return true;
        case 2: {
            const int minv = static_cast<int>(clamp & 0x3FFu), maxv = static_cast<int>(clamp >> 16);
            a = std::clamp(a, minv, std::max(minv, maxv));
            b = std::clamp(b, minv, std::max(minv, maxv));
            return true;
        }
        default: return false;
        }
    };
    int ua, ub, va, vb;
    if (!axis((setup[7] >> 24) & 3u, u0, u1, tw, setup[18], ua, ub) || !axis((setup[7] >> 26) & 3u, v0, v1, th, setup[19], va, vb)) return false;
    rect[0] = std::max(ua, 0);
    rect[1] = std::max(va, 0);
    rect[2] = std::max(ub, 0);
    rect[3] = std::max(vb, 0);
    return true;
}

bool shares_frame(const std::uint32_t *setup, const Batch &b) {
    const auto wide = [](std::uint32_t psm) { return psm == PSMCT32 || psm == PSMCT24 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH; };
    return setup[12] == b.fbp && setup[13] == b.fbw && (setup[14] == b.fpsm || (wide(setup[14]) && wide(b.fpsm)));
}

bool drawn_under(const Batch &b, const int rect[4]) {
    const auto hits = [&](int x0, int y0, int x1, int y1) { return rect[0] <= x1 && x0 <= rect[2] && rect[1] <= y1 && y0 <= rect[3]; };
    const std::size_t prims = b.boxes.size() / 2;
    if (prims > 64) return hits(b.minx, b.miny, b.maxx, b.maxy);
    for (std::size_t i = 0; i < prims; ++i) {
        const std::uint32_t lo = b.boxes[i * 2], hi = b.boxes[i * 2 + 1];
        if (hits(static_cast<int>(lo & 0xFFFFu), static_cast<int>(lo >> 16), static_cast<int>(hi & 0xFFFFu), static_cast<int>(hi >> 16))) return true;
    }
    return false;
}

void attrs(std::uint32_t *rec, int n, const Vertex &v, bool fst, const Vertex *color) {
    const Vertex &c = color ? *color : v;
    rec[12 + n] = c.r | (static_cast<std::uint32_t>(c.g) << 8) | (static_cast<std::uint32_t>(c.b) << 16) | (static_cast<std::uint32_t>(c.a) << 24);
    rec[15 + n * 3] = f2u(fst ? static_cast<float>(v.u) : v.s);
    rec[16 + n * 3] = f2u(fst ? static_cast<float>(v.v) : v.t);
    rec[17 + n * 3] = f2u(fst ? 1.0f : v.q);
    rec[11] |= static_cast<std::uint32_t>(v.f) << (8 * n);
}

}

Mode mode() { return g_mode; }

#ifdef _WIN32
extern "C" unsigned long __stdcall GetModuleFileNameW(void *module, wchar_t *name, unsigned long size);
#endif

// The full path of dxcompiler.dll when it and dxil.dll sit next to the program (scripts/fetch_dxc.sh, copied by CMake), else "".
// PS2_DX12_COMPILER=fxc leaves DXC out, =dxc says so when it cannot be used; unset: DXC when the two files are there.
static std::string find_dxc() {
#ifdef _WIN32
    const std::string want = [] {
        std::string v = os::env("PS2_DX12_COMPILER");
        for (char &c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return v;
    }();
    if (!want.empty() && want != "fxc" && want != "dxc") std::fprintf(stderr, "[gpu] PS2_DX12_COMPILER=%s is not fxc or dxc: ignored\n", want.c_str());
    if (want == "fxc") return {};
    wchar_t buf[1024] = {};
    const unsigned long n = GetModuleFileNameW(nullptr, buf, 1024);
    if (n == 0 || n >= 1024) return {};
    const std::filesystem::path dir = std::filesystem::path(std::wstring(buf, n)).parent_path();
    std::error_code ec;
    if (std::filesystem::exists(dir / "dxcompiler.dll", ec) && std::filesystem::exists(dir / "dxil.dll", ec)) return os::utf8(dir / "dxcompiler.dll");
    if (want == "dxc") std::fprintf(stderr, "[gpu] PS2_DX12_COMPILER=dxc: dxcompiler.dll and dxil.dll are not next to the program (scripts/fetch_dxc.sh): using FXC\n");
#endif
    return {};
}

static const char *g_dx12_compiler = nullptr;  // "DXC" or "FXC" once Direct3D 12 is open

// One try at starting a graphics API: an instance, an adapter and a device. On failure everything made is released again and false comes
// back, so the next API can be tried. A software adapter (Direct3D's WARP) is only taken when software_ok: a real graphics chip on
// another API is better.
static bool open_backend([[maybe_unused]] std::uint32_t backends, const char *name, bool software_ok, [[maybe_unused]] const std::string &dxc_dll) {
#ifdef __EMSCRIPTEN__
    g_instance = wgpuCreateInstance(nullptr);
#else
    WGPUInstanceExtras extras = {};
    extras.chain.sType = static_cast<WGPUSType>(WGPUSType_InstanceExtras);
    extras.backends = backends;
    // Direct3D 12 turns the WGSL into HLSL and compiles that: with Microsoft's DXC (dxcompiler.dll + dxil.dll) or, without it, with the
    // old FXC that comes with Windows. A non-empty dxc_dll is the full path of dxcompiler.dll (dxil.dll sits beside it).
    if (!dxc_dll.empty()) {
        extras.dx12ShaderCompiler = WGPUDx12Compiler_Dxc;
        extras.dxcPath = WGPUStringView{dxc_dll.data(), dxc_dll.size()};
    } else {
        extras.dx12ShaderCompiler = WGPUDx12Compiler_Fxc;
    }
    WGPUInstanceDescriptor id = WGPU_INSTANCE_DESCRIPTOR_INIT;
    id.nextInChain = &extras.chain;
    g_instance = wgpuCreateInstance(&id);
#endif
    if (!g_instance) {
        std::fprintf(stderr, "[gpu] %s: no instance\n", name);
        return false;
    }
    WGPUAdapter adapter = nullptr;
    const auto give_up = [&] {
        if (g_device) wgpuDeviceRelease(g_device);
        if (adapter) wgpuAdapterRelease(adapter);
        wgpuInstanceRelease(g_instance);
        g_device = nullptr;
        g_instance = nullptr;
        return false;
    };
    bool adapter_done = false;
    WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
    options.powerPreference = std::getenv("PS2_GPU_LOW_POWER") ? WGPUPowerPreference_LowPower : WGPUPowerPreference_HighPerformance;
    options.forceFallbackAdapter = std::getenv("PS2_GPU_FALLBACK") != nullptr;
    WGPURequestAdapterCallbackInfo acb = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    acb.mode = WGPUCallbackMode_AllowSpontaneous;
    acb.callback = [](WGPURequestAdapterStatus status, WGPUAdapter a, WGPUStringView, void *out, void *done) {
        if (status == WGPURequestAdapterStatus_Success) *static_cast<WGPUAdapter *>(out) = a;
        *static_cast<bool *>(done) = true;
    };
    acb.userdata1 = &adapter;
    acb.userdata2 = &adapter_done;
    wgpuInstanceRequestAdapter(g_instance, &options, acb);
    while (!adapter_done) pump();
    if (!adapter) {
        std::fprintf(stderr, "[gpu] no adapter for %s\n", name);
        return give_up();
    }
    WGPUAdapterInfo info = WGPU_ADAPTER_INFO_INIT;
    if (wgpuAdapterGetInfo(adapter, &info) == WGPUStatus_Success) {
        const char *api = info.backendType == WGPUBackendType_Vulkan ? "Vulkan" : info.backendType == WGPUBackendType_D3D12 ? "Direct3D 12" : info.backendType == WGPUBackendType_Metal ? "Metal" : "other";
        const bool software = info.adapterType == WGPUAdapterType_CPU;
        if (software && !software_ok)
            std::fprintf(stderr, "[gpu] %s has only a software adapter (%.*s): looking for a real graphics chip on another API first\n", name, static_cast<int>(info.device.length), info.device.data);
        else
            std::fprintf(stderr, "[gpu] %.*s (%.*s) on %s\n", static_cast<int>(info.device.length), info.device.data, static_cast<int>(info.description.length), info.description.data, api);
        wgpuAdapterInfoFreeMembers(info);
        if (software && !software_ok) return give_up();
    }
    WGPULimits supported = WGPU_LIMITS_INIT;
    wgpuAdapterGetLimits(adapter, &supported);
    WGPULimits limits = WGPU_LIMITS_INIT;
    limits.maxStorageBufferBindingSize = supported.maxStorageBufferBindingSize;
    limits.maxBufferSize = supported.maxBufferSize;
    WGPUDeviceDescriptor dd = WGPU_DEVICE_DESCRIPTOR_INIT;
    dd.requiredLimits = &limits;
    const WGPUFeatureName timestamp_feature = WGPUFeatureName_TimestampQuery;
    g_timestamps = wgpuAdapterHasFeature(adapter, WGPUFeatureName_TimestampQuery);
    if (g_timestamps) {
        dd.requiredFeatureCount = 1;
        dd.requiredFeatures = &timestamp_feature;
    }
    dd.uncapturedErrorCallbackInfo.callback = on_error;
    bool device_done = false;
    WGPURequestDeviceCallbackInfo dcb = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    dcb.mode = WGPUCallbackMode_AllowSpontaneous;
    dcb.callback = [](WGPURequestDeviceStatus status, WGPUDevice d, WGPUStringView message, void *out, void *done) {
        if (status == WGPURequestDeviceStatus_Success) *static_cast<WGPUDevice *>(out) = d;
        else std::fprintf(stderr, "[gpu] device: %.*s\n", static_cast<int>(message.length), message.data);
        *static_cast<bool *>(done) = true;
    };
    dcb.userdata1 = &g_device;
    dcb.userdata2 = &device_done;
    wgpuAdapterRequestDevice(adapter, &dd, dcb);
    while (!device_done) pump();
    if (!g_device) {
        std::fprintf(stderr, "[gpu] no device on %s\n", name);
        return give_up();
    }
    g_adapter = adapter;
    return true;
}

bool init(Mode m) {
    if (m == Mode::off) return false;
    struct Try {
        std::uint32_t backends;  // WGPUInstanceBackend flags (the web build has none)
        const char *name;
    };
    std::vector<Try> order;
    bool forced = false;
#ifdef __EMSCRIPTEN__
    order.push_back({0, "WebGPU"});
#else
    // PS2_GPU_BACKEND=vulkan, dx12 or d3d12 (any letter case) picks the graphics API and nothing else is tried. Another value is said so
    // and ignored. Unset: Windows tries Direct3D 12 first and Vulkan if that cannot start (docs/speed.md: on the Intel laptop Direct3D 12
    // draws the same pictures 18 to 52 % faster than Vulkan); elsewhere wgpu picks. The log line "[gpu] ... on <API>" names the API used.
    if (std::string backend = os::env("PS2_GPU_BACKEND"); !backend.empty()) {
        for (char &c : backend) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (backend == "vulkan") order.push_back({WGPUInstanceBackend_Vulkan, "Vulkan"}), forced = true;
        else if (backend == "dx12" || backend == "d3d12") order.push_back({WGPUInstanceBackend_DX12, "Direct3D 12"}), forced = true;
        else std::fprintf(stderr, "[gpu] PS2_GPU_BACKEND=%s is not vulkan, dx12 or d3d12: ignored\n", os::env("PS2_GPU_BACKEND").c_str());
    }
    if (order.empty()) {
#ifdef _WIN32
        order.push_back({WGPUInstanceBackend_DX12, "Direct3D 12"});
        order.push_back({WGPUInstanceBackend_Vulkan, "Vulkan"});
#else
        order.push_back({WGPUInstanceBackend_Primary, "the best API"});
#endif
    }
#endif
    // First round: real graphics chips only; second round (when there is more than one API to try): software adapters too.
    const Try *chosen = nullptr;
    const std::string dxc = find_dxc();
    for (int round = 0; round < 2 && !chosen; ++round) {
        for (const Try &t : order) {
#ifdef __EMSCRIPTEN__
            const bool dx12 = false;  // the browser picks the graphics API; the web build has no WGPUInstanceBackend flags
#else
            const bool dx12 = (t.backends & WGPUInstanceBackend_DX12) != 0;
#endif
            // DXC where Direct3D 12 may run; if that cannot start with it, the same API is tried again with FXC before the next API.
            bool opened = dx12 && !dxc.empty() && open_backend(t.backends, t.name, round == 1 || order.size() == 1, dxc);
            if (opened) g_dx12_compiler = "DXC";
            else {
                if (dx12 && !dxc.empty()) std::fprintf(stderr, "[gpu] Direct3D 12 could not start with DXC: trying FXC\n");
                opened = open_backend(t.backends, t.name, round == 1 || order.size() == 1, std::string());
                if (opened && dx12) g_dx12_compiler = "FXC";
            }
            if (opened) {
                chosen = &t;
                break;
            }
        }
        if (order.size() == 1) break;
    }
    if (!chosen) return false;
    if (forced) std::fprintf(stderr, "[gpu] graphics API: %s (asked for by PS2_GPU_BACKEND)\n", chosen->name);
    else if (chosen == &order[0] && order.size() > 1) std::fprintf(stderr, "[gpu] graphics API: %s (the default on Windows; PS2_GPU_BACKEND=vulkan picks Vulkan)\n", chosen->name);
    else if (order.size() > 1) std::fprintf(stderr, "[gpu] graphics API: %s (%s could not be used, see above)\n", chosen->name, order[0].name);
    if (g_dx12_compiler) std::fprintf(stderr, "[gpu] Direct3D 12 shader compiler: %s (PS2_DX12_COMPILER=fxc|dxc picks)\n", g_dx12_compiler);
    g_queue = wgpuDeviceGetQueue(g_device);

    if (const std::string spec = os::env("PS2_GPU_PROFILE"); !spec.empty()) {
        char path[512] = {};
        unsigned long long a = 0, z = 0;
        if (std::sscanf(spec.c_str(), "%llu,%llu,%511s", &a, &z, path) == 3) {
            g_profile_out = os::open(path, "w");
            g_profile_from = a;
            g_profile_to = z;
        }
    }
    if (const std::string spec = os::env("PS2_GPU_BENCH"); !spec.empty()) {
        unsigned long long at = 0, reps = 20;
        if (std::sscanf(spec.c_str(), "%llu,%llu", &at, &reps) >= 1 && at > 1) {
            g_bench.configured = true;
            g_bench.vblank = at;
            g_bench.reps = std::clamp<unsigned long long>(reps, 1, 500);
        }
    }
    if (const char *scale = std::getenv("PS2_SCALE")) g_scale = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::atoi(scale)), 1u, 3u);
    // without PS2_SCALE, GS memory follows PS2_DISPLAY_SCALE (up to 3): what the GS backend still draws into a native
    // render target then keeps the target's resolution when it goes through GS memory (instead of whole bands of the
    // picture coming back at the PS2's own)
    else if (const char *display = std::getenv("PS2_DISPLAY_SCALE")) g_scale = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::atoi(display)), 1u, 3u);
    g_display_scale = g_scale;
    if (const char *scale = std::getenv("PS2_DISPLAY_SCALE")) g_display_scale = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::atoi(scale)), 1u, 6u);
    g_display_scale_x = g_display_scale;
    if (const char *scale = std::getenv("PS2_DISPLAY_SCALE_X")) g_display_scale_x = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::atoi(scale)), 1u, 12u);
    if (const char *out = std::getenv("PS2_OUTPUT")) {
        unsigned w = 0, h = 0;
        if (std::sscanf(out, "%ux%u", &w, &h) == 2 && w >= 64 && h >= 64 && w <= kPictureW * 16 && h <= kPictureH * 16) {
            g_output_w = w, g_output_h = h;
            // (the whole scales that cover it: what sizes the scratch, and what a reader of display_scale() gets)
            g_display_scale_x = (w + kPictureW - 1) / kPictureW, g_display_scale = (h + kPictureH - 1) / kPictureH;
            std::fprintf(stderr, "[gpu] PS2_OUTPUT: the %u x %u picture at %u x %u samples (%.4f x %.4f a GS pixel)\n", kPictureW, kPictureH, w, h,
                         static_cast<double>(w) / kPictureW, static_cast<double>(h) / kPictureH);
        } else {
            std::fprintf(stderr, "[gpu] PS2_OUTPUT=%s is not <width>x<height> (64 .. %u x 64 .. %u), ignored\n", out, kPictureW * 16, kPictureH * 16);
        }
    }
    if (const char *render = std::getenv("PS2_RENDER")) {
        unsigned w = 0, h = 0;
        if (std::sscanf(render, "%ux%u", &w, &h) == 2 && w >= 64 && h >= 64 && w <= kPictureW * 16 && h <= kPictureH * 16) {
            g_render_w = w, g_render_h = h;
            std::fprintf(stderr, "[gpu] PS2_RENDER: the scene at %u x %u samples (with NFS_UPSCALE_INPUTS=1)\n", w, h);
        } else {
            std::fprintf(stderr, "[gpu] PS2_RENDER=%s is not <width>x<height>, ignored\n", render);
        }
    }
    // the scratch holds pictures at either
    const std::uint32_t picture_samples = std::max(g_scale * g_scale, g_display_scale_x * g_display_scale);
    g_copy_words = (1u << 20) * picture_samples;
    if (const int tile = std::atoi(os::env("PS2_TILE").c_str()); tile == 4 || tile == 8 || tile == 16) g_tile = tile;
    g_tiles_per_row = (2048 * static_cast<int>(g_scale) + g_tile - 1) / g_tile;
    g_tile_count.assign(static_cast<std::size_t>(g_tiles_per_row) * g_tiles_per_row, 0);
    g_tile_fill.assign(static_cast<std::size_t>(g_tiles_per_row) * g_tiles_per_row, 0);
    g_field_words = (1u << 19) * picture_samples;
    g_vram = make_buffer(static_cast<std::uint64_t>(kMemorySize) * g_scale * g_scale, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst);
    std::vector<std::uint32_t> tables;
    swizzle_tables(tables);
    g_tables = make_buffer(tables.size() * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    wgpuQueueWriteBuffer(g_queue, g_tables, 0, tables.data(), tables.size() * 4);
    g_clut = make_buffer(static_cast<std::uint64_t>(kClutSlots) * kClutEntries * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc | WGPUBufferUsage_CopyDst);
    // with the presenter, a third picture area for in-between pictures (set_blend_pictures, blend_base)
    bool presenter_on();
    g_scratch = make_buffer((static_cast<std::uint64_t>(g_copy_words) + (presenter_on() ? 3ull : 2ull) * g_field_words) * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopySrc);
    g_cache = make_buffer(static_cast<std::uint64_t>(kCacheWords) * 4, WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst);
    g_decoded = make_buffer(static_cast<std::uint64_t>(kDecodedWords) * 4, WGPUBufferUsage_Storage);
    if (const char *decode = std::getenv("PS2_DECODE")) g_decode = std::atoi(decode) != 0;
    g_cache_copy.assign(kCacheWords, 0);
    g_readback = make_buffer(static_cast<std::uint64_t>(g_copy_words) * 4, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    if (g_timestamps) {
        WGPUQuerySetDescriptor qd = WGPU_QUERY_SET_DESCRIPTOR_INIT;
        qd.type = WGPUQueryType_Timestamp;
        qd.count = 2;
        g_queries = wgpuDeviceCreateQuerySet(g_device, &qd);
        g_query_resolve = make_buffer(16, WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc);
        g_query_read = make_buffer(16, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }

    WGPUBindGroupLayoutEntry le[8] = {};
    const WGPUBufferBindingType types[8] = {WGPUBufferBindingType_Storage, WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_Uniform,
                                            WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_Storage, WGPUBufferBindingType_Storage,
                                            WGPUBufferBindingType_ReadOnlyStorage, WGPUBufferBindingType_Storage};
    for (int i = 0; i < 8; ++i) {
        le[i] = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
        le[i].binding = static_cast<std::uint32_t>(i);
        le[i].visibility = WGPUShaderStage_Compute;
        le[i].buffer.type = types[i];
        le[i].buffer.hasDynamicOffset = i == 2;
        le[i].buffer.minBindingSize = i == 2 ? kParamStride : 0;
    }
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 8;
    ld.entries = le;
    g_layout = wgpuDeviceCreateBindGroupLayout(g_device, &ld);
    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pld.bindGroupLayoutCount = 1;
    pld.bindGroupLayouts = &g_layout;
    g_pipeline_layout = wgpuDeviceCreatePipelineLayout(g_device, &pld);

    // PS2_GS_SHADER=<file>: use this WGSL text instead of the built-in one (shader experiments without a rebuild)
    std::string shader_text;
    if (const std::string path = os::env("PS2_GS_SHADER"); !path.empty()) {
        if (std::FILE *f = os::open(path.c_str(), "rb")) {
            char buffer[65536];
            for (std::size_t n; (n = std::fread(buffer, 1, sizeof buffer, f)) > 0;) shader_text.append(buffer, n);
            std::fclose(f);
            std::fprintf(stderr, "[gpu] shader from %s (%zu bytes)\n", path.c_str(), shader_text.size());
        } else {
            std::fprintf(stderr, "[gpu] PS2_GS_SHADER: cannot read %s, using the built-in shader\n", path.c_str());
        }
    }
    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    source.code = shader_text.empty() ? view(kGsShader) : WGPUStringView{shader_text.data(), shader_text.size()};
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &source.chain;
    md.label = view("gs");
    // DXC and the other compilers fuse a*b+c differently; with DXC the shader spells the fused sums out (EXPLICIT_FMA in gs.wgsl).
    const bool explicit_fma = g_dx12_compiler && std::strcmp(g_dx12_compiler, "DXC") == 0 && os::env("PS2_EXPLICIT_FMA") != "0";
    if (explicit_fma) std::fprintf(stderr, "[gpu] shader sums written as fma() (DXC)\n");
    const auto compile_start = std::chrono::steady_clock::now();
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(g_device, &md);
    for (int i = 0; i < kPipelines; ++i) {
        WGPUComputePipelineDescriptor cd = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
        cd.layout = g_pipeline_layout;
        cd.compute.module = module;
        cd.compute.entryPoint = view(kEntryPoints[i]);
        WGPUConstantEntry constants[3] = {WGPU_CONSTANT_ENTRY_INIT, WGPU_CONSTANT_ENTRY_INIT, WGPU_CONSTANT_ENTRY_INIT};
        constants[0].key = view("SCALE");
        constants[0].value = static_cast<double>(g_scale);
        constants[1].key = view("TILE");
        constants[1].value = static_cast<double>(g_tile);
        constants[2].key = view("EXPLICIT_FMA");
        constants[2].value = explicit_fma ? 1.0 : 0.0;
        // a shader loaded with PS2_GS_SHADER may lack the later constants; TILE and EXPLICIT_FMA are listed only when it declares them
        const bool has_tile = shader_text.empty() || shader_text.find("override TILE") != std::string::npos;
        const bool has_fma = shader_text.empty() || shader_text.find("override EXPLICIT_FMA") != std::string::npos;
        cd.compute.constantCount = has_tile ? (has_fma ? 3 : 2) : 1;
        cd.compute.constants = constants;
        g_pipelines[i] = wgpuDeviceCreateComputePipeline(g_device, &cd);
        if (!g_pipelines[i]) return false;
    }
    std::fprintf(stderr, "[gpu] %d shaders compiled in %.0f ms\n", kPipelines, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - compile_start).count());
    wgpuShaderModuleRelease(module);
    ensure_capacity(g_arena.size(), g_param_records.size());
    g_mode = m;
    return true;
}

void draw(const State &st, const Vertex *v, int count) {
    const rt_stats::Scope rt_scope(rt_stats::kGsDraw);  // PS2_RT_STATS
    if (g_image.active && !g_image.pending.empty()) flush_image();
    if (!g_deferred.empty()) defer_flush(kDeferDraw);  // (H127: it may read any of it - its texture, its CLUT)
    std::uint64_t attr = st.prim;
    if (!(st.prmodecont & 1u)) attr = (st.prim & 7u) | (st.prmode & ~7ull);
    const std::uint32_t prim = static_cast<std::uint32_t>(st.prim) & 7u;
    const Context &c = st.ctx[(attr >> 9) & 1u];
    SetupCache &cache = g_setup_cache;
    if (cache.generation != g_setup_generation || cache.attr != attr || cache.clut != g_clut_slot) {
        cache.generation = g_setup_generation;
        cache.attr = attr;
        cache.clut = g_clut_slot;
        const std::uint32_t *w = cache.setup;
        cache.flags = make_setup(st, attr, cache.setup);
        cache.key = static_cast<std::uint64_t>(w[1]) | (static_cast<std::uint64_t>(w[2]) << 14) | (static_cast<std::uint64_t>(w[3]) << 20) |
                    (static_cast<std::uint64_t>(w[5]) << 26) | (static_cast<std::uint64_t>(w[6]) << 40);
        if (cache.flags & 2u) {
            const std::uint32_t tw = w[15] & 0xFFu, th = w[15] >> 8;
            const int tex_w = std::max(1 << tw, static_cast<int>(w[18] >> 16) + 1), tex_h = std::max(1 << th, static_cast<int>(w[19] >> 16) + 1);
            cache.tex = region(w[12], w[13], w[14], 0, 0, tex_w - 1, tex_h - 1);
        }
    }
    const std::uint32_t *setup = cache.setup;
    const std::uint32_t flags = cache.flags;
    const bool fst = flags & 16u, iip = flags & 1u;
    const int ofx = static_cast<int>(c.xyoffset & 0xFFFFu), ofy = static_cast<int>((c.xyoffset >> 32) & 0xFFFFu);
    const int scax0 = static_cast<int>(setup[10] & 0xFFFFu), scax1 = static_cast<int>(setup[10] >> 16);
    const int scay0 = static_cast<int>(setup[11] & 0xFFFFu), scay1 = static_cast<int>(setup[11] >> 16);
    const auto sx = [&](const Vertex &p) { return (static_cast<float>(p.x) - static_cast<float>(ofx)) / 16.0f; };
    const auto sy = [&](const Vertex &p) { return (static_cast<float>(p.y) - static_cast<float>(ofy)) / 16.0f; };
    const float samples = static_cast<float>(g_scale);
    const auto first = [&](float lo) { return static_cast<int>(std::floor(std::ceil(lo * samples) / samples)); };

    std::uint32_t rec[kPrimWords] = {};
    int minx, miny, maxx, maxy;
    switch (prim) {
    case 3: case 4: case 5: {
        if (count < 3) return;
        const float x0 = sx(v[0]), y0 = sy(v[0]), x1 = sx(v[1]), y1 = sy(v[1]), x2 = sx(v[2]), y2 = sy(v[2]);
        const float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
        if (area == 0.0f) return;
        minx = std::max(scax0, first(std::min({x0, x1, x2})));
        maxx = std::min(scax1, static_cast<int>(std::ceil(std::max({x0, x1, x2}))) - 1);
        miny = std::max(scay0, first(std::min({y0, y1, y2})));
        maxy = std::min(scay1, static_cast<int>(std::ceil(std::max({y0, y1, y2}))) - 1);
        rec[1] = 0;
        const float xy[6] = {x0, y0, x1, y1, x2, y2};
        for (int i = 0; i < 6; ++i) rec[4 + i] = f2u(xy[i]);
        rec[10] = f2u(1.0f / area);
        const float sg = area > 0.0f ? 1.0f : -1.0f;
        const auto inclusive = [&](float ax, float ay, float bx, float by) {
            const float gx = (ay - by) * sg, gy = (bx - ax) * sg;
            return gx > 0.0f || (gx == 0.0f && gy > 0.0f);
        };
        rec[27] = (inclusive(x1, y1, x2, y2) ? 1u : 0u) | (inclusive(x2, y2, x0, y0) ? 2u : 0u) | (inclusive(x0, y0, x1, y1) ? 4u : 0u);
        for (int i = 0; i < 3; ++i) attrs(rec, i, v[i], fst, iip ? nullptr : &v[2]);
        rec[24] = v[0].z;
        rec[25] = f2u(static_cast<float>(static_cast<std::int64_t>(v[1].z) - static_cast<std::int64_t>(v[0].z)));
        rec[26] = f2u(static_cast<float>(static_cast<std::int64_t>(v[2].z) - static_cast<std::int64_t>(v[0].z)));
        break;
    }
    case 6: {
        const float x0 = sx(v[0]), y0 = sy(v[0]), x1 = sx(v[1]), y1 = sy(v[1]);
        minx = std::max(scax0, static_cast<int>(std::ceil(std::min(x0, x1))));
        maxx = std::min(scax1, static_cast<int>(std::ceil(std::max(x0, x1))) - 1);
        miny = std::max(scay0, static_cast<int>(std::ceil(std::min(y0, y1))));
        maxy = std::min(scay1, static_cast<int>(std::ceil(std::max(y0, y1))) - 1);
        rec[1] = 1;
        rec[4] = f2u(x0);
        rec[5] = f2u(y0);
        rec[6] = f2u(x1 - x0);
        rec[7] = f2u(y1 - y0);
        attrs(rec, 0, v[0], fst, nullptr);
        attrs(rec, 1, v[1], fst, nullptr);
        rec[24] = v[1].z;
        break;
    }
    case 1: case 2: {
        const float x0 = sx(v[0]), y0 = sy(v[0]), x1 = sx(v[1]), y1 = sy(v[1]);
        const int steps = static_cast<int>(std::max(std::fabs(x1 - x0), std::fabs(y1 - y0)));
        minx = std::max(scax0, static_cast<int>(std::floor(std::min(x0, x1))) - 1);
        maxx = std::min(scax1, static_cast<int>(std::ceil(std::max(x0, x1))) + 1);
        miny = std::max(scay0, static_cast<int>(std::floor(std::min(y0, y1))) - 1);
        maxy = std::min(scay1, static_cast<int>(std::ceil(std::max(y0, y1))) + 1);
        rec[1] = 2;
        rec[4] = f2u(x0);
        rec[5] = f2u(y0);
        rec[6] = f2u(x1);
        rec[7] = f2u(y1);
        rec[8] = static_cast<std::uint32_t>(steps);
        attrs(rec, 0, v[0], fst, iip ? nullptr : &v[1]);
        attrs(rec, 1, v[1], fst, nullptr);
        rec[24] = v[0].z;
        rec[25] = f2u(static_cast<float>(static_cast<std::int64_t>(v[1].z) - static_cast<std::int64_t>(v[0].z)));
        break;
    }
    case 0: {
        const int x = static_cast<int>(sx(v[0])), y = static_cast<int>(sy(v[0]));
        minx = maxx = x;
        miny = maxy = y;
        if (x < scax0 || x > scax1 || y < scay0 || y > scay1) return;
        rec[1] = 3;
        rec[4] = static_cast<std::uint32_t>(x);
        rec[5] = static_cast<std::uint32_t>(y);
        attrs(rec, 0, v[0], fst, nullptr);
        rec[24] = v[0].z;
        break;
    }
    default:
        return;
    }
    minx = std::max(minx, 0);
    miny = std::max(miny, 0);
    maxx = std::min(maxx, 2047);
    maxy = std::min(maxy, 2047);
    if (minx > maxx || miny > maxy) return;
    if (g_vram_access) {
        if (flags & 2u) access(VramAccess::draw_texture, cache.tex.lo, cache.tex.hi, false);
        const Range f = region(setup[1], setup[2], setup[3], minx, miny, maxx, maxy);
        g_access_kept = kept_bits(setup[3], setup[4], minx, maxx);
        access(VramAccess::draw_frame, f.lo, f.hi, true);
        g_access_kept = 0;
        const Range z = region(setup[5], setup[2], setup[6], minx, miny, maxx, maxy);
        access(VramAccess::draw_z, z.lo, z.hi, !(flags & 32u));  // a Z test reads it, a Z write writes it
    }
    if (g_batch_log_frame > 1 && frame_count() == g_batch_log_frame) {  // PS2_BATCH_LOG=<frame>: every shape of that frame, for working out how the batches could be cut differently offline
        int r[4] = {0, 0, 0, 0};
        const bool ok = (flags & 2u) && texel_rect(setup, v, count, prim, fst, r);
        std::fprintf(stderr, "[shape] box %d %d %d %d tex %d ok %d rect %d %d %d %d tbp %u tpsm %u fbp %u fpsm %u zbp %u zte %d zmsk %d key %llu fbmsk %08X flags %X alpha %X\n", minx, miny, maxx, maxy, (flags & 2u) ? 1 : 0, ok, r[0], r[1], r[2], r[3], setup[12], setup[14],
                     setup[1], setup[3], setup[5], (flags & 512u) ? 1 : 0, (flags & 32u) ? 1 : 0, static_cast<unsigned long long>(cache.key), setup[4], flags, setup[8]);
    }

    Batch &b = g_batch;
    const bool zte = flags & 512u;
    const std::uint64_t key = cache.key;
    if (b.key != ~0ull && b.key != key) {
        g_why = kWhyKey;
        emit_all();
    }
    const Range &tex = cache.tex;
    if (flags & 2u) {
        if (!b.prims.empty()) {
            batch_ranges();
            // A texture made of the upper byte of 32-bit words (PSMT8H, PSMT4HL, PSMT4HH) is not changed by a 24-bit depth buffer: the drawing
            // program writes a PSMZ24 depth value with a 24-bit mask (and/or on the word), so bits 24 to 31 stay as they were. God of War I
            // keeps such a texture in the upper byte of its depth buffer and reads it in hundreds of small draws below deck (docs/gow1.md).
            const std::uint32_t tpsm = setup[14];
            const bool upper_byte = tpsm == PSMT8H || tpsm == PSMT4HL || tpsm == PSMT4HH;
            const bool z_untouched = upper_byte && b.zpsm == PSMZ24;
            // The same holds for a 24-bit colour buffer: write_frame (gs.wgsl) keeps bits 24 to 31 of a PSMCT24 word. Gundam vs. Zeta Gundam
            // keeps its font in the upper byte of its 24-bit colour buffer and reads it in thousands of small draws per menu frame (docs/gvz.md).
            const bool fb_untouched = upper_byte && b.fpsm == PSMCT24;
            const auto written = [&](const Range &t) { return (!fb_untouched && t.overlaps(b.fb_range.lo, b.fb_range.hi)) || (b.zwrite && !z_untouched && t.overlaps(b.z_range.lo, b.z_range.hi)); };
            int rect[4];
            if (written(tex)) {
                if (!texel_rect(setup, v, count, prim, fst, rect)) {
                    g_why = kWhyTexel;
                    emit_all();
                } else {
                    const Range used = region(setup[12], setup[13], setup[14], rect[0], rect[1], rect[2], rect[3]);
                    const bool small = rect[2] - rect[0] < 64 && rect[3] - rect[1] < 64;
                    const bool cached = b.texflushes == g_texflushes && small && shares_frame(setup, b);
                    const bool same = shares_frame(setup, b);
                    const bool frame = !cached && (same ? drawn_under(b, rect) : used.overlaps(b.fb_range.lo, b.fb_range.hi));
                    if (frame || (b.zwrite && !z_untouched && used.overlaps(b.z_range.lo, b.z_range.hi))) {
                        if (g_batch_log_frame > 1 && frame_count() == g_batch_log_frame) {
                            int hit = -1;
                            const std::size_t n = b.boxes.size() / 2;
                            for (std::size_t i = 0; i < n && hit < 0; ++i) {
                                const std::uint32_t lo = b.boxes[i * 2], hi = b.boxes[i * 2 + 1];
                                if (rect[0] <= static_cast<int>(hi & 0xFFFFu) && static_cast<int>(lo & 0xFFFFu) <= rect[2] && rect[1] <= static_cast<int>(hi >> 16) && static_cast<int>(lo >> 16) <= rect[3]) hit = static_cast<int>(i);
                            }
                            const std::uint32_t hl = hit >= 0 ? b.boxes[hit * 2] : 0, hh = hit >= 0 ? b.boxes[hit * 2 + 1] : 0;
                            std::fprintf(stderr, "[why] prim %d of batch (%zu shapes) type %u: texel rect %d,%d-%d,%d tex bp %u psm %u fb bp %u psm %u same %d cached %d small %d hit shape %d box %u,%u-%u,%u zwrite %d\n", count, n, prim, rect[0], rect[1], rect[2], rect[3],
                                         setup[12], setup[14], setup[1], setup[3], same, cached, small, hit, hl & 0xFFFFu, hl >> 16, hh & 0xFFFFu, hh >> 16, b.zwrite);
                        }
                        g_why = frame ? (same ? kWhyUnder : kWhyOverlap) : kWhyZ;
                        emit_all();
                    }
                }
            }
        }
    }
    if (b.prims.empty()) {
        b.texflushes = g_texflushes;
        b.key = key;
        b.fbp = setup[1];
        b.fbw = setup[2];
        b.fpsm = setup[3];
        b.zbp = setup[5];
        b.zpsm = setup[6];
        b.zte = false;
        b.zwrite = false;
        b.rx1 = -2;
    }
    b.zte = b.zte || zte;
    b.zwrite = b.zwrite || (zte && !(flags & 32u));
    const std::size_t setups = b.setups.size() / kSetupWords;
    std::uint32_t setup_index;
    if (setups && std::memcmp(b.setups.data() + (setups - 1) * kSetupWords, setup, kSetupWords * 4) == 0) {
        setup_index = static_cast<std::uint32_t>(setups - 1);
    } else {
        setup_index = static_cast<std::uint32_t>(setups);
        b.setups.insert(b.setups.end(), setup, setup + kSetupWords);
    }
    if (flags & 2u) {
        if (g_batch_reads.empty() || g_batch_reads.back().lo != tex.lo || g_batch_reads.back().hi != tex.hi) {
            bool known = false;
            for (const Range &t : g_batch_reads) known = known || (t.lo <= tex.lo && tex.hi <= t.hi);
            if (!known) g_batch_reads.push_back(tex);
        }
    }
    rec[0] = setup_index;
    rec[2] = static_cast<std::uint32_t>(minx) | (static_cast<std::uint32_t>(miny) << 16);
    rec[3] = static_cast<std::uint32_t>(maxx) | (static_cast<std::uint32_t>(maxy) << 16);
    b.prims.insert(b.prims.end(), rec, rec + kPrimWords);
    b.boxes.push_back(rec[2]);
    b.boxes.push_back(rec[3]);
    b.minx = std::min(b.minx, minx);
    b.miny = std::min(b.miny, miny);
    b.maxx = std::max(b.maxx, maxx);
    b.maxy = std::max(b.maxy, maxy);
    if (b.prims.size() >= kPrimWords * 65536) {
        g_why = kWhySize;
        emit_all();
    }
}

void image_begin(const State &s) {
    const rt_stats::Scope rt_scope(rt_stats::kGsUpload);  // PS2_RT_STATS
    flush_image();
    Image &im = g_image;
    const std::uint64_t buf = s.bitbltbuf, pos = s.trxpos, reg = s.trxreg;
    im = Image{};
    im.dbp = static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu;
    im.dbw = static_cast<std::uint32_t>(buf >> 48) & 0x3Fu;
    im.dpsm = static_cast<std::uint32_t>(buf >> 56) & 0x3Fu;
    im.dsax = static_cast<std::uint32_t>(pos >> 32) & 0x7FFu;
    im.dsay = static_cast<std::uint32_t>(pos >> 48) & 0x7FFu;
    im.rrw = static_cast<std::uint32_t>(reg) & 0xFFFu;
    im.total = im.rrw * (static_cast<std::uint32_t>(reg >> 32) & 0xFFFu);
    im.bpp = bits_per_pixel(im.dpsm);
    im.id = ++g_image_ids ? g_image_ids : ++g_image_ids;
    im.active = im.total != 0;
    if (im.active && g_vram_access) {
        const std::uint32_t rows = (im.total + im.rrw - 1) / std::max<std::uint32_t>(im.rrw, 1u);
        const Range r = region(im.dbp, im.dbw, im.dpsm, static_cast<int>(im.dsax), static_cast<int>(im.dsay),
                               static_cast<int>(im.dsax + im.rrw) - 1, static_cast<int>(im.dsay + rows) - 1);
        access(VramAccess::upload, r.lo, r.hi, true);
    }
}

void image_data(const std::uint8_t *data, std::size_t bytes) {
    const rt_stats::Scope rt_scope(rt_stats::kGsUpload);  // PS2_RT_STATS
    Image &im = g_image;
    if (!im.active) return;
    if (im.pending.empty() && !im.lead_bits) {
        const std::uint64_t used = queue_upload(data, bytes, 0);
        const std::size_t whole = static_cast<std::size_t>(used / 8);
        if (im.done < im.total && whole < bytes) im.pending.assign(data + whole, data + bytes);
        im.lead_bits = static_cast<std::uint32_t>(used % 8);
        finish_image_if_done();
        return;
    }
    im.pending.insert(im.pending.end(), data, data + bytes);
}

void local_copy(const State &s) {
    const rt_stats::Scope rt_scope(rt_stats::kGsCopy);  // PS2_RT_STATS
    g_why = kWhyCopy;
    flush_all();
    defer_flush(kDeferCopy);
    g_why = kWhyFlush;
    const std::uint64_t buf = s.bitbltbuf, pos = s.trxpos, reg = s.trxreg;
    const std::uint32_t w = static_cast<std::uint32_t>(reg) & 0xFFFu, h = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    if (!w || !h) return;
    if (g_vram_access) {
        const int sx = static_cast<int>(pos) & 0x7FF, sy = static_cast<int>(pos >> 16) & 0x7FF;
        const int dx = static_cast<int>(pos >> 32) & 0x7FF, dy = static_cast<int>(pos >> 48) & 0x7FF;
        const Range r = region(static_cast<std::uint32_t>(buf) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 16) & 0x3Fu, static_cast<std::uint32_t>(buf >> 24) & 0x3Fu,
                               sx, sy, sx + static_cast<int>(w) - 1, sy + static_cast<int>(h) - 1);
        const Range d = region(static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                               dx, dy, dx + static_cast<int>(w) - 1, dy + static_cast<int>(h) - 1);
        access(VramAccess::copy_source, r.lo, r.hi, false);
        access(VramAccess::copy_dest, d.lo, d.hi, true);
        flush_all();  // the native work recorded above runs before the copy
    }
    mark_rendered(pages(static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                        static_cast<int>(pos >> 32) & 0x7FF, static_cast<int>(pos >> 48) & 0x7FF, (static_cast<int>(pos >> 32) & 0x7FF) + static_cast<int>(w) - 1,
                        (static_cast<int>(pos >> 48) & 0x7FF) + static_cast<int>(h) - 1));
    const std::uint32_t read = push_params({static_cast<std::uint32_t>(buf) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 16) & 0x3Fu, static_cast<std::uint32_t>(buf >> 24) & 0x3Fu,
                                            static_cast<std::uint32_t>(pos) & 0x7FFu, static_cast<std::uint32_t>(pos >> 16) & 0x7FFu, w, h});
    const std::uint32_t write = push_params({static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, static_cast<std::uint32_t>(buf >> 56) & 0x3Fu,
                                             static_cast<std::uint32_t>(pos >> 32) & 0x7FFu, static_cast<std::uint32_t>(pos >> 48) & 0x7FFu, w, h,
                                             static_cast<std::uint32_t>(pos >> 59) & 3u});
    dispatch_linear(kCopyRead, w * h * g_scale * g_scale, read);
    dispatch_linear(kCopyWrite, w * h * g_scale * g_scale, write);
}

void load_clut(std::uint64_t tex0, std::uint64_t texclut) {
    const rt_stats::Scope rt_scope(rt_stats::kGsClut);  // PS2_RT_STATS
    flush_image();
    if (!g_defer && g_clut_loads + 2 >= kClutSlots) {
        emit_all();
        submit();
    }
    const std::uint32_t psm = static_cast<std::uint32_t>(tex0 >> 20) & 0x3Fu;
    const std::uint32_t cpsm = (static_cast<std::uint32_t>(tex0 >> 51) & 0xFu) == 0 ? PSMCT32 : static_cast<std::uint32_t>(tex0 >> 51) & 0xFu;
    const std::uint32_t next = (g_clut_slot + 1) % kClutSlots;
    const std::uint32_t tc = static_cast<std::uint32_t>(texclut);
    const std::uint32_t cbp = static_cast<std::uint32_t>(tex0 >> 37) & 0x3FFFu, csm = static_cast<std::uint32_t>(tex0 >> 55) & 1u;
    const std::uint32_t cbw = tc & 0x3Fu, cou = (tc >> 6) & 0x3Fu, cov = (tc >> 12) & 0x3FFu;
    PreOp op;
    op.clut = true;
    const std::uint32_t rec[10] = {g_clut_slot, next, cbp, cpsm, csm, static_cast<std::uint32_t>(tex0 >> 56) & 0x1Fu, (psm == PSMT8 || psm == PSMT8H) ? 1u : 0u, cbw, cou, cov};
    std::memcpy(op.rec, rec, sizeof rec);
    op.range = csm ? region(cbp, cbw, cpsm, static_cast<int>(cou * 16), static_cast<int>(cov), static_cast<int>(cou * 16 + 255), static_cast<int>(cov))
                   : region(cbp, 1, cpsm, 0, 0, 15, 15);
    g_clut_slot = next;
    if (g_defer) {  // (H127: its slot ring position kept; it runs in order with the uploads before it)
        defer(op, nullptr, 0);
        return;
    }
    queue_pre(op);
    ++g_clut_loads;
}

void texflush() { ++g_texflushes; }

void flush() {
    if (g_mode == Mode::off) return;
    flush_all();
    submit();
    if (g_batch_log) {
        std::uint32_t runs = 0, prims = 0;
        for (int w = 0; w < kWhys; ++w) runs += g_why_runs[w], prims += g_why_prims[w];
        if (runs) {
            std::fprintf(stderr, "[batch] frame %llu: %u runs, %u shapes, ended by:", static_cast<unsigned long long>(frame_count()), runs, prims);
            for (int w = 0; w < kWhys; ++w)
                if (g_why_runs[w]) std::fprintf(stderr, " %s %u (%u shapes)", kWhyName[w], g_why_runs[w], g_why_prims[w]);
            std::fprintf(stderr, "\n");
        }
        for (int w = 0; w < kWhys; ++w) g_why_runs[w] = g_why_prims[w] = 0;
    }
    if (!g_bench.configured || g_bench.done) return;
    ++g_vblanks;
    if (g_bench.capturing) bench_run();
    else if (g_vblanks + 1 == g_bench.vblank) bench_start();
}

void wait_idle() {
    flush_all();
    submit();
    bool done = false;
    WGPUQueueWorkDoneCallbackInfo cb = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUQueueWorkDoneStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
    cb.userdata1 = &done;
    wgpuQueueOnSubmittedWorkDone(g_queue, cb);
    wait_until(done);
}

// PS2_DOWNLOAD_LOG=1: every read of GS memory back to the EE, with a hash of the bytes (backends compared run by run)
void log_download(const char *kind, const std::uint8_t *bytes, std::uint32_t offset, std::uint32_t size) {
    static const bool on = std::getenv("PS2_DOWNLOAD_LOG") != nullptr;
    if (!on) return;
    std::uint64_t h = 1469598103934665603ull;
    for (std::uint32_t i = 0; i < size; ++i) h = (h ^ bytes[i]) * 1099511628211ull;
    std::fprintf(stderr, "[download] frame %llu %s %06X+%X %016llx\n", static_cast<unsigned long long>(frame_count()), kind, offset, size,
                 static_cast<unsigned long long>(h));
}

struct PendingDownload {
    WGPUBuffer buffer = nullptr;
    std::uint64_t capacity = 0;
    std::uint8_t *memory = nullptr;
    std::uint32_t offset = 0, bytes = 0, serial = 0;
    bool busy = false, ready = false;
} g_pending;

void collect_download() {
    if (!g_pending.busy || !g_pending.ready) return;
    const void *mapped = wgpuBufferGetConstMappedRange(g_pending.buffer, 0, g_pending.bytes);
    if (mapped) std::memcpy(g_pending.memory + g_pending.offset, mapped, g_pending.bytes);
    log_download("async", g_pending.memory + g_pending.offset, g_pending.offset, g_pending.bytes);
    wgpuBufferUnmap(g_pending.buffer);
    g_pending.busy = g_pending.ready = false;
}

bool download_async(std::uint8_t *memory, std::uint32_t offset, std::uint32_t bytes, std::uint32_t serial) {
    collect_download();
    if (g_pending.busy) return false;
    if (g_pending.capacity < bytes) {
        if (g_pending.buffer) wgpuBufferRelease(g_pending.buffer);
        g_pending.capacity = bytes;
        g_pending.buffer = make_buffer(bytes, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }
    if (g_vram_access) access(VramAccess::download, offset, static_cast<std::uint64_t>(offset) + bytes, false);
    flush_image();
    defer_touch(offset, static_cast<std::uint64_t>(offset) + bytes, kDeferDownload);
    flush_all();
    if (g_scale != 1) dispatch_linear(kResolve, bytes / 4, push_params({offset / 4}));
    submit();
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    wgpuCommandEncoderCopyBufferToBuffer(enc, g_scale == 1 ? g_vram : g_scratch, offset, g_pending.buffer, 0, bytes);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    queue_submit(1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    g_pending.memory = memory;
    g_pending.offset = offset;
    g_pending.bytes = bytes;
    g_pending.serial = serial;
    g_pending.busy = true;
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *, void *) {
        if (status == WGPUMapAsyncStatus_Success) g_pending.ready = true;
        else g_pending.busy = false;
    };
    wgpuBufferMapAsync(g_pending.buffer, WGPUMapMode_Read, 0, bytes, cb);
    return true;
}

bool finish_download(std::uint32_t serial) {
    if (!g_pending.busy || g_pending.serial != serial) return false;
    while (g_pending.busy && !g_pending.ready) pump();
    const bool done = g_pending.ready;
    collect_download();
    return done;
}

void download(std::uint8_t *memory, std::uint32_t offset, std::uint32_t bytes) {
    if (g_vram_access) access(VramAccess::download, offset, static_cast<std::uint64_t>(offset) + bytes, false);
    flush_image();
    defer_touch(offset, static_cast<std::uint64_t>(offset) + bytes, kDeferDownload);
    flush_all();
    if (g_scale == 1) {
        submit();
        read_back(g_vram, bytes, memory + offset, offset);
        log_download("sync", memory + offset, offset, bytes);
        return;
    }
    dispatch_linear(kResolve, bytes / 4, push_params({offset / 4}));
    submit();
    read_back(g_scratch, bytes, memory + offset, offset);
    log_download("sync", memory + offset, offset, bytes);
}

void read_state(std::vector<std::uint32_t> &vram, std::uint32_t &scale, std::vector<std::uint32_t> &clut) {
    flush_image();
    defer_flush(kDeferState);
    flush_all();
    submit();
    scale = g_scale;
    vram.resize(static_cast<std::size_t>(kMemorySize / 4) * g_scale * g_scale);
    read_back(g_vram, vram.size() * 4, vram.data());
    clut.resize(kClutEntries);
    read_back(g_clut, kClutEntries * 4, clut.data(), static_cast<std::uint64_t>(g_clut_slot) * kClutEntries * 4);
}

void write_state(const std::vector<std::uint32_t> &vram, std::uint32_t scale, const std::vector<std::uint32_t> &clut) {
    g_deferred.clear(), g_deferred_bytes = 0, std::fill(g_by_used.begin(), g_by_used.end(), false), g_rect_ops.clear();
    for (std::uint64_t &o : g_clut_owner) o = 0;
    std::fill(g_clut_reader.begin(), g_clut_reader.end(), 0);  // (H127: the state's GS memory replaces what they would have written)
    for (std::vector<std::uint64_t> &o : g_page_owners) o.clear();
    if (g_pre_submit) g_pre_submit();
    wait_idle();
    const std::size_t words = kMemorySize / 4;
    const std::uint32_t from = scale * scale, to = g_scale * g_scale;
    std::fill(std::begin(g_rendered), std::end(g_rendered), from == to && to > 1);
    if (from == to && vram.size() == words * to) {
        wgpuQueueWriteBuffer(g_queue, g_vram, 0, vram.data(), vram.size() * 4);
    } else {
        std::vector<std::uint32_t> layers(words * to);
        for (std::size_t w = 0; w < words; ++w)
            for (std::uint32_t k = 0; k < to; ++k) layers[w * to + k] = vram[w * from];
        wgpuQueueWriteBuffer(g_queue, g_vram, 0, layers.data(), layers.size() * 4);
    }
    if (clut.size() >= kClutEntries) wgpuQueueWriteBuffer(g_queue, g_clut, static_cast<std::uint64_t>(g_clut_slot) * kClutEntries * 4, clut.data(), kClutEntries * 4);
    wait_idle();
}

void stats() {
    if (g_mode == Mode::off) return;
    std::fprintf(stderr, "[gpu] %llu submits, dispatches:", static_cast<unsigned long long>(g_submits));
    for (int i = 0; i < kPipelines; ++i) std::fprintf(stderr, " %s %llu", kEntryPoints[i], static_cast<unsigned long long>(g_dispatches[i]));
    std::fprintf(stderr, "\n");
}

void configure_surface() {
    WGPUSurfaceConfiguration config = WGPU_SURFACE_CONFIGURATION_INIT;
    config.device = g_device;
    config.format = g_surface_format;
    config.usage = WGPUTextureUsage_RenderAttachment;
    config.width = std::max(g_surface_width, 1u);
    config.height = std::max(g_surface_height, 1u);
    config.presentMode = g_present_mode;
    config.alphaMode = WGPUCompositeAlphaMode_Auto;
#ifndef __EMSCRIPTEN__
    WGPUSurfaceConfigurationExtras extras = {};
    if (g_frame_latency) {
        extras.chain.sType = static_cast<WGPUSType>(WGPUSType_SurfaceConfigurationExtras);
        extras.desiredMaximumFrameLatency = g_frame_latency;
        config.nextInChain = &extras.chain;
    }
#endif
    wgpuSurfaceConfigure(g_surface, &config);
}

const char *present_mode_name(WGPUPresentMode mode) {
    switch (mode) {
    case WGPUPresentMode_Fifo: return "Fifo";
    case WGPUPresentMode_FifoRelaxed: return "FifoRelaxed";
    case WGPUPresentMode_Immediate: return "Immediate";
    case WGPUPresentMode_Mailbox: return "Mailbox";
    default: return "?";
    }
}

// The Vulkan backend's presenter (runtime/src/vk, PRESENTER_DESIGN.md phase 1): a thread of its own presents the newest
// finished picture at each screen refresh. Absent (null) with wgpu-native. PS2_PRESENTER=0 presents here as before.
// With the picture: its tick (the emulation frame it was posted at) and that tick's and the previous tick's moments on the
// steady clock (ps2/tick_clock.hpp, 0 when unknown), for the blend clock.
extern "C" __attribute__((weak)) void ps2vk_present_picture(WGPUSurface surface, WGPUTexture picture, std::uint64_t tick, std::int64_t tick_ns,
                                                           std::int64_t previous_tick_ns);

bool presenter_on() {
    static const bool on = ps2vk_present_picture != nullptr && os::env("PS2_PRESENTER") != "0";
    return on;
}

// In-between pictures (H21, PRESENTER_DESIGN.md "Blending between ticks"): beside each tick's picture, pictures of the
// tick at the alphas the presenter expects its refreshes to show (ps2vk_blend_alphas: none on a screen that refreshes
// once a tick), each drawn by the native renderer's hook into the third picture area of the scratch, put through the
// same display blit into a picture of their own (a ring of kBlendRing) and handed over (ps2vk_present_blend_picture)
// before the tick's own picture, so the presenter has them all when the tick arrives. PS2_BLEND_PICTURES=0: none.
extern "C" __attribute__((weak)) int ps2vk_blend_alphas(std::uint64_t tick, std::int64_t tick_ns, std::int64_t previous_tick_ns, float *alphas, int max);
extern "C" __attribute__((weak)) void ps2vk_present_blend_picture(WGPUSurface surface, WGPUTexture picture, std::uint64_t tick, float alpha);
extern "C" __attribute__((weak)) void ps2vk_wait_submitted();
bool (*g_blend_hook)(const DisplayRead &, std::uint64_t, float) = nullptr;  // ps2/gpu_access.hpp set_blend_pictures
constexpr int kOwnRing = 4;
constexpr int kBlendPerTick = 4, kBlendRing = 3 * kBlendPerTick;              // a picture is drawn again two ticks later at the soonest
std::uint32_t blend_base() { return g_copy_words + 2 * g_field_words; }
// PS2_BLEND_TEST=1 (no hook set): each in-between picture is the tick's own display read-out again, to try the hand-over
// and the presenter's choice without a renderer that draws at alpha (the pictures look the same; PS2_BLEND_LOG counts them;
// on a 60 Hz screen PS2_BLEND_LATENCY=<ms>, a few ms above the measured target, makes the clock ask for alphas below 1)
bool blend_test_hook(const DisplayRead &read, std::uint64_t, float) { return g_display_hook && g_display_hook(read); }

// PS2_BLIT_SAMPLED: blit.wgsl's texture form (init_blit's, its reads already from picture_now / picture_before) rewritten for the sampler
constexpr const char kSampledLooks[] =
#include "blit_sampled.inc"
    ;
bool sampled_looks(std::string &code) {
    std::string out = code;
    const auto swap = [&](const char *from, const char *to) {
        const std::size_t at = out.find(from);
        if (at == std::string::npos) return false;
        out.replace(at, std::strlen(from), to);
        return true;
    };
    const bool ok = swap("var picture_now: texture_2d<u32>;", "var picture_now: texture_2d<f32>;\n@group(0) @binding(3) var smooth_tap: sampler;") &&
                    swap("var picture_before: texture_2d<u32>;", "var picture_before: texture_2d<f32>;") &&
                    swap("return unpack4x8unorm(textureLoad(picture_now, vec2<i32>(i32(cx), i32(cy)), 0).r);", "return textureLoad(picture_now, vec2<i32>(i32(cx), i32(cy)), 0);") &&
                    swap("return unpack4x8unorm(textureLoad(picture_before, vec2<i32>(i32(cx), i32(cy)), 0).r);", "return textureLoad(picture_before, vec2<i32>(i32(cx), i32(cy)), 0);") &&
                    swap("    let origin = floor(p);\n    let f = p - origin;\n    let x = i32(origin.x);\n    let y = i32(origin.y);\n    let top =", "    return tap_of(base, p + 0.5);\n}\n\nfn sample_by_hand(base: u32, p: vec2<f32>) -> vec4<f32> {\n    let origin = floor(p);\n    let f = p - origin;\n    let x = i32(origin.x);\n    let y = i32(origin.y);\n    let top =") &&
                    swap("c = sharp_scene(in.uv);", "c = sharp_scene_sampled(in.uv);");
    if (ok) code = out + kSampledLooks;
    std::fprintf(stderr, "[gpu] PS2_BLIT_SAMPLED: the looks through the GPU's sampler%s\n", ok ? "" : " (the shader has changed: by hand as before)");
    return ok;
}

bool attach_surface(const SurfaceTarget &target) {
    if (g_mode != Mode::primary || !g_device) return false;
    WGPUSurfaceDescriptor sd = WGPU_SURFACE_DESCRIPTOR_INIT;
#ifdef __EMSCRIPTEN__
    WGPUEmscriptenSurfaceSourceCanvasHTMLSelector canvas = WGPU_EMSCRIPTEN_SURFACE_SOURCE_CANVAS_HTML_SELECTOR_INIT;
    canvas.selector = view(target.selector ? target.selector : "#canvas");
    sd.nextInChain = &canvas.chain;
#elif defined(_WIN32)
    WGPUSurfaceSourceWindowsHWND hwnd = WGPU_SURFACE_SOURCE_WINDOWS_HWND_INIT;
    if (target.kind != SurfaceTarget::Win32) return false;
    hwnd.hinstance = target.display;
    hwnd.hwnd = target.surface;
    sd.nextInChain = &hwnd.chain;
#elif defined(__APPLE__)
    WGPUSurfaceSourceMetalLayer metal = WGPU_SURFACE_SOURCE_METAL_LAYER_INIT;
    if (target.kind != SurfaceTarget::Metal) return false;
    metal.layer = target.surface;
    sd.nextInChain = &metal.chain;
#else
    WGPUSurfaceSourceXlibWindow xlib = WGPU_SURFACE_SOURCE_XLIB_WINDOW_INIT;
    WGPUSurfaceSourceWaylandSurface wayland = WGPU_SURFACE_SOURCE_WAYLAND_SURFACE_INIT;
    if (target.kind == SurfaceTarget::X11) {
        xlib.display = target.display;
        xlib.window = target.window;
        sd.nextInChain = &xlib.chain;
    } else if (target.kind == SurfaceTarget::Wayland) {
        wayland.display = target.display;
        wayland.surface = target.surface;
        sd.nextInChain = &wayland.chain;
    } else if (target.kind != SurfaceTarget::Display) {  // (Display - the PS5: nothing to hand over, the backend takes the screen's own plane)
        return false;
    }
#endif
    g_surface = wgpuInstanceCreateSurface(g_instance, &sd);
    if (!g_surface) return false;
    WGPUSurfaceCapabilities caps = WGPU_SURFACE_CAPABILITIES_INIT;
    if (wgpuSurfaceGetCapabilities(g_surface, g_adapter, &caps) != WGPUStatus_Success || !caps.formatCount) {
        wgpuSurfaceRelease(g_surface);
        g_surface = nullptr;
        return false;
    }
    g_surface_format = caps.formats[0];
    for (std::size_t i = 0; i < caps.formatCount; ++i)
        if (caps.formats[i] == WGPUTextureFormat_BGRA8Unorm || caps.formats[i] == WGPUTextureFormat_RGBA8Unorm) {
            g_surface_format = caps.formats[i];
            break;
        }
    if (os::env("PS2_HDR") == "1") {
        for (std::size_t i = 0; i < caps.formatCount; ++i)
            if (caps.formats[i] == WGPUTextureFormat_RGB10A2Unorm) g_surface_format = caps.formats[i], g_hdr = true;
        std::fprintf(stderr, g_hdr ? "[gpu] PS2_HDR: the window is HDR10 (10 bits a channel, BT.2020, PQ)\n"
                                   : "[gpu] PS2_HDR: this screen offers no HDR10 picture (is HDR on in the display settings?): 8 bits as before\n");
    }
    g_present_mode = WGPUPresentMode_Fifo;
    for (const WGPUPresentMode wanted : {WGPUPresentMode_Immediate, WGPUPresentMode_Mailbox})
        for (std::size_t i = 0; i < caps.presentModeCount; ++i)
            if (caps.presentModes[i] == wanted) g_present_mode = wanted;
#ifdef __APPLE__
    // (2026-12-24, the lead's MacBook: Immediate tore the picture in half) a Mac screen has no VRR for a game's window: vsync (Fifo)
    g_present_mode = WGPUPresentMode_Fifo;
#endif
    // PS2_PRESENT_MODE=fifo, relaxed, mailbox or immediate asks for one mode (when the surface offers it); PS2_FRAME_LATENCY=1..8 sets how many
    // pictures the swap chain keeps in flight. Both are for experiments (docs/speed.md); the log line below says what is used.
    if (std::string want = os::env("PS2_PRESENT_MODE"); !want.empty()) {
        for (char &c : want) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const WGPUPresentMode asked = want == "fifo" ? WGPUPresentMode_Fifo : want == "relaxed" ? WGPUPresentMode_FifoRelaxed : want == "mailbox" ? WGPUPresentMode_Mailbox : want == "immediate" ? WGPUPresentMode_Immediate : WGPUPresentMode_Undefined;
        bool offered = false;
        for (std::size_t i = 0; i < caps.presentModeCount; ++i) offered |= caps.presentModes[i] == asked;
        if (offered) g_present_mode = asked;
        else std::fprintf(stderr, "[gpu] PS2_PRESENT_MODE=%s is not fifo, relaxed, mailbox or immediate, or this surface does not offer it: ignored\n", want.c_str());
    }
    if (const int latency = std::atoi(os::env("PS2_FRAME_LATENCY").c_str()); latency >= 1 && latency <= 8) g_frame_latency = static_cast<std::uint32_t>(latency);
    // the presenter is paced by the screen: FIFO with one picture queued (it always takes the newest picture)
    if (presenter_on()) {
        if (os::env("PS2_PRESENT_MODE").empty()) g_present_mode = WGPUPresentMode_Fifo;
        if (!g_frame_latency) g_frame_latency = 1;
        std::fprintf(stderr, "[gpu] the presenter thread shows the newest picture at each screen refresh (PS2_PRESENTER=0: off)\n");
    }
    {
        std::string offers;
        for (std::size_t i = 0; i < caps.presentModeCount; ++i) offers += std::string(i ? ", " : "") + present_mode_name(caps.presentModes[i]);
        std::fprintf(stderr, "[gpu] presenting with %s (the surface offers %s), frame latency %s\n", present_mode_name(g_present_mode), offers.c_str(),
                     g_frame_latency ? std::to_string(g_frame_latency).c_str() : "default");
    }
    wgpuSurfaceCapabilitiesFreeMembers(caps);
    g_surface_width = target.width;
    g_surface_height = target.height;
    configure_surface();

    WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
    static std::string blit_code;  // (PS2_HDR: the words are 10-bit ones)
    blit_code = kBlitShader;
    if (g_hdr) {
        const std::string read8 = "unpack4x8unorm(";
        for (std::size_t at = blit_code.find(read8); at != std::string::npos; at = blit_code.find(read8, at)) blit_code.replace(at, read8.size(), "unpack_hdr(");
        blit_code += "\nfn unpack_hdr(v: u32) -> vec4<f32> { return vec4<f32>(f32(v & 1023u), f32((v >> 10u) & 1023u), f32((v >> 20u) & 1023u), 1023.0) / 1023.0; }\n";
    }
    source.code = {blit_code.c_str(), blit_code.size()};
    WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    md.nextInChain = &source.chain;
    md.label = view("blit");
    WGPUShaderModule module = wgpuDeviceCreateShaderModule(g_device, &md);
    WGPUBindGroupLayoutEntry le[2] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
    le[0].binding = 0;
    le[0].visibility = WGPUShaderStage_Fragment;
    le[0].buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
    le[1].binding = 1;
    le[1].visibility = WGPUShaderStage_Fragment;
    le[1].buffer.type = WGPUBufferBindingType_Uniform;
    WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    ld.entryCount = 2;
    ld.entries = le;
    WGPUBindGroupLayout layout = wgpuDeviceCreateBindGroupLayout(g_device, &ld);
    WGPUPipelineLayoutDescriptor pld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pld.bindGroupLayoutCount = 1;
    pld.bindGroupLayouts = &layout;
    WGPUPipelineLayout pipeline_layout = wgpuDeviceCreatePipelineLayout(g_device, &pld);
    WGPUColorTargetState color = WGPU_COLOR_TARGET_STATE_INIT;
    color.format = g_surface_format;
    WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
    fragment.module = module;
    fragment.entryPoint = view("fs");
    fragment.targetCount = 1;
    fragment.targets = &color;
    WGPURenderPipelineDescriptor rd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    rd.layout = pipeline_layout;
    rd.vertex.module = module;
    rd.vertex.entryPoint = view("vs");
    rd.fragment = &fragment;
    g_blit = wgpuDeviceCreateRenderPipeline(g_device, &rd);
    wgpuShaderModuleRelease(module);
    wgpuPipelineLayoutRelease(pipeline_layout);
    if (const char *v = std::getenv("PS2_BLIT_TEXTURE"); !(v && *v == '0')) {  // on by default (byte-identical, 0.87 ms less at 9x6 with the rows variant; =0 the buffer blit)  // the same shader, its texel() from textures
        g_blit_check = v && std::strcmp(v, "check") == 0;
        std::string code = blit_code;
        const std::string binding = "@group(0) @binding(0) var<storage, read> pixels: array<u32>;";
        const std::string read = g_hdr ? "return unpack_hdr(pixels[base + cy * blit.width + cx]);" : "return unpack4x8unorm(pixels[base + cy * blit.width + cx]);";
        const std::size_t b = code.find(binding), r = code.find(read);
        if (b != std::string::npos && r != std::string::npos) {
            code.replace(r, read.size(),
                         std::string("if (base == blit.current) { return UNPACK(textureLoad(picture_now, vec2<i32>(i32(cx), i32(cy)), 0).r); }\n"
                                     "    return UNPACK(textureLoad(picture_before, vec2<i32>(i32(cx), i32(cy)), 0).r);"));
            for (std::size_t at = code.find("UNPACK("); at != std::string::npos; at = code.find("UNPACK(")) code.replace(at, 7, g_hdr ? "unpack_hdr(" : "unpack4x8unorm(");
            code.replace(code.find(binding), binding.size(),
                         "@group(0) @binding(0) var picture_now: texture_2d<u32>;\n@group(0) @binding(2) var picture_before: texture_2d<u32>;");
            // PS2_BLIT_ROWS=1 (H26, the 120 Hz budget): the sharp look's 4x4 neighbourhood taken one row at a time, the cubic and
            // the four neighbour blends accumulated row by row in the original's order (each sum is ((r0 + r1) + r2) + r3 of
            // the same row4 products): 4 texels live instead of 16 (register pressure, not memory, looks like the limit:
            // texture reads gave only 6%). Whether a driver contracts the multiply-adds the same way in both forms decides
            // whether the bytes are the same: PS2_BLIT_TEXTURE=check says so.
#ifdef __APPLE__
            g_blit_sampled = true;
#endif
            if (const char *sampled = std::getenv("PS2_BLIT_SAMPLED"); sampled && *sampled) g_blit_sampled = *sampled != '0';
            g_blit_sampled = g_blit_sampled && !g_hdr && !g_blit_check;
            if (g_blit_sampled) g_blit_sampled = sampled_looks(code);
            if (const char *rows = std::getenv("PS2_BLIT_ROWS"); !g_blit_sampled && !(rows && *rows == '0')) {
                const std::string call = "c = sharp_scene(in.uv);";
                if (const std::size_t at = code.find(call); at != std::string::npos) {
                    code.replace(at, call.size(), "c = sharp_scene_rows(in.uv);");
                    code += R"WGSL(
fn sharp_row(x: i32, y: i32, cx: vec4<f32>, lx: vec4<f32>, wxm: vec4<f32>, wxp: vec4<f32>) -> array<vec3<f32>, 4> {
    let a = scene_texel(x + -1, y);
    let b = scene_texel(x + 0, y);
    let c = scene_texel(x + 1, y);
    let d = scene_texel(x + 2, y);
    return array<vec3<f32>, 4>(row4(a, b, c, d, cx), row4(a, b, c, d, lx), row4(a, b, c, d, wxm), row4(a, b, c, d, wxp));
}

fn sharp_scene_rows(uv: vec2<f32>) -> vec3<f32> {
    let size = vec2<f32>(f32(blit.width), f32(blit.height));
    let p = uv * size - 0.5;
    let origin = floor(p);
    let f = p - origin;
    let x = i32(origin.x);
    let y = i32(origin.y);
    let d = clamp(size / vec2<f32>(f32(blit.out_width), f32(blit.out_height)), vec2<f32>(0.0), vec2<f32>(0.99));
    let cx = catmull_rom(f.x);
    let cy = catmull_rom(f.y);
    let lx = linear_weights(f.x);
    let ly = linear_weights(f.y);
    let wxm = linear_weights(f.x - d.x);
    let wxp = linear_weights(f.x + d.x);
    let wyn = linear_weights(f.y - d.y);
    let wys = linear_weights(f.y + d.y);
    let r0 = sharp_row(x, y + -1, cx, lx, wxm, wxp);
    var c = r0[0] * cy.x;
    var n = r0[1] * wyn.x;
    var s = r0[1] * wys.x;
    var w = r0[2] * ly.x;
    var e = r0[3] * ly.x;
    let r1 = sharp_row(x, y + 0, cx, lx, wxm, wxp);
    c = c + r1[0] * cy.y;
    n = n + r1[1] * wyn.y;
    s = s + r1[1] * wys.y;
    w = w + r1[2] * ly.y;
    e = e + r1[3] * ly.y;
    let r2 = sharp_row(x, y + 1, cx, lx, wxm, wxp);
    c = c + r2[0] * cy.z;
    n = n + r2[1] * wyn.z;
    s = s + r2[1] * wys.z;
    w = w + r2[2] * ly.z;
    e = e + r2[3] * ly.z;
    let r3 = sharp_row(x, y + 2, cx, lx, wxm, wxp);
    c = c + r3[0] * cy.w;
    n = n + r3[1] * wyn.w;
    s = s + r3[1] * wys.w;
    w = w + r3[2] * ly.w;
    e = e + r3[3] * ly.w;
    let mn = min(min(min(n, s), min(w, e)), c);
    let mx = max(max(max(n, s), max(w, e)), c);
    let amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3<f32>(0.0001)), vec3<f32>(0.0), vec3<f32>(1.0)));
    let k = -amp * SHARPNESS;
    return (c + (n + s + w + e) * k) / (1.0 + 4.0 * k);
}
)WGSL";
                    std::fprintf(stderr, "[gpu] PS2_BLIT_ROWS: the sharp look row by row\n");
                }
            }
            code += R"WGSL(
@fragment
fn fs_plain(in: VertexOut) -> @location(0) vec4<f32> {
    let t = in.uv * vec2<f32>(f32(blit.width), f32(blit.height));
    return vec4<f32>(clamp(texel(blit.current, i32(floor(t.x)), i32(floor(t.y))).rgb, vec3<f32>(0.0), vec3<f32>(1.0)), 1.0);
}
)WGSL";
            WGPUShaderSourceWGSL tsource = WGPU_SHADER_SOURCE_WGSL_INIT;
            tsource.code = {code.c_str(), code.size()};
            WGPUShaderModuleDescriptor tmd = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
            tmd.nextInChain = &tsource.chain;
            tmd.label = view("blit_texture");
            WGPUShaderModule tmodule = wgpuDeviceCreateShaderModule(g_device, &tmd);
            WGPUBindGroupLayoutEntry te[4] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
            te[0].binding = 0, te[0].visibility = WGPUShaderStage_Fragment;
            te[0].texture.sampleType = g_blit_sampled ? WGPUTextureSampleType_Float : WGPUTextureSampleType_Uint, te[0].texture.viewDimension = WGPUTextureViewDimension_2D;
            te[1].binding = 1, te[1].visibility = WGPUShaderStage_Fragment, te[1].buffer.type = WGPUBufferBindingType_Uniform;
            te[2] = te[0], te[2].binding = 2;
            te[3].binding = 3, te[3].visibility = WGPUShaderStage_Fragment, te[3].sampler.type = WGPUSamplerBindingType_Filtering;
            if (g_blit_sampled) {
                WGPUSamplerDescriptor sd = WGPU_SAMPLER_DESCRIPTOR_INIT;  // (to the edge, and the shader keeps inside the picture itself)
                sd.magFilter = sd.minFilter = WGPUFilterMode_Linear;
                sd.maxAnisotropy = 1;
                g_blit_sampler = wgpuDeviceCreateSampler(g_device, &sd);
            }
            WGPUBindGroupLayoutDescriptor tld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
            tld.entryCount = g_blit_sampled ? 4 : 3, tld.entries = te;
            g_blit_tex_layout = wgpuDeviceCreateBindGroupLayout(g_device, &tld);
            WGPUPipelineLayoutDescriptor tpld = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
            tpld.bindGroupLayoutCount = 1, tpld.bindGroupLayouts = &g_blit_tex_layout;
            WGPUPipelineLayout tlayout = wgpuDeviceCreatePipelineLayout(g_device, &tpld);
            WGPUFragmentState tfragment = fragment;
            tfragment.module = tmodule;
            WGPURenderPipelineDescriptor trd = rd;
            trd.layout = tlayout, trd.vertex.module = tmodule, trd.fragment = &tfragment;
            g_blit_tex = wgpuDeviceCreateRenderPipeline(g_device, &trd);
            if (const char *plain = std::getenv("PS2_BLIT_PLAIN"); g_blit_tex && !(plain && *plain == '0')) {
                tfragment.entryPoint = view("fs_plain");
                g_blit_tex_plain = wgpuDeviceCreateRenderPipeline(g_device, &trd);
            }
            wgpuShaderModuleRelease(tmodule);
            wgpuPipelineLayoutRelease(tlayout);
            g_blit_texture = g_blit_tex != nullptr;
            std::fprintf(stderr, "[gpu] PS2_BLIT_TEXTURE: the blit reads the picture from textures%s\n", g_blit_texture ? "" : " (failed: the buffer as before)");
        }
    }
    g_blit_params = make_buffer(32, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
    WGPUBindGroupEntry be[2] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
    be[0].binding = 0;
    be[0].buffer = g_scratch;
    be[0].size = WGPU_WHOLE_SIZE;
    be[1].binding = 1;
    be[1].buffer = g_blit_params;
    be[1].size = 32;
    WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bd.layout = layout;
    bd.entryCount = 2;
    bd.entries = be;
    g_blit_group = wgpuDeviceCreateBindGroup(g_device, &bd);
    wgpuBindGroupLayoutRelease(layout);
    return g_blit != nullptr;
}

void resize_surface(std::uint32_t width, std::uint32_t height) {
    if (!g_surface || (width == g_surface_width && height == g_surface_height)) return;
    g_surface_width = width;
    g_surface_height = height;
    configure_surface();
}

bool has_surface() { return g_surface != nullptr; }

// PS2_PRESENT_LOG=1: once a second, where the window thread spent its time handing pictures to the screen (milliseconds per picture).
// "acquire" is the wait for the next picture of the swap chain: it is long when the graphics chip is still busy with the earlier ones.
struct PresentLog {
    using Clock = std::chrono::steady_clock;
    bool report = std::getenv("PS2_PRESENT_LOG") != nullptr;
    bool on = report || ps2::hitch::on();  // PS2_HITCH_LOG times the steps of every picture too
    Clock::time_point since = Clock::now(), mark = since;
    double flush = 0, acquire = 0, submit = 0, present = 0;
    std::uint32_t pictures = 0;
    void lap(double &into) {
        const auto now = Clock::now();
        into += std::chrono::duration<double, std::milli>(now - mark).count();
        mark = now;
    }
    void picture() {
        if (!report) return;
        ++pictures;
        const auto now = Clock::now();
        const double seconds = std::chrono::duration<double>(now - since).count();
        if (seconds < 1.0) return;
        std::fprintf(stderr, "[present] %u pictures in %.2f s; per picture: flush %.2f ms, acquire %.2f ms, submit %.2f ms, present %.2f ms (%s)\n", pictures, seconds,
                     flush / pictures, acquire / pictures, submit / pictures, present / pictures, present_mode_name(g_present_mode));
        since = now;
        flush = acquire = submit = present = 0;
        pictures = 0;
    }
};

// Getting the next picture of the swap chain can block: on NVIDIA with Wayland the driver waits for the compositor to give a buffer back.
// wgpu-native (wgpu-core, FRAME_TIMEOUT_MS) waits at most 1 s inside and then answers Timeout; Outdated and Lost mean the swap chain has
// to be made again; Error means it is not configured; Occluded (Metal only) means the window is covered and nothing was acquired.
// A picture that did not come is dropped (the game goes on, the screen keeps the old picture); the swap chain is made again only for
// Outdated, Lost and Error, or after kTimeoutsBeforeReconfigure Timeouts in a row. Every problem (and every wait over kSlowMs) leaves a
// line in the log: the first 20, then every 100th.
constexpr double kSlowMs = 500.0;
constexpr unsigned kTimeoutsBeforeReconfigure = 3;

const char *acquire_status_name(unsigned status) {
    switch (status) {
    case WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal: return "SuccessOptimal";
    case WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal: return "SuccessSuboptimal";
    case WGPUSurfaceGetCurrentTextureStatus_Timeout: return "Timeout";
    case WGPUSurfaceGetCurrentTextureStatus_Outdated: return "Outdated";
    case WGPUSurfaceGetCurrentTextureStatus_Lost: return "Lost";
    case WGPUSurfaceGetCurrentTextureStatus_Error: return "Error";
#ifndef __EMSCRIPTEN__
    case WGPUSurfaceGetCurrentTextureStatus_Occluded: return "Occluded";
#endif
    default: return "unknown";
    }
}

// Notes one acquire (status and how long it took); returns true when the swap chain should be configured again.
bool note_acquire(unsigned status, double ms) {
    static unsigned problems = 0, timeouts_in_row = 0;
    const bool success = status == WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal || status == WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal;
    timeouts_in_row = status == WGPUSurfaceGetCurrentTextureStatus_Timeout ? timeouts_in_row + 1 : 0;
    bool reconfigure = false;
    if (!success) {
        reconfigure = status != WGPUSurfaceGetCurrentTextureStatus_Timeout
#ifndef __EMSCRIPTEN__
                      && status != WGPUSurfaceGetCurrentTextureStatus_Occluded
#endif
                      ;
        if (timeouts_in_row >= kTimeoutsBeforeReconfigure) {
            reconfigure = true;
            timeouts_in_row = 0;
        }
    }
    if (!success || ms > kSlowMs) {
        if (problems < 20 || problems % 100 == 0)
            std::fprintf(stderr, "[present] getting the next screen picture: status %s after %.0f ms (problem %u)%s%s\n", acquire_status_name(status), ms, problems + 1,
                         success ? "" : ": this picture is dropped", reconfigure ? ", the swap chain is made again" : "");
        ++problems;
    }
    return reconfigure;
}

// PS2_PRESENT_FAKE=<status>:<n> (a test aid) makes every n-th picture answer with that status number (3 Timeout, 4 Outdated, 5 Lost,
// 6 Error) without asking the driver, to check the handling above. Status 0 stands still for 12 s inside the wait instead (a stuck
// driver: the watchdog must say where the window thread is) and then asks the driver as usual.
struct FakeStatus {
    unsigned status = 0, every = 0, count = 0;
    FakeStatus() {
        if (const char *t = std::getenv("PS2_PRESENT_FAKE")) std::sscanf(t, "%u:%u", &status, &every);
    }
    bool hit() { return every && ++count % every == 0; }
};

// The display read-out of src, for set_vram_access.
void display_access(const DisplaySource &src) {
    if (!g_vram_access) return;
    const Range r = region(src.fbp, src.fbw, src.psm, static_cast<int>(src.dbx), static_cast<int>(src.dby),
                           static_cast<int>(src.dbx + src.width) - 1, static_cast<int>(src.dby + src.height) - 1);
    access(VramAccess::display, r.lo, r.hi, false);
}

// The display read-out of src into g_scratch from word base: the native renderer's picture (set_display, at
// picture_size()'s samples: g_display_scale_x x g_display_scale a GS pixel, or PS2_OUTPUT's) or GS memory (at g_scale).
// The picture's size in samples into width x height.
void read_display(const DisplaySource &src, std::uint32_t base, std::uint32_t &width, std::uint32_t &height) {
    if (g_display_hook && g_display_hook({src.fbp, src.fbw, src.psm, src.dbx, src.dby, src.width, src.height, src.halved, g_scratch, base})) {
        width = picture_size(src.width, false), height = picture_size(src.height, true);
        return;
    }
    width = src.width * g_scale, height = src.height * g_scale;
    display_access(src);
    flush_image();
    defer_flush(kDeferDisplay);
    flush_all();
    const std::uint32_t param = push_params({src.fbp, src.fbw, src.psm, src.dbx, src.dby, src.width, src.height, src.halved ? 1u : 0u, base});
    g_commands.push_back({kDisplay, (src.width * g_scale + 7) / 8, (src.height * g_scale + 7) / 8, param});
}

void blit_compare() {
    BlitCheck &c = g_blit_checks;
    const auto *x = static_cast<const std::uint8_t *>(wgpuBufferGetConstMappedRange(c.a, 0, c.bytes));
    const auto *y = static_cast<const std::uint8_t *>(wgpuBufferGetConstMappedRange(c.b, 0, c.bytes));
    std::uint64_t differ = 0;
    if (x && y)
        for (std::uint64_t i = 0; i < c.bytes; ++i) differ += x[i] != y[i];
    std::fprintf(stderr, "[blit check] frame %llu: %llu of %llu bytes differ between the texture blit and the buffer blit (%ux%u)\n", c.frame,
                 static_cast<unsigned long long>(differ), static_cast<unsigned long long>(c.bytes), c.w, c.h);
    wgpuBufferUnmap(c.a), wgpuBufferUnmap(c.b);
    c.busy = false;
}

// after the texture blit into `picture` (w x h, the surface's format): the buffer blit into the check picture, both copied out
void blit_check(WGPUTexture picture, std::uint32_t w, std::uint32_t h) {
    BlitCheck &c = g_blit_checks;
    if (c.busy || frame_count() % 300 != 0) return;
    if (c.w != w || c.h != h) {
        if (c.old_way) wgpuTextureViewRelease(c.old_view), wgpuTextureRelease(c.old_way), wgpuBufferRelease(c.a), wgpuBufferRelease(c.b);
        WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
        td.size = {w, h, 1};
        td.format = g_surface_format;
        td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
        c.old_way = wgpuDeviceCreateTexture(g_device, &td);
        c.old_view = wgpuTextureCreateView(c.old_way, nullptr);
        c.w = w, c.h = h, c.bytes = static_cast<std::uint64_t>(w) * h * 4;
        c.a = make_buffer(c.bytes, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
        c.b = make_buffer(c.bytes, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    WGPURenderPassColorAttachment color = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    color.view = c.old_view;
    color.loadOp = WGPULoadOp_Clear, color.storeOp = WGPUStoreOp_Store;
    color.clearValue = WGPUColor{0.0, 0.0, 0.0, 1.0};
    WGPURenderPassDescriptor rd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    rd.colorAttachmentCount = 1, rd.colorAttachments = &color;
    WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rd);
    const float fw = static_cast<float>(w), fh = static_cast<float>(h);
    const float aspect = screen_aspect();
    const float vw = std::min(fw, fh * aspect), vh = vw / aspect;
    wgpuRenderPassEncoderSetViewport(rp, (fw - vw) * 0.5f, (fh - vh) * 0.5f, vw, vh, 0.0f, 1.0f);
    wgpuRenderPassEncoderSetPipeline(rp, g_blit);
    wgpuRenderPassEncoderSetBindGroup(rp, 0, g_blit_group, 0, nullptr);
    wgpuRenderPassEncoderDraw(rp, 3, 1, 0, 0);
    wgpuRenderPassEncoderEnd(rp);
    wgpuRenderPassEncoderRelease(rp);
    const auto out = [&](WGPUTexture t, WGPUBuffer to) {
        WGPUTexelCopyTextureInfo from = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        from.texture = t;
        WGPUTexelCopyBufferInfo into = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
        into.buffer = to;
        into.layout.bytesPerRow = w * 4, into.layout.rowsPerImage = h;
        const WGPUExtent3D size = {w, h, 1};
        wgpuCommandEncoderCopyTextureToBuffer(enc, &from, &into, &size);
    };
    out(picture, c.a);
    out(c.old_way, c.b);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    queue_submit(1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    c.busy = true, c.ready = 0, c.frame = static_cast<unsigned long long>(frame_count());
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *, void *) {
        if (status != WGPUMapAsyncStatus_Success) { g_blit_checks.busy = false; return; }
        if (++g_blit_checks.ready == 2) blit_compare();
    };
    wgpuBufferMapAsync(c.a, WGPUMapMode_Read, 0, c.bytes, cb);
    wgpuBufferMapAsync(c.b, WGPUMapMode_Read, 0, c.bytes, cb);
}

// PS2_BLEND_DUMP=<dir> (debugging the in-between pictures, H22 / H42): for the ticks in PS2_BLEND_DUMP_FRAMES
// (<from>-<to> and / or <f>,<f>,...; default every 300th), the tick's own picture (tick_<F>.ppm) and each in-between
// picture drawn for it (blend_<F>_a<alpha>.ppm: the tick F at alpha, 0 = the previous tick's moment), as the presenter
// gets them. Each dump waits for the GPU (a debugging tool: timing is off while it dumps).
bool blend_dump_frame(std::uint64_t frame) {
    static const std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges = [] {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> r;
        const std::string v = os::env("PS2_BLEND_DUMP_FRAMES");
        for (std::size_t at = 0; at < v.size();) {
            const std::size_t end = std::min(v.find(',', at), v.size());
            const std::string part = v.substr(at, end - at);
            const std::size_t dash = part.find('-');
            const std::uint64_t a = std::strtoull(part.c_str(), nullptr, 10);
            r.push_back({a, dash == std::string::npos ? a : std::strtoull(part.c_str() + dash + 1, nullptr, 10)});
            at = end + 1;
        }
        return r;
    }();
    if (ranges.empty()) return frame % 300 == 0;
    for (const auto &r : ranges)
        if (frame >= r.first && frame <= r.second) return true;
    return false;
}

void dump_picture(WGPUTexture picture, std::uint32_t w, std::uint32_t h, const std::string &path) {
    const std::uint32_t row = (w * 4 + 255) / 256 * 256;  // bytesPerRow: a multiple of 256
    const std::uint64_t bytes = static_cast<std::uint64_t>(row) * h;
    WGPUBuffer buffer = make_buffer(bytes, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
    WGPUTexelCopyTextureInfo from = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    from.texture = picture;
    WGPUTexelCopyBufferInfo into = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
    into.buffer = buffer;
    into.layout.bytesPerRow = row, into.layout.rowsPerImage = h;
    const WGPUExtent3D size = {w, h, 1};
    wgpuCommandEncoderCopyTextureToBuffer(enc, &from, &into, &size);
    WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
    queue_submit(1, &cmd);
    wgpuCommandBufferRelease(cmd);
    wgpuCommandEncoderRelease(enc);
    bool done = false;
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = [](WGPUMapAsyncStatus, WGPUStringView, void *flag, void *) { *static_cast<bool *>(flag) = true; };
    cb.userdata1 = &done;
    wgpuBufferMapAsync(buffer, WGPUMapMode_Read, 0, bytes, cb);
    wait_until(done);
    const auto *px = static_cast<const std::uint8_t *>(wgpuBufferGetConstMappedRange(buffer, 0, bytes));
    if (std::FILE *f = px ? std::fopen(path.c_str(), "wb") : nullptr) {
        std::fprintf(f, "P6\n%u %u\n255\n", w, h);
        const bool bgra = g_surface_format == WGPUTextureFormat_BGRA8Unorm || g_surface_format == WGPUTextureFormat_BGRA8UnormSrgb;
        std::vector<std::uint8_t> line(static_cast<std::size_t>(w) * 3);
        for (std::uint32_t y = 0; y < h; ++y) {
            const std::uint8_t *in = px + static_cast<std::uint64_t>(y) * row;
            for (std::uint32_t x = 0; x < w; ++x) {
                line[x * 3] = in[x * 4 + (bgra ? 2 : 0)], line[x * 3 + 1] = in[x * 4 + 1], line[x * 3 + 2] = in[x * 4 + (bgra ? 0 : 2)];
            }
            std::fwrite(line.data(), 1, line.size(), f);
        }
        std::fclose(f);
    }
    wgpuBufferUnmap(buffer);
    wgpuBufferRelease(buffer);
}

bool last_present_staged() { return g_last_present_staged; }
bool present(const DisplaySource &src) {
    const rt_stats::Scope rt_scope(rt_stats::kPresent);  // PS2_RT_STATS
    g_last_present_staged = false;
    if (!g_surface) return false;
    static PresentLog log;
    const double flush0 = log.flush, acquire0 = log.acquire, submit0 = log.submit, present0 = log.present;
    if (log.on) log.mark = PresentLog::Clock::now();
    // PS2_PRESENT_STEPS=1 (H130): each picture's hand-over step by step on stderr (ms): flush_all, to the in-flight wait, the
    // wait, the submit (with what it records first), the hand-over to the presenter; and the time since the last hand-over
    static const bool steps = os::env("PS2_PRESENT_STEPS") == "1";
    static PresentLog::Clock::time_point steps_last{};
    PresentLog::Clock::time_point step[6];
    if (steps) step[0] = PresentLog::Clock::now();
    g_picture_wait_ns = 0;
    flush_all();
    const bool nothing_drawn = g_commands.empty();  // (H143) a field with no work since the last one: the same picture again
    {  // (H143 debugging) PS2_PRESENT_CMDS=1: what a picture holds at its present
        static const bool cmds = os::env("PS2_PRESENT_CMDS") == "1";
        static unsigned n = 0;
        if (cmds && ++n > 300 && n < 340) std::fprintf(stderr, "[present-cmds] frame %u: %zu commands, %zu params, serial %llu\n", ps2::picture_frame(), g_commands.size(), g_param_records.size(), static_cast<unsigned long long>(g_serial));
    }
    if (steps) step[1] = PresentLog::Clock::now();
    if (log.on) log.lap(log.flush);
    const std::uint32_t current = field_base(g_field), previous = field_base(g_field + 1);
    static const bool weave_off = std::getenv("PS2_NO_DEINTERLACE") != nullptr;
    std::uint32_t picture_w, picture_h;
    read_display(src, current, picture_w, picture_h);
    const bool blend = src.halved && g_have_previous && g_last_width == src.width && g_last_height == src.height && g_last_picture_w == picture_w && g_last_picture_h == picture_h && !weave_off;
    const float sw = static_cast<float>(g_surface_width), sh = static_cast<float>(g_surface_height);
    const float aspect = screen_aspect();
    const float vw = std::min(sw, sh * aspect), vh = vw / aspect;
    const std::uint32_t blit[8] = {picture_w, picture_h, current, previous, blend ? 1u : 0u, static_cast<std::uint32_t>(vw), static_cast<std::uint32_t>(vh), ps2::video_options() | ps2::compare_look() << 3};
    wgpuQueueWriteBuffer(g_queue, g_blit_params, 0, blit, sizeof blit);
    std::memcpy(g_blit_cpu, blit, sizeof g_blit_cpu);
    ++g_field;
    g_have_previous = true;
    g_last_width = src.width;
    g_last_picture_w = picture_w, g_last_picture_h = picture_h;
    g_last_height = src.height;
    if (log.on) log.lap(log.flush);
    if (presenter_on()) {  // into an offscreen picture (a ring of three) that the presenter thread shows
        static WGPUTexture ring[kOwnRing] = {};  // (H143: 4 - the presenter shows up to two ticks before the newest)
        static WGPUTextureView views[kOwnRing] = {};
        static std::uint32_t ring_width = 0, ring_height = 0;
        static int next = 0;
        if (ring_width != g_surface_width || ring_height != g_surface_height) {
            for (int i = 0; i < kOwnRing; ++i) {
                if (views[i]) wgpuTextureViewRelease(views[i]);
                if (ring[i]) wgpuTextureRelease(ring[i]);
                WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
                td.size = {std::max(g_surface_width, 1u), std::max(g_surface_height, 1u), 1};
                td.format = g_surface_format;
                td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
                ring[i] = wgpuDeviceCreateTexture(g_device, &td);
                views[i] = wgpuTextureCreateView(ring[i], nullptr);
            }
            ring_width = g_surface_width, ring_height = g_surface_height;
        }
        if (steps) step[2] = PresentLog::Clock::now();
        ps2::hitch::enter_present_stage("submitting the picture (submit)");
        const std::uint64_t tick = ps2::picture_frame();
        std::int64_t tick_ns = ps2::tick_clock::at(tick), previous_ns = ps2::tick_clock::at(tick - 1);
        // (H143) In-between pictures and a game that draws every 2nd field (the NFS release's 30 fps lock): the field
        // between is the same picture again (nothing was drawn for it) - not a tick. It is not handed over, and the
        // next picture's previous tick is the last one that drew, so the presenter sees 30 ticks a second and the
        // moments between two of them (alphas 1/4, 2/4, 3/4 on a 120 Hz screen).
        if (g_blend_hook) {
            static std::uint64_t drawn_tick = ~0ull;
            static std::int64_t drawn_ns = 0;
            // Which of the two fields is the tick: the one that SHOWS it. Under the lock the game draws in field 1 with
            // the front buffer read out again, and field 2 - nothing drawn - reads out the buffer just drawn. So field 1
            // is not handed over (its picture is the tick before's again), field 2 is, with the in-between pictures of
            // the tick kept at field 1 (the renderer moves the kept tick's read-out to field 2's: gpu_renderer.cpp
            // replay_record). `late_flip`: that pattern is on (a field that draws and shows a new buffer ends it).
            static std::uint32_t last_fbp = ~0u;
            static bool late_flip = false;
            const bool flipped = src.fbp != last_fbp;
            last_fbp = src.fbp;
            if (nothing_drawn && flipped) late_flip = true;
            else if (!nothing_drawn && flipped) late_flip = false;
            const bool recent = drawn_tick != ~0ull && tick - drawn_tick <= 2;
            if (late_flip ? !flipped : nothing_drawn && recent) {
                submit();  // (the field's work and its display read-out still go to the chip)
                ps2::hitch::enter_present_stage(nullptr);
                log.picture();
                return true;
            }
            if (drawn_tick != ~0ull && tick - drawn_tick == 2 && drawn_ns) previous_ns = drawn_ns;
            drawn_tick = tick, drawn_ns = tick_ns;
        }
        // (H131 the encode stage) the picture's submit and its hand-over to the presenter on the stage thread: not with the
        // in-between pictures, the blit's check, the benchmark capture or the profile (they need the submit done here)
        static const bool blend_pictures = os::env("PS2_BLEND_PICTURES") != "0";
        static const bool blend_test = os::env("PS2_BLEND_TEST") == "1";
        if (!g_blend_hook && blend_test) g_blend_hook = blend_test_hook;
        static const std::string blend_dump = os::env("PS2_BLEND_DUMP");
        float alphas[kBlendPerTick];
        int wanted = g_blend_hook && blend_pictures && ps2vk_blend_alphas && ps2vk_present_blend_picture
                         ? std::clamp(ps2vk_blend_alphas(tick, tick_ns, previous_ns, alphas, kBlendPerTick), 0, kBlendPerTick)
                         : 0;
        // PS2_BLEND_DUMP_ALPHA0=1 (H143, with PS2_BLEND_DUMP): the dumped ticks' in-betweens are alpha 0 and 0.5 - at 0 the
        // picture must be the tick before's own (what differs is what the replay does not move right)
        static const bool dump_alpha0 = os::env("PS2_BLEND_DUMP_ALPHA0") == "1";
        if (dump_alpha0 && wanted && !blend_dump.empty() && blend_dump_frame(tick)) wanted = 2, alphas[0] = 0.0f, alphas[1] = 0.5f;
        if (stage_on() && !wanted && !(g_blit_texture && g_blit_check) && !g_bench.capturing && !g_profile_out && !blend_test && blend_dump.empty()) {
            stage_drain();  // (one picture in the stage)
            if (void *token = g_stage_handover()) {
                static bool said = false;
                if (!said) said = true, std::fprintf(stderr, "[gpu] the encode stage is on (NFS_ENCODE_STAGE): a picture's submit on its own thread\n");
                static StageJob spare[2];
                static int turn = 0;
                StageJob &job = spare[turn ^= 1];  // (the other one's batch is done: the stage is empty)
                job.commands.swap(g_commands), job.info.swap(g_command_info), job.params.swap(g_param_records), std::swap(job.arena, g_arena);
                job.view = views[next], job.picture = ring[next], job.tick = tick, job.tick_ns = tick_ns, job.previous_ns = previous_ns, job.token = token;
                job.frame = ps2::gs::present_frame();
                g_last_present_staged = true;
                ++g_serial, g_decoded_used = 0, g_clut_loads = 0;  // (submit's end, for the batch decoded from here on)
                const auto run = [](void *p) {
                    StageJob &j = *static_cast<StageJob *>(p);
                    t_stage = true;
                    g_stage_enter(j.token);
                    g_picture_submit = true;  // (H130: the in-flight wait, in queue_submit)
                    submit_impl(j.view, j.commands, j.info, j.params, j.arena, true);
                    g_picture_submit = false;
                    ps2vk_present_picture(g_surface, j.picture, j.tick, j.tick_ns, j.previous_ns);
                    g_stage_leave();
                    input_lag::presented(j.frame);  // PS2_INPUT_LAG (the GS thread leaves it to the stage: last_present_staged)
                    ps2::gs::stage_presented();     // (the game -> render bound counts it now)
                    if (!j.in_place) rt_stats::stage_picture();
                    t_stage = j.in_place ? false : true;
                };
                // (the master's review) a post the stage refuses - it cannot be busy: drained above - runs here, in place
                job.in_place = false;
                if (!nfs_r_stage_post(run, &job)) job.in_place = true, run(&job);
                next = (next + 1) % kOwnRing;
                ps2::hitch::enter_present_stage(nullptr);
                if (log.on) log.lap(log.submit);
                log.picture();
                return true;
            }
        }
        g_picture_submit = true;  // (H130: the in-flight wait, in queue_submit)
        submit(views[next]);
        g_picture_submit = false;
        if (steps) step[4] = PresentLog::Clock::now(), step[3] = step[4] - std::chrono::nanoseconds(g_picture_wait_ns);
        if (g_blit_texture && g_blit_check) blit_check(ring[next], ring_width, ring_height);  // PS2_BLIT_TEXTURE=check
        const bool dumping = !blend_dump.empty() && blend_dump_frame(tick);
        if (dumping) dump_picture(ring[next], ring_width, ring_height, blend_dump + "/tick_" + std::to_string(tick) + ".ppm");
        if (wanted) {  // the in-between pictures (g_blend_hook above)
            static WGPUTexture extra[kBlendRing] = {};
            static WGPUTextureView extra_views[kBlendRing] = {};
            static std::uint32_t extra_width = 0, extra_height = 0;
            static int extra_next = 0;
            if (extra_width != g_surface_width || extra_height != g_surface_height) {
                for (int i = 0; i < kBlendRing; ++i) {
                    if (extra_views[i]) wgpuTextureViewRelease(extra_views[i]);
                    if (extra[i]) wgpuTextureRelease(extra[i]);
                    WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
                    td.size = {std::max(g_surface_width, 1u), std::max(g_surface_height, 1u), 1};
                    td.format = g_surface_format;
                    td.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
                    extra[i] = wgpuDeviceCreateTexture(g_device, &td);
                    extra_views[i] = wgpuTextureCreateView(extra[i], nullptr);
                }
                extra_width = g_surface_width, extra_height = g_surface_height;
            }
            // (H143) one at a time on the GPU (ps2vk_wait_submitted: why), and the tick's own picture - shown last, at
            // alpha 1 - is handed over right after the first in-between, so the presenter starts on the tick while the
            // others are drawn (each is done within a refresh of the one before)
            bool handed = false;
            for (int i = 0; i < wanted; ++i) {
                if (ps2vk_wait_submitted) ps2vk_wait_submitted();
                if (i == 1) ps2vk_present_picture(g_surface, ring[next], tick, tick_ns, previous_ns), handed = true;
                if (!g_blend_hook({src.fbp, src.fbw, src.psm, src.dbx, src.dby, src.width, src.height, src.halved, g_scratch, blend_base()}, tick, alphas[i])) continue;
                // the same blit as the tick's picture, from the third area (woven with the same previous field)
                std::uint32_t params[8];
                std::memcpy(params, blit, sizeof params);
                params[2] = blend_base();
                wgpuQueueWriteBuffer(g_queue, g_blit_params, 0, params, sizeof params);
                std::memcpy(g_blit_cpu, params, sizeof g_blit_cpu);
                submit(extra_views[extra_next]);
                if (dumping) {
                    char name[64];
                    std::snprintf(name, sizeof name, "/blend_%llu_a%.3f.ppm", static_cast<unsigned long long>(tick), static_cast<double>(alphas[i]));
                    dump_picture(extra[extra_next], extra_width, extra_height, blend_dump + name);
                }
                ps2vk_present_blend_picture(g_surface, extra[extra_next], tick, alphas[i]);
                extra_next = (extra_next + 1) % kBlendRing;
            }
            if (!handed) ps2vk_present_picture(g_surface, ring[next], tick, tick_ns, previous_ns);
        } else {
            ps2vk_present_picture(g_surface, ring[next], tick, tick_ns, previous_ns);
        }
        if (steps) {
            step[5] = PresentLog::Clock::now();
            const auto ms = [](PresentLog::Clock::time_point a, PresentLog::Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
            std::fprintf(stderr, "[present-steps] frame %llu: since the last hand-over %.2f; flush_all %.2f, to the submit %.2f, recording %.2f, in-flight wait + vkQueueSubmit %.2f, hand-over %.2f\n",
                         static_cast<unsigned long long>(tick), ms(steps_last, step[0]), ms(step[0], step[1]), ms(step[1], step[2]), ms(step[2], step[3]), ms(step[3], step[4]),
                         ms(step[4], step[5]));
            steps_last = step[5];
        }
        next = (next + 1) % kOwnRing;
        ps2::hitch::enter_present_stage(nullptr);
        if (log.on) log.lap(log.submit);
        log.picture();
        return true;
    }
    static FakeStatus fake;
    WGPUSurfaceTexture st = WGPU_SURFACE_TEXTURE_INIT;
    const auto acquire_from = PresentLog::Clock::now();
    ps2::hitch::enter_present_stage("waiting for the next screen picture (wgpuSurfaceGetCurrentTexture)");
    const bool faked = fake.hit();
    if (faked && !fake.status) std::this_thread::sleep_for(std::chrono::seconds(12));
    if (faked && fake.status) st.status = static_cast<WGPUSurfaceGetCurrentTextureStatus>(fake.status);
    else wgpuSurfaceGetCurrentTexture(g_surface, &st);
    ps2::hitch::enter_present_stage(nullptr);
    const double acquire_ms = std::chrono::duration<double, std::milli>(PresentLog::Clock::now() - acquire_from).count();
    if (log.on) log.lap(log.acquire);
    const bool reconfigure = note_acquire(st.status, acquire_ms);
    if (st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal && st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
        if (st.texture) wgpuTextureRelease(st.texture);
        submit();  // the chip still gets the work; only the screen misses this picture
        if (reconfigure) configure_surface();
        return true;
    }
    WGPUTextureView target = wgpuTextureCreateView(st.texture, nullptr);
    const auto submit_from = PresentLog::Clock::now();
    ps2::hitch::enter_present_stage("submitting the picture (submit)");
    submit(target);
    if (log.on) log.lap(log.submit);
#ifndef __EMSCRIPTEN__
    ps2::hitch::enter_present_stage("presenting the picture (wgpuSurfacePresent)");
    wgpuSurfacePresent(g_surface);
#endif
    ps2::hitch::enter_present_stage(nullptr);
    if (log.on) log.lap(log.present);
    if (const double ms = std::chrono::duration<double, std::milli>(PresentLog::Clock::now() - submit_from).count(); ms > kSlowMs) {
        static unsigned slow = 0;
        if (slow < 20 || slow % 100 == 0) std::fprintf(stderr, "[present] submitting and presenting a picture took %.0f ms (slow %u)\n", ms, slow + 1);
        ++slow;
    }
    wgpuTextureViewRelease(target);
    wgpuTextureRelease(st.texture);
    if (ps2::hitch::on()) {  // PS2_HITCH_LOG=<ms>: a picture whose hand-over took long, with the steps of it (docs/hitches.md)
        const double f = log.flush - flush0, a = log.acquire - acquire0, s = log.submit - submit0, p = log.present - present0;
        ps2::hitch::picture_times() = {f, a, s, p};
        if (f + a + s + p > ps2::hitch::threshold_ms())
            std::fprintf(stderr, "[hitch] hand-over of a picture took %.1f ms: flush %.1f, waiting for the next screen picture %.1f, submit %.1f, present %.1f\n", f + a + s + p, f, a, s, p);
        if (f + a + s + p > ps2::hitch::threshold_ms()) {
            const HitchWork *pictures[4] = {&g_hitch_now, &g_hitch_before[0], &g_hitch_before[1], &g_hitch_before[2]};
            for (int i = 0; i < 4; ++i) {
                const HitchWork &w = *pictures[i];
                std::fprintf(stderr, "[hitch]   given to the chip %d picture(s) ago: %u submits, %.2f MB of data;", i, w.submits, w.arena_bytes / 1048576.0);
                for (int k = 0; k < kPipelines; ++k)
                    if (w.commands[k]) std::fprintf(stderr, " %s %u cmds %llu groups;", kEntryPoints[k], w.commands[k], static_cast<unsigned long long>(w.groups[k]));
                std::fprintf(stderr, "\n");
            }
        }
        g_hitch_before[2] = g_hitch_before[1];
        g_hitch_before[1] = g_hitch_before[0];
        g_hitch_before[0] = g_hitch_now;
        g_hitch_now = HitchWork{};
    }
    log.picture();
    return true;
}

double busy_ms() {
    if (!g_measured) return 0.0;
    return static_cast<double>(g_measured_ns) / static_cast<double>(g_measured) * static_cast<double>(g_total_passes) / 1e6;
}

struct Copy {
    WGPUBuffer buffer = nullptr;
    std::uint64_t size = 0, order = 0;
    std::uint32_t width = 0, height = 0;
    bool busy = false, ready = false;
};
Copy g_copies[3];
std::uint64_t g_copy_order = 0;

bool display_async(const DisplaySource &src, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
#ifdef __EMSCRIPTEN__
    wgpuInstanceProcessEvents(g_instance);
#else
    wgpuDevicePoll(g_device, false, nullptr);
#endif
    Copy *newest = nullptr;
    for (Copy &c : g_copies)
        if (c.ready && (!newest || c.order > newest->order)) newest = &c;
    if (newest) {
        const std::uint64_t bytes = static_cast<std::uint64_t>(newest->width) * newest->height * 4;
        const void *mapped = wgpuBufferGetConstMappedRange(newest->buffer, 0, bytes);
        if (mapped) {
            rgba.resize(static_cast<std::size_t>(newest->width) * newest->height);
            std::memcpy(rgba.data(), mapped, bytes);
            width = newest->width;
            height = newest->height;
        }
        for (Copy &c : g_copies)
            if (c.ready && c.order <= newest->order) {
                wgpuBufferUnmap(c.buffer);
                c.ready = c.busy = false;
            }
        if (!mapped) newest = nullptr;
    }
    Copy *slot = nullptr;
    for (Copy &c : g_copies)
        if (!c.busy) slot = &c;
    if (slot) {
        const std::uint32_t most = std::max(g_scale * g_scale, g_display_scale_x * g_display_scale);
        const std::uint64_t room = static_cast<std::uint64_t>(src.width) * src.height * most * 4;
        if (slot->size < room) {
            if (slot->buffer) wgpuBufferRelease(slot->buffer);
            slot->size = room;
            slot->buffer = make_buffer(room, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
        }
        flush_all();
        std::uint32_t picture_w, picture_h;
        read_display(src, 0, picture_w, picture_h);
        const std::uint64_t bytes = static_cast<std::uint64_t>(picture_w) * picture_h * 4;
        submit();
        WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, nullptr);
        wgpuCommandEncoderCopyBufferToBuffer(enc, g_scratch, 0, slot->buffer, 0, bytes);
        WGPUCommandBuffer cmd = wgpuCommandEncoderFinish(enc, nullptr);
        queue_submit(1, &cmd);
        wgpuCommandBufferRelease(cmd);
        wgpuCommandEncoderRelease(enc);
        slot->busy = true;
        slot->order = ++g_copy_order;
        slot->width = picture_w;
        slot->height = picture_h;
        WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        cb.mode = WGPUCallbackMode_AllowProcessEvents;
        cb.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *copy, void *) {
            Copy &c = *static_cast<Copy *>(copy);
            if (status == WGPUMapAsyncStatus_Success) c.ready = true;
            else c.busy = false;
        };
        cb.userdata1 = slot;
        wgpuBufferMapAsync(slot->buffer, WGPUMapMode_Read, 0, bytes, cb);
    }
    return newest != nullptr;
}

bool display(const DisplaySource &src, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
    flush_all();
    read_display(src, 0, width, height);
    submit();
    rgba.resize(static_cast<std::size_t>(width) * height);
    read_back(g_scratch, rgba.size() * 4, rgba.data());
    return true;
}


WGPUDevice device() { return g_device; }
WGPUQueue queue() { return g_queue; }
std::uint32_t scale() { return g_scale; }
std::uint32_t display_scale() { return g_display_scale; }
std::uint32_t display_scale_x() { return g_display_scale_x; }
bool output_size(std::uint32_t &w, std::uint32_t &h) {
    w = g_output_w, h = g_output_h;
    return g_output_w != 0;
}
std::uint32_t render_size(std::uint32_t gs_pixels, bool down) {
    if (!g_render_w) return picture_size(gs_pixels, down);
    const std::uint64_t out = down ? g_render_h : g_render_w, of = down ? kPictureH : kPictureW;
    return static_cast<std::uint32_t>(std::max<std::uint64_t>(1, (2 * gs_pixels * out + of) / (2 * of)));
}
float picture_scale(bool down) {
    if (!g_output_w) return static_cast<float>(down ? g_display_scale : g_display_scale_x);
    return down ? static_cast<float>(g_output_h) / static_cast<float>(kPictureH) : static_cast<float>(g_output_w) / static_cast<float>(kPictureW);
}
std::uint32_t picture_size(std::uint32_t gs_pixels, bool down) {
    if (!g_output_w) return gs_pixels * (down ? g_display_scale : g_display_scale_x);
    const std::uint64_t out = down ? g_output_h : g_output_w, of = down ? kPictureH : kPictureW;
    return static_cast<std::uint32_t>(std::max<std::uint64_t>(1, (2 * gs_pixels * out + of) / (2 * of)));  // to the nearest sample
}
void poll(bool wait) {
    if (g_device) wgpuDevicePoll(g_device, wait, nullptr);
}
void submit_pending() {
    if (g_mode == Mode::off) return;
    flush_all();
    submit();
}
WGPUBuffer vram() { return g_vram; }
void set_pre_submit(void (*hook)()) { g_pre_submit = hook; }
void set_vram_access(void (*hook)(std::uint64_t lo, std::uint64_t hi, bool write)) { g_vram_access = hook; }
VramAccess vram_access_reason() { return g_access; }
std::uint32_t vram_access_kept() { return g_access_kept; }
void set_display(bool (*hook)(const DisplayRead &read)) { g_display_hook = hook; }
bool hdr() { return g_hdr; }
// (the lead 2026-12-11: "map HDR on and off to the select button"; R3 - select is RT's) hdr_toggle: the pictures as the 8-bit ones were, inside the
// HDR10 window (the read-out's choice: hdr_shown) - the swapchain stays as it is
static std::atomic<bool> g_hdr_shown{true};
bool hdr_shown() { return g_hdr_shown.load(std::memory_order_relaxed); }
void hdr_toggle() {
    if (!g_hdr) return;
    const bool now = !g_hdr_shown.load();
    g_hdr_shown.store(now);
    std::fprintf(stderr, "[gpu] HDR %s\n", now ? "on" : "off (the 8-bit picture, in the HDR10 window)");
}
void set_blend_pictures(bool (*hook)(const DisplayRead &read, std::uint64_t tick, float alpha)) { g_blend_hook = hook; }
void set_external(void (*work)(WGPUCommandEncoder encoder, const std::uint32_t *values, std::uint32_t count)) { g_external = work; }
void set_stage_hooks(void *(*handover)(), void (*enter)(void *), void (*leave)()) { g_stage_handover = handover, g_stage_enter = enter, g_stage_leave = leave; }
void record_external(std::uint32_t value, bool independent) {
    rt_stats::count(rt_stats::kNativeDraws);
    if (g_mode == Mode::off) return;
    // GS work batched before this point is emitted first. Not for work independent of GS memory (H28): the encoding
    // runs it after the GS dispatches that follow it anyway (up to the next dependent work or the end, encode below),
    // so emitting there only cut the pending uploads / CLUT loads and primitive batch into more, smaller dispatches
    // (~200 emits a frame in races, one per native draw); GS memory is the same at every reader, which all flush
    // themselves. PS2_EXTERNAL_FLUSH=1: emit at every native draw as before.
    static const bool flush_every = [] { const char *v = std::getenv("PS2_EXTERNAL_FLUSH"); return v && *v == '1'; }();
    if (!independent || flush_every) flush_all();
    if (!independent) defer_flush(kDeferExternal);  // (H127: GS memory it may read or write unknown: all of them first)
    g_commands.push_back({kExternal, independent ? 1u : 0u, 0, value});
}
void record_external_touch(std::uint32_t value, std::uint64_t lo, std::uint64_t hi) {
    rt_stats::count(rt_stats::kNativeDraws);
    if (g_mode == Mode::off) return;
    flush_image();
    if (lo < hi) defer_touch(lo, hi, kDeferExternalRange);
    flush_all();
    g_commands.push_back({kExternal, 0u, 0, value});
}
void set_defer_writes(bool on) {
    if (g_defer && !on) {
        flush_image();
        defer_flush(kDeferPort);
    }
    g_defer = on && !g_defer_never;
}
void flush_deferred_writes() {
    flush_image();
    defer_flush(kDeferPort);
}
WGPUBuffer tables() { return g_tables; }

}

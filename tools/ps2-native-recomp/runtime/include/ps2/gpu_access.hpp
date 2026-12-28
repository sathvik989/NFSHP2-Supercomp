#pragma once

// The GS backend's WebGPU device for code outside the runtime that renders with it (a game port's native renderer,
// runtime/include/ps2/native.hpp). Null when the GPU backend is off.

#include <webgpu/webgpu.h>

#include <cstdint>

namespace ps2::gs::gpu {

WGPUDevice device();
WGPUQueue queue();
std::uint32_t scale();   // samples per GS pixel along each axis (PS2_SCALE)
std::uint32_t display_scale();  // samples per GS pixel of pictures handed over by set_display (PS2_DISPLAY_SCALE, default PS2_SCALE)
std::uint32_t display_scale_x();  // the same across (PS2_DISPLAY_SCALE_X, default display_scale())
// (H131 R6) PS2_OUTPUT=<w>x<h>: the 512 x 444 picture's size in samples when set (any size: the scales are not whole then)
bool output_size(std::uint32_t &w, std::uint32_t &h);
// samples for gs_pixels GS pixels across (down: rows) of a picture handed over by set_display: gs_pixels * the display
// scale, or with PS2_OUTPUT the nearest whole number of samples. A read-out of w x h GS pixels is picture_size(w, false) x
// picture_size(h, true) words.
std::uint32_t picture_size(std::uint32_t gs_pixels, bool down);
// PS2_HDR=1 and the window is HDR10: set_display's pictures are 10-bit PQ words in BT.2020 (r | g << 10 | b << 20)
bool hdr();
bool hdr_shown();  // false: the picture as the 8-bit one was (hdr_toggle: the pad's R3)
void hdr_toggle();
// the SCENE's samples for gs_pixels when it is drawn at another size than the picture (PS2_RENDER=<w>x<h>, the upscalers'
// groundwork: NFS_UPSCALE_INPUTS=1); picture_size() without it
std::uint32_t render_size(std::uint32_t gs_pixels, bool down);
float picture_scale(bool down);  // such a picture's samples per GS pixel across (down: per row): the display scales, or PS2_OUTPUT's
void poll(bool wait);    // processes the device's callbacks, waiting for submitted work when wait is set
void submit_pending();   // submits the GS draws batched so far, so work queued next runs after them
WGPUBuffer vram();       // GS memory: u32 words, SCALE*SCALE samples per word (gs.wgsl)
WGPUBuffer tables();     // the swizzle tables gs.wgsl's locate() reads
// Called right before the backend submits GS work or overwrites GS memory, on the thread doing it: a native renderer
// that batches its own command buffers submits them here, so they stay ordered before the GS work that follows.
void set_pre_submit(void (*hook)());
// Native work inside the GS command stream: record_external(value), on the GS thread, puts an entry at this point of
// the batched GS work; when the batch is encoded, the set_external callback records its passes into the same command
// encoder there (between the GS dispatches before and after it), so it needs no submit of its own. Consecutive entries
// with no GS work between them are handed over together (values[0..count)), so they can share passes.
void set_external(void (*work)(WGPUCommandEncoder encoder, const std::uint32_t *values, std::uint32_t count));
// (H131 the encode stage, NFS_ENCODE_STAGE=1) A picture's submit runs on a stage thread while the GS thread decodes the next
// picture. handover (GS thread, at the picture's end): the native renderer's batch composed so far is frozen and returned
// as a token (nullptr: no hand-over now - the submit then runs on the GS thread as always); enter(token) / leave (stage
// thread, round that batch's set_external / set_pre_submit calls): the calls in between are for the frozen batch.
void set_stage_hooks(void *(*handover)(), void (*enter)(void *), void (*leave)());
// independent: the work neither reads nor writes GS memory (nor anything GS work reads), so it may run after GS work
// recorded later, up to the next entry that is not independent; consecutive native work then comes in longer runs.
void record_external(std::uint32_t value, bool independent = false);
// (H127) Native work that reads or writes only GS memory bytes [lo, hi) (lo >= hi: none): as record_external(value), but
// the deferred writes (set_defer_writes) run before it only where they may touch that range.
void record_external_touch(std::uint32_t value, std::uint64_t lo, std::uint64_t hi);
// (H127) Deferred GS-memory writes: the image transfers' uploads and CLUT loads wait, in order, until something touches GS
// memory they write (an emulated draw, a copy, a download, the display read of GS memory, native work: its range or all,
// a state save). Only the host's GPU work waits (the EE sees the same). Off by default; PS2_GS_DEFER=0 keeps it off. Turning
// it off runs what waits.
void set_defer_writes(bool on);
// (H127) runs every deferred write now (a mode change: into the front end, a movie)
void flush_deferred_writes();
// Called on the GS thread right before the backend itself reads (write false) or writes (write true) GS memory bytes
// [lo, hi): an emulated draw (its texture read, its frame / Z buffer written), an image transfer, a local copy, the
// display read-out, a download to the EE. A native renderer that keeps its own copies of render targets resolves
// them into GS memory first (record_external puts that work before the access) or marks its copies stale.
void set_vram_access(void (*hook)(std::uint64_t lo, std::uint64_t hi, bool write));
// Called on the GS thread instead of the display read-out of GS memory: frame buffer (block, width / 64, PSM), its
// rectangle (dbx, dby, width x height GS pixels; halved: every line twice, a field). A native renderer that holds the
// current picture returns true after recording (record_external) work that writes it into `scratch` from word `base`:
// width * display_scale_x() x height * display_scale() words, RGBA8 (R in the low byte, alpha 0xFF), row after row. False: the backend
// reads GS memory itself (after set_vram_access).
struct DisplayRead {
    std::uint32_t fbp, fbw, psm, dbx, dby, width, height;
    bool halved;
    WGPUBuffer scratch;
    std::uint32_t base;
};
void set_display(bool (*hook)(const DisplayRead &read));
// In-between pictures for blending (H21; Vulkan presenter only). Called on the GS thread right after the display read-out
// of each tick's picture, once for each alpha (0 <= alpha < 1, ascending; 1 is the tick's own picture, 0 the previous
// tick's moment) that the presenter expects one of the tick's screen refreshes to show (none when the screen refreshes
// once a tick). The hook records the picture of `tick` (ps2::picture_frame) at that alpha into read.scratch from
// read.base exactly as a set_display hook does (same size and format) and returns true, or false to hand none over
// for that alpha. The runtime blits it like the tick's picture and hands it to the presenter, which shows, at each
// refresh, the picture of the target tick whose alpha is nearest the refresh's (ps2vk_blend_target), the tick's own
// picture when none is nearer. PS2_BLEND_PICTURES=0 turns it off.
void set_blend_pictures(bool (*hook)(const DisplayRead &read, std::uint64_t tick, float alpha));
// Inside a set_vram_access hook: what the access is for.
enum class VramAccess { other, draw_texture, draw_frame, draw_z, upload, copy_source, copy_dest, download, display };
VramAccess vram_access_reason();
// Inside a set_vram_access hook, for a draw_frame write: the bits of every 32-bit word of GS memory there that the draw leaves
// as they are (its FBMSK; a 16-bit draw's from its FBMSK and which half of the word its columns are). 0: none known to be left.
std::uint32_t vram_access_kept();

}

namespace ps2::gs {

// A read of GS memory back to the EE that misses the download cache waits for the GS thread to reach it and for the
// GPU: frames of latency. With this on, a read with the same source buffer and size as a cached one but from a moved
// window (the cache key differs only in TRXPOS) gets the latest cached data at once and the exact data is fetched in
// the background. Only for reads whose results do not reach gameplay (a port's own judgement); off by default.
void set_reuse_moved_downloads(bool on);

// One meaning for every read of GS memory back to the EE, whatever the host's threads (H20b): a read returns the exact
// data of the previous read with the same source buffer, size and place in the transfer (TRXPOS may differ: a window
// that moved), one read late; the first such read gets its own exact data. With a GS thread the exact data of each read
// is fetched in the background for the next one (waited for only if still on the way), with one thread it is read at
// once and kept. So a run with a window, one headless with a GS thread and one with a single thread give the game the
// same bytes. Takes the place of set_reuse_moved_downloads when on; off by default.
void set_late_downloads(bool on);

}

#pragma once

// (H132, NATIVE_ENGINE_PLAN.md "Phase 4" step 1; RENDER_ORDER.md 5) The picture's list, built natively: the order the game
// gives its draws and each draw's context, modelled from the attach calls as they happen on the game thread instead of
// read from the finished chains (render_order.cpp) or the GS stream. The model is the game's own rule:
//   - a marker attached to a texture's list (eAttachDirectData / eDmaDataList::AddData) waits for the next
//     AttachSolidPolys: textures in AddTexturesSorted's order (8 RenderingOrder buckets, first use first, a texture of an
//     image already met stacked right behind that image's first), per texture the targets 0..14, per target the attach
//     order; context = the target's DrawContextData[parameter], parameter from the TextureInfo and the Z write state;
//   - a marker on an alpha-sorted texture is a key of its target: at the next AttachAlphaPolys the targets 0..14, each
//     target's keys in RadixSortAlphaKeys' order (the same passes, so the same ties), the context per key;
//   - what goes straight into a chain (the test set, the draw environment's clears, the downsample sprite, fog) at once.
//   NFS_NATIVE_LIST=check  the list is built beside the game's own lists and compared, record by record (id, FRAME,
//                          ZBUF, TEST, SCISSOR, XYOFFSET, FBA), with render_order's walk of the finished chains at
//                          ExecuteRenderStageQueue; a report every 300 frames, the first differences spelled out.
//   NFS_NATIVE_LIST=1      (step 2) in a race the list IS the picture: the hooks attach no marker (no packet in frame
//                          memory, no call into the game's lists - which stay empty, so AttachSolidPolys / AttachAlphaPolys
//                          write nothing out and the texture downloader queues nothing); the picture's records go to the
//                          render thread with the tick, which composes them in order at the picture's one marker (planted
//                          in the test set's packet: the stream's start). =all: the front end's pictures too.

#include "gpu_renderer.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace native::list {

bool on();  // the list is built (the default; NFS_NATIVE_LIST=0: off)
// this frame's picture is drawn from the list (decided at frame_begin): the hooks record and attach nothing
bool drawing();
// the value the frame's one marker carries (bit 63 + the picture's serial); 0 when one is already planted this frame
std::uint64_t picture_marker();
inline bool is_picture_marker(std::uint64_t value) { return (value >> 63) != 0; }
struct Record {  // one draw's marker id and the context it is composed with
    std::uint32_t id;
    std::uint64_t frame, zbuf, test, scissor, xyoffset, fba;
};
// render thread, at a picture's marker: its records in order (false: not published - a picture that never ended)
bool take(std::uint64_t marker, std::vector<Record> &records);
// game thread, eDisplayFrame's entry / ExecuteRenderStageQueue's entry (after order::frame_end)
void frame_begin();
void frame_end();
// a marker about to be attached through eAttachDirectData(texture, sort_z, ...) or, for a texture that is not alpha
// sorted and has its active texture, eDmaDataList::AddData on its list of the current render target
void attach(std::uint32_t id, std::uint32_t texture, float sort_z);
// An attached marker as the ordering needs it: the id, the list it went to, and its texture's order fields (read when
// made: TextureInfo RenderingOrder, ApplyAlphaSorting, pImageParent and its order, the parameter's bits).
struct Event {
    std::uint32_t id = 0, texture = 0, z = 0, parent = 0;
    std::int32_t target = -1;
    std::int8_t order = 0, parent_order = 0;
    std::uint8_t bits = 0;  // 1: semitransparent or gloss in alpha, 2: writes Z
    bool alpha = false;     // an alpha-sorted texture: a key of its target
};
Event event_of(std::uint32_t id, std::uint32_t texture, std::int32_t target, float sort_z);
// (step 3) A place in the frame's log for markers made off the game thread: splice() on the game thread where the game's
// code would have attached them (null when this frame is not drawn from the list); the job fills `events` in the order
// the game would have attached them, then splice_done (any thread). The picture is ordered when the frame has ended and
// every splice is done.
// A model noted for the frame's ray tracing instance list (rt_game_model's arguments), kept in the log's order
struct RtModel {
    std::uint64_t frame;
    MeshRef mesh;
    std::array<float, 16> matrix;
    std::array<float, 72> light;
};
// in a frame drawn from the list: the note goes into the log (true) and is made, in the log's order, when the picture is
// ordered; else false (the caller notes it itself)
bool rt_model(std::uint64_t frame, const MeshRef &mesh, const std::array<float, 16> &matrix, const std::array<float, 72> &light);
struct Splice {
    std::vector<Event> events;
    std::vector<RtModel> rt;  // its models' notes, in their order
    std::shared_ptr<void> frame;  // (its frame, kept until done)
    std::atomic<bool> done{false};
};
std::shared_ptr<Splice> splice();
// called on the game thread before anything is logged and at the frame's end: a batch of markers being gathered for a
// splice is closed first, so the log keeps the game's order
void set_before_log(void (*fn)());
void splice_done(const std::shared_ptr<Splice> &job);
// straight into the current chain, now: a GIF packet's register writes (qw quadwords with its tag), a marker, a run of
// DMA tags [from, to)
void chain_packet(std::uint32_t at, std::uint32_t qw);
void chain_marker(std::uint32_t id);
void chain_tags(std::uint32_t from, std::uint32_t to);

}

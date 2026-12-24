#pragma once

// (H128, NATIVE_ENGINE_PLAN.md "Phase 3" steps 2 / 3) The picture's draw order and each draw's context, from the game's
// own data on the game thread: at ExecuteRenderStageQueue's entry (eDisplayFrame's end: every stage's chain is complete
// and none is sent yet) the stages' VIF1 chains are followed tag by tag in the order the game will send them, and the
// register packets they carry (the render targets' DrawContextData, the clears, the test set, the draw environment)
// are applied to a shadow of the two GS contexts; each native marker met gets its place in the picture and the context
// compose_draw needs (FRAME, ZBUF, TEST, SCISSOR, XYOFFSET, FBA). Reads game memory only (RENDER_ORDER.md).
//   NFS_SNAPSHOT_CHECK=1  the walk on, and every marker the GS reaches compared with it (order and the six registers);
//                         a report every 300 frames
//   NFS_ORDER_LOG=1       (with the check) the chains' tags by kind, once every 300 frames: what a picture is made of,
//                         and the walk's time on the game thread (=2: the time alone, without the tally's own cost)

#include "ps2/gs_marker.hpp"

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace native::order {

struct Event {  // one marker, in GS order
    std::uint32_t id = 0;
    std::uint64_t frame = 0, zbuf = 0, test = 0, scissor = 0, xyoffset = 0, fba = 0;
};

// The GS registers a marker's context is read from, as the emulated GS keeps them (gs.cpp write): raw values.
struct Context {
    std::uint64_t frame = 0, zbuf = 0, test = 0, scissor = 0, xyoffset = 0, fba = 0;
};
struct Shadow {  // both contexts and what picks one at a marker
    Context ctx[2];
    std::uint64_t prim = 0, prmode = 0, prmodecont = 0;
};

struct Picture {  // one eDisplayFrame's markers in the order the GS reaches them
    std::uint64_t tick = 0;  // ps2::frame_count() at the walk
    std::vector<Event> events;
    // what else the chains carried: a picture is "known" when nothing in it can draw or change a context besides what
    // the walk followed
    std::uint32_t primitives = 0;  // GIF packets with vertex registers (emulated primitives)
    std::uint32_t unknown = 0;     // tags the walk does not know (their kinds: NFS_ORDER_LOG)
    bool complete = false;         // every chain followed to its end
};

bool check_on();  // NFS_SNAPSHOT_CHECK=1
// (H132, render_list.cpp) pieces of the walk for a model that follows the game's attach calls instead of the finished
// chains: a GIF packet's (qw quadwords at `at`) register writes applied to `gs`, its markers appended to `pic` with the
// context they meet; a run of DMA tags [from, to) written into a chain as one piece (CNT / REF tags, followed in place)
void apply_packet(Shadow &gs, Picture &pic, std::uint32_t at, std::uint32_t qw);
void apply_tags(Shadow &gs, Picture &pic, std::uint32_t from, std::uint32_t to);
// the same pieces RECORDED instead of applied (register, value; a marker is register 0x7F with its id), to be replayed
// later on another thread: the pieces themselves are frame memory
using Writes = std::vector<std::pair<std::uint32_t, std::uint64_t>>;
void record_packet(Writes &out, std::uint32_t at, std::uint32_t qw);
void record_tags(Writes &out, std::uint32_t from, std::uint32_t to);
void replay(Shadow &gs, Picture &pic, const std::pair<std::uint32_t, std::uint64_t> *writes, std::size_t count);
// the last picture frame_end walked (game thread; null when the walk is off)
std::shared_ptr<const Picture> last_walked();
void walk_for_list(bool on);  // the walk also runs for NFS_NATIVE_LIST=check
// game thread, ExecuteRenderStageQueue's entry (queue: its argument, the stages in its idle list)
void frame_end(std::uint32_t queue);
// render thread, at a marker (NFS_SNAPSHOT_CHECK)
void check_marker(const ps2::gs::MarkerContext &ctx);

}

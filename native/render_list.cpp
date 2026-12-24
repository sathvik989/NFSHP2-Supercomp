// (H132, NATIVE_ENGINE_PLAN.md "Phase 4" steps 1-3) The picture's list from the game's attach calls. See render_list.hpp.
//
// Two halves. The game thread LOGS what happens, in order: a marker attached to a texture's list or as an alpha key (with
// the few TextureInfo fields the order depends on, read then), each AttachSolidPolys / AttachAlphaPolys (with the Z write
// state), each piece put straight into a chain (its register writes recorded: the pieces are frame memory), and places
// where a job's markers belong (a splice: the scenery of a view, made off the game thread). The ORDERING - the game's
// rule applied to the log - reads nothing of the game: in check mode it runs at the frame's end and is compared with the
// chains' walk; when the list draws the picture it runs on a scene worker once the frame is closed and its splices are
// done, and the records go to the render thread, which takes them at the picture's marker.

#include "render_list.hpp"
#include "modern_mode.hpp"

#include "compose.hpp"
#include "game/game.hpp"
#include "guest_types.hpp"
#include "players.hpp"
#include "views4.hpp"
#include "render_order.hpp"

#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" void nfs_r_scene_post(void (*job)(void *), void *context);  // native/rust/render scene.rs: the scene workers

namespace native::list {

namespace {

// TextureInfo: +0x29 RenderingOrder, +0x4D ApplyAlphaSorting, +0x4F IsAnySemitransparencyFlag, +0x50 bWriteZ, +0x74
// GlossMapInAlpha, +0x8C pImageParent; eRenderTarget (0xB0): +0 ID, +0x7C DrawContextData[4]; eActiveTexture: +0 Next,
// +8 pTextureInfo; bTList: +0 Head.Next
constexpr std::uint32_t kTargetSize = 0xB0, kDrawContextData = 0x7C;
constexpr int kTargets = 15;

std::uint32_t rd32(std::uint32_t a) { return guest::rd<std::uint32_t>(a); }
std::uint8_t rd8(std::uint32_t a) { return guest::rd<std::uint8_t>(a); }

enum class Mode { off, check, on, all };
Mode mode() {
    static const Mode m = [] {
        // (the lead, 2026-12-13: "yes make the list the default") unset in Modern mode: a race's pictures drawn from the list,
        // as =1; =0: off. Unset in Original mode: off - the list's run is a vsync ahead where the drawing code's emulated
        // time carried a game loop past a vsync, and oracle_check's recording (made without it) then goes another way
        // (frames 2010 - 2025); Original takes the list when its recording is made anew with it
        const char *e = std::getenv("NFS_NATIVE_LIST");
        if (e && *e == '0') return Mode::off;
        // (phase 7, the lead 2026-12-14: "You take over phase 7 right now") unset in Modern: EVERY picture from the list - the
        // menus, the car select, loading screens as the race (=all): the front end's chains then never reach VIF / VU1 (the
        // menus ran ~40 VU1 programs a frame, the race's reflection maps and mirror some; now one setup program a frame);
        // =1: a race's pictures only (before)
        if (!e || !*e) {
            if (!native::modern_mode::on()) return Mode::off;
            e = "all";
        }
        std::fprintf(stderr, "[list] NFS_NATIVE_LIST=%s: the picture's list built from the attach calls (check: compared with the chains' walk; 1: a race's pictures drawn from it; all: every picture)\n", e);
        if (std::strcmp(e, "check") == 0) {
            order::walk_for_list(true);
            return Mode::check;
        }
        return std::strcmp(e, "all") == 0 ? Mode::all : Mode::on;
    }();
    return m;
}

using Write = std::pair<std::uint32_t, std::uint64_t>;

struct Entry {
    enum Kind : std::uint8_t { attach, solid, alpha, writes, splice, rt } kind;
    bool z_write = false;                   // solid / alpha: the Z write state at the pass
    Event event;                            // attach
    std::uint32_t first = 0, count = 0;     // writes: in Frame::writes; rt: `first` in Frame::rt
    std::shared_ptr<Splice> job;            // splice
};

// A stretch of the log: what the game thread logged up to and with a pass (or the frame's end). Handed to the ordering as
// one piece, so the ordering never reads what the game thread is still writing.
struct Segment {
    std::vector<Entry> log;
    std::vector<Write> writes;
    std::vector<RtModel> rt;  // the models noted for the ray tracing's instance list
};

// (the check's report) what each record of a picture was
struct Info {
    std::uint32_t texture = 0, z = 0;
    std::int8_t target = -1, kind = 0;  // kind: 0 chain, 1 solid, 2 alpha
    int pass = 0;                       // which AttachSolidPolys / AttachAlphaPolys of the frame
};

// the ordering's place in a frame: what is attached and not yet written out by a pass, the picture so far
struct OrderState {
    std::vector<Event> solid;          // since the last AttachSolidPolys, in attach order
    std::vector<Event> keys[kTargets]; // since the last AttachAlphaPolys
    bool alpha_textures = false;       // AlphaTextureList is not empty
    int passes = 0;
    order::Picture pic;
    std::unordered_map<std::uint32_t, Info> *info = nullptr;  // (the check)
};

// One eDisplayFrame's log, and what its ordering needs beside it.
struct Frame {
    std::uint64_t serial = 0, tick = 0;
    std::unique_ptr<Segment> open = std::make_unique<Segment>();  // (game thread) being logged
    std::mutex m;
    std::deque<std::unique_ptr<Segment>> ready;  // (m) handed over, oldest first
    // each target's DrawContextData[0..3] (14-quadword A+D packets, frame memory), taken at the frame's first pass
    // (eRenderTarget::UpdateGifTags has made them by then; they stand until the frame's end): first / count in context_writes.
    // Written before the first segment is handed over, read by the ordering only after
    std::vector<Write> context_writes;
    std::uint32_t context[kTargets][4][2] = {};
    bool contexts_taken = false;
    bool drawing = false, planted = false;
    std::atomic<bool> closed{false};  // (after its last segment is handed over)
    OrderState state;                 // (the ordering: g_order_mutex)
};

std::shared_ptr<Frame> g_frame;  // (game thread) the frame being logged
void (*g_before_log)() = nullptr;  // set_before_log
void before_log() {
    if (g_before_log) g_before_log();
}
std::uint64_t g_serial = 0;
bool g_drawing = false;

// the ordering's own state: the GS's registers carried from picture to picture, so pictures are ordered one at a time, in
// their order (g_order_mutex; check mode: the game thread alone)
std::mutex g_order_mutex;
order::Shadow g_gs;
std::mutex g_closing_mutex;                    // (held for a push / a look / a pop only: the game thread takes it)
std::deque<std::shared_ptr<Frame>> g_closing;  // frames handed over, oldest first

// the pictures on their way to the render thread
std::mutex g_out_mutex;
std::condition_variable g_out_ready;
std::deque<std::pair<std::uint64_t, std::vector<Record>>> g_out;
std::uint64_t g_out_newest = 0;  // the newest serial published

struct Report {
    std::uint64_t first = 0, pictures = 0, same = 0, records = 0, walked = 0, texture_lists = 0, texture_lists_same = 0;
    int told = 0;
} g_report;

std::string name_of(std::uint32_t texture) {
    char b[40];
    std::snprintf(b, sizeof b, "%08X (hash %08X)", texture, texture ? guest::TextureInfo{texture}.NameHash() : 0u);
    return b;
}

// ---------------------------------------------------------------------------------------------------------------------
// the ordering (no game memory read from here on)

void mark(order::Picture &pic, std::uint32_t id) {
    const order::Shadow &s = g_gs;
    const order::Context &c = s.ctx[((s.prmodecont & 1u) ? s.prim : s.prmode) >> 9 & 1u];
    pic.events.push_back(order::Event{id, c.frame, c.zbuf, c.test, c.scissor, c.xyoffset, c.fba});
}

// the target's DrawContextData[param], as AttachDmaDataListMain's type 1 REFs it
void set_target(const Frame &f, order::Picture &pic, int target, std::uint32_t param) {
    const std::uint32_t first = f.context[target][param][0], count = f.context[target][param][1];
    if (count) order::replay(g_gs, pic, f.context_writes.data() + first, count);
}

// AttachSolidPolys / AttachAlphaPolys (release): ((IsAnySemitransparencyFlag || GlossMapInAlpha) ? 1 : 0) | (bWriteZ ? 2 : 0),
// bit 1 off while the Z write state is 0
std::uint32_t parameter(const Event &e, bool z_write) { return z_write ? e.bits : e.bits & ~2u; }

// eTextureDownloader::AddTexturesSorted over the textures in SolidTextureList's order (each event the first of its
// texture): the order they are written out in
std::vector<std::uint32_t> sorted_textures(const std::vector<const Event *> &first_use) {
    std::list<std::uint32_t> buckets[8];
    std::unordered_map<std::uint32_t, std::pair<std::list<std::uint32_t> *, std::list<std::uint32_t>::iterator>> stacked;  // by pImageParent
    for (const Event *e : first_use) {
        const auto it = stacked.find(e->parent);
        // no texture of its image yet, or its order is not the image's: its bucket's tail, and the image's stacked texture
        // from now on (the decomp loses the second case's jump: the car select's and the night's lists showed it)
        if (it == stacked.end() || e->order != e->parent_order) {
            std::list<std::uint32_t> &b = buckets[static_cast<std::uint32_t>(e->order) & 7u];
            b.push_back(e->texture);
            stacked[e->parent] = {&b, std::prev(b.end())};
        } else {
            const auto old = it->second;
            old.first->insert(std::next(old.second), e->texture);  // right behind the image's stacked texture
        }
    }
    std::vector<std::uint32_t> out;
    out.reserve(first_use.size());
    for (const auto &b : buckets) out.insert(out.end(), b.begin(), b.end());
    return out;
}

// RadixSortAlphaKeys + SortAlphaKeys' relinking (decomp EcstasyE.c 2136-2428; the release's is the same code): the keys of
// one target in the order they are written out. The same counting passes on the same buffers, so equal keys fall as the
// game's do.
std::vector<const Event *> sorted_keys(const std::vector<const Event *> &keys) {
    const std::size_t n = keys.size();
    std::vector<const Event *> a = keys, b(n);
    std::uint16_t counters[4][256] = {}, orders[8] = {};
    std::uint32_t negatives = 0;
    const auto order_of = [](const Event *k) {
        const std::uint32_t ro = static_cast<std::uint32_t>(static_cast<std::int32_t>(k->order)) & 0xFFFFu;
        return ro < 8u ? ro : 7u;
    };
    for (const Event *k : a) {
        ++counters[0][k->z & 0xFFu], ++counters[1][(k->z >> 8) & 0xFFu], ++counters[2][(k->z >> 16) & 0xFFu], ++counters[3][k->z >> 24];
        negatives += k->z >> 31;
        ++orders[7u - order_of(k)];
    }
    const int passes = negatives ? 3 : 4;
    for (int p = 0; p < passes; ++p) {
        std::uint16_t run = 0;
        for (int i = 0; i < 256; ++i) {
            const std::uint16_t c = counters[p][i];
            counters[p][i] = run, run = static_cast<std::uint16_t>(run + c);
        }
    }
    if (negatives) {  // the sign byte: the positives after all the negatives, the negatives filled from their end downwards
        std::uint32_t run = negatives;
        for (int i = 0; i < 128; ++i) {
            const std::uint16_t c = counters[3][i];
            counters[3][i] = static_cast<std::uint16_t>(run), run = (run & 0xFFFFu) + c;
        }
        std::uint16_t sum = 0;
        for (int i = 255; i >= 128; --i) sum = static_cast<std::uint16_t>(sum + counters[3][i]), counters[3][i] = sum;
    }
    {
        std::uint16_t run = 0;
        for (int i = 0; i < 8; ++i) {
            const std::uint16_t c = orders[i];
            orders[i] = run, run = static_cast<std::uint16_t>(run + c);
        }
    }
    std::vector<const Event *> *src = &a, *dst = &b;
    for (int p = 0; p < passes; ++p) {
        for (const Event *k : *src) (*dst)[counters[p][(k->z >> (8 * p)) & 0xFFu]++] = k;
        std::swap(src, dst);
    }
    if (negatives) {
        for (const Event *k : *src) {
            std::uint16_t &c = counters[3][k->z >> 24];
            if (static_cast<std::int32_t>(k->z) < 0) (*dst)[--c] = k;
            else (*dst)[c++] = k;
        }
        std::swap(src, dst);
    }
    for (const Event *k : *src) (*dst)[orders[7u - order_of(k)]++] = k;
    std::reverse(dst->begin(), dst->end());  // SortAlphaKeys links them from the last to the first
    return std::move(*dst);
}

// One segment of the frame's log put in the game's order: its records appended to the picture with their contexts (and,
// in a drawn frame, its ray tracing notes made, in the log's order).
void order_segment(const Frame &f, OrderState &st, const Segment &seg, bool notes) {
    const std::uint32_t hidden = native::views4::hidden_mask();
    order::Picture &pic = st.pic;
    const auto attach = [&](const Event &e) {
        if (e.target < 0 || e.target >= kTargets) return;  // (no list of that target: never written out)
        if (e.alpha) st.keys[e.target].push_back(e), st.alpha_textures = true;
        else st.solid.push_back(e);
    };
    for (const Entry &entry : seg.log) {
        switch (entry.kind) {
        case Entry::attach: attach(entry.event); break;
        case Entry::splice:
            for (const Event &e : entry.job->events) attach(e);
            if (notes)
                for (const RtModel &m : entry.job->rt) rt_game_model(m.frame, m.mesh, m.matrix, m.light);
            break;
        case Entry::rt:
            if (notes) {
                const RtModel &m = seg.rt[entry.first];
                rt_game_model(m.frame, m.mesh, m.matrix, m.light);
            }
            break;
        case Entry::writes: order::replay(g_gs, pic, seg.writes.data() + entry.first, entry.count); break;
        case Entry::solid:
            if (!st.solid.empty()) {
                std::vector<const Event *> first_use;  // each texture's first event (SolidTextureList's order)
                std::unordered_map<std::uint32_t, std::uint32_t> place;
                place.reserve(st.solid.size());
                for (const Event &e : st.solid)
                    if (place.emplace(e.texture, 0u).second) first_use.push_back(&e);
                const std::vector<std::uint32_t> textures = sorted_textures(first_use);
                for (std::size_t i = 0; i < textures.size(); ++i) place[textures[i]] = static_cast<std::uint32_t>(i);
                std::vector<std::pair<std::uint64_t, const Event *>> order;  // (place, target), then the attach order
                order.reserve(st.solid.size());
                for (const Event &e : st.solid) order.emplace_back(static_cast<std::uint64_t>(place[e.texture]) << 8 | static_cast<std::uint32_t>(e.target), &e);
                std::stable_sort(order.begin(), order.end(), [](const auto &x, const auto &y) { return x.first < y.first; });
                std::uint64_t run = ~0ull;
                for (const auto &[key, e] : order) {
                    if (hidden >> e->target & 1u) {  // (LAN play: the other player's view is not drawn here; its draws let go)
                        native::drop_marker(e->id);
                        continue;
                    }
                    if (key != run) run = key, set_target(f, pic, e->target, parameter(*e, entry.z_write));
                    mark(pic, e->id);
                    if (st.info) (*st.info)[e->id] = Info{e->texture, 0, static_cast<std::int8_t>(e->target), 1, st.passes};
                }
            }
            ++st.passes;
            st.solid.clear();
            break;
        case Entry::alpha:
            ++st.passes;
            if (!st.alpha_textures) break;  // (AlphaTextureList empty: the game's does nothing, the keys stay)
            for (int target = 0; target < kTargets; ++target) {
                if (st.keys[target].empty()) continue;
                if (hidden >> target & 1u) {
                    for (const Event &e : st.keys[target]) native::drop_marker(e.id);
                    st.keys[target].clear();
                    continue;
                }
                std::vector<const Event *> keys;
                keys.reserve(st.keys[target].size());
                for (const Event &e : st.keys[target]) keys.push_back(&e);
                std::uint32_t previous = ~0u;
                for (const Event *k : sorted_keys(keys)) {
                    const std::uint32_t param = parameter(*k, entry.z_write);
                    if (param != previous) set_target(f, pic, target, param), previous = param;
                    mark(pic, k->id);
                    if (st.info) (*st.info)[k->id] = Info{k->texture, k->z, static_cast<std::int8_t>(target), 2, st.passes - 1};
                }
                st.keys[target].clear();
            }
            st.alpha_textures = false;
            break;
        }
    }
    // (what no pass writes out by the frame's end is dropped, as the game's lists are: nothing carries over)
}

// ---------------------------------------------------------------------------------------------------------------------
// frames drawn from the list: ordered on a scene worker, published to the render thread

struct Stats {
    std::atomic<std::uint64_t> pictures{0}, records{0}, unplanted{0}, late{0}, never{0}, wait_ns{0}, order_ns{0};
} g_stats;

// The ordering's progress: the oldest frame's segments in order, each once its splices are done; a frame closed with every
// segment ordered is published and the next frame is taken up.
void order_ready() {  // (g_order_mutex held)
    for (;;) {
        std::shared_ptr<Frame> front;
        {
            std::lock_guard closing_lock(g_closing_mutex);
            if (g_closing.empty()) return;
            front = g_closing.front();
        }
        Frame &f = *front;
        const auto t0 = std::chrono::steady_clock::now();
        bool blocked = false;
        for (;;) {
            std::unique_ptr<Segment> seg;
            {
                std::lock_guard frame_lock(f.m);
                if (f.ready.empty()) break;
                for (const Entry &e : f.ready.front()->log)
                    if (e.kind == Entry::splice && !e.job->done.load(std::memory_order_acquire)) blocked = true;
                if (blocked) break;
                seg = std::move(f.ready.front());
                f.ready.pop_front();
            }
            order_segment(f, f.state, *seg, true);
        }
        g_stats.order_ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        if (blocked || !f.closed.load(std::memory_order_acquire)) return;
        {
            std::lock_guard frame_lock(f.m);
            if (!f.ready.empty()) continue;  // (a segment handed over while this one was ordered)
        }
        std::vector<Record> out;
        out.reserve(f.state.pic.events.size());
        for (const order::Event &e : f.state.pic.events) out.push_back(Record{e.id, e.frame, e.zbuf, e.test, e.scissor, e.xyoffset, e.fba});
        ++g_stats.pictures, g_stats.records += out.size();
        {
            std::lock_guard out_lock(g_out_mutex);
            if (g_out.size() > 8) g_out.pop_front();
            g_out.emplace_back(f.serial, std::move(out));
            g_out_newest = f.serial;
        }
        g_out_ready.notify_all();
        std::lock_guard closing_lock(g_closing_mutex);
        g_closing.pop_front();
    }
}
// Asks for the ordering to go on (any thread). One thread orders at a time; a request that finds it busy leaves at once -
// the one ordering looks again before it leaves - so the scene workers are not queued up behind each other here while
// scenery jobs wait for a worker (the drive's render thread waited for such pictures: its marker handling's 0.1 % low 4.3 ->
// 6.0 ms).
std::atomic<std::uint64_t> g_order_requests{0};
void finish_ready() {
    g_order_requests.fetch_add(1, std::memory_order_acq_rel);
    for (;;) {
        if (!g_order_mutex.try_lock()) return;
        std::uint64_t seen;
        do {
            seen = g_order_requests.load(std::memory_order_acquire);
            order_ready();
        } while (g_order_requests.load(std::memory_order_acquire) != seen);
        g_order_mutex.unlock();
        if (g_order_requests.load(std::memory_order_acquire) == seen) return;
    }
}
extern "C" void finish_job(void *) { finish_ready(); }

// (game thread) the open segment handed to the ordering
void hand_over(Frame &f) {
    if (f.open->log.empty()) return;
    {
        std::lock_guard lock(f.m);
        f.ready.push_back(std::move(f.open));
    }
    f.open = std::make_unique<Segment>();
    f.open->log.reserve(1024);
    nfs_r_scene_post(finish_job, nullptr);
}

void take_contexts(Frame &f) {
    if (f.contexts_taken) return;
    f.contexts_taken = true;
    for (int target = 0; target < kTargets; ++target)
        for (std::uint32_t param = 0; param < 4; ++param) {
            const std::uint32_t packet = rd32(game::RenderTargets + static_cast<std::uint32_t>(target) * kTargetSize + kDrawContextData + 4u * param);
            const std::uint32_t first = static_cast<std::uint32_t>(f.context_writes.size());
            if (packet) order::record_packet(f.context_writes, packet, 14);
            f.context[target][param][0] = first, f.context[target][param][1] = static_cast<std::uint32_t>(f.context_writes.size()) - first;
        }
}

// AttachSolidPolys' entry: the waiting markers are written out here
void solid_pass() {
    Frame *f = g_frame.get();
    if (!f) return;
    before_log();
    take_contexts(*f);
    if (mode() == Mode::check) {  // the first-use order against the game's own SolidTextureList (a texture the game's code
        // attached to by itself - a fallback's strips - is in its list and not in ours)
        std::vector<std::uint32_t> game_list, ours;
        const std::uint32_t head = game::SolidTextureList;
        for (std::uint32_t node = rd32(head); node && node != head && game_list.size() < 4096; node = rd32(node)) game_list.push_back(rd32(node + 8));
        std::unordered_map<std::uint32_t, bool> seen;
        const std::vector<Entry> &log = f->open->log;  // (the check hands nothing over: the whole frame's log)
        std::size_t from = log.size();
        while (from > 0 && log[from - 1].kind != Entry::solid) --from;
        for (std::size_t i = from; i < log.size(); ++i) {
            const Entry &e = log[i];
            if (e.kind == Entry::attach && !e.event.alpha && e.event.target >= 0 && e.event.target < kTargets && seen.emplace(e.event.texture, true).second)
                ours.push_back(e.event.texture);
        }
        ++g_report.texture_lists;
        if (game_list == ours) {
            ++g_report.texture_lists_same;
        } else if (g_report.told++ < 40) {
            std::size_t i = 0;
            while (i < game_list.size() && i < ours.size() && game_list[i] == ours[i]) ++i;
            std::fprintf(stderr, "[list] frame %llu: SolidTextureList has %zu textures, the model %zu; the first difference at %zu: the game's %s, the model's %s\n",
                         static_cast<unsigned long long>(ps2::frame_count()), game_list.size(), ours.size(), i,
                         i < game_list.size() ? name_of(game_list[i]).c_str() : "-", i < ours.size() ? name_of(ours[i]).c_str() : "-");
        }
    }
    Entry e{Entry::solid};
    e.z_write = rd32(game::CurrentZWriteState) != 0;
    f->open->log.push_back(std::move(e));
    if (f->drawing) hand_over(*f);  // ordered from here on, while the game thread goes on with the frame
}

// AttachAlphaPolys' entry: each target's keys are sorted and written out here
void alpha_pass() {
    Frame *f = g_frame.get();
    if (!f) return;
    before_log();
    take_contexts(*f);
    Entry e{Entry::alpha};
    e.z_write = rd32(game::CurrentZWriteState) != 0;
    f->open->log.push_back(std::move(e));
    if (f->drawing) hand_over(*f);
}

bool solid_hook(ps2::Cpu &) {
    if (mode() != Mode::off) solid_pass();
    return false;  // the game's own AttachSolidPolys runs
}
bool alpha_hook(ps2::Cpu &) {
    if (mode() != Mode::off) alpha_pass();
    return false;
}

// a piece's recorded writes into the log
template <typename Fn>
void log_writes(Fn record) {
    Frame *f = g_frame.get();
    if (!f) return;
    before_log();
    Segment &seg = *f->open;
    const std::uint32_t first = static_cast<std::uint32_t>(seg.writes.size());
    record(seg.writes);
    Entry e{Entry::writes};
    e.first = first, e.count = static_cast<std::uint32_t>(seg.writes.size()) - first;
    if (e.count) seg.log.push_back(std::move(e));
}

}  // namespace

bool on() { return mode() != Mode::off; }
bool drawing() { return g_drawing; }

Event event_of(std::uint32_t id, std::uint32_t texture, std::int32_t target, float sort_z) {
    Event e;
    e.id = id, e.texture = texture, e.target = target;
    std::memcpy(&e.z, &sort_z, 4);
    e.alpha = rd8(texture + 0x4D) != 0;
    e.order = static_cast<std::int8_t>(rd8(texture + 0x29));
    e.parent = rd32(texture + 0x8C);
    e.parent_order = static_cast<std::int8_t>(rd8(e.parent + 0x29));
    e.bits = static_cast<std::uint8_t>(((rd8(texture + 0x4F) || rd8(texture + 0x74)) ? 1u : 0u) | (rd8(texture + 0x50) ? 2u : 0u));
    return e;
}

std::uint64_t picture_marker() {
    Frame *f = g_frame.get();
    if (!f || !f->drawing || f->planted) return 0;
    f->planted = true;
    return (1ull << 63) | f->serial;
}

bool take(std::uint64_t marker, std::vector<Record> &records) {
    const std::uint64_t serial = marker & ~(1ull << 63);
    std::unique_lock lock(g_out_mutex);
    const auto have = [&] {
        while (!g_out.empty() && g_out.front().first < serial) g_out.pop_front(), ++g_stats.never;  // (pictures whose marker never came)
        return !g_out.empty() && g_out.front().first == serial;
    };
    if (!have()) {  // the ordering is still under way: the render thread waits for it (the game thread never does)
        const auto t0 = std::chrono::steady_clock::now();
        g_out_ready.wait_for(lock, std::chrono::milliseconds(100), [&] { return have() || g_out_newest > serial; });
        ++g_stats.late;
        g_stats.wait_ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        if (!have()) return false;
    }
    records = std::move(g_out.front().second);
    g_out.pop_front();
    return true;
}

void frame_begin() {
    if (mode() == Mode::off) return;
    g_frame = std::make_shared<Frame>();
    Frame &f = *g_frame;
    f.tick = ps2::frame_count();
    f.open->log.reserve(4096), f.open->writes.reserve(2048);
    if (mode() == Mode::on || mode() == Mode::all) {
        // a race: a player with a car (Player::pPlayersByIndex[0], Player::MyCar +4), as the render window's test
        const std::uint32_t player = rd32(native::players::by_index());
        f.drawing = replace_enabled() && (mode() == Mode::all || (player && rd32(player + 4)));
        f.serial = ++g_serial;
    }
    g_drawing = f.drawing;
    if (f.drawing) {  // in the ordering's queue from the start: pictures are ordered in their order
        std::lock_guard lock(g_closing_mutex);
        g_closing.push_back(g_frame);
    }
}

void set_before_log(void (*fn)()) { g_before_log = fn; }

void attach(std::uint32_t id, std::uint32_t texture, float sort_z) {
    Frame *f = g_frame.get();
    if (!f || !texture) return;
    before_log();
    const std::uint32_t current = rd32(game::CurrentRenderTarget);
    Entry e{Entry::attach};
    e.event = event_of(id, texture, current ? static_cast<std::int32_t>(rd32(current)) : -1, sort_z);
    f->open->log.push_back(std::move(e));
}

bool rt_model(std::uint64_t frame, const MeshRef &mesh, const std::array<float, 16> &matrix, const std::array<float, 72> &light) {
    Frame *f = g_frame.get();
    if (!f || !f->drawing) return false;
    before_log();
    Entry e{Entry::rt};
    e.first = static_cast<std::uint32_t>(f->open->rt.size());
    f->open->rt.push_back(RtModel{frame, mesh, matrix, light});
    f->open->log.push_back(std::move(e));
    return true;
}

std::shared_ptr<Splice> splice() {
    Frame *f = g_frame.get();
    if (!f || !f->drawing) return nullptr;
    before_log();
    auto job = std::make_shared<Splice>();
    job->frame = g_frame;
    Entry e{Entry::splice};
    e.job = job;
    f->open->log.push_back(std::move(e));
    return job;
}

void splice_done(const std::shared_ptr<Splice> &job) {
    const std::shared_ptr<void> keep = std::move(job->frame);
    job->done.store(true, std::memory_order_release);
    finish_ready();  // (the ordering goes on from where it waited for this one, here)
}

void chain_packet(std::uint32_t at, std::uint32_t qw) {
    if (!g_frame || !at) return;
    log_writes([&](order::Writes &w) { order::record_packet(w, at, qw); });
}

void chain_marker(std::uint32_t id) {
    if (!g_frame) return;
    log_writes([&](order::Writes &w) { w.emplace_back(0x7Fu, id); });
}

void chain_tags(std::uint32_t from, std::uint32_t to) {
    if (!g_frame) return;
    log_writes([&](order::Writes &w) { order::record_tags(w, from, to); });
}

void frame_end() {
    if (mode() == Mode::off || !g_frame) return;
    before_log();
    const std::shared_ptr<Frame> frame = std::move(g_frame);
    g_drawing = false;
    Frame &f = *frame;
    if (f.drawing) {  // the picture's records to the render thread, before any chain is sent: the last segment handed over
        static std::uint64_t frames = 0;
        g_stats.unplanted += !f.planted;
        {
            std::lock_guard lock(f.m);
            if (!f.open->log.empty()) f.ready.push_back(std::move(f.open));
        }
        f.closed.store(true, std::memory_order_release);
        nfs_r_scene_post(finish_job, nullptr);
        if (++frames % 600 == 0) {
            const double pictures = static_cast<double>(std::max<std::uint64_t>(1, g_stats.pictures.exchange(0)));
            std::fprintf(stderr, "[list] 600 pictures drawn from the list: %.0f records each, ordered in %.0f us off the game thread; %llu without their marker, %llu never taken; "
                                 "the render thread waited for %llu (%.2f ms each)\n",
                         static_cast<double>(g_stats.records.exchange(0)) / pictures, static_cast<double>(g_stats.order_ns.exchange(0)) / 1e3 / pictures,
                         static_cast<unsigned long long>(g_stats.unplanted.exchange(0)), static_cast<unsigned long long>(g_stats.never.exchange(0)),
                         static_cast<unsigned long long>(g_stats.late.load()),
                         static_cast<double>(g_stats.wait_ns.exchange(0)) / 1e6 / static_cast<double>(std::max<std::uint64_t>(1, g_stats.late.exchange(0))));
        }
        return;
    }
    // the check: ordered here, compared with the walk of the finished chains
    std::unordered_map<std::uint32_t, Info> info;
    f.state.info = &info;
    f.state.pic.tick = f.tick;
    order_segment(f, f.state, *f.open, false);
    order::Picture *pic = &f.state.pic;
    const std::shared_ptr<const order::Picture> walked = order::last_walked();
    if (!walked) return;
    Report &r = g_report;
    const std::uint64_t now = ps2::frame_count();
    if (!r.first) r.first = now;
    ++r.pictures, r.records += pic->events.size(), r.walked += walked->events.size();
    bool same = pic->events.size() == walked->events.size() && !pic->unknown;
    const std::size_t n = std::min(pic->events.size(), walked->events.size());
    static const char *const names[6] = {"FRAME", "ZBUF", "TEST", "SCISSOR", "XYOFFSET", "FBA"};
    for (std::size_t i = 0; i < n; ++i) {
        const order::Event &m = pic->events[i], &w = walked->events[i];
        if (m.id != w.id) {
            same = false;
            if (r.told++ < 40) {
                std::size_t at = 0;
                while (at < walked->events.size() && walked->events[at].id != m.id) ++at;
                std::fprintf(stderr, "[list] frame %llu: place %zu of %zu / %zu: the model has marker %u, the chains %u (the model's is at %zd in the chains)\n",
                             static_cast<unsigned long long>(now), i, pic->events.size(), walked->events.size(), m.id, w.id,
                             at < walked->events.size() ? static_cast<std::ptrdiff_t>(at) : static_cast<std::ptrdiff_t>(-1));
            }
            static int dumps = 0;
            if (dumps++ < 3) {  // the records round the place, both orders
                const auto line = [&](const char *who, std::size_t at, std::uint32_t id) {
                    const auto it = info.find(id);
                    if (it == info.end()) return void(std::fprintf(stderr, "[list]   %s %4zu: marker %u (straight into the chain)\n", who, at, id));
                    const Info &k = it->second;
                    float z;
                    std::memcpy(&z, &k.z, 4);
                    std::fprintf(stderr, "[list]   %s %4zu: marker %u %s pass %d target %d texture %s order %d parent %08X (order %d) z %g\n", who, at, id,
                                 k.kind == 1 ? "solid" : "alpha", k.pass, k.target, name_of(k.texture).c_str(), static_cast<std::int8_t>(rd8(k.texture + 0x29)),
                                 rd32(k.texture + 0x8C), static_cast<std::int8_t>(rd8(rd32(k.texture + 0x8C) + 0x29)), static_cast<double>(z));
                };
                for (std::size_t k = i >= 4 ? i - 4 : 0; k < std::min(n, i + 14); ++k) line("model ", k, pic->events[k].id);
                for (std::size_t k = i >= 4 ? i - 4 : 0; k < std::min(n, i + 14); ++k) line("chains", k, walked->events[k].id);
            }
            break;  // (the order from here on is shifted: one difference a picture)
        }
        const std::uint64_t mine[6] = {m.frame, m.zbuf, m.test, m.scissor, m.xyoffset, m.fba}, theirs[6] = {w.frame, w.zbuf, w.test, w.scissor, w.xyoffset, w.fba};
        for (int k = 0; k < 6; ++k)
            if (mine[k] != theirs[k]) {
                same = false;
                if (r.told++ < 40)
                    std::fprintf(stderr, "[list] frame %llu: place %zu marker %u %s: the model %016llX, the chains %016llX\n", static_cast<unsigned long long>(now), i, m.id,
                                 names[k], static_cast<unsigned long long>(mine[k]), static_cast<unsigned long long>(theirs[k]));
            }
    }
    if (pic->events.size() != walked->events.size() && r.told++ < 40)
        std::fprintf(stderr, "[list] frame %llu: the model has %zu records, the chains %zu markers (%u unknown in the model's pieces)\n", static_cast<unsigned long long>(now),
                     pic->events.size(), walked->events.size(), pic->unknown);
    if (pic->unknown && r.told++ < 40)
        std::fprintf(stderr, "[list] frame %llu: %u unknown tags / codes in the model's own pieces\n", static_cast<unsigned long long>(now), pic->unknown);
    r.same += same;
    if (now - r.first >= 300) {
        std::fprintf(stderr, "[list] check, frames %llu-%llu: %llu pictures, %llu the same as the chains' walk (order and context of every record); %llu records, %llu markers; "
                             "the solid textures' first-use order the same in %llu of %llu passes\n",
                     static_cast<unsigned long long>(r.first), static_cast<unsigned long long>(now), static_cast<unsigned long long>(r.pictures),
                     static_cast<unsigned long long>(r.same), static_cast<unsigned long long>(r.records), static_cast<unsigned long long>(r.walked),
                     static_cast<unsigned long long>(r.texture_lists_same), static_cast<unsigned long long>(r.texture_lists));
        r = Report{};
    }
}

}  // namespace native::list

NFS_NATIVE(game::AttachSolidPolys_hook, "AttachSolidPolys", native::list::solid_hook);
NFS_NATIVE(game::AttachAlphaPolys_hook, "AttachAlphaPolys", native::list::alpha_hook);

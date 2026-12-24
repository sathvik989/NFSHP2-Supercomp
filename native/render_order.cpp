// (H128, NATIVE_ENGINE_PLAN.md "Phase 3" steps 2 / 3; RENDER_ORDER.md) The picture's draw order and contexts from the
// game's finished render stage chains, on the game thread. See render_order.hpp.

#include "render_order.hpp"

#include "compose.hpp"
#include "guest_types.hpp"

#include "ps2/system.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <string>

namespace native::order {

namespace {

// eRenderStageQueue: +0x08 IdleList (bTList<eRenderStage>: Next, Prev); eRenderStage: bTNode (+0 Next), +0x08 Stage,
// +0x10 DataDmaChain (the VIF1 chain: its first DMA tag is the chain object itself), +0x30 TextureDmaChain (PATH3)
constexpr std::uint32_t kIdleList = 0x08, kStageId = 0x08, kDataChain = 0x10;

std::uint64_t rd64(std::uint32_t a) { return guest::rd<std::uint64_t>(a & 0x7FFFFFFFu); }
std::uint32_t rd32(std::uint32_t a) { return guest::rd<std::uint32_t>(a & 0x7FFFFFFFu); }

bool log_on() {
    static const bool v = std::getenv("NFS_ORDER_LOG") != nullptr;
    return v;
}

Shadow g_gs;  // (game thread) carried from picture to picture, as the GS's registers are
bool g_for_list = false;                      // walk_for_list
std::shared_ptr<const Picture> g_last;        // last_walked (game thread)

// NFS_ORDER_LOG: the chains' tags by kind
struct Kinds {
    std::map<std::string, std::uint64_t> by;
    std::uint64_t pictures = 0, first = 0, ns = 0, tags = 0, markers = 0;
} g_kinds;
void kind(const char *what, std::uint32_t a = 0, std::uint32_t b = 0) {
    static const bool kinds = [] { const char *e = std::getenv("NFS_ORDER_LOG"); return e && *e == '1'; }();  // (2: the walk's time only)
    if (!kinds) return;
    char name[96];
    std::snprintf(name, sizeof name, what, a, b);
    ++g_kinds.by[name];
}

struct Walk {
    Picture &pic;
    Shadow &gs = g_gs;
    Writes *record = nullptr;  // (record_packet / record_tags) the writes kept instead of applied
    std::uint32_t cl = 1, wl = 1;  // VIF1 STCYCL
    std::uint32_t image_left = 0;  // quadwords of an IMAGE packet's data still to come (in the next DIRECT)
    std::uint64_t dma_tag = 0, dma_codes = 0;  // (NFS_ORDER_LOG) the DMA tag being followed
    std::uint32_t dma_at = 0;
    std::uint64_t n_tags = 0;

    void reg(std::uint32_t r, std::uint64_t v) {
        if (record) return void(record->emplace_back(r, v));
        Shadow &s = gs;
        switch (r) {
        case 0x00: s.prim = v; break;
        case 0x18: case 0x19: s.ctx[r - 0x18].xyoffset = v; break;
        case 0x1A: s.prmodecont = v; break;
        case 0x1B: s.prmode = v; break;
        case 0x40: case 0x41: s.ctx[r - 0x40].scissor = v; break;
        case 0x47: case 0x48: s.ctx[r - 0x47].test = v; break;
        case 0x4A: case 0x4B: s.ctx[r - 0x4A].fba = v; break;
        case 0x4C: case 0x4D: s.ctx[r - 0x4C].frame = v; break;
        case 0x4E: case 0x4F: s.ctx[r - 0x4E].zbuf = v; break;
        case 0x7F: {  // a native marker (gs.cpp write: the context the current PRIM selects)
            const Context &c = s.ctx[((s.prmodecont & 1u) ? s.prim : s.prmode) >> 9 & 1u];
            pic.events.push_back(Event{static_cast<std::uint32_t>(v), c.frame, c.zbuf, c.test, c.scissor, c.xyoffset, c.fba});
            break;
        }
        case 0x04: case 0x05: ++pic.primitives; break;  // XYZF2 / XYZ2: a vertex kicked (an emulated primitive)
        default: break;
        }
    }

    // GIF data (PATH2: a VIF DIRECT's), qw quadwords at `at`
    void gif(std::uint32_t at, std::uint32_t qw) {
        const std::uint32_t end = at + qw * 16u;
        std::uint32_t p = at;
        if (image_left) {  // the rest of an IMAGE packet (the downloader: its tag in one DIRECT, the texels in the next)
            const std::uint32_t n = std::min(image_left, qw);
            image_left -= n, p += n * 16u;
        }
        while (p < end) {
            const std::uint64_t tag = rd64(p), regs = rd64(p + 8);
            const std::uint32_t nloop = tag & 0x7FFFu, flg = (tag >> 58) & 3u, nreg = (tag >> 60) ? static_cast<std::uint32_t>(tag >> 60) : 16u;
            if (log_on() && (flg == 1 || flg == 3 || (flg == 0 && regs != 0xEull && regs != 0xFull) || (flg == 0 && p + 16 + nloop * nreg * 16u > end))) {
                static int told = 0;
                if (told++ < 60)
                    std::fprintf(stderr, "[order] odd GIF tag %016llX regs %016llX at %08X (+%u of a DIRECT of %u qw at %08X; DMA tag %016llX %016llX at %08X)\n",
                                 static_cast<unsigned long long>(tag), static_cast<unsigned long long>(regs), p, (p - at) / 16u, qw, at,
                                 static_cast<unsigned long long>(dma_tag), static_cast<unsigned long long>(dma_codes), dma_at);
            }
            p += 16;
            if (flg == 0) {  // PACKED
                if ((tag >> 46) & 1u) reg(0x00, (tag >> 47) & 0x7FFu);
                if (p + nloop * nreg * 16u > end) return ++pic.unknown, kind("GIF packet past its DIRECT");
                if (regs == 0xEull && nreg == 1) {  // A+D only: every packet the game's own code sends in a race
                    for (std::uint32_t i = 0; i < nloop; ++i, p += 16) reg(static_cast<std::uint32_t>(rd64(p + 8) & 0xFFu), rd64(p));
                    continue;
                }
                for (std::uint32_t i = 0; i < nloop; ++i)
                    for (std::uint32_t j = 0; j < nreg; ++j, p += 16) {
                        const std::uint32_t r = (regs >> (j * 4)) & 0xFu;
                        if (r == 0xE) reg(static_cast<std::uint32_t>(rd64(p + 8) & 0xFFu), rd64(p));
                        else if (r == 0x0) reg(0x00, rd64(p) & 0x7FFu);
                        else if (r != 0xF) reg(r, 0);  // (vertex data counted; TEX0 / CLAMP / FOG: no context register)
                    }
            } else if (flg == 1) {  // REGLIST
                if ((tag >> 46) & 1u) reg(0x00, (tag >> 47) & 0x7FFu);
                ++pic.primitives, kind("GIF REGLIST");
                p += ((nloop * nreg + 1u) / 2u) * 16u;
            } else {  // IMAGE
                kind("GIF IMAGE");
                const std::uint32_t here = std::min(nloop, (end - p) / 16u);
                image_left = nloop - here, p += here * 16u;
            }
        }
    }

    // The VIF1 stream of one DMA tag: the tag's two VIF codes (TTE), then its qwc quadwords at `data`.
    void vif(std::uint64_t codes, std::uint32_t data, std::uint32_t qwc) {
        const std::uint32_t words = 2u + qwc * 4u;
        const auto word = [&](std::uint32_t i) { return i < 2 ? static_cast<std::uint32_t>(codes >> (32 * i)) : rd32(data + (i - 2u) * 4u); };
        for (std::uint32_t i = 0; i < words;) {
            const std::uint32_t code = word(i++), cmd = (code >> 24) & 0x7Fu, num = (code >> 16) & 0xFFu, imm = code & 0xFFFFu;
            if (cmd >= 0x60) {  // UNPACK
                const std::uint32_t vn = (cmd >> 2) & 3u, vl = cmd & 3u, n = num ? num : 256u;
                const std::uint32_t bytes = vl == 3 ? 2u : ((32u >> vl) / 8u) * (vn + 1u);
                const std::uint32_t vectors = wl <= cl ? n : cl * (n / wl) + std::min(n % wl, cl);
                i += (vectors * bytes + 3u) / 4u;
                kind("UNPACK to %03X", imm & 0x3FFu);
                continue;
            }
            switch (cmd) {
            case 0x00: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x10: case 0x11: case 0x13: break;
            case 0x01: cl = imm & 0xFFu, wl = (imm >> 8) & 0xFFu; break;
            case 0x14: case 0x15:  // MSCAL / MSCALF: a VU1 routine. 0x12 / 0x04: the texture's context packet kicked
                                   // (AttachTextureEnvDirect: TEX0_1 TEX1_1 ALPHA_1 MIPTBP1/2_1 CLAMP_1 - none of ours)
                                   // 0x02: AttachMicroCode's set-up call (stage 0, once a picture)
                if (imm != 0x12 && imm != 0x04 && imm != 0x02) ++pic.unknown;
                kind("MSCAL %03X", imm);
                break;
            case 0x17: ++pic.unknown, kind("MSCNT"); break;
            case 0x20: i += 1; break;
            case 0x30: case 0x31: i += 4; break;
            case 0x4A: i += (num ? num : 256u) * 2u, kind("MPG"); break;
            case 0x50: case 0x51: {  // DIRECT: imm quadwords of GIF data right after the code (AttachMicroCode's ALPHA_1 / _2
                                     // packet is not on a quadword boundary; the runtime's VIF reads it the same way)
                const std::uint32_t qw = imm ? imm : 65536u;
                if (i < 2) {  // (its data would start in the tag itself: never)
                    ++pic.unknown, kind("DIRECT in a tag's first code");
                    return;
                }
                if (i + qw * 4u > words) {
                    ++pic.unknown, kind("DIRECT past its tag");
                    return;
                }
                gif(data + (i - 2u) * 4u, qw);
                i += qw * 4u;
                break;
            }
            default: ++pic.unknown, kind("VIF code %02X", cmd); return;
            }
        }
    }

    // One stage's VIF1 chain (source chain mode, TTE), from its first tag
    bool chain(std::uint32_t at) {
        std::uint32_t stack[2] = {}, depth = 0;
        for (int tags = 0; tags < 200000; ++tags) {
            const std::uint64_t tag = rd64(at), codes = rd64(at + 8);
            const std::uint32_t qwc = tag & 0xFFFFu, id = (tag >> 28) & 7u, addr = static_cast<std::uint32_t>(tag >> 32) & 0x7FFFFFFFu;
            std::uint32_t data = at + 16, next = 0;
            bool last = false;
            switch (id) {
            case 0: data = addr, last = true; break;                  // REFE
            case 1: next = at + 16 + qwc * 16u; break;                // CNT
            case 2: next = addr; break;                               // NEXT
            case 3: case 4: data = addr, next = at + 16; break;       // REF / REFS
            case 5:                                                   // CALL
                if (depth == 2) return false;
                stack[depth++] = at + 16 + qwc * 16u, next = addr;
                break;
            case 6:                                                   // RET
                if (depth == 0) last = true;
                else next = stack[--depth];
                break;
            default: last = true; break;                              // END
            }
            dma_tag = tag, dma_codes = codes, dma_at = at, ++n_tags;
            vif(codes, data, qwc);
            if (last) return true;
            if (!next) return false;
            at = next;
        }
        return false;
    }
};

// NFS_SNAPSHOT_CHECK: the pictures walked, until the GS has reached their markers
std::mutex g_check_mutex;
std::deque<std::shared_ptr<const Picture>> g_walked;

}  // namespace

bool check_on() {
    static const bool v = [] { const char *e = std::getenv("NFS_SNAPSHOT_CHECK"); return e && *e == '1'; }();
    return v;
}

void apply_packet(Shadow &gs, Picture &pic, std::uint32_t at, std::uint32_t qw) {
    Walk walk{pic, gs};
    walk.gif(at, qw);
}

namespace {
void tags(Walk &walk, Picture &pic, std::uint32_t from, std::uint32_t to);
}

void apply_tags(Shadow &gs, Picture &pic, std::uint32_t from, std::uint32_t to) {
    Walk walk{pic, gs};
    tags(walk, pic, from, to);
}

void record_packet(Writes &out, std::uint32_t at, std::uint32_t qw) {
    Picture scratch;
    Walk walk{scratch, g_gs, &out};
    walk.gif(at, qw);
}

void record_tags(Writes &out, std::uint32_t from, std::uint32_t to) {
    Picture scratch;
    Walk walk{scratch, g_gs, &out};
    tags(walk, scratch, from, to);
}

void replay(Shadow &gs, Picture &pic, const std::pair<std::uint32_t, std::uint64_t> *writes, std::size_t count) {
    Walk walk{pic, gs};
    for (std::size_t i = 0; i < count; ++i) walk.reg(writes[i].first, writes[i].second);
}

namespace {
void tags(Walk &walk, Picture &pic, std::uint32_t from, std::uint32_t to) {
    for (std::uint32_t at = from; at + 16 <= to;) {
        const std::uint64_t tag = rd64(at), codes = rd64(at + 8);
        const std::uint32_t qwc = tag & 0xFFFFu, id = (tag >> 28) & 7u, addr = static_cast<std::uint32_t>(tag >> 32) & 0x7FFFFFFFu;
        if (id == 1) {  // CNT: its data follows
            walk.vif(codes, at + 16, qwc);
            at += 16 + qwc * 16u;
        } else if (id == 3 || id == 4) {  // REF / REFS
            walk.vif(codes, addr, qwc);
            at += 16;
        } else if (id == 2) {  // NEXT: the piece's tail tag (eDmaChain::Add links the chain on from it), its data with it
            walk.vif(codes, at + 16, qwc);
            return;
        } else {  // (not written by the pieces this is used on)
            static int told = 0;
            if (told++ < 20)
                std::fprintf(stderr, "[order] apply_tags %08X-%08X: tag %016llX %016llX at %08X not followed\n", from, to, static_cast<unsigned long long>(tag),
                             static_cast<unsigned long long>(codes), at);
            ++pic.unknown;
            return;
        }
    }
}
}  // namespace

std::shared_ptr<const Picture> last_walked() { return g_last; }
void walk_for_list(bool on) { g_for_list = on; }

void frame_end(std::uint32_t queue) {
    g_last.reset();
    if ((!check_on() && !g_for_list) || !replace_enabled() || !queue) return;
    const auto t0 = std::chrono::steady_clock::now();
    auto pic = std::make_shared<Picture>();
    pic->tick = ps2::frame_count();
    pic->events.reserve(2048);
    Walk walk{*pic};
    bool complete = true;
    const std::uint32_t head = queue + kIdleList;
    int stages = 0;
    for (std::uint32_t node = rd32(head); node && node != head && stages < 16; node = rd32(node), ++stages) {
        const std::int32_t stage = static_cast<std::int32_t>(rd32(node + kStageId));
        if (stage < 0 || stage == 6 || stage > 7) continue;  // (ServiceRenderStageQueue sends 0-5 and 7)
        complete = walk.chain(node + kDataChain) && complete;
    }
    pic->complete = complete;
    if (log_on()) {
        Kinds &k = g_kinds;
        if (!k.pictures++) k.first = pic->tick;
        k.ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        k.tags += walk.n_tags, k.markers += pic->events.size();
        kind(pic->complete ? "picture, complete" : "picture, a chain not followed to its end");
        if (pic->unknown) kind("picture with unknown tags");
        if (pic->primitives) kind("picture with primitives");
        if (pic->tick - k.first >= 300) {
            std::fprintf(stderr, "[order] frames %llu-%llu, %llu pictures walked: per picture %.1f us on the game thread, %.0f DMA tags, %.0f markers\n",
                         static_cast<unsigned long long>(k.first), static_cast<unsigned long long>(pic->tick), static_cast<unsigned long long>(k.pictures),
                         static_cast<double>(k.ns) / 1e3 / static_cast<double>(k.pictures), static_cast<double>(k.tags) / static_cast<double>(k.pictures),
                         static_cast<double>(k.markers) / static_cast<double>(k.pictures));
            for (const auto &[name, n] : k.by) std::fprintf(stderr, "[order]   %-44s %9.2f\n", name.c_str(), static_cast<double>(n) / static_cast<double>(k.pictures));
            k = Kinds{};
        }
    }
    g_last = pic;
    if (!check_on()) return;
    std::lock_guard lock(g_check_mutex);
    if (g_walked.size() > 64) g_walked.pop_front();  // (pictures the GS never drew: a run ending, a state loaded)
    g_walked.push_back(std::move(pic));
}

void check_marker(const ps2::gs::MarkerContext &ctx) {
    struct Report {
        std::uint64_t first = 0, markers = 0, in_order = 0, moved = 0, unpredicted = 0, never = 0, same = 0;
        std::uint64_t differ[6] = {};
        int told = 0;
    };
    static Report r;
    static std::shared_ptr<const Picture> pic;
    static std::size_t at = 0;
    const std::uint32_t id = static_cast<std::uint32_t>(ctx.value);
    const std::uint64_t now = ps2::frame_count();
    if (!r.first) r.first = now;
    ++r.markers;
    const Event *e = nullptr;
    if (pic && at < pic->events.size() && pic->events[at].id == id) {
        e = &pic->events[at++], ++r.in_order;
    } else {  // not the next one: further on in this picture, or in a later one
        std::lock_guard lock(g_check_mutex);
        std::size_t from = at;
        std::shared_ptr<const Picture> p = pic;
        std::size_t skipped = 0, pictures = 0;
        for (;;) {
            if (p)
                for (std::size_t i = from; i < p->events.size(); ++i)
                    if (p->events[i].id == id) {
                        skipped += i - from;
                        if (p != pic) {
                            for (std::size_t k = 0; k < pictures; ++k) g_walked.pop_front();
                            pic = p;
                        }
                        at = i + 1, e = &pic->events[i];
                        break;
                    }
            if (e) break;
            if (p) skipped += p->events.size() - from;
            if (pictures >= g_walked.size()) break;
            p = g_walked[pictures++], from = 0;
        }
        if (e) {
            if (skipped) {
                r.never += skipped, ++r.moved;
                if (r.told++ < 40)
                    std::fprintf(stderr, "[order] frame %llu: marker %u reached after %zu predicted ones that did not come (picture of tick %llu, place %zu of %zu)\n",
                                 static_cast<unsigned long long>(now), id, skipped, static_cast<unsigned long long>(pic->tick), at - 1, pic->events.size());
            } else {
                ++r.in_order;  // (the first of the next picture)
            }
        } else {
            ++r.unpredicted;
            if (r.told++ < 40)
                std::fprintf(stderr, "[order] frame %llu: marker %u not predicted (FRAME %llX)\n", static_cast<unsigned long long>(now), id,
                             static_cast<unsigned long long>(ctx.frame));
        }
    }
    if (e) {
        const std::uint64_t want[6] = {e->frame, e->zbuf, e->test, e->scissor, e->xyoffset, e->fba};
        const std::uint64_t got[6] = {ctx.frame, ctx.zbuf, ctx.test, ctx.scissor, ctx.xyoffset, ctx.fba};
        static const char *const names[6] = {"FRAME", "ZBUF", "TEST", "SCISSOR", "XYOFFSET", "FBA"};
        bool same = true;
        for (int k = 0; k < 6; ++k)
            if (want[k] != got[k]) {
                same = false, ++r.differ[k];
                if (r.told++ < 40)
                    std::fprintf(stderr, "[order] frame %llu: marker %u (place %zu) %s predicted %016llX, the GS has %016llX\n", static_cast<unsigned long long>(now), id,
                                 at - 1, names[k], static_cast<unsigned long long>(want[k]), static_cast<unsigned long long>(got[k]));
            }
        r.same += same;
    }
    if (now - r.first >= 300) {
        std::fprintf(stderr, "[order] check, frames %llu-%llu: %llu markers, %llu in the predicted order, %llu after a gap (%llu predicted ones never came), %llu not predicted; "
                             "context the same %llu, differing FRAME %llu ZBUF %llu TEST %llu SCISSOR %llu XYOFFSET %llu FBA %llu\n",
                     static_cast<unsigned long long>(r.first), static_cast<unsigned long long>(now), static_cast<unsigned long long>(r.markers),
                     static_cast<unsigned long long>(r.in_order), static_cast<unsigned long long>(r.moved), static_cast<unsigned long long>(r.never),
                     static_cast<unsigned long long>(r.unpredicted), static_cast<unsigned long long>(r.same), static_cast<unsigned long long>(r.differ[0]),
                     static_cast<unsigned long long>(r.differ[1]), static_cast<unsigned long long>(r.differ[2]), static_cast<unsigned long long>(r.differ[3]),
                     static_cast<unsigned long long>(r.differ[4]), static_cast<unsigned long long>(r.differ[5]));
        r = Report{};
    }
}

}

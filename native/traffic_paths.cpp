// Traffic paths laid by hand (H112 part B, the lead 2026-11-23), built into the loaded track's traffic routes.
//
// The game's route data (AI_ROUTES.md; decomp TrackRoute.c): chunk 0x34121 holds the TrackRoutes in place (each 0x428
// bytes of header + NumPoints x 0x70 points; TrackRouteManager::Loader walks it and AddRouteToRightList puts each in
// TheTrackRouteManager.pTrackRoutes[RouteNumber] (+0x10, 100 of them) and its racing / traffic list (+0 / +8 heads);
// the Unloader clears the table again and frees only routes not MemoryImageLoaded). Chunk 0x34122 is the Signpost array
// (12 bytes each in the release, 8 in the beta): LoaderTrackRoutes (both chunks, in that order) points SignpostArray at
// the chunk's data and NumSignposts at its size / that. A point's SignNumber (+0x2C) indexes it; InitTrackRoutes sorts
// the array at each race's start and renumbers the points, so the order here does not matter.
//
// When the signposts chunk loads (the routes are in by then) and the track has a traffic<N>.txt (Modern mode only):
//   - each path becomes a new traffic route of its direction (50..59 with the forward race, 60..69 oncoming), its points
//     every ~12 units along what the lead laid (EA's spacing), each point's other bytes (widths, the traffic lines'
//     offsets / speeds) from the route it joins, DistanceAroundTrack from the nearest route point (+ the way along it);
//   - joined at both ends to the nearest point of that direction's routes heading its way with no sign of its own
//     (within 40 units): a sign there into the path's first point, the path's last into the route it rejoins, each with
//     its Backwards twin (as every link in the game's data: every sign's target carries a sign, SetDistances reads it);
//     "always" (2), or "half the time" (4) for a branch;
//   - not a branch: the old way between the two joins is taken out (the same route: split in two, the stretch between
//     gone; two routes: the first cut after the join, the second's start before it), with every sign into or out of what
//     was taken out;
//   - each cut: the stretch between the points nearest its two ends taken out of that route the same way (dead ends);
//   - the signposts written anew (our chunk, the game's loader reads it in place of the file's), each point's SignNumber
//     set from them; signs whose target carries none are dropped until none is left.
// The new routes live in a block of the game's heap taken once (bMalloc, as road_collision.inc's), MemoryImageLoaded.

#include "exact_parse.hpp"
#include "paths.hpp"
#include "new_tracks.hpp"
#include "exact_math.hpp"
#include "traffic_paths.hpp"

#include "game/game.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

namespace native::traffic_paths {

namespace {

constexpr std::uint32_t kHead = 0x428, kPoint = 0x70, kSign = game::kRelease ? 12u : 8u;
constexpr std::uint32_t kMgr = game::TheTrackRouteManager, kTable = kMgr + 0x10u, kTrafficList = kMgr + 0x8u;
constexpr float kSpacing = 12.0f, kJoin = 40.0f;
constexpr std::uint32_t kBlockSize = 1u << 20;

std::string dir() {
    const char *d = std::getenv("NFS_TRACK_DIR");
    return d && *d ? d : native::paths::data("track_editor");
}

int current_track() { return static_cast<std::int32_t>(ps2::ld32(game::TheRaceParameters)); }

using Bytes = std::array<std::uint8_t, kPoint>;

float f32(const Bytes &p, int at) { return std::bit_cast<float>(static_cast<std::uint32_t>(p[at] | p[at + 1] << 8 | p[at + 2] << 16 | p[at + 3] << 24)); }
void put(Bytes &p, int at, float v) {
    const std::uint32_t w = std::bit_cast<std::uint32_t>(v);
    for (int k = 0; k < 4; ++k) p[static_cast<std::size_t>(at + k)] = static_cast<std::uint8_t>(w >> (8 * k));
}

struct Route {
    std::uint32_t addr = 0;  // in the file's chunk; 0: a new one (the block)
    std::uint32_t capacity = 0;
    std::array<std::uint8_t, kHead> head{};
    std::vector<Bytes> pts;
    int type = 0;
};
struct Node {
    int r = -1, p = -1;
    bool operator==(const Node &o) const { return r == o.r && p == o.p; }
};
struct Link {
    Node src, dst;
    int kind = 2, back = 0;
    std::uint8_t flags = 0;  // the sign's other bits (NoStakeout, Hairpin, Cloaked)
    std::array<std::uint8_t, 4> extra{};
};

struct Model {
    std::map<int, Route> routes;
    std::vector<Link> links;

    bool has_sign(Node n) const {
        return std::any_of(links.begin(), links.end(), [&](const Link &l) { return l.src == n; });
    }
    int free_number(bool against) const {
        for (int k = against ? 60 : 50; k < (against ? 70 : 60); ++k)
            if (!routes.count(k)) return k;
        return -1;
    }
    // route n keeps its points [a, b] (renumbered from 0); links to or from the rest dropped
    void keep(int n, int a, int b) {
        Route &r = routes[n];
        std::vector<Bytes> kept(r.pts.begin() + a, r.pts.begin() + b + 1);
        r.pts = std::move(kept);
        std::vector<Link> out;
        for (Link l : links) {
            bool ok = true;
            for (Node *e : {&l.src, &l.dst})
                if (e->r == n) {
                    if (e->p < a || e->p > b) ok = false;
                    else e->p -= a;
                }
            if (ok) out.push_back(l);
        }
        links = std::move(out);
    }
    // route n split: it keeps [0, i], its points [j, end] become route t, those between are gone (and their links)
    void split(int n, int i, int j, int t) {
        Route &r = routes[n];
        Route tail;
        tail.head = r.head, tail.type = r.type;
        tail.pts.assign(r.pts.begin() + j, r.pts.end());
        r.pts.resize(static_cast<std::size_t>(i + 1));
        std::vector<Link> out;
        for (Link l : links) {
            bool ok = true;
            for (Node *e : {&l.src, &l.dst})
                if (e->r == n && e->p > i) {
                    if (e->p < j) ok = false;
                    else e->r = t, e->p -= j;
                }
            if (ok) out.push_back(l);
        }
        links = std::move(out);
        routes[t] = std::move(tail);
    }
    // signs whose target carries no sign of its own dropped (SetDistances reads the target's sign), until none
    int tidy() {
        int dropped = 0;
        for (bool again = true; again;) {
            again = false;
            for (std::size_t k = 0; k < links.size(); ++k) {
                const Link &l = links[k];
                const auto it = routes.find(l.dst.r);
                if (it == routes.end() || l.dst.p >= static_cast<int>(it->second.pts.size()) || !has_sign(l.dst)) {
                    links.erase(links.begin() + static_cast<long>(k));
                    ++dropped, again = true;
                    break;
                }
            }
        }
        return dropped;
    }
};

float dist2(float ax, float ay, float bx, float by) { return native::exact::hypot(ax - bx, ay - by); }

// the nearest point of one direction's traffic routes heading (dx, dy) with no sign, within kJoin of (x, y)
Node join_at(const Model &m, bool against, float x, float y, float dx, float dy) {
    Node best;
    float bd = kJoin;
    for (const auto &[n, r] : m.routes) {
        if (r.type != 1 || (n >= 60) != against) continue;
        for (int i = 0; i < static_cast<int>(r.pts.size()); ++i) {
            const Bytes &p = r.pts[static_cast<std::size_t>(i)];
            const float d = dist2(f32(p, 0), f32(p, 4), x, y);
            if (d < bd && f32(p, 0xC) * dx + f32(p, 0x10) * dy > 0.3f && !m.has_sign({n, i})) bd = d, best = {n, i};
        }
    }
    return best;
}

// the nearest point of any traffic route to (x, y), within 12 units
Node nearest_traffic(const Model &m, float x, float y, int only = -1) {
    Node best;
    float bd = 12.0f;
    for (const auto &[n, r] : m.routes) {
        if (r.type != 1 || (only >= 0 && n != only)) continue;
        for (int i = 0; i < static_cast<int>(r.pts.size()); ++i) {
            const Bytes &p = r.pts[static_cast<std::size_t>(i)];
            const float d = dist2(f32(p, 0), f32(p, 4), x, y);
            if (d < bd) bd = d, best = {n, i};
        }
    }
    return best;
}

// the lead's points every ~kSpacing along them
std::vector<std::array<float, 3>> resample(const std::vector<std::array<float, 3>> &in) {
    std::vector<std::array<float, 3>> out;
    if (in.size() < 2) return out;
    float total = 0;
    for (std::size_t k = 1; k < in.size(); ++k) total += dist2(in[k][0], in[k][1], in[k - 1][0], in[k - 1][1]);
    const int n = std::max(1, static_cast<int>(std::lround(total / kSpacing)));
    const float step = total / static_cast<float>(n);
    std::size_t seg = 1;
    float before = 0;  // the length up to in[seg - 1]
    for (int k = 0; k <= n; ++k) {
        const float at = std::min(total, step * static_cast<float>(k));
        while (seg + 1 < in.size() && before + dist2(in[seg][0], in[seg][1], in[seg - 1][0], in[seg - 1][1]) < at)
            before += dist2(in[seg][0], in[seg][1], in[seg - 1][0], in[seg - 1][1]), ++seg;
        const float L = dist2(in[seg][0], in[seg][1], in[seg - 1][0], in[seg - 1][1]);
        const float t = L > 0 ? std::clamp((at - before) / L, 0.0f, 1.0f) : 0.0f;
        out.push_back({in[seg - 1][0] + t * (in[seg][0] - in[seg - 1][0]), in[seg - 1][1] + t * (in[seg][1] - in[seg - 1][1]),
                       in[seg - 1][2] + t * (in[seg][2] - in[seg - 1][2])});
    }
    return out;
}

// the route points from positions: direction / length / forward slope from the next, the rest from the template, no
// sign / roadblock / radar trap, DistanceAroundTrack from the nearest point of any route (+ the way along it)
std::vector<Bytes> make_points(const Model &m, const std::vector<std::array<float, 3>> &at, const Bytes &templ, int number) {
    std::vector<Bytes> pts;
    for (std::size_t k = 0; k < at.size(); ++k) {
        Bytes p = templ;
        const std::size_t a = k + 1 < at.size() ? k : k - 1, b = a + 1;
        const float dx = at[b][0] - at[a][0], dy = at[b][1] - at[a][1], L = native::exact::hypot(dx, dy);
        put(p, 0, at[k][0]), put(p, 4, at[k][1]), put(p, 8, at[k][2]);
        put(p, 0xC, L > 0 ? dx / L : 1.0f), put(p, 0x10, L > 0 ? dy / L : 0.0f);
        put(p, 0x14, k + 1 < at.size() ? L : 0.0f);
        put(p, 0x20, 0.0f);
        put(p, 0x24, L > 0 ? (at[b][2] - at[a][2]) / L : 0.0f);
        float dat = 0, bd = 1e9f;
        for (const auto &[n, r] : m.routes)
            for (const Bytes &q : r.pts) {
                const float d = dist2(f32(q, 0), f32(q, 4), at[k][0], at[k][1]);
                if (d < bd) bd = d, dat = f32(q, 0x28) + (at[k][0] - f32(q, 0)) * f32(q, 0xC) + (at[k][1] - f32(q, 4)) * f32(q, 0x10);
            }
        put(p, 0x28, std::max(0.0f, dat));
        p[0x2C] = 0xFF;
        p[0x2D] = static_cast<std::uint8_t>((p[0x2D] & 0xC0u) | 63u);                                   // RoadBlockNumber 63: none
        const std::uint32_t w = static_cast<std::uint32_t>(p[0x2E] | p[0x2F] << 8);
        const std::uint32_t radar = (w & ~(0x3Fu << 6)) | (63u << 6);                                     // RadarTrapNumber 63: none
        p[0x2E] = static_cast<std::uint8_t>(radar), p[0x2F] = static_cast<std::uint8_t>(radar >> 8);
        p[0x6F] = static_cast<std::uint8_t>(number);
        pts.push_back(p);
    }
    return pts;
}

std::uint32_t g_block = 0;  // the block of the game's heap (0: not yet; 1: none to be had)

std::uint32_t block(ps2::Cpu &c) {
    if (!g_block) {
        const ps2::Cpu saved = c;
        {
            ps2::NoUnwind hold;
            c.r[29].sd[0] = static_cast<std::int32_t>((c.r[29].w[0] - 0x400u) & ~15u);
            c.r[4].sd[0] = static_cast<std::int32_t>(kBlockSize), c.r[5].sd[0] = static_cast<std::int32_t>(game::DebugString), c.r[6].sd[0] = 0, c.r[7].sd[0] = 0x10;
            ps2::call(c, game::bMalloc, 32);
            g_block = c.r[2].w[0];
        }
        c = saved;
        if (!g_block) g_block = 1;
        std::fprintf(stderr, "[traffic] the new routes' room: %u KB of the game's heap at 0x%08X\n", kBlockSize >> 10, g_block);
    }
    return g_block > 1 ? (g_block + 15u) & ~15u : 0u;
}

// the routes and signposts as loaded, into the model
Model read_model(std::uint32_t signs, std::uint32_t count) {
    Model m;
    for (int n = 0; n < 100; ++n) {
        const std::uint32_t r = ps2::ld32(kTable + 4u * static_cast<std::uint32_t>(n));
        if (!r) continue;
        Route route;
        route.addr = r;
        route.type = static_cast<std::int32_t>(ps2::ld32(r + 0xCu));
        const std::uint32_t np = std::min<std::uint32_t>(ps2::ld32(r + 0x10u), 1024u);
        route.capacity = np;
        for (std::uint32_t k = 0; k < kHead; ++k) route.head[k] = ps2::ld8(r + k);
        for (std::uint32_t i = 0; i < np; ++i) {
            Bytes p;
            for (std::uint32_t k = 0; k < kPoint; ++k) p[k] = ps2::ld8(r + kHead + i * kPoint + k);
            route.pts.push_back(p);
        }
        m.routes[n] = std::move(route);
    }
    for (const auto &[n, r] : m.routes)
        for (int i = 0; i < static_cast<int>(r.pts.size()); ++i) {
            const std::uint32_t s = r.pts[static_cast<std::size_t>(i)][0x2C];
            if (s == 0xFF || s >= count) continue;
            const std::uint32_t at = signs + s * kSign, w = ps2::ld32(at);
            Link l;
            l.src = {n, i};
            l.dst = {static_cast<std::int8_t>(w & 0xFF), static_cast<int>(w >> 16)};
            l.kind = static_cast<int>((w >> 8) & 7), l.back = static_cast<int>((w >> 11) & 1), l.flags = static_cast<std::uint8_t>((w >> 12) & 0xF);
            if (kSign == 12)
                for (std::uint32_t k = 0; k < 4; ++k) l.extra[k] = ps2::ld8(at + 8 + k);
            m.links.push_back(l);
        }
    return m;
}

const char *name_of(Node n) {
    static char buf[4][24];
    static int at = 0;
    at = (at + 1) % 4;
    std::snprintf(buf[at], sizeof buf[at], "%c%d.%d", n.r >= 50 ? 't' : 'r', n.r, n.p);
    return buf[at];
}

void apply_path(Model &m, const Path &path, int index) {
    const auto at = resample(path.pts);
    if (at.size() < 2) return;
    const float d0x = at[1][0] - at[0][0], d0y = at[1][1] - at[0][1];
    const float d1x = at.back()[0] - at[at.size() - 2][0], d1y = at.back()[1] - at[at.size() - 2][1];
    Node in = join_at(m, path.against, at.front()[0], at.front()[1], d0x, d0y);
    Node out = join_at(m, path.against, at.back()[0], at.back()[1], d1x, d1y);
    // (2026-12-11, Palm City Street: its lap runs against route 62's own routes - the track's Reverse race is the lead's
    // direction - so a path drawn "with the race" there heads the way of the file's ONCOMING routes (t60..) and found no
    // join) a path whose label finds no join but whose heading joins the other side's routes at both ends is that side's
    bool against = path.against;
    if (in.r < 0 || out.r < 0) {
        const Node in2 = join_at(m, !against, at.front()[0], at.front()[1], d0x, d0y), out2 = join_at(m, !against, at.back()[0], at.back()[1], d1x, d1y);
        if (in2.r >= 0 && out2.r >= 0) {
            in = in2, out = out2, against = !against;
            std::fprintf(stderr, "[traffic] path %d: drawn as %s, but it heads the way of the track file's %s routes - joined to those\n", index,
                         path.against ? "oncoming" : "with the race", against ? "oncoming (t60..)" : "forward (t50..)");
        }
    }
    const int number = m.free_number(against);
    if (in.r < 0 || out.r < 0 || number < 0) {
        std::fprintf(stderr, "[traffic] path %d (%s): %s - left out\n", index, path.against ? "oncoming" : "with the race",
                     number < 0 ? "no free route number" : in.r < 0 ? "its start is not within 40 of a sign-free traffic point heading its way"
                                                                     : "its end is not within 40 of a sign-free traffic point heading its way");
        return;
    }
    Route r;
    r.head = m.routes[in.r].head, r.type = 1;
    r.pts = make_points(m, at, m.routes[in.r].pts[static_cast<std::size_t>(in.p)], number);
    Node exit = out;
    std::string removed = "nothing";
    m.routes[number] = std::move(r);  // (its number taken before a split's tail takes the next)
    if (!path.branch) {
        if (in.r == out.r && in.p < out.p) {
            const int tail = m.free_number(against);
            if (tail < 0) {
                m.routes.erase(number);
                std::fprintf(stderr, "[traffic] path %d: no free route number for the rest of t%d - left out\n", index, in.r);
                return;
            }
            m.split(in.r, in.p, out.p, tail);
            exit = {tail, 0};
            char b[64];
            std::snprintf(b, sizeof b, "t%d.%d..%d (the rest is now t%d)", in.r, in.p + 1, out.p - 1, tail);
            removed = b;
        } else if (in.r != out.r) {
            const int na = static_cast<int>(m.routes[in.r].pts.size()), nb = out.p;
            m.keep(in.r, 0, in.p);
            m.keep(out.r, out.p, static_cast<int>(m.routes[out.r].pts.size()) - 1);
            exit = {out.r, 0};
            char b[96];
            std::snprintf(b, sizeof b, "t%d.%d..%d and t%d.0..%d", in.r, in.p + 1, na - 1, out.r, nb - 1);
            removed = b;
        }
    }
    const int last =static_cast<int>(m.routes[number].pts.size()) - 1, kind = path.branch ? 4 : 2;
    m.links.push_back({in, {number, 0}, kind, 0});
    m.links.push_back({{number, 0}, in, 2, 1});
    m.links.push_back({{number, last}, exit, 2, 0});
    m.links.push_back({exit, {number, last}, 2, 1});
    std::fprintf(stderr, "[traffic] path %d (%s, %s): route t%d, %d points; %s -> t%d.0, t%d.%d -> %s; taken out: %s\n", index,
                 path.against ? "oncoming" : "with the race", path.branch ? "a branch, half the time" : "replaces the old way", number, last + 1,
                 name_of(in), number, number, last, name_of(exit), removed.c_str());
}

void apply_cut(Model &m, const Cut &cut, int index) {
    const Node a = nearest_traffic(m, cut.a[0], cut.a[1]);
    const Node b = a.r >= 0 ? nearest_traffic(m, cut.b[0], cut.b[1], a.r) : Node{};
    if (a.r < 0 || b.r < 0 || a.p == b.p) {
        std::fprintf(stderr, "[traffic] cut %d: its ends are not on one traffic route - left out\n", index);
        return;
    }
    const int i = std::min(a.p, b.p), j = std::max(a.p, b.p);
    const int tail = m.free_number(a.r >= 60);
    if (j + 1 >= static_cast<int>(m.routes[a.r].pts.size()) || tail < 0) {
        m.keep(a.r, 0, i);
        std::fprintf(stderr, "[traffic] cut %d: t%d cut after point %d (a dead end)\n", index, a.r, i);
        return;
    }
    if (i == 0) {
        m.keep(a.r, j, static_cast<int>(m.routes[a.r].pts.size()) - 1);
        std::fprintf(stderr, "[traffic] cut %d: t%d starts at its old point %d now\n", index, a.r, j);
        return;
    }
    m.split(a.r, i, j, tail);
    std::fprintf(stderr, "[traffic] cut %d: t%d.%d..%d taken out (the rest is t%d; both are dead ends there)\n", index, a.r, i + 1, j - 1, tail);
}

// the model back into the game: the file's routes in place (they only lose points), the new ones in the block, linked
// as AddRouteToRightList does; the signposts as a chunk in the block (returned: the game's loader reads it)
std::uint32_t write_model(Model &m, std::uint32_t room) {
    std::uint32_t at = room;
    // every point's sign from the links
    for (auto &[n, r] : m.routes)
        for (Bytes &p : r.pts) p[0x2C] = 0xFF;
    for (std::size_t k = 0; k < m.links.size(); ++k) {
        Link &l = m.links[k];
        m.routes[l.src.r].pts[static_cast<std::size_t>(l.src.p)][0x2C] = static_cast<std::uint8_t>(k);
    }
    for (auto &[n, r] : m.routes) {
        float lo[2] = {1e9f, 1e9f}, hi[2] = {-1e9f, -1e9f};
        for (Bytes &p : r.pts) {
            p[0x6F] = static_cast<std::uint8_t>(n);
            for (int a = 0; a < 2; ++a) lo[a] = std::min(lo[a], f32(p, 4 * a)), hi[a] = std::max(hi[a], f32(p, 4 * a));
        }
        const bool fresh = r.addr == 0;
        if (fresh) {
            r.addr = at;
            at += (kHead + kPoint * static_cast<std::uint32_t>(r.pts.size()) + 15u) & ~15u;
            if (at > room + kBlockSize - 0x10000u) return 0;
        }
        const std::uint32_t base = r.addr;
        if (fresh) {
            for (std::uint32_t k = 0; k < kHead; ++k) ps2::st8(base + k, r.head[k]);
            ps2::st16(base + 0xAu, static_cast<std::uint16_t>(n));
            ps2::st32(base + 0xCu, 1u);
            ps2::st32(base + 0x14u, static_cast<std::uint32_t>(r.pts.size()));
            ps2::st32(base + 0x18u, (ps2::ld32(base + 0x18u) & ~7u) | 1u);  // MemoryImageLoaded, not Reversed, not DontTake
        }
        ps2::st32(base + 0x10u, static_cast<std::uint32_t>(r.pts.size()));
        for (int a = 0; a < 2; ++a)
            ps2::st32(base + 0x418u + 4u * static_cast<std::uint32_t>(a), std::bit_cast<std::uint32_t>(lo[a])),
                ps2::st32(base + 0x420u + 4u * static_cast<std::uint32_t>(a), std::bit_cast<std::uint32_t>(hi[a]));
        for (std::size_t i = 0; i < r.pts.size(); ++i)
            for (std::uint32_t k = 0; k < kPoint; ++k) ps2::st8(base + kHead + static_cast<std::uint32_t>(i) * kPoint + k, r.pts[i][k]);
        if (fresh) {  // TrackRouteManager::AddRouteToRightList, a traffic route
            ps2::st32(kTable + 4u * static_cast<std::uint32_t>(n), base);
            const std::uint32_t prev = ps2::ld32(kTrafficList + 4u);
            ps2::st32(prev, base);
            ps2::st32(kTrafficList + 4u, base);
            ps2::st32(base, kTrafficList);
            ps2::st32(base + 4u, prev);
        }
    }
    const std::uint32_t chunk = (at + 15u) & ~15u;
    ps2::st32(chunk, 0x34122u);
    ps2::st32(chunk + 4u, static_cast<std::uint32_t>(m.links.size()) * kSign);
    for (std::size_t k = 0; k < m.links.size(); ++k) {
        const Link &l = m.links[k];
        const std::uint32_t s = chunk + 8u + static_cast<std::uint32_t>(k) * kSign;
        ps2::st32(s, (static_cast<std::uint32_t>(l.dst.r) & 0xFFu) | static_cast<std::uint32_t>(l.kind & 7) << 8 | static_cast<std::uint32_t>(l.back & 1) << 11 |
                         static_cast<std::uint32_t>(l.flags & 0xF) << 12 | static_cast<std::uint32_t>(l.dst.p) << 16);
        ps2::st32(s + 4u, 0u);
        if (kSign == 12)
            for (std::uint32_t b = 0; b < 4; ++b) ps2::st8(s + 8u + b, l.extra[b]);
    }
    return chunk;
}

bool g_reentry = false;

// LoaderTrackRoutes(bChunk *): at the signposts chunk, the track's traffic<N>.txt built in (the game's loader then reads
// our chunk in place of the file's); the file's routes chunk and every other chunk go on as they are
bool loader(ps2::Cpu &c) {
    const std::uint32_t chunk = c.r[4].w[0];
    if (g_reentry || !chunk || ps2::ld32(chunk) != 0x34122u || !native::modern_mode::on() || !native::modern_memory::limits_on()) return false;
    const int track = current_track();
    const Set set = read(track);
    if (set.empty()) return false;
    const std::uint32_t room = block(c);
    if (!room) return false;
    Model m = read_model(chunk + 8u, ps2::ld32(chunk + 4u) / kSign);
    const std::size_t signs_before = m.links.size();
    for (std::size_t k = 0; k < set.cuts.size(); ++k) apply_cut(m, set.cuts[k], static_cast<int>(k + 1));
    for (std::size_t k = 0; k < set.paths.size(); ++k) apply_path(m, set.paths[k], static_cast<int>(k + 1));
    const int dropped = m.tidy();
    if (m.links.size() >= 0xFF) {
        std::fprintf(stderr, "[traffic] track %d: %zu signposts, over the game's 254: the file's routes kept\n", track, m.links.size());
        return false;
    }
    const std::uint32_t ours = write_model(m, room);
    if (!ours) {
        std::fprintf(stderr, "[traffic] track %d: the new routes do not fit in the room\n", track);
        return false;
    }
    std::fprintf(stderr, "[traffic] track %d: %zu paths, %zu cuts from %s; signposts %zu -> %zu (%d left without a target's sign, dropped)\n", track,
                 set.paths.size(), set.cuts.size(), file_of(track).c_str(), signs_before, m.links.size(), dropped);
    c.r[4].sd[0] = static_cast<std::int32_t>(ours);
    return false;
}

}  // namespace

std::string file_of(int track) { return dir() + "/traffic" + std::to_string(native::new_tracks::layout_of(track)) + ".txt"; }  // (a time-of-day copy: its layout's)

Set read(int track) {
    Set set;
    std::ifstream in(file_of(track));
    std::string line;
    Path *path = nullptr;
    while (std::getline(in, line)) {
        native::exact::Words words(line);
        std::string word;
        if (!(words >> word) || word[0] == '#') continue;
        if (word == "path") {
            set.paths.emplace_back();
            path = &set.paths.back();
            std::string w;
            while (words >> w) {
                if (w == "against") path->against = true;
                if (w == "branch") path->branch = true;
            }
        } else if (word == "p" && path) {
            std::array<float, 3> q{};
            if (words >> q[0] >> q[1] >> q[2]) path->pts.push_back(q);
        } else if (word == "end") {
            path = nullptr;
        } else if (word == "cut") {
            Cut cut;
            if (words >> cut.a[0] >> cut.a[1] >> cut.a[2] >> cut.b[0] >> cut.b[1] >> cut.b[2]) set.cuts.push_back(cut);
        }
    }
    std::erase_if(set.paths, [](const Path &p) { return p.pts.size() < 2; });
    return set;
}

void write(int track, const Set &set) {
    std::filesystem::create_directories(dir());
    if (set.empty() && !std::filesystem::exists(file_of(track))) return;  // (H113: no empty file where there was none)
    std::ofstream out(file_of(track));
    out << "# the track editor's traffic paths (track_editor.cpp TRAFFIC, traffic_paths.cpp builds them in at the track's load):\n"
           "# path with|against [branch] / p x y z ... / end: a traffic route along those points, joined to the routes of its\n"
           "# direction at both ends (the old way between replaced, or a branch taken half the time); cut x y z x y z: the\n"
           "# stretch of a traffic route between the points nearest those two taken out\n";
    for (const Path &p : set.paths) {
        out << "path " << (p.against ? "against" : "with") << (p.branch ? " branch" : "") << '\n';
        for (const auto &q : p.pts) out << "p " << q[0] << ' ' << q[1] << ' ' << q[2] << '\n';
        out << "end\n";
    }
    for (const Cut &c : set.cuts) out << "cut " << c.a[0] << ' ' << c.a[1] << ' ' << c.a[2] << ' ' << c.b[0] << ' ' << c.b[1] << ' ' << c.b[2] << '\n';
}

std::vector<Shown> traffic_routes() {
    std::vector<Shown> out;
    for (int n = 50; n < 70; ++n) {
        const std::uint32_t r = ps2::ld32(kTable + 4u * static_cast<std::uint32_t>(n));
        if (!r || ps2::ld32(r + 0xCu) != 1u) continue;
        Shown s;
        s.number = n, s.against = n >= 60;
        const std::uint32_t np = std::min<std::uint32_t>(ps2::ld32(r + 0x10u), 1024u);
        for (std::uint32_t i = 0; i < np; ++i) {
            const std::uint32_t p = r + kHead + i * kPoint;
            s.pts.push_back({std::bit_cast<float>(ps2::ld32(p)), std::bit_cast<float>(ps2::ld32(p + 4u)), std::bit_cast<float>(ps2::ld32(p + 8u))});
        }
        out.push_back(std::move(s));
    }
    return out;
}

std::vector<Shown> racing_routes() {
    std::vector<Shown> out;
    for (int n = 0; n < 50; ++n) {
        const std::uint32_t r = ps2::ld32(kTable + 4u * static_cast<std::uint32_t>(n));
        if (!r || ps2::ld32(r + 0xCu) != 0u) continue;
        Shown s;
        s.number = n;
        const std::uint32_t np = std::min<std::uint32_t>(ps2::ld32(r + 0x10u), 1024u);
        for (std::uint32_t i = 0; i < np; ++i) {
            const std::uint32_t p = r + kHead + i * kPoint;
            s.pts.push_back({std::bit_cast<float>(ps2::ld32(p)), std::bit_cast<float>(ps2::ld32(p + 4u)), std::bit_cast<float>(ps2::ld32(p + 8u))});
        }
        out.push_back(std::move(s));
    }
    return out;
}

}  // namespace native::traffic_paths

NFS_NATIVE(game::LoaderTrackRoutes_hook, "LoaderTrackRoutes", native::traffic_paths::loader);

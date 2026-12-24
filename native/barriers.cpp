// Track editing, step 1 (the lead, 2026-11-09): Modern mode opens chosen route barriers, so the car drives through to the
// road beyond. NFS_OPEN_BARRIERS="x,y[;x,y...]" (world units, the car's position next to the barrier) names them.
//
// How a route is closed (static reading of the beta, the H72-era research): every route has its own track bundle; its
// barriers (the black tyre walls) are (1) ordinary scenery instances in the bundle's scenery sections and (2) vertical
// wall polygons in the bundle's TheTopologyTree, which is what the car, the camera and the AI collide with. The walls of
// a barrier are a run of consecutive TopologyTreePolygons (0x20 bytes: Type +2 = 17 SOLID_WALL, Flags +3 = 0x12
// VERTICAL | 0x10, ZBase +4, VerticesX / Y / Z [4] s16 at +8 / +0x10 / +0x18, x = VX / 8, y = VY / 8); route 62's four
// barriers are four runs at the end of its table (15606-15643 of 17957, read from the lead's report states). The tree's
// TopologyTreeSquares (0xC bytes: FirstPolygonIndex u16 +8, NumPolygons s16 +0xA) list which polygons a 32 x 32 cell
// holds, through pPolygonIndexTable; nothing finds a polygon any other way.
//
// Here: TopologyTree::Loader (0x00152860, per chunk) runs as the game's; once the tree's squares, polygons and index
// table are all in, each point's nearest wall polygon (within 15 units) and the run around it (the neighbours with the
// same Type, Flags and ZBase) are taken out of every square's list (NumPolygons less, the slice compacted). Their segments
// are kept: the tyre wall pieces on them (the track-barrier section's XS_TRACK_BARRIER models) get the game's hide bit. Original: nothing (the hook returns at once).
// The road beyond must be in the route's bundle: if it is not, the car falls out of the world past the barrier.

#include "exact_parse.hpp"
#include "paths.hpp"
#include "barriers.hpp"
#include "exact_math.hpp"

#include "game/game.hpp"
#include "modern_memory.hpp"
#include "new_tracks.hpp"
#include "modern_mode.hpp"
#include "solid_geometry.hpp"
#include "track_editor.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace native::barriers {

namespace {

constexpr std::uint32_t kLoader = game::TopologyTree_Loader_hook, kLoaderScenery = game::LoaderScenery_hook;
constexpr std::uint32_t kSectionList = game::ScenerySectionHeaderList;
constexpr float kFindRadius = 15.0f, kHideRadius = 3.0f, kEdgeRadius = 15.0f;

struct Point {
    float x, y;
};
struct Segment {
    float x0, y0, x1, y1;
};

std::vector<Segment> g_segments;  // the opened walls
std::size_t g_barrier_segments = 0;  // the first ones: the barriers' own (not the route edge)
std::uint32_t g_patched_index_table = 0;
bool g_reentry = false, g_reentry_scenery = false;

// NFS_OPEN_BARRIERS (any track, for trying), and the race's new track's own (new_tracks.cpp: 67 route 62's ramp, 68 route
// 11's curve)
const std::vector<Point> &env_points() {
    static const std::vector<Point> list = [] {
        std::vector<Point> out;
        const char *e = std::getenv("NFS_OPEN_BARRIERS");
        for (std::string s = e ? e : ""; !s.empty();) {
            const std::size_t end = s.find(';');
            float x = 0, y = 0;
            if (native::exact::scan(s.substr(0, end).c_str(), "%f,%f", &x, &y) == 2) out.push_back({x, y});
            s = end == std::string::npos ? "" : s.substr(end + 1);
        }
        return out;
    }();
    return list;
}

std::vector<Point> points() {
    std::vector<Point> list = env_points();
    float own[8][2];
    for (int k = 0, n = native::new_tracks::barrier_points(own, 8); k < n; ++k) list.push_back({own[k][0], own[k][1]});
    return list;
}

float distance(float px, float py, const Segment &s) {
    const float dx = s.x1 - s.x0, dy = s.y1 - s.y0, len2 = dx * dx + dy * dy;
    float t = len2 > 0 ? ((px - s.x0) * dx + (py - s.y0) * dy) / len2 : 0.0f;
    t = t < 0 ? 0 : (t > 1 ? 1 : t);
    return native::exact::hypot(px - (s.x0 + t * dx), py - (s.y0 + t * dy));
}

// a vertical polygon's foot as a segment (vertices 0 and 2 are its two ends; 1 / 3 the same spots higher or lower)
Segment segment_of(std::uint32_t poly) {
    const auto v = [&](std::uint32_t off, int k) { return static_cast<float>(static_cast<std::int16_t>(ps2::ld16(poly + off + 2u * k))) / 8.0f; };
    return {v(0x08, 0), v(0x10, 0), v(0x08, 2), v(0x10, 2)};
}

bool same_wall(std::uint32_t a, std::uint32_t b) {
    return ps2::ld8(a + 2) == ps2::ld8(b + 2) && ps2::ld8(a + 3) == ps2::ld8(b + 3) && ps2::ld16(a + 4) == ps2::ld16(b + 4);
}

void open(std::uint32_t tree) {
    const std::uint32_t squares = ps2::ld32(tree + 0x08), polys = ps2::ld32(tree + 0x10), index = ps2::ld32(tree + 0x18);
    const std::int32_t num_squares = static_cast<std::int32_t>(ps2::ld32(tree + 0x0C)), num_polys = static_cast<std::int32_t>(ps2::ld32(tree + 0x14));
    if (!squares || !polys || !index || num_polys <= 0 || index == g_patched_index_table) return;
    g_patched_index_table = index;
    g_segments.clear();
    std::vector<bool> drop(static_cast<std::size_t>(num_polys), false);
    for (const Point &p : points()) {
        std::int32_t best = -1;
        float best_d = kFindRadius;
        for (std::int32_t i = 0; i < num_polys; ++i) {
            const std::uint32_t a = polys + static_cast<std::uint32_t>(i) * 0x20u;
            if ((ps2::ld8(a + 3) & 6u) != 2u) continue;  // vertical, not an infinitely high world edge
            const float d = distance(p.x, p.y, segment_of(a));
            if (d < best_d) best_d = d, best = i;
        }
        if (best < 0) {
            // (M-WC, Parkland Curve 2026-12-10) no barrier there: a ROAD POINT - nothing opened, but the modelled roads within
            // road_collision's reach of it get their collision (a road no route drives, without a closure across it)
            g_segments.push_back({p.x, p.y, p.x, p.y});
            std::fprintf(stderr, "[barriers] no wall within %.0f units of %.1f, %.1f: a road point (its roads get collision)\n", static_cast<double>(kFindRadius), static_cast<double>(p.x), static_cast<double>(p.y));
            continue;
        }
        const std::uint32_t at = polys + static_cast<std::uint32_t>(best) * 0x20u;
        std::int32_t lo = best, hi = best;
        while (lo > 0 && same_wall(polys + static_cast<std::uint32_t>(lo - 1) * 0x20u, at)) --lo;
        while (hi + 1 < num_polys && same_wall(polys + static_cast<std::uint32_t>(hi + 1) * 0x20u, at)) ++hi;
        for (std::int32_t i = lo; i <= hi; ++i) {
            drop[static_cast<std::size_t>(i)] = true;
            g_segments.push_back(segment_of(polys + static_cast<std::uint32_t>(i) * 0x20u));
        }
        std::fprintf(stderr, "[barriers] opened the wall at %.1f, %.1f: polygons %d-%d (type %u, %.1f units away)\n", static_cast<double>(p.x),
                     static_cast<double>(p.y), lo, hi, ps2::ld8(at + 2), static_cast<double>(best_d));
    }
    // the route's edge (one long run of infinitely high walls, Flags 0x16, along the whole route) also stands behind each
    // barrier: its polygons lying along an opened barrier (both ends within kEdgeRadius of it) go too, the rest stays
    const std::size_t barrier_segments = g_barrier_segments = g_segments.size();
    int edges = 0;
    for (std::int32_t i = 0; i < num_polys && barrier_segments; ++i) {
        const std::uint32_t a = polys + static_cast<std::uint32_t>(i) * 0x20u;
        if ((ps2::ld8(a + 3) & 6u) != 6u || drop[static_cast<std::size_t>(i)]) continue;
        const Segment e = segment_of(a);
        bool near0 = false, near1 = false;
        for (std::size_t k = 0; k < barrier_segments; ++k) {
            near0 = near0 || distance(e.x0, e.y0, g_segments[k]) < kEdgeRadius;
            near1 = near1 || distance(e.x1, e.y1, g_segments[k]) < kEdgeRadius;
        }
        if (near0 && near1) drop[static_cast<std::size_t>(i)] = true, ++edges;
    }
    if (barrier_segments) std::fprintf(stderr, "[barriers] %d route-edge polygons along them opened too\n", edges);
    if (g_segments.empty()) return;
    std::uint32_t removed = 0;
    for (std::int32_t s = 0; s < num_squares; ++s) {
        const std::uint32_t sq = squares + static_cast<std::uint32_t>(s) * 0xCu;
        const std::uint32_t first = ps2::ld16(sq + 8);
        const std::int32_t n = static_cast<std::int16_t>(ps2::ld16(sq + 0xA));
        std::int32_t kept = 0;
        for (std::int32_t k = 0; k < n; ++k) {
            const std::uint16_t poly = ps2::ld16(index + (first + static_cast<std::uint32_t>(k)) * 2u);
            if (poly < drop.size() && drop[poly]) {
                ++removed;
                continue;
            }
            ps2::st16(index + (first + static_cast<std::uint32_t>(kept)) * 2u, poly);
            ++kept;
        }
        if (kept != n) ps2::st16(sq + 0xA, static_cast<std::uint16_t>(kept));
    }
    std::fprintf(stderr, "[barriers] %u wall entries taken out of the track's collision squares\n", removed);
}

// The tyre walls: scenery instances of the track-barrier section (models XS_TRACK_BARRIER..., a BBW / BFW pair per piece,
// one shown per direction by ExcludeFlags 8 / 4), centred on the wall line (within ~1 unit). They get the game's own hide
// bit, ExcludeFlags 0x10 (every view's cull flags have it; the game hides smashed smokeables the same way), so both the
// game's DrawAScenery and the native one leave them out. Walks ScenerySectionHeaderList (a bTList: next at +0); run after
// the walls are opened and after every scenery section load (a section loaded again comes without the bit).
void hide_scenery() {
    if (!g_barrier_segments) return;
    static const char kPrefix[] = "XS_TRACK_BARRIER";
    int hidden = 0;
    for (std::uint32_t sec = ps2::ld32(kSectionList), guard = 0; sec && sec != kSectionList && guard < 4096; sec = ps2::ld32(sec), ++guard) {
        const std::uint32_t infos = ps2::ld32(sec + 0x14), insts = ps2::ld32(sec + 0x1C);
        const std::int32_t num_infos = static_cast<std::int32_t>(ps2::ld32(sec + 0x18)), num = static_cast<std::int32_t>(ps2::ld32(sec + 0x20));
        if (!infos || !insts || num <= 0 || num > 100000) continue;
        for (std::int32_t k = 0; k < num; ++k) {
            const std::uint32_t inst = insts + static_cast<std::uint32_t>(k) * 0x30u;
            const std::int32_t which = static_cast<std::int16_t>(ps2::ld16(inst + 0x0C));
            if (which < 0 || which >= num_infos) continue;
            const std::uint32_t model = ps2::ld32(infos + static_cast<std::uint32_t>(which) * 0x28u + 0x14u), solid = model ? ps2::ld32(model + 0x0C) : 0;
            if (!solid) continue;
            bool barrier = true;
            for (int c = 0; c < 16 && barrier; ++c) barrier = ps2::ld8(solid + 0x10 + static_cast<std::uint32_t>(c)) == static_cast<std::uint8_t>(kPrefix[c]);
            if (!barrier) continue;
            const float x = std::bit_cast<float>(ps2::ld32(inst + 0x10)), y = std::bit_cast<float>(ps2::ld32(inst + 0x14));
            bool near = false;
            for (std::size_t g = 0; g < g_barrier_segments && !near; ++g) near = distance(x, y, g_segments[g]) < kHideRadius;
            const std::uint16_t flags = ps2::ld16(inst + 0x0E);
            if (!near || (flags & 0x10u)) continue;
            ps2::st16(inst + 0x0E, static_cast<std::uint16_t>(flags | 0x10u));
            ++hidden;
        }
    }
    if (hidden) std::fprintf(stderr, "[barriers] %d tyre wall pieces hidden\n", hidden);
}

#include "road_collision.inc"

// TopologyTree::Loader(TopologyTree*, bChunk*): the game's, then the chosen walls taken out once the tree is complete
bool loader(ps2::Cpu &c) {
    if (g_reentry || points().empty() || !native::modern_mode::on()) return false;
    const std::uint32_t tree = c.r[4].w[0];
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry = true;
        ps2::call(c, kLoader, 32);
        g_reentry = false;
    }
    c.r[31] = ra;
    const ps2::Reg128 result = c.r[2];
    open(tree);
    hide_scenery();
    c.r[2] = result;
    return true;
}

// LoaderScenery(bChunk*): the game's, then the opened barriers' tyre walls hidden again in what it loaded
bool loader_scenery(ps2::Cpu &c) {
    if (g_reentry_scenery || points().empty() || !native::modern_mode::on()) return false;
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry_scenery = true;
        ps2::call(c, kLoaderScenery, 32);
        g_reentry_scenery = false;
    }
    c.r[31] = ra;
    hide_scenery();
    return true;
}

}  // namespace

void reload_track_file() { reload_from_file(); }  // (H78: F7, render_window.cpp)

namespace {
bool g_walls_shown = [] { const char *e = std::getenv("NFS_SHOW_WALLS"); return e && *e == '1'; }();  // (off: the track editor's COLLISION tab shows it; NFS_SHOW_WALLS=1 always)
}
void set_walls_shown(bool on) { g_walls_shown = on; }
bool walls_shown() { return g_walls_shown; }

const std::vector<ShownQuad> &shown_walls() {
    static const std::vector<ShownQuad> none;
    if (!g_walls_shown || !native::modern_mode::on() || !g_generated_for || ps2::ld32(kTree + 0x18) != g_generated_for) return none;
    return g_shown;
}

namespace {
unsigned long long g_display_frames = 0;
}
unsigned long long display_frames() { return g_display_frames; }

// at eDisplayFrame: the roads past the opened barriers get their collision once the race is in (road_collision.inc)
void frame(ps2::Cpu &c) {
    ++g_display_frames;
    // (H111) a stitched track opens no barriers, but the track editor's own collision is built the same way
    if ((points().empty() && !native::new_tracks::racing_stitched_track()) || !native::modern_mode::on()) return;
    build_roads(c);
}

}  // namespace native::barriers

NFS_NATIVE(game::TopologyTree_Loader_hook, "TopologyTree::Loader", native::barriers::loader);
NFS_NATIVE(game::LoaderScenery_hook, "LoaderScenery", native::barriers::loader_scenery);

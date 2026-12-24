// Track editing, step 2 (the lead, 2026-11-10): collision for the modelled roads past opened barriers. No route's bundle
// (nor the beta's) has collision ground there: the road was modelled (surface, footpath, guardrails) but never driven. So
// the collision is made from what is drawn (the lead's idea: the tyres belong on the road texture, its shape in space):
//
// 1. The scenery near the opened barriers (within kRoadRegion), road pieces only: models RD_* (road), TRN_* (footpath) and
//    XW* (guardrails), LOD 0, each solid once per position (the world-space pieces sit in two sections). Their strips are
//    decoded as the renderer does (solid_geometry.cpp decode_solid) and placed in the world as DrawAScenery does
//    (port/scenery.cpp): ExcludeFlags 0x200 = already in world space; else rows of s16 / 2^14 at +0x1C, +0x22, +0x28 and
//    the Position (+0x10), x * row0 + y * row1 + z * row2 + Position.
// 2. By texture (TextureInfo DebugName +0x08): a road model's non-plant textures -> road ground (Type 1; dirt textures or
//    RDDRT models: DIRTROAD, Type 3), SIDEWALK / CURB -> footpath ground
//    (Type 12, the curb's steep faces left out), WALL_*GUARDRAIL* -> walls (Type 17 SOLID_WALL). Ground the route already
//    has (an existing ground polygon under the triangle's centre within 3 units of its height) is left out: only what
//    is missing is added.
// 3. As TopologyTreePolygons the game expects: x / y in eighths, z = ZBase + VZ / 256; ground triangles counter-clockwise
//    from above, v3 = v2, Flags without FOUR_VERTICES, OVERLAPPING (1) set on them and on the route's ground in the same
//    cells (the ramp runs over other roads: GetElevation stops at the first hit without it); walls v0 P bottom, v1 P top,
//    v2 Q top, v3 Q bottom with the road on the left of P -> Q, Flags VERTICAL | FOUR_VERTICES; MaxMinBits the vertex
//    indices of min x / min y / max x / max y (2 bits each, the last on ties); UsedByNeighbourFlag 0, TrackPolygonNumber -1.
// 4. Into TheTopologyTree: its node, square, polygon and index tables copied into the Modern reserve (kReserve + 0x10000,
//    free above the limits' 0x9000) with the new polygons appended, the quadtree grown where a 32 x 32 cell had no square
//    (a node: 4 u16 children, (x >= mid) | 2 (y >= mid), 0 = none; 10 levels from -16384..16384, the last one a square
//    number; a square: its centre floats +0 / +4, FirstPolygonIndex u16 +8, NumPolygons s16 +0xA), each square's index
//    slice rebuilt with its new polygons, and the tree's fields pointed at the copies (the Unloader only zeroes them).
// The route's walls across the new road (infinitely high, or standing at its height) are taken out of the squares; the
// walls wholly below it (a lower road under the ramp) stay, with OVERLAPPING keeping both road levels found.
// Done once per loaded tree, at the first race frame after the barriers opened (the scenery is in by then). Every reader
// of the collision (car, elevation, HasTopology, camera, AI walls) goes through BuildTrackPolygons -> GetSquare /
// GetIntersectingPolygons, so they all see it; the AI's road splines and the minimap do not (no AI on this road yet).

constexpr float kRoadRegion = 450.0f;
constexpr std::uint32_t kTree = game::TheTopologyTree, kInGame = game::InGameFlag;
// (the lead's track 70, 2026-11-22: a stitched route's collision with the editor's edits is 1.2 MB, past the reserve's
// 960 KB room - the edits were then left out) the copy goes into a block of the game's own heap, taken once with bMalloc
// (Modern's heap has ~96 MB more than the game's 32 MB); the reserve's room only when that fails
constexpr std::uint32_t kCopyHeapSize = 3u << 20;
std::uint32_t g_copy_base = native::modern_memory::kReserve + 0x10000u, g_copy_end = native::modern_memory::kReserve + native::modern_memory::kReserveSize;
std::uint32_t g_copy_heap = 0;
#define kCopyBase g_copy_base
#define kCopyEnd g_copy_end
std::uint32_t g_generated_for = 0;  // the index table of the tree last extended (our copy's)
int g_capped = 0, g_stack_rails = 0;
std::vector<ShownQuad> g_shown;  // shown_walls(): the walls made or capped for that tree

struct V3 {
    float x, y, z;
};
struct NewPoly {
    std::uint8_t type, flags;
    V3 v[4];
    bool game = false;  // what a cut left of one of the game's own walls (the editor shows it as the game's)
};
std::vector<bool> g_game_piece;  // per polygon of the extended tree: a game wall's remainder (game_wall_piece)
// a guardrail triangle: its long edge P -> Q (p.z / q.z: the triangle's lowest / highest z) and the rail's bottom and
// top at each end (pb, pt / qb, qt: the rail's slope, so its wall follows it)
struct Rail {
    V3 p, q;
    float pb, pt, qb, qt;
    bool always = false;  // a wall whatever is near (the bridge railings, below)
};

std::string guest_text(std::uint32_t a, int n) {
    std::string s;
    for (int k = 0; k < n; ++k) {
        const char ch = static_cast<char>(ps2::ld8(a + static_cast<std::uint32_t>(k)));
        if (!ch) break;
        s += ch;
    }
    return s;
}
bool starts(const std::string &s, const char *p) { return s.rfind(p, 0) == 0; }

// the existing tree, host copies
struct Tree {
    std::vector<std::uint16_t> nodes;  // 4 per node
    std::vector<std::uint8_t> squares;  // 0xC each
    std::vector<std::uint8_t> polys;    // 0x20 each
    std::vector<std::uint16_t> index;
};

int find_square(const Tree &t, float x, float y) {
    std::uint32_t node = 0;
    float x0 = -16384.0f, y0 = -16384.0f, size = 32768.0f;
    for (int depth = 0; depth < 10; ++depth) {
        const float half = size * 0.5f;
        const int q = (x >= x0 + half ? 1 : 0) | (y >= y0 + half ? 2 : 0);
        const std::uint16_t child = t.nodes[node * 4u + static_cast<std::uint32_t>(q)];
        if (depth == 9) return child;  // a square number (0: the dummy, none)
        if (!child) return 0;
        node = child, size = half;
        if (q & 1) x0 += half;
        if (q & 2) y0 += half;
    }
    return 0;
}

int make_square(Tree &t, float x, float y) {
    std::uint32_t node = 0;
    float x0 = -16384.0f, y0 = -16384.0f, size = 32768.0f;
    for (int depth = 0; depth < 10; ++depth) {
        const float half = size * 0.5f;
        const int q = (x >= x0 + half ? 1 : 0) | (y >= y0 + half ? 2 : 0);
        std::uint16_t &child = t.nodes[node * 4u + static_cast<std::uint32_t>(q)];
        const float cx = x0 + ((q & 1) ? half : 0.0f), cy = y0 + ((q & 2) ? half : 0.0f);
        if (depth == 9) {
            if (!child) {
                child = static_cast<std::uint16_t>(t.squares.size() / 0xC);
                std::uint8_t sq[0xC] = {};
                const float c[2] = {cx + half * 0.5f, cy + half * 0.5f};
                std::memcpy(sq, c, 8);
                t.squares.insert(t.squares.end(), sq, sq + 0xC);
            }
            return child;
        }
        if (!child) {
            child = static_cast<std::uint16_t>(t.nodes.size() / 4);
            t.nodes.insert(t.nodes.end(), 4, 0);
        }
        node = t.nodes[node * 4u + static_cast<std::uint32_t>(q)], size = half, x0 = cx, y0 = cy;
    }
    return 0;
}

V3 poly_vertex(const std::uint8_t *p, int k) {
    std::int16_t zb, vx, vy, vz;
    std::memcpy(&zb, p + 4, 2), std::memcpy(&vx, p + 8 + 2 * k, 2), std::memcpy(&vy, p + 0x10 + 2 * k, 2), std::memcpy(&vz, p + 0x18 + 2 * k, 2);
    float z = static_cast<float>(zb) + static_cast<float>(vz) / 256.0f;
    if (p[3] & 4u) z *= 4.0f;
    return {static_cast<float>(vx) / 8.0f, static_cast<float>(vy) / 8.0f, z};
}

// the height of ground polygon p under (x, y), or NaN outside it (the triangle v0 v1 v2, and v0 v2 v3 for a quad)
float ground_height(const std::uint8_t *p, float x, float y) {
    const int n = (p[3] & 0x10u) ? 4 : 3;
    V3 v[4];
    for (int k = 0; k < n; ++k) v[k] = poly_vertex(p, k);
    for (int t = 0; t + 2 < n; ++t) {
        const V3 &a = v[0], &b = v[t + 1], &c = v[t + 2];
        const float d = (b.y - c.y) * (a.x - c.x) + (c.x - b.x) * (a.y - c.y);
        if (std::fabs(d) < 1e-6f) continue;
        const float l0 = ((b.y - c.y) * (x - c.x) + (c.x - b.x) * (y - c.y)) / d;
        const float l1 = ((c.y - a.y) * (x - c.x) + (a.x - c.x) * (y - c.y)) / d;
        const float l2 = 1.0f - l0 - l1;
        if (l0 >= -0.01f && l1 >= -0.01f && l2 >= -0.01f) return l0 * a.z + l1 * b.z + l2 * c.z;
    }
    return std::nanf("");
}

bool covered(const Tree &t, const V3 &c) {
    const int sq = find_square(t, c.x, c.y);
    if (sq <= 0) return false;
    const std::uint8_t *s = &t.squares[static_cast<std::size_t>(sq) * 0xC];
    std::uint16_t first;
    std::int16_t n;
    std::memcpy(&first, s + 8, 2), std::memcpy(&n, s + 0xA, 2);
    for (int k = 0; k < n; ++k) {
        const std::uint8_t *p = &t.polys[static_cast<std::size_t>(t.index[first + static_cast<std::uint32_t>(k)]) * 0x20];
        if (p[3] & 2u) continue;
        const float h = ground_height(p, c.x, c.y);
        if (!std::isnan(h) && std::fabs(h - c.z) < 3.0f) return true;
    }
    return false;
}

void encode(const NewPoly &np, std::uint8_t *p) {
    std::memset(p, 0, 0x20);
    p[2] = np.type, p[3] = np.flags;
    float zmin = np.v[0].z;
    for (const V3 &v : np.v) zmin = std::min(zmin, v.z);
    const std::int16_t zb = static_cast<std::int16_t>(std::floor(zmin));
    std::memcpy(p + 4, &zb, 2);
    const std::int16_t track = -1;
    std::memcpy(p + 6, &track, 2);
    int mins[2] = {0, 0}, maxs[2] = {0, 0};
    for (int k = 0; k < 4; ++k) {
        const std::int16_t vx = static_cast<std::int16_t>(std::lround(np.v[k].x * 8.0f)), vy = static_cast<std::int16_t>(std::lround(np.v[k].y * 8.0f));
        const std::int16_t vz = static_cast<std::int16_t>(std::lround((np.v[k].z - static_cast<float>(zb)) * 256.0f));
        std::memcpy(p + 8 + 2 * k, &vx, 2), std::memcpy(p + 0x10 + 2 * k, &vy, 2), std::memcpy(p + 0x18 + 2 * k, &vz, 2);
    }
    const auto at = [&](int k, int axis) { std::int16_t v; std::memcpy(&v, p + (axis ? 0x10 : 8) + 2 * k, 2); return v; };
    for (int k = 1; k < 4; ++k)
        for (int axis = 0; axis < 2; ++axis) {
            if (at(k, axis) <= at(mins[axis], axis)) mins[axis] = k;
            if (at(k, axis) >= at(maxs[axis], axis)) maxs[axis] = k;
        }
    p[1] = static_cast<std::uint8_t>(mins[0] | mins[1] << 2 | maxs[0] << 4 | maxs[1] << 6);
}

// H78 step 3: the track editor's file (scripts/track_file.py / blender_track_save.py write it): a track numbered 67 up
// takes its new collision from track_editor/track<N>.track (NFS_TRACK_DIR=<dir> elsewhere; NFS_TRACK_FILE=0: the road
// pieces' guess as before) instead of the scenery: what was drawn in Blender is the collision. Its lines (game units):
//   ground TYPE x y z x y z x y z                       a ground triangle (TerrainType; OVERLAPPING as the guessed ones)
//   wall TYPE pbx pby pbz ptx pty ptz qtx qty qtz qbx qby qbz   a vertical quad P bottom, P top, Q top, Q bottom
//   ceiling x y z x y z x y z                           an upside-down triangle (a tunnel's roof)
// (route / start / finish lines: read later, steps 5-6). The rest of the build is the same: the copy into the reserve,
// the encoding, the route's walls across the new ground taken out / capped. F7 (render_window.cpp) reloads it.
struct FileTrack {
    std::vector<NewPoly> ground, walls, ceilings;
};

std::string track_file_path(int track) {
    const char *dir = std::getenv("NFS_TRACK_DIR");
    return std::string(dir && *dir ? dir : native::paths::data("track_editor")) + "/track" + std::to_string(track) + ".track";
}

bool load_track_file(int track, FileTrack &out) {
    static const bool on = [] { const char *e = std::getenv("NFS_TRACK_FILE"); return !(e && *e == '0'); }();
    if (!on || track < 67) return false;
    const std::string path = track_file_path(track);
    std::FILE *f = std::fopen(path.c_str(), "r");
    if (!f) {
        static int told = 0;
        if (told++ < 2) std::fprintf(stderr, "[track file] %s: none (the road pieces' guess)\n", path.c_str());
        return false;
    }
    char line[512];
    int bad = 0;
    while (std::fgets(line, sizeof line, f)) {
        float v[12];
        int type = 0;
        if (native::exact::scan(line, "ground %d %f %f %f %f %f %f %f %f %f", &type, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8]) == 10) {
            NewPoly g{static_cast<std::uint8_t>(type), 0x01, {{v[0], v[1], v[2]}, {v[3], v[4], v[5]}, {v[6], v[7], v[8]}, {v[6], v[7], v[8]}}};
            const float cross = (g.v[1].x - g.v[0].x) * (g.v[2].y - g.v[0].y) - (g.v[1].y - g.v[0].y) * (g.v[2].x - g.v[0].x);
            if (std::fabs(cross) < 1e-4f) continue;  // (a vertical or empty triangle: not ground)
            if (cross < 0) std::swap(g.v[1], g.v[2]), g.v[3] = g.v[2];  // counter-clockwise from above
            out.ground.push_back(g);
        } else if (native::exact::scan(line, "wall %d %f %f %f %f %f %f %f %f %f %f %f %f", &type, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9],
                               &v[10], &v[11]) == 13) {
            out.walls.push_back({static_cast<std::uint8_t>(type), 0x12, {{v[0], v[1], v[2]}, {v[3], v[4], v[5]}, {v[6], v[7], v[8]}, {v[9], v[10], v[11]}}});
        } else if (native::exact::scan(line, "ceiling %f %f %f %f %f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8]) == 9) {
            NewPoly g{1, 0x09, {{v[0], v[1], v[2]}, {v[3], v[4], v[5]}, {v[6], v[7], v[8]}, {v[6], v[7], v[8]}}};  // OVERLAPPING | UPSIDE_DOWN
            const float cross = (g.v[1].x - g.v[0].x) * (g.v[2].y - g.v[0].y) - (g.v[1].y - g.v[0].y) * (g.v[2].x - g.v[0].x);
            if (cross > 0) std::swap(g.v[1], g.v[2]), g.v[3] = g.v[2];  // clockwise from above (it faces down)
            out.ceilings.push_back(g);
        } else if (line[0] != '#' && line[0] != '\n' && std::strncmp(line, "track", 5) != 0 && std::strncmp(line, "route", 5) != 0 &&
                   std::strncmp(line, "start", 5) != 0 && std::strncmp(line, "finish", 6) != 0) {
            ++bad;
        }
    }
    std::fclose(f);
    std::fprintf(stderr, "[track file] %s: %zu ground, %zu wall, %zu ceiling polygons%s\n", path.c_str(), out.ground.size(), out.walls.size(),
                 out.ceilings.size(), bad ? (" (" + std::to_string(bad) + " lines not understood)").c_str() : "");
    return !out.ground.empty() || !out.walls.empty() || !out.ceilings.empty();
}

// the game's own tree (before our copy), so a reload builds from it again
std::uint32_t g_original[8] = {};
bool g_have_original = false;

void build_roads(ps2::Cpu &c) {
    if (!g_copy_heap && native::modern_mode::on() && native::modern_memory::limits_on() && ps2::ld32(kInGame)) {
        const ps2::Cpu saved = c;
        {
            ps2::NoUnwind hold;
            c.r[4].sd[0] = static_cast<std::int32_t>(kCopyHeapSize), c.r[5].sd[0] = static_cast<std::int32_t>(game::DebugString), c.r[6].sd[0] = 0, c.r[7].sd[0] = 0x10;  // (as new_cars.cpp / gt3_body.cpp call it)
            ps2::call(c, game::bMalloc, 32);
            g_copy_heap = c.r[2].w[0];
        }
        c = saved;
        if (g_copy_heap) {
            g_copy_base = (g_copy_heap + 15u) & ~15u, g_copy_end = g_copy_heap + kCopyHeapSize;
            std::fprintf(stderr, "[roads] the collision copies' room: %u KB of the game's heap at 0x%08X\n", kCopyHeapSize >> 10, g_copy_base);
        } else {
            g_copy_heap = 1;  // (none: the reserve's room, as before)
        }
    }
    const std::uint32_t idx_ptr = ps2::ld32(kTree + 0x18);
    {  // (H105: the first run of the track editor's loop: say once why the roads are not built yet)
        static int told = 0;
        const char *why = !idx_ptr ? "no collision index" : !g_barrier_segments && !native::new_tracks::racing_stitched_track() ? "no opened barriers" : !ps2::ld32(kInGame) ? "not in game yet"
                          : !native::modern_memory::limits_on() ? "the raised limits off" : nullptr;
        if (why && idx_ptr != g_generated_for && told < 3 && ps2::ld32(game::TheRaceParameters) >= 67) {
            ++told;
            std::fprintf(stderr, "[track file] track %d: roads not built yet (%s)\n", static_cast<int>(ps2::ld32(game::TheRaceParameters)), why);
        }
    }
    // (H111) a stitched track (new_tracks.cpp: its own route file) has no opened barriers, but the track editor's walls,
    // cuts and barriers go into its collision the same way
    if (!idx_ptr || idx_ptr == g_generated_for || (!g_barrier_segments && !native::new_tracks::racing_stitched_track()) || !ps2::ld32(kInGame)) return;
    if (!native::modern_memory::limits_on()) return;  // the reserve exists only with the raised limits (128 MB)
    g_generated_for = idx_ptr;
    if (idx_ptr < kCopyBase || idx_ptr >= kCopyEnd) {  // the game's own tree: kept for a reload (F7)
        for (int k = 0; k < 8; ++k) g_original[k] = ps2::ld32(kTree + 4u * static_cast<std::uint32_t>(k));
        g_have_original = true;
    }
    FileTrack file;
    const bool from_file = load_track_file(static_cast<std::int32_t>(ps2::ld32(game::TheRaceParameters)), file);  // TrackNumber
    g_stack_rails = 0;
    Tree t;
    const std::uint32_t nodes_at = ps2::ld32(kTree + 0), squares_at = ps2::ld32(kTree + 8), polys_at = ps2::ld32(kTree + 0x10);
    const std::uint32_t num_nodes = ps2::ld32(kTree + 4), num_squares = ps2::ld32(kTree + 0xC), num_polys = ps2::ld32(kTree + 0x14), num_index = ps2::ld32(kTree + 0x1C);
    if (!nodes_at || !squares_at || !polys_at || num_nodes > 60000 || num_squares > 60000 || num_polys > 60000 || num_index > 65535) return;
    t.nodes.resize(num_nodes * 4u), t.squares.resize(num_squares * 0xCu), t.polys.resize(num_polys * 0x20u), t.index.resize(num_index);
    for (std::uint32_t k = 0; k < t.nodes.size(); ++k) t.nodes[k] = ps2::ld16(nodes_at + 2 * k);
    for (std::uint32_t k = 0; k < t.squares.size(); ++k) t.squares[k] = ps2::ld8(squares_at + k);
    for (std::uint32_t k = 0; k < t.polys.size(); ++k) t.polys[k] = ps2::ld8(polys_at + k);
    for (std::uint32_t k = 0; k < num_index; ++k) t.index[k] = ps2::ld16(idx_ptr + 2 * k);
    // TrackPolygonNumber (+6) is the game's runtime slot: AssignTrackPolygon writes it when a polygon gets a TrackPolygon
    // and treats any value >= 0 as "has one". At the first race frame the polygons around the car already had slots; the
    // copy kept them while the game freed and reused those slots for other polygons (it clears the number in the polygon
    // the TrackPolygon points at: the original table), so the copy's polygons named someone else's TrackPolygon and the
    // car fell through the route's road (the lead's car trace, 2026-11-10: polygon 8820). Every copied polygon: none.
    for (std::uint32_t k = 0; k < num_polys; ++k) t.polys[k * 0x20u + 6] = 0xFF, t.polys[k * 0x20u + 7] = 0xFF;

    // 1-2: the road pieces' triangles near the opened barriers
    std::vector<NewPoly> ground, walls;
    std::vector<Rail> rails;  // the guardrail triangles
    std::vector<std::pair<std::uint32_t, std::uint64_t>> seen;
    int pieces = 0;
    for (std::uint32_t sec = from_file ? 0u : ps2::ld32(kSectionList), guard = 0; sec && sec != kSectionList && guard < 4096; sec = ps2::ld32(sec), ++guard) {
        const std::uint32_t infos = ps2::ld32(sec + 0x14), insts = ps2::ld32(sec + 0x1C);
        const std::int32_t num_infos = static_cast<std::int32_t>(ps2::ld32(sec + 0x18)), num = static_cast<std::int32_t>(ps2::ld32(sec + 0x20));
        if (!infos || !insts || num <= 0 || num > 100000) continue;
        for (std::int32_t k = 0; k < num; ++k) {
            const std::uint32_t inst = insts + static_cast<std::uint32_t>(k) * 0x30u;
            const std::int32_t which = static_cast<std::int16_t>(ps2::ld16(inst + 0x0C));
            if (which < 0 || which >= num_infos) continue;
            const std::uint32_t model = ps2::ld32(infos + static_cast<std::uint32_t>(which) * 0x28u + 0x14u), solid = model ? ps2::ld32(model + 0x0C) : 0;
            if (!solid) continue;
            const std::string name = guest_text(solid + 0x10, 24);
            const bool road = starts(name, "RD_") || starts(name, "RDDRT"), path = starts(name, "TRN_"), rail = starts(name, "XW");
            if (!road && !path && !rail) continue;
            // near an opened barrier? (the instance's box: s16 world units at +0 / +6)
            const float bx0 = static_cast<std::int16_t>(ps2::ld16(inst + 0)), by0 = static_cast<std::int16_t>(ps2::ld16(inst + 2));
            const float bx1 = static_cast<std::int16_t>(ps2::ld16(inst + 6)), by1 = static_cast<std::int16_t>(ps2::ld16(inst + 8));
            const float cx = (bx0 + bx1) * 0.5f, cy = (by0 + by1) * 0.5f, reach = kRoadRegion + native::exact::hypot(bx1 - bx0, by1 - by0) * 0.5f;
            bool near = false;
            for (std::size_t g = 0; g < g_barrier_segments && !near; ++g) near = distance(cx, cy, g_segments[g]) < reach;
            if (!near) continue;
            const std::uint16_t excl = ps2::ld16(inst + 0x0E);
            const std::uint64_t where = static_cast<std::uint64_t>(ps2::ld32(inst + 0x10)) | static_cast<std::uint64_t>(ps2::ld32(inst + 0x14)) << 32;
            if (std::find(seen.begin(), seen.end(), std::make_pair(solid, where)) != seen.end()) continue;
            seen.emplace_back(solid, where);
            float m[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, pos[3] = {0, 0, 0};
            if (!(excl & 0x200u)) {
                for (int r = 0; r < 3; ++r)
                    for (int col = 0; col < 3; ++col)
                        m[r][col] = static_cast<float>(static_cast<std::int16_t>(ps2::ld16(inst + 0x1Cu + 6u * static_cast<std::uint32_t>(r) + 2u * static_cast<std::uint32_t>(col)))) / 16384.0f;
                for (int col = 0; col < 3; ++col) pos[col] = std::bit_cast<float>(ps2::ld32(inst + 0x10u + 4u * static_cast<std::uint32_t>(col)));
            }
            // the bridge railing (XW_1WALLBRIDGEGRN1M_8M_, 1 high and 8 long from its Position along its row 0): its texture
            // is not a guardrail's, so each piece is one rail here (the lead, 2026-11-10: the railing between the pillars
            // under the overhead road had no wall)
            if (starts(name, "XW_1WALLBRIDGE") && !(excl & 0x200u)) {
                const V3 a{pos[0], pos[1], pos[2]}, b{pos[0] + 8.0f * m[0][0], pos[1] + 8.0f * m[0][1], pos[2] + 8.0f * m[0][2]};
                bool close = false;
                for (std::size_t g = 0; g < g_barrier_segments && !close; ++g) close = distance((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f, g_segments[g]) < kRoadRegion;
                if (close) {
                    Rail r{V3{a.x, a.y, std::min(a.z, b.z)}, V3{b.x, b.y, std::max(a.z, b.z) + 1.0f}, a.z, a.z + 1.0f, b.z, b.z + 1.0f};
                    r.always = true;
                    rails.push_back(r);
                }
                continue;
            }
            const SolidMesh mesh = decode_solid(guest::eSolid{solid});
            ++pieces;
            for (const StripMesh &strip : mesh.strips) {
                const std::string tex = strip.texture_info ? guest_text(strip.texture_info + 0x08, 24) : std::string();
                // a road model's surface: every texture but the plants (the island's ROAD* / SHLD*, Parkland's T_ROAD*,
                // T_RD2RD, T_DIRTRD*, ST_ROAD, TUNNELROADMAIN; the lead's map 2026-11-10); dirt textures make dirt road
                const bool plant = starts(tex, "W_") || tex.find("GRASS") != std::string::npos || tex.find("MULCH") != std::string::npos ||
                                   tex.find("BUSH") != std::string::npos || tex.find("LEAVES") != std::string::npos;
                const bool is_road = road && !tex.empty() && !plant, is_path = tex == "SIDEWALK" || tex == "CURB";
                // (the lead 2026-12-10, Parkland Curve: "the road/shoulder have no collision", the car fell off the verge) the
                // grass on road and terrain pieces as the game's GRASS_SHOULDER ground (TerrainType 22); bushes, leaves and
                // mulch stay out (scenery, not ground)
                const bool is_grass = (road || path) && tex.find("GRASS") != std::string::npos;
                const bool is_dirt = is_road && (tex.find("DIRT") != std::string::npos || starts(name, "RDDRT"));
                const bool is_rail = tex.find("GUARDRAIL") != std::string::npos;
                if (!is_road && !is_path && !is_rail && !is_grass) continue;
                const auto world = [&](const Vertex &v) {
                    return V3{v.x * m[0][0] + v.y * m[1][0] + v.z * m[2][0] + pos[0], v.x * m[0][1] + v.y * m[1][1] + v.z * m[2][1] + pos[1],
                              v.x * m[0][2] + v.y * m[1][2] + v.z * m[2][2] + pos[2]};
                };
                for (std::size_t i = 0; i + 2 < strip.indices.size(); i += 3) {
                    V3 a = world(strip.vertices[strip.indices[i]]), b = world(strip.vertices[strip.indices[i + 1]]), c = world(strip.vertices[strip.indices[i + 2]]);
                    const V3 mid{(a.x + b.x + c.x) / 3, (a.y + b.y + c.y) / 3, (a.z + b.z + c.z) / 3};
                    bool close = false;
                    for (std::size_t g = 0; g < g_barrier_segments && !close; ++g) close = distance(mid.x, mid.y, g_segments[g]) < kRoadRegion;
                    if (!close) continue;
                    if (is_rail) {
                        const V3 *v[3] = {&a, &b, &c};
                        float best = 0;
                        int i0 = 0, i1 = 1;
                        for (int p = 0; p < 3; ++p)
                            for (int q = p + 1; q < 3; ++q) {
                                const float d = native::exact::hypot(v[p]->x - v[q]->x, v[p]->y - v[q]->y);
                                if (d > best) best = d, i0 = p, i1 = q;
                            }
                        if (best < 0.5f) continue;
                        const float zlo = std::min({a.z, b.z, c.z}), zhi = std::max({a.z, b.z, c.z});
                        // a rail quad's half: the third vertex stands over / under one end (the rail's height there);
                        // the other end's vertex is then the opposite one of its pair (the long edge is the diagonal)
                        const V3 &e0 = *v[i0], &e1 = *v[i1], &third = *v[3 - i0 - i1];
                        Rail r{V3{e0.x, e0.y, zlo}, V3{e1.x, e1.y, zhi}, zlo, zhi, zlo, zhi};
                        const auto pair_at = [&](const V3 &e, const V3 &o, float &eb, float &et, float &ob, float &ot) {
                            const float h = std::fabs(third.z - e.z);
                            eb = std::min(e.z, third.z), et = std::max(e.z, third.z);
                            if (e.z < third.z) ot = o.z, ob = o.z - h;  // e's bottom on the diagonal: o is a top
                            else ob = o.z, ot = o.z + h;
                        };
                        if (native::exact::hypot(third.x - e0.x, third.y - e0.y) < 0.3f) pair_at(e0, e1, r.pb, r.pt, r.qb, r.qt);
                        else if (native::exact::hypot(third.x - e1.x, third.y - e1.y) < 0.3f) pair_at(e1, e0, r.qb, r.qt, r.pb, r.pt);
                        rails.push_back(r);
                        continue;
                    }
                    // ground: not steep (the curb's faces), not where the route has ground already
                    const float ux = b.x - a.x, uy = b.y - a.y, uz = b.z - a.z, vx = c.x - a.x, vy = c.y - a.y, vz = c.z - a.z;
                    const float nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
                    const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
                    if (len < 1e-4f || std::fabs(nz) < 0.6f * len) continue;
                    if (covered(t, mid)) continue;
                    if (nz < 0) std::swap(b, c);  // counter-clockwise from above
                    ground.push_back({static_cast<std::uint8_t>(is_road ? (is_dirt ? 3 : 1) : is_grass ? 22 : 12), 0x01, {a, b, c, c}});  // ROAD / DIRTROAD / GRASS_SHOULDER / SIDEWALK
                }
            }
        }
    }
    // the guardrails as walls, the road on their left (from P to Q seen from above); only the rails of the new ground
    // (within kRailReach of it: the route's own rails have their walls already), each rail once (the XW and XWU models of a
    // rail are the same triangles)
    constexpr float kRailReach = 8.0f;
    // a rail's wall reaches kRailAbove over the rail's top (a car is not lifted over it), but stays kAboveMargin under any
    // road or ceiling over it (the lead, 2026-11-10: the walls must not reach into the road above)
    constexpr float kRailAbove = 3.0f, kAboveMargin = 1.5f;
    std::vector<std::array<std::int32_t, 4>> rail_keys;
    std::vector<Rail> spare_rails, unused_rails;
    // a rail's wall from P to Q (flip: Q to P, the road on its left), following the rail: kRailBelow under its bottom,
    // kRailAbove over its top at each end
    constexpr float kRailBelow = 4.0f;
    const auto rail_wall = [&](const Rail &r, bool flip) {
        V3 p{r.p.x, r.p.y, 0}, q{r.q.x, r.q.y, 0};
        float pb = r.pb, pt = r.pt, qb = r.qb, qt = r.qt;
        if (flip) std::swap(p, q), std::swap(pb, qb), std::swap(pt, qt);
        return NewPoly{17, 0x12, {{p.x, p.y, pb - kRailBelow}, {p.x, p.y, pt + kRailAbove}, {q.x, q.y, qt + kRailAbove}, {q.x, q.y, qb - kRailBelow}}};
    };  // the route's own rails (away from the new ground): see the capped edges below
    for (const Rail &rail : rails) {
        const V3 &p0 = rail.p, &q0 = rail.q;
        V3 p = p0, q = q0;
        const float mx = (p.x + q.x) * 0.5f, my = (p.y + q.y) * 0.5f;
        float best = 1e30f, sx = 0, sy = 0;
        const float mz = (p0.z + q0.z) * 0.5f;
        for (const NewPoly &g : ground) {
            const float gz = (g.v[0].z + g.v[1].z + g.v[2].z) / 3;
            if (std::fabs(gz - mz) > 4.0f) continue;  // the new ground at the rail's own level (not a road below it)
            const float gx = (g.v[0].x + g.v[1].x + g.v[2].x) / 3, gy = (g.v[0].y + g.v[1].y + g.v[2].y) / 3, d = native::exact::hypot(gx - mx, gy - my);
            if (d < best) best = d, sx = gx, sy = gy;
        }
        if (native::exact::hypot(q.x - p.x, q.y - p.y) < 1.0f) continue;  // (no walls shorter than a unit)
        if (best > kRailReach) {
            spare_rails.push_back(rail);
            continue;
        }
        std::array<std::int32_t, 4> key{static_cast<std::int32_t>(std::lround(p.x * 4)), static_cast<std::int32_t>(std::lround(p.y * 4)),
                                        static_cast<std::int32_t>(std::lround(q.x * 4)), static_cast<std::int32_t>(std::lround(q.y * 4))};
        if (key[0] > key[2] || (key[0] == key[2] && key[1] > key[3])) std::swap(key[0], key[2]), std::swap(key[1], key[3]);
        if (std::find(rail_keys.begin(), rail_keys.end(), key) != rail_keys.end()) continue;
        rail_keys.push_back(key);
        walls.push_back(rail_wall(rail, (q.x - p.x) * (sy - p.y) - (q.y - p.y) * (sx - p.x) < 0));
    }
    if (from_file) {  // H78: the file's polygons (walls: the road on the left of P -> Q; else turned round)
        ground = file.ground;
        const auto on_ground = [&](float x, float y, float zlo, float zhi) {
            for (const NewPoly &g : ground) {  // the file's ground
                const float d = (g.v[1].y - g.v[2].y) * (g.v[0].x - g.v[2].x) + (g.v[2].x - g.v[1].x) * (g.v[0].y - g.v[2].y);
                if (std::fabs(d) < 1e-6f) continue;
                const float l0 = ((g.v[1].y - g.v[2].y) * (x - g.v[2].x) + (g.v[2].x - g.v[1].x) * (y - g.v[2].y)) / d;
                const float l1 = ((g.v[2].y - g.v[0].y) * (x - g.v[2].x) + (g.v[0].x - g.v[2].x) * (y - g.v[2].y)) / d;
                if (l0 >= 0 && l1 >= 0 && l0 + l1 <= 1) {
                    const float z = l0 * g.v[0].z + l1 * g.v[1].z + (1 - l0 - l1) * g.v[2].z;
                    if (z > zlo - 1 && z < zhi) return true;
                }
            }
            const int sq = find_square(t, x, y);  // or the route's
            if (sq <= 0) return false;
            const std::uint8_t *s = &t.squares[static_cast<std::size_t>(sq) * 0xC];
            std::uint16_t first;
            std::int16_t n;
            std::memcpy(&first, s + 8, 2), std::memcpy(&n, s + 0xA, 2);
            for (int k = 0; k < n; ++k) {
                const std::uint8_t *p = &t.polys[static_cast<std::size_t>(t.index[first + static_cast<std::uint32_t>(k)]) * 0x20];
                if (p[3] & 0xAu) continue;
                const float h = ground_height(p, x, y);
                if (!std::isnan(h) && h > zlo - 1 && h < zhi) return true;
            }
            return false;
        };
        int turned = 0;
        for (NewPoly w : file.walls) {
            const float len = native::exact::hypot(w.v[3].x - w.v[0].x, w.v[3].y - w.v[0].y);
            if (len < 0.01f) continue;
            const float lx = -(w.v[3].y - w.v[0].y) / len * 1.5f, ly = (w.v[3].x - w.v[0].x) / len * 1.5f;
            const float mx = (w.v[0].x + w.v[3].x) * 0.5f, my = (w.v[0].y + w.v[3].y) * 0.5f, zlo = std::min(w.v[0].z, w.v[3].z), zhi = std::max(w.v[1].z, w.v[2].z);
            if (!on_ground(mx + lx, my + ly, zlo, zhi) && on_ground(mx - lx, my - ly, zlo, zhi)) {
                std::swap(w.v[0], w.v[3]), std::swap(w.v[1], w.v[2]);
                ++turned;
            }
            walls.push_back(w);
        }
        std::fprintf(stderr, "[track file] used: %zu ground, %zu walls (%d turned to face their road), %zu ceilings\n", ground.size(), file.walls.size(),
                     turned, file.ceilings.size());
    }
    if (ground.empty() && !from_file && !native::new_tracks::racing_stitched_track()) {  // (H111: a stitched track has no guessed road; its editor edits still go in)
        std::fprintf(stderr, "[roads] no road without collision found near the opened barriers (%d road pieces looked at)\n", pieces);
        return;
    }

    // the route's walls across the new road (the lead: a layered road): a wall whose foot line crosses a new ground
    // triangle's edge and which stands at that triangle's height (infinitely high, or reaching above it while its
    // bottom is under it) would cut the new road; it goes. Walls wholly under the new road (the lower road's) stay.
    std::vector<bool> cut(t.polys.size() / 0x20, false);
    int cuts = 0;
    // (the lead 2026-12-11, Palm City Street: "reset to how the original game was" - its fences' walls went) a track
    // whose own collision is authoritative (new_tracks keeps_route_walls): the route's walls are neither capped nor taken
    // out, only ground and railing walls are added where it has none
    const bool keep_route_walls = native::new_tracks::keeps_route_walls(static_cast<std::int32_t>(ps2::ld32(game::TheRaceParameters)));
    std::vector<NewPoly> capped_walls;  // (for shown_walls; capped_index: their polygon numbers)
    std::vector<std::uint32_t> capped_index;
    {
        std::vector<std::vector<std::uint32_t>> cells;  // new ground by 32-unit cell, a small hash
        constexpr std::uint32_t kCells = 4096;
        cells.resize(kCells);
        const auto cell = [](float x, float y) {
            const std::uint32_t cx = static_cast<std::uint32_t>(static_cast<std::int32_t>(std::floor(x / 32.0f))), cy = static_cast<std::uint32_t>(static_cast<std::int32_t>(std::floor(y / 32.0f)));
            return (cx * 73856093u ^ cy * 19349663u) % kCells;
        };
        for (std::uint32_t g = 0; g < ground.size(); ++g)
            for (int k = 0; k < 4; ++k) {  // its corners' cells and its centre's
                const NewPoly &tri = ground[g];
                const float x = k < 3 ? tri.v[k].x : (tri.v[0].x + tri.v[1].x + tri.v[2].x) / 3, y = k < 3 ? tri.v[k].y : (tri.v[0].y + tri.v[1].y + tri.v[2].y) / 3;
                std::vector<std::uint32_t> &c = cells[cell(x, y)];
                if (std::find(c.begin(), c.end(), g) == c.end()) c.push_back(g);
            }
        const auto side = [](const V3 &p, const V3 &q, const V3 &r) { return (q.x - p.x) * (r.y - p.y) - (q.y - p.y) * (r.x - p.x); };
        // The route's infinitely high edges near the new ground are capped (the lead, 2026-11-10: "cut them off below the
        // overhead road"): an edge fences the road on its left (its drivable side); the route's ground there gives its
        // level L, and the edge becomes a finite wall from L - 2 to L + 6, so roads above and below it are free. An edge
        // without route ground on its left stays as it was.
        const auto route_level = [&](float x, float y, float &level) {
            const int sq = find_square(t, x, y);
            if (sq <= 0) return false;
            const std::uint8_t *s = &t.squares[static_cast<std::size_t>(sq) * 0xC];
            std::uint16_t first;
            std::int16_t n;
            std::memcpy(&first, s + 8, 2), std::memcpy(&n, s + 0xA, 2);
            bool found = false;
            for (int k = 0; k < n; ++k) {
                const std::uint16_t poly = t.index[first + static_cast<std::uint32_t>(k)];
                const std::uint8_t *p = &t.polys[static_cast<std::size_t>(poly) * 0x20];
                if (poly >= num_polys || (p[3] & 0xAu)) continue;  // the route's ground only (not walls, not ceilings)
                const float h = ground_height(p, x, y);
                if (!std::isnan(h) && (!found || h > level)) level = h, found = true;
            }
            return found;
        };
        int capped = 0;
        std::vector<bool> edge(cut.size(), false);  // the capped route edges (the border rule below applies to them too)
        for (std::uint32_t i = 0; i < num_polys && !keep_route_walls; ++i) {
            std::uint8_t *p = &t.polys[i * 0x20u];
            if ((p[3] & 6u) != 6u) continue;
            const V3 a = poly_vertex(p, 0), b = poly_vertex(p, 2);
            const float mx = (a.x + b.x) * 0.5f, my = (a.y + b.y) * 0.5f;
            bool near_new = false;
            for (const std::uint32_t c : {cell(a.x, a.y), cell(b.x, b.y), cell(mx, my)}) near_new = near_new || !cells[c].empty();
            if (!near_new) continue;
            const float len = native::exact::hypot(b.x - a.x, b.y - a.y);
            if (len < 0.01f) continue;
            const float lx = -(b.y - a.y) / len, ly = (b.x - a.x) / len;  // the left of a -> b
            float level = 0;
            if (!route_level(mx + lx * 1.5f, my + ly * 1.5f, level)) continue;
            NewPoly w{p[2], static_cast<std::uint8_t>((p[3] & ~4u) | 0x12u), {{a.x, a.y, level - 2.0f}, {a.x, a.y, level + 6.0f}, {b.x, b.y, level + 6.0f}, {b.x, b.y, level - 2.0f}}};
            std::uint8_t raw[0x20];
            encode(w, raw);
            // (raw's TrackPolygonNumber stays encode's -1, as every copied polygon's)
            std::memcpy(p, raw, 0x20);
            capped_walls.push_back(w), capped_index.push_back(i);
            edge[i] = true;
            ++capped;
        }
        g_capped = capped;
        // The route's rails along a capped edge whose level it no longer fences (stacked roads: the edge under the
        // overhead road was capped at the upper road, the lower road's railing by the pillar had no wall left: the lead's
        // run 2026-11-10, the car climbed it): a wall along the visible railing, at its own height, facing as the edge.
        for (const Rail &rail : spare_rails) {
            const V3 &p0 = rail.p, &q0 = rail.q;
            const float mx = (p0.x + q0.x) * 0.5f, my = (p0.y + q0.y) * 0.5f, mz = (p0.z + q0.z) * 0.5f;
            const NewPoly *along = nullptr;
            bool near_edge = false;
            for (const NewPoly &w : capped_walls) {
                const float dist = distance(mx, my, Segment{w.v[0].x, w.v[0].y, w.v[3].x, w.v[3].y});
                near_edge = near_edge || dist < 10.0f;
                if (dist < 6.0f && mz > w.v[0].z - 12.0f) {  // (each railing its own wall: the lead's run 2026-11-10, yellow ones)
                    along = &w;
                    break;
                }
            }
            bool by_barrier = false;  // the lead, 2026-11-10: every guardrail by the new road a wall (the footpath by barrier A)
            for (std::size_t g = 0; g < g_barrier_segments && !by_barrier; ++g) by_barrier = distance(mx, my, g_segments[g]) < 40.0f;
            // (the lead, 2026-11-10: the yellow ones, railings within 10 units of a capped edge, are walls too)
            if (!along && !by_barrier && !near_edge && !rail.always) continue;
            std::array<std::int32_t, 4> key{static_cast<std::int32_t>(std::lround(p0.x * 4)), static_cast<std::int32_t>(std::lround(p0.y * 4)),
                                            static_cast<std::int32_t>(std::lround(q0.x * 4)), static_cast<std::int32_t>(std::lround(q0.y * 4))};
            if (key[0] > key[2] || (key[0] == key[2] && key[1] > key[3])) std::swap(key[0], key[2]), std::swap(key[1], key[3]);
            if (std::find(rail_keys.begin(), rail_keys.end(), key) != rail_keys.end()) continue;
            rail_keys.push_back(key);
            const V3 p = p0, q = q0;
            bool flip;
            if (along) {
                const float ex = along->v[3].x - along->v[0].x, ey = along->v[3].y - along->v[0].y;
                flip = (q.x - p.x) * ex + (q.y - p.y) * ey < 0;  // the edge's direction: the road on the left
            } else {  // the road on the left: the side with the route's ground at the rail's level
                const float len = native::exact::hypot(q.x - p.x, q.y - p.y), lx = -(q.y - p.y) / len, ly = (q.x - p.x) / len;
                float level = 0;
                flip = !(route_level(mx + lx * 2.0f, my + ly * 2.0f, level) && std::fabs(level - mz) < 4.0f);
            }
            walls.push_back(rail_wall(rail, flip));
            ++g_stack_rails;
        }
        // every new wall's top under what is over it (a road, a ceiling), kAboveMargin clear
        const auto over = [&](float x, float y, float z) {  // the lowest surface above z at (x, y), or 1e30
            float best = 1e30f;
            if (const int sq = find_square(t, x, y); sq > 0 && static_cast<std::uint32_t>(sq) < num_squares) {
                const std::uint8_t *s = &t.squares[static_cast<std::size_t>(sq) * 0xC];
                std::uint16_t first;
                std::int16_t n;
                std::memcpy(&first, s + 8, 2), std::memcpy(&n, s + 0xA, 2);
                for (int k = 0; k < n; ++k) {
                    const std::uint16_t poly = t.index[first + static_cast<std::uint32_t>(k)];
                    const std::uint8_t *p = &t.polys[static_cast<std::size_t>(poly) * 0x20];
                    if (poly >= num_polys || (p[3] & 2u)) continue;
                    const float h = ground_height(p, x, y);
                    if (!std::isnan(h) && h > z && h < best) best = h;
                }
            }
            const V3 f{x, y, 0};
            for (const std::uint32_t g : cells[cell(x, y)]) {
                const NewPoly &tri = ground[g];
                const float s0 = side(tri.v[0], tri.v[1], f), s1 = side(tri.v[1], tri.v[2], f), s2 = side(tri.v[2], tri.v[0], f);
                if (!((s0 >= 0 && s1 >= 0 && s2 >= 0) || (s0 <= 0 && s1 <= 0 && s2 <= 0))) continue;
                const float h = std::min({tri.v[0].z, tri.v[1].z, tri.v[2].z});
                if (h > z && h < best) best = h;
            }
            return best;
        };
        for (NewPoly &w : walls)
            for (const int k : {1, 2}) {  // each end's top (v1 over P, v2 over Q)
                if (from_file) break;  // (H78: a drawn wall keeps its drawn height)
                const float rail_top = w.v[k].z - kRailAbove;
                float top = w.v[k].z;
                for (const float u : {0.0f, 0.5f}) {  // at the end and halfway in
                    const V3 &e = w.v[k], &o = w.v[k == 1 ? 2 : 1];
                    top = std::min(top, over(e.x + (o.x - e.x) * u, e.y + (o.y - e.y) * u, rail_top + 0.5f) - kAboveMargin);
                }
                w.v[k].z = std::max(top, rail_top);  // (never under the rail itself)
            }
        for (std::uint32_t i = 0; i < cut.size() && !keep_route_walls; ++i) {
            const std::uint8_t *p = &t.polys[i * 0x20u];
            if (!(p[3] & 2u)) continue;
            const V3 a = poly_vertex(p, 0), b = poly_vertex(p, 2);
            float bottom = a.z, top = a.z;
            for (int k = 0; k < 4; ++k) bottom = std::min(bottom, poly_vertex(p, k).z), top = std::max(top, poly_vertex(p, k).z);
            const bool infinite = (p[3] & 4u) != 0;
            const std::uint32_t c0 = cell(a.x, a.y), c1 = cell(b.x, b.y), c2 = cell((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
            for (const std::uint32_t c : {c0, c1, c2}) {
                for (const std::uint32_t g : cells[c]) {
                    const NewPoly &tri = ground[g];
                    // only the new road cuts the route's walls, not a footpath: the regular route's footpaths have no
                    // ground (their curb is the route's wall) and are made here too when near (the lead's run 2026-11-10:
                    // the stone wall's edge by the regular road went)
                    if (tri.type == 12) continue;
                    const float z = (tri.v[0].z + tri.v[1].z + tri.v[2].z) / 3.0f;
                    if (!infinite && !(bottom < z + 0.5f && top > z + 0.3f)) continue;
                    bool crosses = false;
                    for (int k = 0; k < 3 && !crosses; ++k) {
                        const V3 &e0 = tri.v[k], &e1 = tri.v[(k + 1) % 3];
                        crosses = side(a, b, e0) * side(a, b, e1) < 0 && side(e0, e1, a) * side(e0, e1, b) < 0;
                    }
                    // or standing on it: a point of the wall's foot inside the triangle (the lead's run 2026-11-10: the
                    // joining road's walls stood inside the ramp's triangles, crossing none of their edges)
                    for (int k = 0; k <= 8 && !crosses; ++k) {
                        const V3 f{a.x + (b.x - a.x) * static_cast<float>(k) / 8.0f, a.y + (b.y - a.y) * static_cast<float>(k) / 8.0f, 0};
                        const float s0 = side(tri.v[0], tri.v[1], f), s1 = side(tri.v[1], tri.v[2], f), s2 = side(tri.v[2], tri.v[0], f);
                        crosses = (s0 > 0.05f && s1 > 0.05f && s2 > 0.05f) || (s0 < -0.05f && s1 < -0.05f && s2 < -0.05f);
                        // an infinitely high route edge along the new road's border (the route's own footpath on one
                        // side, the new road on the other: the lead's run 2026-11-10 north of barrier B): within 2 units
                        for (int e = 0; e < 3 && (infinite || edge[i]) && !crosses; ++e)
                            crosses = distance(f.x, f.y, Segment{tri.v[e].x, tri.v[e].y, tri.v[(e + 1) % 3].x, tri.v[(e + 1) % 3].y}) < 2.0f;
                    }
                    if (crosses) {
                        cut[i] = true;
                        break;
                    }
                }
                if (cut[i]) break;
            }
            if (cut[i]) ++cuts;
        }
    }

    // the track editor's placed barriers (track_editor.cpp): their walls, both sides, as drawn
    for (const std::array<float, 12> &q : native::track_editor::barrier_walls(static_cast<std::int32_t>(ps2::ld32(game::TheRaceParameters))))
        walls.push_back({17, 0x12, {{q[0], q[1], q[2]}, {q[3], q[4], q[5]}, {q[6], q[7], q[8]}, {q[9], q[10], q[11]}}});
    // the track editor's changed pieces (track_editor.cpp): a deleted / moved / turned piece's own wall polygons (the
    // route's walls inside its box at its original place) taken out, copies of them where it stands now and at each
    // copy of it. Infinitely high walls (flag 4) keep their height scale (z / 4 into encode)
    int object_cut = 0, object_added = 0;
    for (const native::track_editor::ObjectCollision &oc : native::track_editor::object_collision(static_cast<std::int32_t>(ps2::ld32(game::TheRaceParameters)))) {
        const float *r = oc.from.data(), *o = oc.from.data() + 9;
        const float det = r[0] * (r[4] * r[8] - r[5] * r[7]) - r[1] * (r[3] * r[8] - r[5] * r[6]) + r[2] * (r[3] * r[7] - r[4] * r[6]);
        if (std::fabs(det) < 1e-6f) continue;
        const float inv[9] = {(r[4] * r[8] - r[5] * r[7]) / det, (r[2] * r[7] - r[1] * r[8]) / det, (r[1] * r[5] - r[2] * r[4]) / det,
                              (r[5] * r[6] - r[3] * r[8]) / det, (r[0] * r[8] - r[2] * r[6]) / det, (r[2] * r[3] - r[0] * r[5]) / det,
                              (r[3] * r[7] - r[4] * r[6]) / det, (r[1] * r[6] - r[0] * r[7]) / det, (r[0] * r[4] - r[1] * r[3]) / det};
        const auto local = [&](const V3 &w) {  // world -> the piece's own space (row vectors: world = local R + P)
            const float e[3] = {w.x - o[0], w.y - o[1], w.z - o[2]};
            return V3{e[0] * inv[0] + e[1] * inv[3] + e[2] * inv[6], e[0] * inv[1] + e[1] * inv[4] + e[2] * inv[7], e[0] * inv[2] + e[1] * inv[5] + e[2] * inv[8]};
        };
        for (std::uint32_t i = 0; i < num_polys; ++i) {
            const std::uint8_t *p = &t.polys[i * 0x20u];
            if (!(p[3] & 2u)) continue;  // walls only (a piece's own: posts, buildings, signs)
            bool inside = true;
            V3 v[4];
            for (int k = 0; k < 4 && inside; ++k) {
                v[k] = poly_vertex(p, k);
                const V3 l = local(v[k]);
                inside = l.x >= oc.lo[0] && l.x <= oc.hi[0] && l.y >= oc.lo[1] && l.y <= oc.hi[1] &&
                         ((p[3] & 4u) || (l.z >= oc.lo[2] - 3.0f && l.z <= oc.hi[2] + 3.0f));
            }
            if (!inside) continue;
            if (oc.remove && !cut[i]) cut[i] = true, ++object_cut;
            for (const std::array<float, 12> &to : oc.to) {
                NewPoly np{p[2], p[3], {}};
                for (int k = 0; k < 4; ++k) {
                    const V3 l = local(v[k]);
                    V3 w{l.x * to[0] + l.y * to[3] + l.z * to[6] + to[9], l.x * to[1] + l.y * to[4] + l.z * to[7] + to[10], l.x * to[2] + l.y * to[5] + l.z * to[8] + to[11]};
                    if (p[3] & 4u) w.z /= 4.0f;
                    np.v[k] = w;
                }
                walls.push_back(np);
                ++object_added;
            }
        }
    }
    if (object_cut || object_added) std::fprintf(stderr, "[editor] the changed pieces' collision: %d wall polygons out, %d placed\n", object_cut, object_added);
    {  // the COLLISION tab's edits (track_editor.cpp): wall stretches taken out, walls put in, surfaces changed
        const native::track_editor::CollisionEdits ed = native::track_editor::collision_edits(static_cast<std::int32_t>(ps2::ld32(game::TheRaceParameters)));
        // a cut takes out the stretch of a wall between its two points (the lead: the whole wall polygon went, past the
        // points): a wall along a cut is split there, what lies outside the stretch stays. Our own walls (the placed
        // barriers', the road builder's) and the game's alike; a wall put in in the editor only by cuts made after it
        const auto split = [&](const NewPoly &w, int seq, std::vector<NewPoly> &out) {  // (seq -1: any cut)
            std::vector<NewPoly> pieces{w};
            for (const std::array<float, 6> &c : ed.cuts) {
                if (seq >= 0 && static_cast<int>(c[5]) <= seq) continue;  // (a cut made before the wall leaves it)
                std::vector<NewPoly> next;
                for (const NewPoly &pc : pieces) {
                    float zlo = pc.v[0].z, zhi = pc.v[0].z, ulo = 1e9f, uhi = -1e9f;
                    const float dx = c[2] - c[0], dy = c[3] - c[1], len2 = std::max(dx * dx + dy * dy, 1e-4f);
                    for (const V3 &v : pc.v) {
                        zlo = std::min(zlo, v.z), zhi = std::max(zhi, v.z);
                        const float u = ((v.x - c[0]) * dx + (v.y - c[1]) * dy) / len2;
                        ulo = std::min(ulo, u), uhi = std::max(uhi, u);
                    }
                    const float span = (uhi - ulo) * std::sqrt(len2);  // (the foot's two ends: the vertices farthest apart along the cut)
                    const V3 *ea = &pc.v[0], *eb = &pc.v[0];
                    for (const V3 &v : pc.v) {
                        const float u = ((v.x - c[0]) * dx + (v.y - c[1]) * dy) / len2;
                        if (u <= ulo + 1e-6f) ea = &v;
                        if (u >= uhi - 1e-6f) eb = &v;
                    }
                    const bool tall = (pc.flags & 4u) != 0;
                    if (span < 0.01f || !wall_on_cut(ea->x, ea->y, eb->x, eb->y, c[0], c[1], c[2], c[3]) || (!tall && (c[4] < zlo - 3.0f || c[4] > zhi + 3.0f))) {
                        next.push_back(pc);
                        continue;
                    }
                    float in[4][3], part[8][3];
                    for (int k = 0; k < 4; ++k) in[k][0] = pc.v[k].x, in[k][1] = pc.v[k].y, in[k][2] = pc.v[k].z;
                    for (const auto &[lo, hi] : {std::pair{-1e9f, 0.0f}, std::pair{1.0f, 1e9f}}) {
                        const int m = clip_span(in, 4, c[0], c[1], c[2], c[3], lo, hi, part);
                        // a sliver left past the cut's end (under 1.5 units along it) goes too: the lead found thin strips
                        // of wall left that were hard to aim at and take out
                        float plo = 1e9f, phi = -1e9f;
                        for (int k = 0; k < m; ++k) {
                            const float u = ((part[k][0] - c[0]) * dx + (part[k][1] - c[1]) * dy) / len2;
                            plo = std::min(plo, u), phi = std::max(phi, u);
                        }
                        if (m && (phi - plo) * std::sqrt(len2) < 1.5f) continue;
                        for (int f = 1; f + 1 < m; f += 2) {  // (as quads: 0 f f+1 f+2, the last one a triangle when odd)
                            NewPoly np = pc;
                            const int idx[4] = {0, f, f + 1, std::min(f + 2, m - 1)};
                            for (int k = 0; k < 4; ++k) np.v[k] = {part[idx[k]][0], part[idx[k]][1], part[idx[k]][2]};
                            next.push_back(np);
                        }
                    }
                }
                pieces.swap(next);
            }
            const bool changed = pieces.size() != 1 || std::memcmp(&pieces[0].v, &w.v, sizeof w.v) != 0;
            out.insert(out.end(), pieces.begin(), pieces.end());
            return changed;
        };
        const std::size_t walls_before = walls.size();
        int our_split = 0;
        {
            std::vector<NewPoly> kept;
            for (const NewPoly &w : walls) our_split += split(w, -1, kept);
            walls.swap(kept);
        }
        for (std::size_t k = 0; k < ed.walls.size(); ++k) {
            const std::array<float, 12> &q = ed.walls[k];
            const NewPoly w{17, 0x12, {{q[0], q[1], q[2]}, {q[3], q[4], q[5]}, {q[6], q[7], q[8]}, {q[9], q[10], q[11]}}};
            our_split += split(w, k < ed.wall_seq.size() ? ed.wall_seq[k] : 0, walls);
        }
        if (our_split) std::fprintf(stderr, "[editor] collision edits: %d of our own wall polygons cut (%zu before, %zu now)\n", our_split, walls_before, walls.size());
        int cut_walls = 0, surfaced = 0;
        for (std::uint32_t i = 0; i < num_polys && (!ed.cuts.empty() || !ed.surfaces.empty()); ++i) {
            std::uint8_t *p = &t.polys[i * 0x20u];
            if (p[3] & 2u) {  // a wall: taken out when a cut takes some of it, what lies outside the cut's stretch put back
                if (cut[i] || ed.cuts.empty()) continue;
                NewPoly w{p[2], p[3], {}, true};
                for (int k = 0; k < 4; ++k) w.v[k] = poly_vertex(p, k);
                std::vector<NewPoly> left;
                if (!split(w, -1, left)) continue;
                cut[i] = true, ++cut_walls;
                for (NewPoly &np : left) {
                    if (np.flags & 4u)
                        for (V3 &v : np.v) v.z /= 4.0f;  // (stored a quarter high, as the game's)
                    walls.push_back(np);
                }
            } else {  // a ground polygon: its middle on a changed one's
                const int n = (p[3] & 0x10u) ? 4 : 3;
                float m[3] = {0, 0, 0};
                for (int k = 0; k < n; ++k) {
                    const V3 v = poly_vertex(p, k);
                    m[0] += v.x, m[1] += v.y, m[2] += v.z;
                }
                for (float &x : m) x /= static_cast<float>(n);
                for (const std::array<float, 4> &c : ed.surfaces)
                    if (std::fabs(m[0] - c[0]) < 0.3f && std::fabs(m[1] - c[1]) < 0.3f && std::fabs(m[2] - c[2]) < 0.3f)
                        p[2] = static_cast<std::uint8_t>(c[3]), ++surfaced;
            }
        }
        if (cut_walls || surfaced || !ed.walls.empty())
            std::fprintf(stderr, "[editor] collision edits: %d wall polygons out, %zu walls in, %d surfaces changed\n", cut_walls, ed.walls.size() / 2, surfaced);
    }
    // 3-4: the new polygons into the tree (host copies), then the copies into the reserve
    std::vector<NewPoly> all = ground;
    all.insert(all.end(), walls.begin(), walls.end());
    all.insert(all.end(), file.ceilings.begin(), file.ceilings.end());  // (H78: the track file's ceilings)
    std::vector<std::vector<std::uint16_t>> added;  // per square: the new polygons it lists
    const auto list = [&](int sq, std::uint16_t poly) {
        if (added.size() <= static_cast<std::size_t>(sq)) added.resize(static_cast<std::size_t>(sq) + 1);
        added[static_cast<std::size_t>(sq)].push_back(poly);
    };
    g_game_piece.assign(t.polys.size() / 0x20, false);
    for (const NewPoly &np : all) {
        const std::uint16_t number = static_cast<std::uint16_t>(t.polys.size() / 0x20);
        g_game_piece.push_back(np.game);
        std::uint8_t raw[0x20];
        encode(np, raw);
        t.polys.insert(t.polys.end(), raw, raw + 0x20);
        float x0 = np.v[0].x, x1 = x0, y0 = np.v[0].y, y1 = y0;
        for (const V3 &v : np.v) x0 = std::min(x0, v.x), x1 = std::max(x1, v.x), y0 = std::min(y0, v.y), y1 = std::max(y1, v.y);
        for (float cy = std::floor(y0 / 32.0f) * 32.0f; cy <= y1; cy += 32.0f)
            for (float cx = std::floor(x0 / 32.0f) * 32.0f; cx <= x1; cx += 32.0f) list(make_square(t, cx + 16.0f, cy + 16.0f), number);
    }
    // the route's ground in those squares: OVERLAPPING, so GetElevation looks past it (the ramp over the lower roads)
    std::vector<std::uint16_t> index;
    std::vector<std::uint16_t> route_ground_shown;  // (for shown_walls: the route's ground in the grown squares)
    const std::size_t total_squares = t.squares.size() / 0xC;
    for (std::size_t sq = 0; sq < total_squares; ++sq) {
        std::uint8_t *s = &t.squares[sq * 0xC];
        std::uint16_t first = 0;
        std::int16_t n = 0;
        if (sq < num_squares) std::memcpy(&first, s + 8, 2), std::memcpy(&n, s + 0xA, 2);
        const std::uint16_t new_first = static_cast<std::uint16_t>(index.size());
        const bool grows = sq < added.size() && !added[sq].empty();
        for (int k = 0; k < n; ++k) {
            const std::uint16_t poly = t.index[first + static_cast<std::uint32_t>(k)];
            if (poly < cut.size() && cut[poly]) continue;  // a route wall across the new road
            index.push_back(poly);
            if (grows && !(t.polys[poly * 0x20u + 3] & 2u)) t.polys[poly * 0x20u + 3] |= 1u;
            if (grows && !(t.polys[poly * 0x20u + 3] & 0xAu) && poly < num_polys) route_ground_shown.push_back(poly);
        }
        if (grows) index.insert(index.end(), added[sq].begin(), added[sq].end());
        const std::int16_t new_n = static_cast<std::int16_t>(index.size() - new_first);
        std::memcpy(s + 8, &new_first, 2), std::memcpy(s + 0xA, &new_n, 2);
    }
    const std::uint32_t nodes_new = kCopyBase, squares_new = (nodes_new + t.nodes.size() * 2u + 15u) & ~15u;
    const std::uint32_t polys_new = (squares_new + t.squares.size() + 15u) & ~15u, index_new = (polys_new + t.polys.size() + 15u) & ~15u;
    const std::uint32_t end = index_new + index.size() * 2u;
    if (end > kCopyEnd || index.size() > 65535 || t.polys.size() / 0x20 > 65535) {
        std::fprintf(stderr, "[roads] the extended collision does not fit (%u bytes for %zu ground and %zu wall polygons, room %u): left as it was\n",
                     end - kCopyBase, ground.size(), walls.size(), kCopyEnd - kCopyBase);
        return;
    }
    for (std::uint32_t k = 0; k < t.nodes.size(); ++k) ps2::st16(nodes_new + 2 * k, t.nodes[k]);
    for (std::uint32_t k = 0; k < t.squares.size(); ++k) ps2::st8(squares_new + k, t.squares[k]);
    for (std::uint32_t k = 0; k < t.polys.size(); ++k) ps2::st8(polys_new + k, t.polys[k]);
    for (std::uint32_t k = 0; k < index.size(); ++k) ps2::st16(index_new + 2 * k, index[k]);
    ps2::st32(kTree + 0x00, nodes_new), ps2::st32(kTree + 0x04, static_cast<std::uint32_t>(t.nodes.size() / 4));
    ps2::st32(kTree + 0x08, squares_new), ps2::st32(kTree + 0x0C, static_cast<std::uint32_t>(total_squares));
    ps2::st32(kTree + 0x10, polys_new), ps2::st32(kTree + 0x14, static_cast<std::uint32_t>(t.polys.size() / 0x20));
    ps2::st32(kTree + 0x18, index_new), ps2::st32(kTree + 0x1C, static_cast<std::uint32_t>(index.size()));
    g_generated_for = index_new;
    g_shown.clear();
    // the walls, then the ground (a little above its surface, off the road's own picture): the draw holds 12000 quads
    const auto shown_ground = [&](const V3 &a, const V3 &b, const V3 &c, std::uint8_t r, std::uint8_t g, std::uint8_t bl, std::uint8_t al) {
        constexpr float kLift = 0.08f;
        g_shown.push_back({{a.x, a.y, a.z + kLift, b.x, b.y, b.z + kLift, c.x, c.y, c.z + kLift, c.x, c.y, c.z + kLift}, r, g, bl, al});
    };
    for (const std::vector<NewPoly> *list : {&walls, &capped_walls})
        for (const NewPoly &w : *list) {
            if (list == &capped_walls && cut[capped_index[static_cast<std::size_t>(&w - capped_walls.data())]]) continue;  // taken out after
            const V3 &pb = w.v[0], &pt = w.v[1], &qt = w.v[2], &qb = w.v[3];
            g_shown.push_back({{pb.x, pb.y, pb.z, pt.x, pt.y, pt.z, qb.x, qb.y, qb.z, qt.x, qt.y, qt.z}, 0x80, 0x08, 0x08, 0x38});
        }
    for (const Rail &r : unused_rails)
        g_shown.push_back({{r.p.x, r.p.y, r.pb, r.p.x, r.p.y, r.pt, r.q.x, r.q.y, r.qb, r.q.x, r.q.y, r.qt}, 0x80, 0x78, 0x08, 0x30});
    for (const NewPoly &g : ground) shown_ground(g.v[0], g.v[1], g.v[2], 0x80, 0x20, 0x20, 0x22);
    for (const NewPoly &g : file.ceilings) shown_ground(g.v[0], g.v[1], g.v[2], 0x60, 0x20, 0x80, 0x28);  // (H78)
    std::sort(route_ground_shown.begin(), route_ground_shown.end());
    route_ground_shown.erase(std::unique(route_ground_shown.begin(), route_ground_shown.end()), route_ground_shown.end());
    for (const std::uint16_t poly : route_ground_shown) {
        const std::uint8_t *p = &t.polys[static_cast<std::size_t>(poly) * 0x20];
        const V3 a = poly_vertex(p, 0), b = poly_vertex(p, 1), c = poly_vertex(p, 2);
        shown_ground(a, b, c, 0x10, 0x30, 0x80, 0x1C);
        if (p[3] & 0x10u) shown_ground(a, c, poly_vertex(p, 3), 0x10, 0x30, 0x80, 0x1C);
    }
    if (!from_file && ps2::ld32(game::TheRaceParameters) >= 67) {  // H78: the guess as a track file, the editor's starting point
        const int track = static_cast<std::int32_t>(ps2::ld32(game::TheRaceParameters));
        std::string path = track_file_path(track);
        path.insert(path.size() - 6, "_guess");  // track<N>_guess.track
        {  // (H105) its folder made if missing (the track_editor folder did not exist on the first run)
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
        }
        if (std::FILE *f = std::fopen(path.c_str(), "w")) {
            std::fprintf(f, "# the road pieces' guess (native/road_collision.inc), track %d: scripts/track_file.py to-glb makes it editable\ntrack %d\n", track, track);
            for (const NewPoly &g : ground)
                std::fprintf(f, "ground %d %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f\n", g.type, g.v[0].x, g.v[0].y, g.v[0].z, g.v[1].x, g.v[1].y, g.v[1].z,
                             g.v[2].x, g.v[2].y, g.v[2].z);
            for (const NewPoly &w : walls)
                std::fprintf(f, "wall %d %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f\n", w.type, w.v[0].x, w.v[0].y, w.v[0].z, w.v[1].x, w.v[1].y,
                             w.v[1].z, w.v[2].x, w.v[2].y, w.v[2].z, w.v[3].x, w.v[3].y, w.v[3].z);
            std::fclose(f);
            std::fprintf(stderr, "[track file] the guess written to %s\n", path.c_str());
        }
    }
    std::fprintf(stderr, from_file ? "[roads] collision made from the track file: " : "[roads] collision made from the road pieces near the opened barriers: ");
    std::fprintf(stderr, " %zu ground (road / footpath) and %zu wall "
                         "polygons from %d pieces, %d route edges capped at their road's level (%d more railings given walls), %d route walls across it taken out; %zu squares "
                         "(was %u), %zu nodes (was %u)\n",
                 ground.size(), walls.size(), pieces, g_capped, g_stack_rails, cuts, total_squares, num_squares, t.nodes.size() / 4, num_nodes);
}

}  // namespace
std::uint32_t game_polygon_count() { return g_have_original ? g_original[5] : 0; }
bool game_wall_piece(std::uint32_t poly) { return poly < g_game_piece.size() && g_game_piece[poly]; }
bool wall_on_cut(float ax, float ay, float bx, float by, float c0x, float c0y, float c1x, float c1y) {
    const float dx = c1x - c0x, dy = c1y - c0y, len2 = dx * dx + dy * dy;
    if (len2 < 1e-4f) return false;
    const float len = std::sqrt(len2);
    const auto off = [&](float x, float y) { return std::fabs((x - c0x) * dy - (y - c0y) * dx) / len; };  // distance to the line
    if (off(ax, ay) > 1.5f || off(bx, by) > 1.5f) return false;
    const float ua = ((ax - c0x) * dx + (ay - c0y) * dy) / len2, ub = ((bx - c0x) * dx + (by - c0y) * dy) / len2;
    return std::max(ua, ub) > 0.0f && std::min(ua, ub) < 1.0f;
}
int clip_span(const float in[][3], int n, float c0x, float c0y, float c1x, float c1y, float ulo, float uhi, float out[8][3]) {
    const float dx = c1x - c0x, dy = c1y - c0y, len2 = dx * dx + dy * dy;
    if (len2 < 1e-4f || n < 3 || n > 6) return 0;
    float a[8][3], b[8][3];
    int na = n;
    for (int k = 0; k < n; ++k) std::copy(in[k], in[k] + 3, a[k]);
    // Sutherland-Hodgman, twice: u >= ulo, then u <= uhi (u: along the cut, 0 at c0, 1 at c1)
    const auto u_of = [&](const float *v) { return ((v[0] - c0x) * dx + (v[1] - c0y) * dy) / len2; };
    for (int side = 0; side < 2; ++side) {
        const auto inside = [&](const float *v) { return side == 0 ? u_of(v) >= ulo : u_of(v) <= uhi; };
        const float edge = side == 0 ? ulo : uhi;
        int nb = 0;
        for (int k = 0; k < na && nb < 7; ++k) {
            const float *p = a[k], *q = a[(k + 1) % na];
            const bool pi = inside(p), qi = inside(q);
            if (pi) std::copy(p, p + 3, b[nb++]);
            if (pi != qi && nb < 8) {
                const float up = u_of(p), uq = u_of(q), t = (edge - up) / (uq - up);
                for (int c = 0; c < 3; ++c) b[nb][c] = p[c] + (q[c] - p[c]) * t;
                ++nb;
            }
        }
        na = nb;
        for (int k = 0; k < na; ++k) std::copy(b[k], b[k] + 3, a[k]);
        if (na < 3) return 0;
    }
    for (int k = 0; k < na; ++k) std::copy(a[k], a[k] + 3, out[k]);
    return na;
}
namespace {

// H78 (F7): the track file again: the game's own tree back (its pointers as before our copy), the next frame builds the
// collision anew from it and the file
void reload_from_file() {
    if (!g_have_original) {
        std::fprintf(stderr, "[track file] F7: no collision built yet\n");
        return;
    }
    for (int k = 0; k < 8; ++k) ps2::st32(kTree + 4u * static_cast<std::uint32_t>(k), g_original[k]);
    g_generated_for = 0;
    std::fprintf(stderr, "[track file] F7: reloading %s at the next frame\n", track_file_path(static_cast<std::int32_t>(ps2::ld32(game::TheRaceParameters))).c_str());
}

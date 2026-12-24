// The in-game track editor (TRACK_EDITOR_PLAN.md, the lead 2026-11-16 / 17). Modern mode, in a race.
//
// Edit mode: F4 (host/window.cpp) toggles it. On: the world stops (the game's own TweakerPauseWorld: World::IsWorldPaused),
// the player's camera becomes the game's own debug camera (Player::ChangeCameraMover(CM_DEBUG_WORLD, save): the
// DebugWorldCameraMover, in the release too) with the race camera kept aside, the HUD / track map / mirror are hidden, the
// sounds muted (sound::Mute, as the pause menu), and the first controller flies the camera. The camera's own Update moves
// by WorldTimeElapsed, which the pause holds at 0, so the editor moves its Eye / Look statics itself by the real time (its
// increments stay 0) and its Update only builds the view from them. The game sees no controller meanwhile (the host hands
// it a pad with nothing pressed). Off: Player::RestoreCameraMover puts the race camera back and the world runs on.
// Original mode never gets here (the host refuses F4 there; nothing below acts outside Modern mode). F4 is the editor's only
// in the main menu's Track Editor race (ps2::editor_session, track_editor_menu.cpp; the lead 2026-11-17).
//
// The crosshair (the lead: "minecraft style") lights what it is on, in its own shape (compose.cpp asks highlight()): a
// scenery piece (tested on its own triangles), a placed barrier or a copy. The hotbar's tools (L1 / R1):
//   MOVE     cross grabs the lit thing, it then follows the crosshair along the ground (D-pad up / down: higher / lower),
//            cross drops it, circle puts it back
//   TURN     D-pad left / right: 15 degrees, up / down: 1 degree, about its upright
//   DELETE   cross: gone (scenery: the game's own hide bit, ExcludeFlags 0x10)
//   COPY     cross on a scenery piece or a copy carries a copy of it on the crosshair, cross places one (and keeps
//            carrying), D-pad left / right turns it, circle stops
//   BARRIER  a lit preview of the game's own tyre wall where the crosshair meets the ground: D-pad up / down length,
//            left / right turn, cross places, circle places one joined to the last one's end (curves); ends snap to
//            other barriers' ends within 3 units
//   TRAFFIC  (H112) the track's traffic routes shown (red: with the forward race, 50..59; blue: oncoming, 60..69; each
//            segment narrowing the way it is driven); cross lays a point of a new path at the crosshair, circle ends it
//            (saved: traffic<N>.txt, built in at the track's next load by traffic_paths.cpp: joined to the routes of its
//            direction at both ends, the old way between replaced), triangle takes back its last point; D-pad left /
//            right: with / against the race, up / down: replace / branch (half the traffic); R3: cut mode (cross the two
//            ends of a stretch of route to take out); circle with no path laid deletes the saved path or cut at the crosshair
//   COPS     (H113) the track's speed traps (posts: blue; green / yellow / white the Be A Cop start forward / reverse /
//            both), roadblocks (red crosses) and landmarks (white outlines); R3 chooses what cross places (TRAP,
//            ROADBLOCK, LANDMARK: its corners, circle closes it); cross on a lit one picks it up, cross again puts it
//            down; circle deletes the lit one; the D-pad sets the lit one: a trap's Be A Cop start (left / right), a
//            roadblock's direction (left / right), difficulty (up), spike side (down), R3 its road closure; a
//            landmark's speech type (up / down), uncloak trigger (left / right). Saved: cops<N>.txt, used in place of the
//            track file's cop data at the track's next load (cops_edit.cpp)
//   LINE     (the lead 2026-12-11) guides for where the AI's main road runs: cross lays a point at the crosshair, circle
//            ends the guide, triangle takes back its last point, circle with none laid deletes the guide at the crosshair;
//            the loaded racing line shown thin red. Saved: line<N>.txt, read by scripts/stitch_drawn.py at the next build
// Everywhere: triangle undoes the last change, square drops the car at the crosshair and drives from there (edit mode off),
// select shows / hides the collision view (barriers.cpp), L3 sprint.
//
// Saved per track in track_editor/: barriers<N>.txt (barriers, with collision: road_collision.inc) and edits<N>.txt (the
// scenery changes, applied to every loaded instance of a changed piece whenever its section is loaded - the far-away
// copy sections (168 for 68, ...) too - and the copies, drawn as the barriers are). Copies and moved scenery keep no
// collision of their own (the game's collision is the track's, not the pieces').

#include "exact_parse.hpp"
#include "paths.hpp"
#include "new_tracks.hpp"
#include "port/coupling_probe.hpp"
#include "track_editor.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"
#include "hud_label.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "hud4.hpp"
#include "new_cars.hpp"
#include "solid_geometry.hpp"
#include "players.hpp"
#include "cops_edit.hpp"
#include "free_cam.hpp"
#include "traffic_paths.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <tuple>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace native::track_editor {

namespace {

// DebugWorldCameraMover's increments (the same in both builds: the release's JoyHandler writes the same offsets): kept 0
constexpr std::uint32_t kHeightInc = 0x2C, kForwardInc = 0x30, kForwardAnalogInc = 0x34, kStrafeInc = 0x38, kTurnHInc = 0x3C;
// the pad bits (as host/window.cpp's)
constexpr std::uint16_t kSelect = 1u << 0, kL3 = 1u << 1, kUp = 1u << 4, kRight = 1u << 5, kDown = 1u << 6, kLeft = 1u << 7, kL2 = 1u << 8,
                        kR2 = 1u << 9, kL1 = 1u << 10, kR1 = 1u << 11, kTriangle = 1u << 12, kCircle = 1u << 13, kCross = 1u << 14,
                        kSquare = 1u << 15;
// sprint four times
constexpr float kFast = 4.0f;  // (the flying itself: free_cam.cpp)
constexpr float kDegree = 0.01745329f;

constexpr std::uint32_t kSectionTable = game::ScenerySectionHeaderTable, kSections = 300;
// the hotbar
const std::vector<std::string> kTools = {"MOVE", "TURN", "DELETE", "COPY", "MODELS", "BARRIER", "RACE", "COLLISION", "TRAFFIC", "COPS", "LINE"};
enum Tool { kToolMove, kToolTurn, kToolDelete, kToolCopy, kToolModels, kToolBarrier, kToolRace, kToolCollision, kToolTraffic, kToolCops, kToolLine };

bool g_active = false;
int g_tool = 0;
int g_sprint = 0;  // L3 cycles the flying speed: 1x, 4x, 8x (the lead)
std::uint16_t g_held = 0;  // the buttons down last tick (presses: newly down)
std::vector<native::barriers::ShownQuad> g_box;
std::uint32_t g_player = 0;
std::string g_note;             // a short message on the info line (a refused action), until g_note_until
std::chrono::steady_clock::time_point g_note_until{};

void note(const std::string &text) {
    g_note = text;
    g_note_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
}

std::uint32_t mover_of(std::uint32_t player) { return native::free_cam::mover_of(player); }

bool ours(std::uint32_t mover) { return native::free_cam::ours(mover); }

// a stick's value -1..1 (0x80 centred, a small dead zone)
float stick(std::uint32_t v) {
    const float f = (static_cast<float>(v) - 128.0f) / 127.0f;
    return f > -0.12f && f < 0.12f ? 0.0f : f < -1.0f ? -1.0f : f > 1.0f ? 1.0f : f;
}

// the debug camera (free_cam.cpp): the world paused, the sounds muted, the HUD hidden, as before (H119: moved there)
void enter(ps2::Cpu &c, std::uint32_t player) {
    g_player = player;
    native::free_cam::enter(c, player, native::free_cam::Options{});
    g_active = true;
    std::fprintf(stderr, "[editor] edit mode on: the world paused, the debug camera %08X\n", mover_of(player));
}

void forget_grab();
void unlight();

void leave(ps2::Cpu &c) {
    forget_grab();
    native::free_cam::leave(c);
    g_active = false;
    g_player = 0;
    g_box.clear();
    unlight();
    std::fprintf(stderr, "[editor] edit mode off: the race camera back\n");
}

// the controller -> the debug camera's Eye / Look (Z up), by the real time since the last tick (free_cam::fly)
void fly(std::uint16_t pressed, float eye_out[3], float dir_out[3]) {
    std::uint64_t pad = ps2::edit_pad();
    for (const ps2::AxisPress &a : ps2::g_options.axis_presses)  // (--axis, for runs without a controller: rx ry lx ly)
        if (ps2::frame_count() >= a.frame && ps2::frame_count() < a.frame + a.frames) {
            const int shift = a.axis == 0 ? 32 : a.axis == 1 ? 40 : a.axis == 2 ? 16 : 24;
            pad = (pad & ~(0xFFull << shift)) | (static_cast<std::uint64_t>(a.value) << shift);
        }
    native::free_cam::Move m;
    m.lx = stick((pad >> 16) & 0xFF), m.ly = stick((pad >> 24) & 0xFF), m.rx = stick((pad >> 32) & 0xFF), m.ry = stick((pad >> 40) & 0xFF);
    m.speed = g_sprint == 2 ? 8.0f : g_sprint == 1 ? kFast : 1.0f;
    m.rise = ((pressed & kR2) ? 1.0f : 0.0f) - ((pressed & kL2) ? 1.0f : 0.0f);
    native::free_cam::fly(m, eye_out, dir_out);
}

// ---- names, meshes, rays ----

// a solid's own name (as in the game's data: XS_TRACK_BARRIER_...)
std::string solid_name(std::uint32_t solid) {
    std::string name;
    for (std::uint32_t k = 0; solid && k < 24; ++k) {
        const char ch = static_cast<char>(guest::rd<std::uint8_t>(solid + 0x10 + k));
        if (!ch) break;
        name += ch;
    }
    return name;
}

// a SceneryInfo's first model with a solid, and that solid
std::uint32_t info_solid(std::uint32_t info, std::uint32_t *model_out = nullptr) {
    for (std::uint32_t level = 0; level < 3; ++level) {
        const std::uint32_t model = guest::rd<std::uint32_t>(info + 0x14 + 4u * level);
        const std::uint32_t solid = model ? guest::rd<std::uint32_t>(model + 0x0C) : 0;
        if (!solid) continue;
        if (model_out) *model_out = model;
        return solid;
    }
    return 0;
}

// a name as the game's font can show it (upper case, spaces for underscores)
std::string shown(const std::string &name) {
    std::string out;
    for (const char ch : name) out += ch == '_' ? ' ' : static_cast<char>(ch >= 'a' && ch <= 'z' ? ch - 32 : ch);
    return out.empty() ? "?" : out;
}

bool solid_named(std::uint32_t solid, const char *prefix) {
    for (std::uint32_t k = 0; prefix[k]; ++k)
        if (guest::rd<std::uint8_t>(solid + 0x10 + k) != static_cast<std::uint8_t>(prefix[k])) return false;
    return true;
}

// a solid's mesh (decoded once; again when its section's data changed)
const SolidMesh *mesh_of(std::uint32_t solid) {
    struct Entry {
        std::uint32_t name_hash = 0, table = 0;
        std::shared_ptr<SolidMesh> mesh;
    };
    static std::unordered_map<std::uint32_t, Entry> cache;
    const guest::eSolid s{solid};
    const std::uint32_t hash = s.NameHash(), table = s.StripEntryTable().a;
    Entry &e = cache[solid];
    if (!e.mesh || e.name_hash != hash || e.table != table) e = Entry{hash, table, std::make_shared<SolidMesh>(decode_solid(s))};
    return e.mesh.get();
}

// the ray's distance to a solid's triangles placed by rows r (row vectors: world = local r + p), or -1
float ray_mesh(std::uint32_t solid, const float r[9], const float p[3], const float eye[3], const float dir[3], const StripMesh **met = nullptr) {
    if (!solid) return -1.0f;
    const SolidMesh *mesh = mesh_of(solid);
    // into the solid's own space: o = (eye - P) R^-1, d = dir R^-1; t stays the world's
    const float det = r[0] * (r[4] * r[8] - r[5] * r[7]) - r[1] * (r[3] * r[8] - r[5] * r[6]) + r[2] * (r[3] * r[7] - r[4] * r[6]);
    if (std::fabs(det) < 1e-8f) return -1.0f;
    const float inv[9] = {(r[4] * r[8] - r[5] * r[7]) / det, (r[2] * r[7] - r[1] * r[8]) / det, (r[1] * r[5] - r[2] * r[4]) / det,
                          (r[5] * r[6] - r[3] * r[8]) / det, (r[0] * r[8] - r[2] * r[6]) / det, (r[2] * r[3] - r[0] * r[5]) / det,
                          (r[3] * r[7] - r[4] * r[6]) / det, (r[1] * r[6] - r[0] * r[7]) / det, (r[0] * r[4] - r[1] * r[3]) / det};
    const float e[3] = {eye[0] - p[0], eye[1] - p[1], eye[2] - p[2]};
    float o[3], d[3];
    for (int c = 0; c < 3; ++c) {
        o[c] = e[0] * inv[c] + e[1] * inv[3 + c] + e[2] * inv[6 + c];
        d[c] = dir[0] * inv[c] + dir[1] * inv[3 + c] + dir[2] * inv[6 + c];
    }
    float best = -1.0f;
    for (const StripMesh &strip : mesh->strips)
        for (std::size_t i = 0; i + 2 < strip.indices.size(); i += 3) {
            const Vertex &a = strip.vertices[strip.indices[i]], &b = strip.vertices[strip.indices[i + 1]], &c = strip.vertices[strip.indices[i + 2]];
            const float e1[3] = {b.x - a.x, b.y - a.y, b.z - a.z}, e2[3] = {c.x - a.x, c.y - a.y, c.z - a.z};
            const float h[3] = {d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0]};
            const float det2 = e1[0] * h[0] + e1[1] * h[1] + e1[2] * h[2];
            if (std::fabs(det2) < 1e-9f) continue;
            const float f = 1.0f / det2, sv[3] = {o[0] - a.x, o[1] - a.y, o[2] - a.z};
            const float u = f * (sv[0] * h[0] + sv[1] * h[1] + sv[2] * h[2]);
            if (u < 0.0f || u > 1.0f) continue;
            const float q[3] = {sv[1] * e1[2] - sv[2] * e1[1], sv[2] * e1[0] - sv[0] * e1[2], sv[0] * e1[1] - sv[1] * e1[0]};
            const float v = f * (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]);
            if (v < 0.0f || u + v > 1.0f) continue;
            const float t = f * (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]);
            if (t > 0.05f && (best < 0.0f || t < best)) {
                best = t;
                if (met) *met = &strip;
            }
        }
    return best;
}

// an instance's rows and position as DrawAScenery builds its matrix (Rotation[9] 1.14 fixed point rows, Position;
// world-space pieces: the identity)
void instance_matrix(std::uint32_t inst, float r[9], float p[3]) {
    const float id[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    std::copy(id, id + 9, r);
    p[0] = p[1] = p[2] = 0;
    if (guest::rd<std::int16_t>(inst + 0x0E) & 0x200) return;
    for (std::uint32_t k = 0; k < 9; ++k) r[k] = static_cast<float>(guest::rd<std::int16_t>(inst + 0x1C + 2u * k)) / 16384.0f;
    for (std::uint32_t k = 0; k < 3; ++k) p[k] = guest::rd<float>(inst + 0x10 + 4u * k);
}

// the scenery piece under the crosshair
struct Pick {
    std::uint32_t header = 0, instance = 0;
    int section = -1, index = -1;
    float t = 0;  // the ray's distance to its triangles
    std::string name;  // the solid's own name
};

// the piece whose own triangles the ray from the eye along dir meets first: the pieces whose world box
// (SceneryInstance BBoxMin / BBoxMax, loose) the ray enters, nearest box first, each tested on its mesh; hidden pieces
// (ExcludeFlags 0x10) and `skip` (a grabbed piece's instances) left out
Pick pick(const float eye[3], const float dir[3], const std::vector<std::uint32_t> *skip = nullptr) {
    struct Candidate {
        float enter;
        std::uint32_t header, inst;
        int n;
    };
    std::vector<Candidate> candidates;
    constexpr float kReach = 2000.0f;
    for (std::uint32_t i = 0; i < kSections; ++i) {
        const std::uint32_t header = guest::rd<std::uint32_t>(kSectionTable + 4u * i);
        if (!header) continue;
        const std::uint32_t instances = guest::rd<std::uint32_t>(header + 0x1C);
        const std::int32_t count = guest::rd<std::int32_t>(header + 0x20);
        if (!instances || count <= 0 || count > 20000) continue;
        for (std::int32_t n = 0; n < count; ++n) {
            const std::uint32_t inst = instances + static_cast<std::uint32_t>(n) * 0x30u;
            float t0 = 0.0f, t1 = kReach;
            bool hit = true;
            for (std::uint32_t k = 0; k < 3 && hit; ++k) {
                const float lo = static_cast<float>(guest::rd<std::int16_t>(inst + 2u * k)) - 0.5f;
                const float hi = static_cast<float>(guest::rd<std::int16_t>(inst + 6u + 2u * k)) + 0.5f;
                if (std::fabs(dir[k]) < 1e-6f) {
                    hit = eye[k] >= lo && eye[k] <= hi;
                    continue;
                }
                float a = (lo - eye[k]) / dir[k], b = (hi - eye[k]) / dir[k];
                if (a > b) std::swap(a, b);
                t0 = std::max(t0, a), t1 = std::min(t1, b);
                hit = t0 <= t1;
            }
            if (!hit || (guest::rd<std::uint16_t>(inst + 0x0E) & 0x10u)) continue;
            if (skip && std::find(skip->begin(), skip->end(), inst) != skip->end()) continue;
            candidates.push_back({t0, header, inst, n});
        }
    }
    std::sort(candidates.begin(), candidates.end(), [](const Candidate &a, const Candidate &b) { return a.enter < b.enter; });
    Pick best;
    float nearest = kReach;
    for (const Candidate &cand : candidates) {
        if (cand.enter >= nearest + 1.0f) break;
        const std::uint32_t info = guest::rd<std::uint32_t>(cand.header + 0x14) +
                                   static_cast<std::uint32_t>(guest::rd<std::int16_t>(cand.inst + 0x0C)) * 0x28u;
        float r[9], p[3];
        instance_matrix(cand.inst, r, p);
        const std::uint32_t solid = info_solid(info);
        float t = ray_mesh(solid, r, p, eye, dir);
        if (t < 0.0f) continue;
        // a shadow decal (SHD_*) lies a hair over the ground it darkens: counted 1 unit farther, so the solid piece
        // under it wins (else the two swap with every small move of the camera)
        std::string name = solid_name(solid);
        const bool decal = name.rfind("SHD", 0) == 0;
        if (decal) t += 1.0f;
        if (t >= nearest) continue;
        nearest = t;
        best.t = decal ? t - 1.0f : t;
        best.header = cand.header, best.instance = cand.inst, best.index = cand.n;
        best.section = guest::rd<std::int32_t>(cand.header + 0x08);
        best.name = std::move(name);
    }
    return best;
}

// a loaded model by its solid's name (cached; found again when its section was reloaded)
std::uint32_t model_named(const std::string &name) {
    static std::unordered_map<std::string, std::uint32_t> cache;
    static std::unordered_map<std::string, int> wait;
    if (const auto it = cache.find(name); it != cache.end()) {
        const std::uint32_t solid = it->second ? guest::rd<std::uint32_t>(it->second + 0x0C) : 0;
        if (solid && solid_name(solid) == name) return it->second;
    }
    if (wait[name]-- > 0) return 0;
    wait[name] = 60;
    for (std::uint32_t i = 0; i < kSections; ++i) {
        const std::uint32_t header = guest::rd<std::uint32_t>(kSectionTable + 4u * i);
        if (!header) continue;
        const std::uint32_t infos = guest::rd<std::uint32_t>(header + 0x14);
        const std::int32_t n = guest::rd<std::int32_t>(header + 0x18);
        for (std::int32_t k = 0; infos && k < n && k < 4000; ++k) {
            std::uint32_t model = 0;
            const std::uint32_t solid = info_solid(infos + static_cast<std::uint32_t>(k) * 0x28u, &model);
            if (solid && solid_named(solid, name.c_str()) && solid_name(solid) == name) {
                cache[name] = model;
                return model;
            }
        }
    }
    cache[name] = 0;
    return 0;
}

// ---- the files (track_editor/: barriers<N>.txt, edits<N>.txt) ----

std::string edit_dir() {
    const char *dir = std::getenv("NFS_TRACK_DIR");
    return dir && *dir ? dir : native::paths::data("track_editor");
}

int current_track() { return static_cast<std::int32_t>(guest::rd<std::uint32_t>(game::TheRaceParameters)); }

// ---- the barriers ----
// A placed barrier is a run of the game's own black tyre wall pieces (the XS_TRACK_BARRIER model of the loaded track's
// barrier section) from (x0, y0) to (x1, y1): each piece from one ground point to the next (zs: the ground under the
// piece ends, found when placed by a ray down through the pieces' own triangles), tilted to follow it - over a raised
// shoulder or up a slope. Drawn by appending its pieces to each view's scenery draw list (add_scenery: the game's
// StuffScenery draws them as its own); collision: per piece two wall polygons (one per side) in the extended collision
// (barrier_walls, road_collision.inc), rebuilt after each change ("barrier x0 y0 x1 y1 z n z0 .. zn"). Tracks with the
// extended collision only (67 up, opened routes).
struct Barrier {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0, z = 0;
    std::vector<float> zs;  // the ground at the n + 1 piece ends (empty: flat at z)
    std::string model;      // its pieces' solid ("": the track's tyre wall, XS_TRACK_BARRIER...; else R3's choice)
};

// a scenery piece changed (matched by its solid's name and its position in the game's data: every loaded instance of it,
// the far-away sections' copies too)
struct SceneryEdit {
    std::string name;
    float orig[3] = {};    // its position in the game's data
    bool hidden = false;
    float pos[3] = {};     // where it stands now
    float yaw = 0;         // its turn about the upright from the game's (radians)
};

// a copy of a scenery piece (drawn as the barriers: in the views' draw lists)
struct Copy {
    std::string name;
    float rows[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // the source piece's rotation
    float pos[3] = {};
    float yaw = 0;
    bool has_src = false;  // the source piece's place (its collision is copied from there)
    float src[3] = {};
    bool has_src_rows = false;  // the source piece's own rows (the copy stands upright: its collision is found with these)
    float src_rows[9] = {};
    int group = 0;  // a placed set's pieces share one (> 0): moved, turned and deleted together
};

// what the files hold, and the undo history (the whole state before each change)
// the race (the lead, 2026-11-17: "the race stuff except AI"): a start (where the player's car is put at each race's
// countdown, facing its heading), checkpoints passed in order, a finish gate (none: the start's own line closes each lap),
// (laps: the menu's, once the track is exported; endless for now); each gate a line across the road (x0 y0 -> x1 y1 at z)
struct Gate {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0, z = 0;
    bool on = true;  // (a checkpoint switched off in the RACE tab: kept, drawn grey, skipped by the race)
    bool split = true;  // (the RACE tab's D-pad right on it: a split time on the HUD there, or not - the lead 2026-12-11)
};
struct RaceSetup {
    bool has_start = false;
    float start[3] = {}, start_yaw = 0, start_width = 12;
    std::vector<Gate> checkpoints;
    bool has_finish = false;
    Gate finish;
    int laps = 1;  // (read from older files; unused: laps without end for now, the menu's once exported)
    bool checkpoints_on = true;  // (the RACE tab's D-pad right: the race with or without its checkpoints)
    std::vector<Gate> splits() const {  // the split times' gates (the game shows 3: SplitTimeBoundary1-3), in order
        std::vector<Gate> out;
        for (const Gate &c : active())
            if (c.split) out.push_back(c);
        return out;
    }
    std::vector<Gate> active() const {  // the checkpoints the race uses, in order
        std::vector<Gate> out;
        if (checkpoints_on)
            for (const Gate &c : checkpoints)
                if (c.on) out.push_back(c);
        return out;
    }
};

// the COLLISION tab's edits (the lead, 2026-11-17): a stretch of wall taken out (from A to B along it, at height z), a wall
// put in (from ground point A to ground point B), a ground polygon's surface changed (found by its middle)
struct WallCut {
    float x0, y0, x1, y1, z;
    int seq = 0;  // made after the walls put in with a smaller number: only those (the game's, ours) does it take
};
struct WallAdd {
    float x0, y0, z0, x1, y1, z1;
    // (the lead: the wall shaped to what it is built on) its top along the line every ~2 units: the highest surface under
    // it (the small wall, the ground), x y top each; empty: the old flat wall, 4 up from its ends
    std::vector<std::array<float, 3>> path;
    int seq = 0;  // (a cut made later takes it; an earlier one does not: the lead's new walls along an old cut vanished)
};
struct SurfaceChange {
    float x, y, z;
    int type;
};

struct State {
    std::vector<Barrier> barriers;
    std::vector<SceneryEdit> edits;
    std::vector<Copy> copies;
    RaceSetup race;
    std::vector<WallCut> cuts;
    std::vector<WallAdd> walls;
    std::vector<SurfaceChange> surfaces;
    native::traffic_paths::Set traffic;  // (H112) the TRAFFIC tool's paths and cuts: traffic<N>.txt
    native::cops_edit::Set cops;         // (H113) the COPS tool's: cops<N>.txt
    bool cops_edited = false;            // (the file read, or the loaded data taken over by a first change: written then)
    std::vector<std::vector<std::array<float, 3>>> lines;  // the LINE tool's guides for the AI's main road: line<N>.txt
};
State g;
int g_track = -1;
std::vector<State> g_undo;

// what the game's data holds for a changed piece (taken from its first instance seen unchanged), to put it back
struct Original {
    std::int16_t rows[9] = {}, box[6] = {};
    std::uint16_t flags = 0;
    float written[3] = {};  // where the editor last put it (its instances are matched there too)
    bool have = false;
};
std::unordered_map<std::string, Original> g_original;
std::vector<std::string> g_known;  // every piece changed this session (an undone change is put back from g_original)

std::string key_of(const std::string &name, const float p[3]) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "%s@%.1f,%.1f,%.1f", name.c_str(), static_cast<double>(p[0]), static_cast<double>(p[1]), static_cast<double>(p[2]));
    return buf;
}

struct State;
void sync_partners(const State *before);
bool race_reversed();

void load_track(int track) {
    track = native::new_tracks::layout_of(track);  // (a time-of-day copy: its layout's files)
    if (track == g_track) return;
    g_track = track;
    g = State{};
    g_undo.clear();
    {
        std::ifstream in(edit_dir() + "/barriers" + std::to_string(track) + ".txt");
        std::string line;
        while (std::getline(in, line)) {
            native::exact::Words words(line);
            std::string word;
            Barrier b;
            if (!(words >> word >> b.x0 >> b.y0 >> b.x1 >> b.y1 >> b.z) || word != "barrier") continue;
            int n = 0;
            if (words >> n)
                for (int k = 0; k <= n && k < 200; ++k) {
                    float z = 0;
                    if (!(words >> z)) break;
                    b.zs.push_back(z);
                }
            if (b.zs.size() < 2) b.zs.clear();
            words.clear();
            std::string tag;
            if (words >> tag && tag == "model") words >> b.model;
            g.barriers.push_back(std::move(b));
        }
    }
    {
        std::ifstream in(edit_dir() + "/edits" + std::to_string(track) + ".txt");
        std::string line;
        while (std::getline(in, line)) {
            native::exact::Words words(line);
            std::string word;
            words >> word;
            if (word == "edit") {
                SceneryEdit e;
                int hidden = 0;
                if (words >> e.name >> e.orig[0] >> e.orig[1] >> e.orig[2] >> hidden >> e.pos[0] >> e.pos[1] >> e.pos[2] >> e.yaw) {
                    e.hidden = hidden != 0;
                    g.edits.push_back(e);
                }
            } else if (word == "cut") {
                WallCut w{};
                if (words >> w.x0 >> w.y0 >> w.x1 >> w.y1 >> w.z) {
                    std::string tag;
                    if (words >> tag && tag == "seq") words >> w.seq;
                    g.cuts.push_back(w);
                }
            } else if (word == "wall") {
                WallAdd w{};
                if (words >> w.x0 >> w.y0 >> w.z0 >> w.x1 >> w.y1 >> w.z1) {
                    std::string tag;
                    int n = 0;
                    if (words >> tag >> n && tag == "path") {
                        for (int k = 0; k < n && k < 400; ++k) {
                            std::array<float, 3> q{};
                            if (!(words >> q[0] >> q[1] >> q[2])) break;
                            w.path.push_back(q);
                        }
                        if (words >> tag && tag == "seq") words >> w.seq;
                        else for (auto &q : w.path) q[2] -= 1.5f;  // (saved before 2026-11-17 evening: its path held the top, road + 1.5)
                    }
                    g.walls.push_back(w);
                }
            } else if (word == "surface") {
                SurfaceChange c{};
                if (words >> c.x >> c.y >> c.z >> c.type) g.surfaces.push_back(c);
            } else if (word == "copy") {
                Copy c;
                if (words >> c.name >> c.pos[0] >> c.pos[1] >> c.pos[2] >> c.yaw) {
                    for (float &r : c.rows) words >> r;
                    std::string tag;
                    if (words >> tag && tag == "src" && (words >> c.src[0] >> c.src[1] >> c.src[2])) c.has_src = true;
                    if (words >> tag && tag == "srcrows") {
                        c.has_src_rows = true;
                        for (float &r : c.src_rows) c.has_src_rows = c.has_src_rows && static_cast<bool>(words >> r);
                        words >> tag;
                    }
                    if (tag == "group") words >> c.group;
                    g.copies.push_back(c);
                }
            }
        }
    }
    g.traffic = native::traffic_paths::read(track);
    {  // the LINE tool's guides: "line <n> x y z ..." per guide
        std::ifstream in(edit_dir() + "/line" + std::to_string(track) + ".txt");
        std::string line;
        while (std::getline(in, line)) {
            native::exact::Words words(line);
            std::string tag;
            std::size_t n = 0;
            if (!(words >> tag >> n) || tag != "line") continue;
            std::vector<std::array<float, 3>> pts(n);
            for (auto &q : pts) words >> q[0] >> q[1] >> q[2];
            if (words && n >= 2) g.lines.push_back(pts);
        }
    }
    if (native::cops_edit::exists(track)) g.cops = native::cops_edit::read(track), g.cops_edited = true;
    {
        std::ifstream in(edit_dir() + "/race" + std::to_string(track) + ".txt");
        std::string line;
        while (std::getline(in, line)) {
            native::exact::Words words(line);
            std::string word;
            words >> word;
            RaceSetup &r = g.race;
            if (word == "start" && (words >> r.start[0] >> r.start[1] >> r.start[2] >> r.start_yaw >> r.start_width)) r.has_start = true;
            Gate gate;
            if ((word == "checkpoint" || word == "finish") && (words >> gate.x0 >> gate.y0 >> gate.x1 >> gate.y1 >> gate.z)) {
                std::string flag;
                while (words >> flag) {
                    if (flag == "off") gate.on = false;
                    if (flag == "nosplit") gate.split = false;
                }
                if (word == "finish") r.has_finish = true, r.finish = gate;
                else r.checkpoints.push_back(gate);
            }
            if (word == "laps") words >> r.laps, r.laps = std::clamp(r.laps, 1, 20);
            if (word == "checkpoints") {
                std::string v;
                words >> v;
                r.checkpoints_on = v != "off";
            }
        }
    }
    sync_partners(nullptr);  // (an arrow barrier's partner: the same change)
    for (const SceneryEdit &e : g.edits) {
        const std::string k = key_of(e.name, e.orig);
        if (std::find(g_known.begin(), g_known.end(), k) == g_known.end()) g_known.push_back(k);
    }
    if (!g.barriers.empty() || !g.edits.empty() || !g.copies.empty())
        std::fprintf(stderr, "[editor] track %d: %zu barriers, %zu scenery changes, %zu copies (%s)\n", track, g.barriers.size(), g.edits.size(),
                     g.copies.size(), edit_dir().c_str());
}

// a file is written only when there is something to put in it or it is there already (H113: a workspace without the
// lead's files - the helper's - wrote empty ones of every kind over its copies whenever one thing changed)
bool worth_writing(const std::string &path, bool has_content) { return has_content || std::filesystem::exists(path); }

void save_track() {
    std::filesystem::create_directories(edit_dir());
    if (worth_writing(edit_dir() + "/barriers" + std::to_string(g_track) + ".txt", !g.barriers.empty())) {
        std::ofstream out(edit_dir() + "/barriers" + std::to_string(g_track) + ".txt");
        out << "# the track editor's placed barriers (track_editor.cpp): barrier x0 y0 x1 y1 z n z0 .. zn [model NAME] (the ground at the piece ends)\n";
        for (const Barrier &b : g.barriers) {
            out << "barrier " << b.x0 << ' ' << b.y0 << ' ' << b.x1 << ' ' << b.y1 << ' ' << b.z;
            if (b.zs.size() >= 2) {
                out << ' ' << b.zs.size() - 1;
                for (const float z : b.zs) out << ' ' << z;
            }
            if (!b.model.empty()) out << " model " << b.model;
            out << '\n';
        }
    }
    if (worth_writing(edit_dir() + "/edits" + std::to_string(g_track) + ".txt",
                      !g.edits.empty() || !g.cuts.empty() || !g.walls.empty() || !g.surfaces.empty() || !g.copies.empty())) {
        std::ofstream out(edit_dir() + "/edits" + std::to_string(g_track) + ".txt");
        out << "# the track editor's scenery changes (track_editor.cpp)\n"
               "# edit NAME orig_x orig_y orig_z hidden x y z yaw  |  copy NAME x y z yaw r0 .. r8 [src x y z]\n";
        for (const SceneryEdit &e : g.edits)
            out << "edit " << e.name << ' ' << e.orig[0] << ' ' << e.orig[1] << ' ' << e.orig[2] << ' ' << (e.hidden ? 1 : 0) << ' ' << e.pos[0] << ' '
                << e.pos[1] << ' ' << e.pos[2] << ' ' << e.yaw << '\n';
        for (const WallCut &w : g.cuts) out << "cut " << w.x0 << ' ' << w.y0 << ' ' << w.x1 << ' ' << w.y1 << ' ' << w.z << " seq " << w.seq << '\n';
        for (const WallAdd &w : g.walls) {
            out << "wall " << w.x0 << ' ' << w.y0 << ' ' << w.z0 << ' ' << w.x1 << ' ' << w.y1 << ' ' << w.z1;
            if (!w.path.empty()) {
                out << " path " << w.path.size();
                for (const auto &q : w.path) out << ' ' << q[0] << ' ' << q[1] << ' ' << q[2];
                out << " seq " << w.seq;
            }
            out << '\n';
        }
        for (const SurfaceChange &c : g.surfaces) out << "surface " << c.x << ' ' << c.y << ' ' << c.z << ' ' << c.type << '\n';
        for (const Copy &c : g.copies) {
            out << "copy " << c.name << ' ' << c.pos[0] << ' ' << c.pos[1] << ' ' << c.pos[2] << ' ' << c.yaw;
            for (const float r : c.rows) out << ' ' << r;
            if (c.has_src) out << " src " << c.src[0] << ' ' << c.src[1] << ' ' << c.src[2];
            if (c.has_src && c.has_src_rows) {
                out << " srcrows";
                for (const float r : c.src_rows) out << ' ' << r;
            }
            if (c.group > 0) out << " group " << c.group;
            out << '\n';
        }
    }
}

void save_traffic() { native::traffic_paths::write(g_track, g.traffic); }
void save_lines() {
    const std::string path = edit_dir() + "/line" + std::to_string(g_track) + ".txt";
    if (!worth_writing(path, !g.lines.empty())) return;
    std::filesystem::create_directories(edit_dir());
    std::ofstream out(path);
    out << "# the track editor's LINE guides (track_editor.cpp): where the AI's main road runs, in the order the race drives it\n"
           "# line <points> x y z ...  - read by scripts/stitch_drawn.py (the AI line follows them where no game route does)\n";
    for (const auto &l : g.lines) {
        out << "line " << l.size();
        for (const auto &q : l) out << ' ' << q[0] << ' ' << q[1] << ' ' << q[2];
        out << '\n';
    }
}
void save_cops() {
    if (g.cops_edited) native::cops_edit::write(g_track, g.cops);
}

void save_race() {
    std::filesystem::create_directories(edit_dir());
    const RaceSetup &race = g.race;
    if (!worth_writing(edit_dir() + "/race" + std::to_string(g_track) + ".txt", race.has_start || race.has_finish || !race.checkpoints.empty())) return;
    std::ofstream out(edit_dir() + "/race" + std::to_string(g_track) + ".txt");
    out << "# the track editor's race (track_editor.cpp): start x y z heading width | checkpoint x0 y0 x1 y1 z [off] [nosplit] | finish x0 y0 x1 y1 z | checkpoints off\n";
    const RaceSetup &r = g.race;
    if (r.has_start) out << "start " << r.start[0] << ' ' << r.start[1] << ' ' << r.start[2] << ' ' << r.start_yaw << ' ' << r.start_width << '\n';
    if (!r.checkpoints_on) out << "checkpoints off\n";
    for (const Gate &c : r.checkpoints) out << "checkpoint " << c.x0 << ' ' << c.y0 << ' ' << c.x1 << ' ' << c.y1 << ' ' << c.z << (c.on ? "" : " off") << (c.split ? "" : " nosplit") << '\n';
    if (r.has_finish) out << "finish " << r.finish.x0 << ' ' << r.finish.y0 << ' ' << r.finish.x1 << ' ' << r.finish.y1 << ' ' << r.finish.z << '\n';
}

void remember() {  // before a change: the state for undo
    g_undo.push_back(g);
    if (g_undo.size() > 100) g_undo.erase(g_undo.begin());
}

void apply_edits();

std::string reverse_partner(const std::string &name);
SceneryEdit *edit_for(const std::string &key);

// (the lead 2026-12-11: "the barrier with arrows needs to be replaced with the reverse model when the track runs
// reverse ... make sure the barrier doesnt loose position and rotation data") an arrow barrier is a PAIR in the game's
// data: its forward race piece (BFW / FW, ExcludeFlags 4) and its reverse one (BBW / BW, 8) at the same place. A change
// to one - hidden, moved, turned - goes onto its partner at the same original place too, so a reversed race shows the
// reverse arrows exactly where the forward ones were put (a deleted forward piece's reverse one came back on the road).
// Missing partner edits are made at the track's load (before == nullptr); after a change the changed piece wins.
void sync_partners(const State *before) {
    const auto same = [](const SceneryEdit &a, const SceneryEdit &b) {
        return a.name == b.name && a.hidden == b.hidden && a.yaw == b.yaw && std::equal(a.orig, a.orig + 3, b.orig) && std::equal(a.pos, a.pos + 3, b.pos);
    };
    for (std::size_t k = 0, n = g.edits.size(); k < n; ++k) {
        const SceneryEdit e = g.edits[k];
        const std::string partner = reverse_partner(e.name);
        if (partner.empty()) continue;
        const bool now = before && std::none_of(before->edits.begin(), before->edits.end(), [&](const SceneryEdit &b) { return same(b, e); });
        if (SceneryEdit *pe = edit_for(key_of(partner, e.orig))) {
            if (now) pe->hidden = e.hidden, pe->yaw = e.yaw, std::copy(e.pos, e.pos + 3, pe->pos);
        } else {
            SceneryEdit c = e;
            c.name = partner;
            g.edits.push_back(c);
        }
    }
}

void changed(bool collision) {  // after a change: saved, applied, the collision rebuilt (barriers, pieces' own walls)
    sync_partners(g_undo.empty() ? nullptr : &g_undo.back());
    for (const SceneryEdit &e : g.edits) {
        const std::string k = key_of(e.name, e.orig);
        if (std::find(g_known.begin(), g_known.end(), k) == g_known.end()) g_known.push_back(k);
    }
    save_track();
    save_race();
    save_traffic();
    save_lines();
    save_cops();
    apply_edits();
    if (collision) native::barriers::reload_track_file();  // the collision built again at the next frame, with the barriers' walls
}

// ---- the scenery changes onto the game's instances ----

SceneryEdit *edit_for(const std::string &key) {
    for (SceneryEdit &e : g.edits)
        if (key_of(e.name, e.orig) == key) return &e;
    return nullptr;
}

// (2026-12-14) apply_edits' pass. Every 20 ticks each changed piece was looked for among every instance of every loaded
// section, and its edit among the edits by building each one's key: 30 pieces x 14,837 instances = 1.67 ms on the game
// thread in the lead's 16-car day drive (Palm City with his 30 changes), one frame in 20. During a pass the instances are
// walked ONCE: those whose x is in a 1 m bucket holding a piece's place (its original or where the editor put it) are
// tried against every piece with instances_of's own test and listed with the pieces they match, in the sections' order;
// instances_of then gives a piece its list (the name still compared there). A piece that moves an instance during the pass
// (a section loaded since: apply_piece) makes the lists stale: built again before the next piece asks. The edits by key
// in a map (the first of equal keys, as edit_for's walk). NFS_EDIT_APPLY=0: the walks as before; =check: both, a line
// when a piece's instances differ
struct EditPass {
    bool on = false, dirty = true;
    struct Piece {
        float orig[3] = {}, written[3] = {};
        std::vector<std::pair<std::uint32_t, std::uint32_t>> at;  // (the instance, its info) at either place
    };
    std::vector<Piece> pieces;
    std::unordered_map<std::string, SceneryEdit *> edits;
    std::vector<bool> buckets;
} g_pass;
int edit_pass_mode() {
    static const int mode = [] { const char *e = std::getenv("NFS_EDIT_APPLY"); return !e ? 1 : *e == '0' ? 0 : std::strcmp(e, "check") == 0 ? 2 : 1; }();
    return mode;
}
void pass_build() {
    g_pass.pieces.clear();
    float lo = 1e30f, hi = -1e30f;
    for (const std::string &key : g_known) {
        EditPass::Piece p;
        native::exact::scan(key.c_str() + key.rfind('@') + 1, "%f,%f,%f", &p.orig[0], &p.orig[1], &p.orig[2]);  // (as apply_piece reads it)
        const auto o = g_original.find(key);
        const bool have = o != g_original.end() && o->second.have;
        for (int k = 0; k < 3; ++k) p.written[k] = have ? o->second.written[k] : p.orig[k];
        lo = std::min({lo, p.orig[0], p.written[0]}), hi = std::max({hi, p.orig[0], p.written[0]});
        g_pass.pieces.push_back(p);
    }
    if (!(lo <= hi)) return;
    // the 1 m buckets of x from lo - 1 that hold a piece's place (0.06 either side: the test's 0.05 and the rounding)
    const float base = lo - 1.0f;
    const bool mapped = hi - lo < 1.0e6f;
    g_pass.buckets.assign(mapped ? static_cast<std::size_t>(hi - base) + 4 : 0, false);
    if (mapped)
        for (const EditPass::Piece &p : g_pass.pieces)
            for (const float x : {p.orig[0], p.written[0]})
                for (std::size_t b = static_cast<std::size_t>(x - 0.06f - base); b <= static_cast<std::size_t>(x + 0.06f - base); ++b) g_pass.buckets[b] = true;
    for (std::uint32_t i = 0; i < kSections; ++i) {
        const std::uint32_t header = guest::rd<std::uint32_t>(kSectionTable + 4u * i);
        if (!header) continue;
        const std::uint32_t instances = guest::rd<std::uint32_t>(header + 0x1C), infos = guest::rd<std::uint32_t>(header + 0x14);
        const std::int32_t count = guest::rd<std::int32_t>(header + 0x20);
        if (!instances || !infos || count <= 0 || count > 20000) continue;
        for (std::int32_t n = 0; n < count; ++n) {
            const std::uint32_t inst = instances + static_cast<std::uint32_t>(n) * 0x30u;
            const float x = guest::rd<float>(inst + 0x10);
            if (!(x >= lo - 0.5f && x <= hi + 0.5f)) continue;
            if (mapped && !g_pass.buckets[static_cast<std::size_t>(x - base)]) continue;
            const float y = guest::rd<float>(inst + 0x14), z = guest::rd<float>(inst + 0x18);
            const auto at = [&](const float q[3]) { return std::fabs(x - q[0]) < 0.05f && std::fabs(y - q[1]) < 0.05f && std::fabs(z - q[2]) < 0.05f; };
            for (EditPass::Piece &p : g_pass.pieces)
                if (at(p.orig) || at(p.written))
                    p.at.emplace_back(inst, infos + static_cast<std::uint32_t>(guest::rd<std::int16_t>(inst + 0x0C)) * 0x28u);
        }
    }
}

// the instances of a changed piece in the loaded sections: its name, at its original place or where the editor put it
std::vector<std::uint32_t> instances_walk(const std::string &name, const float orig[3], const float written[3]);
std::vector<std::uint32_t> instances_of(const std::string &name, const float orig[3], const float written[3]) {
    if (!g_pass.on) return instances_walk(name, orig, written);
    if (g_pass.dirty) pass_build(), g_pass.dirty = false;
    for (const EditPass::Piece &p : g_pass.pieces) {
        if (std::memcmp(p.orig, orig, sizeof p.orig) != 0 || std::memcmp(p.written, written, sizeof p.written) != 0) continue;
        std::vector<std::uint32_t> out;
        for (const auto &[inst, info] : p.at)
            if (solid_name(info_solid(info)) == name) out.push_back(inst);
        if (edit_pass_mode() == 2) {
            static unsigned long asked = 0, differ = 0;
            if (out != instances_walk(name, orig, written)) {
                if (differ++ < 20) std::fprintf(stderr, "[editor] NFS_EDIT_APPLY=check: %s's instances differ (%zu from the pass)\n", name.c_str(), out.size());
            }
            if (++asked % 3000 == 0) std::fprintf(stderr, "[editor] NFS_EDIT_APPLY=check: %lu pieces asked, %lu differ\n", asked, differ);
        }
        return out;
    }
    return instances_walk(name, orig, written);  // (a place the pass does not have: the walk)
}
std::vector<std::uint32_t> instances_walk(const std::string &name, const float orig[3], const float written[3]) {
    std::vector<std::uint32_t> out;
    for (std::uint32_t i = 0; i < kSections; ++i) {
        const std::uint32_t header = guest::rd<std::uint32_t>(kSectionTable + 4u * i);
        if (!header) continue;
        const std::uint32_t instances = guest::rd<std::uint32_t>(header + 0x1C), infos = guest::rd<std::uint32_t>(header + 0x14);
        const std::int32_t count = guest::rd<std::int32_t>(header + 0x20);
        if (!instances || !infos || count <= 0 || count > 20000) continue;
        for (std::int32_t n = 0; n < count; ++n) {
            const std::uint32_t inst = instances + static_cast<std::uint32_t>(n) * 0x30u;
            const float x = guest::rd<float>(inst + 0x10), y = guest::rd<float>(inst + 0x14), z = guest::rd<float>(inst + 0x18);
            const auto at = [&](const float p[3]) { return std::fabs(x - p[0]) < 0.05f && std::fabs(y - p[1]) < 0.05f && std::fabs(z - p[2]) < 0.05f; };
            if (!at(orig) && !at(written)) continue;
            const std::uint32_t info = infos + static_cast<std::uint32_t>(guest::rd<std::int16_t>(inst + 0x0C)) * 0x28u;
            if (solid_name(info_solid(info)) == name) out.push_back(inst);
        }
    }
    return out;
}

// the scenery tree of the instance's section grown to hold its new box: every node on the way from the root to it
// (SceneryTreeNode, 0x18 each at +0x24: BBoxMin / BBoxMax shorts, NumChildren +0x0C, ChildCodes[] +0x0E: >= 0 an
// instance, < 0 the node -code), so the game's culling does not drop a piece moved out of its old node's box
void grow_tree(std::uint32_t inst) {
    for (std::uint32_t i = 0; i < kSections; ++i) {
        const std::uint32_t header = guest::rd<std::uint32_t>(kSectionTable + 4u * i);
        if (!header) continue;
        const std::uint32_t first = guest::rd<std::uint32_t>(header + 0x1C);
        const std::int32_t count = guest::rd<std::int32_t>(header + 0x20);
        if (inst < first || inst >= first + static_cast<std::uint32_t>(std::max(count, 0)) * 0x30u) continue;
        const std::uint32_t nodes = guest::rd<std::uint32_t>(header + 0x24);
        const std::int32_t num = guest::rd<std::int32_t>(header + 0x28);
        if (!nodes || num <= 0 || num > 20000) return;
        std::int16_t box[6];
        for (std::uint32_t k = 0; k < 6; ++k) box[k] = guest::rd<std::int16_t>(inst + 2u * k);
        std::int32_t code = static_cast<std::int32_t>((inst - first) / 0x30u);  // the child code to look for: the instance, then each parent node
        for (int depth = 0; depth < 64; ++depth) {
            std::int32_t parent = -1;
            for (std::int32_t n = 0; n < num && parent < 0; ++n) {
                const std::uint32_t node = nodes + static_cast<std::uint32_t>(n) * 24u;
                const std::int32_t children = guest::rd<std::int16_t>(node + 0x0C);
                for (std::int32_t c = 0; c < children && c < 64; ++c)
                    if (guest::rd<std::int16_t>(node + 0x0E + 2u * static_cast<std::uint32_t>(c)) == code) {
                        parent = n;
                        break;
                    }
            }
            if (parent < 0) return;
            const std::uint32_t node = nodes + static_cast<std::uint32_t>(parent) * 24u;
            for (std::uint32_t k = 0; k < 3; ++k) {
                if (guest::rd<std::int16_t>(node + 2u * k) > box[k]) ps2::st16(node + 2u * k, static_cast<std::uint16_t>(box[k]));
                if (guest::rd<std::int16_t>(node + 6u + 2u * k) < box[3 + k]) ps2::st16(node + 6u + 2u * k, static_cast<std::uint16_t>(box[3 + k]));
            }
            if (parent == 0) return;  // the root
            code = -parent;
        }
        return;
    }
}

// one piece's state onto its instances: an edit's, or the game's own when there is none (undone)
void apply_piece(const std::string &key) {
    const std::size_t at = key.rfind('@');
    const std::string name = key.substr(0, at);
    float orig[3] = {};
    native::exact::scan(key.c_str() + at + 1, "%f,%f,%f", &orig[0], &orig[1], &orig[2]);
    Original &o = g_original[key];
    const SceneryEdit *e = nullptr;
    if (g_pass.on) {
        const auto found = g_pass.edits.find(key);
        e = found != g_pass.edits.end() ? found->second : nullptr;
    } else {
        e = edit_for(key);
    }
    for (const std::uint32_t inst : instances_of(name, orig, o.have ? o.written : orig)) {
        // (the first instance seen at its original place is as the game loaded it: the editor writes nothing before)
        const bool unchanged = std::fabs(guest::rd<float>(inst + 0x10) - orig[0]) < 0.05f && std::fabs(guest::rd<float>(inst + 0x14) - orig[1]) < 0.05f &&
                               std::fabs(guest::rd<float>(inst + 0x18) - orig[2]) < 0.05f;
        if (!o.have && unchanged) {
            for (std::uint32_t k = 0; k < 9; ++k) o.rows[k] = guest::rd<std::int16_t>(inst + 0x1C + 2u * k);
            for (std::uint32_t k = 0; k < 6; ++k) o.box[k] = guest::rd<std::int16_t>(inst + 2u * k);
            o.flags = guest::rd<std::uint16_t>(inst + 0x0E);
            o.have = true;
        }
        if (!o.have) continue;
        const bool hidden = e ? e->hidden : false;
        const float pos[3] = {e ? e->pos[0] : orig[0], e ? e->pos[1] : orig[1], e ? e->pos[2] : orig[2]};
        const float yaw = e ? e->yaw : 0.0f;
        ps2::st16(inst + 0x0E, static_cast<std::uint16_t>(hidden ? (o.flags | 0x10u) : o.flags));
        if (o.flags & 0x200) continue;  // world space (part of the ground): hidden or not, it stays where it is
        // rows turned about the upright (row vectors: R' = R Rz), the position, the box (the original box's corners
        // about the original position, turned, at the new one)
        const float c = std::cos(yaw), s = std::sin(yaw);
        for (std::uint32_t row = 0; row < 3; ++row) {
            const float x = static_cast<float>(o.rows[row * 3]), y = static_cast<float>(o.rows[row * 3 + 1]);
            ps2::st16(inst + 0x1C + 6u * row, static_cast<std::uint16_t>(static_cast<std::int16_t>(std::lround(x * c - y * s))));
            ps2::st16(inst + 0x1C + 6u * row + 2, static_cast<std::uint16_t>(static_cast<std::int16_t>(std::lround(x * s + y * c))));
            ps2::st16(inst + 0x1C + 6u * row + 4, static_cast<std::uint16_t>(o.rows[row * 3 + 2]));
        }
        for (std::uint32_t k = 0; k < 3; ++k)
            if (guest::rd<std::uint32_t>(inst + 0x10 + 4u * k) != std::bit_cast<std::uint32_t>(pos[k])) g_pass.dirty = true;  // (moved: the pass's lists are stale)
        for (std::uint32_t k = 0; k < 3; ++k) ps2::st32(inst + 0x10 + 4u * k, std::bit_cast<std::uint32_t>(pos[k]));
        float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
        for (int corner = 0; corner < 8; ++corner) {
            const float bx = static_cast<float>(o.box[(corner & 1) ? 3 : 0]) - orig[0], by = static_cast<float>(o.box[(corner & 2) ? 4 : 1]) - orig[1];
            const float bz = static_cast<float>(o.box[(corner & 4) ? 5 : 2]) - orig[2];
            const float w[3] = {bx * c - by * s + pos[0], bx * s + by * c + pos[1], bz + pos[2]};
            for (int k = 0; k < 3; ++k) lo[k] = std::min(lo[k], w[k]), hi[k] = std::max(hi[k], w[k]);
        }
        for (std::uint32_t k = 0; k < 3; ++k) {
            ps2::st16(inst + 2u * k, static_cast<std::uint16_t>(static_cast<std::int16_t>(std::floor(lo[k]))));
            ps2::st16(inst + 6u + 2u * k, static_cast<std::uint16_t>(static_cast<std::int16_t>(std::ceil(hi[k]))));
        }
        if (std::fabs(pos[0] - orig[0]) + std::fabs(pos[1] - orig[1]) + std::fabs(pos[2] - orig[2]) > 0.01f) grow_tree(inst);
    }
    for (int k = 0; k < 3; ++k) o.written[k] = e ? e->pos[k] : orig[k];
}

void apply_edits() {
    if (edit_pass_mode()) {
        g_pass.on = true, g_pass.dirty = true;
        g_pass.edits.clear();
        for (SceneryEdit &e : g.edits) g_pass.edits.emplace(key_of(e.name, e.orig), &e);
    }
    for (const std::string &key : g_known) apply_piece(key);
    g_pass.on = false;
}

// ---- the barrier pieces ----

// the tyre wall model: its long axis in its own space (from its mesh: the vertices' main direction across x / y, the
// game's piece is not built along an axis), its half length along it, its centre (along, across) and its foot
struct PieceModel {
    std::uint32_t model = 0;
    float angle = 0, half = 1, along = 0, across = 0, foot = 0;
};
std::vector<PieceModel> g_pieces;

PieceModel measure(std::uint32_t model, std::uint32_t solid) {
    PieceModel m;
    m.model = model;
    const SolidMesh *mesh = mesh_of(solid);
    double sx = 0, sy = 0, n = 0;
    float zlo = 1e9f;
    for (const StripMesh &st : mesh->strips)
        for (const Vertex &v : st.vertices) sx += v.x, sy += v.y, n += 1, zlo = std::min(zlo, v.z);
    if (n < 2) return m;
    const double mx = sx / n, my = sy / n;
    double cxx = 0, cyy = 0, cxy = 0;
    for (const StripMesh &st : mesh->strips)
        for (const Vertex &v : st.vertices) cxx += (v.x - mx) * (v.x - mx), cyy += (v.y - my) * (v.y - my), cxy += (v.x - mx) * (v.y - my);
    m.angle = static_cast<float>(0.5 * std::atan2(2 * cxy, cxx - cyy));
    const float ca = std::cos(m.angle), sa = std::sin(m.angle);
    float alo = 1e9f, ahi = -1e9f, plo = 1e9f, phi = -1e9f;
    for (const StripMesh &st : mesh->strips)
        for (const Vertex &v : st.vertices) {
            const float a = v.x * ca + v.y * sa, q = -v.x * sa + v.y * ca;
            alo = std::min(alo, a), ahi = std::max(ahi, a), plo = std::min(plo, q), phi = std::max(phi, q);
        }
    m.half = std::max(0.25f, (ahi - alo) / 2), m.along = (alo + ahi) / 2, m.across = (plo + phi) / 2, m.foot = zlo;
    std::fprintf(stderr, "[editor] tyre wall piece: %.2f long, its axis at %.1f degrees in its own space\n", 2 * m.half, m.angle * 57.29578f);
    return m;
}

// the loaded tyre wall model (found again when a section reload moved it)
const std::vector<PieceModel> &piece_models() {
    static int wait = 0;
    bool fresh = !g_pieces.empty();
    for (const PieceModel &m : g_pieces) {
        const std::uint32_t solid = guest::rd<std::uint32_t>(m.model + 0x0C);
        fresh = fresh && solid && solid_named(solid, "XS_TRACK_BARRIER");
    }
    if (fresh || wait-- > 0) return g_pieces;
    wait = 60;
    g_pieces.clear();
    for (std::uint32_t i = 0; i < kSections && g_pieces.empty(); ++i) {
        const std::uint32_t header = guest::rd<std::uint32_t>(kSectionTable + 4u * i);
        if (!header) continue;
        const std::uint32_t infos = guest::rd<std::uint32_t>(header + 0x14);
        const std::int32_t n = guest::rd<std::int32_t>(header + 0x18);
        for (std::int32_t k = 0; infos && k < n && k < 4000 && g_pieces.empty(); ++k) {
            std::uint32_t model = 0;
            const std::uint32_t solid = info_solid(infos + static_cast<std::uint32_t>(k) * 0x28u, &model);
            if (solid && solid_named(solid, "XS_TRACK_BARRIER")) g_pieces.push_back(measure(model, solid));
        }
    }
    if (g_pieces.empty()) {
        static int told = 0;
        if (told++ < 2) std::fprintf(stderr, "[editor] no tyre wall model (XS_TRACK_BARRIER) loaded on this track: placed barriers not drawn\n");
    }
    return g_pieces;
}

// a barrier's piece model: the tyre wall ("") or a model of the track by name (measured once per loaded model)
const PieceModel *piece_for(const std::string &name) {
    if (name.empty()) return piece_models().empty() ? nullptr : &g_pieces[0];
    static std::unordered_map<std::string, PieceModel> measured;
    const std::uint32_t model = model_named(name);
    if (!model) return nullptr;
    PieceModel &m = measured[name];
    if (m.model != model) m = measure(model, guest::rd<std::uint32_t>(model + 0x0C));
    return &m;
}

// the barrier tool's choice of piece: "" (the tyre wall) and the track's models named like blockers, R3 the next
std::vector<std::string> g_types = {""};
int g_type = 0;

void find_types() {
    static const char *const kWords[] = {"BARRIER", "CONE", "BLOCK", "JERSEY", "BARRICADE", "FENCE", "RAIL", "ROADBLOCK", "SAWHORSE"};
    g_types = {""};
    for (std::uint32_t i = 0; i < kSections; ++i) {
        const std::uint32_t header = guest::rd<std::uint32_t>(kSectionTable + 4u * i);
        if (!header) continue;
        const std::uint32_t infos = guest::rd<std::uint32_t>(header + 0x14);
        const std::int32_t n = guest::rd<std::int32_t>(header + 0x18);
        for (std::int32_t k = 0; infos && k < n && k < 4000; ++k) {
            const std::uint32_t solid = info_solid(infos + static_cast<std::uint32_t>(k) * 0x28u);
            if (!solid) continue;
            const std::string name = solid_name(solid);
            if (name.rfind("XS_TRACK_BARRIER", 0) == 0 || name.rfind("SHD", 0) == 0) continue;
            bool blocker = false;
            for (const char *w : kWords) blocker = blocker || name.find(w) != std::string::npos;
            if (blocker && std::find(g_types.begin(), g_types.end(), name) == g_types.end()) g_types.push_back(name);
        }
    }
    std::fprintf(stderr, "[editor] barrier pieces on this track: the tyre wall and %zu more\n", g_types.size() - 1);
    if (g_type >= static_cast<int>(g_types.size())) g_type = 0;
}

// the ground at (x, y) near height z: a ray down from above it through the pieces' own triangles; z when nothing is hit
float ground_at(float x, float y, float z, const std::vector<std::uint32_t> *skip = nullptr) {
    const float from[3] = {x, y, z + 6.0f}, down[3] = {0.0f, 0.0f, -1.0f};
    const Pick p = pick(from, down, skip);
    return p.instance && p.t < 20.0f ? from[2] - p.t : z;
}

}  // namespace

float ground_below(float x, float y, float z, float reach) {
    const float from[3] = {x, y, z}, down[3] = {0.0f, 0.0f, -1.0f};
    const Pick p = pick(from, down);
    return p.instance && p.t <= reach ? z - p.t : -1e30f;
}

namespace {

// a barrier's piece count (each about one piece long)
int pieces_of(const Barrier &b) {
    const float len = std::hypot(b.x1 - b.x0, b.y1 - b.y0);
    const PieceModel *m = piece_for(b.model);
    const float piece = m ? 2 * m->half : 4.0f;
    return std::max(1, static_cast<int>(std::lround(len / piece)));
}

// the ground at the barrier's piece ends
void ground_barrier(Barrier &b) {
    const int n = pieces_of(b);
    b.zs.clear();
    for (int k = 0; k <= n; ++k) {
        const float t = static_cast<float>(k) / static_cast<float>(n);
        b.zs.push_back(ground_at(b.x0 + (b.x1 - b.x0) * t, b.y0 + (b.y1 - b.y0) * t, b.z));
    }
}

// piece k's ends (x, y, ground z)
void piece_ends(const Barrier &b, int k, int n, float a[3], float e[3]) {
    const float t0 = static_cast<float>(k) / static_cast<float>(n), t1 = static_cast<float>(k + 1) / static_cast<float>(n);
    a[0] = b.x0 + (b.x1 - b.x0) * t0, a[1] = b.y0 + (b.y1 - b.y0) * t0;
    e[0] = b.x0 + (b.x1 - b.x0) * t1, e[1] = b.y0 + (b.y1 - b.y0) * t1;
    const bool have = static_cast<int>(b.zs.size()) == n + 1;
    a[2] = have ? b.zs[static_cast<std::size_t>(k)] : b.z;
    e[2] = have ? b.zs[static_cast<std::size_t>(k + 1)] : b.z;
}

// piece k's matrix: rows r (9) and position p. U along the piece (up its slope), V across (level), W up; the model's own
// axis turned onto U: rows r0 = cos a U - sin a V, r1 = sin a U + cos a V, r2 = W; its centre (along, across) at its foot
// onto the piece's middle on the ground
bool piece_matrix(const Barrier &b, int k, int n, float r[9], float p[3]) {
    const PieceModel *pm = piece_for(b.model);
    if (!pm) return false;
    const PieceModel &m = *pm;
    float a[3], e[3];
    piece_ends(b, k, n, a, e);
    float u[3] = {e[0] - a[0], e[1] - a[1], e[2] - a[2]};
    const float ul = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
    if (ul < 1e-4f) return false;
    for (float &c : u) c /= ul;
    const float vl = std::hypot(u[0], u[1]);
    if (vl < 1e-4f) return false;
    const float v[3] = {-u[1] / vl, u[0] / vl, 0.0f};
    const float w[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
    const float ca = std::cos(m.angle), sa = std::sin(m.angle);
    for (int c = 0; c < 3; ++c) r[c] = ca * u[c] - sa * v[c], r[3 + c] = sa * u[c] + ca * v[c], r[6 + c] = w[c];
    const float lx = m.along * ca - m.across * sa, ly = m.along * sa + m.across * ca;
    for (int c = 0; c < 3; ++c) p[c] = (a[c] + e[c]) / 2 - (lx * r[c] + ly * r[3 + c] + m.foot * w[c]);
    return true;
}

// a copy's matrix: the source's rows turned about the upright (R Rz), its position
void copy_matrix(const Copy &c, float r[9], float p[3]) {
    const float cy = std::cos(c.yaw), sy = std::sin(c.yaw);
    for (int row = 0; row < 3; ++row) {
        const float x = c.rows[row * 3], y = c.rows[row * 3 + 1];
        r[row * 3] = x * cy - y * sy, r[row * 3 + 1] = x * sy + y * cy, r[row * 3 + 2] = c.rows[row * 3 + 2];
    }
    for (int k = 0; k < 3; ++k) p[k] = c.pos[k];
}

// the copies moved / turned / deleted with copy i: its set's pieces (group > 0), else itself
std::vector<int> group_of(int i) {
    std::vector<int> out;
    if (i < 0 || i >= static_cast<int>(g.copies.size())) return out;
    const int grp = g.copies[static_cast<std::size_t>(i)].group;
    if (grp <= 0) return {i};
    for (int k = 0; k < static_cast<int>(g.copies.size()); ++k)
        if (g.copies[static_cast<std::size_t>(k)].group == grp) out.push_back(k);
    return out;
}

// ---- the crosshair's target ----

enum Kind { kNone, kScenery, kBarrier, kCopy };
struct Target {
    Kind kind = kNone;
    Pick scenery;     // kScenery
    int index = -1;   // kBarrier / kCopy
    float t = 0;      // the ray's distance to it
    float hit[3] = {};
};
Target g_target;

// what the editor is carrying: a grabbed thing (MOVE), a copy to place (COPY)
struct Grab {
    Kind kind = kNone;
    std::string key;       // kScenery: its edit's key
    int index = -1;        // kBarrier / kCopy
    float lift = 0;        // its height over the ground under it when grabbed, plus the D-pad's
    std::vector<std::uint32_t> skip;  // kScenery: its instances (the crosshair looks through them)
    State before;          // circle: back to this
};
Grab g_grab;
bool g_carrying = false;  // COPY: g_carry follows the crosshair
Copy g_carry;
float g_carry_lift = 0;

void forget_grab() {
    g_grab = Grab{};
    g_carrying = false;
}

// the nearest of the scenery piece, the placed barriers' pieces and the copies along the ray (skipping what is carried)
Target aim(const float eye[3], const float dir[3]) {
    Target best;
    const Pick p = pick(eye, dir, g_grab.kind == kScenery ? &g_grab.skip : nullptr);
    if (p.instance) best.kind = kScenery, best.scenery = p, best.t = p.t;
    {
        for (int i = 0; i < static_cast<int>(g.barriers.size()); ++i) {
            if (g_grab.kind == kBarrier && g_grab.index == i) continue;
            const Barrier &b = g.barriers[static_cast<std::size_t>(i)];
            const PieceModel *pm = piece_for(b.model);
            if (!pm) continue;
            const std::uint32_t solid = guest::rd<std::uint32_t>(pm->model + 0x0C);
            const int n = pieces_of(b);
            for (int k = 0; k < n; ++k) {
                float r[9], q[3];
                if (!piece_matrix(b, k, n, r, q)) continue;
                const float t = ray_mesh(solid, r, q, eye, dir);
                if (t > 0.0f && (best.kind == kNone || t < best.t)) best = Target{}, best.kind = kBarrier, best.index = i, best.t = t;
            }
        }
    }
    for (int i = 0; i < static_cast<int>(g.copies.size()); ++i) {
        if (g_grab.kind == kCopy && g_grab.index >= 0 && g_grab.index < static_cast<int>(g.copies.size()) &&
            (g_grab.index == i || (g.copies[static_cast<std::size_t>(i)].group > 0 && g.copies[static_cast<std::size_t>(i)].group == g.copies[static_cast<std::size_t>(g_grab.index)].group)))
            continue;
        const std::uint32_t model = model_named(g.copies[static_cast<std::size_t>(i)].name);
        if (!model) continue;
        float r[9], q[3];
        copy_matrix(g.copies[static_cast<std::size_t>(i)], r, q);
        const float t = ray_mesh(guest::rd<std::uint32_t>(model + 0x0C), r, q, eye, dir);
        if (t > 0.0f && (best.kind == kNone || t < best.t)) best = Target{}, best.kind = kCopy, best.index = i, best.t = t;
    }
    for (int k = 0; k < 3; ++k) best.hit[k] = eye[k] + dir[k] * best.t;
    return best;
}

// ---- drawing: the barriers and copies into the views' draw lists ----

struct Lit {
    float x, y, z;
    std::uint32_t model, colour;  // GpuDraw::highlight
};
constexpr std::uint32_t kYellow = 0x80000000u, kGreen = 0x8030E040u, kWhite = 0x80F0F0F0u, kCheckpoint = 0x8020C0F0u, kOffGate = 0x80505050u, kNoSplit = 0x80F0A020u;  // (no split time: orange)
std::vector<Lit> g_lit;  // the draws lit this frame (the crosshair's barrier / copy, the previews)
Barrier g_preview{};
Gate g_race_preview{};
bool g_previewing = false;
float g_length = 12.0f, g_turn = 0.0f;  // the barrier preview's length and its turn from across the view (radians)
std::chrono::steady_clock::time_point g_flash_until{};  // placed: the preview unlit until then

// one model at rows r / position p into a cull info's draw list: (model | 1, matrix in frame memory), as DrawAScenery adds
bool append_draw(std::uint32_t info, std::uint32_t model, const float r[9], const float p[3], std::uint32_t colour) {
    constexpr std::uint32_t kInfoCurrent = 0x8C, kInfoTop = 0x90;
    const std::uint32_t cur = guest::rd<std::uint32_t>(info + kInfoCurrent);
    if (cur + 8 > guest::rd<std::uint32_t>(info + kInfoTop)) return false;
    const std::uint32_t at = guest::rd<std::uint32_t>(game::CurrentBufferPos);
    if (at + 64u >= guest::rd<std::uint32_t>(game::CurrentBufferEnd)) return false;
    ps2::st32(game::CurrentBufferPos, at + 64u);
    const float mat[16] = {r[0], r[1], r[2], 0, r[3], r[4], r[5], 0, r[6], r[7], r[8], 0, p[0], p[1], p[2], 1};
    for (std::uint32_t q = 0; q < 16; ++q) ps2::st32(at + 4u * q, std::bit_cast<std::uint32_t>(mat[q]));
    ps2::st32(cur, model + 1);
    ps2::st32(cur + 4, at);
    ps2::st32(info + kInfoCurrent, cur + 8);
    if (colour) g_lit.push_back({p[0], p[1], p[2], model, colour});
    return true;
}

void append_barrier(std::uint32_t info, const Barrier &b, bool lit) {
    const PieceModel *m = piece_for(b.model);
    if (std::hypot(b.x1 - b.x0, b.y1 - b.y0) < 0.5f || !m) return;
    const int n = pieces_of(b);
    for (int k = 0; k < n; ++k) {
        float r[9], p[3];
        if (piece_matrix(b, k, n, r, p) && !append_draw(info, m->model, r, p, lit ? kYellow : 0u)) return;
    }
}

// (the lead 2026-12-10) the game's arrow barriers come in pairs at one place - XS_TRACK_BARRIER BW / FW and BBW / BFW, the
// B one ExcludeFlags 8 (hidden in forward races: the view's exclude flags, EcstasyE.c, 8 forward / 4 backward), its F
// partner 4 - so the arrows point the way of the race. A copy is drawn in every race: in a reversed one it is drawn as its
// partner, at the copy's own place and turn (the lead places the one for his track's forward way). "" for any other model
// the race running reversed: TrackPathManager::ReverseTrackDirection (TheTrackPathManager +4, set by the race's own setup);
// TheRaceParameters' TrackDirection is the menus' and read 0 in the lead's reversed debug race (his copied arrows stayed)
bool race_reversed() {
    return guest::rd<std::uint8_t>(game::TheTrackPathManager + 4) != 0 || guest::rd<std::uint32_t>(game::TheRaceParameters_TrackDirection) != 0;
}

std::string reverse_partner(const std::string &name) {
    static const std::string kPrefix = "XS_TRACK_BARRIER";
    if (name.compare(0, kPrefix.size(), kPrefix) != 0) return "";
    std::string out = name;
    const std::size_t at = kPrefix.size();
    if (name.compare(at, 3, "BBW") == 0) out[at + 1] = 'F';
    else if (name.compare(at, 3, "BFW") == 0) out[at + 1] = 'B';
    else if (name.compare(at, 2, "BW") == 0) out[at] = 'F';
    else if (name.compare(at, 2, "FW") == 0) out[at] = 'B';
    else return "";
    return out;
}

void append_copy(std::uint32_t info, const Copy &c, bool lit) {
    const std::uint32_t model = model_named(c.name);
    if (!model) return;
    float r[9], p[3];
    copy_matrix(c, r, p);
    // (the lead 2026-12-11: "when in reverse those arrow barriers are flipped 180 degrees in placement") a copied arrow
    // barrier (XS_TRACK_BARRIER BW / FW / BBW / BFW) in a reversed race: turned half way round about the upright through its
    // own centre (its mesh's middle) - the arrows point the other way, the piece stays where he put it
    if (!reverse_partner(c.name).empty() && race_reversed()) {
        static std::unordered_map<std::uint32_t, std::array<float, 3>> centres;
        auto it = centres.find(model);
        if (it == centres.end()) {
            std::array<float, 3> cm{0, 0, 0};
            if (const std::uint32_t solid = guest::rd<std::uint32_t>(model + 0x0C))
                if (const SolidMesh *mesh = mesh_of(solid)) {
                    double sx = 0, sy = 0, sz = 0, n = 0;
                    for (const StripMesh &st : mesh->strips)
                        for (const Vertex &v : st.vertices) sx += v.x, sy += v.y, sz += v.z, n += 1;
                    if (n > 0) cm = {static_cast<float>(sx / n), static_cast<float>(sy / n), static_cast<float>(sz / n)};
                }
            it = centres.emplace(model, cm).first;
        }
        const auto &cm = it->second;
        const float wx = cm[0] * r[0] + cm[1] * r[3] + cm[2] * r[6], wy = cm[0] * r[1] + cm[1] * r[4] + cm[2] * r[7];
        for (int row = 0; row < 3; ++row) r[row * 3] = -r[row * 3], r[row * 3 + 1] = -r[row * 3 + 1];
        p[0] += 2 * wx, p[1] += 2 * wy;  // (the centre where it was: c + R c = c' + R' c, R' = -R in x / y)
    }
    append_draw(info, model, r, p, lit ? kYellow : 0u);
}

// the scenery piece lit (under the crosshair, or being moved): its instances' models and positions, worked out once a
// tick for highlight() (asked at every model draw)
struct LitScene {
    std::uint32_t models[3] = {};
    float pos[3] = {};
    bool world = false;
};
std::vector<LitScene> g_lit_scene;
void unlight() { g_lit_scene.clear(); }

void light_scenery(const std::vector<std::uint32_t> &insts) {
    g_lit_scene.clear();
    for (const std::uint32_t inst : insts)
        for (std::uint32_t i = 0; i < kSections; ++i) {
            const std::uint32_t header = guest::rd<std::uint32_t>(kSectionTable + 4u * i);
            if (!header) continue;
            const std::uint32_t first = guest::rd<std::uint32_t>(header + 0x1C);
            const std::int32_t count = guest::rd<std::int32_t>(header + 0x20);
            if (inst < first || inst >= first + static_cast<std::uint32_t>(std::max(count, 0)) * 0x30u) continue;
            const std::uint32_t info = guest::rd<std::uint32_t>(header + 0x14) + static_cast<std::uint32_t>(guest::rd<std::int16_t>(inst + 0x0C)) * 0x28u;
            LitScene l;
            for (std::uint32_t level = 0; level < 3; ++level) l.models[level] = guest::rd<std::uint32_t>(info + 0x14 + 4u * level);
            for (std::uint32_t k = 0; k < 3; ++k) l.pos[k] = guest::rd<float>(inst + 0x10 + 4u * k);
            l.world = (guest::rd<std::int16_t>(inst + 0x0E) & 0x200) != 0;
            g_lit_scene.push_back(l);
            break;
        }
}

// ---- the tools ----

float yaw_of(const float dir[3]) { return std::atan2(dir[1], dir[0]); }

// a barrier end snapped to another barrier's end within 3 units
void snap_end(float &x, float &y, int not_this = -1) {
    float best = 3.0f;
    for (int i = 0; i < static_cast<int>(g.barriers.size()); ++i) {
        if (i == not_this) continue;
        const Barrier &b = g.barriers[static_cast<std::size_t>(i)];
        for (const auto &[ex, ey] : {std::pair{b.x0, b.y0}, std::pair{b.x1, b.y1}}) {
            const float d = std::hypot(ex - x, ey - y);
            if (d < best) best = d, x = ex, y = ey;
        }
    }
}

// the barrier the tool would place now: centred where the crosshair meets the ground, across the view (turned by
// g_turn), its ends snapped, each piece end on the ground under it
void update_preview(const float dir[3]) {
    g_previewing = g_active && g_tool == kToolBarrier && g_target.kind != kNone;
    if (!g_previewing) return;
    const float yaw = yaw_of(dir) + 1.5707963f + g_turn;
    const float ax = std::cos(yaw) * g_length / 2, ay = std::sin(yaw) * g_length / 2;
    g_preview = Barrier{g_target.hit[0] - ax, g_target.hit[1] - ay, g_target.hit[0] + ax, g_target.hit[1] + ay, g_target.hit[2], {}, g_types[static_cast<std::size_t>(g_type)]};
    snap_end(g_preview.x0, g_preview.y0);
    snap_end(g_preview.x1, g_preview.y1);
    piece_models();
    ground_barrier(g_preview);
}

// the grid (R3 in MOVE / COPY / TURN): places on whole units, turns in 15 degree steps
bool g_grid = false;
void snap(float p[3]) {
    if (g_grid) p[0] = std::round(p[0]), p[1] = std::round(p[1]);
}
float snap_yaw(float yaw) { return g_grid ? std::round(yaw / (15 * kDegree)) * (15 * kDegree) : yaw; }

// how far a copy's lowest point is under its origin (its mesh's vertices through its rows; the turn about the upright
// does not change it): placed at (surface - this), the bottom of the model sits on what the crosshair hits
float foot_of(const Copy &c) {
    const std::uint32_t model = model_named(c.name);
    if (!model) return 0.0f;
    float lo = 1e9f;
    for (const StripMesh &st : mesh_of(guest::rd<std::uint32_t>(model + 0x0C))->strips)
        for (const Vertex &v : st.vertices) lo = std::min(lo, v.x * c.rows[2] + v.y * c.rows[5] + v.z * c.rows[8]);
    return lo > 1e8f ? 0.0f : lo;
}

// the edit for a scenery piece (made when it has none yet)
SceneryEdit &edit_of(const Pick &p) {
    const float orig[3] = {guest::rd<float>(p.instance + 0x10), guest::rd<float>(p.instance + 0x14), guest::rd<float>(p.instance + 0x18)};
    for (SceneryEdit &e : g.edits)  // (an instance the editor moved stands at its edit's pos)
        if (e.name == p.name && ((std::fabs(e.pos[0] - orig[0]) < 0.05f && std::fabs(e.pos[1] - orig[1]) < 0.05f && std::fabs(e.pos[2] - orig[2]) < 0.05f) ||
                                 (std::fabs(e.orig[0] - orig[0]) < 0.05f && std::fabs(e.orig[1] - orig[1]) < 0.05f && std::fabs(e.orig[2] - orig[2]) < 0.05f)))
            return e;
    SceneryEdit e;
    e.name = p.name;
    for (int k = 0; k < 3; ++k) e.orig[k] = orig[k], e.pos[k] = orig[k];
    g.edits.push_back(e);
    return g.edits.back();
}

bool world_space(const Pick &p) { return (guest::rd<std::int16_t>(p.instance + 0x0E) & 0x200) != 0; }

void tool_delete(std::uint16_t down) {
    if (!(down & kCross)) return;
    if (g_target.kind == kScenery) {
        remember();
        edit_of(g_target.scenery).hidden = true;
        std::fprintf(stderr, "[editor] deleted %s (section %d, piece %d)\n", g_target.scenery.name.c_str(), g_target.scenery.section, g_target.scenery.index);
        changed(true);
    } else if (g_target.kind == kBarrier) {
        remember();
        g.barriers.erase(g.barriers.begin() + g_target.index);
        changed(true);
    } else if (g_target.kind == kCopy) {
        remember();
        std::vector<int> gone = group_of(g_target.index);
        std::sort(gone.rbegin(), gone.rend());
        for (const int k : gone) g.copies.erase(g.copies.begin() + k);
        changed(true);
    }
}

void tool_turn(std::uint16_t down) {
    const float step = (down & kLeft) ? 15 * kDegree : (down & kRight) ? -15 * kDegree : (down & kUp) ? kDegree : (down & kDown) ? -kDegree : 0.0f;
    if (step == 0.0f || g_target.kind == kNone) return;
    if (g_target.kind == kScenery) {
        if (world_space(g_target.scenery)) return note("PART OF THE GROUND");
        remember();
        SceneryEdit &e = edit_of(g_target.scenery);
        e.yaw = snap_yaw(e.yaw + step);
        changed(true);
    } else if (g_target.kind == kBarrier) {
        remember();
        Barrier &b = g.barriers[static_cast<std::size_t>(g_target.index)];
        const float cx = (b.x0 + b.x1) / 2, cy = (b.y0 + b.y1) / 2, c = std::cos(step), s = std::sin(step);
        for (auto [x, y] : {std::pair{&b.x0, &b.y0}, std::pair{&b.x1, &b.y1}}) {
            const float dx = *x - cx, dy = *y - cy;
            *x = cx + dx * c - dy * s, *y = cy + dx * s + dy * c;
        }
        ground_barrier(b);
        changed(true);
    } else if (g_target.kind == kCopy) {
        remember();
        const std::vector<int> members = group_of(g_target.index);
        float mx = 0, my = 0;
        for (const int k : members) mx += g.copies[static_cast<std::size_t>(k)].pos[0], my += g.copies[static_cast<std::size_t>(k)].pos[1];
        mx /= static_cast<float>(members.size()), my /= static_cast<float>(members.size());
        const float c = std::cos(step), sn = std::sin(step);
        for (const int k : members) {  // (a set turns about its middle, each piece with it)
            Copy &cp = g.copies[static_cast<std::size_t>(k)];
            const float dx = cp.pos[0] - mx, dy = cp.pos[1] - my;
            if (members.size() > 1) cp.pos[0] = mx + dx * c - dy * sn, cp.pos[1] = my + dx * sn + dy * c;
            cp.yaw = members.size() > 1 ? cp.yaw + step : snap_yaw(cp.yaw + step);
        }
        changed(true);
    }
}

void tool_move(std::uint16_t down) {
    if (g_grab.kind == kNone) {
        if (!(down & kCross) || g_target.kind == kNone) return;
        Grab grab;
        grab.before = g;
        if (g_target.kind == kScenery) {
            if (world_space(g_target.scenery)) return note("PART OF THE GROUND");
            const SceneryEdit &e = edit_of(g_target.scenery);
            grab.kind = kScenery, grab.key = key_of(e.name, e.orig);
            {  // (the lead: as COPY - its lowest point on what the crosshair hits; its rows as they stand now)
                Copy probe;
                probe.name = e.name;
                float q[3];
                instance_matrix(g_target.scenery.instance, probe.rows, q);
                grab.lift = -foot_of(probe);
            }
            changed(true);  // (its original taken)
            grab.skip = instances_of(e.name, e.orig, e.pos);
        } else if (g_target.kind == kBarrier) {
            grab.kind = kBarrier, grab.index = g_target.index;
        } else {
            const Copy &c = g.copies[static_cast<std::size_t>(g_target.index)];
            float lowest = 1e9f;  // (a set: its lowest piece on the ground, the grabbed one at its height above it)
            for (const int k : group_of(g_target.index)) {
                Copy probe = g.copies[static_cast<std::size_t>(k)];
                probe.yaw = 0;
                lowest = std::min(lowest, probe.pos[2] + foot_of(probe));
            }
            grab.kind = kCopy, grab.index = g_target.index, grab.lift = c.pos[2] - lowest;
        }
        g_undo.push_back(grab.before);
        g_grab = std::move(grab);
        return;
    }
    if (down & kUp) g_grab.lift += 0.25f;
    if (down & kDown) g_grab.lift -= 0.25f;
    if (down & kCircle) {  // put back
        g = g_grab.before;
        g_undo.pop_back();
        const bool barrier = g_grab.kind == kBarrier;
        forget_grab();
        changed(barrier);
        return;
    }
    // it follows the crosshair (where the ray meets something else)
    if (g_target.kind != kNone) {
        if (g_grab.kind == kScenery) {
            if (SceneryEdit *e = edit_for(g_grab.key)) {
                e->pos[0] = g_target.hit[0], e->pos[1] = g_target.hit[1], e->pos[2] = g_target.hit[2] + g_grab.lift;
                snap(e->pos);
                apply_piece(g_grab.key);
                g_grab.skip = instances_of(e->name, e->orig, e->pos);
            }
        } else if (g_grab.kind == kBarrier && g_grab.index < static_cast<int>(g.barriers.size())) {
            Barrier &b = g.barriers[static_cast<std::size_t>(g_grab.index)];
            const float dx = g_target.hit[0] - (b.x0 + b.x1) / 2, dy = g_target.hit[1] - (b.y0 + b.y1) / 2;
            b.x0 += dx, b.x1 += dx, b.y0 += dy, b.y1 += dy, b.z = g_target.hit[2];
            ground_barrier(b);
        } else if (g_grab.kind == kCopy && g_grab.index < static_cast<int>(g.copies.size())) {
            Copy &c = g.copies[static_cast<std::size_t>(g_grab.index)];
            const float was[3] = {c.pos[0], c.pos[1], c.pos[2]};
            c.pos[0] = g_target.hit[0], c.pos[1] = g_target.hit[1], c.pos[2] = g_target.hit[2] + g_grab.lift;
            snap(c.pos);
            for (const int k : group_of(g_grab.index))  // (a set's other pieces move with it)
                if (k != g_grab.index)
                    for (int a = 0; a < 3; ++a) g.copies[static_cast<std::size_t>(k)].pos[a] += c.pos[a] - was[a];
        }
    }
    if (down & kCross) {  // dropped
        const bool barrier = g_grab.kind == kBarrier;
        forget_grab();
        changed(barrier);
    }
}

// the palette: one of each model the loaded track places with a matrix of its own (not part of the ground, not a shadow
// decal), its rotation and place from a piece of it (the copy's collision comes from there), sorted by name
struct PaletteEntry {
    std::string name;
    float rows[9], src[3];
};
std::vector<PaletteEntry> g_palette;

void find_palette() {
    g_palette.clear();
    for (std::uint32_t i = 0; i < kSections; ++i) {
        const std::uint32_t header = guest::rd<std::uint32_t>(kSectionTable + 4u * i);
        if (!header) continue;
        const std::uint32_t instances = guest::rd<std::uint32_t>(header + 0x1C), infos = guest::rd<std::uint32_t>(header + 0x14);
        const std::int32_t count = guest::rd<std::int32_t>(header + 0x20);
        if (!instances || !infos || count <= 0 || count > 20000) continue;
        for (std::int32_t n = 0; n < count; ++n) {
            const std::uint32_t inst = instances + static_cast<std::uint32_t>(n) * 0x30u;
            if (guest::rd<std::int16_t>(inst + 0x0E) & 0x200) continue;
            const std::string name = solid_name(info_solid(infos + static_cast<std::uint32_t>(guest::rd<std::int16_t>(inst + 0x0C)) * 0x28u));
            if (name.empty() || name.rfind("SHD", 0) == 0) continue;
            if (std::any_of(g_palette.begin(), g_palette.end(), [&](const PaletteEntry &e) { return e.name == name; })) continue;
            PaletteEntry e;
            e.name = name;
            instance_matrix(inst, e.rows, e.src);
            g_palette.push_back(e);
        }
    }
    std::sort(g_palette.begin(), g_palette.end(), [](const PaletteEntry &a, const PaletteEntry &b) { return a.name < b.name; });
    std::fprintf(stderr, "[editor] palette: %zu models on this track\n", g_palette.size());
}

// ---- the item picker (the lead, 2026-11-17: "build the item selector UI"; the groups from scripts/scenery_audit.py) ----
// the categories by the solid's name ("^X" starts with X, else X anywhere), first match wins; ground / road / terrain /
// water, shadow decals and hidden helpers are left out of the picker (they cannot be placed as pieces)
struct Category {
    const char *title;
    std::vector<const char *> patterns;
    bool shown;
};
const std::vector<Category> &categories() {
    static const std::vector<Category> list = {
        {"HIDDEN", {"COLLISION", "COLLISIOIN", "INVIS"}, false},
        {"SHADOWS", {"^SHD"}, false},
        {"ROAD", {"^RD_", "^RDDRT", "^DIRTRD", "ROADLINES", "STARTLINE", "^TRACK"}, false},
        {"TERRAIN", {"^TRN", "^BEACH2", "MOUNTAIN", "^GRASS", "COMPLEXDIRT"}, false},
        {"BARRIERS AND BLOCKERS", {"BARRIER", "CEMBAR", "CONSTBARR", "BARRELL", "HEDGEHOG", "CONE", "SAWHORSE", "JERSEY"}, true},
        {"SIGNS AND BANNERS", {"SIGN", "BANNER", "BILLBOARD", "^XS_CHEVR", "^XS_CURVE", "^XS_CURVY", "DONOTENTER", "^XS_LANE", "RIGHTOFISLAND",
                               "ROCKFALL", "^XS_15FT", "^XS_S60", "^XF_FLAG", "LONGBOARD"}, true},
        {"LIGHTS AND POLES", {"LIGHT", "LAMP", "LITEBEAM", "^POST", "STAIRPOST", "POLE", "ANTENNA", "TRAFFIC"}, true},
        {"BRIDGES AND SUPPORTS", {"BRIDGE", "TUNNEL", "SUPORT", "SUPPORT", "PILLAR", "TNR_"}, true},
        {"TREES AND PLANTS", {"^XT", "PALM", "BUSH", "HEDG", "TREE", "PLANT", "FLWR", "CANOPY"}, true},
        {"BUILDINGS", {"^XB_", "^XH_", "^KT_B", "^LI_B", "^ST_", "^STAD_", "MANSION", "OFFICE", "HOTEL", "BUILDING", "HOUSE", "SHACK", "HUT",
                       "TOWER", "COMPLEX", "COURTYARD", "BOARDWALK"}, true},
        {"WALLS AND FENCES", {"^XW", "^COH_", "FENCE", "RAIL", "WALL", "CHAINLINK", "STEP", "STAIR"}, true},
        {"WATER AND SKY", {"WATER", "SKY", "OCEAN", "RIVER"}, false},
        {"STREET PROPS", {"^XS_", "^XSU_", "CRATE", "FISH", "MAILBOX", "UMBRELLA", "SCUL", "TROPIC"}, true},
        {"OTHER", {""}, true},
    };
    return list;
}
int category_of(const std::string &name) {
    const std::vector<Category> &list = categories();
    for (int k = 0; k < static_cast<int>(list.size()); ++k)
        for (const char *p : list[static_cast<std::size_t>(k)].patterns)
            if (p[0] == '^' ? name.rfind(p + 1, 0) == 0 : name.find(p) != std::string::npos) return k;
    return static_cast<int>(list.size()) - 1;
}

// ---- sets (the lead: "assets need to be grouped" - the bridge's legs, U cables and hangers, the tunnel's walls, ceiling
// and lights are separate models): every structure piece of the loaded track (a name with BRIDGE, TUNNEL, TNR, ARCH,
// SUPPORT, PILLAR, CABLE, ROPE, BEAM) joined with the structure pieces whose boxes touch it (3 units), each group as the
// game placed it: its pieces' own rows and their places from the group's anchor (the middle of its boxes, at their foot)
struct SetPiece {
    std::string name;
    float rows[9], rel[3], src[3];
};
struct PieceSet {
    std::string title;
    std::vector<SetPiece> pieces;
    float size = 0;
};
std::vector<PieceSet> g_sets;

void find_sets() {
    static const char *const kWords[] = {"BRIDGE", "TUNNEL", "TNR", "ARCH", "SUPORT", "SUPPORT", "PILLAR", "CABLE", "ROPE", "BEAM"};
    struct Inst {
        std::string name;
        float rows[9], pos[3], lo[3], hi[3];
    };
    std::vector<Inst> found;
    for (std::uint32_t i = 0; i < kSections; ++i) {
        const std::uint32_t header = guest::rd<std::uint32_t>(kSectionTable + 4u * i);
        if (!header) continue;
        const std::uint32_t instances = guest::rd<std::uint32_t>(header + 0x1C), infos = guest::rd<std::uint32_t>(header + 0x14);
        const std::int32_t count = guest::rd<std::int32_t>(header + 0x20);
        if (!instances || !infos || count <= 0 || count > 20000) continue;
        for (std::int32_t n = 0; n < count; ++n) {
            const std::uint32_t inst = instances + static_cast<std::uint32_t>(n) * 0x30u;
            if (guest::rd<std::uint16_t>(inst + 0x0E) & 0x210u) continue;  // part of the ground, or hidden
            const std::string name = solid_name(info_solid(infos + static_cast<std::uint32_t>(guest::rd<std::int16_t>(inst + 0x0C)) * 0x28u));
            bool structure = false;
            for (const char *w : kWords) structure = structure || name.find(w) != std::string::npos;
            if (!structure || name.rfind("SHD", 0) == 0) continue;
            Inst in;
            in.name = name;
            instance_matrix(inst, in.rows, in.pos);
            for (std::uint32_t k = 0; k < 3; ++k)
                in.lo[k] = static_cast<float>(guest::rd<std::int16_t>(inst + 2u * k)), in.hi[k] = static_cast<float>(guest::rd<std::int16_t>(inst + 6u + 2u * k));
            bool twin = false;  // (the far-away copy sections hold the same pieces again)
            for (const Inst &o : found)
                twin = twin || (o.name == name && std::fabs(o.pos[0] - in.pos[0]) < 0.1f && std::fabs(o.pos[1] - in.pos[1]) < 0.1f && std::fabs(o.pos[2] - in.pos[2]) < 0.1f);
            if (!twin) found.push_back(in);
        }
    }
    // joined by touching boxes (union-find)
    std::vector<int> root(found.size());
    for (std::size_t k = 0; k < found.size(); ++k) root[k] = static_cast<int>(k);
    const auto top = [&](int k) {
        while (root[static_cast<std::size_t>(k)] != k) k = root[static_cast<std::size_t>(k)] = root[static_cast<std::size_t>(root[static_cast<std::size_t>(k)])];
        return k;
    };
    constexpr float kGap = 3.0f;
    for (std::size_t a = 0; a < found.size(); ++a)
        for (std::size_t b = a + 1; b < found.size(); ++b) {
            bool touch = true;
            for (int k = 0; k < 3 && touch; ++k) touch = found[a].lo[k] <= found[b].hi[k] + kGap && found[b].lo[k] <= found[a].hi[k] + kGap;
            if (touch) root[static_cast<std::size_t>(top(static_cast<int>(a)))] = top(static_cast<int>(b));
        }
    std::vector<std::vector<int>> groups(found.size());
    for (std::size_t k = 0; k < found.size(); ++k) groups[static_cast<std::size_t>(top(static_cast<int>(k)))].push_back(static_cast<int>(k));
    g_sets.clear();
    for (const std::vector<int> &grp : groups) {
        if (grp.size() < 2) continue;
        PieceSet set;
        float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
        bool bridge = false, tunnel = false;
        for (const int k : grp) {
            const Inst &in = found[static_cast<std::size_t>(k)];
            for (int a = 0; a < 3; ++a) lo[a] = std::min(lo[a], in.lo[a]), hi[a] = std::max(hi[a], in.hi[a]);
            for (const char *w : {"BRIDGE", "CABLE", "ROPE", "BEAM", "ARCH"}) bridge = bridge || in.name.find(w) != std::string::npos;
            for (const char *w : {"TUNNEL", "TNR"}) tunnel = tunnel || in.name.find(w) != std::string::npos;
        }
        const float anchor[3] = {(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, lo[2]};
        for (const int k : grp) {
            const Inst &in = found[static_cast<std::size_t>(k)];
            SetPiece piece;
            piece.name = in.name;
            std::copy(in.rows, in.rows + 9, piece.rows);
            for (int a = 0; a < 3; ++a) piece.rel[a] = in.pos[a] - anchor[a], piece.src[a] = in.pos[a];
            set.pieces.push_back(piece);
        }
        set.size = std::max(hi[0] - lo[0], hi[1] - lo[1]);
        set.title = std::string(tunnel ? "TUNNEL" : bridge ? "BRIDGE" : "STRUCTURE") + "  " + std::to_string(grp.size()) + " PIECES";
        g_sets.push_back(std::move(set));
    }
    std::sort(g_sets.begin(), g_sets.end(), [](const PieceSet &a, const PieceSet &b) { return a.pieces.size() > b.pieces.size(); });
    std::fprintf(stderr, "[editor] sets: %zu (from %zu structure pieces)\n", g_sets.size(), found.size());
}

struct Picker {
    bool open = false;
    std::vector<int> cats;                     // the categories with pieces (index into categories())
    std::vector<std::vector<int>> items;       // per category: its palette entries
    int cat = 0, sel = 0;
};
Picker g_picker;

void open_picker() {
    find_palette();
    g_picker.cats.clear(), g_picker.items.clear();
    std::vector<std::vector<int>> by(categories().size());
    for (int i = 0; i < static_cast<int>(g_palette.size()); ++i) by[static_cast<std::size_t>(category_of(g_palette[static_cast<std::size_t>(i)].name))].push_back(i);
    for (int k = 0; k < static_cast<int>(by.size()); ++k)
        if (categories()[static_cast<std::size_t>(k)].shown && !by[static_cast<std::size_t>(k)].empty())
            g_picker.cats.push_back(k), g_picker.items.push_back(by[static_cast<std::size_t>(k)]);
    find_sets();
    if (!g_sets.empty()) {  // SETS first (category -1: items index g_sets)
        std::vector<int> all(g_sets.size());
        for (std::size_t k = 0; k < all.size(); ++k) all[k] = static_cast<int>(k);
        g_picker.cats.insert(g_picker.cats.begin(), -1), g_picker.items.insert(g_picker.items.begin(), all);
    }
    if (g_picker.cats.empty()) return note("NO MODELS LOADED");
    g_picker.cat = std::min(g_picker.cat, static_cast<int>(g_picker.cats.size()) - 1);
    g_picker.sel = std::min(g_picker.sel, static_cast<int>(g_picker.items[static_cast<std::size_t>(g_picker.cat)].size()) - 1);
    g_picker.open = true;
}

// the rows the panel shows: 14 around the lit one
constexpr int kPickerRows = 14;
void picker_overlay(native::hud_label::Editor &e) {
    if (!g_picker.open) return;
    const std::vector<int> &list = g_picker.items[static_cast<std::size_t>(g_picker.cat)];
    const int n = static_cast<int>(list.size());
    const int first = std::clamp(g_picker.sel - kPickerRows / 2, 0, std::max(0, n - kPickerRows));
    e.picker = true;
    const int cat = g_picker.cats[static_cast<std::size_t>(g_picker.cat)];
    e.picker_title = std::string("< ") + (cat < 0 ? "SETS" : categories()[static_cast<std::size_t>(cat)].title) + " >";
    for (int k = first; k < std::min(n, first + kPickerRows); ++k) {
        std::string row = cat < 0 ? g_sets[static_cast<std::size_t>(list[static_cast<std::size_t>(k)])].title
                                  : shown(g_palette[static_cast<std::size_t>(list[static_cast<std::size_t>(k)])].name);
        if (row.size() > 22) row.resize(22);
        e.picker_rows.push_back(row);
    }
    e.picker_lit = g_picker.sel - first;
    e.picker_count = std::to_string(g_picker.sel + 1) + " OF " + std::to_string(n) + "   X TAKE  O CLOSE";
}

// a piece's rows stood upright, its facing kept (the lead: a bridge railing copied leaned across the flat road - the source
// stood on the sloped bridge, its rows carried that slope): the heading of its own x axis across the ground, no tilt
void level(float rows[9]) {
    float heading = std::atan2(rows[1], rows[0]);
    if (std::hypot(rows[0], rows[1]) < 0.2f) heading = std::atan2(rows[4], rows[3]) - 1.5707963f;  // (x pointing up: use its y)
    const float c = std::cos(heading), s = std::sin(heading);
    const float up[9] = {c, s, 0, -s, c, 0, 0, 0, 1};
    std::copy(up, up + 9, rows);
}

// a set in hand: g_carry is its anchor (place, turn), g_set_pieces its pieces from there
bool g_carrying_set = false;
std::vector<Copy> g_set_pieces;  // rows: the piece's own; pos: its place from the anchor (unturned)

// the set's pieces where they stand now: each at the anchor plus its place turned by the anchor's turn, its rows turned too
std::vector<Copy> set_in_world() {
    std::vector<Copy> out;
    const float c = std::cos(g_carry.yaw), s = std::sin(g_carry.yaw);
    for (Copy p : g_set_pieces) {
        const float x = p.pos[0], y = p.pos[1];
        p.pos[0] = g_carry.pos[0] + x * c - y * s, p.pos[1] = g_carry.pos[1] + x * s + y * c, p.pos[2] = g_carry.pos[2] + p.pos[2];
        p.yaw = g_carry.yaw;
        out.push_back(p);
    }
    return out;
}

// the picker's lit model in hand (g_carry), its foot on what the crosshair hits
void carry_selection() {
    if (g_picker.cats[static_cast<std::size_t>(g_picker.cat)] < 0) {  // a set: all of its pieces, the set's lowest point on the ground
        const PieceSet &set = g_sets[static_cast<std::size_t>(g_picker.items[static_cast<std::size_t>(g_picker.cat)][static_cast<std::size_t>(g_picker.sel)])];
        const float yaw = g_carrying ? g_carry.yaw : 0.0f;
        g_carry = Copy{};
        g_carry.name = set.title;
        g_carry.yaw = yaw;
        g_set_pieces.clear();
        float lowest = 0;
        for (const SetPiece &sp : set.pieces) {
            Copy p;
            p.name = sp.name;
            std::copy(sp.rows, sp.rows + 9, p.rows);
            std::copy(sp.rows, sp.rows + 9, p.src_rows), p.has_src_rows = true;
            p.has_src = true, std::copy(sp.src, sp.src + 3, p.src);
            std::copy(sp.rel, sp.rel + 3, p.pos);
            lowest = std::min(lowest, sp.rel[2] + foot_of(p));
            g_set_pieces.push_back(p);
        }
        g_carry_lift = -lowest;
        g_carrying = g_carrying_set = true;
        return;
    }
    g_carrying_set = false;
    const PaletteEntry &e = g_palette[static_cast<std::size_t>(g_picker.items[static_cast<std::size_t>(g_picker.cat)][static_cast<std::size_t>(g_picker.sel)])];
    const float yaw = g_carrying ? g_carry.yaw : 0.0f;
    g_carry = Copy{};
    g_carry.name = e.name;
    std::copy(e.rows, e.rows + 9, g_carry.rows);
    std::copy(e.rows, e.rows + 9, g_carry.src_rows), g_carry.has_src_rows = true;
    level(g_carry.rows);
    g_carry.has_src = true, std::copy(e.src, e.src + 3, g_carry.src);
    g_carry.yaw = yaw;
    g_carry_lift = -foot_of(g_carry);
    g_carrying = true;
}

// what is in hand follows the crosshair; cross places one (and keeps it in hand), D-pad turns / lifts it
void carry_and_place(std::uint16_t down, bool turn_keys) {
    if (turn_keys) {
        if (down & kLeft) g_carry.yaw += 15 * kDegree;
        if (down & kRight) g_carry.yaw -= 15 * kDegree;
        if (down & kUp) g_carry_lift += 0.25f;
        if (down & kDown) g_carry_lift -= 0.25f;
    }
    if (g_target.kind != kNone) {
        g_carry.pos[0] = g_target.hit[0], g_carry.pos[1] = g_target.hit[1], g_carry.pos[2] = g_target.hit[2] + g_carry_lift;
        snap(g_carry.pos);
    }
    g_carry.yaw = snap_yaw(g_carry.yaw);
    if ((down & kCross) && g_target.kind != kNone && g_carrying_set) {  // a set: every piece, one change (one undo)
        remember();
        int group = 0;
        for (const Copy &c : g.copies) group = std::max(group, c.group);
        for (Copy p : set_in_world()) p.group = group + 1, g.copies.push_back(p);
        g_flash_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        std::fprintf(stderr, "[editor] %s placed at %.1f %.1f %.1f (%zu copies)\n", g_carry.name.c_str(), g_carry.pos[0], g_carry.pos[1], g_carry.pos[2], g.copies.size());
        changed(true);
        return;
    }
    if ((down & kCross) && g_target.kind != kNone) {
        remember();
        g.copies.push_back(g_carry);
        g_flash_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        std::fprintf(stderr, "[editor] %s placed at %.1f %.1f %.1f (%zu copies)\n", g_carry.name.c_str(), g_carry.pos[0], g_carry.pos[1], g_carry.pos[2],
                     g.copies.size());
        changed(true);
    }
}

// COPY: cross on a lit piece / copy takes a copy of it in hand; then cross places, circle lets go
void tool_copy(std::uint16_t down) {
    g_carrying_set = false;
    if (!g_carrying) {
        if (!(down & kCross)) return;
        if (g_target.kind == kScenery) {
            if (world_space(g_target.scenery)) return note("PART OF THE GROUND");
            const Pick &p = g_target.scenery;
            g_carry = Copy{};
            g_carry.name = p.name;
            float r[9], q[3];
            instance_matrix(p.instance, r, q);
            std::copy(r, r + 9, g_carry.rows);
            std::copy(r, r + 9, g_carry.src_rows), g_carry.has_src_rows = true;
            level(g_carry.rows);
            g_carry.has_src = true, g_carry.src[0] = q[0], g_carry.src[1] = q[1], g_carry.src[2] = q[2];
            g_carry_lift = -foot_of(g_carry);
            g_carrying = true;
        } else if (g_target.kind == kCopy) {
            g_carry = g.copies[static_cast<std::size_t>(g_target.index)];
            g_carry_lift = -foot_of(g_carry);
            g_carrying = true;
        } else {
            note("AIM AT A PIECE TO COPY");
        }
        return;
    }
    if (down & kCircle) return void(g_carrying = false);
    carry_and_place(down, true);
}

// MODELS (the lead: its own entry; the chosen model shown live while choosing): the item picker opens with the tool and
// the lit model stands at the crosshair as it is chosen (D-pad up / down the model, left / right the category); cross
// closes the list with the model in hand, then cross places it (D-pad turns / lifts it), circle opens the list again;
// circle in the list closes it
void tool_models(std::uint16_t down) {
    if (!g_picker.open && !g_carrying) {
        open_picker();
        if (g_picker.open) carry_selection();
        return;
    }
    if (g_picker.open) {
        const int cats = static_cast<int>(g_picker.cats.size());
        const int before_cat = g_picker.cat, before_sel = g_picker.sel;
        if (down & kLeft) g_picker.cat = (g_picker.cat + cats - 1) % cats, g_picker.sel = 0;
        if (down & kRight) g_picker.cat = (g_picker.cat + 1) % cats, g_picker.sel = 0;
        const int n = static_cast<int>(g_picker.items[static_cast<std::size_t>(g_picker.cat)].size());
        if (down & kUp) g_picker.sel = (g_picker.sel + n - 1) % n;
        if (down & kDown) g_picker.sel = (g_picker.sel + 1) % n;
        if (g_picker.cat != before_cat || g_picker.sel != before_sel) carry_selection();
        if (down & kCircle) {
            g_picker.open = false, g_carrying = false;
            return;
        }
        if (down & kCross) {
            g_picker.open = false;
            return;
        }
        carry_and_place(0, false);  // (it follows the crosshair while choosing)
        return;
    }
    if (down & kCircle) {
        g_picker.open = true;
        return;
    }
    carry_and_place(down, true);
}

void tool_barrier(std::uint16_t down) {
    constexpr std::uint16_t kR3 = 1u << 2;
    if (down & kR3) {  // the next kind of piece (the list found again: sections come and go)
        find_types();
        g_type = (g_type + 1) % static_cast<int>(g_types.size());
        note(g_type == 0 ? "TYRE WALL" : shown(g_types[static_cast<std::size_t>(g_type)]));
    }
    if (down & kUp) g_length = std::min(80.0f, g_length + 2.0f);
    if (down & kDown) g_length = std::max(2.0f, g_length - 2.0f);
    if (down & kLeft) g_turn += 15 * kDegree;
    if (down & kRight) g_turn -= 15 * kDegree;
    if ((down & kCross) && g_previewing) {
        remember();
        g.barriers.push_back(g_preview);
        g_flash_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);  // (the lead: a blink says it is placed)
        std::fprintf(stderr, "[editor] barrier placed: %.1f %.1f -> %.1f %.1f at %.1f, %zu pieces (%zu on track %d)\n", g_preview.x0, g_preview.y0,
                     g_preview.x1, g_preview.y1, g_preview.z, g_preview.zs.size() - 1, g.barriers.size(), g_track);
        changed(true);
    }
    // circle: a barrier from the last one's end to the crosshair (a run of them follows a curve)
    if ((down & kCircle) && g_target.kind != kNone) {
        if (g.barriers.empty()) return note("PLACE ONE FIRST");
        const Barrier &last = g.barriers.back();
        Barrier b{last.x1, last.y1, g_target.hit[0], g_target.hit[1], g_target.hit[2], {}, g_types[static_cast<std::size_t>(g_type)]};
        if (std::hypot(b.x1 - b.x0, b.y1 - b.y0) < 1.0f) return;
        remember();
        ground_barrier(b);
        g.barriers.push_back(b);
        g_flash_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        changed(true);
    }
}

// ---- driving from here ----
struct Drive {
    bool pending = false;
    float pos[3] = {};
    float yaw = 0;
};
Drive g_drive;

// Car::ResetToPosition(car, &pos, speed 0, angle): the game's own reset (the debug camera's DROP_CAR), the angle as
// bATan(dx, dy) gives it (65536 a turn); the position on a guest stack slot below the frame
void drop_car(ps2::Cpu &c, std::uint32_t car, const float pos[3], float heading) {
    const ps2::Cpu saved = c;
    ps2::NoUnwind hold;
    const std::uint32_t sp = c.r[29].w[0], at = (sp - 0x1000u) & ~15u;
    for (std::uint32_t k = 0; k < 3; ++k) ps2::st32(at + 4u * k, std::bit_cast<std::uint32_t>(pos[k]));
    ps2::st32(at + 12, 0);
    c.r[29].sd[0] = static_cast<std::int32_t>(at - 0x200u);
    c.r[4].sd[0] = static_cast<std::int32_t>(car);
    c.r[5].sd[0] = static_cast<std::int32_t>(at);
    c.f[12] = 0;
    float yaw = heading;
    while (yaw < 0) yaw += 6.2831853f;
    c.r[6].sd[0] = static_cast<std::int32_t>(static_cast<std::uint32_t>(yaw / 6.2831853f * 65536.0f) & 0xFFFFu);
    ps2::call(c, game::Car_ResetToPosition, 32);
    c = saved;
    std::fprintf(stderr, "[editor] the car put at %.1f %.1f %.1f, heading %.0f degrees\n", pos[0], pos[1], pos[2], heading * 57.29578f);
}

// ---- the race ----

// the start's own line: across its heading, start_width wide
Gate start_gate(const RaceSetup &r) {
    const float ax = -std::sin(r.start_yaw) * r.start_width / 2, ay = std::cos(r.start_yaw) * r.start_width / 2;
    return Gate{r.start[0] - ax, r.start[1] - ay, r.start[0] + ax, r.start[1] + ay, r.start[2]};
}

void wall_to_wall(Gate &gate);

// the gate the race tool would place: across the view at the crosshair, g_length wide
Gate gate_here(const float dir[3]) {
    const float yaw = yaw_of(dir) + 1.5707963f;
    const float ax = std::cos(yaw) * g_length / 2, ay = std::sin(yaw) * g_length / 2;
    Gate gate{g_target.hit[0] - ax, g_target.hit[1] - ay, g_target.hit[0] + ax, g_target.hit[1] + ay, g_target.hit[2]};
    wall_to_wall(gate);
    return gate;
}

// a gate's markers: the tyre wall piece stood upright at each end, tinted (start green, checkpoints blue, finish white)
void append_gate(std::uint32_t info, const Gate &gate, std::uint32_t colour) {
    const PieceModel *m = piece_for("");
    if (!m) return;
    float d[2] = {gate.x1 - gate.x0, gate.y1 - gate.y0};
    const float len = std::hypot(d[0], d[1]);
    if (len < 0.1f) return;
    d[0] /= len, d[1] /= len;
    // the model's long axis up (U), its across axis along the gate (V), the rest (W = U x V)
    const float u[3] = {0, 0, 1}, v[3] = {d[0], d[1], 0}, w[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
    const float ca = std::cos(m->angle), sa = std::sin(m->angle);
    float r[9];
    for (int c = 0; c < 3; ++c) r[c] = ca * u[c] - sa * v[c], r[3 + c] = sa * u[c] + ca * v[c], r[6 + c] = w[c];
    // its lower end (along - half) on the ground at the gate's end
    const float a = m->along - m->half, lx = a * ca - m->across * sa, ly = a * sa + m->across * ca;
    for (const auto &[ex, ey] : {std::pair{gate.x0, gate.y0}, std::pair{gate.x1, gate.y1}}) {
        float p[3];
        const float end[3] = {ex, ey, gate.z};
        for (int c = 0; c < 3; ++c) p[c] = end[c] - (lx * r[c] + ly * r[3 + c] + m->foot * w[c]);
        append_draw(info, m->model, r, p, colour);
    }
}

// the track's OWN race (the lead 2026-12-11: "i should be able to see the preexisting ones and edit them from the race
// tab"): the game's TrackPositionMarkerList (bTList: next +0; NameHash +8, Param +0xC, Position +0x10), the forward
// race's start line, SplitTimeBoundary1-3 and finish line as gates across the road (the racing route's way at each, the
// gate wall to wall). Shown in the RACE tab while the editor has no race of its own; the first change there takes them
// over (they become the editor's race: race<N>.txt, answered to the game as its markers)
bool race_set(const RaceSetup &r);
std::uint32_t name_hash(const char *text);

RaceSetup game_race() {
    RaceSetup r;
    const auto routes = native::traffic_paths::racing_routes();
    float way_z = 0;  // (the racing line's height there: the gates stand on the road - the lead: "floating up high")
    const auto way = [&](float x, float y) {  // the racing line's heading nearest (x, y)
        float best = 1e9f, yaw = 0;
        for (const auto &rt : routes)
            for (std::size_t k = 0; k + 1 < rt.pts.size(); ++k) {
                const float d = std::hypot(rt.pts[k][0] - x, rt.pts[k][1] - y);
                if (d < best) best = d, yaw = std::atan2(rt.pts[k + 1][1] - rt.pts[k][1], rt.pts[k + 1][0] - rt.pts[k][0]), way_z = rt.pts[k][2];
            }
        return yaw;
    };
    const auto gate_at = [&](float x, float y) {
        const float yaw = way(x, y), nx = -std::sin(yaw), ny = std::cos(yaw);
        Gate gte{x - nx * 6.0f, y - ny * 6.0f, x + nx * 6.0f, y + ny * 6.0f, way_z};
        wall_to_wall(gte);
        return gte;
    };
    const std::uint32_t head = game::TrackPositionMarkerList;
    const std::uint32_t start = name_hash("ForwardStartLine"), finish = name_hash("ForwardFinishLine");
    const std::uint32_t split[3] = {name_hash("SplitTimeBoundary1"), name_hash("SplitTimeBoundary2"), name_hash("SplitTimeBoundary3")};
    Gate splits[3];
    bool has_split[3] = {};
    std::uint32_t n = guest::rd<std::uint32_t>(head);
    for (int guard = 0; n && n != head && guard < 4096; ++guard, n = guest::rd<std::uint32_t>(n)) {
        const std::uint32_t h = guest::rd<std::uint32_t>(n + 8);
        const float x = guest::rd<float>(n + 0x10), y = guest::rd<float>(n + 0x14);
        if (h == start && !r.has_start) {
            const Gate line = gate_at(x, y);
            r.has_start = true, r.start[0] = (line.x0 + line.x1) / 2, r.start[1] = (line.y0 + line.y1) / 2, r.start[2] = line.z;
            r.start_yaw = way(x, y), r.start_width = std::hypot(line.x1 - line.x0, line.y1 - line.y0);
        } else if (h == finish && !r.has_finish) {
            r.has_finish = true, r.finish = gate_at(x, y);
        }
        for (int k = 0; k < 3; ++k)
            if (h == split[k] && !has_split[k]) has_split[k] = true, splits[k] = gate_at(x, y);
    }
    for (int k = 0; k < 3; ++k)
        if (has_split[k]) r.checkpoints.push_back(splits[k]);
    // (the finish on the start line, as the game's circuits have it: no finish gate of its own)
    if (r.has_finish && r.has_start && std::hypot((r.finish.x0 + r.finish.x1) / 2 - r.start[0], (r.finish.y0 + r.finish.y1) / 2 - r.start[1]) < 20.0f)
        r.has_finish = false;
    return r;
}
RaceSetup g_game_race;  // (cached per track: built when the RACE tab first shows on it)
int g_game_race_track = -1;

const RaceSetup &shown_game_race() {
    if (g_game_race_track != g_track) g_game_race = game_race(), g_game_race_track = g_track;
    return g_game_race;
}

void take_over_game_race() {  // a first change in the RACE tab with no race of the editor's: the track's own becomes it
    if (race_set(g.race)) return;
    const RaceSetup &own = shown_game_race();
    if (!race_set(own)) return;
    g.race = own;
    std::fprintf(stderr, "[editor] the track's own race taken over: start %s, %zu splits, finish %s\n", own.has_start ? "yes" : "no",
                 own.checkpoints.size(), own.has_finish ? "yes" : "no");
}

void tool_race(std::uint16_t down, const float dir[3]) {
    constexpr std::uint16_t kR3 = 1u << 2;
    if (down & kUp) g_length = std::min(80.0f, g_length + 2.0f);
    if (down & kDown) g_length = std::max(4.0f, g_length - 2.0f);
    if (down & (kRight | kLeft | kCross | kCircle | (1u << 2))) take_over_game_race();
    const auto lit_checkpoint = [&]() {  // the checkpoint nearest the crosshair (within 15), -1 none
        int best = -1;
        float bd = 15.0f;
        if (g_target.kind == kNone) return best;
        for (std::size_t k = 0; k < g.race.checkpoints.size(); ++k) {
            const Gate &c = g.race.checkpoints[k];
            const float d = std::hypot((c.x0 + c.x1) / 2 - g_target.hit[0], (c.y0 + c.y1) / 2 - g_target.hit[1]);
            if (d < bd) bd = d, best = static_cast<int>(k);
        }
        return best;
    };
    if (down & kRight) {
        if (const int lit = lit_checkpoint(); lit >= 0) {  // its split time on / off
            remember();
            Gate &c = g.race.checkpoints[static_cast<std::size_t>(lit)];
            c.split = !c.split;
            changed(false);
            note("CHECKPOINT " + std::to_string(lit + 1) + (c.split ? " SPLIT ON" : " SPLIT OFF") + "  " +
                 std::to_string(g.race.splits().size()) + " SPLITS");
        } else {  // all the checkpoints on / off
            remember();
            g.race.checkpoints_on = !g.race.checkpoints_on;
            changed(false);
            note(g.race.checkpoints_on ? "CHECKPOINTS ON" : "CHECKPOINTS OFF");
        }
    }
    if (g_target.kind == kNone) return;
    if (down & kLeft) {  // the checkpoint nearest the crosshair (within 15) on / off
        const int best = lit_checkpoint();
        if (best < 0) {
            note("NO CHECKPOINT HERE");
        } else {
            remember();
            Gate &c = g.race.checkpoints[static_cast<std::size_t>(best)];
            c.on = !c.on;
            changed(false);
            note("CHECKPOINT " + std::to_string(best + 1) + (c.on ? " ON" : " OFF"));
        }
    }
    if (down & kCross) {  // the next checkpoint
        remember();
        g.race.checkpoints.push_back(gate_here(dir));
        g_flash_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        changed(false);
    }
    if (down & kCircle) {  // the finish
        remember();
        g.race.has_finish = true, g.race.finish = gate_here(dir);
        g_flash_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        changed(false);
    }
    if (down & kR3) {  // the start: here, facing the view
        remember();
        g.race.has_start = true;
        for (int k = 0; k < 3; ++k) g.race.start[k] = g_target.hit[k];
        // (the road's own heading there - the racing line's nearest step, the way the view looks along it - not the view's:
        // the lead's start line stood askew)
        g.race.start_yaw = yaw_of(dir), g.race.start_width = g_length;
        {
            float best = 30.0f;
            for (const auto &rt : native::traffic_paths::racing_routes())
                for (std::size_t k = 0; k + 1 < rt.pts.size(); ++k) {
                    const float d = std::hypot(rt.pts[k][0] - g_target.hit[0], rt.pts[k][1] - g_target.hit[1]);
                    if (d >= best) continue;
                    float ry = std::atan2(rt.pts[k + 1][1] - rt.pts[k][1], rt.pts[k + 1][0] - rt.pts[k][0]);
                    if (std::cos(ry - yaw_of(dir)) < 0) ry += 3.14159265f;
                    best = d, g.race.start_yaw = ry;
                }
        }
        {
            RaceSetup probe = g.race;
            Gate line = start_gate(probe);
            wall_to_wall(line);
            g.race.start_width = std::hypot(line.x1 - line.x0, line.y1 - line.y0);
            g.race.start[0] = (line.x0 + line.x1) / 2, g.race.start[1] = (line.y0 + line.y1) / 2;  // (the start in the road's middle)
        }
        g_flash_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        changed(false);
    }
}

bool race_set(const RaceSetup &r) { return r.has_start || r.has_finish || !r.checkpoints.empty(); }

// the race as driven: the player's car through the gates (outside edit mode). At each race's countdown the car is put at
// the start (3 units behind its line, facing its heading); the clock runs while the race does (RCSTATE_RACE_IN_PROGRESS);
// checkpoints count in order (the game's own route progress is hidden: these stand in for it on a course off the base
// route), then the lap gate (the finish, else the start's line) - only once the car was 30 units away from where the lap
// began. Laps without end for now (the lead): the last lap's time and this one's at the top
struct RaceRun {
    std::uint32_t car = 0;
    bool placed = false, running = false, finished = false, armed = false;
    int lap = 0, cp = 0;
    float time = 0, prev[3] = {}, lap_from[3] = {}, lap_start = 0, last_lap = 0;
    bool have_prev = false;
};
RaceRun g_run;

bool crosses(const float a[3], const float b[3], const Gate &gate) {
    if (std::fabs(b[2] - gate.z) > 8.0f) return false;
    const auto side = [](float px, float py, float qx, float qy, float rx, float ry) { return (qx - px) * (ry - py) - (qy - py) * (rx - px); };
    const float s0 = side(gate.x0, gate.y0, gate.x1, gate.y1, a[0], a[1]), s1 = side(gate.x0, gate.y0, gate.x1, gate.y1, b[0], b[1]);
    const float s2 = side(a[0], a[1], b[0], b[1], gate.x0, gate.y0), s3 = side(a[0], a[1], b[0], b[1], gate.x1, gate.y1);
    return ((s0 < 0) != (s1 < 0)) && ((s2 < 0) != (s3 < 0));
}

std::string clock_text(float t) {
    char buf[32];
    const int m = static_cast<int>(t / 60.0f);
    std::snprintf(buf, sizeof buf, "%d:%05.2f", m, static_cast<double>(t - 60.0f * static_cast<float>(m)));
    return buf;
}

void run_race(ps2::Cpu &c, std::uint32_t car) {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point last = Clock::now();
    const Clock::time_point now = Clock::now();
    const float dt = std::clamp(std::chrono::duration<float>(now - last).count(), 0.0f, 0.1f);
    last = now;
    const RaceSetup &r = g.race;
    if (car != g_run.car) g_run = RaceRun{}, g_run.car = car;  // a new race
    if (!race_set(r) || g_active) return;
    const std::uint32_t rc = guest::rd<std::uint32_t>(game::pRaceCoordinator);
    const std::int32_t state = rc ? guest::rd<std::int32_t>(rc) : -1;
    static std::int32_t was = -1;
    if (state == 2 && was != 2) g_run = RaceRun{}, g_run.car = car;  // a (re)start: the countdown again
    was = state;
    // (the lead 2026-12-18: "weird start in between cars") only a car alone on the track: with other racers the grid's markers are ours
    // (our_marker) and each car has its place there - this put the 16th of 16 at the front, between the first two
    const bool alone = ps2::ld32(game::TheRaceParameters + 0x30u) + ps2::ld32(game::TheRaceParameters + 0x34u) <= 1u;  // NumPlayerCars + NumAICars
    if (state == 2 && r.has_start && !g_run.placed && alone) {  // RCSTATE_PRERACE: the countdown
        g_run.placed = true;
        // (a reversed race starts the other way over the same line: the lead's reverse race had the grid past it)
        const float yaw = r.start_yaw + (race_reversed() ? 3.14159265f : 0.0f);
        const float back[3] = {r.start[0] - std::cos(yaw) * 3.0f, r.start[1] - std::sin(yaw) * 3.0f, r.start[2] + 1.0f};
        drop_car(c, car, back, yaw);
    }
    const float pos[3] = {guest::rd<float>(car + 0x60), guest::rd<float>(car + 0x64), guest::rd<float>(car + 0x68)};  // Car::State.Position
    if (state == 3 && !g_run.finished) {  // RCSTATE_RACE_IN_PROGRESS
        if (!g_run.running) g_run.running = true, std::copy(pos, pos + 3, g_run.lap_from);
        g_run.time += dt;
        if (!g_run.armed && std::hypot(pos[0] - g_run.lap_from[0], pos[1] - g_run.lap_from[1]) > 30.0f) g_run.armed = true;
        if (g_run.have_prev) {
            const bool lap_gate = r.has_finish || r.has_start;
            const std::vector<Gate> cps = r.active();
            if (g_run.cp < static_cast<int>(cps.size())) {
                if (crosses(g_run.prev, pos, cps[static_cast<std::size_t>(g_run.cp)])) {
                    ++g_run.cp;
                    std::fprintf(stderr, "[race] checkpoint %d of %zu at %s\n", g_run.cp, cps.size(), clock_text(g_run.time).c_str());
                }
            } else if (!lap_gate || (g_run.armed && crosses(g_run.prev, pos, r.has_finish ? r.finish : start_gate(r)))) {
                // (the lead, 2026-11-17: laps without end while the course is being made and the AI tested; the exported
                // track will take the menu's lap count as the game's own tracks do. The finish, when it comes: Race
                // ForceRaceFinishPosition +0x648 / ForceRaceFinishPlayerNum +0x64C, as the pause menu's "finish race")
                ++g_run.lap, g_run.cp = 0, g_run.armed = false;
                g_run.last_lap = g_run.time - g_run.lap_start, g_run.lap_start = g_run.time;
                std::copy(pos, pos + 3, g_run.lap_from);
                std::fprintf(stderr, "[race] lap %d in %s\n", g_run.lap, clock_text(g_run.last_lap).c_str());
            }
        }
    }
    std::copy(pos, pos + 3, g_run.prev);
    g_run.have_prev = true;
    if (g_run.running) {  // the race's line at the top
        native::hud_label::Editor e;
        std::string text = "LAP " + std::to_string(g_run.lap + 1) + "  ";
        if (const std::size_t n = r.active().size()) text += "CP " + std::to_string(g_run.cp) + "/" + std::to_string(n) + "  ";
        if (g_run.lap > 0) text += "LAST " + clock_text(g_run.last_lap) + "  ";
        e.help = text + clock_text(g_run.time - g_run.lap_start);
        native::hud_label::set_editor(e);
    }
}

// ---- the race's start, splits and finish as the game's own (the lead: "set as the vanilla race start and checkpoint")
// The game's race reads named TrackPositionMarkers (bTNode, NameHash +8, Param +0xC, Position bVector2 +0x10; 0x18):
// Forward/BackwardStartingPosition (one per grid slot, Param the slot: CalculateRacerPositions puts the cars there at
// every start and restart), Forward/BackwardStartLine, SplitTimeBoundary1-3 (the split times on the HUD) and
// Forward/BackwardFinishLine (Race::FigureOutBoundaries / AddBoundaryPosition: each turned into a distance along the
// route's path). With a race set up on the track, GetNumTrackPositionMarkers / GetTrackPositionMarker answer these from
// ours (kEditorMarkers): the grid behind the start (two by two, 8 units a row), the first three checkpoints as the splits,
// the finish. The game's own lap and split logic measures along the base route's path: a course off it needs that path
// (the AI work) before the game's lap counter follows it; until then the race line at the top counts it.
std::uint32_t name_hash(const char *text) {
    std::uint32_t h = 0xFFFFFFFFu;
    for (const char *p = text; *p; ++p) h = h * 33u + static_cast<std::uint8_t>(*p);
    return h;
}

// our marker for (hash, index), or 0 (the game's own)
std::uint32_t our_marker(std::uint32_t hash, std::int32_t index, std::int32_t *count) {
    if (!native::modern_mode::on()) return 0;
    load_track(current_track());
    const RaceSetup &r = g.race;
    float x = 0, y = 0;
    std::int32_t param = 0, n = 1;
    static const std::uint32_t kStarting[2] = {name_hash("ForwardStartingPosition"), name_hash("BackwardStartingPosition")};
    static const std::uint32_t kStartLine[2] = {name_hash("ForwardStartLine"), name_hash("BackwardStartLine")};
    static const std::uint32_t kFinishLine[2] = {name_hash("ForwardFinishLine"), name_hash("BackwardFinishLine")};
    static const std::uint32_t kSplit[3] = {name_hash("SplitTimeBoundary1"), name_hash("SplitTimeBoundary2"), name_hash("SplitTimeBoundary3")};
    // (the grid behind the line the way the race runs: a reversed race the other way - the lead's reverse race started past it)
    const float yaw = r.start_yaw + (race_reversed() ? 3.14159265f : 0.0f);
    const float hx = std::cos(yaw), hy = std::sin(yaw);
    if ((hash == kStarting[0] || hash == kStarting[1]) && r.has_start) {
        n = 8;
        if (index < 0 || index >= n) return 0;
        const float back = 3.0f + static_cast<float>(index / 2) * 8.0f, side = (index & 1) ? 3.0f : -3.0f;
        x = r.start[0] - hx * back - hy * side, y = r.start[1] - hy * back + hx * side, param = index;
    } else if ((hash == kStartLine[0] || hash == kStartLine[1]) && r.has_start) {
        x = r.start[0], y = r.start[1];
    } else if ((hash == kFinishLine[0] || hash == kFinishLine[1]) && r.has_finish) {
        x = (r.finish.x0 + r.finish.x1) / 2, y = (r.finish.y0 + r.finish.y1) / 2;
    } else {
        int split = -1;
        for (int k = 0; k < 3; ++k)
            if (hash == kSplit[k]) split = k;
        const std::vector<Gate> cps = r.splits();
        if (split < 0 || split >= static_cast<int>(cps.size())) return 0;
        const Gate &gate = cps[static_cast<std::size_t>(split)];
        x = (gate.x0 + gate.x1) / 2, y = (gate.y0 + gate.y1) / 2;
    }
    if (count) *count = n;
    if (index < 0 || index >= n) return 0;
    const std::uint32_t at = native::modern_memory::kEditorMarkers + static_cast<std::uint32_t>(index) * 0x18u;
    ps2::st32(at, 0), ps2::st32(at + 4, 0), ps2::st32(at + 8, hash), ps2::st32(at + 0xC, static_cast<std::uint32_t>(param));
    ps2::st32(at + 0x10, std::bit_cast<std::uint32_t>(x)), ps2::st32(at + 0x14, std::bit_cast<std::uint32_t>(y));
    return at;
}

// GetNumTrackPositionMarkers(hash)
bool num_markers(ps2::Cpu &c) {
    std::int32_t n = 0;
    if (!our_marker(c.r[4].w[0], 0, &n)) return false;
    c.r[2].sd[0] = n;
    return true;
}

// GetTrackPositionMarker(hash, index)
bool get_marker(ps2::Cpu &c) {
    const std::uint32_t at = our_marker(c.r[4].w[0], static_cast<std::int32_t>(c.r[5].w[0]), nullptr);
    if (!at) return false;
    c.r[2].sd[0] = static_cast<std::int32_t>(at);
    return true;
}

// the road's width at a gate: from its middle along its line to the first wall each way (the collision's wall polygons,
// TheTopologyTree: polygons 0x20 each at +0x10, their count at +0x14; flags +3 bit 2 a wall, its foot vertex 0 -> 2), so
// a gate spans road and shoulder as the game's own course does; no wall within 40 units on a side: half of g_length
void wall_to_wall(Gate &gate) {
    const float cx = (gate.x0 + gate.x1) / 2, cy = (gate.y0 + gate.y1) / 2;
    float dx = gate.x1 - gate.x0, dy = gate.y1 - gate.y0;
    const float len = std::hypot(dx, dy);
    if (len < 0.01f) return;
    dx /= len, dy /= len;
    const std::uint32_t polys = guest::rd<std::uint32_t>(game::TheTopologyTree + 0x10), num = guest::rd<std::uint32_t>(game::TheTopologyTree + 0x14);
    float pos = 40.0f, neg = -40.0f;
    for (std::uint32_t i = 0; polys && i < num && i < 70000; ++i) {
        const std::uint32_t p = polys + i * 0x20u;
        const std::uint8_t flags = guest::rd<std::uint8_t>(p + 3);
        if (!(flags & 2u)) continue;
        const auto vertex = [&](std::uint32_t k, float &x, float &y, float &z) {
            x = static_cast<float>(guest::rd<std::int16_t>(p + 8 + 2 * k)) / 8.0f, y = static_cast<float>(guest::rd<std::int16_t>(p + 0x10 + 2 * k)) / 8.0f;
            z = static_cast<float>(guest::rd<std::int16_t>(p + 4)) + static_cast<float>(guest::rd<std::int16_t>(p + 0x18 + 2 * k)) / 256.0f;
            if (flags & 4u) z *= 4.0f;
        };
        float ax, ay, az, bx, by, bz;
        vertex(0, ax, ay, az), vertex(2, bx, by, bz);
        if (std::fabs(ax - cx) > 45 && std::fabs(bx - cx) > 45) continue;
        if (std::fabs(ay - cy) > 45 && std::fabs(by - cy) > 45) continue;
        float zlo = 1e9f, zhi = -1e9f;
        for (std::uint32_t k = 0; k < 4; ++k) {
            float x, y, z;
            vertex(k, x, y, z);
            zlo = std::min(zlo, z), zhi = std::max(zhi, z);
        }
        if (gate.z < zlo - 2.0f || (!(flags & 4u) && gate.z > zhi + 0.5f)) continue;
        // C + t D against A + u (B - A)
        const float ex = bx - ax, ey = by - ay, den = dx * ey - dy * ex;
        if (std::fabs(den) < 1e-6f) continue;
        const float t = ((ax - cx) * ey - (ay - cy) * ex) / den, u = ((ax - cx) * dy - (ay - cy) * dx) / den;
        if (u < 0.0f || u > 1.0f) continue;
        if (t > 0.3f && t < pos) pos = t;
        if (t < -0.3f && t > neg) neg = t;
    }
    if (pos >= 40.0f) pos = len / 2;
    if (neg <= -40.0f) neg = -len / 2;
    gate.x0 = cx + dx * neg, gate.y0 = cy + dy * neg, gate.x1 = cx + dx * pos, gate.y1 = cy + dy * pos;
}

// ---- the COLLISION tab (the lead: the collision shown only there, within a radius of the camera; road blue, shoulder
// dark blue, walls red) ----
// The track's collision as the game reads it (TheTopologyTree: polygons 0x20 each at +0x10, their count +0x14 - the
// extended one when the road builder made it): each polygon within g_radius of the camera as a translucent quad
// (compose.cpp's overlay pass, shown_box), coloured by its TerrainType and kind. Made again when the camera moved a few
// units or the radius changed.
float g_radius = 60.0f;
// the cut being made: its first point and where the crosshair is on the wall now (the stretch between lit yellow)
bool g_cut_preview = false;
float g_cut_a[3] = {}, g_cut_b[3] = {};
bool g_view_dirty = false;  // an edit: the view made again while the collision is rebuilt
int g_collision_shown = 0;

// the lead's colours (2026-11-17): road light blue, shoulders / sidewalks fluorescent green, off-road pink, the game's walls
// red, walls we added (barriers, copies, the road builder) purple, infinitely high walls dark blue, water dark red,
// ceilings cyan
void collision_colour(std::uint8_t type, std::uint8_t flags, bool ours, native::barriers::ShownQuad &q) {
    const auto set = [&](std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) { q.r = r, q.g = g, q.b = b, q.a = a; };
    if (flags & 8u) return set(0x10, 0x78, 0x80, 0x34);                     // a ceiling: cyan
    if (flags & 2u) {
        if (flags & 4u) return set(0x00, 0x20, 0x78, 0x30);                 // infinitely high: dark blue (bluer: it read as purple)
        return ours ? set(0x60, 0x10, 0x80, 0x3C) : set(0x80, 0x10, 0x10, 0x38);  // ours purple, the game's red
    }
    switch (type) {
    case 1: case 21: case 27: case 19: case 30: return set(0x30, 0x60, 0x80, 0x30);                // road: light blue
    case 9: case 10: case 11: case 22: case 24: case 26: case 12: case 13: case 18: return set(0x30, 0x80, 0x10, 0x3C);  // shoulders, sidewalks: fluorescent green (the lead swapped them)
    case 4: case 5: case 20: case 31: return set(0x50, 0x04, 0x04, 0x3C);                          // water, puddles, potholes: dark red
    case 15: case 16: case 17: case 29: return ours ? set(0x60, 0x10, 0x80, 0x3C) : set(0x80, 0x10, 0x10, 0x38);
    default: return set(0x80, 0x30, 0x60, 0x38);                                                   // off the road: pink
    }
}

// the polygons the game uses: those in its squares' lists (TheTopologyTree's index table, +0x18 / +0x1C) - a cut wall or
// an opened barrier stays in the polygon table but is in no list (the lead: the cut wall still showed, the wall maker
// still stood on it)
std::vector<bool> used_polygons() {
    const std::uint32_t num = guest::rd<std::uint32_t>(game::TheTopologyTree + 0x14);
    std::vector<bool> used(std::min<std::uint32_t>(num, 70000), false);
    const std::uint32_t index = guest::rd<std::uint32_t>(game::TheTopologyTree + 0x18), count = guest::rd<std::uint32_t>(game::TheTopologyTree + 0x1C);
    for (std::uint32_t k = 0; index && k < count && k < 0x10000; ++k) {
        const std::uint16_t poly = guest::rd<std::uint16_t>(index + 2 * k);
        if (poly < used.size()) used[poly] = true;
    }
    return used;
}

void collision_view(const float eye[3]) {
    static float at[3] = {1e9f, 1e9f, 1e9f}, radius = -1;
    static int since = 0;  // (made again a while after an edit: the collision is rebuilt the next frame)
    if (g_view_dirty) since = 60, g_view_dirty = false;
    static unsigned ticks = 0;
    const bool refresh = (since > 0 && (--since % 15 == 0)) || (g_cut_preview && ++ticks % 3 == 0);
    if (!refresh && std::hypot(eye[0] - at[0], eye[1] - at[1]) < 4.0f && std::fabs(eye[2] - at[2]) < 4.0f && radius == g_radius && !g_box.empty()) return;
    std::copy(eye, eye + 3, at), radius = g_radius;
    g_box.clear();
    const std::uint32_t polys = guest::rd<std::uint32_t>(game::TheTopologyTree + 0x10), num = guest::rd<std::uint32_t>(game::TheTopologyTree + 0x14);
    const std::vector<bool> used = used_polygons();
    const auto in_cut = [](const float a[3], const float b[3]) {  // a wall's foot along the cut being made (as the cut takes it)
        return native::barriers::wall_on_cut(a[0], a[1], b[0], b[1], g_cut_a[0], g_cut_a[1], g_cut_b[0], g_cut_b[1]);
    };
    for (std::uint32_t i = 0; polys && i < num && i < 70000 && g_box.size() < 11000; ++i) {
        if (!used[i]) continue;
        const std::uint32_t p = polys + i * 0x20u;
        const std::uint8_t type = guest::rd<std::uint8_t>(p + 2), flags = guest::rd<std::uint8_t>(p + 3);
        float v[4][3];
        bool near = false;
        const int n = (flags & 0x12u) ? 4 : 3;  // a quad (walls are quads)
        for (int k = 0; k < 4; ++k) {
            const std::uint32_t kk = static_cast<std::uint32_t>(k < n ? k : n - 1);
            v[k][0] = static_cast<float>(guest::rd<std::int16_t>(p + 8 + 2 * kk)) / 8.0f;
            v[k][1] = static_cast<float>(guest::rd<std::int16_t>(p + 0x10 + 2 * kk)) / 8.0f;
            float z = static_cast<float>(guest::rd<std::int16_t>(p + 4)) + static_cast<float>(guest::rd<std::int16_t>(p + 0x18 + 2 * kk)) / 256.0f;
            if (flags & 4u) z *= 4.0f;
            v[k][2] = std::clamp(z, eye[2] - g_radius, eye[2] + g_radius);  // (an infinitely high wall: cut to the view)
            near = near || std::hypot(v[k][0] - eye[0], v[k][1] - eye[1]) < g_radius;
        }
        if (!near) continue;
        native::barriers::ShownQuad q{};
        const float lift = (flags & 2u) ? 0.0f : 0.08f;  // (ground a hair over the road's picture)
        const std::uint32_t game_count = native::barriers::game_polygon_count();
        collision_colour(type, flags, game_count && i >= game_count && !native::barriers::game_wall_piece(i), q);
        const auto add = [&](const float (*c)[3], int m, const native::barriers::ShownQuad &colour) {  // a polygon, as quads (0 f f+1 f+2)
            for (int f = 1; f + 1 < m; f += 2) {
                native::barriers::ShownQuad o = colour;
                const int strip[4] = {0, f, std::min(f + 2, m - 1), f + 1};  // (strip order)
                for (int k = 0; k < 4; ++k)
                    for (int a = 0; a < 3; ++a) o.v[static_cast<std::size_t>(k * 3 + a)] = c[strip[k]][a] + (a == 2 ? lift : 0.0f);
                g_box.push_back(o);
            }
        };
        if (g_cut_preview && (flags & 2u) && in_cut(v[0], v[2]) &&
            ((flags & 4u) || (std::fabs(g_cut_a[2] - v[0][2]) < 8.0f || std::fabs(g_cut_a[2] - v[1][2]) < 8.0f))) {
            // the stretch the cut will take yellow (only between its two points: the lead saw the whole wall lit), the rest as it is
            native::barriers::ShownQuad yellow = q;
            yellow.r = 0x80, yellow.g = 0x78, yellow.b = 0x10, yellow.a = 0x60;
            float part[8][3];
            // (a sliver under 1.5 units left past an end goes with the cut, as road_collision.inc does: shown yellow)
            const float cdx = g_cut_b[0] - g_cut_a[0], cdy = g_cut_b[1] - g_cut_a[1], clen = std::max(std::hypot(cdx, cdy), 0.01f);
            float ulo = 1e9f, uhi = -1e9f;
            for (int k = 0; k < 4; ++k) {
                const float u = ((v[k][0] - g_cut_a[0]) * cdx + (v[k][1] - g_cut_a[1]) * cdy) / (clen * clen);
                ulo = std::min(ulo, u), uhi = std::max(uhi, u);
            }
            const float sliver = 1.5f / clen;
            const float lo = (0.0f - ulo) < sliver ? -1e9f : 0.0f, hi = (uhi - 1.0f) < sliver ? 1e9f : 1.0f;
            for (const auto &[from, to, colour] : {std::tuple{-1e9f, lo, &q}, std::tuple{lo, hi, &yellow}, std::tuple{hi, 1e9f, &q}}) {
                if (from >= to) continue;
                const int m = native::barriers::clip_span(v, 4, g_cut_a[0], g_cut_a[1], g_cut_b[0], g_cut_b[1], from, to, part);
                add(part, m, *colour);
            }
            continue;
        }
        add(v, 4, q);
    }
    g_collision_shown = static_cast<int>(g_box.size());
}

// a collision polygon's corners (as the view draws them; an infinitely high wall's top cut to around z)
int collision_corners(std::uint32_t p, float v[4][3], float around_z) {
    const std::uint8_t flags = guest::rd<std::uint8_t>(p + 3);
    const int n = (flags & 0x12u) ? 4 : 3;
    for (int k = 0; k < 4; ++k) {
        const std::uint32_t kk = static_cast<std::uint32_t>(k < n ? k : n - 1);
        v[k][0] = static_cast<float>(guest::rd<std::int16_t>(p + 8 + 2 * kk)) / 8.0f;
        v[k][1] = static_cast<float>(guest::rd<std::int16_t>(p + 0x10 + 2 * kk)) / 8.0f;
        float z = static_cast<float>(guest::rd<std::int16_t>(p + 4)) + static_cast<float>(guest::rd<std::int16_t>(p + 0x18 + 2 * kk)) / 256.0f;
        if (flags & 4u) z = std::min(z * 4.0f, around_z + 200.0f);
        v[k][2] = z;
    }
    return n;
}

// the collision polygon the crosshair is on (within the tab's radius)
struct CollisionHit {
    std::uint32_t poly = 0;
    std::uint8_t type = 0, flags = 0;
    float t = 0, hit[3] = {}, middle[3] = {};
};
CollisionHit collision_pick(const float eye[3], const float dir[3]) {
    CollisionHit best;
    float nearest = 1e9f;
    const std::uint32_t polys = guest::rd<std::uint32_t>(game::TheTopologyTree + 0x10), num = guest::rd<std::uint32_t>(game::TheTopologyTree + 0x14);
    const auto tri = [&](const float *a, const float *b, const float *c) {  // the ray's distance to a triangle, or -1
        const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
        const float h[3] = {dir[1] * e2[2] - dir[2] * e2[1], dir[2] * e2[0] - dir[0] * e2[2], dir[0] * e2[1] - dir[1] * e2[0]};
        const float det = e1[0] * h[0] + e1[1] * h[1] + e1[2] * h[2];
        if (std::fabs(det) < 1e-9f) return -1.0f;
        const float f = 1.0f / det, sv[3] = {eye[0] - a[0], eye[1] - a[1], eye[2] - a[2]};
        const float u = f * (sv[0] * h[0] + sv[1] * h[1] + sv[2] * h[2]);
        if (u < 0 || u > 1) return -1.0f;
        const float q[3] = {sv[1] * e1[2] - sv[2] * e1[1], sv[2] * e1[0] - sv[0] * e1[2], sv[0] * e1[1] - sv[1] * e1[0]};
        const float w = f * (dir[0] * q[0] + dir[1] * q[1] + dir[2] * q[2]);
        if (w < 0 || u + w > 1) return -1.0f;
        return f * (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]);
    };
    const std::vector<bool> used = used_polygons();  // (not a cut wall: the lead aimed at a removed one)
    for (std::uint32_t i = 0; polys && i < num && i < used.size(); ++i) {
        if (!used[i]) continue;
        const std::uint32_t p = polys + i * 0x20u;
        float v[4][3];
        const int n = collision_corners(p, v, eye[2]);
        if (std::hypot(v[0][0] - eye[0], v[0][1] - eye[1]) > g_radius + 30.0f) continue;
        float t = tri(v[0], v[1], v[2]);
        if (n == 4) {
            const float t2 = tri(v[0], v[2], v[3]);
            if (t2 > 0 && (t < 0 || t2 < t)) t = t2;
        }
        if (t <= 0.05f || t >= nearest) continue;
        nearest = t;
        best.poly = p, best.t = t, best.type = guest::rd<std::uint8_t>(p + 2), best.flags = guest::rd<std::uint8_t>(p + 3);
        for (int a = 0; a < 3; ++a) {
            best.hit[a] = eye[a] + dir[a] * t;
            float m = 0;
            for (int k = 0; k < n; ++k) m += v[k][a];
            best.middle[a] = m / static_cast<float>(n);
        }
    }
    return best;
}

// a surface type's name and grip (the game's TerrainTypeInfoTable, 0x90 each: Name +0, static / dynamic friction +0x20 / +0x24)
std::string surface_name(int type) {
    const std::uint32_t info = game::TerrainTypeInfoTable + static_cast<std::uint32_t>(type) * 0x90u;
    std::string name;
    for (std::uint32_t at = guest::rd<std::uint32_t>(info), k = 0; at && k < 20; ++k) {
        const char ch = static_cast<char>(guest::rd<std::uint8_t>(at + k));
        if (!ch) break;
        name += ch;
    }
    return name.empty() ? "TYPE " + std::to_string(type) : shown(name);
}
float surface_grip(int type, bool sliding) { return guest::rd<float>(game::TerrainTypeInfoTable + static_cast<std::uint32_t>(type) * 0x90u + (sliding ? 0x24u : 0x20u)); }

// the tab's state: the first point of a wall cut / a new wall, the surface menu
struct CollisionTool {
    int pending = 0;  // 0 none, 1 a cut's first point, 2 a new wall's first point
    float a[3] = {};
    bool menu = false;
    int sel = 1;
    float target[3] = {};  // the ground polygon the menu changes (its middle)
    int target_type = 0;
};
CollisionTool g_ct;
CollisionHit g_chit;

int next_seq() {
    int n = 0;
    for (const WallCut &c : g.cuts) n = std::max(n, c.seq);
    for (const WallAdd &w : g.walls) n = std::max(n, w.seq);
    return n + 1;
}

// a new wall's line every ~2 units at the road the car drives on (the collision's ground polygons, not walls / ceilings:
// the one nearest the line's own height at that point), the wall's top 1.5 over it (the lead: "that 1.5 wall constantly
// in one go that flows with the shape of the road") - path z is that ground; the panels stand on it
std::vector<std::array<float, 3>> wall_path(const float a[3], const float b[3]) {
    std::vector<std::array<float, 3>> out;
    const float len = std::hypot(b[0] - a[0], b[1] - a[1]);
    const int n = std::clamp(static_cast<int>(std::ceil(len / 2.0f)), 1, 200);
    // the ground polygons whose boxes meet the line's box (once), then each point's height on them
    struct Tri {
        float v[3][3];
    };
    std::vector<Tri> tris;
    {
        const float lo[2] = {std::min(a[0], b[0]) - 2, std::min(a[1], b[1]) - 2}, hi[2] = {std::max(a[0], b[0]) + 2, std::max(a[1], b[1]) + 2};
        const std::uint32_t polys = guest::rd<std::uint32_t>(game::TheTopologyTree + 0x10), num = guest::rd<std::uint32_t>(game::TheTopologyTree + 0x14);
        const std::vector<bool> used = used_polygons();
        for (std::uint32_t i = 0; polys && i < num && i < used.size(); ++i) {
            const std::uint32_t p = polys + i * 0x20u;
            if (!used[i] || (guest::rd<std::uint8_t>(p + 3) & 0x0Au)) continue;  // walls, ceilings; what is in no list
            float v[4][3];
            const int k = collision_corners(p, v, a[2]);
            float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
            for (int c = 0; c < k; ++c) x0 = std::min(x0, v[c][0]), x1 = std::max(x1, v[c][0]), y0 = std::min(y0, v[c][1]), y1 = std::max(y1, v[c][1]);
            if (x1 < lo[0] || x0 > hi[0] || y1 < lo[1] || y0 > hi[1]) continue;
            for (int t = 0; t + 2 < k; ++t) tris.push_back({{{v[0][0], v[0][1], v[0][2]}, {v[t + 1][0], v[t + 1][1], v[t + 1][2]}, {v[t + 2][0], v[t + 2][1], v[t + 2][2]}}});
        }
    }
    for (int k = 0; k <= n; ++k) {
        const float t = static_cast<float>(k) / static_cast<float>(n);
        const float x = a[0] + (b[0] - a[0]) * t, y = a[1] + (b[1] - a[1]) * t, z = a[2] + (b[2] - a[2]) * t;
        float ground = z, best = 1e9f;
        for (const Tri &tr : tris) {
            const float *A = tr.v[0], *B = tr.v[1], *C = tr.v[2];
            const float d = (B[1] - C[1]) * (A[0] - C[0]) + (C[0] - B[0]) * (A[1] - C[1]);
            if (std::fabs(d) < 1e-6f) continue;
            const float l0 = ((B[1] - C[1]) * (x - C[0]) + (C[0] - B[0]) * (y - C[1])) / d, l1 = ((C[1] - A[1]) * (x - C[0]) + (A[0] - C[0]) * (y - C[1])) / d;
            const float l2 = 1.0f - l0 - l1;
            if (l0 < -0.01f || l1 < -0.01f || l2 < -0.01f) continue;
            const float h = l0 * A[2] + l1 * B[2] + l2 * C[2];
            if (std::fabs(h - z) < best) best = std::fabs(h - z), ground = h;  // (the level nearest the line: a road over a road)
        }
        out.push_back({x, y, ground});
    }
    return out;
}

// a path wall's panels (one per step, both sides): from 1 under the road to 1.5 over it
void path_panels(const std::vector<std::array<float, 3>> &path, std::vector<std::array<float, 12>> &out) {
    for (std::size_t k = 0; k + 1 < path.size(); ++k) {
        const auto &a = path[k], &b = path[k + 1];
        const float alo = a[2] - 1.0f, ahi = a[2] + 1.5f, blo = b[2] - 1.0f, bhi = b[2] + 1.5f;  // (under the road to 1.5 over it)
        out.push_back({a[0], a[1], alo, a[0], a[1], ahi, b[0], b[1], bhi, b[0], b[1], blo});
        out.push_back({b[0], b[1], blo, b[0], b[1], bhi, a[0], a[1], ahi, a[0], a[1], alo});
    }
}

// ---- the traffic paths (H112) ----
struct TrafficTool {
    std::vector<std::array<float, 3>> laying;  // the path being laid
    bool against = false, branch = false, cutting = false, has_a = false;
    std::array<float, 3> cut_a{};
};
TrafficTool g_tt;

// the saved path or cut with a point within 10 units of (x, y): its index (paths first, then cuts), -1 none
int traffic_at(float x, float y) {
    const auto &t = g.traffic;
    for (std::size_t k = 0; k < t.paths.size(); ++k)
        for (const auto &q : t.paths[k].pts)
            if (std::hypot(q[0] - x, q[1] - y) < 10.0f) return static_cast<int>(k);
    for (std::size_t k = 0; k < t.cuts.size(); ++k)
        for (const auto &q : {t.cuts[k].a, t.cuts[k].b})
            if (std::hypot(q[0] - x, q[1] - y) < 10.0f) return static_cast<int>(t.paths.size() + k);
    return -1;
}

void tool_traffic(std::uint16_t down) {
    constexpr std::uint16_t kR3 = 1u << 2;
    TrafficTool &t = g_tt;
    if (down & (kLeft | kRight)) t.against = !t.against, note(t.against ? "AGAINST THE RACE (60S)" : "WITH THE RACE (50S)");
    if (down & (kUp | kDown)) t.branch = !t.branch, note(t.branch ? "BRANCH: HALF THE TRAFFIC" : "REPLACES THE OLD WAY");
    if (down & kR3) {
        t.cutting = !t.cutting, t.has_a = false, t.laying.clear();
        note(t.cutting ? "CUT: X THE TWO ENDS" : "LAY A PATH");
    }
    if ((down & kTriangle) && !t.laying.empty()) t.laying.pop_back();
    if ((down & kTriangle) && t.cutting && t.has_a) t.has_a = false;
    if ((down & kCross) && g_target.kind != kNone) {
        const std::array<float, 3> hit{g_target.hit[0], g_target.hit[1], g_target.hit[2]};
        if (t.cutting && !t.has_a) {
            t.cut_a = hit, t.has_a = true;
        } else if (t.cutting) {
            remember();
            g.traffic.cuts.push_back({t.cut_a, hit});
            t.has_a = false;
            changed(false);
            note("CUT SAVED: AT THE NEXT LOAD");
            std::fprintf(stderr, "[editor] traffic cut %.1f %.1f -> %.1f %.1f (%zu on track %d)\n", t.cut_a[0], t.cut_a[1], hit[0], hit[1], g.traffic.cuts.size(), g_track);
        } else {
            if (!t.laying.empty() && std::hypot(hit[0] - t.laying.back()[0], hit[1] - t.laying.back()[1]) < 2.0f) return;
            t.laying.push_back(hit);
        }
    }
    if (down & kCircle) {
        if (t.laying.size() >= 2) {
            remember();
            g.traffic.paths.push_back({t.against, t.branch, t.laying});
            std::fprintf(stderr, "[editor] traffic path %zu (%s%s): %zu points, %.1f %.1f -> %.1f %.1f (track %d)\n", g.traffic.paths.size(),
                         t.against ? "against" : "with", t.branch ? ", branch" : "", t.laying.size(), t.laying.front()[0], t.laying.front()[1],
                         t.laying.back()[0], t.laying.back()[1], g_track);
            t.laying.clear();
            changed(false);
            note("PATH SAVED: AT THE NEXT LOAD");
        } else if (t.laying.empty() && g_target.kind != kNone) {
            const int k = traffic_at(g_target.hit[0], g_target.hit[1]);
            if (k < 0) return note("NO PATH HERE");
            remember();
            auto &set = g.traffic;
            if (k < static_cast<int>(set.paths.size())) set.paths.erase(set.paths.begin() + k);
            else set.cuts.erase(set.cuts.begin() + (k - static_cast<int>(set.paths.size())));
            changed(false);
            note("DELETED");
        }
    }
}

// a ribbon from a to b on the ground (raised a little), wide at a and narrow at b: the way it is driven
void ribbon(const float a[3], const float b[3], float wa, float wb, std::uint8_t r, std::uint8_t gr, std::uint8_t bl, std::uint8_t al) {
    const float dx = b[0] - a[0], dy = b[1] - a[1], L = std::hypot(dx, dy);
    if (L < 0.05f || g_box.size() >= 11000) return;
    const float nx = -dy / L, ny = dx / L;
    native::barriers::ShownQuad q{};
    const float pts[4][3] = {{a[0] + nx * wa, a[1] + ny * wa, a[2] + 0.4f}, {a[0] - nx * wa, a[1] - ny * wa, a[2] + 0.4f},
                             {b[0] + nx * wb, b[1] + ny * wb, b[2] + 0.4f}, {b[0] - nx * wb, b[1] - ny * wb, b[2] + 0.4f}};
    for (int k = 0; k < 4; ++k)
        for (int c = 0; c < 3; ++c) q.v[static_cast<std::size_t>(k * 3 + c)] = pts[k][c];
    q.r = r, q.g = gr, q.b = bl, q.a = al;
    g_box.push_back(q);
}

// the TRAFFIC tab's view: the loaded traffic routes, the saved paths and cuts, the path being laid (within 350 units)
void traffic_view(const float eye[3]) {
    g_box.clear();
    static std::vector<native::traffic_paths::Shown> routes;
    static unsigned ticks = 0;
    if (ticks++ % 30 == 0) routes = native::traffic_paths::traffic_routes();
    const auto near = [&](const float p[3]) { return std::hypot(p[0] - eye[0], p[1] - eye[1]) < 350.0f; };
    for (const auto &r : routes)
        for (std::size_t k = 0; k + 1 < r.pts.size(); ++k)
            if (near(r.pts[k].data()))
                ribbon(r.pts[k].data(), r.pts[k + 1].data(), 1.2f, 0.25f, r.against ? 0x10 : 0x80, 0x10, r.against ? 0x80 : 0x10, 0x60);
    for (const auto &p : g.traffic.paths)
        for (std::size_t k = 0; k + 1 < p.pts.size(); ++k)
            if (near(p.pts[k].data())) ribbon(p.pts[k].data(), p.pts[k + 1].data(), 1.8f, 0.4f, 0x10, 0x80, 0x10, 0x70);
    for (const auto &c : g.traffic.cuts) ribbon(c.a.data(), c.b.data(), 0.6f, 0.6f, 0x80, 0x80, 0x80, 0x70);
    const TrafficTool &t = g_tt;
    for (std::size_t k = 0; k + 1 < t.laying.size(); ++k) ribbon(t.laying[k].data(), t.laying[k + 1].data(), 1.8f, 0.4f, 0x80, 0x78, 0x10, 0x78);
    if (g_target.kind != kNone) {
        const float hit[3] = {g_target.hit[0], g_target.hit[1], g_target.hit[2]};
        if (!t.laying.empty()) ribbon(t.laying.back().data(), hit, 1.0f, 0.3f, 0x80, 0x78, 0x10, 0x40);
        if (t.cutting && t.has_a) ribbon(t.cut_a.data(), hit, 0.6f, 0.6f, 0x80, 0x80, 0x80, 0x50);
        const float up[3] = {hit[0] + 0.01f, hit[1], hit[2] + 3.0f};
        ribbon(hit, up, 0.3f, 0.3f, 0x80, 0x78, 0x10, 0x70);  // (a post at the crosshair)
    }
}

// ---- the AI line's guides (the lead 2026-12-11: "let me put points in the track editor just like the webui as
// guidelines for where the main road is") ----
struct LineTool {
    std::vector<std::array<float, 3>> laying;  // the guide being laid
};
LineTool g_lt;

void tool_line(std::uint16_t down) {
    LineTool &t = g_lt;
    if ((down & kTriangle) && !t.laying.empty()) t.laying.pop_back();
    if ((down & kCross) && g_target.kind != kNone) {
        const std::array<float, 3> hit{g_target.hit[0], g_target.hit[1], g_target.hit[2]};
        if (!t.laying.empty() && std::hypot(hit[0] - t.laying.back()[0], hit[1] - t.laying.back()[1]) < 2.0f) return;
        t.laying.push_back(hit);
    }
    if (down & kCircle) {
        if (t.laying.size() >= 2) {
            remember();
            g.lines.push_back(t.laying);
            std::fprintf(stderr, "[editor] AI line guide %zu: %zu points, %.1f %.1f -> %.1f %.1f (track %d)\n", g.lines.size(), t.laying.size(),
                         t.laying.front()[0], t.laying.front()[1], t.laying.back()[0], t.laying.back()[1], g_track);
            t.laying.clear();
            changed(false);
            note("GUIDE SAVED: REBUILD THE TRACK");
        } else if (t.laying.empty() && g_target.kind != kNone) {
            for (std::size_t k = 0; k < g.lines.size(); ++k)
                for (const auto &q : g.lines[k])
                    if (std::hypot(q[0] - g_target.hit[0], q[1] - g_target.hit[1]) < 10.0f) {
                        remember();
                        g.lines.erase(g.lines.begin() + static_cast<std::ptrdiff_t>(k));
                        changed(false);
                        return note("GUIDE DELETED");
                    }
            note("NO GUIDE HERE");
        }
    }
}

// the LINE tab's view: the loaded track's racing line (thin red, narrowing the way it is driven), the saved guides (cyan),
// the guide being laid (yellow), a post at the crosshair; within 400 units
void line_view(const float eye[3]) {
    g_box.clear();
    static std::vector<native::traffic_paths::Shown> routes;
    static unsigned ticks = 0;
    if (ticks++ % 30 == 0) routes = native::traffic_paths::racing_routes();
    const auto near = [&](const float p[3]) { return std::hypot(p[0] - eye[0], p[1] - eye[1]) < 400.0f; };
    for (const auto &r : routes)
        for (std::size_t k = 0; k + 1 < r.pts.size(); ++k)
            if (near(r.pts[k].data())) ribbon(r.pts[k].data(), r.pts[k + 1].data(), 0.9f, 0.2f, 0x80, 0x10, 0x10, 0x60);
    for (const auto &l : g.lines)
        for (std::size_t k = 0; k + 1 < l.size(); ++k)
            if (near(l[k].data())) ribbon(l[k].data(), l[k + 1].data(), 1.6f, 1.6f, 0x10, 0x70, 0x80, 0x70);
    const LineTool &t = g_lt;
    for (std::size_t k = 0; k + 1 < t.laying.size(); ++k) ribbon(t.laying[k].data(), t.laying[k + 1].data(), 1.6f, 1.6f, 0x80, 0x78, 0x10, 0x78);
    for (const auto &q : t.laying) {
        const float up[3] = {q[0] + 0.01f, q[1], q[2] + 2.0f};
        ribbon(q.data(), up, 0.3f, 0.3f, 0x80, 0x78, 0x10, 0x70);
    }
    if (g_target.kind != kNone) {
        const float hit[3] = {g_target.hit[0], g_target.hit[1], g_target.hit[2]};
        if (!t.laying.empty()) ribbon(t.laying.back().data(), hit, 1.0f, 1.0f, 0x80, 0x78, 0x10, 0x40);
        const float up[3] = {hit[0] + 0.01f, hit[1], hit[2] + 3.0f};
        ribbon(hit, up, 0.3f, 0.3f, 0x10, 0x70, 0x80, 0x70);
    }
}

// ---- the cops (H113) ----
struct CopsTool {
    int kind = 0;  // what cross places: 0 a speed trap, 1 a roadblock, 2 a landmark
    int lit_kind = -1, lit = -1;   // the one under the crosshair (within 8 units)
    int held_kind = -1, held = -1; // the one picked up (it follows the crosshair)
    std::vector<std::array<float, 2>> drawing;  // a landmark's corners being placed
};
CopsTool g_cop;
const char *const kCopKinds[3] = {"TRAP", "ROADBLOCK", "LANDMARK"};

void cops_take_over() {  // a first change: the loaded data becomes ours (then saved as cops<N>.txt)
    if (!g.cops_edited) g.cops = native::cops_edit::loaded(), g.cops_edited = true;
}

void cops_light(float x, float y) {
    CopsTool &t = g_cop;
    t.lit_kind = t.lit = -1;
    const auto &c = g.cops_edited ? g.cops : g.cops;
    float best = 8.0f;
    for (std::size_t k = 0; k < c.traps.size(); ++k)
        if (const float d = std::hypot(c.traps[k].x - x, c.traps[k].y - y); d < best) best = d, t.lit_kind = 0, t.lit = static_cast<int>(k);
    for (std::size_t k = 0; k < c.blocks.size(); ++k)
        if (const float d = std::hypot(c.blocks[k].x - x, c.blocks[k].y - y); d < best) best = d, t.lit_kind = 1, t.lit = static_cast<int>(k);
    if (t.lit < 0)
        for (std::size_t k = 0; k < c.landmarks.size(); ++k)
            for (const auto &v : c.landmarks[k].verts)
                if (const float d = std::hypot(v[0] - x, v[1] - y); d < best) best = d, t.lit_kind = 2, t.lit = static_cast<int>(k);
}

std::string cop_name(const char *prefix) {
    for (int k = 1;; ++k) {
        const std::string n = std::string(prefix) + std::to_string(g_track) + "_" + std::to_string(k);
        bool used = false;
        for (const auto &t : g.cops.traps) used = used || t.name == n;
        for (const auto &b : g.cops.blocks) used = used || b.name == n;
        if (!used) return n;
    }
}

void tool_cops(std::uint16_t down) {
    constexpr std::uint16_t kR3 = 1u << 2;
    CopsTool &t = g_cop;
    if (!g.cops_edited && g.cops.empty()) g.cops = native::cops_edit::loaded();  // (shown as loaded until a change takes them over)
    const bool aimed = g_target.kind != kNone;
    const float hx = g_target.hit[0], hy = g_target.hit[1];
    if (t.held < 0 && aimed) cops_light(hx, hy);
    auto &c = g.cops;
    const auto change = [&] { cops_take_over(), remember(); };
    if (down & kR3) {
        if (t.lit_kind == 1 && t.held < 0) {
            change(), c.blocks[static_cast<std::size_t>(t.lit)].closure = !c.blocks[static_cast<std::size_t>(t.lit)].closure, changed(false);
            note(c.blocks[static_cast<std::size_t>(t.lit)].closure ? "ROAD CLOSURE" : "NO ROAD CLOSURE");
        } else {
            t.kind = (t.kind + 1) % 3, t.drawing.clear();
            note(std::string("PLACE: ") + kCopKinds[t.kind]);
        }
    }
    if ((down & kTriangle) && !t.drawing.empty()) t.drawing.pop_back();
    if ((down & kCross) && aimed) {
        if (t.held >= 0) {  // put down
            const std::size_t k = static_cast<std::size_t>(t.held);
            if (t.held_kind == 0) c.traps[k].x = hx, c.traps[k].y = hy;
            else if (t.held_kind == 1) c.blocks[k].x = hx, c.blocks[k].y = hy;
            t.held = t.held_kind = -1;
            changed(false);
            note("PUT DOWN");
        } else if (t.lit >= 0 && t.lit_kind < 2) {  // pick up (the undo has it where it was)
            change();
            t.held = t.lit, t.held_kind = t.lit_kind;
        } else if (t.kind == 2) {
            if (t.drawing.size() < 6) t.drawing.push_back({hx, hy});
            if (t.drawing.size() == 6) note("6 CORNERS: O CLOSES IT");
        } else {
            change();
            if (t.kind == 0) c.traps.push_back({cop_name("Trap"), hx, hy, false, false});
            else c.blocks.push_back({cop_name("RB"), hx, hy, 0, 0, 1, false});
            changed(false);
            note(t.kind == 0 ? "TRAP PLACED" : "ROADBLOCK PLACED");
            std::fprintf(stderr, "[editor] %s placed at %.1f %.1f (track %d)\n", kCopKinds[t.kind], hx, hy, g_track);
        }
    }
    if (down & kCircle) {
        if (t.drawing.size() >= 3) {
            change();
            native::cops_edit::Landmark m;
            m.verts = t.drawing;
            c.landmarks.push_back(m);
            t.drawing.clear();
            changed(false);
            note("LANDMARK PLACED: DPAD UP / DOWN ITS PLACE NAME");
        } else if (t.held >= 0) {
            g = g_undo.back(), g_undo.pop_back();  // (back where it was)
            t.held = t.held_kind = -1;
        } else if (t.lit >= 0) {
            change();
            const std::size_t k = static_cast<std::size_t>(t.lit);
            if (t.lit_kind == 0) c.traps.erase(c.traps.begin() + static_cast<long>(k));
            else if (t.lit_kind == 1) c.blocks.erase(c.blocks.begin() + static_cast<long>(k));
            else c.landmarks.erase(c.landmarks.begin() + static_cast<long>(k));
            t.lit = t.lit_kind = -1;
            changed(false);
            note("DELETED");
        }
    }
    if ((down & (kLeft | kRight | kUp | kDown)) && t.lit >= 0 && t.held < 0) {
        change();
        const std::size_t k = static_cast<std::size_t>(t.lit);
        const int step = (down & (kRight | kUp)) ? 1 : -1;
        if (t.lit_kind == 0 && (down & (kLeft | kRight))) {  // none, forward, reverse, both: one start per direction on the track
            auto &tr = c.traps[k];
            int s = (tr.forward_start ? 1 : 0) | (tr.reverse_start ? 2 : 0);
            s = (s + step + 4) % 4;
            tr.forward_start = s & 1, tr.reverse_start = s & 2;
            for (std::size_t o = 0; o < c.traps.size(); ++o)
                if (o != k) c.traps[o].forward_start = c.traps[o].forward_start && !tr.forward_start, c.traps[o].reverse_start = c.traps[o].reverse_start && !tr.reverse_start;
        } else if (t.lit_kind == 1) {
            auto &b = c.blocks[k];
            if (down & (kLeft | kRight)) b.direction = (b.direction + step + 3) % 3;
            if (down & kUp) b.difficulty = (b.difficulty + 1) % 3;
            if (down & kDown) b.spike_side = (b.spike_side + 1) % 3;
        } else if (t.lit_kind == 2) {
            auto &m = c.landmarks[k];
            if (down & (kUp | kDown)) m.type = std::max(0, m.type + ((down & kUp) ? 1 : -1));
            if (down & (kLeft | kRight)) m.uncloak = !m.uncloak;
        }
        changed(false);
    }
}

std::string cops_info() {
    const CopsTool &t = g_cop;
    const auto &c = g.cops;
    const int k = t.held >= 0 ? t.held : t.lit, kind = t.held >= 0 ? t.held_kind : t.lit_kind;
    if (k >= 0 && kind == 0) {
        const auto &tr = c.traps[static_cast<std::size_t>(k)];
        return "TRAP " + tr.name.substr(0, 16) + (tr.forward_start && tr.reverse_start ? "  BE A COP BOTH" : tr.forward_start ? "  BE A COP FWD"
                                                   : tr.reverse_start ? "  BE A COP REV" : "");
    }
    if (k >= 0 && kind == 1) {
        static const char *const dirs[3] = {"BOTH WAYS", "FORWARD", "REVERSE"}, *const diff[3] = {"EASY", "MEDIUM", "HARD"};
        const auto &b = c.blocks[static_cast<std::size_t>(k)];
        return "ROADBLOCK " + std::string(dirs[b.direction % 3]) + " " + diff[b.difficulty % 3] + " SPIKES " + std::to_string(b.spike_side) +
               (b.closure ? " CLOSURE" : "");
    }
    if (k >= 0 && kind == 2) {
        const auto &m = c.landmarks[static_cast<std::size_t>(k)];
        return "LANDMARK PLACE " + std::to_string(m.type) + (m.uncloak ? " UNCLOAK" : "");
    }
    if (!t.drawing.empty()) return "LANDMARK " + std::to_string(t.drawing.size()) + " CORNERS";
    return std::string("PLACE ") + kCopKinds[t.kind] + "  " + std::to_string(c.traps.size()) + " TRAPS " + std::to_string(c.blocks.size()) + " BLOCKS " +
           std::to_string(c.landmarks.size()) + " MARKS";
}

std::string cops_help() {
    const CopsTool &t = g_cop;
    if (t.held >= 0) return "X PUT DOWN  O BACK";
    if (!t.drawing.empty()) return "X CORNER  O CLOSE  TRIANGLE BACK";
    if (t.lit_kind == 0) return "X PICK UP  O DELETE  DPAD BE A COP START";
    if (t.lit_kind == 1) return "X PICK UP  O DELETE  DPAD WAY HARD SPIKES  R3 CLOSURE";
    if (t.lit_kind == 2) return "O DELETE  DPAD PLACE NAME / UNCLOAK";
    return "X PLACE  R3 WHAT";
}

// the COPS tab's view (within 450 units): traps as posts, roadblocks as crosses, landmarks as outlines
void cops_view(const float eye[3]) {
    g_box.clear();
    const CopsTool &t = g_cop;
    const auto &c = g.cops;
    const bool aimed = g_target.kind != kNone;
    const auto near = [&](float x, float y) { return std::hypot(x - eye[0], y - eye[1]) < 450.0f; };
    static std::unordered_map<long long, float> zs;  // (the nearest route point's height, by place)
    const auto z_of = [&](float x, float y) {
        const long long key = (static_cast<long long>(std::lround(x * 4)) << 32) ^ static_cast<long long>(std::lround(y * 4) & 0xFFFFFFFF);
        const auto it = zs.find(key);
        if (it != zs.end()) return it->second;
        const float z = native::cops_edit::route_z(x, y, eye[2] - 20.0f);
        if (zs.size() > 4000) zs.clear();
        return zs[key] = z;
    };
    for (std::size_t k = 0; k < c.traps.size(); ++k) {
        const auto &tr = c.traps[k];
        const bool held = t.held_kind == 0 && t.held == static_cast<int>(k), lit = t.lit_kind == 0 && t.lit == static_cast<int>(k);
        const float x = held && aimed ? g_target.hit[0] : tr.x, y = held && aimed ? g_target.hit[1] : tr.y;
        if (!near(x, y)) continue;
        const float z = held && aimed ? g_target.hit[2] : z_of(x, y);
        const float a[3] = {x, y, z}, b[3] = {x + 0.01f, y, z + (lit || held ? 9.0f : 6.0f)};
        const std::uint8_t r = tr.reverse_start ? 0x80 : 0x10, gr = tr.forward_start || tr.reverse_start ? 0x80 : 0x30, bl = tr.forward_start && !tr.reverse_start ? 0x10 : 0x80;
        ribbon(a, b, 0.8f, 0.8f, r, gr, bl, lit || held ? 0x80 : 0x60);
    }
    for (std::size_t k = 0; k < c.blocks.size(); ++k) {
        const auto &bk = c.blocks[k];
        const bool held = t.held_kind == 1 && t.held == static_cast<int>(k), lit = t.lit_kind == 1 && t.lit == static_cast<int>(k);
        const float x = held && aimed ? g_target.hit[0] : bk.x, y = held && aimed ? g_target.hit[1] : bk.y;
        if (!near(x, y)) continue;
        const float z = held && aimed ? g_target.hit[2] : z_of(x, y);
        const float s = lit || held ? 6.0f : 4.0f;
        const float a1[3] = {x - s, y - s, z}, b1[3] = {x + s, y + s, z}, a2[3] = {x - s, y + s, z}, b2[3] = {x + s, y - s, z};
        const std::uint8_t r = 0x80, gr = static_cast<std::uint8_t>(0x50 - 0x18 * (bk.difficulty % 3));
        ribbon(a1, b1, 0.7f, 0.7f, r, gr, 0x10, lit || held ? 0x80 : 0x60);
        ribbon(a2, b2, 0.7f, 0.7f, r, gr, 0x10, lit || held ? 0x80 : 0x60);
    }
    for (std::size_t k = 0; k < c.landmarks.size(); ++k) {
        const auto &m = c.landmarks[k];
        if (m.verts.empty() || !near(m.verts[0][0], m.verts[0][1])) continue;
        const bool lit = t.lit_kind == 2 && t.lit == static_cast<int>(k);
        for (std::size_t v = 0; v < m.verts.size(); ++v) {
            const auto &p = m.verts[v], &q = m.verts[(v + 1) % m.verts.size()];
            const float a[3] = {p[0], p[1], z_of(p[0], p[1])}, b[3] = {q[0], q[1], z_of(q[0], q[1])};
            ribbon(a, b, 0.5f, 0.5f, 0x80, 0x80, 0x80, lit ? 0x80 : 0x50);
        }
    }
    for (std::size_t v = 0; v < t.drawing.size(); ++v) {
        const auto &p = t.drawing[v];
        const float a[3] = {p[0], p[1], z_of(p[0], p[1])};
        if (v + 1 < t.drawing.size()) {
            const auto &q = t.drawing[v + 1];
            const float b[3] = {q[0], q[1], z_of(q[0], q[1])};
            ribbon(a, b, 0.5f, 0.5f, 0x80, 0x78, 0x10, 0x78);
        } else if (aimed) {
            const float b[3] = {g_target.hit[0], g_target.hit[1], g_target.hit[2]};
            ribbon(a, b, 0.4f, 0.4f, 0x80, 0x78, 0x10, 0x50);
        }
    }
    if (aimed) {
        const float hit[3] = {g_target.hit[0], g_target.hit[1], g_target.hit[2]}, up[3] = {hit[0] + 0.01f, hit[1], hit[2] + 3.0f};
        ribbon(hit, up, 0.3f, 0.3f, 0x80, 0x78, 0x10, 0x70);
    }
}

void tool_collision(std::uint16_t down) {
    if (g_ct.menu) {  // the surface menu: D-pad up / down, cross sets it, circle closes
        if (down & kUp) g_ct.sel = g_ct.sel <= 1 ? 31 : g_ct.sel - 1;
        if (down & kDown) g_ct.sel = g_ct.sel >= 31 ? 1 : g_ct.sel + 1;
        if (down & kCircle) g_ct.menu = false;
        if (down & kCross) {
            remember();
            SurfaceChange c{g_ct.target[0], g_ct.target[1], g_ct.target[2], g_ct.sel};
            g.surfaces.erase(std::remove_if(g.surfaces.begin(), g.surfaces.end(), [&](const SurfaceChange &o) {
                return std::fabs(o.x - c.x) < 0.3f && std::fabs(o.y - c.y) < 0.3f && std::fabs(o.z - c.z) < 0.3f; }), g.surfaces.end());
            g.surfaces.push_back(c);
            g_ct.menu = false;
            note(surface_name(g_ct.sel));
            changed(true), g_view_dirty = true;
        }
        return;
    }
    if (down & kUp) g_radius = std::min(200.0f, g_radius + 10.0f);
    if (down & kDown) g_radius = std::max(20.0f, g_radius - 10.0f);
    if (!g_chit.poly) return;
    const bool wall = (g_chit.flags & 2u) != 0;
    if (down & kCross) {  // a wall cut: two points along a wall
        if (!wall) return note("AIM AT A WALL");
        if (g_ct.pending != 1) {
            g_ct.pending = 1, std::copy(g_chit.hit, g_chit.hit + 3, g_ct.a);
        } else {
            remember();
            const WallCut cut{g_ct.a[0], g_ct.a[1], g_chit.hit[0], g_chit.hit[1], (g_ct.a[2] + g_chit.hit[2]) / 2, next_seq()};
            g.cuts.push_back(cut);
            // the barrier models standing on the cut go with it (the lead: the tyre wall stayed after its wall was cut):
            // the track's pieces with BARRIER in their names within 2 units of the line, and placed barriers on it
            int gone = 0;
            const float dx = cut.x1 - cut.x0, dy = cut.y1 - cut.y0, len2 = dx * dx + dy * dy;
            const auto on_cut = [&](float x, float y, float z) {
                if (len2 < 1e-4f || std::fabs(z - cut.z) > 6.0f) return false;
                const float u = ((x - cut.x0) * dx + (y - cut.y0) * dy) / len2;
                return u > -0.05f && u < 1.05f && std::hypot(x - (cut.x0 + dx * u), y - (cut.y0 + dy * u)) < 2.0f;
            };
            for (std::uint32_t i = 0; i < kSections; ++i) {
                const std::uint32_t header = guest::rd<std::uint32_t>(kSectionTable + 4u * i);
                if (!header) continue;
                const std::uint32_t instances = guest::rd<std::uint32_t>(header + 0x1C), infos = guest::rd<std::uint32_t>(header + 0x14);
                const std::int32_t count = guest::rd<std::int32_t>(header + 0x20);
                for (std::int32_t n = 0; instances && infos && n < count && n < 20000; ++n) {
                    const std::uint32_t inst = instances + static_cast<std::uint32_t>(n) * 0x30u;
                    if (guest::rd<std::uint16_t>(inst + 0x0E) & 0x210u) continue;
                    const float x = guest::rd<float>(inst + 0x10), y = guest::rd<float>(inst + 0x14), z = guest::rd<float>(inst + 0x18);
                    if (!on_cut(x, y, z)) continue;
                    Pick p;
                    p.instance = inst, p.header = header;
                    p.name = solid_name(info_solid(infos + static_cast<std::uint32_t>(guest::rd<std::int16_t>(inst + 0x0C)) * 0x28u));
                    if (p.name.find("BARRIER") == std::string::npos) continue;
                    edit_of(p).hidden = true, ++gone;
                }
            }
            const std::size_t placed = g.barriers.size();
            g.barriers.erase(std::remove_if(g.barriers.begin(), g.barriers.end(), [&](const Barrier &b) {
                                 return on_cut((b.x0 + b.x1) / 2, (b.y0 + b.y1) / 2, b.z); }),
                             g.barriers.end());
            gone += static_cast<int>(placed - g.barriers.size());
            g_ct.pending = 0;
            note(gone ? "WALL AND " + std::to_string(gone) + " BARRIER PIECES OUT" : "WALL TAKEN OUT");
            changed(true), g_view_dirty = true;
        }
    }
    if (down & kCircle) {  // a new wall: two points on the ground
        if (g_ct.pending != 2) {
            g_ct.pending = 2, std::copy(g_chit.hit, g_chit.hit + 3, g_ct.a);
        } else {
            remember();
            WallAdd w{g_ct.a[0], g_ct.a[1], g_ct.a[2], g_chit.hit[0], g_chit.hit[1], g_chit.hit[2], {}, next_seq()};
            w.path = wall_path(g_ct.a, g_chit.hit);
            g.walls.push_back(w);
            g_ct.pending = 0;
            note("WALL PUT IN");
            changed(true), g_view_dirty = true;
        }
    }
    if (down & kSquare) {  // the surface menu for the ground polygon aimed at
        if (wall) return note("AIM AT THE GROUND");
        g_ct.menu = true, g_ct.sel = std::clamp<int>(g_chit.type, 1, 31), g_ct.target_type = g_chit.type;
        std::copy(g_chit.middle, g_chit.middle + 3, g_ct.target);
    }
}

void collision_overlay(native::hud_label::Editor &e) {
    if (!g_ct.menu) return;
    constexpr int kRows = 14;
    const int first = std::clamp(g_ct.sel - kRows / 2, 1, 31 - kRows + 1);
    e.picker = true;
    e.picker_title = "< SURFACE: " + surface_name(g_ct.target_type) + " >";
    for (int t = first; t < first + kRows && t <= 31; ++t) {
        char grip[32];
        std::snprintf(grip, sizeof grip, "  %.2f %.2f", static_cast<double>(surface_grip(t, false)), static_cast<double>(surface_grip(t, true)));
        std::string row = surface_name(t);
        if (row.size() > 12) row.resize(12);
        e.picker_rows.push_back(row + grip);
    }
    e.picker_lit = g_ct.sel - first;
    e.picker_count = "GRIP STILL/SLIDE  X SET";
}

// FlailerRenderManager::RenderLayer(this, layer, view): the flailer HUD (lap times, the map, ...) not drawn while the free camera hides the HUD (editing, photo mode: free_cam.cpp)
// (2026-12-11, the lead's editor session on Palm City Street ended in "out of memory" breaks in bMalloc under SlotPool::Malloc
// <- FlailerObjectChunk::CreateFlailerStrip, then wild pointers and an endless loop in ~FlailerStrip) RenderLayer is also
// where the layer's strips are let go: each taken off the layer's list after its Render, then destroyed (strip + 0x10
// set) or put back on CachedFlailerStripList. Skipping it whole left every strip something still queued (a message, a
// pursuit's HUD, a popup) on the list, frame after frame, until the strips' pool had eaten the heap. So the hidden layer
// is emptied the game's way, only the Render call left out.
bool render_layer(ps2::Cpu &c) {
    if (!native::free_cam::hides_hud() && !native::port::coupling_skip("layers")) return false;
    const std::uint32_t head = c.r[4].w[0] + (c.r[5].w[0] << 3);
    const ps2::Cpu saved = c;
    int n = 0;
    for (std::uint32_t s = ps2::ld32(head); s != head && s >= 0x00100000u && n < 100000; s = ps2::ld32(head), ++n) {
        const std::uint32_t next = ps2::ld32(s), prev = ps2::ld32(s + 4u);
        ps2::st32(prev, next), ps2::st32(next + 4u, prev);
        if (ps2::ld32(s + 0x10u)) {
            ps2::NoUnwind hold;
            c = saved;
            c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x200u) & ~15u);
            c.r[4].sd[0] = static_cast<std::int32_t>(s), c.r[5].sd[0] = 3;
            ps2::call(c, game::FlailerStrip_dtor, 32);
        } else {
            const std::uint32_t tail = ps2::ld32(game::CachedFlailerStripList + 4u);
            ps2::st32(tail, s), ps2::st32(game::CachedFlailerStripList + 4u, s);
            ps2::st32(s + 4u, tail), ps2::st32(s, game::CachedFlailerStripList);
        }
    }
    c = saved;
    // (measured, Palm City Street, edit mode from the race's start: ~36 strips a frame, 133,050 in 3,700 frames)
    static std::uint64_t total = 0, told = 0;
    total += static_cast<std::uint64_t>(n);
    if (total >= (told ? told * 100 : 1000)) {  // (said at 1,000, 100,000, 10,000,000: a sign of it, not a flood)
        told = total;
        std::fprintf(stderr, "[editor] the hidden HUD layers' strips let go so far: %llu\n", static_cast<unsigned long long>(total));
    }
    c.r[2].sd[0] = n;
    return true;
}

// Player::RenderHud(this) / RenderTrackMap: not drawn while the free camera hides the HUD (editing, photo mode)
// (one handler a hook: after editing, H109's 3-4 player HUD / map (hud4.cpp), then the new cars' tach (new_cars.cpp))
bool render_hud(ps2::Cpu &c) { return native::port::coupling_skip("hud") || native::free_cam::hides_hud() || (!game::kRelease && native::hud4::player_hud(c)) || native::new_cars::render_hud(c); }
bool render_map(ps2::Cpu &c) { return native::port::coupling_skip("map") || native::free_cam::hides_hud() || native::hud4::player_map(c); }

std::string tool_help() {
    switch (g_tool) {
    case kToolMove: return g_grab.kind != kNone ? "X DROP  O BACK  DPAD HEIGHT" : "X GRAB";
    case kToolTurn: return g_grid ? "DPAD TURN  R3 GRID ON" : "DPAD TURN  R3 GRID";
    case kToolDelete: return "X DELETE";
    case kToolCopy: return g_carrying ? "X PLACE  O STOP  DPAD TURN" : "X COPY";
    case kToolModels: return g_picker.open ? "DPAD CHOOSE  X TAKE" : "X PLACE  O LIST  DPAD TURN";
    case kToolRace: return "X GATE O FINISH R3 START  DPAD L CP ON/OFF  R SPLIT (NO CP: ALL)";
    case kToolCops: return cops_help();
    case kToolTraffic:
        return g_tt.cutting ? (g_tt.has_a ? "X THE OTHER END  TRIANGLE BACK" : "X ONE END  R3 PATHS")
                            : g_tt.laying.empty() ? "X POINT  O DELETE  DPAD WAY  R3 CUT" : "X POINT  O END  TRIANGLE BACK";
    case kToolLine: return g_lt.laying.empty() ? "X POINT  O DELETE" : "X POINT  O END  TRIANGLE BACK";
    case kToolCollision:
        return g_ct.menu ? "DPAD CHOOSE  X SET" : g_ct.pending == 1 ? "X: THE OTHER END OF THE CUT" : g_ct.pending == 2 ? "O: THE OTHER END OF THE WALL"
                                                                                                                       : "X CUT  O WALL  SQUARE SURFACE";
    default: return "X PLACE  O JOIN  R3 KIND";
    }
}

std::string target_info(const float eye[3]) {
    if (std::chrono::steady_clock::now() < g_note_until) return g_note;
    if (g_tool == kToolBarrier)
        return (g_type == 0 ? std::string("TYRE WALL ") : shown(g_types[static_cast<std::size_t>(g_type)]).substr(0, 12) + " ") +
               std::to_string(static_cast<int>(g_length)) + " LONG  " + std::to_string(g.barriers.size()) + " PLACED";
    if ((g_tool == kToolCopy || g_tool == kToolModels) && g_carrying) return shown(g_carry.name);
    if (g_tool == kToolCollision) {
        if (!g_chit.poly) return "RADIUS " + std::to_string(static_cast<int>(g_radius)) + "  " + std::to_string(g_collision_shown) + " POLYGONS";
        if (g_chit.flags & 8u) return "CEILING";
        if (g_chit.flags & 2u) return (g_chit.flags & 4u) ? "WALL (INFINITE)" : "WALL " + surface_name(g_chit.type);
        return surface_name(g_chit.type);
    }
    if (g_tool == kToolCops) return cops_info();
    if (g_tool == kToolTraffic)
        return std::string(g_tt.against ? "AGAINST" : "WITH") + (g_tt.branch ? " BRANCH  " : " REPLACE  ") +
               (g_tt.laying.empty() ? std::to_string(g.traffic.paths.size()) + " PATHS " + std::to_string(g.traffic.cuts.size()) + " CUTS"
                                    : std::to_string(g_tt.laying.size()) + " POINTS");
    if (g_tool == kToolLine)
        return g_lt.laying.empty() ? std::to_string(g.lines.size()) + " GUIDES" : std::to_string(g_lt.laying.size()) + " POINTS";
    if (g_tool == kToolRace)
        return (race_set(g.race) ? std::string() : std::string("THE TRACK'S OWN  ")) +
               std::to_string((race_set(g.race) ? g.race : shown_game_race()).active().size()) + "/" +
               std::to_string((race_set(g.race) ? g.race : shown_game_race()).checkpoints.size()) + " CHECKPOINTS " +
               std::to_string(std::min<std::size_t>(3, (race_set(g.race) ? g.race : shown_game_race()).splits().size())) + " SPLITS" + (g.race.checkpoints_on ? "" : " (OFF)") + (g.race.has_start ? "  START" : "") + (g.race.has_finish ? "  FINISH" : "");
    switch (g_target.kind) {
    case kScenery: return shown(g_target.scenery.name);
    case kBarrier: return "PLACED BARRIER " + std::to_string(g_target.index + 1);
    case kCopy: return "COPY " + shown(g.copies[static_cast<std::size_t>(g_target.index)].name);
    default: {  // nothing under the crosshair: where the camera is
        char buf[64];
        std::snprintf(buf, sizeof buf, "X %d  Y %d  Z %d", static_cast<int>(eye[0]), static_cast<int>(eye[1]), static_cast<int>(eye[2]));
        return buf;
    }
    }
}

}  // namespace

// (H159) the texture of the first scenery triangle the ray meets (hash 0: none), its name in the game's data
Texel texture_at(const float eye[3], const float dir[3]) {
    Texel out;
    const Pick hit = pick(eye, dir);
    if (!hit.instance) return out;
    float r[9], p[3];
    instance_matrix(hit.instance, r, p);
    const StripMesh *strip = nullptr;
    ray_mesh(info_solid(guest::rd<std::uint32_t>(hit.header + 0x14) + static_cast<std::uint32_t>(guest::rd<std::int16_t>(hit.instance + 0x0C)) * 0x28u), r, p, eye, dir, &strip);
    if (!strip || !strip->texture_hash) return out;
    out.hash = strip->texture_hash;
    if (strip->texture_info)
        for (std::uint32_t k = 0; k < 24; ++k) {
            const char ch = static_cast<char>(guest::rd<std::uint8_t>(strip->texture_info + 0x8 + k));
            if (!ch) break;
            out.name += ch;
        }
    return out;
}
void put_car(ps2::Cpu &c, std::uint32_t car, const float pos[3], float heading) { drop_car(c, car, pos, heading); }

// NFS_CHECK_VIEW=front|side|rear|top|all (the lead 2026-11-17: "a side view ... so that you can auto test it quickly, maybe
// also a top view"): once the race runs the world pauses (edit mode) and the camera sits on that side of the player's car,
// looking at it: in front, to its right, behind, straight above; "all" steps through the four every 40 frames (a run with
// --frames-dir / --frame-every 40 pictures every side). The editor's tools and overlay stay off. NFS_CHECK_DIST: metres (6)
int check_view() {
    static const int v = [] {
        const char *e = std::getenv("NFS_CHECK_VIEW");
        if (!e || !*e) return -1;
        const std::string s = e;
        return s == "front" ? 0 : s == "side" ? 1 : s == "rear" ? 2 : s == "top" ? 3 : s == "all" ? 4 : 1;
    }();
    return v;
}
void place_check_camera(std::uint32_t mover, std::uint32_t car) {
    if (!car) return;
    for (const std::uint32_t off : {kHeightInc, kForwardInc, kForwardAnalogInc, kStrafeInc, kTurnHInc}) ps2::st32(mover + off, 0);
    static const float dist = [] { const char *e = std::getenv("NFS_CHECK_DIST"); return e ? static_cast<float>(std::atof(e)) : 6.0f; }();
    static std::uint64_t first = 0;
    if (!first) first = ps2::frame_count();
    const int view = check_view() == 4 ? static_cast<int>(((ps2::frame_count() - first) / 40) % 4) : check_view();
    const std::uint32_t st = car + 0x40u;  // CarState: Position +0x20, BodyMatrix +0x50 (rows: forward, left, up)
    float pos[3], fwd[3], left[3];
    for (std::uint32_t k = 0; k < 3; ++k)
        pos[k] = guest::rd<float>(st + 0x20u + 4u * k), fwd[k] = guest::rd<float>(st + 0x50u + 4u * k), left[k] = guest::rd<float>(st + 0x60u + 4u * k);
    const float centre[3] = {pos[0], pos[1], pos[2] + 0.6f};
    float eye[3];
    for (int k = 0; k < 3; ++k) {
        const float along = view == 0 ? dist : view == 2 ? -dist : view == 3 ? 0.01f : 0.0f, across = view == 1 ? -dist : 0.0f;
        eye[k] = centre[k] + fwd[k] * along + left[k] * across;
    }
    eye[2] += view == 3 ? dist * 1.5f : 0.3f;
    for (std::uint32_t k = 0; k < 3; ++k) {
        ps2::st32(game::DebugWorldCameraMover_Eye + 4u * k, std::bit_cast<std::uint32_t>(eye[k]));
        ps2::st32(game::DebugWorldCameraMover_Look + 4u * k, std::bit_cast<std::uint32_t>(centre[k]));
    }
}

void tick(ps2::Cpu &c) {
    const bool want = ps2::edit_mode() && native::modern_mode::on();
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index());
    const bool in_race = player && guest::rd<std::uint32_t>(player + 4);
    if (g_active && (!want || !in_race || player != g_player)) leave(c);
    if (!in_race) {
        if (ps2::edit_mode()) ps2::set_edit_mode(false);  // no race: nothing to edit
        g_drive.pending = false;
        return;
    }
    if (!native::modern_mode::on()) return;
    load_track(current_track());
    {  // the scenery changes onto sections loaded since (every 20 ticks)
        static unsigned ticks = 0;
        if (++ticks % 20 == 0 && !g_known.empty()) {
            const auto t0 = std::chrono::steady_clock::now();
            apply_edits();
            if (static const bool log = std::getenv("NFS_EDIT_APPLY_LOG") != nullptr; log && ticks % 200 == 0) {
                std::size_t n = 0;
                for (std::uint32_t i = 0; i < kSections; ++i)
                    if (const std::uint32_t h = guest::rd<std::uint32_t>(kSectionTable + 4u * i)) n += static_cast<std::size_t>(std::max(guest::rd<std::int32_t>(h + 0x20), 0));
                std::fprintf(stderr, "[editor] apply_edits: %zu pieces x %zu instances, %.2f ms\n", g_known.size(), n,
                             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            }
        }
    }
    if (g_drive.pending && !g_active) {
        g_drive.pending = false;
        drop_car(c, guest::rd<std::uint32_t>(player + 4), g_drive.pos, g_drive.yaw);
    }
    {  // NFS_EDITOR_START=1: edit mode on by itself once the race runs (for testing without a keyboard: F4 does it by hand)
        static const bool autostart = [] { const char *v = std::getenv("NFS_EDITOR_START"); return v && (*v == '1' || std::strcmp(v, "collision") == 0 || std::strcmp(v, "traffic") == 0 || std::strcmp(v, "cops") == 0 || std::strcmp(v, "line") == 0); }();
        static bool started = false;
        const std::uint32_t rc = guest::rd<std::uint32_t>(game::pRaceCoordinator);
        if (autostart && !started && rc && guest::rd<std::int32_t>(rc) == 3) {
            started = true, ps2::set_editor_session(true), ps2::set_edit_mode(true);
            // (NFS_EDITOR_START=collision / traffic: straight into the COLLISION / TRAFFIC tab)
            if (std::strcmp(std::getenv("NFS_EDITOR_START"), "collision") == 0) g_tool = kToolCollision;
            if (std::strcmp(std::getenv("NFS_EDITOR_START"), "traffic") == 0) g_tool = kToolTraffic;
            if (std::strcmp(std::getenv("NFS_EDITOR_START"), "line") == 0) g_tool = kToolLine;
            if (std::strcmp(std::getenv("NFS_EDITOR_START"), "cops") == 0) g_tool = kToolCops;
        }
    }
    if (check_view() >= 0) {  // NFS_CHECK_VIEW: the world paused, the camera on one side of the player's car (below)
        static bool started = false;
        const std::uint32_t rc = guest::rd<std::uint32_t>(game::pRaceCoordinator);
        if (!started && rc && guest::rd<std::int32_t>(rc) == 3) started = true, ps2::set_editor_session(true), ps2::set_edit_mode(true);
    }
    const bool want_now = ps2::edit_mode() && native::modern_mode::on();
    if (want_now && !g_active) enter(c, player);
    run_race(c, guest::rd<std::uint32_t>(player + 4));
    if (!g_active) return;
    const std::uint32_t mover = mover_of(player);
    if (check_view() >= 0) {
        place_check_camera(mover, guest::rd<std::uint32_t>(player + 4));
        return;  // (no tools, no overlay: the picture is the car's)
    }
    if (!ours(mover)) {  // the game changed the camera itself (the race ended, a replay): edit mode ends
        std::fprintf(stderr, "[editor] the game changed the camera: edit mode off\n");
        g_player = 0;
        leave(c);
        ps2::set_edit_mode(false);
        return;
    }
    std::uint16_t pressed = static_cast<std::uint16_t>(ps2::edit_pad());
    for (const ps2::Press &p : ps2::g_options.presses)  // (--press, for runs without a controller: its buttons reach the editor too)
        if (ps2::frame_count() >= p.frame && ps2::frame_count() < p.frame + p.frames) pressed = static_cast<std::uint16_t>(pressed | p.buttons);
    std::uint16_t down = static_cast<std::uint16_t>(pressed & ~g_held);
    g_held = pressed;
    {  // the D-pad held repeats (the lead: hold to run down a list or keep turning): after 0.35 s, every 0.08 s
        using Clock = std::chrono::steady_clock;
        static Clock::time_point since[4], next[4];
        const Clock::time_point now = Clock::now();
        const std::uint16_t bits[4] = {kUp, kRight, kDown, kLeft};
        for (int k = 0; k < 4; ++k) {
            if (!(pressed & bits[k])) continue;
            if (down & bits[k]) {
                since[k] = now, next[k] = now + std::chrono::milliseconds(350);
            } else if (now >= next[k]) {
                down = static_cast<std::uint16_t>(down | bits[k]);
                next[k] = now + std::chrono::milliseconds(80);
            }
        }
    }
    const int tools = static_cast<int>(kTools.size());
    if ((down & (kL1 | kR1)) && g_grab.kind != kNone) {  // (a grabbed thing is dropped where it is)
        const bool barrier = g_grab.kind == kBarrier;
        forget_grab();
        changed(barrier);
    }
    if (down & kL1) g_tool = (g_tool + tools - 1) % tools, g_carrying = false, g_picker.open = false;
    if (down & kR1) g_tool = (g_tool + 1) % tools, g_carrying = false, g_picker.open = false;
    if (down & kL3) {
        g_sprint = (g_sprint + 1) % 3;
        note(g_sprint == 2 ? "SPEED 8X" : g_sprint == 1 ? "SPEED 4X" : "SPEED 1X");
    }
    {  // start: straight down from high above, and back
        constexpr std::uint16_t kStart = 1u << 3;
        static bool overhead = false;
        static float saved[6] = {};
        if (down & kStart) {
            overhead = !overhead;
            if (overhead) {
                for (std::uint32_t k = 0; k < 3; ++k)
                    saved[k] = guest::rd<float>(game::DebugWorldCameraMover_Eye + 4u * k), saved[3 + k] = guest::rd<float>(game::DebugWorldCameraMover_Look + 4u * k);
                const float up[3] = {saved[0], saved[1], saved[2] + 150.0f}, below[3] = {saved[0] + 0.5f, saved[1], saved[2] + 130.0f};
                for (std::uint32_t k = 0; k < 3; ++k) {
                    ps2::st32(game::DebugWorldCameraMover_Eye + 4u * k, std::bit_cast<std::uint32_t>(up[k]));
                    ps2::st32(game::DebugWorldCameraMover_Look + 4u * k, std::bit_cast<std::uint32_t>(below[k]));
                }
                note("TOP VIEW  START BACK");
            } else {
                for (std::uint32_t k = 0; k < 3; ++k) {
                    ps2::st32(game::DebugWorldCameraMover_Eye + 4u * k, std::bit_cast<std::uint32_t>(saved[k]));
                    ps2::st32(game::DebugWorldCameraMover_Look + 4u * k, std::bit_cast<std::uint32_t>(saved[3 + k]));
                }
            }
        }
    }
    float eye[3], dir[3];
    fly(pressed, eye, dir);
    g_target = aim(eye, dir);
    {
        static std::string last;
        const std::string now = g_target.kind == kScenery ? g_target.scenery.name : "";
        if (!now.empty() && now != last)
            std::fprintf(stderr, "[editor] aimed at %s (section %d, piece %d)\n", now.c_str(), g_target.scenery.section, g_target.scenery.index);
        last = now;
    }
    if ((down & kTriangle) && g_grab.kind == kNone && !(g_tool == kToolTraffic && (!g_tt.laying.empty() || g_tt.has_a)) &&
        !(g_tool == kToolLine && !g_lt.laying.empty()) &&
        !(g_tool == kToolCops && (!g_cop.drawing.empty() || g_cop.held >= 0))) {
        if (g_undo.empty()) {
            note("NOTHING TO UNDO");
        } else {
            g = g_undo.back();
            g_undo.pop_back();
            g_carrying = false;
            note("UNDONE");
            changed(true);
        }
    }
    if ((down & kSquare) && g_target.kind != kNone && g_tool != kToolCollision) {  // drive from here (in the COLLISION tab square is its surface menu): the car at the crosshair, facing the view
        g_drive.pending = true;
        g_drive.pos[0] = g_target.hit[0], g_drive.pos[1] = g_target.hit[1], g_drive.pos[2] = g_target.hit[2] + 1.0f;
        g_drive.yaw = yaw_of(dir);
        ps2::set_edit_mode(false);
        return;
    }
    if ((down & (1u << 2)) && (g_tool == kToolMove || g_tool == kToolTurn)) {  // R3: the grid (it applies to COPY's placing too)
        g_grid = !g_grid;
        note(g_grid ? "GRID ON" : "GRID OFF");
    }
    switch (g_tool) {
    case kToolMove: tool_move(down); break;
    case kToolTurn: tool_turn(down); break;
    case kToolDelete: tool_delete(down); break;
    case kToolCopy: tool_copy(down); break;
    case kToolModels: tool_models(down); break;
    case kToolRace: tool_race(down, dir); break;
    case kToolCollision: tool_collision(down); break;
    case kToolTraffic: tool_traffic(down); break;
    case kToolCops: tool_cops(down); break;
    case kToolLine: tool_line(down); break;
    default: tool_barrier(down); break;
    }
    native::barriers::set_walls_shown(false);  // (the COLLISION tab shows all of it, the road builder's too)
    if (g_tool == kToolCollision) {
        g_cut_preview = g_ct.pending == 1 && g_chit.poly && (g_chit.flags & 2u);
        if (g_cut_preview) std::copy(g_ct.a, g_ct.a + 3, g_cut_a), std::copy(g_chit.hit, g_chit.hit + 3, g_cut_b);
        static std::size_t view_size = 0;  // (the view's own quads; the post and the wall preview go on after them each tick)
        if (g_box.size() >= view_size) g_box.resize(view_size);
        const std::size_t before = g_box.size();
        collision_view(eye);
        if (g_box.size() != before || g_box.empty() || view_size == 0) view_size = g_box.size();
        g_chit = collision_pick(eye, dir);
        if (g_ct.pending == 2 && g_chit.poly) {  // the wall to be put in, shaped as it will be: yellow
            static std::vector<std::array<float, 3>> path;
            static unsigned ticks = 0;
            if (ticks++ % 4 == 0) path = wall_path(g_ct.a, g_chit.hit);
            std::vector<std::array<float, 12>> panels;
            path_panels(path, panels);
            for (std::size_t k = 0; k < panels.size(); k += 2) {
                native::barriers::ShownQuad q{};
                const int order[4] = {0, 1, 3, 2};
                for (int c = 0; c < 4; ++c)
                    for (int a = 0; a < 3; ++a) q.v[static_cast<std::size_t>(c * 3 + a)] = panels[k][static_cast<std::size_t>(order[c] * 3 + a)];
                q.r = 0x80, q.g = 0x78, q.b = 0x10, q.a = 0x50;
                g_box.push_back(q);
            }
        }
        if (g_ct.pending && !g_box.empty() && g_box.size() < 11500) {  // the first point: a thin yellow post
            native::barriers::ShownQuad q{};
            const float *a = g_ct.a;
            const float pts[4][3] = {{a[0] - 0.3f, a[1], a[2]}, {a[0] - 0.3f, a[1], a[2] + 5}, {a[0] + 0.3f, a[1], a[2]}, {a[0] + 0.3f, a[1], a[2] + 5}};
            for (int k = 0; k < 4; ++k)
                for (int c = 0; c < 3; ++c) q.v[static_cast<std::size_t>(k * 3 + c)] = pts[k][c];
            q.r = 0x80, q.g = 0x78, q.b = 0x10, q.a = 0x70;
            g_box.push_back(q);
        }
    } else if (g_tool == kToolTraffic) {
        g_ct = CollisionTool{};
        traffic_view(eye);
    } else if (g_tool == kToolCops) {
        g_ct = CollisionTool{};
        cops_view(eye);
    } else if (g_tool == kToolLine) {
        g_ct = CollisionTool{};
        line_view(eye);
    } else {
        g_box.clear(), g_ct = CollisionTool{};
    }
    update_preview(dir);
    if (g_tool == kToolRace && g_target.kind != kNone) g_race_preview = gate_here(dir);
    if (g_grab.kind == kScenery) light_scenery(g_grab.skip);
    else if (g_target.kind == kScenery && g_tool != kToolBarrier && g_tool != kToolCollision && g_tool != kToolTraffic && g_tool != kToolCops && g_tool != kToolLine && !g_carrying) {
        // every instance of it: the same piece in its twin section (76 / 176) - the game draws one or the other by the
        // view, so the yellow came and went with the angle (the lead)
        static std::uint32_t lit_for = 0;
        static float lit_at[3] = {};
        static std::vector<std::uint32_t> twins;
        float pos[3];
        for (std::uint32_t k = 0; k < 3; ++k) pos[k] = guest::rd<float>(g_target.scenery.instance + 0x10 + 4u * k);
        if (lit_for != g_target.scenery.instance || !std::equal(pos, pos + 3, lit_at)) {  // (once per piece, or when it moved)
            lit_for = g_target.scenery.instance;
            std::copy(pos, pos + 3, lit_at);
            twins = instances_of(g_target.scenery.name, pos, pos);
            if (std::find(twins.begin(), twins.end(), lit_for) == twins.end()) twins.push_back(lit_for);
        }
        light_scenery(twins);
    }
    else g_lit_scene.clear();
    native::hud_label::Editor e;
    e.tools = kTools;
    e.tool = g_tool;
    e.aimed = g_target.kind != kNone;
    e.info = target_info(eye);
    e.help = tool_help();
    picker_overlay(e);
    if (g_tool == kToolCollision) collision_overlay(e);
    native::hud_label::set_editor(e);
}

const std::vector<native::barriers::ShownQuad> &shown_box() { return g_box; }

// A loaded see-through scenery texture to hang an overlay's draw on (the editor's anchor below, H142's snow); 0: none
std::uint32_t anchor_texture() {
    // compose.cpp hangs a draw on its texture's list: a solid texture's list is drawn among the scenery (which then covers
    // the overlay), a see-through one's in the late alpha-sorted pass, as the cars' shadows are. So a shadow decal's
    // texture (SHD_*: see-through), else the tyre wall's
    const auto first_texture = [](std::uint32_t solid) {
        const std::uint32_t textures = solid ? guest::rd<std::uint32_t>(solid + 0xB8) : 0;
        return textures ? guest::rd<std::uint32_t>(textures + 4) : 0u;
    };
    // (H111, the lead: no colours on the Desert routes - they have no SHD_ decals, and the tyre wall's texture is solid) else
    // any scenery model whose first texture is see-through (TextureInfo +0x4F, as compose.cpp sorts it)
    const auto see_through = [&](std::uint32_t solid) {
        const std::uint32_t t = first_texture(solid);
        return t && guest::TextureInfo{t}.IsAnySemitransparencyFlag() != 0;
    };
    static std::uint32_t decal = 0;
    static int wait = 0;
    // (H142, the lead 2026-12-11: "the entire car is drawn on top of the smoke" - National Forest's first SHD model wears
    // DEFAULTTEXTURE, a solid one: the storm was drawn with the scenery, before the cars.) A shadow decal too must be see-through
    if (decal && !see_through(decal)) decal = 0;
    for (std::uint32_t pass = 0; pass < 2 && !decal && wait <= 0; ++pass)
        for (std::uint32_t i = 0; !decal && i < kSections; ++i) {
            const std::uint32_t header = guest::rd<std::uint32_t>(kSectionTable + 4u * i);
            if (!header) continue;
            const std::uint32_t infos = guest::rd<std::uint32_t>(header + 0x14);
            const std::int32_t n = guest::rd<std::int32_t>(header + 0x18);
            for (std::int32_t k = 0; infos && k < n && k < 4000 && !decal; ++k) {
                const std::uint32_t solid = info_solid(infos + static_cast<std::uint32_t>(k) * 0x28u);
                if (solid && first_texture(solid) && see_through(solid) && (pass != 0 || solid_named(solid, "SHD"))) decal = solid;
            }
        }
    if (!decal && wait-- <= 0) wait = 120;
    std::uint32_t texture = first_texture(decal);
    if (!texture && !piece_models().empty()) texture = first_texture(guest::rd<std::uint32_t>(g_pieces[0].model + 0x0C));
    return texture;
}

// The overlay (shown_box: the collision view) is drawn by compose.cpp with the first ePoly::Render3D of each view in a
// frame (the cars' shadows, skid marks): with none of those on screen it was not drawn at all (the lead: "they disappear
// at certain angles"). So while it has quads, each view gets one ePoly::Render3D of ours: a quad of no size and no alpha
// at the origin (kScratch + 0x200), textured with any loaded texture (the tyre wall piece's first), which compose.cpp
// draws natively and hangs the overlay on.
void overlay_anchor(ps2::Cpu &c) {
    if (g_box.empty()) return;
    const std::uint32_t texture = anchor_texture();
    if (!texture) return;
    const std::uint32_t poly = native::modern_memory::kScratch + 0x200;
    for (std::uint32_t k = 0; k < 0xA0; k += 4) ps2::st32(poly + k, 0);  // UVs at 0; colours alpha 0
    // its corners a hair apart 3 units in front of the camera: on screen, and nearest of the see-through draws (drawn back
    // to front by their first corner), so the overlay hung on it comes last (at the origin it was sorted and clipped away)
    float eye[3], look[3];
    for (std::uint32_t k = 0; k < 3; ++k)
        eye[k] = guest::rd<float>(game::DebugWorldCameraMover_Eye + 4u * k), look[k] = guest::rd<float>(game::DebugWorldCameraMover_Look + 4u * k);
    const float d[3] = {(look[0] - eye[0]) / 20.0f, (look[1] - eye[1]) / 20.0f, (look[2] - eye[2]) / 20.0f};
    for (std::uint32_t k = 0; k < 4; ++k) {
        const float v[3] = {eye[0] + d[0] * 3.0f + ((k & 1) ? 0.01f : 0.0f), eye[1] + d[1] * 3.0f, eye[2] + d[2] * 3.0f + ((k & 2) ? 0.01f : 0.0f)};
        for (std::uint32_t a = 0; a < 3; ++a) ps2::st32(poly + 0x10 + k * 16 + 4 * a, std::bit_cast<std::uint32_t>(v[a]));
    }
    const ps2::Cpu saved = c;
    {
        ps2::NoUnwind hold;
        c.r[4].sd[0] = static_cast<std::int32_t>(poly);
        c.r[5].sd[0] = static_cast<std::int32_t>(texture);
        c.r[6].sd[0] = static_cast<std::int32_t>(game::eMathIdentityMatrix);
        c.r[7].sd[0] = 0;
        ps2::call(c, game::ePoly_Render3D, 32);
    }
    c = saved;
}

void add_scenery(std::uint32_t grand, std::uint32_t view) {
    static std::uint64_t frame = ~0ull;
    if (ps2::frame_count() != frame) frame = ps2::frame_count(), g_lit.clear();
    if (!native::modern_mode::on()) return;
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index());
    if (!player || !guest::rd<std::uint32_t>(player + 4)) return;  // in a race only
    load_track(current_track());
    if (g.barriers.empty() && g.copies.empty() && !g_previewing && !g_carrying && !(g_active && (race_set(g.race) || g_tool == kToolRace))) return;
    const std::int32_t n = guest::rd<std::int32_t>(grand + 0x820);  // GrandSceneryCullInfo.NumCullInfos (0xD0 each, View +0x80)
    const bool blink = std::chrono::steady_clock::now() < g_flash_until;
    for (std::int32_t i = 0; i < n && i < 16; ++i) {
        const std::uint32_t info = grand + static_cast<std::uint32_t>(i) * 0xD0u;
        if (guest::rd<std::uint32_t>(info + 0x80) != view) continue;
        {
            // (the lead 2026-12-11, Wine Country: "the world in the rear view mirror is broken" - the ground gone from the
            // mirror with a barrier AND copied pieces on the track, fine with either alone) the views' draw lists are
            // slices of ONE buffer, back to back (GrandSceneryCullInfo.pFirstDrawInfo +0x824; each info's pFirstDrawInfo
            // +0x88 is the one before's pCurrentDrawInfo), filled by the culling before any view is drawn: our pieces
            // appended at this view's end overwrote the NEXT view's first entries - the mirror's, whose list starts with
            // its sections' ground (10 pieces: the ground gone; 5: only small things). So this view's list moves to
            // frame memory of its own first (its entries, then room for 512 of ours), and the pieces go there
            constexpr std::uint32_t kRoom = 512u * 8u;
            const std::uint32_t first = guest::rd<std::uint32_t>(info + 0x88), cur = guest::rd<std::uint32_t>(info + 0x8C);
            const std::uint32_t bytes = cur >= first ? cur - first : 0u;
            // (2026-12-14, the lead's "geometry glitch ... the flag near that fountain": single frames with one flat
            // triangle over the whole picture) the list is 8 bytes an entry and this took frame memory rounded to 8: an
            // odd number of entries left CurrentBufferPos 8 off a 16-byte boundary, and the game's code counts on 16
            // (compose.cpp align_frame_memory): the scenery's matrices that follow are written a quadword at a time at
            // the address rounded DOWN (port/scenery.cpp, as the game's sqc2), 8 bytes before where they are read -
            // frame 1549 of his day drive: the XF_FLAG models at (5.1, 1.0, 0.5) instead of (-1407.7, -481.1, 5.1).
            // Taken and left on 16-byte boundaries
            const std::uint32_t at = (guest::rd<std::uint32_t>(game::CurrentBufferPos) + 15u) & ~15u;
            const std::uint32_t end = (at + bytes + kRoom + 15u) & ~15u;
            if (!first || end + 64u >= guest::rd<std::uint32_t>(game::CurrentBufferEnd)) return;  // (no room: nothing of ours this frame)
            for (std::uint32_t k = 0; k < bytes; k += 4) ps2::st32(at + k, guest::rd<std::uint32_t>(first + k));
            ps2::st32(info + 0x88, at), ps2::st32(info + 0x8C, at + bytes), ps2::st32(info + 0x90, at + bytes + kRoom);
            ps2::st32(game::CurrentBufferPos, end);
        }
        const bool editing = g_active && g_tool != kToolBarrier && g_tool != kToolCollision && !g_carrying;
        for (int k = 0; k < static_cast<int>(g.barriers.size()); ++k)
            append_barrier(info, g.barriers[static_cast<std::size_t>(k)],
                           g_active && ((editing && g_target.kind == kBarrier && g_target.index == k) || (g_grab.kind == kBarrier && g_grab.index == k)));
        const std::vector<int> lit_group = g_target.kind == kCopy ? group_of(g_target.index) : std::vector<int>{};
        const std::vector<int> grab_group = g_grab.kind == kCopy ? group_of(g_grab.index) : std::vector<int>{};
        for (int k = 0; k < static_cast<int>(g.copies.size()); ++k)
            append_copy(info, g.copies[static_cast<std::size_t>(k)],
                        g_active && ((editing && std::find(lit_group.begin(), lit_group.end(), k) != lit_group.end()) ||
                                     std::find(grab_group.begin(), grab_group.end(), k) != grab_group.end()));
        if (g_previewing) append_barrier(info, g_preview, !blink);
        // the race's gates (in the editor only: in a race the game shows no checkpoints either), and the race tool's gate
        if (g_active) {
            // (no race of the editor's: the track's own, in the RACE tab)
            const RaceSetup &shown = race_set(g.race) || g_tool != kToolRace ? g.race : shown_game_race();
            if (shown.has_start) append_gate(info, start_gate(shown), kGreen);
            for (const Gate &gate : shown.checkpoints)
                append_gate(info, gate, !(gate.on && shown.checkpoints_on) ? kOffGate : gate.split ? kCheckpoint : kNoSplit);
            if (shown.has_finish) append_gate(info, shown.finish, kWhite);
        }
        if (g_active && g_tool == kToolRace && g_target.kind != kNone && !blink) append_gate(info, g_race_preview, kYellow);
        if (g_active && g_carrying && g_carrying_set && g_tool == kToolModels) {
            for (const Copy &p : set_in_world()) append_copy(info, p, !blink);
        } else if (g_active && g_carrying && (g_tool == kToolCopy || g_tool == kToolModels)) {
            append_copy(info, g_carry, !blink);
        }
        return;
    }
}

bool overlay_wanted() { return g_active && native::modern_mode::on() && !g_box.empty(); }

void draw_overlay_anchor(ps2::Cpu &c) {
    if (g_active && native::modern_mode::on()) overlay_anchor(c);
}

std::vector<std::array<float, 12>> barrier_walls(int track) {
    load_track(track);
    std::vector<std::array<float, 12>> out;
    for (const Barrier &b : g.barriers) {
        const int n = static_cast<int>(b.zs.size()) >= 2 ? static_cast<int>(b.zs.size()) - 1 : 1;
        for (int k = 0; k < n; ++k) {  // per piece, from under the ground to over a car's roof, following the ground
            float a[3], e[3];
            piece_ends(b, k, n, a, e);
            out.push_back({a[0], a[1], a[2] - 1.5f, a[0], a[1], a[2] + 3.0f, e[0], e[1], e[2] + 3.0f, e[0], e[1], e[2] - 1.5f});
            out.push_back({e[0], e[1], e[2] - 1.5f, e[0], e[1], e[2] + 3.0f, a[0], a[1], a[2] + 3.0f, a[0], a[1], a[2] - 1.5f});  // the other side
        }
    }
    return out;
}

CollisionEdits collision_edits(int track) {
    load_track(track);
    CollisionEdits out;
    for (const WallCut &w : g.cuts) out.cuts.push_back({w.x0, w.y0, w.x1, w.y1, w.z, static_cast<float>(w.seq)});
    for (const WallAdd &w : g.walls) {  // both sides, from under the ground to 4 units up
        const std::size_t first = out.walls.size();
        if (!w.path.empty()) {  // shaped to what it stands on
            path_panels(w.path, out.walls);
            out.wall_seq.resize(out.walls.size(), w.seq);
            continue;
        }
        (void)first;
        const float lo0 = w.z0 - 1.5f, lo1 = w.z1 - 1.5f, hi0 = w.z0 + 4.0f, hi1 = w.z1 + 4.0f;
        out.walls.push_back({w.x0, w.y0, lo0, w.x0, w.y0, hi0, w.x1, w.y1, hi1, w.x1, w.y1, lo1});
        out.walls.push_back({w.x1, w.y1, lo1, w.x1, w.y1, hi1, w.x0, w.y0, hi0, w.x0, w.y0, lo0});
        out.wall_seq.resize(out.walls.size(), w.seq);
    }
    for (const SurfaceChange &c : g.surfaces) out.surfaces.push_back({c.x, c.y, c.z, static_cast<float>(c.type)});
    return out;
}

std::vector<ObjectCollision> object_collision(int track) {
    load_track(track);
    std::vector<ObjectCollision> out;
    // a piece's mesh box in its own space (its model by name), grown by 0.75
    const auto box = [](const std::string &name, ObjectCollision &oc) {
        const std::uint32_t model = model_named(name);
        if (!model) return false;
        float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
        for (const StripMesh &st : mesh_of(guest::rd<std::uint32_t>(model + 0x0C))->strips)
            for (const Vertex &v : st.vertices) {
                const float p[3] = {v.x, v.y, v.z};
                for (int k = 0; k < 3; ++k) lo[k] = std::min(lo[k], p[k]), hi[k] = std::max(hi[k], p[k]);
            }
        if (lo[0] > hi[0]) return false;
        for (int k = 0; k < 3; ++k) oc.lo[static_cast<std::size_t>(k)] = lo[k] - 0.75f, oc.hi[static_cast<std::size_t>(k)] = hi[k] + 0.75f;
        return true;
    };
    for (const SceneryEdit &e : g.edits) {
        const bool moved = std::fabs(e.pos[0] - e.orig[0]) + std::fabs(e.pos[1] - e.orig[1]) + std::fabs(e.pos[2] - e.orig[2]) > 0.01f || std::fabs(e.yaw) > 1e-4f;
        if (!e.hidden && !moved) continue;
        const std::string key = key_of(e.name, e.orig);
        if (!g_original[key].have) apply_piece(key);  // (its original taken from its instance, when loaded)
        const Original &o = g_original[key];
        if (!o.have || (o.flags & 0x200)) continue;  // (not loaded, or part of the ground)
        ObjectCollision oc;
        if (!box(e.name, oc)) continue;
        for (int k = 0; k < 9; ++k) oc.from[static_cast<std::size_t>(k)] = static_cast<float>(o.rows[k]) / 16384.0f;
        for (int k = 0; k < 3; ++k) oc.from[static_cast<std::size_t>(9 + k)] = e.orig[k];
        oc.remove = true;
        if (!e.hidden) {
            std::array<float, 12> to{};
            const float c = std::cos(e.yaw), s = std::sin(e.yaw);
            for (int row = 0; row < 3; ++row) {
                const float x = oc.from[static_cast<std::size_t>(row * 3)], y = oc.from[static_cast<std::size_t>(row * 3 + 1)];
                to[static_cast<std::size_t>(row * 3)] = x * c - y * s, to[static_cast<std::size_t>(row * 3 + 1)] = x * s + y * c;
                to[static_cast<std::size_t>(row * 3 + 2)] = oc.from[static_cast<std::size_t>(row * 3 + 2)];
            }
            for (int k = 0; k < 3; ++k) to[static_cast<std::size_t>(9 + k)] = e.pos[k];
            oc.to.push_back(to);
        }
        out.push_back(std::move(oc));
    }
    for (const Copy &cp : g.copies) {
        if (!cp.has_src) continue;
        ObjectCollision oc;
        if (!box(cp.name, oc)) continue;
        for (int k = 0; k < 9; ++k) oc.from[static_cast<std::size_t>(k)] = cp.has_src_rows ? cp.src_rows[k] : cp.rows[k];
        for (int k = 0; k < 3; ++k) oc.from[static_cast<std::size_t>(9 + k)] = cp.src[k];
        std::array<float, 12> to{};
        float r[9], p[3];
        copy_matrix(cp, r, p);
        for (int k = 0; k < 9; ++k) to[static_cast<std::size_t>(k)] = r[k];
        for (int k = 0; k < 3; ++k) to[static_cast<std::size_t>(9 + k)] = p[k];
        oc.to.push_back(to);
        out.push_back(std::move(oc));
    }
    return out;
}

std::uint32_t highlight(std::uint32_t model, float x, float y, float z) {
    if (!model) return 0;
    for (const Lit &p : g_lit)  // the barriers' / copies' / gates' tinted draws (add_scenery)
        if (p.model == model && std::fabs(p.x - x) < 0.01f && std::fabs(p.y - y) < 0.01f && std::fabs(p.z - z) < 0.01f) return p.colour;
    if (!g_active || g_tool == kToolBarrier || g_tool == kToolRace || g_tool == kToolCollision || g_carrying) return 0;  // (the preview alone is lit)
    for (const LitScene &l : g_lit_scene) {  // the scenery piece under the crosshair, or the one being moved
        if (model != l.models[0] && model != l.models[1] && model != l.models[2]) continue;
        if (l.world) return kYellow;  // world space: the model is the piece's own
        if (std::fabs(x - l.pos[0]) < 0.01f && std::fabs(y - l.pos[1]) < 0.01f && (std::fabs(z - l.pos[2]) < 0.01f || std::fabs(z - l.pos[2] - 2.0f) < 0.01f))
            return kYellow;
    }
    return 0;
}

}  // namespace native::track_editor

NFS_NATIVE(game::Player_RenderHud_hook, "Player::RenderHud", native::track_editor::render_hud);
NFS_NATIVE(game::Player_RenderTrackMap_hook, "Player::RenderTrackMap", native::track_editor::render_map);  // (the same: not while editing)
NFS_NATIVE(game::FlailerRenderManager_RenderLayer_hook, "FlailerRenderManager::RenderLayer", native::track_editor::render_layer);
NFS_NATIVE(game::GetNumTrackPositionMarkers_hook, "GetNumTrackPositionMarkers", native::track_editor::num_markers);
NFS_NATIVE(game::GetTrackPositionMarker_hook, "GetTrackPositionMarker", native::track_editor::get_marker);

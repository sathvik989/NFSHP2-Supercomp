// Car trace (debug tooling, 2026-11-10): why the player's car falls through the ground or keeps being reset. Each frame
// (at eDisplayFrame) the player's car is checked against the collision under it, straight from TheTopologyTree (the
// same squares and polygons the game's TopologyCoordinate reads): its position (Car::vOldPosition +0x470), every ground
// surface under it (polygon, route / added, type, flags, height), the square it is in, and the game's reset request
// (Car::ResetMe, +0x854 beta / +0x858 release). A line goes into a ring of the last 30 frames; the ring is written to the
// log ("[cartrace]") when something goes wrong:
//   - "no ground": no ground polygon under the car (the game's HasTopology check resets it after this);
//   - "below the road": the car is more than 0.5 under the surface it should stand on (the highest one under car z + 1,
//     as GetElevation picks);
//   - "reset asked": ResetMe went to 1; with who asked when it was Car::PleaseResetMeLater (its caller: the roof timer,
//     the pushed-under-the-road check, the AI), else Car::FinishMovement's own store (no topology / far from the path).
// Then 120 quiet frames. NFS_CAR_TRACE=1: on (always on while a new track or NFS_OPEN_BARRIERS is in use); =0 off.
// Reads only; Original's game state is not touched (the PleaseResetMeLater hook only notes its caller).

#include "car_trace.hpp"
#include "ps2/system.hpp"
#include "cops_edit.hpp"
#include "players.hpp"
#include "port/render_window.hpp"

#include "game/game.hpp"
#include "modern_memory.hpp"
#include "new_tracks.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/rt_stats.hpp"
#include "ps2/native.hpp"

#include <array>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace native::car_trace {

namespace {

constexpr std::uint32_t kTree = game::TheTopologyTree, kResetMe = game::Car_ResetMe;
constexpr int kRing = 30, kQuiet = 120;

std::string g_ring[kRing];
int g_ring_at = 0, g_quiet = 0;
std::uint32_t g_last_reset = 0, g_reset_caller = 0;
std::uint64_t g_frame = 0;

bool on() {
    static const int env = [] { const char *e = std::getenv("NFS_CAR_TRACE"); return e ? (*e == '0' ? 0 : 1) : -1; }();
    if (env >= 0) return env == 1;
    return native::new_tracks::racing_new_track() || std::getenv("NFS_OPEN_BARRIERS") != nullptr;
}

float ldf(std::uint32_t a) { return std::bit_cast<float>(ps2::ld32(a)); }

int find_square(float x, float y) {
    const std::uint32_t nodes = ps2::ld32(kTree);
    if (!nodes) return 0;
    std::uint32_t node = 0;
    float x0 = -16384.0f, y0 = -16384.0f, size = 32768.0f;
    for (int depth = 0; depth < 10; ++depth) {
        const float half = size * 0.5f;
        const int q = (x >= x0 + half ? 1 : 0) | (y >= y0 + half ? 2 : 0);
        const std::uint16_t child = ps2::ld16(nodes + (node * 4u + static_cast<std::uint32_t>(q)) * 2u);
        if (depth == 9) return child;
        if (!child) return 0;
        node = child, size = half;
        if (q & 1) x0 += half;
        if (q & 2) y0 += half;
    }
    return 0;
}

// the height of ground polygon p under (x, y), or NaN
float height(std::uint32_t p, float x, float y) {
    const std::uint8_t flags = ps2::ld8(p + 3);
    const int n = (flags & 0x10u) ? 4 : 3;
    float vx[4], vy[4], vz[4];
    const float zb = static_cast<float>(static_cast<std::int16_t>(ps2::ld16(p + 4)));
    for (int k = 0; k < n; ++k) {
        vx[k] = static_cast<float>(static_cast<std::int16_t>(ps2::ld16(p + 0x08 + 2u * static_cast<std::uint32_t>(k)))) / 8.0f;
        vy[k] = static_cast<float>(static_cast<std::int16_t>(ps2::ld16(p + 0x10 + 2u * static_cast<std::uint32_t>(k)))) / 8.0f;
        vz[k] = zb + static_cast<float>(static_cast<std::int16_t>(ps2::ld16(p + 0x18 + 2u * static_cast<std::uint32_t>(k)))) / 256.0f;
    }
    for (int t = 0; t + 2 < n; ++t) {
        const int a = 0, b = t + 1, c = t + 2;
        const float d = (vy[b] - vy[c]) * (vx[a] - vx[c]) + (vx[c] - vx[b]) * (vy[a] - vy[c]);
        if (std::fabs(d) < 1e-6f) continue;
        const float l0 = ((vy[b] - vy[c]) * (x - vx[c]) + (vx[c] - vx[b]) * (y - vy[c])) / d;
        const float l1 = ((vy[c] - vy[a]) * (x - vx[c]) + (vx[a] - vx[c]) * (y - vy[c])) / d;
        const float l2 = 1.0f - l0 - l1;
        if (l0 >= -0.01f && l1 >= -0.01f && l2 >= -0.01f) return l0 * vz[a] + l1 * vz[b] + l2 * vz[c];
    }
    return std::nanf("");
}

void dump(const char *why) {
    std::fprintf(stderr, "[cartrace] %s at frame %llu; the last frames:\n", why, static_cast<unsigned long long>(g_frame));
    for (int k = 0; k < kRing; ++k) {
        const std::string &line = g_ring[(g_ring_at + k) % kRing];
        if (!line.empty()) std::fprintf(stderr, "[cartrace]   %s\n", line.c_str());
    }
    g_quiet = kQuiet;
}

}  // namespace

// NFS_AI_TRACE=<frames>: every that many frames, each racer's place on the track ("[aitrace]": its car table slot, x y,
// distance around the track, its AI route and point, ResetMe) - H111: watching the AI drive a stitched track headless.
// Reads only.
void ai_trace() {
    static const int every = [] { const char *e = std::getenv("NFS_AI_TRACE"); return e ? std::atoi(e) : 0; }();
    static std::uint64_t n = 0;
    if (every <= 0 || ++n % static_cast<std::uint64_t>(every) != 0) return;
    const std::uint32_t world = ps2::ld32(game::pCurrentWorld);
    if (!world) return;
    const std::uint32_t table = native::modern_memory::limits_on() ? 0x1730u : 0x2Cu;
    const std::int32_t total = static_cast<std::int32_t>(ps2::ld32(world + 0x1C)), ai = static_cast<std::int32_t>(ps2::ld32(world + 0x20)),
                       cops = static_cast<std::int32_t>(ps2::ld32(world + 0x24));
    std::string line = "[aitrace] frame " + std::to_string(n);
    for (std::int32_t k = 0; k < total && k < 64; ++k) {
        const std::uint32_t car = ps2::ld32(world + table + 4u * static_cast<std::uint32_t>(k));
        if (!car) continue;
        char b[96];
        if (k >= cops) {  // (cops and traffic past the racers: where they are only)
            std::snprintf(b, sizeof b, " | T%d (%.0f %.0f)", static_cast<int>(k), ldf(car + 0x60u), ldf(car + 0x64u));
            line += b;
            continue;
        }
        int route = -1, point = -1;
        if (k >= ai) {
            const std::uint32_t loc = ps2::ld32(ps2::ld32(car + 0x28u) + 0x1F8u);
            const std::uint32_t r = loc ? ps2::ld32(loc) : 0, p = loc ? ps2::ld32(loc + 4u) : 0;
            if (r) route = static_cast<std::int16_t>(ps2::ld16(r + 0xAu)), point = p ? static_cast<int>((p - r - 0x428u) / 0x70u) : -1;
        }
        std::snprintf(b, sizeof b, " | %d (%.0f %.0f) d%.0f r%d.%d%s", static_cast<int>(k), ldf(car + 0x60u), ldf(car + 0x64u), ldf(car + 0x7E0u + 0x14u),
                      route, point, ps2::ld32(car + kResetMe) ? " RESET" : "");
        line += b;
    }
    std::fprintf(stderr, "%s\n", line.c_str());
}

// NFS_AI_TELEMETRY=<file> (the lead 2026-11-23: an AI "came at light speed, crashed and flew 70 feet"): every racer's
// state each frame, watched; into the file: an event line when a car switches movement mode (Car::TheMovementMode, +0x24:
// physics / the belt BeltMover far from the players), jumps (more than 3 m in a frame: over 180 m/s), climbs (rising
// over 25 m/s; a 50 m/s car up a hill rises 14), lands over 8 m from where it was a second ago in height, or asks to be reset; and every 30 frames a line
// per car (place, mode, speed, boost, distance to the player, route / point and that point's line-0 speed). Read only.
// H112 (traffic on track 70's leg): the cops and the traffic too ("cop" / "traffic" lines, World::CopCarPos +0x24 /
// TrafficCarPos +0x28; TrafficDriver is an AICarController, its route at +0x1F8 the same): their distance round the
// track (DAT, +0x7E0 + 0x14) and the player's, the car's side of its route point ("lane": units right of the point
// along its direction, + right), events for a traffic car's teleport (TrafficTeleporter::TryToTeleportCar: a jump, its
// new route / point), a route change, and a car slower than 1 m/s for 5 s (stuck).
// NFS_RIDE_LOG=1: the player's car on its springs every 60 frames (PhysicsCar = Car::pCarMover +0x30 when in physics
// mode: pBody +0x18 (State.X +0x10), pSuspension[4] +0x20 (State.z +0x14 compression, Force +0x1C, RestLoad +0x78))
void ride_log() {
    static const bool on = [] { const char *e = std::getenv("NFS_RIDE_LOG"); return e && *e == '1'; }();
    if (!on) return;
    static std::uint64_t n = 0;
    static const int every = [] { const char *e = std::getenv("NFS_RIDE_EVERY"); return e ? std::max(1, std::atoi(e)) : 60; }();
    if (++n % static_cast<std::uint64_t>(every)) return;
    const std::uint32_t pl = ps2::ld32(native::players::by_index()), car = pl ? ps2::ld32(pl + 4) : 0;
    const std::uint32_t pc = car ? ps2::ld32(car + 0x30u) : 0, body = pc ? ps2::ld32(pc + 0x18u) : 0;
    if (!body || ps2::ld32(car + 0x24u) != 1u) return;
    // roll / pitch from State.R (+0x20, rows of 0x10): the side axis' height (v1.z), the forward axis' (v0.z); yaw rate
    // AngularVelocity.z (+0xA8)
    std::fprintf(stderr, "[ride] %llu (frame %llu) body z %.4f roll %.1f pitch %.1f yawrate %.2f", static_cast<unsigned long long>(n), static_cast<unsigned long long>(ps2::frame_count()), ldf(body + 0x18u),
                 std::asin(std::clamp(ldf(body + 0x38u), -1.0f, 1.0f)) * 57.2958f, std::asin(std::clamp(ldf(body + 0x28u), -1.0f, 1.0f)) * 57.2958f,
                 ldf(body + 0xA8u));
    // the gear and the engine: PhysicsCar pEngine +0x40 (Engine State w +0xC, rad/s), pDriveTrain +0x44 (CurrentGear +0x30:
    // 0 reverse, 1 neutral, 2 1st ..; the release's ShiftUpRPM[9] at +0x50, the beta's +0x4C)
    if (const std::uint32_t eng = ps2::ld32(pc + 0x40u), dtr = ps2::ld32(pc + 0x44u); eng && dtr) {
        const int gear = static_cast<int>(ps2::ld32(dtr + 0x30u));
        std::fprintf(stderr, " gear %d rpm %.0f", gear - 1, ldf(eng + 0xCu) * 9.5493f);
        static std::uint32_t told = 0;
        if (told != dtr) {
            told = dtr;
            const std::uint32_t up = dtr + (game::kRelease ? 0x50u : 0x4Cu);
            std::fprintf(stderr, " | shift up rpm:");
            for (int g = 2; g < 9; ++g) std::fprintf(stderr, " %.0f", ldf(up + 4u * static_cast<std::uint32_t>(g)));
            std::fprintf(stderr, " down:");
            for (int g = 2; g < 9; ++g) std::fprintf(stderr, " %.0f", ldf(up + 0x24u + 4u * static_cast<std::uint32_t>(g)));
        }
    }
    if (const std::uint32_t drv = ps2::ld32(car + 0x2Cu))  // CarDriver: Steering +0x210 (bAngle, deg), Throttle +0x214, Brake +0x218
        std::fprintf(stderr, " in %u/%u/%.2f", ps2::ld8(drv + 0x250u), ps2::ld8(drv + 0x251u), ldf(drv + 0x254u)),  // RealDriver: digital / analog steer bytes, SteeringInput
        std::fprintf(stderr, " thr %.2f brk %.2f steer %.1f", ldf(drv + 0x214u), ldf(drv + 0x218u),
                     static_cast<float>(static_cast<std::int16_t>(ps2::ld32(drv + 0x210u) & 0xFFFFu)) * 360.0f / 65536.0f);
    {   // the body's slip angle: the velocity (+0x90) against the heading (State.R row 0, +0x20), deg (+ = the nose inside)
        const float vx = ldf(body + 0x90u), vy = ldf(body + 0x94u), hx = ldf(body + 0x20u), hy = ldf(body + 0x24u);
        const float v = std::hypot(vx, vy);
        if (v > 2.0f) std::fprintf(stderr, " beta %.1f v %.1f", std::atan2(hx * vy - hy * vx, hx * vx + hy * vy) * -57.2958f, v);
    }
    for (std::uint32_t w = 0; w < 4; ++w) {
        const std::uint32_t su = ps2::ld32(pc + 0x20u + 4u * w);
        if (su) std::fprintf(stderr, " | s%u z %.4f F %.2f rest %.2f", w, ldf(su + 0x14u), ldf(su + 0x1Cu), ldf(su + 0x78u));
    }
    std::fprintf(stderr, "\n");
}

void ai_telemetry() {
    ride_log();
    static std::FILE *out = [] { const char *e = std::getenv("NFS_AI_TELEMETRY"); return e && *e ? std::fopen(e, "w") : nullptr; }();
    if (!out) return;
    static std::uint64_t n = 0;
    ++n;
    const std::uint32_t world = ps2::ld32(game::pCurrentWorld);
    if (!world || !ps2::ld32(game::InGameFlag)) return;
    const std::uint32_t table = native::modern_memory::limits_on() ? 0x1730u : 0x2Cu;
    const std::int32_t total = static_cast<std::int32_t>(ps2::ld32(world + 0x1C)), cops = static_cast<std::int32_t>(ps2::ld32(world + 0x24)),
                       ai = static_cast<std::int32_t>(ps2::ld32(world + 0x20)), traffic = static_cast<std::int32_t>(ps2::ld32(world + 0x28));
    struct Last { std::uint32_t car = 0, mode = 0, reset = 0; int route = -1, slow = 0, seen = 0; bool high = false; float x = 0, y = 0, z = 0; float z_hist[60] = {}; };
    static Last last[64];
    const std::uint32_t pl = ps2::ld32(native::players::by_index()), pcar = pl ? ps2::ld32(pl + 4) : 0;
    const float px = pcar ? ldf(pcar + 0x60u) : 0.0f, py = pcar ? ldf(pcar + 0x64u) : 0.0f, pdat = pcar ? ldf(pcar + 0x7E0u + 0x14u) : 0.0f;
    if (n % 30 == 0) std::fprintf(out, "%llu player (%.1f %.1f) dat %.0f\n", static_cast<unsigned long long>(n), px, py, pdat);
    for (std::int32_t k = 0; k < total && k < 64; ++k) {
        const std::uint32_t car = ps2::ld32(world + table + 4u * static_cast<std::uint32_t>(k));
        if (!car) continue;
        Last &L = last[k];
        const char *kind = k >= traffic ? "traffic" : k >= cops ? "cop" : "car";
        const float x = ldf(car + 0x60u), y = ldf(car + 0x64u), z = ldf(car + 0x68u);
        const std::uint32_t mode = ps2::ld32(car + 0x24u), reset = ps2::ld32(car + kResetMe);
        const float boost = ldf(car + 0x40u + 0x3A0u), fwd = ldf(car + 0x40u + 0x380u), dist = std::hypot(x - px, y - py);
        const float dat = ldf(car + 0x7E0u + 0x14u);
        int route = -1, point = -1, lspeed = -1;
        float lane = 0.0f;
        // (an AI racer, traffic, or the player's car under NFS_AUTODRIVE: AI_CONTROL; a cop's CopDriver is no AICarController)
        if ((k >= ai && (k < cops || k >= traffic)) || (k < ai && ps2::ld32(car + 0x20u) == 2u)) {
            const std::uint32_t loc = ps2::ld32(ps2::ld32(car + 0x28u) + 0x1F8u);
            const std::uint32_t r = loc ? ps2::ld32(loc) : 0, p = loc ? ps2::ld32(loc + 4u) : 0;
            if (r) route = static_cast<std::int16_t>(ps2::ld16(r + 0xAu));
            if (r && p) {
                point = static_cast<int>((p - r - 0x428u) / 0x70u), lspeed = ps2::ld8(p + 0x5Au);
                const float dx = ldf(p + 0xCu), dy = ldf(p + 0x10u);
                lane = (x - ldf(p)) * dy - (y - ldf(p + 4u)) * dx;
            }
        }
        char where[448];
        // (2026-12-27) a cop: its CopMover.fMaxThrottleAccel (+0x3C) and its car type (pCarTypeInfo +0x534)
        const std::uint32_t mover = k >= cops && k < traffic ? ps2::ld32(car + 0x30u) : 0u, cti = ps2::ld32(car + 0xCu);
        std::snprintf(where, sizeof where, "%s %d (%.1f %.1f %.3f) mode %u fwd %.1f boost %.3f from player %.0f r%d.%d line0 %d dat %.0f lane %.1f thr %.2f type %d", kind,
                      static_cast<int>(k), x, y, z, mode, fwd, boost, dist, route, point, lspeed, dat, lane, mover ? ldf(mover + 0x3Cu) : 0.0f,
                      cti ? static_cast<int>(ps2::ld32(cti + 0x534u)) : -1);
        // (2026-12-28, H165: the added police cars do not chase) a cop: its tCop (pCopManager's Cops[], pMyCar +4: LogicState +0xC,
        // LogicSubState +0x14), its CopDriver (Car::pCarController +0x28: State +0x24, SubState +0x2C, fStuckTimer +0x30, nCarClass +0x48; its
        // inner driver's Throttle / Brake) and, in COP_MOVEMENT (5), its CopMover (fSpeed +0x2C, fDesiredSpeed +0x30, fBaseMaxSpeed
        // +0x34, fBrakeTimer +0x40, bIsAirborne +0x70, State +0x74)
        if (mover) {
            const std::uint32_t mgr = ps2::ld32(game::pCopManager), drv = ps2::ld32(car + 0x28u), list = native::modern_memory::limits_on() ? 0x2920u : 0x10u;
            std::uint32_t cop = 0;
            for (std::uint32_t i = 0; mgr && i < (native::modern_memory::limits_on() ? 32u : 7u) && !cop; ++i)
                if (const std::uint32_t t = ps2::ld32(mgr + list + 4u * i); t && ps2::ld32(t + 4u) == car) cop = t;
            const std::size_t at = std::strlen(where);
            std::snprintf(where + at, sizeof where - at, " | logic %d/%d drv %d/%d stuck %.1f class %d", cop ? static_cast<int>(ps2::ld32(cop + 0xCu)) : -1,
                          cop ? static_cast<int>(ps2::ld32(cop + 0x14u)) : -1, drv ? static_cast<int>(ps2::ld32(drv + 0x24u)) : -1, drv ? static_cast<int>(ps2::ld32(drv + 0x2Cu)) : -1,
                          drv ? ldf(drv + 0x30u) : 0.0f, drv ? static_cast<int>(ps2::ld32(drv + 0x48u)) : -1);
            if (mode == 5u) {
                const std::size_t at2 = std::strlen(where);
                std::snprintf(where + at2, sizeof where - at2, " mover v %.1f want %.1f max %.1f brake %.2f air %u st %u", ldf(mover + 0x2Cu), ldf(mover + 0x30u), ldf(mover + 0x34u),
                              ldf(mover + 0x40u), ps2::ld32(mover + 0x70u), ps2::ld32(mover + 0x74u));
            }
        }
        if (L.car == car) {
            const float step = std::hypot(x - L.x, y - L.y), rise = (z - L.z) * 60.0f;
            const float z_ago = L.z_hist[n % 60];
            if (mode != L.mode) std::fprintf(out, "%llu EVENT mode %u -> %u: %s\n", static_cast<unsigned long long>(n), L.mode, mode, where);
            if (step > 3.0f) std::fprintf(out, "%llu EVENT %s %.1f m in a frame: %s\n", static_cast<unsigned long long>(n), k >= traffic ? "teleport" : "jump", step, where);
            else if (rise > 25.0f) std::fprintf(out, "%llu EVENT climbing %.1f m/s: %s\n", static_cast<unsigned long long>(n), rise, where);
            const bool high = step <= 3.0f && z - z_ago > 8.0f && L.seen > 60;
            if (high && !L.high) std::fprintf(out, "%llu EVENT %.1f m higher than a second ago: %s\n", static_cast<unsigned long long>(n), z - z_ago, where);
            L.high = high;
            if (reset && !L.reset) std::fprintf(out, "%llu EVENT reset asked: %s\n", static_cast<unsigned long long>(n), where);
            if (route != L.route && step <= 3.0f) std::fprintf(out, "%llu EVENT route r%d -> r%d: %s\n", static_cast<unsigned long long>(n), L.route, route, where);
            L.slow = step * 60.0f < 1.0f && mode != 0 ? L.slow + 1 : 0;
            if (L.slow == 300) std::fprintf(out, "%llu EVENT stuck 5 s: %s\n", static_cast<unsigned long long>(n), where);
            L.seen = step > 3.0f ? 0 : L.seen + 1;
        } else {
            L.slow = 0, L.seen = 0;
        }
        if (n % 30 == 0) std::fprintf(out, "%llu %s\n", static_cast<unsigned long long>(n), where);
        // NFS_AI_TELEMETRY_BOX="x0 y0 x1 y1" (Wine Country's junction 2026-12-11: cars stopping in a corner, 30 frames too
        // coarse to tell a crash from braking): inside the box every car every frame, with its heading (the Car's matrix
        // row 0, +0x40) and its driver's throttle / brake / steering (CarDriver +0x214 / +0x218 / +0x210)
        static const std::array<float, 4> box = [] {
            std::array<float, 4> b{0, 0, 0, 0};
            if (const char *e = std::getenv("NFS_AI_TELEMETRY_BOX")) std::sscanf(e, "%f %f %f %f", &b[0], &b[1], &b[2], &b[3]);
            return b;
        }();
        if (box[0] != box[2] && x >= std::min(box[0], box[2]) && x <= std::max(box[0], box[2]) && y >= std::min(box[1], box[3]) && y <= std::max(box[1], box[3])) {
            const std::uint32_t drv = ps2::ld32(car + 0x2Cu);
            std::fprintf(out, "%llu BOX %s %d (%.2f %.2f %.3f) head %.0f fwd %.1f thr %.2f brk %.2f steer %.1f mode %u r%d.%d\n", static_cast<unsigned long long>(n), kind, static_cast<int>(k),
                         x, y, z, std::atan2(ldf(car + 0x44u), ldf(car + 0x40u)) * 57.2958f, fwd, drv ? ldf(drv + 0x214u) : 0.0f, drv ? ldf(drv + 0x218u) : 0.0f,
                         drv ? static_cast<float>(static_cast<std::int16_t>(ps2::ld32(drv + 0x210u) & 0xFFFFu)) * 360.0f / 65536.0f : 0.0f, mode, route, point);
        }
        L.car = car, L.mode = mode, L.reset = reset, L.route = route, L.x = x, L.y = y, L.z = z, L.z_hist[n % 60] = z;
    }
    if (n % 300 == 0) std::fflush(out);
}

// NFS_AUTODRIVE=1 (H112; the lead: "drop in the AI's driving skills ... the car is still registered as a player car"):
// the player's car is handed to the game's own racing AI - Car::SetControlMode(car, AI_CONTROL): its RealController
// replaced by an AIDriver, as every AI racer gets - once per race, while the Player stays (Player::NumPlayers, its
// views, the HUD, the traffic and cops that work round the players). Headless runs drive the lap with it (the AI demo
// has no Player at all, so no traffic follows it). Debug tooling: changes the race (the player's input is ignored).
void autodrive(ps2::Cpu &c, bool lan) {
    static const bool on = [] { const char *e = std::getenv("NFS_AUTODRIVE"); return e && *e == '1'; }();
    static std::uint32_t done_world = 0;
    const std::uint32_t world = ps2::ld32(game::pCurrentWorld);
    if (!on) return;
    // a LAN race (the lead, 2026-12-21: "dual autodrive" to see a race's end): every player's car, on every machine, and at a game step - asked from
    // joysticks.cpp lan_generate (lan true), not from the picture's hook, whose moment is each machine's own. Both games need NFS_AUTODRIVE=1.
    if (ps2::lan_by_steps() != lan) return;
    if (!ps2::ld32(game::InGameFlag)) done_world = 0;  // (an event's next race: a new world at the same address)
    // NFS_AUTODRIVE_UNTIL=<frames> (tests: GitHub issue 18, a player busted in split screen): that many frames after the AI took the first player's
    // car it is given back to its pad (REAL_CONTROL); with the pad idle it rolls out and stands, and the police catch it
    static const std::uint64_t until = [] { const char *e = std::getenv("NFS_AUTODRIVE_UNTIL"); return e ? std::strtoull(e, nullptr, 10) : 0ull; }();
    static std::uint64_t taken_at = 0;
    if (until && taken_at && !lan && world && world == done_world && ps2::frame_count() - taken_at >= until) {
        taken_at = 0;
        const std::uint32_t p = ps2::ld32(native::players::by_index()), its = p ? ps2::ld32(p + 4) : 0;
        if (its && ps2::ld32(its + 0x20u) == 2u) {
            const ps2::Cpu saved = c;
            {
                ps2::NoUnwind hold;
                c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x1000u) & ~15u);
                c.r[4].sd[0] = static_cast<std::int32_t>(its);
                c.r[5].sd[0] = 1;  // REAL_CONTROL
                ps2::call(c, game::Car_SetControlMode, 32);
            }
            c = saved;
            std::fprintf(stderr, "[autodrive] frame %llu: the player's car given back to its pad (NFS_AUTODRIVE_UNTIL): mode now %u\n",
                         static_cast<unsigned long long>(ps2::frame_count()), ps2::ld32(its + 0x20u));
        }
    }
    if (!world || !ps2::ld32(game::InGameFlag) || world == done_world) return;
    const std::uint32_t pl = ps2::ld32(native::players::by_index()), car = pl ? ps2::ld32(pl + 4) : 0;
    if (!car || ps2::ld32(car + 0x20u) != 1u) return;  // (Car::TheControlMode: REAL_CONTROL 1)
    done_world = world, taken_at = ps2::frame_count();
    const ps2::Cpu saved = c;
    ps2::NoUnwind hold;
    // NFS_AUTODRIVE_ALL=1 (LAN play's tests: a race driven to its end on every machine): the other players' cars too
    static const bool all = [] { const char *e = std::getenv("NFS_AUTODRIVE_ALL"); return e && *e == '1'; }();
    for (std::uint32_t i = 0; i < (all || lan ? 4u : 1u); ++i) {
        const std::uint32_t p = ps2::ld32(native::players::by_index() + 4u * i), its = p ? ps2::ld32(p + 4) : 0;
        if (!its || ps2::ld32(its + 0x20u) != 1u) continue;
        // NFS_AUTODRIVE_SKILL=<0 .. 9> (tests; the lead, 2026-12-22: "I think it is the AI being dumb"): a player's driver has SkillLevel -2 (no AI
        // level at all: DifficultyInfo.AISkillLevel[10] is read with it); the AI driver made for it gets this level instead
        static const int skill = [] { const char *e = std::getenv("NFS_AUTODRIVE_SKILL"); return e ? std::clamp(std::atoi(e), 0, 9) : -1; }();
        if (const std::uint32_t driver = ps2::ld32(its + 0x14u); skill >= 0 && driver) ps2::st8(driver + 3u, static_cast<std::uint8_t>(skill));
        c.r[29].sd[0] = static_cast<std::int32_t>(((saved.r[29].w[0] - 0x1000u) & ~15u));
        c.r[4].sd[0] = static_cast<std::int32_t>(its);
        c.r[5].sd[0] = 2;  // AI_CONTROL
        ps2::call(c, game::Car_SetControlMode, 32);
    }
    c = saved;
    std::fprintf(stderr, "[autodrive] the player's car 0x%08X driven by the game's AI (Car::SetControlMode AI_CONTROL): mode now %u\n", car,
                 ps2::ld32(car + 0x20u));
}

// NFS_SOUND_LOG=1 (H115: track 70's sound zones on the leg): the player's place each time the soundscape's active reverb
// area changes (SoundScape::CurrentlyActiveReverbArea: -1 none, SoundScapeIsInsideTunnel) or a looping ambient starts /
// stops (LoopingAmbient::IsActive +0x10), with its name (the track file's). Read only.
void sound_log() {
    static const bool on = [] { const char *e = std::getenv("NFS_SOUND_LOG"); return e && *e == '1'; }();
    if (!on || !ps2::ld32(game::InGameFlag)) return;
    static int last_reverb = -2;
    static std::uint32_t last_active = 0;
    const std::uint32_t pl = ps2::ld32(native::players::by_index()), car = pl ? ps2::ld32(pl + 4) : 0;
    const float x = car ? ldf(car + 0x60u) : 0.0f, y = car ? ldf(car + 0x64u) : 0.0f;
    const auto name = [](std::uint32_t p) {
        std::string s;
        for (std::uint32_t k = 0; p && k < 32; ++k) {
            const char ch = static_cast<char>(ps2::ld8(p + k));
            if (!ch) break;
            s += ch;
        }
        return s;
    };
    const int reverb = static_cast<std::int32_t>(ps2::ld32(game::SoundScape_CurrentlyActiveReverbArea));
    if (reverb != last_reverb) {
        const std::uint32_t n = ps2::ld32(game::SoundScape_NumReverbAreas);
        std::fprintf(stderr, "[sound] frame %llu at (%.0f %.0f): reverb area %d %s (of %u)\n", static_cast<unsigned long long>(g_frame), x, y, reverb,
                     reverb >= 0 ? name(ps2::ld32(game::SoundScape_ReverbAreaArray + 0x7Cu * static_cast<std::uint32_t>(reverb))).c_str() : "none", n);
        last_reverb = reverb;
    }
    const std::uint32_t n = std::min<std::uint32_t>(ps2::ld32(game::SoundScape_NumLoopingAmbient), 32u);
    std::uint32_t active = 0;
    for (std::uint32_t k = 0; k < n; ++k)
        if (ps2::ld8(game::SoundScape_LoopingAmbientArray + 0x40u * k + 0x10u)) active |= 1u << k;
    for (std::uint32_t k = 0; k < n; ++k)
        if (((active ^ last_active) >> k) & 1u)
            std::fprintf(stderr, "[sound] frame %llu at (%.0f %.0f): ambient %s %s\n", static_cast<unsigned long long>(g_frame), x, y,
                         name(ps2::ld32(game::SoundScape_LoopingAmbientArray + 0x40u * k)).c_str(), ((active >> k) & 1u) ? "on" : "off");
    last_active = active;
}

// NFS_POSITION_LOG=<file> (the lead 2026-11-27, with the performance telemetry: "log the position of the car in the map and
// direction"): each game frame in a race, the player's car - frame (ps2::frame_count, as PS2_FRAME_LOG's), position (Car +0x60:
// x y z, the map's metres), heading (the body's forward axis, RigidBody State.R row 0 at +0x20: degrees, 0 = +x, 90 = +y),
// speed (State velocity +0x90: km/h). Reads only
void position_log() {
    static std::FILE *out = [] {
        const char *e = std::getenv("NFS_POSITION_LOG");
        std::FILE *f = e && *e ? std::fopen(e, "w") : nullptr;
        if (f) std::setvbuf(f, nullptr, _IOFBF, 1 << 16), std::fprintf(f, "frame x y z heading_deg speed_kmh\n");
        return f;
    }();
    if (!out || !ps2::ld32(game::InGameFlag)) return;
    const std::uint32_t pl = ps2::ld32(native::players::by_index()), car = pl ? ps2::ld32(pl + 4) : 0;
    const std::uint32_t pc = car ? ps2::ld32(car + 0x30u) : 0, body = pc ? ps2::ld32(pc + 0x18u) : 0;
    if (!car || !body) return;
    const float hx = ldf(body + 0x20u), hy = ldf(body + 0x24u);
    const float vx = ldf(body + 0x90u), vy = ldf(body + 0x94u), vz = ldf(body + 0x98u);
    std::fprintf(out, "%llu %.2f %.2f %.2f %.1f %.1f\n", static_cast<unsigned long long>(ps2::frame_count()), ldf(car + 0x60u), ldf(car + 0x64u),
                 ldf(car + 0x68u), std::atan2(hy, hx) * 57.29578f, std::sqrt(vx * vx + vy * vy + vz * vz) * 3.6f);
    static std::uint64_t n = 0;
    if (++n % 60 == 0) std::fflush(out);
}

// NFS_TELEPORT="x,y,z,heading_deg[,frame]" (the lead 2026-12-13: the solo car at the 16-car grid's place - "teleport the car
// in free run instead of editing the game"): the player's car put there once, standing, by the game's own
// Car::ResetToPosition (the debug camera's DROP_CAR, as track_editor.cpp's drop_car) at the race's first frame (or `frame`).
// A test aid: changes game state, off unless set
void teleport(ps2::Cpu &c) {
    // NFS_WORLD_HOLD=<n> (the lead 2026-12-13: "stop driving for all cars on grid, ours and AI"): the world paused (the game's
    // own TweakerPauseWorld, as photo mode) from the race's n-th frame on - every car stands where it is. A test aid
    if (static const char *hold = std::getenv("NFS_WORLD_HOLD"); hold && ps2::ld32(game::InGameFlag)) {
        static int seen = 0;
        static bool held = false;
        if (!held && ++seen >= std::max(1, std::atoi(hold))) {
            held = true, native::port::set_world_pause(1);
            std::fprintf(stderr, "[teleport] frame %llu: the world held\n", static_cast<unsigned long long>(ps2::frame_count()));
        }
    }
    static const char *spec = std::getenv("NFS_TELEPORT");
    static bool done = false;
    if (!spec || done || !ps2::ld32(game::InGameFlag)) return;
    float pos[3] = {0, 0, 0}, deg = 0;
    unsigned long long from = 0;
    if (std::sscanf(spec, "%f,%f,%f,%f,%llu", &pos[0], &pos[1], &pos[2], &deg, &from) < 4) { done = true; return; }
    if (ps2::frame_count() < from) return;
    const std::uint32_t pl = ps2::ld32(native::players::by_index()), car = pl ? ps2::ld32(pl + 4) : 0;
    const std::uint32_t pc = car ? ps2::ld32(car + 0x30u) : 0, body = pc ? ps2::ld32(pc + 0x18u) : 0;
    if (!car || !body) return;
    done = true;
    const ps2::Cpu saved = c;
    ps2::NoUnwind hold;
    const std::uint32_t sp = c.r[29].w[0], at = (sp - 0x1000u) & ~15u;
    for (std::uint32_t k = 0; k < 3; ++k) ps2::st32(at + 4u * k, std::bit_cast<std::uint32_t>(pos[k]));
    ps2::st32(at + 12, 0);
    c.r[29].sd[0] = static_cast<std::int32_t>(at - 0x200u);
    c.r[4].sd[0] = static_cast<std::int32_t>(car);
    c.r[5].sd[0] = static_cast<std::int32_t>(at);
    c.f[12] = 0;
    float turn = deg / 360.0f;
    turn -= std::floor(turn);
    c.r[6].sd[0] = static_cast<std::int32_t>(static_cast<std::uint32_t>(turn * 65536.0f) & 0xFFFFu);
    ps2::call(c, game::Car_ResetToPosition, 32);
    c = saved;
    std::fprintf(stderr, "[teleport] frame %llu: the player's car put at %.2f %.2f %.2f, heading %.1f degrees\n", static_cast<unsigned long long>(ps2::frame_count()), pos[0], pos[1], pos[2], deg);
}

void frame() {
    sound_log();
    position_log();
    native::cops_edit::dump_kept();
    ai_trace();
    ai_telemetry();
    ++g_frame;
    if (!on() || !ps2::ld32(game::InGameFlag)) return;
    const std::uint32_t player = ps2::ld32(native::players::by_index()), car = player ? ps2::ld32(player + 4) : 0;
    if (!car) return;
    const float x = ldf(car + 0x470), y = ldf(car + 0x474), z = ldf(car + 0x478);
    const std::uint32_t reset = ps2::ld32(car + kResetMe);
    const std::uint32_t num_original = ps2::ld32(kTree + 0x14);
    // the ground under the car: every non-vertical, non-ceiling polygon of its square
    std::string under;
    float best = -1e30f;  // the highest surface under z + 1 (GetElevation's pick)
    int count = 0;
    const int sq = find_square(x, y);
    if (sq > 0) {
        const std::uint32_t squares = ps2::ld32(kTree + 8), polys = ps2::ld32(kTree + 0x10), index = ps2::ld32(kTree + 0x18);
        const std::uint32_t s = squares + static_cast<std::uint32_t>(sq) * 0xCu;
        const std::uint32_t first = ps2::ld16(s + 8);
        const int n = static_cast<std::int16_t>(ps2::ld16(s + 0xA));
        for (int k = 0; k < n; ++k) {
            const std::uint32_t i = ps2::ld16(index + (first + static_cast<std::uint32_t>(k)) * 2u), p = polys + i * 0x20u;
            const std::uint8_t flags = ps2::ld8(p + 3);
            if (flags & 0x0Au) continue;
            const float h = height(p, x, y);
            if (std::isnan(h)) continue;
            ++count;
            char item[64];
            std::snprintf(item, sizeof item, " %u(t%u f%02X %.2f)", i, ps2::ld8(p + 2), flags, static_cast<double>(h));
            under += item;
            if (h < z + 1.0f && h > best) best = h;
        }
    }
    (void)num_original;
    char line[512];
    std::snprintf(line, sizeof line, "frame %llu car %.2f %.2f %.2f square %d reset %u ground:%s", static_cast<unsigned long long>(g_frame),
                  static_cast<double>(x), static_cast<double>(y), static_cast<double>(z), sq, reset, under.empty() ? " none" : under.c_str());
    g_ring[g_ring_at] = line;
    g_ring_at = (g_ring_at + 1) % kRing;
    if (g_quiet > 0) {
        --g_quiet;
        g_last_reset = reset;
        return;
    }
    if (reset && !g_last_reset) {
        char why[96];
        if (g_reset_caller) std::snprintf(why, sizeof why, "reset asked by Car::PleaseResetMeLater from 0x%08X", g_reset_caller);
        else std::snprintf(why, sizeof why, "reset asked by Car::FinishMovement (no topology under the car, or far from the path)");
        dump(why);
    } else if (count == 0) {
        dump("no ground under the car");
    } else if (best > -1e29f && z < best - 0.5f) {
        dump("the car below the road");
    }
    g_last_reset = reset;
    if (!reset) g_reset_caller = 0;
}

namespace {
// Car::PleaseResetMeLater(Car*): note who asked (the game's code runs as it is)
bool please_reset(ps2::Cpu &c) {
    if (on() && ps2::ld32(game::InGameFlag)) {
        const std::uint32_t player = ps2::ld32(native::players::by_index()), car = player ? ps2::ld32(player + 4) : 0;
        if (car && c.r[4].w[0] == car) g_reset_caller = c.r[31].w[0];
    }
    return false;
}
}  // namespace

}  // namespace native::car_trace

NFS_NATIVE(game::Car_PleaseResetMeLater_hook, "Car::PleaseResetMeLater", native::car_trace::please_reset);

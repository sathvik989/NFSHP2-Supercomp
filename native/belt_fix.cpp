// H111 (AI_SYSTEM.md): the AI's belt (BeltMover: the AI cars 120 m or more from every player move along a curve through
// their target points, no physics). The lead's run on Canyon Circuit: belt cars at 180-209 m/s, handed back to physics
// at 102 m/s next to the player, flying; Wild Water reversed off the disc does the same (6% of belt samples over 1.5x the
// target speed).
//
// BeltMover::FindCoordinates (beta 0x001FF788, release 0x00204718) restarts the belt at every re-plan (each racer every
// 8 frames): fScale = the spline's control points / the drive target's length (+0x10), v the closest parameter (+0x1C),
// dv = fScale x the car's speed (+0x20), ddv = (fScale x desired - dv) / time to speed (+0x24, capped to the car's max
// acceleration above and -20 m/s2 below); BeltMover::Move then places the car at v + dv t + ddv t^2 on the spline and
// writes velocity = distance moved / frame time. A spline through N points has N - 1 spans: with even spacing the car
// moves N / (N - 1) times faster than dv / fScale says - the suspicion: each restart takes that measured speed again.
//
// The cause (probe, 2026-11-23): at the runaway restarts the driver's desired speed (PsychoDriver +0x240) is 73,498 m/s.
// NFS_BELT_PROBE=<file>: after the game's FindCoordinates, a line per restart (frame, car, N, the target's length,
// fScale, the car's speed, dv / fScale, ddv / fScale, (N-1)/N). Read only: the game's code runs as always.
// Fields: BeltMover +0x08 pCar, +0x0C fTime, +0x10 fScale, +0x14 pSpline (+0x1A NumControlPoints u16), +0x1C v,
// +0x20 dv, +0x24 ddv; Car +0x2C pCarDriver (+0x200 MyDriveTarget.Length), Car +0x3C4 VelocityMagnitude.

#include "game/game.hpp"
#include "modern_mode.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace native::belt_fix {

namespace {

bool g_reentry = false;

float ldf(std::uint32_t a) { return std::bit_cast<float>(ps2::ld32(a)); }

// Modern mode only (Original: the game's belt exactly); NFS_BELT_FIX=0 turns it off
bool fix_on() {
    static const bool env = [] { const char *e = std::getenv("NFS_BELT_FIX"); return !(e && *e == '0'); }();
    return env && native::modern_mode::on();
}

constexpr float kMaxDesired = 150.0f;  // m/s: no car reaches it (EA's fastest lines: 94)
std::uint64_t g_fixed = 0, g_told = 0;

// the car's current line speed: AICarController (Car +0x28) +0x1F8 CurrentDrivingLocation: +4 RoutePoint, +8 DrivingLine;
// the point's DrivingLineSpeeds u8[21] at +0x5A (AICarController::GetCurrentDrivingLineSpeed; 0 in the data: 30 m/s)
float line_speed(std::uint32_t car) {
    const std::uint32_t control = ps2::ld32(car + 0x28u), loc = control ? ps2::ld32(control + 0x1F8u) : 0u;
    const std::uint32_t point = loc ? ps2::ld32(loc + 4u) : 0u;
    const std::int32_t line = loc ? static_cast<std::int32_t>(ps2::ld32(loc + 8u)) : -1;
    if (!point || line < 0 || line > 20) return 30.0f;
    const int v = ps2::ld8(point + 0x5Au + static_cast<std::uint32_t>(line));
    return v ? static_cast<float>(v) : 30.0f;
}

std::FILE *probe() {
    static std::FILE *f = [] { const char *e = std::getenv("NFS_BELT_PROBE"); return e && *e ? std::fopen(e, "w") : nullptr; }();
    return f;
}

// BeltMover::FindCoordinates(BeltMover*)
bool find_coordinates(ps2::Cpu &c) {
    if (g_reentry || (!probe() && !fix_on())) return false;
    const std::uint32_t belt = c.r[4].w[0];
    // the fix: a desired speed past any car's (the probe: 73,498 m/s on Wild Water reversed, off the disc - the belt then
    // accelerates as hard as the car can at every restart, to 150-209 m/s) is the car's own line speed x its boost for
    // this restart; the driver's value is put back after, so only the belt sees the change
    const std::uint32_t bcar = ps2::ld32(belt + 0x08u), bdriver = bcar ? ps2::ld32(bcar + 0x2Cu) : 0u;
    std::uint32_t kept = 0;
    bool swapped = false;
    if (fix_on() && bdriver) {
        const float desired = ldf(bdriver + 0x240u);
        if (desired > kMaxDesired) {
            kept = ps2::ld32(bdriver + 0x240u);
            const float sane = line_speed(bcar) * ldf(bcar + 0x40u + 0x3A0u);
            ps2::st32(bdriver + 0x240u, std::bit_cast<std::uint32_t>(sane));
            swapped = true;
            ++g_fixed;
        }
    }
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry = true;
        ps2::call(c, game::BeltMover_FindCoordinates, 32);
        g_reentry = false;
    }
    c.r[31] = ra;
    if (swapped) ps2::st32(bdriver + 0x240u, kept);
    if (g_fixed && (g_fixed == 1 || g_fixed % 100 == 0) && g_told != g_fixed) {
        g_told = g_fixed;
        std::fprintf(stderr, "[belt] %llu belt restarts given the car's line speed for a desired speed past %.0f m/s (NFS_BELT_FIX=0: off)\n",
                     static_cast<unsigned long long>(g_fixed), static_cast<double>(kMaxDesired));
    }
    if (!probe()) return true;
    static std::uint64_t n = 0;
    const std::uint32_t car = ps2::ld32(belt + 0x08u), spline = ps2::ld32(belt + 0x14u);
    const std::uint32_t driver = car ? ps2::ld32(car + 0x2Cu) : 0u;
    const int points = spline ? ps2::ld16(spline + 0x1Au) : 0;
    const float scale = ldf(belt + 0x10u), length = driver ? ldf(driver + 0x200u) : 0.0f;
    // the driver's desired speed / time to it (PsychoDriver +0x240 / +0x244); the release's extra factor (gp - 27732)
    const float desired = driver ? ldf(driver + 0x240u) : 0.0f, time_to = driver ? ldf(driver + 0x244u) : 0.0f;
    const float factor = game::kRelease ? ldf(c.r[28].w[0] - 27732u) : 1.0f;
    std::fprintf(probe(), "%llu car %08X N %d len %.1f scale %.4f speed %.1f dv/s %.1f ddv/s %.1f v %.2f desired %.1f time %.2f factor %.3f\n",
                 static_cast<unsigned long long>(++n), car, points, static_cast<double>(length), static_cast<double>(scale),
                 static_cast<double>(ldf(car + 0x3C4u)), static_cast<double>(ldf(belt + 0x20u) / scale),
                 static_cast<double>(ldf(belt + 0x24u) / scale), static_cast<double>(ldf(belt + 0x1Cu)), static_cast<double>(desired),
                 static_cast<double>(time_to), static_cast<double>(factor));
    if (n % 500 == 0) std::fflush(probe());
    return true;
}

}  // namespace

}  // namespace native::belt_fix

NFS_NATIVE(game::BeltMover_FindCoordinates_hook, "BeltMover::FindCoordinates", native::belt_fix::find_coordinates);

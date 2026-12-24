// H109 (the lead 2026-11-18: "the bottom two do not have car sounds, tyre sounds"): sounds heard from every player's
// camera while 3-4 players race.
//
// The game hears its 3D sounds from the players' cameras: GetActiveCameras gives views 1 / 2's (one per player of two),
// Sound3d::GetDistToClosestCamera takes the nearest of those two (volume, doppler), Sound3d::ComputeAzimuth pans a
// sound to the side of the nearer player's half (player 1: -CarSoundMultiPlayerAzimuth, player 2: +). Players 3 / 4's
// cars were heard only from players 1 / 2's cameras: far away, silent.
// While 3-4 players race (hud4::on(), the game's two views split in four / three) both are native here over every
// player's camera (Player::ViewID -> its view -> pCamera, CurrentKey.Position +0x40): the distance to the nearest
// camera (the game's sum of squares and square root), and the pan of the nearest camera's column (players 1 / 3 the
// left, 2 / 4 the right; player 3 of 3, the whole bottom half: centred). Otherwise the game's own code.
// Players 3 / 4's cars keep an AI racer's car sounds (Car::Car gives a player's to driver numbers 0 / 1 only); their player
// engine is ours (carsound/engine.cpp), not the game's.

#include "game/game.hpp"
#include "hud4.hpp"
#include "players.hpp"
#include "sound4.hpp"
#include "views4.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>

namespace native::sound4 {

namespace {

constexpr std::uint32_t kViewSize = 0x80u, kViewCamera = 0x38u, kCameraPosition = 0x40u;

float ldf(std::uint32_t a) {
    const std::uint32_t w = ps2::ld32(a);
    float f;
    std::memcpy(&f, &w, 4);
    return f;
}
void set_f0(ps2::Cpu &c, float v) { std::memcpy(&c.f[0], &v, 4); }

// player n's camera (0 when it has none)
std::uint32_t camera(int n) {
    const std::uint32_t p = ps2::ld32(native::players::by_number() + 4u * static_cast<std::uint32_t>(n));
    if (!p) return 0;
    const std::int32_t id = static_cast<std::int32_t>(ps2::ld32(p + game::Player_ViewID));
    std::uint32_t view = 0;
    if (id >= 1 && id < 10) view = game::eViews + static_cast<std::uint32_t>(id) * kViewSize;
    else if (id >= native::views4::kFirstView && id < native::views4::kFirstView + 2)
        view = native::players::kViews + static_cast<std::uint32_t>(id - native::views4::kFirstView) * kViewSize;
    return view ? ps2::ld32(view + kViewCamera) : 0;
}

// Sound3d::GetDistToClosestCamera(bVector3 *position): float
bool dist_to_closest_camera(ps2::Cpu &c) {
    if (!native::hud4::on()) return false;
    const std::uint32_t pos = c.r[4].w[0];
    const float x = ldf(pos), y = ldf(pos + 4), z = ldf(pos + 8);
    float best = -1.0f;
    for (int n = 0; n < native::players::kMaxPlayers; ++n)
        if (const std::uint32_t cam = camera(n)) {
            const float dx = x - ldf(cam + kCameraPosition), dy = y - ldf(cam + kCameraPosition + 4), dz = z - ldf(cam + kCameraPosition + 8);
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (best < 0.0f || d < best) best = d;
        }
    if (best < 0.0f) return false;
    set_f0(c, best);
    return true;
}

// Sound3d::ComputeAzimuth(bVector3 *position): bAngle, the pan of the nearest player's view column
bool compute_azimuth(ps2::Cpu &c) {
    if (!native::hud4::on()) return false;
    const std::uint32_t pos = c.r[4].w[0];
    const float x = ldf(pos), y = ldf(pos + 4);
    int nearest = -1;
    float best = 0.0f;
    for (int n = 0; n < native::players::kMaxPlayers; ++n)
        if (const std::uint32_t cam = camera(n)) {
            const float dx = ldf(cam + kCameraPosition) - x, dy = ldf(cam + kCameraPosition + 4) - y, d = dx * dx + dy * dy;
            if (nearest < 0 || d < best) nearest = n, best = d;
        }
    if (nearest < 0) return false;
    const bool four = ps2::ld32(native::players::by_number() + 12u) != 0;
    const std::uint16_t az = ps2::ld16(game::CarSoundMultiPlayerAzimuth);
    std::uint16_t v = (nearest & 1) ? az : static_cast<std::uint16_t>(-az);
    if (nearest == 2 && !four) v = 0;  // player 3 of 3: the whole width
    c.r[2].sd[0] = v;
    return true;
}

}  // namespace

std::uint32_t player_camera(int n) { return camera(n); }

}  // namespace native::sound4

NFS_NATIVE(game::Sound3d_GetDistToClosestCamera_hook, "Sound3d::GetDistToClosestCamera", native::sound4::dist_to_closest_camera);
NFS_NATIVE(game::Sound3d_ComputeAzimuth_hook, "Sound3d::ComputeAzimuth", native::sound4::compute_azimuth);

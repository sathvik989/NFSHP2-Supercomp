// The free camera (free_cam.hpp; H119). Moved here from the track editor (2026-11-26), which flies it as before.
//
// On (enter): the world stops when asked (the game's own TweakerPauseWorld: World::IsWorldPaused), the player's camera
// becomes the game's own debug camera (Player::ChangeCameraMover(CM_DEBUG_WORLD, save): the DebugWorldCameraMover, in the
// release too) with the race camera kept aside, the mirror off, the sounds muted when asked (sound::Mute, as the pause
// menu). The camera's own Update moves by WorldTimeElapsed (0 while the world is paused) from increments its JoyHandler
// sets; we keep them 0 and move its Eye / Look statics ourselves by the real time, so its Update only builds the view
// from them (ComputeBankedUpVector, eCreateLookAtMatrix, FieldOfView from its float, Camera::SetCameraMatrix). Off (leave):
// Player::RestoreCameraMover puts the race camera back. Original mode never gets here (each user checks Modern mode).
//
// What it changes in the game's state (the debug free cam, the world running, reads this): the player's camera (the view
// the scenery is culled for: DetermineVisibleStrips couples to gameplay, H11) and the sound listener follow the debug
// camera; a DebugWorldCameraMover is allocated (bMalloc) on enter and freed on leave. So the live variant is never in a
// check; photo mode (the world paused) is measured against the pause menu alone (H119).

#include "port/render_window.hpp"
#include "free_cam.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"
#include "modern_mode.hpp"
#include "players.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <cstdlib>
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>

namespace native::free_cam {

namespace {

constexpr std::uint32_t kCmDebugWorld = 2;  // CameraMoverTypes CM_DEBUG_WORLD (CameraMover::Type +0x08)
// DebugWorldCameraMover's increments (the same in both builds: the release's JoyHandler writes the same offsets): kept 0
constexpr std::uint32_t kHeightInc = 0x2C, kForwardInc = 0x30, kForwardAnalogInc = 0x34, kStrafeInc = 0x38, kTurnHInc = 0x3C;
// speeds (the game's own for its buttons: 30 / s along, 7.5 / s up, 11000 of 65536 a turn / s; up doubled)
constexpr float kMove = 30.0f, kRise = 15.0f, kTurn = 11000.0f / 65536.0f * 6.2831853f;
constexpr float kAngle = 65536.0f / 360.0f;  // bAngle units a degree

bool g_active = false;
Options g_options;
std::uint32_t g_player = 0;
std::uint32_t g_pause_was = 0;  // TweakerPauseWorld before
std::uint8_t g_mirror_was = 0;  // the rear view mirror setting before
float g_fov_was = 0;            // the debug camera's FOV float before
float g_roll = 0;

void guest_call(ps2::Cpu &c, std::uint32_t function, std::uint32_t a0, std::int32_t a1 = 0, std::int32_t a2 = 0) {
    const ps2::Cpu saved = c;
    ps2::NoUnwind hold;
    c.r[4].sd[0] = static_cast<std::int32_t>(a0);
    c.r[5].sd[0] = a1;
    c.r[6].sd[0] = a2;
    ps2::call(c, function, 32);
    c = saved;
}

void put(std::uint32_t at, const float v[3]) {
    for (std::uint32_t i = 0; i < 3; ++i) ps2::st32(at + 4u * i, std::bit_cast<std::uint32_t>(v[i]));
}

}  // namespace

bool active() { return g_active; }
std::uint32_t player() { return g_player; }
bool hides_hud() {
    static const bool always = [] { const char *e = std::getenv("NFS_HIDE_HUD"); return e && *e == '1'; }();  // (tests: an F9's state drawn again without its pause menu)
    return always || (g_active && g_options.hide_hud);
}
std::uint32_t mover_of(std::uint32_t player) { return guest::rd<std::uint32_t>(player + game::Player_pCameraMover); }
bool ours(std::uint32_t mover) { return mover && guest::rd<std::uint32_t>(mover + 0x08) == kCmDebugWorld; }

void enter(ps2::Cpu &c, std::uint32_t player, const Options &o, const float *eye, const float *look) {
    if (g_active) leave(c);
    g_options = o;
    g_player = player;
    g_pause_was = native::port::world_pause();
    if (o.pause_world) native::port::set_world_pause(1);
    g_mirror_was = guest::rd<std::uint8_t>(game::RaceParameters_RearViewMirror);
    ps2::st8(game::RaceParameters_RearViewMirror, 0);  // (the pause menu's own switch: SwitchRearViewMirrorFromPauseMenu)
    g_fov_was = guest::rd<float>(game::DebugCameraFov);
    g_roll = 0;
    guest_call(c, game::Player_ChangeCameraMover, player, static_cast<std::int32_t>(kCmDebugWorld), 1);
    // (after it: the DebugWorldCameraMover's constructor sets Eye / Look from the camera it replaces)
    if (eye && look) put(game::DebugWorldCameraMover_Eye, eye), put(game::DebugWorldCameraMover_Look, look);
    const std::uint32_t mover = mover_of(player);
    // (the world running: the car's controller must not reach the camera's own JoyHandlers - whatever the configuration
    // maps to the debug camera's events)
    if (o.drop_handlers && ours(mover)) guest_call(c, game::DebugWorldCameraMover_RemoveJoyHandlers, mover);
    if (o.mute) guest_call(c, game::sound_Mute, 1);  // (the game's own mute, as its pause menu: race music, engines, ambience, speech)
    g_active = true;
    std::fprintf(stderr, "[free_cam] on: the debug camera %08X%s\n", mover, o.pause_world ? ", the world paused" : "");
}

void leave(ps2::Cpu &c) {
    if (!g_active) return;
    if (g_player && guest::rd<std::uint32_t>(native::players::by_index()) == g_player && ours(mover_of(g_player)))
        guest_call(c, game::Player_RestoreCameraMover, g_player);
    if (g_options.mute && guest::rd<std::uint32_t>(game::pCurrentWorld)) guest_call(c, game::sound_Mute, 0);  // (it reads the world: not once the race is gone)
    if (g_options.pause_world) native::port::set_world_pause(g_pause_was);
    ps2::st8(game::RaceParameters_RearViewMirror, g_mirror_was);
    ps2::st32(game::DebugCameraFov, std::bit_cast<std::uint32_t>(g_fov_was));
    g_roll = 0;
    g_active = false;
    g_player = 0;
    std::fprintf(stderr, "[free_cam] off: the race camera back\n");
}

void get(float eye[3], float look[3]) {
    for (std::uint32_t i = 0; i < 3; ++i) {
        eye[i] = guest::rd<float>(game::DebugWorldCameraMover_Eye + 4u * i);
        look[i] = guest::rd<float>(game::DebugWorldCameraMover_Look + 4u * i);
    }
}

void set(const float eye[3], const float look[3]) {
    put(game::DebugWorldCameraMover_Eye, eye);
    put(game::DebugWorldCameraMover_Look, look);
}

void fly(const Move &m, float eye_out[3], float dir_out[3]) {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point last{};
    const Clock::time_point now = Clock::now();
    const float dt = last == Clock::time_point{} ? 0.0f : std::clamp(std::chrono::duration<float>(now - last).count(), 0.0f, 0.1f);
    last = now;
    if (g_player && ours(mover_of(g_player)))
        for (const std::uint32_t off : {kHeightInc, kForwardInc, kForwardAnalogInc, kStrafeInc, kTurnHInc}) ps2::st32(mover_of(g_player) + off, 0);
    float eye[3], look[3];
    get(eye, look);
    const float dx = look[0] - eye[0], dy = look[1] - eye[1], dz = look[2] - eye[2];
    float yaw = std::atan2(dy, dx), pitch = std::atan2(dz, std::sqrt(dx * dx + dy * dy));
    yaw -= m.rx * kTurn * dt;
    pitch = std::clamp(pitch - m.ry * kTurn * dt, -1.5f, 1.5f);
    const float fx = std::cos(pitch) * std::cos(yaw), fy = std::cos(pitch) * std::sin(yaw), fz = std::sin(pitch);
    const float along = -m.ly * kMove * m.speed * dt, side = -m.lx * kMove * m.speed * dt;  // stick up: forward; stick left: left
    eye[0] += fx * along + std::cos(yaw + 1.5707963f) * side;
    eye[1] += fy * along + std::sin(yaw + 1.5707963f) * side;
    eye[2] += fz * along + m.rise * kRise * m.speed * dt;
    const float to[3] = {eye[0] + fx * 20.0f, eye[1] + fy * 20.0f, eye[2] + fz * 20.0f};
    set(eye, to);
    for (int i = 0; i < 3; ++i) eye_out[i] = eye[i];
    dir_out[0] = fx, dir_out[1] = fy, dir_out[2] = fz;
}

float fov() { return guest::rd<float>(game::DebugCameraFov) / kAngle; }
void set_fov(float degrees) { ps2::st32(game::DebugCameraFov, std::bit_cast<std::uint32_t>(std::clamp(degrees, 5.0f, 150.0f) * kAngle)); }
float roll() { return g_roll; }
void set_roll(float radians) { g_roll = radians; }

namespace {

// CameraMover::ComputeBankedUpVector(this, up, eye, look, bank): the debug camera's Update passes bank 0; while the free
// camera rolls, its bank (bAngle, t0) is ours and the game's code builds the up vector with it. Any other camera, and no
// roll: nothing changed
bool banked_up(ps2::Cpu &c) {
    if (!g_active || g_roll == 0.0f || c.r[4].w[0] != mover_of(g_player)) return false;
    const auto bank = static_cast<std::int32_t>(std::lround(g_roll / 6.2831853f * 65536.0f));
    c.r[8].sd[0] = bank & 0xFFFF;
    return false;  // the game's own code runs, with our bank
}

}  // namespace

}  // namespace native::free_cam

NFS_NATIVE(game::CameraMover_ComputeBankedUpVector_hook, "CameraMover::ComputeBankedUpVector", native::free_cam::banked_up);

// The free camera (H119, the lead 2026-11-26: "a free cam mode like the modern games have ... for both debug testing and
// as a feature of the game to capture screenshots"): the game's own debug camera (DebugWorldCameraMover, CM_DEBUG_WORLD),
// flown by us. One module for its three users: the track editor (F4, track_editor.cpp), photo mode (the pause menu's
// PHOTO MODE, photo_mode.cpp) and the debug free cam (F10, the world running, photo_mode.cpp). Modern mode only.
#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::free_cam {

struct Options {
    bool pause_world = true;   // TweakerPauseWorld (World::IsWorldPaused) on while flying
    bool mute = true;          // sound::Mute (the pause menu's own)
    bool hide_hud = true;      // Player::RenderHud / RenderTrackMap / FlailerRenderManager::RenderLayer not drawn
    bool drop_handlers = false;  // the camera's JoyHandlers removed (the world running: the car's pad must not move it)
};

// the player's camera -> the debug camera (the race camera kept aside: Player::ChangeCameraMover(CM_DEBUG_WORLD, save));
// the rear view mirror off. `eye` / `look` (optional): where it starts (else where the game's last debug camera was)
void enter(ps2::Cpu &c, std::uint32_t player, const Options &o, const float *eye = nullptr, const float *look = nullptr);
// the race camera back, the world / sound / mirror / FOV / roll as before enter
void leave(ps2::Cpu &c);
bool active();
std::uint32_t player();
bool hides_hud();  // (the HUD hooks in track_editor.cpp)
std::uint32_t mover_of(std::uint32_t player);
bool ours(std::uint32_t mover);  // the debug camera (CameraMover::Type +0x08 == CM_DEBUG_WORLD)

// one tick of flying by the real time since the last one (0.1 s at most): sticks -1..1 (left: move, stick up forward;
// right: look), rise -1..1 (down / up), speed a multiplier (1: the game's own 30 units / s along, 15 up). The camera's own
// increments are kept 0, so its Update only builds the view from Eye / Look. Out: the eye and the unit view direction.
struct Move {
    float lx = 0, ly = 0, rx = 0, ry = 0, rise = 0, speed = 1;
};
void fly(const Move &m, float eye_out[3], float dir_out[3]);
// the camera's place: Eye / Look (Look is 20 units ahead of the eye)
void get(float eye[3], float look[3]);
void set(const float eye[3], const float look[3]);

// the view's field of view, degrees (the debug camera's own: its Update sets Camera FieldOfView from one float, beta
// 0x325080 / release 0x32DFA0, 13020 bAngle units = 71.5 degrees, read by nothing else); restored by leave
float fov();
void set_fov(float degrees);
// the roll about the view direction, radians (CameraMover::ComputeBankedUpVector's bank argument, 0 from the debug camera)
float roll();
void set_roll(float radians);

}  // namespace native::free_cam

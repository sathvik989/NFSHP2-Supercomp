#pragma once

// The render window (port/render_window.cpp): from eDisplayFrame's entry to ServiceResourceLoading, the game runs
// only its rendering, whose results reach the picture and not gameplay, so its float arithmetic may use the PC's.

#include <cstdint>

namespace ps2 { struct Cpu; }

namespace native::port {

void begin_render_window();  // eDisplayFrame's entry (render_hooks.cpp)
void end_render_window();    // ServiceResourceLoading's entry, PrepareRealTimestep's entry

// (H141, port/fixed_tick.cpp) The game's TweakerPauseWorld (World::IsWorldPaused) for the port's own users: at
// NFS_TICK_HZ=120 the simulation pauses between its own steps through the same knob, so it is set through here.
void set_world_pause(std::uint32_t value);
std::uint32_t world_pause();

// (H143, port/fixed_tick.cpp) NFS_CAMERA=blend with the sim at its own rate under the 120 loop: the game's camera movers
// step once a sim step, on the step's own state and time (as the release's loop steps them), and the pictures between
// show each view's Camera blended between the last two. UpdateCameraMovers' hook calls it with the views that have a
// mover and how to step one view's mover; false: not this loop (the movers step as always).
bool camera_blend(ps2::Cpu &c, const std::uint32_t *views, int count, void (*step)(ps2::Cpu &, std::uint32_t view));

}

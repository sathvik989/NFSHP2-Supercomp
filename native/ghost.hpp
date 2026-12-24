// The ghost car (GHOST_CAR_PLAN.md; the lead, 2026-12-18: "we need this back"): in a Free Run the best lap of this track, direction and class is driven
// again beside the player. Modern mode, one player; never in a LAN game. The game's state is read; the ghost touches nothing.
#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::ghost {

void drivers(ps2::Cpu &c);         // after the game's SetupCarsForRace: the ghost's cars asked for
std::uint32_t cars();              // how many of the world's traffic places are the ghost's (behind the game's own)
bool is_ghost(std::uint32_t car);  // one of the ghost's cars
void before_picture(ps2::Cpu &c);  // the world has stepped: the player's lap recorded, the ghost put in its place (render_hooks.cpp)
void after_picture();              // the picture is drawn: the ghost out of the game's sight again (fixed_tick.cpp)
std::uint32_t draw_mark(std::uint32_t render_info);  // how this car is drawn: compose.cpp set_draw_mark's (0: as any car)
bool camera_inside(std::uint32_t render_info, std::uint32_t view);  // this ghost is left out of this view: the camera is inside it
bool flame(std::uint32_t car);     // the recorded lap's backfire burns now
bool map_marker(ps2::Cpu &c);      // TrackMap::DrawMarker's entry: with the player's dot, the ghost's

// the Ghost Car row of the game's Free Run Setup screen (becop_roles.cpp, race_choices.cpp and handling_menu.cpp hand their hooks on, as for lan_setup)
void build_menu(ps2::Cpu &c);
bool change(ps2::Cpu &c);
bool refresh(ps2::Cpu &c);
std::uint32_t text(ps2::Cpu &c, std::uint32_t id);

}  // namespace native::ghost

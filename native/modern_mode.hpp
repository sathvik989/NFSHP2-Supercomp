// H46 (MODERN_MODE_PLAN.md): Modern mode. NFS_MODE=modern turns it on; NFS_TUNING=<file> tunes the game's own tables.
// Off (Original mode) unless switched on.
#pragma once

#include <string>

#include "ps2/cpu.hpp"

namespace native::modern_mode {

bool on();

// switch the mode while the game runs (for the in-game selector, planned): called at a safe point (the next race's load);
// back to Original restores every tuned number to the game's own value
void set_modern(bool modern);

// The tuning file's values written over the game's own tables (tyres per car type and axle, friction per surface), once
// a tick from the ServiceResourceLoading hook: each value is the game's original times the file's multiplier, so it never
// compounds and 1.0 (or no line) leaves the original exactly as it was
void apply_tuning();

// The handling modes in Modern mode: classic (the game's classic driving style) and debug (the extreme style plus the
// tuning file, for the player's car type). switch_handling toggles them through the same replay event the pause menu
// uses, from the tick hook (D-pad down)
bool debug_handling();
void switch_handling(ps2::Cpu &c);

// H50: the handling as the menus show it: 0 classic, 1 extreme, 2 debug; set_handling changes the game's style through its
// replay event (when it changes) and the debug flag; set_debug_handling only the flag (car select: the game sets the style
// from its own HandlingMode when the race starts)
int handling();
void set_handling(ps2::Cpu &c, int mode);
void set_debug_handling(bool debug);

// NFS_DEBUG_HANDLING=1 (Modern mode): Debug handling on at each race's start (headless runs), from the tick hook
void auto_debug_handling(ps2::Cpu &c, bool in_race);

// a tuning file's sim.<name> value while Debug handling is on (Modern mode), else 0 (native/sim_handling.cpp); the player's
// car's own <car>.sim.<name> line wins over the plain one
float sim_value(const char *name);
// the same, `fallback` when the file has no such line
float sim_value_or(const char *name, float fallback);
// the player's car type as the tuning file names it ("corvette", "car70"), empty outside a race
std::string player_car_key();
// its index in the car types' array (-1 outside a race)
int player_car_index();

}  // namespace native::modern_mode

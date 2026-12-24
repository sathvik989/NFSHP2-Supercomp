// H45 (DEBUG_MODE.md): the debug / stress mode built on the beta's own debug code. Off unless switched on.
#pragma once

#include "ps2/cpu.hpp"

namespace native::debug_mode {

// NFS_DEBUG_RACE: the quick race's settings written into the game's SkipFE globals, once, right after LoadConfig set them
// (called from the SetScreenBuffers hook: eInitEngine runs it after LoadConfig and before main reads SkipFE)
void apply_race_settings();

// NFS_DEBUG=1: the number keys' commands (effects on keys 5-9), run once a tick from the ServiceResourceLoading hook
// (the end of the tick's game work), through the game's own functions
void service_tick(ps2::Cpu &c);

}  // namespace native::debug_mode

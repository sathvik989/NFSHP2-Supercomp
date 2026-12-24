// The flight recorder's phase (ps2/flight.hpp; the lead 2026-12-14: "we will use the flight recorder throughout the game,
// not just the 3d ingame stuff"): where in the game a slow frame was, from the game's own GameFlowState
// (CurrentGameFlowState, beta 0x003275AC; GameFlowState in debuginfo/types.h). Read only.

#include "game/game.hpp"

#include "ps2/flight.hpp"
#include "ps2/memory.hpp"

#include <cstdint>

namespace native::flight_phase {
namespace {

const char *read() {
    switch (static_cast<std::int32_t>(ps2::ld32(game::CurrentGameFlowState))) {
        case 0: return "boot";
        case 1: return "loading the menus";
        case 2: return "leaving the menus";
        case 3: return "menus";
        case 4: case 5: return "loading a race";
        case 6: return "race";
        case 7: case 8: return "leaving a race";
        default: return "game";
    }
}

const bool registered = (ps2::flight::set_phase_reader(read), true);

}  // namespace
}  // namespace native::flight_phase

#pragma once
// LAN play, the host's options in the game's own race setup screen (lan_setup.cpp)
#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::lan_setup {
// chained from the hooks that are there already: RaceSetupBaseClass::BuildMenu (becop_roles.cpp), MaybeChangeOpponentGrid / RefreshOpponentGrid
// (race_choices.cpp), GetTranslatedString (handling_menu.cpp). true / non-zero: ours, handled
void build_menu(ps2::Cpu &c);
bool change(ps2::Cpu &c);
bool refresh(ps2::Cpu &c);
bool refresh_max(ps2::Cpu &c);
std::uint32_t text(ps2::Cpu &c, std::uint32_t id);
bool setup_event(ps2::Cpu &c);
}  // namespace native::lan_setup

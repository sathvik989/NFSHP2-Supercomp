#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>

// (H109 phase 6) Three / Four Players in the game's own player count (players_menu.cpp)
namespace native::players_menu {

// the players the front end chose: 3 / 4, 0 for one or two (the game's own), -1 before any choice (NFS_PLAYERS then)
int chosen();
// (LAN play's page, lan_menu.cpp: the same count chosen there) n players: 3 / 4 kept as the choice, 1 / 2 = the game's own
void choose(int n);

// GetTranslatedString: our words ("Three Player" / "Four Player"), 0 for any other id
std::uint32_t text(ps2::Cpu &c, std::uint32_t id);

}  // namespace native::players_menu

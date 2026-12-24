// (H164, the lead 2026-12-22: "The game has player names for controllers in the settings. We didnt implement a naming option for 3 and 4 so
// its time to do that now") Players 3 / 4's names, entered on the game's own Player Names screen (player_names.cpp). The names themselves are
// asked through native::players::name_of (players.hpp).
#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::player_names {

// FlailerMenu::FlailerMenu's hook (track_editor_menu.cpp's handler calls it, Modern): the Player Names screen is being built - its fifth row
// ("Players 3 and 4") put in before the game's constructor looks for its items, the screen on its first page
void menu_ctor(ps2::Cpu &c);

// GetTranslatedString (handling_menu.cpp): our words on that screen (the fifth row, "Player 3" / "Player 4", the line under the menu), 0 for
// any other id
std::uint32_t text(ps2::Cpu &c, std::uint32_t id);

}  // namespace native::player_names

// Photo mode and the debug free cam (H119, the lead 2026-11-26; photo_mode.cpp). Modern mode only.
#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::photo_mode {

// once a tick (port/render_window.cpp, after the track editor's): photo mode (the pause menu's PHOTO MODE, or F3) and the
// debug free cam (F10)
void tick(ps2::Cpu &c);
bool active();  // photo mode on (the pause panels L1 / L2 stay shut)

// FlailerMenu::FlailerMenu's hook (track_editor_menu.cpp's handler asks first): the pause menu's PHOTO MODE item in, the
// game's constructor run, the item moved to its place in the menu's order. True: done (the game's constructor ran here)
bool menu_ctor(ps2::Cpu &c);
// PauseMenu::MenuCallback's hook (players.cpp's handler asks first): PHOTO MODE picked -> photo mode at the next tick.
// Only looks: the game's callback runs as before (an item it does not know: nothing)
void pause_callback(ps2::Cpu &c);
// the item's text object (CopyFlailerText's hook: the menu's zoom copies all of our words, as the main menu's items)
std::uint32_t item_text();

}  // namespace native::photo_mode

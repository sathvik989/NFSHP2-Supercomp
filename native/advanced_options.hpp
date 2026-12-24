#pragma once

// A row's advanced options (SETTINGS_MENU_PLAN.md "Advanced = THE GAME'S POPUP BOX", the lead 2026-12-19: "the same as the
// Save/Load screen"): Square on an Options row that has them opens the game's own Memory Card panel ("Phils Load Save") with
// that row's lines in it. One table (advanced_options.cpp kPages): a page = the parent screen, its row, the title and up to
// three lines "<name> <value>". Front end only; nothing reaches the race.

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::advanced {

// a parent screen's HandleEvent hook calls this first with its screen hash: Square (MENUITEM_SQUARE) on a row with advanced
// options opens them (true: handled, the game's code is not run); every call also gives the screen's Help panel its Square line
bool parent_event(ps2::Cpu &c, std::uint32_t screen_hash);

// LoadSaveWrapper::HandleEvent (save_file.cpp's hook calls it first): -1 the panel is the game's own (Save / Load / Autosave);
// 0 ours, the game's code runs (ticks, highlights); 1 ours and handled
int panel_event(ps2::Cpu &c);

std::uint32_t text(ps2::Cpu &c, std::uint32_t id);  // GetTranslatedString's answer for our language ids, else 0

}  // namespace native::advanced

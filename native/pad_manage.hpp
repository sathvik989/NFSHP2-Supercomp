#pragma once

// The Controller page's "Manage" row (Player 1: Key/Pad or Keyboard): pad_manage.cpp.

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::pad_manage {

// FlailerMenu::FlailerMenu's entry (track_editor_menu.cpp's hook): on the Controller page, our row into the screen
void menu_ctor(ps2::Cpu &c);

// GetTranslatedString's answer for the row's words (their language ids), else 0
std::uint32_t text(std::uint32_t id);

}

#pragma once

// The game's own Graphics menu (H155, SETTINGS_MENU_PLAN.md; the lead, 2026-12-15: "we will use the game style menu").

#include <cstdint>
#include <string>

namespace native::settings_menu {

// GetTranslatedString's answer for one of our text ids (handling_menu.cpp asks), else 0
std::uint32_t text(std::uint32_t id);
// Ray Tracing in the Graphics page: the card can do it; the row stands on On (live at once only when the game was started with it)
bool ray_tracing_possible();
bool ray_tracing_set();
// the Graphics page's Unlock All row (settings.ini NFS_UNLOCK_EVERYTHING): every event, car and track open, as the development build
bool everything_unlocked();
// a line of settings.ini set and the file written (another menu's setting: pad_manage.cpp's PS2_PAD_MANAGE)
void set_value(const char *key, const std::string &value);
// the value of a line (settings.ini, else the switch of that name), "" when nothing sets it (language.cpp)
std::string value(const char *key);

}

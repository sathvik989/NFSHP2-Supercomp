// H83: the car select's Customize screen (customize.cpp).
#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>
#include <string>

namespace native::customize {

inline constexpr std::uint32_t kRimsText = 0x7F0D0301u;  // our language id: "Select Rims"
inline constexpr std::uint32_t kRimsHelpText = 0x7F0D0302u;  // our language id: the car select Help panel's "(L1) Select Rims"

std::uint32_t text(std::uint32_t id);  // GetTranslatedString's answer for our ids (0: not ours)
// CarSelector::ScreenCallback (handling_menu.cpp's hook, first): true when the message was ours (the game's not run)
bool car_selector(ps2::Cpu &c);
bool active(std::uint32_t selector);       // a maker / rim list is up on this CarSelector
void draw(ps2::Cpu &c, std::uint32_t selector);  // after the game's UpdateThumbnails (new_cars.cpp's hook)
const std::string *chosen_rim(std::int32_t car_type);  // the rim chosen for a car type ("" stock), nullptr: none chosen

// (the lead 2026-12-24) the Select Car screen's Help panel with a line for Rims (L1); every frame the car select is up
void help();

}  // namespace native::customize

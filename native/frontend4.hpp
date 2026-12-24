#pragma once

// H109 phase 6: players 3 and 4 choose their cars in the front end (frontend4.cpp).

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::frontend4 {

// player 2 + k (k 0 / 1) has a car selector on the 4-way car select now (its view, views4.hpp kFirstView + k, is drawn)
bool selector_on(int k);
// player 3 + k's (k 0 / 1) FrontendPlayerInfo (its chosen cars by game mode +0x674, its settings +0x644), 0 until the 4-way car select made them
std::uint32_t player_info(int k);
// the car select's screen copies (players 3 / 4's screens and popups) freed: the front end unloaded (hud4.cpp)
void release_copies(ps2::Cpu &c);
// FlailerScreenList::SummonPopup's hook (handling_menu.cpp), first: players 3 / 4's car select popups onto their own screens
void summon_popup(ps2::Cpu &c);
// the game's CarSelector function fn(this = a0) called nested (ra kept): a player 3 / 4 selector's laid out as player 1 / 2's
// (UpdateSwatches / UpdateThumbnails: new_cars.cpp's hooks)
void call_laid_out(ps2::Cpu &c, std::uint32_t fn);
// the CarSelector is a player 3 / 4 one (its functions to be called through call_laid_out)
bool laid_out_as_other(std::uint32_t selector);

}  // namespace native::frontend4

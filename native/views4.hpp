#pragma once

// H109 phase 4 (SPLIT_SCREEN_PLAN.md): players 3 and 4's views in the game's own frame (views4.cpp).

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::views4 {

inline constexpr int kFirstView = 10;  // player n's view: kFirstView + n - 2 (n = 2, 3)

// players 3 / 4's views and cameras made (once; players.cpp after it makes a player, and eGetView)
void make_views(ps2::Cpu &c);
// GrandSceneryCullInfo::DoCulling's hook (port/scenery.cpp), before the culling: our views' cull infos appended
void before_culling(ps2::Cpu &c, std::uint32_t grand);
// player 2 + k's view while it is drawn this frame (3-4 players racing), else 0 (compose.cpp's fog)
std::uint32_t fog_view(int k);

// LAN play, own views (views4.cpp own_views): the render target of the player this machine does not show (1 / 2), -1: none. Any thread
int hidden_target();
// the same for 2 - 4 players: a bit per render target of the players this machine does not show (0: none). Any thread
std::uint32_t hidden_mask();
// player k's eView (0 / 1 the game's eViews[1 / 2], 2 / 3 ours)
std::uint32_t player_view(int k);

}  // namespace native::views4

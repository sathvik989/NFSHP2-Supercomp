// LAN play, the lobby's cars (the lead, 2026-12-22: "that car will be representative of players who have joined ... 1/4th size of the highlighted car
// ... in a neat 4x2 ... two pages, they will keep changing every two seconds, no animation just swap"): every player's car drawn on the lobby's
// screen the way the Championship event screen draws its reward car - the game's own FrontEndRenderingCar on view 1, loaded by TheCarLoader, under a
// StillCameraMover. Modern mode.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ps2 {
struct Cpu;
}

namespace native::lan_lobby_cars {

struct Car {
    int type = 0, skin = 0;
    std::string name;
    bool ready = false;
};
// every tick of the lobby's screen: the cars to show now (made, loaded and placed; the ones gone taken away)
void show(ps2::Cpu &c, const std::vector<Car> &cars);
// RenderFrontEndCar (gt3_body.cpp's hook), before the game draws the car whose Position is at `position`: one of the lobby's cars gets
// the reflection aimed at ITSELF (the game aims hack_man_matrix at the first front-end car only: right for one reward car)
void aim_reflection(ps2::Cpu &c, std::uint32_t position);
// the screen is left: everything taken away
void close(ps2::Cpu &c);
// every frame (lan_menu.cpp's): cars not shown any more (the screen went without its leaving message) are taken away
void frame(ps2::Cpu &c);

}  // namespace native::lan_lobby_cars

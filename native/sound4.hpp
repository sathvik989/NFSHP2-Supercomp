#pragma once

#include <cstdint>

namespace native::sound4 {

// player n's camera (Player::ViewID -> its view's pCamera; views 10 / 11 for players 3 / 4), 0 when it has none
std::uint32_t player_camera(int n);

}  // namespace native::sound4

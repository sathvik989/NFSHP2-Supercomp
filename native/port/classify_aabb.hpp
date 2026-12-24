#pragma once

// ClassifyAABB without the CPU (port/classify_aabb.cpp): for code that classifies boxes off the game thread (H14).

#include "ps2/cpu.hpp"

#include <cstdint>

namespace native::port {

// 2 all inside, 1 partly, 0 all outside one plane; `cycles`: what the game's ClassifyAABB costs for this result
std::uint32_t classify_aabb_pure(const ps2::Reg128 &min, const ps2::Reg128 &max, const ps2::Reg128 *rows, int &cycles);

}

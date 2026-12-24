#pragma once

#include "gpu_renderer.hpp"

#include <cstdint>

namespace native::position_zero {

// (2026-12-22) a 0 for the race position's big digits (they have 1..9 only: "10th" showed as "1th"), made from the
// speedometer's 0 in their look; Modern mode only. EE thread, every frame (once made, a check).
void install();
// compose.cpp, a quad of the big digits' texture whose T lies past the texture's bottom (T >= Q): the 0's page; null: none
TextureRef page(std::uint32_t texture_info);

}  // namespace native::position_zero

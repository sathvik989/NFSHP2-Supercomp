#pragma once

// The memory card screen's "Merry Christmas!" line on 25 December (christmas.cpp).

#include <cstdint>

namespace native::christmas {

// a text chunk about to be drawn (hud_layout.cpp's RenderFlailerText hook)
void text_drawn(std::uint32_t chunk);

}

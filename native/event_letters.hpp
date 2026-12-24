#pragma once

#include "gpu_renderer.hpp"

#include <cstdint>

namespace native::event_letters {

// (H104) letters for the championship trees' event boxes (FONT_EVENTNUMBERS has the digits only): "S" for S1 now, "A".."E"
// (the car classes) ready. Made from the menus' FONT_IMPACTNORMAL at the digits' size and look; Modern mode only.

inline constexpr std::uint32_t kEventNumbersFont = 0xFC357093u;  // bStringHash("FONT_EVENTNUMBERS"): the font and its texture

// EE thread: the letters' glyphs in FONT_EVENTNUMBERS' glyph table (made once per loaded font; again after the front end
// loads its fonts again). False: the fonts are not loaded.
bool install();
// compose.cpp, a quad of FONT_EVENTNUMBERS' texture whose T lies past the texture's bottom (T >= Q: the letters' page,
// where their glyphs point): the letters' texture (its rows from T - Q); null: none made
TextureRef page(std::uint32_t texture_info);

}  // namespace native::event_letters

// A PS2 memory card image read from outside the emulation (H161): the game's save taken out of the card file a player already has, once (save_file.cpp).
// scripts/ps2_saves.py reads the same images and the single-save formats for the import page.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace native::ps2_card {

// the biggest file in the card's folder `folder` (BASLUS-20362HP2) with exactly `size` bytes; nothing: not a formatted card, or no such save
std::optional<std::vector<std::uint8_t>> file_of_size(const std::vector<std::uint8_t> &image, const std::string &folder, std::size_t size);

}  // namespace native::ps2_card

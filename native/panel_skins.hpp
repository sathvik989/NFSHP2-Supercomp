// H120 (the lead 2026-11-26: "upscale these textures and make them look like a nice line?", "apply it to all cars"): the
// cars' skins with sharp panel lines in Modern mode. scripts/panel_cache.py draws every car skin (<CAR>_SKIN<n>, SKIN<n>B) of
// the disc at 4x from its car's panel map (scripts/panel_lines.py) into export/panel_cache/<build>/; the renderer's texture
// upload (gpu_renderer.cpp build_texture) asks here and uploads the 4x picture (with mip levels) in place of the game's.
// A skin is swapped only when its texture name hash AND the hash of its decoded texels are the cache's (a skin the game
// changed in RAM keeps its own picture). Release only; NFS_PANEL_LINES=0 off; NFS_PANEL_CACHE=<dir> the cache's folder.
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "texture_decode.hpp"

namespace native::panel_skins {

struct Swap {
    int scale = 4;                                 // the picture's size over the game's (both padded to the GS size)
    std::vector<int> width, height;                // per mip level, level 0 = image.width * scale
    std::vector<std::vector<std::uint8_t>> sharp;  // RGBA8 per level: the skin with its lines redrawn
    std::vector<std::vector<std::uint8_t>> normal;  // RGBA8 per level: the grooves' tangent-space normal (RGB), the gap (A); empty: none (the texture pack's)
};
using SwapRef = std::shared_ptr<const Swap>;

// the game's decoded skin (padded to the GS size as prepare_texture leaves it): its swap, or none. Any thread.
SwapRef find(const DecodedTexture &image);

}

#pragma once

// Decodes a game TextureInfo (as it sits in guest RAM after LoaderTexturePack / AssignTextureData) into RGBA8.
// Same rules as scripts/nfs_textures.py: PSMT4/PSMT8 with PSMCT32 palettes (CSM1 order), PSMCT32; images flagged
// Is32BitSwizzelled are unswizzled through the GS PSMCT32 -> PSMT8/PSMT4 address tables.

#include "guest_types.hpp"

#include <cstdint>
#include <vector>

namespace native {

struct DecodedTexture {
    std::uint32_t name_hash = 0;
    int width = 0, height = 0;
    std::vector<std::uint8_t> rgba;  // width * height * 4, alpha 0..255 (GS 0x80 = 255)
};

// False when the format is not handled; out is left empty then.
bool decode_texture(guest::TextureInfo info, DecodedTexture &out);

}

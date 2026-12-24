#pragma once

#include "object_id.hpp"

// eSolid strip data (the VIF stream each eStripEntry points at, as LoaderSolidList fixed it up in guest RAM) decoded
// into triangle lists. Same rules as scripts/nfs_models.py: layout from eStripDataE accessors, strip restarts (GS ADC)
// from the VU1 microcode's random-register trick.

#include "guest_types.hpp"

#include <cstdint>
#include <vector>

namespace native {

struct Vertex {
    float x, y, z;
    float s, t;
    std::uint8_t r, g, b, a;   // prelit colour, RGBA5551 expanded (16/31 = neutral)
    std::int8_t nx, ny, nz, pad;
    float q = 1.0f;            // ePoly quads: the GS Q of a perspective STQ (1 for everything else)
    // skinned solids (eAnimation): the low bytes of the position floats, as DoBlendingOnStrip reads them: bone A |
    // bone B << 8 | weight << 16 (kShader vs skins only draws with a bone palette)
    // (H157) bit 31: not a skin but the baked colour in 10 bits a channel (r, g, b from bit 0; 1023 = r's 255) - a skin uses 24 bits
    std::uint32_t bones = 0;
};

struct StripMesh {
    std::uint32_t texture_info = 0;  // guest TextureInfo* of the strip's first texture (0 = untextured)
    std::uint32_t texture_hash = 0;
    int entry = 0;                   // index in the solid's eStripEntry table
    std::vector<Vertex> vertices;
    std::vector<std::uint16_t> indices;  // triangle list
    // (gt3_body.cpp front_part, 2026-12-14) whether the strip's vertices lie ahead of the model's middle: -1 not asked yet.
    // Summed over every vertex at each ask before (0.3 ms a frame of the 16-car pack's car drawing); game thread only
    mutable std::int8_t front = -1;
};

struct SolidMesh {
    std::uint32_t solid = 0, name_hash = 0;
    std::uint32_t snow_key = 0;  // (car_snow.hpp) one of our cars' bodies: whose painted snow it wears (0: by name_hash)
    std::vector<StripMesh> strips;
    std::size_t triangles = 0;
    float bmin[3] = {0, 0, 0}, bmax[3] = {0, 0, 0};  // (H142) model-space bounds of the vertices (decode_solid; 0: not known)
    int max_bone = -1;  // the highest bone index a vertex uses (for a skinned draw, its palette has max_bone + 1 matrices)
    // the render thread's GPU copy once it has one (gpu_renderer.cpp mesh(): a pointer instead of a hash lookup per draw,
    // H26 #2); read and written on the render thread only, gone with the copy (evicted only when it holds the last reference)
    mutable const void *gpu = nullptr;
    ObjectId oid;  // (object_id.hpp) what caches key it by - never its address
};

// (H142) bmin / bmax from the strips' vertices (decode_solid; the Rust decoder's copy: gpu_renderer.cpp fill)
void set_bounds(SolidMesh &mesh);

// Decodes every strip of the eSolid at guest address solid.
SolidMesh decode_solid(guest::eSolid solid);

}

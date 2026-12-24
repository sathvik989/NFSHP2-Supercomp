// The wheel tracks of Parklands' side roads in the snow, laid along the way cars drive (the lead, 2026-12-16: "it is a road that we use in parkland curve"):
// scripts/snow_roads.py finds each side road's middle line, led into the main roads at its ends (track_editor/stitched/SNOW_ROADS.bin); the pieces it lists get
// their road texture again along that line when they are decoded - nothing per frame. Drawing only.
#pragma once

#include "solid_geometry.hpp"

#include <cstdint>

namespace native::snow_roads {

// a solid (by its name hash) with such pieces, in the snow
bool has(std::uint32_t name_hash);
// its strip (eStripEntry index) is one
bool laid(std::uint32_t name_hash, int strip);
// prepare_mesh, after decode_solid: those strips cut to 1.6 m and their s / t set from the line (s 0..1 across its 8 m, held at the edge beyond: deep snow)
void apply(SolidMesh &mesh);

}  // namespace native::snow_roads

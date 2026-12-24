#pragma once
// (H157) the colour bake: a route's models in colours worked out on the PC (scripts/bake/, COLOR_BAKE_SPEC.md). Drawing only.
#include <cstdint>

namespace native { struct SolidMesh; }

namespace native::color_bake {

// NFS_BAKE_DIR=<folder of lightings> and Modern mode: the chosen one's route<N>.bake.bin knows this model (false: EA's colours stay)
bool has(std::uint32_t name_hash);
// the pack's tint and the lead's corrections over the model's prelit colours (a strip whose point count differs keeps EA's)
void apply(SolidMesh &mesh);

// Select (the lead, 2026-12-16: "pressing select will swap"): the baked colours / EA's, live. A change of it is a change of every baked mesh
// (prepare_mesh compares generation())
void toggle();
std::uint32_t generation();
// the game thread, once a frame: the track's tuning/bake/route<N>.txt (which lighting, its corrections) read again when saved
void tick();

}  // namespace native::color_bake

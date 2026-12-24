#pragma once

// Gran Turismo 4's afterfire in Modern mode (the lead, 2026-12-20: "just implement the GT4 system, use the exhaust positions from the boost exhaust
// location data", "with car class, so the E and D dont get it. Its only C,B and A"): as a gear change ends at over 90 % throttle, by a chance, a flame at
// every exhaust pipe (0.1 - 0.2 s), its glow on the road and GT4's backfire. Drawing and sound only: the game's state is read, never written.
// GT4's files: exports/backfire/afterfire.bin (scripts/gt4_afterfire.py); without them nothing happens. NFS_BACKFIRE=0: off.

#include "gpu_renderer.hpp"

#include <array>
#include <cstdint>
#include <vector>

namespace native::backfire {

bool burning(std::uint32_t car);  // a flame of this car's shows now
void frame();  // once a displayed frame (render_hooks.cpp), the game thread

// what shows now, a draw each: triangles as quads (the last point twice) in the car's own frame
struct Shown {
    std::uint32_t key = 0;             // the car's matrix address: stable from tick to tick
    std::array<float, 16> matrix{};    // the car's frame -> the world (rows)
    TextureRef texture;                // additive (ALPHA 0x48)
    std::vector<GpuDraw::PolyVertex> points;
};
bool showing();
const std::vector<Shown> &shown();
std::uint32_t order_texture();  // the TextureInfo of the game's own flame (the nitro's FIREA_CS): its place in the drawing order; 0: none, nothing shows

}  // namespace native::backfire

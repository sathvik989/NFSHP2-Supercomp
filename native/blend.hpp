#pragma once

// Blending inputs (H17, PRESENTER_DESIGN.md "Blending between ticks"): each native model draw's transforms at a moment
// between the previous tick and this one, for the replay (H16) to draw tick N at alpha in [0, 1].
//
// A model draw (compose.cpp build_job) carries a BlendInfo (GpuDraw::blend_info): this tick's local_to_world, the
// view's world -> view / screen / clip and the bone palette, as the hook snapshotted them (the queued draw's
// local_screen / local_clip / bones were made from exactly these), and, once the tick's scene snapshot pairs the
// instance with the previous tick's (scene_snapshot.cpp, H9), the same of the previous tick. Unpaired, cut or new
// instances, screen-space draws (HUD, 2D polys, particle packets) and draws without a BlendInfo stay as queued.
//
//   NFS_BLEND_CHECK=1    every built model draw: blended_transforms(draw, 1) compared byte for byte with the queued
//                        local_screen / local_clip / bones; mismatches counted, one line per second (must be 0)
//   NFS_BLEND_CHECK=0.5  per second, the largest screen move a half blend makes (model origin, GS pixels) per kind,
//                        next to the full tick's move at that instance (sanity: about half)
// Either value switches the scene snapshot on (the pairs come from it).

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace native {

struct GpuDraw;

struct BlendInfo {
    using Mat = std::array<float, 16>;
    // this tick (written at the hook, before the draws are built)
    Mat matrix{}, world_view{}, world_screen{}, world_clip{};
    bool packs = false;  // local_clip = local_to_world x world_clip (else local_screen)
    // H22: a particle packet (vertices already in GS screen space): no matrices of its own; its quads are moved as the
    // particles they draw move on screen (particle_screens); blended_transforms leaves it as queued
    bool screen_quads = false;
    // the tick's particles (both effect systems), each: world position this tick, then the previous tick's (the same
    // when new); shared by the tick's packets
    std::shared_ptr<const std::vector<std::array<float, 6>>> particles;
    // H22: world polys whose vertices the game makes anew each tick in the world (ePoly: car shadows): the same ePoly's
    // vertices in the previous tick (by its address), in d.poly's order; empty: as queued
    std::vector<std::array<float, 3>> prev_vertices;
    // for logs (the alpha-0 placement check): what the draw is
    enum Kind : std::uint8_t { kModel, kPoly3D, kStrip, kParticles };
    Kind kind = kModel;
    std::uint32_t owner = 0, caller = 0;  // eSolid (models) / ePoly / 0, and the hook's return address
    std::uint64_t frame = 0;  // (RAY_TRACING_PLAN.md R0) the game frame it was drawn in (models): a tick's instances
    std::vector<std::array<float, 16>> bones;
    // the previous tick (written when the tick's snapshot is published; read only after `ready`)
    std::atomic<bool> ready{false};
    bool paired = false;  // false: new, cut or unpaired: blending leaves the draw as queued
    std::uint64_t id = 0;
    Mat prev_matrix{}, prev_world_view{}, prev_world_screen{}, prev_world_clip{};
    std::vector<std::array<float, 16>> prev_bones;
};

struct BlendedTransforms {
    std::array<float, 16> local_screen{}, local_clip{};
    std::vector<std::array<float, 16>> bones;
};

namespace blend {

// A rigid transform (rows 0-2 the basis, row 3 the translation) between a (t = 0) and b (t = 1): scale and translation
// linearly, the rotation by slerp; t >= 1 gives b's bytes, t <= 0 a's. (H141: the cars shown between simulation steps.)
std::array<float, 16> rigid_blend(const std::array<float, 16> &a, const std::array<float, 16> &b, float t);

// The draw's transforms at alpha (0 the previous tick, 1 this one). False: the draw has nothing to blend (no
// BlendInfo, not paired yet, cut): use it as queued. At alpha 1 the result is byte-identical to the queued data.
bool blended_transforms(const GpuDraw &draw, float alpha, BlendedTransforms &out);
// The same from a queued draw's BlendInfo (the tick replay keeps it, not the GpuDraw).
bool blended_transforms(const BlendInfo &info, bool skinned, float alpha, BlendedTransforms &out);
// H22, screen-space quads (BlendInfo::screen_quads): each of the tick's particles on screen at the tick (x, y: through
// this tick's world -> screen) and at alpha (its position blended between the two ticks, through the blended camera):
// {x, y, x at alpha, y at alpha}; NaN for one behind the camera. False: leave the packet as queued.
bool particle_screens(const BlendInfo &info, float alpha, std::vector<std::array<float, 4>> &out);

// compose.cpp: each model draw as it is built (NFS_BLEND_CHECK=1); scene_snapshot.cpp: each paired instance at publish
// (NFS_BLEND_CHECK=0.5); render_hooks.cpp: the per-second line
void check_built(const GpuDraw &draw);
void check_paired(const BlendInfo &info, bool skinned);
void frame();
float check_alpha();  // NFS_BLEND_CHECK's value, 0 when off

}

}

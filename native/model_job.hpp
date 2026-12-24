#pragma once

// A model's native draws as the model hooks capture them (compose.cpp queue_model), shared with the scene snapshot
// (scene_snapshot.hpp).

#include "blend.hpp"
#include "gpu_renderer.hpp"

#include <array>
#include <memory>
#include <cstdint>
#include <mutex>
#include <vector>

namespace native {

using Mat = std::array<float, 16>;  // bMatrix4, rows (row-vector convention: translation in 12, 13, 14)

// a x b (rows), out of line (compose.cpp): the one product the draws' local_screen / local_clip are made with, so the
// blending code (blend.cpp) recomputes them byte for byte
Mat mat_mul(const Mat &a, const Mat &b);

// A model's native draws, built off the game thread. The hook (game thread) decides everything the game sees and
// everything that reads guest RAM: which strips are drawn, their groups and markers, the alpha sort keys, the meshes
// and textures (a cache miss decodes guest RAM, valid only now), and a snapshot of the rest (frame memory is reused
// next frame: matrices, light context, bone palette, the matrix packs' VUClipScreen, the light material qwords).
// build_job makes the GpuDraws from the snapshot alone: on the builder thread, or on the render thread at the job's
// first marker when the builder has not got to it yet (std::call_once: whoever comes first). Owned by shared_ptr:
// g_jobs holds one per marker until the GS reaches it, the builder's queue one until it is built, the scene
// snapshots (scene_snapshot.hpp) one for the ticks they keep. Everything but `built` / `draws` is written at the hook
// and read-only after; `draws` belongs to the builder and the render thread (each marker's moved out there).
struct ModelJob {
    struct Strip {
        bool drawn = false;          // eModel::RenderStrips draws it (in a group or alpha-sorted): its shade is set
        std::uint8_t pack = 0;       // its clip -> screen: the render target's pack TextureInfo.BiasLevel picks
        std::int16_t material = -1;  // in materials; -1: no lighting flags
        std::int16_t group = -1;     // in groups; -1: alpha-sorted or not drawn
        std::uint32_t flags = 0;     // VU1 flags
        TextureRef texture;          // in its group's draw or its own sorted draw
        // (gt3_body.cpp) an alpha-sorted strip drawing another part (a GT3 window): its alpha sort key from this point (model
        // space) instead of the solid's strip's AABB centre
        bool own_sort_point = false;
        float sort_point[3] = {};
        // (gt3_body.cpp) a strip of its own past the solid's (a GT3 window piece beyond the NFS glass strips): drawn alpha-sorted
        // like the solid's strip `sorted_like` (its TextureInfo's blending and list), at its own sort point; -1: not one
        int sorted_like = -1;
        // (M-101 C2, CAR_RENDERER_DESIGN.md) a GT car's part replayed as GT draws it: its pass (0 base: colour and
        // reflectivity, 1 colour only, 2 alpha only, 3 reflection layer; -1: not one) and GS state (gt4_to_gtcar.py: bit 0
        // alpha test, 1 no depth writes, 2 destination alpha test, 3 no alpha test). build_job draws a group's GT parts in
        // their order, a draw per run of one pass, then puts the frame alpha back
        std::int8_t gt_pass = -1;
        std::uint8_t gt_state = 0;
    };
    // One native draw per texture: eModel::Render puts each strip in its texture's list and the GS draws the lists
    // one after another, so the marker goes in that list and the strips are drawn exactly where the GS would draw
    // them. Drawing order matters for coincident surfaces (GEQUAL: the later wins a tie), e.g. a car roof edge and the
    // cabin lining strip under it, which are in different textures' lists.
    struct Group {
        int order;
        bool blend;
        std::uint32_t marker;  // the TextureInfo whose list gets the marker
        bool writes_z = false;
        bool env = false;      // a strip has an env map pass (VU1 flag 0x100)
    };
    struct Sorted {
        int strip;
        bool blend, writes_z;
    };
    std::uint32_t solid = 0;
    std::uint32_t caller = 0;     // the model hook's return address (H128's inventory: NFS_SNAP_INVENTORY)
    std::uint32_t highlight = 0;  // the track editor's tint for its draws (GpuDraw::highlight)
    // (RAY_TRACING_PLAN.md R2) a track section's shadow overlay (SHD_SECTION..: the game's baked world shadows, dark layers
    // laid on the ground): not drawn while ray-traced world shadows stand in for them (GpuDraw::world_shadow)
    bool world_shadow = false;
    // (RAY_TRACING_PLAN.md 36 D) the sky and the horizon's backdrop (SKYDOME*, TRN_BACKGROUND*): drawn as the vanilla raster
    // draws them, never through the traced pass (GpuDraw::backdrop)
    bool backdrop = false;
    // the solid's own strips are not drawn (gt3_body.cpp: car 67's 911 Turbo parts replaced or hidden): the alpha-sorted
    // strips' textures, set after the swap, stay null
    bool own_strips_hidden = false;
    MeshRef mesh;
    Mat matrix{}, world_screen{}, world_clip{};
    Mat world_view{};                  // the view's world -> view (H17: the camera's pose for blending)
    std::shared_ptr<BlendInfo> blend;  // H17: what blending needs, shared by the job's draws (GpuDraw::blend_info)
    bool packs = false;  // the render target has matrix packs; without, local_clip = local_screen and identity clip -> screen
    std::array<std::array<float, 8>, 3> clip_screen{};  // packs 0, 1, 2
    std::uint8_t sorted_pack = 0;                       // the alpha lists' pack
    std::array<float, 72> light{};
    std::vector<std::array<float, 16>> bones;
    std::array<float, 4> env_map{};
    std::array<float, 2> env_size{};
    std::vector<Strip> strips;  // per eStripEntry
    std::vector<std::array<std::uint32_t, 16>> materials;
    std::vector<Group> groups;
    std::vector<Sorted> sorted;  // the ones whose marker was attached
    std::once_flag built;
    std::vector<std::vector<GpuDraw>> draws;  // per marker: the groups', then the sorted strips'
};

}

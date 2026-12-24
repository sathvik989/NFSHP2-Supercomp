// Draw distance for scenery (signs, trees, buildings, track-side objects): NFS_DRAW_DISTANCE=<factor> (default 1, as
// the PS2; Modern mode 3, the lead 2026-11-22: "we are not on a PS2 anymore" - signs and tree LODs popped in). The game picks each scenery object's level of detail, and whether it is drawn at all, from its size on
// screen: Radius * H / distance against the object's SceneryInfo::FarClipSize thresholds, culled below 2
// (ScenerySectionHeader::DrawAScenery). H comes from the view (eView::H), copied into each SceneryCullInfo every
// frame right before GrandSceneryCullInfo::CullView. Scaling the copy by the factor makes every object appear, and
// switch to its finer levels, that many times farther away. The view itself, the camera and the far plane are
// untouched, so this is rendering only (scripts/gameplay_check.sh with the factor set).

#include "game/game.hpp"
#include "gpu_renderer.hpp"
#include "modern_mode.hpp"
#include "guest_types.hpp"

#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <bit>
#include <cstdint>
#include <cstdlib>

namespace native::port {

namespace {

constexpr std::uint32_t kCullInfoView = 0x80, kCullInfoH = 0xC0;  // SceneryCullInfo::pView, ::H
constexpr std::uint32_t kViewH = 0x08;                             // eView::H
constexpr int kA1 = 5;

// GrandSceneryCullInfo::CullView(GrandSceneryCullInfo *this, SceneryCullInfo *scenery_cull_info)  0x00150760
bool cull_view(ps2::Cpu &c) {
    static const float asked = [] {
        const char *v = std::getenv("NFS_DRAW_DISTANCE");
        const float f = v ? static_cast<float>(std::atof(v)) : 0.0f;
        return f > 0.0f ? f : 0.0f;
    }();
    // (the lead 2026-11-22: "do ray tracing with normal draw distance" - Modern's x 3 was only while RT was off. The lead
    // 2026-12-15: "just do 3x" - x 3 with RT too: the distance also wakes track-side objects for collisions, so a distance
    // that followed RT made RT on / off race differently (NATIVE_RENDER_COUPLING.md; the night drive at RT on, the drawing
    // thread +2.8 ms avg, +5.6 ms at the 0.1 % low for it)
    const float factor = asked > 0.0f ? asked : native::modern_mode::on() ? 3.0f : 1.0f;
    if (factor == 1.0f) return false;
    const std::uint32_t info = c.r[kA1].w[0];
    const std::uint32_t view = guest::rd<std::uint32_t>(info + kCullInfoView);
    if (!view) return false;
    // from the view each time (not the copy times the factor): CullView may see the same info more than once a frame
    const float h = std::bit_cast<float>(guest::rd<std::uint32_t>(view + kViewH)) * factor;
    ps2::st32(info + kCullInfoH, std::bit_cast<std::uint32_t>(h));
    return false;  // the game's own CullView runs, with the scaled H
}

}

}

NFS_NATIVE(game::GrandSceneryCullInfo_CullView_hook, "GrandSceneryCullInfo::CullView", native::port::cull_view);

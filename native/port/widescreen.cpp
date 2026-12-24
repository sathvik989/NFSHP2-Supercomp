// 16:9 picture: --widescreen (or NFS_WIDESCREEN=1). The game has no widescreen mode of its own: its projection takes
// the X / Y aspect factors from four constants (NTSCAspectRatio3dx / 3dy for the 3D view, 2dx / 2dy for 2D polys
// with ApplyAspectRatio), copied into the render targets by SetScreenBuffers. Scaling both X factors by 3/4 draws a
// wider view into the same 4:3 frame (anamorphic, as PS2 widescreen modes do), and the window shows it at 16:9
// (the runtime's present viewport follows g_options.widescreen). The HUD keeps its shape and sits in the middle 4:3.
// Culling has its own width: CreateViewMatricies builds view_to_clip from ScissorW * ClipVolumeScaleX (0.5, exactly
// the 4:3 picture), so ClipVolumeScaleX gets the inverse 4/3, or scenery pops at the 4:3 edges.
// Wider pictures (NFS_ASPECT=21:9 / 32:9 / <width / height>, the lead 2026-11-24: ultrawide testing): the same with the
// factor (4/3) / aspect (wide_factor) and the runtime's present at that aspect (g_options.aspect).
// Rendering only: the camera, the view and the far plane are untouched (scripts/gameplay_check.sh NFS_WIDESCREEN=1).

#include "port/widescreen.hpp"

#include "debug_mode.hpp"
#include "game/game.hpp"
#include "guest_types.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"

#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <bit>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace native::port {

namespace {

// (the lead 2026-12-23, after the PCSX2 widescreen patch) CreateViewMatricies takes the culling's width as the smaller of the
// screen's width x ClipVolumeScaleX and x 0.5 (a constant in its code: the 4:3 picture), so widening ClipVolumeScaleX alone kept
// the hillsides right of a 4:3 picture culled. Its toggle (native/toggles_release_manual.txt, 0x10E994) takes ClipVolumeScaleX for
// both while kWideCullFlag is set: in Modern mode with a wide picture. Rendering only (no game state reads the view's clip volume).
}  // namespace
void set_wide_cull() {
    namespace mm = native::modern_memory;
    ps2::st16(mm::kWideCullFlag, native::modern_mode::on() && ps2::g_options.widescreen ? mm::kWideCullMagic : 0u);
}
namespace {

constexpr std::uint32_t kNTSCAspectRatio3dx = game::NTSCAspectRatio3dx, kNTSCAspectRatio2dx = game::NTSCAspectRatio2dx;
constexpr std::uint32_t kPALAspectRatio3dx = game::PALAspectRatio3dx, kPALAspectRatio2dx = game::PALAspectRatio2dx;
constexpr std::uint32_t kClipVolumeScaleX = game::ClipVolumeScaleX;
// their values in the executable (NTSC / PAL 3dx 1.0, 2dx 0.8; ClipVolumeScaleX 0.5)
constexpr std::uint32_t kAspectX3d = 0x3F800000u, kAspectX2d = 0x3F4CCCCDu, kClipScaleX = 0x3F000000u;

// SetScreenBuffers(void)  0x00106320
bool set_screen_buffers(ps2::Cpu &) {
    // (H45: the first call comes from eInitEngine, after LoadConfig and before main reads SkipFE: the debug race's moment)
    debug_mode::apply_race_settings();
    static const bool asked = [] {
        const char *v = std::getenv("NFS_WIDESCREEN");
        if (v && *v == '1') ps2::g_options.widescreen = true;
        if (const char *a = std::getenv("NFS_ASPECT")) {
            float w = 0.0f, h = 0.0f;
            const float aspect = std::sscanf(a, "%f:%f", &w, &h) == 2 && h > 0.0f ? w / h : std::strtof(a, nullptr);
            if (aspect > 1.34f && aspect < 8.0f) {
                ps2::g_options.widescreen = true;
                // (16:9 asked this way stays the plain --widescreen: its exact 0.75)
                if (std::fabs(aspect - 16.0f / 9.0f) > 0.001f) ps2::g_options.aspect = aspect;
            } else if (aspect > 0.0f && aspect <= 1.34f)
                ps2::g_options.widescreen = false;
        }
        return true;
    }();
    set_wide_cull();
    if (!asked || !ps2::g_options.widescreen) return false;  // (read each time: set_aspect)
    const float f = wide_factor();
    // the constants are the game's own data: each is scaled only while it still holds the executable's value, however often
    // this runs, and also after loading a state saved with them scaled already (a host-side "done" would scale them twice)
    for (const auto [at, original] : {std::pair{kNTSCAspectRatio3dx, kAspectX3d}, std::pair{kNTSCAspectRatio2dx, kAspectX2d},
                                      std::pair{kPALAspectRatio3dx, kAspectX3d}, std::pair{kPALAspectRatio2dx, kAspectX2d}}) {
        if (guest::rd<std::uint32_t>(at) != original) continue;
        ps2::st32(at, std::bit_cast<std::uint32_t>(std::bit_cast<float>(original) * f));
    }
    if (guest::rd<std::uint32_t>(kClipVolumeScaleX) == kClipScaleX)
        ps2::st32(kClipVolumeScaleX, std::bit_cast<std::uint32_t>(std::bit_cast<float>(kClipScaleX) / f));
    return false;  // the game's own SetScreenBuffers runs, copying the scaled factors into the render targets
}

}  // namespace

void set_aspect(float aspect) {
    const bool wide = aspect > 1.34f;
    ps2::g_options.aspect = wide && std::fabs(aspect - 16.0f / 9.0f) > 0.001f ? aspect : 0.0f;
    ps2::g_options.widescreen = wide;
    const float f = wide_factor();
    const auto scaled = [](std::uint32_t original, float by) { return std::bit_cast<std::uint32_t>(std::bit_cast<float>(original) * by); };
    const std::uint32_t x3d = scaled(kAspectX3d, f), x2d = scaled(kAspectX2d, f);
    for (const std::uint32_t at : {kNTSCAspectRatio3dx, kPALAspectRatio3dx}) ps2::st32(at, x3d);
    for (const std::uint32_t at : {kNTSCAspectRatio2dx, kPALAspectRatio2dx}) ps2::st32(at, x2d);
    ps2::st32(kClipVolumeScaleX, scaled(kClipScaleX, 1.0f / f));
    set_wide_cull();
    // SetScreenBuffers' copies: the targets it gives the two X factors (the screen's, the mirror's, the players'; 7 and 8 .. 14, the
    // environment map's and the small ones, have their own)
    for (const std::uint32_t target : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 15u, 16u, 17u, 18u, 19u, 20u, 21u}) {
        const std::uint32_t t = game::RenderTargets + target * 176u;
        ps2::st32(t + 88u, x3d), ps2::st32(t + 96u, x2d);
    }
}

float wide_factor() {
    if (ps2::g_options.aspect > 0.0f) return (4.0f / 3.0f) / ps2::g_options.aspect;
    return ps2::g_options.widescreen ? 0.75f : 1.0f;
}

}

NFS_NATIVE(game::SetScreenBuffers_hook, "SetScreenBuffers", native::port::set_screen_buffers);

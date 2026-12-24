#pragma once

#include "ps2/cpu.hpp"

namespace native {

bool replace_enabled();  // NFS_NATIVE_REPLACE=1
// eModel::Render (0x0010E048) replacement: true when the model will be drawn natively at its GS marker, false to let
// the original PS2 code draw it.
bool replace_model_render(ps2::Cpu &c);
// eModel::RenderStrips (0x0010E120) with blending matrices (eAnimation's skinned models): drawn natively, skinned on
// the GPU; false (no blending matrices, NFS_NATIVE_SKIN=0, a fallback) for the original.
bool replace_render_strips(ps2::Cpu &c);
// True while replace_model_render runs the original eModel::Render for the model's alpha-sorted strips.
bool replace_in_original();
// why the last replace_* call returned false (NFS_GS_LEFTOVER_LOG); set to null before a call, null after it: by design
const char *&fallback_why();
// ePoly::Render (0x0010FE48) replacement: the quad drawn natively at its GS marker; false for the PS2 path.
bool replace_poly_render(ps2::Cpu &c);
// ePoly::Render3D (0x00110368) replacement, the same way.
bool replace_poly3d_render(ps2::Cpu &c);
// eAttachDirectData (0x00110768): particle packets (AcidEffectSystem) drawn natively; false passes the packet on.
bool replace_attach_direct(ps2::Cpu &c);
// CreateEnvMap (0x00118518): a cube face resampled into the sphere map natively.
bool replace_create_env_map(ps2::Cpu &c);
bool replace_create_back_env_map(ps2::Cpu &c);
// eAttachDownsampleSprite (0x001126B0): the front end's blend of one render target over another as a native quad.
bool replace_downsample_sprite(ps2::Cpu &c);
// eEndStrip (0x001109F8): immediate-mode strips drawn natively; sets v0.
bool replace_end_strip(ps2::Cpu &c);
// eAttachDepthIntoAlpha (0x00118E28): depth fog as native passes; sets v0 (0: the game's fog / DOF are skipped).
bool replace_depth_into_alpha(ps2::Cpu &c);
bool attaching_marker();  // H77: the model hook's marker AddData call is under way (render_hooks.cpp)
void cycle_fog();  // F6: native fog -> the game's own -> off
int fog_mode();     // its state: 0 native, 1 the game's own (NFS_NATIVE_FOG=0), 2 off, 3 native at half strength
// AttachDrawEnvironment (0x001083E0): the game's packet, with the render target clears as native passes.
bool replace_draw_environment(ps2::Cpu &c);
// AttachTestSet (0x001082B8): the game's GS register reset, without its two point kicks and marker register write.
bool replace_test_set(ps2::Cpu &c);

void light_log_frame_end();  // NFS_LIGHT_LOG (compose.cpp), called at eDisplayFrame
// (H132) The picture's tick: the game's frame counter as it stood at eDisplayFrame's entry, for everything the hooks stamp
// with "this frame" (a model's BlendInfo::frame = the ray tracing's instance list it belongs to, the GT cars' wheels placed
// in their body's frame). The live counter moves when a vsync falls inside eDisplayFrame: one picture's models then went
// to two lists (and which ones depends on how long the frame's code ran). NFS_RENDER_TICK=0: the live counter, as before.
// (H132 step 3a) GrandSceneryCullInfo::StuffScenery's entry: what its models share is read once a call
void scenery_call_begin();
void weather_anchor(ps2::Cpu &c, std::uint32_t view);  // (H142) the view's snow / rain hung at its StuffScenery (compose.cpp)
void begin_render_tick();
std::uint64_t render_tick();
void drop_marker(std::uint32_t marker);  // a marker the picture leaves out: its draws let go (render_list.cpp, LAN play's hidden view)
void models_frame_end();     // H71: the model jobs still held back handed to the builder, at eDisplayFrame
// (the game thread) the model draws queued from now on are see-through (50 %: every second pixel left out, gpu_renderer.cpp see_through) until switched
// off: a LAN player's car that is paused or gone (gt3_body.cpp car_render)
void set_draw_mark(std::uint32_t mark);  // 0 none; bit 30 every second pixel left out, bit 31 half way to the colour in bits 0 - 23 (gpu_renderer.cpp)

}

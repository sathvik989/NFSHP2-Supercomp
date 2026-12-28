#pragma once

#include "object_id.hpp"

// Phase 2b: the recorded eModel draws rendered with the GS backend's WebGPU device (ps2/gpu_access.hpp), the same
// projection as the software reference in native_frame.cpp: GS screen space from the view's WorldScreenMatrix,
// depth from the view depth between NearZ and FarZ.

#include "blend.hpp"
#include "solid_geometry.hpp"
#include "texture_decode.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace native {

// Decoded copies of guest data, made on the EE thread (prepare_*): with the GS on its own thread (windowed play) the
// game keeps running and streaming ahead of the GS, so the GS thread must never read guest RAM itself.
struct PreparedTexture {
    DecodedTexture image;
    std::uint32_t alpha = 0x44, fix = 0;  // TextureInfo.AlphaBits / AlphaFix (the GS ALPHA register)
    bool alpha_test = true;               // alpha is coverage (not a gloss map)
    bool linear = true;                   // bilinear filtering (TextureInfo.MMag)
    bool clamp_s = false, clamp_t = false;  // CLAMP WMS / WMT: clamped unless TextureInfo.TilableUV bit 0 / 1
    bool ok = false;
    bool ea_shadow = false;  // (H156) one of the track's shadow overlays, by the texture's own name (ea_shadow_name)
    bool gt = false;  // (H153, the memory log) a GT car's: kept from race to race, bounded by its own budget (gt3_body.cpp)
    mutable void *gpu_group = nullptr;  // its bind group once the render thread made it (texture_group: no lookup, H26 #2)
    mutable std::uint32_t used_tick = 0;  // (H170) when it was last drawn (vram's tick): its GPU copy goes first when the card is full
    mutable std::uint32_t normal_slot = 0;  // (H120) a sharp car skin's groove normal map: its RT bindless slot (0: none)
    mutable void *gpu_vanilla = nullptr;  // (H122) a swapped texture's original's bind group (Select: vanilla), beside gpu_group's 4x
    ObjectId oid;  // (object_id.hpp) what caches key it by - never its address
};
using TextureRef = std::shared_ptr<const PreparedTexture>;
void load_age_frame();  // (H153) the game thread, once a frame: the decoded textures and models the last load left unused go

// H26 #2 stage B: what compose_draw writes for a model draw that does not depend on the GS context at its marker, made
// on the builder thread (pack_draw, the Rust packer): DrawU without the context's fields, the parts (first index, index
// count, base vertex, eStripEntry) and their Part records (kPartSize, 112 bytes) without the batch's bone index
struct PackedDraw {
    std::array<float, 112> u{};
    std::vector<std::array<std::uint32_t, 4>> parts;
    std::vector<std::uint8_t> records;
    const void *mesh = nullptr;  // the SolidMesh it was packed from
};
using MeshRef = std::shared_ptr<const SolidMesh>;

// EE thread. Cached per guest object and decoded again when what identifies its data changes (track sections and
// texture packs stream in and out while driving).
// decoded_now: the caller reads the mesh's contents at once (max_bone); else a new mesh may be decoded on the upload
// thread (H23, NFS_UPLOAD_AHEAD), and the render thread waits for it (or decodes it itself) before drawing it.
MeshRef prepare_mesh(std::uint32_t solid, bool decoded_now = false);
// whether prepare_mesh / prepare_texture only queue the decode (the Rust crate or the upload thread), not decode here
bool assets_off_thread();
// The game rewrote the solid's strip data in place (car body damage: CallDamageVertexFunctionForEveryVertex moves
// vertices and darkens their colours): its mesh is decoded again at its next prepare_mesh. Any thread.
void mesh_data_changed(std::uint32_t solid);
std::uint32_t strip_st_hash(std::uint32_t solid);  // H77: the strips' ST scales (eSolid::FixStripSTs's writes), hashed
// (H119, the car tester) the cars' view, live: 0 the game's look, 1 texture only, 2 a UV checker (NFS_CAR_VIEW at the start)
void set_car_view(int view);
int car_view();
bool fast_mesh();                                    // H77: NFS_FAST_MESH (on): FixStripSTs's hook marks changes, draws do not hash
TextureRef prepare_texture(std::uint32_t texture_info);
// (the car select, 2026-12-15) the front end's env map texture (0x4ECC769C, the game's static texture for TBP 0x2800): the env
// passes that read TBP 0x2800 sample it instead of GS memory, which the native list never uploads into (game thread sets it)
void set_frontend_env_texture(TextureRef t);
// (H95) a mesh / texture made outside prepare_* (the GT bodies) handed to the upload thread now (NFS_UPLOAD_AHEAD); game thread
void upload_ahead(MeshRef mesh, TextureRef texture);
// A blank 1x1 texture carrying only a GS ALPHA register: for quads textured from GS memory (vram_texture), whose
// texels the shader reads there.
TextureRef prepare_blend_texture(std::uint32_t alpha, std::uint32_t fix);
// The texture with another GS ALPHA register (sun polys write their own after the texture's context).
TextureRef prepare_texture_with_alpha(std::uint32_t texture_info, std::uint32_t alpha, std::uint32_t fix);
// (M-102) the texture with its green and blue channels swapped (S1's event panel: the game's green "unlocked" panel in blue)
TextureRef prepare_texture_swap_gb(std::uint32_t texture_info);
// (H107) a car select tile's texture with its frame (the 2-texel border and its 1-texel shadow, in the texture's own frame
// colour: the first opaque texel of its middle row) recoloured to `rgb` (0xRRGGBB), its shading kept; cached per texture and colour
TextureRef prepare_texture_frame(std::uint32_t texture_info, std::uint32_t rgb);
// (H104) the same with red set from green (the green "unlocked" panel in yellow: (0, 80, 0) -> (80, 80, 0))
TextureRef prepare_texture_green_to_yellow(std::uint32_t texture_info);
// the texture with `share` of the way to another one of its size (the tail lamps' dim state)
TextureRef prepare_texture_mix(std::uint32_t texture_info, std::uint32_t other_info, float share);
// (H142) the texture with snow on it (weather.cpp cover: `surface` a native::weather::Surface)
TextureRef prepare_texture_snow(std::uint32_t texture_info, int surface);
// (H104) the texture's GS state (its blend, filtering, clamping) with an image of our own: the letters of S1's box
// (event_letters.cpp), drawn where the game's font texture would be; cached per TextureInfo and image
TextureRef prepare_texture_image(std::uint32_t texture_info, const std::shared_ptr<const DecodedTexture> &image);
// (cop_skins.cpp) a police car we made (car type `type`): its model car's skin texture with the made police skin's
// colours; the texture itself when it is not a skin of that car
TextureRef prepare_texture_police(std::uint32_t texture_info, std::int32_t type);
// its roof bar's picture k (cop_skins bar_picture) with the GS state of the texture texture_info (the car's skin)
TextureRef prepare_texture_police_bar(std::uint32_t texture_info, std::int32_t type, int k);

struct GpuDraw {
    std::uint32_t solid;
    // (M-101 C2) a GT car's pass (ModelJob::Strip::gt_pass; 4: the frame alpha put back to 1 after the car), -1 none;
    // gt_zwrite: its depth writes (the base and colour passes unless GT's DisableDepthMask)
    std::int8_t gt_pass = -1;
    bool gt_zwrite = true;
    std::array<float, 16> local_screen;  // local_to_world x WorldScreenMatrix, rows (row-vector convention)
    float near_w, far_w;                 // view NearZ / FarZ in WorldScreen w units
    MeshRef mesh;                     // compose_draw: the solid, decoded on the EE thread
    // Texture per eStripEntry as eModel::Render resolves it at draw time (the model's replacement textures applied);
    // null = strip not drawn.
    std::vector<TextureRef> strip_textures;
    bool blend = false;           // semi-transparent strips: drawn with their textures' GS ALPHA blend over the frame
    bool blend_writes_z = false;  // TextureInfo.bWriteZ of the blended strips
    // (2026-12-23, the lead: the mirror's rounded corners, natively) the rear-view mirror's mask (RVM_MASK, drawn into the mirror's
    // picture): its alpha becomes the picture's alpha - the shape the mirror is shown in (compose.cpp sets it, the draw writes alpha only)
    bool mirror_mask = false;
    // VU1 lighting (gpu_renderer.cpp kShader): the light context as uploaded to VU1 (18 qwords), per strip the light
    // material qwords and the strip's VU1 flags; the env map pass (env = true: the strips' env map pass instead of
    // their base pass) samples the sphere map in GS memory (block, width / 64, PSM; size).
    struct Shade {
        std::array<std::uint32_t, 16> material{};
        std::uint32_t flags = 0;
        // VU1 clip -> screen of the strip's matrix pack (TextureInfo.BiasLevel picks one of the render target's three:
        // they differ in their Z scale/offset, a per-texture depth bias): screen = clip * scale + clip.w * offset
        std::array<float, 8> clip_screen{1, 1, 1, 1, 0, 0, 0, 0};
    };
    std::array<float, 16> local_clip{};
    // ePoly::Render: screen-space quads instead of a solid (mesh null), 4 vertices each in triangle-strip order, x / y in
    // GS pixels (as the packet's XYZ / 16), z as the GS Z the packet carries, s / t, rgba (0x80 = 1.0)
    struct PolyVertex {
        float x, y, z, s, t;
        std::uint8_t r, g, b, a;
        float q = 1.0f;  // STQ's Q (the GS divides S / Q, T / Q per pixel)
    };
    std::vector<PolyVertex> poly;
    TextureRef poly_texture;
    bool poly_world = false;
    // blended quads that may share a blend-layer pass with the next ones (particles: each packet already composes all
    // its quads in one layer, tested with the last fragment's Z per pixel; consecutive packets do the same together)
    bool share_blend = false;
    std::uint32_t fx_caller = 0;  // (H126) a particle packet's eAttachDirectData caller (its ra): which effect drew it
    // quads textured from GS memory (a render target, e.g. the env map cube faces): block, width / 64, PSM, width,
    // height; used instead of poly_texture when vram_texture[3] > 0
    std::array<float, 5> vram_texture{};
    // depth fog over a view (eAttachDepthIntoAlpha + eAttachFog): no geometry, a pass over GS memory (merge shader fog)
    struct Fog {
        std::uint32_t frame[3];   // FBP in 256-byte blocks, FBW, PSM
        std::uint32_t zbuf[3];    // ZBP in 256-byte blocks, Z PSM, index shift
        std::uint32_t rect[4];    // x, y, width, height
        std::uint32_t blend[4];   // ALPHA A, B, C, D
        std::uint32_t fix;
        std::array<std::uint32_t, 256> palette;  // linear index order
    };
    bool is_fog = false;
    // (2026-12-13, the 16-car race's game thread) the fog pass's block is 1,084 bytes (its palette): it sat in EVERY draw - a
    // model draw was ~1.7 KB to clear, copy and move, some 1,000 times a tick. Now only a fog pass (or clear) has one
    std::shared_ptr<Fog> fog;
    // a render target clear (AttachDrawEnvironment's ClearZBufferData sprite): colour and Z over the sprite, with the
    // GS context at its marker (frame, Z buffer, scissor, offset, FBA); a pass over GS memory (merge shader fog, mode 1)
    struct Clear {
        std::uint32_t rgba, z;
        std::uint32_t x0, y0, x1, y1;  // the sprite's XYZ2 X / Y (12.4, before XYOFFSET)
    };
    bool is_clear = false;
    Clear clear{};  // ePoly::Render3D: x / y / z in model space, projected like a model (local_clip, shade[0])  // local_to_world x the render target's WorldClip (VU1 0x00C0), rows
    std::array<float, 72> light{};
    std::vector<Shade> shade;  // per eStripEntry
    bool env = false;
    std::array<float, 4> env_map{};  // block, width / 64, PSM, (samples per word: filled in by compose_draw)
    std::array<float, 2> env_size{};
    // eAnimation models (eModel::RenderStrips with blending matrices): the bone palette, bMatrix4 rows each; the
    // vertices are skinned in kShader vs as DoBlendingOnStrip / fBlendVertex do on the EE. Empty: a rigid model.
    std::vector<std::array<float, 16>> bones;
    // H17 (blend.hpp): a model draw's transforms of this tick and, once paired, the previous one's; null: not blended
    std::shared_ptr<const BlendInfo> blend_info;
    std::shared_ptr<const PackedDraw> packed;  // H26 #2 stage B (NFS_PACK_DRAWS)
    // the track editor (track_editor.cpp): 0, or bit 31 and a colour (RGB in bits 0-23; 0: yellow) the draw goes half way to
    std::uint32_t highlight = 0;
    bool world_shadow = false;  // (RAY_TRACING_PLAN.md R2: ModelJob::world_shadow)
    bool backdrop = false;      // (36 D: ModelJob::backdrop - the sky and the horizon's backdrop, never traced)
};

// H26 #2 stage B: packs a built model draw (the builder thread; NFS_PACK_DRAWS=1, its mesh decoded; else left as it is)
void pack_draw(GpuDraw &draw);

struct GpuTarget {
    int width = 512, height = 448;       // GS pixels
    float origin_x = 1792, origin_y = 1824;  // GS screen position of the target's top-left pixel
};

// GS registers of the draw context current at a marker (ps2/gs_marker.hpp).
struct ComposeContext {
    std::uint64_t frame, zbuf, test, scissor, xyoffset;
    std::uint64_t fba = 0;
};

bool gpu_available();
// Renders one draw natively and merges its colour and GS Z into the emulated GS memory with the context's frame/Z
// formats, Z test and masks. Runs on the GS thread at the draw's marker, after the GS draws batched before it.
bool compose_draw(const GpuDraw &draw, const ComposeContext &context);
// (RAY_TRACING_PLAN.md, NFS_RT=1) the game thread's model hook: every rigid model drawn in game frame `frame` (any view),
// its mesh, local-to-world matrix and light context (VU1's, model space) - the frame's TLAS instances
void rt_game_model(std::uint64_t frame, const MeshRef &mesh, const std::array<float, 16> &matrix, const std::array<float, 72> &light);
// (R3) the game thread's model hook: when `model` is a car body (in its CarRenderInfo), the car's lit lamp flares, into the
// world by its matrix - the frame's lights
// (H132) the frame's own values (the sun, the player's car) read from the game now: before a model of the frame is noted
// from another thread
void rt_game_frame(std::uint64_t frame);
void rt_game_lamps(std::uint64_t frame, std::uint32_t model, const std::array<float, 16> &matrix);
// (37) a street lamp's head at `head` (model space) of a model drawn at `matrix`, lit at night: a sodium light down
// an exhaust's flame as a light for this frame (backfire.cpp); false: ray tracing or its lamps are off
bool rt_flame_light(std::uint64_t frame, const std::array<float, 3> &at, const std::array<float, 3> &out_way, float behind, const std::array<float, 3> &colour, float reach);
void rt_street_lamp(std::uint64_t frame, const std::array<float, 3> &head, float height, const std::array<float, 16> &matrix);
// (NFS_RT=1, Select in Modern mode) the traced passes on / off live; the new state
bool rt_toggle_live();
bool rt_ea_set();  // (H156) EA's road shadows kept for the cars' shadow rays (NFS_RT_EA_SHADOWS=1, or the Graphics menu can turn them on)
// (H159) the texture with this name hash drawn half yellow wherever it is (0: none): the studio's crosshair; `pool` (kLitPool at the most): half
// blue, the one under the crosshair a lighter blue
constexpr std::size_t kLitPool = 64;
void light_texture(std::uint32_t hash, const std::uint32_t *pool = nullptr, std::size_t count = 0);
bool set_live(const char *key, bool on);  // (H155) the Graphics menu: a switch (its NFS_ name) changed now; false: from the next start
// ray tracing on and live now (NFS_RT, Select): draw_distance.cpp keeps the game's own distance then
bool rt_traced_live();
// the cars' traced reflections on now (ray tracing live and NFS_RT_REFLECT's switch: the PS button in photo_mode.cpp)
bool rt_reflect_live();
// (photo mode's REFLECTIONS OFF | ON) the cars' reflections the game's own left of the picture's middle, traced right of it
void set_reflect_split(bool on);
// (RAY_TRACING_PLAN.md 36 D) the cars' traced shadows on (NFS_RT=1, live, NFS_RT_SHADOWS): the game's own car shadow kept
// only as the contact patch under each car (render_hooks.cpp car_shadow_setup)
bool rt_car_shadows_traced();
// H26 #2 (NFS_DRAW_KEEP=1): the owner of the draws compose_draw gets next (compose.cpp on_marker: the marker's draws in one
// holder); the batch keeps it until encoded, so the queued draws copy no mesh / texture / blend references of their own,
// and the holders are let go on a thread of their own, not the render thread. Null: as before.
void set_draw_owner(std::shared_ptr<const void> owner);
// (H128, phase 3 step 1) let these go on the reaper thread (H26 #2's), not the caller's: the render thread's marker records
void reap_holders(std::vector<std::shared_ptr<const void>> &&holders);
bool drawlist_enabled();  // (H129) NFS_DRAWLIST (on unless =0): the per-draw path without its per-draw waste
bool draw_keep_on();
// NFS_NATIVE_FPS: prints the passes recorded over the last `frames` frames, per frame.
void report_passes(int frames);
// (H131 R6) The game's render targets that a race draws into besides the picture's (the mirror, the env map's faces), from
// the game's own table (eRenderTarget RenderTargets[]: the game thread reads it, render_hooks.cpp): their surfaces and,
// with ray tracing, their pre-pass images are made when this is first said or changes - not in the race's first pictures
// (26 ms of image making in the first one, 9.5 ms in each of the next three). Each: colour block pointer, width / 64,
// colour PSM, height, Z block pointer, Z PSM. NFS_FIRST_USE=0: not made ahead.
void premake_targets(const std::uint32_t (*targets)[6], std::size_t count);
// Renders draws into an offscreen colour + depth image and reads the colour back (RGB, width*height*3).
bool gpu_render(const std::vector<GpuDraw> &draws, const GpuTarget &target, std::vector<std::uint8_t> &rgb);

}

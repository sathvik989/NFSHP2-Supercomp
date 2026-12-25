// Native renderer hooks for the NFSHP2 beta (see RENDERER_PLAN.md).
// Phase 0: pass-through hooks that observe calls and let the original PS2 path draw.

#include "lan_menu.hpp"
#include "lan_stream.hpp"
#include "ground_sun.hpp"
#include "port/coupling_probe.hpp"
#include "car_trace.hpp"
#include "menu_dump.hpp"
#include "menu_live.hpp"
#include "events.hpp"
#include "gt3_body.hpp"
#include "modern_mode.hpp"
#include "gt3_engine.hpp"
#include "backfire.hpp"
#include "carsound/engine.hpp"
#include "audio/native_audio.hpp"
#include "audio/surround.hpp"
#include "barriers.hpp"
#include "compose.hpp"
#include "render_list.hpp"
#include "render_order.hpp"
#include "hud_layout.hpp"
#include "blend.hpp"
#include "leftover.hpp"
#include "port/gameplay_oracle.hpp"
#include "port/input_lag.hpp"
#include "port/render_window.hpp"
#include "port/scenery.hpp"
#include "gpu_renderer.hpp"
#include "game/game.hpp"
#include "ghost.hpp"
#include "guest_types.hpp"
#include "ps2/generated.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"
#include "native_frame.hpp"

namespace native { void game_mode_changed(); }  // (H127, gpu_renderer.cpp)
#include "scene_snapshot.hpp"
#include "texture_decode.hpp"

#include <vector>
#include <bit>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>

namespace native::track_editor_menu {
void frame();  // (the track select's Locked panel)
}

namespace {

// A replacement call, with NFS_GS_LEFTOVER_LOG's count of what it left to the PS2 path (a reason set: a fallback)
bool replaced(ps2::Cpu &c, native::leftover::Hook hook, bool (*replace)(ps2::Cpu &)) {
    if (!native::replace_enabled()) return false;
    const std::uint32_t ra = c.r[31].w[0];
    native::fallback_why() = nullptr;
    if (replace(c)) return true;
    if (native::fallback_why()) native::leftover::fallback(hook, native::fallback_why(), ra);
    return false;
}

// EE o32/EABI argument registers.
constexpr int kA0 = 4, kA1 = 5, kA2 = 6, kA3 = 7;

unsigned long g_model_renders = 0;
std::set<std::string> g_seen_solids;

std::string solid_name(guest::eSolid s) {
    std::string name;
    for (int i = 0; i < 24; ++i) {
        const char ch = static_cast<char>(s.Name(i));
        if (!ch) break;
        name += ch;
    }
    return name;
}

// NFS_VIEW_LOG=<solid name>[:first frame] (H52, the open question): at each eModel::Render of that solid in three frames
// (default from 10210), in both modes (emulated: NFS_NATIVE_REPLACE=0) and without calling game code: the current view
// and target, flags, the solid's AABB classified against the view's WorldScreenClipMatrix x local_to_world (0 outside,
// as DetermineVisibleStrips' ClassifyAABB: |x|,|y|,|z| <= w of the corners, in plain floats) and the matrices' words, so
// an emulated and a native run can be diffed line by line.
void view_log(ps2::Cpu &c, guest::eSolid solid) {
    static const std::string want = [] { const char *v = std::getenv("NFS_VIEW_LOG"); return std::string(v ? v : ""); }();
    if (want.empty() || !solid) return;
    static const std::string name_part = want.substr(0, want.find(':'));
    static const unsigned long long first = want.find(':') == std::string::npos ? 10210ull : std::strtoull(want.c_str() + want.find(':') + 1, nullptr, 10);
    const unsigned long long now = ps2::frame_count();
    if (now < first || now >= first + 3 || solid_name(solid).find(name_part) == std::string::npos) return;
    const std::uint32_t view = ps2::ld32(game::CurrentStuffView), target = ps2::ld32(game::CurrentRenderTarget), matrix = c.r[kA1].w[0];
    const std::uint32_t wsc = view ? ps2::ld32(view + 0x50) : 0;
    float m[16] = {}, v[16] = {};
    for (int k = 0; k < 16; ++k) {
        const std::uint32_t a = ps2::ld32(matrix + 4u * static_cast<std::uint32_t>(k)), b = wsc ? ps2::ld32(wsc + 4u * static_cast<std::uint32_t>(k)) : 0;
        std::memcpy(&m[k], &a, 4), std::memcpy(&v[k], &b, 4);
    }
    float lsc[16];  // local_to_world x WorldScreenClip (rows)
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) lsc[i * 4 + j] = m[i * 4] * v[j] + m[i * 4 + 1] * v[4 + j] + m[i * 4 + 2] * v[8 + j] + m[i * 4 + 3] * v[12 + j];
    float lo[3], hi[3];
    for (int k = 0; k < 3; ++k) {  // eSolid AABBMin / AABBMax: bVector4 at +0x40 / +0x50
        const std::uint32_t a = ps2::ld32(solid.a + 0x40u + 4u * static_cast<std::uint32_t>(k)), b = ps2::ld32(solid.a + 0x50u + 4u * static_cast<std::uint32_t>(k));
        std::memcpy(&lo[k], &a, 4), std::memcpy(&hi[k], &b, 4);
    }
    int inside = 0, corners_out[6] = {};
    for (int n = 0; n < 8; ++n) {
        const float p[3] = {(n & 1) ? hi[0] : lo[0], (n & 2) ? hi[1] : lo[1], (n & 4) ? hi[2] : lo[2]};
        float h[4];
        for (int j = 0; j < 4; ++j) h[j] = p[0] * lsc[j] + p[1] * lsc[4 + j] + p[2] * lsc[8 + j] + lsc[12 + j];
        bool in = true;
        for (int k = 0; k < 3; ++k) {
            if (h[k] > h[3]) ++corners_out[k * 2], in = false;
            if (h[k] < -h[3]) ++corners_out[k * 2 + 1], in = false;
        }
        inside += in;
    }
    bool all_out = false;
    for (int k = 0; k < 6; ++k) all_out = all_out || corners_out[k] == 8;
    std::fprintf(stderr, "[view] frame %llu: %s flags %X view %08X id %u target %08X id %u FBP %X: AABB %s (%d corners in) | matrix t %.3f %.3f %.3f | WSC %08X r0 %.4f %.4f %.4f %.4f r3 %.3f %.3f %.3f %.3f\n",
                 now, solid_name(solid).c_str(), c.r[kA3].w[0], view, view ? ps2::ld32(view) : 0, target, target ? ps2::ld32(target) : 0,
                 target ? ps2::ld32(target + 0x28) : 0, all_out ? "OUTSIDE" : "in view", inside, m[12], m[13], m[14], wsc, v[0], v[1], v[2], v[3], v[12], v[13],
                 v[14], v[15]);
}

// eModel::Render(eModel *this, bMatrix4 *local_to_world, eLightContext *light_context, uint32 flags)  0x0010E048
bool model_render(ps2::Cpu &c) {
    if (native::port::coupling_skip("models")) return c.r[2].sd[0] = 0, true;  // H132 experiment (port/coupling_probe.cpp)
    native::port::scenery_note_model_render(c);  // NFS_NATIVE_SCENERY=check: StuffScenery's calls
    if (native::replace_in_original()) return false;  // compose.cpp's call for the alpha-sorted strips
    const guest::eModel model{c.r[kA0].w[0]};
    const guest::eSolid solid = model.Solid();
    if (solid && g_seen_solids.size() < 40) {
        const std::string name = solid_name(solid);
        if (g_seen_solids.insert(name).second) {
            const guest::bMatrix4 m{c.r[kA1].w[0]};
            std::fprintf(stderr, "[native] eModel::Render %-24s strips %3d polys %5d pos (%.1f, %.1f, %.1f) light 0x%08X flags 0x%X\n",
                         name.c_str(), solid.NumStrips(), solid.NumPolys(), m.v3().x(), m.v3().y(), m.v3().z(),
                         c.r[kA2].w[0], c.r[kA3].w[0]);
        }
    }
    if (++g_model_renders % 100000 == 0) std::fprintf(stderr, "[native] eModel::Render calls: %lu\n", g_model_renders);
    native::record_model(c.r[kA0].w[0], c.r[kA1].w[0], c.r[kA2].w[0], c.r[kA3].w[0]);
    view_log(c, solid);  // NFS_VIEW_LOG (H52)
    if (replaced(c, native::leftover::kModel, native::replace_model_render)) return true;  // drawn natively at its GS marker
    return false;  // the translated PS2 code renders it
}

// eModel::RenderStrips(eModel *this, bMatrix4 *local_to_world, eLightContext *light_context, uint32 flags,
//                     bMatrix4 *blending_matrices)  0x0010E120: eAnimation::Render's skinned models (blending matrices in
// t0); eModel::Render's own call (no blending matrices) goes on to the original
bool render_strips(ps2::Cpu &c) {
    if (native::port::coupling_skip("models")) return c.r[2].sd[0] = 0, true;  // H132 experiment
    return replaced(c, native::leftover::kSkinned, native::replace_render_strips);
}

// ePoly::Render(ePoly *this, TextureInfo *texture_info, int use_previous_data)  0x0010FE48
// Phase 1 check: decode each texture the game draws polys with, dump it raw for comparison with the Python decoder.
std::set<std::uint32_t> g_dumped_textures;

bool poly_render(ps2::Cpu &c) {
    if (native::port::coupling_skip("polys")) return true;  // H132 experiment
    const guest::TextureInfo info{c.r[kA1].w[0]};
    static const char *const dir = std::getenv("NFS_TEXTURE_DUMP");  // (once: asked for every polygon, 0.4 ms a frame on Windows)
    if (dir && info && g_dumped_textures.size() < 200 && g_dumped_textures.insert(info.NameHash()).second) {
        native::DecodedTexture t;
        if (native::decode_texture(info, t)) {
            char path[512];
            std::snprintf(path, sizeof path, "%s/%08X_%dx%d.rgba", dir, t.name_hash, t.width, t.height);
            if (FILE *f = std::fopen(path, "wb")) {
                std::fwrite(t.rgba.data(), 1, t.rgba.size(), f);
                std::fclose(f);
            }
        }
    }
    if (replaced(c, native::leftover::kPoly, native::replace_poly_render)) return true;  // drawn natively at its GS marker
    return false;  // pass-through
}

// eDisplayFrame(void)  0x00112C60: the frame boundary
// ePoly::Render3D(ePoly *this, TextureInfo *texture_info, bMatrix4 *local_to_world, int render_wire_frame)  0x00110368
bool poly3d_render(ps2::Cpu &c) {
    if (native::port::coupling_skip("polys")) return true;  // H132 experiment
    return replaced(c, native::leftover::kPoly3D, native::replace_poly3d_render);  // false: the translated PS2 code draws it
}

// eAttachDirectData(TextureInfo *texture_info, float sort_z, void *data, uint16 qwsize)  0x00110768
bool attach_direct(ps2::Cpu &c) {
    if (native::port::coupling_skip("direct")) return true;  // H132 experiment
    return replaced(c, native::leftover::kAttachDirect, native::replace_attach_direct);  // false: the packet goes to the GS as it is
}

// CreateEnvMap(int envmap_face, eRenderTarget *source_target, eRenderTarget *dest_target)  0x00118518
bool create_env_map(ps2::Cpu &c) {
    return replaced(c, native::leftover::kEnvMap, native::replace_create_env_map);  // false: the translated PS2 code builds it
}

// CreateBackEnvMap(int envmap_face, eRenderTarget *source_target, eRenderTarget *dest_target)  0x00118860
bool create_back_env_map(ps2::Cpu &c) {
    return replaced(c, native::leftover::kEnvMap, native::replace_create_back_env_map);  // false: the translated PS2 code builds it
}

// eAttachDownsampleSprite(eDmaChain *, eRenderTarget *dest, eRenderTarget *src, int dx, int dy, int du, int dv, int blend_bits,
// int alpha)  0x001126B0 (H52: the front end's multisample blend of the second car pass)
bool downsample_sprite(ps2::Cpu &c) {
    return replaced(c, native::leftover::kDownsample, native::replace_downsample_sprite);  // false: the game's sprite packet
}

// eDmaDataList::AddData(eDmaDataList *this, uint16 type, void *data, uint16 qwsize, uint16 parameter)  0x001048C0
// NFS_ADDDATA_LOG=1 (debugging, Phase 6 inventory): logs each caller that adds raw GS / VU data (types 4 / 5) to the
// DMA data lists, once (scripts/emulated_draws.py shows what still reaches the emulated GS)
bool add_data(ps2::Cpu &c) {
    if (native::port::coupling_skip("adddata")) return true;  // H132 experiment
    static const bool on = std::getenv("NFS_ADDDATA_LOG") != nullptr;
    const std::uint32_t type = c.r[5].w[0] & 0xFFFF;
    // raw GS (4) / VU (5) data into a DMA list: not from a native hook. eAttachDirectData's own (0x00110768-0x00110878:
    // the native markers, and the packets its hook counts already) are left out
    const std::uint32_t ra = c.r[31].w[0];
    if ((type == 4 || type == 5) && native::leftover::on() && !(ra >= game::eAttachDirectData && ra < game::eAttachDirectData_End) &&
        !native::attaching_marker())  // (H77: the model hook's markers come straight here)
        native::leftover::fallback(native::leftover::kAddData, type == 4 ? "raw GS data" : "raw VU data", c.r[31].w[0]);
    if (!on) return false;
    if (type != 4 && type != 5) return false;
    static std::set<std::uint64_t> seen;
    const std::uint32_t data = c.r[6].w[0];
    const std::uint64_t key = (static_cast<std::uint64_t>(c.r[31].w[0]) << 8) | type;
    if (seen.insert(key).second && data)
        std::fprintf(stderr, "[adddata] frame %llu ra %08X type %u qw %u tag %016llX regs %016llX\n", static_cast<unsigned long long>(ps2::frame_count()),
                     c.r[31].w[0], type, c.r[7].w[0] & 0xFFFF, static_cast<unsigned long long>(guest::rd<std::uint64_t>(data)),
                     static_cast<unsigned long long>(guest::rd<std::uint64_t>(data + 8)));
    return false;
}

// eEndStrip(void)  0x001109F8
bool end_strip(ps2::Cpu &c) {
    if (native::port::coupling_skip("polys")) return true;  // H132 experiment
    return replaced(c, native::leftover::kEndStrip, native::replace_end_strip);  // false: the translated PS2 code queues it
}

// eAttachDepthIntoAlpha(eDmaChain *dma_chain, uint32 palette_base_vram_address)  0x00118E28
bool depth_into_alpha(ps2::Cpu &c) {
    return replaced(c, native::leftover::kFogDof, native::replace_depth_into_alpha);
}

// AttachDrawEnvironment(eDmaChain *dma_chain)  0x001083E0
bool draw_environment(ps2::Cpu &c) {
    return native::replace_enabled() && native::replace_draw_environment(c);
}

// AttachTestSet(eDmaChain *dma_chain)  0x001082B8
bool test_set(ps2::Cpu &c) {
    return native::replace_enabled() && native::replace_test_set(c);
}

// ExecuteRenderStageQueue(eRenderStageQueue*)  0x00111F08: the frame's render stages sent to the GS, at the end of
// eDisplayFrame (which draws the front end's menus first): the front end's rows of UI elements are placed just before
// (H51; at eDisplayFrame's start they were the last frame's, already drawn)
bool execute_render_stages(ps2::Cpu &c) {
    native::models_frame_end();  // H71: also the models eDisplayFrame drew itself (the front end's cars)
    native::hud_layout::frame_end();
    native::order::frame_end(c.r[kA0].w[0]);  // (H128) the picture's order and contexts from the finished chains
    native::list::frame_end();                // (H132) the natively built list against it (NFS_NATIVE_LIST=check)
    return false;
}

bool display_frame(ps2::Cpu &c) {
    native::ghost::before_picture(c);  // (a Free Run's ghost car: the lap recorded, the ghost put in its place)
    native::begin_render_tick();  // (H132) the picture's tick for what the hooks stamp
    native::list::frame_begin();  // (H132) the picture's native list
    native::barriers::frame(c);
    native::gt3_body::frame();    // car 67 at full detail at any distance
    native::carsound::frame();    // the port's own car sound (H109: players 3 / 4's engines)
    native::audio::frame();       // (native audio S2a) the game's sound regions -> the native engine's bank map
    native::audio::surround_frame();  // (native audio S5) the game's placement of its voices -> the surround panner
    native::backfire::frame();    // Gran Turismo 4's afterfire (Modern mode)
    native::gt3_engine::frame();  // car 67's engine: Gran Turismo 3's banks, by the car's rpm and throttle
    native::car_trace::teleport(c);   // NFS_TELEPORT: the player's car put at a place once (a test aid)
    native::car_trace::autodrive(c);  // NFS_AUTODRIVE=1: the player's car driven by the game's AI (H112)
    native::menu_dump::frame();
    native::menu_live::frame();
    native::track_editor_menu::frame();  // (the track select's Locked panel: Palm City Night without ray tracing)
    native::car_trace::frame();  // NFS_CAR_TRACE: the car against the collision under it (falls, resets)  // the roads past opened barriers given collision (Modern, NFS_OPEN_BARRIERS)
    native::models_frame_end();
    native::light_log_frame_end();
    native::end_frame();
    native::port::lan_frame(c);
    native::lan_stream::frame(c);  // a streamed network race: this device's car out, the others' in
    ps2::net_flush();  // (the picture's states go out together: fewer packets for a Wi-Fi link)
    native::lan_menu::frame(c);
    native::port::gameplay_frame();
    native::port::input_lag_frame();
    native::port::scenery_frame();
    native::leftover::frame();  // NFS_GS_LEFTOVER_LOG
    {  // (H127) the deferred GS-memory writes run when the game's mode changes (into the front end, a movie)
        static std::uint32_t flow = ~0u;
        const std::uint32_t now = ps2::ld32(game::CurrentGameFlowState);
        if (now != flow) flow = now, native::game_mode_changed();
    }
    native::blend::frame();     // NFS_BLEND_CHECK
    native::port::begin_render_window();
    native::scene::begin_tick();
    {  // (H131 R6) the mirror's and the env map's targets (RenderTargets[7 .. 13]) to the renderer when they are set or change
        static std::uint32_t said[7][6] = {};
        std::uint32_t now[7][6] = {};
        bool whole = true;
        for (std::uint32_t i = 0; i < 7; ++i) {
            const guest::eRenderTarget t{game::RenderTargets + (7 + i) * guest::eRenderTarget::kSize};
            const std::uint32_t w = static_cast<std::uint32_t>(t.FrameWidth()), h = static_cast<std::uint32_t>(t.FrameHeight());
            // (not by Active(): the game switches a face on in the frame it draws it - the table's addresses and sizes stand before)
            whole = whole && w >= 64 && w <= 1024 && h >= 16 && h <= 1024 && t.FrameAddress() > 0 && t.ZBufferAddress() > 0;
            now[i][0] = static_cast<std::uint32_t>(t.FrameAddress()) * 32u, now[i][1] = w / 64u, now[i][2] = static_cast<std::uint32_t>(t.FrameMode());
            now[i][3] = h, now[i][4] = static_cast<std::uint32_t>(t.ZBufferAddress()) * 32u, now[i][5] = static_cast<std::uint32_t>(t.ZBufferMode());
        }
        if (whole && std::memcmp(now, said, sizeof now) != 0) {
            std::memcpy(said, now, sizeof now);
            native::premake_targets(now, 7);
        }
    }
    // NFS_TARGETS_LOG=<frame>: the render targets at that frame (Phase 6 native render targets inventory)
    static const long targets_frame = [] { const char *v = std::getenv("NFS_TARGETS_LOG"); return v ? std::atol(v) : -1L; }();
    if (targets_frame >= 0 && static_cast<long>(ps2::frame_count()) == targets_frame)
        for (std::uint32_t i = 0; i < 22; ++i) {
            const guest::eRenderTarget t{game::RenderTargets + i * guest::eRenderTarget::kSize};
            std::string name;
            for (std::uint32_t n = guest::rd<std::uint32_t>(t.a + 4), k = 0; n && k < 32; ++k) {
                const char ch = static_cast<char>(guest::rd<std::uint8_t>(n + k));
                if (!ch) break;
                name += ch;
            }
            std::fprintf(stderr, "[target] %2u %-24s active %d frame %03X psm %02X %dx%d mask %08X z %03X zpsm %02X scissor %d,%d %dx%d clear %d\n",
                         i, name.c_str(), t.Active(), t.FrameAddress(), t.FrameMode(), t.FrameWidth(), t.FrameHeight(),
                         guest::rd<std::uint32_t>(t.a + 0x2C), t.ZBufferAddress(), t.ZBufferMode(), t.ScissorX(), t.ScissorY(),
                         t.ScissorW(), t.ScissorH(), guest::rd<std::int32_t>(t.a + 0x70));
        }
    static const bool fps = std::getenv("NFS_NATIVE_FPS") != nullptr;  // game frame rate, every 120 eDisplayFrame calls
    if (fps) {
        static auto last = std::chrono::steady_clock::now();
        static int frames = 0;
        if (++frames == 120) {
            const auto now = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(now - last).count() / frames;
            std::fprintf(stderr, "[fps] %.1f ms/frame (%.1f fps)\n", ms, 1000.0 / ms);
            native::report_passes(frames);
            last = now, frames = 0;
        }
    }
    if (native::port::coupling_skip("display")) return true;  // H124 experiment: eDisplayFrame left out in the race
    if (native::port::coupling_skip("lock30")) ps2::st32(game::LockTo30FPS, 0);  // H124 experiment: one vsync a loop, all the work kept
    return false;  // pass-through
}

// CallDamageVertexFunctionForEveryVertex(eModel *, BodyDamageModel *, fn) (0x00103FA0): car body damage (BodyDamageModel
// Init / CallDamageVertexFunction, from BodyDamage::ApplyDamage and RepairAllDamage) rewrites the model's strip data in
// place, positions and colours (the race gives each car instance its own copy, eDuplicateSolid). The decoded mesh is marked
// stale here, before the original runs; the next draw decodes it again (draws come after the damage in the frame).
}  // namespace
namespace native {
std::vector<std::uint32_t> &damage_seen() { static std::vector<std::uint32_t> v; return v; }  // (NFS_DAMAGE_TEST's dump)
}  // namespace native
namespace {
bool damage_vertices(ps2::Cpu &c) {
    const guest::eSolid solid = guest::eModel{c.r[kA0].w[0]}.Solid();
    if (!solid) return false;
    if (native::modern_mode::on())
        if (const std::string name = solid_name(solid); name.size() > 3 && (name.ends_with("_A") || (name[name.size() - 3] == '_' && name[name.size() - 2] == 'A'))) native::gt3_body::before_damage(solid.a);
    native::mesh_data_changed(solid.a);
    static const bool log = std::getenv("NFS_DAMAGE_LOG") != nullptr;  // NFS_DAMAGE_LOG=1: where damage is applied
    if (log) std::fprintf(stderr, "[damage] frame %llu: %s (%d strips) rewritten\n", static_cast<unsigned long long>(ps2::frame_count()),
                          solid_name(solid).c_str(), solid.NumStrips());
    native::damage_seen().push_back(solid.a);  // (NFS_DAMAGE_TEST's dump: the solids the damage rewrote)
    return false;  // the translated code applies the damage
}


// eSolid::FixStripSTs(eSolid*) (0x0010C550, eFixUpTables when textures are dirty, AttachReplacementTextureTable): rewrites
// the strips' STs for a texture's new size and records the scales in the strip entries (the only writer of those
// fields). H77 (NFS_FAST_MESH, on): the scales hashed before and after the game's own call; changed -> the decoded mesh
// is stale (prepare_mesh then no longer hashes every strip on every draw: ~1000 model draws a frame with 16 racers).
// (RAY_TRACING_PLAN.md 36 D, the lead 2026-11-22: "disable the dynamic shadow of the native game as we are drawing using ray
// tracing", then: keep a contact patch) sh_Setup(bVector3 *car_pos): the direction CarRenderInfo::Render casts a car's own
// shadow along (cs_lightV, cs_OneOverZ) from the track's SunInfo CarShadowPosition (+0x10). With the cars' shadows traced
// the light is put straight above the car for the one call (the real one put back after): the game's hull shadow falls
// onto the car's own footprint - its soft contact patch - and the cast part is the traced one. RT_SUN reads SunPosition,
// not this. NFS_RT_GAME_CAR_SHADOW=1: the game's cast shadow as before
bool car_shadow_setup(ps2::Cpu &c) {
    static bool reentry = false;
    if (reentry) return false;
    float raised[3];
    if (const std::uint32_t at = c.r[kA0].w[0]; at && native::ground_sun::on()) {
        const float p[3] = {std::bit_cast<float>(ps2::ld32(at)), std::bit_cast<float>(ps2::ld32(at + 4u)), std::bit_cast<float>(ps2::ld32(at + 8u))};
        native::ground_sun::car_at(p);
    }
    // (H157) not traced, but on a track with baked shadows: along the sun they were made with, so a car's shadow falls as the trees' do
    const bool traced = native::rt_car_shadows_traced(), baked = !traced && native::ground_sun::sun(raised);
    if (!traced && !baked) return false;
    const std::uint32_t info = ps2::ld32(game::SunInfo), car = c.r[kA0].w[0];
    if (!info || !car) return false;
    std::uint32_t was[3];
    for (std::uint32_t k = 0; k < 3; ++k) was[k] = ps2::ld32(info + 0x10u + 4u * k);
    ps2::st32(info + 0x10u, ps2::ld32(car));
    ps2::st32(info + 0x14u, ps2::ld32(car + 4u));
    ps2::st32(info + 0x18u, std::bit_cast<std::uint32_t>(std::bit_cast<float>(ps2::ld32(car + 8u)) + 1000.0f));
    if (baked)
        for (std::uint32_t k = 0; k < 3; ++k) ps2::st32(info + 0x10u + 4u * k, std::bit_cast<std::uint32_t>(raised[k]));
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, game::sh_Setup, 32);
        reentry = false;
    }
    c.r[31] = ra;
    for (std::uint32_t k = 0; k < 3; ++k) ps2::st32(info + 0x10u + 4u * k, was[k]);
    return true;
}

bool fix_strip_sts(ps2::Cpu &c) {
    static bool reentry = false;
    if (reentry || !native::fast_mesh()) return false;
    const std::uint32_t solid = c.r[kA0].w[0];
    if (!solid) return false;
    const std::uint32_t before = native::strip_st_hash(solid);
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        reentry = true;
        ps2::call(c, game::eSolid_FixStripSTs, 32);
        reentry = false;
    }
    c.r[31] = ra;
    if (native::strip_st_hash(solid) != before) native::mesh_data_changed(solid);
    return true;
}
}

NFS_NATIVE(game::eModel_Render_hook, "eModel::Render", model_render);
NFS_NATIVE(game::eSolid_FixStripSTs_hook, "eSolid::FixStripSTs", fix_strip_sts);
NFS_NATIVE(game::sh_Setup_hook, "sh_Setup", car_shadow_setup);
NFS_NATIVE(game::eModel_RenderStrips_hook, "eModel::RenderStrips", render_strips);
NFS_NATIVE(game::AttachDrawEnvironment_hook, "AttachDrawEnvironment", draw_environment);
NFS_NATIVE(game::AttachTestSet_hook, "AttachTestSet", test_set);
NFS_NATIVE(game::ePoly_Render_hook, "ePoly::Render", poly_render);
NFS_NATIVE(game::ePoly_Render3D_hook, "ePoly::Render3D", poly3d_render);
NFS_NATIVE(game::eAttachDirectData_hook, "eAttachDirectData", attach_direct);
NFS_NATIVE(game::CreateEnvMap_hook, "CreateEnvMap", create_env_map);
NFS_NATIVE(game::CreateBackEnvMap_hook, "CreateBackEnvMap", create_back_env_map);
NFS_NATIVE(game::eAttachDownsampleSprite_hook, "eAttachDownsampleSprite", downsample_sprite);
NFS_NATIVE(game::eDmaDataList_AddData_hook, "eDmaDataList::AddData", add_data);
NFS_NATIVE(game::eEndStrip_hook, "eEndStrip", end_strip);
NFS_NATIVE(game::eAttachDepthIntoAlpha_hook, "eAttachDepthIntoAlpha", depth_into_alpha);
NFS_NATIVE(game::eDisplayFrame_hook, "eDisplayFrame", display_frame);
NFS_NATIVE(game::ExecuteRenderStageQueue_hook, "ExecuteRenderStageQueue", execute_render_stages);
NFS_NATIVE(game::CallDamageVertexFunctionForEveryVertex_hook, "CallDamageVertexFunctionForEveryVertex", damage_vertices);

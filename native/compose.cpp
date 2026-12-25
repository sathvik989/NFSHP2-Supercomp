// Phase 2b: eModel::Render replaced by native drawing, composed into the emulated GS frame in GS command order.
// NFS_NATIVE_REPLACE=1 enables it (see RENDERER_PLAN.md).
//
// EE side (eModel::Render hook): the draw is recorded, and a two-quadword GIF packet writing the draw's id to GS
// register 0x7F (the GS NOP register) is appended with the game's own eAttachDirectData. That puts the marker in the
// per-texture, per-render-target list the model's strips would have gone to. GS side (ps2/gs_marker.hpp): when the
// emulated GS reaches the marker, the draw is rendered natively and merged into GS memory with the context's
// frame/Z formats, Z test and masks (gpu_renderer.cpp compose_draw).

#include "release_build.hpp"
#include "ground_sun.hpp"
#include "new_tracks.hpp"
#include "snow_roads.hpp"
#include "backfire.hpp"
#include "weather.hpp"
#include "night.hpp"
#include "modern_mode.hpp"
#include "compose.hpp"
#include "render_list.hpp"
#include "render_order.hpp"
#include "barriers.hpp"
#include "track_editor.hpp"
#include "cop_skins.hpp"
#include "gt3_body.hpp"
#include "events.hpp"
#include "event_letters.hpp"
#include "position_zero.hpp"
#include "hud_layout.hpp"
#include "hud4.hpp"
#include "players.hpp"
#include "views4.hpp"
#include "new_cars.hpp"

#include "gpu_renderer.hpp"
#include "game/game.hpp"
#include "guest_types.hpp"
#include "model_job.hpp"
#include "scene_snapshot.hpp"

#include "ps2/flight.hpp"
#include "ps2/generated.hpp"
#include "ps2/system.hpp"
#include "ps2/gs_marker.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#if defined(__aarch64__)
#include <immintrin.h>  // (runtime/include/arm)
#else
#include <x86intrin.h>
#endif
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern "C" void nfs_r_scene_post(void (*job)(void *), void *context);  // native/rust/render scene.rs: the scene workers (H132)

namespace native {

namespace {

constexpr std::uint32_t kCurrentStuffView = game::CurrentStuffView;   // eView *CurrentStuffView
constexpr std::uint32_t kCurrentBufferPos = game::CurrentBufferPos;   // uint8 *CurrentBufferPos (per-frame allocator)
constexpr std::uint32_t kCurrentBufferEnd = game::CurrentBufferEnd;   // uint8 *CurrentBufferEnd
constexpr std::uint32_t kAddData = game::eDmaDataList_AddData;  // eDmaDataList::AddData(this, uint16 type, void *data, uint16 qwsize, uint16 parameter)
constexpr std::uint32_t kAttachDirectData = game::eAttachDirectData;   // eAttachDirectData(TextureInfo *, float sort_z, void *data, uint16 qwsize)
constexpr std::uint32_t kModelRender = game::eModel_Render;     // eModel::Render(eModel *, bMatrix4 *, eLightContext *, uint32 flags)
constexpr std::uint32_t kGsNop = 0x7F;
constexpr std::uint32_t kAttachDrawEnvironment = game::AttachDrawEnvironment;  // AttachDrawEnvironment(eDmaChain *)
constexpr std::uint32_t kAttachTestSet = game::AttachTestSet;          // AttachTestSet(eDmaChain *)
constexpr std::uint32_t kEnableEnvMap = game::EnableEnvMap;         // int EnableEnvMap
constexpr std::uint32_t kInGameFlag = game::InGameFlag;           // int InGameFlag (light materials: ig vs fe data)
constexpr std::uint32_t kDefaultLightMaterial = game::DefaultLightMaterial; // eLightMaterial *DefaultLightMaterial
constexpr std::uint32_t kRenderTargets = game::RenderTargets;        // eRenderTarget RenderTargets[]
constexpr std::uint32_t kEnvMapTarget = 0xE;
constexpr std::uint32_t kCarSelectEnvMap = 0x2800;  // the front end's env map texture (TBP; AttachMicroCode's TEX0_2 there)
constexpr std::uint32_t kCurrentRenderTarget = game::CurrentRenderTarget;   // eRenderTarget *CurrentRenderTarget
constexpr std::uint32_t kCurrentGameFlowState = game::CurrentGameFlowState;  // GAMEFLOW_STATE CurrentGameFlowState
constexpr std::uint32_t kFlailerLayerToZ = game::FlailerLayerToZConversionTable;       // float FlailerLayerToZConversionTable[]
constexpr std::uint32_t kReflectionSamples = game::ReflectionSamples;     // ReflectionSamples[face][7][7], 0x1C each
constexpr std::uint32_t kBackReflectionSamples = game::BackReflectionSamples; // BackReflectionSamples[face][7][7] (the back view's 4)
constexpr std::uint32_t kEViews = game::eViews;                // eView eViews[10], 0x80 each
constexpr std::uint32_t kFogPalette = game::FogPalette;            // uint32 FogPalette[3][256] (CSM1 order), per view slot - 1
constexpr std::uint32_t kFogModeInfos = game::FogModeInfos;          // FogModeInfo FogModeInfos[4], 0x20 each: ALPHA A B C D, FIX
constexpr std::uint32_t kCreateFogPalette = game::CreateFogPalette;      // CreateFogPalette(eView *, uint32 *palette)
constexpr std::uint32_t kDmaChainAdd = game::eDmaChain_Add;           // eDmaChain::Add(eDmaChain *, void *start, void *end)
constexpr std::uint32_t kMainDraw0Context = game::MainDraw0Context;      // eRenderTarget *MainDraw0Context
constexpr std::uint32_t kEnableDepthIntoAlpha = game::EnableDepthIntoAlpha, kDrawFog = game::DrawFog, kFogMode1 = game::FogMode1, kFogMode2 = game::FogMode2;
constexpr std::uint32_t kDrawDepthOfField = game::DrawDepthOfField, kDepthOfField = game::DepthOfField;
constexpr std::uint32_t kRenderTargetTextureInfos = game::RenderTargetTextureInfos;  // TextureInfo RenderTargetTextureInfos[target ID]
constexpr std::uint32_t kNumRenderTargets = 22;  // RenderTargets[] / RenderTargetTextureInfos[]
constexpr std::uint32_t kDetermineVisibleStrips = game::eModel_DetermineVisibleStrips;
constexpr std::uint32_t kSetupRigidAnimation = game::eModel_SetupRigidAnimation;   // bMatrix4 *eModel::SetupRigidAnimation(bMatrix4 *)
constexpr std::uint32_t kSetupVertexAnimation = game::eModel_SetupVertexAnimation;  // eModel::SetupVertexAnimation(): picks the flip-book solid  // eModel::DetermineVisibleStrips(bMatrix4 const *, int, int)
constexpr std::uint32_t kVisibleDataArray = game::VisibleDataArray;        // VisibleData[] {void *Data; uint16 State, Count}                 // the sphere map CreateEnvMap draws (FBP 0x180, 256x256 CT16)


std::mutex g_mutex;
std::unordered_map<std::uint32_t, std::vector<GpuDraw>> g_pending;  // by marker id, until the GS reaches the marker
std::uint32_t g_next_id = 1;
// the ids go into the game's display lists (GS register 0x7F writes in frame memory): not in the machine state, so they
// start again at every save and load (H20b: else the run that saved and the one that loaded write other ids, and the
// replay checkpoints part when that memory is hashed); markers still on their way keep their ids (no clash: they are
// numbered far higher)
const bool g_ids_at_state = (ps2::on_state([](bool) {
                                 std::lock_guard lock(g_mutex);
                                 g_next_id = 1;
                             }),
                             true);
unsigned long g_replaced = 0, g_fallbacks = 0, g_composed = 0, g_unknown = 0;

struct ModelJobRef {  // (a model job's marker: the job and the index of the marker's draws in it)
    std::shared_ptr<ModelJob> job;
    std::uint32_t index = 0;
};

// (H128, NATIVE_ENGINE_PLAN.md "Phase 3" step 1) The tick's marker table: every marker's record - a model job's or its own
// draws - in a ring by id, each slot behind its own tiny lock (the game thread writes a slot, the render thread takes it,
// the HUD layout may move a queued one: never the same slot at once in the common case, so no wait), instead of g_pending /
// the job ring under g_mutex, which the game thread held ~1,200 times a tick while the render thread looked markers up.
// The render thread no longer frees what a marker held: the records it took go to the reaper thread (H26 #2's) in
// batches. A slot still holding another, unconsumed id (a marker the game never sent, ids restarted at a save / load)
// sends the new one to the old maps (the overflow, under g_mutex). NFS_SNAPSHOT=0: the old path (g_pending + the job ring).
namespace snapshot {
bool on() {
    static const bool v = [] { const char *e = std::getenv("NFS_SNAPSHOT"); return !(e && *e == '0'); }();
    return v;
}
struct Slot {
    std::atomic<bool> busy{false};
    std::uint32_t id = 0;  // 0: free
    std::uint32_t tick = 0;  // the game tick it was filled at (stale: see claim)
    bool model = false;
    // (the lead 2026-12-10: the speedometer jumped between its 4:3 and 16:9 places) a quad of a HUD element still open:
    // the HUD layout moves the element's quads at its end (hud_layout.cpp), so the render thread must not take them before
    // (it drew them squeezed whenever it reached the marker first); set by hold_marker, cleared at the element's end
    bool held = false;
    ModelJobRef job;
    std::vector<GpuDraw> draws;
};
constexpr std::uint32_t kRing = 1u << 17;
Slot *const g_ring = new Slot[kRing];
struct Hold {  // the slot's lock (uncontended: a spin)
    Slot &s;
    explicit Hold(Slot &slot) : s(slot) {
        while (s.busy.exchange(true, std::memory_order_acquire))
            while (s.busy.load(std::memory_order_relaxed)) _mm_pause();
    }
    ~Hold() { s.busy.store(false, std::memory_order_release); }
};
Slot &slot_of(std::uint32_t id) { return g_ring[id & (kRing - 1)]; }
// (game thread, the slot held) May `id` have the slot? Free, its own, or STALE: another id the GS never reached (a marker
// the game never sent - a dropped list -, ids started again at a save / load) from kStale ticks ago or more - a marker is
// consumed a few ticks after its hook at most. Without this such a slot sent every later id of its place to the old maps
// for the rest of the session (the master's audit, 2026-12-09). What the stale record held is let go off this thread.
constexpr std::uint32_t kStale = 600;
bool claim(Slot &slot, std::uint32_t id) {
    const std::uint32_t now = static_cast<std::uint32_t>(ps2::frame_count());
    if (slot.id != 0 && slot.id != id) {
        if (now - slot.tick < kStale) return false;
        std::vector<std::shared_ptr<const void>> dead;
        if (slot.job.job) dead.push_back(std::move(slot.job.job));
        if (!slot.draws.empty()) dead.push_back(std::make_shared<std::vector<GpuDraw>>(std::move(slot.draws)));
        slot.job = {}, slot.draws = {};
        if (!dead.empty()) reap_holders(std::move(dead));
    }
    slot.id = id, slot.tick = now, slot.held = false;
    return true;
}
// the render thread's records taken, to the reaper in batches
std::vector<std::shared_ptr<const void>> g_dead;
void let_go(std::shared_ptr<const void> p) {
    if (!p) return;
    g_dead.push_back(std::move(p));
    if (g_dead.size() >= 256) reap_holders(std::move(g_dead)), g_dead = {}, g_dead.reserve(256);
}
}  // namespace snapshot

const bool g_enabled = native::native_replace();  // (unset: on in the release - release_build.hpp)

void wr32(std::uint32_t a, std::uint32_t v) { std::memcpy(ps2::g_ram + (a & (ps2::kRamSize - 1)), &v, 4); }
void wr64(std::uint32_t a, std::uint64_t v) { std::memcpy(ps2::g_ram + (a & (ps2::kRamSize - 1)), &v, 8); }

// A PS2 float as the PC's: the PS2 has no infinities or NaNs, exponent 255 is an ordinary (huge) number to it, so those
// become the largest finite float of the same sign. Game data the GPU computes with goes through this: a light context
// with 0x7FFF.... in a field (index 37, the player's car entering a shadow) made the whole car black for a frame as a
// NaN on the GPU, where VU1 had multiplied it away.
float ps2_float(std::uint32_t a) {
    const std::uint32_t bits = guest::rd<std::uint32_t>(a);
    if ((bits & 0x7F800000u) != 0x7F800000u) return std::bit_cast<float>(bits);
    return (bits & 0x80000000u) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
}

Mat read_mat(std::uint32_t a) {
    Mat m{};
    for (int i = 0; i < 16; ++i) m[i] = ps2_float(a + static_cast<std::uint32_t>(i * 4));
    return m;
}

__attribute__((noinline)) Mat mat_mul_impl(const Mat &a, const Mat &b) {
    Mat r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
    return r;
}

Mat mul(const Mat &a, const Mat &b) {
    Mat r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
    return r;
}

// H22, NFS_BLEND=1: world polys (ePoly::Render3D, eEndStrip: shadows, skid marks, light flares, car extras) and particle
// packets get a BlendInfo of their own: the view's world -> view of this tick and of the previous one (per eView, by the
// game's loop counter), and for world polys their local_to_world of the previous tick when the same matrix address was
// used with one value in each tick (else the poly is taken as unmoved). NFS_BLEND_POLYS=0 / NFS_BLEND_PARTICLES=0 leave
// those at the tick.
constexpr std::uint32_t kLoopCounter = game::RealLoopCounter;  // int RealLoopCounter: +1 per MainLoop pass
std::array<std::uint32_t, 3> g_packs{};

struct TickPose {
    std::int32_t tick = 0;
    bool seen = false, many = false, prev_ok = false;
    Mat now{}, prev{};
};
std::unordered_map<std::uint32_t, TickPose> g_view_poses, g_poly_poses, g_view_screens, g_view_clips;  // (H143: the views' projections too)

// `address` holds m this tick: its value in the previous tick into prev, or false (not seen then, or several values)
// (H143) Under the release's 30 fps lock a drawn tick is two MainLoop passes and 1/30 s: the pairing limits in metres a
// tick double (a car at 85 m/s moves 2.8 m between two drawn ticks; 2 m took its shadow as another poly, left unmoved).
float tick_scale() { return guest::rd<std::int32_t>(game::LockTo30FPS) ? 2.0f : 1.0f; }

bool previous_pose(std::unordered_map<std::uint32_t, TickPose> &map, std::uint32_t address, const Mat &m, Mat &prev) {
    const std::int32_t tick = guest::rd<std::int32_t>(kLoopCounter);
    if (map.size() > 4096) std::erase_if(map, [&](const auto &e) { return e.second.tick != tick && e.second.tick != tick - 1 && e.second.tick != tick - 2; });
    TickPose &p = map[address];
    if (!p.seen || p.tick != tick) {
        // (H143: tick - 2 too - under the release's 30 fps lock the loop counter goes up twice between two drawn ticks)
        p.prev_ok = p.seen && (p.tick == tick - 1 || p.tick == tick - 2) && !p.many;
        p.prev = p.now, p.now = m, p.tick = tick, p.seen = true, p.many = false;
    } else if (p.now != m) {
        p.many = true;
    }
    if (!p.prev_ok || p.many) return false;
    prev = p.prev;
    return true;
}

// The tick's particles, read once a tick (as scene_snapshot.cpp read_particles walks them: both effect systems' active
// groups -> particle lists, AcidParticle X / Y / Z at +0x10), each with its previous tick's position (by slot and group;
// new, or moved over 8 m: its own).
std::shared_ptr<const std::vector<std::array<float, 6>>> tick_particles() {
    constexpr std::uint32_t kEffectSystems[2] = {game::FrameEffects, game::WorldEffects};  // AcidEffectSystem FrameEffects, WorldEffects
    static std::shared_ptr<const std::vector<std::array<float, 6>>> current;
    static std::int32_t current_tick = 0;
    static std::unordered_map<std::uint64_t, std::array<float, 3>> previous, now;
    const std::int32_t tick = guest::rd<std::int32_t>(kLoopCounter);
    if (current && tick == current_tick) return current;
    if (current && (tick == current_tick + 1 || tick == current_tick + 2)) previous.swap(now);  // (+ 2: the 30 fps lock)
    else previous.clear();
    now.clear();
    auto list = std::make_shared<std::vector<std::array<float, 6>>>();
    int walked = 0;
    for (const std::uint32_t head : kEffectSystems)
        for (std::uint32_t g = guest::rd<std::uint32_t>(head); g && g != head && walked < 65536; g = guest::rd<std::uint32_t>(g), ++walked) {
            const std::uint32_t particles = g + 0x14;
            for (std::uint32_t a = guest::rd<std::uint32_t>(particles); a && a != particles && walked < 65536; a = guest::rd<std::uint32_t>(a), ++walked) {
                std::array<float, 6> p{};
                for (int i = 0; i < 3; ++i) p[i] = guest::rd<float>(a + 0x10 + 4 * static_cast<std::uint32_t>(i));
                const std::uint64_t id = (static_cast<std::uint64_t>(a) << 32) | g;
                const auto it = previous.find(id);
                const bool moved = it != previous.end() && std::fabs(it->second[0] - p[0]) + std::fabs(it->second[1] - p[1]) + std::fabs(it->second[2] - p[2]) < 8.0f;
                for (int i = 0; i < 3; ++i) p[3 + i] = moved ? it->second[i] : p[i];
                now[id] = {p[0], p[1], p[2]};
                list->push_back(p);
            }
        }
    current = std::move(list);
    current_tick = tick;
    return current;
}

// ePoly vertices by the ePoly's address: this tick's and the previous tick's (car shadows are made anew in the world each
// tick)
struct PolyVertices {
    std::int32_t tick = 0;
    bool seen = false;
    std::vector<std::array<float, 3>> now, prev;
    bool prev_ok = false;
};
std::unordered_map<std::uint32_t, PolyVertices> g_poly_vertices;

// (given: the matrix itself, local_to_world then only its key from tick to tick)
std::shared_ptr<BlendInfo> world_blend(std::uint32_t view, std::uint32_t local_to_world, bool screen_quads, const Mat *given = nullptr) {
    static const bool on = [] { const char *e = std::getenv("NFS_BLEND"); return e && *e == '1'; }();
    static const bool polys = [] { const char *e = std::getenv("NFS_BLEND_POLYS"); return !(e && *e == '0'); }();
    static const bool particles = [] { const char *e = std::getenv("NFS_BLEND_PARTICLES"); return !(e && *e == '0'); }();
    if (!on || !view || !(screen_quads ? particles : polys && local_to_world)) return nullptr;
    const guest::eView v{view};
    const std::uint32_t ws = v.WorldScreenMatrix().a, wv = v.WorldViewMatrix().a;
    if (!ws || !wv) return nullptr;
    auto b = std::make_shared<BlendInfo>();
    b->world_view = read_mat(wv), b->world_screen = read_mat(ws);
    b->screen_quads = screen_quads;
    if (screen_quads) b->particles = tick_particles();
    b->packs = !screen_quads && g_packs[0] != 0;
    if (b->packs) b->world_clip = read_mat(g_packs[0] + game::MatrixPack_WorldClip);
    Mat prev{};
    b->paired = previous_pose(g_view_poses, view, b->world_view, prev);
    b->prev_world_view = prev;
    // (H143) the projection of the tick before (blend.cpp camera: a zooming camera); zeros = not kept, the tick's is used
    if (Mat ps{}; b->paired && previous_pose(g_view_screens, view, b->world_screen, ps)) b->prev_world_screen = ps;
    if (Mat pc{}; b->paired && b->packs && previous_pose(g_view_clips, view, b->world_clip, pc)) b->prev_world_clip = pc;
    if (!screen_quads) {
        b->matrix = given ? *given : read_mat(local_to_world);
        b->prev_matrix = previous_pose(g_poly_poses, local_to_world, b->matrix, prev) ? prev : b->matrix;
        // a matrix address reused for other things in turn would pair two objects: more than 2 m in a tick (cars do < 1.5)
        // is taken as that, and the poly as unmoved
        if (std::fabs(b->prev_matrix[12] - b->matrix[12]) + std::fabs(b->prev_matrix[13] - b->matrix[13]) + std::fabs(b->prev_matrix[14] - b->matrix[14]) > 2.0f * tick_scale())
            b->prev_matrix = b->matrix;
    }
    b->kind = screen_quads ? BlendInfo::kParticles : BlendInfo::kStrip;
    return b;  // (the caller sets ready)
}

// ePoly::Render3D's BlendInfo: world_blend's, and the ePoly's own vertices of the previous tick
std::shared_ptr<const BlendInfo> poly3d_blend(std::uint32_t view, std::uint32_t local_to_world, std::uint32_t poly, const std::vector<GpuDraw::PolyVertex> &vertices) {
    std::shared_ptr<BlendInfo> b = world_blend(view, local_to_world, false);
    if (!b) return nullptr;
    b->kind = BlendInfo::kPoly3D, b->owner = poly;
    const std::int32_t tick = guest::rd<std::int32_t>(kLoopCounter);
    if (g_poly_vertices.size() > 4096) std::erase_if(g_poly_vertices, [&](const auto &e) { return e.second.tick != tick && e.second.tick != tick - 1 && e.second.tick != tick - 2; });
    PolyVertices &p = g_poly_vertices[poly];
    std::vector<std::array<float, 3>> now;
    for (const GpuDraw::PolyVertex &v : vertices) now.push_back({v.x, v.y, v.z});
    if (!p.seen || p.tick != tick) {
        p.prev_ok = p.seen && (p.tick == tick - 1 || p.tick == tick - 2);  // (- 2: the 30 fps lock)
        p.prev = std::move(p.now), p.now = now, p.tick = tick, p.seen = true;
    } else {
        p.prev_ok = false;  // drawn twice in a tick: which is which is not known
    }
    bool near = p.prev_ok && p.prev.size() == now.size() && now != p.prev;
    for (std::size_t i = 0; near && i < now.size(); ++i)  // over 2 m: another use of the same ePoly
        near = std::fabs(now[i][0] - p.prev[i][0]) + std::fabs(now[i][1] - p.prev[i][1]) + std::fabs(now[i][2] - p.prev[i][2]) < 2.0f * tick_scale();
    if (near) b->prev_vertices = p.prev;
    b->ready.store(true, std::memory_order_release);
    return b;
}

std::shared_ptr<const BlendInfo> ready(std::shared_ptr<BlendInfo> b) {
    if (b) b->ready.store(true, std::memory_order_release);
    return b;
}

// eModel::ApplyReplacementTextureTable (0x0010CC70), which eModel::Render runs first: the model's replacement
// textures (car paint colour, per-car textures) written into its solid's texture table.
void apply_replacement_textures(guest::eModel model, guest::eSolid solid) {
    const guest::eReplacementTextureTable table = model.pReplacementTextureTable();
    const guest::eTextureTable textures = solid.pTextureTable();
    if (!table || !textures) return;
    const int instance = model.ReplacementTextureInstanceIndex();
    for (int i = 0; i < model.NumReplacementTextures(); ++i) {
        const guest::eReplacementTextureTable r{table.a + static_cast<std::uint32_t>(i) * guest::eReplacementTextureTable::kSize};
        const int index = r.ReplaceIndex(instance);
        if (index >= 0) wr32(textures.a + static_cast<std::uint32_t>(index) * guest::eTextureTable::kSize + 0x4, r.pTextureInfo().a);
    }
}

enum class Split { native, fallback };

// NFS_GS_LEFTOVER_LOG: why the last replacement left the call to the PS2 path (null: by design, not a fallback)
thread_local const char *g_fallback_why = nullptr;
bool fall(const char *why) {
    g_fallback_why = why;
    return false;
}

// A quad's STQ for the native screen-quad path, which draws perspective STQ as w = 1 / Q (kShader vs): Q = 0 taken as
// 1 (as by the GS backend); a quad whose Q are all negative drawn with S, T, Q negated, the same S / Q, T / Q per pixel
// as the GS's (NFS_NATIVE_NEGATIVE_Q=0: those stay on the PS2 path). False: mixed signs (the GS divides through zero
// inside the quad) or NaN, for the PS2 path.
bool stq_quad(GpuDraw::PolyVertex *v) {
    static const bool negative = [] { const char *e = std::getenv("NFS_NATIVE_NEGATIVE_Q"); return !(e && *e == '0'); }();
    int below = 0;
    for (int k = 0; k < 4; ++k) {
        if (v[k].q != v[k].q) return false;
        if (v[k].q == 0.0f) v[k].q = 1.0f;
        below += v[k].q < 0.0f;
    }
    if (below == 0) return true;
    if (below != 4 || !negative) return false;
    for (int k = 0; k < 4; ++k) v[k].s = -v[k].s, v[k].t = -v[k].t, v[k].q = -v[k].q;
    return true;
}

// The light material eModel::RenderStrips gives a strip (its solid's table entry, else the default) as the four
// qwords eLightMaterial::BuildDmaData packed for VU1 (in-game or front-end set, by InGameFlag); its slot in the job's
// materials, read once per material and call.
// H36: NFS_MODEL_SECTIONS=1: where the eModel::Render handler's time goes on the game thread (TSC marks between its
// steps; guest calls included in the step that makes them), every 600 frames: ms per frame and per call of each step
struct ModelSections {
    enum Step { kAnim, kDvs, kVisible, kReplace, kSplit, kSplitTexture, kSplitMaterial, kMesh, kFill, kMarkers, kSorted, kPost, kScene, kSteps };
    bool on = [] { const char *v = std::getenv("NFS_MODEL_SECTIONS"); return v && *v == '1'; }();
    std::uint64_t ticks[kSteps] = {}, last = 0, calls = 0, frame0 = 0;
    std::uint64_t cls_ticks[4] = {}, cls_calls[4] = {}, call0 = 0;  // by the call's kind (cls): a scenery model for a scene worker, a scenery model here, a skinned one, the rest
    int cls = 3;
    bool active = false;  // inside eModel::Render's handler (queue_model is also reached from the skinned path)
    std::chrono::steady_clock::time_point s0 = std::chrono::steady_clock::now();
    std::uint64_t t0 = __rdtsc();
    void begin() { if (on) last = call0 = __rdtsc(), active = true, cls = 3; }
    void mark(Step k) {
        if (!on || !active) return;
        const std::uint64_t now = __rdtsc();
        ticks[k] += now - last;
        last = now;
    }
    void end() {
        if (!on) return;
        active = false;
        ++calls;
        cls_ticks[cls] += __rdtsc() - call0, ++cls_calls[cls];
        const std::uint64_t f = ps2::frame_count();
        if (!frame0) frame0 = f;
        if (f - frame0 < 600) return;
        const auto now = std::chrono::steady_clock::now();
        const std::uint64_t tn = __rdtsc();
        const double ns_per_tick = std::chrono::duration<double, std::nano>(now - s0).count() / static_cast<double>(std::max<std::uint64_t>(tn - t0, 1));
        static const char *const names[kSteps] = {"rigid / vertex anim", "DetermineVisibleStrips", "visible list", "replacement textures",
                                                  "split_strips (the rest)", "split: strip_texture", "split: strip_material", "prepare_mesh", "job fill (mats, light, blend)", "markers (eAttachDirectData)", "sorted strips", "post_job", "scene snapshot"};
        const double frames = static_cast<double>(f - frame0);
        double sum = 0;
        for (const std::uint64_t t : ticks) sum += static_cast<double>(t);
        std::string line;
        char part[128];
        std::snprintf(part, sizeof part, "[model sections] frames %llu-%llu: %.1f calls, %.3f ms per frame:", static_cast<unsigned long long>(frame0),
                      static_cast<unsigned long long>(f), calls / frames, sum * ns_per_tick / 1e6 / frames);
        line += part;
        for (int k = 0; k < kSteps; ++k) {
            std::snprintf(part, sizeof part, " %s %.3f (%.2f us/call)%s", names[k], ticks[k] * ns_per_tick / 1e6 / frames,
                          ticks[k] * ns_per_tick / 1e3 / std::max<double>(calls, 1), k + 1 < kSteps ? ";" : "");
            line += part;
        }
        std::fprintf(stderr, "%s\n", line.c_str());
        static const char *const kinds[4] = {"scenery for a worker", "scenery here", "skinned", "the rest"};
        for (int k = 0; k < 4; ++k)
            std::fprintf(stderr, "[model sections]   %s: %.1f calls, %.3f ms per frame (%.2f us/call)\n", kinds[k], cls_calls[k] / frames, cls_ticks[k] * ns_per_tick / 1e6 / frames,
                         cls_ticks[k] * ns_per_tick / 1e3 / std::max<double>(static_cast<double>(cls_calls[k]), 1));
        std::fill(std::begin(cls_ticks), std::end(cls_ticks), 0), std::fill(std::begin(cls_calls), std::end(cls_calls), 0);
        std::fill(std::begin(ticks), std::end(ticks), 0);
        calls = 0, frame0 = f, s0 = now, t0 = tn;
    }
};
ModelSections g_ms;

std::int16_t strip_material(guest::eSolid solid, guest::eStripEntry e, ModelJob &job, std::vector<std::pair<std::uint32_t, std::int16_t>> &seen) {
    std::uint32_t material = guest::rd<std::uint32_t>(kDefaultLightMaterial);
    const guest::eLightMaterialEntry table = solid.LightMaterialTable();
    const int index = e.LightMaterialIndex();
    if (table && index >= 0 && index < solid.NumLightMaterials())
        if (const guest::eLightMaterial m = guest::eLightMaterialEntry{table.a + static_cast<std::uint32_t>(index) * guest::eLightMaterialEntry::kSize}.LightMaterial())
            material = m.a;
    for (const auto &[a, slot] : seen)
        if (a == material) return slot;
    std::array<std::uint32_t, 16> &q = job.materials.emplace_back();
    if (material) {
        // (M-RT 39, the lead 2026-11-22: the car select as the race, "for continuity") Modern with ray tracing: the front end
        // takes the materials' in-game set too - the game's own race paint (its gloss and reflection), not its front-end one
        const bool in_game = guest::rd<std::int32_t>(kInGameFlag) != 0 || (native::modern_mode::on() && rt_traced_live());
        for (int i = 0; i < 16; ++i) q[i] = in_game ? guest::eLightMaterial{material}.igDmaData(i) : guest::eLightMaterial{material}.feDmaData(i);
    }
    return seen.emplace_back(material, static_cast<std::int16_t>(job.materials.size() - 1)).second;
}

// (H142) how snow lies on a world texture (native::weather::Surface, by its DebugName), 0 with no snow; kept per TextureInfo
int snow_surface(std::uint32_t info) {
    if (!info || !native::weather::on()) return 0;
    struct Entry {
        std::uint32_t name_hash = 0;
        int surface = 0;
    };
    thread_local std::unordered_map<std::uint32_t, Entry> cache;
    const guest::TextureInfo ti{info};
    const std::uint32_t name_hash = ti.NameHash();
    const auto [it, fresh] = cache.try_emplace(info);
    if (fresh || it->second.name_hash != name_hash) {
        char name[25] = {};
        for (int i = 0; i < 24; ++i) name[i] = static_cast<char>(ti.DebugName(i));
        it->second = Entry{name_hash, native::weather::surface(name)};
    }
    return it->second.surface;
}

// (the lead 2026-12-17: "the sign that says right has its snow on bottom") whether a strip's picture stands on its head (the game turns one arrow both ways):
// its t grows upwards. Read once a model's strip
bool upside_down(guest::eSolid solid, int strip) {
    static std::mutex m;
    static std::unordered_map<std::uint32_t, std::vector<std::pair<int, bool>>> known;
    const std::uint32_t name = solid.NameHash();
    std::lock_guard lock(m);
    const auto [it, fresh] = known.try_emplace(name);
    if (fresh)
        for (const StripMesh &s : decode_solid(solid).strips) {
            double z = 0, t = 0, both = 0;
            for (const Vertex &v : s.vertices) z += v.z, t += v.t;
            const double n = std::max<double>(static_cast<double>(s.vertices.size()), 1.0);
            for (const Vertex &v : s.vertices) both += (v.z - z / n) * (v.t - t / n);
            it->second.emplace_back(s.entry, both > 1e-6);
        }
    for (const auto &[entry, turned] : it->second)
        if (entry == strip) return turned;
    return false;
}

// the texture a world strip is drawn with: its own, or with snow baked in (H142)
TextureRef world_texture(std::uint32_t info) {
    if ((info & 3u) == 3u) return prepare_texture_snow(info & ~3u, native::weather::kSideRoad);  // (split_strips: a join's piece a side road's tracks cross)
    if (info & 1u) return prepare_texture(info & ~3u);  // (split_strips: bare, in the mine)
    if ((info & 2u) && snow_surface(info & ~3u) == native::weather::kSign) return prepare_texture_snow(info & ~3u, native::weather::kSignTurned);  // (split_strips: upside_down)
    if (info & 2u) return prepare_texture_snow(info & ~3u, native::weather::kRoad);  // (split_strips: a side road's piece off its line, no tracks)
    if (const int surface = snow_surface(info); surface && (!native::weather::by_slope(surface) || native::weather::baked_too(surface)) && !native::weather::car_body(surface)) return prepare_texture_snow(info, surface);
    return prepare_texture(info);
}

// prepare_texture once per TextureInfo and call (strips share textures; the lookup reads the TextureInfo each time)
TextureRef strip_texture(std::uint32_t info, std::vector<std::pair<std::uint32_t, TextureRef>> &seen) {
    for (const auto &[a, texture] : seen)
        if (a == info) return texture;
    if (static const bool log = std::getenv("NFS_WEATHER_TEXLOG") != nullptr; log) {  // (H142) the textures a track draws, by name, once each
        static std::unordered_set<std::uint32_t> told;
        const guest::TextureInfo ti{info};
        if (info && told.insert(ti.NameHash()).second) {
            char name[25] = {};
            for (int i = 0; i < 24; ++i) name[i] = static_cast<char>(ti.DebugName(i));
            std::fprintf(stderr, "[texture] %-24s %4d x %-4d alpha %02X\n", name, ti.Width(), ti.Height(), static_cast<unsigned>(ti.AlphaBits()) & 0xFFu);
        }
    }
    return seen.emplace_back(info, world_texture(info)).second;  // decoded here, on the EE thread
}

// The render target's matrix packs (eRenderTarget::SetupMatrixPacks): WorldView, WorldClip, VUClipScreen, each
// 0x40 (the beta's order; the release packs WorldClip, VUClipScreen, WorldView transposed: game::MatrixPack_*). A texture list is drawn with pack BiasLevel (1, 2, else 0; AttachDmaDataLists), and VU1 projects with
// screen = (local x WorldClip) * VUClipScreen[0] + w * VUClipScreen[1].

std::array<float, 8> pack_clip_screen(int bias_level) {
    const std::uint32_t pack = g_packs[bias_level == 1 ? 1 : bias_level == 2 ? 2 : 0];
    std::array<float, 8> r{1, 1, 1, 1, 0, 0, 0, 0};
    if (pack)
        for (int i = 0; i < 8; ++i) r[i] = guest::rd<float>(pack + game::MatrixPack_VUClipScreen + static_cast<std::uint32_t>(i * 4));
    return r;
}

// Splits the strips as eModel::Render draws them: flag 0x400 strips are skipped, alpha-sorted ones are left to the
// PS2 path (eModel::Render with flags | 8 draws only those, sorted with the whole scene's). Each drawn strip gets its
// VU1 flags and light material, as eModel::RenderStrips computes them; `sorted`: the alpha-sorted strips and their
// TextureInfo.
Split split_strips(guest::eSolid solid, std::uint32_t flags, bool lit, const std::vector<bool> &visible, ModelJob &job,
                   std::vector<std::pair<int, std::uint32_t>> &sorted, std::vector<std::pair<std::uint32_t, TextureRef>> &textures_seen) {
    const guest::eStripEntry table = solid.StripEntryTable();
    const guest::eTextureTable textures = solid.pTextureTable();
    const int nstrips = solid.NumStrips(), ntex = solid.NumTextureTableEntries();
    sorted.clear();
    if (!table || !textures || nstrips <= 0) {
        g_fallback_why = "no strips / textures";
        return Split::fallback;
    }
    // what the render target / call disable: env map (EnableEnvMap off, flags & 1), 0x80 (flags & 2), all lighting
    // without a light context
    std::uint32_t disable = 0;
    if (!guest::rd<std::int32_t>(kEnableEnvMap) || (flags & 1)) disable = 0x100;
    if (flags & 2) disable |= 0x80;
    if (!lit) disable = 0x1C0;
    thread_local std::vector<std::pair<std::uint32_t, std::int16_t>> materials_seen;
    materials_seen.clear();
    job.strips.assign(static_cast<std::size_t>(nstrips), ModelJob::Strip{});
    for (int i = 0; i < nstrips; ++i) {
        // (H37: the host's mask first, an invisible strip's entry is not read at all; PS2_NATIVE_FAST=0 the old order)
        static const bool fast = [] { const char *v = std::getenv("PS2_NATIVE_FAST"); return !(v && *v == '0'); }();
        if (fast && !visible[i]) continue;
        const guest::eStripEntry e{table.a + static_cast<std::uint32_t>(i) * guest::eStripEntry::kSize};
        const int t = e.TextureNumber(0);
        if (t < 0 || t >= ntex || (e.Flags() & 0x400) || !visible[i]) continue;
        const guest::TextureInfo info = guest::eTextureTable{textures.a + static_cast<std::uint32_t>(t) * guest::eTextureTable::kSize}.pTextureInfo();
        if (!info) continue;
        if ((flags & 8) && !info.ApplyAlphaSorting()) continue;  // flags 8: the alpha-sorted strips only (eModel::RenderStrips)
        const std::uint32_t vu_flags = (e.Flags() | (info.IsAnySemitransparencyFlag() ? 1u : 0u) | (info.GlossMapInAlpha() ? 4u : 0u)) & ~disable;
        // NFS_NATIVE_CARS=0 keeps env-mapped models (cars) on the PS2 path
        static const bool cars = [] {
            const char *v = std::getenv("NFS_NATIVE_CARS");
            return !v || *v != '0';
        }();
        if ((vu_flags & 0x100) && !cars) {
            g_fallback_why = "NFS_NATIVE_CARS=0";
            return Split::fallback;
        }
        ModelJob::Strip &s = job.strips[static_cast<std::size_t>(i)];
        s.drawn = true;
        if (static const bool log = std::getenv("NFS_WEATHER_TEXLOG") != nullptr; log) {  // (H142) a model's textures and their snow, once each
            static std::mutex m;
            static std::unordered_set<std::uint64_t> told;
            std::lock_guard lock(m);
            if (told.insert(static_cast<std::uint64_t>(solid.NameHash()) << 32 | info.NameHash()).second) {
                char sn[25] = {}, tn[25] = {};
                for (int k = 0; k < 24; ++k) sn[k] = static_cast<char>(solid.Name(k)), tn[k] = static_cast<char>(info.DebugName(k));
                std::fprintf(stderr, "[snow] %-24s %-24s surface %d sorted %d blend %d\n", sn, tn, snow_surface(info.a), info.ApplyAlphaSorting() ? 1 : 0, info.IsAnySemitransparencyFlag() ? 1 : 0);
            }
        }
        s.flags = vu_flags;
        std::uint32_t bare = 0;  // (in the texture's key: 1 no snow on this piece, 2 a side road off its line, 3 a join its tracks cross)
        if (const int laid = snow_surface(info.a); laid == native::weather::kGround || laid == native::weather::kDusted || laid == native::weather::kRoad || laid == native::weather::kWall) {
            char tn[25] = {};
            for (int k = 0; k < 24; ++k) tn[k] = static_cast<char>(info.DebugName(k));
            const auto middle = [&](std::uint32_t k) { return (guest::rd<float>(solid.a + 0x40u + k) + guest::rd<float>(solid.a + 0x50u + k)) * 0.5f; };
            bare = native::weather::in_the_mine(tn, middle(0), middle(4)) ? 1u : 0u;
        }
        if (const int road = bare ? 0 : snow_surface(info.a); road == native::weather::kSideRoad || road == native::weather::kRoad) {  // (snow_roads.hpp)
            const bool laid = native::snow_roads::laid(solid.NameHash(), i);
            if (laid != (road == native::weather::kSideRoad)) bare = laid ? 3u : 2u;
        }
        if (!bare && snow_surface(info.a) == native::weather::kSign && upside_down(solid, i)) bare = 2u;
        if (const int surface = bare == 1u ? 0 : snow_surface(info.a); native::weather::by_slope(surface)) s.flags |= surface == native::weather::kRock ? 0x81000000u : 0x1000000u;
        else if (native::weather::car_body(surface)) s.flags |= 0x20000000u;  // (a car's paint: the shaders' coat)
        else if (surface && surface != native::weather::kShadow && surface != native::weather::kTyre && surface != native::weather::kTyreSide) s.flags |= 0x80000000u;  // snow baked into its texture: the shaders' cap on lit snow  // (H142) snow on its faces that point up (the alpha-sorted strips too)
        if (static const char *want = std::getenv("NFS_WEATHER_STRIPLOG"); want) {  // (H142) one model's strips, once
            char sn[25] = {}, tn[25] = {};
            for (int k = 0; k < 24; ++k) sn[k] = static_cast<char>(solid.Name(k)), tn[k] = static_cast<char>(info.DebugName(k));
            static std::mutex m;
            static std::unordered_set<std::uint64_t> told;
            std::lock_guard lock(m);
            if (std::strcmp(sn, want) == 0 && told.insert(static_cast<std::uint64_t>(solid.a) << 16 | static_cast<std::uint64_t>(i)).second)
                std::fprintf(stderr, "[strip] %s %08X #%d %-20s info %08X eflags %04X flags %08X sorted %d bias %d order %d\n", sn, solid.a, i, tn, info.a, static_cast<unsigned>(e.Flags()), s.flags,
                             info.ApplyAlphaSorting() ? 1 : 0, static_cast<int>(info.BiasLevel()), static_cast<int>(info.RenderingOrder()));
        }
        const int bias = info.BiasLevel();
        s.pack = bias == 1 ? 1 : bias == 2 ? 2 : 0;
        if (vu_flags & 0x1C0) {
            g_ms.mark(ModelSections::kSplit);
            s.material = strip_material(solid, e, job, materials_seen);
            g_ms.mark(ModelSections::kSplitMaterial);
        }
        if (info.ApplyAlphaSorting()) {  // drawn from the scene's alpha sort lists (one key per strip)
            sorted.emplace_back(i, info.a);
            continue;
        }
        const int order = info.RenderingOrder();
        const bool blend = info.IsAnySemitransparencyFlag() != 0;
        auto it = std::find_if(job.groups.begin(), job.groups.end(), [&](const ModelJob::Group &g) { return g.order == order && g.blend == blend; });
        if (it == job.groups.end()) {
            job.groups.push_back(ModelJob::Group{order, blend, info.a});
            it = job.groups.end() - 1;
        }
        s.group = static_cast<std::int16_t>(it - job.groups.begin());
        g_ms.mark(ModelSections::kSplit);
        s.texture = strip_texture(info.a | bare, textures_seen);
        if (native::weather::on()) {  // (H142) a wiper's missing texture (weather.cpp kWiper): black rubber in place of the game's default texture
            char sn[25] = {};
            for (int k = 0; k < 24; ++k) sn[k] = static_cast<char>(solid.Name(k));
            if (std::strstr(sn, "_WIPER_") && info.DebugName(0) == 'D' && info.DebugName(1) == 'E' && info.DebugName(2) == 'F' && info.DebugName(7) == 'T')
                s.texture = prepare_texture_snow(info.a, native::weather::kWiper);
        }
        g_ms.mark(ModelSections::kSplitTexture);
        if (vu_flags & 0x100) it->env = true;
        it->writes_z = it->writes_z || info.bWriteZ();
    }
    if (job.groups.empty() && sorted.empty()) {
        g_fallback_why = "no drawable strip";
        return Split::fallback;
    }
    return Split::native;
}

// The job's GpuDraws, from its snapshot only (no guest RAM): any thread.
void build_job(ModelJob &j) {
    static const bool no_env = std::getenv("NFS_NATIVE_NO_ENV") != nullptr;  // debugging: base passes only
    const Mat ls = mat_mul(j.matrix, j.world_screen);
    // VU1's local -> clip (pack 0's WorldClip; the packs differ only in VUClipScreen); without packs, the view's
    // local -> screen with an identity clip -> screen
    const Mat lc = j.packs ? mat_mul(j.matrix, j.world_clip) : ls;
    const std::size_t n = j.strips.size();
    std::vector<GpuDraw::Shade> shade(n);
    for (std::size_t i = 0; i < n; ++i) {
        const ModelJob::Strip &s = j.strips[i];
        if (!s.drawn) continue;
        shade[i].flags = s.flags;
        shade[i].clip_screen = j.clip_screen[s.pack];
        if (s.material >= 0) shade[i].material = j.materials[static_cast<std::size_t>(s.material)];
    }
    auto base = [&](GpuDraw &d) {
        d.solid = j.solid;
        d.mesh = j.mesh;
        std::copy(ls.begin(), ls.end(), d.local_screen.begin());
        std::copy(lc.begin(), lc.end(), d.local_clip.begin());
        d.near_w = d.far_w = 0;
        d.strip_textures.assign(n, nullptr);
        d.light = j.light;
        d.shade = shade;
        d.bones = j.bones;
        d.blend_info = j.blend;
        d.highlight = j.highlight;
        d.world_shadow = j.world_shadow;
        d.backdrop = j.backdrop;
    };
    // the env map pass of the draw's env-mapped strips, after their base pass
    auto env_pass = [&](const GpuDraw &d) {
        GpuDraw e = d;
        e.env = true;
        e.blend_writes_z = false;
        e.env_map = j.env_map;
        e.env_size = j.env_size;
        return e;
    };
    j.draws.resize(j.groups.size() + j.sorted.size());
    for (std::size_t g = 0; g < j.groups.size(); ++g) {
        // (M-101 C2, CAR_RENDERER_DESIGN.md) a GT car's parts in this group: the frame alpha locked under its reflection
        // layers (as GT4's background is: 0x80), then drawn in their order (the GT model's own pass list), a draw per run of
        // one pass, then the frame alpha the passes used for reflectivity put back to 1 (what every NFS draw leaves)
        bool gt = false;
        for (std::size_t i = 0; i < n && !gt; ++i) gt = j.strips[i].group == static_cast<int>(g) && j.strips[i].gt_pass >= 0;
        if (gt) {
            std::vector<GpuDraw> &draws = j.draws[g];
            GpuDraw lock;
            base(lock);
            lock.gt_pass = 5, lock.gt_zwrite = false, lock.blend = true;
            for (std::size_t k = 0; k < n; ++k)
                if (j.strips[k].group == static_cast<int>(g) && j.strips[k].gt_pass == 3) lock.strip_textures[k] = j.strips[k].texture;
            draws.push_back(std::move(lock));
            std::size_t i = 0;
            while (i < n) {
                const ModelJob::Strip &s = j.strips[i];
                if (s.group != static_cast<int>(g) || s.gt_pass < 0 || !s.texture) {
                    ++i;
                    continue;
                }
                GpuDraw d;
                base(d);
                d.gt_pass = s.gt_pass;
                d.gt_zwrite = !(s.gt_state & 2u);
                d.blend = s.gt_pass != 0;
                if (s.gt_pass == 3) d.env = true, d.env_map = j.env_map, d.env_size = j.env_size;
                for (; i < n; ++i) {
                    const ModelJob::Strip &t = j.strips[i];
                    if (t.group != static_cast<int>(g) || !t.texture) continue;
                    if (t.gt_pass != s.gt_pass || !(t.gt_state & 2u) != d.gt_zwrite) break;
                    d.strip_textures[i] = t.texture;
                }
                draws.push_back(std::move(d));
            }
            GpuDraw r;  // the frame alpha back to 1 over everything the car's passes touched
            base(r);
            r.gt_pass = 4, r.gt_zwrite = false, r.blend = true;
            for (std::size_t k = 0; k < n; ++k)
                if (j.strips[k].group == static_cast<int>(g) && j.strips[k].gt_pass >= 0) r.strip_textures[k] = j.strips[k].texture;
            draws.push_back(std::move(r));
            continue;
        }
        GpuDraw d;
        base(d);
        for (std::size_t i = 0; i < n; ++i)
            if (j.strips[i].group == static_cast<int>(g)) d.strip_textures[i] = j.strips[i].texture;
        d.blend = j.groups[g].blend;
        d.blend_writes_z = j.groups[g].writes_z;
        std::vector<GpuDraw> &draws = j.draws[g];
        if (j.groups[g].env && !no_env) {
            GpuDraw e = env_pass(d);
            for (std::size_t k = 0; k < n; ++k)
                if (!(shade[k].flags & 0x100)) e.strip_textures[k] = nullptr;
            draws.push_back(std::move(d));
            draws.push_back(std::move(e));
        } else {
            draws.push_back(std::move(d));
        }
    }
    for (std::size_t k = 0; k < j.sorted.size(); ++k) {
        const ModelJob::Sorted &s = j.sorted[k];
        const std::size_t strip = static_cast<std::size_t>(s.strip);
        GpuDraw d;
        base(d);
        d.strip_textures[strip] = j.strips[strip].texture;
        d.blend = s.blend;
        d.blend_writes_z = s.writes_z;
        d.shade[strip].clip_screen = j.clip_screen[j.sorted_pack];
        std::vector<GpuDraw> &draws = j.draws[j.groups.size() + k];
        if ((shade[strip].flags & 0x100) && !no_env) {
            GpuDraw e = env_pass(d);
            draws.push_back(std::move(d));
            draws.push_back(std::move(e));
        } else {
            draws.push_back(std::move(d));
        }
    }
    if (blend::check_alpha() == 1.0f)  // NFS_BLEND_CHECK=1: blending at alpha 1 gives these bytes
        for (const std::vector<GpuDraw> &draws : j.draws)
            for (const GpuDraw &d : draws) blend::check_built(d);
    for (std::vector<GpuDraw> &draws : j.draws)  // H26 #2 stage B (NFS_PACK_DRAWS): their data packed here, not at the marker
        for (GpuDraw &d : draws) pack_draw(d);
}

// NFS_MODEL_BUILD: where build_job runs. worker (default): the builder thread, which takes the jobs in the order the
// hooks queued them; marker: the render thread at the job's first marker; game: at the hook (as before, to compare).
enum class BuildAt { worker, marker, game };
const BuildAt g_build_at = [] {
    const char *v = std::getenv("NFS_MODEL_BUILD");
    if (v && !std::strcmp(v, "marker")) return BuildAt::marker;
    if (v && !std::strcmp(v, "game")) return BuildAt::game;
    return BuildAt::worker;
}();
std::atomic<unsigned long> g_built_worker{0}, g_built_marker{0}, g_built_game{0};

void build_once(ModelJob &job, std::atomic<unsigned long> &count) {
    std::call_once(job.built, [&] {
        build_job(job);
        ++count;
    });
}

// The builder thread and its queue (never destroyed: the thread may still be waiting when the program ends).
// H71: the game thread hands jobs over in batches (kHandOver, and the rest at eDisplayFrame: models_frame_end) and the
// builder takes the whole queue at once: one lock and at most one wake-up per batch instead of per model (~1000 models a
// frame in a 16-racer race with smoke). Where a job is built does not change what it builds (build_job reads only the
// job's snapshot; the marker builds it itself if the builder has not yet), so the pictures are the same.
struct Builder {
    std::mutex mutex;
    std::condition_variable wake;
    std::vector<std::shared_ptr<ModelJob>> queue;
};
constexpr std::size_t kHandOver = 16;
thread_local std::vector<std::shared_ptr<ModelJob>> g_hand_over;  // the game thread's jobs not handed over yet
Builder &builder() {
    static Builder &b = *[] {
        Builder *b = new Builder;
        std::thread([b] {
            std::vector<std::shared_ptr<ModelJob>> jobs;
            for (;;) {
                {
                    std::unique_lock lock(b->mutex);
                    b->wake.wait(lock, [b] { return !b->queue.empty(); });
                    jobs.swap(b->queue);
                }
                for (const std::shared_ptr<ModelJob> &job : jobs) build_once(*job, g_built_worker);
                jobs.clear();
            }
        }).detach();
        return b;
    }();
    return b;
}

void hand_over() {
    if (g_hand_over.empty()) return;
    Builder &b = builder();
    bool was_empty;
    {
        std::lock_guard lock(b.mutex);
        was_empty = b.queue.empty();
        if (was_empty) b.queue.swap(g_hand_over);
        else b.queue.insert(b.queue.end(), std::make_move_iterator(g_hand_over.begin()), std::make_move_iterator(g_hand_over.end()));
    }
    g_hand_over.clear();
    if (was_empty) b.wake.notify_one();  // (a builder with work queued is not waiting)
}

// by marker id: a job and the index of the marker's draws in it, until the GS reaches the marker
struct JobMarker {
    std::shared_ptr<ModelJob> job;
    std::uint32_t index;
};
// H36: in a ring by id (ids count up, a marker is consumed a few frames after its hook at most): no map node made on
// the game thread and freed on the render thread per marker. A slot still holding another, unconsumed id (ids start
// again at every save / load while older markers are on their way) sends the new one to the overflow map instead.
struct JobSlot {
    std::uint32_t id = 0;  // 0: free
    JobMarker marker;
};
constexpr std::uint32_t kJobRing = 1u << 17;
std::vector<JobSlot> &g_job_ring = *new std::vector<JobSlot>(kJobRing);
std::unordered_map<std::uint32_t, JobMarker> g_jobs;  // the overflow

// A marker's own draws (not a model job's), until the GS reaches it: the tick's table (NFS_SNAPSHOT) or g_pending.
void put_draws(std::uint32_t id, std::vector<GpuDraw> draws) {
    if (snapshot::on()) {
        snapshot::Slot &slot = snapshot::slot_of(id);
        {
            const snapshot::Hold hold(slot);
            if (snapshot::claim(slot, id)) {
                slot.model = false, slot.draws = std::move(draws);
                return;
            }
        }
    }
    std::lock_guard lock(g_mutex);
    if (g_pending.size() > 100000) g_pending.clear();  // markers the game never sent (dropped lists)
    g_pending[id] = std::move(draws);
}

// (the lead 2026-12-10) a HUD element's quad held back from the render thread until its element is placed (true), or let
// go (false): hud_layout.cpp, at the quad's queueing and at the element's end. NFS_HUD_HOLD=0: not held (as before)
std::atomic<unsigned long> g_held_waits{0}, g_held_timeouts{0};
void hold_marker_impl(std::uint32_t marker, bool hold) {
    // OFF by default (2026-12-10: the lead's editor session fell to ~5 fps with it on - the render thread waited per quad
    // while the editor's panels stayed open; to be redesigned so nothing waits per quad). NFS_HUD_HOLD=1 on
    static const bool on = [] { const char *v = std::getenv("NFS_HUD_HOLD"); return v && *v == '1'; }();
    if (!on || !snapshot::on() || marker == 0) return;
    snapshot::Slot &slot = snapshot::slot_of(marker);
    const snapshot::Hold h(slot);
    if (slot.id == marker && !slot.model) slot.held = hold;
}

// fn(draws) on a queued marker's own draws (the HUD layout moves them before the GS reaches the marker); false when gone
template <typename Fn>
bool with_queued(std::uint32_t marker, Fn fn) {
    if (snapshot::on()) {
        snapshot::Slot &slot = snapshot::slot_of(marker);
        const snapshot::Hold hold(slot);
        if (slot.id == marker && marker != 0 && !slot.model) {
            fn(slot.draws);
            return true;
        }
    }
    std::lock_guard lock(g_mutex);
    const auto it = g_pending.find(marker);
    if (it == g_pending.end()) return false;  // the GS has drawn it already
    fn(it->second);
    return true;
}

// A marker the picture leaves out (LAN play: the other player's view, render_list.cpp): its draws or its job's place let go, as if the GS had
// reached it. Without this they stayed - a slot each, then the overflow map up to 100000 jobs with their packed draws: gigabytes within seconds
// in a race of 8 cars (2026-12-21: the lead's two games ran the machine out of memory)
void drop_marker_impl(std::uint32_t id) {
    if (id == 0) return;
    if (snapshot::on()) {
        snapshot::Slot &slot = snapshot::slot_of(id);
        const snapshot::Hold hold(slot);
        if (slot.id == id) {
            slot.id = 0, slot.draws = {}, slot.job = {}, slot.held = false;
            return;
        }
    }
    std::lock_guard lock(g_mutex);
    if (const auto it = g_pending.find(id); it != g_pending.end()) g_pending.erase(it);
    else if (JobSlot &slot = g_job_ring[id & (kJobRing - 1)]; slot.id == id) slot.id = 0, slot.marker = {};
    else if (const auto at = g_jobs.find(id); at != g_jobs.end()) g_jobs.erase(at);
}

// The hook's job, its markers attached (ids: its markers in draws order): registered, then built where NFS_MODEL_BUILD
// says.
void post_job(const std::shared_ptr<ModelJob> &job, const std::vector<std::uint32_t> &ids, bool built = false) {
    if (snapshot::on()) {
        std::vector<std::size_t> overflow;
        for (std::size_t i = 0; i < ids.size(); ++i) {
            snapshot::Slot &slot = snapshot::slot_of(ids[i]);
            const snapshot::Hold hold(slot);
            if (snapshot::claim(slot, ids[i])) slot.model = true, slot.job = ModelJobRef{job, static_cast<std::uint32_t>(i)};
            else overflow.push_back(i);
        }
        if (!overflow.empty()) {
            std::lock_guard lock(g_mutex);
            if (g_jobs.size() > 100000) g_jobs.clear();
            for (const std::size_t i : overflow) g_jobs[ids[i]] = JobMarker{job, static_cast<std::uint32_t>(i)};
        }
    }
    if (!snapshot::on()) {
        std::lock_guard lock(g_mutex);
        if (g_jobs.size() > 100000) g_jobs.clear();  // markers the game never sent (dropped lists)
        for (std::size_t i = 0; i < ids.size(); ++i) {
            JobSlot &slot = g_job_ring[ids[i] & (kJobRing - 1)];
            // (a slot a marker the game never sent keeps: its id's later namesakes go to the overflow, still found)
            if (slot.id == 0 || slot.id == ids[i]) slot.id = ids[i], slot.marker = JobMarker{job, static_cast<std::uint32_t>(i)};
            else g_jobs[ids[i]] = JobMarker{job, static_cast<std::uint32_t>(i)};
        }
    }
    if (built) return;  // (a scene worker's job: built by it before its markers were posted)
    if (g_build_at == BuildAt::game) {
        build_once(*job, g_built_game);
    } else if (g_build_at == BuildAt::worker) {
        g_hand_over.push_back(job);
        if (g_hand_over.size() >= kHandOver) hand_over();
    }
}

thread_local bool g_in_original = false;  // eModel::Render called for its alpha-sorted strips only
thread_local bool g_all_visible = false;  // the model hook: every strip of the solid is visible (no back-face culling)
thread_local std::uint32_t g_model_caller = 0;  // the model hook's return address (the scene snapshot's log)

void set_gpr(ps2::Cpu &c, int r, std::uint32_t v) { c.r[r].sd[0] = static_cast<std::int32_t>(v); }

// NFS_LIGHT_LOG=<solid name part> (debugging the black-car flicker): the light context of that solid's draws as copied
// at the hook, and the same memory again at the frame's end (light_log_frame_end)
struct LightNote {
    std::uint32_t light;
    float at_hook[72];
};
std::vector<LightNote> g_light_notes;
const char *light_log_name() {
    static const char *name = std::getenv("NFS_LIGHT_LOG");
    return name;
}
void light_log_note(guest::eSolid solid, std::uint32_t light, const float *copied) {
    const char *want = light_log_name();
    if (!want || !light) return;
    char name[25] = {};
    for (int i = 0; i < 24; ++i) name[i] = static_cast<char>(solid.Name(i));
    if (!std::strstr(name, want)) return;
    LightNote n{light, {}};
    std::memcpy(n.at_hook, copied, sizeof n.at_hook);
    g_light_notes.push_back(n);
}

// H128 step 0 (NFS_SNAP_INVENTORY=1, measuring only): the render thread's marker work by kind of draw and by the game
// function that drew it (the hook's return address), compose_draw timed per draw; the render targets (FRAME FBP) the
// markers drew into. Every 10 s of pictures: per picture, the busiest first.
namespace inventory {
enum Kind : std::uint8_t { kModel, kModelBlend, kSky, kGt, kSkinned, kQuad2D, kQuad3D, kParticle, kTargetQuad, kFog, kClear, kKinds };
const char *const kNames[kKinds] = {"model", "model (blended)", "sky / backdrop", "GT car pass", "skinned model", "2D quads (ePoly)",
                                    "3D quads (Render3D / strips)", "particle packet", "quads from a render target", "fog", "clear"};
bool on() {
    static const bool v = [] { const char *e = std::getenv("NFS_SNAP_INVENTORY"); return e && *e == '1'; }();
    return v;
}
unsigned kind_of(const GpuDraw &d) {
    if (d.is_clear) return kClear;
    if (d.is_fog) return kFog;
    if (d.mesh) return d.backdrop ? kSky : d.gt_pass >= 0 ? kGt : !d.bones.empty() ? kSkinned : d.blend ? kModelBlend : kModel;
    if (d.share_blend) return kParticle;
    if (d.vram_texture[3] > 0) return kTargetQuad;
    return d.poly_world ? kQuad3D : kQuad2D;
}
struct Tally {
    std::uint64_t ns = 0, draws = 0, markers = 0;
};
struct State {
    std::unordered_map<std::uint64_t, Tally> by;  // kind << 32 | caller
    std::unordered_map<std::uint32_t, std::uint64_t> targets;  // FRAME FBP -> markers
    Tally kinds[kKinds];
    std::uint64_t first_frame = 0, last_frame = 0, markers = 0;
    std::set<std::uint64_t> frames;  // distinct game frames with markers (pictures)
    std::uint64_t ns_whole = 0, ns_lookup = 0, ns_build = 0, ns_release = 0, ns_inv = 0;  // on_marker in all (with its locals' destructors), the lock + lookup, build_once
} g_inv;
// on_marker's whole time, its locals' destructors included (declared first: destroyed last)
struct Whole {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    ~Whole() { g_inv.ns_whole += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()); }
};
std::uint64_t since(std::chrono::steady_clock::time_point t) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t).count());
}
void add(const GpuDraw &d, std::uint32_t caller, std::uint64_t ns, bool first) {
    const unsigned k = kind_of(d);
    Tally &t = g_inv.by[static_cast<std::uint64_t>(k) << 32 | caller];
    t.ns += ns, ++t.draws, t.markers += first;
    g_inv.kinds[k].ns += ns, ++g_inv.kinds[k].draws, g_inv.kinds[k].markers += first;
}
void picture(const ps2::gs::MarkerContext &ctx) {
    State &s = g_inv;
    const std::uint64_t f = ps2::frame_count();
    ++s.markers;
    ++s.targets[static_cast<std::uint32_t>(ctx.frame & 0x1FFu)];
    if (!s.first_frame) s.first_frame = f;
    s.frames.insert(f);
    s.last_frame = f;
    if (f - s.first_frame < 300) return;
    const double pics = static_cast<double>(s.frames.size());
    std::fprintf(stderr, "[inventory] frames %llu-%llu, %.0f pictures with markers: per picture %.1f markers; on_marker in all %.3f ms (lock + lookup %.3f, build %.3f, release %.3f, this tally %.3f)\n",
                 static_cast<unsigned long long>(s.first_frame), static_cast<unsigned long long>(f), pics, s.markers / pics, s.ns_whole / 1e6 / pics,
                 s.ns_lookup / 1e6 / pics, s.ns_build / 1e6 / pics, s.ns_release / 1e6 / pics, s.ns_inv / 1e6 / pics);
    double all = 0;
    for (const Tally &t : s.kinds) all += static_cast<double>(t.ns);
    for (unsigned k = 0; k < kKinds; ++k)
        if (s.kinds[k].draws)
            std::fprintf(stderr, "[inventory]   %-30s %7.3f ms %6.1f draws %6.1f markers (%4.1f %%)\n", kNames[k], s.kinds[k].ns / 1e6 / pics,
                         s.kinds[k].draws / pics, s.kinds[k].markers / pics, 100.0 * s.kinds[k].ns / std::max(1.0, all));
    std::vector<std::pair<std::uint64_t, Tally>> rows(s.by.begin(), s.by.end());
    std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.second.ns > b.second.ns; });
    for (std::size_t i = 0; i < rows.size() && i < 40; ++i)
        std::fprintf(stderr, "[inventory]     caller %08X %-30s %7.3f ms %6.1f draws %6.1f markers\n", static_cast<std::uint32_t>(rows[i].first),
                     kNames[rows[i].first >> 32], rows[i].second.ns / 1e6 / pics, rows[i].second.draws / pics, rows[i].second.markers / pics);
    std::string t;
    for (const auto &[fbp, n] : s.targets) {
        char part[48];
        std::snprintf(part, sizeof part, " FBP %03X: %.1f", fbp, n / pics);
        t += part;
    }
    std::fprintf(stderr, "[inventory]   markers by render target (FRAME FBP, per picture):%s\n", t.c_str());
    s = State{};
}
}  // namespace inventory

void marker(const ps2::gs::MarkerContext &ctx);

// The GS reached a marker. (H132 step 2) a picture's one marker: its list's records composed in order, each with its own
// context - what the markers of the picture would have been.
void on_marker(const ps2::gs::MarkerContext &ctx) {
    if (!list::is_picture_marker(ctx.value)) return marker(ctx);
    thread_local std::vector<list::Record> records;
    records.clear();
    if (!list::take(ctx.value, records)) return;
    // (H132 part 2 a) The render thread's cost a record is mostly the FIRST TOUCH of what other threads wrote - the slot, the
    // job, its draw, the draw's packed block / blend info / shade / textures (a line profile of compose_draw: its four hottest
    // lines are the first reads of those). The list has every record up front, so they are asked for ahead, a stage further
    // each few records: nothing changes but when the cache lines arrive. NFS_LIST_PREFETCH=0: off.
    // MEASURED, NO GAIN, OFF by default (the drive: marker handling 2.98 / 4.43 -> 3.01 / 5.11 ms): =1 on
    static const bool prefetch = [] { const char *e = std::getenv("NFS_LIST_PREFETCH"); return e && *e == '1'; }();
    const std::size_t n = records.size();
    const auto lines = [](const void *p, std::size_t bytes) {
        for (std::size_t o = 0; o < bytes; o += 64) __builtin_prefetch(static_cast<const char *>(p) + o);
    };
    // (the slot is read without its lock: a record's slot is written before the picture is published and by nobody until
    // it is taken here; a slot that is not this id's - an overflow - is left alone)
    const auto job_of = [&](std::size_t k, std::uint32_t &index) -> const ModelJob * {
        const snapshot::Slot &slot = snapshot::slot_of(records[k].id);
        if (slot.id != records[k].id || !slot.model) return nullptr;
        index = slot.job.index;
        return slot.job.job.get();
    };
    const auto draw_of = [&](std::size_t k) -> const GpuDraw * {
        const snapshot::Slot &slot = snapshot::slot_of(records[k].id);
        if (slot.id != records[k].id) return nullptr;
        if (!slot.model) return slot.draws.empty() ? nullptr : slot.draws.data();
        const ModelJob *job = slot.job.job.get();
        if (!job || slot.job.index >= job->draws.size() || job->draws[slot.job.index].empty()) return nullptr;
        return job->draws[slot.job.index].data();
    };
    for (std::size_t i = 0; i < n; ++i) {
        if (prefetch && snapshot::on()) {
            if (i + 16 < n) __builtin_prefetch(&snapshot::slot_of(records[i + 16].id));
            if (i + 13 < n) {  // the job: its once flag, its draws' array
                std::uint32_t index = 0;
                if (const ModelJob *job = job_of(i + 13, index)) __builtin_prefetch(&job->built), __builtin_prefetch(&job->draws);
            }
            if (i + 10 < n) {  // the marker's own vector of draws in the job
                std::uint32_t index = 0;
                if (const ModelJob *job = job_of(i + 10, index); job && index < job->draws.size()) __builtin_prefetch(&job->draws[index]);
            }
            if (i + 7 < n) {  // the draw
                if (const GpuDraw *d = draw_of(i + 7)) lines(d, sizeof(GpuDraw));
            }
            if (i + 4 < n) {  // what the draw points at
                if (const GpuDraw *d = draw_of(i + 4)) {
                    if (const PackedDraw *p = d->packed.get()) {
                        lines(p, sizeof(PackedDraw));
                        if (!p->records.empty()) lines(p->records.data(), std::min<std::size_t>(p->records.size(), 256));
                        if (!p->parts.empty()) __builtin_prefetch(p->parts.data());
                    }
                    if (d->blend_info) lines(d->blend_info.get(), 128);
                    if (!d->shade.empty()) __builtin_prefetch(d->shade.data());
                    if (!d->strip_textures.empty()) __builtin_prefetch(d->strip_textures.data());
                    if (d->mesh) __builtin_prefetch(d->mesh.get());
                }
            }
        }
        const list::Record &r = records[i];
        marker(ps2::gs::MarkerContext{r.id, r.frame, r.zbuf, r.test, r.scissor, r.xyoffset, 0, r.fba});
    }
}

void marker(const ps2::gs::MarkerContext &ctx) {
    std::optional<inventory::Whole> whole;
    if (inventory::on()) {
        const auto t_inv = std::chrono::steady_clock::now();
        inventory::picture(ctx), whole.emplace();
        inventory::g_inv.ns_inv += inventory::since(t_inv);
    }
    if (order::check_on()) order::check_marker(ctx);  // (H128 steps 2 / 3) NFS_SNAPSHOT_CHECK
    // (H129) the clocks only for who reads them (they were three reads a marker)
    static const bool lean = drawlist_enabled();
    const auto now_if = [](bool wanted) { return wanted || !lean ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}; };
    const auto t_lookup = now_if(whole.has_value());
    std::vector<GpuDraw> draws;
    JobMarker job;
    bool found = false;
    if (snapshot::on()) {  // the tick's table (step 1): no global lock
        const std::uint32_t id = static_cast<std::uint32_t>(ctx.value);
        snapshot::Slot &slot = snapshot::slot_of(id);
        // a quad of a HUD element the game thread has not closed yet: waited for (its place comes at the element's end),
        // at most kHeldWait - then taken as it is (squeezed, as before), counted
        constexpr auto kHeldWait = std::chrono::milliseconds(3);
        std::chrono::steady_clock::time_point waited_from{};
        for (;;) {
            const snapshot::Hold hold(slot);
            if (slot.id == id && id != 0) {
                if (slot.held) {
                    const auto t = std::chrono::steady_clock::now();
                    if (waited_from == std::chrono::steady_clock::time_point{}) waited_from = t, ++g_held_waits;
                    if (t - waited_from < kHeldWait) continue;  // (the Hold let go at the loop's end)
                    if (++g_held_timeouts <= 5)
                        std::fprintf(stderr, "[hud] a HUD element's quad waited %d ms for its element's end: drawn unplaced (marker %u)\n",
                                     static_cast<int>(kHeldWait.count()), id);
                }
                if (slot.model) job = JobMarker{std::move(slot.job.job), slot.job.index};
                else draws = std::move(slot.draws);
                slot.id = 0, slot.draws = {}, slot.held = false;
                found = true;
            }
            break;
        }
    }
    if (!found) {
        std::lock_guard lock(g_mutex);
        const std::uint32_t id = static_cast<std::uint32_t>(ctx.value);
        if (const auto it = g_pending.find(id); it != g_pending.end()) {
            draws = std::move(it->second);
            g_pending.erase(it);
        } else if (JobSlot &slot = g_job_ring[id & (kJobRing - 1)]; slot.id == id && id != 0) {
            job = std::move(slot.marker);
            slot.id = 0;
        } else if (const auto at = g_jobs.find(id); at != g_jobs.end()) {
            job = std::move(at->second);
            g_jobs.erase(at);
        } else {
            ++g_unknown;
            static const bool trace = [] { const char *v = std::getenv("NFS_ENV_LOG"); return v && *v == '2'; }();
            static int told = 0;
            if (trace && told++ < 50) std::fprintf(stderr, "[envm] frame %llu: marker %u not found\n", static_cast<unsigned long long>(ps2::frame_count()), id);
            return;
        }
    }
    if (whole) inventory::g_inv.ns_lookup += inventory::since(t_lookup);
    // (H129) a model's draws stay in its job and the job is their owner (no holder made a marker; the job goes to the
    // reaper as before, so nothing of it is freed on this thread)
    const bool in_job = lean && job.job && draw_keep_on() && snapshot::on();
    if (job.job) {  // a model's: built by now, or built here (each marker's draws are taken once)
        const auto t_build = now_if(whole.has_value());
        build_once(*job.job, g_built_marker);
        if (!in_job) draws = std::move(job.job->draws[job.index]);
        if (whole) inventory::g_inv.ns_build += inventory::since(t_build);
    }
    static const bool timing = std::getenv("NFS_NATIVE_FPS") != nullptr;
    const auto t0 = now_if(timing);
    if (draw_keep_on()) {  // H26 #2 (NFS_DRAW_KEEP): one owner for the marker's draws, kept by the batch, let go off this thread
        std::shared_ptr<std::vector<GpuDraw>> holder = in_job ? std::shared_ptr<std::vector<GpuDraw>>(job.job, &job.job->draws[job.index])
                                                              : std::make_shared<std::vector<GpuDraw>>(std::move(draws));
        set_draw_owner(holder);
        if (!inventory::on()) {
            for (const GpuDraw &draw : *holder)
                if (compose_draw(draw, ComposeContext{ctx.frame, ctx.zbuf, ctx.test, ctx.scissor, ctx.xyoffset, ctx.fba})) ++g_composed;
        } else {
            const std::uint32_t caller = job.job ? job.job->caller : 0;
            bool first = true;
            for (const GpuDraw &draw : *holder) {
                const auto a = std::chrono::steady_clock::now();
                if (compose_draw(draw, ComposeContext{ctx.frame, ctx.zbuf, ctx.test, ctx.scissor, ctx.xyoffset, ctx.fba})) ++g_composed;
                inventory::add(draw, caller ? caller : draw.fx_caller,
                               static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - a).count()), first);
                first = false;
            }
        }
        set_draw_owner(nullptr);
        if (lean && !in_job && snapshot::on()) snapshot::let_go(std::move(holder));  // (a marker's own draws: freed by the reaper, not here)
    } else if (inventory::on()) {
        const std::uint32_t caller = job.job ? job.job->caller : 0;
        bool first = true;
        for (const GpuDraw &draw : draws) {
            const auto a = std::chrono::steady_clock::now();
            if (compose_draw(draw, ComposeContext{ctx.frame, ctx.zbuf, ctx.test, ctx.scissor, ctx.xyoffset, ctx.fba})) ++g_composed;
            inventory::add(draw, caller ? caller : draw.fx_caller,
                           static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - a).count()), first);
            first = false;
        }
    } else {
        for (const GpuDraw &draw : draws)
            if (compose_draw(draw, ComposeContext{ctx.frame, ctx.zbuf, ctx.test, ctx.scissor, ctx.xyoffset, ctx.fba})) ++g_composed;
    }
    if (snapshot::on()) {  // (step 1) what the marker held is let go on the reaper thread, not here
        if (job.job) snapshot::let_go(std::move(job.job));
        if (!draws.empty()) snapshot::let_go(std::make_shared<std::vector<GpuDraw>>(std::move(draws)));
    }
    if (whole) {  // (NFS_SNAP_INVENTORY) the job and the draws let go here, timed
        const auto t_release = std::chrono::steady_clock::now();
        job = JobMarker{};
        draws = {};
        inventory::g_inv.ns_release += inventory::since(t_release);
    }
    if (timing) {  // CPU time in compose_draw (GS thread), with NFS_NATIVE_FPS
        static double total = 0;
        static unsigned long n = 0;
        total += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
        if (++n % 20000 == 0) std::fprintf(stderr, "[fps] compose_draw %.1f us/draw on the GS thread\n", total / 20000), total = 0;
    }
    if (g_composed % 50000 == 0)
        std::fprintf(stderr, "[native] composed %lu draws (replaced %lu, fell back %lu, unknown markers %lu; models built by the builder %lu, at the marker %lu, at the hook %lu)\n",
                     g_composed, g_replaced, g_fallbacks, g_unknown, g_built_worker.load(), g_built_marker.load(), g_built_game.load());
}

const bool g_registered = [] {
    if (g_enabled) {
        ps2::gs::set_marker_handler(on_marker);
        std::fprintf(stderr, "[native] eModel::Render replaced by native drawing (NFS_NATIVE_REPLACE)\n");
    }
    return true;
}();

}

bool replace_enabled() { return g_enabled; }

Mat mat_mul(const Mat &a, const Mat &b) { return mat_mul_impl(a, b); }

bool replace_in_original() { return g_in_original; }

const char *&fallback_why() { return g_fallback_why; }

namespace {
bool replace_model_render_impl(ps2::Cpu &c);

bool queue_model(ps2::Cpu &c, std::uint32_t model, guest::eSolid solid, std::uint32_t matrix, std::uint32_t light, std::uint32_t flags,
                 const std::vector<bool> &visible, std::uint32_t palette);

// Queues draws for a new marker and attaches the marker to `texture`'s list (eAttachDirectData: the texture's
// DmaDataList of the current render target, or an alpha sort key at sort_z). False when frame memory is full.
thread_local bool g_attaching = false;  // attach_marker's own eAttachDirectData call passes the hook (and H77's AddData call)

void attach_id(ps2::Cpu &c, std::uint32_t pos, std::uint32_t id, std::uint32_t texture, float sort_z);

std::uint32_t g_draw_mark = 0;  // (the game thread) the models queued now are drawn see-through / tinted (set_draw_mark)
std::uint32_t g_last_marker = 0;  // the last attach_marker's id (H51: the HUD layout moves its quads later)

bool attach_marker(ps2::Cpu &c, std::uint32_t texture, float sort_z, std::vector<GpuDraw> draws) {
    const std::uint32_t pos = (guest::rd<std::uint32_t>(kCurrentBufferPos) + 15u) & ~15u;
    if (pos + 32u > guest::rd<std::uint32_t>(kCurrentBufferEnd)) return fall("frame memory full");
    std::uint32_t id;
    {
        std::lock_guard lock(g_mutex);
        id = g_next_id++;
        if (g_next_id == 0) g_next_id = 1;
    }
    put_draws(id, std::move(draws));
    g_last_marker = id;
    attach_id(c, pos, id, texture, sort_z);
    return true;
}

}  // namespace (reopened below)

void set_draw_mark(std::uint32_t mark) { g_draw_mark = mark; }

// H51: a queued 2D marker's quads moved across by shift and stretched from `left` so that `right` (the element's x range,
// before the shift) ends at `to`: a bar drawn on to the screen's right edge, its texture stretched evenly
bool extend_marker_x(std::uint32_t marker, float shift, float left, float right, float to) {
    return with_queued(marker, [&](std::vector<GpuDraw> &queued) {
        const float l = left + shift, k = (to - l) / (right + shift - l);
        for (GpuDraw &d : queued)
            for (GpuDraw::PolyVertex &v : d.poly) v.x = l + (v.x + shift - l) * k;
    });
}

// (H109) a queued 2D marker's quads moved down by shift GS pixels (a player's HUD into its view, hud4.cpp)
bool shift_marker_y(std::uint32_t marker, float shift) {
    return with_queued(marker, [&](std::vector<GpuDraw> &queued) {
        for (GpuDraw &d : queued)
            for (GpuDraw::PolyVertex &v : d.poly) v.y += shift;
    });
}

// (H109) a queued 2D marker's quads scaled across about `base` (GS x of the screen's left edge), then moved by shift: a
// player's full-width HUD element into its view's width
bool scale_marker_x(std::uint32_t marker, float scale, float base, float shift) {
    return with_queued(marker, [&](std::vector<GpuDraw> &queued) {
        for (GpuDraw &d : queued)
            for (GpuDraw::PolyVertex &v : d.poly) v.x = base + (v.x - base) * scale + shift;
    });
}

// (H109) a queued 2D marker's quads mapped x -> ax * x + bx, y -> ay * y + by (a player's menu into its quarter, hud_layout.cpp)
bool affine_marker(std::uint32_t marker, float ax, float bx, float ay, float by) {
    return with_queued(marker, [&](std::vector<GpuDraw> &queued) {
        for (GpuDraw &d : queued)
            for (GpuDraw::PolyVertex &v : d.poly) v.x = ax * v.x + bx, v.y = ay * v.y + by;
    });
}

// H51: a queued 2D marker's quads moved across (shift whole pixels) or stretched about the screen's offset (stretch < 1:
// x back from the squeezed 2D aspect), before the GS reaches the marker
void drop_marker(std::uint32_t marker) { drop_marker_impl(marker); }  // (render_list.cpp: a hidden view's marker)
void hold_marker(std::uint32_t marker, bool hold) { hold_marker_impl(marker, hold); }  // (hud_layout.cpp: see hold_marker_impl)

bool shift_marker_x(std::uint32_t marker, float shift, float stretch, float base) {
    return with_queued(marker, [&](std::vector<GpuDraw> &queued) {
        for (GpuDraw &d : queued)
            for (GpuDraw::PolyVertex &v : d.poly)
                v.x = stretch < 1.0f ? static_cast<float>(static_cast<std::int32_t>(((v.x - base) / stretch + base) * 16.0f) & ~0xF) / 16.0f : v.x + shift;
    });
}

namespace {

// The same for a model job's marker (post_job registers it): its id, 0 when frame memory is full.
std::uint32_t attach_packet(ps2::Cpu &c, std::uint32_t texture, float sort_z) {
    const std::uint32_t pos = (guest::rd<std::uint32_t>(kCurrentBufferPos) + 15u) & ~15u;
    if (pos + 32u > guest::rd<std::uint32_t>(kCurrentBufferEnd)) return 0;
    std::uint32_t id;
    {
        std::lock_guard lock(g_mutex);
        id = g_next_id++;
        if (g_next_id == 0) g_next_id = 1;
    }
    attach_id(c, pos, id, texture, sort_z);
    return id;
}

// (H132 step 2, 2026-12-14) The picture's list takes no frame memory for a marker - but the marker's packet also left
// CurrentBufferPos on a 16-byte boundary, and the game's own code counts on that: CarRenderInfo::Render takes its
// matrices from there and fills them with 128-bit stores (lqc2 / sqc2: the address's low 4 bits dropped) and with float
// stores (not dropped). With the position 8 bytes off (the game's own smaller takes leave it so), a matrix's rows and its
// translation went to different places: ClassifyAABB saw every car off screen (the cars, their shadows and lamps gone in
// those frames, 77 - 85 of 151 in the 16-car day race), other matrices drew stretched. So a listed marker still rounds
// the position up, as its packet did.
void align_frame_memory() {
    const std::uint32_t at = guest::rd<std::uint32_t>(kCurrentBufferPos), aligned = (at + 15u) & ~15u;
    if (aligned != at && aligned <= guest::rd<std::uint32_t>(kCurrentBufferEnd)) wr32(kCurrentBufferPos, aligned);
}

void attach_id(ps2::Cpu &c, std::uint32_t pos, std::uint32_t id, std::uint32_t texture, float sort_z) {
    if (list::drawing()) return align_frame_memory(), list::attach(id, texture, sort_z);  // (H132 step 2) the picture's list: no packet, no game call
    wr32(kCurrentBufferPos, pos + 32u);
    wr64(pos, 0x1000000000008001ull);  // NLOOP 1 | EOP | NREG 1
    wr64(pos + 8, 0xEull);             // REGS[0] = A+D
    wr64(pos + 16, id);
    wr64(pos + 24, kGsNop);
    list::attach(id, texture, sort_z);  // (H132) the native picture list's record of it
    set_gpr(c, 4, texture);
    set_gpr(c, 5, pos);
    set_gpr(c, 6, 2);
    std::memcpy(&c.f[12], &sort_z, 4);
    g_attaching = true;
    { const ps2::NoUnwind hold; ps2::call(c, kAttachDirectData, 32); }
    g_attaching = false;
}
}

// eAttachDirectData(TextureInfo *, float sort_z, void *data, uint16 qwsize) (0x00110768): EE code that writes finished
// GS packets itself. The particle system (AcidEffectSystem::RenderEffects) writes one REGLIST loop per particle:
// PRIM, RGBAQ, then ST / XYZF2 x 4, a 4-vertex triangle strip; those packets become native screen-space quads.
// Anything else (and the markers attach_marker sends) goes on to the GS as it is.
bool replace_attach_direct(ps2::Cpu &c) {
    static const bool off = std::getenv("NFS_NATIVE_NO_PARTICLES") != nullptr;  // particles on the PS2 path
    if (g_attaching || off) return false;
    const std::uint32_t texture = c.r[4].w[0], data = c.r[5].w[0], qwords = c.r[6].w[0] & 0xFFFF;
    float sort_z;
    std::memcpy(&sort_z, &c.f[12], 4);
    if (!texture || !data || qwords < 6) return fall("not a particle packet (short / untextured)");
    const std::uint64_t tag = guest::rd<std::uint64_t>(data), regs = guest::rd<std::uint64_t>(data + 8);
    const std::uint32_t nloop = tag & 0x7FFF, flg = (tag >> 58) & 3, nreg = (tag >> 60) & 0xF;
    if (flg != 1 || nreg != 10 || (regs & 0xFFFFFFFFFFull) != 0x4242424210ull || qwords != nloop * 5 + 1) {
        if (std::getenv("NFS_NATIVE_PASSLOG")) {  // debugging: who sends the packets that still go to the GS
            static std::set<std::uint64_t> seen;
            const std::uint64_t key = (static_cast<std::uint64_t>(c.r[31].w[0]) << 32) | static_cast<std::uint32_t>(regs);
            if (seen.insert(key).second)
                std::fprintf(stderr, "[pass] ra %08X tex %08X qw %u tag %016llX regs %016llX\n", c.r[31].w[0], texture, qwords,
                             static_cast<unsigned long long>(tag), static_cast<unsigned long long>(regs));
        }
        return fall("not a particle packet (other GIF layout)");
    }
    const guest::TextureInfo ti{texture};
    GpuDraw d;
    d.poly.reserve(nloop * 4);
    for (std::uint32_t i = 0; i < nloop; ++i) {
        const std::uint32_t p = data + 16 + i * 80;  // 10 registers of 8 bytes
        const std::uint64_t rgbaq = guest::rd<std::uint64_t>(p + 8);
        float q;
        const std::uint32_t qbits = static_cast<std::uint32_t>(rgbaq >> 32);
        std::memcpy(&q, &qbits, 4);
        // perspective STQ (Q != 1): drawn natively as ePoly's are (NFS_NATIVE_PERSPECTIVE_PARTICLES=0: the PS2 path)
        static const bool perspective = [] { const char *e = std::getenv("NFS_NATIVE_PERSPECTIVE_PARTICLES"); return !(e && *e == '0'); }();
        if (q != 1.0f && !perspective) return fall("perspective Q");
        for (int k = 0; k < 4; ++k) {
            const std::uint64_t st = guest::rd<std::uint64_t>(p + 16 + k * 16), xyz = guest::rd<std::uint64_t>(p + 24 + k * 16);
            GpuDraw::PolyVertex v;
            const std::uint32_t sb = static_cast<std::uint32_t>(st), tb = static_cast<std::uint32_t>(st >> 32);
            std::memcpy(&v.s, &sb, 4);
            std::memcpy(&v.t, &tb, 4);
            v.x = static_cast<float>(xyz & 0xFFFF) / 16.0f, v.y = static_cast<float>((xyz >> 16) & 0xFFFF) / 16.0f;
            v.z = static_cast<float>((xyz >> 32) & 0xFFFFFF);
            v.r = rgbaq & 0xFF, v.g = (rgbaq >> 8) & 0xFF, v.b = (rgbaq >> 16) & 0xFF, v.a = (rgbaq >> 24) & 0xFF;
            v.q = q;
            d.poly.push_back(v);
        }
        if (!stq_quad(&d.poly[d.poly.size() - 4])) return fall(q < 0.0f ? "negative Q" : "Q: NaN or mixed signs");
    }
    if (d.poly.empty()) return fall("empty");
    int snow = 0;  // (what the cars throw up on the snow tracks)
    if (native::weather::on()) {
        char name[25] = {};
        for (int k = 0; k < 24; ++k) name[k] = static_cast<char>(ti.DebugName(k));
        if (snow = native::weather::particle(name); snow == -1 || snow == native::weather::kPowder)
            for (GpuDraw::PolyVertex &v : d.poly) native::weather::particle_colour(v.r, v.g, v.b);
    }
    d.poly_texture = snow > 0 ? prepare_texture_snow(texture, snow) : prepare_texture(texture);
    d.blend = ((tag >> 47) & 0x40) != 0;  // PRIM ABE
    d.share_blend = true;  // particle packets in a row share blend-layer passes
    d.fx_caller = c.r[31].w[0];
    d.blend_writes_z = ti.bWriteZ() != 0;
    d.blend_info = ready(world_blend(guest::rd<std::uint32_t>(kCurrentStuffView), 0, true));  // H22: moved with the camera
    const bool snap = scene::enabled();  // the tick's scene snapshot (phase 3): a copy, once the marker is attached
    GpuDraw copy;
    if (snap) copy = d;
    std::vector<GpuDraw> draws;
    draws.push_back(std::move(d));
    if (!attach_marker(c, texture, sort_z, std::move(draws))) return false;
    if (snap) scene::add_item(scene::kParticlePacket, c.r[31].w[0], false, texture, c.r[29].w[0], 0, std::move(copy));
    ++g_replaced;
    return true;
}

// The port's own world quads of a view (the road builder's walls, the editor's box, H142's snow), once per view per
// displayed frame: hung on the view's first ePoly::Render3D, or on weather_anchor's marker (whichever comes first).
void add_overlay(std::uint32_t view, std::uint32_t ws, std::uint32_t poly_a, std::uint32_t texture_a, std::vector<GpuDraw> &draws) {
    // Track editing (the lead, 2026-11-10): the walls the road builder made, translucent red, drawn with the first
    // world quad of each view in a frame (the cars' shadows are; NFS_SHOW_WALLS=0 off)
    // (and the track editor's box round the piece under its crosshair, track_editor.cpp)
    const std::vector<native::barriers::ShownQuad> &walls = native::barriers::shown_walls(), &picked = native::track_editor::shown_box();
    if (!walls.empty() || !picked.empty() || native::weather::on()) {  // (H142: the storm's particles too)
        static unsigned long long frame = ~0ull;
        static std::vector<std::uint32_t> views;
        if (native::barriers::display_frames() != frame) frame = native::barriers::display_frames(), views.clear();
        if (std::find(views.begin(), views.end(), view) == views.end()) {
            views.push_back(view);
            {  // NFS_OVERLAY_LOG=1: which ePoly the overlay hangs on (the track editor's anchor: kScratch + 0x200)
                static const bool log = [] { const char *e = std::getenv("NFS_OVERLAY_LOG"); return e && *e == '1'; }();
                static unsigned n = 0;
                if (log && n++ % 120 == 0)
                    std::fprintf(stderr, "[overlay] frame %llu view %08X on ePoly %08X texture %08X: %zu + %zu quads\n", native::barriers::display_frames(),
                                 view, poly_a, texture_a, walls.size(), picked.size());
            }
            GpuDraw w;
            w.poly_world = true;
            const Mat ws_m = read_mat(ws), wc = g_packs[0] ? read_mat(g_packs[0] + game::MatrixPack_WorldClip) : ws_m;
            std::copy(ws_m.begin(), ws_m.end(), w.local_screen.begin());
            std::copy(wc.begin(), wc.end(), w.local_clip.begin());
            GpuDraw::Shade wall_shade;
            wall_shade.clip_screen = g_packs[0] ? pack_clip_screen(0) : std::array<float, 8>{1, 1, 1, 1, 0, 0, 0, 0};
            w.shade.push_back(wall_shade);
            w.poly_texture = prepare_blend_texture(0x44, 0);  // white; (Cs - Cd) * As + Cd
            w.blend = true;
            for (const std::vector<native::barriers::ShownQuad> *list : {&walls, &picked})
                for (std::size_t q = 0; q < list->size() && q < 12000; ++q)
                    for (int k = 0; k < 4; ++k) {
                        const native::barriers::ShownQuad &sq = (*list)[q];
                        GpuDraw::PolyVertex pv;
                        pv.x = sq.v[k * 3], pv.y = sq.v[k * 3 + 1], pv.z = sq.v[k * 3 + 2], pv.s = pv.t = 0.5f;
                        pv.r = sq.r, pv.g = sq.g, pv.b = sq.b, pv.a = sq.a;
                        w.poly.push_back(pv);
                    }
            // (H142) rain / snow: the view's particles, quads in the world (weather.cpp)
            if (native::weather::on())
                if (const std::uint32_t wv = guest::eView{view}.WorldViewMatrix().a) native::weather::quads(view, read_mat(wv), guest::rd<float>(view + 0x18), w.poly);
            if (!w.poly.empty()) draws.push_back(std::move(w));
        }
    }
}

// ePoly::Render3D (0x00110368): the quad as a 4-vertex VU1 strip (vertices 0, 1, 3, 2 in model space, local_to_world
// a2, VU1 flags semi | 0x200: no lighting), drawn natively like a model. Shadows, skid marks, light flares.
bool replace_poly3d_render(ps2::Cpu &c) {
    const guest::ePoly poly{c.r[4].w[0]};
    const guest::TextureInfo texture{c.r[5].w[0]};
    const std::uint32_t local_to_world = c.r[6].w[0];
    if (!texture) return true;  // Render3D draws nothing without a texture
    if (!poly || !local_to_world) return fall("no poly / matrix");
    // render_wire_frame (EventLeaf / EventTree, front end): Render3D never reads it in this build (the same packet either
    // way), so drawn as any other (NFS_NATIVE_WIREFRAME=0: the PS2 path, as before)
    static const bool wire = [] { const char *e = std::getenv("NFS_NATIVE_WIREFRAME"); return !(e && *e == '0'); }();
    if (c.r[7].w[0] != 0 && !wire) return fall("wire frame");
    const guest::eRenderTarget target{guest::rd<std::uint32_t>(kCurrentRenderTarget)};
    const std::uint32_t view = guest::rd<std::uint32_t>(kCurrentStuffView);
    if (!target || !view) return fall("no render target / view");
    const std::uint32_t ws = guest::eView{view}.WorldScreenMatrix().a;
    if (!ws) return fall("no view matrix");
    g_packs = {guest::rd<std::uint32_t>(target.a + 0x8C), guest::rd<std::uint32_t>(target.a + 0x90), guest::rd<std::uint32_t>(target.a + 0x94)};
    GpuDraw d;
    static const int order[4] = {0, 1, 3, 2};
    for (int k : order) {
        const std::uint32_t v = poly.a + 0x10 + static_cast<std::uint32_t>(k) * 16u, uv = poly.UVs_addr(k), col = poly.Colours_addr(k);
        GpuDraw::PolyVertex pv;
        pv.x = guest::rd<float>(v), pv.y = guest::rd<float>(v + 4), pv.z = guest::rd<float>(v + 8);
        pv.s = guest::rd<float>(uv), pv.t = guest::rd<float>(uv + 4);
        pv.r = guest::rd<std::uint8_t>(col), pv.g = guest::rd<std::uint8_t>(col + 1), pv.b = guest::rd<std::uint8_t>(col + 2), pv.a = guest::rd<std::uint8_t>(col + 3);
        d.poly.push_back(pv);
    }
    d.poly_world = true;
    const Mat ls = mul(read_mat(local_to_world), read_mat(ws));
    const Mat lc = g_packs[0] ? mul(read_mat(local_to_world), read_mat(g_packs[0] + game::MatrixPack_WorldClip)) : ls;
    std::copy(ls.begin(), ls.end(), d.local_screen.begin());
    std::copy(lc.begin(), lc.end(), d.local_clip.begin());
    GpuDraw::Shade shade;  // flags 0: VU1 draws these unlit
    shade.clip_screen = g_packs[0] ? pack_clip_screen(texture.BiasLevel()) : std::array<float, 8>{1, 1, 1, 1, 0, 0, 0, 0};
    d.shade.push_back(shade);
    d.blend_info = poly3d_blend(view, local_to_world, poly.a, d.poly);  // H22
    d.poly_texture = prepare_texture(texture.a);
    d.blend = texture.IsAnySemitransparencyFlag() != 0;
    d.blend_writes_z = texture.bWriteZ() != 0;
    d.fx_caller = c.r[31].w[0];
    // the alpha sort key: vertex 0's view-space z (WorldViewMatrix), as Render3D computes it
    float sort_z = 0;
    if (const std::uint32_t wv = guest::eView{view}.WorldViewMatrix().a) {
        const Mat world = mul(read_mat(local_to_world), read_mat(wv));
        sort_z = d.poly[0].x * world[2] + d.poly[0].y * world[6] + d.poly[0].z * world[10] + world[14];
    }
    const bool snap = scene::enabled();
    GpuDraw copy;
    if (snap) copy = d;
    std::vector<GpuDraw> draws;
    draws.push_back(std::move(d));
    add_overlay(view, ws, poly.a, texture.a, draws);
    if (!attach_marker(c, texture.a, sort_z, std::move(draws))) return false;
    if (snap) scene::add_item(scene::kPoly3D, poly.a, true, texture.a, c.r[29].w[0], local_to_world, std::move(copy));
    ++g_replaced;
    return true;
}

// (H142, the lead 2026-12-11: "why is the snow dissapearing in between sometimes?" - a view with no world quad of the
// game's (no shadow, skid mark or flare on screen: 281 frames in a row measured in the forest) had nothing to hang the
// snow on.) So in snow / rain each view's overlay is hung here, at the view's StuffScenery (port/scenery.cpp), on a
// see-through scenery texture's list (the editor's anchor texture: drawn in the late alpha-sorted pass), sorted nearest.
void weather_anchor(ps2::Cpu &c, std::uint32_t view) {
    static const int how = [] { const char *e = std::getenv("NFS_WEATHER_ANCHOR"); return e ? std::atoi(e) : 1; }();  // (0: off, as before)
    if (!how) return;
    if (!view || !(native::weather::on() || native::backfire::showing())) return;
    const guest::eRenderTarget target{guest::rd<std::uint32_t>(kCurrentRenderTarget)};
    const std::uint32_t ws = guest::eView{view}.WorldScreenMatrix().a;
    if (!target || !ws) return;
    const std::uint32_t texture = native::track_editor::anchor_texture();
    if (!texture) return;  // (then the first world quad's, as before)
    if (static bool told = false; !told && std::getenv("NFS_WEATHER_LOG")) {  // (which list the storm hangs on, once)
        told = true;
        const guest::TextureInfo ti{texture};
        char name[25] = {};
        for (int i = 0; i < 24; ++i) name[i] = static_cast<char>(ti.DebugName(i));
        std::fprintf(stderr, "[weather] the storm's anchor texture %s: rendering order %d, alpha sorted %d, blended %d\n", name, static_cast<int>(ti.RenderingOrder()), ti.ApplyAlphaSorting() ? 1 : 0,
                     ti.IsAnySemitransparencyFlag() ? 1 : 0);
    }
    g_packs = {guest::rd<std::uint32_t>(target.a + 0x8C), guest::rd<std::uint32_t>(target.a + 0x90), guest::rd<std::uint32_t>(target.a + 0x94)};
    std::vector<GpuDraw> draws;
    add_overlay(view, ws, 0, texture, draws);
    // the cars' backfires, added to what is behind them, at the place in the order of the game's own flame (the nitro's texture: after the cars)
    std::vector<GpuDraw> fires;
    const Mat ws_m = read_mat(ws), wc = g_packs[0] ? read_mat(g_packs[0] + game::MatrixPack_WorldClip) : ws_m;
    for (const native::backfire::Shown &fire : native::backfire::shown()) {
        GpuDraw d;
        d.poly_world = true;
        Mat local;
        std::copy(fire.matrix.begin(), fire.matrix.end(), local.begin());
        const Mat ls = mul(local, ws_m), lc = mul(local, wc);
        std::copy(ls.begin(), ls.end(), d.local_screen.begin());
        std::copy(lc.begin(), lc.end(), d.local_clip.begin());
        GpuDraw::Shade shade;
        shade.clip_screen = g_packs[0] ? pack_clip_screen(0) : std::array<float, 8>{1, 1, 1, 1, 0, 0, 0, 0};
        d.shade.push_back(shade);
        d.blend_info = ready(world_blend(view, fire.key, false, &local));  // (moved with its car between ticks)
        d.poly_texture = fire.texture;
        d.blend = true;
        d.poly = fire.points;
        fires.push_back(std::move(d));
    }
    if (how == 3) std::fprintf(stderr, "[anchor] frame %llu view %08X target %08X texture %08X draws %zu\n", static_cast<unsigned long long>(ps2::frame_count()), view, target.a, texture, draws.size());
    if (!draws.empty() && how != 2) attach_marker(c, texture, 0.5f, std::move(draws));
    if (!fires.empty()) attach_marker(c, native::backfire::order_texture(), 0.5f, std::move(fires));
}

// CreateEnvMap(int envmap_face, eRenderTarget *source_target, eRenderTarget *dest_target) (0x00118518): one cube face
// (a 64x64 render target) resampled into the sphere map (render target 0xE) as 5 rows of 6 vertex pairs, row i pairing
// ReflectionSamples[face][i][j] and [i + 1][j] (each: a direction, Rs / Rt in the sphere map at +0xC, Fs / Ft in the
// face at +0x14), grey 0x60 at alpha 0x40, blended into what is there. Native: quads textured from GS memory.
namespace {
bool env_map_quads(ps2::Cpu &c, std::uint32_t samples, std::uint32_t faces, std::uint32_t item_source) {
    const std::uint32_t face = c.r[4].w[0];
    const guest::eRenderTarget source{c.r[5].w[0]}, dest{c.r[6].w[0]};
    if (!source || !dest || face >= faces) return fall("no targets");
    const std::uint32_t texture = kRenderTargetTextureInfos + guest::rd<std::uint32_t>(source.a) * guest::TextureInfo::kSize;
    const float w = static_cast<float>(dest.ScissorW()), h = static_cast<float>(dest.ScissorH());
    GpuDraw d;
    const auto vertex = [&](std::uint32_t sample) {
        GpuDraw::PolyVertex v;
        const float rs = guest::rd<float>(sample + 0xC), rt = guest::rd<float>(sample + 0x10);
        v.x = static_cast<float>(static_cast<std::int32_t>((rs * w - w * 0.5f) + 2048.0f) & 0xFFF);
        v.y = static_cast<float>(static_cast<std::int32_t>((rt * h - h * 0.5f) + 2048.0f) & 0xFFF);
        v.z = 16777215.0f;  // the packet's Z (0xFFFFFFFF), clamped
        v.s = guest::rd<float>(sample + 0x14), v.t = guest::rd<float>(sample + 0x18);
        v.r = v.g = v.b = 0x60, v.a = 0x40;
        return v;
    };
    for (std::uint32_t i = 0; i < 5; ++i)
        for (std::uint32_t j = 0; j + 1 < 6; ++j) {  // the strip's vertex pairs j, j + 1 as one quad
            const std::uint32_t row = samples + face * 0x55Cu + i * 0xC4u, next = row + 0xC4u;
            d.poly.push_back(vertex(row + j * 0x1Cu));
            d.poly.push_back(vertex(next + j * 0x1Cu));
            d.poly.push_back(vertex(row + (j + 1) * 0x1Cu));
            d.poly.push_back(vertex(next + (j + 1) * 0x1Cu));
        }
    d.vram_texture = {static_cast<float>(source.FrameAddress() * 32), static_cast<float>(source.FrameWidth() / 64),
                      static_cast<float>(source.FrameMode()), static_cast<float>(source.FrameWidth()), static_cast<float>(source.FrameHeight())};
    d.blend = true;  // PRIM 0x54: ABE, with the texture's ALPHA (0x44)
    d.share_blend = true;
    if (scene::enabled()) scene::add_item(scene::kEnvMap, item_source + face, false, texture, c.r[29].w[0], 0, d);
    std::vector<GpuDraw> draws;
    draws.push_back(std::move(d));
    // the list of the face's texture for the sphere map's render target (eAttachDirectData uses the current one)
    const std::uint32_t current = guest::rd<std::uint32_t>(kCurrentRenderTarget);
    wr32(kCurrentRenderTarget, dest.a);
    const bool ok = attach_marker(c, texture, 0.0f, std::move(draws));
    wr32(kCurrentRenderTarget, current);
    if (ok) ++g_replaced;
    return ok;
}
}

bool replace_create_env_map(ps2::Cpu &c) { return env_map_quads(c, kReflectionSamples, 6, 0); }

// eAttachDownsampleSprite(eDmaChain *, eRenderTarget *dest, eRenderTarget *src, int delta_x, int delta_y, int delta_u,
// int delta_v, int blend_bits, int alpha) (0x001126B0; H52): one sprite of the source render target over the dest one
// (the front end's second car pass, render target 0x11, blended over the frame: eAttachBlendTargets with
// multisample_*), straight into the DMA chain after the dest's draw context (DrawContextData[1]): ALPHA_1 =
// blend_bits | alpha << 32, PRIM sprite TME ABE FST, RGBAQ 0x80, UV / XYZ2 (12.4) from the centred scissor rectangles
// plus the deltas, Z 0xFFFF0. Native: the same quad textured from the source's surface (at the display scale), at a
// marker in that place; on the GS it went to GS memory at 1x (and the frame with it). NFS_NATIVE_DOWNSAMPLE=0: the PS2 path.
bool replace_downsample_sprite(ps2::Cpu &c) {
    static const bool on = [] { const char *e = std::getenv("NFS_NATIVE_DOWNSAMPLE"); return !(e && *e == '0'); }();
    if (!on) return fall("NFS_NATIVE_DOWNSAMPLE=0");
    // The car select's soft look (the 2nd car pass blended over the frame, offset: the game's "multisample") is left
    // out by default (the lead, 2026-11-09); NFS_CAR_BLUR=1 draws it. The packet and its marker are written as with the
    // blur, only the marker draws nothing, so the game's memory is the same either way (returning early changed it)
    static const bool blur = [] { const char *e = std::getenv("NFS_CAR_BLUR"); return e && *e == '1'; }();
    const std::uint32_t chain = c.r[4].w[0];
    const guest::eRenderTarget dest{c.r[5].w[0]}, src{c.r[6].w[0]};
    const std::int32_t dx = static_cast<std::int32_t>(c.r[7].w[0]), dy = static_cast<std::int32_t>(c.r[8].w[0]);
    const std::int32_t du = static_cast<std::int32_t>(c.r[9].w[0]), dv = static_cast<std::int32_t>(c.r[10].w[0]);
    const std::uint32_t blend_bits = c.r[11].w[0];
    const std::uint32_t sp = c.r[29].w[0];
    const std::uint32_t alpha = guest::rd<std::uint32_t>(sp);  // the 9th argument: on the stack
    if (!chain || !dest || !src) return fall("no chain / targets");
    static const bool trace = [] { const char *v = std::getenv("NFS_ENV_LOG"); return v && *v == '2'; }();
    static int traced = 0;
    if (trace && traced++ < 60) {  // NFS_ENV_LOG=2 (H52): the targets involved (render target 6 draws the 2nd car pass)
        const guest::eRenderTarget rt6{kRenderTargets + 6 * guest::eRenderTarget::kSize};
        std::fprintf(stderr, "[envt] downsample sprite: dest id %u FBP %X, src id %u FBP %X (%dx%d), rt 6 FBP %X; d %d,%d uv %d,%d blend %02X fix %u\n",
                     guest::rd<std::uint32_t>(dest.a), dest.FrameAddress(), guest::rd<std::uint32_t>(src.a), src.FrameAddress(), src.ScissorW(),
                     src.ScissorH(), rt6.FrameAddress(), dx, dy, du, dv, blend_bits, alpha);
    }
    const std::uint32_t context = guest::rd<std::uint32_t>(dest.a + 0x80);  // DrawContextData[1]
    if (!context) return fall("no draw context");
    const std::int32_t dw = dest.ScissorW(), dh = dest.ScissorH(), sw = src.ScissorW(), sh = src.ScissorH();
    const std::int32_t x0 = (0x800 - (dw >> 1)) * 16 + dx, y0 = (0x800 - (dh >> 1)) * 16 + dy;
    const std::int32_t x1 = (0x800 - (dw >> 1) + dw) * 16 + dx, y1 = (0x800 - (dh >> 1) + dh) * 16 + dy;
    const std::int32_t u0 = du, v0 = dv, u1 = sw * 16 + du, v1 = sh * 16 + dv;
    const float tw = static_cast<float>(src.FrameWidth()), th = static_cast<float>(src.FrameHeight());
    if (tw <= 0 || th <= 0) return fall("source size");
    GpuDraw d;
    const auto vertex = [&](std::int32_t x, std::int32_t y, std::int32_t u, std::int32_t v) {
        GpuDraw::PolyVertex p;
        p.x = static_cast<float>(x) / 16.0f, p.y = static_cast<float>(y) / 16.0f, p.z = static_cast<float>(0xFFFF0);
        p.s = static_cast<float>(u) / 16.0f / tw, p.t = static_cast<float>(v) / 16.0f / th;  // FST texel 12.4, as 0..1 of the texture
        p.r = p.g = p.b = p.a = 0x80;
        return p;
    };
    d.poly = {vertex(x0, y0, u0, v0), vertex(x0, y1, u0, v1), vertex(x1, y0, u1, v0), vertex(x1, y1, u1, v1)};
    d.vram_texture = {static_cast<float>(src.FrameAddress() * 32), static_cast<float>(src.FrameWidth() / 64), static_cast<float>(src.FrameMode()), tw, th};
    d.blend = true;
    d.poly_texture = prepare_blend_texture(blend_bits & 0xFFu, alpha & 0xFFu);
    // the packet: the dest's draw context (REF), then a NEXT tag with the marker (GIF: NLOOP 1, EOP, A+D; id -> 0x7F)
    const std::uint32_t pos = (guest::rd<std::uint32_t>(kCurrentBufferPos) + 15u) & ~15u;
    if (pos + 64u > guest::rd<std::uint32_t>(kCurrentBufferEnd)) return fall("frame memory full");
    std::uint32_t id;
    {
        std::lock_guard lock(g_mutex);
        id = g_next_id++;
        if (g_next_id == 0) g_next_id = 1;
    }
    {
        std::vector<GpuDraw> draws;
        if (blur) draws.push_back(std::move(d));
        put_draws(id, std::move(draws));
    }
    if (list::drawing()) {  // (H132 step 2) the picture's list: the context and the record, nothing into the chain
        list::chain_packet(context, 14), list::chain_marker(id);
        align_frame_memory();
        ++g_replaced;
        return true;
    }
    wr32(kCurrentBufferPos, pos + 64u);
    wr64(pos, static_cast<std::uint64_t>(context) << 32 | 0x3000000Eull);  // REF the draw context, 14 qwords
    wr32(pos + 8, 0x13000000u), wr32(pos + 12, 0x5000000Eu);           // FLUSHA, DIRECT 14
    wr64(pos + 16, 0x20000002ull);                                     // NEXT, 2 qwords
    wr32(pos + 24, 0x13000000u), wr32(pos + 28, 0x50000002u);          // FLUSHA, DIRECT 2
    wr64(pos + 32, 0x1000000000008001ull);                             // NLOOP 1 | EOP | NREG 1
    wr64(pos + 40, 0xEull);                                            // A+D
    wr64(pos + 48, id);
    wr64(pos + 56, kGsNop);
    list::chain_packet(context, 14), list::chain_marker(id);  // (H132) the native picture list
    set_gpr(c, 4, chain);
    set_gpr(c, 5, pos);
    set_gpr(c, 6, pos + 16);
    { const ps2::NoUnwind hold; ps2::call(c, kDmaChainAdd, 32); }  // eDmaChain::Add(chain, start, end): as the game's (its NEXT tag linked on)
    ++g_replaced;
    return true;
}

// CreateBackEnvMap(int face, eRenderTarget *source_target, eRenderTarget *dest_target) (0x00118860): the same for the
// back view (eEnvMap view 2, faces 0-3, BackReflectionSamples), which the game hands to the GS as raw data
// (eDmaDataList::AddData type 4 into the face texture's list for dest_target: the last emulated draw of a race, H15b).
// NFS_NATIVE_BACK_ENV_MAP=0: the PS2 path.
bool replace_create_back_env_map(ps2::Cpu &c) {
    static const bool on = [] { const char *e = std::getenv("NFS_NATIVE_BACK_ENV_MAP"); return !(e && *e == '0'); }();
    if (!on) return fall("NFS_NATIVE_BACK_ENV_MAP=0");
    return env_map_quads(c, kBackReflectionSamples, 4, 6);
}

// eEndStrip (0x001109F8): the immediate-mode strip eBeginStrip / eAddVertex / eAddColour / eAddUV built (car extras,
// rain splashes, exEndStrip batches): a VU1 strip like ePoly::Render3D's (flags semi | 0x200, unlit, the strip's
// local_to_world), vertices x4 y4 z4 per group of 4 (padded), then one colour word each, then UV pairs stored (u, v)
// and (v, u) alternately. Native: its triangles as world quads; returns eEndStrip's true in v0.
constexpr std::uint32_t kEsDataVertexTop = game::es_data_vertex_top, kEsTextureInfo = game::es_texture_info, kEsLocalToWorld = game::es_local_to_world;
constexpr std::uint32_t kEsDataStart = game::es_data_start;

bool replace_end_strip(ps2::Cpu &c) {
    const std::uint32_t start = guest::rd<std::uint32_t>(kEsDataStart), top = guest::rd<std::uint32_t>(kEsDataVertexTop);
    const guest::TextureInfo texture{guest::rd<std::uint32_t>(kEsTextureInfo)};
    const std::uint32_t local_to_world = guest::rd<std::uint32_t>(kEsLocalToWorld);
    const std::uint32_t view = guest::rd<std::uint32_t>(kCurrentStuffView);
    const guest::eRenderTarget target{guest::rd<std::uint32_t>(kCurrentRenderTarget)};
    if (!start || !top || !texture || !local_to_world || !view || !target) return fall("no strip / texture / matrix / view");
    const int n = static_cast<int>(guest::rd<std::uint32_t>(start + 4) & 0xFFFF);  // eBeginStrip's nVert
    if (n < 3 || n > 1024) return fall("vertex count");
    const std::uint32_t padded = (static_cast<std::uint32_t>(n) + 3u) & ~3u;
    const std::uint32_t colours = top + (padded * 3 + 1) * 4, uvs = colours + (padded + 1) * 4;
    const std::uint32_t ws = guest::eView{view}.WorldScreenMatrix().a, wv = guest::eView{view}.WorldViewMatrix().a;
    if (!ws) return fall("no view matrix");
    thread_local std::vector<GpuDraw::PolyVertex> verts;  // (H71: no allocation per strip)
    verts.resize(static_cast<std::size_t>(n));
    for (int k = 0; k < n; ++k) {
        const std::uint32_t group = top + static_cast<std::uint32_t>(k / 4) * 48u + static_cast<std::uint32_t>(k % 4) * 4u;
        GpuDraw::PolyVertex &v = verts[k];
        v.x = guest::rd<float>(group), v.y = guest::rd<float>(group + 16), v.z = guest::rd<float>(group + 32);
        const std::uint32_t col = guest::rd<std::uint32_t>(colours + static_cast<std::uint32_t>(k) * 4u);
        v.r = col & 0xFF, v.g = (col >> 8) & 0xFF, v.b = (col >> 16) & 0xFF, v.a = (col >> 24) & 0xFF;
        const float a = guest::rd<float>(uvs + static_cast<std::uint32_t>(k) * 8u), b = guest::rd<float>(uvs + static_cast<std::uint32_t>(k) * 8u + 4u);
        v.s = (k & 1) ? b : a, v.t = (k & 1) ? a : b;
    }
    if (ground_sun::on()) {  // (H157, the lead: "lets not have the shadows overlap and look extra dark") a car's own shadow takes only the sun the baked one left
        char name[25] = {};
        for (int k = 0; k < 24; ++k) name[k] = static_cast<char>(texture.DebugName(k));
        static const bool tell = std::getenv("NFS_STRIP_NAMES") != nullptr;
        static std::set<std::string> told;
        if (tell && told.insert(name).second) std::fprintf(stderr, "[strip] %s at %.1f %.1f %.1f alpha %d\n", name, verts[0].x, verts[0].y, verts[0].z, verts[0].a);
        if (std::strstr(name, "SHAD") && !std::strstr(name, "TIREMARK"))
            for (GpuDraw::PolyVertex &v : verts) v.a = static_cast<std::uint8_t>(static_cast<float>(v.a) * ground_sun::car_shadow(v.x, v.y, v.z) + 0.5f);
    }
    GpuDraw d;
    d.poly.reserve(static_cast<std::size_t>((n - 1) / 2) * 4);  // (H71: one allocation, not one per doubling)
    for (int k = 0; k + 2 < n; k += 2) {  // triangles (k, k+1, k+2), (k+1, k+2, k+3) as one quad
        d.poly.push_back(verts[k]);
        d.poly.push_back(verts[k + 1]);
        d.poly.push_back(verts[k + 2]);
        d.poly.push_back(verts[std::min(k + 3, n - 1)]);  // odd tail: a degenerate second triangle
    }
    d.poly_world = true;
    g_packs = {guest::rd<std::uint32_t>(target.a + 0x8C), guest::rd<std::uint32_t>(target.a + 0x90), guest::rd<std::uint32_t>(target.a + 0x94)};
    const Mat ls = mul(read_mat(local_to_world), read_mat(ws));
    const Mat lc = g_packs[0] ? mul(read_mat(local_to_world), read_mat(g_packs[0] + game::MatrixPack_WorldClip)) : ls;
    std::copy(ls.begin(), ls.end(), d.local_screen.begin());
    std::copy(lc.begin(), lc.end(), d.local_clip.begin());
    const bool sorted = texture.ApplyAlphaSorting() != 0;
    if (sorted && target.IgnoreAlphaTextures()) {
        set_gpr(c, 2, 0);  // eEndStrip: nothing attached
        return true;
    }
    GpuDraw::Shade shade;
    const bool front_end = guest::rd<std::int32_t>(kCurrentGameFlowState) == 3;
    shade.clip_screen = !g_packs[0] ? std::array<float, 8>{1, 1, 1, 1, 0, 0, 0, 0} : pack_clip_screen(sorted ? (front_end ? 1 : 0) : texture.BiasLevel());
    d.shade.push_back(shade);
    d.blend_info = ready(world_blend(view, local_to_world, false));  // H22
    d.poly_texture = prepare_texture(texture.a);
    d.blend = texture.IsAnySemitransparencyFlag() != 0;
    d.blend_writes_z = texture.bWriteZ() != 0;
    d.fx_caller = c.r[31].w[0];
    float sort_z = 0;  // eEndStrip: vertex 0 through WorldViewMatrix (without local_to_world)
    if (wv) {
        const Mat m = read_mat(wv);
        sort_z = verts[0].x * m[2] + verts[0].y * m[6] + verts[0].z * m[10] + m[14];
    }
    const bool snap = scene::enabled();
    GpuDraw copy;
    if (snap) copy = d;
    std::vector<GpuDraw> draws;
    draws.reserve(1);
    draws.push_back(std::move(d));
    if (!attach_marker(c, texture.a, sort_z, std::move(draws))) return false;
    if (snap) scene::add_item(scene::kStrip, c.r[31].w[0], false, texture.a, c.r[29].w[0], local_to_world, std::move(copy));
    set_gpr(c, 2, 1);  // eEndStrip returns true
    ++g_replaced;
    return true;
}

// eAttachDepthIntoAlpha(eDmaChain *, uint32 palette_vram) (0x00118E28), called by eDisplayFrame before eAttachFog and
// eAttachDepthOfField, which run only when it returns non-zero. The game's fog copies Z bits into frame alpha and then
// draws the frame as an 8-bit indexed texture through each view's fog palette, blended over it. Native: per active
// view on the main frame, its palette (the game's CreateFogPalette, un-swizzled from CSM1) and fog mode ALPHA register
// go to a fog pass at a marker appended to the DMA chain here; returning 0 skips the game's fog and depth of field.
// Depth of field with something to do (DepthOfField) keeps the PS2 path for all three.
int g_fog_shift = [] {
    const char *v = std::getenv("NFS_NATIVE_FOG_SHIFT");  // which Z bits index the palette (debugging)
    return v ? std::atoi(v) : 8;
}();

// F6 / R1 (the window, live): the fog to judge it by eye (the lead: three states). 0 native (the default) -> 3 native at
// half strength (the fog pass's blend weight halved: palette alpha, or FIX when the fog mode blends by FIX) -> 2 none
// (eDisplayFrame told to skip fog and depth of field, as the native path does, with no fog drawn); 1 the game's own
// passes only from NFS_NATIVE_FOG=0 (the next press goes on to none). Render only.
std::atomic<int> g_fog_mode{-1};

int fog_mode() {
    int m = g_fog_mode.load();
    if (m < 0) {  // NFS_NATIVE_FOG=0 starts on the game's own fog
        const char *v = std::getenv("NFS_NATIVE_FOG");
        m = v && *v == '0' ? 1 : 0;
        g_fog_mode = m;
    }
    return m;
}

void cycle_fog() {
    const int now = fog_mode();
    const int m = now == 0 ? 3 : now == 3 ? 2 : 0;
    g_fog_mode = m;
    static const char *const names[4] = {"native", "the game's own", "off", "native at half strength"};
    std::fprintf(stderr, "[fog] F6: %s\n", names[m]);
}

bool replace_depth_into_alpha(ps2::Cpu &c) {
    const int mode = fog_mode();
    const bool mode_now_half = mode == 3;
    const std::uint32_t chain = c.r[4].w[0];
    if (mode == 2 && chain) {  // F6 off: no fog (nor depth of field) at all
        set_gpr(c, 2, 0);
        return true;
    }
    if (mode == 1 || !chain || !guest::rd<std::int32_t>(kEnableDepthIntoAlpha) || !guest::rd<std::int32_t>(kDrawFog)) return false;
    if (guest::rd<std::int32_t>(kDrawDepthOfField) && guest::rd<std::int32_t>(kDepthOfField)) return fall("depth of field");
    const guest::eRenderTarget main{guest::rd<std::uint32_t>(kMainDraw0Context)};
    if (!main) return fall("no main render target");
    std::vector<GpuDraw> draws;
    // the player views 1..3, then players 3 / 4's (H109: views 10 / 11, views4.cpp; their palettes in the reserve)
    for (std::uint32_t slot = 1; slot <= 3 + 2; ++slot) {
        const std::uint32_t extra = slot > 3 ? native::views4::fog_view(static_cast<int>(slot) - 4) : 0;
        if (slot > 3 && !extra) continue;
        const guest::eView view{extra ? extra : kEViews + slot * guest::eView::kSize};
        const guest::eRenderTarget target = view.pRenderTarget0();
        if (!view.Active() || !target || !target.Active() || target.FrameAddress() != main.FrameAddress()) continue;
        const std::uint32_t palette = extra ? native::players::kFogPalettes + (slot - 4) * 0x400u : kFogPalette + (slot - 1) * 0x400u;
        set_gpr(c, 4, view.a);
        set_gpr(c, 5, palette);
        { const ps2::NoUnwind hold; ps2::call(c, kCreateFogPalette, 32); }
        GpuDraw d;
        d.is_fog = true;
        d.fog = std::make_shared<GpuDraw::Fog>();
        GpuDraw::Fog &f = *d.fog;
        for (std::uint32_t i = 0; i < 256; ++i) {  // CSM1 stores entries 8-15 and 16-23 of each 32 swapped
            const std::uint32_t stored = (i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1);
            f.palette[i] = guest::rd<std::uint32_t>(palette + stored * 4u);
        }
        if (native::night::on()) {  // (RAY_TRACING_PLAN.md 37) the fog's colour as the night world's
            const std::array<float, 3> &w = native::night::world();
            for (std::uint32_t &e : f.palette) {
                std::uint32_t out = e & 0xFF000000u;
                for (int k = 0; k < 3; ++k)
                    out |= static_cast<std::uint32_t>(std::min(255.0f, static_cast<float>((e >> (8 * k)) & 0xFFu) * w[static_cast<std::size_t>(k)] + 0.5f)) << (8 * k);
                e = out;
            }
        }
        const std::uint32_t mode = static_cast<std::uint32_t>(guest::rd<std::int32_t>(slot == 1 ? kFogMode1 : kFogMode2)) & 3u;
        const std::uint32_t info = kFogModeInfos + mode * 0x20u;
        for (int k = 0; k < 4; ++k) f.blend[k] = guest::rd<std::uint8_t>(info + static_cast<std::uint32_t>(k)) & 3u;
        f.fix = guest::rd<std::uint8_t>(info + 4);
        if (mode_now_half) {  // F6 / R1 half strength: the blend weight (C: palette alpha As, or FIX) halved
            if (f.blend[2] == 2) f.fix >>= 1;
            else if (f.blend[2] == 0)
                for (std::uint32_t &e : f.palette) e = (e & 0x00FFFFFFu) | ((e >> 25) << 24);
        }
        f.frame[0] = static_cast<std::uint32_t>(target.FrameAddress()) * 32u, f.frame[1] = static_cast<std::uint32_t>(target.FrameWidth()) / 64u;
        f.frame[2] = static_cast<std::uint32_t>(target.FrameMode());
        f.zbuf[0] = static_cast<std::uint32_t>(target.ZBufferAddress()) * 32u, f.zbuf[1] = 0x30u | (static_cast<std::uint32_t>(target.ZBufferMode()) & 0xFu);
        f.zbuf[2] = static_cast<std::uint32_t>(g_fog_shift);
        f.rect[0] = static_cast<std::uint32_t>(target.ScissorX()), f.rect[1] = static_cast<std::uint32_t>(target.ScissorY());
        f.rect[2] = static_cast<std::uint32_t>(target.ScissorW()), f.rect[3] = static_cast<std::uint32_t>(target.ScissorH());
        if (scene::enabled()) scene::add_item(scene::kFog, slot, false, 0, c.r[29].w[0], 0, d);  // per view slot
        draws.push_back(std::move(d));
    }
    if (draws.empty()) return fall("no fog view");
    // the marker in the chain: a CNT DMA tag (2 qwords) with VIF DIRECT 2, the A+D marker packet, then the tail tag
    // eDmaChain::Add links to next
    const std::uint32_t pos = (guest::rd<std::uint32_t>(kCurrentBufferPos) + 15u) & ~15u;
    if (pos + 64u > guest::rd<std::uint32_t>(kCurrentBufferEnd)) return fall("frame memory full");
    wr32(kCurrentBufferPos, pos + 64u);
    std::uint32_t id;
    {
        std::lock_guard lock(g_mutex);
        id = g_next_id++;
        if (g_next_id == 0) g_next_id = 1;
    }
    put_draws(id, std::move(draws));
    if (list::drawing()) {  // (H132 step 2) the picture's list: the record, nothing into the chain
        list::chain_marker(id);
        wr32(kCurrentBufferPos, pos);  // (the 64 bytes taken above: given back)
        set_gpr(c, 2, 0);
        ++g_replaced;
        return true;
    }
    wr64(pos, 0x10000002ull);             // DMA CNT, 2 qwords
    wr64(pos + 8, 0x5000000200000000ull); // VIF NOP, DIRECT 2
    wr64(pos + 16, 0x1000000000008001ull);
    wr64(pos + 24, 0xEull);
    wr64(pos + 32, id);
    wr64(pos + 40, kGsNop);
    wr64(pos + 48, 0);
    wr64(pos + 56, 0);
    list::chain_marker(id);  // (H132) the native picture list
    set_gpr(c, 4, chain);
    set_gpr(c, 5, pos);
    set_gpr(c, 6, pos + 48u);
    { const ps2::NoUnwind hold; ps2::call(c, kDmaChainAdd, 32); }
    set_gpr(c, 2, 0);  // eDisplayFrame then skips eAttachFog / eAttachDepthOfField
    ++g_replaced;
    return true;
}

// A render target's ClearZBufferData packet: one GIF packet whose register writes end in an untextured, unblended
// sprite. Out: the sprite (colour, Z, corners) and the packet's other register writes as A+D pairs (value, register),
// PRIM among them, in order; kick = how many of them come before the sprite's last vertex. False for anything else.
bool parse_clear(std::uint32_t at, std::uint32_t qwc, GpuDraw::Clear &out, std::vector<std::pair<std::uint64_t, std::uint64_t>> &state,
                 std::size_t &kick) {
    const std::uint32_t end = at + qwc * 16u;
    std::uint64_t prim = ~0ull;
    int vertices = 0;
    const auto reg = [&](std::uint64_t r, std::uint64_t v) {
        switch (r) {
        case 0x00: prim = v, state.emplace_back(v, r); return true;
        case 0x01: out.rgba = static_cast<std::uint32_t>(v); return true;
        case 0x05: case 0x0D:  // XYZ2 / XYZ3
            if (vertices == 0) out.x0 = v & 0xFFFFu, out.y0 = (v >> 16) & 0xFFFFu;
            else out.x1 = v & 0xFFFFu, out.y1 = (v >> 16) & 0xFFFFu;
            out.z = static_cast<std::uint32_t>(v >> 32);
            if (++vertices == 2) kick = state.size();
            return true;
        case 0x02: case 0x03: case 0x04: case 0x0C: return false;  // ST, UV, XYZF: not a plain clear
        default: state.emplace_back(v, r); return true;
        }
    };
    for (std::uint32_t p = at; p < end;) {
        const std::uint64_t tag = guest::rd<std::uint64_t>(p), regs = guest::rd<std::uint64_t>(p + 8);
        const std::uint32_t nloop = tag & 0x7FFFu, flg = (tag >> 58) & 3u, nreg = (tag >> 60) ? (tag >> 60) : 16u;
        if (flg != 0) return false;  // PACKED only
        if ((tag >> 46) & 1u) reg(0x00, (tag >> 47) & 0x7FFu);  // PRE: PRIM from the tag
        p += 16;
        for (std::uint32_t i = 0; i < nloop; ++i)
            for (std::uint32_t j = 0; j < nreg; ++j, p += 16) {
                if (p >= end) return false;
                const std::uint64_t lo = guest::rd<std::uint64_t>(p), hi = guest::rd<std::uint64_t>(p + 8);
                const std::uint32_t r = (regs >> (j * 4)) & 0xFu;
                bool ok = true;
                if (r == 0xE) ok = reg(hi & 0xFF, lo);
                else if (r == 0x1) ok = reg(0x01, (lo & 0xFF) | ((lo >> 32) & 0xFF) << 8 | (hi & 0xFF) << 16 | ((hi >> 32) & 0xFF) << 24);
                else if (r == 0x5) ok = reg(0x05, (lo & 0xFFFF) | ((lo >> 32) & 0xFFFF) << 16 | ((hi >> 4) & 0xFFFFFFFFull) << 32);
                else if (r == 0x0) ok = reg(0x00, lo & 0x7FF);
                else if (r != 0xF) ok = false;  // NOP
                if (!ok) return false;
            }
        if ((tag >> 15) & 1u) break;  // EOP
    }
    // a sprite, no texture, no blend (PRIM TME bit 4, ABE bit 6)
    return vertices == 2 && (prim & 7u) == 6u && !(prim & 0x50u);
}

thread_local bool g_in_draw_environment = false;
thread_local bool g_in_test_set = false;

bool replace_test_set(ps2::Cpu &c) {
    if (g_in_test_set) return false;  // the call below: the game's own code
    const std::uint32_t start = guest::rd<std::uint32_t>(kCurrentBufferPos);
    g_in_test_set = true;
    { const ps2::NoUnwind hold; ps2::call(c, kAttachTestSet, 32); }
    g_in_test_set = false;
    const std::uint32_t end = guest::rd<std::uint32_t>(kCurrentBufferPos);
    if (end <= start || end - start > 0xFD0u) return true;
    // its packet: A+D writes of 0 to the GS registers 0x00..0xFF in order (a known state each frame). XYZF2 / XYZ2
    // kick two points (PRIM 0, before XYOFFSET is reset: off-screen) and 0x7F is the native marker register: those
    // three go to 0x7E, an unused register the packet writes anyway
    for (std::uint32_t q = start + 0x20; q + 16 <= end; q += 16) {
        const std::uint64_t r = guest::rd<std::uint64_t>(q + 8);
        if (r == 0x04 || r == 0x05 || r == kGsNop) wr64(q + 8, 0x7E);
    }
    list::chain_tags(start, end);  // (H132) the native picture list: every register 0
    if (const std::uint64_t marker = list::picture_marker()) {  // (step 2) the picture's one marker: the list is composed here
        for (std::uint32_t q = start + 0x20; q + 16 <= end; q += 16)
            if (guest::rd<std::uint64_t>(q + 8) == 0x7E) {
                wr64(q, marker), wr64(q + 8, kGsNop);
                break;
            }
    }
    return true;
}

bool replace_draw_environment(ps2::Cpu &c) {
    if (g_in_draw_environment) return false;  // the call below: the game's own code
    const std::uint32_t chain = c.r[4].w[0];
    const std::uint32_t start = guest::rd<std::uint32_t>(kCurrentBufferPos);
    g_in_draw_environment = true;
    // every game call from here holds the preemption (NoUnwind): unwound inside, the call ends early and we go on as if
    // it had run. Found 2026-11-09 (FINDING 4): AttachDrawEnvironment's tail call to eDmaChain::Add was dropped, the
    // frame's clears were never linked in, the car select showed the 2nd car target's parked textures and a black car
    { const ps2::NoUnwind hold; ps2::call(c, kAttachDrawEnvironment, 32); }
    g_in_draw_environment = false;
    const std::uint32_t end = guest::rd<std::uint32_t>(kCurrentBufferPos);
    if (end <= start || end - start > 0x2A0u) return true;  // allocation failed: nothing attached
    std::vector<std::uint32_t> marker_writes;  // where each clear's marker is written
    // its packet: CALL / REF tags (qwc 8, VIF DIRECT 8) to each target's ClearZBufferData; each becomes a REF to a
    // marker packet with the clear's register writes, then the marker
    for (std::uint32_t q = start; q + 16 <= end; q += 16) {
        const std::uint64_t d0 = guest::rd<std::uint64_t>(q);
        if ((d0 & 0xFFFFFFFFull) != 0x30000008ull || guest::rd<std::uint32_t>(q + 12) != 0x50000008u) continue;
        GpuDraw d;
        d.is_clear = true;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> state;
        std::size_t kick = 0;
        if (!parse_clear(static_cast<std::uint32_t>(d0 >> 32), 8, d.clear, state, kick)) continue;
        const std::uint32_t nloop = static_cast<std::uint32_t>(state.size()) + 1, size = 16u + nloop * 16u;
        const std::uint32_t pos = (guest::rd<std::uint32_t>(kCurrentBufferPos) + 15u) & ~15u;
        if (pos + size > guest::rd<std::uint32_t>(kCurrentBufferEnd)) break;
        wr32(kCurrentBufferPos, pos + size);
        if (scene::enabled()) scene::add_item(scene::kClear, c.r[31].w[0], false, 0, c.r[29].w[0], 0, d);
        std::uint32_t id;
        {
            std::lock_guard lock(g_mutex);
            id = g_next_id++;
            if (g_next_id == 0) g_next_id = 1;
        }
        {
            std::vector<GpuDraw> one;
            one.push_back(std::move(d));
            put_draws(id, std::move(one));
        }
        wr64(pos, 0x1000000000008000ull | nloop);  // A+D, EOP
        wr64(pos + 8, 0xEull);
        std::uint32_t p = pos + 16;
        state.insert(state.begin() + static_cast<std::ptrdiff_t>(kick), {id, kGsNop});  // the marker where the sprite was drawn
        for (const auto &[value, r] : state) {
            if (r == kGsNop) marker_writes.push_back(p);
            wr64(p, value), wr64(p + 8, r), p += 16;
        }
        wr64(q, static_cast<std::uint64_t>(pos) << 32 | 0x30000000ull | (size / 16));
        wr32(q + 12, 0x50000000u | (size / 16));
        ++g_replaced;
    }
    (void)chain;
    list::chain_tags(start, end);  // (H132) the native picture list: its register writes, each target's context and clear
    if (list::drawing())  // (step 2) the clears are the list's records: their markers out of the stream
        for (const std::uint32_t p : marker_writes) wr64(p + 8, 0x7E);
    return true;
}

// (2026-12-22, the lead: "the black lines beside the game's text") FlailerTextChunk::RenderCharacter gives a letter's quad the texels x + 0.5 .. x + width + 0.5
// of its font's page (tTTGlyph; the same down): at the PS2's size, a pixel a texel, its last pixel is the letter's own last column; drawn larger, the pixels
// after that one blend into the column past it - the next letter's black outline. Such a quad is cut where its last own column's (row's) centre is, and the
// rest holds that column (row), as hud_label.cpp's shader does. In place: d.poly's one quad (strip order: top left, top right, bottom left, bottom right)
// becomes up to 4. NFS_TEXT_EDGE=0: as the game has it.
struct Letter {
    float x = 0, y = 0, right = 0, bottom = 0;  // texels: its rectangle's corner; the centres of its last own column and row
};
struct FontPage {
    std::uint32_t font = 0, glyphs = 0;
    std::int32_t count = 0;
    float width = 0, height = 0;  // texels (t2w, t2h)
    std::vector<Letter> letters;
};
// the loaded font drawn from this TextureInfo (Font::LoadedFonts, asked once a frame; the letters read once a font), null: none
const FontPage *font_page(std::uint32_t texture) {
    static std::unordered_map<std::uint32_t, FontPage> pages;  // by TextureInfo
    static std::uint64_t frame = ~0ull;
    if (const std::uint64_t now = ps2::frame_count(); now != frame) {
        frame = now;
        position_zero::install();  // (its glyph in the big digits' table before they are laid out next)
        std::unordered_map<std::uint32_t, FontPage> loaded;
        int guard = 0;
        for (std::uint32_t f = guest::rd<std::uint32_t>(game::Font_LoadedFonts); f && f != game::Font_LoadedFonts && guard < 64; f = guest::rd<std::uint32_t>(f), ++guard) {
            const std::uint32_t header = guest::rd<std::uint32_t>(f + 0x408), info = guest::rd<std::uint32_t>(f + 0x414);
            if (!header || !info) continue;
            FontPage p{f, guest::rd<std::uint32_t>(f + 0x40C), guest::rd<std::int32_t>(header + 0xC), guest::rd<float>(f + 0x418), guest::rd<float>(f + 0x41C), {}};
            if (!p.glyphs || p.count <= 0 || p.count > 1024 || !(p.width > 0) || !(p.height > 0)) continue;
            if (const auto old = pages.find(info); old != pages.end() && old->second.font == p.font && old->second.glyphs == p.glyphs && old->second.count == p.count) p.letters = std::move(old->second.letters);
            else
                for (std::int32_t i = 0; i < p.count; ++i) {
                    const std::uint32_t g = p.glyphs + static_cast<std::uint32_t>(i) * 0x20u;
                    const float x = guest::rd<float>(g + 0x4), y = guest::rd<float>(g + 0x8), w = guest::rd<float>(g + 0xC), h = guest::rd<float>(g + 0x10);
                    if (w > 0 && h > 0) p.letters.push_back({x, y, x + std::ceil(w) - 0.5f, y + std::ceil(h) - 0.5f});
                }
            loaded.emplace(info, std::move(p));
        }
        pages = std::move(loaded);
        static const bool font_log = std::getenv("NFS_FONT_LOG") != nullptr;  // NFS_FONT_LOG=1: each font's hash, height and characters, once
        static std::set<std::uint32_t> told;
        for (const auto &[info, p] : pages)
            if (font_log && told.insert(p.font).second) {
                std::string have;
                for (int ch = 32; ch < 127; ++ch)
                    if (guest::rd<std::uint32_t>(p.font + 0x8u + static_cast<std::uint32_t>(ch) * 4u)) have += static_cast<char>(ch);
                const std::uint32_t header = guest::rd<std::uint32_t>(p.font + 0x408);
                std::fprintf(stderr, "[font] %08X height %.0f texture %08X: %s\n", guest::rd<std::uint32_t>(header + 0x8), static_cast<double>(guest::rd<float>(p.font + 0x420)), info, have.c_str());
            }
    }
    const auto it = pages.find(texture);
    return it == pages.end() ? nullptr : &it->second;
}

// the letter a quad draws (by the middle of its texels), null: none
const Letter *letter_of(const FontPage &page, const std::vector<GpuDraw::PolyVertex> &q) {
    if (q.size() != 4 || !(q[0].q > 0)) return nullptr;
    const float u = (q[0].s / q[0].q + q[3].s / q[3].q) * 0.5f * page.width, v = (q[0].t / q[0].q + q[3].t / q[3].q) * 0.5f * page.height;
    for (const Letter &l : page.letters)
        if (u >= l.x && u <= l.right + 0.5f && v >= l.y && v <= l.bottom + 0.5f) return &l;
    return nullptr;
}

void hold_letter_edge(std::vector<GpuDraw::PolyVertex> &quad, const FontPage &page, const Letter &l) {
    for (const GpuDraw::PolyVertex &v : quad)
        if (v.q != quad[0].q) return;
    const float q = quad[0].q, s0 = quad[0].s, s1 = quad[3].s, t0 = quad[0].t, t1 = quad[3].t, right = l.right / page.width * q, bottom = l.bottom / page.height * q;
    const float a = s1 > right && s0 < right ? (right - s0) / (s1 - s0) : 1.0f, b = t1 > bottom && t0 < bottom ? (bottom - t0) / (t1 - t0) : 1.0f;
    if (a >= 1.0f && b >= 1.0f) return;
    const std::array<GpuDraw::PolyVertex, 4> c{quad[0], quad[1], quad[2], quad[3]};
    const auto at = [&](float x, float y) {  // the quad's point (0..1 across and down), its texel held at the letter's edge
        const auto mix = [&](float p0, float p1, float p2, float p3) { return (p0 * (1 - x) + p1 * x) * (1 - y) + (p2 * (1 - x) + p3 * x) * y; };
        const auto byte = [&](std::uint8_t GpuDraw::PolyVertex::*m) { return static_cast<std::uint8_t>(mix(c[0].*m, c[1].*m, c[2].*m, c[3].*m) + 0.5f); };
        GpuDraw::PolyVertex v = c[0];
        v.x = mix(c[0].x, c[1].x, c[2].x, c[3].x), v.y = mix(c[0].y, c[1].y, c[2].y, c[3].y);
        v.s = std::min(s0 + (s1 - s0) * x, a < 1.0f ? right : s1), v.t = std::min(t0 + (t1 - t0) * y, b < 1.0f ? bottom : t1);
        v.r = byte(&GpuDraw::PolyVertex::r), v.g = byte(&GpuDraw::PolyVertex::g), v.b = byte(&GpuDraw::PolyVertex::b), v.a = byte(&GpuDraw::PolyVertex::a);
        return v;
    };
    const auto piece = [&](float x0, float x1, float y0, float y1) {
        if (x1 > x0 && y1 > y0) quad.insert(quad.end(), {at(x0, y0), at(x1, y0), at(x0, y1), at(x1, y1)});
    };
    quad.clear();
    piece(0, a, 0, b), piece(a, 1, 0, b), piece(0, a, b, 1), piece(a, 1, b, 1);
}

bool replace_poly_render(ps2::Cpu &c) {
    const guest::ePoly poly{c.r[4].w[0]};
    const guest::TextureInfo texture{c.r[5].w[0]};
    if (!texture) return true;  // ePoly::Render draws nothing without a texture
    if (!poly) return fall("no poly");
    const bool sun = poly.SunPoly() != 0;  // sun polys write their own ALPHA register (AlphaA..D, AlphaFix)
    const guest::eRenderTarget target{guest::rd<std::uint32_t>(kCurrentRenderTarget)};
    if (!target) return fall("no render target");
    if (texture.ApplyAlphaSorting() && target.IgnoreAlphaTextures()) return true;
    // the packet ePoly::Render writes: vertices 0, 1, 3, 2 as a triangle strip, x / y = (vertex [* 2D aspect ratio]
    // + 2048 - scissor / 2) * 16 truncated to whole pixels, GS Z = int(z) (flailer layers through their table)
    const float zmax = target.ZMax();
    const int sw = target.ScissorW(), sh = target.ScissorH();
    if (sun) {  // ePoly::Render clears it for sun polys
        const std::uint32_t at = poly.a + 0x97;
        if ((at & 0xF0000000u) == ps2::kScratchpadBase) ps2::g_spr[at & (ps2::kScratchpadSize - 1)] = 0;
        else ps2::g_ram[at & (ps2::kRamSize - 1)] = 0;
    }
    // (the lead, 2026-12-25: Palm City Night, "remove just the sun that is visible ... the texture that you look at") on the night track the
    // sunset's sun is not drawn: StuffSun's sun quad (its ePoly::Render, release ra 0x001257EC) and StuffSunGlare's glare (ra 0x00125EFC);
    // the sun's place and light (SunPosition) stay. Drawing only: the game's code and state as they are
    if (native::night::on() && (c.r[31].w[0] == 0x001257ECu || c.r[31].w[0] == 0x00125EFCu)) return true;
    const bool flailer = poly.Flailer() != 0, aspect = poly.ApplyAspectRatio() != 0;
    float sx0 = 1e9f, sx1 = -1e9f;  // the quad's x range after the 2D aspect (H51)
    GpuDraw d;
    static const int order[4] = {0, 1, 3, 2};
    for (int k : order) {
        const std::uint32_t v = poly.a + 0x10 + static_cast<std::uint32_t>(k) * 16u;
        float x = guest::rd<float>(v), y = guest::rd<float>(v + 4), z = guest::rd<float>(v + 8);
        if (flailer) {
            const int layer = static_cast<int>(z);
            z = guest::rd<float>(kFlailerLayerToZ + static_cast<std::uint32_t>(layer) * 4u);
            if (static_cast<unsigned>(layer - 0x14) > 4u) z = zmax - z;
        }
        if (aspect) {
            x *= target.AspectRatio2DX(), y *= target.AspectRatio2DY();
            sx0 = std::min(sx0, x), sx1 = std::max(sx1, x);
        } else if (static_cast<float>(sw >> 1) < x) {
            x -= 0.5f;
        }
        const std::uint32_t uv = poly.UVs_addr(k), col = poly.Colours_addr(k);
        const float q = guest::rd<float>(uv + 8);
        GpuDraw::PolyVertex pv;
        pv.x = static_cast<float>(static_cast<std::int32_t>((x + (2048.0f - static_cast<float>(sw >> 1))) * 16.0f) & ~0xF) / 16.0f;
        pv.y = static_cast<float>(static_cast<std::int32_t>((y + (2048.0f - static_cast<float>(sh >> 1))) * 16.0f) & ~0xF) / 16.0f;
        pv.z = static_cast<float>(std::clamp<std::int32_t>(static_cast<std::int32_t>(z), 0, 0xFFFFFF));  // PACKED XYZ2: Z from bit 4, so << 4 is only the encoding
        pv.s = guest::rd<float>(uv), pv.t = guest::rd<float>(uv + 4);
        pv.q = q;
        pv.r = guest::rd<std::uint8_t>(col), pv.g = guest::rd<std::uint8_t>(col + 1), pv.b = guest::rd<std::uint8_t>(col + 2), pv.a = guest::rd<std::uint8_t>(col + 3);
        d.poly.push_back(pv);
    }
    if (!stq_quad(d.poly.data())) return fall("Q: NaN or mixed signs");
    d.blend = texture.IsAnySemitransparencyFlag() != 0;  // the packet's PRIM ABE
    // the render target's TEST (AlphaTest 6: ATE on, ATST GREATER, AREF 0) passes no pixel of a quad whose vertex alpha is 0
    // everywhere (the texture's alpha is modulated by it): the GS draws nothing. A blended one is invisible anyway; an
    // opaque one was drawn natively (the car select's thumbnail divider stayed while the car info was up, faded out)
    const bool from_target = texture.a >= kRenderTargetTextureInfos &&
                             (texture.a - kRenderTargetTextureInfos) / guest::TextureInfo::kSize < kNumRenderTargets;
    if (!d.blend && target.AlphaTest() == 6 && !from_target &&
        std::all_of(d.poly.begin(), d.poly.end(), [](const GpuDraw::PolyVertex &v) { return v.a == 0; }))
        return true;
    d.blend_writes_z = texture.bWriteZ() != 0;
    d.fx_caller = c.r[31].w[0];
    const std::uint32_t rt = (texture.a - kRenderTargetTextureInfos) / guest::TextureInfo::kSize;
    bool own_page = false;
    if (texture.a >= kRenderTargetTextureInfos && rt < kNumRenderTargets) {
        // a render target as texture (the rear view mirror): its texels from GS memory, through the blend pass (an
        // opaque one as out = Cs: ALPHA A = B = D = Cs)
        const guest::eRenderTarget source{kRenderTargets + rt * guest::eRenderTarget::kSize};
        d.vram_texture = {static_cast<float>(source.FrameAddress() * 32), static_cast<float>(source.FrameWidth() / 64),
                          static_cast<float>(source.FrameMode()), static_cast<float>(1 << std::clamp<int>(texture.ShiftWidth(), 0, 10)),
                          static_cast<float>(1 << std::clamp<int>(texture.ShiftHeight(), 0, 10))};
        // a SunPoly brings its own ALPHA (DisplayBlendPrevious: Cd + (Cs - Cd) * Ad, the previous frame through the
        // radial blur's alpha mask)
        const std::uint32_t sun_alpha = poly.AlphaA() & 3u | (poly.AlphaB() & 3u) << 2 | (poly.AlphaC() & 3u) << 4 | (poly.AlphaD() & 3u) << 6;
        d.poly_texture = !d.blend ? prepare_blend_texture(0x00, 0)
                         : sun    ? prepare_blend_texture(static_cast<std::uint8_t>(sun_alpha), poly.AlphaFix())
                                  : prepare_blend_texture(static_cast<std::uint8_t>(texture.AlphaBits()), static_cast<std::uint8_t>(texture.AlphaFix()));
        if (!d.blend) d.blend_writes_z = true;
        d.blend = true;
        // (2026-12-23, the lead: "shorten the rendered rear view") the mirror on screen: its last 3 GS pixels on the right cut off (with
        // their part of the picture), where a thin strip of the view showed past the frame's right end
        if (source.FrameAddress() * 32u == 12800u && !d.poly.empty()) {
            float x0 = 1e9f, x1 = -1e9f, s0 = 0.0f, s1 = 0.0f;
            for (const GpuDraw::PolyVertex &v : d.poly) {
                if (v.x < x0) x0 = v.x, s0 = v.s;
                if (v.x > x1) x1 = v.x, s1 = v.s;
            }
            constexpr float kCut = 3.0f;
            if (x1 - x0 > 4.0f * kCut)
                for (GpuDraw::PolyVertex &v : d.poly)
                    if (v.x >= x1 - 0.01f) v.s -= (s1 - s0) * kCut / (x1 - x0), v.x -= kCut;
        }
    } else if (sun) {
        const std::uint32_t alpha = poly.AlphaA() & 3u | (poly.AlphaB() & 3u) << 2 | (poly.AlphaC() & 3u) << 4 | (poly.AlphaD() & 3u) << 6;
        d.poly_texture = prepare_texture_with_alpha(texture.a, alpha, poly.AlphaFix());
    } else {
        d.poly_texture = prepare_texture(texture.a);
        // (M-102) S1's event panel in blue: the game's green "unlocked" panel (SPEED_EVENT_PANEL_UNLOCKED) with green and
        // blue swapped while S1's leaf draws ((0, 80, 0) green -> (0, 0, 80) blue, the game's own shading kept)
        // (2026-12-22) and the Hot Pursuit tree's star badge, PURSUIT_EVENT_PANEL_UNLOCKED, for its new events (the lead's R1: green)
        static const auto name_hash = [](const char *k) {
            std::uint32_t h = 0xFFFFFFFFu;
            for (; *k; ++k) h = h * 33u + static_cast<std::uint8_t>(*k);
            return h;
        };
        static const std::uint32_t panel_unlocked = name_hash("SPEED_EVENT_PANEL_UNLOCKED"), pursuit_unlocked = name_hash("PURSUIT_EVENT_PANEL_UNLOCKED");
        // (2026-12-23) the rear-view mirror's mask: black, its alpha the mirror's rounded shape (INGAMEB). It shapes the mirror: the
        // renderer writes its alpha into the mirror's picture, which the mirror's screen quad is then shown through (the corners
        // outside the frame were drawn: the lead)
        static const std::uint32_t mirror_mask = name_hash("RVM_MASK");
        if (guest::TextureInfo{texture.a}.NameHash() == mirror_mask) d.mirror_mask = true;
        if (const std::uint32_t hash = guest::TextureInfo{texture.a}.NameHash(); hash == panel_unlocked || hash == pursuit_unlocked) {
            if (native::events::s1_drawing()) d.poly_texture = prepare_texture_swap_gb(texture.a);
            else if (native::events::yellow_drawing()) d.poly_texture = prepare_texture_green_to_yellow(texture.a);  // (H104)
        }
        // (H104) a letter of the event boxes' font (S1's "S"): its glyph lies on our page below the font's texture (T >= Q),
        // drawn from that page (event_letters.cpp), its T moved up by the texture's height
        if (guest::TextureInfo{texture.a}.NameHash() == event_letters::kEventNumbersFont &&
            std::all_of(d.poly.begin(), d.poly.end(), [](const GpuDraw::PolyVertex &v) { return v.q > 0.0f && v.t >= v.q; }))
            if (const TextureRef page = event_letters::page(texture.a)) {
                d.poly_texture = page, own_page = true;
                for (GpuDraw::PolyVertex &v : d.poly) v.t -= v.q;
            }
        // (2026-12-22) the race position's 0 (position_zero.cpp): on its page below the big digits' texture, the same way
        if (!own_page && std::all_of(d.poly.begin(), d.poly.end(), [](const GpuDraw::PolyVertex &v) { return v.q > 0.0f && v.t >= v.q; }))
            if (const TextureRef page = position_zero::page(texture.a)) {
                d.poly_texture = page, own_page = true;
                for (GpuDraw::PolyVertex &v : d.poly) v.t -= v.q;
            }
    }
    // (H107, the lead 2026-11-17) a car select tile in its class's colour of the seven (the game's tiles carry the old five
    // in their frame: recoloured, the frame and its corner mark; an own picture below draws its own frame instead)
    if (d.poly_texture && !sun && d.vram_texture[3] <= 0.0f)
        if (const std::uint32_t rgb = new_cars::tile_border(hud_layout::element_name())) d.poly_texture = prepare_texture_frame(texture.a, rgb);
    // (M-91) a picture of our own on this object (the car select's GT4 maker badges): its texture and S / T instead
    static const bool text_edge = [] { const char *v = std::getenv("NFS_TEXT_EDGE"); return !(v && *v == '0'); }();
    const TextureRef game_texture = d.poly_texture;
    bool grow = false, left = false, flat = false;
    if (const TextureRef own = hud_layout::object_picture(hud_layout::element_name(), &grow, &left, &flat)) {
        // (H109, the lead's F9 2026-12-18: thin coloured lines beside the 4-way car select's carousel) the game hides the
        // strip's tiles beyond its arrows under the screen's mask, which is as tall as the game's tile; a spare tile grown to
        // NFS's tile height (grow) pokes out below it there: its frame's bottom edge showed. Not wholly on the strip (2D x outside
        // 118 .. 266, measured from the logged tiles: the first visible at 125, the last ending at ~262): not drawn
        if (grow && hud_layout::element_player() >= 0 && aspect && (sx0 < 118.0f || sx1 > 266.0f)) return true;
        d.poly_texture = own;
        // (the screen 16:9 with --widescreen, else 4:3, over the target's sw x sh GS pixels)
        const float screen = ps2::screen_aspect();  // (16:9 with --widescreen, NFS_ASPECT's, else 4:3)
        if (!flat) hud_layout::fit_picture(d.poly.data(), static_cast<int>(d.poly.size()), own, sw > 0 && sh > 0 ? screen * static_cast<float>(sh) / static_cast<float>(sw) : 1.0f,
                                  std::strncmp(hud_layout::element_name(), "THUMBNAIL_", 10) == 0, grow, left);
    }
    // (H109, the lead 2026-11-18: the right quarters' grid "not faded") the bottom screen's GRID (fading in towards its
    // bottom edge, cut there: its 2-player half has the floor below) as the top screen's (fading out downwards): the top
    // screen's texture rows (T 0.377 .. 0.749 of the same texture) and alphas (10 / 20 at the top, 0 at the bottom)
    if (hud_layout::bottom_grid() && d.poly.size() == 4) {
        float y0 = 1e9f;
        for (const GpuDraw::PolyVertex &v : d.poly) y0 = std::min(y0, v.y);
        int top = 0;
        for (GpuDraw::PolyVertex &v : d.poly) {
            const bool up = v.y <= y0 + 0.5f;
            v.t = (up ? 0.377f : 0.749f) * v.q;
            v.a = up ? static_cast<std::uint8_t>(top++ == 0 ? 10 : 20) : 0;
        }
    }
    // NFS_POLY_LOG=<chunk name>: the TextureInfo and vertices of that UI element's quads (H51: the car info's divider)
    static const char *poly_log = std::getenv("NFS_POLY_LOG");
    if (poly_log && *poly_log && std::strcmp(hud_layout::element_name(), poly_log) == 0) {
        static int told = 0;
        if (told++ < 40)
            std::fprintf(stderr, "[poly] frame %llu %s: test %08X tex %08X alphabits %02X fix %u semi %d writez %d sort %d ignore %d rgba %u %u %u %u z %.0f x %.0f..%.0f name %08X %dx%d y %.1f..%.1f t %.3f..%.3f\n",
                         static_cast<unsigned long long>(ps2::frame_count()), poly_log, static_cast<unsigned>(target.AlphaTest()), texture.a, static_cast<unsigned>(texture.AlphaBits()),
                         static_cast<unsigned>(texture.AlphaFix()), texture.IsAnySemitransparencyFlag() != 0, texture.bWriteZ() != 0,
                         texture.ApplyAlphaSorting() != 0, target.IgnoreAlphaTextures() != 0, d.poly[0].r, d.poly[0].g, d.poly[0].b, d.poly[0].a,
                         static_cast<double>(d.poly[0].z), static_cast<double>(sx0), static_cast<double>(sx1), static_cast<unsigned>(guest::TextureInfo{texture.a}.NameHash()),
                         static_cast<int>(guest::TextureInfo{texture.a}.Width()), static_cast<int>(guest::TextureInfo{texture.a}.Height()),
                         static_cast<double>(std::min(d.poly[0].y, d.poly[2].y)), static_cast<double>(std::max(d.poly[0].y, d.poly[2].y)),
                         static_cast<double>(std::min(d.poly[0].t, d.poly[2].t) / d.poly[0].q), static_cast<double>(std::max(d.poly[0].t, d.poly[2].t) / d.poly[0].q));
    }
    float sort_z = guest::rd<float>(poly.a + 0x18);  // Vertices[0].z, as ePoly::Render keys alpha-sorted polys
    if (flailer) sort_z = guest::rd<float>(kFlailerLayerToZ + static_cast<std::uint32_t>(static_cast<int>(sort_z)) * 4u) - zmax;
    // H51 (--widescreen): placed for 16:9, with its UI element (moved at the element's end) or on its own (now)
    // (H109, 2026-12-19) 3-4 players at 4:3 too: their screens' elements go into the players' views (the lead's F9: at 4:3
    // a selector's READY / Transmission popup covered the whole half - nothing was moved there without --widescreen)
    const bool layout = aspect && ps2::g_options.widescreen,
               in_element = aspect && (layout || native::hud4::placing()) && hud_layout::in_element();
    float qy0 = 1e9f, qy1 = -1e9f;  // the quad's rows (H51: elements on one row are placed together in the front end)
    for (const GpuDraw::PolyVertex &v : d.poly) qy0 = std::min(qy0, v.y), qy1 = std::max(qy1, v.y);
    const bool mirror = texture.a >= kRenderTargetTextureInfos && (texture.a - kRenderTargetTextureInfos) / guest::TextureInfo::kSize < kNumRenderTargets;
    if (layout && !in_element) hud_layout::place_quad(d.poly.data(), 4, sx0, sx1, target.AspectRatio2DX(), sw, mirror);
    // (H109) 3-4 players: a player's track map into its view
    native::hud4::map_quad(&d.poly[0].x, static_cast<int>(d.poly.size()), static_cast<int>(sizeof(GpuDraw::PolyVertex) / sizeof(float)), sw, sh);
    // NFS_HUD4_QUADS=1 (H109 debug): each caller of a 2D quad drawn outside the HUD's elements while 3-4 players race, once
    static const bool quads_log = [] { const char *v = std::getenv("NFS_HUD4_QUADS"); return v && *v == '1'; }();
    if (quads_log && native::hud4::on() && !in_element) {
        static std::set<std::uint32_t> told;
        if (told.insert(c.r[31].w[0]).second)
            std::fprintf(stderr, "[hud4] 2D quad from %08X (texture %08X %08X): x %.0f..%.0f y %.0f..%.0f\n", c.r[31].w[0], texture.a, guest::TextureInfo{texture.a}.NameHash(),
                         static_cast<double>(d.poly[0].x), static_cast<double>(d.poly[3].x), static_cast<double>(d.poly[0].y), static_cast<double>(d.poly[3].y));
    }
    if (text_edge && flailer && !from_target && !own_page && d.poly_texture == game_texture)  // (a letter of our own page or picture is not on the font's)
        if (const FontPage *page = font_page(texture.a))
            if (const Letter *l = letter_of(*page, d.poly)) hold_letter_edge(d.poly, *page, *l);
    const bool snap = scene::enabled();
    GpuDraw copy;
    if (snap) copy = d;
    std::vector<GpuDraw> draws;
    draws.push_back(std::move(d));
    if (!attach_marker(c, texture.a, sort_z, std::move(draws))) return false;
    if (in_element) hud_layout::element_quad(g_last_marker, sx0, sx1, qy0, qy1, target.AspectRatio2DX(), sw);
    if (snap) scene::add_item(scene::kPoly2D, poly.a, true, texture.a, c.r[29].w[0], 0, std::move(copy));
    ++g_replaced;
    return true;
}

// When the model falls back to the PS2 path, the original eModel::Render runs right after this with the current
// registers: its arguments (a0-a3) must be what they were, though the guest calls made here (animation setup,
// DetermineVisibleStrips) overwrote them.
bool replace_model_render(ps2::Cpu &c) {
    const ps2::Reg128 saved[4] = {c.r[4], c.r[5], c.r[6], c.r[7]};
    g_model_caller = c.r[31].w[0];
    g_ms.begin();
    const bool done = replace_model_render_impl(c);
    g_ms.end();
    if (done) return true;
    for (int i = 0; i < 4; ++i) c.r[4 + i] = saved[i];
    return false;
}

// eModel::RenderStrips(eModel *, bMatrix4 *local_to_world, eLightContext *, uint32 flags, bMatrix4 *blending_matrices)
// (0x0010E120) with blending matrices: eAnimation::Render's skinned models (crowds, flag men). The original copies each
// visible strip into frame memory and skins its positions there on the EE (DoBlendingOnStrip, fBlendVertex), then
// queues the copies for the rigid VU1 program. Native: the model drawn like eModel::Render's, the bind pose mesh with
// the bone palette, skinned in kShader vs. The strips are the ones eAnimation::Render's own DetermineVisibleStrips left
// in VisibleDataArray, as the original walks them. Without blending matrices (eModel::Render's call): the original.
bool replace_render_strips(ps2::Cpu &c) {
    static const bool on = [] {
        const char *v = std::getenv("NFS_NATIVE_SKIN");  // NFS_NATIVE_SKIN=0: skinned models on the PS2 path
        return !v || *v != '0';
    }();
    const std::uint32_t model = c.r[4].w[0], local_to_world = c.r[5].w[0], light = c.r[6].w[0], flags = c.r[7].w[0], palette = c.r[8].w[0];
    if (!on || !palette || g_in_original || !model || !local_to_world || (flags & 8)) return false;
    g_model_caller = c.r[31].w[0];
    const guest::eSolid solid = guest::eModel{model}.Solid();
    if (!solid) return fall("no solid");
    const int nstrips = solid.NumStrips();
    const std::uint32_t table = solid.StripEntryTable().a;
    thread_local std::vector<bool> visible;
    visible.assign(static_cast<std::size_t>(std::max(nstrips, 0)), false);
    int count = 0;
    for (std::uint32_t v = kVisibleDataArray; v < kVisibleDataArray + 16384; v += 8) {
        const std::uint32_t data = guest::rd<std::uint32_t>(v);
        if (!data) break;
        const std::uint32_t first = (data - table) / guest::eStripEntry::kSize, n = guest::rd<std::uint16_t>(v + 6);
        for (std::uint32_t k = first; k < first + n && k < visible.size(); ++k) visible[k] = true, ++count;
    }
    const ps2::Reg128 saved[5] = {c.r[4], c.r[5], c.r[6], c.r[7], c.r[8]};
    if (!queue_model(c, model, solid, local_to_world, light, flags, visible, palette)) {
        for (int i = 0; i < 5; ++i) c.r[4 + i] = saved[i];
        return false;
    }
    set_gpr(c, 2, static_cast<std::uint32_t>(count));  // num_strips (eAnimation::Render does not use it)
    // NFS_SKIN_LOG=1 (debugging, where skinned models are on screen): each solid the first time, then per frame the
    // number drawn natively
    static const bool log = std::getenv("NFS_SKIN_LOG") != nullptr;
    if (log) {
        static std::set<std::uint32_t> seen;
        static std::uint64_t frame = ~0ull;
        static int drawn = 0;
        const std::uint64_t now = ps2::frame_count();
        if (now != frame) {
            if (drawn) std::fprintf(stderr, "[skin] frame %llu: %d skinned models\n", static_cast<unsigned long long>(frame), drawn);
            frame = now, drawn = 0;
        }
        ++drawn;
        if (seen.insert(solid.a).second) {
            char name[25] = {};
            for (int i = 0; i < 24; ++i) name[i] = static_cast<char>(solid.Name(i));
            std::fprintf(stderr, "[skin] frame %llu: new solid %s, %d strips (%d visible), %d bones\n", static_cast<unsigned long long>(now), name,
                         nstrips, count, prepare_mesh(solid.a, true)->max_bone + 1);
        }
    }
    return true;
}

namespace {

// NFS_DVS_PROBE (H8, NATIVE_RENDER_COUPLING.md; an experiment, not for play): which leftover state of
// eModel::DetermineVisibleStrips reaches gameplay. Skipping it for solids without StripFlags 0x1000 changed the gameplay
// oracle, though its only memory output (VisibleDataArray) is read by eModel::RenderStrips alone. For those solids,
// a comma list of:
//   skip   do not call it (the reverted experiment, as the reference for "differs")
//   vu0    call it, then put the VU0 registers, ACC, Q / P / I / R and the flags back as they were before
//   fpu    ... the FPU registers, ACC and FCR31
//   regs   ... the caller-saved general registers (at, v0-v1, a0-a3, t0-t9), HI / LO and SA
//   stack  ... the 4 KB below the stack pointer (its frames and its callees')
// True when the call was skipped.
// H36: skipped by default (0.72 ms a frame on the game thread): gameplay check same, and the whole-memory oracle differs
// only in the game's timing stats, sound timing and frame memory use (coord/h36_memdiff_*.txt; emulated time is pinned
// to the tick since H11). NFS_DVS_SKIP=0 calls it as the game does (scripts/oracle_check.sh does: the recorded game
// called it); NFS_DVS_PROBE as below overrides both.
bool dvs_probe(ps2::Cpu &c, guest::eSolid solid) {
    static const unsigned what = [] {
        const char *v = std::getenv("NFS_DVS_PROBE");
        if (!v) {
            const char *keep = std::getenv("NFS_DVS_SKIP");
            return keep && *keep == '0' ? 0u : 1u;
        }
        unsigned m = 0;
        if (v) {
            const std::string s = std::string(",") + v + ",";
            const char *names[] = {",skip,", ",vu0,", ",fpu,", ",regs,", ",stack,"};
            for (unsigned i = 0; i < 5; ++i)
                if (s.find(names[i]) != std::string::npos) m |= 1u << i;
            std::fprintf(stderr, "[native] NFS_DVS_PROBE=%s (mask %X): experiment, gameplay may differ\n", v, m);
        }
        return m;
    }();
    if (!what || (solid.StripFlags() & 0x1000)) return false;
    if (what & 1u) return true;
    const ps2::Vu0Regs vu0 = c.vu0;
    std::uint32_t f[32];
    std::memcpy(f, c.f, sizeof f);
    const std::uint32_t facc = c.facc, fcr31 = c.fcr31;
    static constexpr int kTemps[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 24, 25};
    ps2::Reg128 regs[std::size(kTemps)];
    for (std::size_t i = 0; i < std::size(kTemps); ++i) regs[i] = c.r[kTemps[i]];
    const ps2::Reg128 hi = c.hi, lo = c.lo;
    const std::uint32_t sa = c.sa;
    constexpr std::uint32_t kStack = 4096;
    const std::uint32_t below = (c.r[29].w[0] - kStack) & (ps2::kRamSize - 1);
    std::vector<std::uint8_t> stack;
    if ((what & 16u) && below + kStack <= ps2::kRamSize) stack.assign(ps2::g_ram + below, ps2::g_ram + below + kStack);
    { const ps2::NoUnwind hold; ps2::call(c, kDetermineVisibleStrips, 32); }
    if (what & 2u) c.vu0 = vu0;
    if (what & 4u) std::memcpy(c.f, f, sizeof f), c.facc = facc, c.fcr31 = fcr31;
    if (what & 8u) {
        for (std::size_t i = 0; i < std::size(kTemps); ++i) c.r[kTemps[i]] = regs[i];
        c.hi = hi, c.lo = lo, c.sa = sa;
    }
    if (!stack.empty()) std::memcpy(ps2::g_ram + below, stack.data(), kStack);
    return true;
}

// NFS_ENV_LOG=2 (H52): the model hook's decisions in frames NFS_ENV_LOG_FRAME (default 10210) .. +2
bool model_trace_on() {
    static const bool on = [] { const char *v = std::getenv("NFS_ENV_LOG"); return v && *v == '2'; }();
    if (!on) return false;
    static const unsigned long long first = [] { const char *v = std::getenv("NFS_ENV_LOG_FRAME"); return v ? std::strtoull(v, nullptr, 10) : 10210ull; }();
    const unsigned long long now = ps2::frame_count();
    return now >= first && now < first + 3;
}

void model_trace(guest::eSolid solid, std::uint32_t flags, const char *what, long a = 0, long b = 0) {
    if (!model_trace_on()) return;
    char name[25] = {};
    for (int i = 0; i < 24; ++i) name[i] = static_cast<char>(solid.Name(i));
    const std::uint32_t target = guest::rd<std::uint32_t>(kCurrentRenderTarget);
    std::fprintf(stderr, "[envm] frame %llu: %s flags %X target id %u FBP %X ra %08X: %s %ld %ld\n", static_cast<unsigned long long>(ps2::frame_count()), name,
                 flags, target ? guest::rd<std::uint32_t>(target) : 0u, target ? guest::eRenderTarget{target}.FrameAddress() : 0, g_model_caller, what, a, b);
}

bool replace_model_render_impl(ps2::Cpu &c) {
    const std::uint32_t model = c.r[4].w[0], local_to_world = c.r[5].w[0], light = c.r[6].w[0], flags = c.r[7].w[0];
    guest::eSolid solid = guest::eModel{model}.Solid();
    const std::uint32_t view = guest::rd<std::uint32_t>(kCurrentStuffView);
    if (!solid) return false;  // the game's eModel::Render draws nothing either (not a fallback)
    if (!model || !local_to_world || !view) return fall("no model / matrix / view");
    static const char *const skip = std::getenv("NFS_NATIVE_REPLACE_SKIP");
    if (skip) {  // debugging: solids whose name contains this stay on the PS2 path
        char name[25] = {};
        for (int i = 0; i < 24; ++i) name[i] = static_cast<char>(solid.Name(i));
        if (std::strstr(name, skip)) return fall("NFS_NATIVE_REPLACE_SKIP");
    }
    // flags 8 (the front end's CarRenderInfo::Render: every car part again for its glass): only the alpha-sorted strips,
    // as eModel::RenderStrips; split_strips leaves the others out (H52: these went to the emulated GS at 1x).
    // NFS_NATIVE_SORTED_ONLY=0: the PS2 path, as before
    static const bool sorted_only = [] { const char *v = std::getenv("NFS_NATIVE_SORTED_ONLY"); return !(v && *v == '0'); }();
    if ((flags & 8) && !sorted_only) return fall("alpha-sorted strips only (flags 8)");
    // The strips eModel::Render would draw: the game's own DetermineVisibleStrips (frustum culling of the solid, and
    // for solids with StripFlags 0x1000 (cars) per-strip back-face culling, which keeps the inside of the body shell
    // from showing through the glass) fills VisibleDataArray with runs of visible strips.
    // first, as eModel::Render: rigid animation (the matrix at the animation's time, e.g. the sky dome's turning
    // clouds) and vertex animation (a flip-book of solids)
    std::uint32_t matrix = local_to_world;
    g_ms.mark(ModelSections::kFill);  // the checks above
    if (solid.pRigidAnimation() && guest::rd<std::uint16_t>(model + 0x16) != 0) {  // RigidAnimationStartTime
        set_gpr(c, 4, model);
        set_gpr(c, 5, local_to_world);
        { const ps2::NoUnwind hold; ps2::call(c, kSetupRigidAnimation, 32); }
        matrix = c.r[2].w[0];
    }
    if (guest::eSolid{guest::eModel{model}.Solid()}.pVertexAnimator()) {
        set_gpr(c, 4, model);
        const std::uint32_t before = solid.a;
        { const ps2::NoUnwind hold; ps2::call(c, kSetupVertexAnimation, 32); }
        solid = guest::eModel{model}.Solid();
        // NFS_VANIM_LOG=<first frame>: 120 frames of every vertex-animated model drawn (the flip-book's solid picked)
        static const long long vlog = [] { const char *v = std::getenv("NFS_VANIM_LOG"); return v ? std::atoll(v) : -1ll; }();
        if (vlog >= 0 && static_cast<long long>(ps2::frame_count()) >= vlog && static_cast<long long>(ps2::frame_count()) < vlog + 120) {
            char name[25] = {};
            for (int i = 0; solid && i < 24; ++i) name[i] = static_cast<char>(solid.Name(i));
            std::fprintf(stderr, "[vanim] frame %llu: model %08X solid %08X -> %08X %s, %d strips, flags %X, at (%.1f, %.1f, %.1f)\n",
                         static_cast<unsigned long long>(ps2::frame_count()), model, before, solid.a, name, solid ? solid.NumStrips() : 0, flags,
                         guest::rd<float>(matrix + 48), guest::rd<float>(matrix + 52), guest::rd<float>(matrix + 56));
        }
        if (!solid) return true;
    }
    g_ms.mark(ModelSections::kAnim);
    set_gpr(c, 4, model);
    set_gpr(c, 5, matrix);
    set_gpr(c, 6, 0);
    set_gpr(c, 7, (flags & 4) ? 2 : 1);
    if (!dvs_probe(c, solid)) { const ps2::NoUnwind hold; ps2::call(c, kDetermineVisibleStrips, 32); }
    g_ms.mark(ModelSections::kDvs);
    // Only the per-strip back-face culling of StripFlags 0x1000 solids is taken from it: its frustum culling is done
    // against eGetCurrentView, which in the front end is not the view the model is drawn with (the menu sky lost most
    // of its strips), and the GPU clips what is off screen anyway.
    const bool backface = (solid.StripFlags() & 0x1000) != 0;
    model_trace(solid, flags, "DetermineVisibleStrips ->", static_cast<long>(c.r[2].w[0]), backface ? 1 : 0);
    // H52: in the front end the car select's 2nd car pass (render target 6, eModel::Render of the body again) gets 0
    // here on every second frame natively (ClassifyAABB of the whole solid against the current view), while the PS2
    // picture (the 50/50 blend of both passes, steady) has the body in it every frame: there the strips are drawn all
    // (no back-face culling; no game code called, so nothing else changes). Races: as before. NFS_FE_DVS_ZERO=0: as before.
    static const bool fe_keep = [] { const char *v = std::getenv("NFS_FE_DVS_ZERO"); return !(v && *v == '0'); }();
    const bool fe_all = backface && c.r[2].w[0] == 0 && fe_keep && guest::rd<std::int32_t>(kCurrentGameFlowState) == 3;  // GAMEFLOW_STATE_IN_FRONTEND
    if (backface && c.r[2].w[0] == 0 && !fe_all) return true;  // nothing visible: eModel::Render draws nothing either
    const int nstrips = solid.NumStrips();
    const std::uint32_t table = solid.StripEntryTable().a;
    thread_local std::vector<bool> visible;
    visible.assign(static_cast<std::size_t>(std::max(nstrips, 0)), !backface || fe_all);
    g_all_visible = !backface || fe_all;
    for (std::uint32_t v = kVisibleDataArray; backface && !fe_all && v < kVisibleDataArray + 16384; v += 8) {
        const std::uint32_t data = guest::rd<std::uint32_t>(v);
        if (!data) break;
        const std::uint32_t first = (data - table) / guest::eStripEntry::kSize, count = guest::rd<std::uint16_t>(v + 6);
        for (std::uint32_t k = first; k < first + count && k < visible.size(); ++k) visible[k] = true;
    }
    g_ms.mark(ModelSections::kVisible);
    const bool queued = queue_model(c, model, solid, matrix, light, flags, visible, 0);
    g_all_visible = false;
    return queued;
}

// (37) the street lamps' heads (XS_LIGHTPOST*, XS_STREETLIGHT*) lit at night, by the model's own shape - a model's note for
// the night's lamps (game thread: its own tables)
void street_lamps(guest::eSolid solid, const MeshRef &mesh, const Mat &matrix, std::uint64_t frame) {
    if (native::night::on() && mesh) {  // (37) the street lamps' heads (XS_LIGHTPOST*, XS_STREETLIGHT*), lit at night
        // by the model's own shape, once a solid: the top's points farthest from the post (its foot's middle) - one head, and a
        // second on the far side of the post when there is one (the double posts)
        static std::unordered_map<std::uint32_t, std::vector<std::array<float, 4>>> heads;  // (model space; w: its height)
        auto it = heads.find(solid.a);
        if (it == heads.end()) {
            char name[25] = {};
            for (int i = 0; i < 24; ++i) name[i] = static_cast<char>(solid.Name(i));
            std::vector<std::array<float, 4>> found;
            bool decoded = true;
            // NFS_NIGHT_NAMES=1: every model's name once, where it stands (which posts are not lamps yet)
            if (static const bool names = std::getenv("NFS_NIGHT_NAMES") != nullptr; names)
                std::fprintf(stderr, "[night] model %s at %.0f %.0f %.0f\n", name, matrix[12], matrix[13], matrix[14]);
            if (std::strncmp(name, "XS_LIGHTPOST", 12) == 0 || std::strncmp(name, "XS_STREETLIGHT", 14) == 0) {
                // (the lead's window runs 2026-11-22: the mesh is decoded by the builder thread, often after the first draw -
                // no vertices yet then: asked again next time, not remembered as "no head")
                std::size_t vertices = 0;
                for (const StripMesh &st : mesh->strips) vertices += st.vertices.size();
                decoded = vertices > 0;
                float lo = 1e30f, hi = -1e30f;
                for (const StripMesh &st : mesh->strips)
                    for (const Vertex &v : st.vertices) lo = std::min(lo, v.z), hi = std::max(hi, v.z);
                double fx = 0, fy = 0;
                int fn = 0;
                for (const StripMesh &st : mesh->strips)
                    for (const Vertex &v : st.vertices)
                        if (v.z < lo + 0.5f) fx += v.x, fy += v.y, ++fn;
                if (fn && hi - lo > 3.0f) {
                    const float ax = static_cast<float>(fx / fn), ay = static_cast<float>(fy / fn);
                    const auto farthest = [&](float dx, float dy, bool side) {
                        std::array<float, 4> best{0, 0, 0, -1};
                        for (const StripMesh &st : mesh->strips)
                            for (const Vertex &v : st.vertices) {
                                if (v.z < hi - 0.8f) continue;
                                const float x = v.x - ax, y = v.y - ay;
                                if (side && x * dx + y * dy > 0.0f) continue;
                                const float d = x * x + y * y;
                                if (d > best[3]) best = {v.x, v.y, v.z, d};
                            }
                        return best;
                    };
                    const std::array<float, 4> a = farthest(0, 0, false);
                    if (a[3] > 0.25f) {
                        found.push_back({a[0], a[1], a[2] - 0.2f, a[2] - 0.2f - lo});
                        const std::array<float, 4> b = farthest(a[0] - ax, a[1] - ay, true);
                        if (b[3] > 0.25f) found.push_back({b[0], b[1], b[2] - 0.2f, b[2] - 0.2f - lo});
                    }
                }
                if (decoded) std::fprintf(stderr, "[night] street lamp %s: %zu head(s), %.1f m tall\n", name, found.size(), hi - lo);
            }
            if (decoded) {  // (not decoded yet: nothing remembered, asked again at its next draw)
                if (heads.size() > 65536) heads.clear();
                it = heads.emplace(solid.a, std::move(found)).first;
            }
        }
        if (it != heads.end())
            for (const std::array<float, 4> &h : it->second) {
            rt_street_lamp(frame, {h[0], h[1], h[2]}, h[3], matrix);
            const std::array<float, 16> &m = matrix;  // its glow (the game's flare) just under the head
            native::night::street_head(h[0] * m[0] + h[1] * m[4] + h[2] * m[8] + m[12], h[0] * m[1] + h[1] * m[5] + h[2] * m[9] + m[13],
                                       h[0] * m[2] + h[1] * m[6] + h[2] * m[10] + m[14] - 0.15f);
        }
    }
}

// (H132 step 3a) Scenery's models cost ~2.4 us each in this hook, ~1,000 a tick, for work that is the same every tick:
// two caches for a model drawn by GrandSceneryCullInfo::StuffScenery with all its strips visible and no bone palette.
//  - The strip split (split_strips' result: which strips are drawn, their groups, flags, packs, light materials,
//    textures, the alpha-sorted ones) per (solid, flags, lit), reused while what it was made from stands: the solid's mesh
//    (prepare_mesh's own validation: name, strip table, data, edits), each texture table entry it read (a replacement
//    texture of another model of the solid rewrites them), each texture (prepare_texture's own validation: name, image,
//    palette, size, alpha bits), EnableEnvMap and InGameFlag (the light materials' set).
//  - What is the same for every model of one StuffScenery call: the view's matrices, the target's matrix packs and the env
//    map target's values (read from guest memory per model before), and a light context met before in the call (the
//    view's world light context: 72 floats).
// NFS_MODEL_TEMPLATE=0: as before; =check: the split made again at every reuse and compared (a count every 600 frames).
struct SplitTemplate {
    MeshRef mesh;
    std::int32_t env_enabled = 0, in_game = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> table_entries;       // texture table slot address -> TextureInfo
    std::vector<std::pair<std::uint32_t, TextureRef>> textures;               // TextureInfo -> its prepared texture (textures_seen)
    std::vector<ModelJob::Strip> strips;
    std::vector<ModelJob::Group> groups;
    std::vector<std::array<std::uint32_t, 16>> materials;
    std::vector<std::pair<int, std::uint32_t>> sorted;
    bool made = false;
    // (step 3c) what a scene worker needs to make the model's job without reading the game: the solid's flags by name, each
    // group marker's event, each alpha-sorted strip's event, box centre, flags and texture
    bool world_shadow = false, backdrop = false;
    std::vector<list::Event> group_events;
    struct Sorted {
        int strip;
        list::Event event;
        float centre[3];
        bool blend, writes_z;
        TextureRef texture;
    };
    std::vector<Sorted> sorted_info;
};
std::unordered_map<std::uint64_t, std::shared_ptr<SplitTemplate>> g_templates;  // (the game thread's; emptied while something loads)
int template_mode() {  // 0 off, 1 on, 2 check
    static const int m = [] {
        const char *e = std::getenv("NFS_MODEL_TEMPLATE");
        return e && *e == '0' ? 0 : e && std::strcmp(e, "check") == 0 ? 2 : 1;
    }();
    return m;
}
struct TemplateStats {
    std::uint64_t reused = 0, made = 0, remade = 0, checked = 0, differ = 0, frame = 0;
} g_template_stats;
std::atomic<std::uint64_t> g_scenery_call{0};  // StuffScenery's entries (scenery_call_begin)

struct SceneryCall {  // what every model of one StuffScenery call shares
    std::uint64_t call = 0;
    std::uint32_t view = 0, target = 0, ws = 0, wv = 0;
    std::array<std::uint32_t, 3> packs{};
    Mat world_screen{}, world_view{}, world_clip{};
    std::array<std::array<float, 8>, 3> clip_screen{};
    std::array<float, 4> env_map{};
    std::array<float, 2> env_size{};
    std::int32_t flow = 0;
    std::uint32_t light = 0;  // a light context read in this call
    std::array<float, 72> light_values{};
};

// (H132 step 3c) Scenery's jobs made on a scene worker. In a frame drawn from the list, a StuffScenery model whose
// template stands is not made into a ModelJob here: the game thread appends an item (the template, the matrix's 16 floats,
// which light) to the call's open batch and goes on; the batch - closed by whatever is logged next, or the frame's end -
// goes to a scene worker, which makes each ModelJob as queue_model would (scenery_build), builds its draws, posts its
// markers and writes their events into the batch's splice of the list's log. The worker reads no game memory.
// NFS_SCENERY_JOB=0: every model here, as before; =check: every model here AND made again by scenery_build, compared.
struct SceneryItem {
    std::shared_ptr<const SplitTemplate> t;
    std::uint32_t model = 0, solid = 0, flags = 0, highlight = 0, caller = 0;  // caller: the hook's return address
    Mat matrix{};
    std::int32_t light = -1;  // -1 none, -2 the call's (the view's world light context), >= 0 its own: in SceneryBatch::lights
};
struct SceneryBatch {
    SceneryCall call;
    bool packs = false, target_ignores_alpha = false, night = false;
    std::int32_t target_id = -1;
    std::uint64_t frame = 0;
    std::array<float, 3> night_light{}, night_ambient{}, night_world{};
    std::array<float, 4> env_map{};
    std::array<float, 2> env_size{};
    std::vector<SceneryItem> items;
    std::vector<std::array<float, 72>> lights;
    std::shared_ptr<list::Splice> splice;
};
int scenery_job_mode() {  // 0 off, 1 on, 2 check
    static const int m = [] {
        const char *e = std::getenv("NFS_SCENERY_JOB");
        return e && *e == '0' ? 0 : e && std::strcmp(e, "check") == 0 ? 2 : 1;
    }();
    return m;
}
std::unique_ptr<SceneryBatch> g_scenery_batch;  // (game thread) the open one
struct SceneryJobStats {
    std::atomic<std::uint64_t> batches{0}, models{0}, checked{0}, differ{0}, ns{0};
} g_scenery_job_stats;

// One item's ModelJob, as queue_model makes a scenery model's: its markers' ids from `next_id` on (into `ids`), their
// events and its ray tracing note appended. No game memory read.
void scenery_build(const SceneryBatch &b, const SceneryItem &it, ModelJob &job, std::vector<std::uint32_t> &ids, std::uint32_t &next_id,
                   std::vector<list::Event> &events, std::vector<list::RtModel> &rt) {
    const SplitTemplate &t = *it.t;
    const auto take_id = [&] {
        const std::uint32_t id = next_id++;
        if (next_id == 0) next_id = 1;
        return id;
    };
    job.caller = it.caller;
    job.strips = t.strips, job.groups = t.groups, job.materials = t.materials;
    job.solid = it.solid;
    job.matrix = it.matrix;
    job.highlight = it.highlight;
    job.world_shadow = t.world_shadow, job.backdrop = t.backdrop;
    job.world_screen = b.call.world_screen, job.world_view = b.call.world_view;
    job.packs = b.packs;
    if (job.packs) job.world_clip = b.call.world_clip;
    job.clip_screen = b.call.clip_screen;
    job.mesh = t.mesh;
    {
        auto bi = std::make_shared<BlendInfo>();
        bi->matrix = job.matrix, bi->world_view = job.world_view, bi->world_screen = job.world_screen, bi->world_clip = job.world_clip;
        bi->packs = job.packs;
        bi->owner = job.solid, bi->caller = it.caller;
        bi->frame = b.frame;
        job.blend = std::move(bi);
    }
    if (it.light == -2) job.light = b.call.light_values;
    else if (it.light >= 0) job.light = b.lights[static_cast<std::size_t>(it.light)];
    if (b.night) {
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k) job.light[static_cast<std::size_t>(j * 4 + k)] *= b.night_light[static_cast<std::size_t>(k)];
        for (int k = 0; k < 3; ++k) job.light[static_cast<std::size_t>(12 + k)] *= b.night_ambient[static_cast<std::size_t>(k)];
        job.light[68] = b.night_world[0], job.light[69] = b.night_world[1], job.light[70] = b.night_world[2], job.light[71] = 1.0f;
        if (job.backdrop) job.light[71] = 2.0f;
    }
    if (!job.world_shadow || native::rt_ea_set()) rt.push_back(list::RtModel{b.frame, job.mesh, job.matrix, job.light});
    job.env_map = b.env_map, job.env_size = b.env_size;
    ids.clear();
    for (std::size_t i = 0; i < job.groups.size(); ++i) {
        ids.push_back(take_id());
        list::Event e = t.group_events[i];
        e.id = ids.back(), e.target = b.target_id;
        events.push_back(e);
    }
    const bool ignore_sorted = b.target_ignores_alpha || (it.flags & 0x10);
    if (!t.sorted_info.empty() && !ignore_sorted && b.call.wv) {
        const Mat lv = mul(job.matrix, job.world_view);
        job.sorted_pack = b.call.flow == 3 ? 1 : 0;
        for (const SplitTemplate::Sorted &so : t.sorted_info) {
            const float sort_z = so.centre[0] * lv[2] + so.centre[1] * lv[6] + so.centre[2] * lv[10] + lv[14];
            const std::uint32_t id = take_id();
            list::Event e = so.event;
            e.id = id, e.target = b.target_id;
            std::memcpy(&e.z, &sort_z, 4);
            events.push_back(e);
            job.strips[static_cast<std::size_t>(so.strip)].texture = so.texture;
            job.sorted.push_back(ModelJob::Sorted{so.strip, so.blend, so.writes_z});
            ids.push_back(id);
        }
    }
}

// a closed batch, on a scene worker
extern "C" void scenery_job(void *context) {
    const std::unique_ptr<SceneryBatch> b(static_cast<SceneryBatch *>(context));
    const auto t0 = std::chrono::steady_clock::now();
    std::size_t most = 0;
    for (const SceneryItem &it : b->items) most += it.t->groups.size() + it.t->sorted_info.size();
    std::uint32_t next_id;
    {  // the batch's ids: one run of the counter
        std::lock_guard lock(g_mutex);
        if (g_next_id + static_cast<std::uint32_t>(most) + 1u < g_next_id) g_next_id = 1;
        next_id = g_next_id;
        g_next_id += static_cast<std::uint32_t>(most);
        if (g_next_id == 0) g_next_id = 1;
    }
    list::Splice &sp = *b->splice;
    sp.events.reserve(most), sp.rt.reserve(b->items.size());
    std::vector<std::uint32_t> ids;
    for (const SceneryItem &it : b->items) {
        auto job = std::make_shared<ModelJob>();
        scenery_build(*b, it, *job, ids, next_id, sp.events, sp.rt);
        build_once(*job, g_built_worker);
        post_job(job, ids, true);
    }
    g_scenery_job_stats.models += b->items.size(), ++g_scenery_job_stats.batches;
    g_scenery_job_stats.ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    list::splice_done(b->splice);
}

// the open batch closed and sent (the list calls this before it logs anything else, and at the frame's end)
void scenery_flush() {
    if (!g_scenery_batch) return;
    nfs_r_scene_post(scenery_job, g_scenery_batch.release());
}
const bool g_scenery_flush_set = (list::set_before_log(scenery_flush), true);

// The model's visible strips drawn natively, each group at its own GS marker (alpha-sorted strips at their sort keys);
// false (nothing done) when they must go the PS2 path. palette: a skinned model's bone matrices (eAnimation), else 0.
// Game thread: the guest calls, the markers and the job's snapshot; the draws are built from it later (ModelJob).
bool queue_model(ps2::Cpu &c, std::uint32_t model, guest::eSolid solid, std::uint32_t matrix, std::uint32_t light, std::uint32_t flags,
                 const std::vector<bool> &visible, std::uint32_t palette) {
    const std::uint32_t view = guest::rd<std::uint32_t>(kCurrentStuffView);
    if (!view) return fall("no view");
    const std::uint32_t ws = guest::eView{view}.WorldScreenMatrix().a;
    if (matrix && native::weather::on()) {  // (H142) a car's tyre: where its wheel is, for the snow it throws up
        char name[25] = {};
        for (int i = 0; i < 24; ++i) name[i] = static_cast<char>(solid.Name(i));
        if (std::strstr(name, "_TIRE_") || std::strstr(name, "_WHEEL_BLUR")) {  // (the blurred wheel stands in for the tyre at speed)
            const float at[3] = {guest::rd<float>(matrix + 0x30), guest::rd<float>(matrix + 0x34), guest::rd<float>(matrix + 0x38)};
            native::weather::wheel(at);
        }
    }
    apply_replacement_textures(guest::eModel{model}, solid);
    g_ms.mark(ModelSections::kReplace);
    const std::uint32_t target = guest::rd<std::uint32_t>(kCurrentRenderTarget);
    g_packs = {};
    if (target) g_packs = {guest::rd<std::uint32_t>(target + 0x8C), guest::rd<std::uint32_t>(target + 0x90), guest::rd<std::uint32_t>(target + 0x94)};
    std::shared_ptr<ModelJob> job;  // (made below: not at all for a scenery model a scene worker makes)
    const auto make_job = [&] {
        job = std::make_shared<ModelJob>();
        job->caller = g_model_caller;
    };
    thread_local std::vector<std::pair<int, std::uint32_t>> sorted;
    thread_local std::vector<std::pair<std::uint32_t, TextureRef>> textures_seen;
    textures_seen.clear();
    // (H132 step 3a) a scenery model: StuffScenery's call, every strip visible, no palette, no replacement textures of its own
    const bool scenery = template_mode() != 0 && !palette && g_all_visible && ws &&
                         (g_model_caller == game::GrandSceneryCullInfo_StuffScenery_at_AC || g_model_caller == game::GrandSceneryCullInfo_StuffScenery_at_144 ||
                          g_model_caller == game::GrandSceneryCullInfo_StuffScenery_at_128) &&
                         !guest::eModel{model}.pReplacementTextureTable();
    bool split_done = false;
    MeshRef scenery_mesh;
    std::shared_ptr<const SplitTemplate> scenery_template;
    // (step 3c) this model's job is made by a scene worker: a frame drawn from the list, no scene snapshot, no light log
    const bool to_worker = scenery && scenery_job_mode() == 1 && list::drawing() && !scene::enabled() && !light_log_name();
    if (g_ms.on && g_ms.active) g_ms.cls = scenery ? (to_worker ? 0 : 1) : palette ? 2 : 3;
    if (scenery) {
        auto &templates = g_templates;
        if (templates.size() > 65536) templates.clear();
        std::shared_ptr<SplitTemplate> &slot = templates[static_cast<std::uint64_t>(solid.a) | static_cast<std::uint64_t>(flags & 0xFFu) << 32 | (light ? 1ull << 40 : 0ull)];
        if (!slot) slot = std::make_shared<SplitTemplate>();
        SplitTemplate &t = *slot;
        scenery_mesh = prepare_mesh(solid.a, false);
        bool valid = t.made && t.mesh == scenery_mesh && t.env_enabled == guest::rd<std::int32_t>(kEnableEnvMap) && t.in_game == guest::rd<std::int32_t>(game::InGameFlag);
        for (std::size_t i = 0; valid && i < t.table_entries.size(); ++i) valid = guest::rd<std::uint32_t>(t.table_entries[i].first) == t.table_entries[i].second;
        for (std::size_t i = 0; valid && i < t.textures.size(); ++i) valid = world_texture(t.textures[i].first) == t.textures[i].second;
        TemplateStats &st = g_template_stats;
        if (valid && template_mode() == 2) {  // check: the split made again, the same?
            ModelJob again;
            std::vector<std::pair<int, std::uint32_t>> sorted_again;
            std::vector<std::pair<std::uint32_t, TextureRef>> seen_again;
            const bool native_again = split_strips(solid, flags, light != 0, visible, again, sorted_again, seen_again) != Split::fallback;
            bool same = native_again && again.strips.size() == t.strips.size() && again.groups.size() == t.groups.size() && again.materials == t.materials &&
                        sorted_again == t.sorted;
            for (std::size_t i = 0; same && i < t.strips.size(); ++i) {
                const ModelJob::Strip &a = again.strips[i], &b = t.strips[i];
                same = a.drawn == b.drawn && a.pack == b.pack && a.material == b.material && a.group == b.group && a.flags == b.flags && a.texture == b.texture;
            }
            for (std::size_t i = 0; same && i < t.groups.size(); ++i) {
                const ModelJob::Group &a = again.groups[i], &b = t.groups[i];
                same = a.order == b.order && a.blend == b.blend && a.marker == b.marker && a.writes_z == b.writes_z && a.env == b.env;
            }
            ++st.checked, st.differ += !same;
        }
        if (valid) {
            if (!to_worker) {
                make_job();
                job->strips = t.strips, job->groups = t.groups, job->materials = t.materials;
                sorted = t.sorted, textures_seen = t.textures;
            }
            split_done = true, ++st.reused;
            scenery_template = slot;
        } else {
            st.remade += t.made, ++st.made;
            slot = std::make_shared<SplitTemplate>();  // (a new one: a scene worker may still hold the old)
            SplitTemplate &t = *slot;
            make_job();
            if (split_strips(solid, flags, light != 0, visible, *job, sorted, textures_seen) != Split::fallback) {
                t.mesh = scenery_mesh;
                t.env_enabled = guest::rd<std::int32_t>(kEnableEnvMap), t.in_game = guest::rd<std::int32_t>(game::InGameFlag);
                // every texture table entry a visible strip names (the split read them; a strip skipped by its flags or a null
                // entry is the same split while the entry stands)
                const guest::eStripEntry table = solid.StripEntryTable();
                const guest::eTextureTable textures = solid.pTextureTable();
                const int nstrips = solid.NumStrips(), ntex = solid.NumTextureTableEntries();
                for (int i = 0; i < nstrips; ++i) {
                    const int n = guest::eStripEntry{table.a + static_cast<std::uint32_t>(i) * guest::eStripEntry::kSize}.TextureNumber(0);
                    if (n < 0 || n >= ntex) continue;
                    const std::uint32_t slot = textures.a + static_cast<std::uint32_t>(n) * guest::eTextureTable::kSize + 0x4;
                    if (std::none_of(t.table_entries.begin(), t.table_entries.end(), [&](const auto &e) { return e.first == slot; }))
                        t.table_entries.emplace_back(slot, guest::rd<std::uint32_t>(slot));
                }
                // every texture the split prepared, and the alpha-sorted strips' (prepared below, at their keys: now)
                for (const auto &[strip, info] : sorted) strip_texture(info, textures_seen);
                t.textures = textures_seen;
                t.strips = job->strips, t.groups = job->groups, t.materials = job->materials, t.sorted = sorted;
                {  // (step 3c) for a scene worker: the flags by the solid's name (as below), the markers' events, the sorted strips
                    char name[25] = {};
                    for (int i = 0; i < 24; ++i) name[i] = static_cast<char>(solid.Name(i));
                    t.world_shadow = std::strncmp(name, "SHD_", 4) == 0;
                    t.backdrop = std::strncmp(name, "SKYDOME", 7) == 0 || std::strncmp(name, "TRN_BACKGROUND", 14) == 0;
                    for (const ModelJob::Group &g : t.groups) t.group_events.push_back(list::event_of(0, g.marker, -1, 0.0f));
                    for (const auto &[strip, info] : sorted) {
                        SplitTemplate::Sorted so{};
                        so.strip = strip, so.event = list::event_of(0, info, -1, 0.0f);
                        const guest::eStripEntry e{table.a + static_cast<std::uint32_t>(strip) * guest::eStripEntry::kSize};
                        for (int k = 0; k < 3; ++k) so.centre[k] = (e.AABBMin(k) + e.AABBMax(k)) * 0.5f;
                        const guest::TextureInfo ti{info};
                        so.blend = ti.IsAnySemitransparencyFlag() != 0, so.writes_z = ti.bWriteZ() != 0;
                        so.texture = strip_texture(info, textures_seen);
                        t.sorted_info.push_back(std::move(so));
                    }
                }
                t.made = true;
                split_done = true;
                scenery_template = slot;
            }
        }
        if (static const bool log = std::getenv("NFS_MODEL_TEMPLATE_LOG") != nullptr || template_mode() == 2; log) {
            const std::uint64_t now = ps2::frame_count();
            if (!st.frame) st.frame = now;
            if (now - st.frame >= 300) {
                std::fprintf(stderr, "[template] frames %llu-%llu: scenery models - %llu from their template, %llu splits made (%llu of them again: something changed), "
                                     "check: %llu compared, %llu differ; %zu templates\n",
                             static_cast<unsigned long long>(st.frame), static_cast<unsigned long long>(now), static_cast<unsigned long long>(st.reused),
                             static_cast<unsigned long long>(st.made), static_cast<unsigned long long>(st.remade), static_cast<unsigned long long>(st.checked),
                             static_cast<unsigned long long>(st.differ), templates.size());
                st = TemplateStats{}, st.frame = now;
            }
        }
    }
    if (!job && !(to_worker && split_done)) make_job();
    if (!split_done && (!ws || split_strips(solid, flags, light != 0, visible, *job, sorted, textures_seen) == Split::fallback)) {
        ++g_fallbacks;
        if (!ws) g_fallback_why = "no view matrix";
        return false;  // the original PS2 path draws it (g_fallback_why set by split_strips)
    }
    g_ms.mark(ModelSections::kSplit);
    // (H132 step 3a) what this StuffScenery call's models share, read once a call
    thread_local SceneryCall scenery_call;
    SceneryCall *shared = nullptr;
    if (scenery) {
        SceneryCall &sc = scenery_call;
        const std::uint64_t call = g_scenery_call.load(std::memory_order_relaxed);
        const std::uint32_t wv = guest::eView{view}.WorldViewMatrix().a;
        if (sc.call != call || sc.view != view || sc.target != target || sc.ws != ws || sc.wv != wv || sc.packs != g_packs) {
            sc.call = call, sc.view = view, sc.target = target, sc.ws = ws, sc.wv = wv, sc.packs = g_packs, sc.light = 0;
            sc.world_screen = read_mat(ws), sc.world_view = read_mat(wv);
            if (g_packs[0]) sc.world_clip = read_mat(g_packs[0] + game::MatrixPack_WorldClip);
            for (int k = 0; k < 3; ++k) sc.clip_screen[static_cast<std::size_t>(k)] = g_packs[0] ? pack_clip_screen(k) : std::array<float, 8>{1, 1, 1, 1, 0, 0, 0, 0};
            sc.flow = guest::rd<std::int32_t>(kCurrentGameFlowState);
            const guest::eRenderTarget env_target{kRenderTargets + kEnvMapTarget * guest::eRenderTarget::kSize};
            sc.env_map = {static_cast<float>(env_target.FrameAddress() * 32), static_cast<float>(env_target.FrameWidth() / 64), static_cast<float>(env_target.FrameMode()), 0};
            sc.env_size = {static_cast<float>(env_target.FrameWidth()), static_cast<float>(env_target.FrameHeight())};
        }
        shared = &sc;
    }
    if (to_worker && split_done && shared && scenery_template) {  // (step 3c) its job on a scene worker
        const std::uint64_t frame = render_tick();
        native::night::game_tick();
    native::weather::game_tick();
        // (an open batch is this call's: StuffScenery's entry closes the one before; anything else in between - the view's
        // matrices, the target - would be another header)
        if (const SceneryBatch *open = g_scenery_batch.get();
            open && (open->call.call != shared->call || open->call.view != view || open->call.target != target || open->call.packs != g_packs))
            scenery_flush();
        if (!g_scenery_batch) {
            auto b = std::make_unique<SceneryBatch>();
            b->splice = list::splice();  // (closes nothing: no batch is open)
            if (b->splice) {
                b->call = *shared, b->packs = g_packs[0] != 0;
                b->target_id = target ? static_cast<std::int32_t>(guest::rd<std::uint32_t>(target)) : -1;
                b->target_ignores_alpha = target && guest::rd<std::int32_t>(target + 0x54);
                b->frame = frame;
                b->night = native::night::on();
                if (b->night) b->night_light = native::night::light(), b->night_ambient = native::night::ambient(), b->night_world = native::night::world();
                else b->night = native::weather::grade(b->night_light, b->night_ambient, b->night_world);  // (H142: winter's cooler light)
                if (shared->flow == 3) b->env_map = {static_cast<float>(kCarSelectEnvMap), 4, 0x00, 0}, b->env_size = {256, 256};
                else b->env_map = shared->env_map, b->env_size = shared->env_size;
                rt_game_frame(frame);  // the frame's own values for the ray tracing, read here
                g_scenery_batch = std::move(b);
            }
        }
        if (SceneryBatch *b = g_scenery_batch.get()) {
            SceneryItem it;
            it.t = scenery_template, it.model = model, it.solid = solid.a, it.flags = flags, it.caller = g_model_caller;
            it.matrix = read_mat(matrix);
            it.highlight = native::track_editor::highlight(model, it.matrix[12], it.matrix[13], it.matrix[14]);
            if (!it.highlight) it.highlight = g_draw_mark;  // (set_draw_mark; gpu_renderer.cpp see_through)
            if (light && shared->light == light) {
                it.light = -2;
            } else if (light) {
                std::array<float, 72> values;
                for (int i = 0; i < 72; ++i) values[static_cast<std::size_t>(i)] = ps2_float(light + static_cast<std::uint32_t>(i * 4));
                if (light == guest::rd<std::uint32_t>(view + 0x70)) {
                    shared->light = light, shared->light_values = values;
                    b->call.light = light, b->call.light_values = values;
                    it.light = -2;
                } else {
                    it.light = static_cast<std::int32_t>(b->lights.size());
                    b->lights.push_back(values);
                }
            }
            street_lamps(solid, scenery_template->mesh, it.matrix, frame);
            b->items.push_back(std::move(it));
            ++g_replaced;
            return true;
        }
        make_job();  // (no splice: made here after all)
        job->strips = scenery_template->strips, job->groups = scenery_template->groups, job->materials = scenery_template->materials;
        sorted = scenery_template->sorted, textures_seen = scenery_template->textures;
    }

    // the markers: GIF tag (NLOOP 1, EOP, PACKED, NREG 1, REGS = A+D) and one A+D write of the id to GS register 0x7F
    const bool listed = list::drawing();  // (H132 step 2) the picture's list takes the markers: nothing in frame memory
    const std::uint32_t pos0 = (guest::rd<std::uint32_t>(kCurrentBufferPos) + 15u) & ~15u;
    const std::uint32_t bytes = 32u * static_cast<std::uint32_t>(job->groups.size());
    if (!listed) {
        if (pos0 + bytes > guest::rd<std::uint32_t>(kCurrentBufferEnd)) {
            ++g_fallbacks;
            return fall("frame memory full");
        }
        wr32(kCurrentBufferPos, pos0 + bytes);
    } else {
        align_frame_memory();
    }
    job->solid = solid.a;
    job->matrix = read_mat(matrix);
    job->highlight = native::track_editor::highlight(model, job->matrix[12], job->matrix[13], job->matrix[14]);
    if (!job->highlight) job->highlight = g_draw_mark;  // (set_draw_mark; gpu_renderer.cpp see_through)
    {  // (RAY_TRACING_PLAN.md R2) the game's world shadow overlays: SHD_<section>, one per track section chop
        static std::unordered_map<std::uint32_t, bool> shadow;
        auto it = shadow.find(solid.a);
        if (it == shadow.end()) {
            char name[5] = {};
            for (int i = 0; i < 4; ++i) name[i] = static_cast<char>(solid.Name(i));
            if (shadow.size() > 65536) shadow.clear();
            it = shadow.emplace(solid.a, std::strcmp(name, "SHD_") == 0).first;
        }
        job->world_shadow = it->second;
    }
    {  // (RAY_TRACING_PLAN.md 36 D, the lead 2026-11-22: "the world has two skyboxes, the sky and a background, RT off for both")
        // the solids by name: SKYDOME (and its env map copy) and TRN_BACKGROUND (the horizon's mountains, a Z-writing card)
        static std::unordered_map<std::uint32_t, bool> backdrop;
        auto it = backdrop.find(solid.a);
        if (it == backdrop.end()) {
            char name[25] = {};
            for (int i = 0; i < 24; ++i) name[i] = static_cast<char>(solid.Name(i));
            if (backdrop.size() > 65536) backdrop.clear();
            it = backdrop.emplace(solid.a, std::strncmp(name, "SKYDOME", 7) == 0 || std::strncmp(name, "TRN_BACKGROUND", 14) == 0).first;
        }
        job->backdrop = it->second;
    }
    if (static const bool names_log = [] { const char *e = std::getenv("NFS_SOLID_NAMES"); return e && *e == '1'; }(); names_log) {  // (debugging: each solid's name once)
        static std::unordered_map<std::uint32_t, bool> seen;
        if (seen.emplace(solid.a, true).second) {
            char name[25] = {};
            for (int i = 0; i < 24; ++i) name[i] = static_cast<char>(solid.Name(i));
            std::fprintf(stderr, "[solid] %08X %s at %.1f %.1f %.1f\n", solid.a, name, job->matrix[12], job->matrix[13], job->matrix[14]);
        }
    }
    job->packs = g_packs[0] != 0;
    if (shared) {
        job->world_screen = shared->world_screen, job->world_view = shared->world_view;
        if (job->packs) job->world_clip = shared->world_clip;
        job->clip_screen = shared->clip_screen;
    } else {
        job->world_screen = read_mat(ws);
        job->world_view = read_mat(guest::eView{view}.WorldViewMatrix().a);
        if (job->packs) job->world_clip = read_mat(g_packs[0] + game::MatrixPack_WorldClip);
        for (int k = 0; k < 3; ++k) job->clip_screen[k] = job->packs ? pack_clip_screen(k) : std::array<float, 8>{1, 1, 1, 1, 0, 0, 0, 0};
    }
    g_ms.mark(ModelSections::kFill);
    job->mesh = scenery ? scenery_mesh : prepare_mesh(solid.a, palette != 0);  // a palette: max_bone is read now
    // car 67: Gran Turismo 3's body (Modern, the player's car) - not asked for StuffScenery's models (H132: it built the
    // solid's name for each of them, 0.5 ms a tick)
    if (!scenery) {
        // (H160) the game's scratches (SKRATCHES, the vanilla cars' _SCUFFS layer), looked up again every 5 seconds: its pack can be loaded anew
        static std::uint64_t asked = ~0ull;
        if (const std::uint64_t now = ps2::frame_count() / 300; asked != now && native::modern_mode::on() && guest::rd<std::uint32_t>(game::InGameFlag)) {  // (Modern only: a guest call)
            asked = now;
            const ps2::Cpu saved = c;
            std::uint32_t info;
            {
                ps2::NoUnwind hold;
                c.r[4].sd[0] = 0x3D743A07, c.r[5].sd[0] = 0, c.r[6].sd[0] = 0;  // (bStringHash("SKRATCHES"), return_default, include_unloaded)
                ps2::call(c, game::GetTextureInfo, 32);
                info = c.r[2].w[0];
            }
            c = saved;
            native::gt3_body::set_scratches(info ? prepare_texture(info) : TextureRef{});
            static int told = -1;  // (said when it changes)
            if (told != (info != 0)) told = info != 0, std::fprintf(stderr, "[gt3] the scratches (SKRATCHES): %s\n", info ? "found" : "not loaded");
        }
    }
    if (!scenery) native::gt3_body::substitute(*job, solid.a, job->matrix, model);
    // (the lead 2026-12-17) a game car's tail lamps with the lights on and the pedal up: the unlit texture with 40 % of the lit one (Modern: gt3_body.cpp tail_dim)
    if (std::uint32_t unlit = 0, lit = 0; !scenery && model && native::gt3_body::tail_dim(model, &unlit, &lit))
        for (const auto &[info, texture] : textures_seen) {
            if (!info || (info & 3u) || guest::TextureInfo{info}.NameHash() != unlit) continue;
            static std::unordered_map<std::uint32_t, std::pair<std::uint32_t, std::uint64_t>> known;  // the lit texture's NameHash -> its TextureInfo, asked again every 5 seconds
            auto &[at, when] = known[lit];
            if (const std::uint64_t now = ps2::frame_count() / 300 + 1; when != now || !at || guest::TextureInfo{at}.NameHash() != lit) {
                const ps2::Cpu saved = c;
                {
                    ps2::NoUnwind hold;
                    c.r[4].sd[0] = static_cast<std::int32_t>(lit), c.r[5].sd[0] = 0, c.r[6].sd[0] = 0;  // (hash, return_default, include_unloaded)
                    ps2::call(c, game::GetTextureInfo, 32);
                    at = c.r[2].w[0];
                }
                c = saved;
                when = now;
            }
            if (!at) continue;
            const TextureRef was = texture, dim = prepare_texture_mix(info, at, native::gt3_body::tail_dim_level());
            for (ModelJob::Strip &s : job->strips)
                if (s.texture == was) s.texture = dim;
        }
    // (cop_skins.cpp) a police car we made (a car type of its own on a racer's model, e.g. 131 the Diablo's): the strips of
    // its parts that wear the car's skin are drawn in the made police skin; every other car of that model keeps its paint
    if (!scenery && model) {
        static std::unordered_map<std::uint32_t, bool> part;
        auto it = part.find(solid.a);
        if (it == part.end()) {
            char name[25] = {};
            for (int i = 0; i < 24; ++i) name[i] = static_cast<char>(solid.Name(i));
            if (part.size() > 65536) part.clear();
            it = part.emplace(solid.a, native::cop_skins::police_part(name)).first;
        }
        if (it->second)
            if (const std::int32_t type = native::gt3_body::car_type_of(model); native::cop_skins::police_car(type))
            {
                std::uint32_t skin = 0;  // the skin's TextureInfo
                int like = -1;           // a drawn strip in the skin
                for (const auto &[info, texture] : textures_seen)
                    if (const TextureRef police = prepare_texture_police(info, type); police != texture)
                        for (std::size_t i = 0; i < job->strips.size(); ++i)
                            if (ModelJob::Strip &s = job->strips[i]; s.texture == texture) {
                                s.texture = police;
                                if (s.drawn && s.group >= 0 && like < 0) like = static_cast<int>(i), skin = info;
                            }
                // its body: the roof bar's strips after the body's own, drawn like a strip of the skin in their own pictures
                // (also in a call that draws no skin strip - the front end draws a car's alpha-sorted strips in a call of their
                // own, flags 8: the lenses then, the bulbs and the band in the other; the lead's car select had no lenses)
                if (job->mesh && job->mesh->strips.size() == job->strips.size() && native::cop_skins::cuts(solid.NameHash()))
                    if (const native::cop_skins::RoofBar bar = native::cop_skins::with_bar(job->mesh, type); bar.mesh) {
                        job->mesh = bar.mesh;
                        // each bar strip as eModel::RenderStrips would give it on the Lamborghini cop's body: its own VU1 flags and
                        // light material (the game's, by name: elGetLightMaterial), the lenses in the game's own COPLIGHTS texture
                        // (GLOBALB: always loaded; alpha-sorted, env-mapped: what makes them shine red, white and blue), the bulbs
                        // and the band in the bar's picture of the cop's skin with the Diablo skin's state
                        const auto guest_call = [&](std::uint32_t fn, std::uint32_t a0, std::uint32_t a1, std::uint32_t a2) {
                            const ps2::Cpu saved = c;
                            std::uint32_t v;
                            {
                                ps2::NoUnwind hold;
                                c.r[4].sd[0] = static_cast<std::int32_t>(a0), c.r[5].sd[0] = static_cast<std::int32_t>(a1), c.r[6].sd[0] = static_cast<std::int32_t>(a2);
                                ps2::call(c, fn, 32);
                                v = c.r[2].w[0];
                            }
                            c = saved;
                            return v;
                        };
                        // (looked up every time: 0 while its pack is not in - the lead's car select 2026-12-12 had the bar without
                        // lenses, the first look-up's 0 kept - and the pack can be loaded again elsewhere)
                        const std::uint32_t lens_info = guest_call(game::GetTextureInfo, 0x25A3E8CCu, 0, 0);  // (hash, return_default, include_unloaded)
                        static std::unordered_map<std::uint32_t, std::uint32_t> light;  // name hash -> eLightMaterial (the game's list: made at start, kept)
                        bool env_on = false;  // (the caller's disabled flags, e.g. no env map in this view: as the body's strips have them)
                        for (const ModelJob::Strip &b : job->strips) env_on = env_on || (b.drawn && (b.flags & 0x100));
                        std::vector<std::pair<std::uint32_t, std::int16_t>> made;  // this job's: eLightMaterial -> its slot
                        for (std::size_t j = 0; j < bar.picture.size(); ++j) {
                            const bool lens = bar.picture[j] == 0;
                            const guest::TextureInfo info{lens ? lens_info : skin};  // (skin: 0 in a call without skin strips)
                            ModelJob::Strip s;
                            if (!info) {
                                job->strips.push_back(std::move(s));  // (not drawn)
                                continue;
                            }
                            s.drawn = true;
                            s.flags = bar.flags[j] | (info.IsAnySemitransparencyFlag() ? 1u : 0u) | (info.GlossMapInAlpha() ? 4u : 0u);
                            if (!env_on) s.flags &= ~0x100u;
                            const int bias = info.BiasLevel();
                            s.pack = bias == 1 ? 1 : bias == 2 ? 2 : 0;
                            if (s.flags & 0x1C0) {
                                std::uint32_t material = 0;
                                if (bar.light[j]) {
                                    auto it = light.find(bar.light[j]);
                                    if (it == light.end()) it = light.emplace(bar.light[j], guest_call(game::elGetLightMaterial, bar.light[j], 0, 0)).first;
                                    material = it->second;
                                }
                                if (!material) material = guest::rd<std::uint32_t>(kDefaultLightMaterial);
                                for (const auto &[a, slot] : made)
                                    if (a == material) s.material = slot;
                                if (s.material < 0) {
                                    std::array<std::uint32_t, 16> &q = job->materials.emplace_back();
                                    if (material) {
                                        const bool in_game = guest::rd<std::int32_t>(kInGameFlag) != 0 || (native::modern_mode::on() && rt_traced_live());  // (as strip_material)
                                        for (int k = 0; k < 16; ++k) q[static_cast<std::size_t>(k)] = in_game ? guest::eLightMaterial{material}.igDmaData(k) : guest::eLightMaterial{material}.feDmaData(k);
                                    }
                                    s.material = made.emplace_back(material, static_cast<std::int16_t>(job->materials.size() - 1)).second;
                                }
                            }
                            s.texture = lens ? strip_texture(info.a, textures_seen) : prepare_texture_police_bar(skin, type, bar.picture[j]);
                            if (info.ApplyAlphaSorting()) {  // from the scene's alpha sort lists, at the bar strip's own place
                                s.own_sort_point = true;
                                float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
                                for (const Vertex &v : bar.mesh->strips[bar.first + j].vertices) {
                                    const float q[3] = {v.x, v.y, v.z};
                                    for (int k = 0; k < 3; ++k) lo[k] = std::min(lo[k], q[k]), hi[k] = std::max(hi[k], q[k]);
                                }
                                for (int k = 0; k < 3; ++k) s.sort_point[k] = (lo[k] + hi[k]) * 0.5f;
                                sorted.emplace_back(static_cast<int>(job->strips.size()), info.a);
                            } else {
                                s.group = job->strips[static_cast<std::size_t>(like)].group;
                                const int order = info.RenderingOrder();
                                const bool blend = info.IsAnySemitransparencyFlag() != 0;
                                for (std::size_t g = 0; g < job->groups.size(); ++g)
                                    if (job->groups[g].order == order && job->groups[g].blend == blend) s.group = static_cast<std::int16_t>(g);
                                if (s.flags & 0x100) job->groups[static_cast<std::size_t>(s.group)].env = true;
                            }
                            job->strips.push_back(std::move(s));
                        }
                    }
            }
    }
    // (new_tracks.cpp mini_mesh) the track select's 3D map (a solid TRACK<n>_MINI) of a new track: its own lap's mesh
    if (!scenery) {
        static std::unordered_map<std::uint32_t, bool> mini;
        auto it = mini.find(solid.a);
        if (it == mini.end()) {
            char name[25] = {};
            for (int i = 0; i < 24; ++i) name[i] = static_cast<char>(solid.Name(i));
            const std::size_t len = std::strlen(name);
            if (mini.size() > 65536) mini.clear();
            it = mini.emplace(solid.a, std::strncmp(name, "TRACK", 5) == 0 && len > 5 && std::strcmp(name + len - 5, "_MINI") == 0).first;
        }
        if (it->second) {
            std::size_t fill = 0;
            while (fill < job->strips.size() && !job->strips[fill].drawn) ++fill;
            if (MeshRef own = native::new_tracks::mini_mesh(solid.a, solid.NameHash(), job->strips.size(), fill)) job->mesh = std::move(own);
        }
    }
    // (gt3_body.cpp) its glass pieces past the solid's own glass strips: alpha-sorted draws of their own, each in the list of
    // the solid's strip it is drawn like (only when that strip is sorted this frame)
    for (std::size_t i = 0; i < job->strips.size(); ++i)
        if (const int like = job->strips[i].sorted_like; like >= 0)
            for (std::size_t k = 0, n = sorted.size(); k < n; ++k)
                if (sorted[k].first == like) {
                    sorted.emplace_back(static_cast<int>(i), sorted[k].second);
                    break;
                }
    g_ms.mark(ModelSections::kMesh);
    // the palette as it is now (frame memory: gone by the time the draw is composed), as many matrices as the mesh's
    // vertices index
    if (palette && job->mesh)
        for (int b = 0; b <= job->mesh->max_bone; ++b) {
            std::array<float, 16> &m = job->bones.emplace_back();
            for (int k = 0; k < 16; ++k) m[k] = ps2_float(palette + static_cast<std::uint32_t>(b * 64 + k * 4));
        }
    {  // H17: what blending needs (the previous tick's is filled in when the tick's snapshot pairs the instance)
        auto b = std::make_shared<BlendInfo>();
        b->matrix = job->matrix, b->world_view = job->world_view, b->world_screen = job->world_screen, b->world_clip = job->world_clip;
        b->packs = job->packs;
        b->bones = job->bones;
        b->owner = job->solid, b->caller = g_model_caller;  // (logs)
        b->frame = render_tick();  // (H132: the picture's tick, not the live counter)
        job->blend = std::move(b);
    }
    if (light && shared && shared->light == light) {  // (H132) the same light context as the call's last lit model: the view's
        job->light = shared->light_values;
    } else if (light) {  // eLightContext, as SetLightContext uploads it to VU1 (0x120 bytes)
        for (int i = 0; i < 72; ++i) job->light[i] = ps2_float(light + static_cast<std::uint32_t>(i * 4));
        // (only the view's own world light context is kept: a model's own is frame memory, made for it alone)
        if (shared && light == guest::rd<std::uint32_t>(view + 0x70)) shared->light = light, shared->light_values = job->light;
    }
    native::night::game_tick();
    native::weather::game_tick();
    if (native::night::on()) {  // (RAY_TRACING_PLAN.md 37) the night grade: the lights' colours (rows 0-2) and ambient (3);
        // row 17 (unused by VU1's program) carries the prelit grade to the vertex shader (w 1: on)
        const std::array<float, 3> &l = native::night::light(), &a = native::night::ambient(), &w = native::night::world();
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k) job->light[static_cast<std::size_t>(j * 4 + k)] *= l[static_cast<std::size_t>(k)];
        for (int k = 0; k < 3; ++k) job->light[static_cast<std::size_t>(12 + k)] *= a[static_cast<std::size_t>(k)];
        job->light[68] = w[0], job->light[69] = w[1], job->light[70] = w[2], job->light[71] = 1.0f;
        if (job->backdrop) job->light[71] = 2.0f;  // (the sky and the horizon: a night sky - fs_s_compose / surface_source, 37)
    }
    else if (std::array<float, 3> l, a, w; native::weather::grade(l, a, w)) {  // (H142) winter: the same three grades, no night sky
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k) job->light[static_cast<std::size_t>(j * 4 + k)] *= l[static_cast<std::size_t>(k)];
        for (int k = 0; k < 3; ++k) job->light[static_cast<std::size_t>(12 + k)] *= a[static_cast<std::size_t>(k)];
        job->light[68] = w[0], job->light[69] = w[1], job->light[70] = w[2], job->light[71] = 1.0f;
    }
    if (job->bones.empty() && !(job->highlight & 0x40000000u) && (!job->world_shadow || native::rt_ea_set())) {  // (RAY_TRACING_PLAN.md: the frame's TLAS; a see-through car is in no shadow or reflection)
        // (H132) in a frame drawn from the list the note goes through the list's log: made in this order when the picture is
        // ordered, with the notes scene workers make for their models; the frame's own values are read now
        if (list::drawing()) rt_game_frame(job->blend->frame);
        if (!list::rt_model(job->blend->frame, job->mesh, job->matrix, job->light)) rt_game_model(job->blend->frame, job->mesh, job->matrix, job->light);
    }
    rt_game_lamps(job->blend->frame, model, job->matrix);  // (RAY_TRACING_PLAN.md R3: a car body's lit lamps)
    street_lamps(solid, job->mesh, job->matrix, job->blend->frame);
    light_log_note(solid, light, job->light.data());
    // the env pass's texture as AttachMicroCode (0x0010B1F0) gives the microcode (TEX0_2): in a race the sphere map
    // (render target 0xE: FBP 0x180, CT16 256x256); in the front end (H52) the car select's own env map, the static
    // texture 0x4ECC769C the game uploads every frame (AddStaticTextureForDownload at TBP 0x2800): TBW 4, CT32, 256x256
    if (shared && shared->flow != 3) {  // (H132) a race's StuffScenery call: the env map target's values read once a call
        job->env_map = shared->env_map, job->env_size = shared->env_size;
    } else if (guest::rd<std::int32_t>(kCurrentGameFlowState) == 3) {  // GAMEFLOW_STATE_IN_FRONTEND
        job->env_map = {static_cast<float>(kCarSelectEnvMap), 4, 0x00, 0};
        job->env_size = {256, 256};
        // (the lead 2026-12-15: the car select's reflections gone on the PC, colours changing on the console - since phase 7
        // step 1 drew the menus from the list, which uploads nothing into GS memory, so TBP 0x2800 held nothing (PC) or
        // whatever was left there (console)) the env map texture itself, by name, for the renderer to sample natively
        // (frontend_env_texture: the env passes reading TBP 0x2800 bind it instead of a GS-memory surface); once a frame
        static std::uint64_t asked = ~0ull;
        if (const std::uint64_t now = ps2::frame_count(); asked != now) {
            asked = now;
            const ps2::Cpu saved = c;
            std::uint32_t info;
            {
                ps2::NoUnwind hold;
                c.r[4].sd[0] = static_cast<std::int32_t>(0x4ECC769Cu), c.r[5].sd[0] = 0, c.r[6].sd[0] = 0;  // (hash, return_default, include_unloaded)
                ps2::call(c, game::GetTextureInfo, 32);
                info = c.r[2].w[0];
            }
            c = saved;
            native::set_frontend_env_texture(info ? prepare_texture(info) : nullptr);
        }
        static bool told = false;
        if (!told) told = true, std::fprintf(stderr, "[env] front end: env passes sample the car select env map (TBP 0x2800, TBW 4, CT32, 256x256)\n");
    } else {
        const guest::eRenderTarget env_target{kRenderTargets + kEnvMapTarget * guest::eRenderTarget::kSize};
        job->env_map = {static_cast<float>(env_target.FrameAddress() * 32), static_cast<float>(env_target.FrameWidth() / 64),
                        static_cast<float>(env_target.FrameMode()), 0};
        job->env_size = {static_cast<float>(env_target.FrameWidth()), static_cast<float>(env_target.FrameHeight())};
    }
    g_ms.mark(ModelSections::kFill);
    thread_local std::vector<std::uint32_t> ids;
    ids.clear();
    {
        std::lock_guard lock(g_mutex);
        for (std::size_t i = 0; i < job->groups.size(); ++i) {
            ids.push_back(g_next_id++);
            if (g_next_id == 0) g_next_id = 1;
        }
    }
    for (std::size_t i = 0; i < job->groups.size(); ++i) {
        if (listed) {
            list::attach(ids[i], job->groups[i].marker, 0.0f);
            continue;
        }
        const std::uint32_t pos = pos0 + 32u * static_cast<std::uint32_t>(i);
        wr64(pos, 0x1000000000008001ull);  // NLOOP 1 | EOP | NREG 1
        wr64(pos + 8, 0xEull);             // REGS[0] = A+D
        wr64(pos + 16, ids[i]);
        wr64(pos + 24, kGsNop);
        // eAttachDirectData(texture, sort_z 0, packet, 2 quadwords); returns to this call's own $ra. g_attaching: our
        // own marker, past the eAttachDirectData hook (not a particle packet, not a fallback)
        // H77: the common case straight into eDmaDataList::AddData. eAttachDirectData (0x00110768) is, for a texture
        // that has its eActiveTexture (+0x98) and is not alpha sorted (+0x4D), exactly AddData(&active->DmaDataList[
        // CurrentRenderTarget->ID] (+0x10 + ID * 0x20), 4, packet, 2, 0) (both builds): the same writes, without the
        // wrapper's call and its hook (~3000 markers a frame with 16 racers). Otherwise (the first use of a texture this
        // frame: eCreateActiveTexture; alpha sorted) its own code. NFS_FAST_MARKERS=0: always eAttachDirectData.
        static const bool fast_markers = [] { const char *v = std::getenv("NFS_FAST_MARKERS"); return !(v && *v == '0'); }();
        const std::uint32_t texture = job->groups[i].marker, active = guest::rd<std::uint32_t>(texture + 0x98u);
        const std::uint32_t current = guest::rd<std::uint32_t>(kCurrentRenderTarget);
        list::attach(ids[i], texture, 0.0f);  // (H132) the native picture list's record of it
        if (fast_markers && active && current && guest::rd<std::uint8_t>(texture + 0x4Du) == 0) {
            set_gpr(c, 4, active + 0x10u + guest::rd<std::uint32_t>(current) * 0x20u);
            set_gpr(c, 5, 4);
            set_gpr(c, 6, pos);
            set_gpr(c, 7, 2);
            set_gpr(c, 8, 0);
            g_attaching = true;  // (the AddData hook: our marker, not raw data from elsewhere)
            { const ps2::NoUnwind hold; ps2::call(c, kAddData, 32); }
            g_attaching = false;
            continue;
        }
        set_gpr(c, 4, texture);
        set_gpr(c, 5, pos);
        set_gpr(c, 6, 2);
        c.f[12] = 0;
        g_attaching = true;
        { const ps2::NoUnwind hold; ps2::call(c, kAttachDirectData, 32); }
        g_attaching = false;
    }
    // Alpha-sorted strips (car glass): eModel::RenderStrips gives each its own alpha sort key at the view-space depth
    // of its AABB centre (GetAABBZDepth); none when the render target ignores alpha textures (or flags & 0x10). The
    // alpha lists are drawn with matrix pack 0 (pack 1 in the front end, AttachAlphaPolys), not the texture's BiasLevel.
    g_ms.mark(ModelSections::kMarkers);
    const bool ignore_sorted = (target && guest::rd<std::int32_t>(target + 0x54)) || (flags & 0x10);
    const std::uint32_t wv = guest::eView{view}.WorldViewMatrix().a;
    if (!sorted.empty() && !ignore_sorted && wv) {
        const Mat lv = mul(read_mat(matrix), read_mat(wv));
        const bool front_end = guest::rd<std::int32_t>(kCurrentGameFlowState) == 3;  // GAMEFLOW_STATE_IN_FRONTEND
        job->sorted_pack = front_end ? 1 : 0;
        const guest::eStripEntry table{solid.StripEntryTable()};
        for (const auto &[strip, texture] : sorted) {
            float centre[3];
            if (static_cast<std::size_t>(strip) < job->strips.size() && job->strips[static_cast<std::size_t>(strip)].own_sort_point) {
                for (int k = 0; k < 3; ++k) centre[k] = job->strips[static_cast<std::size_t>(strip)].sort_point[k];
            } else {
                const guest::eStripEntry e{table.a + static_cast<std::uint32_t>(strip) * guest::eStripEntry::kSize};
                for (int k = 0; k < 3; ++k) centre[k] = (e.AABBMin(k) + e.AABBMax(k)) * 0.5f;
            }
            const float sort_z = centre[0] * lv[2] + centre[1] * lv[6] + centre[2] * lv[10] + lv[14];
            const std::uint32_t id = attach_packet(c, texture, sort_z);
            if (!id) break;
            const guest::TextureInfo info{texture};
            // (own_strips_hidden: what gt3_body.cpp set, null or the GT3 glass drawn in this glass strip's place)
            if (!job->own_strips_hidden) job->strips[static_cast<std::size_t>(strip)].texture = strip_texture(texture, textures_seen);
            job->sorted.push_back(ModelJob::Sorted{strip, info.IsAnySemitransparencyFlag() != 0, info.bWriteZ() != 0});
            ids.push_back(id);
        }
    }
    g_ms.mark(ModelSections::kSorted);
    model_trace(solid, flags, "queued: groups, sorted", static_cast<long>(job->groups.size()), static_cast<long>(job->sorted.size()));
    post_job(job, ids);
    g_ms.mark(ModelSections::kPost);
    if (scenery && scenery_job_mode() == 2 && scenery_template && shared) {  // check: the worker's making of the same job
        SceneryBatch b;
        b.call = *shared, b.packs = g_packs[0] != 0;
        b.target_id = target ? static_cast<std::int32_t>(guest::rd<std::uint32_t>(target)) : -1;
        b.target_ignores_alpha = target && guest::rd<std::int32_t>(target + 0x54);
        b.frame = job->blend->frame;
        b.night = native::night::on();
        if (b.night) b.night_light = native::night::light(), b.night_ambient = native::night::ambient(), b.night_world = native::night::world();
        else b.night = native::weather::grade(b.night_light, b.night_ambient, b.night_world);  // (H142: winter's cooler light)
        if (shared->flow == 3) b.env_map = {static_cast<float>(kCarSelectEnvMap), 4, 0x00, 0}, b.env_size = {256, 256};
        else b.env_map = shared->env_map, b.env_size = shared->env_size;
        SceneryItem it;
        it.t = scenery_template, it.model = model, it.solid = solid.a, it.flags = flags, it.matrix = read_mat(matrix), it.highlight = job->highlight;
        it.caller = g_model_caller;
        if (light && shared->light == light) {
            it.light = -2;
        } else if (light) {
            it.light = 0;
            b.lights.emplace_back();
            for (int i = 0; i < 72; ++i) b.lights[0][static_cast<std::size_t>(i)] = ps2_float(light + static_cast<std::uint32_t>(i * 4));
        }
        ModelJob again;
        std::vector<std::uint32_t> ids2;
        std::vector<list::Event> events;
        std::vector<list::RtModel> rt;
        std::uint32_t next = 1;
        scenery_build(b, it, again, ids2, next, events, rt);
        const ModelJob &j = *job;
        bool same = again.solid == j.solid && again.caller == j.caller && again.highlight == j.highlight && again.world_shadow == j.world_shadow &&
                    again.backdrop == j.backdrop && again.mesh == j.mesh && again.matrix == j.matrix && again.world_screen == j.world_screen &&
                    again.world_view == j.world_view && again.world_clip == j.world_clip && again.packs == j.packs && again.clip_screen == j.clip_screen &&
                    again.sorted_pack == j.sorted_pack && again.light == j.light && again.env_map == j.env_map && again.env_size == j.env_size &&
                    again.materials == j.materials && again.strips.size() == j.strips.size() && again.groups.size() == j.groups.size() &&
                    again.sorted.size() == j.sorted.size() && ids2.size() == ids.size() && events.size() == ids.size() &&
                    rt.size() == ((j.bones.empty() && (!j.world_shadow || native::rt_ea_set())) ? 1u : 0u);
        for (std::size_t i = 0; same && i < j.strips.size(); ++i) {
            const ModelJob::Strip &x = again.strips[i], &y = j.strips[i];
            same = x.drawn == y.drawn && x.pack == y.pack && x.material == y.material && x.group == y.group && x.flags == y.flags && x.texture == y.texture;
        }
        for (std::size_t i = 0; same && i < j.groups.size(); ++i) {
            const ModelJob::Group &x = again.groups[i], &y = j.groups[i];
            same = x.order == y.order && x.blend == y.blend && x.marker == y.marker && x.writes_z == y.writes_z && x.env == y.env;
        }
        for (std::size_t i = 0; same && i < j.sorted.size(); ++i)
            same = again.sorted[i].strip == j.sorted[i].strip && again.sorted[i].blend == j.sorted[i].blend && again.sorted[i].writes_z == j.sorted[i].writes_z;
        if (same && j.blend && again.blend)
            same = again.blend->matrix == j.blend->matrix && again.blend->world_view == j.blend->world_view && again.blend->world_screen == j.blend->world_screen &&
                   again.blend->world_clip == j.blend->world_clip && again.blend->packs == j.blend->packs && again.blend->frame == j.blend->frame;
        SceneryJobStats &st = g_scenery_job_stats;
        ++st.checked, st.differ += !same;
        if (!same) {
            static int told = 0;
            if (told++ < 10)
                std::fprintf(stderr, "[scenery job] check: solid %08X differs (groups %zu / %zu, sorted %zu / %zu, ids %zu / %zu, events %zu, light %d, packs %d / %d)\n", solid.a,
                             again.groups.size(), j.groups.size(), again.sorted.size(), j.sorted.size(), ids2.size(), ids.size(), events.size(), it.light, again.packs, j.packs);
        }
        if (st.checked % 200000 == 0)
            std::fprintf(stderr, "[scenery job] check: %llu models made again as a scene worker would, %llu differ\n", static_cast<unsigned long long>(st.checked.load()),
                         static_cast<unsigned long long>(st.differ.load()));
    }
    scene::add_model(view, model, matrix, c.r[29].w[0], g_model_caller, palette != 0, job);  // the tick's scene snapshot (phase 2)
    g_ms.mark(ModelSections::kScene);
    ++g_replaced;
    return true;
}

}  // namespace

}

namespace native {

// H77: the model hook's own marker call is under way (render_hooks.cpp's AddData hook leaves it out of the leftovers)
bool attaching_marker() { return g_attaching; }

void scenery_call_begin() {
    scenery_flush();  // (step 3c) the call before's open batch
    g_scenery_call.fetch_add(1, std::memory_order_relaxed);
}

namespace {
std::uint64_t g_render_tick = 0;
bool g_render_tick_set = false;
bool render_tick_on() {
    static const bool on = [] { const char *e = std::getenv("NFS_RENDER_TICK"); return !(e && *e == '0'); }();
    return on;
}
}
void begin_render_tick() {
    g_render_tick = ps2::frame_count(), g_render_tick_set = true;
}
std::uint64_t render_tick() {
    // (not inside a frame begun by this run - a state loaded mid-frame: the live counter)
    return render_tick_on() && g_render_tick_set ? g_render_tick : ps2::frame_count();
}
// H71: the models of the frame not handed over to the builder yet (post_job's batches), before the frame is sent
void models_frame_end() {
    hand_over();
    // (H153) the scenery's templates hold their models and textures (they kept every race's: the lead's drive, 2026-12-15):
    // emptied at each change between playing and leaving / loading, so the first pictures after a load make the new ones. (Not
    // "while loading": the loading screens need not come through here.)
    static bool playing = false;
    const char *const phase = ps2::flight::phase();
    if (const bool now = std::strcmp(phase, "race") == 0 || std::strcmp(phase, "menus") == 0; now != playing) playing = now, g_templates.clear();
    load_age_frame();
}

void light_log_frame_end() {
    if (!light_log_name()) return;
    for (const LightNote &n : g_light_notes) {
        double hook = 0, end = 0, diff = 0;
        for (int i = 0; i < 72; ++i) {
            const float now = guest::rd<float>(n.light + static_cast<std::uint32_t>(i * 4));
            hook += std::fabs(n.at_hook[i]), end += std::fabs(now), diff += std::fabs(now - n.at_hook[i]);
        }
        std::fprintf(stderr, "[light] frame %llu: context %08X at the hook %.3f, at the frame's end %.3f, differ by %.3f | hook first8:",
                     static_cast<unsigned long long>(ps2::frame_count()), n.light, hook, end, diff);
        for (int i = 0; i < 8; ++i) std::fprintf(stderr, " %.3f", n.at_hook[i]);
        for (int i = 0; i < 72; ++i) {
            std::uint32_t bits;
            std::memcpy(&bits, &n.at_hook[i], 4);
            if ((bits & 0x7F800000u) == 0x7F800000u) std::fprintf(stderr, " | [%d]=%08X", i, bits);
        }
        static const long full = [] { const char *v = std::getenv("NFS_LIGHT_LOG_FULL"); return v ? std::atol(v) : -1L; }();
        if (full >= 0 && std::labs(static_cast<long>(ps2::frame_count()) - full) <= 2) {
            std::fprintf(stderr, "\n[light]   all:");
            for (int i = 0; i < 72; ++i) std::fprintf(stderr, "%s%g", i % 4 ? "," : " | ", n.at_hook[i]);
        }
        std::fprintf(stderr, "\n");
    }
    g_light_notes.clear();
}
}

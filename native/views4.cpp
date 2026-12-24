// H109 phase 4 (SPLIT_SCREEN_PLAN.md): players 3 and 4 seen - their views drawn by the game's own frame, eDisplayFrame.
//
// The game has views for two players: eViews[10] (0 the flailer / HUD, 1 / 2 the players, 3 player 1's mirror, 4-9 the
// environment map's faces) and 22 render targets. eDisplayFrame works through the player views in fixed loops (1..2,
// 1..3 or 1..9 per pass), and every texture keeps a draw list per render-target ID (eActiveTexture::DmaDataList[22],
// eAttachDirectData; RenderTargetAlphaLists[22], RenderTargetTextureInfos[22]), so new target IDs past 21 do not fit.
//
// Views: players 3 / 4 get views 10 / 11 in the reserve (players.hpp kViews), made by the game's eView::eView, with their
// own cameras (Camera::Camera); eGetView(10 / 11) answers them. Their players' ViewID is 10 / 11 (players.cpp), so the
// game's camera coordinators and movers put their movers on them as for players 1 / 2.
// Targets: they draw into targets 4 / 5 (QUINCUNX_PLAYER1 / 2: the second fields of players 1 / 2's views, used only in
// DisplayBufferMode QUINCUNX, never in the port's full-height frame). While 3-4 players race (active()), targets 4 / 5
// are copies of target 1 each frame (their ID and name kept) and views 1 / 2 have no pRenderTarget1; when it ends, both
// are put back as they were (kSavedTargets).
// Layout (each frame after the game's MaybeChangeViewMode, at eDisplayFrame's UpdateGifTags loop): 4 players in quarters
// (1 top left, 2 top right, 3 bottom left, 4 bottom right); 3 players: 1 / 2 the top half's halves, 3 the whole bottom
// half (the lead, 2026-11-17).
// The frame: the hooks below act only when called from eDisplayFrame ($ra inside it) for view 1, and do the same work for
// views 10 / 11 first, as eDisplayFrame's loop does it for view 1:
//   eView::CalculateViewMatricies(view 1, ...)   ours with view 1's arguments (with ID 2 for the call: CreateViewMatricies'
//                                                near-Z rule is for the player views, IDs 1 / 2)
//   eView::SetupWorldLightContext(view 1)        ours
//   GrandSceneryCullInfo::DoCulling(grand)       our cull infos appended (before_culling, from port/scenery.cpp's hook)
//   SetupRenderTargetPtrs(targets, view 1)       the pass's body for ours: the pass is told by the first call eDisplayFrame
//                                                makes after that call site (StuffSky; StuffScenery: the scene; RenderCars;
//                                                RenderDashboards; DisplayFilter), read once from eDisplayFrame's code, as
//                                                are the registers the dashboards / filters passes take their DMA chains
//                                                from. The passes for view 0 (flailer layers, mirrors) are not players'.
// Original, Modern without the moved tables, and races of 1-2 players: every hook lets the game's code run unchanged.
// The HUDs: hud4.cpp. Known gaps: RenderCars' zone check for the car's own player (players 1 / 2 only: damage drawn above
// the car in zones 6 / 7). The native fog draws views 10 / 11 too (compose.cpp, fog_view).

#include "port/coupling_probe.hpp"
#include "port/render_window.hpp"
#include "views4.hpp"

#include "frontend4.hpp"
#include "game/game.hpp"
#include "hud4.hpp"
#include "players.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

namespace native::views4 {

namespace {

using native::players::kCameras;
using native::players::kMaxPlayers;
using native::players::kSavedTarget1;
using native::players::kSavedTargets;
using native::players::kViews;
using native::players::kViewsState;

constexpr std::uint32_t kViewSize = 0x80u, kTargetSize = 0xB0u, kCameraSize = 0x1D0u;
// eView: ID +0, Active +4 (int8), pRenderTarget0 +0x30, pRenderTarget1 +0x34, pCamera +0x38, WorldScreenClipMatrix +0x50
constexpr std::uint32_t kViewActive = 0x4u, kViewTarget0 = 0x30u, kViewTarget1 = 0x34u, kViewCamera = 0x38u, kViewScreenClip = 0x50u;
// eRenderTarget: ID +0, Name +4, Active +8, ScissorX / Y / W / H +0x14.., MatrixPack0 / 1 / 2 +0x8C / +0x90 / +0x94
constexpr std::uint32_t kTargetActive = 0x8u, kScissor = 0x14u, kPack0 = 0x8Cu, kPack1 = 0x90u, kPack2 = 0x94u;
constexpr std::uint32_t kFirstTarget = 4u;                // players 3 / 4: targets 4 / 5
constexpr std::uint32_t kInfoSize = 0xD0u, kNumCullInfos = 0x820u, kMaxCullInfos = 10u;  // GrandSceneryCullInfo
constexpr std::uint32_t kQuincunx = 3u;                   // EDISP_QUINCUNX
constexpr std::uint32_t kTwoPlayers = 3u;                 // EVIEWMODE_TWOH
constexpr std::uint32_t kReadyMagic = 0x34574956u;        // "VIW4"

std::uint32_t view_of(int k) { return kViews + static_cast<std::uint32_t>(k) * kViewSize; }
std::uint32_t game_view(int id) { return game::eViews + static_cast<std::uint32_t>(id) * kViewSize; }
std::uint32_t target(std::uint32_t id) { return game::RenderTargets + id * kTargetSize; }
std::uint32_t player(int n) { return ps2::ld32(native::players::by_number() + 4u * static_cast<std::uint32_t>(n)); }
bool ready() { return native::players::moved() && ps2::ld32(kViewsState) == kReadyMagic; }
bool active() { return ready() && ps2::ld32(kViewsState + 4) != 0; }
// player 2 + k is in the race on its view
bool has_player(int k) {
    const std::uint32_t p = player(2 + k);
    return p && static_cast<std::int32_t>(ps2::ld32(p + game::Player_ViewID)) == kFirstView + k;
}
// player 2 + k's view is in use: its player races on it, or its car selector shows on it (frontend4.cpp)
bool shown(int k) { return has_player(k) || native::frontend4::selector_on(k); }
bool drawn(int k) {
    const std::uint32_t v = view_of(k), t = ps2::ld32(v + kViewTarget0);
    return ps2::ld8(v + kViewActive) != 0 && t && ps2::ld32(t + kTargetActive) != 0;
}
bool from_display_frame(std::uint32_t ra) { return ra >= game::eDisplayFrame && ra < game::eDisplayFrame_End; }

// a call of game code from a hook, the caller's registers kept (the float arguments as the caller has them)
void call(ps2::Cpu &c, std::uint32_t fn, std::initializer_list<std::uint32_t> args) {
    const ps2::Cpu saved = c;
    {
        ps2::NoUnwind hold;
        int r = 4;
        for (std::uint32_t a : args) c.r[r++].sd[0] = static_cast<std::int32_t>(a);
        ps2::call(c, fn, 32);
    }
    c = saved;
}

// ---- eDisplayFrame's passes, read from its code once ----

enum class Pass { none, sky, scene, cars, frontend_cars, dashboards, filters };
struct Site {
    std::uint32_t ra;
    Pass pass;
    int chain = 0, texture_chain = 0;  // the caller's registers holding the pass's DMA chains (dashboards, filters)
};
std::array<Site, 16> g_sites{};
int g_num_sites = -1;

std::uint32_t jal_target(std::uint32_t at, std::uint32_t word) { return (at & 0xF0000000u) | ((word & 0x03FFFFFFu) << 2); }
bool is_jal(std::uint32_t word) { return (word >> 26) == 3u; }
// the register last moved into argument register `arg` around the call at `jal` (move = addu / daddu / or rd, rs, zero),
// up to its delay slot; 0 if none
int moved_into(std::uint32_t jal, int arg) {
    int from = 0;
    for (std::uint32_t a = jal - 6u * 4u; a <= jal + 4u; a += 4u) {
        const std::uint32_t w = ps2::ld32(a), funct = w & 0x3Fu;
        if ((w >> 26) == 0 && ((w >> 16) & 31u) == 0 && static_cast<int>((w >> 11) & 31u) == arg && (funct == 0x21u || funct == 0x2Du || funct == 0x25u))
            from = static_cast<int>((w >> 21) & 31u);
    }
    return from;
}

void scan_sites() {
    g_num_sites = 0;
    for (std::uint32_t a = game::eDisplayFrame; a < game::eDisplayFrame_End; a += 4u) {
        const std::uint32_t w = ps2::ld32(a);
        if (!is_jal(w) || jal_target(a, w) != game::SetupRenderTargetPtrs) continue;
        Site s{a + 8u, Pass::none};
        for (std::uint32_t b = a + 8u; b < a + 8u + 24u * 4u && b < game::eDisplayFrame_End; b += 4u) {
            const std::uint32_t x = ps2::ld32(b);
            if (!is_jal(x)) continue;
            const std::uint32_t t = jal_target(b, x);
            if (t == game::SetupRenderTargetPtrs) break;
            if (t == game::StuffSky) s.pass = Pass::sky;
            else if (t == game::GrandSceneryCullInfo_StuffScenery) s.pass = Pass::scene;
            else if (t == game::RenderCars) s.pass = Pass::cars;
            else if (t == game::RenderFrontEndCars) s.pass = Pass::frontend_cars;  // (the front end's solid pass: no RenderCars before it)
            else if (t == game::DisplayFilter) s.pass = Pass::filters, s.chain = moved_into(b, 5), s.texture_chain = moved_into(b, 6);
            else if (t == game::RenderDashboards) {
                s.pass = Pass::dashboards;
                for (std::uint32_t d = b + 8u; d < b + 8u + 8u * 4u; d += 4u)  // its AttachSolidPolys(chain, texture chain)
                    if (const std::uint32_t y = ps2::ld32(d); is_jal(y) && jal_target(d, y) == game::AttachSolidPolys) {
                        s.chain = moved_into(d, 4), s.texture_chain = moved_into(d, 5);
                        break;
                    }
            } else continue;
            break;
        }
        if (s.pass != Pass::none && ((s.pass != Pass::dashboards && s.pass != Pass::filters) || (s.chain && s.texture_chain)) &&
            g_num_sites < static_cast<int>(g_sites.size()))
            g_sites[g_num_sites++] = s;
    }
    std::fprintf(stderr, "[views4] eDisplayFrame: %d player passes found for players 3 / 4\n", g_num_sites);
}

const Site *site_at(std::uint32_t ra) {
    if (g_num_sites < 0) scan_sites();
    for (int i = 0; i < g_num_sites; ++i)
        if (g_sites[i].ra == ra) return &g_sites[i];
    return nullptr;
}

// ---- the frame's state for our views ----

std::uint32_t g_grand = 0;
std::uint32_t g_culled = 0;  // bit k: view k's cull info is in g_grand this frame

void body(ps2::Cpu &c, const Site &s, std::uint32_t v, std::uint32_t t, int k) {
    call(c, game::eSetCurrentView, {v});
    call(c, game::eSetCurrentRenderTarget, {t});
    switch (s.pass) {
    case Pass::sky:
        call(c, game::StuffSky, {v});
        break;
    case Pass::scene:  // as eDisplayFrame's stage 2 (release 0x1131D0..)
        if (g_grand && (g_culled >> k & 1u)) call(c, game::GrandSceneryCullInfo_StuffScenery, {g_grand, v});
        call(c, game::DrawNisObjects, {v});
        call(c, game::StuffSun, {v});
        call(c, game::RenderClans, {ps2::ld32(v + kViewScreenClip), v});
        call(c, game::RenderHudIntercepts, {v});
        call(c, game::RenderTrackMarkers, {v});
        call(c, game::RenderDebugTopology, {v});
        call(c, game::RenderTrackMarkers, {v});
        call(c, game::RenderDebugTopology, {v});
        call(c, game::RenderVisibleZones, {v});
        call(c, game::RenderTrackRoutes, {v});
        call(c, game::RenderCameraMovers, {v});
        call(c, game::Player_RenderPlayers, {v});
        call(c, game::RenderWorldObjects, {v});
        call(c, game::RenderFlailerModels, {});
        call(c, game::eRenderWorldLightFlares, {v});
        call(c, game::AcidEffectSystem_RenderEffects, {game::FrameEffects, v});
        call(c, game::AcidEffectSystem_RenderEffects, {game::WorldEffects, v});
        call(c, game::AcidEffectSystem_RenderDebug, {game::WorldEffects, v});
        break;
    case Pass::cars:
        call(c, game::RenderCars, {v});
        call(c, game::RenderFrontEndCars, {v, 0, 1, 1, 1});
        call(c, game::RenderFrontEndCars, {v, 1, 0, 0, 1});
        break;
    case Pass::frontend_cars:  // as eDisplayFrame's front-end stage (CurrentGameFlowState IN_FRONTEND)
        call(c, game::RenderFrontEndCars, {v, 1, 0, 1, 0});
        break;
    case Pass::dashboards: {  // matrix packs 0 / 1 are pack 2 around the dashboards, then their polys attached
        const std::uint32_t chain = c.r[s.chain].w[0], texture_chain = c.r[s.texture_chain].w[0];
        const std::uint32_t p0 = ps2::ld32(t + kPack0), p1 = ps2::ld32(t + kPack1), p2 = ps2::ld32(t + kPack2);
        ps2::st32(t + kPack1, p2);
        ps2::st32(t + kPack0, p2);
        call(c, game::RenderDashboards, {v});
        call(c, game::AttachSolidPolys, {chain, texture_chain});
        call(c, game::AttachAlphaPolys, {chain, texture_chain});
        ps2::st32(t + kPack1, p1);
        ps2::st32(t + kPack0, p0);
        break;
    }
    case Pass::filters: {
        const std::uint32_t chain = c.r[s.chain].w[0], texture_chain = c.r[s.texture_chain].w[0];
        call(c, game::DisplayFilter, {v, chain, texture_chain});
        call(c, game::DisplayRadialBlur, {v, chain, texture_chain});
        call(c, game::DisplayBlendPrevious, {v, chain, texture_chain});
        break;
    }
    case Pass::none:
        break;
    }
}

// ---- entering / leaving 3-4 players, the layout ----

void set_scissor(std::uint32_t t, std::int32_t x, std::int32_t y, std::int32_t w, std::int32_t h) {
    ps2::st32(t + kScissor, static_cast<std::uint32_t>(x));
    ps2::st32(t + kScissor + 4, static_cast<std::uint32_t>(y));
    ps2::st32(t + kScissor + 8, static_cast<std::uint32_t>(w));
    ps2::st32(t + kScissor + 12, static_cast<std::uint32_t>(h));
}
void copy(std::uint32_t to, std::uint32_t from, std::uint32_t bytes) {
    for (std::uint32_t i = 0; i < bytes; i += 4) ps2::st32(to + i, ps2::ld32(from + i));
}

void leave() {
    for (std::uint32_t k = 0; k < 2; ++k) {
        copy(target(kFirstTarget + k), kSavedTargets + k * kTargetSize, kTargetSize);
        ps2::st32(game_view(1 + static_cast<int>(k)) + kViewTarget1, ps2::ld32(kSavedTarget1 + 4 * k));
        ps2::st8(view_of(static_cast<int>(k)) + kViewActive, 0);
    }
    ps2::st32(kViewsState + 4, 0);
    std::fprintf(stderr, "[views4] back to the game's views (targets 4 / 5 put back)\n");
}

void enter() {
    for (std::uint32_t k = 0; k < 2; ++k) {
        copy(kSavedTargets + k * kTargetSize, target(kFirstTarget + k), kTargetSize);
        ps2::st32(kSavedTarget1 + 4 * k, ps2::ld32(game_view(1 + static_cast<int>(k)) + kViewTarget1));
    }
    ps2::st32(kViewsState + 4, 1);
    std::fprintf(stderr, "[views4] players 3 / 4 seen: views 10 / 11 on targets 4 / 5\n");
}

// the frame's layout, after the game's MaybeChangeViewMode (eDisplayFrame's first work on the views), before the targets'
// GS packets are made
void lay_out() {
    // only while the game shows its two players' views (EVIEWMODE_TWOH: both have camera movers, from the countdown on;
    // the race's intro is one view, the game's own)
    const bool want = ready() && (shown(0) || shown(1)) && ps2::ld32(game::DisplayBufferMode) != kQuincunx &&
                      ps2::ld32(game::RenderingViewMode) == kTwoPlayers;
    if (want != active()) want ? enter() : leave();
    if (!want) return;
    const std::uint32_t main = ps2::ld32(game::MainDraw0Context);
    const std::int32_t w = static_cast<std::int32_t>(ps2::ld32(main + kScissor + 8)), h = static_cast<std::int32_t>(ps2::ld32(main + kScissor + 12));
    const std::int32_t hw = w / 2, hh = h / 2;
    const bool four = shown(1);
    for (int k = 0; k < 2; ++k) {
        const std::uint32_t t = target(kFirstTarget + static_cast<std::uint32_t>(k));
        copy(t + 8, target(1) + 8, kTargetSize - 8);  // target 1's, its own ID and name kept
        ps2::st32(game_view(1 + k) + kViewTarget1, 0);
        const bool on = shown(k);
        ps2::st32(t + kTargetActive, on ? 1u : 0u);
        ps2::st8(view_of(k) + kViewActive, on ? 1u : 0u);
    }
    set_scissor(target(1), 0, 0, hw, hh);
    set_scissor(target(2), hw, 0, w - hw, hh);
    set_scissor(target(kFirstTarget), 0, hh, four ? hw : w, h - hh);
    set_scissor(target(kFirstTarget + 1), hw, hh, w - hw, h - hh);
}

// LAN play, each machine its own view (LAN_PLAY_PLAN.md; the lead, 2026-12-21: "a true two window 1 player"): the game still shows its two players'
// views - on EVERY machine of the session, so the games stay the same - but both over the whole screen (a target's scissor is all that makes a half:
// the projection is in pixels, see below), and each machine draws only its own player's (compose.cpp asks own_view_hidden)
bool own_views_on() {
    static const bool off = [] { const char *v = std::getenv("NFS_LAN_OWN_VIEW"); return v && *v == '0'; }();
    // (3 - 4 players too since the session's processor runs four times as fast - runtime system.cpp g_ee_speed: before, a machine's game loops fell on
    // other fields than the others' and the games parted. NFS_LAN_OWN_VIEW=2: only for two, the others see the split picture)
    static const bool two = [] { const char *v = std::getenv("NFS_LAN_OWN_VIEW"); return v && *v == '2'; }();
    // (a device with several players: every machine shows all the players' views for now - its own halves / quarters are to come)
    return !off && ps2::lan_player() >= 0 && ps2::lan_local_players() == 1 && ps2::lan_machines() == ps2::lan_players() && (ps2::lan_players() == 2 || (!two && ps2::lan_players() > 2));
}
std::atomic<int> g_hidden_target{-1};  // the other player's render target while both views are shown (-1: none)
std::atomic<std::uint32_t> g_hidden_mask{0};  // the other players' render targets (a bit each) while the players' views are shown
// player k's render target: 1 / 2 the game's, players 3 / 4's kFirstTarget / + 1 (lay_out)
int target_of(int k) { return k < 2 ? 1 + k : static_cast<int>(kFirstTarget) + k - 2; }
void own_views() {
    const bool views = own_views_on() && ps2::ld32(game::DisplayBufferMode) != kQuincunx && ps2::ld32(game::RenderingViewMode) == kTwoPlayers;
    const bool two = views && !active(), more = views && active();  // (3 - 4 players: lay_out has just made its quarters)
    const int me = ps2::lan_player();
    g_hidden_target.store(two ? (me == 0 ? 2 : 1) : -1, std::memory_order_relaxed);
    std::uint32_t mask = 0;
    for (int k = 0; views && k < (two ? 2 : 4); ++k)
        if (k != me) mask |= 1u << target_of(k);
    g_hidden_mask.store(mask, std::memory_order_relaxed);
    if (!views) return;
    const std::uint32_t main = ps2::ld32(game::MainDraw0Context);
    const std::int32_t w = static_cast<std::int32_t>(ps2::ld32(main + kScissor + 8)), h = static_cast<std::int32_t>(ps2::ld32(main + kScissor + 12));
    for (int k = 0; k < (more ? 4 : 2); ++k) set_scissor(target(static_cast<std::uint32_t>(target_of(k))), 0, 0, w, h);
}

// ---- hooks ----

// eView *eGetView(int view_id): 10 / 11 our views
bool get_view(ps2::Cpu &c) {
    const std::int32_t id = static_cast<std::int32_t>(c.r[4].w[0]);
    if (id < kFirstView || id >= kFirstView + kMaxPlayers - 2 || !native::players::moved()) return false;
    make_views(c);
    c.r[2].sd[0] = static_cast<std::int32_t>(view_of(id - kFirstView));
    return true;
}

// eRenderTarget::UpdateGifTags(eRenderTarget *, int, int, int, int): before eDisplayFrame's loop over the 22 targets
// (target 0), our layout over the one the game's MaybeChangeViewMode has just set (that function waits for the GS: it is
// not called from here)
bool update_gif_tags(ps2::Cpu &c) {
    if (c.r[4].w[0] != target(0) || !native::players::moved() || !from_display_frame(c.r[31].w[0])) return false;
    if (ready()) lay_out();  // (not made in a session with two players only: their HUDs are still hud4's, a cop player 2's)
    own_views();
    native::hud4::frame(c, active() && (has_player(0) || has_player(1)));  // the players' HUDs (phase 5; not the car select's views)
    g_grand = 0, g_culled = 0;  // a new frame
    return false;
}

// eView::CalculateViewMatricies(eView *, float, float, float): for view 1 from eDisplayFrame, ours first
//
// (the lead, 2026-11-18, R1s: "you can't see the whole car", "snap that spotlight to the bottom edge of each box", "the car
// swap's spotlight from the previous position ends up on the car", "the car gets clipped at the 4:3 borders") the 4-way car
// select's quarters (views 1 / 2 / 10 / 11, front end only; player 3 of 3 keeps the game's two-player half):
// - the 3D projection is in pixels (CreateViewMatricies: view_to_screen's scales are the target's AspectRatioX / Y times H,
//   the scissor only centres it): the targets get kScale of the main context's 3D aspect factors (eRenderTarget::
//   UpdateGifTags copies the main context's back into them every frame), so the picture is the game's two-player half's
//   at half size, as the quarter's 2D (hud_layout fit_element) is: the car swap's CAR_FADE_OVERLAY (a picture of the floor
//   and its light drawn over the sinking car) lands on the 3D light;
// - its centre (the globals CenterX / CenterY, 2048: view_to_screen's) moved by kOffX / kOffY of the quarter, for these
//   views' matrices only: the light on the quarter's bottom edge, where hud_layout puts the two-player half's bottom (its
//   "stage": the overlay, GRID, BLACKMASK);
// - the culling / clipping frustum (view_to_clip: the scissor's size x ClipVolumeScaleX / Y, made for a picture at full
//   scale centred on the scissor) widened to the picture's farthest edge from the moved centre.
// (kScale, kOffX, kOffY: the two-player half's light measured against the quarter's, 3x frames, 2026-11-18)
constexpr std::uint32_t kAspectRatioX = 0x58u, kAspectRatioY = 0x5Cu;
constexpr float kScale = 0.407f, kOffX = 0.118f, kOffY = 0.317f;
float rdf(std::uint32_t at) {
    const std::uint32_t w = ps2::ld32(at);
    float f;
    std::memcpy(&f, &w, 4);
    return f;
}
void wrf(std::uint32_t at, float f) {
    std::uint32_t w;
    std::memcpy(&w, &f, 4);
    ps2::st32(at, w);
}
void scale_aspect() {
    const std::uint32_t main = ps2::ld32(game::MainDraw0Context);
    for (const std::uint32_t id : {1u, 2u, kFirstTarget, kFirstTarget + 1u}) {
        if (id == kFirstTarget && !shown(1)) continue;
        for (const std::uint32_t at : {kAspectRatioX, kAspectRatioY}) wrf(target(id) + at, rdf(main + at) * kScale);
    }
}

bool g_centring = false;
void calculate_lowered(ps2::Cpu &c, std::uint32_t v) {
    const std::uint32_t t = ps2::ld32(v + kViewTarget0);
    const float sw = static_cast<float>(static_cast<std::int32_t>(ps2::ld32(t + kScissor + 8)));
    const float sh = static_cast<float>(static_cast<std::int32_t>(ps2::ld32(t + kScissor + 12)));
    const std::uint32_t old[4] = {ps2::ld32(game::CenterX), ps2::ld32(game::CenterY), ps2::ld32(game::ClipVolumeScaleX), ps2::ld32(game::ClipVolumeScaleY)};
    wrf(game::CenterX, rdf(game::CenterX) + kOffX * sw);
    wrf(game::CenterY, rdf(game::CenterY) + kOffY * sh);
    wrf(game::ClipVolumeScaleX, rdf(game::ClipVolumeScaleX) * (0.5f + kOffX) / (0.5f * kScale));
    wrf(game::ClipVolumeScaleY, rdf(game::ClipVolumeScaleY) * (0.5f + kOffY) / (0.5f * kScale));
    g_centring = true;
    call(c, game::eView_CalculateViewMatricies, {v});
    g_centring = false;
    ps2::st32(game::CenterX, old[0]), ps2::st32(game::CenterY, old[1]);
    ps2::st32(game::ClipVolumeScaleX, old[2]), ps2::st32(game::ClipVolumeScaleY, old[3]);
}

bool calculate_view_matricies(ps2::Cpu &c) {
    if (g_centring || !active() || !from_display_frame(c.r[31].w[0])) return false;
    const bool front_end = ps2::ld32(game::CurrentGameFlowState) == 3u;  // (GAMEFLOW_STATE_IN_FRONTEND)
    const std::uint32_t view = c.r[4].w[0];
    if (front_end && view == game_view(2)) {  // player 2's quarter
        calculate_lowered(c, view);
        return true;
    }
    if (view != game_view(1)) return false;
    if (front_end) scale_aspect();
    for (int k = 0; k < 2; ++k) {
        if (!shown(k)) continue;
        const std::uint32_t v = view_of(k), id = ps2::ld32(v);
        ps2::st32(v, 2);
        if (front_end && (k == 1 || shown(1))) calculate_lowered(c, v);  // (player 3 of 3: the game's two-player half, as it is)
        else call(c, game::eView_CalculateViewMatricies, {v});
        ps2::st32(v, id);
    }
    if (!front_end) return false;
    calculate_lowered(c, view);
    return true;
}

// eView::SetupWorldLightContext(eView *): for view 1 from eDisplayFrame, ours first
bool setup_world_light_context(ps2::Cpu &c) {
    if (c.r[4].w[0] != game_view(1) || !active() || !from_display_frame(c.r[31].w[0])) return false;
    for (int k = 0; k < 2; ++k)
        if (shown(k)) call(c, game::eView_SetupWorldLightContext, {view_of(k)});
    return false;
}

// UpdateCameraMovers(void) steps the first camera mover of views 0..9 (its virtual Update: the vtable at +0x28, this
// adjust (int16) at vtable +0x10, the function at +0x14, both builds): views 10 / 11's first, then the game's
bool update_camera_movers(ps2::Cpu &c) {
    // (H143) NFS_COUPLING_SKIP=camera: no mover steps while a race is in progress (an experiment: does the cameras' work -
    // their TopologyCoordinate::GetElevation queries on the physics' track polygons, the view the scenery is culled for,
    // the sound's listener - reach game state?)
    if (native::port::coupling_skip("camera")) return true;
    // NFS_COUPLING_SKIP=camerafreeze: the movers step (their queries happen) but each view's Camera is put back as it was
    // (the view stands still): tells the queries' effect from the effect of where the camera is
    if (native::port::coupling_skip("camerafreeze")) {
        for (int id = 0; id < 10; ++id) {
            const std::uint32_t v = game_view(id), list = v + 0x3Cu, mover = ps2::ld32(list), cam = ps2::ld32(v + kViewCamera);
            if (!mover || mover == list) continue;
            std::array<std::uint8_t, kCameraSize> kept;
            if (cam) std::memcpy(kept.data(), ps2::fast<std::uint8_t>(cam), kCameraSize);
            const std::uint32_t vtable = ps2::ld32(mover + 0x28u);
            const std::int16_t adjust = static_cast<std::int16_t>(ps2::ld16(vtable + 0x10u));
            call(c, ps2::ld32(vtable + 0x14u), {mover + static_cast<std::uint32_t>(static_cast<std::int32_t>(adjust))});
            if (cam) std::memcpy(ps2::fast<std::uint8_t>(cam), kept.data(), kCameraSize);
        }
        return true;
    }
    // (H143) NFS_CAMERA=blend (port/fixed_tick.cpp): the movers at the sim's rate, the pictures between blended. The
    // game's own loop is views 0..9's first mover (the rest of the release's function does nothing: the JR2 server is a
    // development tool, CameraMoverAddNearbyDebugTopology 0x203E18 returns at once)
    {
        std::uint32_t views[12];
        int count = 0;
        for (int k = 0; k < 2 && ready(); ++k) views[count++] = view_of(k);
        for (int id = 0; id < 10; ++id) views[count++] = game_view(id);
        if (native::port::camera_blend(c, views, count, [](ps2::Cpu &cpu, std::uint32_t view) {
                const std::uint32_t list = view + 0x3Cu, mover = ps2::ld32(list);
                if (!mover || mover == list) return;
                const std::uint32_t vtable = ps2::ld32(mover + 0x28u);
                const std::int16_t adjust = static_cast<std::int16_t>(ps2::ld16(vtable + 0x10u));
                call(cpu, ps2::ld32(vtable + 0x14u), {mover + static_cast<std::uint32_t>(static_cast<std::int32_t>(adjust))});
            }))
            return true;
    }
    // NFS_COUPLING_SKIP=cameralag: every view's Camera one loop behind its mover (the mover itself steps on its true
    // Camera): does a camera a little off the game's reach game state, or only one far off (camerafreeze)?
    if (native::port::coupling_skip("cameralag")) {
        static std::array<std::array<std::uint8_t, kCameraSize>, 10> truth;
        static std::array<std::uint32_t, 10> truth_of{};
        for (int id = 0; id < 10; ++id) {
            const std::uint32_t v = game_view(id), list = v + 0x3Cu, mover = ps2::ld32(list), cam = ps2::ld32(v + kViewCamera);
            if (!mover || mover == list || !cam) continue;
            const bool known = truth_of[id] == cam;
            std::array<std::uint8_t, kCameraSize> before = truth[id];
            if (known) std::memcpy(ps2::fast<std::uint8_t>(cam), truth[id].data(), kCameraSize);
            const std::uint32_t vtable = ps2::ld32(mover + 0x28u);
            const std::int16_t adjust = static_cast<std::int16_t>(ps2::ld16(vtable + 0x10u));
            call(c, ps2::ld32(vtable + 0x14u), {mover + static_cast<std::uint32_t>(static_cast<std::int32_t>(adjust))});
            std::memcpy(truth[id].data(), ps2::fast<std::uint8_t>(cam), kCameraSize);
            truth_of[id] = cam;
            if (known) std::memcpy(ps2::fast<std::uint8_t>(cam), before.data(), kCameraSize);
        }
        return true;
    }
    if (!ready()) return false;
    for (int k = 0; k < 2; ++k) {
        const std::uint32_t list = view_of(k) + 0x3Cu, mover = ps2::ld32(list);  // CameraMoverList's head node
        if (!mover || mover == list) continue;
        const std::uint32_t vtable = ps2::ld32(mover + 0x28u);
        const std::int16_t adjust = static_cast<std::int16_t>(ps2::ld16(vtable + 0x10u));
        call(c, ps2::ld32(vtable + 0x14u), {mover + static_cast<std::uint32_t>(static_cast<std::int32_t>(adjust))});
    }
    return false;
}

// SetupRenderTargetPtrs(eRenderTarget *(*)[2], eView *): for view 1 at a player pass of eDisplayFrame, the pass for ours
bool setup_render_target_ptrs(ps2::Cpu &c) {
    if (c.r[5].w[0] != game_view(1) || !active()) return false;
    const Site *s = site_at(c.r[31].w[0]);
    if (!s) return false;
    for (int k = 0; k < 2; ++k)
        if (shown(k) && drawn(k)) body(c, *s, view_of(k), ps2::ld32(view_of(k) + kViewTarget0), k);
    return false;
}

}  // namespace

void make_views(ps2::Cpu &c) {
    if (!native::players::moved() || ps2::ld32(kViewsState) == kReadyMagic) return;
    for (int k = 0; k < 2; ++k) {
        const std::uint32_t v = view_of(k), cam = kCameras + static_cast<std::uint32_t>(k) * kCameraSize;
        call(c, game::eView_ctor, {v});
        call(c, game::Camera_ctor, {cam});
        ps2::st32(v, static_cast<std::uint32_t>(kFirstView + k));  // as eInitViews sets player 2's
        ps2::st32(v + kViewTarget0, target(kFirstTarget + static_cast<std::uint32_t>(k)));
        ps2::st32(v + kViewTarget1, 0);
        ps2::st32(v + kViewCamera, cam);
    }
    ps2::st32(kViewsState + 4, 0);
    ps2::st32(kViewsState, kReadyMagic);
    std::fprintf(stderr, "[views4] views 10 / 11 made (players 3 / 4)\n");
}

int hidden_target() { return g_hidden_target.load(std::memory_order_relaxed); }
std::uint32_t hidden_mask() { return g_hidden_mask.load(std::memory_order_relaxed); }
std::uint32_t player_view(int k) { return k < 2 ? game::eViews + static_cast<std::uint32_t>(1 + k) * 0x80u : view_of(k - 2); }
std::uint32_t fog_view(int k) { return k >= 0 && k < 2 && active() && shown(k) && drawn(k) ? view_of(k) : 0; }

void before_culling(ps2::Cpu &c, std::uint32_t grand) {
    if (!active()) return;
    g_grand = grand, g_culled = 0;
    std::uint32_t n = ps2::ld32(grand + kNumCullInfos);
    if (n == 0) return;  // the game culls nothing this frame
    for (int k = 0; k < 2 && n < kMaxCullInfos; ++k) {
        if (!shown(k) || !drawn(k)) continue;
        ps2::st32(grand + kNumCullInfos, n + 1);
        call(c, game::SetupSceneryCullInfo, {view_of(k), grand + n * kInfoSize});
        g_culled |= 1u << k;
        ++n;
    }
}

}  // namespace native::views4

NFS_NATIVE(game::eGetView_hook, "eGetView", native::views4::get_view);
NFS_NATIVE(game::eRenderTarget_UpdateGifTags_hook, "eRenderTarget::UpdateGifTags", native::views4::update_gif_tags);
NFS_NATIVE(game::eView_CalculateViewMatricies_hook, "eView::CalculateViewMatricies", native::views4::calculate_view_matricies);
NFS_NATIVE(game::eView_SetupWorldLightContext_hook, "eView::SetupWorldLightContext", native::views4::setup_world_light_context);
NFS_NATIVE(game::UpdateCameraMovers_hook, "UpdateCameraMovers", native::views4::update_camera_movers);
NFS_NATIVE(game::SetupRenderTargetPtrs_hook, "SetupRenderTargetPtrs", native::views4::setup_render_target_ptrs);

// H109 phase 5 (SPLIT_SCREEN_PLAN.md): the HUDs of 3 and 4 players.
//
// A player's HUD is a flailer screen (Player::HudScreenHash): with two players the game gives player 1 the top half's
// screen (0xA8EB7AF0) and player 2 the bottom half's (0x6283BE92), each laid out for its half of the screen; its Player
// code fills in the objects (FindFlailerObject by the screen's hash) and shows / hides the screen. Players 3 / 4 had no
// HUD (HudScreenHash 0).
// Screens: players 3 / 4 get copies of the two (3: the top one, 4: the bottom one) under their own hashes
// (flailer_clone.hpp; the last one freed when its source was unloaded with an earlier race and a new copy is made). Their
// player's HudScreenHash is set once the copy is made (the HUD's chunk is loaded with the race), and the copy is shown /
// hidden with its original (the game shows the HUDs at its moments; players 3 / 4's screens follow players 1 / 2's).
// Placement (hud_layout.cpp end_element, at draw time, after its 16:9 placement): each HUD element keeps its size and is
// anchored in its player's view: horizontally by where it sits on the screen (left third: the view's left edge, middle:
// its centre, right third: its right edge), vertically moved with its screen's half (the top screen on the bottom row:
// down a half; the bottom screen on the top row: up a half). With 3 players player 3's HUD spans the bottom half.
// The track map (Player::RenderTrackMap: each player's TrackMap, drawn at TrackMapModeInfo's place, the same for every
// player): at half size into its player's view, at the same place in it (map_quad, compose.cpp's 2D quads).
// The 4-way car select (frontend4.cpp): its four screens placed the same way (players 1 / 2's are the top / bottom half's,
// players 3 / 4's copies of them).
// While 1-2 players race (and in Original) nothing here runs: no copies, no moves.

#include "new_cars.hpp"
#include "new_tracks.hpp"
#include "port/coupling_probe.hpp"
#include "hud4.hpp"
#include "lan_stream.hpp"
#include "hud_label.hpp"
#include "becop_roles.hpp"
#include "cops4.hpp"

#include "flailer_clone.hpp"
#include "frontend4.hpp"
#include "views4.hpp"

#include "game/game.hpp"
#include "ghost.hpp"
#include "players.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>

namespace native::hud4 {

namespace {

using native::players::kHudBlocks;
using native::players::kHudNames;

constexpr std::uint32_t kTopScreen = 0xA8EB7AF0u, kBottomScreen = 0x6283BE92u;  // the two players' HUD screens
constexpr std::uint32_t kOneScreen = 0xF1F1F8E5u, kOneNis = 0x3EA89B7Cu;  // one player's HUD screen and NIS overlay (Player::Player, beta 0x173E94)
constexpr std::uint32_t kCloneHash[2] = {0x48554433u, 0x48554434u};              // "HUD3", "HUD4"
constexpr std::uint32_t kCloneHash2 = 0x48554432u;                                // "HUD2": player 2 a cop (Be A Cop, 3-4 players)
constexpr std::uint32_t kVisibleScreens = 0xE8u;                                 // FlailerRenderManager::pVisibleFlailerScreens[8]
constexpr std::uint32_t kObjectList = 0x20u, kNameHash = 0x08u;                  // FlailerScreenChunk
constexpr std::uint32_t kVisible = 0u, kInvisible = 1u;                           // FlailerScreenVisibility

bool g_split = false;
bool g_four = false;
bool g_fit = false;   // (the 4-way car select) its screens fitted into the quarters
bool g_lan = false;   // LAN play, own views: two players, each machine shows its own player's HUD over the whole screen
bool g_pair = false;  // two players (the game's own halves), player 2 a cop: its HUD a copy of the top screen, moved down
std::int32_t g_w = 512, g_h = 448;
std::unordered_map<std::uint32_t, int> g_objects;  // HUD object -> player, this frame
std::unordered_set<std::uint32_t> g_popup_objects;  // the 4-way car select's popups' objects, this frame

std::uint32_t call(ps2::Cpu &c, std::uint32_t fn, std::initializer_list<std::uint32_t> args) {
    const ps2::Cpu saved = c;
    std::uint32_t v;
    {
        ps2::NoUnwind hold;
        int r = 4;
        for (std::uint32_t a : args) c.r[r++].sd[0] = static_cast<std::int32_t>(a);
        ps2::call(c, fn, 32);
        v = c.r[2].w[0];
    }
    c = saved;
    return v;
}

std::uint32_t player(int n) { return ps2::ld32(native::players::by_number() + 4u * static_cast<std::uint32_t>(n)); }
// player n's HUD is laid out as the top half's screen (else the bottom one's): players 1 / 3 the top one (3's a copy of
// it), 2 / 4 the bottom one; (2026-12-18) in Be A Cop player 4 a cop has a copy of the top one too: the cop's HUD objects
// (the roadblock / chopper icons, the chased car's damage lights) are on the top screen only (the game's player 1, its cop)
bool be_a_cop() { return ps2::ld32(game::TheRaceParameters + 0x274u) != 0; }  // (RaceParameters::BeACop)
// (2026-12-19) player 2 a cop with 3-4 players: its HUD a copy of the top screen too ("HUD2"; the lead's list: a player-2 cop
// had no roadblock / chopper icons - those are on the top screen only)
// (by the cops' own list, cops4: player 2 runs a cop's HUD features exactly when it has a cop there)
bool p2_cop_copy() { return g_pair || (g_split && !g_fit && player(2) != 0 && be_a_cop() && native::cops4::slot_for_player(1) >= 0); }
// (2026-12-19, the lead's list) the same with two players: only its HUD screen is ours, the views are the game's two halves
bool pair_cop() { return player(0) != 0 && player(1) != 0 && player(2) == 0 && be_a_cop() && native::cops4::slot_for_player(1) >= 0; }
bool top_design(int n) {
    if (n == 3 && be_a_cop()) return native::becop_roles::is_cop(3);
    if (n == 1 && p2_cop_copy()) return true;
    return (n & 1) == 0;
}
std::uint32_t screen(ps2::Cpu &c, std::uint32_t hash) { return hash ? call(c, game::FindFlailerScreen, {hash}) : 0; }

// player 2 + k's copy of the screen `source` (the top / bottom one); 0 when the source is not loaded or does not fit
std::uint32_t make_clone(ps2::Cpu &c, int k, std::uint32_t source) {
    static const char kLabels[2][8] = {"HUD3", "HUD4"};
    static const char *const kWho[2] = {"player 3's HUD", "player 4's HUD"};
    return native::flailer_clone::make(c, source, kCloneHash[k], kHudBlocks + 4u * static_cast<std::uint32_t>(k), kHudNames + 8u * static_cast<std::uint32_t>(k),
                                       kLabels[k], kWho[k]);
}

void stf(std::uint32_t a, float v) {
    std::uint32_t w;
    std::memcpy(&w, &v, 4);
    ps2::st32(a, w);
}
float ldf(std::uint32_t a) {
    const std::uint32_t w = ps2::ld32(a);
    float v;
    std::memcpy(&v, &w, 4);
    return v;
}

// player n's (2, 3) colour: its map marker's, RGB 0..0x80 (player 3: the AI racers' green, TrackMapMarkerInfo[3]; 4: red)
void marker_colour(int n, std::uint8_t rgb[3]) {
    const std::uint32_t at = n == 2 ? game::TrackMapMarkerInfo + 3u * 3u : native::players::kMarkerColour4;
    if (n == 3) ps2::st8(at, 0x80), ps2::st8(at + 1, 0x00), ps2::st8(at + 2, 0x00);
    for (std::uint32_t i = 0; i < 3; ++i) rgb[i] = ps2::ld8(at + i);
}

// its big race position (the two objects the game colours blue for player 2: 0x004E27A0, 0x9A492668) in its colour, as
// SetHudFeatures does (FlailerSetObjectColor, bVector4 0..128)
void colour_position(ps2::Cpu &c, int n, std::uint32_t hash) {
    std::uint8_t rgb[3];
    marker_colour(n, rgb);
    const std::uint32_t v = n == 1 ? native::players::kPositionColour2 : native::players::kPositionColours + 16u * static_cast<std::uint32_t>(n - 2);
    stf(v, rgb[0]), stf(v + 4, rgb[1]), stf(v + 8, rgb[2]), stf(v + 12, 128.0f);
    for (const std::uint32_t object : {0x004E27A0u, 0x9A492668u}) call(c, game::FlailerSetObjectColor, {hash, object, v});
}

bool shown(std::uint32_t scr) {  // in the render manager's visible screens
    for (std::uint32_t i = 0; i < 8; ++i)
        if (ps2::ld32(game::TheFlailerRenderManager + kVisibleScreens + 4u * i) == scr) return true;
    return false;
}

void add_objects(std::uint32_t scr, int who, bool popup = false) {
    const std::uint32_t list = scr + kObjectList;
    int guard = 0;
    for (std::uint32_t o = ps2::ld32(list); o && o != list && guard < 512; o = ps2::ld32(o), ++guard) {
        g_objects[o] = who;
        if (popup) g_popup_objects.insert(o);
    }
}

}  // namespace

constexpr std::uint32_t kCarSelectScreens[4] = {0x18DC8E52u, 0x18DC8E53u, 0x43415233u, 0x43415234u};

// LAN play: a name tag over each player's car in this machine's view (the game's font, hud_label.cpp), "(paused)" above it while that player is
// paused (the lead 2026-12-21). This machine's own car has no name, only its "(paused)". The names are "PLAYER n" until joining brings the real ones.
// The place: the car's Car::State Position (Car +0x60) 1.5 m up, through this player's view's WorldScreenMatrix (eViews[1 + player] +0x4C: GS
// coordinates, x / w and y / w about 2048) into frame pixels.
void lan_tags() {
    // (a streamed network race, lan_stream.cpp: this device's one view, the others' cars from the race's list)
    const int streamed = native::lan_stream::players();
    const int me = streamed ? native::lan_stream::mine() : ps2::lan_player();
    std::vector<native::hud_label::Tag> tags;
    if (me >= 0 && (streamed ? native::lan_stream::paused(me) : ps2::lan_paused(me))) return native::hud_label::set_tags(tags);  // (this player's pause panel is up, in the same slots: lan_menu.cpp)
    // (a streamed race with two players on this device: the game's split screen - each half its own view, the tags kept inside their half)
    const int views = streamed ? std::max(native::lan_stream::locals(), 1) : 1;
    // (the start screens of a streamed race: this player has pressed, the others have not yet - said in the tags' own letters, low in the middle)
    if (streamed && native::lan_stream::waiting()) tags.push_back({static_cast<float>(g_w) * 0.5f, static_cast<float>(g_h) * 0.86f, 12.0f, "WAITING FOR THE OTHER PLAYERS"});
    for (int view = 0; view < views; ++view)
    for (int k = 0; k < (streamed ? streamed : ps2::lan_players()); ++k) {
        const std::uint32_t ws = me >= 0 ? ps2::ld32(native::views4::player_view(streamed ? view : me) + 0x4Cu) : 0u;
        if (!ws) continue;
        // (two views: the frame's halves, top and bottom; three / four: its quarters - 1 2 over 3 4)
        const int row = views > 2 ? view / 2 : view;
        const float top = views > 1 ? static_cast<float>(g_h) * 0.5f * static_cast<float>(row) : 0.0f, bottom = views > 1 ? top + static_cast<float>(g_h) * 0.5f : static_cast<float>(g_h);
        const float left = views > 2 ? static_cast<float>(g_w) * 0.5f * static_cast<float>(view % 2) : 0.0f, right = views > 2 ? left + static_cast<float>(g_w) * 0.5f : static_cast<float>(g_w);
        const std::uint32_t p = streamed ? 0u : player(k), car = streamed ? native::lan_stream::car_of(k) : p ? ps2::ld32(p + 4u) : 0u;
        const bool paused = streamed ? native::lan_stream::paused(k) : ps2::lan_paused(k), gone = streamed ? native::lan_stream::lost(k) : ps2::lan_lost(k);
        if (!car || ((streamed ? native::lan_stream::is_local(k) : k == me) && !paused)) continue;
        const float x = ldf(car + 0x60u), y = ldf(car + 0x64u), z = ldf(car + 0x68u) + 1.5f;
        float v[4];
        for (std::uint32_t i = 0; i < 4; ++i) v[i] = x * ldf(ws + 4u * i) + y * ldf(ws + 16u + 4u * i) + z * ldf(ws + 32u + 4u * i) + ldf(ws + 48u + 4u * i);
        if (std::getenv("NFS_LAN_TAG_LOG") && ps2::frame_count() % 120 == 0)
            std::fprintf(stderr, "[lan] tag try: me %d player %d car %08X at %.1f %.1f %.1f -> %.2f %.2f %.4f %.4f (ws %08X, %d x %d)\n", me, k, car, static_cast<double>(x), static_cast<double>(y),
                         static_cast<double>(z), static_cast<double>(v[0]), static_cast<double>(v[1]), static_cast<double>(v[2]), static_cast<double>(v[3]), ws, g_w, g_h);
        if (v[3] <= 1e-5f) continue;  // behind the camera (w is the view depth on a small scale: 0.02 at a few metres)
        // (a split screen's view is drawn about the frame's middle and then put in its half: a quarter of the frame up or down)
        const float sx = v[0] / v[3] - (2048.0f - static_cast<float>(g_w) * 0.5f) + (views > 2 ? (static_cast<float>(view % 2) - 0.5f) * static_cast<float>(g_w) * 0.5f : 0.0f);
        const float sy = v[1] / v[3] - (2048.0f - static_cast<float>(g_h) * 0.5f) + (views > 1 ? (static_cast<float>(row) - 0.5f) * static_cast<float>(g_h) * 0.5f : 0.0f);
        if (sx < left || sy < top + 14.0f || sx > right || sy > bottom) continue;
        float line = sy;
        if (streamed ? !native::lan_stream::is_local(k) : k != me) {
            // (the lobby's names, lan_menu.cpp: NFS_LAN_NAMES, one a line; a session started by hand: "PLAYER n")
            // (read again when it changes: a race started from the lobby in the running game sets it, each race its own)
            static std::vector<std::string> names;
            static std::string names_of = "\x01";
            if (const char *v = std::getenv("NFS_LAN_NAMES"); names_of != (v ? v : "")) {
                names_of = v ? v : "", names.clear();
                std::string one;
                for (const char *p = names_of.c_str(); *p; ++p) {
                    if (*p == '\n') names.push_back(one), one.clear();
                    else one += *p;
                }
                if (!one.empty()) names.push_back(one);
            }
            tags.push_back({sx, line, 8.0f, static_cast<std::size_t>(k) < names.size() && !names[static_cast<std::size_t>(k)].empty() ? names[static_cast<std::size_t>(k)] : "PLAYER " + std::to_string(k + 1)});
            line -= 10.0f;
        }
        if (paused || gone) tags.push_back({sx, line, 8.0f, gone ? "(gone)" : "(paused)"});
    }
    static const bool log = std::getenv("NFS_LAN_TAG_LOG") != nullptr;  // every 2 s: the frame's size and each tag's place
    if (log && ps2::frame_count() % 120 == 0)
        for (const native::hud_label::Tag &t : tags)
            std::fprintf(stderr, "[lan] tag \"%s\" at %.0f, %.0f of %d x %d (frame %llu)\n", t.text.c_str(), static_cast<double>(t.x), static_cast<double>(t.y), g_w, g_h,
                         static_cast<unsigned long long>(ps2::frame_count()));
    native::hud_label::set_tags(tags);
}

void frame(ps2::Cpu &c, bool split) {
    // the players' text colours also for a race loaded from a save state made before them (InitCars sets them)
    if (native::players::moved() && ps2::ld16(native::players::kTextColoursFlag) != native::modern_memory::kLimitsMagic) text_colours(true);
    g_split = split;
    g_fit = g_pair = g_lan = false;
    g_objects.clear();
    g_popup_objects.clear();
    const std::uint32_t main = ps2::ld32(game::MainDraw0Context);
    g_w = static_cast<std::int32_t>(ps2::ld32(main + 0x1Cu)), g_h = static_cast<std::int32_t>(ps2::ld32(main + 0x20u));
    if (native::lan_stream::players()) lan_tags();  // (a streamed network race: the names over the other players' cars)
    // the 4-way car select (frontend4.cpp): its four screens (players 1 / 2's "Select Car2P" screens, the top / bottom
    // half's, and players 3 / 4's copies of them) placed into the players' views as their HUDs are
    if (!split && native::frontend4::selector_on(0)) {
        static constexpr std::uint32_t kCarSelectPopups[4] = {0x6344DA01u, 0x6344DA02u, 0x504F5033u, 0x504F5034u};  // (frontend4.cpp)
        g_split = g_fit = true;
        g_four = native::frontend4::selector_on(1);
        static const bool log = [] { const char *v = std::getenv("NFS_HUD4_LOG"); return v && *v == '1'; }();
        if (log && ps2::frame_count() % 120 == 0) {  // NFS_HUD4_LOG=1: the visible screens every 2 s
            std::string slots;
            for (std::uint32_t i = 0; i < 8; ++i) {
                const std::uint32_t v = ps2::ld32(game::TheFlailerRenderManager + kVisibleScreens + 4u * i);
                char t[24];
                std::snprintf(t, sizeof t, " %08X", v ? ps2::ld32(v + kNameHash) : 0u);
                slots += t;
            }
            std::fprintf(stderr, "[hud4] frame %llu car select (%d-way), visible screens:%s\n", static_cast<unsigned long long>(ps2::frame_count()),
                         g_four ? 4 : 3, slots.c_str());
        }
        for (int n = 0; n < (g_four ? 4 : 3); ++n) {
            const std::uint32_t scr = screen(c, kCarSelectScreens[n]);
            if (!scr) continue;
            add_objects(scr, n);
            if (const std::uint32_t popup = screen(c, kCarSelectPopups[n])) add_objects(popup, n, true);  // its HANDLING / READY
            if (n < 2) continue;  // players 3 / 4's copies shown exactly when their originals are
            const bool want = (call(c, game::FlailerRenderManager_IsScreenVisible, {game::TheFlailerRenderManager, kCarSelectScreens[n - 2]}) & 0xFFu) != 0;
            if (want != shown(scr)) call(c, game::SetFlailerScreenVisibility, {kCarSelectScreens[n], want ? kVisible : kInvisible});
        }
        return;
    }
    g_pair = !split && pair_cop();
    // LAN play, own views (views4.cpp own_views): the two players' screens are known, hud_layout puts this machine's player's over the whole
    // screen and leaves the other's out (own_view below)
    g_lan = !split && !g_pair && native::views4::hidden_target() >= 0;
    if (g_lan) {
        // (the lead, 2026-12-21: one player on a device = the standard HUD, the split-screen one only with two on a device) this machine's player
        // gets the game's one-player HUD screen (Player::Player's own choice without a second player: HudScreenHash 0xF1F1F8E5, NisOverlayHash
        // 0x3EA89B7C; loaded with every race), its half's screen hidden, its features set again from none (SetHudFeatures caches the screen's
        // objects); its objects are not ours to move then - hud_layout places them as in a one-player race. NFS_LAN_HUD=split: as before
        static const bool standard = [] { const char *v = std::getenv("NFS_LAN_HUD"); return !(v && *v == 's'); }();
        for (int n = 0; n < 2; ++n)
            if (const std::uint32_t p = player(n)) {
                std::uint32_t hash = ps2::ld32(p + game::Player_HudScreenHash);
                if (static int told = 0; told < 4 && ++told) std::fprintf(stderr, "[lan] HUD: player %d screen %08X (this machine's player %d; the one-player screen %08X)\n", n + 1, hash, ps2::lan_player() + 1, screen(c, kOneScreen));
                if (standard && n == ps2::lan_player()) {
                    // (once the race is under way - RaceCoordinator's state 3: switched before it, the one-player screen's placeholder texts "C: xxxFPS .." stayed up)
                    const std::uint32_t rc = ps2::ld32(game::pRaceCoordinator);
                    if ((hash == kTopScreen || hash == kBottomScreen) && rc && ps2::ld32(rc) == 3u && screen(c, kOneScreen)) {
                        call(c, game::SetFlailerScreenVisibility, {hash, kInvisible});
                        ps2::st32(p + game::Player_HudScreenHash, kOneScreen);
                        if (static const bool nis = std::getenv("NFS_LAN_HUD_NIS") != nullptr; nis) ps2::st32(p + game::Player_HudScreenHash + 4u, kOneNis);
                        ps2::st32(p + game::Player_CurrentHudFeatures, 0);
                        std::fprintf(stderr, "[lan] this machine's player %d: the standard HUD (the one-player screen) in place of its half's %08X\n", n + 1, hash);
                        hash = kOneScreen;
                    }
                    if (hash == kOneScreen) continue;
                }
                if (const std::uint32_t scr = screen(c, hash)) add_objects(scr, n);
            }
        lan_tags();
        return;
    }
    if (!split && !g_pair) return;
    g_four = player(3) != 0;
    g_lan = split && native::views4::hidden_mask() != 0;  // (LAN play with 3 - 4 players: each machine its own player's HUD over the whole screen, own_view)
    if (g_lan) lan_tags();
    const std::uint32_t sources[2] = {kTopScreen, kBottomScreen};
    // player 2 on its copy of the top screen: the game's bottom screen unused by it - hidden (drawn unmoved it would land in
    // the bottom row's views); players 3 / 4's copies follow the top screen then
    if (p2_cop_copy())
        if (const std::uint32_t bottom = screen(c, kBottomScreen); bottom && shown(bottom)) call(c, game::SetFlailerScreenVisibility, {kBottomScreen, kInvisible});
    for (int n = 0; n < 4; ++n) {
        const std::uint32_t p = player(n);
        if (!p) continue;
        std::uint32_t hash = ps2::ld32(p + game::Player_HudScreenHash), scr = screen(c, hash);
        if (n == 1 && p2_cop_copy() && hash != kCloneHash2) {  // player 2 a cop: its copy of the top screen
            if (!screen(c, kCloneHash2)) {
                static const char kLabel[8] = "HUD2";
                const std::uint32_t source = screen(c, kTopScreen);
                if (!source || !native::flailer_clone::make(c, source, kCloneHash2, native::players::kHudBlock2, native::players::kHudName2, kLabel, "player 2's cop HUD"))
                    continue;
            }
            hash = kCloneHash2;
            ps2::st32(p + game::Player_HudScreenHash, hash);
            colour_position(c, n, hash);
            ps2::st32(p + game::Player_CurrentHudFeatures, 0);  // (its features again from none, as players 3 / 4's below)
            scr = screen(c, hash);
        } else if (n >= 2 && hash != kCloneHash[n - 2]) {  // its copy (made now unless an earlier race's is still loaded)
            if (!screen(c, kCloneHash[n - 2])) {
                const std::uint32_t source = screen(c, sources[top_design(n) ? 0 : 1]);
                if (!source || !make_clone(c, n - 2, source)) continue;
            }
            hash = kCloneHash[n - 2];
            ps2::st32(p + game::Player_HudScreenHash, hash);
            colour_position(c, n, hash);
            // its HUD features again from none: SetHudFeatures caches the HUD's objects (Player::pFlailer...) only for the
            // features that change, and the player's were set while it had no screen (no objects found): RenderHud then
            // deleted the strip of a null object's pointer and the race froze at GO (NFS_PLAYER_CAR_SOUNDS=1, 2026-11-18)
            ps2::st32(p + game::Player_CurrentHudFeatures, 0);
            scr = screen(c, hash);
        } else if (n >= 2 && !scr) {  // the copy is gone with its project: made again next frame
            ps2::st32(p + game::Player_HudScreenHash, 0);
            continue;
        }
        if (!scr) continue;
        add_objects(scr, n);
        // NFS_HUD4_LOG=1: each player's HUD screen every 2 s: shown?, its objects (visible ones by name)
        static const bool log = [] { const char *v = std::getenv("NFS_HUD4_LOG"); return v && *v == '1'; }();
        if (log && ps2::frame_count() % 120 == 0) {
            std::string names;
            int count = 0, visible = 0;
            const std::uint32_t list = scr + kObjectList;
            for (std::uint32_t o = ps2::ld32(list); o && o != list && count < 512; o = ps2::ld32(o), ++count) {
                if (ps2::ld8(o + 0x29) != 1) continue;
                ++visible;
                names += ' ';
                for (std::uint32_t i = 0; i < 24; ++i) {
                    const char ch = static_cast<char>(ps2::ld8(o + 0x10 + i));
                    if (!ch) break;
                    names += ch;
                }
            }
            if (n == 0) {
                std::string slots;
                for (std::uint32_t i = 0; i < 8; ++i) {
                    const std::uint32_t v = ps2::ld32(game::TheFlailerRenderManager + kVisibleScreens + 4u * i);
                    char t[24];
                    std::snprintf(t, sizeof t, " %08X", v ? ps2::ld32(v + kNameHash) : 0u);
                    slots += t;
                }
                std::fprintf(stderr, "[hud4] visible screens:%s\n", slots.c_str());
            }
            std::fprintf(stderr, "[hud4] frame %llu player %d screen %08X at %08X %s, %d objects, %d visible:%s\n",
                         static_cast<unsigned long long>(ps2::frame_count()), n + 1, hash, scr, shown(scr) ? "shown" : "hidden", count, visible, names.c_str());
        }
        if (n >= 2 || hash == kCloneHash2) {  // shown exactly when its original is (checked every frame: the game's own calls for it come and go)
            // (player 2's copy and the copies' originals: by the top screen, the one the game's player 1 always shows; the
            // bottom one is hidden while player 2 has its copy)
            const bool want = (call(c, game::FlailerRenderManager_IsScreenVisible, {game::TheFlailerRenderManager, hash == kCloneHash2 || p2_cop_copy() ? kTopScreen : sources[top_design(n) ? 0 : 1]}) & 0xFFu) != 0;
            if (want != shown(scr)) {
                call(c, game::SetFlailerScreenVisibility, {hash, want ? kVisible : kInvisible});
                if (log && want != shown(scr))
                    std::fprintf(stderr, "[hud4] frame %llu player %d: its screen %s did not change\n", static_cast<unsigned long long>(ps2::frame_count()), n + 1,
                                 want ? "shown" : "hidden");
            }
        }
    }
}

int player_of(std::uint32_t chunk) {
    if (!placing() || !chunk) return -1;
    const auto it = g_objects.find(chunk);
    return it == g_objects.end() ? -1 : it->second;
}

void shift(int player, int anchoring, int width, float *dx, float *dy, float *sx) {
    // the view's column (0 left, 1 right; -1 the whole width: player 3 of 3) and how far its screen moves down
    const float w = static_cast<float>(width), h = static_cast<float>(g_h);
    int column = player & 1;
    if ((player == 2 && !g_four) || g_pair) column = -1;
    const bool top_screen = top_design(player);  // players 1 / 3 have the top half's screen, 2 / 4 the bottom one's (top_design)
    const bool top_row = g_pair ? player == 0 : player < 2;
    *dy = top_screen == top_row ? 0.0f : top_row ? -h * 0.5f : h * 0.5f;
    *dx = 0.0f, *sx = 1.0f;
    if (column < 0) return;
    if (anchoring == 3) {  // full width (the race-over overlay's bars): its view's width
        *sx = 0.5f, *dx = static_cast<float>(column) * w * 0.5f;
        return;
    }
    // where the element is anchored on the full width -> the same place in its view's half
    static const float kLeftColumn[3] = {0.0f, -0.25f, -0.5f}, kRightColumn[3] = {0.5f, 0.25f, 0.0f};
    *dx = std::round((column == 0 ? kLeftColumn : kRightColumn)[anchoring] * w);
}

bool own_view(int who, float y0, float y1, float *dy) {
    if (!g_lan) return false;
    if (who != ps2::lan_player()) {
        *dy = 4096.0f;  // (the other machine's player: off the picture)
        return true;
    }
    // its screen is laid out for a half (player 1's the top one, 2's the bottom one): an element keeps its size; one in the half's upper part keeps
    // its distance to the top edge, in the lower part to the bottom edge (the place number, 46 % down its half, stays over the track map, which
    // the game draws in the screen's middle)
    const float h = static_cast<float>(g_h), half = h * 0.5f, top = top_design(who) ? 2048.0f - half : 2048.0f, cy = (y0 + y1) * 0.5f, at = (cy - top) / half;
    const float to = at < 0.6f ? 2048.0f - half + (cy - top) : 2048.0f + half - (top + half - cy);
    *dy = std::round(to - cy);
    return true;
}

bool off_screen(float y0, float y1) {
    // (the screen's rows: GS y 2048 -+ half its height) the two-player screens keep their unused TACHGRADIENT below the
    // screen (top screen's rows 565..598 of 448, the bottom one's 589..622)
    const float half = static_cast<float>(g_h) * 0.5f;
    return y1 <= 2048.0f - half || y0 >= 2048.0f + half;
}

bool popup_object(std::uint32_t chunk) { return g_popup_objects.count(chunk) != 0; }

bool on() { return g_split; }
bool placing() { return g_split || g_pair || g_lan; }
bool fitting() { return g_split && g_fit; }

int player_of_screen(std::uint32_t hash) {
    if (!fitting()) return -1;
    for (int n = 0; n < (g_four ? 4 : 3); ++n)
        if (kCarSelectScreens[n] == hash) return n;
    return -1;
}

void quarter(int player, int *column, int *row, int *source_row, int *height) {
    *column = player == 2 && !g_four ? -1 : player & 1;
    *row = player < 2 ? 0 : 1;
    *source_row = player & 1;  // players 1 / 3: the top half's screen (3's a copy of 1's), 2 / 4 the bottom one's
    *height = g_h;
}

namespace {
int g_map_player = -1;  // inside Player::RenderTrackMap for this player (0..3)
bool g_reentry_map = false;

// Player::RenderTrackMap(Player *) (eDisplayFrame, for each player): while 3-4 players race, the map it draws goes into
// its player's view (map_quad)
bool render_track_map(ps2::Cpu &c) {
    if (g_reentry_map || !g_split) return false;
    int who = -1;
    for (int n = 0; n < 4; ++n)
        if (player(n) == c.r[4].w[0]) who = n;
    if (who < 0) return false;
    // TrackMap::Render draws the players' car markers only for 1 or 2 players (Player::NumPlayers == 1 / == 2: players
    // 1 / 2 in their colours, by race position); with 3-4 it drew none: it runs with 2 (players 3 / 4's cars, the AI
    // racers they were, keep the AI racers' markers)
    const std::uint32_t players = ps2::ld32(game::Player_NumPlayers);
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        native::cops4::Scope cop(who);  // (phase 7) player 3 a cop: its map with its cop
        g_reentry_map = true, g_map_player = who;
        ps2::st32(game::Player_NumPlayers, 2);
        ps2::call(c, game::Player_RenderTrackMap, 32);
        ps2::st32(game::Player_NumPlayers, players);
        g_reentry_map = false, g_map_player = -1;
    }
    c.r[31] = ra;
    return true;
}

// Player::StartScoreAnimation(Player *, bVector2 *Pos, bVector2 *Mag1, bVector2 *Mag2, ...): the score popup's path, laid
// out for a half screen by PlayerNumber (0: y * 0.5 + 40, top half; 1: y * 0.5 + 280, bottom half; Mag1 / Mag2 y * 0.5)
// and for the full screen for any other. Players 3 / 4 (2 / 3) have copies of players 1 / 2's screens (top / bottom)
// moved into their views: their popup gets the same adjustment here, then the game's code runs (it adjusts nothing for
// them). Not by calling the game's function from here: it plays the score sound, which waits on the IOP (interrupts),
// and the race froze at the start (the lead, 2026-11-18 09:04).
// (2026-12-19) Player 2 a cop on its copy of the top screen: the game lays its popup out for the bottom half (number 1), the
// copy is the top half's: 240 rows less (before its * 0.5: 480).
bool start_score_animation(ps2::Cpu &c) {
    if (!placing()) return false;
    const std::uint32_t number = ps2::ld32(c.r[4].w[0] + 0x10u);  // Player::PlayerNumber (both builds)
    if (number == 1 && p2_cop_copy() && player(1) == c.r[4].w[0] && static_cast<std::int32_t>(ps2::ld32(game::Player_NumPlayers)) >= 2)
        stf(c.r[5].w[0] + 4u, ldf(c.r[5].w[0] + 4u) - 480.0f);
    if ((number != 2 && number != 3) || static_cast<std::int32_t>(ps2::ld32(game::Player_NumPlayers)) < 2) return false;
    const auto half = [](std::uint32_t v, float add) {
        std::uint32_t w = ps2::ld32(v + 4);
        float y;
        std::memcpy(&y, &w, 4);
        y = y * 0.5f + add;
        std::memcpy(&w, &y, 4);
        ps2::st32(v + 4, w);
    };
    half(c.r[5].w[0], number == 2 ? 40.0f : 280.0f);
    half(c.r[6].w[0], 0.0f);
    half(c.r[7].w[0], 0.0f);
    return false;
}
}  // namespace

namespace {
// TrackMap::DrawMarker(TrackMap *, bVector3 *world_position, bVector2 *, ushort, bVector2 *, TrackMapMarkerColour *colour
// (t1), ...): inside a player's map, players 3 / 4's cars (drawn as the AI racers they were) in their own colours (the
// lead, 2026-11-18): player 3 the AI racers' green (TrackMapMarkerInfo[3], the game's), player 4 red (players 1 / 2's are
// the game's)
bool draw_marker(ps2::Cpu &c) {
    native::ghost::map_marker(c);  // (a Free Run's ghost car's dot, ghost.cpp)
    if (g_map_player < 0) return false;
    const std::uint32_t pos = c.r[5].w[0];
    for (int k = 0; k < 2; ++k) {
        const std::uint32_t p = player(2 + k), car = p ? ps2::ld32(p + 4u) : 0;  // Player::MyCar
        if (!car || pos != car + 0x60u) continue;                                // Car::State.Position (both builds)
        c.r[9].sd[0] = static_cast<std::int32_t>(k == 0 ? game::TrackMapMarkerInfo + 3u * 3u : native::players::kMarkerColour4);
        break;
    }
    return false;
}
}  // namespace

namespace {
// NFS_HUD4_STRIPS=1 (debugging the freeze at GO with NFS_PLAYER_CAR_SOUNDS=1): FlailerStrip::~FlailerStrip(FlailerStrip *, int):
// its ePoly list walked with a bound first; a list that does not come back to its head is printed (the strip, its object
// and screen-copy owner)
bool strip_dtor(ps2::Cpu &c) {
    static const bool on = [] { const char *v = std::getenv("NFS_HUD4_STRIPS"); return v && *v == '1'; }();
    if (!on) return false;
    const std::uint32_t strip = c.r[4].w[0], list = strip + 0x24u;
    if (strip < 0x00100000u) {  // not a strip: who, and the caller's saved registers (its object is usually in s0..s2)
        std::fprintf(stderr, "[hud4] frame %llu: ~FlailerStrip(%08X) from %08X, its caller's return %08X (s0 %08X s1 %08X s2 %08X s3 %08X)\n",
                     static_cast<unsigned long long>(ps2::frame_count()), strip, c.r[31].w[0], ps2::ld32(c.r[29].w[0] + 16u), c.r[16].w[0], c.r[17].w[0],
                     c.r[18].w[0], c.r[19].w[0]);
        for (int r = 16; r < 20; ++r) {
            const std::uint32_t o = c.r[r].w[0];
            if (o < 0x00100000u || o >= 0x08000000u) continue;
            std::string nm;
            for (std::uint32_t i = 0; i < 24; ++i) {
                const char ch = static_cast<char>(ps2::ld8(o + 0x10 + i));
                if (ch < 32 || ch > 126) break;
                nm += ch;
            }
            const auto it = g_objects.find(o);
            std::fprintf(stderr, "[hud4]   s%d %08X: name \"%s\" strip field %08X, player %d\n", r - 16, o, nm.c_str(), ps2::ld32(o + 0x2C), it == g_objects.end() ? -1 : it->second + 1);
        }
    }
    std::uint32_t node = ps2::ld32(list);
    int n = 0;
    while (node && node != list && n < 100000) node = ps2::ld32(node), ++n;
    if (node == list) return false;
    const std::uint32_t obj = ps2::ld32(strip + 8u);
    std::string name;
    for (std::uint32_t i = 0; obj && i < 24; ++i) {
        const char ch = static_cast<char>(ps2::ld8(obj + 0x10 + i));
        if (!ch) break;
        name += ch;
    }
    const auto it = g_objects.find(obj);
    std::fprintf(stderr, "[hud4] frame %llu: strip %08X (object %08X \"%s\", player %d) has a broken poly list (ends at %08X after %d)\n",
                 static_cast<unsigned long long>(ps2::frame_count()), strip, obj, name.c_str(), it == g_objects.end() ? -1 : it->second + 1, node, n);
    static int told = 0;
    if (++told > 20) std::abort();
    return false;
}
}  // namespace

namespace {
// Player::HudStartWrongWay(Player *) (SetHudFeatures, in UpdateHud before its RenderHud): the WRONG_WAY_IMAGE's grow
// animation (pHudAnimations[15], HudStartAnimation's bitmap one) is laid out by PlayerNumber: one player: the full
// screen's (x, y 258, 119 -> 153, 39, scale 1 -> 0.3; free run's end 18, 19); 2+ players: numbers 0 / 1 the top / bottom
// half's (258 -> 128 at y 125 / 350), any other number the full screen's place (scale 0.5 -> 0.25 for all). With 3-4
// players that went wrong (the lead's F9s 2026-12-18): players 3 / 4 (numbers 2 / 3, copies of players 1 / 2's screens)
// had the full screen's place, in the top half (player 4's sign in player 2's view); Be A Cop runs SetHudFeatures with
// each player as number 0 (a cop) / 1 (a racer) (cops4.cpp), so a player could get the other half's place; and the 2-player
// path (258 -> 128) crosses hud_layout's centre / left thirds, so each view's sign moved its own way.
// Now every player's sign is the one-player animation scaled into its view: half the size, its places halved, about its
// screen's half (the top / bottom one, by its screen) and the screen's middle (x: 256 + (x - 256) / 2: the whole path in
// the centre third, so hud_layout moves it to the view's middle as one piece). Set in its animation (HudAnimator:
// Position +0x50, Vector +0x58, ScaleStart +0x64, ScaleVector +0x6C, its bitmap +0x4C, bActive +0x104; both builds) and
// its bitmap where this frame's DoAnimation put it (the start: started this frame) - no game call.
void wrong_way_layout(std::uint32_t p, int who) {
    const std::uint32_t anim = ps2::ld32(p + game::Player_pHudAnimations + 15u * 4u);
    static const bool ww_log = [] { const char *v = std::getenv("NFS_HUD4_WW"); return v && *v == '1'; }();
    if (ww_log && anim && ps2::frame_count() % 10 == 0) {
        const std::uint32_t bm = ps2::ld32(anim + 0x4Cu);
        std::fprintf(stderr, "[hud4-ww] frame %llu player %d active %u pos %.1f,%.1f vec %.1f,%.1f scale %.2f bitmap %.1f,%.1f s %.2f\n",
                     static_cast<unsigned long long>(ps2::frame_count()), who + 1, ps2::ld32(anim + 0x104u), ldf(anim + 0x50u), ldf(anim + 0x54u),
                     ldf(anim + 0x58u), ldf(anim + 0x5Cu), ldf(anim + 0x64u), bm ? ldf(bm + 0x30u) : -1.0f, bm ? ldf(bm + 0x34u) : -1.0f, bm ? ldf(bm + 0x38u) : -1.0f);
    }
    if (!anim || ps2::ld32(anim + 0x104u) == 0) return;  // not running
    // players 2 / 4: the bottom half's screen (top_design); that screen draws its bitmaps 14-15 rows above their TopLeftY
    // (NFS_HUD4_WW=1, 2026-12-19: drawn y - TopLeftY 3 for the top screen's signs, 17 / 18 for the bottom one's; the lead's
    // F9 2026-12-18: the right views' signs higher than the left ones'), so its sign starts and ends that much lower
    constexpr float kBottomScreenRise = 14.5f;
    const float row = top_design(who) ? 0.0f : static_cast<float>(g_h) * 0.5f + kBottomScreenRise;
    const float x0 = 256.0f + (258.0f - 256.0f) * 0.5f, y0 = row + 119.0f * 0.5f;
    if (ldf(anim + 0x50u) == x0 && ldf(anim + 0x54u) == y0) return;  // laid out already
    // its end: the one player's (from the animation when the game laid it out for the full screen: its free-run end too)
    float ex = 258.0f - 105.0f, ey = 119.0f - 80.0f;
    if (ldf(anim + 0x50u) == 258.0f && ldf(anim + 0x54u) == 119.0f) ex = 258.0f + ldf(anim + 0x58u), ey = 119.0f + ldf(anim + 0x5Cu);
    const float x1 = 256.0f + (ex - 256.0f) * 0.5f, y1 = row + ey * 0.5f;
    stf(anim + 0x50u, x0), stf(anim + 0x54u, y0);
    stf(anim + 0x58u, x1 - x0), stf(anim + 0x5Cu, y1 - y0);
    stf(anim + 0x64u, 0.5f), stf(anim + 0x68u, 0.5f);                    // scale 1 -> 0.3, halved
    stf(anim + 0x6Cu, 0.15f - 0.5f), stf(anim + 0x70u, 0.15f - 0.5f);
    if (const std::uint32_t bitmap = ps2::ld32(anim + 0x4Cu))  // FlailerBitmapChunk TopLeftX / Y +0x30 / +0x34, ScaleX / Y +0x38 / +0x3C
        stf(bitmap + 0x30u, std::floor(x0)), stf(bitmap + 0x34u, std::floor(y0)), stf(bitmap + 0x38u, 0.5f), stf(bitmap + 0x3Cu, 0.5f);
}

// Player::RenderHud(Player *): players 3 / 4 before they have a HUD screen (the copies are made when the split starts):
// not drawn. Its features' cached objects (Player::pFlailer...) are null then; with a feature that walks them
// (NFS_PLAYER_CAR_SOUNDS=1's player cars) it deleted the strip of a null object and the race froze at GO.
bool render_hud(ps2::Cpu &c) {
    const std::uint32_t p = c.r[4].w[0];
    if (!native::players::moved()) return false;
    const std::uint32_t number = ps2::ld32(p + 0x10u);  // Player::PlayerNumber (both builds)
    static const bool log = [] { const char *v = std::getenv("NFS_HUD4_STRIPS"); return v && *v == '1'; }();
    static int calls = 0;
    if (log && (++calls <= 8 || (ps2::frame_count() >= 4160 && ps2::frame_count() <= 4165)))
        std::fprintf(stderr, "[hud4] frame %llu RenderHud player %u screen %08X features %08X\n", static_cast<unsigned long long>(ps2::frame_count()), number,
                     ps2::ld32(p + game::Player_HudScreenHash), ps2::ld32(p + game::Player_CurrentHudFeatures));
    if ((number == 2 || number == 3) && ps2::ld32(p + game::Player_HudScreenHash) == 0) return true;
    if (g_split && !g_fit)
        for (int n = 0; n < 4; ++n)
            if (player(n) == p) wrong_way_layout(p, n);
    return native::cops4::render_hud(c);  // (phase 7) player 3 a cop: its HUD with its cop
}
}  // namespace

namespace {
// bCountFreeMemory(int pool): at the game's leak checks (BeginGameFlowUnloadingFrontEnd / TrackCommon / TrackSpecific:
// the game shows a green screen, "Memory Leak - ...", when the free memory differs from before the load): our copies of
// flailer screens made in the race (players 3 / 4's HUDs) / in the front end (their car select screens, frontend4.cpp),
// which the unloading does not free, freed first; a difference left is logged (ours to find)
bool count_free_memory(ps2::Cpu &c) {
    static bool reentry = false;
    const std::uint32_t ra = c.r[31].w[0];
    if (ra == game::FrontEndLeakCheck_ra) native::new_tracks::front_end_gone();
    if (!native::players::moved()) return false;  // (Original: the game's alone)
    if (reentry || (ra != game::TrackLeakCheck_ra && ra != game::FrontEndLeakCheck_ra && ra != game::TrackCommonLeakCheck_ra)) return false;
    if (ra == game::TrackLeakCheck_ra)
        for (int k = 0; k < 2; ++k) native::flailer_clone::release(c, kHudBlocks + 4u * static_cast<std::uint32_t>(k));
    if (ra == game::TrackLeakCheck_ra) native::flailer_clone::release(c, native::players::kHudBlock2);
    if (ra == game::FrontEndLeakCheck_ra) native::frontend4::release_copies(c);
    // the check's own load (lw v1, offset(gp)) names the free memory saved before the load
    const std::uint32_t load = ps2::ld32(ra);
    const std::uint32_t saved = ps2::ld32(c.r[28].w[0] + static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(load & 0xFFFFu))));
    reentry = true;
    const std::uint32_t now = call(c, game::bCountFreeMemory, {c.r[4].w[0]});
    reentry = false;
    if (now != saved && (load >> 16) == 0x8F83u)  // (lw v1, x(gp))
        std::fprintf(stderr, "[hud4] the %s's unloading left %d bytes not freed (before the load %u free, now %u)\n",
                     ra == game::FrontEndLeakCheck_ra ? "front end" : ra == game::TrackCommonLeakCheck_ra ? "track (common)" : "track",
                     static_cast<std::int32_t>(saved - now), saved, now);
    return false;
}
}  // namespace

bool map_quad(float *xy, int n, int stride, int sw, int sh) {
    if (g_map_player < 0) return false;
    // the whole screen's map, at half size, into the player's view
    const int who = g_map_player;
    // LAN play with 3 - 4 players, own views: this machine's player's map as the game draws it (the whole screen's), the others' off the screen
    if (g_lan) {
        if (who != ps2::lan_player())
            for (int k = 0; k < n; ++k) xy[k * stride] += 8192.0f;
        return true;
    }
    int column = who & 1;
    if (who == 2 && !g_four) column = 0;  // player 3 of 3: the bottom half from its left
    const float bx = 2048.0f - static_cast<float>(sw >> 1), by = 2048.0f - static_cast<float>(sh >> 1);
    // (the game's map sits left of the middle, y 228 of 448: at half size, 0.13 of the screen lower, its foot at the view's
    // bottom-left, clear of the race position above it)
    const float qx = static_cast<float>(column) * static_cast<float>(sw) * 0.5f,
                qy = (who >= 2 ? static_cast<float>(sh) * 0.5f : 0.0f) + std::round(static_cast<float>(sh) * 0.13f);
    for (int k = 0; k < n; ++k) {
        float &x = xy[k * stride], &y = xy[k * stride + 1];
        x = bx + (x - bx) * 0.5f + qx;
        y = by + (y - by) * 0.5f + qy;
    }
    return true;
}

// Player::RenderHud / RenderTrackMap (their hooks are track_editor.cpp's, which calls these when not editing)
bool player_hud(ps2::Cpu &c) {
    if (native::port::coupling_skip("hud") || render_hud(c)) return true;
    native::new_cars::race_hud_swatches();
    return false;
}
bool player_map(ps2::Cpu &c) { return render_track_map(c); }

// players 1..4's text colours on the race's start / end screens in Modern (PreRaceStats::BuildStatsDefault,
// RaceResultsScreen, TourneyStandingsScreen, BestLapTimes, BestTotalTimes: PlayerTextColors[PlayerNumber], a bVector4[2]
// whose [2] / [3] are DefaultTextColor / HilightTextColor, white / orange). The lead (2026-12-18): the players' colours
// everywhere, 1 orange, 2 blue, 3 green, 4 red, as their HUD and map markers. kGame: the game's PlayerTextColors[n]
// (player 1's orange 134, 96, 48); kMarker: the player's map marker / HUD colour (players 3 / 4: marker_colour, green /
// red); else 0xRRGGBB, each 0..0x80 (player 2: its HUD position's blue, BigPositionTextColor 0, 79, 128, not the game's
// green text)
constexpr std::int32_t kGame = -1, kMarker = -2;
constexpr std::int32_t kTextColour[native::players::kMaxPlayers] = {kGame, 0x004F80, kMarker, kMarker};

void text_colours(bool on) {
    using native::players::kTextColours;
    if (!on) {
        if (ps2::ld16(native::players::kTextColoursFlag) != 0) ps2::st16(native::players::kTextColoursFlag, 0);  // (never a write in Original)
        return;
    }
    for (int n = 0; n < native::players::kMaxPlayers; ++n) {
        const std::uint32_t v = kTextColours + 16u * static_cast<std::uint32_t>(n), k = static_cast<std::uint32_t>(n < 2 ? n : 0);
        float rgb[3];
        if (kTextColour[n] == kMarker && n >= 2) {
            std::uint8_t m[3];
            marker_colour(n, m);
            for (int i = 0; i < 3; ++i) rgb[i] = m[i];
        } else if (kTextColour[n] >= 0) {
            for (int i = 0; i < 3; ++i) rgb[i] = static_cast<float>((kTextColour[n] >> (16 - 8 * i)) & 0xFF);
        } else {  // the game's (players 1 / 2; 3 / 4 asked for it: player 1's)
            for (std::uint32_t i = 0; i < 16; i += 4) ps2::st32(v + i, ps2::ld32(game::PlayerTextColors + 16u * k + i));
            continue;
        }
        stf(v, rgb[0]), stf(v + 4, rgb[1]), stf(v + 8, rgb[2]), stf(v + 12, 128.0f);
    }
    ps2::st16(native::players::kTextColoursFlag, native::modern_memory::kLimitsMagic);
}

}  // namespace native::hud4

NFS_NATIVE(game::bCountFreeMemory_hook, "bCountFreeMemory", native::hud4::count_free_memory);
// (Player::RenderTrackMap: registered by track_editor.cpp, which calls player_map; Player::RenderHud: on the release the real
// function (0x17F040, its own hook); on the beta the same address as track_editor.cpp's hook, which calls player_hud)
NFS_NATIVE(game::kRelease ? game::Player_RenderHud_full_hook : 0u, "Player::RenderHud (the whole)", native::hud4::player_hud);
NFS_NATIVE(game::FlailerStrip_dtor_hook, "FlailerStrip::~FlailerStrip", native::hud4::strip_dtor);
NFS_NATIVE(game::TrackMap_DrawMarker_hook, "TrackMap::DrawMarker", native::hud4::draw_marker);
NFS_NATIVE(game::Player_StartScoreAnimation_hook, "Player::StartScoreAnimation", native::hud4::start_score_animation);

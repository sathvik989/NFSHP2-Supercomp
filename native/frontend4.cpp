// H109 phase 6 (SPLIT_SCREEN_PLAN.md): players 3 and 4 choose their cars in the front end.
//
// The game's car select for two players (SelectCarScreen, the flailer screen config "Select Car2P") runs two CarSelectors
// at once, one per controller port: the config's two screens (0x18DC8E52 on port 1, 0x18DC8E53 on port 2) activate
// (message 0xB, each with its port and hash), ActivateCarSelector makes a selector for each (CarSelectors[Port != 1], on
// view 1 / 2, from Fred.FrontendPlayers[that]), ScreenCallback hands each port's messages to its selector, and when all
// selectors are ready MaybeContinueToNextScreen stores their cars (SetSelectedCars: FrontendPlayers[n]'s car of the game
// type, transmission, handling) and goes on.
// With 3-4 players (players::wanted_players(); the front end still runs its two-player screens: Fred.NumPlayerCars 2)
// the same screen runs 3 / 4 selectors at once (the lead, 2026-11-18: one screen split in 4, not two rounds):
//   screens: players 3 / 4 get copies of players 1 / 2's screens (flailer_clone.hpp: "CAR3" of the top one, "CAR4" of the
//     bottom one) and FlailerScreens of their own on ports 3 / 4 in the config's screen node, added when its first screen
//     activates (so the node's Activate reaches them next);
//   SelectCarScreen is made with room for 4 selectors (CarSelectors[port]: the game's loops over NumCarSelectors -
//     AreAllSelectorsReady, DismissAllPopups, the alpha restore - cover them);
//   ActivateCarSelector / DeactivateCarSelector for ports 3 / 4: ours, as the game's (a two-player screen's selector) on
//     players 3 / 4's views (views4.hpp: 10 / 11) from their own FrontendPlayerInfo (players.hpp kFrontendPlayers: made
//     once from players 1 / 2's, named PLAYER 3 / 4);
//   ScreenCallback for ports 3 / 4: the game's code, given a SelectCarScreen pointer whose CarSelectors[1] is that port's
//     (it goes on into CarSelector::ScreenCallback itself: menus play sounds, which wait on the IOP: not called from here);
//   SetSelectedCars: players 3 / 4's cars into their infos (the game's function, run with them in players 1 / 2's places),
//     then the game's for players 1 / 2.
// Be A Cop (the lead's design 2026-12-18, becop_roles.cpp): each player's carousel is its role's - a cop the cops' pool
// (the game's player 1's), a racer the regular one (player 2's; a police car there is a "stolen patrol car", still a
// racer) - for players 1 / 2 too when their role is not the game's (make_selector); 2-4 players.
// In the race (FrontendDatabase::SetupCarsForRace, after the game's): drivers 3 / 4 (players::player_driver: the first
// AI racers made human) get players 3 / 4's chosen cars and their settings (players::settings(n)) from their infos, before
// the cars are loaded.
// Original, Modern without the moved tables, and 1-2 players: the game's own code only.

#include "frontend4.hpp"
#include "lan_stream.hpp"
#include "ghost.hpp"

#include "becop_roles.hpp"
#include "cop_skins.hpp"
#include "cops4.hpp"
#include "modern_mode.hpp"
#include "new_cars.hpp"
#include "game/game.hpp"
#include "flailer_clone.hpp"
#include "players.hpp"
#include "views4.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

namespace native::frontend4 {

namespace {

using native::players::kFrontendInfoSize;
using native::players::kFrontendPlayers;
using native::players::kFrontendState;

// FrontendDatabase (Fred, both builds): GameType +0x1072C, NumPlayerCars +0x10734, FrontendPlayers[2] +0x10738;
// FrontendPlayerInfo: mPlayerSettings +0x644 (cPlayerSettings, PlayerName +0x14)
constexpr std::uint32_t kGameType = game::Fred + 0x1072Cu, kNumPlayerCars = game::Fred + 0x10734u, kFredPlayers = game::Fred + 0x10738u;
constexpr std::uint32_t kInfoSettings = 0x644u, kNameOffset = 0x14u;
constexpr std::uint32_t kGameBeACop = 7u;  // FRED_CHALLENGE_GAME_BE_A_COP
// SelectCarScreen: NumCarSelectors +0, CarSelectors[2] +4; CarSelector::SelectorState +0x70 (SS_SELECT 0)
constexpr std::uint32_t kSelectorState = 0x70u;
constexpr std::uint32_t kReadyMagic = 0x34444E46u;  // "FND4"
bool g_reentry = false;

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

bool on() { return native::players::moved() && native::players::wanted_players() >= 3 && ps2::ld32(kNumPlayerCars) == 2; }
// the two-player car select of Be A Cop in Modern (2-4 players: each player's carousel by its role, becop_roles.cpp)
bool be_a_cop_two() {
    return native::modern_mode::on() && native::players::moved() && ps2::ld32(kNumPlayerCars) == 2 && ps2::ld32(kGameType) == kGameBeACop;
}
// a car select screen of player 3 / 4 on the two-player select while 3 / 4 players are not wanted (one left in the
// node: becop's park_screens takes them out; its messages are no one's, the game's code would take player 2's selector)
bool stray_port(std::uint32_t port) {
    return port >= 2u && port < static_cast<std::uint32_t>(native::players::kMaxPlayers) && ps2::ld32(kNumPlayerCars) == 2 && !on() &&
           native::players::moved();
}
std::uint32_t own_info(int k) { return kFrontendPlayers + static_cast<std::uint32_t>(k) * kFrontendInfoSize; }
std::uint32_t fred_info(int k) { return kFredPlayers + static_cast<std::uint32_t>(k) * kFrontendInfoSize; }
// players 3 / 4's infos, once: players 1 / 2's (their cars open to them, their settings), named PLAYER 3 / 4
void make_infos() {
    if (ps2::ld32(kFrontendState) == kReadyMagic) return;
    for (int k = 0; k < 2; ++k) {
        for (std::uint32_t i = 0; i < kFrontendInfoSize; i += 4) ps2::st32(own_info(k) + i, ps2::ld32(fred_info(k) + i));
        const char name[12] = {'P', 'L', 'A', 'Y', 'E', 'R', ' ', static_cast<char>('3' + k), 0};
        for (std::uint32_t i = 0; i < 12; ++i) ps2::st8(own_info(k) + kInfoSettings + kNameOffset + i, static_cast<std::uint8_t>(name[i]));
    }
    ps2::st32(kFrontendState + 4, 0);
    ps2::st32(kFrontendState, kReadyMagic);
}

void swap_infos() {
    for (int k = 0; k < 2; ++k)
        for (std::uint32_t i = 0; i < kFrontendInfoSize; i += 4) {
            const std::uint32_t a = own_info(k) + i, b = fred_info(k) + i, x = ps2::ld32(a);
            ps2::st32(a, ps2::ld32(b));
            ps2::st32(b, x);
        }
}

// ---- the 4-way screen ----

constexpr std::uint32_t kSourceScreen[2] = {0x18DC8E52u, 0x18DC8E53u};  // players 1 / 2's ("Select Car2P"'s two)
constexpr std::uint32_t kCopyHash[2] = {0x43415233u, 0x43415234u};      // "CAR3", "CAR4"
constexpr std::uint32_t kPopupScreen[2] = {0x6344DA01u, 0x6344DA02u};   // the car select's popups, players 1 / 2's (fPopupScreenCarDialogP1 / P2)
constexpr std::uint32_t kPopupCopy[2] = {0x504F5033u, 0x504F5034u};     // "POP3", "POP4": players 3 / 4's
constexpr std::uint32_t kSelectorSize = game::kRelease ? 0x400u : 0x3F0u; // CarSelector (as each build's ActivateCarSelector allocates)
// FlailerScreenConfig: ScreenName +8, Callback +0xC; FlailerScreenNode: its FlailerScreen list +8; FlailerScreen: ScreenHash +0x14;
// ScreenCallbackData: ItemHash +0, Port +4; FrontendPlayerInfo::AccumulatedPoints +0x6CC; FlailerMenuSystem's slot pool
constexpr std::uint32_t kConfigName = 0x8u, kConfigCallback = 0xCu, kNodeScreens = 0x8u, kScreenHash = 0x14u, kAccumulatedPoints = 0x6CCu;

int extra_players() { return native::players::wanted_players() - 2; }
std::uint32_t slot(std::uint32_t screen, std::uint32_t port) { return screen + 4u + 4u * port; }

// players 3 / 4's screens and their FlailerScreens in "Select Car2P"'s node (on its first screen's activation)
void add_screens(ps2::Cpu &c) {
    const std::uint32_t menus = ps2::ld32(game::CurrentMenuSystem);
    const std::uint32_t node = menus ? call(c, game::FlailerScreenList_FindScreen, {menus, ps2::ld32(game::SelectCarConfig2P + kConfigName)}) : 0u;
    if (!node) return;
    for (int k = 0; k < extra_players(); ++k) {
        // their popups' screen (HANDLING / READY: CarSelector::SummonPopup gives every selector but player 1's player 2's)
        if (!call(c, game::FindFlailerScreen, {kPopupCopy[k]})) {
            static const char kLabels[2][8] = {"POP3", "POP4"};
            static const char *const kWho[2] = {"player 3's car select popup", "player 4's car select popup"};
            if (const std::uint32_t source = call(c, game::FindFlailerScreen, {kPopupScreen[k]}))
                native::flailer_clone::make(c, source, kPopupCopy[k], native::players::kCarSelectBlocks + 8u + 4u * static_cast<std::uint32_t>(k),
                                            native::players::kCarSelectNames + 24u + 8u * static_cast<std::uint32_t>(k), kLabels[k], kWho[k]);
        }
        if (!call(c, game::FindFlailerScreen, {kCopyHash[k]})) {
            const std::uint32_t source = call(c, game::FindFlailerScreen, {kSourceScreen[k]});
            static const char kLabels[2][8] = {"CAR3", "CAR4"};
            static const char *const kWho[2] = {"player 3's car select", "player 4's car select"};
            if (!source || !native::flailer_clone::make(c, source, kCopyHash[k], native::players::kCarSelectBlocks + 4u * static_cast<std::uint32_t>(k),
                                                        native::players::kCarSelectNames + 8u * static_cast<std::uint32_t>(k), kLabels[k], kWho[k]))
                continue;
        }
        const std::uint32_t list = node + kNodeScreens;
        bool there = false;
        for (std::uint32_t f = ps2::ld32(list); f != list && !there; f = ps2::ld32(f)) there = ps2::ld32(f + kScreenHash) == kCopyHash[k];
        if (there) continue;
        std::uint32_t f = native::becop_roles::parked_screen(k);  // (one taken out before: park_screens)
        native::becop_roles::park_screen(k, 0);
        if (f && ps2::ld32(f + kScreenHash) != kCopyHash[k]) f = 0;
        if (!f) {
            f = call(c, game::bOMalloc, {ps2::ld32(game::MenuThingsSlotPool)});
            if (!f) continue;
            call(c, game::FlailerScreen_ctor, {f, kCopyHash[k], ps2::ld32(game::SelectCarConfig2P + kConfigCallback), 2u + static_cast<std::uint32_t>(k)});
        }
        const std::uint32_t last = ps2::ld32(list + 4);  // at the end of the node's list, as FlailerScreenNode's constructor links them
        ps2::st32(last, f), ps2::st32(list + 4, f);
        ps2::st32(f + 4, last), ps2::st32(f, list);
        std::fprintf(stderr, "[frontend4] car select: player %d's screen on controller %d\n", k + 3, k + 3);
    }
}

// (the lead's F9s 2026-12-18 20:57: Be A Cop's 4-way car select fell apart - freed selectors read every frame, two screens
// over each other, the 1-player select after) players 3 / 4's FlailerScreens stayed in "Select Car2P"'s node once added: a
// later two-player (or three-player) car select activated them too, their ports' selectors the game's on CarSelectors[1]
// (player 2's, overwritten / freed twice) or none, their screens drawn over the others. At the node's first activation each
// one not wanted now is taken out of the node (kept for the next 3 / 4-player select: becop_roles' parked screens)
void park_screens(ps2::Cpu &c) {
    const std::uint32_t menus = ps2::ld32(game::CurrentMenuSystem);
    const std::uint32_t node = menus ? call(c, game::FlailerScreenList_FindScreen, {menus, ps2::ld32(game::SelectCarConfig2P + kConfigName)}) : 0u;
    if (!node) return;
    const std::uint32_t list = node + kNodeScreens;
    const int players = on() ? native::players::wanted_players() : 2;
    for (int k = players - 2; k < 2; ++k) {
        for (std::uint32_t f = ps2::ld32(list), n = 0; f && f != list && n < 16; f = ps2::ld32(f), ++n) {
            if (ps2::ld32(f + kScreenHash) != kCopyHash[k]) continue;
            const std::uint32_t next = ps2::ld32(f), prev = ps2::ld32(f + 4);
            ps2::st32(prev, next), ps2::st32(next + 4, prev);  // (its own links left: nothing walks it now)
            native::becop_roles::park_screen(k, f);
            std::fprintf(stderr, "[frontend4] car select: player %d's screen taken out (%d players)\n", k + 3, players);
            break;
        }
        // and not drawn (a state of the lead's broken select kept player 4's copy among the visible screens: its regular
        // carousel and stats under player 3's half of a 3-player select)
        if ((call(c, game::FlailerRenderManager_IsScreenVisible, {game::TheFlailerRenderManager, kCopyHash[k]}) & 0xFFu) != 0) {
            call(c, game::SetFlailerScreenVisibility, {kCopyHash[k], 1u});  // FLAILER_SCREEN_INVISIBLE
            std::fprintf(stderr, "[frontend4] car select: player %d's screen hidden (%d players)\n", k + 3, players);
        }
    }
}

// SelectCarScreen::SelectCarScreen(SelectCarScreen *) (SelectCarScreenCallback makes it, `new` 0xC, at a screen's 0xB):
// constructed in a block with room for 4 selectors instead (the game's 0xC block freed), by the game's constructor (it
// stops the menus' movie, FlailerScreenList::StopMovie: called from a hook that waited on the IOP forever, the lead's
// freeze 2026-11-18)
bool select_car_screen_ctor(ps2::Cpu &c) {
    if (!on()) return false;
    const std::uint32_t names = native::players::kCarSelectNames + 16u;
    const char label[8] = "CARSEL";
    for (std::uint32_t i = 0; i < 8; ++i) ps2::st8(names + i, static_cast<std::uint8_t>(label[i]));
    const std::uint32_t screen = call(c, game::bMalloc, {4u + 4u * static_cast<std::uint32_t>(native::players::kMaxPlayers), names, 0u, 0x10u});
    if (!screen) return false;  // the game's (two selectors)
    call(c, game::bFree, {c.r[4].w[0]});
    for (std::uint32_t port = 0; port < static_cast<std::uint32_t>(native::players::kMaxPlayers); ++port) ps2::st32(slot(screen, port), 0);
    c.r[4].sd[0] = static_cast<std::int32_t>(screen);
    return false;
}

// a selector for `port` on `screen` (CarSelectors[port]) as the game's ActivateCarSelector makes one: its VisibleCarSet from
// the player's FrontendPlayerInfo `info` (its cars, its current one, its points), on `view`. Be A Cop (the lead's design
// 2026-12-18): the carousel is the player's role's - the game makes Fred.FrontendPlayers[0]'s cars the cops' pool and [1]'s
// the regular cars (FrontendDatabase::MakeChallengeCarsAvailable) and gives player 1 the cop flag (the easter eggs' cop
// cars; new_cars.cpp's list) - so the set is made from that player's pool, with `info`'s chosen Be A Cop ride swapped in for
// the call (RideInfoByGameMode +0x674 + 7 * 8: the current car); the cars' status pointers then point into Fred (as for
// players 1 / 2), the choice goes to `info` (SetSelectedCars)
constexpr std::uint32_t kRides = 0x674u, kRideSize = 8u;
void make_selector(ps2::Cpu &c, std::uint32_t screen, std::uint32_t data, std::uint32_t port, std::uint32_t info, std::uint32_t view) {
    const std::uint32_t set = native::players::kCarSelectSet;
    const bool becop = ps2::ld32(kGameType) == kGameBeACop;
    const bool cop = becop && native::becop_roles::is_cop(static_cast<int>(port));
    const std::uint32_t pool = becop ? fred_info(cop ? 0 : 1) : info;
    const std::uint32_t ride_a = pool + kRides + kGameBeACop * kRideSize, ride_b = info + kRides + kGameBeACop * kRideSize;
    auto swap_rides = [&] {
        if (pool == info) return;
        for (std::uint32_t i = 0; i < kRideSize; i += 4) {
            const std::uint32_t x = ps2::ld32(ride_a + i);
            ps2::st32(ride_a + i, ps2::ld32(ride_b + i)), ps2::st32(ride_b + i, x);
        }
    };
    swap_rides();
    call(c, game::VisibleCarSet_ctor, {set, pool, cop ? 1u : 0u});
    swap_rides();
    const std::uint32_t names = native::players::kCarSelectNames + 16u;
    const char label[8] = "CARSEL";
    for (std::uint32_t i = 0; i < 8; ++i) ps2::st8(names + i, static_cast<std::uint8_t>(label[i]));
    const std::uint32_t selector = call(c, game::bMalloc, {kSelectorSize, names, 0u, 0x10u});
    if (selector) {
        call(c, game::CarSelector_ctor, {selector, port, 1u, view, ps2::ld32(data), set, ps2::ld32(info + kAccumulatedPoints)});
        ps2::st32(slot(screen, port), selector);
        ps2::st32(screen, ps2::ld32(screen) + 1u);
    }
    call(c, game::VisibleCarSet_dtor, {set, 2u});
    std::fprintf(stderr, "[frontend4] car select: player %u on the %s carousel\n", port + 1u, becop ? (cop ? "cops'" : "racers'") : "game's");
}

// SelectCarScreen::ActivateCarSelector(SelectCarScreen *, ScreenCallbackData *): ports 3 / 4 ours; Be A Cop's players 1 / 2
// ours when their role is not the game's (player 1 a racer, player 2 a cop)
bool activate_car_selector(ps2::Cpu &c) {
    const std::uint32_t screen = c.r[4].w[0], data = c.r[5].w[0], port = ps2::ld32(data + 4);
    if (port < 2u) {
        if (!be_a_cop_two() || native::becop_roles::is_cop(static_cast<int>(port)) == (port == 0u)) return false;  // the game's
        make_selector(c, screen, data, port, fred_info(static_cast<int>(port)), port + 1u);
        return true;
    }
    if (stray_port(port)) return true;
    if (!on() || port >= static_cast<std::uint32_t>(native::players::kMaxPlayers)) return false;
    if (ps2::ld32(slot(screen, port))) return true;
    make_infos();
    const int k = static_cast<int>(port) - 2;
    make_selector(c, screen, data, port, own_info(k), static_cast<std::uint32_t>(native::views4::kFirstView + k));
    return true;
}

// SelectCarScreen::DeactivateCarSelector(SelectCarScreen *, ScreenCallbackData *): ports 3 / 4 ours
bool deactivate_car_selector(ps2::Cpu &c) {
    const std::uint32_t screen = c.r[4].w[0], port = ps2::ld32(c.r[5].w[0] + 4);
    if (stray_port(port)) return true;
    if (!on() || port < 2u || port >= static_cast<std::uint32_t>(native::players::kMaxPlayers)) return false;
    if (const std::uint32_t selector = ps2::ld32(slot(screen, port))) {
        call(c, game::CarSelector_dtor, {selector, 3u});
        ps2::st32(slot(screen, port), 0);
        ps2::st32(screen, ps2::ld32(screen) - 1u);
    }
    return true;
}

// SelectCarScreen::ScreenCallback(SelectCarScreen *, ScreenMessage, ScreenCallbackData *): ports 3 / 4's messages to their
// selectors by the game's own code (CarSelectors[Port != 1]: `this` moved so that its CarSelectors[1] is the port's)
bool screen_callback_port(ps2::Cpu &c) {
    const std::uint32_t screen = c.r[4].w[0], port = ps2::ld32(c.r[6].w[0] + 4);
    if (stray_port(port)) return true;
    if (!on() || port < 2u || port >= static_cast<std::uint32_t>(native::players::kMaxPlayers)) return false;
    if (!ps2::ld32(slot(screen, port))) return true;  // none on this port (no screen copy): nothing
    c.r[4].sd[0] = static_cast<std::int32_t>(slot(screen, port) - 8u);
    return false;
}

// CarSelector::UpdateSwatches / UpdateThumbnails(CarSelector *) (new_cars.cpp's hooks call them here): their layout is chosen by the selector's ScreenHash (+0x20:
// player 1's screen the top half's, player 2's the bottom half's, any other the 1-player screen's); the same hash names the
// screen whose objects they move. Players 3 / 4's: run with their source screen's hash (1 / 2's layout), FindFlailerScreen
// answering that hash with their copy meanwhile (nested: these only lay out objects, nothing waits)
std::uint32_t g_map_from = 0, g_map_to = 0;
bool g_reentry_layout = false;

// a player 3 / 4 selector on its screen copy
bool as_source(std::uint32_t selector) {
    const std::uint32_t port = selector && on() ? ps2::ld32(selector + 0x14u) : 0u;
    return (port == 2u || port == 3u) && ps2::ld32(selector + 0x20u) == kCopyHash[port - 2u];
}

// the game's fn(selector) nested (its ra kept), as player 1 / 2's for players 3 / 4's selectors
void call_as_source(ps2::Cpu &c, std::uint32_t fn) {
    const std::uint32_t selector = c.r[4].w[0], port = selector && on() ? ps2::ld32(selector + 0x14u) : 0u;
    const bool as_source = native::frontend4::as_source(selector);
    const std::uint32_t copy = as_source ? kCopyHash[port - 2u] : 0u;
    if (as_source) {
        ps2::st32(selector + 0x20u, kSourceScreen[port - 2u]);
        g_map_from = kSourceScreen[port - 2u], g_map_to = copy;
    }
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry_layout = true;
        ps2::call(c, fn, 32);
        g_reentry_layout = false;
    }
    c.r[31] = ra;
    if (as_source) {
        g_map_from = g_map_to = 0;
        ps2::st32(selector + 0x20u, copy);
    }
}
// (the lead, 2026-11-18, R1: "you can't see the whole car; the select must be the same as single player's, for all 4")
// SelectCarCameraMover::SetRadiusStats / SetOffsetStats / SetOrientationStats(mover, ...) from CarSelector::Tick's
// two-player branch (CarSelector +0x18 set: a camera for a wide half; the FOV is the same for both): while the car select is
// split in four (a quarter has the whole screen's shape), the 1-player branch's values instead, read from its own
// instructions (both builds: the radius' lwc1 $f12, x($gp) at the call's return + 0x1C; the offset's lui / addiu a1 at
// + 0x10 / 0x1C; the orientation's lhu a2, x($gp) at + 0x14). Player 3 of 3 (the whole bottom row, a half's shape) keeps
// the two-player camera.
bool quarter_camera(ps2::Cpu &c) {
    if (!on()) return false;
    const std::uint32_t mover = c.r[4].w[0], screen = ps2::ld32(game::SelectCarScreen_pSelectCarScreen);
    for (std::uint32_t k = 0; screen && k < 4; ++k) {  // (its selector: the one whose camera mover (+0xBC) it is)
        const std::uint32_t selector = ps2::ld32(slot(screen, k));
        if (selector && ps2::ld32(selector + 0xBCu) == mover) return k != 2u || native::players::wanted_players() >= 4;
    }
    return false;
}
std::int32_t gp_offset(std::uint32_t insn) { return static_cast<std::int16_t>(insn & 0xFFFFu); }

bool set_radius_stats(ps2::Cpu &c) {
    const std::uint32_t ra = c.r[31].w[0];
    if (ra != game::CarSelectorTick_Radius2P_ra || !quarter_camera(c)) return false;
    const std::uint32_t load = ps2::ld32(ra + 0x1Cu);
    if ((load & 0xFFFF0000u) == 0xC78C0000u) {
        const std::uint32_t radius = ps2::ld32(c.r[28].w[0] + static_cast<std::uint32_t>(gp_offset(load)));
        std::memcpy(&c.f[12], &radius, 4);
    }
    return false;
}
bool set_offset_stats(ps2::Cpu &c) {
    const std::uint32_t ra = c.r[31].w[0];
    if (ra != game::CarSelectorTick_Offset2P_ra || !quarter_camera(c)) return false;
    const std::uint32_t hi = ps2::ld32(ra + 0x10u), lo = ps2::ld32(ra + 0x1Cu);
    if ((hi & 0xFFFF0000u) == 0x3C050000u && (lo & 0xFFFF0000u) == 0x24A50000u)
        c.r[5].sd[0] = static_cast<std::int32_t>((hi << 16) + static_cast<std::uint32_t>(gp_offset(lo)));
    return false;
}
bool set_orientation_stats(ps2::Cpu &c) {
    const std::uint32_t ra = c.r[31].w[0];
    if (ra != game::CarSelectorTick_Orient2P_ra || !quarter_camera(c)) return false;
    const std::uint32_t load = ps2::ld32(ra + 0x14u);
    if ((load & 0xFFFF0000u) == 0x97860000u) c.r[6].sd[0] = ps2::ld16(c.r[28].w[0] + static_cast<std::uint32_t>(gp_offset(load)));
    return false;
}

// FindFlailerScreen(uint hash): (inside the above) the source screen's hash answered with the copy
bool find_flailer_screen(ps2::Cpu &c) {
    if (g_map_from && c.r[4].w[0] == g_map_from) c.r[4].sd[0] = static_cast<std::int32_t>(g_map_to);
    return false;
}

// FlailerScreenList::SummonPopup(FlailerScreenList *, PopupConfig *): players 3 / 4's car select popups on their own screens
// (the menus have 4 popups in Modern: native/toggles.txt; called from handling_menu.cpp's hook); PopupConfig: PopupScreenHash +0xC, JoyPort +0x38
bool popup_screen(ps2::Cpu &c) {
    const std::uint32_t config = c.r[5].w[0];
    if (!on() || !config) return false;
    const std::uint32_t port = ps2::ld32(config + 0x38u);
    static const bool log = [] { const char *v = std::getenv("NFS_FRONTEND4_LOG"); return v && *v == '1'; }();
    if (log)
        std::fprintf(stderr, "[frontend4] frame %llu popup on screen %08X for controller %d (found %08X)\n", static_cast<unsigned long long>(ps2::frame_count()),
                     ps2::ld32(config + 0xCu), static_cast<int>(port) + 1, call(c, game::FindFlailerScreen, {ps2::ld32(config + 0xCu)}));
    if ((port == 2u || port == 3u) && ps2::ld32(config + 0xCu) == kPopupScreen[1]) {
        const std::uint32_t copy = kPopupCopy[port - 2u];
        if (call(c, game::FindFlailerScreen, {copy})) ps2::st32(config + 0xCu, copy);
    }
    return false;
}

// SelectCarScreen::SetSelectedCars(SelectCarScreen *): players 3 / 4's cars into their infos first (the game's function
// with their selectors and infos in players 1 / 2's places), then the game's
bool set_selected_cars(ps2::Cpu &c) {
    const std::uint32_t screen = c.r[4].w[0];
    if (g_reentry || !on() || ps2::ld32(kFrontendState) != kReadyMagic) return false;
    auto swap = [&] {
        for (std::uint32_t k = 0; k < 2; ++k) {
            const std::uint32_t a = slot(screen, k), b = slot(screen, k + 2u), x = ps2::ld32(a);
            ps2::st32(a, ps2::ld32(b)), ps2::st32(b, x);
        }
        swap_infos();
    };
    swap();
    g_reentry = true;
    call(c, game::SelectCarScreen_SetSelectedCars, {screen});
    g_reentry = false;
    swap();
    return false;
}

// SelectCarScreen::SelectCarScreenCallback(ScreenMessage, ScreenCallbackData *): a screen activating (0xB): the 4-way
// screen's selectors' room and players 3 / 4's screens, before the game makes the selector of this one
bool screen_callback(ps2::Cpu &c) {
    // NFS_FRONTEND4_LOG=1: each message of the screen, its data's first words, the selectors' ports and states
    static const bool log = [] { const char *v = std::getenv("NFS_FRONTEND4_LOG"); return v && *v == '1'; }();
    if (log) {
        const std::uint32_t data = c.r[5].w[0], screen = ps2::ld32(game::SelectCarScreen_pSelectCarScreen);
        std::fprintf(stderr, "[frontend4] frame %llu message %X data %08X %08X %08X", static_cast<unsigned long long>(ps2::frame_count()), c.r[4].w[0],
                     data ? ps2::ld32(data) : 0u, data ? ps2::ld32(data + 4) : 0u, data ? ps2::ld32(data + 8) : 0u);
        for (std::uint32_t i = 0; screen && i < (on() ? 4u : 2u); ++i)
            if (const std::uint32_t s = ps2::ld32(slot(screen, i)))
                std::fprintf(stderr, "; selector %u port %u state %u two %u", i, ps2::ld32(s + 0x14), ps2::ld32(s + kSelectorState), ps2::ld32(s + 0x18));
        std::fprintf(stderr, "\n");
    }
    if (c.r[4].w[0] == 0xBu && ps2::ld32(kNumPlayerCars) == 2 && native::players::moved()) {
        park_screens(c);
        if (on()) {
            make_infos();
            add_screens(c);
        }
    }
    const std::uint32_t data = c.r[5].w[0];
    if (data && stray_port(ps2::ld32(data + 4))) return true;  // (a screen of player 3 / 4 met before it was taken out: no one's)
    return false;
}

// FrontendDatabase::SetupCarsForRace(FrontendDatabase *): the game's, then drivers 3 / 4 with players 3 / 4's cars
bool setup_cars_for_race(ps2::Cpu &c) {
    if (g_reentry) return false;
    const bool four = on() && ps2::ld32(kFrontendState) == kReadyMagic;
    const bool roles = be_a_cop_two() && native::becop_roles::custom();  // (Be A Cop's roles not the game's: 2-4 players)
    if (!four && !roles && !native::cop_skins::mixes() && !native::modern_mode::on()) return false;  // (Modern: our cars' skins, below)
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry = true;
        ps2::call(c, game::FrontendDatabase_SetupCarsForRace, 32);
        g_reentry = false;
    }
    c.r[31] = ra;
    native::lan_stream::drivers(c);  // (a streamed network race: the AI racers become the other players - lan_stream.cpp)
    native::new_cars::fix_race_skins();  // (Modern) our cars given a skin they lack (events' opponents: skin 0)
    native::ghost::drivers(c);  // (a Free Run's ghost car: ghost.cpp)
    native::cop_skins::mix_ai_cops();  // (cop_skins.cpp: the AI police's cars, ours among EA's)
    // LAN play (lan_menu.cpp): every player's car as chosen in the lobby - NFS_LAN_CARS="<type>;<type>;...", players 1 - 4 - put into the race's
    // drivers here, before the cars' models are asked for (set when the players are made, the model was still the AI racer's: a broken car). The
    // RideInfo is the car type itself with its DefaultSkinNumber (CarTypeInfo +0x554), as the AI racers' are. NOT the debug race's car / skin keys:
    // those go through the front end's (car, skin index) pairs, where our cars are kept as a game car in one of its skins - "car = 3" (VIPERGTSHP)
    // with skin 0 came out as the S2000, car 12 (MUSTANGHP) as the Supra (2026-12-22)
    if (const char *e = std::getenv("NFS_LAN_CARS"); e && !four) {
        int at = 0;
        for (const char *q = e; *q; ++at) {
            char *end = nullptr;
            const long type = std::strtol(q, &end, 10);
            if (end == q) break;
            if (at < std::max(2, native::players::wanted_players()) && type >= 0)
                if (const std::uint32_t d = native::players::player_driver(at)) {
                    const std::uint32_t skin = ps2::ld32(ps2::ld32(game::CarTypeInfoArray) + static_cast<std::uint32_t>(type) * 0x560u + 0x554u);
                    std::fprintf(stderr, "[frontend4] LAN: player %d drives car type %ld in skin %u (the driver of grid place %d, its car was %u)\n", at + 1, type, skin,
                                 static_cast<std::int8_t>(ps2::ld8(d + 4)), ps2::ld32(d + 0xC));
                    ps2::st32(d + 0xC, static_cast<std::uint32_t>(type));
                    ps2::st8(d + 0x10, 0), ps2::st8(d + 0x11, static_cast<std::uint8_t>(skin)), ps2::st8(d + 0x12, 0), ps2::st8(d + 0x13, 1);
                }
            q = *end == ';' ? end + 1 : end;
        }
    }
    if (!four && !roles) return true;
    const std::uint32_t game_type = ps2::ld32(kGameType);
    // Be A Cop: each player's character by its role (cops4.cpp): a cop player the game's cop's (its PickCopCharacterNumber
    // for driver 0: its number +2, its CharacterInfo +0x14), a racer the game's racer's (driver 1's)
    if (game_type == kGameBeACop)
        if (const std::uint32_t one = native::players::player_driver(0), two = native::players::player_driver(1); one && two) {
            const std::uint8_t number[2] = {ps2::ld8(one + 2), ps2::ld8(two + 2)};
            const std::uint32_t info[2] = {ps2::ld32(one + 0x14), ps2::ld32(two + 0x14)};
            for (int n = 0; n < native::becop_roles::humans(); ++n)
                if (const std::uint32_t d = native::players::player_driver(n)) {
                    const int r = native::cops4::is_cop(n) ? 0 : 1;
                    ps2::st8(d + 2, number[r]);
                    ps2::st32(d + 0x14, info[r]);
                }
        }
    for (int n = 2; four && n < native::players::wanted_players(); ++n) {
        const std::uint32_t d = native::players::player_driver(n);
        if (!d) break;
        const std::uint32_t ride = call(c, game::FrontendPlayerInfo_GetSelectedRideInfo, {own_info(n - 2), game_type});
        if (ride) {  // DriverInfo::CurrentRideInfo +0xC (RideInfo 8: Type, InstanceIndex, SkinNumber, HasDash, CanBeVertexDamaged)
            ps2::st32(d + 0xC, ps2::ld32(ride));
            ps2::st32(d + 0x10, ps2::ld32(ride + 4));
            ps2::st8(d + 0x13, 1);
        }
        const std::uint32_t s = native::players::settings(n);
        for (std::uint32_t i = 0; i < native::players::kSettingsSize; i += 4) ps2::st32(s + i, ps2::ld32(own_info(n - 2) + kInfoSettings + i));
        std::fprintf(stderr, "[frontend4] player %d drives car type %u (driver of grid place %d)\n", n + 1, ride ? ps2::ld32(ride) : 0u,
                     static_cast<std::int8_t>(ps2::ld8(d + 4)));
    }
    return true;
}

}  // namespace

void summon_popup(ps2::Cpu &c) { popup_screen(c); }
void release_copies(ps2::Cpu &c) {
    for (std::uint32_t i = 0; i < 4; ++i) native::flailer_clone::release(c, native::players::kCarSelectBlocks + 4u * i);
}
void call_laid_out(ps2::Cpu &c, std::uint32_t fn) { call_as_source(c, fn); }
bool laid_out_as_other(std::uint32_t selector) { return as_source(selector); }

// (LAN play, lan_menu.cpp: each player of a device its own car and settings in the lobby)
std::uint32_t player_info(int k) { return k >= 0 && k < 2 && ps2::ld32(kFrontendState) == kReadyMagic ? own_info(k) : 0u; }

bool selector_on(int k) {
    if (k < 0 || k >= 2 || !on()) return false;
    const std::uint32_t screen = ps2::ld32(game::SelectCarScreen_pSelectCarScreen);
    return screen && ps2::ld32(slot(screen, 2u + static_cast<std::uint32_t>(k))) != 0;
}

}  // namespace native::frontend4

NFS_NATIVE(game::SelectCarScreen_SetSelectedCars_hook, "SelectCarScreen::SetSelectedCars", native::frontend4::set_selected_cars);
NFS_NATIVE(game::SelectCarScreen_SelectCarScreenCallback_hook, "SelectCarScreen::SelectCarScreenCallback", native::frontend4::screen_callback);
NFS_NATIVE(game::SelectCarCameraMover_SetRadiusStats_hook, "SelectCarCameraMover::SetRadiusStats", native::frontend4::set_radius_stats);
NFS_NATIVE(game::SelectCarCameraMover_SetOffsetStats_hook, "SelectCarCameraMover::SetOffsetStats", native::frontend4::set_offset_stats);
NFS_NATIVE(game::SelectCarCameraMover_SetOrientationStats_hook, "SelectCarCameraMover::SetOrientationStats", native::frontend4::set_orientation_stats);
NFS_NATIVE(game::FindFlailerScreen_hook, "FindFlailerScreen", native::frontend4::find_flailer_screen);
NFS_NATIVE(game::SelectCarScreen_ctor_hook, "SelectCarScreen::SelectCarScreen", native::frontend4::select_car_screen_ctor);
NFS_NATIVE(game::SelectCarScreen_ActivateCarSelector_hook, "SelectCarScreen::ActivateCarSelector", native::frontend4::activate_car_selector);
NFS_NATIVE(game::SelectCarScreen_DeactivateCarSelector_hook, "SelectCarScreen::DeactivateCarSelector", native::frontend4::deactivate_car_selector);
NFS_NATIVE(game::SelectCarScreen_ScreenCallback_hook, "SelectCarScreen::ScreenCallback", native::frontend4::screen_callback_port);
NFS_NATIVE(game::FrontendDatabase_SetupCarsForRace_hook, "FrontendDatabase::SetupCarsForRace", native::frontend4::setup_cars_for_race);

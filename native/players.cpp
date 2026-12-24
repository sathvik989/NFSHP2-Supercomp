// H109 phase 3b (SPLIT_SCREEN_PLAN.md): players 3 and 4 made by the game's own Player code, with the moved tables
// (players.hpp moved(): Modern mode, 128 MB) and the joystick system for 4 ports (joysticks.cpp).
//
// The game makes its players in RaceCoordinator::InitForRace: Player(JOYSTICK_PORT1, 0) and (PORT2, 1) for the human
// drivers numbered 0 and 1 (the front end numbers humans 0.., AI 100.., cops 10..), then the world, then InitCars (the
// cars, a RealDriver for each DRIVER_TYPE_PLAYER driver) and InitPlayers (each player given the car of its driver number,
// over all NumPlayers). Players 2 / 3 are made the same way in InitCars' hook (debug_mode.cpp calls before_init_cars):
// right after players 0 / 1 and the world, before the cars: bMalloc(sizeof(Player), "Player3" / "Player4") and the
// game's Player::Player(port n, n), which appends it to the (moved) player tables. Player::Player reads
// TheRaceParameters.PlayerSettings[n] (a 2-array: for n >= 2 plain loads past it) and copies the whole cPlayerSettings
// (0x30) into the player: for n >= 2 that copy is then made again from players::settings(n), the side table. Its view
// (ViewID: player 2's by NumPlayerCars == 2) is then 10 / 11, players 3 / 4's own (views4.cpp); its HUD (HudScreenHash)
// is phase 5's.
//
// Which drivers are players 3 / 4: until the front end has 4 players (phase 6), NFS_PLAYERS=3|4 (a debug switch) turns
// the race's last AI racers (the highest starting places, next to players 1 / 2) into human drivers 2 / 3 when a two-player race starts (their
// car and grid place kept). Their settings: player 2's (TheRaceParameters.PlayerSettings[1]) named "Player3" / "Player4"
// until the front end sets them. TheRaceParameters.NumPlayerCars stays 2 (the game's ~140 readers of it are the rest of
// this phase).
//
// FrontendDatabase::GetOptionsSetFromRace (race end) copies each player's settings back to Fred.FrontendPlayers[n] and
// TheRaceParameters.PlayerSettings[n] over all NumPlayers (2-arrays: players 2 / 3 would write past them): the game's
// code runs with NumPlayers at most 2 (players 0 / 1 are first in pPlayersByIndex), then players 2 / 3's settings go
// back to the side table.
// Original, Modern without the moved tables, and without NFS_PLAYERS: nothing changes.

#include "becop_roles.hpp"
#include "cops4.hpp"
#include "game/game.hpp"
#include "hud4.hpp"
#include "modern_memory.hpp"
#include "players.hpp"
#include "photo_mode.hpp"
#include "players_menu.hpp"
#include "views4.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include "lan_menu.hpp"

namespace native::players {

namespace {

constexpr std::uint32_t kRace = game::TheRaceParameters;
// RaceParameters: AIDemoMode +0x18, ReplayDemoMode +0x1C, pDriverInfoTable +0x304, NumDriverInfo +0x308 (both builds)
constexpr std::uint32_t kAIDemoMode = game::TheRaceParameters_AIDemoMode, kReplayDemoMode = kRace + 0x1Cu;
constexpr std::uint32_t kDriverTable = kRace + 0x304u, kNumDriverInfo = kRace + 0x308u;
// DriverInfo (0x18): nEliminatedRank +0, UniqueDriverNumber +1, CharacterNumber +2, SkillLevel +3, StartingPosition +4
// (int8 each), DriverType +8 (PLAYER 1, AI_RACER 2)
constexpr std::uint32_t kDriverInfoSize = 0x18u, kDriverPlayer = 1u, kDriverAIRacer = 2u;
constexpr std::uint32_t kNames = native::modern_memory::kReserve + 0x10F0u;  // "Player3\0Player4\0" (bMalloc's names)
static_assert(kJoyState + 8u <= kNames && kNames + 16u <= kJoysticks);
constexpr std::uint32_t kNameOffset = 0x14u, kNameSize = 12u;  // cPlayerSettings.PlayerName
bool g_reentry_options = false, g_reentry_pause = false;

std::int8_t lds8(std::uint32_t a) { return static_cast<std::int8_t>(ps2::ld8(a)); }
void copy(std::uint32_t to, std::uint32_t from, std::uint32_t bytes) {
    for (std::uint32_t i = 0; i < bytes; ++i) ps2::st8(to + i, ps2::ld8(from + i));
}

// a call of game code from a hook, the caller's registers kept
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

int g_lan_players = 0;  // set_lan_players
// NFS_PLAYERS=3|4: the players wanted in a race (0: the game's own)
int wanted() {
    static const int v = [] {
        const char *e = std::getenv("NFS_PLAYERS");
        const int n = e ? std::atoi(e) : 0;
        return n >= 3 ? std::min(n, kMaxPlayers) : 0;
    }();
    if (g_lan_players) return g_lan_players >= 3 ? std::min(g_lan_players, kMaxPlayers) : 0;  // (a LAN race's: set_lan_players)
    // (H109 phase 6) the front end's choice (players_menu.cpp: Three / Four Players), NFS_PLAYERS until one is made
    const int chosen = native::players_menu::chosen();
    return chosen >= 0 ? chosen : v;
}

std::uint32_t player(int n) { return ps2::ld32(by_number() + 4u * static_cast<std::uint32_t>(n)); }

std::uint32_t driver_by_number(int n) {
    const std::uint32_t table = ps2::ld32(kDriverTable);
    const std::int32_t count = static_cast<std::int32_t>(ps2::ld32(kNumDriverInfo));
    for (std::int32_t i = 0; i < count; ++i) {
        const std::uint32_t d = table + static_cast<std::uint32_t>(i) * kDriverInfoSize;
        if (lds8(d + 1) == n) return d;
    }
    return 0;
}

// the racing AI driver with the highest starting place (not knocked out): players 3 / 4 at the back with 1 / 2
std::uint32_t first_ai_racer() {
    const std::uint32_t table = ps2::ld32(kDriverTable);
    const std::int32_t count = static_cast<std::int32_t>(ps2::ld32(kNumDriverInfo));
    std::uint32_t best = 0;
    for (std::int32_t i = 0; i < count; ++i) {
        const std::uint32_t d = table + static_cast<std::uint32_t>(i) * kDriverInfoSize;
        if (ps2::ld32(d + 8) != kDriverAIRacer || lds8(d) > 0) continue;
        if (!best || lds8(d + 4) > lds8(best + 4)) best = d;
    }
    return best;
}

}  // namespace

int wanted_players() { return wanted(); }
void set_lan_players(int n) { g_lan_players = n; }

std::uint32_t player_driver(int n) {
    std::uint32_t d = driver_by_number(n);
    if (d) return d;
    d = first_ai_racer();
    // (the lead's R1, 2026-11-18: a Free Run of 4 had players 1 / 2 only) no AI racer to take (a Free Run, no opponents):
    // a driver of its own, after the table's last (the reserve's table holds kDriverTableEntries): player 2's entry (its
    // character, its ride until the front end's), on the next grid place
    const std::int32_t count = static_cast<std::int32_t>(ps2::ld32(kNumDriverInfo));
    const std::uint32_t table = ps2::ld32(kDriverTable), second = driver_by_number(1);
    if (!d && second && table == native::modern_memory::kDriverTable && count < static_cast<std::int32_t>(native::modern_memory::kDriverTableEntries)) {
        std::int32_t last = -1;
        for (std::int32_t i = 0; i < count; ++i) last = std::max<std::int32_t>(last, lds8(table + static_cast<std::uint32_t>(i) * kDriverInfoSize + 4));
        d = table + static_cast<std::uint32_t>(count) * kDriverInfoSize;
        copy(d, second, kDriverInfoSize);
        ps2::st8(d, 0);                                       // nEliminatedRank
        ps2::st8(d + 4, static_cast<std::uint8_t>(last + 1));  // StartingPosition
        ps2::st32(kNumDriverInfo, static_cast<std::uint32_t>(count + 1));
        std::fprintf(stderr, "[players] player %d: no AI racer to take, a driver of its own (grid place %d)\n", n + 1, last + 1);
    }
    if (!d) return 0;
    ps2::st8(d + 1, static_cast<std::uint8_t>(n));
    ps2::st8(d + 3, static_cast<std::uint8_t>(-2));  // a player's SkillLevel (the front end's)
    ps2::st32(d + 8, kDriverPlayer);
    return d;
}

void before_init_cars(ps2::Cpu &c) {
    // (2026-12-18) two players in Be A Cop with roles not the game's (player 2 a cop, or both: becop_roles.cpp): the cops'
    // grid places below, no players made
    const bool roles2 = wanted() < 3 && ps2::ld32(kRace + 0x274u) != 0 && native::becop_roles::custom();
    const int n_wanted = roles2 ? 2 : wanted();
    native::hud4::text_colours(moved());  // (Modern) the players' text colours, any number of players
    if (!n_wanted || !moved()) return;
    if (ps2::ld32(kAIDemoMode) != 0 || ps2::ld32(kReplayDemoMode) != 0) return;
    if (!player(0) || !player(1)) {
        const std::uint32_t d0 = driver_by_number(0), d1 = driver_by_number(1);
        std::fprintf(stderr, "[players] NFS_PLAYERS=%d: players 3 / 4 join a two-player race (this race has %s; NumPlayers %d, "
                     "by number %08X %08X %08X %08X, driver 0 %s type %u out %d, driver 1 %s type %u out %d, drivers %d)\n", n_wanted,
                     player(0) ? "one player" : "no player", static_cast<std::int32_t>(ps2::ld32(game::Player_NumPlayers)), player(0), player(1),
                     player(2), player(3), d0 ? "yes" : "no", d0 ? ps2::ld32(d0 + 8) : 0u, d0 ? lds8(d0) : 0, d1 ? "yes" : "no",
                     d1 ? ps2::ld32(d1 + 8) : 0u, d1 ? lds8(d1) : 0, static_cast<std::int32_t>(ps2::ld32(kNumDriverInfo)));
        return;
    }
    ps2::st32(kNames, 0x79616C50u), ps2::st32(kNames + 4, 0x00337265u);       // "Player3\0"
    ps2::st32(kNames + 8, 0x79616C50u), ps2::st32(kNames + 12, 0x00347265u);  // "Player4\0"
    for (int n = 2; !roles2 && n < n_wanted; ++n) {
        if (player(n)) continue;
        const std::uint32_t d = player_driver(n);
        if (!d) {
            std::fprintf(stderr, "[players] player %d: no AI racer left to hand to a player\n", n + 1);
            break;
        }
        // its settings: player 2's until the front end sets them, named Player<n> (the game's own defaults' form: "Player1",
        // "Player2"; the lead's F9 2026-12-18: "PLAYER 3" beside "Player1" on the starting grid)
        const std::uint32_t s = settings(n);
        // (a card saved before 2026-12-18 keeps the old default "PLAYER <n>": renamed to the game's form too)
        const bool old_default = ps2::ld8(s + kNameOffset) == 'P' && ps2::ld8(s + kNameOffset + 1) == 'L' && ps2::ld8(s + kNameOffset + 6) == ' ' &&
                                 ps2::ld8(s + kNameOffset + 7) == static_cast<std::uint8_t>('1' + n) && ps2::ld8(s + kNameOffset + 8) == 0;
        if (old_default) {
            const char name[kNameSize] = {'P', 'l', 'a', 'y', 'e', 'r', static_cast<char>('1' + n), 0};
            for (std::uint32_t i = 0; i < kNameSize; ++i) ps2::st8(s + kNameOffset + i, static_cast<std::uint8_t>(name[i]));
        }
        if (ps2::ld8(s + kNameOffset) == 0) {
            copy(s, settings(1), kSettingsSize);
            const char name[kNameSize] = {'P', 'l', 'a', 'y', 'e', 'r', static_cast<char>('1' + n), 0};
            for (std::uint32_t i = 0; i < kNameSize; ++i) ps2::st8(s + kNameOffset + i, static_cast<std::uint8_t>(name[i]));
        }
        put_name(n, s);  // (H164) the name and gender the player gave it (Options -> Player Names, the second page: player_names.cpp)
        ps2::st8(start_position(n), ps2::ld8(d + 4));
        const std::uint32_t p = call(c, game::bMalloc, {game::Player_Size, kNames + 8u * static_cast<std::uint32_t>(n - 2), 0u, 0x10u});
        if (!p) {
            std::fprintf(stderr, "[players] player %d: no memory for it\n", n + 1);
            break;
        }
        call(c, game::Player_ctor, {p, static_cast<std::uint32_t>(n), static_cast<std::uint32_t>(n)});
        copy(p + game::Player_PlayerSettings, s, kSettingsSize);
        // its view (phase 4, views4.cpp): 10 / 11, no mirror (the constructor gave it player 2's, view 2)
        native::views4::make_views(c);
        ps2::st32(p + game::Player_ViewID, static_cast<std::uint32_t>(native::views4::kFirstView + n - 2));
        ps2::st32(p + game::Player_RearViewMirrorViewID, 0);
        std::fprintf(stderr, "[players] player %d made: driver %d, grid place %d, controller %d\n", n + 1, n, lds8(d + 4), n + 1);
    }
    // (the lead, 2026-11-19: "the place where the player 3's cop car sat is empty on the grid") Be A Cop: the cop players'
    // cars are placed by the cops (cops4.cpp: the first at the game's speed trap, the others by it), no racers: their grid
    // places go to the back (cops4::is_cop), the others keep their order in the places before (no gap)
    if (ps2::ld32(kRace + 0x274u) != 0) {
        const std::uint32_t table = ps2::ld32(kDriverTable);
        const std::int32_t all = std::min<std::int32_t>(static_cast<std::int32_t>(ps2::ld32(kNumDriverInfo)), 64);
        std::uint32_t order[64];
        std::int8_t places[64];
        bool cop[64];
        std::int32_t count = 0;
        for (std::int32_t k = 0; k < all; ++k) {  // the grid's drivers: DriverType +8 PLAYER 1 / AI_RACER 2 (not the AI cops')
            const std::uint32_t d = table + static_cast<std::uint32_t>(k) * kDriverInfoSize, type = ps2::ld32(d + 8);
            if (type != 1u && type != 2u) continue;
            const std::int32_t i = count++;
            order[i] = d, cop[i] = false;
            for (int n = 0; n < n_wanted; ++n)
                if (driver_by_number(n) == order[i] && native::cops4::is_cop(n)) cop[i] = true;
        }
        for (std::int32_t i = 1; i < count; ++i)  // by grid place
            for (std::int32_t j = i; j > 0 && lds8(order[j] + 4) < lds8(order[j - 1] + 4); --j)
                std::swap(order[j], order[j - 1]), std::swap(cop[j], cop[j - 1]);
        for (std::int32_t i = 0; i < count; ++i) places[i] = lds8(order[i] + 4);
        std::int32_t at = 0;
        for (int pass = 0; pass < 2; ++pass)  // the racers, then the cops
            for (std::int32_t i = 0; i < count; ++i)
                if (cop[i] == (pass == 1)) ps2::st8(order[i] + 4, static_cast<std::uint8_t>(places[at++]));
        for (int n = 0; n < n_wanted; ++n)
            if (const std::uint32_t d = driver_by_number(n)) ps2::st8(start_position(n), ps2::ld8(d + 4));
        std::fprintf(stderr, "[players] Be A Cop: grid places:");
        for (int n = 0; n < n_wanted; ++n)
            if (const std::uint32_t d = driver_by_number(n)) std::fprintf(stderr, " player %d %d (%s)", n + 1, lds8(d + 4), native::cops4::is_cop(n) ? "cop" : "racer");
        std::fprintf(stderr, "\n");
    }
}

namespace {

// FrontendDatabase::GetOptionsSetFromRace(FrontendDatabase*): the game's over players 0 / 1, then 2 / 3's settings back
// to the side table
bool get_options_set_from_race(ps2::Cpu &c) {
    if (g_reentry_options || !moved()) return false;
    const std::int32_t players = static_cast<std::int32_t>(ps2::ld32(game::Player_NumPlayers));
    if (players <= 2) return false;
    const ps2::Reg128 ra = c.r[31];
    ps2::st32(game::Player_NumPlayers, 2);
    {
        ps2::NoUnwind hold;
        g_reentry_options = true;
        ps2::call(c, game::FrontendDatabase_GetOptionsSetFromRace, 32);
        g_reentry_options = false;
    }
    c.r[31] = ra;
    ps2::st32(game::Player_NumPlayers, static_cast<std::uint32_t>(players));
    for (std::int32_t i = 2; i < players && i < kMaxPlayers; ++i) {
        const std::uint32_t p = ps2::ld32(by_index() + 4u * static_cast<std::uint32_t>(i));
        if (!p) continue;
        const std::int32_t n = static_cast<std::int32_t>(ps2::ld32(p + 0x10u));  // Player::PlayerNumber (both builds)
        if (n >= 2 && n < kMaxPlayers) copy(settings(n), p + game::Player_PlayerSettings, kSettingsSize);
    }
    return true;
}

// CameraLoader::Loader(CameraLoader *, bChunk *) (beta 00197770 / release 00199CD8). A chunk 0x80034420 (the cameras of a finish / arrest scene: one
// 0x00034480 record each) is ADDED to the loader's list (release: count +0x990, pointers +0x994 .. +0x9FC, 26 of them) with no check; behind the
// list stand NumCameraShakes and Shakes. The game's two players never fill it; a third / fourth player's finish on one device did (2026-12-22, a
// LAN race of 4 + 4: the shake count became a pointer and DemoCameraCoordinator::Update's FindRandomCameraShake never ended). A chunk that would
// overrun the list is left out whole: a camera asked for by name is then found among those already loaded, or not at all. Original never gets there.
bool camera_loader(ps2::Cpu &c) {
    const std::uint32_t loader = c.r[4].w[0], chunk = c.r[5].w[0];
    if (!loader || !chunk || ps2::ld32(chunk) != 0x80034420u) return false;
    std::uint32_t n = 0;
    for (std::uint32_t at = chunk + 8u, end = chunk + 8u + ps2::ld32(chunk + 4u); at < end && n < 1000u; at += 8u + ps2::ld32(at + 4u))
        if (ps2::ld32(at) == 0x00034480u) ++n;
    const std::uint32_t have = ps2::ld32(loader + 0x990u);
    if (have + n <= 26u) return false;
    std::fprintf(stderr, "[players] the camera loader's scene list is full (%u of 26, %u more asked): this chunk's cameras are left out\n", have, n);
    c.r[2].sd[0] = 1;
    return true;
}

// PauseMenu::MenuCallback(PauseMenu*, ScreenMessage, ScreenCallbackData*): leaving the pause menu (resume, restart: the
// release's code at 0x170EBC, the beta's alike) copies each player's settings to TheRaceParameters.PlayerSettings[n] over
// all NumPlayers. For players 2 / 3 that is RaceParameters +0x2EC..+0x34C, over pDriverInfoTable / NumDriverInfo (+0x304 /
// +0x308) and the fields around them: the restarted race had no drivers and crashed (the lead's run 23:41). The game's code
// runs; whatever it wrote there for players 2 / 3 then goes to the side table and the bytes it covered are put back. Nothing
// in the callback reads them in between (after the copy it only posts the coordinator's message).
bool pause_menu_callback(ps2::Cpu &c) {
    if (g_reentry_pause) return false;
    native::photo_mode::pause_callback(c);  // (H119: PHOTO MODE picked; it only looks)
    if (!moved()) return false;
    constexpr std::uint32_t kPast = kRace + 0x28Cu + 2u * kSettingsSize, kPastSize = 2u * kSettingsSize;
    std::uint8_t saved[kPastSize];
    for (std::uint32_t i = 0; i < kPastSize; ++i) saved[i] = ps2::ld8(kPast + i);
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry_pause = true;
        ps2::call(c, game::PauseMenu_MenuCallback, 32);
        g_reentry_pause = false;
    }
    c.r[31] = ra;
    for (int n = 2; n < kMaxPlayers; ++n) {
        const std::uint32_t at = kPast + static_cast<std::uint32_t>(n - 2) * kSettingsSize, off = at - kPast;
        bool written = false;
        for (std::uint32_t i = 0; i < kSettingsSize && !written; ++i) written = ps2::ld8(at + i) != saved[off + i];
        if (written && player(n)) copy(settings(n), at, kSettingsSize);
    }
    for (std::uint32_t i = 0; i < kPastSize; ++i) ps2::st8(kPast + i, saved[i]);
    return true;
}

// PauseMenu::MaybeResume(PauseMenu*, int port): resumes when `port` is the pauser's (Pauser->JoyPort): only the controller
// that paused unpauses and runs the pause menu (the screens are filtered to PauserPort). PauseMenu::EnterPause finds the
// Pauser among pPlayersByNumber[0..1] only, so a pause by player 3 / 4 (ports 2 / 3) left it null; it is that player
// (JoyPort == PauserPort), then the game's code runs
bool pause_maybe_resume(ps2::Cpu &c) {
    // (a LAN race's own Pause Menu: Resume is asked of the session - this machine's player is the pauser whatever the game's ports say)
    if (native::lan_menu::pause_resume()) return c.r[2].sd[0] = 1, true;
    if (!moved()) return false;
    constexpr std::uint32_t kPauserPort = 0x8u, kPauser = 0x14u, kJoyPort = 0x8u;
    const std::uint32_t menu = c.r[4].w[0];
    // (2026-12-18) with 3 / 4 players any controller resumes, as it works the pause menu (joysticks.cpp menu_joy_handler):
    // the port asked about becomes the pauser's (PauserPort: the Pauser's JoyPort, set below for players 3 / 4)
    if (menu && wanted_players() >= 3) c.r[5].sd[0] = static_cast<std::int32_t>(ps2::ld32(menu + kPauserPort));
    if (!menu || ps2::ld32(menu + kPauser)) return false;
    const std::uint32_t port = ps2::ld32(menu + kPauserPort);
    for (int n = 2; n < kMaxPlayers; ++n)
        if (const std::uint32_t p = player(n); p && ps2::ld32(p + kJoyPort) == port) ps2::st32(menu + kPauser, p);
    if (!ps2::ld32(menu + kPauser)) c.r[2].sd[0] = 0;  // nobody's: not resumed (rather than the game's read through null)
    return ps2::ld32(menu + kPauser) == 0;
}

}  // namespace

}  // namespace native::players

NFS_NATIVE(game::PauseMenu_MenuCallback_hook, "PauseMenu::MenuCallback", native::players::pause_menu_callback);
NFS_NATIVE(game::PauseMenu_MaybeResume_hook, "PauseMenu::MaybeResume", native::players::pause_maybe_resume);
NFS_NATIVE(game::FrontendDatabase_GetOptionsSetFromRace_hook, "FrontendDatabase::GetOptionsSetFromRace", native::players::get_options_set_from_race);

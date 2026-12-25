// LAN play's menus (LAN_PLAY_PLAN.md "The LAN menu", the lead 2026-12-21). Modern mode.
//
// - The row: "LAN Play" on the next free row of the Hot Pursuit menu (screen 5B35F533, 4 items) and of the World Racing menu (033E7771, 3 items): copies
//   of the last item's text, its mask and the bar under it one row (55) lower, in before the game's FlailerMenu is built (menu_ctor, from
//   track_editor_menu.cpp's hook of the constructor), so the game moves onto it and lights it as its own. The game's callback never hears a pick of it:
//   while the row is lit (every game mask shown) Cross is kept from the game (ps2::set_pad_capture) and opens our panel.
// - The panel (hud_label.cpp's Panel, the game's font): Host / Join; the host's options (the track, laps, opponents, traffic, cops from Hot Pursuit only,
//   Track Select: Host / Vote, Car Class: Any / E .. A, Players 2 - 4); the list of games found; the lobby (the players, their cars, Ready; the host
//   starts); the track vote (20 s; most votes, a tie drawn by the seed).
// - The network: every machine in a lobby says its state 5 times a second in one broadcast packet (UDP 47800: no addresses typed, two games on one
//   machine hear each other too). The host's packet carries the options, the players' order and, at the start, the seed and the track.
// - The race: started in the RUNNING game the game's own way (the lead 2026-12-21: no new process, no new window) - every machine sets the host's
//   race, the players' settings and cars and the seed, and runs the game's FrontendDatabase::StartRace; the pads go by the game's step (runtime
//   lan_play.inc begin / step; joysticks.cpp). The game's own end of the race leaves to its front end, where the lobby is open again.
// - The pause panel in a LAN race (Start: only this player is paused, lan_play.inc): Resume / Leave.
// NFS_LAN_AUTO=host:<players> / join (tests): the lobby opened, readied and started without a button. NFS_LAN_NAME: this player's name (default Player1).
// Linux only for now (the sockets are POSIX): elsewhere there is no row.

#include "lan_menu.hpp"
#include "lan_lobby_cars.hpp"
#include "lan_stream.hpp"
#include "frontend4.hpp"

#include "car_classes.hpp"
#include "hud_label.hpp"
#include "menu_live.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "new_cars.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "players.hpp"
#include "players_menu.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "ps2/sockets.hpp"  // (every platform since 2026-12-22: the file was Linux only at first, then the Mac; Windows has other sockets)
#ifdef _WIN32  // (Windows has no setenv / unsetenv; an empty value takes the name away there)
static int setenv(const char *name, const char *value, int) { return _putenv_s(name, value); }
static int unsetenv(const char *name) { return _putenv_s(name, ""); }
#endif
#include <cerrno>

namespace native::track_editor_menu {
bool night_blocked();  // (Palm City Night chosen without ray tracing: no race)
}

namespace native::lan_menu {

namespace {

using Clock = std::chrono::steady_clock;

// ---- the row in the game's menus ----
constexpr std::uint32_t kHotPursuit = 0x5B35F533u, kWorldRacing = 0x033E7771u;
constexpr std::uint32_t kItem1 = 0x52E039F3u;  // bStringHash("MENUITEM_1"); the others follow
constexpr std::uint32_t kMasks[5] = {0x6E34E350u, 0x708A0BF1u, 0x72DF3492u, 0x75345D33u, 0x778985D4u};  // MI_1_MASK .. MI_5_MASK
constexpr std::uint32_t kBottomMask = 0xAA5D7D3Fu;
constexpr float kRow = 55.0f;
constexpr std::uint32_t kObjects = native::modern_memory::kLanMenuObjects;  // per screen 0x400: the text +0, the mask +0x100, the bar +0x200

struct Menu {
    std::uint32_t hash;
    int items;  // the game's own
    std::uint32_t at;
};
constexpr Menu kMenus[2] = {{kHotPursuit, 4, kObjects}, {kWorldRacing, 3, kObjects + 0x400u}};

void copy_object(std::uint32_t screen, std::uint32_t from, std::uint32_t size, std::uint32_t to, const char *name, std::uint32_t hash, std::uint32_t group, float down) {
    for (std::uint32_t i = 0; i < size; ++i) ps2::st8(to + i, ps2::ld8(from + i));
    ps2::st32(to + 0x08, hash);
    for (std::uint32_t k = 0; k < 24; ++k) ps2::st8(to + 0x10 + k, k < std::strlen(name) ? static_cast<std::uint8_t>(name[k]) : 0);
    ps2::st32(to + 0x0C, group);
    ps2::st32(to + 0x2C, 0);  // pFlailerStrip: its own
    ps2::st8(to + 0x2B, 1);   // DirtyFlag
    ps2::st32(to + 0x34, std::bit_cast<std::uint32_t>(guest::rd<float>(from + 0x34) + down));
    const std::uint32_t head = screen + 0x20, last = guest::rd<std::uint32_t>(head + 4);  // appended to the ObjectList
    ps2::st32(to, head), ps2::st32(to + 4, last);
    ps2::st32(last, to), ps2::st32(head + 4, to);
    ps2::st16(screen + 0x1C, static_cast<std::uint16_t>(guest::rd<std::int16_t>(screen + 0x1C) + 1));
}

// ---- the LAN Play page: the same menu screen built again with the rows Host Game / Join Game (as the main menu's Extras page, track_editor_menu.cpp;
// the lead 2026-12-21: every menu the player sees is in the game's own design) ----
int g_page = 0;   // 0 the game's menu, 1 the LAN Play page (of the menu g_page_menu)
int g_page_menu = 0;
int g_stand = 0;  // the item the screen opens on when next built (1 ..; 0: the game's own)
bool g_hosting = false;  // Host Game was picked: the game's setup / car / track screens are the host's options (lan_setup.cpp), the race's start opens the lobby
const char *g_swap_screen = nullptr;  // FlailerScreenList::ChangeToScreen's next name (take_swap_screen)
constexpr const char *kScreenNames[2] = {"Cops On Mode Select", "Cops Off Mode Select"};
constexpr std::uint32_t kHiddenName = 0x0E7B1000u;  // (no object's hash)
// The page's third row: the players on this device (the lead, 2026-12-23: "at the screen where you select host or join, we use the same no of
// player setting that the challenge menu uses"). The Challenge screen's count (players_menu.cpp): its item's words are the language ids 20003
// "One Player" / 20004 "Two Player" and, for the port's 3 / 4, players_menu's 0x7F0F0003 / 4 (the game's "Two Player" with its first word
// changed); Left / Right step 1 -> 2 -> 3 -> 4 -> 1. The same words and steps here (page_players), Cross steps on too.
// (the lead, 2026-12-23: "cant you just use what is used in the challenge screens? ... it should be the first entry") the FIRST row, as the
// Challenge screen's: the name "Players" (that screen's own item's language id) and the count as a value at the right - a copy of the Challenge
// screen's count text (kCountText of the screen 2D62CFE2), added to this screen when it is built (add_value). Without that screen in memory
// the row's name is the count itself, as before.
constexpr int kPageRows = 3;
constexpr std::uint32_t kChallengeScreen = 0x2D62CFE2u, kCountText = 0x164EB99Au, kValueName = 0x0E7B2000u;  // (kValueName: our copy's hash)
std::uint32_t g_players_label = 0;  // the Challenge screen's "Players" (its MENUITEM_1's LanguageID), 0: not found
bool g_value[2] = {};
constexpr std::uint32_t kPlayersWords[4] = {20003u, 20004u, 0x7F0F0003u, 0x7F0F0004u};
int g_page_players = 1;  // (State::local's copy for apply_page, which is above the state)
bool g_local_set = false;  // the count was given this run (NFS_LAN_LOCAL, a step on the page): not taken from the Challenge menu's any more

void set_words(std::uint32_t text, const char *words) {
    const std::uint32_t room = std::min<std::uint32_t>(guest::rd<std::uint32_t>(text + 0x54), 0x100u - 0x64u), size = static_cast<std::uint32_t>(std::strlen(words));
    for (std::uint32_t k = 0; k < room; ++k) ps2::st8(text + 0x64 + k, k < size ? static_cast<std::uint8_t>(words[k]) : 0);
    ps2::st32(text + 0x60, 0);
    ps2::st8(text + 0x2B, 1);  // DirtyFlag
}

// the page's words and rows into the screen's objects, each time the menu is built (after add_row)
void apply_page(std::uint32_t screen, const Menu &m, int menu) {
    static std::uint32_t kept[2][kPageRows] = {};  // the page's items' own LanguageIDs
    const bool page = g_page == 1 && g_page_menu == menu;
    const std::uint32_t head = screen + 0x20;
    for (std::uint32_t o = guest::rd<std::uint32_t>(head), n = 0; o && o != head && n < 512; o = guest::rd<std::uint32_t>(o), ++n) {
        const std::uint32_t h = guest::rd<std::uint32_t>(o + 0x08);
        if (h == kValueName + static_cast<std::uint32_t>(menu)) {  // the count's value: on the page only
            ps2::st32(o + 0x60, kPlayersWords[std::clamp(g_page_players, 1, 4) - 1]);
            ps2::st8(o + 0x29, page ? 1 : 0), ps2::st8(o + 0x2B, 1);
            continue;
        }
        for (int k = 0; k <= m.items; ++k) {  // rows 1 .. items + 1: the text MENUITEM_k and its mask
            const bool text = h == kItem1 + static_cast<std::uint32_t>(k) || h == kHiddenName + static_cast<std::uint32_t>(k);
            const bool mask = h == kMasks[k] || h == kHiddenName + 0x10u + static_cast<std::uint32_t>(k);
            if (!text && !mask) continue;
            if (k < kPageRows) {
                if (!text) continue;
                if (const std::uint32_t id = guest::rd<std::uint32_t>(o + 0x60); id && id != g_players_label && (k > 0 || std::find(std::begin(kPlayersWords), std::end(kPlayersWords), id) == std::end(kPlayersWords))) kept[menu][k] = id;
                if (page && k == 0) ps2::st32(o + 0x60, g_value[menu] && g_players_label ? g_players_label : kPlayersWords[std::clamp(g_page_players, 1, 4) - 1]), ps2::st8(o + 0x2B, 1);  // (the game's own texts)
                else if (page) set_words(o, k == 1 ? "Host Game" : "Join Game");
                else if (kept[menu][k]) ps2::st32(o + 0x60, kept[menu][k]), ps2::st8(o + 0x2B, 1);
                continue;
            }
            // rows 4 on: not on the page - hidden, and under another name so the game's menu does not find them
            ps2::st32(o + 0x08, text ? (page ? kHiddenName : kItem1) + static_cast<std::uint32_t>(k) : page ? kHiddenName + 0x10u + static_cast<std::uint32_t>(k) : kMasks[k]);
            ps2::st8(o + 0x29, page ? 0 : 1), ps2::st8(o + 0x2B, 1);  // Visible, DirtyFlag
        }
    }
    std::fprintf(stderr, "[lan] the menu %08X's page: %s\n", m.hash, page ? "LAN Play" : "the game's");
}

void add_row(std::uint32_t screen, const Menu &m) {
    const std::uint32_t head = screen + 0x20, item_hash = kItem1 + static_cast<std::uint32_t>(m.items - 1), new_hash = item_hash + 1u;
    std::uint32_t item = 0, mask = 0, bar = 0;
    float bar_y = -1e9f;
    for (std::uint32_t o = guest::rd<std::uint32_t>(head), n = 0; o && o != head && n < 512; o = guest::rd<std::uint32_t>(o), ++n) {
        const std::uint32_t h = guest::rd<std::uint32_t>(o + 0x08);
        if (h == new_hash || h == kHiddenName + static_cast<std::uint32_t>(m.items)) return;  // there already
        if (h == item_hash) item = o;
        if (h == kMasks[m.items - 1]) mask = o;
        if (h == kBottomMask && guest::rd<float>(o + 0x34) > bar_y) bar = o, bar_y = guest::rd<float>(o + 0x34);
    }
    if (!item || !mask || !bar) {
        std::fprintf(stderr, "[lan] the menu %08X: its last item was not found (item %08X mask %08X bar %08X): no LAN Play row\n", m.hash, item, mask, bar);
        return;
    }
    char name[24];
    const std::uint32_t group = 0x0E7B0000u + static_cast<std::uint32_t>(m.items);
    std::snprintf(name, sizeof name, "MENUITEM_%d", m.items + 1);
    copy_object(screen, item, 0x100, m.at, name, new_hash, group, kRow);
    static const char kWords[] = "LAN Play";
    ps2::st32(m.at + 0x54, std::max<std::uint32_t>(guest::rd<std::uint32_t>(item + 0x54), 24u));  // MaxChars
    ps2::st32(m.at + 0x60, 0);                                                                       // LanguageID: the String is drawn
    for (std::uint32_t k = 0; k < 0x100 - 0x64; ++k) ps2::st8(m.at + 0x64 + k, k < sizeof kWords ? static_cast<std::uint8_t>(kWords[k]) : 0);
    std::snprintf(name, sizeof name, "MI_%d_MASK", m.items + 1);
    copy_object(screen, mask, 0x90, m.at + 0x100, name, kMasks[m.items], group, kRow);
    // the last bar is the tall one over the empty rows: it becomes a row's bar (0.625 of 16 high) and its copy, a row lower and a row shorter, the tall one
    const float tall = guest::rd<float>(bar + 0x3C);
    copy_object(screen, bar, 0x90, m.at + 0x200, "BOTTOM_MASK", kBottomMask, guest::rd<std::uint32_t>(bar + 0x0C), kRow);
    ps2::st32(m.at + 0x200 + 0x3C, std::bit_cast<std::uint32_t>(std::max(0.625f, tall - kRow / 16.0f)));
    ps2::st32(bar + 0x3C, std::bit_cast<std::uint32_t>(0.625f)), ps2::st8(bar + 0x2B, 1);
    std::fprintf(stderr, "[lan] the LAN Play row added to the menu %08X (row %d)\n", m.hash, m.items + 1);
}

std::uint32_t find_screen(ps2::Cpu &c, std::uint32_t hash) {
    const ps2::Cpu saved = c;
    std::uint32_t v;
    {
        ps2::NoUnwind hold;
        c.r[4].sd[0] = static_cast<std::int32_t>(hash);
        ps2::call(c, game::FindFlailerScreen, 32);
        v = c.r[2].w[0];
    }
    c = saved;
    return v;
}
// the count's value text on the menu's screen: the Challenge screen's, copied once a build of the screen (placed by that screen's own first row)
void add_value(ps2::Cpu &c, std::uint32_t screen, const Menu &m, int menu) {
    const auto find = [](std::uint32_t scr, std::uint32_t hash) -> std::uint32_t {
        const std::uint32_t head = scr + 0x20;
        for (std::uint32_t o = guest::rd<std::uint32_t>(head), n = 0; o && o != head && n < 512; o = guest::rd<std::uint32_t>(o), ++n)
            if (guest::rd<std::uint32_t>(o + 0x08) == hash) return o;
        return 0;
    };
    g_value[menu] = find(screen, kValueName + static_cast<std::uint32_t>(menu)) != 0;
    if (g_value[menu]) return;
    const std::uint32_t from = find_screen(c, kChallengeScreen), mine = find(screen, kItem1);
    const std::uint32_t count = from ? find(from, kCountText) : 0, label = from ? find(from, kItem1) : 0;
    if (!count || !label || !mine) {
        std::fprintf(stderr, "[lan] the menu %08X: the Challenge screen's count was not found (screen %08X, count %08X, its row %08X): the Players row without a value\n", m.hash, from, count, label);
        return;
    }
    g_players_label = guest::rd<std::uint32_t>(label + 0x60);
    copy_object(screen, count, 0xE0, m.at + 0x320u, "LAN_PLAYERS", kValueName + static_cast<std::uint32_t>(menu), guest::rd<std::uint32_t>(mine + 0x0C),
                guest::rd<float>(mine + 0x34) - guest::rd<float>(label + 0x34));
    ps2::st32(m.at + 0x320u + 0x54, std::min<std::uint32_t>(guest::rd<std::uint32_t>(count + 0x54), 0xE0u - 0x64u));  // MaxChars: our room
    ps2::st8(m.at + 0x320u + 0x29, 0);
    g_value[menu] = true;
    std::fprintf(stderr, "[lan] the menu %08X: the Players row's value copied from the Challenge screen (its name's language id %u, at %.0f %.0f)\n", m.hash, g_players_label,
                 static_cast<double>(guest::rd<float>(m.at + 0x320u + 0x30)), static_cast<double>(guest::rd<float>(m.at + 0x320u + 0x34)));
}
bool shown(std::uint32_t scr) {
    for (std::uint32_t i = 0; i < 8; ++i)
        if (ps2::ld32(game::TheFlailerRenderManager + 0xE8u + 4u * i) == scr) return true;
    return false;
}

// ---- the session ----
constexpr std::uint16_t kPort = 47800, kRacePort = 47801;
constexpr char kGroup[] = "239.255.47.80";  // the lobby's multicast group (this network only: one hop)
// (2026-12-23: "NFL2", was "NFLB" - the message grew by a device's players 2 .. 4; a game of the older kind is not heard and hears none of these,
// and receive() takes a message of this size only)
constexpr std::uint32_t kMagic = 0x324C464Eu;  // "NFL2"
// (the lead, 2026-12-21: up to 16 devices, 16 players at most, up to 4 on a device; the race itself holds kRacePlayersNow until the game side grows)
constexpr int kAiMax = 15;  // Options::ai: "Max" (this and more: every place of the 16 the players leave - make_race)
std::string ai_words(int ai) { return ai <= 0 ? "None" : ai >= kAiMax ? "Max" : std::to_string(ai); }
constexpr int kMaxMachines = 16, kMaxRacePlayers = 16, kRacePlayersNow = 16;  // (the step-locked race: four at most - begin_race)
#pragma pack(push, 1)
struct Msg {
    std::uint32_t magic, session, uid;
    std::uint8_t host, phase, ready, in_race;
    std::uint8_t local;  // players on this device (1 - 4: its pads; the session's players are the machines' in the list's order)
    std::int16_t car, vote;
    char name[16];
    // the host's
    std::uint8_t mode, direction, laps, ai, traffic, cops, track_select, max_players, count;
    std::int8_t car_class;
    std::int16_t track;
    std::uint32_t seed, race_no;
    std::uint32_t members[kMaxMachines];
    std::int16_t cars[kMaxMachines];
    std::uint16_t vote_left;  // tenths of a second
    std::uint8_t settings[0x30];  // this player's own settings (the front end's cPlayerSettings: transmission, driving style, name ..)
    // This machine's main address (main_address: the one its system sends to the network from). A machine with two connections to one network -
    // the lead's PC, cable and Wi-Fi, 2026-12-22 - is heard from both; the race then went to its weak Wi-Fi one: 150 - 300 ms there and back.
    std::uint32_t address;
    // This device's players 2 .. 4 (split screen on it, `local` of them in all; 2026-12-23): each one's car (packed as `car`), its own settings (as
    // `settings`: its transmission, its driving style) and its name. The first player's are `car`, `settings`, `name`.
    std::int16_t more_cars[3];
    std::uint8_t more_settings[3][0x30];
    char more_names[3][16];  // PLUG IN (names of a device's players 2 .. 4): empty = none given, shown as the first player's name + " B" / " C" / " D" (local_name)
};
// the race, from the host to all once it starts (and while it runs): everything every machine must hold the same
struct RaceMsg {
    std::uint32_t magic, session, race_no, seed;
    std::uint32_t count;
    std::uint32_t members[kMaxRacePlayers];  // (a machine's players one after the other: the same uid)
    std::int16_t cars[kMaxRacePlayers];
    char names[kMaxRacePlayers][20];
    std::uint8_t settings[kMaxRacePlayers][0x30];
    std::uint8_t rp[0x310];  // the host's TheRaceParameters
};
#pragma pack(pop)
constexpr std::uint32_t kMagicRace = 0x524C464Eu;  // "NFLR"
enum Phase : std::uint8_t { kLobby = 0, kVote = 1, kStart = 2 };
// Fred (FrontendDatabase): GameType, NumPlayerCars, FrontendPlayers[2] (FrontendPlayerInfo 0x6D0: mPlayerSettings +0x644, RideInfoByGameMode[11] +0x674)
constexpr std::uint32_t kFredGameType = 0x1072Cu, kFredNumPlayerCars = 0x10734u, kFrontendPlayers = 0x10738u, kFrontendPlayerSize = 0x6D0u, kPlayerSettings = 0x644u, kRideByMode = 0x674u;

struct Link {  // one of this machine's network connections
    in_addr own{}, broadcast{};
};
struct Peer {
    Msg m{};
    in_addr from{};
    bool main_heard = false;  // heard from the address it names as its main one
    Clock::time_point heard{};
};
struct Options {
    int mode = 0;  // 0 Hot Pursuit, 1 World Racing
    int track = 0, direction = 0, laps = 2, ai = 0, traffic = 0, cops = 0, track_select = 0, car_class = -1, max_players = 4;
};
enum class Screen { off, root, host_options, join, lobby, vote, starting, message };

struct State {
    Screen screen = Screen::off;
    int lit = 0;
    std::uint16_t last_buttons = 0xFFFF;
    bool captured = false, releasing = false;
    int fd = -1;
    std::uint32_t uid = 0, session = 0;
    bool host = false;
    std::string name = "Player1", message;
    Options opt;
    std::vector<Peer> peers;  // everyone heard (other machines), newest state each
    std::vector<Link> links;   // this machine's connections (refresh_links)
    std::vector<in_addr> asked;  // NFS_LAN_PEER's addresses
    int car = 0;              // index into cars()
    int local = 1;            // players on this device, split screen on it (the LAN Play page's count, as the Challenge menu's; NFS_LAN_LOCAL=<1..4>: tests)
    int more_car[3] = {-1, -1, -1};  // its players 2 .. 4's cars from the game's car select, packed as my_car's (-1: none picked - the first player's)
    std::string more_name[3];  // PLUG IN (names of this device's players 2 .. 4): empty = none (local_name); sent as Msg::more_names
    int vote = 0;             // index into tracks()
    bool ready = false;
    Phase phase = kLobby;
    std::uint32_t seed = 0, race_no = 0;
    int final_track = 0;
    Clock::time_point sent{}, vote_end{}, start_at{};
    bool start_set = false;
    std::vector<std::uint32_t> order;  // the host's: the players' uids in order (itself first)
    std::string auto_mode;
    int auto_players = 2;
    bool rejoined = false;
    std::uint64_t frames = 0;
    std::string logged;
    // the race in the running game (begin_race)
    std::uint8_t rp[0x310] = {};  // the host's race as its game's screens made it (host_race)
    bool rp_set = false;
    RaceMsg race{};               // the race to start / under way (the host's: made at the start; a guest's: heard)
    bool race_made = false, in_race = false, start_pending = false, started = false;
    std::uint32_t raced_no = 0;   // the host's race number this machine has started (not started twice)
    std::uint32_t start_ra = 0;
    std::uint8_t kept[2][0x38] = {};  // this machine's own players' settings and cars in the front end, put back after the race
    bool pause_open = false, leave_now = false;  // the game's Pause Menu is up for this machine's player (pause_jump); its Quit was confirmed
    std::uint16_t pause_last = 0xFFFF;
    // a guest's way in through the game's own screens (the lead 2026-12-21: "greeted with the track select screen where they will select track to vote
    // for ... then they will select the car and then they will arrive on the current screen"): 0 none, 1 at Select Track (the vote), 2 at Select Car,
    // 3 back on the lobby's screen, the car picked still to be read
    int flow = 0;
    bool top = false;  // the lobby's screen is the one a guest came to through the game's Select Car (Back: to that car select, still in the session)
    const char *goto_screen = nullptr;  // the screen lobby_jump opens next
    bool goto_push = true;  // (with the screen it leaves kept under it: Back comes back to it)
    int to_screen = 0;  // back from a race: game loops until the lobby's own screen is opened over the front end's first one (lobby_jump)
    bool kept_set = false, leaving = false;  // leaving: this player left the race (the pause panel's Leave): not back to the lobby
    Clock::time_point host_seen{};
};
State g;

struct Track {
    int number;
    std::string name;
};
const std::vector<Track> &tracks() {
    static std::vector<Track> list;
    static std::uint32_t made_for = 0;
    const std::uint32_t table = ps2::ld32(game::TrackInfoTable);
    if (table && table != made_for) {
        made_for = table, list.clear();
        const std::int32_t highest = static_cast<std::int32_t>(ps2::ld32(game::HighestTrackNumber));
        for (std::int32_t i = 0; i < std::min(highest + 1, 200); ++i) {
            const std::uint32_t e = table + static_cast<std::uint32_t>(i) * game::TrackInfo_Size;
            if (!ps2::ld8(e + 0x40u)) continue;  // IsValid
            Track t;
            t.number = static_cast<std::int8_t>(ps2::ld8(e + 0x41u));
            for (std::uint32_t k = 0; k < 31; ++k) {
                const char ch = static_cast<char>(ps2::ld8(e + k));
                if (!ch) break;
                t.name += ch;
            }
            if (t.number > 0 && !t.name.empty()) list.push_back(t);
        }
    }
    return list;
}
int track_index(int number) {
    const auto &t = tracks();
    for (std::size_t i = 0; i < t.size(); ++i)
        if (t[i].number == number) return static_cast<int>(i);
    return 0;
}
std::string track_name(int number) {
    for (const Track &t : tracks())
        if (t.number == number) return t.name;
    return "Track " + std::to_string(number);
}

// the cars this lobby allows (the host's class), each with its name
std::vector<native::new_cars::LanCar> cars_of(int cls) {
    static native::new_cars::LanCar all[200];
    const int n = native::new_cars::lan_cars(all, 200);
    std::vector<native::new_cars::LanCar> out;
    for (int i = 0; i < n; ++i)
        if (cls < 0 || all[i].cls == cls) out.push_back(all[i]);
    return out;
}
std::string car_name(int type) {
    static native::new_cars::LanCar all[200];
    const int n = native::new_cars::lan_cars(all, 200);
    for (int i = 0; i < n; ++i)
        if (all[i].type == type) return all[i].name;
    return "Car " + std::to_string(type);
}

// This machine's network connections (not its loopback), read again every 5 s: each one's own address and broadcast address; the lobby's group is
// joined on each.
void refresh_links() {
    static Clock::time_point last{};
    if (g.fd < 0 || (last != Clock::time_point{} && Clock::now() - last < std::chrono::seconds(5))) return;
    last = Clock::now();
    std::vector<Link> now;
    for (const ps2::sock::Link &l : ps2::sock::links()) now.push_back(Link{l.own, l.broadcast});
    for (const Link &l : now) {
        bool had = false;
        for (const Link &o : g.links) had |= o.own.s_addr == l.own.s_addr;
        if (had) continue;
        ip_mreq r{};
        inet_pton(AF_INET, kGroup, &r.imr_multiaddr);
        r.imr_interface = l.own;
        const bool joined = ps2::sock::option(g.fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &r, sizeof r) == 0;
        char ip[INET_ADDRSTRLEN] = "";
        inet_ntop(AF_INET, &l.own, ip, sizeof ip);
        std::fprintf(stderr, "[lan] a network connection: %s (the group %s)\n", ip, joined ? "joined" : std::strerror(errno));
    }
    g.links = std::move(now);
}

// The address this machine's system sends to the network from (its first choice among its connections: the cable before the Wi-Fi on the lead's PC),
// asked for with a socket pointed at the general call (nothing is sent); read again every 5 s. 0: not known.
std::uint32_t main_address() {
    static Clock::time_point last{};
    static std::uint32_t known = 0;
    if (last != Clock::time_point{} && Clock::now() - last < std::chrono::seconds(5)) return known;
    last = Clock::now(), known = 0;
    const int fd = ps2::sock::open_udp();
    if (fd < 0) return 0;
    ps2::sock::option(fd, SOL_SOCKET, SO_BROADCAST, 1);
    sockaddr_in a{}, own{};
    a.sin_family = AF_INET, a.sin_port = htons(kPort);
    inet_pton(AF_INET, "255.255.255.255", &a.sin_addr);
    if (ps2::sock::connect_to(fd, a) == 0 && ps2::sock::own_name(fd, &own) &&
        (ntohl(own.sin_addr.s_addr) >> 24) != 127)
        known = own.sin_addr.s_addr;
    ps2::sock::shut(fd);
    static std::uint32_t said = 1;
    if (said != known) {
        said = known;
        char ip[INET_ADDRSTRLEN] = "";
        inet_ntop(AF_INET, &own.sin_addr, ip, sizeof ip);
        std::fprintf(stderr, "[lan] this machine's main address: %s\n", known ? ip : "not known");
    }
    return known;
}

bool open_socket() {
    if (g.fd >= 0) return true;
    g.fd = ps2::sock::open_udp();
    if (g.fd < 0) return false;
    ps2::sock::option(g.fd, SOL_SOCKET, SO_REUSEADDR, 1);
#ifdef SO_REUSEPORT
    ps2::sock::option(g.fd, SOL_SOCKET, SO_REUSEPORT, 1);  // (two games on one machine both hear the calls; Windows: SO_REUSEADDR alone does it)
#endif
    ps2::sock::option(g.fd, SOL_SOCKET, SO_BROADCAST, 1);
    sockaddr_in a{};
    a.sin_family = AF_INET, a.sin_port = htons(kPort), a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (ps2::sock::bind_to(g.fd, a) != 0) {
        std::fprintf(stderr, "[lan] the lobby's port %d cannot be opened\n", kPort);
        ps2::sock::shut(g.fd), g.fd = -1;
        return false;
    }
    g.links.clear(), g.asked.clear();
    if (const char *e = std::getenv("NFS_LAN_PEER")) {  // (addresses to tell directly, where no call gets through)
        std::string w;
        for (const char *c = e;; ++c) {
            if (*c && *c != ',' && *c != ' ') { w += *c; continue; }
            in_addr to{};
            if (!w.empty() && inet_pton(AF_INET, w.c_str(), &to) == 1) g.asked.push_back(to);
            w.clear();
            if (!*c) break;
        }
    }
    const unsigned char hops = 1;
    ps2::sock::option(g.fd, IPPROTO_IP, IP_MULTICAST_TTL, &hops, sizeof hops);
    if (!g.uid) {
        std::random_device rd;
        g.uid = (static_cast<std::uint32_t>(rd()) << 1) | 1u;
    }
    return true;
}
void close_socket() {
    if (g.fd >= 0) ps2::sock::shut(g.fd);
    g.fd = -1, g.peers.clear();
}

Peer *peer(std::uint32_t uid) {
    for (Peer &p : g.peers)
        if (p.m.uid == uid) return &p;
    return nullptr;
}
bool fresh(const Peer &p) { return Clock::now() - p.heard < std::chrono::seconds(3); }
const Peer *host_peer() {
    for (const Peer &p : g.peers)
        if (p.m.host && p.m.session == g.session && fresh(p)) return &p;
    return nullptr;
}

// how many players a device brings
int locals_of(std::uint32_t uid) {
    if (uid == g.uid) return g.local;
    const Peer *p = peer(uid);
    return p ? std::clamp<int>(p->m.local, 1, 4) : 1;
}
// the devices in order: the host's list (its own on the host)
std::vector<std::uint32_t> members() {
    if (g.host) return g.order;
    std::vector<std::uint32_t> out;
    if (const Peer *h = host_peer())
        for (int i = 0; i < std::min<int>(h->m.count, kMaxMachines); ++i) out.push_back(h->m.members[i]);
    return out;
}
int my_place() {
    const auto m = members();
    for (std::size_t i = 0; i < m.size(); ++i)
        if (m[i] == g.uid) return static_cast<int>(i);
    return -1;
}
Options options_now() {
    if (g.host) return g.opt;
    Options o = g.opt;
    if (const Peer *h = host_peer()) {
        o.mode = h->m.mode, o.track = h->m.track, o.direction = h->m.direction, o.laps = h->m.laps, o.ai = h->m.ai, o.traffic = h->m.traffic, o.cops = h->m.cops;
        o.track_select = h->m.track_select, o.car_class = h->m.car_class, o.max_players = h->m.max_players;
    }
    return o;
}
// the car this machine's player picked in the game's car select (Fred's ride for a single race; one of our cars is kept there as its model car and a skin)
int my_ride_type() {
    const std::uint32_t ride = game::Fred + kFrontendPlayers + kRideByMode + 3u * 8u;
    return native::new_cars::lan_ride_type(static_cast<std::int32_t>(ps2::ld32(ride)), ps2::ld8(ride + 5u));
}
// A player's car goes to the others with its colour (the lead, 2026-12-22: "my blue NSX on PC doesnt show up blue on the mac" - every other
// player's car was made in its type's first skin): type in the low 10 bits, the skin above them (0: the type's first). One of our cars: the paint
// chosen in the car select; one of the game's: the skin of the car select's ride, when that is this car.
inline int car_type_of(int packed) { return packed & 0x3FF; }
inline int car_skin_of(int packed) { return (packed >> 10) & 0x1F; }
int my_car_type();
int my_car() {
    const int type = my_car_type();
    int skin = native::new_cars::lan_skin(type);
    if (skin < 0) {
        const std::uint32_t ride = game::Fred + kFrontendPlayers + kRideByMode + 3u * 8u;
        skin = static_cast<std::int32_t>(ps2::ld32(ride)) == type ? ps2::ld8(ride + 5u) : 0;
    }
    return (type & 0x3FF) | ((skin > 0 && skin < 32 ? skin : 0) << 10);
}
int my_car_type() {
    const auto list = cars_of(options_now().car_class);
    if (list.empty()) return 0;
    g.car = std::clamp(g.car, 0, static_cast<int>(list.size()) - 1);
    return list[static_cast<std::size_t>(g.car)].type;
}
// ---- a device's players (split screen on it: the lead, 2026-12-22 - "yes on this device, means split screen so the car select will show the
// appropriate amount of cars to select") ----
// how many a device may bring: four with the moved player tables (players.hpp: the 4-way car select, players 3 / 4 in a race), else the game's two
int max_local() { return native::players::moved() ? 4 : 2; }
// player j's (0 ..) FrontendPlayerInfo on this device: Fred's two, then frontend4.cpp's for players 3 / 4 (0: not made yet)
std::uint32_t local_info(int j) {
    return j < 2 ? game::Fred + kFrontendPlayers + static_cast<std::uint32_t>(std::max(j, 0)) * kFrontendPlayerSize : native::frontend4::player_info(j - 2);
}
// this device's player j's car, packed as my_car's (players 2 .. 4: read_local_cars; none picked: the first player's)
int my_car(int j) { return j > 0 && j < 4 && g.more_car[j - 1] >= 0 ? g.more_car[j - 1] : my_car(); }
// player j of device `uid`: its car
int car_of(std::uint32_t uid, int j) {
    if (uid == g.uid) return my_car(j);
    const Peer *p = peer(uid);
    if (!p) return 0;
    return std::max<int>(0, j > 0 && j < 4 && p->m.more_cars[j - 1] >= 0 ? p->m.more_cars[j - 1] : p->m.car);
}
// players 2 .. 4's cars as the game's car select left them (its two-player select, frontend4.cpp's 4-way one: each player's
// FrontendPlayerInfo::RideInfoByGameMode[single race]); one of our cars is kept there as its model car and a skin, its paint is new_cars' (one
// paint a car type on a device: two players in the same new car show the same paint)
void read_local_cars() {
    for (int j = 1; j < 4; ++j) {
        g.more_car[j - 1] = -1;
        const std::uint32_t info = j < g.local ? local_info(j) : 0u;
        if (!info) continue;
        const std::uint32_t ride = info + kRideByMode + 3u * 8u;
        const int type = native::new_cars::lan_ride_type(static_cast<std::int32_t>(ps2::ld32(ride)), ps2::ld8(ride + 5u));
        int skin = native::new_cars::lan_skin(type);
        if (skin < 0) skin = ps2::ld8(ride + 5u);
        g.more_car[j - 1] = (type & 0x3FF) | ((skin > 0 && skin < 32 ? skin : 0) << 10);
        std::fprintf(stderr, "[lan] player %d of this device: car type %d, skin %d (from the game's car select)\n", j + 1, type, skin);
    }
}
// this device's player j's settings (cPlayerSettings, 0x30; in a race the front end holds the session's: the kept ones)
void local_settings(int j, std::uint8_t *out) {
    const std::uint32_t info = local_info(j), first = game::Fred + kFrontendPlayers + kPlayerSettings;
    for (std::uint32_t b = 0; b < 0x30u; ++b)
        out[b] = j >= 0 && j < 2 && g.kept_set ? g.kept[j][b] : info ? ps2::ld8(info + kPlayerSettings + b) : g.kept_set ? g.kept[0][b] : ps2::ld8(first + b);
}
// the front end's screens for n players of this device, the game's own way: Fred.NumPlayerCars 2 = its two-player car select ("Select Car2P"),
// three / four through players::wanted_players (frontend4.cpp's 4-way select); taken back when LAN play is left (frame)
bool g_front_set = false;
void front_end_players(int n) {
    ps2::st32(game::Fred + kFredNumPlayerCars, n >= 2 ? 2u : 1u);
    native::players::set_lan_players(n);  // (1 / 2: none of an earlier Three / Four Players choice of the Challenge screen)
    g_front_set = true;
}
// a player's name as the lobby shows it: two the same are told apart by their place ("Player1 (1)", "Player1 (2)": the lead 2026-12-21)
std::string shown_name(std::uint32_t uid, const std::vector<std::uint32_t> &m) {
    const auto raw = [&](std::uint32_t u) -> std::string {
        if (u == g.uid) return g.name;
        if (const Peer *p = peer(u)) return std::string(p->m.name, strnlen(p->m.name, sizeof p->m.name));
        return "?";
    };
    const std::string mine = raw(uid);
    int same = 0, place = 0;
    for (std::size_t i = 0; i < m.size(); ++i) {
        if (raw(m[i]) == mine) ++same;
        if (m[i] == uid) place = static_cast<int>(i) + 1;
    }
    return same > 1 ? mine + " (" + std::to_string(place) + ")" : mine;
}
std::string g_more_names[3];  // (the names agent's) this machine's players 2 .. 4 by name: native::players::name_of (the Player Names screen)
void read_more_names() {
    if (!g_more_names[0].empty() && (g.kept_set || g.rejoined)) return;  // (in and after a race the profile may be the session's: the names from before it)
    for (int j = 0; j < 3; ++j) g_more_names[j] = native::players::name_of(j + 1);
}
// PLUG IN (names of a device's players 2 .. 4): player j (0 ..) of device `uid` as the lobby and the race show it - its own name when one was
// given (g.more_name here, Msg::more_names from the others), else the device's first player's with " B" / " C" / " D"
std::string local_name(std::uint32_t uid, int j, const std::vector<std::uint32_t> &m) {
    const std::string first = shown_name(uid, m);
    if (j <= 0 || j > 3) return first;
    std::string own;
    if (uid == g.uid) read_more_names(), own = !g_more_names[j - 1].empty() ? g_more_names[j - 1] : g.more_name[j - 1];
    else if (const Peer *p = peer(uid)) own = std::string(p->m.more_names[j - 1], strnlen(p->m.more_names[j - 1], sizeof p->m.more_names[j - 1]));
    return !own.empty() ? own : first + (j == 1 ? " B" : j == 2 ? " C" : " D");
}

void send_state() {
    if (g.fd < 0) return;
    Msg m{};
    m.magic = kMagic, m.session = g.session, m.uid = g.uid, m.host = g.host ? 1 : 0, m.phase = g.phase, m.ready = g.ready ? 1 : 0;
    m.car = static_cast<std::int16_t>(my_car());
    const auto &t = tracks();
    m.vote = static_cast<std::int16_t>(t.empty() ? 0 : t[static_cast<std::size_t>(std::clamp(g.vote, 0, static_cast<int>(t.size()) - 1))].number);
    std::snprintf(m.name, sizeof m.name, "%s", g.name.c_str());
    m.in_race = g.in_race ? 1 : 0;
    m.local = static_cast<std::uint8_t>(g.local);
    m.address = main_address();
    read_more_names();
    for (int j = 0; j < 3; ++j) std::snprintf(m.more_names[j], sizeof m.more_names[j], "%s", g_more_names[j].c_str());
    {  // (this machine's own player's settings; in a race the front end holds the session's: the kept ones)
        const std::uint32_t mine = game::Fred + kFrontendPlayers + kPlayerSettings;
        for (std::uint32_t i = 0; i < sizeof m.settings; ++i) m.settings[i] = g.kept_set ? g.kept[0][i] : ps2::ld8(mine + i);
    }
    for (int k = 0; k < 3; ++k) {  // (this device's players 2 .. 4)
        m.more_cars[k] = static_cast<std::int16_t>(my_car(k + 1));
        local_settings(k + 1, m.more_settings[k]);
        if (!g.more_name[k].empty()) std::snprintf(m.more_names[k], sizeof m.more_names[k], "%s", g.more_name[k].c_str());  // (else: the Player Names screen's, above)
    }
    if (g.host) {
        m.mode = static_cast<std::uint8_t>(g.opt.mode), m.direction = static_cast<std::uint8_t>(g.opt.direction), m.laps = static_cast<std::uint8_t>(g.opt.laps);
        m.ai = static_cast<std::uint8_t>(g.opt.ai), m.traffic = static_cast<std::uint8_t>(g.opt.traffic), m.cops = static_cast<std::uint8_t>(g.opt.cops);
        m.track_select = static_cast<std::uint8_t>(g.opt.track_select), m.max_players = static_cast<std::uint8_t>(g.opt.max_players);
        m.car_class = static_cast<std::int8_t>(g.opt.car_class);
        m.track = static_cast<std::int16_t>(g.phase == kStart ? g.final_track : g.opt.track);
        m.seed = g.seed, m.race_no = g.race_no;
        m.count = static_cast<std::uint8_t>(g.order.size());
        for (std::size_t i = 0; i < g.order.size() && i < static_cast<std::size_t>(kMaxMachines); ++i) {
            m.members[i] = g.order[i];
            const Peer *p = peer(g.order[i]);
            m.cars[i] = g.order[i] == g.uid ? m.car : p ? p->m.car : 0;
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(g.vote_end - Clock::now()).count();
        m.vote_left = static_cast<std::uint16_t>(g.phase == kVote ? std::max<long long>(0, left / 100) : 0);
    }
    // To everyone who may listen (2026-12-22: the lead's MacBook on Wi-Fi heard nothing of this PC's 255.255.255.255, which leaves by ONE connection,
    // the default route's): the general call, each connection's own broadcast address and the group kGroup through it, every machine heard so far
    // by its own address, and NFS_LAN_PEER=<address>[,<address>] (a machine no call reaches). A message twice does no harm: each is the whole state.
    refresh_links();
    const auto send = [&](in_addr to, const char *what) {
        sockaddr_in a{};
        a.sin_family = AF_INET, a.sin_port = htons(kPort), a.sin_addr = to;
        const bool ok = ps2::sock::send_to(g.fd, &m, sizeof m, a) == static_cast<long>(sizeof m);
        if (ok && g.host && g.race_made) ps2::sock::send_to(g.fd, &g.race, sizeof g.race, a);
        static std::vector<std::uint32_t> said;  // (each address's first result, once)
        if (std::find(said.begin(), said.end(), to.s_addr) == said.end()) {
            said.push_back(to.s_addr);
            char ip[INET_ADDRSTRLEN] = "";
            inet_ntop(AF_INET, &to, ip, sizeof ip);
            std::fprintf(stderr, "[lan] the lobby's messages to %s (%s): %s\n", ip, what, ok ? "sent" : std::strerror(errno));
        }
        return ok;
    };
    in_addr all{}, group{}, loop{};
    inet_pton(AF_INET, "255.255.255.255", &all), inet_pton(AF_INET, kGroup, &group), inet_pton(AF_INET, "127.255.255.255", &loop);
    bool out = send(all, "everyone");
    for (const Link &l : g.links) {
        if (l.broadcast.s_addr && l.broadcast.s_addr != all.s_addr) out |= send(l.broadcast, "a connection's broadcast");
        if (ps2::sock::option(g.fd, IPPROTO_IP, IP_MULTICAST_IF, &l.own, sizeof l.own) == 0) out |= send(group, "the group");
    }
    send(loop, "this machine");
    for (const Peer &p : g.peers)
        if (fresh(p) && p.from.s_addr) send(p.from, "a machine heard");
    for (const in_addr &to : g.asked) send(to, "NFS_LAN_PEER");
    (void)out;
}

int g_rx[6] = {};  // (the link's counts, logged while a guest: calls, packets, race messages, another size, not ours / our own, taken)
void receive() {
    if (g.fd < 0) return;
    ++g_rx[0];
    for (int n = 0; n < 64; ++n) {
        Msg m{};
        static RaceMsg r;
        sockaddr_in from{};
        const long got = ps2::sock::receive(g.fd, &r, sizeof r, &from);
        if (got < 0) break;
        ++g_rx[1];
        if (got == static_cast<long>(sizeof r) && r.magic == kMagicRace) {
            ++g_rx[2];
            if (!g.host && r.session == g.session && !g.in_race) g.race = r, g.race_made = true;
            continue;
        }
        if (got != static_cast<long>(sizeof m)) { ++g_rx[3]; continue; }
        std::memcpy(&m, &r, sizeof m);
        if (m.magic != kMagic || m.uid == g.uid) { ++g_rx[4]; continue; }
        ++g_rx[5];
        Peer *p = peer(m.uid);
        if (!p) g.peers.emplace_back(), p = &g.peers.back();
        // (its address for the race: the one it names as its main one, once it was heard FROM that one - so it does reach here; till then any)
        if (m.address && from.sin_addr.s_addr == m.address) p->main_heard = true;
        if (!p->main_heard || from.sin_addr.s_addr == m.address || !m.address) p->from = from.sin_addr;
        p->m = m, p->heard = Clock::now();
    }
}

// the host's list: itself, then those of its session heard lately, in the order they came; no more than Players
void keep_order() {
    if (!g.host) return;
    if (g.order.empty() || g.order[0] != g.uid) g.order.assign(1, g.uid);
    if (g.phase != kLobby) return;  // (fixed once the vote or the start is on)
    for (std::size_t i = 1; i < g.order.size();) {
        const Peer *p = peer(g.order[i]);
        if (!p || !fresh(*p) || p->m.session != g.session) g.order.erase(g.order.begin() + static_cast<std::ptrdiff_t>(i));
        else ++i;
    }
    // (a device joins with all its players: there must be room for them)
    int players = 0;
    for (const std::uint32_t u : g.order) players += locals_of(u);
    for (const Peer &p : g.peers)
        if (!p.m.host && p.m.session == g.session && fresh(p) && players + std::clamp<int>(p.m.local, 1, 4) <= g.opt.max_players &&
            static_cast<int>(g.order.size()) < 4 && std::find(g.order.begin(), g.order.end(), p.m.uid) == g.order.end())
            g.order.push_back(p.m.uid), players += std::clamp<int>(p.m.local, 1, 4);
}

// ---- the race in the running game (the lead 2026-12-21: "Just make it work like the game dont invent stuff like booting the game again") ----
// Every machine sets the same race - the host's TheRaceParameters, the players' count, settings and cars, the seed - and runs the game's own race
// start, FrontendDatabase::StartRace, where the game runs it for its own screens (begin_race, start_jump). The players' pads go by the game's step
// from then on (ps2::lan_begin; joysticks.cpp lan_generate). The way back is the game's own: its end of race leaves to the front end, where the
// session ends and the lobby is open again (race_frame).

// the race the host starts: its game's own race (host_race kept it; a lobby opened without the screens - tests: the game's race as it stands with
// the lobby's choices) with the lobby's track, the players and their cars
void make_race(const std::vector<std::uint32_t> &m, const Options &o) {
    RaceMsg &r = g.race;
    r = {};
    r.magic = kMagicRace, r.session = g.session, r.race_no = g.race_no, r.seed = g.seed, r.count = 0;
    // the session's players: each device's, one after the other
    std::vector<std::pair<std::uint32_t, int>> players;  // (the device, which of its players)
    for (const std::uint32_t u : m)
        for (int j = 0; j < locals_of(u) && static_cast<int>(players.size()) < kRacePlayersNow; ++j) players.emplace_back(u, j);
    r.count = static_cast<std::uint32_t>(players.size());
    for (std::uint32_t i = 0; i < sizeof r.rp; ++i) r.rp[i] = g.rp_set ? g.rp[i] : ps2::ld8(game::TheRaceParameters + i);
    const auto put = [&](std::uint32_t at, std::uint32_t v) { std::memcpy(r.rp + at, &v, 4); };
    const auto putf = [&](std::uint32_t at, float v) { std::memcpy(r.rp + at, &v, 4); };
    put(0x00u, static_cast<std::uint32_t>(g.final_track)), put(0x0Cu, static_cast<std::uint32_t>(o.direction)), put(0x2Cu, static_cast<std::uint32_t>(o.laps));
    put(0x28u, 0u);  // Point2Point: the game's start sets it from the track
    put(0x30u, std::min<std::uint32_t>(r.count, 2u));  // NumPlayerCars (players 3 / 4: players.cpp, the race's last AI racers made human drivers)
    // (the lead, 2026-12-23: none, 1, 2, 3 or Max = 16 - the race's players, this device's split-screen players among them; until then 10 at most)
    const int room = std::max(0, kMaxRacePlayers - static_cast<int>(r.count));
    put(0x34u, static_cast<std::uint32_t>(o.ai >= kAiMax ? room : std::clamp(o.ai, 0, room)) + (r.count > 2u ? r.count - 2u : 0u));
    put(0x38u, 0u);  // OpponentSelect RANDOM (the lead, 2026-12-23: "opponent type will be random"; the host's setup has no Opponent Type row)
    if (!g.rp_set) {
        put(0x20u, 1u);  // RACE_TYPE_SINGLE_RACE
        putf(0x10u, o.traffic ? 1.0f : 0.0f), putf(0x14u, o.traffic ? 1.0f : 0.0f), put(0x25Cu, o.mode == 0 && o.cops ? 4u : 0u);
    }
    for (std::uint32_t i = 0; i < r.count; ++i) {
        const std::uint32_t u = players[i].first;
        const int j = players[i].second;
        const Peer *q = peer(u);
        r.members[i] = u;
        r.cars[i] = static_cast<std::int16_t>(car_of(u, j));  // (each player of a device its own car: Msg::more_cars)
        std::snprintf(r.names[i], sizeof r.names[i], "%s", local_name(u, j, m).c_str());
        if (u == g.uid) local_settings(j, r.settings[i]);
        else if (q) std::memcpy(r.settings[i], j > 0 && j < 4 ? q->m.more_settings[j - 1] : q->m.settings, 0x30);
    }
    g.race_made = true;
}

// into the race, on every machine alike
void begin_race() {
    const RaceMsg &r = g.race;
    int me = -1;
    for (std::uint32_t i = r.count; i-- > 0;)
        if (i < static_cast<std::uint32_t>(kMaxRacePlayers) && r.members[i] == g.uid) me = static_cast<int>(i);  // (this device's first player)
    if (me < 0 || g.in_race) return;
    // the race (not its table of drivers, +0x304 / +0x308: this machine's own, made anew by the start)
    for (std::uint32_t i = 0; i < sizeof r.rp; ++i)
        if (i < 0x304u || i >= 0x30Cu) ps2::st8(game::TheRaceParameters + i, r.rp[i]);
    ps2::st32(game::Fred + kFredGameType, 3u);  // FRED_CHALLENGE_GAME_SINGLE_RACE
    // a streamed race (lan_stream.cpp): this device's own one-player race, the other players' cars its AI racers - fed from their owners' devices
    // It is the LAN race (the lead, 2026-12-22) wherever it can do the race: one player a device and no AI opponents - the same answer on every
    // device, from the race's own data; else the step-locked race (lan_play.inc).
    // A device may bring two players (the game's split-screen race there, the others' cars its AI racers); three or four on one device: step-locked.
    bool two_at_most = true;
    int device[kMaxRacePlayers] = {};
    std::uint32_t locals = 0;
    for (std::uint32_t i = 0, run = 0; i < r.count && i < static_cast<std::uint32_t>(kMaxRacePlayers); ++i) {
        run = i && r.members[i] == r.members[i - 1] ? run + 1 : 1;
        device[i] = i ? device[i - 1] + (run == 1 ? 1 : 0) : 0;
        two_at_most = two_at_most && run <= 2;
        if (r.members[i] == g.uid) ++locals;
    }
    std::uint32_t opponents;
    std::memcpy(&opponents, r.rp + 0x34u, 4);
    opponents -= std::min(opponents, r.count > 2u ? r.count - 2u : 0u);  // (make_race counts players 3 .. as AI cars for the step-locked race)
    const std::uint32_t firsts = std::min(locals, 2u);  // (this device's players 3 / 4: AI racers made human drivers - players.cpp, lan_stream.cpp drivers)
    // (AI opponents in the streamed race: the host's game drives them, the others show them; ten at most, sixteen cars in all)
    // (the lead, 2026-12-23: "theres 16 slots in a race, if x players join then opponents will be 16 - x" - the ten is gone)
    opponents = std::min<std::uint32_t>(opponents, 16u - std::min(r.count, 16u));
    const bool streamed = native::lan_stream::wanted() || r.count > 4u;  // (more than four players: only the streamed race can)
    // their cars: random (the lead, 2026-12-23: "opponent type will be random") - each a car of the class of one of the players' cars (the
    // players taken in turn from the race's seed on), not a pursuit car, picked by the race's seed: the same on every device (a car is loaded
    // before the race's network is up). No such car in the list: that player's own car over again (as all were until then)
    std::int16_t cars[kMaxRacePlayers] = {};
    const auto listed = cars_of(-1);
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(kMaxRacePlayers); ++i) {
        if (i < r.count || !r.count) {
            cars[i] = i < r.count ? r.cars[i] : 0;
            continue;
        }
        const int base = car_type_of(r.cars[(r.seed + i) % r.count]);
        int cls = -2;
        for (const auto &c : listed)
            if (c.type == base) cls = c.cls;
        std::vector<int> pool;
        for (const auto &c : listed) {
            const std::string name = c.name;
            if (c.cls == cls && !(name.size() > 2 && name.compare(name.size() - 2, 2, "HP") == 0)) pool.push_back(c.type);
        }
        const std::uint32_t pick = ((r.seed ^ (i * 0x9E3779B9u)) * 0x85EBCA6Bu) >> 8;
        cars[i] = static_cast<std::int16_t>(pool.empty() ? base : pool[pick % pool.size()]);
    }
    std::fprintf(stderr, "[lan] the race's kind: %s (%u players%s, %u AI opponents; this device's players: %u)\n", streamed ? "streamed cars" : "step-locked", r.count,
                 two_at_most ? ", two a device at most" : ", three or four on a device", opponents, locals);
    ps2::st32(game::Fred + kFredNumPlayerCars, streamed ? firsts : std::min<std::uint32_t>(r.count, 2u));
    // no jump cameras and no zone cameras in a LAN race (the lead, 2026-12-22): they take the view (and slow the game's time) on one device only.
    // RaceParameters JumpCamsEnabled +0x44, ZoneCamsEnabled +0x48 (the beta's layout; the release's is the same up to here: AIDemoMode +0x18)
    ps2::st32(game::TheRaceParameters + 0x44u, 0u), ps2::st32(game::TheRaceParameters + 0x48u, 0u);
    if (streamed) ps2::st32(game::TheRaceParameters + 0x30u, firsts), ps2::st32(game::TheRaceParameters + 0x34u, r.count - firsts + opponents);  // NumPlayerCars, NumAICars (the other devices' players)
    // the players of the game's two places: their own settings and cars, the same on every machine (this machine's own are put back after the race)
    std::string types, names;
    for (std::uint32_t k = 0; k < 2; ++k) {
        const std::uint32_t fp = game::Fred + kFrontendPlayers + k * kFrontendPlayerSize, ride = fp + kRideByMode + 3u * 8u;
        for (std::uint32_t b = 0; b < 0x30u; ++b) g.kept[k][b] = ps2::ld8(fp + kPlayerSettings + b);
        for (std::uint32_t b = 0; b < 8u; ++b) g.kept[k][0x30u + b] = ps2::ld8(ride + b);
        const std::uint32_t who = streamed ? static_cast<std::uint32_t>(me) + k : k;  // (streamed: the game's players are this device's)
        if (who >= r.count || (streamed && k >= firsts)) continue;
        for (std::uint32_t b = 0; b < 0x30u; ++b) ps2::st8(fp + kPlayerSettings + b, r.settings[who][b]);
        const std::uint32_t type = static_cast<std::uint32_t>(car_type_of(std::max<int>(r.cars[who], 0))), skin = static_cast<std::uint32_t>(car_skin_of(std::max<int>(r.cars[who], 0)));
        ps2::st32(ride, type);
        ps2::st8(ride + 4u, 0), ps2::st8(ride + 5u, skin ? static_cast<std::uint8_t>(skin) : ps2::ld8(ps2::ld32(game::CarTypeInfoArray) + type * 0x560u + 0x554u));
    }
    g.kept_set = true;
    for (std::uint32_t i = 0; i < r.count; ++i) types += std::to_string(car_type_of(r.cars[i])) + ";", names += std::string(r.names[i], strnlen(r.names[i], sizeof r.names[i])) + "\n";
    if (!streamed) setenv("NFS_LAN_CARS", types.c_str(), 1);
    setenv("NFS_LAN_NAMES", names.c_str(), 1);  // (frontend4.cpp setup_cars_for_race, hud4.cpp lan_tags: read each race)
    native::players::set_lan_players(streamed ? (locals > 2u ? static_cast<int>(locals) : 0) : r.count > 2u ? static_cast<int>(r.count) : 0);
    // the session's list: the devices in order, each "address:port*its players" (runtime lan_play.inc)
    std::string list, plain;
    int machines = 0, mine = 0;
    for (std::uint32_t i = 0; i < r.count;) {
        std::uint32_t n = 1;
        while (i + n < r.count && r.members[i + n] == r.members[i]) ++n;
        char ip[INET_ADDRSTRLEN] = "127.0.0.1";
        if (r.members[i] != g.uid) {
            if (const Peer *p = peer(r.members[i])) inet_ntop(AF_INET, &p->from, ip, sizeof ip);
        } else mine = machines;
        list += ";" + std::string(ip) + ":" + std::to_string(kRacePort + machines) + (n > 1 ? "*" + std::to_string(n) : "");
        plain += ";" + std::string(ip) + ":" + std::to_string(kRacePort + machines);
        ++machines, i += n;
    }
    list = std::to_string(mine + 1) + list, plain = std::to_string(mine + 1) + plain;
    if (streamed ? !native::lan_stream::begin(plain.c_str(), cars, device, static_cast<int>(r.count), static_cast<int>(opponents), mine, r.seed) : !ps2::lan_begin(list.c_str())) {
        std::fprintf(stderr, "[lan] the race's connection cannot be opened (%s)\n", list.c_str());
        g.screen = Screen::message, g.message = "The race cannot be opened";
        return;
    }
    g.in_race = true, g.started = false, g.leaving = false, g.pause_open = false, g.leave_now = false, g.start_pending = true, g.raced_no = r.race_no, g.ready = false;
    std::fprintf(stderr, "[lan] into the race: %s, track %u, seed %X, player %d of %u, frame %llu\n", list.c_str(), ps2::ld32(game::TheRaceParameters), r.seed, me + 1, r.count,
                 static_cast<unsigned long long>(ps2::frame_count()));
}

// the race is over on this machine (the game is back in its front end, or this player left): the session ends, the front end's own players again
void end_race(bool lobby) {
    ps2::lan_end();
    native::lan_stream::end();
    if (g.kept_set)
        for (std::uint32_t k = 0; k < 2; ++k) {
            const std::uint32_t fp = game::Fred + kFrontendPlayers + k * kFrontendPlayerSize, ride = fp + kRideByMode + 3u * 8u;
            for (std::uint32_t b = 0; b < 0x30u; ++b) ps2::st8(fp + kPlayerSettings + b, g.kept[k][b]);
            for (std::uint32_t b = 0; b < 8u; ++b) ps2::st8(ride + b, g.kept[k][0x30u + b]);
        }
    g.pause_open = false, g.leave_now = false, g.top = false, g.flow = 0;
    g.kept_set = false, g.in_race = false, g.start_pending = false, g.race_made = false, g.ready = false, g.start_set = false;
    unsetenv("NFS_LAN_CARS"), unsetenv("NFS_LAN_NAMES");
    if (g.host) g.phase = kLobby;
    g.host_seen = Clock::now(), g.rejoined = true;  // (rejoined: a test's host does not start a second race by itself)
    // (as the Host / Join pick and this device's player count left it: the lobby's screen is the single race's setup, Back goes to the car select)
    if (lobby) front_end_players(g.local);
    else ps2::st32(game::Fred + kFredNumPlayerCars, 1u), native::players::set_lan_players(0), g_front_set = false;
    if (lobby) g.screen = Screen::lobby, g.lit = 0, g.to_screen = 90;
    else {
        close_socket();
        g.screen = Screen::off, g.host = false, g.session = 0, g.phase = kLobby;
    }
    std::fprintf(stderr, "[lan] out of the race: %s (frame %llu)\n", lobby ? "back to the lobby" : "left", static_cast<unsigned long long>(ps2::frame_count()));
}

// ---- the panel ----
bool g_on_screen = false;  // the game's own screen shows the lobby (lan_setup.cpp): the rows go there, the buttons come from there
std::uint16_t g_screen_events = 0;  // the buttons from the game's screen since the last frame (kLeft / kRight / kCross)
int g_screen_row = -1;  // the row they were pressed on
int g_gray_row = -1;  // the row of the game's screen that is there but not this player's to press (a joiner's Start Race), -1: none
std::uint32_t g_jump_ra = 0;  // take_jump_ra
std::uint32_t g_generate_ra = 0;  // take_generate_ra (pause_jump)
native::hud_label::Panel g_shown;
void say(native::hud_label::Panel p) {
    p.scale = 1.5f;
    if (g_on_screen) {  // the game's screen: its title's words
        p.title = p.title.rfind("VOTE", 0) == 0 ? "Vote" : p.title == "STARTING" ? "Starting" : p.title == "JOIN A GAME" ? "Join Game" : p.title == "LAN PLAY" ? "LAN Play" : "Lobby";
        g_shown = p;
    } else native::hud_label::set_panel(p);
    std::string all = p.title;
    for (std::size_t i = 0; i < p.rows.size(); ++i) all += " | " + p.rows[i] + (i < p.values.size() && !p.values[i].empty() ? ": " + p.values[i] : "") + (static_cast<int>(i) == p.lit ? " <" : "");
    if (all != g.logged) g.logged = all, std::fprintf(stderr, "[lan-menu] %s\n", all.c_str());  // (the panel in words: headless pictures do not carry it)
}

std::uint16_t g_game_sees = 0xFFFF;  // the buttons the game still gets (game_sees(): the headless test pad, which does not pass the window's capture)
void capture(bool on, std::uint16_t pass = 0) {
    if (on || g.captured) ps2::set_pad_capture(on, pass);
    g.captured = on, g_game_sees = on ? pass : 0xFFFF;
}

// this player's name: NFS_LAN_NAME, else the profile's (Fred.FrontendPlayers[0].mPlayerSettings.PlayerName: Fred +0x10738 +0x644 +0x14, 12 chars, both
// builds - frontend4.cpp), else Player1
void read_name() {
    if (const char *n = std::getenv("NFS_LAN_NAME"); n && *n) return;
    if (g.rejoined) return;  // (the race ran on an empty card: the name kept from before it)
    std::string name;
    for (std::uint32_t i = 0; i < 12; ++i) {
        const char ch = static_cast<char>(ps2::ld8(game::Fred + 0x10738u + 0x644u + 0x14u + i));
        if (!ch) break;
        if (ch < 0x20 || ch > 0x7E) return;
        name += ch;
    }
    if (!name.empty()) g.name = name;
}

void list_cars() {  // (once, to the log: the cars the lobby offers)
    static bool said = false;
    if (said) return;
    said = true;
    std::string all;
    for (const auto &c : cars_of(-1)) all += std::string(" ") + c.name + "=" + std::to_string(c.type) + "/" + std::to_string(c.cls);
    std::fprintf(stderr, "[lan] the lobby's cars (name=type/class):%s\n", all.c_str());
}

void open_lobby_as_host() {
    read_name();
    list_cars();
    if (!open_socket()) {
        g.screen = Screen::message, g.message = "The network cannot be opened";
        return;
    }
    std::random_device rd;
    g.host = true, g.session = static_cast<std::uint32_t>(rd()) | 1u, g.phase = kLobby, g.ready = false, g.order.assign(1, g.uid), g.start_set = false;
    g.screen = Screen::lobby, g.lit = 0;
}
void join(const Peer &h) {
    read_name();
    g.host = false, g.session = h.m.session, g.phase = kLobby, g.ready = false, g.start_set = false;
    g.screen = Screen::lobby, g.lit = 0;
    // on the game's screens: first its Select Track when the tracks are voted for, then its Select Car, then the lobby (host_race, screen_change)
    g.vote = std::max(0, track_index(h.m.track));  // (no vote made: the host's track)
    // (2026-12-23: the list of games is not kept under them - Back from the first of them leaves the session, to the LAN Play page: left_screens)
    // (this device's players: the game's two-player car select for two, the 4-way one for three / four - set when the car select opens; the
    // vote's Select Track is one player's)
    for (int &v : g.more_car) v = -1;
    if (g_on_screen && g.auto_mode.empty()) {
        g.flow = h.m.track_select == 1 ? 1 : 2, g.goto_screen = g.flow == 1 ? "Select Track" : g.local >= 2 ? "Select Car2P" : "Select Car", g.goto_push = false;
        front_end_players(g.flow == 1 ? 1 : g.local);
    }
}
// Back out of the game's Select Track / Select Car to a screen under them: out of the session (the host's: closed for all), as the lobby's own
// leave was before the car select lay under it. list: the screen come to is the list of games (a guest's: looking again)
void left_screens(bool list) {
    const bool was_host = g.host, was_in = g.session != 0;
    if (was_host || !list) close_socket();
    g.flow = 0, g.top = false, g.goto_screen = nullptr, g.goto_push = true, g.host = false, g.session = 0, g.ready = false, g.phase = kLobby, g.start_set = false, g.lit = 0;
    g.screen = list && !was_host && g.fd >= 0 ? Screen::join : Screen::off;
    if (was_host) g_hosting = true;  // (the screen under is the host's setup again)
    std::fprintf(stderr, "[lan] backed out of the game's screens: %s%s\n", !was_in ? "no session yet" : was_host ? "the host's session closed" : "out of the session",
                 g.screen == Screen::join ? ", the list of games" : "");
}
void close_all() {
    close_socket();
    g.screen = Screen::off, g.host = false, g.session = 0, g.ready = false, g.phase = kLobby, g.flow = 0, g.top = false, g.goto_screen = nullptr;
    g.releasing = true;  // (the game gets its pad back when the closing button is up: frame())
}

void step(int &v, int by, int lo, int hi) { v = v + by > hi ? lo : v + by < lo ? hi : v + by; }

constexpr std::uint16_t kUp = 1u << 4, kRight = 1u << 5, kDown = 1u << 6, kLeft = 1u << 7, kTriangle = 1u << 12, kCross = 1u << 14;

void lobby_tick(std::uint16_t pressed) {
    const auto m = members();
    const Options o = options_now();
    const bool in = my_place() >= 0;
    const Peer *h = g.host ? nullptr : host_peer();
    if (static int was = -1; !g.host && was != (h ? 1 : 0)) {  // the link to the host, when it changes: what this machine holds
        was = h ? 1 : 0;
        std::fprintf(stderr, "[lan] the host is %s: socket %d, session %08X, %d peers", h ? "heard" : "NOT heard", g.fd, g.session, static_cast<int>(g.peers.size()));
        for (const Peer &q : g.peers)
            std::fprintf(stderr, "; %08X host %d session %08X phase %d heard %.1f s ago", q.m.uid, q.m.host, q.m.session, q.m.phase,
                         std::chrono::duration<double>(Clock::now() - q.heard).count());
        std::fprintf(stderr, "\n");
    }
    native::hud_label::Panel p;
    // the start, heard from the host (or made by it)
    // (a guest back from a race before the host: the host's "start" is still that race's)
    const Phase phase = g.host ? g.phase : h && !(h->m.phase == kStart && h->m.race_no == g.raced_no) ? static_cast<Phase>(h->m.phase) : kLobby;
    static std::uint32_t host_session = 0;
    if (g.host || h || host_session != g.session) g.host_seen = Clock::now(), host_session = g.session;
    if (!g.host && !h && Clock::now() - g.host_seen > std::chrono::seconds(20)) {  // the host is gone (or left after the race)
        g.screen = Screen::message, g.message = "The host closed the game";
        close_socket();
        g.session = 0, g.ready = false;
        return;
    }
    if (phase == kVote) {
        const auto &t = tracks();
        // (the votes were made before, each player's on the game's Select Track screen: counted at once - the lead 2026-12-21)
        if (!t.empty()) {
            if (pressed & kLeft) step(g.vote, -1, 0, static_cast<int>(t.size()) - 1);
            if (pressed & kRight) step(g.vote, 1, 0, static_cast<int>(t.size()) - 1);
        }
        const long long left = g.host ? std::max<long long>(0, std::chrono::duration_cast<std::chrono::seconds>(g.vote_end - Clock::now()).count()) : h ? h->m.vote_left / 10 : 0;
        p.title = "VOTE FOR THE TRACK   " + std::to_string(left);
        const std::string vote_line = "Vote for the track: " + std::to_string(left) + " s.";
        p.rows.push_back("Your vote"), p.values.push_back(t.empty() ? "" : t[static_cast<std::size_t>(g.vote)].name);
        for (const std::uint32_t u : m) {
            if (u == g.uid) continue;
            const Peer *q = peer(u);
            p.rows.push_back(shown_name(u, m)), p.values.push_back(q ? track_name(q->m.vote) : "");
        }
        p.lit = 0, p.help = "Left / Right: your track", p.help2 = "Most votes win";
        if (g_on_screen) p.help = vote_line, p.help2 = "Left / Right: your track. Most votes win.";
        if (g.host && Clock::now() >= g.vote_end) {  // counted: most votes; a tie by the seed
            std::vector<std::pair<int, int>> count;  // track, votes
            const auto add = [&](int track) {
                for (auto &c : count)
                    if (c.first == track) return void(++c.second);
                count.emplace_back(track, 1);
            };
            for (const std::uint32_t u : m) {
                if (u == g.uid) add(t.empty() ? o.track : t[static_cast<std::size_t>(g.vote)].number);
                else if (const Peer *q = peer(u)) add(q->m.vote);
            }
            int most = 0;
            for (const auto &c : count) most = std::max(most, c.second);
            std::vector<int> best;
            for (const auto &c : count)
                if (c.second == most) best.push_back(c.first);
            std::sort(best.begin(), best.end());
            std::random_device rd;
            g.seed = static_cast<std::uint32_t>(rd()) | 1u;
            g.final_track = best.empty() ? o.track : best[g.seed % best.size()];
            g.phase = kStart, g.start_at = Clock::now() + std::chrono::milliseconds(1500), g.start_set = true, ++g.race_no;
            std::fprintf(stderr, "[lan] the vote: track %d (%d of %zu votes)\n", g.final_track, most, m.size());
        }
        say(p);
        return;
    }
    if (phase == kStart) {
        p.title = "STARTING", p.rows.push_back(track_name(g.host ? g.final_track : h ? h->m.track : 0)), p.values.push_back(""), p.lit = -1;
        say(p);
        if (g.host) {
            if (!g.race_made) make_race(m, o), send_state();
            if (g.start_set && Clock::now() >= g.start_at && !g.in_race) begin_race();
        } else if (h && in && g.race_made && g.race.race_no == h->m.race_no) {
            if (!g.start_set) g.start_set = true, g.start_at = Clock::now() + std::chrono::milliseconds(400);
            if (Clock::now() >= g.start_at && !g.in_race) begin_race();
        }
        return;
    }
    // the lobby: the players, then this player's rows
    p.title = std::string(o.mode == 0 ? "HOT PURSUIT" : "WORLD RACING") + " LOBBY";
    bool all_ready = m.size() >= 2;
    for (std::size_t i = 0; i < m.size(); ++i) {
        const std::uint32_t u = m[i];
        const Peer *q = peer(u);
        const bool ready = u == g.uid ? g.ready : q && q->m.ready;
        all_ready = all_ready && ready;
        // (the lead, 2026-12-22: on the game's screen the players are their cars - lan_lobby_cars; the rows are Ready and Start Race only)
        if (g_on_screen) continue;
        p.rows.push_back(std::to_string(i + 1) + "  " + shown_name(u, m) + (ready ? "  READY" : ""));
        p.values.push_back(car_name(u == g.uid ? my_car_type() : q ? car_type_of(q->m.car) : 0));
    }
    const int first = static_cast<int>(p.rows.size());
    const auto list = cars_of(o.car_class);
    // (on the game's screen no Car row: "for changing car you will need to go back")
    const int car_row = g_on_screen ? -1 : 0, ready_row = car_row + 1, start_row = ready_row + 1;
    if (!g_on_screen) p.rows.push_back("Car"), p.values.push_back(list.empty() ? "" : list[static_cast<std::size_t>(std::clamp(g.car, 0, static_cast<int>(list.size()) - 1))].name);
    p.rows.push_back("Ready"), p.values.push_back(g.ready ? "Yes" : "No");
    if (g.host && g_on_screen) p.rows.push_back("Start Race"), p.values.push_back(m.size() < 2 ? "Waiting" : all_ready ? "Go" : "Not Ready");
    // (the lead, 2026-12-23: "I think it is easier to grey it out?") a joiner has the row too, grayed the game's own way (lan_setup.cpp) and never taken
    else if (g_on_screen) p.rows.push_back("Start Race"), p.values.push_back(""), g_gray_row = first + start_row;
    else if (g.host) p.rows.push_back(all_ready ? "START" : "START (all must be ready)"), p.values.push_back("");
    const int rows = static_cast<int>(p.rows.size()) - first;
    if (g_on_screen) g.lit = g_screen_row - first;  // (the game's own highlight; a player's row: nothing to press)
    else {
        g.lit = std::clamp(g.lit, 0, rows - 1);
        if (pressed & kUp) step(g.lit, -1, 0, rows - 1);
        if (pressed & kDown) step(g.lit, 1, 0, rows - 1);
    }
    if (g.lit == car_row && !list.empty() && !g.ready) {
        if (pressed & kLeft) step(g.car, -1, 0, static_cast<int>(list.size()) - 1);
        if (pressed & kRight) step(g.car, 1, 0, static_cast<int>(list.size()) - 1);
    }
    if (g.lit == ready_row && (pressed & (kCross | kLeft | kRight))) g.ready = !g.ready;
    const bool auto_start = g.host && g.auto_mode == "host" && !g.rejoined && all_ready && static_cast<int>(m.size()) >= g.auto_players;
    if (g.host && all_ready && ((g.lit == start_row && (pressed & kCross)) || auto_start)) {
        if (o.track_select == 1) g.phase = kVote, g.vote_end = Clock::now();
        else {
            std::random_device rd;
            g.seed = static_cast<std::uint32_t>(rd()) | 1u, g.final_track = o.track;
            g.phase = kStart, g.start_at = Clock::now() + std::chrono::milliseconds(1500), g.start_set = true, ++g.race_no;
        }
    }
    p.lit = first + g.lit;
    p.help = track_name(o.track) + (o.track_select == 1 ? " (vote)" : "") + "   Laps " + std::to_string(o.laps) + "   Class " +
             (o.car_class < 0 ? "Any" : native::car_classes::kNames[std::clamp(o.car_class, 0, native::car_classes::kCount - 1)]);
    p.help2 = !g.host && !h ? "Looking for the host" : !in ? "The game is full" : g_on_screen ? "" : "Triangle: leave";  // (the lead, 2026-12-23: "it is understood already" - not on the game's screen)
    say(p);
}

void panel_tick(std::uint16_t pressed) {
    native::hud_label::Panel p;
    g_gray_row = -1;
    switch (g.screen) {
    case Screen::off: return;
    case Screen::root: return close_all();  // (the LAN Play page of the game's menu now: mode_select)
    case Screen::host_options: {
        const auto &t = tracks();
        int ti = track_index(g.opt.track);
        if (g.opt.track == 0 && !t.empty()) g.opt.track = t[0].number, ti = 0;
        const bool hp = g.opt.mode == 0;
        struct Row {
            const char *name;
            std::string value;
        };
        std::vector<Row> rows = {{"Track", t.empty() ? "" : t[static_cast<std::size_t>(ti)].name},
                                 {"Direction", g.opt.direction ? "Backward" : "Forward"},
                                 {"Laps", std::to_string(g.opt.laps)},
                                 {"Opponents", ai_words(g.opt.ai)},
                                 {"Traffic", g.opt.traffic ? "On" : "Off"}};
        if (hp) rows.push_back({"Cops", g.opt.cops ? "On" : "Off"});
        rows.push_back({"Track Select", g.opt.track_select ? "Vote" : "Host"});
        rows.push_back({"Car Class", g.opt.car_class < 0 ? "Any" : native::car_classes::kNames[g.opt.car_class]});
        rows.push_back({"Players", std::to_string(g.opt.max_players)});
        rows.push_back({"OPEN THE LOBBY", ""});
        const int n = static_cast<int>(rows.size());
        if (pressed & kUp) step(g.lit, -1, 0, n - 1);
        if (pressed & kDown) step(g.lit, 1, 0, n - 1);
        const int by = pressed & kLeft ? -1 : pressed & kRight ? 1 : 0;
        const std::string lit = rows[static_cast<std::size_t>(g.lit)].name;
        if (by) {
            if (lit == "Track" && !t.empty()) step(ti, by, 0, static_cast<int>(t.size()) - 1), g.opt.track = t[static_cast<std::size_t>(ti)].number;
            if (lit == "Direction") g.opt.direction ^= 1;
            if (lit == "Laps") step(g.opt.laps, by, 1, 9);
            if (lit == "Opponents") g.opt.ai = g.opt.ai >= kAiMax ? (by < 0 ? 3 : 0) : g.opt.ai <= 0 && by < 0 ? kAiMax : g.opt.ai >= 3 && by > 0 ? kAiMax : g.opt.ai + (by < 0 ? -1 : 1);
            if (lit == "Traffic") g.opt.traffic ^= 1;
            if (lit == "Cops") g.opt.cops ^= 1;
            if (lit == "Track Select") g.opt.track_select ^= 1;
            if (lit == "Car Class") step(g.opt.car_class, by, -1, native::car_classes::kCount - 1);
            if (lit == "Players") step(g.opt.max_players, by, 2, kMaxRacePlayers);
        }
        if (pressed & kTriangle) {
            return close_all();
            return;
        }
        if ((pressed & kCross) && g.lit == n - 1) return open_lobby_as_host();
        p.title = hp ? "HOST: HOT PURSUIT" : "HOST: WORLD RACING";
        for (const Row &r : rows) p.rows.push_back(r.name), p.values.push_back(r.value);
        p.lit = g.lit, p.help = "Left / Right: change", p.help2 = "Triangle: back";
        break;
    }
    case Screen::join: {
        std::vector<const Peer *> hosts;
        for (const Peer &q : g.peers)
            if (q.m.host && q.m.phase == kLobby && fresh(q)) hosts.push_back(&q);
        if (pressed & kTriangle) {
            close_socket();
            return close_all();
            return;
        }
        if (g_on_screen) {  // the game's screen: its own highlight; four rows
            g.lit = g_screen_row;
            if ((pressed & kCross) && g.lit >= 0 && g.lit < static_cast<int>(hosts.size())) return join(*hosts[static_cast<std::size_t>(g.lit)]);
            p.title = "JOIN A GAME";
            for (std::size_t i = 0; i < 4; ++i) {
                const Peer *q = i < hosts.size() ? hosts[i] : nullptr;
                p.rows.push_back(q ? std::string(q->m.name, strnlen(q->m.name, sizeof q->m.name)) + (q->m.mode == 0 ? "  Hot Pursuit" : "  World Racing") : i == 0 ? "Looking for games" : "");
                p.values.push_back(q ? std::to_string(q->m.count) + " / " + std::to_string(q->m.max_players) : "");
            }
            p.help = hosts.empty() ? "Looking for games on this network." : "Join a game on this network.";
            break;
        }
        if (!hosts.empty()) {
            g.lit = std::clamp(g.lit, 0, static_cast<int>(hosts.size()) - 1);
            if (pressed & kUp) step(g.lit, -1, 0, static_cast<int>(hosts.size()) - 1);
            if (pressed & kDown) step(g.lit, 1, 0, static_cast<int>(hosts.size()) - 1);
            if ((pressed & kCross) || g.auto_mode == "join") return join(*hosts[static_cast<std::size_t>(g.lit)]);
        }
        p.title = "JOIN A GAME";
        for (const Peer *q : hosts) {
            p.rows.push_back(std::string(q->m.name, strnlen(q->m.name, sizeof q->m.name)) + (q->m.mode == 0 ? "  Hot Pursuit" : "  World Racing"));
            p.values.push_back(std::to_string(q->m.count) + " / " + std::to_string(q->m.max_players));
        }
        if (hosts.empty()) p.rows.push_back("Looking for games on this network"), p.values.push_back("");
        p.lit = hosts.empty() ? -1 : g.lit, p.help = "Cross: join", p.help2 = "Triangle: back";
        break;
    }
    case Screen::lobby:
    case Screen::vote:
    case Screen::starting:
        if ((pressed & kTriangle) && (g.host ? g.phase == kLobby : true)) {
            const bool was_host = g.host;
            close_socket();
            g.host = false, g.session = 0, g.ready = false, g.phase = kLobby;
            return close_all();
            return;
        }
        if (g.auto_mode != "" && !g.rejoined) {
            if (const char *v = std::getenv("NFS_LAN_AUTO_CAR"); v && !g.ready) {  // (tests: this machine's car - its place in the list, or -<car type>)
                g.car = std::atoi(v);
                if (g.car < 0) {
                    const auto list = cars_of(options_now().car_class);
                    const int type = -g.car;
                    g.car = 0;
                    for (std::size_t i = 0; i < list.size(); ++i)
                        if (list[i].type == type) g.car = static_cast<int>(i);
                }
            }
            g.ready = true;
        }
        return lobby_tick(pressed);
    case Screen::message:
        if (pressed & (kCross | kTriangle)) return close_all();
        p.title = "LAN PLAY", p.rows = {g.message}, p.values = {""}, p.lit = -1, p.help = "Cross: close";
        break;
    }
    say(p);
}

// in a LAN race: the lobby kept told, the pause panel, and the way back when the game itself has left the race
void race_frame(ps2::Cpu &c) {
    static std::uint32_t last_state = ~0u, last_flow = ~0u;
    static int lit = 0;
    static std::uint16_t last = 0xFFFF;
    if (g.fd >= 0) {
        receive();
        // (the Join screen calls too, with no session yet: a host that hears it answers this machine by its own address - 2026-12-22, a network that
        // passes no broadcast: the Mac's game was found from the PC, the PC's never from the Mac)
        if ((g.session || g.screen == Screen::join) && Clock::now() - g.sent > std::chrono::milliseconds(200)) g.sent = Clock::now(), send_state();
    }
    const std::uint32_t rc = ps2::ld32(game::pRaceCoordinator), state = rc ? ps2::ld32(rc) : 0u, flow = ps2::ld32(game::CurrentGameFlowState);
    if (state != last_state || flow != last_flow) {
        std::fprintf(stderr, "[lan] the race's state %u -> %u, the game's flow %u -> %u (frame %llu)\n", last_state, state, last_flow, flow, static_cast<unsigned long long>(ps2::frame_count()));
        last_state = state, last_flow = flow;
    }
    if (flow != 3u) g.started = g.started || !g.start_pending;  // (the game has left its front end for the race)
    // the game is back in its front end by its own end of the race: the lobby
    if (g.started && flow == 3u) return end_race(!g.leaving);
    // NFS_LAN_TEST_LEAVE=<frame> (tests): this machine leaves the race at that frame of this run, as the pause panel's Leave
    static const unsigned long test_leave = [] { const char *v = std::getenv("NFS_LAN_TEST_LEAVE"); return v ? std::strtoul(v, nullptr, 10) : 0ul; }();
    static bool left = false;
    const auto leave = [&] {
        // the game's own way out of a race: the flow its Quit asks for (RC_QUIT_RACE: ChangeGameFlow(UNLOADING_TRACK_SPECIFIC, NONE))
        if (left || flow != 6u) return;
        left = true, g.leaving = true;
        ps2::lan_leave();
        ps2::lan_end();
        const ps2::Cpu saved = c;
        {
            ps2::NoUnwind hold;
            c.r[4].sd[0] = 7, c.r[5].sd[0] = 0;
            ps2::call(c, game::ChangeGameFlow, 32);
        }
        c = saved;
        std::fprintf(stderr, "[lan] this player leaves the race (frame %llu)\n", static_cast<unsigned long long>(ps2::frame_count()));
    };
    if (flow != 6u) left = false;
    // NFS_LAN_TEST_END=<frames> (tests): that long after the race began this machine's game leaves the race as the game's own end of race does
    // (the same flow, without this player leaving the session): the way back to the lobby
    static const unsigned long test_end = [] { const char *v = std::getenv("NFS_LAN_TEST_END"); return v ? std::strtoul(v, nullptr, 10) : 0ul; }();
    static unsigned long raced = 0;
    raced = state == 3u && flow == 6u ? raced + 1 : flow == 6u ? raced : 0;
    if (test_end && raced == test_end) {
        const ps2::Cpu saved = c;
        {
            ps2::NoUnwind hold;
            c.r[4].sd[0] = 7, c.r[5].sd[0] = 0;
            ps2::call(c, game::ChangeGameFlow, 32);
        }
        c = saved;
        std::fprintf(stderr, "[lan] test: the race ends here (frame %llu)\n", static_cast<unsigned long long>(ps2::frame_count()));
    }
    if (test_leave && ps2::frame_count() >= test_leave && ps2::frame_count() < test_leave + 60) leave();
    if (g.leave_now) g.leave_now = false, leave();  // (the Pause Menu's Quit, confirmed: request_unpause)
    const int me = ps2::lan_player();
    if (me >= 2 && ps2::lan_paused(me)) {  // (players 3 / 4: the game's menus know two ports - the panel still)
        const std::uint16_t now = static_cast<std::uint16_t>(ps2::host_buttons() | native::menu_live::held()), pressed = static_cast<std::uint16_t>(now & ~last);
        last = now;
        if (pressed & (kUp | kDown)) lit ^= 1;
        if (pressed & kCross) {
            if (lit == 0) ps2::lan_tap_start();
            else leave();
        }
        native::hud_label::Panel p;
        p.title = "PAUSED", p.rows = {"Resume", "Leave the race"}, p.values = {"", ""}, p.lit = lit;
        p.help = "The race goes on for the others", p.help2 = "Start: resume";
        native::hud_label::set_panel(p);
    } else lit = 0, last = 0xFFFF;
    // the game's Pause Menu while it is up here: Restart and Instant Replay are not for one player of a race that goes on (grayed)
    if (g.pause_open)
        if (const std::uint32_t menu = ps2::ld32(game::pPauseMenu), hash = menu ? ps2::ld32(menu + 4u) : 0u; hash) {
            const ps2::Cpu saved = c;
            for (const std::uint32_t item : {0x52E039F4u, 0x52E039F6u}) {
                ps2::NoUnwind hold;
                c.r[4].sd[0] = static_cast<std::int32_t>(item), c.r[5].sd[0] = 0, c.r[6].sd[0] = static_cast<std::int32_t>(hash);
                ps2::call(c, game::GrayMenuItem, 32);
            }
            c = saved;
        }
}

}  // namespace

void menu_ctor(ps2::Cpu &c) {
    if (!native::modern_mode::on() || ps2::lan_players() > 0) return;
    const std::uint32_t parent = c.r[5].w[0];
    if (!parent) return;
    const std::uint32_t hash = guest::rd<std::uint32_t>(parent + 0x14);
    for (const Menu &m : kMenus)
        if (m.hash == hash)
            if (const std::uint32_t screen = find_screen(c, hash)) add_row(screen, m), add_value(c, screen, m, static_cast<int>(&m - kMenus)), apply_page(screen, m, static_cast<int>(&m - kMenus));
}

void frame(ps2::Cpu &c) {
    if (!native::modern_mode::on()) return;
    ++g.frames;
    native::lan_lobby_cars::frame(c);
    if (g.in_race) return race_frame(c);
    if (ps2::lan_players() > 0) return;  // (a session started by hand, PS2_LAN: no lobby)
    if (panel_open()) native::new_cars::lan_names(c);  // (the cars' names as the game shows them, read once)
    static bool once = false;
    if (!once) {
        once = true;
        if (const char *n = std::getenv("NFS_LAN_NAME"); n && *n) g.name = std::string(n).substr(0, 12);
        if (const char *v = std::getenv("NFS_LAN_AUTO_CAR")) g.car = std::atoi(v);  // (tests: this player's car, its place in the lobby's list)
        // NFS_LAN_LOCAL=<1..4> (tests): the players on this device, where the LAN Play page's count starts
        if (const char *t = std::getenv("NFS_LAN_LOCAL")) g.local = std::clamp(std::atoi(t), 1, 4), g_local_set = true;
        if (const char *a = std::getenv("NFS_LAN_AUTO"); a && *a) {
            g.auto_mode = a;
            if (const std::size_t colon = g.auto_mode.find(':'); colon != std::string::npos) g.auto_players = std::atoi(g.auto_mode.c_str() + colon + 1), g.auto_mode.resize(colon);
        }
    }
    if (g.frames == 240) {
        if (g.auto_mode == "host") {
            if (const char *t = std::getenv("NFS_LAN_AUTO_TRACK")) g.opt.track = std::atoi(t);
            if (!g.opt.track) g.opt.track = 46;
            g.opt.laps = 1;
            if (const char *t = std::getenv("NFS_LAN_AUTO_MAX")) g.opt.max_players = std::clamp(std::atoi(t), 2, kMaxRacePlayers);  // (tests: more than the setup screen's 4 - e.g. 4 + 4)
            // NFS_LAN_AUTO_RACE="<AI racers>;<traffic 0-2>;<cops>" (tests: the host's other options)
            if (const char *r = std::getenv("NFS_LAN_AUTO_RACE")) std::sscanf(r, "%d;%d;%d", &g.opt.ai, &g.opt.traffic, &g.opt.cops);
            if (const char *v = std::getenv("NFS_LAN_AUTO_VOTE"); v && *v == '1') g.opt.track_select = 1;
            open_lobby_as_host();
        } else if (g.auto_mode == "join" && open_socket()) g.screen = Screen::join, g.lit = 0;
    }
    // NFS_LAN_TEST_CLASS=<0 E .. 6 A> (tests): the host's car class without stepping its row
    if (static const char *t = std::getenv("NFS_LAN_TEST_CLASS"); t && g_hosting) g.opt.car_class = std::clamp(std::atoi(t), 0, 6);
    // LAN play left (the menu again, the session closed): the front end's players its own again (front_end_players)
    if (g_front_set && !in_lan() && g.screen == Screen::off && !g.goto_screen) {
        g_front_set = false;
        native::players::set_lan_players(0);
        if (ps2::ld32(game::CurrentGameFlowState) == 3u) ps2::st32(game::Fred + kFredNumPlayerCars, 1u);  // (as the Host / Join pick left it)
    }
    if (in_lan() && native::modern_mode::debug_handling()) native::modern_mode::set_debug_handling(false);  // (ours alone, not the session's: the games would part)
    if (g.session && !g.host && g.frames % 120 == 0) {
        std::fprintf(stderr, "[lan] the link (2 s): socket %d, receive called %d, packets %d (race %d, another size %d, not ours / own %d, taken %d), flow %d, screen %d, frame %llu\n", g.fd, g_rx[0], g_rx[1],
                     g_rx[2], g_rx[3], g_rx[4], g_rx[5], g.flow, static_cast<int>(g.screen), static_cast<unsigned long long>(g.frames));
        for (int &v : g_rx) v = 0;
    }
    if (g.fd >= 0) {
        receive();
        keep_order();
        // (the Join screen calls too, with no session yet: a host that hears it answers this machine by its own address - 2026-12-22, a network that
        // passes no broadcast: the Mac's game was found from the PC, the PC's never from the Mac)
        if ((g.session || g.screen == Screen::join) && Clock::now() - g.sent > std::chrono::milliseconds(200)) g.sent = Clock::now(), send_state();
    }
    const std::uint16_t now = static_cast<std::uint16_t>(ps2::host_buttons() | native::menu_live::held()), pressed = static_cast<std::uint16_t>(now & ~g.last_buttons);
    g.last_buttons = now;
    if (g.flow == 3 && g_on_screen) {  // back on the lobby's screen from the game's car select: the car picked there (Fred's ride for a single race)
        g.flow = 0;
        const int type = my_ride_type();
        g.top = true;
        read_local_cars();
        const auto list = cars_of(options_now().car_class);
        bool found = false;
        for (std::size_t i = 0; i < list.size(); ++i)
            if (list[i].type == type) g.car = static_cast<int>(i), found = true;
        std::fprintf(stderr, "[lan] the car from the game's car select: type %d%s; the vote: %s\n", type, found ? "" : " (not in the host's class: the list's car kept)",
                     options_now().track_select == 1 && g.vote >= 0 && g.vote < static_cast<int>(tracks().size()) ? tracks()[static_cast<std::size_t>(g.vote)].name.c_str() : "none");
    }
    if (g.flow == 1 || g.flow == 2 || g.goto_screen) return capture(false);  // (the game's Select Track / Select Car are up: the buttons are theirs)
    if (g.screen != Screen::off && g_on_screen) {  // the lobby on the game's own screen: its buttons
        capture(false);
        const std::uint16_t events = g_screen_events;
        g_screen_events = 0;
        panel_tick(events);
        return;
    }
    if (g.screen != Screen::off) {
        capture(true);
        panel_tick(pressed);
        return;
    }
    if (g.releasing) {
        if (now) return capture(true);
        g.releasing = false;
    }
    // no panel: on the Hot Pursuit / World Racing menu with our row lit, Cross is ours
    if (ps2::ld32(game::InGameFlag)) return capture(false);
    for (const Menu &m : kMenus) {
        const std::uint32_t screen = find_screen(c, m.hash);
        if (!screen || !shown(screen)) continue;
        const std::uint32_t head = screen + 0x20;
        bool row = false, all_shown = true;
        std::uint32_t help = 0;
        for (std::uint32_t o = guest::rd<std::uint32_t>(head), n = 0; o && o != head && n < 512; o = guest::rd<std::uint32_t>(o), ++n) {
            const std::uint32_t h = guest::rd<std::uint32_t>(o + 0x08);
            if (o == m.at) row = true;
            if (h == 0x75980CF0u) help = o;  // SCROLLING_TEXT: the line under the menu (its words written by the game when the lit row changes)
            for (int k = 0; k < m.items; ++k)
                if (h == kMasks[k] && ps2::ld8(o + 0x29) != 1) all_shown = false;
        }
        if (!row) continue;
        // (the game's set of masks may not know ours: gone from the lit row, as the game's are)
        if (ps2::ld8(m.at + 0x100 + 0x29) != (all_shown ? 0 : 1)) ps2::st8(m.at + 0x100 + 0x29, all_shown ? 0 : 1), ps2::st8(m.at + 0x100 + 0x2B, 1);
        // the line under the menu for our rows (the game wrote a line of its own: a row it does not know, or the row whose place ours took)
        const int menu = static_cast<int>(&m - kMenus);
        const bool page = g_page == 1 && g_page_menu == menu;
        const char *words = nullptr;
        if (page) {
            int lit = -1;
            for (std::uint32_t o = guest::rd<std::uint32_t>(head), n = 0; o && o != head && n < 512; o = guest::rd<std::uint32_t>(o), ++n)
                for (int k = 0; k < kPageRows; ++k)
                    if (guest::rd<std::uint32_t>(o + 0x08) == kMasks[k] && ps2::ld8(o + 0x29) != 1) lit = k;
            words = lit == 1 ? "Open a game for the players on your network." : lit == 2 ? "Join a game on your network." : lit == 0 ? "The players on this device: more than one race in split screen." : nullptr;
        } else if (all_shown) words = "Race other players on your network.";
        if (help && words) {
            const std::uint32_t size = static_cast<std::uint32_t>(std::strlen(words)) + 1u, room = std::min<std::uint32_t>(guest::rd<std::uint32_t>(help + 0x54), 0x100u - 0x64u);
            bool same = room >= size;
            for (std::uint32_t k = 0; same && k < size; ++k) same = ps2::ld8(help + 0x64 + k) == static_cast<std::uint8_t>(words[k]);
            if (!same && room >= size) {
                for (std::uint32_t k = 0; k < size; ++k) ps2::st8(help + 0x64 + k, static_cast<std::uint8_t>(words[k]));
                ps2::st32(help + 0x60, 0), ps2::st8(help + 0x2B, 1);
            }
        }
        return capture(false);
    }
    capture(false);
}

// CopsOnModeSelect::Callback / CopsOffModeSelect::Callback (msg, d), at their entry: the LAN Play row opens the menu's LAN Play page - the pick goes
// on as the game's Challenge item (its StartChangeToScreen, the exit animation) and FlailerScreenList::ChangeToScreen is handed this screen's own
// name (take_swap_screen); Back on the page pushes the screen itself (ScreenStack::Push) and the game goes back to it, the first page again.
// Messages: MENUITEM_SELECT 1, SCREEN_ACTIVATE 11, SCREEN_BACK_BUTTON 17 (FRONTEND.md "The main menu's pages")
// the LAN Play page's count stepped (1 -> 2 -> 3 -> 4 -> 1 as the Challenge screen's; two at most without the moved player tables): this
// device's players, the Challenge menu's Three / Four choice with it, the row's words
static void page_players(ps2::Cpu &c, const Menu &m, int by) {
    step(g.local, by, 1, max_local());
    g_page_players = g.local, g_local_set = true;
    native::players_menu::choose(g.local);
    if (const std::uint32_t screen = find_screen(c, m.hash)) {
        const std::uint32_t head = screen + 0x20;
        for (std::uint32_t o = guest::rd<std::uint32_t>(head), n = 0; o && o != head && n < 512; o = guest::rd<std::uint32_t>(o), ++n)
            if (guest::rd<std::uint32_t>(o + 0x08) == (g_value[&m - kMenus] ? kValueName + static_cast<std::uint32_t>(&m - kMenus) : kItem1)) ps2::st32(o + 0x60, kPlayersWords[g.local - 1]), ps2::st8(o + 0x2B, 1);
    }
    std::fprintf(stderr, "[lan] the LAN Play page: %d player%s on this device\n", g.local, g.local == 1 ? "" : "s");
}
bool mode_select(ps2::Cpu &c, bool hot_pursuit) {
    if (!native::modern_mode::on() || ps2::lan_players() > 0) return false;
    const int menu = hot_pursuit ? 0 : 1;
    const Menu &m = kMenus[menu];
    const std::uint32_t msg = c.r[4].w[0], d = c.r[5].w[0];
    if (g_page == 1 && g_page_menu != menu) g_page = 0;
    if (msg == 11) {
        if (g_stand && d) ps2::st32(d + 8, static_cast<std::uint32_t>(g_stand));  // Param: the item it opens on
        // (Back from the host's Select Track or a joiner's first screen comes here, to the LAN Play page: out of the session)
        if (g.flow == 1 || g.flow == 2) left_screens(false);
        g_stand = 0, g_hosting = false;
        return false;
    }
    if (g.screen != Screen::off) return msg != 18 && msg != 12;  // (our lobby stands over the menu: only its ticks and its end are the game's)
    if (msg == 17 && g_page == 1) {
        g_page = 0, g_stand = m.items + 1;
        const std::uint32_t name = m.at + 0x300u;
        for (std::uint32_t k = 0; k <= std::strlen(kScreenNames[menu]); ++k) ps2::st8(name + k, static_cast<std::uint8_t>(kScreenNames[menu][k]));
        if (const std::uint32_t menus = guest::rd<std::uint32_t>(game::CurrentMenuSystem)) {
            const ps2::Cpu saved = c;
            {
                ps2::NoUnwind hold;
                c.r[4].sd[0] = static_cast<std::int32_t>(menus), c.r[5].sd[0] = static_cast<std::int32_t>(name);
                ps2::call(c, game::ScreenStack_Push, 32);
            }
            c = saved;
        }
        return true;  // (Param stays 1: the game goes back, to the screen pushed)
    }
    if ((msg == 6 || msg == 7) && g_page == 1 && d && guest::rd<std::uint32_t>(d) == kItem1) return page_players(c, m, msg == 6 ? -1 : 1), true;  // MENUITEM_PAD_LEFT / _RIGHT on the count
    if (msg != 1 || !d) return false;
    const std::uint32_t picked = guest::rd<std::uint32_t>(d);
    const int number = picked >= kItem1 && picked < kItem1 + 8u ? static_cast<int>(picked - kItem1) + 1 : 0;
    if (g_page == 1 && number == 1) return page_players(c, m, 1), true;  // (Cross on the count: a step on)
    if (g_page == 0) {
        if (number != m.items + 1) return false;
        g_page = 1, g_page_menu = menu, g_stand = 1, g_swap_screen = kScreenNames[menu];
        // (the page's count starts as the Challenge menu's stands: Fred.NumPlayerCars, players_menu's Three / Four)
        if (!g_local_set) g.local = native::players_menu::chosen() >= 3 ? native::players_menu::chosen() : ps2::ld32(game::Fred + kFredNumPlayerCars) == 2u ? 2 : 1;
        g_page_players = g.local = std::clamp(g.local, 1, max_local());
        g.opt.mode = menu;
        ps2::st32(d, kItem1 + (hot_pursuit ? 2u : 1u));  // the game's Challenge item: MENUITEM_3 / MENUITEM_2
        return false;
    }
    g.opt.mode = menu;
    if (number == 2) {
        // Host Game: the game's own race setup screen with our rows (lan_setup.cpp), then its track select and its car select (the lead's order,
        // 2026-12-22: screen_change, host_race), then the lobby. The pick goes on as the game's Challenge item, the screen's name swapped; a single
        // race for one player
        g_hosting = true, g_stand = 2, g_swap_screen = "Single Race Setup";
        ps2::st32(game::Fred + 0x1072Cu, 3);  // GameType: FRED_CHALLENGE_GAME_SINGLE_RACE
        ps2::st32(game::Fred + 0x10734u, 1);  // NumPlayerCars
        ps2::st32(d, kItem1 + (hot_pursuit ? 2u : 1u));
        return false;
    }
    else if (number == 3) {
        // Join Game: the games found, on the game's setup screen (lan_setup.cpp: every row ours), then the lobby there
        read_name();
        list_cars();
        if (open_socket()) g.screen = Screen::join, g.lit = 0;
        else g.screen = Screen::message, g.message = "The network cannot be opened";
        g_hosting = false, g_stand = 3, g_swap_screen = "Single Race Setup";
        ps2::st32(game::Fred + 0x1072Cu, 3), ps2::st32(game::Fred + 0x10734u, 1);
        ps2::st32(d, kItem1 + (hot_pursuit ? 2u : 1u));
        return false;
    }
    return true;
}
bool hosting() { return g_hosting; }
bool in_lan() { return g_hosting || g.session != 0; }
int car_class() { return in_lan() ? options_now().car_class : -1; }
// the host's rows of the setup screen (lan_setup.cpp): 0 Track Select (0 host, 1 vote), 1 Car Class (-1 any, 0 E .. 6 A), 2 Max Players (2 - 16)
void host_option(int row, int v) {
    if (row == 0) g.opt.track_select = v;
    else if (row == 1) g.opt.car_class = v;
    else if (row == 2) g.opt.max_players = v;
}
// The host's setup screen (lan_setup.cpp setup_event). It is built and left as one player's (its five rows, its race - Fred.NumPlayerCars 1;
// full_grid.cpp runs the game's SetupRaceParametersAfterRaceSetup so while hosting); at its Select the game picks the car select by
// Fred.NumPlayerCars ("Select Car2P" for 2: RaceSetupBaseClass::HandleMenuEvent, beta 001B562C) - this device's players then
void host_page(bool select) {
    if (select) {
        for (int &v : g.more_car) v = -1;
        g.local = std::clamp(g.local, 1, max_local());  // (the merge, 2026-12-23: the Select Track comes first now and stays one player's - the car select's players are set in host_race)
        ps2::st32(game::Fred + kFredNumPlayerCars, 1u);
    } else ps2::st32(game::Fred + kFredNumPlayerCars, 1u);
}
// FrontendDatabase::StartRace(FrontendDatabase *), at its entry: while hosting, the race the host set up in the game's screens becomes the lobby's
// (TheRaceParameters: TrackNumber +0, TrafficDensity +0x10, NumLapsInRace +0x2C, NumAICars +0x34, nMaxCops +0x25C; the car: FrontendPlayers[0]'s
// RideInfoByGameMode[single race], Fred +0x10738 +0x674 +3 * 8) and the race is not started
bool host_race(ps2::Cpu &c) {
    // (a test of "the same race from the menus on two machines", LAN_PLAY_PLAN.md: NFS_LAN_TEST_SEED=<hex> - the game's own race start goes on, with
    // this random seed, from whatever screens led here)
    if (const char *t = std::getenv("NFS_LAN_TEST_SEED"); t && *t && native::modern_mode::on()) {
        ps2::st32(game::bDefaultSeed, static_cast<std::uint32_t>(std::strtoul(t, nullptr, 16)));
        std::fprintf(stderr, "[lan] test: the game's own race start, seed %s, frame %llu\n", t, static_cast<unsigned long long>(ps2::frame_count()));
        return false;
    }
    if (g.start_ra) {  // the lobby's start (start_jump): the game's own race start runs, with the session's seed, and returns where the jump was made
        c.r[31].sd[0] = static_cast<std::int32_t>(g.start_ra);
        g.start_ra = 0;
        ps2::st32(game::bDefaultSeed, g.race.seed);
        std::fprintf(stderr, "[lan] the game's own race start, seed %X, frame %llu\n", g.race.seed, static_cast<unsigned long long>(ps2::frame_count()));
        return false;
    }
    if (g.session && !g.host && g.screen == Screen::lobby && native::modern_mode::on()) {
        // a guest's Select Track came to its race start: the track is its vote; on to the game's Select Car (this call becomes the screen change)
        g.vote = std::max(0, track_index(static_cast<int>(ps2::ld32(game::TheRaceParameters))));
        g.flow = 2;
        std::fprintf(stderr, "[lan] this player's vote from the game's track select: track %u\n", ps2::ld32(game::TheRaceParameters));
        const std::uint32_t name = native::modern_memory::kLanTexts + 0xF00u;
        const char *screen = g.local >= 2 ? "Select Car2P" : "Select Car";  // (this device's players: join)
        front_end_players(g.local);
        for (std::uint32_t k = 0; k <= std::strlen(screen); ++k) ps2::st8(name + k, static_cast<std::uint8_t>(screen[k]));
        g_jump_ra = c.r[31].w[0];
        c.r[4].sd[0] = static_cast<std::int32_t>(ps2::ld32(game::CurrentMenuSystem));
        c.r[5].sd[0] = static_cast<std::int32_t>(name), c.r[6].sd[0] = 1;
        c.r[31].sd[0] = static_cast<std::int32_t>(game::FlailerScreenList_ChangeToScreen);
        return true;
    }
    if (!(g_hosting || (g.session && g.host)) || !native::modern_mode::on()) return false;
    // the host's Select Track came to its race start (the first time, or back from the lobby and the car select for another track - the session
    // stays open): the race as its screens made it is the lobby's; on to the game's Select Car, as a guest's (this call becomes the screen change -
    // the hook's return goes to the address in ra, and the generated callers leave when the pc is not theirs, so the game's own function runs at
    // the top; a nested call of it from a hook hangs: it waits. Its hook, track_editor_menu.cpp change_to_screen, puts the real return address
    // back). The car is read when the car select goes on to the lobby (screen_change, frame: flow 3)
    const std::uint32_t rp = game::TheRaceParameters;
    for (std::uint32_t i = 0; i < sizeof g.rp; ++i) g.rp[i] = ps2::ld8(rp + i);
    g.rp_set = true;
    g.opt.track = static_cast<int>(ps2::ld32(rp)), g.opt.laps = static_cast<int>(ps2::ld32(rp + 0x2Cu)), g.opt.ai = static_cast<int>(ps2::ld32(rp + 0x34u));
    if (g.opt.ai > 3) g.opt.ai = kAiMax;  // (the Opponents row: none, 1, 2, 3 or Max - race_choices.cpp)
    g.opt.traffic = guest::rd<float>(rp + 0x10u) > 0.0f ? 1 : 0, g.opt.cops = ps2::ld32(rp + 0x25Cu) > 0 ? 1 : 0;
    g.opt.direction = static_cast<int>(ps2::ld32(game::TheRaceParameters_TrackDirection)) ? 1 : 0;
    g.vote = std::max(0, track_index(g.opt.track));  // (the host's own vote, when the tracks are voted for)
    if (const char *v = std::getenv("NFS_LAN_TEST_VOTE"); v && *v == '1') g.opt.track_select = 1;  // (tests: the tracks are voted for)
    std::fprintf(stderr, "[lan] the host's race from the game's screens: track %d, direction %d, laps %d, AI %d, traffic %d, cops %d%s; on to the game's Select Car\n", g.opt.track,
                 g.opt.direction, g.opt.laps, g.opt.ai, g.opt.traffic, g.opt.cops, g.session ? " (the session stays open)" : "");
    g.flow = 2, g.ready = false;
    const std::uint32_t name = native::modern_memory::kLanTexts + 0xF00u;
    const char *screen = g.local >= 2 ? "Select Car2P" : "Select Car";  // (this device's players: the two-player car select, the 4-way one for three / four)
    front_end_players(g.local);
    for (std::uint32_t k = 0; k <= std::strlen(screen); ++k) ps2::st8(name + k, static_cast<std::uint8_t>(screen[k]));
    g_jump_ra = c.r[31].w[0];
    c.r[4].sd[0] = static_cast<std::int32_t>(ps2::ld32(game::CurrentMenuSystem));
    c.r[5].sd[0] = static_cast<std::int32_t>(name), c.r[6].sd[0] = 1;
    c.r[31].sd[0] = static_cast<std::int32_t>(game::FlailerScreenList_ChangeToScreen);
    return true;
}
// the lobby's start: GenerateJoyEvents' entry (joysticks.cpp, each loop of the game) becomes the game's FrontendDatabase::StartRace(&Fred) - a hook
// that answers true goes to the address in ra, the game's function then runs at the top as if its screen had called it, and its hook (host_race)
// puts the real return address back
bool start_jump(ps2::Cpu &c) {
    if (!g.start_pending) return false;
    if (ps2::ld32(game::CurrentGameFlowState) != 3u) return false;  // (GAMEFLOW_STATE_IN_FRONTEND)
    g.start_pending = false;
    g.start_ra = c.r[31].w[0];
    c.r[4].sd[0] = static_cast<std::int32_t>(game::Fred);
    c.r[31].sd[0] = static_cast<std::int32_t>(game::FrontendDatabase_StartRace);
    return true;
}
// back from a race: the game's front end has come up on its first screen (the main menu); the lobby's own screen over it, as host_race's jump
// (GenerateJoyEvents' entry becomes FlailerScreenList::ChangeToScreen(CurrentMenuSystem, "Single Race Setup", push))
bool lobby_jump(ps2::Cpu &c) {
    if (g.goto_screen) {  // a guest's way in: the game's Select Track / Select Car after the list of games (join); the lobby's Back after a race (screen_back)
        if (ps2::ld32(game::CurrentGameFlowState) != 3u || !ps2::ld32(game::CurrentMenuSystem)) return false;
        const std::uint32_t name = native::modern_memory::kLanTexts + 0xF00u;
        for (std::uint32_t k = 0; k <= std::strlen(g.goto_screen); ++k) ps2::st8(name + k, static_cast<std::uint8_t>(g.goto_screen[k]));
        std::fprintf(stderr, "[lan] on to the game's %s (%s)\n", g.goto_screen, g.goto_push ? "this screen kept under it" : "nothing kept under it");
        g.goto_screen = nullptr;
        g_jump_ra = c.r[31].w[0];
        c.r[4].sd[0] = static_cast<std::int32_t>(ps2::ld32(game::CurrentMenuSystem));
        c.r[5].sd[0] = static_cast<std::int32_t>(name), c.r[6].sd[0] = g.goto_push ? 1 : 0;
        g.goto_push = true;
        c.r[31].sd[0] = static_cast<std::int32_t>(game::FlailerScreenList_ChangeToScreen);
        return true;
    }
    if (g.to_screen <= 0) return false;
    if (g.screen != Screen::lobby || g_on_screen) return g.to_screen = 0, false;
    if (ps2::ld32(game::CurrentGameFlowState) != 3u || !ps2::ld32(game::CurrentMenuSystem)) return false;
    if (--g.to_screen > 0) return false;
    const std::uint32_t name = native::modern_memory::kLanTexts + 0xF00u;
    const char *screen = "Single Race Setup";
    for (std::uint32_t k = 0; k <= std::strlen(screen); ++k) ps2::st8(name + k, static_cast<std::uint8_t>(screen[k]));
    g_jump_ra = c.r[31].w[0];
    c.r[4].sd[0] = static_cast<std::int32_t>(ps2::ld32(game::CurrentMenuSystem));
    c.r[5].sd[0] = static_cast<std::int32_t>(name), c.r[6].sd[0] = 1;
    c.r[31].sd[0] = static_cast<std::int32_t>(game::FlailerScreenList_ChangeToScreen);
    std::fprintf(stderr, "[lan] back from the race: the lobby's screen opened (frame %llu)\n", static_cast<unsigned long long>(ps2::frame_count()));
    return true;
}
// ---- a LAN race's pause: the GAME's Pause Menu, for this machine's player alone (the lead 2026-12-21: "need the same pause menu for individual
// player") ----
// The race goes on (the session's pause: this player's car frozen, lan_play.inc), so nothing of the game's pause state is entered - no World::BeginPause,
// no RCSTATE_PAUSE: only what shows the menu, PauseMenu::EnterPause(port) and the change to the screen "Pause Menu" (pause_jump, as the lobby's jumps),
// on this machine only. The menu's buttons come from this machine's controller as the game's own menu events for the player's port (pause_events:
// the session gives a paused player's pad as "nothing"). What the menu asks of the race (RaceCoordinator::RequestUnPause: 1 resume, 2 restart,
// 3 quit - after the game's own "are you sure", 4 instant replay) is asked of the session instead (request_unpause).
bool pause_jump(ps2::Cpu &c) {
    if (!g.in_race || ps2::ld32(game::CurrentGameFlowState) != 6u) return false;
    const int me = ps2::lan_player();
    const bool want = me >= 0 && me < 2 && ps2::lan_paused(me) && !g.leaving;
    const std::uint32_t menu = ps2::ld32(game::pPauseMenu);
    if (want == g.pause_open || !menu || !ps2::ld32(game::CurrentMenuSystem)) return false;
    g.pause_open = want, g.pause_last = 0xFFFF;
    const std::uint32_t name = native::modern_memory::kLanTexts + 0xF20u;
    const char *screen = "Pause Menu";
    for (std::uint32_t k = 0; k <= std::strlen(screen); ++k) ps2::st8(name + k, static_cast<std::uint8_t>(screen[k]));
    const std::uint32_t ra = c.r[31].w[0];
    {
        const ps2::Cpu saved = c;
        {
            ps2::NoUnwind hold;
            c.r[4].sd[0] = static_cast<std::int32_t>(menu), c.r[5].sd[0] = me;
            ps2::call(c, want ? game::PauseMenu_EnterPause : game::PauseMenu_ExitPause, 32);
        }
        c = saved;
    }
    // (back to GenerateJoyEvents' entry after the screen change, not past it: a loop without it was a step without this machine's pad - the held Start
    // read as let go and pressed again, paused / goes on / paused 4 steps apart, and the games parted; generate_ra)
    g_jump_ra = game::GenerateJoyEvents_hook, g_generate_ra = ra;
    c.r[4].sd[0] = static_cast<std::int32_t>(ps2::ld32(game::CurrentMenuSystem));
    c.r[5].sd[0] = want ? static_cast<std::int32_t>(name) : 0, c.r[6].sd[0] = want ? 1 : 0;
    c.r[31].sd[0] = static_cast<std::int32_t>(game::FlailerScreenList_ChangeToScreen);
    std::fprintf(stderr, "[lan] the Pause Menu %s (frame %llu)\n", want ? "opened" : "closed", static_cast<unsigned long long>(ps2::frame_count()));
    return true;
}
// AdvanceJoystickData's entry (joysticks.cpp: inside GenerateJoyEvents, after a sample's events were queued and before the game hands the queue to
// the handlers - at that function's end, not in MenuSystemTick): this machine's controller as menu events for the Pause Menu (JoyEvent: SCROLL_UP 3, DOWN 4, LEFT 5, RIGHT 6, MENU_SELECT 9, MENU_BACK 11), a press each. Not Start: that
// goes through the session and ends the pause for all alike.
void pause_events(ps2::Cpu &c) {
    if (!g.pause_open || g.pause_last == 0xFFFE) return;
    const std::uint16_t now = static_cast<std::uint16_t>(ps2::host_buttons() | native::menu_live::held()), pressed = static_cast<std::uint16_t>(now & ~g.pause_last);
    g.pause_last = now;
    const int me = ps2::lan_player();
    if (!pressed || me < 0 || me > 1) return;
    static const struct { std::uint16_t button; std::uint32_t event; } kMap[] = {{kUp, 3}, {kDown, 4}, {kLeft, 5}, {kRight, 6}, {kCross, 9}, {kTriangle, 11}};
    const ps2::Cpu saved = c;
    for (const auto &m : kMap)
        if (pressed & m.button) {
            ps2::NoUnwind hold;
            c.r[4].sd[0] = static_cast<std::int32_t>(m.event | (1u << 8) | (static_cast<std::uint32_t>(me) << 16));
            c.r[5].sd[0] = static_cast<std::int32_t>(game::TheQueuedJoystickEvents), c.r[6].sd[0] = 1;
            ps2::call(c, game::AddLoggedJoystickEvent, 32);
        }
    c = saved;
}
bool pause_resume() {
    if (!g.in_race || !g.pause_open) return false;
    // (the screen's own Start, SCREEN_START_BUTTON, comes here too: the session has that press already - a tap on top of it paused again, the lead's
    // run 2026-12-21: paused / goes on / paused 4 steps apart)
    if (ps2::host_buttons() & 8u) return true;
    if (g.pause_last == 0xFFFE) return true;  // (asked already: the menu asks more than once before it is closed, and a second Start would pause again)
    g.pause_last = 0xFFFE;
    std::fprintf(stderr, "[lan] the Pause Menu: Resume (frame %llu)\n", static_cast<unsigned long long>(ps2::frame_count()));
    ps2::lan_tap_start();
    return true;
}
// RaceCoordinator::RequestUnPause(this, reason)
bool request_unpause(ps2::Cpu &c) {
    if (native::lan_stream::on()) return native::lan_stream::unpause_asked(c.r[5].w[0]);
    if (!g.in_race || !g.pause_open) return false;
    const std::uint32_t reason = c.r[5].w[0];
    std::fprintf(stderr, "[lan] the Pause Menu asks: %u (frame %llu)\n", reason, static_cast<unsigned long long>(ps2::frame_count()));
    if (reason == 1u) ps2::lan_tap_start();
    else if (reason == 3u) g.leave_now = true;
    return true;
}
// FlailerScreenList::ChangeToScreen(this, name, push), at its entry (track_editor_menu.cpp). LAN play's order of the game's screens (the lead,
// 2026-12-22: "track select (only for host and for both if track vote is enabled) then car select then the ready screen"):
// - the host's setup screen going on to the game's Select Car (tExitScreenAnimation, push 0: nothing kept under it) goes to its Select Track;
//   that screen's race start is the way on to Select Car (host_race);
// - a Select Car going on to the game's Select Track (CarSelector's done, release 00198B7C: ChangeToScreen("Select Track", 1)) goes to the lobby's
//   screen instead - the host's session opens here the first time;
// - Back (FlailerScreenList::MoveToPreviousScreen: the name popped, push 0) from the car select to the track select: flow 1 again (till
//   2026-12-23 this was taken for the way on too, and a voting guest's Back from the car select opened the lobby).
void screen_change(ps2::Cpu &c) {
    if (!c.r[5].w[0] || !native::modern_mode::on()) return;
    std::string to;
    for (std::uint32_t k = 0; k < 31; ++k) {
        const char ch = static_cast<char>(ps2::ld8(c.r[5].w[0] + k));
        if (!ch) break;
        to += ch;
    }
    const bool push = c.r[6].w[0] != 0;
    const auto rename = [&](const char *screen) {
        const std::uint32_t name = native::modern_memory::kLanTexts + 0xF00u;
        for (std::uint32_t k = 0; k <= std::strlen(screen); ++k) ps2::st8(name + k, static_cast<std::uint8_t>(screen[k]));
        c.r[5].sd[0] = static_cast<std::int32_t>(name);
    };
    if (g_hosting && g.flow == 0 && g.screen == Screen::off && !g.session && to == "Select Car") {
        rename("Select Track"), g.flow = 1;
        std::fprintf(stderr, "[lan] the host's setup: on to the game's Select Track first\n");
        return;
    }
    if (g.flow != 2 || to != "Select Track") return;
    if (!push) {
        g.flow = 1;
        front_end_players(1);  // (the track select is one player's)
        std::fprintf(stderr, "[lan] back from the game's Select Car: its Select Track again\n");
        return;
    }
    if (g_hosting && !g.session) open_lobby_as_host();  // (the host's first time here: the session opens; no network: its message on the lobby's screen)
    rename("Single Race Setup");
    g.flow = 3;
}
// SelectTrackScreen::StartLapSelector(this), at its entry: a guest voting for a track has no laps to choose (the host sets them: the lead, 2026-12-21) -
// the call becomes the screen's own StartRace(this), which host_race turns into the way on to the game's Select Car
std::uint32_t g_laps_ra = 0;
bool start_lap_selector(ps2::Cpu &c) {
    if (native::modern_mode::on() && native::track_editor_menu::night_blocked()) return true;  // (Palm City Night without ray tracing: no laps box, no race)
    if (!g.session || g.host || g.flow != 1 || !native::modern_mode::on()) return false;
    g_laps_ra = c.r[31].w[0];
    c.r[31].sd[0] = static_cast<std::int32_t>(game::SelectTrackScreen_StartRace);
    return true;
}
std::uint32_t take_laps_ra() {
    const std::uint32_t ra = g_laps_ra;
    g_laps_ra = 0;
    return ra;
}
std::uint32_t take_generate_ra() {
    const std::uint32_t ra = g_generate_ra;
    g_generate_ra = 0;
    return ra;
}
std::uint32_t take_jump_ra() {
    const std::uint32_t ra = g_jump_ra;
    g_jump_ra = 0;
    return ra;
}
// the lobby on the game's own screen (lan_setup.cpp)
bool lobby_open() { return g.screen == Screen::join || g.screen == Screen::lobby || g.screen == Screen::vote || g.screen == Screen::starting || g.screen == Screen::message; }
// the setup screen is being built (lan_setup.cpp build_menu, before it asks lobby_open): with the game's Select Track / Select Car still this
// player's place it is Back out of them, to the screen that lay under them (the lobby's own after a race: screen_back; a list of games kept
// under them) - out of the session; a guest's screen is the list of games again, the host's its setup
void setup_built() {
    if ((g.flow == 1 || g.flow == 2) && !g.goto_screen && !g_on_screen) left_screens(true);
}
int screen_rows() {
    // (the lobby: Ready and Start Race - a joiner's grayed, screen_gray_row; the players are their cars)
    return g.screen == Screen::join || g.screen == Screen::message ? 4 : 2;
}
int screen_gray_row() { return g_on_screen && g.screen == Screen::lobby ? g_gray_row : -1; }
// the screen again, built anew (its number of rows changed): SingleRaceSetup::Callback's tick becomes the change to its own screen, as host_race's
void screen_again(ps2::Cpu &c) {
    const std::uint32_t name = native::modern_memory::kLanTexts + 0xF00u;
    const char *screen = "Single Race Setup";
    for (std::uint32_t k = 0; k <= std::strlen(screen); ++k) ps2::st8(name + k, static_cast<std::uint8_t>(screen[k]));
    g_jump_ra = c.r[31].w[0];
    c.r[4].sd[0] = static_cast<std::int32_t>(ps2::ld32(game::CurrentMenuSystem));
    c.r[5].sd[0] = static_cast<std::int32_t>(name), c.r[6].sd[0] = 0;
    c.r[31].sd[0] = static_cast<std::int32_t>(game::FlailerScreenList_ChangeToScreen);
}
void on_screen(bool on) {
    g_on_screen = on, g_screen_events = 0, g_screen_row = -1, g_gray_row = -1;
    if (on) g_shown = {}, native::hud_label::set_panel({});
}
const native::hud_label::Panel &shown_now() { return g_shown; }
// the lobby's players as their cars (lan_lobby_cars.cpp), in the session's order: a device's players one after the other; none outside the lobby's
// own list (the list of games, a message, the vote, the start)
std::vector<native::lan_lobby_cars::Car> lobby_cars() {
    std::vector<native::lan_lobby_cars::Car> out;
    if (g.screen != Screen::lobby || !g.session) return out;
    const Peer *h = g.host ? nullptr : host_peer();
    const Phase phase = g.host ? g.phase : h && !(h->m.phase == kStart && h->m.race_no == g.raced_no) ? static_cast<Phase>(h->m.phase) : kLobby;
    if (phase != kLobby) return out;
    const auto m = members();
    for (const std::uint32_t u : m) {
        const Peer *q = peer(u);
        const bool ready = u == g.uid ? g.ready : q && q->m.ready;  // (a device is ready as one)
        for (int j = 0; j < locals_of(u) && out.size() < static_cast<std::size_t>(kMaxRacePlayers); ++j) {  // (each of its players its own car)
            const int packed = std::max(0, car_of(u, j));
            const std::uint32_t type = static_cast<std::uint32_t>(car_type_of(packed));
            const int skin = car_skin_of(packed) ? car_skin_of(packed) : ps2::ld8(ps2::ld32(game::CarTypeInfoArray) + type * 0x560u + 0x554u);
            out.push_back({static_cast<int>(type), skin, local_name(u, j, m), ready});
        }
    }
    return out;
}
void screen_event(int row, int what) {
    g_screen_row = row;
    g_screen_events |= what < 0 ? kLeft : what > 0 ? kRight : kCross;
}
void screen_lit(int row) { g_screen_row = row; }
// Triangle on the lobby's screen. In a session it is one step back, to the game's Select Car ("for changing car you will need to go back"),
// the player still in the session and not ready: the car select under the lobby (g.top) by the game's own Back; after a race, when the lobby
// stands over the front end's first screen, the car select opened over the lobby (lobby_jump) - Back there comes back to this screen, built
// anew: out of the session (setup_built). The list of games, a message: left, the game goes back
bool screen_back() {
    if (g.screen == Screen::off) return true;
    if (g.host && g.phase != kLobby) return false;  // (a vote or a start is on)
    if (g.session && g.screen == Screen::lobby) {
        const Peer *h = g.host ? nullptr : host_peer();
        if (h && h->m.phase != kLobby && !(h->m.phase == kStart && h->m.race_no == g.raced_no)) return false;  // (the host's vote or start is on)
        g.flow = 2, g.ready = false;
        if (g.top) {
            g.top = false;
            std::fprintf(stderr, "[lan] back from the lobby: the game's Select Car again\n");
            return true;
        }
        g.goto_screen = "Select Car", g.goto_push = true;
        std::fprintf(stderr, "[lan] back from the lobby: the game's Select Car opened over it\n");
        return false;
    }
    close_socket();
    g.screen = Screen::off, g.host = false, g.session = 0, g.ready = false, g.phase = kLobby, g.flow = 0, g.top = false;
    return true;
}
const char *take_swap_screen() {
    const char *s = g_swap_screen;
    g_swap_screen = nullptr;
    return s;
}

bool panel_open() { return g.screen != Screen::off; }
unsigned short game_sees() { return g_game_sees; }

}  // namespace native::lan_menu

namespace {
bool cops_on_mode_select(ps2::Cpu &c) { return native::lan_menu::mode_select(c, true); }
}
NFS_NATIVE(game::FrontendDatabase_StartRace_hook, "FrontendDatabase::StartRace", native::lan_menu::host_race);
NFS_NATIVE(game::RaceCoordinator_RequestUnPause_hook, "RaceCoordinator::RequestUnPause", native::lan_menu::request_unpause);
NFS_NATIVE(game::SelectTrackScreen_StartLapSelector_hook, "SelectTrackScreen::StartLapSelector", native::lan_menu::start_lap_selector);
NFS_NATIVE(game::CopsOnModeSelect_Callback_hook, "CopsOnModeSelect::Callback", cops_on_mode_select);

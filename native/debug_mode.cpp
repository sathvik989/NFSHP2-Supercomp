// H45 step 1 (DEBUG_MODE.md): a quick race with chosen settings, from the beta's own SkipFE path. main (0x0012F150) runs
// InitializeEverything and then, when SkipFE is set, FrontendDatabase::StartSkipFEGame (0x00182FE8), which builds the race
// from SkipFE's settings (0x00326E9C..), TrackSelectedInConfigFile and DefaultPlayer1CarType / SkinIndex. LoadConfig
// (inside InitializeEverything, via LoadConfigItems 0x0012FC40) sets all of them from Config.bin through the Joylog
// config channel; eInitEngine runs SetScreenBuffers after it, whose hook (port/widescreen.cpp) calls apply_race_settings:
// our values go in there, once, before main reads them. No hook of its own (no code regeneration).
//
// NFS_DEBUG_RACE=stress (the built-in worst case) or =<file> with `key = value` lines (# comments); a file may start with
// `preset = stress` and change some of it. Keys (the SkipFE names): player_cars, ai_cars, laps, max_cops, time_until_cops,
// tickets, roadblocks, spike_strips, smoke, helicopter, be_a_cop, pov, rear_view, traffic, oncoming, race_type,
// speedo, difficulty, jump_cam, zone_cam, track, car, skin; ours: max_ai_cars, ai_car, race_mode, ai_demo, catchup (0: off), beacop_reset_timer,
// tickets_before_arrest, beacop_roadblocks, beacop_choppers. Off (unset): nothing is written: play, the gameplay oracle and
// the whole-memory oracle are as before. A recording made with it replays with the same NFS_DEBUG_RACE.

#include "exact_parse.hpp"
#include "debug_mode.hpp"
#include "players.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>

#include <vector>
namespace native { std::vector<std::uint32_t> &damage_seen(); }  // (render_hooks.cpp: the solids the damage rewrote)

namespace native::debug_mode {

namespace {

struct Setting {
    const char *key;
    std::uint32_t address;
    bool is_float;
};

// debuginfo/globals.h
const Setting kSettings[] = {
    {"skip_fe", game::SkipFE, false},          // SkipFE (set to 1 whenever NFS_DEBUG_RACE is)
    {"player_cars", game::SkipFENumPlayerCars, false},      // SkipFENumPlayerCars
    {"ai_cars", game::SkipFENumAICars, false},          // SkipFENumAICars
    {"laps", game::SkipFENumLaps, false},             // SkipFENumLaps
    {"max_cops", game::SkipFEMaxCops, false},         // SkipFEMaxCops
    {"time_until_cops", game::SkipFETimeUntilCopsAppear, true},   // SkipFETimeUntilCopsAppear (seconds)
    {"tickets", game::SkipFETickets, false},          // SkipFETickets
    {"roadblocks", game::SkipFERoadBlocks, false},       // SkipFERoadBlocks
    {"spike_strips", game::SkipFESpikeStrips, false},     // SkipFESpikeStrips
    {"smoke", game::SkipFEBarricadeSmokeables, false},            // SkipFEBarricadeSmokeables
    {"helicopter", game::SkipFEHelicopter, false},       // SkipFEHelicopter
    {"be_a_cop", game::SkipFEBeACop, false},         // SkipFEBeACop
    {"pov", game::SkipFEPOVIndex, false},              // SkipFEPOVIndex (camera)
    {"rear_view", game::SkipFERearView, false},        // SkipFERearView
    {"traffic", game::SkipFETrafficDensity, true},           // SkipFETrafficDensity
    {"oncoming", game::SkipFETrafficOncoming, true},          // SkipFETrafficOncoming
    {"race_type", game::SkipFERaceType, false},        // SkipFERaceType: 1 single race, 2 time trial, 3 lap knockout, 4 race knockout, 5 tournament
    {"speedo", game::SkipFESpeedoMode, false},           // SkipFESpeedoMode
    {"difficulty", game::SkipFEDifficulty, false},       // SkipFEDifficulty: 0 low, 1 medium, 2 high
    {"jump_cam", game::SkipFEEnableJumpCam, false},         // SkipFEEnableJumpCam
    {"zone_cam", game::SkipFEEnableZoneCam, false},         // SkipFEEnableZoneCam
    {"track", game::TrackSelectedInConfigFile, false},            // TrackSelectedInConfigFile (-1: StartSkipFEGame's 12)
    {"car", game::DefaultPlayer1CarType, false},              // DefaultPlayer1CarType
    {"skin", game::DefaultPlayer1SkinIndex, false},             // DefaultPlayer1SkinIndex
    {"car2", game::DefaultPlayer1CarType + 4u, false},         // DefaultPlayer2CarType (the next word, both builds: sdata 326EF0 / F4 in the beta; LAN play, lan_menu.cpp)
    {"max_ai_cars", game::MaximumNumAICars, false},      // MaximumNumAICars (7 in the executable): the cap on ai_cars
    {"ai_car", game::ForceAllAICarsToBeThisType, false},           // ForceAllAICarsToBeThisType (-1: the game's choice): every AI racer this CarType, each
                                             // in its own colour (SetupCarsForRace). Without it the AI get the player's car's class
                                             // when the player drives (ai_demo = 0), a random class in the AI demo (ai_demo = 1)
    // TheRaceParameters (data 0x311F78) fields StartSkipFEGame leaves as they are
    {"race_mode", game::TheRaceParameters_NFSRaceMode, false},        // NFSRaceMode: 0 NFS classic, 1 NFS extreme
    {"ai_demo", game::TheRaceParameters_AIDemoMode, false},          // AIDemoMode: the AI drives the player cars
    // Be A Cop as the menu's challenge sets it (FrontendDatabase::SetupRaceParametersAfterRaceSetup, bust mode: 0 tickets,
    // timer reset, 3 roadblocks, 3 chopper attacks; StartSkipFEGame sets none of them: 2 tickets, no roadblocks / chopper)
    {"beacop_reset_timer", game::TheRaceParameters_BeACopResetTimer, false},   // BeACopResetTimerAfterArrest
    {"tickets_before_arrest", game::TheRaceParameters_TicketsBeforeArrest, false},  // nNumTicketsBeforeArrest (0: one bust)
    {"beacop_roadblocks", game::TheRaceParameters_BeACopRoadBlocks, false},    // nNumBeACopRoadBlocks (R1 / the HUD's count)
    {"beacop_choppers", game::TheRaceParameters_BeACopChoppers, false},        // nNumBeACopChoppers
};

// the built-in worst case: the most of everything the settings allow (MaximumNumAICars caps the AI cars)
const std::map<std::string, std::string> kStress = {
    {"player_cars", "1"}, {"ai_cars", "7"},       {"laps", "3"},         {"max_cops", "8"},    {"time_until_cops", "0"},
    {"tickets", "1"},     {"roadblocks", "1"},    {"spike_strips", "1"}, {"smoke", "1"},       {"helicopter", "1"},
    {"be_a_cop", "0"},    {"traffic", "1.0"},     {"oncoming", "1.0"},   {"race_type", "1"},   {"difficulty", "2"},
};

std::string trim(const std::string &s) {
    std::size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

bool read_settings(const std::string &spec, std::map<std::string, std::string> &out) {
    if (spec == "stress") {
        out = kStress;
        return true;
    }
    std::ifstream f(spec);
    if (!f) {
        std::fprintf(stderr, "[debug] NFS_DEBUG_RACE=%s: neither `stress` nor a readable file\n", spec.c_str());
        return false;
    }
    std::string line;
    while (std::getline(f, line)) {
        line = trim(line.substr(0, line.find('#')));
        const std::size_t eq = line.find('=');
        if (line.empty() || eq == std::string::npos) continue;
        const std::string key = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
        if (key == "preset" && value == "stress") {
            for (const auto &[k, v] : kStress) out.emplace(k, v);
            continue;
        }
        out[key] = value;
    }
    return true;
}

bool g_catchup_off = false;  // `catchup = 0`: written at each race's InitCars (end of this file)
int g_direction = -1;  // NFS_DEBUG_RACE direction (-1: the game's, forward)
int g_time_of_day = -1;  // NFS_DEBUG_RACE time_of_day (-1: the game's, sunset): eTrackTimeOfDay into TheRaceParameters (a test aid)

}  // namespace

void apply_race_settings() {
    static bool done = false;
    if (done) return;
    done = true;
    const char *spec = std::getenv("NFS_DEBUG_RACE");
    if (!spec || !*spec) return;
    std::map<std::string, std::string> values;
    if (!read_settings(spec, values)) return;
    values["skip_fe"] = "1";
    std::string said;
    for (const auto &[key, value] : values) {
        if (key == "direction") {  // not a SkipFE value: StartSkipFEGame writes forward, so it goes in after it (start_skip_fe)
            g_direction = value == "reverse" || value == "backward" || value == "1" ? 1 : 0;
            said += " direction=" + value;
            continue;
        }
        if (key == "time_of_day") {  // (RAY_TRACING_PLAN.md R3, a test aid) StartSkipFEGame writes sunset: this goes in after it
            g_time_of_day = static_cast<int>(std::strtol(value.c_str(), nullptr, 0));
            said += " time_of_day=" + value;
            continue;
        }
        if (key == "catchup") {  // not a SkipFE value: the race's own setup sets it, so it goes in at InitCars
            g_catchup_off = std::strtol(value.c_str(), nullptr, 0) == 0;
            said += " catchup=" + value;
            continue;
        }
        const Setting *s = nullptr;
        for (const Setting &x : kSettings)
            if (key == x.key) s = &x;
        if (!s) {
            std::fprintf(stderr, "[debug] NFS_DEBUG_RACE: unknown setting `%s` (ignored)\n", key.c_str());
            continue;
        }
        const std::uint32_t word = s->is_float ? std::bit_cast<std::uint32_t>(native::exact::parse_float(value.c_str()))
                                               : static_cast<std::uint32_t>(std::strtol(value.c_str(), nullptr, 0));
        ps2::st32(s->address, word);
        if (key != "skip_fe") said += " " + key + "=" + value;
    }
    std::fprintf(stderr, "[debug] NFS_DEBUG_RACE=%s: a quick race (SkipFE) with%s\n", spec, said.c_str());
}

// NFS_DEBUG=1: in the AI demo (ai_demo = 1) any button ended the demo and went back to the main menu, through the race
// coordinator's joystick handler. In debug mode that handler sees nothing, so the AI keeps driving while the lead hands
// the controller to the debug camera (port 2, host/window.cpp) and spawns effects. Normal play installs this handler only
// for the demo states, and without NFS_DEBUG it runs as always.
namespace {

bool debug_on() {
    static const bool on = [] { const char *v = std::getenv("NFS_DEBUG"); return v && *v == '1'; }();
    return on;
}

// RaceCoordinatorJoystickHandler(JoystickPort, JoyEvent, uint8 param, void *object)  0x0014A5E0
bool race_coordinator_joystick(ps2::Cpu &) { return debug_on(); }

constexpr std::uint32_t kCurrentWorld = game::pCurrentWorld;  // World *pCurrentWorld (World::CarList is its first member)

// Key 0: the demo cameras follow the next car of the world (Player::BeginDemoCameras for the first player); the hook below
// keeps that car when the race's own code picks another one.
constexpr std::uint32_t kBeginDemoCameras = game::Player_BeginDemoCameras;
std::uint32_t g_focus_car = 0;

// a racer: the player or an AI racer (Car::MyDriver +0x14 -> DriverInfo::DriverType +0x08: 1 player, 2 AI racer; traffic
// 3 and cops 4 / 5 are left out)
bool is_racer(std::uint32_t car) {
    const std::uint32_t driver = guest::rd<std::uint32_t>(car + 0x14);
    if (!driver) return false;
    const std::uint32_t type = guest::rd<std::uint32_t>(driver + 0x08);
    return type == 1 || type == 2;
}

// The demo cameras' coordinator (DemoCameraCoordinator, 0x34 bytes: Car *pCar at +0x1C) is what the AI demo's picture
// follows: the last one the game made (its constructor is hooked below) gets the chosen car written in.
constexpr std::uint32_t kDemoCoordinatorVtable = game::DemoCameraCoordinator_vtable;
std::uint32_t g_demo_coordinator = 0;

bool still_demo_coordinator(std::uint32_t at) {
    if (!at) return false;
    for (std::uint32_t off = 0; off < 0x1C; off += 4)
        if (guest::rd<std::uint32_t>(at + off) == kDemoCoordinatorVtable) return true;
    return false;
}

void retarget_demo_coordinator() {
    if (!g_focus_car) return;
    if (still_demo_coordinator(g_demo_coordinator)) ps2::st32(g_demo_coordinator + 0x1C, g_focus_car);
    // the camera shots built on the player's car (Player::MyCar at +4) follow the chosen racer too; in the AI demo nobody
    // steers the player's car, the AI drives every car either way
    if (const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index())) ps2::st32(player + 4, g_focus_car);
}

void follow_next_car(ps2::Cpu &c) {
    const std::uint32_t world = guest::rd<std::uint32_t>(kCurrentWorld), player = guest::rd<std::uint32_t>(native::players::by_index());
    if (!world || !player) return;
    // the next racer after the one followed now, round the world's car list
    std::uint32_t next = 0, node = g_focus_car ? guest::rd<std::uint32_t>(g_focus_car) : guest::rd<std::uint32_t>(world);
    for (int n = 0; n < 256 && node; ++n) {
        if (node == world) {
            node = guest::rd<std::uint32_t>(world);
            continue;
        }
        if (is_racer(node)) {
            next = node;
            break;
        }
        node = guest::rd<std::uint32_t>(node);
    }
    if (!next) return;
    g_focus_car = next;
    const ps2::Cpu saved = c;
    ps2::NoUnwind hold;
    c.r[4].sd[0] = static_cast<std::int32_t>(player);
    c.r[5].sd[0] = static_cast<std::int32_t>(next);
    ps2::call(c, kBeginDemoCameras, 32);
    c = saved;
    retarget_demo_coordinator();
    std::fprintf(stderr, "[debug] key i: the cameras follow racer %08X\n", next);
}


}  // namespace

// NFS_DEBUG_SCRIPT=<file>: `<frame> <key>` lines (keys as on the keyboard: 0-9, i, o), pressed at that game frame, so a
// scenario runs the same way every time and the master can test it without anyone at the keyboard
std::uint32_t script_keys() {
    static const std::multimap<std::uint64_t, std::uint32_t> script = [] {
        std::multimap<std::uint64_t, std::uint32_t> m;
        const char *path = std::getenv("NFS_DEBUG_SCRIPT");
        if (!path) return m;
        std::ifstream in(path);
        std::uint64_t frame = 0;
        std::string key;
        while (in >> frame >> key) {
            const char k = key.empty() ? 0 : key[0];
            const std::uint32_t bit = k >= '0' && k <= '9' ? 1u << (k == '0' ? 0 : k - '0') : k == 'i' ? 1u : k == 'o' ? 1u << 10 : 0u;
            if (bit) m.emplace(frame, bit);
        }
        std::fprintf(stderr, "[debug] NFS_DEBUG_SCRIPT=%s: %zu key presses\n", path, m.size());
        return m;
    }();
    if (script.empty()) return 0;
    std::uint32_t bits = 0;
    const auto [a, b] = script.equal_range(ps2::frame_count());
    for (auto it = a; it != b; ++it) bits |= it->second;
    return bits;
}

// NFS_AI_LOG=1 (H48c, cars 9-16 driving in circles): every 120 ticks each car of the world's list: index, driver type,
// controller vtable, the AI's current action (AIAction::Type +0x248) and route, race position, speed, gear, position
float boost_of(std::uint32_t car) { return guest::rd<float>(car + 0x40 + 0x3A0); }  // CarState::BoostFactor (the movers' catch-up boost)

void car_log() {
    static const bool on = [] { const char *v = std::getenv("NFS_AI_LOG"); return v && *v == '1'; }();
    static unsigned ticks = 0;
    if (!on || ++ticks % 120 != 0) return;
    const std::uint32_t world = guest::rd<std::uint32_t>(kCurrentWorld);
    if (!world) return;
    std::uint32_t node = guest::rd<std::uint32_t>(world);
    for (int n = 0; n < 128 && node && node != world; ++n, node = guest::rd<std::uint32_t>(node)) {
        const std::uint32_t driver = guest::rd<std::uint32_t>(node + 0x14), ctrl = guest::rd<std::uint32_t>(node + 0x28),
                            racing = guest::rd<std::uint32_t>(node + 0x1C);
        const int type = driver ? static_cast<int>(guest::rd<std::uint32_t>(driver + 0x08)) : -1;
        const std::uint32_t ctrl_vt = ctrl ? guest::rd<std::uint32_t>(ctrl + 0x08) : 0;  // CarController's vtable (after a bTNode)
        const std::uint32_t action = ctrl && type == 2 ? guest::rd<std::uint32_t>(ctrl + 0x214) : 0;
        const int action_type = action ? static_cast<int>(guest::rd<std::uint32_t>(action + 0x248)) : -1;
        const int route = ctrl && type == 2 ? static_cast<int>(guest::rd<std::int8_t>(ctrl + 0x208)) : -1;
        const int place = racing ? static_cast<int>(guest::rd<std::int8_t>(racing + 0x0A)) : -1;
        std::fprintf(stderr, "[ai] frame %llu car %2d type %d ctrl %08X vt %08X mode %d action %2d route %3d place %2d speed %6.1f gear %d pos %.0f %.0f %.0f | driver %08X unique %d char %d skill %d start %d charinfo %08X | move %d mover %08X vt %08X boost %.2f\n",
                     static_cast<unsigned long long>(ps2::frame_count()), static_cast<int>(guest::rd<std::int16_t>(node + 0x08)), type, ctrl,
                     ctrl_vt, static_cast<int>(guest::rd<std::uint32_t>(node + 0x20)), action_type, route, place,
                     static_cast<double>(guest::rd<float>(node + 0x40 + 0x380)), static_cast<int>(guest::rd<std::uint32_t>(node + 0x40 + 0x388)),
                     static_cast<double>(guest::rd<float>(node + 0x60)), static_cast<double>(guest::rd<float>(node + 0x64)),
                     static_cast<double>(guest::rd<float>(node + 0x68)), driver, driver ? guest::rd<std::int8_t>(driver + 1) : -1,
                     driver ? guest::rd<std::int8_t>(driver + 2) : -1, driver ? guest::rd<std::int8_t>(driver + 3) : -1,
                     driver ? guest::rd<std::int8_t>(driver + 4) : -1, driver ? guest::rd<std::uint32_t>(driver + 0x14) : 0,
                     static_cast<int>(guest::rd<std::uint32_t>(node + 0x24)), guest::rd<std::uint32_t>(node + 0x30),
                     guest::rd<std::uint32_t>(node + 0x30) ? guest::rd<std::uint32_t>(guest::rd<std::uint32_t>(node + 0x30)) : 0,
                     static_cast<double>(boost_of(node)));
        if (type == 2 && ctrl) {  // where the AI is and what it drives to
            const std::uint32_t loc = ctrl + 0x0C + 0x1D0;  // DrivingInformation::MyDrivingLocation
            const std::uint32_t target = action ? action + 0x20 : 0;  // AIAction::PointsToDrive (DriveTarget)
            const int npts = target ? guest::rd<std::int8_t>(target) : -1, pick = target ? guest::rd<std::int8_t>(target + 0x1F4) : -1;
            const std::uint32_t pt = target + 0x10 + static_cast<std::uint32_t>(pick < 0 ? 0 : pick) * 16u;
            std::fprintf(stderr, "[ai]   car %2d: location route %08X point %08X line %d | target %d points, picked %d at %.0f %.0f route %d point %d | eval %.2f progress %d realphys %d | path at %.0f %.0f dist %.1f point %08X\n",
                         static_cast<int>(guest::rd<std::int16_t>(node + 0x08)), guest::rd<std::uint32_t>(loc), guest::rd<std::uint32_t>(loc + 4),
                         static_cast<int>(guest::rd<std::uint32_t>(loc + 8)), npts, pick, target ? static_cast<double>(guest::rd<float>(pt)) : 0.0,
                         target ? static_cast<double>(guest::rd<float>(pt + 4)) : 0.0, target ? guest::rd<std::int8_t>(target + 0x1A0) : -1,
                         target ? static_cast<int>(guest::rd<std::int16_t>(target + 0x1B4)) : -1,
                         static_cast<double>(guest::rd<float>(ctrl + 0x20C)), static_cast<int>(guest::rd<std::uint32_t>(ctrl + 0x240)),
                         static_cast<int>(guest::rd<std::uint32_t>(ctrl + 0x23C)), static_cast<double>(guest::rd<float>(node + 0x7E0)),
                         static_cast<double>(guest::rd<float>(node + 0x7E4)), static_cast<double>(guest::rd<float>(node + 0x7F4)),
                         guest::rd<std::uint32_t>(node + 0x7E8));
        }
    }
}

// NFS_AI_DUMP=<frame>: at that frame, every word of each AI racer's Car (0x890) and AICarController (0x2C0), to diff a
// front car against a back one
void dump_ai_cars() {
    static const long at = [] { const char *v = std::getenv("NFS_AI_DUMP"); return v ? std::atol(v) : -1L; }();
    if (at < 0 || static_cast<long>(ps2::frame_count()) != at) return;
    const std::uint32_t world = guest::rd<std::uint32_t>(kCurrentWorld);
    if (!world) return;
    std::uint32_t node = guest::rd<std::uint32_t>(world);
    for (int n = 0; n < 128 && node && node != world; ++n, node = guest::rd<std::uint32_t>(node)) {
        const std::uint32_t driver = guest::rd<std::uint32_t>(node + 0x14), ctrl = guest::rd<std::uint32_t>(node + 0x28);
        if (!driver || !ctrl || guest::rd<std::uint32_t>(driver + 0x08) != 2) continue;
        const int id = guest::rd<std::int16_t>(node + 0x08);
        for (std::uint32_t o = 0; o < 0x890; o += 4) std::fprintf(stderr, "[dump] car %d car+%03X %08X\n", id, o, guest::rd<std::uint32_t>(node + o));
        for (std::uint32_t o = 0; o < 0x2C0; o += 4) std::fprintf(stderr, "[dump] car %d ctrl+%03X %08X\n", id, o, guest::rd<std::uint32_t>(ctrl + o));
    }
}

// NFS_DAMAGE_TEST=1 (a test aid, OFF by default; the lead 2026-12-16: "turn on damage to 100% to see yourself" - the car
// viewer's damage view against the game's): once the player's car exists, the race's damage on (RaceParameters::
// DamageEnabled +0x40: GetVisibleDamageAmount reads 0 without it) and the game's own CarDamage::SetDamageToFull on that car
// (all 32 sectors at 1 through AddDamageToSector - the breakables with them - then RethinkDamage: the dents). Once a car.
void damage_test(ps2::Cpu &c) {
    static const bool on = [] { const char *v = std::getenv("NFS_DAMAGE_TEST"); return v && *v == '1'; }();
    static std::uint32_t done_for = 0;
    if (!on || !game::CarDamage_SetDamageToFull) return;
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index());
    const std::uint32_t car = player ? guest::rd<std::uint32_t>(player + 4) : 0u;  // Player::MyCar
    if (!car || car == done_for) return;
    const std::uint32_t damage = guest::rd<std::uint32_t>(car + (game::kRelease ? 0x848u : 0x844u));  // Car::pCarDamage
    if (!damage) return;
    done_for = car;
    ps2::st32(game::TheRaceParameters + 0x40u, 1);
    ps2::Reg128 regs[32];
    std::uint32_t fregs[32];
    std::memcpy(regs, c.r, sizeof regs);
    std::memcpy(fregs, c.f, sizeof fregs);
    {
        ps2::NoUnwind hold;
        c.r[4].w[0] = damage;
        ps2::call(c, game::CarDamage_SetDamageToFull, 32);
    }
    std::memcpy(c.r, regs, sizeof regs);
    std::memcpy(c.f, fregs, sizeof fregs);
    std::fprintf(stderr, "[damage] NFS_DAMAGE_TEST: the player's car %08X at full damage (CarDamage %08X)\n", car, damage);
    // NFS_DAMAGE_DUMP=<file>: the rewritten solids' vertex positions after the game's damage, as GetElementXYZ reads them
    // (strip table solid +0xB0, NumStrips +0x34; an entry's strip data +8, its vertex count +0x1D; the data's x4 y4 z4 groups
    // from +0x20, the last group unpadded) - the car viewer's dents checked against the game's
    if (const char *path = std::getenv("NFS_DAMAGE_DUMP")) {
        std::FILE *f = std::fopen(path, "w");
        for (const std::uint32_t solid : native::damage_seen()) {
            if (!f) break;
            char name[24] = {};
            for (int k = 0; k < 23; ++k) name[k] = static_cast<char>(guest::rd<std::uint8_t>(solid + 0x10u + static_cast<std::uint32_t>(k)));
            const std::uint32_t table = guest::rd<std::uint32_t>(solid + 0xB0u);
            const int strips = guest::rd<std::int16_t>(solid + 0x34u);
            std::fprintf(f, "solid %08X %s %d\n", solid, name, strips);
            for (int i = 0; i < strips; ++i) {
                const std::uint32_t e = table + 64u * static_cast<std::uint32_t>(i), sd = guest::rd<std::uint32_t>(e + 8u);
                const int nv = guest::rd<std::uint8_t>(sd + 4u), full = nv >> 2, rem = nv - full * 4;
                for (int k = 0; k < nv; ++k) {
                    std::uint32_t x, y, z;
                    if (k < full * 4) {
                        const std::uint32_t b = sd + 28u + 4u + 48u * static_cast<std::uint32_t>(k >> 2), j = 4u * static_cast<std::uint32_t>(k & 3);
                        x = b + j, y = b + 16u + j, z = b + 32u + j;
                    } else {
                        const std::uint32_t b = sd + 28u + (full ? 48u * static_cast<std::uint32_t>(full) + 4u : 0u) + 4u, a = static_cast<std::uint32_t>(k & 3);
                        x = b + 4u * a, y = b + 4u * (static_cast<std::uint32_t>(rem) + a), z = b + 4u * (2u * static_cast<std::uint32_t>(rem) + a);
                    }
                    std::fprintf(f, "%d %d %.5f %.5f %.5f\n", i, k, guest::rd<float>(x), guest::rd<float>(y), guest::rd<float>(z));
                }
            }
        }
        if (f) std::fclose(f);
        std::fprintf(stderr, "[damage] NFS_DAMAGE_DUMP: %zu solids into %s\n", native::damage_seen().size(), path);
    }
}

void service_tick(ps2::Cpu &c) {
    damage_test(c);
    dump_ai_cars();
    car_log();
    if (!debug_on()) return;
    // (the lead, 2026-11-16: no keyboard in the game) the effect keys (5-9: tyre smoke, dirt, engine smoke, nitro, blown
    // tyre on every car; O their strength) are gone; a debug race script's "next car" key still follows the next car
    if (const std::uint32_t keys = ps2::debug_keys_take() | script_keys())
        if (keys & 1u) follow_next_car(c);
    retarget_demo_coordinator();  // every tick: the game's own camera logic keeps picking its favourite car
}

}  // namespace native::debug_mode

NFS_NATIVE(game::RaceCoordinatorJoystickHandler_hook, "RaceCoordinatorJoystickHandler", native::debug_mode::race_coordinator_joystick);

namespace native::debug_mode {
namespace {
// Player::BeginDemoCameras(Player *, Car *)  0x001750B8: the car chosen with key 0 stays the one followed
bool begin_demo_cameras(ps2::Cpu &c) {
    if (debug_on())
        std::fprintf(stderr, "[debug] frame %llu: BeginDemoCameras player %08X car %08X (player's car %08X)\n",
                     static_cast<unsigned long long>(ps2::frame_count()), c.r[4].w[0], c.r[5].w[0], guest::rd<std::uint32_t>(c.r[4].w[0] + 4));
    if (debug_on() && g_focus_car && c.r[5].w[0] != g_focus_car) c.r[5].sd[0] = static_cast<std::int32_t>(g_focus_car);
    return false;  // the game's own BeginDemoCameras runs, with that car
}
}  // namespace
}  // namespace native::debug_mode

NFS_NATIVE(game::Player_BeginDemoCameras_hook, "Player::BeginDemoCameras", native::debug_mode::begin_demo_cameras);

namespace native::debug_mode {
namespace {
// DemoCameraCoordinator::DemoCameraCoordinator(DemoCameraCoordinator *this, int, Car *)  0x00197D88: remember the new
// coordinator and give it the chosen car
bool demo_coordinator_made(ps2::Cpu &c) {
    if (!debug_on()) return false;
    g_demo_coordinator = c.r[4].w[0];
    std::fprintf(stderr, "[debug] frame %llu: demo cameras made for car %08X%s\n", static_cast<unsigned long long>(ps2::frame_count()),
                 c.r[6].w[0], g_focus_car && c.r[6].w[0] != g_focus_car ? " (given the chosen racer)" : "");
    if (g_focus_car) c.r[6].sd[0] = static_cast<std::int32_t>(g_focus_car);
    return false;  // the game's own constructor runs
}
}  // namespace
}  // namespace native::debug_mode

NFS_NATIVE(game::DemoCameraCoordinator_ctor_hook, "DemoCameraCoordinator::DemoCameraCoordinator", native::debug_mode::demo_coordinator_made);

// `catchup = 0` (the lead: catch-up off in his race): TheRaceParameters.Boost (+0x2F8, 0x00312270; the race setup sets it,
// FrontendDatabase::SetupRaceParametersAfterRaceSetup = 1) = 0 and CarControllerDisableCatchup (0x00327AC4: the AI's
// catch-up) = 1, written when RaceCoordinator::InitCars (0x0014A128) starts making the race's cars: after the game's own
// race setup, before anything reads them. The game's InitCars then runs.
namespace native::players {
void before_init_cars(ps2::Cpu &c);  // players.cpp (H109): players 3 / 4 made, before their cars
}
namespace native::debug_mode {
namespace {
bool init_cars(ps2::Cpu &c) {
    native::players::before_init_cars(c);
    if (!g_catchup_off) return false;
    ps2::st32(game::TheRaceParameters_Boost, 0);
    ps2::st32(game::CarControllerDisableCatchup, 1);
    std::fprintf(stderr, "[debug] catchup off: TheRaceParameters.Boost %u, CarControllerDisableCatchup %u\n", ps2::ld32(game::TheRaceParameters_Boost),
                 ps2::ld32(game::CarControllerDisableCatchup));
    return false;
}
}  // namespace
}  // namespace native::debug_mode
NFS_NATIVE(game::RaceCoordinator_InitCars_hook, "RaceCoordinator::InitCars", native::debug_mode::init_cars);

namespace native::debug_mode {
namespace {
// FrontendDatabase::StartSkipFEGame(this): the game's own (it sets TrackDirection forward), then the race file's direction
bool g_reentry_skip_fe = false;
bool start_skip_fe(ps2::Cpu &c) {
    if (g_reentry_skip_fe || (g_direction < 0 && g_time_of_day < 0)) return false;
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        g_reentry_skip_fe = true;
        ps2::call(c, game::FrontendDatabase_StartSkipFEGame, 32);
        g_reentry_skip_fe = false;
    }
    c.r[31] = ra;
    if (g_direction >= 0) {
        ps2::st32(game::TheRaceParameters_TrackDirection, static_cast<std::uint32_t>(g_direction));
        std::fprintf(stderr, "[debug] NFS_DEBUG_RACE: the track %s\n", g_direction ? "reversed" : "forward");
    }
    if (g_time_of_day >= 0) {
        ps2::st32(game::TheRaceParameters_TrackTimeOfDay, static_cast<std::uint32_t>(g_time_of_day));
        std::fprintf(stderr, "[debug] NFS_DEBUG_RACE: time of day %d (StartSkipFEGame's sunset replaced)\n", g_time_of_day);
    }
    return true;
}
}  // namespace
}  // namespace native::debug_mode

NFS_NATIVE(game::FrontendDatabase_StartSkipFEGame_hook, "FrontendDatabase::StartSkipFEGame", native::debug_mode::start_skip_fe);

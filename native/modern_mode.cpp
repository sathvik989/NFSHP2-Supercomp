// H46 (MODERN_MODE_PLAN.md): Modern mode and its tuning file. The game's own code does all the work; only the numbers in
// its tables change.
//
// NFS_MODE=modern turns Modern mode on; NFS_TUNING=<file> has `key = value` lines (# comments), each value a multiplier of
// the game's own number (1.0 = as the game has it):
//   <car>.front.grip / <car>.rear.grip / <car>.grip    tyre friction (static and dynamic) of that car type's axle(s)
//   <car>.front.static / .dynamic / .slip_angle / .force    one tyre number (also .rear.<...>)
//   surface.<name>.grip                                  a surface's static and dynamic friction multipliers
//   surface.<name>.static / .dynamic / .rolling          one of them
//   <car>.field.<hex offset>                             any float of that car type's CarTypeInfo (0x560 bytes), e.g.
//                                                        field.300 = Control.Steering (the Tweaker's CarInfo folder)
// <car> is a car type as the game names it (ts50, 911turbo, murcielago, ...; debuginfo/types.h CarType), `car<n>` (any
// type by number, our new cars 64 up included) or `all`;
// <name> a terrain type (road, dirt, puddle, mud_puddle, deep_water, grass, sand, snow, ...; TerrainType).
// A line for `all` and one for a car: the car's line wins. These apply in Debug handling, to the player's car type.
//
// The Tweaker (ALPHA.md section 3; the workbench's Tweaker page, scripts/tweaker.py): absolute values for the game's own
// variables, the knobs of the developers' Tweaker script, applied in Modern mode whenever the file has them (not only in
// Debug handling: the AI, camera and classic-mode knobs are global):
//   tweak.<build>.<where>.<type> = value     <build> beta / release (the other build's lines are skipped); <where> a hex
//                                             address, or <hex>p<hex>: the pointer stored at the first, plus the second
//                                             (a Table's pTable); <type> f float, i int32, h int16, b byte
//   tweaks = 0                                every tweak line off (the page's A / B switch)
// Lines for Debug handling only (the lead 2026-11-24: a sim setup that Classic and Extreme never see):
//   debug.tweak.<build>.<where>.<type> = value   a tweak line applied only while Debug handling is on (the game's own
//                                                 value back the moment it is off)
//   <car>.set.<hex offset> = value               an absolute value (not a multiplier) for one float of that car type's
//                                                 CarTypeInfo, Debug handling and the player's car type only, like .field
//   sim.<name> = value                           a native simulation feature of Debug handling (native/sim_handling.cpp):
//                                                 sim.downforce (m/s: downforce ~ speed^2, equal to the game's at that
//                                                 speed; 0 off), sim.tyre (1: the Pacejka cornering force), sim.centre (the
//                                                 4WD cars' centre coupling gain; 0 off)
// NFS_DEBUG_HANDLING=1 (Modern mode): Debug handling switched on at each race's start (for headless runs: no menu).
// With NFS_TUNING_BASE set, the game also writes tweak_values.json next to that file about once a second: the current and
// the game's own value of each line of tweak_watch.txt there (`<where>.<type>` or `car.<n>.<hex offset>`), for the page.

#include "exact_parse.hpp"
#include "modern_mode.hpp"
#include "release_build.hpp"
#include "new_cars.hpp"
#include "players.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"

#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/generated.hpp"

#include "ps2/os.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace native::report_lines {
void log_build();  // report_lines.cpp
}

namespace native::modern_mode {

namespace {

// debuginfo/types.h CarType (0..63), lower case
const char *const kCarTypes[] = {
    "corvette",  "corvettehp",  "vipergts",  "vipergtshp", "crownvic",    "clk_gtr",    "clk_gtrhp",   "mclaren",
    "mclarenhp", "mclarenlm",   "mclarenlmhp", "mustang",  "mustanghp",   "ts50",       "ts50hp",      "holden",
    "holdenhp",  "carreragt",   "carreragthp", "bmwm5",    "bmwz8",       "spider",     "spiderhp",    "f50",
    "f50hp",     "barchetta",   "barchettahp", "jaguar",   "jaguarhp",    "vanquish",   "vanquishhp",  "bmwm5cop",
    "lambocop",  "corvettecop", "mustangcop", "vauxhall",  "vauxhallhp",  "opel",       "opelhp",      "911turbo",
    "911turbohp", "elise",      "elisehp",    "cl55amg",   "cl55amghp",   "diablo",     "diablohp",    "murcielago",
    "murcielagohp", "parcelvan", "pickup",    "4dr_sedan", "bus",         "suv",        "minivan",     "hatchback",
    "hatchback02", "taxi",      "4dr_sedan02", "ambulance", "taxi02",     "panelvan",   "coupe",       "firetruck",
};
// debuginfo/types.h TerrainType (0..32), lower case
const char *const kTerrains[] = {
    "none",   "road",       "dirt",    "dirtroad",   "puddle",        "deep_water", "grass",         "sand",
    "snow",   "dirt_shoulder", "sand_shoulder", "snow_shoulder", "sidewalk", "snow_sidewalk", "rock",   "wood_wall",
    "cactus_wall", "solid_wall", "boardwalk", "cobblestone", "mud_puddle", "rough_road", "grass_shoulder", "autumn_leaves",
    "autumn_leaves_shoulder", "mulch", "mulch_shoulder", "road_autumn", "plant", "post", "metal_grate", "pothole", "car",
};
constexpr int kNumCarTypes = 64, kNumTerrains = 33;
constexpr int kMaxCarTypes = 64 + 128;  // with Modern mode's new car types (new_cars.cpp kMaxNew)

// CarTypeInfo *CarTypeInfoArray (sdata 0x3278E0): 0x560 bytes each, indexed by CarType; TireInfo Tires[2] (front, rear) at
// +0x1A0, 0x20 each: MaxSlipAngle +0, MaxLoad +4, ForceScale +8, StaticFrictionCoefficient +0xC, DynamicFrictionCoefficient +0x10
constexpr std::uint32_t kCarTypeInfoArray = game::CarTypeInfoArray, kCarTypeInfoSize = 0x560, kTires = 0x1A0, kTireSize = 0x20;
// TerrainTypeInfo TerrainTypeInfoTable[33] (data 0x3102E8): 0x90 each; Static / Dynamic / Rolling FrictionMultiplier +0x20 / 24 / 28
constexpr std::uint32_t kTerrainTable = game::TerrainTypeInfoTable, kTerrainSize = 0x90;
// What classic and extreme change (CarState.DriverMode = the player's DrivingStyle, 0 classic / 1 extreme): the tyre table is
// the same; classic scales every wheel's traction by NFSAdjust (PhysicsCar::Move) and adds the whole YawControlNFS, extreme
// scales the rear tyres' friction by the pilot factor (Wheel::GetPilotFactor: PilotFactor below 30 mph, up to 1 at 50 mph),
// uses MaxZMomentAccExtreme and less engine braking. ControlInfo at CarTypeInfo +0x300: YawControl +0x10, YawControlNFS +0x14,
// MaxZMomentAcc +0x18, MaxZMomentAccExtreme +0x1C
constexpr std::uint32_t kControl = 0x300;
constexpr std::uint32_t kNFSAdjust = game::NFSAdjust, kPilotFactor = game::PilotFactor, kPilotSpeedFrom = game::PilotSpeedFrom_literal, kPilotSpeedScale = game::PilotSpeedScale_literal,
                        kExtremeEngineBraking = game::ExtremeEngineBraking_literal;

struct Field {
    const char *name;
    std::uint32_t offset;
};
constexpr Field kTireFields[] = {{"slip_angle", 0x0}, {"force", 0x8}, {"static", 0xC}, {"dynamic", 0x10}};
constexpr Field kTerrainFields[] = {{"static", 0x20}, {"dynamic", 0x24}, {"rolling", 0x28}};

// one multiplier for one float of the game's
struct Tune {
    std::uint32_t at;  // guest address, from the table's base
    float factor;
};

std::string lower(std::string s) {
    for (char &ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

std::string trim(const std::string &s) {
    std::size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

int index_of(const char *const *names, int count, const std::string &name) {
    for (int i = 0; i < count; ++i)
        if (name == names[i]) return i;
    return -1;
}

// one tweak line: an absolute value for one of the game's variables
struct Tweak {
    std::uint32_t at = 0, offset = 0;  // the address, or (indirect) where the pointer is and the offset from it
    bool indirect = false;
    char type = 'f';
    float value = 0;
};

// the file read into (table, offset from the table's base) -> factor; `all` first so a car's own line overrides it
struct Tuning {
    std::map<std::uint32_t, float> car;      // offset within CarTypeInfoArray
    std::map<std::uint32_t, float> terrain;  // offset within TerrainTypeInfoTable
    std::vector<Tweak> tweaks;               // this build's tweak lines
    std::vector<Tweak> debug_tweaks;         // this build's debug.tweak lines (Debug handling only)
    std::map<std::uint32_t, float> car_set;  // <car>.set lines: offset within CarTypeInfoArray -> absolute value
    bool tweaks_on = true;
    bool read = false;
    std::map<std::string, float> sim;        // sim.<name> lines
    // per car (the lead 2026-11-26: "i dont want it to be a universal application. I will have to tune it myself"):
    // <car>.sim.<name> and <car>.debug.tweak.<build>.<where>.<type> lines act only while the player drives that car type,
    // over the plain sim / debug.tweak lines
    std::map<int, std::map<std::string, float>> car_sim;
    std::map<int, std::vector<Tweak>> car_debug_tweaks;
};

std::map<std::string, float> g_sim;  // the last read file's sim.<name> lines (sim_value)
std::map<int, std::map<std::string, float>> g_car_sim;  // its <car>.sim.<name> lines

// a car type by its name or as car<n> (0 .. kMaxCarTypes-1), -1 none
int car_index(const std::string &name) {
    if (const int c = index_of(kCarTypes, kNumCarTypes, name); c >= 0) return c;
    if (name.size() > 3 && name.compare(0, 3, "car") == 0 && name.find_first_not_of("0123456789", 3) == std::string::npos) {
        const int c = std::atoi(name.c_str() + 3);
        return c < kMaxCarTypes ? c : -1;
    }
    return -1;
}

// `<where>.<type>` (a tweak line's or a watch line's) -> the tweak, false if it is not one
bool parse_where(const std::string &where, const std::string &type, Tweak &t) {
    if (type.size() != 1 || std::string("fihb").find(type[0]) == std::string::npos || where.empty()) return false;
    const std::size_t p = where.find('p');
    char *end = nullptr;
    t.at = static_cast<std::uint32_t>(std::strtoul(where.substr(0, p).c_str(), &end, 16));
    if (!end || *end) return false;
    if (p != std::string::npos) {
        t.indirect = true;
        t.offset = static_cast<std::uint32_t>(std::strtoul(where.substr(p + 1).c_str(), &end, 16));
        if (!end || *end) return false;
    }
    t.type = type[0];
    return true;
}

void add_tire(std::map<std::uint32_t, float> &out, int car, int axle, std::uint32_t field, float factor) {
    out[static_cast<std::uint32_t>(car) * kCarTypeInfoSize + kTires + static_cast<std::uint32_t>(axle) * kTireSize + field] = factor;
}

Tuning read_tuning() {
    Tuning t;
    const char *path = std::getenv("NFS_TUNING");
    if (!path || !*path) return t;
    std::ifstream in(path);
    if (!in) {
        std::fprintf(stderr, "[modern] NFS_TUNING=%s: cannot read it\n", path);
        return t;
    }
    // two passes: `all` lines, then the rest (a car's own line wins)
    std::vector<std::pair<std::string, float>> lines;
    std::string line;
    while (std::getline(in, line)) {
        if (const std::size_t hash = line.find('#'); hash != std::string::npos) line.resize(hash);
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = lower(trim(line.substr(0, eq)));
        const float value = native::exact::parse_float(trim(line.substr(eq + 1)).c_str());
        if (!key.empty()) lines.emplace_back(key, value);
    }
    std::stable_partition(lines.begin(), lines.end(), [](const auto &l) { return l.first.rfind("all.", 0) == 0; });
    int used = 0;
    for (const auto &[key, factor] : lines) {
        std::vector<std::string> part;
        for (std::size_t a = 0, b; a <= key.size(); a = b + 1) {
            b = key.find('.', a);
            if (b == std::string::npos) b = key.size();
            part.push_back(key.substr(a, b - a));
        }
        bool ok = false;
        if (part.size() == 2 && part[0] == "sim") {
            t.sim[part[1]] = factor, ok = true;
        } else if (part.size() == 1 && part[0] == "tweaks") {
            t.tweaks_on = factor != 0, ok = true;
        } else if (part.size() == 4 && part[0] == "tweak") {
            Tweak tw;
            if ((part[1] == "beta" || part[1] == "release") && parse_where(part[2], part[3], tw)) {
                tw.value = factor, ok = true;
                if ((part[1] == "release") == game::kRelease) t.tweaks.push_back(tw);
            }
        } else if (part.size() == 5 && part[0] == "debug" && part[1] == "tweak") {
            Tweak tw;
            if ((part[2] == "beta" || part[2] == "release") && parse_where(part[3], part[4], tw)) {
                tw.value = factor, ok = true;
                if ((part[2] == "release") == game::kRelease) t.debug_tweaks.push_back(tw);
            }
        } else if (part.size() == 3 && part[1] == "sim" && car_index(part[0]) >= 0) {
            t.car_sim[car_index(part[0])][part[2]] = factor, ok = true;
        } else if (part.size() == 6 && part[1] == "debug" && part[2] == "tweak" && car_index(part[0]) >= 0) {
            Tweak tw;
            if ((part[3] == "beta" || part[3] == "release") && parse_where(part[4], part[5], tw)) {
                tw.value = factor, ok = true;
                if ((part[3] == "release") == game::kRelease) t.car_debug_tweaks[car_index(part[0])].push_back(tw);
            }
        } else if (part.size() == 3 && (part[1] == "field" || part[1] == "set")) {
            const bool all = part[0] == "all";
            const int car = all ? -1 : car_index(part[0]);
            char *end = nullptr;
            const std::uint32_t off = static_cast<std::uint32_t>(std::strtoul(part[2].c_str(), &end, 16));
            if ((all || car >= 0) && end && !*end && off + 4 <= kCarTypeInfoSize && off % 4 == 0) {
                for (int c = all ? 0 : car; c <= (all ? kNumCarTypes - 1 : car); ++c)
                    (part[1] == "set" ? t.car_set : t.car)[static_cast<std::uint32_t>(c) * kCarTypeInfoSize + off] = factor;
                ok = true;
            }
        } else if (part.size() == 3 && part[0] == "surface") {
            const int terrain = index_of(kTerrains, kNumTerrains, part[1]);
            const std::uint32_t base = static_cast<std::uint32_t>(terrain) * kTerrainSize;
            if (terrain >= 0 && part[2] == "grip") {
                t.terrain[base + 0x20] = factor, t.terrain[base + 0x24] = factor, ok = true;
            } else if (terrain >= 0) {
                for (const Field &f : kTerrainFields)
                    if (part[2] == f.name) t.terrain[base + f.offset] = factor, ok = true;
            }
        } else if (part.size() == 2 || part.size() == 3) {
            const bool all = part[0] == "all";
            const int car = all ? -1 : car_index(part[0]);
            const std::string axle_name = part.size() == 3 ? part[1] : "both", field = part.back();
            const int axle_lo = axle_name == "rear" ? 1 : 0, axle_hi = axle_name == "front" ? 0 : 1;
            const bool axle_ok = axle_name == "front" || axle_name == "rear" || axle_name == "both";
            if ((all || car >= 0) && axle_ok) {
                for (int c = all ? 0 : car; c <= (all ? kNumCarTypes - 1 : car); ++c)
                    for (int axle = axle_lo; axle <= axle_hi; ++axle) {
                        if (field == "grip") {
                            add_tire(t.car, c, axle, 0xC, factor), add_tire(t.car, c, axle, 0x10, factor), ok = true;
                        } else {
                            for (const Field &f : kTireFields)
                                if (field == f.name) add_tire(t.car, c, axle, f.offset, factor), ok = true;
                        }
                    }
            }
        }
        if (ok)
            ++used;
        else
            std::fprintf(stderr, "[modern] NFS_TUNING: `%s` is not a known setting (ignored)\n", key.c_str());
    }
    t.read = true;
    g_sim = t.sim, g_car_sim = t.car_sim;
    std::fprintf(stderr, "[modern] NFS_TUNING=%s: %d settings (%zu car numbers, %zu car values, %zu surface numbers, %zu tweaks, %zu debug tweaks%s)\n",
                 path, used, t.car.size(), t.car_set.size(), t.terrain.size(), t.tweaks.size(), t.debug_tweaks.size(), t.tweaks_on ? "" : ", switched off");
    return t;
}

std::filesystem::file_time_type tuning_stamp() {
    const char *path = std::getenv("NFS_TUNING");
    std::error_code ec;
    return path ? std::filesystem::last_write_time(path, ec) : std::filesystem::file_time_type{};
}

// the game's own value at each tuned address, taken the first time it is seen (the array of car types is reloaded with
// the same values, so this stays right); then value = original * factor, every tick
std::map<std::uint32_t, std::uint32_t> g_original;

void write(std::uint32_t at, float factor) {
    auto [it, fresh] = g_original.try_emplace(at, 0u);
    if (fresh) it->second = guest::rd<std::uint32_t>(at);
    const float value = std::bit_cast<float>(it->second) * factor;
    const std::uint32_t word = std::bit_cast<std::uint32_t>(value);
    if (guest::rd<std::uint32_t>(at) != word) ps2::st32(at, word);
}

// an absolute value (a <car>.set line), the game's own kept in the same map so it goes back the same way
void write_value(std::uint32_t at, float value) {
    auto [it, fresh] = g_original.try_emplace(at, 0u);
    if (fresh) it->second = guest::rd<std::uint32_t>(at);
    const std::uint32_t word = std::bit_cast<std::uint32_t>(value);
    if (guest::rd<std::uint32_t>(at) != word) ps2::st32(at, word);
}

// the Tweaker's lines: the game's own value at each address (its first sight), as raw bytes of the line's size; the
// debug.tweak lines' own map (what was there before them: the game's value, or a plain tweak line's)
std::map<std::uint32_t, std::pair<char, std::uint32_t>> g_tweak_original, g_debug_tweak_original;

int size_of(char type) { return type == 'b' ? 1 : type == 'h' ? 2 : 4; }

std::uint32_t read_raw(std::uint32_t at, char type) {
    return type == 'b' ? guest::rd<std::uint8_t>(at) : type == 'h' ? guest::rd<std::uint16_t>(at) : guest::rd<std::uint32_t>(at);
}

void write_raw(std::uint32_t at, char type, std::uint32_t raw) {
    if (read_raw(at, type) == raw) return;
    if (type == 'b') ps2::st8(at, static_cast<std::uint8_t>(raw));
    else if (type == 'h') ps2::st16(at, static_cast<std::uint16_t>(raw));
    else ps2::st32(at, raw);
}

// main memory only (32 MB), aligned to the value's size; 0 for a pointer not set yet
std::uint32_t resolve(const Tweak &t) {
    std::uint32_t at = t.at;
    if (t.indirect) {
        if (at % 4 || at >= 0x2000000u) return 0;
        const std::uint32_t ptr = guest::rd<std::uint32_t>(at) & 0x1FFFFFFFu;
        if (!ptr) return 0;
        at = ptr + t.offset;
    }
    const int n = size_of(t.type);
    return at >= 0x100000u && at + n <= 0x2000000u && at % n == 0 ? at : 0;
}

std::uint32_t raw_of(const Tweak &t) {
    if (t.type == 'f') return std::bit_cast<std::uint32_t>(t.value);
    const auto v = static_cast<std::int32_t>(t.value);
    return t.type == 'b' ? static_cast<std::uint8_t>(v) : t.type == 'h' ? static_cast<std::uint16_t>(v) : static_cast<std::uint32_t>(v);
}

void restore_debug_tweaks() {
    for (const auto &[at, orig] : g_debug_tweak_original) write_raw(at, orig.first, orig.second);
    g_debug_tweak_original.clear();
}

void restore_tweaks() {
    restore_debug_tweaks();
    for (const auto &[at, orig] : g_tweak_original) write_raw(at, orig.first, orig.second);
}

void apply_tweak_list(const std::vector<Tweak> &list, std::map<std::uint32_t, std::pair<char, std::uint32_t>> &original) {
    for (const Tweak &tw : list) {
        const std::uint32_t at = resolve(tw);
        if (!at) continue;
        auto [it, fresh] = original.try_emplace(at, tw.type, 0u);
        if (fresh) it->second.second = read_raw(at, tw.type);
        write_raw(at, tw.type, raw_of(tw));
    }
}

void apply_tweaks(const Tuning &t) {
    if (!t.tweaks_on) return restore_tweaks();
    apply_tweak_list(t.tweaks, g_tweak_original);
}

std::string format_raw(char type, std::uint32_t raw) {
    char buf[48];
    if (type == 'f') std::snprintf(buf, sizeof buf, "%.9g", std::bit_cast<float>(raw));
    else if (type == 'b') std::snprintf(buf, sizeof buf, "%d", static_cast<int>(static_cast<std::uint8_t>(raw)));
    else if (type == 'h') std::snprintf(buf, sizeof buf, "%d", static_cast<int>(static_cast<std::int16_t>(raw)));
    else std::snprintf(buf, sizeof buf, "%d", static_cast<std::int32_t>(raw));
    const std::string s = buf;
    return s == "nan" || s == "inf" || s == "-inf" || s == "-nan" ? "null" : s;
}

// tweak_values.json for the page (NFS_TUNING_BASE's folder): each watched value, [current, the game's own]
void export_tweak_values() {
    const char *base = std::getenv("NFS_TUNING_BASE");
    if (!base || !*base) return;
    const std::filesystem::path dir = std::filesystem::path(base).parent_path();
    std::ifstream in(dir / "tweak_watch.txt");
    if (!in) return;
    const std::uint32_t array = guest::rd<std::uint32_t>(kCarTypeInfoArray);
    std::string json = std::string("{\"build\": \"") + (game::kRelease ? "release" : "beta") + "\", \"values\": {", line;
    bool first = true;
    while (std::getline(in, line)) {
        line = lower(trim(line));
        std::vector<std::string> part;
        for (std::size_t a = 0, b; a <= line.size(); a = b + 1) {
            b = line.find('.', a);
            if (b == std::string::npos) b = line.size();
            part.push_back(line.substr(a, b - a));
        }
        std::string now, own;
        Tweak tw;
        if (part.size() == 3 && part[0] == "car") {
            const int car = std::atoi(part[1].c_str());
            const std::uint32_t off = static_cast<std::uint32_t>(std::strtoul(part[2].c_str(), nullptr, 16));
            if (!array || car < 0 || car >= kMaxCarTypes || off + 4 > kCarTypeInfoSize || off % 4) continue;
            const std::uint32_t at = array + static_cast<std::uint32_t>(car) * kCarTypeInfoSize + off;
            const auto it = g_original.find(at);
            now = format_raw('f', guest::rd<std::uint32_t>(at));
            own = format_raw('f', it != g_original.end() ? it->second : guest::rd<std::uint32_t>(at));
        } else if (part.size() == 2 && parse_where(part[0], part[1], tw)) {
            const std::uint32_t at = resolve(tw);
            if (!at) continue;
            const auto it = g_tweak_original.find(at);
            now = format_raw(tw.type, read_raw(at, tw.type));
            own = format_raw(tw.type, it != g_tweak_original.end() ? it->second.second : read_raw(at, tw.type));
        } else {
            continue;
        }
        json += (first ? "\n \"" : ",\n \"") + line + "\": [" + now + ", " + own + "]";
        first = false;
    }
    json += "\n}}\n";
    const std::filesystem::path out = dir / "tweak_values.json", tmp = dir / "tweak_values.json.tmp";
    if (std::FILE *f = std::fopen(tmp.string().c_str(), "wb")) {
        std::fwrite(json.data(), 1, json.size(), f);
        std::fclose(f);
        std::error_code ec;
        std::filesystem::rename(tmp, out, ec);
    }
}

}  // namespace

// the mode is a runtime setting (MODERN_MODE_PLAN.md, "Switching"): NFS_MODE gives the starting mode; set_modern() is
// for the in-game selector (planned), which calls it at a safe point (the next race's load)
std::atomic<int> g_mode{-1};  // -1 not read yet, 0 Original, 1 Modern

// NFS_TUNING_BASE=<file> (Modern mode): the developers' own values, written once the game has loaded its car types (and
// again if the array moves), for the tuning page to show real numbers: per car type its front / rear tyre (slip angle,
// force scale, static / dynamic friction) and name, per surface its static / dynamic / rolling friction multipliers.
// Values the tuning has changed are taken from the kept originals, so this is always the game as shipped.
void export_base_values() {
    const char *path = std::getenv("NFS_TUNING_BASE");
    if (!path || !*path) return;
    static std::uint32_t written_for = 0;
    const std::uint32_t array = guest::rd<std::uint32_t>(kCarTypeInfoArray);
    if (!array || array == written_for) return;
    written_for = array;
    const auto original = [](std::uint32_t at) {
        const auto it = g_original.find(at);
        return std::bit_cast<float>(it != g_original.end() ? it->second : guest::rd<std::uint32_t>(at));
    };
    std::string json = "{\n \"cars\": {";
    char buf[512];
    for (int c = 0; c < kMaxCarTypes; ++c) {
        char name[33] = {};
        bool printable = true;
        for (std::uint32_t i = 0; i < 32; ++i) {
            const char ch = static_cast<char>(guest::rd<std::uint8_t>(array + static_cast<std::uint32_t>(c) * kCarTypeInfoSize + i));
            name[i] = ch == '"' || ch == '\\' ? '_' : ch;
            if (ch && (ch < 0x20 || ch > 0x7E)) printable = false;
        }
        if (c >= kNumCarTypes && (!native::new_cars::is_new_car(c) || !name[0] || !printable)) break;  // (our new car types, 64 up)
        json += c ? ",\n  " : "\n  ";
        if (c < kNumCarTypes) std::snprintf(buf, sizeof buf, "\"%s\": {\"name\": \"%s\"", kCarTypes[c], name);
        else std::snprintf(buf, sizeof buf, "\"car%d\": {\"name\": \"%s\"", c, name);
        json += buf;
        for (int axle = 0; axle < 2; ++axle) {
            const std::uint32_t tire = array + static_cast<std::uint32_t>(c) * kCarTypeInfoSize + kTires + static_cast<std::uint32_t>(axle) * kTireSize;
            std::snprintf(buf, sizeof buf, ", \"%s\": {\"slip_angle\": %.9g, \"force\": %.9g, \"static\": %.9g, \"dynamic\": %.9g}",
                          axle ? "rear" : "front", original(tire + 0x0), original(tire + 0x8), original(tire + 0xC), original(tire + 0x10));
            json += buf;
        }
        const std::uint32_t control = array + static_cast<std::uint32_t>(c) * kCarTypeInfoSize + kControl;
        std::snprintf(buf, sizeof buf, ", \"control\": {\"yaw_control\": %.9g, \"yaw_control_nfs\": %.9g, \"max_z_moment\": %.9g, \"max_z_moment_extreme\": %.9g}",
                      original(control + 0x10), original(control + 0x14), original(control + 0x18), original(control + 0x1C));
        json += buf;
        json += "}";
    }
    // the game's own classic / extreme constants (the same for every car)
    std::snprintf(buf, sizeof buf, "\n },\n \"modes\": {\"nfs_adjust\": %.9g, \"pilot_factor\": %.9g, \"pilot_speed_from\": %.9g, "
                  "\"pilot_speed_scale\": %.9g, \"extreme_engine_braking\": %.9g},", original(kNFSAdjust), original(kPilotFactor),
                  original(kPilotSpeedFrom), original(kPilotSpeedScale), original(kExtremeEngineBraking));
    json += buf;
    json += "\n \"surfaces\": {";
    for (int t = 0; t < kNumTerrains; ++t) {
        const std::uint32_t at = kTerrainTable + static_cast<std::uint32_t>(t) * kTerrainSize;
        std::snprintf(buf, sizeof buf, "%s\n  \"%s\": {\"static\": %.9g, \"dynamic\": %.9g, \"rolling\": %.9g}", t ? "," : "", kTerrains[t],
                      original(at + 0x20), original(at + 0x24), original(at + 0x28));
        json += buf;
    }
    json += "\n }\n}\n";
    const std::string tmp = std::string(path) + ".tmp";
    if (std::FILE *f = std::fopen(tmp.c_str(), "wb")) {
        std::fwrite(json.data(), 1, json.size(), f);
        std::fclose(f);
        ps2::os::replace_file(tmp, path);
        std::fprintf(stderr, "[modern] the developers' values written to %s\n", path);
    }
}

bool on() {
    int mode = g_mode.load();
    if (mode < 0) {
        const char *v = std::getenv("NFS_MODE");
        mode = v && std::string(v) == "modern" ? 1 : 0;
        if (native::release_build()) mode = 1;  // (cut 9, RELEASE_CUTS.md: Original is not in the release - always Modern)
        int expected = -1;
        if (g_mode.compare_exchange_strong(expected, mode)) {
            native::report_lines::log_build();  // (H169: the build's line in the log, before the mode's)
            if (mode) std::fprintf(stderr, "[modern] Modern mode (NFS_MODE=modern)\n");
            else if (std::getenv("NFS_TUNING")) std::fprintf(stderr, "[modern] NFS_TUNING is set but this is Original mode: ignored (NFS_MODE=modern)\n");
        }
        mode = g_mode.load();
    }
    return mode == 1;
}

// The handling modes (the lead, 2026-11-03): the game has two driving styles, Player::PlayerSettings.DrivingStyle (+0x1E,
// 0 classic / 1 extreme; the pause menu toggles it through ReplayManager::AddSpecialEvent(REPLAY_SPECIAL_EVENT_DRIVER_MODE,
// player number, style) so replays repeat it). Debug handling = extreme + the tuning file, for the player's car type only.
// In Modern mode, D-pad down switches extreme <-> debug (host/window.cpp passes it as debug key bit 11).
constexpr std::uint32_t kReplayManager = game::pReplayManager;   // ReplayManager * (gp - 0x5848)
constexpr std::uint32_t kAddSpecialEvent = game::ReplayManager_AddSpecialEvent;
constexpr std::uint32_t kDriverModeEvent = 1;          // REPLAY_SPECIAL_EVENT_DRIVER_MODE
std::atomic<bool> g_debug_handling{false};

void set_modern(bool modern) {
    on();  // the starting mode first
    if (g_mode.exchange(modern ? 1 : 0) != (modern ? 1 : 0))
        std::fprintf(stderr, "[modern] %s mode from now on\n", modern ? "Modern" : "Original");
}

void apply_tuning() {
    // live tuning: the file is read again when it changes (checked about once a second); a number no longer in it goes
    // back to the game's own value
    static Tuning tuning;
    static std::filesystem::file_time_type stamp;
    static bool loaded = false;
    static unsigned ticks = 0;
    if (!on()) {
        // back in Original: every number the tuning or the tweaks changed gets the game's own value again, exactly
        restore_tweaks();
        for (const auto &[at, word] : g_original)
            if (guest::rd<std::uint32_t>(at) != word) ps2::st32(at, word);
        return;
    }
    export_base_values();
    if (!loaded) {
        tuning = read_tuning(), stamp = tuning_stamp(), loaded = true;
    } else if (++ticks % 60 == 0) {
        if (const auto now = tuning_stamp(); now != stamp) {
            stamp = now;
            tuning = read_tuning();
            restore_tweaks();
            for (const auto &[at, word] : g_original)
                if (guest::rd<std::uint32_t>(at) != word) ps2::st32(at, word);
        }
        export_tweak_values();
    }
    apply_tweaks(tuning);  // (the Tweaker's knobs: whenever Modern mode is on)
    if (!g_debug_handling.load()) {
        restore_debug_tweaks();
        for (const auto &[at, word] : g_original)
            if (guest::rd<std::uint32_t>(at) != word) ps2::st32(at, word);
        return;
    }
    // the player's car's own debug tweaks over the plain ones; another car: everything put back first, then applied again
    static int tweaked_car = -2;
    const int own_car = player_car_index();
    if (own_car != tweaked_car) {
        restore_debug_tweaks(), tweaked_car = own_car;
        const auto c = tuning.car_debug_tweaks.find(own_car);
        const auto m = g_car_sim.find(own_car);
        if (own_car >= 0) std::fprintf(stderr, "[modern] Debug handling for car type %d: %zu own tweaks, %zu own sim lines\n", own_car,
                                        c == tuning.car_debug_tweaks.end() ? 0 : c->second.size(), m == g_car_sim.end() ? 0 : m->second.size());
    }
    if (tuning.tweaks_on) apply_tweak_list(tuning.debug_tweaks, g_debug_tweak_original);  // (after the plain ones: they win)
    if (tuning.tweaks_on && tuning.car_debug_tweaks.count(own_car)) apply_tweak_list(tuning.car_debug_tweaks.at(own_car), g_debug_tweak_original);
    if (tuning.car.empty() && tuning.car_set.empty() && tuning.terrain.empty()) return;
    for (const auto &[offset, factor] : tuning.terrain) write(kTerrainTable + offset, factor);
    // the car types' array is loaded by the game: wait for it, and forget the originals if it moves
    static std::uint32_t seen_array = 0;
    const std::uint32_t array = guest::rd<std::uint32_t>(kCarTypeInfoArray);
    if (!array) return;
    if (array != seen_array) {
        if (seen_array)
            for (auto it = g_original.begin(); it != g_original.end();)
                it = it->first >= seen_array && it->first < seen_array + kMaxCarTypes * kCarTypeInfoSize ? g_original.erase(it) : std::next(it);
        seen_array = array;
        char name[33] = {};  // CarTypeInfo::CarTypeName, to see the array is the one we think
        for (std::uint32_t i = 0; i < 32; ++i) name[i] = static_cast<char>(guest::rd<std::uint8_t>(array + 13 * kCarTypeInfoSize + i));
        std::fprintf(stderr, "[modern] car types at %08X (car type 13: %s)\n", array, name);
    }
    // only the player's car type: Player::MyCar (+4) -> Car::pCarTypeInfo (+0xC), an entry of the array
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index());
    const std::uint32_t car = player ? guest::rd<std::uint32_t>(player + 4) : 0;
    const std::uint32_t info = car ? guest::rd<std::uint32_t>(car + 0xC) : 0;
    if (info < array || info >= array + kMaxCarTypes * kCarTypeInfoSize) return;
    const std::uint32_t own = (info - array) / kCarTypeInfoSize;
    for (const auto &[offset, factor] : tuning.car)
        if (offset / kCarTypeInfoSize == own) write(array + offset, factor);
    for (const auto &[offset, value] : tuning.car_set)
        if (offset / kCarTypeInfoSize == own) write_value(array + offset, value);
    for (auto it = g_original.begin(); it != g_original.end(); ++it)  // another type tuned before (the player changed car)
        if (it->first >= array && it->first < array + kMaxCarTypes * kCarTypeInfoSize && (it->first - array) / kCarTypeInfoSize != own &&
            guest::rd<std::uint32_t>(it->first) != it->second)
            ps2::st32(it->first, it->second);
}

bool debug_handling() { return g_debug_handling.load(); }

int player_car_index() {
    const std::uint32_t array = guest::rd<std::uint32_t>(kCarTypeInfoArray);
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index());
    const std::uint32_t car = player ? guest::rd<std::uint32_t>(player + 4) : 0;
    const std::uint32_t info = car ? guest::rd<std::uint32_t>(car + 0xC) : 0;
    if (!array || info < array || info >= array + kMaxCarTypes * kCarTypeInfoSize) return -1;
    return static_cast<int>((info - array) / kCarTypeInfoSize);
}

std::string player_car_key() {
    const std::uint32_t array = guest::rd<std::uint32_t>(kCarTypeInfoArray);
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index());
    const std::uint32_t car = player ? guest::rd<std::uint32_t>(player + 4) : 0;
    const std::uint32_t info = car ? guest::rd<std::uint32_t>(car + 0xC) : 0;
    if (!array || info < array || info >= array + kMaxCarTypes * kCarTypeInfoSize) return {};
    const int own = static_cast<int>((info - array) / kCarTypeInfoSize);
    return own < kNumCarTypes ? kCarTypes[own] : "car" + std::to_string(own);
}

float sim_value(const char *name) { return sim_value_or(name, 0.0f); }

float sim_value_or(const char *name, float fallback) {
    if (!g_debug_handling.load() || !on()) return 0.0f;
    if (const auto car = g_car_sim.find(player_car_index()); car != g_car_sim.end())  // (the player's car's own line first)
        if (const auto own = car->second.find(name); own != car->second.end()) return own->second;
    const auto it = g_sim.find(name);
    return it == g_sim.end() ? fallback : it->second;
}

int handling() {
    if (g_debug_handling.load()) return 2;
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index());
    return player && guest::rd<std::int8_t>(player + game::Player_DrivingStyle) ? 1 : 0;  // Player::PlayerSettings.DrivingStyle
}

void set_debug_handling(bool debug) { g_debug_handling = debug && !native::release_build(); }  // (cut 3: never in the release)

// H50: the game's style through the replay event the pause menu uses (only when it changes: extreme <-> debug is the same
// style), the debug flag beside it
void set_handling(ps2::Cpu &c, int mode) {
    if (!on()) return;
    if (mode == 2 && native::release_build()) mode = 1;  // (cut 3, RELEASE_CUTS.md: no Debug handling in the release)
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index()), replay = guest::rd<std::uint32_t>(kReplayManager);
    if (!player || !replay) return;
    const int style = mode == 0 ? 0 : 1;
    if (guest::rd<std::int8_t>(player + game::Player_DrivingStyle) != style) {
        const ps2::Cpu saved = c;
        ps2::NoUnwind hold;
        c.r[4].sd[0] = static_cast<std::int32_t>(replay);
        c.r[5].sd[0] = kDriverModeEvent;
        c.r[6].sd[0] = static_cast<std::int32_t>(guest::rd<std::uint32_t>(player + 0x10));  // Player::PlayerNumber
        c.r[7].sd[0] = style;
        ps2::call(c, kAddSpecialEvent, 32);
        c = saved;
    }
    g_debug_handling = mode == 2;
    static const char *const names[3] = {"classic", "extreme", "debug (extreme + tuning)"};
    std::fprintf(stderr, "[modern] handling: %s\n", names[mode]);
}

// D-pad down in a race: extreme <-> debug (the lead 2026-11-25: "make the ingame dpad down switch from extreme to debug";
// classic <-> debug before). From classic it goes to debug.
void switch_handling(ps2::Cpu &c) { set_handling(c, handling() == 2 ? 1 : 2); }

void auto_debug_handling(ps2::Cpu &c, bool in_race) {
    static const bool want = [] { const char *e = std::getenv("NFS_DEBUG_HANDLING"); return e && *e == '1' && !native::release_build(); }();
    static bool done = false;
    if (want && on() && !g_debug_handling.load() && !in_race) g_debug_handling = true;  // (before the race loads: its setup sees the values)
    if (!in_race) done = false;
    if (!want || !on() || !in_race || done) return;
    done = true;
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index());
    if (handling() != 2 || (player && guest::rd<std::int8_t>(player + game::Player_DrivingStyle) != 1)) set_handling(c, 2);  // (the style too)
}

}  // namespace native::modern_mode

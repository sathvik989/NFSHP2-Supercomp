// The handling panel (the lead 2026-11-25: "give me a menu tab in the pause menu to adjust those values"). Modern mode, in
// a race, with the pause menu up: L1 opens a panel over it (drawn by hud_label.cpp in the game's font) listing the
// handling values of the tuning file (NFS_TUNING: tuning/extreme_plus.txt, tuning/sim_corvette.txt), for the player's car
// type. While it is open the game sees the first controller with nothing pressed (ps2::set_pad_capture):
//   L2 / R2    the tab before / after (Grip, Acceleration, Braking, Trail braking, Chassis, Elevation, Misc)
//   Up / Down  pick a value       Left / Right  change it (held: repeats)      Cross  a switch on / off
//   Square     the game's own value (the line taken out of the file)            L1 / Circle / Start  close
// Each change rewrites the tuning file (the line's value replaced, a new line appended, or the line taken out); the game
// reads the file again within a second (modern_mode::apply_tuning) and a value taken out goes back to the game's own. So
// the changes are live and stay for the next run. The car lines (<car>.*) and the sim lines act in Debug handling only
// (D-pad down: Extreme <-> Debug); the panel says which handling is on. Original mode: nothing.

#include "exact_parse.hpp"
#include "tuning_panel.hpp"
#include "release_build.hpp"
#include "photo_mode.hpp"

#include "car_changer.hpp"
#include "hud_label.hpp"
#include "modern_mode.hpp"
#include "players.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"

#include "ps2/native.hpp"
#include "ps2/rt_stats.hpp"

#include "ps2/system.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace native::tuning_panel {

namespace {

// a value of the panel: its tuning file key(s) ("{car}" = the player's car type), its range and step; `start` is where
// Left / Right begin from the game's own value; a switch is on with `on_value`, off = the line taken out
// a value of the panel: its tuning file key(s) ("{car}" = the player's car type); shown in plain units (show: the file's
// number -> the shown one, file: back), its range and step in the shown units; a switch is on with `on_value`, off = the
// line taken out. The game's own value (the line not in the file) is shown as "game (<value>)": read from the car's data
// / the game's global when the key is a set / tweak line (the file never had it), else `start`
struct Item {
    const char *label;
    std::vector<std::string> keys;
    float lo = 0, hi = 0, step = 0, start = 0;  // (shown units; start: the game's own, shown, for multipliers / sim lines)
    bool toggle = false;
    float on_value = 1.0f;
    int decimals = 0;
    float (*show)(float) = nullptr;  // file -> shown (nullptr: the same)
    float (*file)(float) = nullptr;  // shown -> file
    int tab = 0;                     // its tab (kTabs)
};

// the tabs (the lead 2026-11-25: "menu tabs that neatly organise the options? like acceleration, braking, elevation, misc")
constexpr const char *kTabs[] = {"Grip", "Acceleration", "Braking", "Trail braking", "Chassis", "Elevation", "Misc"};
constexpr int kTabCount = static_cast<int>(sizeof kTabs / sizeof kTabs[0]);

float g_izz = 6.19f;  // the player's car's yaw inertia (CarTypeInfo Body.InertiaTensor zz, +0x218), t m^2
float g_front_x = 1.318f, g_rear_x = -1.363f;  // the player's car's front / rear axle x (CarTypeInfo Wheels[0] / [3].Position[0])

float pct(float v) { return v * 100.0f; }
float unpct(float v) { return v / 100.0f; }
// PhysicsCar::Calibrate: each rear spring carries W x a, a = (front x - CoG.x) / (front x - rear x) / 2: the rear axle's
// share of the weight = (front x - CoG.x) / (front x - rear x)
float rear_share(float cog) { return 100.0f * (g_front_x - cog) / (g_front_x - g_rear_x); }
float cog_of(float share) { return g_front_x - share / 100.0f * (g_front_x - g_rear_x); }
// BrakeSettings: front 1, rear r: the front's share 1 / (1 + r)
float front_bias(float rear) { return 100.0f / (1.0f + rear); }
float rear_of(float front) { return 100.0f / front - 1.0f; }
// Control.MaxZMomentAccExtreme (+0x31C, kN m: RigidBody MaxMomentZ, the cap on the yaw moment) shown as the yaw
// acceleration it allows: / Izz, deg/s^2 (0: none)
float yaw_acc(float m) { return m / g_izz * 57.29578f; }
float yaw_moment(float a) { return a * g_izz / 57.29578f; }
float kg(float t) { return t * 1000.0f; }
float tonnes(float k) { return k / 1000.0f; }
float steer_pct(float v) { return v / 9.0f * 100.0f; }  // (SteeringSpeed: the game's 9)
float steer_of(float p) { return p * 9.0f / 100.0f; }
// sim.downforce = the speed (m/s) at which it equals the game's; shown: % of the game's at 100 mph (44.7 m/s)
float df_pct(float ref) { return ref > 0 ? 4470.0f / ref : 0.0f; }
float df_ref(float p) { return p > 0 ? 4470.0f / p : 600.0f; }
float fade_pct(float s) { return s * 60.0f; }  // (sim.brake_fade strength 1: up to 60 % lost)
float fade_of(float p) { return p / 60.0f; }

std::vector<Item> items() {
    std::vector<Item> v;
    int t = 0;
    const auto add = [&](Item it) { it.tab = t, v.push_back(it); };
    const std::vector<std::string> torque = {"{car}.field.2c0", "{car}.field.2c4", "{car}.field.2c8", "{car}.field.2cc", "{car}.field.2d0",
                                             "{car}.field.2d4", "{car}.field.2d8", "{car}.field.2dc", "{car}.field.2e0"};
    t = 0;  // Grip
    add({"Grip  pct", {"{car}.grip"}, 40, 200, 5, 100, false, 1, 0, pct, unpct});
    add({"Sim tyre  Pacejka", {"{car}.sim.tyre"}, 0, 0, 0, 0, true});
    add({"Tyre slides past  pct slip", {"{car}.sim.slip"}, 2, 40, 1, 0, false, 1, 0, pct, unpct});
    add({"Load sensitivity  pct", {"{car}.sim.load"}, 0, 50, 5, 0, false, 1, 0, pct, unpct});
    add({"Downforce at 100 mph  pct", {"{car}.sim.downforce"}, 10, 150, 5, 100, false, 1, 0, df_pct, df_ref});
    t = 1;  // Acceleration
    add({"Engine power  pct", torque, 30, 200, 5, 100, false, 1, 0, pct, unpct});
    add({"Engine braking  pct", {"{car}.field.2e4", "{car}.field.2e8", "{car}.field.2ec"}, 0, 100, 5, 100, false, 1, 0, pct, unpct});
    add({"Traction control", {"{car}.sim.tc"}, 0, 0, 0, 0, true});
    add({"4WD centre coupling", {"{car}.sim.centre"}, 0.5f, 6, 0.5f, 0, false, 1, 1});
    add({"Speed limiter off", {"{car}.set.320"}, 0, 0, 0, 0, true, 0.0f});
    t = 2;  // Braking
    if constexpr (game::kRelease)  // BrakeSettings[4] (release 0x2F0500: front 1 1, rear 0.6 0.6): the real brake split
        add({"Brake bias to front  pct", {"{car}.debug.tweak.release.2f0508.f", "{car}.debug.tweak.release.2f050c.f"}, 40, 80, 1, 0, false, 1, 0, front_bias, rear_of});
    add({"ABS", {"{car}.sim.abs"}, 0, 0, 0, 0, true});
    add({"Brake fade max loss  pct", {"{car}.sim.brake_fade"}, 5, 95, 5, 0, false, 1, 0, fade_pct, fade_of});
    t = 3;  // Trail braking
    add({"Exit grip boost  pct", {"{car}.sim.exit_grip"}, 0, 100, 5, 0, false, 1, 0, pct, unpct});
    add({"Boost needs full brake for  s", {"{car}.sim.exit_brake"}, 0.1f, 1.5f, 0.05f, 0.4f, false, 1, 2});
    t = 4;  // Chassis
    add({"Weight on rear axle  pct", {"{car}.set.110"}, 25, 65, 1, 0, false, 1, 0, rear_share, cog_of});
    add({"Mass  kg", {"{car}.set.1e0"}, 800, 2500, 25, 0, false, 1, 0, kg, tonnes});
    add({"CoG height  m", {"{car}.set.118"}, 0.1f, 0.8f, 0.02f, 0, false, 1, 2});
    add({"Yaw inertia  t m2", {"{car}.set.218"}, 1.5f, 10, 0.25f, 0, false, 1, 2});
    add({"Max yaw rate  deg/s  0 off", {"{car}.sim.max_yaw"}, 0, 200, 5, 0, false, 1, 0});
    add({"Max yaw accel  deg/s2  0 off", {"{car}.set.31c"}, 0, 600, 10, 0, false, 1, 0, yaw_acc, yaw_moment});
    add({"Front anti-roll bar", {"{car}.set.240"}, 0, 300, 3, 0, false, 1, 0});
    add({"Rear anti-roll bar", {"{car}.set.260"}, 0, 300, 3, 0, false, 1, 0});
    t = 5;  // Elevation
    add({"Slope rear grip downhill  pct", {"{car}.sim.slope_grip"}, 0, 100, 10, 100, false, 1, 0, pct, unpct});
    add({"Slope rear grip uphill  pct", {"{car}.sim.slope_grip_up"}, 0, 100, 10, 100, false, 1, 0, pct, unpct});
    t = 6;  // Misc
    if constexpr (game::kRelease) add({"Steering speed  pct", {"{car}.debug.tweak.release.330110.f"}, 20, 250, 5, 100, false, 1, 0, steer_pct, steer_of});
    return v;
}

struct Line {
    std::string text, key;  // key empty: a comment or blank line
};

std::string trim(const std::string &s) {
    const std::size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

std::vector<Line> read_file(const std::string &path) {
    std::vector<Line> lines;
    std::ifstream in(path);
    for (std::string t; std::getline(in, t);) {
        Line l{t, {}};
        const std::string body = trim(t.substr(0, t.find('#')));
        if (const std::size_t eq = body.find('='); eq != std::string::npos) l.key = trim(body.substr(0, eq));
        lines.push_back(l);
    }
    return lines;
}

bool value_of(const std::vector<Line> &lines, const std::string &key, float &out) {
    for (const Line &l : lines)
        if (l.key == key) {
            const std::string body = trim(l.text.substr(0, l.text.find('#')));
            out = native::exact::parse_float(body.substr(body.find('=') + 1).c_str());
            return true;
        }
    return false;
}

std::string number(float v, int decimals) {
    char b[32];
    std::snprintf(b, sizeof b, "%.*f", decimals > 2 ? decimals : 4, v);
    std::string s = b;  // (enough digits for the file; trailing zeros off)
    if (s.find('.') != std::string::npos) {
        while (s.back() == '0') s.pop_back();
        if (s.back() == '.') s.pop_back();
    }
    return s;
}

// the line for `key` set to `text` (empty: taken out); the file written beside and renamed in (the game never reads half)
void write_value(const std::string &path, const std::string &key, const std::string &text) {
    std::vector<Line> lines = read_file(path);
    bool done = false;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].key != key) continue;
        if (text.empty()) {
            lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            const std::size_t hash = lines[i].text.find('#');
            lines[i].text = key + " = " + text + (hash == std::string::npos ? std::string() : "   " + lines[i].text.substr(hash));
        }
        done = true;
        break;
    }
    if (!done && !text.empty()) {
        bool header = false;
        for (const Line &l : lines) header = header || l.text.find("# (the game's handling panel)") != std::string::npos;
        if (!header) lines.push_back({"", {}}), lines.push_back({"# (the game's handling panel)", {}});
        lines.push_back({key + " = " + text, key});
    }
    const std::string temp = path + ".panel";
    {
        std::ofstream out(temp, std::ios::trunc);
        for (const Line &l : lines) out << l.text << '\n';
    }
    std::error_code ec;
    std::filesystem::rename(temp, path, ec);
}

std::string expand(const std::string &key, const std::string &car) {
    std::string k = key;
    if (const std::size_t p = k.find("{car}"); p != std::string::npos) k.replace(p, 5, car);
    return k;
}

constexpr std::uint16_t kL2 = 1u << 8, kR2 = 1u << 9;
constexpr std::uint16_t kUp = 1u << 4, kRight = 1u << 5, kDown = 1u << 6, kLeft = 1u << 7, kStart = 1u << 3, kL1 = 1u << 10;
constexpr std::uint16_t kCircle = 1u << 13, kCross = 1u << 14, kSquare = 1u << 15;

struct State {
    bool open = false, releasing = false;  // releasing: closed, the pad still held from the game until its buttons are up
    int tab = 0, lit = 0, held_frames = 0;  // lit: the row within the tab
    std::uint16_t last = 0;
    std::vector<Item> items;
    std::vector<int> set;      // per item: 1 = in the file
    std::vector<float> value;  // per item: the file's value (or the start)
    std::vector<float> game;   // per item: the game's own, shown
    std::vector<int> known;    // per item: the game's own read (a set / tweak line seen out of the file once)
} g;

bool paused() {
    const std::uint32_t menu = guest::rd<std::uint32_t>(game::pPauseMenu);
    return menu && guest::rd<std::uint32_t>(menu) != 0;  // (PauseMenu::State: ePAUSE_NOT_PAUSED 0)
}

float shown(const Item &it, float file_value) { return it.show ? it.show(file_value) : file_value; }

// the game's own value of a set / tweak line, read from memory (only while the line is not in the file: then memory holds
// the game's); NaN when the key is neither
float game_value(const std::string &key, std::uint32_t cti) {
    std::uint32_t at = 0;
    if (const std::size_t p = key.find(".set."); p != std::string::npos && cti) at = cti + static_cast<std::uint32_t>(std::strtoul(key.c_str() + p + 5, nullptr, 16));
    else if (const std::size_t q = key.find("debug.tweak.release."); q != std::string::npos) at = static_cast<std::uint32_t>(std::strtoul(key.c_str() + q + 20, nullptr, 16));
    if (!at) return std::nanf("");
    return std::bit_cast<float>(guest::rd<std::uint32_t>(at));
}

void load(const std::string &path, const std::string &car) {
    const std::vector<Line> lines = read_file(path);
    // the player's CarTypeInfo (Player::MyCar +4 -> Car::pCarTypeInfo +0xC): its axles for the weight split
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index()), pcar = player ? guest::rd<std::uint32_t>(player + 4u) : 0u;
    const std::uint32_t cti = pcar ? guest::rd<std::uint32_t>(pcar + 0xCu) : 0u;
    if (cti) g_front_x = std::bit_cast<float>(guest::rd<std::uint32_t>(cti + 0x120u)), g_rear_x = std::bit_cast<float>(guest::rd<std::uint32_t>(cti + 0x180u)),
             g_izz = std::bit_cast<float>(guest::rd<std::uint32_t>(cti + 0x218u));
    g.set.assign(g.items.size(), 0), g.value.assign(g.items.size(), 0.0f), g.game.assign(g.items.size(), 0.0f);
    if (g.known.size() != g.items.size()) g.known.assign(g.items.size(), 0);
    for (std::size_t i = 0; i < g.items.size(); ++i) {
        Item &it = g.items[i];
        float v = 0;
        const std::string key = expand(it.keys[0], car);
        if (value_of(lines, key, v)) g.set[i] = 1, g.value[i] = v;
        const bool from_memory = !std::isnan(game_value(key, cti));
        if (!g.set[i] && from_memory) it.start = shown(it, game_value(key, cti)), g.known[i] = 1;  // (the game's, shown)
        if (!from_memory) g.known[i] = 1;  // (a multiplier / sim line: the game's is `start`)
        g.game[i] = it.start;
        if (!g.set[i]) g.value[i] = it.file ? it.file(it.start) : it.start;
    }
}

void store(const std::string &path, const std::string &car, std::size_t i) {
    const Item &it = g.items[i];
    const std::string text = g.set[i] ? number(it.toggle ? it.on_value : g.value[i], 4) : std::string();
    for (const std::string &k : it.keys) write_value(path, expand(k, car), text);
    std::fprintf(stderr, "[panel] %s: %s\n", it.label, text.empty() ? "the game's" : text.c_str());
}

// NFS_PANEL_SCRIPT="<frame>:<button> ..." (test runs, no window pad): buttons held for 2 frames at those frames, as the
// host's (button names: up down left right l1 l2 r2 cross circle square start)
std::uint16_t scripted() {
    static const std::vector<std::pair<std::uint64_t, std::uint16_t>> list = [] {
        std::vector<std::pair<std::uint64_t, std::uint16_t>> v;
        const char *e = std::getenv("NFS_PANEL_SCRIPT");
        std::istringstream in(e ? e : "");
        const std::pair<const char *, std::uint16_t> names[] = {{"up", kUp}, {"down", kDown}, {"left", kLeft}, {"right", kRight}, {"l1", kL1},
                                                                {"cross", kCross}, {"circle", kCircle}, {"square", kSquare}, {"start", kStart},
                                                                {"l2", kL2}, {"r2", kR2}};
        for (std::string w; in >> w;)
            if (const std::size_t c = w.find(':'); c != std::string::npos)
                for (const auto &[n, bit] : names)
                    if (w.substr(c + 1) == n) v.push_back({std::strtoull(w.c_str(), nullptr, 10), bit});
        return v;
    }();
    std::uint16_t b = 0;
    const std::uint64_t f = ps2::frame_count();
    for (const auto &[at, bit] : list)
        if (f >= at && f < at + 2) b |= bit;
    return b;
}

}  // namespace

bool is_open() { return g.open || g.releasing; }

void tick() {
    if (!native::modern_mode::on()) return;
    const char *file = std::getenv("NFS_TUNING");
    const std::uint32_t player = guest::rd<std::uint32_t>(native::players::by_index());
    const std::uint16_t now = static_cast<std::uint16_t>(ps2::host_buttons() | scripted()), pressed = static_cast<std::uint16_t>(now & ~g.last);
    g.last = now;
    if (g.releasing && !now) g.releasing = false, ps2::set_pad_capture(false);
    if (!player || !paused() || native::photo_mode::active()) {  // (H119: not over photo mode)
        if (g.open || g.releasing) g.open = g.releasing = false, ps2::set_pad_capture(false);
        return;
    }
    const std::string car = native::modern_mode::player_car_key();
    if (!g.open) {
        if (g.releasing || !(pressed & kL1) || native::car_changer::is_open() || ps2::lan_by_steps()) return;  // (not in a LAN race)
        if (native::release_build()) return;  // (cut 5, RELEASE_CUTS.md: no handling panel in the release)
        g.open = true, ps2::set_pad_capture(true);
        if (g.items.empty()) g.items = items();
        if (file) load(file, car);
        return;
    }
    if (pressed & (kL1 | kCircle | kStart)) {
        g.open = false, g.releasing = true;  // (the capture ends when the closing button is up: the game never sees it)
        return;
    }
    // L2 / R2: the tab before / after (the row back to its first)
    if (pressed & (kL2 | kR2)) g.tab = (g.tab + (pressed & kR2 ? 1 : kTabCount - 1)) % kTabCount, g.lit = 0;
    std::vector<std::size_t> rows;  // the tab's items
    for (std::size_t i = 0; i < g.items.size(); ++i)
        if (g.items[i].tab == g.tab) rows.push_back(i);
    const int n = static_cast<int>(rows.size());
    if (n > 0 && (pressed & kUp)) g.lit = (g.lit + n - 1) % n;
    if (n > 0 && (pressed & kDown)) g.lit = (g.lit + 1) % n;
    if (g.lit >= n) g.lit = 0;
    // Left / Right: once, then every 4th frame after 20 held
    const std::uint16_t lr = now & (kLeft | kRight);
    g.held_frames = lr ? g.held_frames + 1 : 0;
    const bool step = (pressed & (kLeft | kRight)) || (g.held_frames > 20 && g.held_frames % 4 == 0);
    if (file && n > 0) {
        const std::size_t i = rows[static_cast<std::size_t>(g.lit)];
        Item &it = g.items[i];
        if (it.toggle && (pressed & (kCross | kLeft | kRight))) {
            g.set[i] = !g.set[i];
            store(file, car, i);
        } else if (!it.toggle && step && lr) {
            float d = g.set[i] || g.known[i] ? shown(it, g.value[i]) : (it.lo + it.hi) / 2;
            d += (now & kRight ? it.step : -it.step);
            d = std::clamp(std::round(d / it.step) * it.step, it.lo, it.hi);
            g.value[i] = it.file ? it.file(d) : d, g.set[i] = 1;
            store(file, car, i);
        } else if (pressed & kSquare) {
            g.set[i] = 0, g.value[i] = it.file ? it.file(it.start) : it.start;
            store(file, car, i);
        }
    }
    hud_label::Panel p;
    const int mode = native::modern_mode::handling();
    // the title: the tab and where it is among them, the handling that is on
    char title[64];
    std::snprintf(title, sizeof title, "%s   tab %d of %d   %s", kTabs[g.tab], g.tab + 1, kTabCount,
                  mode == 2 ? "Debug" : mode == 1 ? "Extreme  acts in Debug" : "Classic  acts in Debug");
    p.title = title;
    if (!file) p.rows.push_back("No tuning file (NFS_TUNING)");
    for (std::size_t r = 0; file && r < rows.size(); ++r) {
        const std::size_t i = rows[r];
        const Item &it = g.items[i];
        char b[40];
        if (it.toggle) std::snprintf(b, sizeof b, "%s", g.set[i] ? "ON" : "off");
        else if (!g.set[i] && !g.known[i]) std::snprintf(b, sizeof b, "game");
        else if (!g.set[i]) std::snprintf(b, sizeof b, "game  %.*f", it.decimals, static_cast<double>(g.game[i]));
        else std::snprintf(b, sizeof b, "%.*f", it.decimals, static_cast<double>(shown(it, g.value[i])));
        p.rows.push_back(it.label), p.values.push_back(b);
    }
    p.lit = file ? g.lit : -1;
    p.help = "L2 R2 tab   Up Down pick   Left Right change";
    p.help2 = "Cross on off   Square game value   L1 close";
    hud_label::set_panel(p);
}

}  // namespace native::tuning_panel

// (H159) the lighting studio's knobs (studio.hpp, STUDIO_DESIGN.md): one table here, written out as knobs.json for the page to build its
// sliders from, so the two cannot differ. Modern mode only; the Graphics menu's switches stay above them (a knob of a part that is off
// does nothing).
#include "studio.hpp"
#include "paths.hpp"
#include "test_maps.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>

#include "game/game.hpp"
#include "guest_types.hpp"
#include "modern_mode.hpp"

namespace native::studio {
namespace {

struct Row {
    const char *name, *group, *title, *help, *unit;
    float low, high, step, unset;  // as the file and the page have them
    float scale;                   // x this: as the renderer has it
    const char *env;               // a switch that fixes it for a run (tests), in the renderer's unit
};
constexpr std::size_t kCount = static_cast<std::size_t>(Knob::count);
const std::array<Row, kCount> kRows = {{
    {"reflect_strength", "Reflections", "Strength", "How much of the reflection lies on the paint. 0: none.", "%", 0, 300, 5, 100, 0.01f, nullptr},
    {"reflect_brightness", "Reflections", "Brightness", "Lifts or lowers the darker parts of what is reflected; white stays white.", "%", 30, 300, 5, 100, 0.01f, nullptr},
    {"reflect_contrast", "Reflections", "Contrast", "More: bright things stand out against dark ones.", "%", 30, 250, 5, 100, 0.01f, nullptr},
    {"reflect_colour", "Reflections", "Colour", "0: grey reflections, 100: the world's own colours.", "%", 0, 250, 5, 100, 0.01f, nullptr},
    {"reflect_paint", "Reflections", "Car paint in it", "How far a reflection takes the car's own colour.", "%", 0, 100, 1, 8, 0.01f, "NFS_RT_REFLECT_TINT"},
    {"reflect_reach", "Reflections", "Reach", "How far away things are still reflected; past it only the sky.", "m", 20, 2000, 20, 2000, 1.0f, "NFS_RT_REFLECT_REACH"},
    {"car_bake", "Car light", "Baked light", "How far the paint takes the colour of the baked light round the car. 0: EA's light alone.", "%", 0, 400, 5, 100, 0.01f, nullptr},
    // (the lead, 2026-12-16: "they just dont look like headlights more like torchlights ... a spread, spread intensity curve, throw distance, throw
    // intensity curve ... something simple and close to realistic ranges"; a low beam: 30 - 60 degrees wide, flat on top, 60 - 80 m)
    {"head_light", "Headlights", "Brightness", "How bright the beams are. Two beams on one place count as the brighter one.", "%", 0, 300, 5, 100, 0.01f, nullptr},
    {"head_spread", "Headlights", "Spread", "How wide the beam is, from edge to edge. A real low beam: 30 to 60.", "deg", 10, 110, 2, 40, 1.0f, nullptr},
    {"head_spread_fade", "Headlights", "Spread fade", "0: as bright at the sides as in the middle. 100: bright in the middle, soft sides.", "%", 0, 100, 5, 50, 0.01f, nullptr},
    {"head_throw", "Headlights", "Throw", "How far the beam reaches. A low beam: 60 to 80, a high beam: 150 and more.", "m", 15, 250, 5, 70, 1.0f, nullptr},
    {"head_throw_fade", "Headlights", "Throw fade", "0: holds its light to the end. 100: most of it close to the car.", "%", 0, 100, 5, 50, 0.01f, nullptr},
    {"head_height", "Headlights", "Height", "How far the beam rises over the level of the lamps. 0: a strict low beam; more lights signs, walls and trees higher up.", "deg", 0, 20, 0.5f, 3, 1.0f, nullptr},
    {"head_on_cars", "Headlights", "Light on cars", "How much headlight shows on the cars themselves: on the paint and in its reflections.", "%", 0, 100, 5, 30, 0.01f, nullptr},
    {"tail_light", "Headlights", "Taillights", "The red light on the road behind a car whose lights are on. 100: as bright as braking.", "%", 0, 100, 5, 40, 0.01f, nullptr},
}};

float fixed(const Row &r, float v) {
    const char *e = r.env ? std::getenv(r.env) : nullptr;
    return e && *e ? static_cast<float>(std::atof(e)) : v;
}
const Values &defaults() {
    static const Values d = [] {
        Values v{};
        for (std::size_t i = 0; i < kCount; ++i) v[i] = fixed(kRows[i], kRows[i].unset * kRows[i].scale);
        v[static_cast<std::size_t>(Knob::reflect_paint)] = std::clamp(v[static_cast<std::size_t>(Knob::reflect_paint)], 0.0f, 1.0f);
        v[static_cast<std::size_t>(Knob::reflect_reach)] = std::max(v[static_cast<std::size_t>(Knob::reflect_reach)], 1.0f);
        return v;
    }();
    return d;
}

std::mutex g_mutex;
Values g_values = defaults();

Values read(const std::string &path) {
    Values v = defaults();
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream w(line);
        std::string name;
        float x = 0;
        if (!(w >> name >> x) || name[0] == '#' || !std::isfinite(x)) continue;
        for (std::size_t i = 0; i < kCount; ++i)
            if (name == kRows[i].name) v[i] = fixed(kRows[i], std::clamp(x, kRows[i].low, kRows[i].high) * kRows[i].scale);
    }
    return v;
}

// the table for the page, written when it is not there or another (not on the console: its folder is only read)
void write_table(const std::string &dir) {
#ifndef PS2_PLATFORM_PS5
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return;
    std::ostringstream s;
    s << "[\n";
    for (std::size_t i = 0; i < kCount; ++i) {
        const Row &r = kRows[i];
        s << " {\"name\": \"" << r.name << "\", \"group\": \"" << r.group << "\", \"title\": \"" << r.title << "\", \"help\": \"" << r.help << "\", \"unit\": \"" << r.unit
          << "\", \"low\": " << r.low << ", \"high\": " << r.high << ", \"step\": " << r.step << ", \"unset\": " << r.unset << "}" << (i + 1 < kCount ? ",\n" : "\n]\n");
    }
    const std::string path = dir + "/knobs.json";
    {
        std::ifstream in(path);
        std::ostringstream old;
        old << in.rdbuf();
        if (old.str() == s.str()) return;
    }
    std::ofstream(path) << s.str();
#else
    (void)dir;
#endif
}

}  // namespace

Values values() {
    std::lock_guard lock(g_mutex);
    return g_values;
}
bool changed(const Values &v) {
    for (const Knob k : {Knob::reflect_strength, Knob::reflect_brightness, Knob::reflect_contrast, Knob::reflect_colour})
        if (v[static_cast<std::size_t>(k)] != 1.0f) return true;
    return false;  // (the paint's share and the reach are no extra steps)
}

void tick() {
    if (!modern_mode::on()) return;
    // NFS_STUDIO_TUNE=<folder>: the studio's settings, camera spots and picks from another folder than tuning/studio (tests)
    static const std::string dir = [] { const char *e = std::getenv("NFS_STUDIO_TUNE"); return std::string(e && *e ? e : native::paths::data("tuning/studio")); }();
    static bool first = true;
    if (first) first = false, write_table(dir);
    static std::chrono::steady_clock::time_point next{};
    static std::filesystem::file_time_type seen{};
    static std::string have;
    static std::uint32_t have_info = 0;
    const std::uint32_t info = guest::rd<std::uint32_t>(game::CurrentTrackInfo);
    const auto now = std::chrono::steady_clock::now();
    if (info == have_info && now < next) return;
    have_info = info;
    next = now + std::chrono::milliseconds(250);
    // (the lead, 2026-12-25: "I want it to do as a whole") the Reflections group is one for every track: reflections.txt, its
    // reflect_* lines over the track's (a track file's own reflect_* lines are not read)
    const std::string all = dir + "/reflections.txt";
    std::error_code all_ec;
    const std::filesystem::file_time_type all_t = std::filesystem::last_write_time(all, all_ec);
    static std::filesystem::file_time_type all_seen{};
    const bool all_new = all_t != all_seen;
    all_seen = all_t;
    std::string path;  // (none: the front end)
    std::filesystem::file_time_type t{};
    if (info) {  // TrackInfo +0x41 the track's number, +0x44 its time of day (as rt_tune's profiles)
        std::error_code ec;
        path = dir + "/" + std::to_string(guest::rd<std::uint8_t>(info + 0x41)) + "_" + std::to_string(static_cast<std::int16_t>(guest::rd<std::uint16_t>(info + 0x44))) + ".txt";
        t = std::filesystem::last_write_time(path, ec);
        if (ec) path = dir + "/default.txt", t = std::filesystem::last_write_time(path, ec);
        if (ec) path.clear(), t = {};
        // (Extras > Test Map n: that map's own, test_maps.hpp)
        if (const std::string own = native::test_maps::file((std::to_string(guest::rd<std::uint8_t>(info + 0x41)) + "_" + std::to_string(static_cast<std::int16_t>(guest::rd<std::uint16_t>(info + 0x44))) + ".txt").c_str()); !own.empty())
            path = own, t = std::filesystem::last_write_time(own, ec);
    }
    if (path == have && t == seen && !all_new) return;
    have = path, seen = t;
    Values v = path.empty() ? defaults() : read(path);
    {
        const Values r = all_ec ? defaults() : read(all);
        for (std::size_t i = 0; i < kCount; ++i)
            if (std::strncmp(kRows[i].name, "reflect_", 8) == 0) v[i] = r[i];
    }
    {
        std::lock_guard lock(g_mutex);
        g_values = v;
    }
    if (!path.empty() || !all_ec) std::fprintf(stderr, "[studio] %s%s: reflections %.0f %%\n", path.empty() ? "-" : path.c_str(), all_ec ? "" : " + reflections.txt", v[0] * 100.0f);
}

}  // namespace native::studio

// The Graphics menu (H155; the lead's drawings of 2026-12-15, SETTINGS_MENU_PLAN.md "THE PLAN"): the first item of the game's
// Options, its page the game's own Jukebox screen with our rows in it. Only the game's objects, fonts and colours.
// - Options (tOptionsScreen): the disc's screen has seven items and shows six (Languages is taken out); the seven names are
//   given anew - Graphics, then Audio .. Credits one line down -, and HandleEvent gets the hash of the item the game knows at
//   that place. Graphics goes as Audio does, its exit animation sent to "JukeBox Music" (TargetScreen) in g_page's mode.
// - The page (JukeBoxMusicScreen): every button and every draw of it goes through HandleEvent and ShowPlaylist: in our mode both are ours,
//   so no song is started or stopped. Opening, sliding in and going back (Triangle) stay the game's.
//   The genre's row is the Preset, a song's big line a setting's name, its small line what it does, its play status the value; the
//   selected row is orange with its arrows, as the game marks a song (FRONTEND.md "The Jukebox screen").
// - The values are our own switches (NFS_ / PS2_), kept as NAME=value lines in settings.ini (NFS_SETTINGS_FILE: host/launch.cpp reads
//   it at the next start, under the shell's and launch.ini's). A row that can change now does; the others say "after a restart".
// Nothing here reaches the race: only what is drawn.

#include "settings_menu.hpp"

#include "game/game.hpp"
#include "gpu_renderer.hpp"
#include "language.hpp"
#include "modern_memory.hpp"
#include "modern_mode.hpp"
#include "save_file.hpp"
#include "audio/mp3_player.hpp"
#include "port/widescreen.hpp"
#include "release_build.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include "ps2/os.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <string>
#include <vector>

extern "C" __attribute__((weak)) bool ps2vk_rt_possible();  // (runtime/src/vk)

namespace native::settings_menu {
namespace {

// (ALPHA_PORTS_PLAN.md A1) the graphics card can trace rays: else its rows are not there and there is one preset
bool can_trace() { return ps2vk_rt_possible && ps2vk_rt_possible(); }
// host/window.cpp's: the screen's sizes, the display mode; absent from a build without a window
#ifdef PS2_PLATFORM_PS5  // (an unresolved weak symbol is a dynamic import there that no console module exports: the title's
                         // link refused it, 2026-12-24; the console has no window modes to offer)
static int (*const ps2_screen_sizes)(int *, int) = nullptr;
static void (*const ps2_set_display_mode)(int) = nullptr;
#else
extern "C" __attribute__((weak)) int ps2_screen_sizes(int *wh, int max);
extern "C" __attribute__((weak)) void ps2_set_display_mode(int mode);
#endif

// --- the settings -------------------------------------------------------------------------------------------------------
constexpr const char *kUnlockKey = "NFS_UNLOCK_EVERYTHING";
struct Choice {
    const char *value;  // the switch's
    const char *shown;  // on the page (9 letters fit: MaxChars 10 with its end, 2026-12-24 "Borderles")
    const char *help;   // the help bar's sentence for it
};
struct Row {
    const char *name, *what;  // the big and the small line (29 letters fit)
    const char *key;          // the switch
    const char *unset;        // its value when nothing sets it
    std::vector<Choice> choices;
    bool live;  // changed at once (else from the next start)
};
const std::vector<Row> kRows = {
    {"Aspect Ratio", "Shape of the picture", "NFS_ASPECT", "", {}, true},            // (these two: kShapes)
    {"Resolution", "Game output resolution", "PS2_OUTPUT", "1920x1080", {}, false},  // (the release's default: release_env.cpp)
    // (the lead 2026-12-24: "a fullscreen option with fullscreen and borderless") host/window.cpp's display modes, changed at once
    {"Display Mode", "Window or full screen", "PS2_DISPLAY_MODE", "windowed",
     {{"windowed", "Window", "The game in a window."},
      {"borderless", "Full Win", "Fills the screen, quick to switch away."},
      {"fullscreen", "Full Scrn", "The screen set to the game's size."}}, true},
    {"Ray Tracing", "Light traced on the GPU", "NFS_RT", "0",
     {{"0", "Off", "The game's own reflections and shadows."}, {"1", "On", "Reflections, shadows and lamps are traced."}}, true},
    {"Reflections", "Traced on the cars", "NFS_RT_REFLECT", "1",
     {{"0", "Off", "The cars reflect the game's sky picture."}, {"1", "On", "The cars reflect the world around them."}}, true},
    {"Car Shadows", "Traced on cars and road", "NFS_RT_SHADOWS", "1",
     {{"0", "Off", "The game's own shadow under each car."}, {"1", "On", "Each car casts its real shadow."}}, true},
    {"Track Shadows", "Tree shade lies on the cars", "NFS_RT_EA_SHADOWS", "0",
     {{"0", "Off", "The road's shadows stay on the road."}, {"1", "On", "The road's shadows fall on the cars."}}, true},
    // (World Shadows: cut, the lead 2026-12-23 - only the test maps have their own world shadows; they turn them on themselves:
    // test_maps.cpp set_session)
    {"Night Lamps", "Traced lights at night", "NFS_RT_LAMPS", "1",
     {{"0", "Off", "The game's own glow at night."}, {"1", "On", "Lamps light the road and the cars."}}, true},
    {"Dithering", "Smooth skies and fog", "NFS_DITHER", "1",
     {{"0", "Off", "Colours as they are."}, {"1", "On", "Hides the steps between colours."}}, true},
    // (the lead 2026-12-23: NFS_TICK_HZ 60 / 120, fixed_tick.cpp; PS2_PRESENTER 1: a picture at every refresh / 0: each one as it is
    // done, for VRR screens, gpu.cpp)
    {"Frame Rate", "The race's frames a second", "NFS_TICK_HZ", "60",
     {{"60", "60", "Steady on every screen."}, {"120", "120", "Smoother on 120 Hz screens."}}, false},
    {"VRR", "Variable refresh rate", "PS2_PRESENTER", "1",
     {{"1", "Off", "A picture at every refresh."}, {"0", "On", "For G-Sync and FreeSync screens."}}, false},
    {"HDR (TEST)", "High dynamic range", "PS2_HDR", "0",
     {{"0", "Off", "For every screen."}, {"1", "On", "Needs an HDR screen."}}, false},
    // (H172) the game's six languages, on every disc: language.cpp (the game's own LanguageManager::SetLanguage; the values = its
    // kNames, in e_Languages' order). Swedish has no speech on the disc: the game's own table gives it the English one.
    // From the next start: SetLanguage reads its file from the disc and waits for it, which a call from a hook cannot (tried
    // 2026-12-28: the game stopped at pc 0); the start's own call takes the kept language.
    {"Language", "Texts and speech", "NFS_LANGUAGE", "english",
     {{"english", "English", "The game in English."}, {"french", "Francais", "Le jeu en francais."}, {"german", "Deutsch", "Das Spiel auf Deutsch."},
      {"italian", "Italiano", "Il gioco in italiano."}, {"spanish", "Espanol", "El juego en espanol."}, {"swedish", "Svenska", "Spelet pa svenska."}}, false},
    // (the lead 2026-12-24: "sneak in a unlock everything that unlocks every event, car, track just like the dev build in the last part
    // of the graphics options after HDR") unlock_all.cpp / events.cpp ask everything_unlocked() each time
    {"Unlock All", "Every event, car and track", kUnlockKey, "0",
     {{"0", "Off", "Win events to unlock them."}, {"1", "On", "Every event, car and track open."}}, true},
};
// the picture's shapes and each one's resolutions (the lead, 2026-12-16: 4:3, 16:9, 16:10, 21:9, 32:9). NFS_ASPECT is kept as the chosen
// resolution's own w:h: the "21:9" screens are 2.37 (2560x1080, 5120x2160) and 2.39 (3440x1440), and the picture fills them
struct Shape {
    float ratio;
    Choice as;
    Choice sizes[3];
};
const Shape kShapes[] = {
    {4.0f / 3, {"", "4:3", "The shape of the PS2 game."}, {{"1440x1080", "1440x1080", "Full HD height."}, {"1920x1440", "1920x1440", "Quad HD height."}, {"2880x2160", "2880x2160", "4K height."}}},
    {16.0f / 9, {"", "16:9", "TVs and most monitors."}, {{"1920x1080", "1920x1080", "Full HD."}, {"2560x1440", "2560x1440", "Quad HD."}, {"3840x2160", "3840x2160", "4K Ultra HD."}}},
    {16.0f / 10, {"", "16:10", "Laptops and taller monitors."}, {{"1920x1200", "1920x1200", "Full HD, taller."}, {"2560x1600", "2560x1600", "Quad HD, taller."}, {"3840x2400", "3840x2400", "4K, taller."}}},
    {64.0f / 27, {"", "21:9", "Ultrawide monitors."}, {{"2560x1080", "2560x1080", "Full HD, ultrawide."}, {"3440x1440", "3440x1440", "Quad HD, ultrawide."}, {"5120x2160", "5120x2160", "4K, ultrawide."}}},
    {32.0f / 9, {"", "32:9", "Super ultrawide monitors."}, {{"3840x1080", "3840x1080", "Two Full HD screens wide."}, {"5120x1440", "5120x1440", "Two Quad HD screens wide."}, {"7680x2160", "7680x2160", "Two 4K screens wide."}}},
};
constexpr int kShapeCount = 5;

struct Preset {
    const char *shown, *help;
    const char *rt, *reflect, *shadows, *world, *lamps;
};
const Preset kPresets[] = {
    {"Low", "Ray tracing off.", "0", "1", "1", "0", "1"},
    {"Medium", "Traced reflections.", "1", "1", "0", "0", "0"},
    {"High", "Traced reflections, car shadows and lamps.", "1", "1", "1", "0", "1"},
    {"Ultra", "Everything traced.", "1", "1", "1", "1", "1"},
};
constexpr int kPresetCount = 4;
// a card without ray tracing: the presets differ in nothing else
const Preset kOnlyPreset = {"Standard", "This graphics card has no ray tracing.", "0", "1", "1", "0", "1"};

// the rows on the page: kRows, the traced ones only where the card can
const std::vector<const Row *> &shown_rows() {
    static const std::vector<const Row *> rows = [] {
        std::vector<const Row *> v;
        for (const Row &r : kRows) {
            // (the lead 2026-12-24: "Remove the row" - VRR is not ready for the release; release_env.cpp keeps it Off there)
            if (release_build() && std::strcmp(r.key, "PS2_PRESENTER") == 0) continue;
            if (!ps2_set_display_mode && std::strcmp(r.key, "PS2_DISPLAY_MODE") == 0) continue;  // (the console: no window)
            if (can_trace() || std::strncmp(r.key, "NFS_RT", 6) != 0) v.push_back(&r);
        }
        return v;
    }();
    return rows;
}

std::map<std::string, std::string> g_chosen;  // what the menu set: key -> value (settings.ini's lines)
std::map<std::string, std::string> g_applied;  // changed in this run: what the picture has now
bool g_loaded = false, g_changed = false;

std::string file() {
    const char *f = std::getenv("NFS_SETTINGS_FILE");
    return f ? f : "";
}
void load() {
    if (g_loaded) return;
    g_loaded = true;
    const std::string path = file();
    if (path.empty()) return;
    if (std::FILE *f = ps2::os::open(path, "r")) {
        char line[512];
        while (std::fgets(line, sizeof line, f)) {
            line[std::strcspn(line, "\r\n")] = 0;
            if (char *eq = std::strchr(line, '='); eq && line[0] != '#') *eq = 0, g_chosen[line] = eq + 1;
        }
        std::fclose(f);
        if (g_chosen.erase("NFS_RT_WORLD_SHADOWS")) g_changed = true;  // (its row cut: the test maps' own now)
    }
}
void save() {
    if (!g_changed) return;
    g_changed = false;
    const std::string path = file();
    if (path.empty()) {
        std::fprintf(stderr, "[settings] no settings file for this run (NFS_SETTINGS_FILE): not kept\n");
        return;
    }
    const std::string part = path + ".part";
    std::FILE *f = ps2::os::open(part, "w");
    if (!f) {
        std::fprintf(stderr, "[settings] %s: not written\n", path.c_str());
        return;
    }
    std::fprintf(f, "# the game's Graphics menu (Options); read at the start, the shell's and launch.ini's switches win\n");
    for (const auto &[key, value] : g_chosen) std::fprintf(f, "%s=%s\n", key.c_str(), value.c_str());
    const bool ok = std::fclose(f) == 0 && ps2::os::replace_file(part, path);
    std::fprintf(stderr, "[settings] %s: %s\n", path.c_str(), ok ? "kept" : "NOT written");
}
std::string value_of(const Row &r) {
    if (const auto it = g_chosen.find(r.key); it != g_chosen.end()) return it->second;
    if (std::strcmp(r.key, native::language::kKey) == 0 && !std::getenv(r.key)) return native::language::name(native::language::current());
    const char *v = std::getenv(r.key);
    return v && *v ? v : r.unset;
}
bool is_shape(const Row &r) { return std::strcmp(r.key, "NFS_ASPECT") == 0; }
bool is_size(const Row &r) { return std::strcmp(r.key, "PS2_OUTPUT") == 0; }
int shape() {  // the nearest of kShapes to NFS_ASPECT (unset: this run's, --widescreen or not)
    const std::string v = value_of(kRows[0]);
    float w = 0, h = 0, ratio = ps2::screen_aspect();
    if (std::sscanf(v.c_str(), "%f:%f", &w, &h) == 2 && w > 0 && h > 0) ratio = w / h;
    int best = 0;
    for (int i = 1; i < kShapeCount; ++i)
        if (std::fabs(kShapes[i].ratio - ratio) < std::fabs(kShapes[best].ratio - ratio)) best = i;
    return best;
}
// a shape's resolutions, smallest first (the lead 2026-12-24: the ones the screen offers): the screen's own size when it is nearest this
// shape, and its modes of exactly this shape (within 1 %, 1280 wide and up), at most 8 spread over them; with none (a 4:3 picture on a
// laptop, Linux, the console), the fixed three. host/window.cpp ps2_screen_sizes; absent from a build without it.

const std::vector<Choice> &sizes_of(int s) {
    static std::vector<std::vector<Choice>> lists;
    static std::deque<std::string> words;  // (the Choices' text)
    if (lists.empty()) {
        lists.resize(kShapeCount);
        int wh[512];
        const int n = ps2_screen_sizes ? ps2_screen_sizes(wh, 256) : 0;
        const auto nearest = [](float ratio) {
            int best = 0;
            for (int i = 1; i < kShapeCount; ++i)
                if (std::fabs(kShapes[i].ratio - ratio) < std::fabs(kShapes[best].ratio - ratio)) best = i;
            return best;
        };
        for (int k = 0; k < kShapeCount; ++k) {
            std::vector<std::pair<int, int>> modes;  // (w, h), largest first
            for (int i = 1; i < n; ++i) {
                const float ratio = static_cast<float>(wh[2 * i]) / static_cast<float>(wh[2 * i + 1]);
                if (wh[2 * i] >= 1280 && std::fabs(ratio / kShapes[k].ratio - 1.0f) < 0.01f && !(wh[2 * i] == wh[0] && wh[2 * i + 1] == wh[1]))
                    modes.emplace_back(wh[2 * i], wh[2 * i + 1]);
            }
            std::sort(modes.begin(), modes.end(), [](const auto &a, const auto &b) { return a.first * a.second > b.first * b.second; });
            const bool own = n > 0 && nearest(static_cast<float>(wh[0]) / static_cast<float>(wh[1])) == k;
            const std::size_t room = own ? 7 : 8;
            if (modes.size() > room) {  // (the largest, the smallest and evenly between)
                std::vector<std::pair<int, int>> spread;
                for (std::size_t j = 0; j < room; ++j) spread.push_back(modes[(j * (modes.size() - 1) + (room - 1) / 2) / (room - 1)]);
                modes = spread;
            }
            if (own) modes.insert(modes.begin(), {wh[0], wh[1]});
            std::sort(modes.begin(), modes.end(), [](const auto &a, const auto &b) { return a.first * a.second < b.first * b.second; });
            for (const auto &[w, h] : modes) {
                words.push_back(std::to_string(w) + "x" + std::to_string(h));
                const bool screen = own && w == wh[0] && h == wh[1];
                lists[k].push_back({words.back().c_str(), words.back().c_str(), screen ? "This screen's own size." : "A size this screen offers."});
            }
            if (lists[k].empty()) lists[k].assign(std::begin(kShapes[k].sizes), std::end(kShapes[k].sizes));
        }
    }
    return lists[static_cast<std::size_t>(s)];
}
std::vector<Choice> choices_of(const Row &r) {
    if (is_size(r)) return sizes_of(shape());
    if (!is_shape(r)) return r.choices;
    std::vector<Choice> v;
    for (const Shape &k : kShapes) v.push_back(k.as);
    return v;
}
int choice_of(const Row &r) {  // -1: a value the list has not (the shell's)
    if (is_shape(r)) return shape();
    const std::string v = value_of(r);
    const std::vector<Choice> choices = choices_of(r);
    for (std::size_t i = 0; i < choices.size(); ++i)
        if (v == choices[i].value) return static_cast<int>(i);
    return -1;
}
void set(const Row &r, const std::string &value) {
    if (value_of(r) == value) return;
    g_chosen[r.key] = value, g_changed = true;
    if (std::strcmp(r.key, "PS2_DISPLAY_MODE") == 0) {  // (three values: host/window.cpp, at once)
        if (ps2_set_display_mode) ps2_set_display_mode(value == "fullscreen" ? 2 : value == "borderless" ? 1 : 0), g_applied[r.key] = value;
    } else if (std::strcmp(r.key, kUnlockKey) == 0) {
        g_applied[r.key] = value;  // (asked each time: everything_unlocked())
    } else if (r.live && native::set_live(r.key, value == "1")) g_applied[r.key] = value;
    std::fprintf(stderr, "[settings] %s=%s\n", r.key, value.c_str());
}
// a row's choice i. A new shape takes the resolution of the same step in its own list; either keeps NFS_ASPECT the resolution's
void choose(const Row &r, int i) {
    if (!is_shape(r) && !is_size(r)) return set(r, r.choices[static_cast<std::size_t>(i)].value);
    const Row &size = kRows[1];
    const int step = is_size(r) ? i : choice_of(size);
    const std::vector<Choice> &sizes = sizes_of(is_size(r) ? shape() : i);
    std::string output = sizes[step < 0 ? sizes.size() - 1 : std::min<std::size_t>(static_cast<std::size_t>(step), sizes.size() - 1)].value;
    set(size, output);
    output.replace(output.find('x'), 1, ":");
    set(kRows[0], output);
    if (is_shape(r)) native::port::set_aspect(kShapes[i].ratio);  // (now, at this run's output size; the exact one with its resolution)
}
const Row &row(const char *key) {
    for (const Row &r : kRows)
        if (std::strcmp(r.key, key) == 0) return r;
    return kRows[0];
}
// the Preset row's choice, kept with the rows (NFS_PRESET: nothing reads it but this page). Changing any one row makes it Custom, even
// back to a preset's own values (the lead, 2026-12-16)
constexpr const char *kPresetKey = "NFS_PRESET";
int preset() {  // -1: Custom
    if (const auto it = g_chosen.find(kPresetKey); it != g_chosen.end()) {
        for (int i = 0; i < kPresetCount; ++i)
            if (it->second == kPresets[i].shown) return i;
        return -1;
    }
    // (never set in the menu: the one the switches are)
    for (int i = 0; i < kPresetCount; ++i) {
        const Preset &p = kPresets[i];
        if (value_of(row("NFS_RT")) != p.rt) continue;
        if (*p.rt == '0') return i;  // (its parts do not count while it is off)
        if (value_of(row("NFS_RT_REFLECT")) == p.reflect && value_of(row("NFS_RT_SHADOWS")) == p.shadows && value_of(row("NFS_RT_LAMPS")) == p.lamps)
            return i;
    }
    return -1;
}
void set_preset(int i) {
    const Preset &p = kPresets[i];
    g_chosen[kPresetKey] = p.shown, g_changed = true;
    set(row("NFS_RT"), p.rt);
    if (*p.rt == '0') return;
    set(row("NFS_RT_REFLECT"), p.reflect), set(row("NFS_RT_SHADOWS"), p.shadows), set(row("NFS_RT_LAMPS"), p.lamps);  // (world: no row now)
}
// what this run was started with: a row that needs a restart says so while it differs
std::string started_with(const Row &r) {
    static std::map<std::string, std::string> at_start;
    if (at_start.empty())
        for (const Row &k : kRows) {
            const char *v = std::getenv(k.key);
            at_start[k.key] = v && *v ? v : k.unset;
        }
    return at_start[r.key];
}
bool waits(const Row &r) {
    if (is_shape(r)) {  // (the same shape in other numbers is the same: "", 1920:1080, 3840:2160)
        float w = 0, h = 0;
        return std::sscanf(value_of(r).c_str(), "%f:%f", &w, &h) == 2 && h > 0 && std::fabs(w / h - ps2::screen_aspect()) > 0.05f;
    }
    if (std::strcmp(r.key, native::language::kKey) == 0) return value_of(r) != native::language::name(native::language::current());
    const auto it = g_applied.find(r.key);
    return value_of(r) != (it != g_applied.end() ? it->second : started_with(r));
}

// --- our texts ----------------------------------------------------------------------------------------------------------
// (text ids the game asks GetTranslatedString for: each its own string in the reserve)
enum Text : std::uint32_t { kGraphics = 0x7F0E1000u, kGraphicsHelp, kPresetLabel, kSettingLabel, kValueLabel, kTypeLabel, kTexts };
const char *const kTextWords[] = {"Graphics", "Set the picture and ray tracing.", "Preset:", "Setting", "Value", "Type:"};  // (kTypeLabel: the EA TRAX page's "Genre:", the lead 2026-12-22 "relabel genre to type")
constexpr std::uint32_t kBlock = native::modern_memory::kReserve + 0x40000u;  // 0x1000: the strings, the page's name, the help bar's object
constexpr std::uint32_t kWords = kBlock, kWordSize = 0x40u, kFormat = kBlock + 0x200u, kPageName = kBlock + 0x210u, kLine = kBlock + 0x240u, kHelpObject = kBlock + 0x300u, kEvent = kBlock + 0x2F0u;
void put(std::uint32_t at, const std::string &s, std::size_t room) {
    for (std::size_t i = 0; i < room; ++i) ps2::st8(at + static_cast<std::uint32_t>(i), i < s.size() && i + 1 < room ? static_cast<std::uint8_t>(s[i]) : 0);
}

// --- the game's side ----------------------------------------------------------------------------------------------------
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
std::uint32_t hash(const char *s) {
    std::uint32_t h = 0xFFFFFFFFu;
    for (; *s; ++s) h = h * 33u + static_cast<std::uint8_t>(*s);
    return h;
}
std::uint32_t numbered(const char *name, int n) { return hash((std::string(name) + std::to_string(n)).c_str()); }

constexpr std::uint32_t kJukebox = 0x95B2B627u, kOptions = 0x95AD096Bu, kScrollingText = 0x75980CF0u, kHelpText = 0x48313535u;  // (the last: ours, "H155")
constexpr std::uint32_t kOrange = 0x80004080u, kWhite = 0x80808080u;  // HighlightR / G / B (0x80, 0x40, 0); the texts' own
constexpr int kShown = 5;

bool g_page = false;     // the Jukebox's screen is our page
bool g_inside = false;   // a call of the game's function from its own hook
const char *tr(const char *english) { return native::language::tr(english); }  // (H172: language_texts.inc)
int g_row = -1, g_top = 0;  // the row selected (-1: the Preset), the first one shown

// (Original too: the lead, 2026-12-17, "a quality of life thing"; not where the emulated card stands in for the saves: the checks, and recordings made before)
bool wanted() { return native::modern_mode::on() || native::save_file::on(); }

void print(ps2::Cpu &c, std::uint32_t object, const std::string &s) {
    put(kFormat, "%s", 4), put(kLine, s, 0xA0);
    call(c, game::FlailerPrintf, {kJukebox, object, kFormat, kLine});
}
void colour(ps2::Cpu &c, std::uint32_t object, bool selected) { call(c, game::FlailerSetTextColor, {kJukebox, object, selected ? kOrange : kWhite}); }
void show(ps2::Cpu &c, std::uint32_t object, bool on) { call(c, game::FlailerSetVisibility, {kJukebox, object, on ? 1u : 0u}); }

template <class F> void each_object(std::uint32_t screen, F f) {
    const std::uint32_t head = screen + 0x20;
    for (std::uint32_t o = ps2::ld32(head), n = 0; o && o != head && n < 1024; n++) {
        const std::uint32_t next = ps2::ld32(o);
        f(o);
        o = next;
    }
}
// the page's fixed words by their stored text ("Jukebox", "Genre:" ...: the objects have no name): ours by text id, or the game's
// again (0: the stored string); and the help bar's line, which only the Options and Audio screens have: a copy of theirs
void dress(ps2::Cpu &c, bool ours) {
    const std::uint32_t screen = call(c, game::FindFlailerScreen, {kJukebox});
    if (!screen) return;
    static const std::pair<const char *, std::uint32_t> kWordsOf[] = {{"Jukebox", kGraphics}, {"Genre:", kPresetLabel}, {"Song Info", kSettingLabel}, {"Play Status", kValueLabel}};
    std::uint32_t help = 0;
    each_object(screen, [&](std::uint32_t o) {
        if (ps2::ld32(o + 0x08) == kHelpText) help = o;
        if (ps2::ld8(o + 0x28) != 1u) return;
        char s[16] = {};
        for (std::uint32_t k = 0; k < 15; ++k) s[k] = static_cast<char>(ps2::ld8(o + 0x64 + k));
        for (const auto &[word, id] : kWordsOf)
            if (std::strcmp(s, word) == 0) ps2::st32(o + 0x60, ours ? id : 0u), ps2::st8(o + 0x2B, 1);
    });
    if (help) {
        ps2::st8(help + 0x29, ours ? 1 : 0);
        return;
    }
    const std::uint32_t options = ours ? call(c, game::FindFlailerScreen, {kOptions}) : 0u;
    std::uint32_t from = 0;
    if (options) each_object(options, [&](std::uint32_t o) { if (ps2::ld32(o + 0x08) == kScrollingText) from = o; });
    if (!from) return;
    for (std::uint32_t k = 0; k < 0x100; ++k) ps2::st8(kHelpObject + k, k < 0x64 ? ps2::ld8(from + k) : 0);
    ps2::st32(kHelpObject + 0x08, kHelpText);
    ps2::st32(kHelpObject + 0x2C, 0);  // pFlailerStrip: its own, made when it is first drawn
    ps2::st8(kHelpObject + 0x29, 1), ps2::st8(kHelpObject + 0x2B, 1);
    ps2::st32(kHelpObject + 0x30, 0x42FE0000u), ps2::st32(kHelpObject + 0x34, 0x43AB8000u);  // 127, 343: the bar's, wherever the Options' line has scrolled to
    ps2::st32(kHelpObject + 0x60, 0);                                                        // LanguageID: the string as it stands
    const std::uint32_t head = screen + 0x20, last = ps2::ld32(head + 4);
    ps2::st32(kHelpObject, head), ps2::st32(kHelpObject + 4, last);
    ps2::st32(last, kHelpObject), ps2::st32(head + 4, kHelpObject);
    ps2::st16(screen + 0x1C, static_cast<std::uint16_t>(ps2::ld16(screen + 0x1C) + 1));  // NumObjects
}

void draw(ps2::Cpu &c) {
    load();
    dress(c, true);
    const int rows = static_cast<int>(shown_rows().size());
    g_top = std::clamp(g_top, std::max(0, g_row - kShown + 1), std::max(0, std::min(g_row < 0 ? 0 : g_row, rows - kShown)));
    const int p = can_trace() ? preset() : 0;
    const Preset *const chosen = !can_trace() ? &kOnlyPreset : p < 0 ? nullptr : &kPresets[p];
    print(c, hash("MENUITEM_1"), tr(chosen ? chosen->shown : "Custom"));
    colour(c, hash("MENUITEM_1"), g_row < 0);
    show(c, hash("LEFT_ARROW"), g_row < 0 && can_trace()), show(c, hash("RIGHT_ARROW"), g_row < 0 && can_trace());
    std::string help = tr(chosen ? chosen->help : "Your own choice of settings.");
    for (int k = 0; k < std::min(kShown, rows); ++k) {
        const Row &r = *shown_rows()[static_cast<std::size_t>(g_top + k)];
        const bool selected = g_top + k == g_row;
        const int i = choice_of(r);
        const std::vector<Choice> choices = choices_of(r);
        const std::uint32_t big = numbered("ARTIST", k + 1), small = numbered("SONG", k + 1), value = hash(("SONG" + std::to_string(k + 1) + "ONOFF").c_str());
        print(c, big, tr(r.name)), print(c, small, tr(r.what));
        call(c, game::FlailerSetLanguageID, {kJukebox, value, 0u});
        print(c, value, i < 0 ? value_of(r) : tr(choices[static_cast<std::size_t>(i)].shown));
        for (const std::uint32_t o : {big, small, value}) colour(c, o, selected);
        show(c, numbered("LEFT_ARROW", k + 1), selected), show(c, numbered("RIGHT_ARROW", k + 1), selected);
        if (selected) {
            help = tr(i < 0 ? "Set when the game was started." : choices[static_cast<std::size_t>(i)].help);
            if (waits(r)) help = tr("Restart the game to apply this.");  // (instead of the value's: the bar holds about 45 letters)
        }
    }
    for (int k = rows; k < kShown; ++k) {  // (fewer rows than the page's lines: the rest empty)
        const std::uint32_t value = hash(("SONG" + std::to_string(k + 1) + "ONOFF").c_str());
        call(c, game::FlailerSetLanguageID, {kJukebox, value, 0u});
        for (const std::uint32_t o : {numbered("ARTIST", k + 1), numbered("SONG", k + 1), value}) print(c, o, "");
        show(c, numbered("LEFT_ARROW", k + 1), false), show(c, numbered("RIGHT_ARROW", k + 1), false);
    }
    show(c, hash("UP_ARROW"), g_top > 0), show(c, hash("DOWN_ARROW"), g_top + kShown < rows);
    print(c, kHelpText, help);
}

// tOptionsScreen::tOptionsScreen, its end (s0 the screen's hash): the seven names. (Not around a call of the constructor: it waits for
// the picture being drawn, and under NoUnwind that never comes - 2026-12-16)
bool options_made(ps2::Cpu &c) {
    native::save_file::options_opened();
    if (!wanted()) return false;
    const std::uint32_t screen = c.r[16].w[0];
    if (g_page) dress(c, false), g_page = false;  // (back from the page: the Jukebox's own words again)
    static const std::uint32_t kNames[7] = {kGraphics, 100001u, 100002u, 100004u, 100005u, 100006u, 100008u};  // Audio, Controller, Display, Save/Load, Player Names, Credits
    for (int k = 0; k < 7; ++k) call(c, game::FlailerSetLanguageID, {screen, numbered("MENUITEM_", k + 1), kNames[k]});
    call(c, game::GrayMenuItem, {numbered("MENUITEM_", 7), 1u, screen});  // (Languages' place, taken out just before: there again)
    return false;
}

// tOptionsScreen::HandleEvent(this, int msg, ScreenCallbackData *)
bool options_event(ps2::Cpu &c) {
    if (g_inside || !wanted()) return false;
    const std::uint32_t self = c.r[4].w[0], msg = c.r[5].w[0], data = c.r[6].w[0], ra = c.r[31].w[0];
    if (msg != 1u && msg != 4u) return false;  // MENUITEM_SELECT, MENUITEM_HIGHLIGHT
    const std::uint32_t item = ps2::ld32(data), first = hash("MENUITEM_1");
    if (item < first || item > first + 6u) return false;
    if (item != first) {  // the game's own: it reads the item's hash only, from a copy with the one it knows there
        // (Languages left the list: the last line, Credits, is the game's sixth item)
        for (std::uint32_t k = 4; k < 16; k += 4) ps2::st32(kEvent + k, ps2::ld32(data + k));
        ps2::st32(kEvent, item - 1u);
        c.r[6].sd[0] = static_cast<std::int32_t>(kEvent);
        return false;
    }
    if (msg == 4u) {
        call(c, game::tAnimatedBlurb_NewText, {self + 0x64u, kGraphicsHelp});
        return true;
    }
    {  // Graphics leaves as Audio does (the same item hash)
        ps2::NoUnwind hold;
        g_inside = true;
        ps2::call(c, game::tOptionsScreen_HandleEvent, 32);
        g_inside = false;
    }
    c.r[31].sd[0] = static_cast<std::int32_t>(ra);
    if (const std::uint32_t leaving = ps2::ld32(self + 0x5Cu)) {  // mExitScreenAnimation
        put(kPageName, "JukeBox Music", 0x20);
        ps2::st32(leaving + 0x14u, kPageName);  // TargetScreen
        g_page = true, g_row = -1, g_top = 0;
    }
    return true;
}

// --- the EA TRAX page's "MP3 Player" type (the lead 2026-12-22: "it says rock, techno, at that option we could add MP3 player";
// "relabel genre to type"; audio/mp3_player.cpp) ------------------------------------------------------------------------
// The type row steps through the game's genres and then "MP3 Player" (after the last, before the first); on it the five rows are the
// MP3 folder's songs as the game shows its own (the artist the big line, the title the small one) with the game's six Play Status
// words, which mean for them what they mean for the game's songs (none / races / Hot Pursuit / menus / menus and races / all).
// The page's fields (JukeBoxMusicScreen, both builds): InsideList +0x6C, Data +0x70 (mCurrGenre +0xAE), mGenreMgr.NumGenres +0x124.
constexpr std::uint32_t kInsideList = 0x6Cu, kCurrGenre = 0x70u + 0xAEu, kNumGenres = 0x124u;
constexpr std::uint32_t kStatusWords[6] = {0x1ADD9u, 0x1ADDAu, 0x1ADDDu, 0x1ADDBu, 0x1ADE4u, 0x1ADDCu};  // (the game's trackStateID: beta 0x002B1A80)
bool g_mp3_type = false, g_mp3_inside = false;
int g_mp3_row = 0, g_mp3_top = 0;
// the preview, as the game's: the highlighted song from its start half a second after the highlight moved (its tick, msg 18)
bool g_mp3_pending = false;
std::chrono::steady_clock::time_point g_mp3_moved;

// "Genre:" says "Type:" (Modern)
void dress_type(ps2::Cpu &c) {
    const std::uint32_t screen = call(c, game::FindFlailerScreen, {kJukebox});
    if (!screen) return;
    each_object(screen, [&](std::uint32_t o) {
        if (ps2::ld8(o + 0x28) != 1u) return;
        char t[8] = {};
        for (std::uint32_t k = 0; k < 7; ++k) t[k] = static_cast<char>(ps2::ld8(o + 0x64 + k));
        if (std::strcmp(t, "Genre:") == 0 && ps2::ld32(o + 0x60) != kTypeLabel) ps2::st32(o + 0x60, kTypeLabel), ps2::st8(o + 0x2B, 1);
    });
}

void draw_mp3(ps2::Cpu &c) {
    dress_type(c);
    const auto &songs = native::mp3_player::songs();
    const int n = static_cast<int>(songs.size());
    g_mp3_row = std::clamp(g_mp3_row, 0, std::max(0, n - 1));
    g_mp3_top = std::clamp(g_mp3_top, std::max(0, g_mp3_row - kShown + 1), std::min(g_mp3_row, std::max(0, n - kShown)));
    print(c, hash("MENUITEM_1"), "MP3 Player");
    colour(c, hash("MENUITEM_1"), !g_mp3_inside);
    show(c, hash("LEFT_ARROW"), !g_mp3_inside), show(c, hash("RIGHT_ARROW"), !g_mp3_inside);
    for (int k = 0; k < kShown; ++k) {
        const int i = g_mp3_top + k;
        const std::uint32_t big = numbered("ARTIST", k + 1), small = numbered("SONG", k + 1), value = hash(("SONG" + std::to_string(k + 1) + "ONOFF").c_str());
        const bool selected = g_mp3_inside && i == g_mp3_row;
        if (i < n) {
            const auto &s = songs[static_cast<std::size_t>(i)];
            print(c, big, s.artist.substr(0, 30)), print(c, small, s.title.substr(0, 31));
            call(c, game::FlailerSetLanguageID, {kJukebox, value, kStatusWords[std::clamp(s.status, 0, 5)]});
        } else {
            call(c, game::FlailerSetLanguageID, {kJukebox, value, 0u});
            print(c, big, ""), print(c, small, n == 0 && k == 0 ? "No songs in the MP3 folder" : ""), print(c, value, "");
        }
        for (const std::uint32_t o : {big, small, value}) colour(c, o, selected);
        show(c, numbered("LEFT_ARROW", k + 1), selected), show(c, numbered("RIGHT_ARROW", k + 1), selected);
    }
    show(c, hash("UP_ARROW"), g_mp3_top > 0), show(c, hash("DOWN_ARROW"), g_mp3_top + kShown < n);
}

// the page's buttons on (or onto) the MP3 Player type; false: the game's
bool mp3_event(ps2::Cpu &c, std::uint32_t self, std::uint32_t msg, std::uint32_t data) {
    const int genres = static_cast<int>(ps2::ld32(self + kNumGenres));
    const int genre = static_cast<std::int8_t>(ps2::ld8(self + kCurrGenre));
    if (!g_mp3_type) {
        // onto it: right from the last genre, left from the first (the type row)
        if (ps2::ld32(self + kInsideList) == 0 && genres > 0 && ((msg == 7u && genre == genres - 1) || (msg == 6u && genre == 0))) {
            g_mp3_type = true, g_mp3_inside = false, g_mp3_row = g_mp3_top = 0;
            native::mp3_player::songs(true);  // (the folder read again: songs put there since)
            ps2::st32(data + 0x0Cu, msg == 6u ? 1u : 2u);
            draw_mp3(c);
            return true;
        }
        return false;
    }
    std::uint32_t noise = 0;
    const int n = static_cast<int>(native::mp3_player::songs().size());
    if (msg == 6u || msg == 7u) {
        if (!g_mp3_inside) {  // off it again: the game's ±1 from the genre before / after
            g_mp3_type = false;
            ps2::st8(self + kCurrGenre, static_cast<std::uint8_t>(msg == 7u ? genres - 1 : 0));
            return false;
        }
        const int now = native::mp3_player::songs()[static_cast<std::size_t>(g_mp3_row)].status;
        native::mp3_player::set_status(static_cast<std::size_t>(g_mp3_row), (now + (msg == 6u ? 5 : 1)) % 6);
        noise = msg == 6u ? 1u : 2u;
    } else if (msg == 8u || msg == 9u) {
        if (!g_mp3_inside) {
            if (msg == 9u && n > 0) g_mp3_inside = true, g_mp3_row = g_mp3_top = 0, noise = 4u, g_mp3_pending = true, g_mp3_moved = std::chrono::steady_clock::now();
        } else if (msg == 8u && g_mp3_row == 0) {
            g_mp3_inside = false, noise = 3u, g_mp3_pending = false;
            native::mp3_player::preview(c, -1);  // (the music stops, as when the game's list is left upwards)
        } else {
            const int to = std::clamp(g_mp3_row + (msg == 8u ? -1 : 1), 0, n - 1);
            if (to != g_mp3_row) g_mp3_row = to, noise = msg == 8u ? 3u : 4u, g_mp3_pending = true, g_mp3_moved = std::chrono::steady_clock::now();
        }
    } else if (msg == 17u) {  // SCREEN_BACK_BUTTON: the game goes back itself
        g_mp3_type = g_mp3_inside = g_mp3_pending = false;
        return false;
    }
    if (msg == 18u) {  // SCREEN_TICK: the preview
        if (g_mp3_inside && g_mp3_pending && std::chrono::duration<double>(std::chrono::steady_clock::now() - g_mp3_moved).count() > 0.5)
            g_mp3_pending = false, native::mp3_player::preview(c, g_mp3_row);
        return true;
    }
    ps2::st32(data + 0x0Cu, noise);
    draw_mp3(c);
    return true;  // (SCREEN_TICK and the genre switch: nothing - no preview of a song of the game's)
}

// JukeBoxMusicScreen::ShowPlaylist(this)
bool show_playlist(ps2::Cpu &c) {
    if (g_page) {
        draw(c);
        return true;
    }
    if (!native::modern_mode::on()) return false;
    if (g_mp3_type) {
        draw_mp3(c);
        return true;
    }
    dress_type(c);
    return false;
}

// JukeBoxMusicScreen::HandleEvent(this, int msg, ScreenCallbackData *)
bool page_event(ps2::Cpu &c) {
    if (!g_page) {
        if (!native::modern_mode::on()) return false;
        native::mp3_player::page_tick();
        return mp3_event(c, c.r[4].w[0], c.r[5].w[0], c.r[6].w[0]);
    }
    const std::uint32_t msg = c.r[5].w[0], data = c.r[6].w[0];
    const int rows = static_cast<int>(shown_rows().size());
    std::uint32_t noise = 0;
    if (msg == 6u || msg == 7u) {  // MENUITEM_PAD_LEFT / RIGHT
        const int step = msg == 6u ? -1 : 1;
        if (g_row < 0 && !can_trace()) {
            return true;  // (one preset: nothing to change)
        } else if (g_row < 0) {
            const int p = preset();
            set_preset(p < 0 ? (step < 0 ? 0 : kPresetCount - 1) : (p + step + kPresetCount) % kPresetCount);
        } else {
            const Row &r = *shown_rows()[static_cast<std::size_t>(g_row)];
            const int n = static_cast<int>(choices_of(r).size()), i = choice_of(r);
            choose(r, i < 0 ? 0 : (i + step + n) % n);
            if (can_trace() && std::strcmp(r.key, kUnlockKey) != 0 && std::strcmp(r.key, native::language::kKey) != 0) g_chosen[kPresetKey] = "Custom", g_changed = true;
        }
        noise = step < 0 ? 1u : 2u;  // (as the genre's)
        draw(c);
    } else if (msg == 8u || msg == 9u) {  // UP / DOWN
        const int to = std::clamp(g_row + (msg == 8u ? -1 : 1), -1, rows - 1);
        if (to != g_row) g_row = to, noise = msg == 8u ? 3u : 4u, draw(c);
    } else if (msg == 17u) {  // SCREEN_BACK_BUTTON: the game goes back itself
        save();
        return true;
    } else if (msg == 18u) {  // SCREEN_TICK: the game would start the song here
        return true;
    }
    ps2::st32(data + 0x0Cu, noise);
    return true;
}

}  // namespace

std::uint32_t text(std::uint32_t id) {
    if (id < kGraphics || id >= kTexts) return 0;
    const std::uint32_t k = id - kGraphics, at = kWords + k * kWordSize;
    put(at, native::language::tr(id == kGraphicsHelp && !can_trace() ? "Set the picture." : kTextWords[k]), kWordSize);
    return at;
}

std::string value(const char *key) {
    load();
    if (const auto it = g_chosen.find(key); it != g_chosen.end()) return it->second;
    const char *v = std::getenv(key);
    return v ? v : "";
}
void set_value(const char *key, const std::string &value) {
    load();
    if (g_chosen[key] == value) return;
    g_chosen[key] = value, g_changed = true;
    save();
}
bool everything_unlocked() {
    load();
    return value_of(row(kUnlockKey)) == "1";
}
bool ray_tracing_possible() { return can_trace(); }
bool ray_tracing_set() { return can_trace() && value_of(row("NFS_RT")) == "1"; }

}  // namespace native::settings_menu

NFS_NATIVE(game::tOptionsScreen_made_hook, "tOptionsScreen::tOptionsScreen (its end)", native::settings_menu::options_made);
NFS_NATIVE(game::tOptionsScreen_HandleEvent_hook, "tOptionsScreen::HandleEvent", native::settings_menu::options_event);
NFS_NATIVE(game::JukeBoxMusicScreen_ShowPlaylist_hook, "JukeBoxMusicScreen::ShowPlaylist", native::settings_menu::show_playlist);
NFS_NATIVE(game::JukeBoxMusicScreen_HandleEvent_hook, "JukeBoxMusicScreen::HandleEvent", native::settings_menu::page_event);

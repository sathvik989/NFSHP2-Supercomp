// (cut 12, RELEASE_CUTS.md; the lead 2026-12-23) the release ignores the development switches: every NFS_ / PS2_ environment variable
// but a short allowed list is taken out of the environment before anything reads it (a constructor of the first priority runs before
// every other static initialiser of the program; the code reads its switches later, the first time it needs them). So a player cannot
// run a mix we never tested and report it as a bug. With it go the switch-only features: the baked colours' split compare
// (NFS_BAKE_SPLIT, cut 13), rain (NFS_WEATHER, cut 14), the 4x texture pack (cut 15), the full sound chip replacement
// (NFS_AUDIO_NATIVE, cut 16).
// Allowed: what the launcher passes (the mode, the renderer, the picture size) and the silent-run switches our own test runs need.
// The development build keeps every switch unless run with NFS_RELEASE=1.

#include "release_build.hpp"

#include "ps2/memory.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
extern char **environ;
#endif

namespace native {
namespace {

constexpr const char *kAllowed[] = {
    "NFS_RELEASE", "NFS_MODE", "NFS_RT", "NFS_NATIVE_REPLACE",  // (the user's command: native/CLAUDE.md "Run")
    "PS2_DISPLAY_SCALE", "PS2_OUTPUT",
    "PS2_MUTE", "PS2_RUMBLE",  // (our test runs are silent: never take these away)
    // (the lead 2026-12-23: "add the flight recorder NOW") the flight recorder and the timing logs, off unless asked for: the installed
    // game measured as ours is (PS2_FLIGHT=<seconds kept>, its GPU / rate knobs; per-frame, presenting and late-frame logs)
    "PS2_FLIGHT", "PS2_FLIGHT_GPU_MS", "PS2_FLIGHT_HZ", "PS2_FRAME_LOG", "PS2_LATE_LOG", "PS2_PRESENT_LOG", "PS2_SHOWN_LOG", "PS2_HITCH_LOG", "PS2_VK_PICTURES_LOG",
    // the Graphics menu's own keys (settings_menu.cpp kRows, settings.ini): the launcher's settings constructor (host/launch.cpp
    // pc_settings) has the same priority as this one, so it may run first - its values must stay
    "NFS_SETTINGS_FILE", "NFS_PRESET", "NFS_ASPECT", "NFS_RT_REFLECT", "NFS_RT_SHADOWS", "NFS_RT_EA_SHADOWS", "NFS_RT_LAMPS", "NFS_DITHER",
    "NFS_TICK_HZ", "PS2_PRESENTER", "PS2_HDR", "PS2_DISPLAY_MODE", "PS2_PAD_MANAGE", "NFS_UNLOCK_EVERYTHING", "PS2_PIN_GAME", "PS2_PIN_RENDER",
    "NFS_UNLOCK_LOG", "NFS_REWARD_LOG", "NFS_DATA_DIR",  // (2026-12-24: the unlocks' logs - looking at the release's own game)
    // (2026-12-26, the start window: host/launcher.cpp, host/safe_report.hpp) the program it starts again (PS2_LAUNCHED: no window then),
    // Diagnostics (the problem report at close / crash) and the stutter summary it may switch on; PS2_NO_LAUNCHER: start without it
    "PS2_LAUNCHED", "PS2_NO_LAUNCHER", "NFS_DIAGNOSTICS", "PS2_STUTTER_LOG",
    "NFS_DECK",  // (H173: a Steam Deck said by hand)
    // (H173) the GPU's time split by shader in the [gpu-time] lines: what a player's machine is slow at (a Steam Deck: the drawing
    // passes, not the rays) can only be measured there - asked for in a reply, as a launch option
    "PS2_GPU_TIMING", "PS2_VK_PIPELINE_NAMES",
#ifdef PS2_PLATFORM_PS5
    // the console's own defaults (host/launch.cpp kDefaults, set before this runs): how it runs, not development switches
    // (2026-12-24, the first release-flavour PS5 build). Its diagnostics (NFS_TEX_SUM, PS2_DISC_LOG, PS2_MEMORY_LOG,
    // NFS_SLOW_LOG) are dropped in the release.
    "PS2_NO_LOG_COPY", "PS2_STUTTER_LOG", "PS2_NO_WATCHDOG", "PS2_DISC_MEMORY", "PS2_RT_KEEP", "NFS_ENCODE_STAGE", "PS2_FIT_DIR",
#endif
};

void set_default(const char *name, const char *value) {
    const char *v = std::getenv(name);
    if (v && *v) return;
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

// (H173, the lead 2026-12-28; GitHub issue 2: a Steam Deck drew the 1080p default on its 1280 x 800 screen - 2.1 times the pixels
// shown) a Steam Deck: the machine's name as its firmware gives it (Valve "Jupiter": the LCD one, "Galileo": the OLED one), or Steam's
// own mark on it (SteamDeck=1, set for every game it starts there). NFS_DECK=1 / 0: say so by hand (a test here; a Deck on a TV).
bool steam_deck() {
    if (const char *v = std::getenv("NFS_DECK"); v && *v) return *v == '1';
#if defined(__linux__) && !defined(PS2_PLATFORM_PS5)
    if (const char *v = std::getenv("SteamDeck"); v && *v == '1') return true;
    char vendor[64] = {}, product[64] = {};
    // (D13) not fopen: the program's own fopen (launch.cpp __wrap_fopen, a list of the files it opened) is not set up yet in a constructor
    // of the first priority: every installed Linux game stopped here, "bad_array_new_length", before its start window
    const auto read = [](const char *path, char *to, std::size_t room) {
        const int fd = ::openat(AT_FDCWD, path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return;
        const ssize_t n = ::read(fd, to, room - 1);
        ::close(fd);
        to[n > 0 ? n : 0] = 0;
        to[std::strcspn(to, "\r\n")] = 0;
    };
    read("/sys/class/dmi/id/sys_vendor", vendor, sizeof vendor);
    read("/sys/class/dmi/id/product_name", product, sizeof product);
    return std::strcmp(vendor, "Valve") == 0 && (std::strcmp(product, "Jupiter") == 0 || std::strcmp(product, "Galileo") == 0);
#else
    return false;
#endif
}

__attribute__((constructor(101))) void drop_development_switches() {
    if (!release_build()) return;
    const bool deck = steam_deck();  // (NFS_DECK is read before the switches are dropped)
    std::vector<std::string> drop;
    for (char **e = environ; e && *e; ++e) {
        const char *v = *e;
        if (std::strncmp(v, "NFS_", 4) != 0 && std::strncmp(v, "PS2_", 4) != 0) continue;
        const char *eq = std::strchr(v, '=');
        const std::string name = eq ? std::string(v, static_cast<std::size_t>(eq - v)) : std::string(v);
        bool allowed = false;
        for (const char *a : kAllowed) allowed = allowed || name == a;
        if (!allowed) drop.push_back(name);
    }
    for (const std::string &name : drop) {
#ifdef _WIN32
        _putenv_s(name.c_str(), "");  // (Windows has no unsetenv: an empty value removes it)
#else
        unsetenv(name.c_str());
#endif
    }
    if (!drop.empty()) {
        std::string list;
        for (const std::string &name : drop) list += " " + name;
        std::fprintf(stderr, "[release] development switches ignored:%s\n", list.c_str());
    }
    // the release draws with the native renderer, as the user's command has it (2026-12-23, the first Mac install: its start
    // script gave no NFS_NATIVE_REPLACE, so the PS2's VU / GS drawing ran - soft, no GT cars, the live VU compiler); set before the
    // initialisers that read it (compose.cpp g_enabled: constructor 101 runs first). NFS_NATIVE_REPLACE=0 still turns it off.
    set_default("NFS_NATIVE_REPLACE", "1");
    // (the same night: the installed game ran with the PS2's 32 MB) the release is Modern mode, and the readers of NFS_MODE outside
    // modern_mode.cpp take it from the environment: the memory size before main (runtime/src/memory.cpp: 128 MB, the raised limits
    // the new tracks and the added cars need), the window, the clock, the sun. Set here, and the memory size read again from it:
    // macOS orders these initialisers by link order, so whichever ran first, the last word is Modern's.
    set_default("NFS_MODE", "modern");
    // (2026-12-24, the lead: "lets do 1080p as default") with no Graphics menu choice yet the picture was the PS2's own 512 x 444
    // (H173) a Steam Deck: its screen's own size and shape, filling the screen - where the Graphics menu was never set (settings.ini's
    // lines win, as over the 1080p default). Ray tracing stays as everywhere: off until chosen (their card can trace, 8 compute units:
    // ~20 ms a picture with it on at 1080p, 7 - 11 without - STEAM_DECK.md)
    if (deck) {
        set_default("PS2_OUTPUT", "1280x800");
        set_default("NFS_ASPECT", "1280:800");
        set_default("PS2_DISPLAY_MODE", "borderless");
        std::fprintf(stderr, "[release] a Steam Deck: the picture at its screen's 1280 x 800 unless the Graphics menu says otherwise (now %s)\n", std::getenv("PS2_OUTPUT"));
    }
    set_default("PS2_OUTPUT", "1920x1080");
    set_default("PS2_VU_LIVE", "0");   // (no compiler on a player's machine: the few vector programs left run in the interpreter)
    ps2::init_ram_size();
}

// (the lead 2026-12-24: VRR is not ready for the release - its Graphics row is not shown) a picture at every refresh, whatever an
// older settings.ini says: after every constructor of the first priority (the launcher's settings loader is one of them, in no
// fixed order with the filter above); the presenter reads it later, at the window's start (gpu.cpp)
__attribute__((constructor(102))) void release_vrr_off() {
    if (!release_build()) return;
#ifdef _WIN32
    _putenv_s("PS2_PRESENTER", "1");
#else
    setenv("PS2_PRESENTER", "1", 1);
#endif
}

}  // namespace
}  // namespace native

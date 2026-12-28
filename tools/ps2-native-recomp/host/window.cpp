#include "ps2/flight.hpp"
#include "ps2/gpu_access.hpp"
#include "ps2/live_log.hpp"
#include "window.hpp"

#include "ps2/system.hpp"

#ifdef _WIN32
#include "flight_win.hpp"
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <shellapi.h>
#endif
#include <SDL.h>
#include <SDL_syswm.h>
#ifdef __APPLE__
#include <SDL_metal.h>
#include "flight_win.hpp"
#endif
#ifndef _WIN32
#include <sys/resource.h>
#include <map>
#include <set>
#include <deque>
#include <unistd.h>
#endif
#ifdef __linux__
#include <csignal>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <sys/prctl.h>
#include <sys/syscall.h>
#ifdef __GLIBC__
#include <execinfo.h>
#endif
#endif

#include <algorithm>
#include <memory>
#include <atomic>
#include <chrono>
#include <cmath>
#include <system_error>
#include <fstream>
#include <filesystem>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "keymap.hpp"
#include "ps2/hitch.hpp"
#include "ps2/native.hpp"
#include "ps2/os.hpp"
#include "ps2/tick_clock.hpp"
#include "ps2/video.hpp"
#include "audio_wide.hpp"
#include "stretch.hpp"

// A profiling build (clang -fprofile-generate, PGO: PERFORMANCE.md) writes its counts at exit(); this program leaves
// through _Exit, so it writes them itself. Not there in a normal build (weak: null).
extern "C" int __llvm_profile_write_file(void) __attribute__((weak));

// the game port's window title (native/window_title.cpp), outside the unnamed namespace: weak, absent from a build without it
extern "C" __attribute__((weak)) const char *ps2_window_title();

namespace {

enum Button : std::uint16_t {
    kSelect = 1u << 0, kL3 = 1u << 1, kR3 = 1u << 2, kStart = 1u << 3,
    kUp = 1u << 4, kRight = 1u << 5, kDown = 1u << 6, kLeft = 1u << 7,
    kL2 = 1u << 8, kR2 = 1u << 9, kL1 = 1u << 10, kR1 = 1u << 11,
    kTriangle = 1u << 12, kCircle = 1u << 13, kCross = 1u << 14, kSquare = 1u << 15,
};

struct PadBinding {
    SDL_GameControllerButton button;
    std::uint16_t mask;
};

constexpr PadBinding kPadButtons[] = {
    {SDL_CONTROLLER_BUTTON_A, kCross},          {SDL_CONTROLLER_BUTTON_B, kCircle},
    {SDL_CONTROLLER_BUTTON_X, kSquare},         {SDL_CONTROLLER_BUTTON_Y, kTriangle},
    {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, kL1},  {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, kR1},
    {SDL_CONTROLLER_BUTTON_LEFTSTICK, kL3},     {SDL_CONTROLLER_BUTTON_RIGHTSTICK, kR3},
    {SDL_CONTROLLER_BUTTON_BACK, kSelect},      {SDL_CONTROLLER_BUTTON_START, kStart},
    {SDL_CONTROLLER_BUTTON_DPAD_UP, kUp},       {SDL_CONTROLLER_BUTTON_DPAD_DOWN, kDown},
    {SDL_CONTROLLER_BUTTON_DPAD_LEFT, kLeft},   {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, kRight},
};

SDL_Window *g_window = nullptr;
// (the lead 2026-12-24: "a fullscreen option with fullscreen and borderless") the display mode: 0 a window, 1 borderless (the desktop's
// own mode, SDL_WINDOW_FULLSCREEN_DESKTOP: what F11 did before), 2 full screen (exclusive, SDL_WINDOW_FULLSCREEN: the screen switched
// to the picture's size, PS2_OUTPUT, at the desktop's refresh). PS2_DISPLAY_MODE=windowed | borderless | fullscreen (the Graphics
// menu's Display Mode row, settings.ini), else --fullscreen's borderless or a window. F11 (Alt+Enter, the Mac's Ctrl+Cmd+F) goes
// between a window and the full mode chosen; the menu's row changes it at once through ps2_set_display_mode.
int g_display_mode = 0, g_full_mode = 1;
std::atomic<int> g_display_request{-1};
int display_mode_of(const std::string &word) {
    return word == "fullscreen" || word == "2" ? 2 : word == "borderless" || word == "1" ? 1 : word == "windowed" || word == "0" ? 0 : -1;
}
void apply_display_mode(int m) {
    if (!g_window || m < 0 || m > 2) return;
    if (m == 2) {
        const int display = std::max(0, SDL_GetWindowDisplayIndex(g_window));
        SDL_DisplayMode want{}, got{};
        SDL_GetDesktopDisplayMode(display, &want);  // (its refresh: the closest mode keeps it)
        int w = 0, h = 0;
        if (const char *o = std::getenv("PS2_OUTPUT"); o && std::sscanf(o, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) want.w = w, want.h = h;
        if (SDL_GetClosestDisplayMode(display, &want, &got) && SDL_SetWindowDisplayMode(g_window, &got) == 0)
            std::fprintf(stderr, "[window] full screen at %dx%d %d Hz\n", got.w, got.h, got.refresh_rate);
    }
    const Uint32 flag = m == 2 ? SDL_WINDOW_FULLSCREEN : m == 1 ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0u;
    if (SDL_SetWindowFullscreen(g_window, flag) != 0) {
        std::fprintf(stderr, "[window] display mode %d: %s\n", m, SDL_GetError());
        return;
    }
    g_display_mode = m;
    if (m) g_full_mode = m;
    std::fprintf(stderr, "[window] %s\n", m == 2 ? "full screen" : m == 1 ? "borderless full screen" : "a window");
}
SDL_Renderer *g_renderer = nullptr;
SDL_Texture *g_texture = nullptr;
SDL_AudioDeviceID g_audio = 0;
ps2sound::WideDevice g_wide;  // the sound device in place of SDL's when it takes all of a 9.1.4 (audio_wide.hpp)
bool sound_open() { return g_audio || g_wide.is_open(); }
void close_sound() {  // its thread stops here
    if (g_audio) SDL_CloseAudioDevice(g_audio);
    g_audio = 0;
    g_wide.close();
}
ps2sound::SoundPipe *g_pipe = nullptr;  // the game's sound: pushed by the emulation thread, played (and stretched) by the device thread, host/stretch.hpp
// the keyboard drives the first controller port along with the first game controller, a second one is player 2;
// (H109) a third and fourth are players 3 and 4 (ps2::kHostPads: the game port reads them natively, the PS2 has two ports).
// PS2_KEYBOARD_PLAYER=<1..4>: the keyboard drives that player (default 1, with its controller); its slot is then the
// keyboard's alone unless every other slot has a controller
SDL_GameController *g_pads[ps2::kHostPads] = {};
int keyboard_slot() {
    static const int slot = [] {
        const std::string v = ps2::os::env("PS2_KEYBOARD_PLAYER");
        const int n = v.empty() ? 1 : std::atoi(v.c_str());
        return n >= 1 && n <= ps2::kHostPads ? n - 1 : 0;
    }();
    return slot;
}
// PS2_INPUT_ONLY=keyboard | controller (tests: two games on one machine, the lead 2026-12-21 - "map the keyboard to one and the controller to one
// and hardlock"): this game takes only the keyboard (no controller is opened) or only the controllers (the keyboard presses no pad button)
int input_only() {
    static const int v = [] {
        const std::string s = ps2::os::env("PS2_INPUT_ONLY");
        return s == "keyboard" ? 1 : s == "controller" ? 2 : 0;
    }();
    return v;
}
// PS2_PAD_LOG=1 prints every change of what the two controller ports send to the game, and every rumble request
bool g_pad_log = false;
std::uint32_t g_tex_w = 0, g_tex_h = 0;
std::uint64_t g_last = 0;
int g_vsync_refresh = 0;  // choose_pacing: the screen's refresh (Hz) when pictures go out with vsync, else 0
// the screen's vsync paces the game while the game's video rate is the screen's (the rate is known once the game set
// its video mode; until then the runtime takes PAL)
bool display_paced() { return g_vsync_refresh && std::abs(g_vsync_refresh - (ps2::g_options.pal ? 50 : 60)) <= 1; }
std::vector<std::uint32_t> g_pixels;
bool g_gpu_present = false;

// Where the window thread is in its own loop ("asking the system for events", "drawing") and since when. Always on: two stores per
// step. The Linux watchdog prints it when no frame comes, so a window thread that is stuck in one call names the call (docs/linux.md,
// "The window freeze").
std::atomic<const char *> g_window_stage{nullptr};
std::atomic<std::int64_t> g_window_stage_since_ns{0};
void window_stage(const char *name) {
    g_window_stage_since_ns.store(ps2::hitch::now_ns(), std::memory_order_relaxed);
    g_window_stage.store(name, std::memory_order_release);
}

// --- keyboard and mouse (host/keymap.cpp, docs/keys.md) ---
//
// Which key works which button comes from keys.ini (written with the defaults on the first start, read again when the window
// gets the focus back after the file changed). The arrow keys are the D-pad only: they used to push the left stick as well, and
// a menu that reads both moved two entries for one press.
keymap::Config g_keys = keymap::defaults();
keymap::Config g_keys_race = keymap::race_defaults();  // (the lead 2026-12-24) while driving: ps2::driving()
std::mutex g_keys_lock;  // g_keys / g_keys_race against key_name_for (the render thread's button icons)
// (2026-12-24, the button icons) the device last touched: 0 keyboard / mouse, 1 Xbox-style pad, 2 PlayStation pad; a keys.ini
// read bumps the generation (the keyboard's pictures made again; the device and driving are in native/button_icons.cpp's key)
std::atomic<int> g_input_device{0};
std::atomic<unsigned> g_input_generation{1};
void touched(int device) { g_input_device.store(device); }
std::string g_keys_path;
std::filesystem::file_time_type g_keys_time{};
int g_mouse_sum_x = 0, g_mouse_sum_y = 0;  // mouse counts since the last sample (only while the mouse pushes a stick)
// The free camera (H119, native/photo_mode.cpp; Modern mode): F3 asks for photo mode (a quick test key; the pause menu's
// PHOTO MODE is the way in), F10 the debug free cam: while it is on the keyboard and the mouse fly the camera (W A S D
// along / across, Q E down / up, shift faster, F follow the car, the mouse looks: the pointer locked) and drive nothing;
// the controller keeps driving the car
std::atomic<bool> g_photo_key{false};
std::atomic<bool> g_free_cam_mode{false};
std::atomic<int> g_free_cam_mouse_x{0}, g_free_cam_mouse_y{0};
std::atomic<bool> g_free_cam_follow{false};
Uint32 g_mouse_sample = 0;
double g_mouse_vx = 0.0, g_mouse_vy = 0.0;  // counts per millisecond, smoothed
Uint32 g_wheel_up_until = 0, g_wheel_down_until = 0;
int g_last_dx = 0, g_last_dy = -1;  // the last direction the walk keys gave, for a roll without one

// The picture look (F2): how the picture is enlarged and smoothed for the window (display only, the game and the saved pictures do not
// change). The choice sits in keys.ini ('look = ...'); PS2_LOOK=0..5 or a look word overrides it for a run and is not written.
int g_look = keymap::kDefaultLook;
bool g_look_forced = false;

// the window's title: the game port's own name (its ps2_window_title, native/: "Need For Speed Hot Pursuit 2" - the lead 2026-12-24), else ours
const char *window_title() { return ps2_window_title ? ps2_window_title() : "ps2-native-recomp"; }
// The title shows the speed; for a few seconds after F5, F8 or F9 a message is put in front of it.
std::string g_speed_title = window_title();
std::string g_notice_text;
Uint32 g_notice_until = 0;
// A short tone mixed into the game's sound says that a key worked, which the title cannot do in full screen. 0 none, else the kind of
// the message (1 saved, 2 loaded, 3 report written, 4 trouble). PS2_NO_BEEP=1 turns it off.
std::atomic<int> g_beep_request{0};
bool g_beep_on = true;

// The title is never rewritten (the lead, 2026-12-14: "No title change"): the speed went into it every second on this
// thread, which also draws, and one picture a second reached the presenter ~10 ms late (the microstutter). The keys'
// messages keep their tone (g_beep_request) and their line in the log; nothing is shown.
void refresh_title() {}

bool create_renderer() {
    g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_ACCELERATED);
    if (!g_renderer) g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_SOFTWARE);
    if (!g_renderer) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    return true;
}

bool attach_gpu() {
    if (std::getenv("PS2_SDL_RENDERER")) return false;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(g_window, &info)) return false;
    ps2::WindowTarget target;
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(g_window, &w, &h);
    target.width = static_cast<std::uint32_t>(w);
    target.height = static_cast<std::uint32_t>(h);
    switch (info.subsystem) {
#if defined(SDL_VIDEO_DRIVER_X11)
    case SDL_SYSWM_X11:
        target.kind = ps2::WindowTarget::X11;
        target.display = info.info.x11.display;
        target.window = static_cast<std::uint64_t>(info.info.x11.window);
        break;
#endif
#if defined(SDL_VIDEO_DRIVER_WAYLAND)
    case SDL_SYSWM_WAYLAND:
        target.kind = ps2::WindowTarget::Wayland;
        target.display = info.info.wl.display;
        target.surface = info.info.wl.surface;
        break;
#endif
#if defined(__APPLE__)
    case SDL_SYSWM_COCOA:
        target.kind = ps2::WindowTarget::Metal;
        if (static SDL_MetalView view = SDL_Metal_CreateView(g_window); view) target.surface = SDL_Metal_GetLayer(view);
        if (!target.surface) return std::fprintf(stderr, "[window] no Metal layer: %s\n", SDL_GetError()), false;
        break;
#endif
#if defined(SDL_VIDEO_DRIVER_WINDOWS)
    case SDL_SYSWM_WINDOWS:
        target.kind = ps2::WindowTarget::Win32;
        target.display = info.info.win.hinstance;
        target.surface = info.info.win.window;
        break;
#endif
    default: return false;
    }
    return ps2::attach_window(target);
}

std::uint8_t axis(SDL_GameController *pad, SDL_GameControllerAxis a) {
    const int v = SDL_GameControllerGetAxis(pad, a);
    return static_cast<std::uint8_t>(std::clamp((v + 32768) >> 8, 0, 255));
}

int source_of(int port);
SDL_GameController *pad_of(int port);  // (below: the Manage setting)

// PS2_RUMBLE=0: no vibration (nothing is sent to the controller).
void rumble(int port) {
    static const bool off = ps2::os::env("PS2_RUMBLE") == "0";
    if (off) return;
    static double last_strong[ps2::kHostPads] = {};
    static bool last_weak[ps2::kHostPads] = {};
    static Uint32 sent[ps2::kHostPads] = {};
    // (H109) the controller that drives this port's player now (C may have handed the first one to player 3 / 4)
    const int source = source_of(port);
    SDL_GameController *pad = pad_of(port);
    if (!pad) return;
    const std::uint16_t motors = ps2::pad_rumble(port);
    const double strong = (motors >> 8) < 16 ? 0.0 : std::sqrt((motors >> 8) / 255.0);
    const bool weak = motors & 1u;
    const Uint32 now = SDL_GetTicks();
    if (std::fabs(strong - last_strong[port]) <= 0.08 && weak == last_weak[port] && (!(strong > 0.0 || weak) || now - sent[port] < 100)) return;
    if (g_pad_log && (strong != last_strong[port] || weak != last_weak[port]))
        std::fprintf(stderr, "[pad] frame %llu port %d rumble: large motor %u, small motor %s\n", static_cast<unsigned long long>(ps2::frames_run()), port + 1,
                     motors >> 8, weak ? "on" : "off");
    last_strong[port] = strong;
    last_weak[port] = weak;
    sent[port] = now;
    // PS2_HITCH_LOG: the send goes to the controller at once (a HID report; over Bluetooth it can wait on the radio)
    const auto t0 = ps2::hitch::on() ? ps2::hitch::Clock::now() : ps2::hitch::Clock::time_point{};
    {
        const ps2::live::Scope live(ps2::live::kRumble);
        SDL_GameControllerRumble(pad, static_cast<Uint16>(strong * 65535.0), weak ? 0xFFFF : 0, strong > 0.0 || weak ? 200 : 0);
    }
    if (ps2::hitch::on()) {
        static unsigned sends = 0, slow = 0;
        static double total = 0.0, worst = 0.0;
        const double ms = ps2::hitch::ms_since(t0);
        ++sends, total += ms, worst = std::max(worst, ms);
        if (ms > 2.0) ++slow;
        if (ms > ps2::hitch::threshold_ms() / 3)
            std::fprintf(stderr, "[hitch] sending rumble to the controller took %.1f ms (frame %llu)\n", ms, static_cast<unsigned long long>(ps2::frames_run()));
        if (sends % 200 == 0)
            std::fprintf(stderr, "[pad] rumble sends: %u, %.2f ms each on average, %u over 2 ms, worst %.1f ms\n", sends, total / sends, slow, worst);
    }
}

const char *pad_kind(SDL_GameController *pad) {
    switch (SDL_GameControllerGetType(pad)) {
    case SDL_CONTROLLER_TYPE_XBOX360: return "Xbox 360";
    case SDL_CONTROLLER_TYPE_XBOXONE: return "Xbox One/Series";
    case SDL_CONTROLLER_TYPE_PS3: return "DualShock 3";
    case SDL_CONTROLLER_TYPE_PS4: return "DualShock 4";
    case SDL_CONTROLLER_TYPE_PS5: return "DualSense";
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO: return "Switch Pro";
    case SDL_CONTROLLER_TYPE_VIRTUAL: return "virtual";
    default: return "generic";
    }
}

const char *or_unknown(const char *name) { return name ? name : "a controller"; }

// a new controller takes the first free port, the second one plugs in player 2, (H109) the third / fourth players 3 / 4
// (the keyboard's player, when not player 1, is skipped while another slot is free)
std::mutex g_pads_lock;  // g_pads against the emulation thread's fresh read (fresh_sticks)
int input_only();
void open_pad(int device) {
    if (input_only() == 1) return;  // (PS2_INPUT_ONLY=keyboard)
    const std::lock_guard<std::mutex> hold(g_pads_lock);
    const SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(device);
    for (SDL_GameController *pad : g_pads)
        if (pad && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) == id) return;
    int free_slots = 0;
    for (int port = 0; port < ps2::kHostPads; ++port) free_slots += g_pads[port] ? 0 : 1;
    for (int port = 0; port < ps2::kHostPads; ++port)
        if (!g_pads[port] && !(port == keyboard_slot() && port != 0 && free_slots > 1)) {
            g_pads[port] = SDL_GameControllerOpen(device);
            if (g_pads[port]) std::fprintf(stderr, "[pad] %s (%s) in port %d\n", or_unknown(SDL_GameControllerName(g_pads[port])), pad_kind(g_pads[port]), port + 1);
            else std::fprintf(stderr, "[pad] cannot open controller %d: %s\n", device, SDL_GetError());
            return;
        }
    std::fprintf(stderr, "[pad] %s is not used: every player has a controller\n", or_unknown(SDL_GameControllerNameForIndex(device)));
}

void close_pad(SDL_JoystickID id) {
    const std::lock_guard<std::mutex> hold(g_pads_lock);
    for (int port = 0; port < ps2::kHostPads; ++port) {
        SDL_GameController *&pad = g_pads[port];
        if (!pad || SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) != id) continue;
        std::fprintf(stderr, "[pad] %s unplugged from port %d\n", or_unknown(SDL_GameControllerName(pad)), port + 1);
        SDL_GameControllerClose(pad);
        pad = nullptr;
    }
}

// --- PS2_PAD_SCRIPT: virtual controllers, to test without hardware ---
//
// PS2_PAD_SCRIPT=<file> plugs in virtual game controllers (SDL's virtual joysticks, which go through the same game controller
// code as a real pad) and plays a sequence on them, one step per line, at a video frame of the game:
//   <frame> plug <n>                          plugs in virtual controller n (0 to 3)
//   <frame> unplug <n>                        pulls it out again
//   <frame> button <n> <name> <frames>        holds a button: a b x y back guide start leftstick rightstick leftshoulder
//                                             rightshoulder dpup dpdown dpleft dpright
//   <frame> axis <n> <name> <value> <frames>  holds a stick or a trigger: leftx lefty rightx righty from -32768 to 32767 (0 is
//                                             the middle, negative is left or up), lefttrigger righttrigger from 0 to 32767
// Lines starting with # are comments. Controller input then counts while the window is in the background too, so a test
// does not depend on which window has the focus.
struct Step {
    enum Kind { kPlug, kUnplug, kButton, kAxis };
    std::uint64_t frame = 0, frames = 0;
    Kind kind = kPlug;
    int pad = 0, control = 0, value = 0;
};

struct Hold {
    std::uint64_t until = 0;
    int pad = 0, control = 0;
    bool axis = false;
};

struct VirtualPad {
    SDL_Joystick *joystick = nullptr;
    Uint16 low = 0, high = 0;
};

std::vector<Step> g_script;
std::size_t g_next_step = 0;
std::vector<Hold> g_holds;
VirtualPad g_virtual[4];

int SDLCALL virtual_rumble(void *user, Uint16 low, Uint16 high) {
    const int n = static_cast<int>(reinterpret_cast<std::intptr_t>(user));
    VirtualPad &v = g_virtual[n];
    if (low != v.low || high != v.high)
        std::fprintf(stderr, "[pad] frame %llu virtual controller %d rumbles: low %u high %u\n", static_cast<unsigned long long>(ps2::frames_run()), n, low, high);
    v.low = low;
    v.high = high;
    return 0;
}

Sint16 raw_axis(int control, int value) {
    // the game controller layer maps a trigger's whole joystick range onto 0..32767, so a trigger at rest is the joystick minimum
    if (control == SDL_CONTROLLER_AXIS_TRIGGERLEFT || control == SDL_CONTROLLER_AXIS_TRIGGERRIGHT)
        return static_cast<Sint16>(std::clamp(value * 2 - 32768, -32768, 32767));
    return static_cast<Sint16>(std::clamp(value, -32768, 32767));
}

void load_pad_script(const std::string &path) {
    std::FILE *f = ps2::os::open(path, "r");
    if (!f) {
        std::fprintf(stderr, "[pad] cannot read %s\n", path.c_str());
        return;
    }
    char line[256];
    int number = 0;
    while (std::fgets(line, sizeof line, f)) {
        ++number;
        char what[32] = {}, name[32] = {};
        unsigned long long frame = 0, frames = 0;
        int pad = 0, value = 0;
        if (line[0] == '#') continue;
        const int fields = std::sscanf(line, "%llu %31s %d %31s", &frame, what, &pad, name);
        if (fields <= 0) continue;
        Step step;
        step.frame = frame;
        step.pad = pad;
        const std::string w = what;
        bool ok = fields >= 3 && pad >= 0 && pad < 4;
        if (ok && (w == "plug" || w == "unplug")) step.kind = w == "plug" ? Step::kPlug : Step::kUnplug;
        else if (ok && w == "button" && std::sscanf(line, "%*u %*s %*d %*s %llu", &frames) == 1) {
            step.kind = Step::kButton;
            step.control = SDL_GameControllerGetButtonFromString(name);
            ok = step.control != SDL_CONTROLLER_BUTTON_INVALID;
        } else if (ok && w == "axis" && std::sscanf(line, "%*u %*s %*d %*s %d %llu", &value, &frames) == 2) {
            step.kind = Step::kAxis;
            step.control = SDL_GameControllerGetAxisFromString(name);
            step.value = value;
            ok = step.control != SDL_CONTROLLER_AXIS_INVALID;
        } else ok = false;
        if (!ok) {
            std::fprintf(stderr, "[pad] %s line %d is not a step: %s", path.c_str(), number, line);
            continue;
        }
        step.frames = frames;
        g_script.push_back(step);
    }
    std::fclose(f);
    std::stable_sort(g_script.begin(), g_script.end(), [](const Step &a, const Step &b) { return a.frame < b.frame; });
    std::fprintf(stderr, "[pad] playing %zu steps from %s on virtual controllers\n", g_script.size(), path.c_str());
}

void plug_virtual(int n, bool on) {
    VirtualPad &v = g_virtual[n];
    if (on == (v.joystick != nullptr)) return;
    if (!on) {
        const SDL_JoystickID id = SDL_JoystickInstanceID(v.joystick);
        SDL_JoystickClose(v.joystick);
        v.joystick = nullptr;
        for (int i = 0; i < SDL_NumJoysticks(); ++i)
            if (SDL_JoystickGetDeviceInstanceID(i) == id) {
                SDL_JoystickDetachVirtual(i);
                break;
            }
        return;
    }
    static const char *const kNames[4] = {"ps2run virtual controller 0", "ps2run virtual controller 1", "ps2run virtual controller 2",
                                          "ps2run virtual controller 3"};
    SDL_VirtualJoystickDesc desc;
    SDL_zero(desc);
    desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    desc.naxes = SDL_CONTROLLER_AXIS_MAX;
    desc.nbuttons = SDL_CONTROLLER_BUTTON_DPAD_RIGHT + 1;
    desc.name = kNames[n];
    desc.userdata = reinterpret_cast<void *>(static_cast<std::intptr_t>(n));
    desc.Rumble = virtual_rumble;
    const int device = SDL_JoystickAttachVirtualEx(&desc);
    v.joystick = device >= 0 ? SDL_JoystickOpen(device) : nullptr;
    if (!v.joystick) {
        std::fprintf(stderr, "[pad] cannot attach virtual controller %d: %s\n", n, SDL_GetError());
        return;
    }
    SDL_JoystickSetVirtualAxis(v.joystick, SDL_CONTROLLER_AXIS_TRIGGERLEFT, SDL_JOYSTICK_AXIS_MIN);
    SDL_JoystickSetVirtualAxis(v.joystick, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, SDL_JOYSTICK_AXIS_MIN);
}

// runs before SDL reads its events, which apply the values set here (and bring the plug and unplug events)
void play_pad_script() {
    const std::uint64_t now = ps2::frames_run();
    for (auto h = g_holds.begin(); h != g_holds.end();) {
        if (now < h->until) {
            ++h;
            continue;
        }
        if (SDL_Joystick *j = g_virtual[h->pad].joystick) {
            if (h->axis) SDL_JoystickSetVirtualAxis(j, h->control, raw_axis(h->control, 0));
            else SDL_JoystickSetVirtualButton(j, h->control, SDL_RELEASED);
        }
        h = g_holds.erase(h);
    }
    for (; g_next_step < g_script.size() && g_script[g_next_step].frame <= now; ++g_next_step) {
        const Step &s = g_script[g_next_step];
        if (s.kind == Step::kPlug || s.kind == Step::kUnplug) {
            plug_virtual(s.pad, s.kind == Step::kPlug);
            continue;
        }
        SDL_Joystick *j = g_virtual[s.pad].joystick;
        if (!j) {
            std::fprintf(stderr, "[pad] frame %llu: virtual controller %d is not plugged in\n", static_cast<unsigned long long>(now), s.pad);
            continue;
        }
        if (s.kind == Step::kAxis) SDL_JoystickSetVirtualAxis(j, s.control, raw_axis(s.control, s.value));
        else SDL_JoystickSetVirtualButton(j, s.control, SDL_PRESSED);
        g_holds.push_back(Hold{now + s.frames, s.pad, s.control, s.kind == Step::kAxis});
    }
}

// --- the key file and the key card ---

void apply_mouse_mode() {
    // a mouse that pushes a stick needs the pointer locked in the window, else it runs into the window's edge
    const bool want = g_window && (g_keys.mouse_stick != 0 || g_free_cam_mode.load()) && (SDL_GetWindowFlags(g_window) & SDL_WINDOW_INPUT_FOCUS);
    if ((SDL_GetRelativeMouseMode() == SDL_TRUE) != want) SDL_SetRelativeMouseMode(want ? SDL_TRUE : SDL_FALSE);
    g_mouse_sum_x = g_mouse_sum_y = 0;
    g_mouse_vx = g_mouse_vy = 0.0;
}

void remember_keys_time() {
    std::error_code error;
    const auto t = std::filesystem::last_write_time(ps2::os::path(g_keys_path), error);
    if (!error) g_keys_time = t;
}

// Reads keys.ini; writes it with the defaults when it is missing. A line that cannot be read is logged and ignored.
void load_keys() {
    std::string text;
    bool have = false;
    if (std::FILE *f = ps2::os::open(g_keys_path, "rb")) {
        char buffer[4096];
        std::size_t n;
        while ((n = std::fread(buffer, 1, sizeof buffer, f)) > 0) text.append(buffer, n);
        std::fclose(f);
        have = true;
    }
    // (2026-12-24, the new keys by the game's actions) a keys.ini from before them (no [race] part): kept beside as keys.ini.old,
    // the new one written - its old lines would bring the old layout back into the menus
    if (have && text.find("[race]") == std::string::npos) {
        std::error_code error;
        std::filesystem::rename(ps2::os::path(g_keys_path), ps2::os::path(g_keys_path + ".old"), error);
        std::fprintf(stderr, "[keys] %s: the keys before the race layout, kept as %s.old; new keys written\n", g_keys_path.c_str(), g_keys_path.c_str());
        if (!error) have = false, text.clear();
    }
    if (have) {
    } else if (std::FILE *out = ps2::os::open(g_keys_path, "w")) {
        const std::string defaults = keymap::default_file_text();
        std::fwrite(defaults.data(), 1, defaults.size(), out);
        std::fclose(out);
        std::fprintf(stderr, "[keys] wrote %s with the default keys\n", g_keys_path.c_str());
    } else {
        std::fprintf(stderr, "[keys] cannot write %s: the default keys are used and cannot be changed\n", g_keys_path.c_str());
    }
    keymap::Layouts layouts;
    std::vector<std::string> problems;
    if (have) keymap::parse_file(text, layouts, problems);
    for (const std::string &p : problems) std::fprintf(stderr, "[keys] %s, %s\n", g_keys_path.c_str(), p.c_str());
    keymap::Config &config = layouts.menus;
    {
        std::lock_guard lock(g_keys_lock);
        g_keys = config;
        g_keys_race = layouts.race;
    }
    g_input_generation.fetch_add(1);
    if (!g_look_forced && config.look >= 0) g_look = config.look;
    g_keys.look = g_look;
    ps2::set_video_options(static_cast<std::uint32_t>(g_look));
    remember_keys_time();
    std::fprintf(stderr, "[keys] %s: %s%zu problem%s; mouse stick %s\n", g_keys_path.c_str(), have ? "read, " : "defaults, ", problems.size(),
                 problems.size() == 1 ? "" : "s", g_keys.mouse_stick == 0 ? "off" : g_keys.mouse_stick == 1 ? "left" : "right");
    apply_mouse_mode();
}

// when the window gets the focus back, and when the key card opens: pick up changes the player made to keys.ini
void reload_keys_if_changed() {
    if (g_keys_path.empty()) return;
    std::error_code error;
    const auto t = std::filesystem::last_write_time(ps2::os::path(g_keys_path), error);
    if (error || t != g_keys_time) load_keys();  // missing: written again with the defaults
}

#ifdef _WIN32
void edit_keys_file() {
    const std::wstring path = ps2::os::path(g_keys_path).wstring();
    if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
        ShellExecuteW(nullptr, L"open", L"notepad.exe", (L"\"" + path + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}
#endif

// F1 (or the help key, H by default): the key card. A message box of the system. The buttons are the quick save and the quick load,
// for laptops where F5 and F8 need the Fn key.
//
// Windows and macOS: the box blocks the window thread while it is open (Windows keeps answering the window's messages inside the box;
// the game holds: the picture stands, the sound goes quiet, and it goes on where it was when the box closes).
//
// Everywhere else (Linux, the BSDs): the box runs on a thread of its own and the game keeps running behind it. SDL's box there is a
// separate program (zenity) or a window of the compositor, and the window thread must never wait for it: a box that is hidden by the
// compositor, opened on another workspace, or simply not noticed stopped the whole game for as long as it stood (the window thread
// answers the compositor, draws the pictures and takes the emulation's frames; GTA III froze 14 s that way on 2026-10-29,
// docs/linux.md "The window freeze"). The answer is taken in poll(), on the window thread.
#if !defined(_WIN32) && !defined(__APPLE__)
#define PS2_KEY_CARD_ON_A_THREAD 1
#endif

enum KeyCardChoice { kCardClose, kCardSave, kCardLoad, kCardEdit };

struct KeyCard {
    std::string text;
    std::atomic<int> state{0};  // 0 no box, 1 the box is open (its thread is in SDL_ShowMessageBox), 2 closed, the answer waits in poll()
    std::atomic<int> chosen{kCardClose};
    std::atomic<bool> failed{false};
    ps2::hitch::Clock::time_point opened{};
};
// never destroyed: a box that is still open when the program ends must not meet a destroyed object
KeyCard &g_card = *new KeyCard;
Uint32 g_focus_gained_ticks = 0;  // when the window last got the keyboard focus, for the log line when the card opens

// what happens after the box: the cursor back, the mouse mode again, the button that was chosen
void key_card_answer(int chosen) {
    SDL_ShowCursor(SDL_DISABLE);
    apply_mouse_mode();
    if (chosen == kCardSave) ps2::quick_request(ps2::QuickKey::save);
    else if (chosen == kCardLoad) ps2::quick_request(ps2::QuickKey::load);
#ifdef _WIN32
    else if (chosen == kCardEdit) edit_keys_file();
#endif
}

// the window's place, kept beside the memory card (window.ini: "x y width height" - the lead, 2026-12-16: "I snapped my game
// window to the right, check it and remember"): read at the start, written half a second after it was last moved or resized
// and at the window's closing. A place off every screen is not used; full screen and maximised are not kept
struct WindowPlace {
    int x = 0, y = 0, w = 0, h = 0;
    bool operator==(const WindowPlace &) const = default;
};
WindowPlace g_place;             // as in the file
Uint32 g_place_changed = 0;      // when it was last moved (0: nothing to write)
std::string place_path() { return ps2::quick_folder("window.ini"); }
bool load_place() {
    std::ifstream in(ps2::os::path(place_path()));
    WindowPlace p;
    if (!(in >> p.x >> p.y >> p.w >> p.h) || p.w < 320 || p.h < 240) return false;
    const SDL_Rect at{p.x, p.y, p.w, p.h};
    for (int i = 0; i < SDL_GetNumVideoDisplays(); ++i) {
        SDL_Rect screen, seen;
        if (SDL_GetDisplayBounds(i, &screen) == 0 && SDL_IntersectRect(&at, &screen, &seen) && seen.w >= 200 && seen.h >= 150) {
            g_place = p;
            return true;
        }
    }
    std::fprintf(stderr, "[window] window.ini's place %d,%d %dx%d is off the screen: not used\n", p.x, p.y, p.w, p.h);
    return false;
}
void save_place(bool now) {
    if (!g_window || !g_place_changed || (!now && SDL_GetTicks() - g_place_changed < 500u)) return;
    g_place_changed = 0;
    if (SDL_GetWindowFlags(g_window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_MAXIMIZED | SDL_WINDOW_MINIMIZED)) return;
    WindowPlace p;
    SDL_GetWindowPosition(g_window, &p.x, &p.y);
    SDL_GetWindowSize(g_window, &p.w, &p.h);
    if (p == g_place || p.w < 320 || p.h < 240) return;
    g_place = p;
    std::ofstream(ps2::os::path(place_path())) << p.x << ' ' << p.y << ' ' << p.w << ' ' << p.h << '\n';
}

// the window thread, once per pass of poll(): the box on its thread has closed
void take_key_card_answer() {
#ifdef PS2_KEY_CARD_ON_A_THREAD
    if (g_card.state.load(std::memory_order_acquire) != 2) return;
    const double seconds = ps2::hitch::ms_since(g_card.opened) / 1000.0;
    if (!g_card.failed.load()) std::fprintf(stderr, "[keys] the key card was closed after %.1f s (the game ran on behind it)\n", seconds);
    const int chosen = g_card.chosen.load();
    g_card.state.store(0, std::memory_order_release);
    key_card_answer(chosen);
#endif
}

// why: the name of the key that opened it, for the log (how a card opens that nobody meant to open is the question this answers)
void show_key_card(const char *why) {
#ifdef PS2_KEY_CARD_ON_A_THREAD
    if (g_card.state.load(std::memory_order_acquire) != 0) return;  // one box at a time
#endif
    reload_keys_if_changed();
    g_card.text = ps2::driving() ? keymap::race_card_text(g_keys_race) : keymap::card_text(g_keys);
    if (!g_keys_path.empty()) g_card.text += "\nTo change keys, edit this file (the game reads it again when you come back):\n" + g_keys_path + "\n";
    if (g_notice_text == "F1 = keys") {
        g_notice_text.clear();
        refresh_title();
    }
    const Uint32 since_focus = SDL_GetTicks() - g_focus_gained_ticks;
    std::fprintf(stderr, "[keys] the key card opens (%s; the window got the keyboard focus %s)\n", why,
                 g_focus_gained_ticks && since_focus < 3000 ? (std::to_string(since_focus) + " ms before").c_str() : "more than 3 s before or never");
    SDL_SetRelativeMouseMode(SDL_FALSE);  // the box needs the pointer
    SDL_ShowCursor(SDL_ENABLE);
    g_card.opened = ps2::hitch::Clock::now();
#ifdef PS2_KEY_CARD_ON_A_THREAD
    g_card.failed.store(false);
    g_card.chosen.store(kCardClose);
    g_card.state.store(1, std::memory_order_release);
    std::thread([] {
        SDL_MessageBoxButtonData buttons[] = {
            {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, kCardClose, "Close"},
            {0, kCardSave, "Quick save (F5)"},
            {0, kCardLoad, "Quick load (F8)"},
        };
        SDL_MessageBoxData box{};
        box.flags = SDL_MESSAGEBOX_INFORMATION;
        box.window = nullptr;  // the box is not tied to the game window, whose thread is not the one that waits for it
        box.title = "Keys (F1)";
        box.message = g_card.text.c_str();
        box.numbuttons = static_cast<int>(std::size(buttons));
        box.buttons = buttons;
        int chosen = kCardClose;
        if (SDL_ShowMessageBox(&box, &chosen) != 0) {
            std::fprintf(stderr, "[keys] cannot show the key card: %s\n", SDL_GetError());
            g_card.failed.store(true);
            chosen = kCardClose;
        }
        g_card.chosen.store(chosen);
        g_card.state.store(2, std::memory_order_release);
    }).detach();
#else
    SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, kCardClose, "Close"},
        {0, kCardSave, "Quick save (F5)"},
        {0, kCardLoad, "Quick load (F8)"},
#ifdef _WIN32
        {0, kCardEdit, "Edit keys.ini"},
#endif
    };
    SDL_MessageBoxData box{};
    box.flags = SDL_MESSAGEBOX_INFORMATION;
    box.window = g_window;
    box.title = "Keys (F1)";
    box.message = g_card.text.c_str();
    box.numbuttons = static_cast<int>(std::size(buttons));
    box.buttons = buttons;
    int chosen = kCardClose;
    if (SDL_ShowMessageBox(&box, &chosen) != 0) {
        std::fprintf(stderr, "[keys] cannot show the key card: %s\n", SDL_GetError());
        chosen = kCardClose;
    }
    key_card_answer(chosen);
#endif
}

// A stick pushed by keys: all the way in a direction; two keys make a diagonal that is as far from the middle as a straight push
// (not 1.4 times as far, which the game would take as a push past the stick's circle).
void push_stick(int dx, int dy, std::uint8_t &x, std::uint8_t &y) {
    const bool diagonal = dx != 0 && dy != 0;
    if (dx) x = diagonal ? static_cast<std::uint8_t>(0x80 + dx * 90) : (dx < 0 ? 0x00 : 0xFF);
    if (dy) y = diagonal ? static_cast<std::uint8_t>(0x80 + dy * 90) : (dy < 0 ? 0x00 : 0xFF);
}

// the mouse as a stick: how fast it moves, sampled every 16 ms (the window thread runs more often than the game's frames)
void mouse_stick_value(std::uint8_t &x, std::uint8_t &y) {
    const Uint32 now = SDL_GetTicks();
    const Uint32 dt = now - g_mouse_sample;
    if (dt >= 16) {
        g_mouse_vx = g_mouse_vx * 0.5 + 0.5 * g_mouse_sum_x / dt;
        g_mouse_vy = g_mouse_vy * 0.5 + 0.5 * g_mouse_sum_y / dt;
        g_mouse_sum_x = g_mouse_sum_y = 0;
        g_mouse_sample = now;
    }
    const auto level = [&](double v) {
        double d = v * 60.0 * g_keys.mouse_speed;
        // past the game's own dead zone at once, so slow mouse moves still turn the camera
        if (std::abs(d) > 2.0) d += std::copysign(g_keys.mouse_deadzone * 127.0, d);
        return static_cast<std::uint8_t>(std::clamp(128.0 + d, 0.0, 255.0));
    };
    x = level(g_keys.mouse_invert & 1 ? -g_mouse_vx : g_mouse_vx);
    y = level(g_keys.mouse_invert & 2 ? -g_mouse_vy : g_mouse_vy);
}

bool modern_mode();  // (below)
// the track editor's session (set by the game port when the main menu's Track Editor starts its race, cleared back at
// the main menu): the keyboard and the controller shortcuts change only then (the lead, 2026-11-17)
std::atomic<bool> g_editor_session{false};

// the keyboard and the mouse as the first controller; OFF in a track editor session (the lead, 2026-11-16: "remove ALL of
// the keyboard mappings", then 2026-11-17: only when the Track Editor is picked in the main menu): nothing pressed, both
// sticks centred - the controller alone drives it
bool debug_mode();  // (below: NFS_DEBUG=1)
// (2026-12-24, the lead: in the Windows build under Wine a held Left / Right kept the car select scrolling for a second after
// it was let go - keyboard only) a held key's repeats can come as a release and a press again (Wine) instead of repeats: the
// game saw the button pressed anew ~30 times a second, a car a press. A key let go counts as held for kBridgeMs more, so a
// release + press pair is one hold (a real release ends kBridgeMs later: under 2 frames)
constexpr Uint32 kBridgeMs = 35;
std::atomic<Uint32> g_key_up_at[SDL_NUM_SCANCODES];
void read_keyboard(std::uint16_t &pressed, std::uint8_t &lx, std::uint8_t &ly, std::uint8_t &rx, std::uint8_t &ry) {
    pressed = 0, lx = ly = rx = ry = 0x80;
    if (g_editor_session.load() || g_free_cam_mode.load()) return;  // (the debug free cam: the keyboard flies the camera)
    static const std::uint16_t kDpad[] = {kUp, kDown, kLeft, kRight};
    const Uint8 *keys = SDL_GetKeyboardState(nullptr);
    // mouse buttons only count while the window is the one in front (a click on another window is not for the game)
    const bool focus = !g_window || (SDL_GetWindowFlags(g_window) & SDL_WINDOW_INPUT_FOCUS);
    const Uint32 mouse = focus ? SDL_GetMouseState(nullptr, nullptr) : 0;
    const Uint32 now = SDL_GetTicks();
    const auto down = [&](int input) {
        switch (input) {
        case keymap::kMouseLeft: return (mouse & SDL_BUTTON_LMASK) != 0;
        case keymap::kMouseMiddle: return (mouse & SDL_BUTTON_MMASK) != 0;
        case keymap::kMouseRight: return (mouse & SDL_BUTTON_RMASK) != 0;
        case keymap::kMouseX1: return (mouse & SDL_BUTTON_X1MASK) != 0;
        case keymap::kMouseX2: return (mouse & SDL_BUTTON_X2MASK) != 0;
        case keymap::kWheelUp: return static_cast<Sint32>(g_wheel_up_until - now) > 0;
        case keymap::kWheelDown: return static_cast<Sint32>(g_wheel_down_until - now) > 0;
        // (the lead 2026-12-24) NFS_DEBUG=1: its command keys (0 - 9, I, O) are the debug commands' only, not the game's buttons
        default: return input > 0 && input < SDL_NUM_SCANCODES && (keys[input] != 0 || now - g_key_up_at[input].load(std::memory_order_relaxed) < kBridgeMs) &&
                        !(debug_mode() && ((input >= SDL_SCANCODE_1 && input <= SDL_SCANCODE_0) || input == SDL_SCANCODE_I || input == SDL_SCANCODE_O));
        }
    };
    const keymap::Config &layout = ps2::driving() ? g_keys_race : g_keys;  // (2026-12-24) the race's keys while driving
    // (ps2::race_menu) in a race's pause / post-race menu Enter chooses (Cross) and does not also resume (Start)
    const bool enter_not_start = !ps2::driving() && ps2::race_menu();
    const auto any = [&](int action) {
        for (int input : layout.inputs[action]) {
            if (enter_not_start && action == keymap::Start && (input == SDL_SCANCODE_RETURN || input == SDL_SCANCODE_KP_ENTER)) continue;
            if (down(input)) return true;
        }
        return false;
    };
    for (int i = 0; i < 4; ++i)
        if (any(keymap::DpadUp + i)) pressed |= kDpad[i];
    static const struct {
        int action;
        std::uint16_t mask;
    } kButtons[] = {
        {keymap::Cross, kCross}, {keymap::Circle, kCircle}, {keymap::Square, kSquare}, {keymap::Triangle, kTriangle},
        {keymap::L1, kL1},       {keymap::R1, kR1},         {keymap::L2, kL2},         {keymap::R2, kR2},
        {keymap::L3, kL3},       {keymap::R3, kR3},         {keymap::Start, kStart},   {keymap::Select, kSelect},
    };
    for (const auto &b : kButtons)
        if (any(b.action)) pressed |= b.mask;
    if (any(keymap::Rage)) pressed |= kL3 | kR3;
    // two opposite keys together cancel each other
    const int ldx = (any(keymap::LeftRight) ? 1 : 0) - (any(keymap::LeftLeft) ? 1 : 0);
    const int ldy = (any(keymap::LeftDown) ? 1 : 0) - (any(keymap::LeftUp) ? 1 : 0);
    const int rdx = (any(keymap::RightRight) ? 1 : 0) - (any(keymap::RightLeft) ? 1 : 0);
    const int rdy = (any(keymap::RightDown) ? 1 : 0) - (any(keymap::RightUp) ? 1 : 0);
    push_stick(ldx, ldy, lx, ly);
    push_stick(rdx, rdy, rx, ry);
    if (ldx || ldy) {
        g_last_dx = ldx;
        g_last_dy = ldy;
    }
    // The roll: God of War's evade is a push of the right stick. While the roll key is held the walk keys push it too (the left
    // stick keeps its push, so Kratos faces the way he rolls); held with no walk key, it rolls the way he was last walking.
    if (any(keymap::Roll)) {
        const bool walking = ldx || ldy;
        push_stick(walking ? ldx : g_last_dx, walking ? ldy : g_last_dy, rx, ry);
    }
    if (g_keys.mouse_stick) {
        std::uint8_t mx = 0x80, my = 0x80;
        mouse_stick_value(mx, my);
        std::uint8_t &sx = g_keys.mouse_stick == 1 ? lx : rx, &sy = g_keys.mouse_stick == 1 ? ly : ry;
        if (sx == 0x80) sx = mx;
        if (sy == 0x80) sy = my;
    }
}

// NFS_DEBUG=1 (DEBUG_MODE.md, H45): L3 + R3 together on the first controller hands that controller and the
// keyboard over to port 2, where the beta's debug camera listens (DebugWorldCameraMover: free camera, move the player's
// car); port 1 then sees a pad with nothing pressed. The same again hands it back.
bool g_debug_port2 = false;

bool debug_mode() {
    static const bool on = [] { const char *v = std::getenv("NFS_DEBUG"); return v && *v == '1'; }();
    return on;
}

std::atomic<std::uint32_t> g_debug_keys{0};
// NFS_MODE=modern: D-pad down on the first controller switches the handling (extreme <-> debug, native/modern_mode.cpp);
// the game does not see it
std::atomic<std::uint32_t> g_modern_keys{0};
void toggle_fog();  // F6: the fog on / off (below)
std::atomic<bool> g_in_race{false};
// The track editor (TRACK_EDITOR_PLAN.md, the lead 2026-11-16): F4 in a race toggles edit mode (Modern mode); while it is on
// the first controller drives the editor (native/track_editor.cpp reads it through ps2::edit_pad), the game sees a pad with
// nothing pressed and the controller shortcuts below (D-pad screenshot / handling, R1 report) are off
std::atomic<bool> g_edit_mode{false};
// The handling panel (native/tuning_panel.cpp, the lead 2026-11-25: a pause menu tab for the handling values): the first
// controller's buttons as pressed (ps2::host_buttons, before any filtering), and while the panel is open the game sees a
// pad with nothing pressed (ps2::set_pad_capture)
std::atomic<std::uint16_t> g_host_buttons{0};
std::atomic<bool> g_host_ps_button{false};  // (host_ps_button)
std::atomic<bool> g_pad_capture{false};
std::atomic<std::uint16_t> g_pad_pass{0};  // (set_pad_capture)
std::atomic<std::uint64_t> g_edit_pad{0x80808080ull << 16};

bool modern_mode() {
    static const bool on = [] { const char *v = std::getenv("NFS_MODE"); return v && std::string(v) == "modern"; }();
    return on;
}

void toggle_debug_port2() {
    g_debug_port2 = !g_debug_port2;
    std::fprintf(stderr, "[debug] the first controller drives %s\n", g_debug_port2 ? "port 2 (the debug camera)" : "port 1 (the car)");
}

// (H109, the lead 2026-11-17: "4 controllers connected to the game; for debug testing C cycles my controller from 1 to 4")
// the player the first controller and the keyboard drive (0..3); that player's own controller, if any, drives player 1
int g_driven = 0;
void cycle_driven_player() {
    g_driven = (g_driven + 1) % ps2::kHostPads;
    g_notice_text = "Controller 1 drives player " + std::to_string(g_driven + 1) + " (N)";
    g_notice_until = SDL_GetTicks() + 3000;
    std::fprintf(stderr, "[pad] the first controller and the keyboard drive player %d (N / Insert)\n", g_driven + 1);
}

// the physical controller (and the keyboard) read for this port: the first one for port 2 while handed over
int source_of(int port) {
    int source = !g_debug_port2 || port > 1 ? port : port == 1 ? 0 : -1;
    if (const int k = ps2::player_offset()) source = (port + k) % ps2::kHostPads;  // (H109: the second car select round)
    if (g_driven && source >= 0) source = source == g_driven ? 0 : source == 0 ? g_driven : source;  // (H109: C swaps the first with it)
    return source;
}

// (the lead 2026-12-24, the Controller page's Manage row, Player 1 only) 0 Key/Pad: the keyboard and the first controller both drive
// player 1 (as before); 1 Keyboard: the keyboard alone drives player 1 and each controller one player further (the first player 2,
// the second 3, the third 4). PS2_PAD_MANAGE=keypad | keyboard (settings.ini), ps2_set_pad_manage from the menu at once. Not while a
// debug hand-over, the player cycle (Insert) or the second car select round moves the players
std::atomic<int> g_manage{-1};
bool manage_keyboard() {
    int v = g_manage.load();
    if (v < 0) g_manage.store(v = ps2::os::env("PS2_PAD_MANAGE") == "keyboard" ? 1 : 0);
    return v == 1 && !g_debug_port2 && g_driven == 0 && ps2::player_offset() == 0 && keyboard_slot() == 0 && input_only() == 0;
}
SDL_GameController *pad_of(int port) {
    if (manage_keyboard()) return port > 0 && port <= ps2::kHostPads ? g_pads[port - 1] : nullptr;
    const int source = source_of(port);
    return source >= 0 ? g_pads[source] : nullptr;
}

// PS2_PAD_FRESH=1 (the lead 2026-12-14: "a little hitch in the controller could lead to the camera movement being
// hitchy, looks same as if the performance is bad"). The controller is read once a pass of the window thread's loop,
// which also draws the pictures: the stick a frame takes is the newest read's, 0 - 13 ms old in the 16-car races
// (PS2_PAD_LOG=1: middle 2 ms, the worst 1 % 9 - 12 ms) - a different age every frame, so a stick moving evenly reaches
// the game unevenly. With it the emulation thread reads player 1's sticks and triggers itself just before the frame takes
// the pads (ps2::Options::before_pads): the controller's state as SDL has it at that moment. Only the values the window
// thread's last read took from the controller as they are (g_fresh_mask: not a stick the keyboard or the mouse drives,
// not while the editor / photo mode has the pad, a trigger only while it is pressed as a trigger); the buttons, the
// rumble and everything else stay the window thread's.
std::atomic<unsigned> g_fresh_mask{0};  // bits 0-3: rx, ry, lx, ly (set_pad_axis's numbers); 4: l2's pressure, 5: r2's
void fresh_sticks() {
    const unsigned mask = g_fresh_mask.load();
    if (!mask) return;
    const std::unique_lock<std::mutex> hold(g_pads_lock, std::try_to_lock);
    if (!hold) return;
    SDL_GameController *pad = pad_of(0);
    if (!pad) return;
    SDL_GameControllerUpdate();
    static const SDL_GameControllerAxis kAxes[4] = {SDL_CONTROLLER_AXIS_RIGHTX, SDL_CONTROLLER_AXIS_RIGHTY, SDL_CONTROLLER_AXIS_LEFTX, SDL_CONTROLLER_AXIS_LEFTY};
    for (int a = 0; a < 4; ++a)
        if (mask & (1u << a)) ps2::set_pad_axis(a, axis(pad, kAxes[a]), 0);
    constexpr int kRest = 330;  // (as poll_port's trigger)
    for (int t = 0; t < 2; ++t) {
        if (!(mask & (16u << t))) continue;
        const int v = SDL_GameControllerGetAxis(pad, t == 0 ? SDL_CONTROLLER_AXIS_TRIGGERLEFT : SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
        if (v > kRest) ps2::set_pad_pressure(8 + t, static_cast<std::uint8_t>(std::clamp((v - kRest) * 255 / (32767 - kRest), 1, 255)), 0);
    }
    ps2::pads_were_read();
}

void poll_port(int port) {
    static bool plugged[ps2::kHostPads] = {};
    unsigned fresh = 0;
    const int source = source_of(port);
    SDL_GameController *pad = pad_of(port);
    // (the keyboard alone counts as a pad: port 2 while handed over, (H109) the keyboard's player when not player 1)
    const bool keys = manage_keyboard() ? port == 0 : source >= 0 && source == keyboard_slot() && input_only() != 2;
    // (H109) in Modern mode every player's controller counts as plugged in (idle without one): four for the game port
    const bool connected = pad != nullptr || (port == 1 && g_debug_port2) || (keys && port != 0) || modern_mode();
    if (port > 0 && plugged[port] != connected) {
        plugged[port] = connected;
        ps2::set_pad_connected(port, plugged[port]);
    }
    std::uint16_t pressed = 0;
    std::uint8_t l2 = 0xFF, r2 = 0xFF;
    std::uint8_t lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80;
    if (keys) read_keyboard(pressed, lx, ly, rx, ry);
    if (pad) {
        for (const PadBinding &b : kPadButtons)
            if (SDL_GameControllerGetButton(pad, b.button)) pressed |= b.mask;
        // a trigger's travel to the pressure byte 1..255 across all of it (the lead 2026-11-25: "make the range of motion of R2
        // and L2 be mapped to brake percentage and throttle percentage"): a rest dead zone of 1 % (a trigger never reads
        // exactly 0 at rest), then linear: the game's handlers take the byte / 255 as the pedal (RealDriver::JoyHandler_Throttle
        // / _Brake; the x 4 "stiff throttle" off for the trigger configurations, native/trigger_controls.cpp). Until then:
        // nothing under 6 % of the travel, then a jump to 6 %.
        const auto trigger = [&](SDL_GameControllerAxis a, std::uint16_t bit, std::uint8_t &pressure) {
            constexpr int kRest = 330;  // (1 % of 32767)
            const int v = SDL_GameControllerGetAxis(pad, a);
            if (v <= kRest || (pressed & bit)) return;
            pressed |= bit;
            fresh |= bit == kL2 ? 16u : 32u;
            pressure = static_cast<std::uint8_t>(std::clamp((v - kRest) * 255 / (32767 - kRest), 1, 255));
        };
        trigger(SDL_CONTROLLER_AXIS_TRIGGERLEFT, kL2, l2);
        trigger(SDL_CONTROLLER_AXIS_TRIGGERRIGHT, kR2, r2);
        if (lx == 0x80) lx = axis(pad, SDL_CONTROLLER_AXIS_LEFTX), fresh |= 4u;
        if (ly == 0x80) ly = axis(pad, SDL_CONTROLLER_AXIS_LEFTY), fresh |= 8u;
        if (rx == 0x80) rx = axis(pad, SDL_CONTROLLER_AXIS_RIGHTX), fresh |= 1u;
        if (ry == 0x80) ry = axis(pad, SDL_CONTROLLER_AXIS_RIGHTY), fresh |= 2u;
        // (2026-12-24, the lead: the icons did not switch to the pad) the device last touched, from the pad as it is read here
        // (its button events did not reach the event loop's check): a button, a trigger or a stick pushed past half way
        if (port == 0) {
            bool used = false;
            for (const PadBinding &b : kPadButtons) used = used || SDL_GameControllerGetButton(pad, b.button);
            for (const SDL_GameControllerAxis a : {SDL_CONTROLLER_AXIS_LEFTX, SDL_CONTROLLER_AXIS_LEFTY, SDL_CONTROLLER_AXIS_RIGHTX, SDL_CONTROLLER_AXIS_RIGHTY,
                                                   SDL_CONTROLLER_AXIS_TRIGGERLEFT, SDL_CONTROLLER_AXIS_TRIGGERRIGHT})
                used = used || std::abs(SDL_GameControllerGetAxis(pad, a)) > 16000;
            if (used) {
                const SDL_GameControllerType type = SDL_GameControllerGetType(pad);
                touched(type == SDL_CONTROLLER_TYPE_PS3 || type == SDL_CONTROLLER_TYPE_PS4 || type == SDL_CONTROLLER_TYPE_PS5 ? 2 : 1);
            }
        }
    }
    rumble(port);
    if (port == 0 && source == 0) g_host_buttons.store(pressed), g_host_ps_button.store(pad && SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_GUIDE));
    if (port == 0 && source == 0 && g_pad_capture.load()) {
        fresh = 0;
        // (photo mode reads the sticks through ps2::edit_pad, as the editor)
        g_edit_pad.store(pressed | (static_cast<std::uint64_t>(lx) << 16) | (static_cast<std::uint64_t>(ly) << 24) |
                         (static_cast<std::uint64_t>(rx) << 32) | (static_cast<std::uint64_t>(ry) << 40));
        pressed &= g_pad_pass.load();
        lx = ly = rx = ry = 0x80;
        l2 = r2 = 0xFF;
    }
    if (port == 0 && source == 0 && g_edit_mode.load()) {
        fresh = 0;
        g_edit_pad.store(pressed | (static_cast<std::uint64_t>(lx) << 16) | (static_cast<std::uint64_t>(ly) << 24) |
                         (static_cast<std::uint64_t>(rx) << 32) | (static_cast<std::uint64_t>(ry) << 40));
        pressed = 0;
        lx = ly = rx = ry = 0x80;
        l2 = r2 = 0xFF;
    }
    if (source == 0 && g_in_race.load()) {
        // in a race only (the D-pad moves through the menus): D-pad up takes a screenshot; in Modern mode D-pad down switches
        // the handling. The game sees neither.
        static bool up = false, down = false;
        if ((pressed & kUp) && !up) ps2::quick_request(ps2::QuickKey::screenshot);
        up = (pressed & kUp) != 0;
        pressed &= static_cast<std::uint16_t>(~kUp);
        if (modern_mode()) {
            if ((pressed & kDown) && !down) g_modern_keys.fetch_or(1u);
            down = (pressed & kDown) != 0;
            pressed &= static_cast<std::uint16_t>(~kDown);
        }
    }
    // (NFSHP2, the lead 2026-12-16; ray tracing's until then) Select in Modern mode with NFS_BAKE_DIR set: the baked colours / EA's live (bit 3 of
    // modern_keys_take), in races and menus; the game does not see it
    static const bool bake_set = [] { const char *v = std::getenv("NFS_BAKE_DIR"); return v && *v; }();
    if (source == 0 && port == 0 && bake_set && modern_mode()) {
        static bool held = false, baked = true;
        if ((pressed & kSelect) && !held) {
            g_modern_keys.fetch_or(8u);
            baked = !baked;
            g_notice_text = baked ? "Baked colours (Select)" : "EA's colours (Select)";
            g_notice_until = SDL_GetTicks() + 3000u;
            refresh_title();
        }
        held = (pressed & kSelect) != 0;
        pressed &= static_cast<std::uint16_t>(~kSelect);
    }
    if (debug_mode() && source == 0) {
        static bool combo = false;  // L3 + R3: the hand-over, not passed to the game
        const bool both = (pressed & (kL3 | kR3)) == (kL3 | kR3);
        if (both && !combo) toggle_debug_port2();
        combo = both;
        if (both) pressed &= static_cast<std::uint16_t>(~(kL3 | kR3));
    }
    // PS2_R1_SAVE=1: R1 on the first controller writes the problem report, as F9 (a test binding, 2026-11-09), and the game does not see
    // it. Off since 2026-12-27 (the lead: "Yes, fix R1"): it was still on in the release, and players had no R1.
    static const bool r1_save = [] { const char *v = std::getenv("PS2_R1_SAVE"); return v && *v && *v != '0'; }();
    if (r1_save && port == 0) {
        static bool held = false;
        if ((pressed & kR1) && !held) ps2::quick_request(ps2::QuickKey::report);
        held = (pressed & kR1) != 0;
        pressed &= static_cast<std::uint16_t>(~kR1);
    }
    if (port == 0) g_fresh_mask.store(fresh);
    static std::uint64_t last[ps2::kHostPads] = {~0ull, ~0ull, ~0ull, ~0ull};
    const std::uint64_t state = pressed | (static_cast<std::uint64_t>(rx) << 16) | (static_cast<std::uint64_t>(ry) << 24) | (static_cast<std::uint64_t>(lx) << 32) |
                                (static_cast<std::uint64_t>(ly) << 40) | (static_cast<std::uint64_t>(l2) << 48) | (static_cast<std::uint64_t>(r2) << 56);
    if (state == last[port]) return;
    last[port] = state;
    if (g_pad_log) {
        static const char *const kNames[16] = {"select", "l3", "r3", "start", "up", "right", "down", "left",
                                               "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"};
        std::string names;
        for (int i = 0; i < 16; ++i)
            if (pressed & (1u << i)) names += std::string(" ") + kNames[i];
        std::fprintf(stderr, "[pad] frame %llu port %d buttons %04X%s, left stick %u %u, right stick %u %u, l2 %u r2 %u\n",
                     static_cast<unsigned long long>(ps2::frames_run()), port + 1, pressed, names.empty() ? " none" : names.c_str(), lx, ly, rx, ry,
                     pressed & kL2 ? l2 : 0, pressed & kR2 ? r2 : 0);
    }
    ps2::set_pad_pressure(8, l2, port);
    ps2::set_pad_pressure(9, r2, port);
    ps2::set_pad_buttons(pressed, port);
    ps2::set_pad_axis(0, rx, port);
    ps2::set_pad_axis(1, ry, port);
    ps2::set_pad_axis(2, lx, port);
    ps2::set_pad_axis(3, ly, port);
}

// F2: the next look. The title says which one, and the choice goes into keys.ini (the other lines of the file stay as they are).
// F6: the game port's fog on -> half -> off (bit 1 of modern_keys_take; NFSHP2's native fog)
void toggle_fog() {
    static int state = 0;  // as the game port's: on, half, off
    static const char *const names[3] = {"on", "half", "off"};
    state = (state + 1) % 3;
    g_modern_keys.fetch_or(2u);
    g_notice_text = std::string("Fog (F6): ") + names[state];
    g_notice_until = SDL_GetTicks() + 4000;
    refresh_title();
}

// F7: the game port reads its track editor file again (bit 2 of modern_keys_take; NFSHP2 H78: the collision drawn in Blender)
void reload_track_file() {
    g_modern_keys.fetch_or(4u);
    g_notice_text = "Track file reloaded (F7)";
    g_notice_until = SDL_GetTicks() + 3000;
    refresh_title();
}

// The number row as the function keys (the lead, 2026-12-19: a MacBook's need Fn): 1 .. 9 = F1 .. F9, 0 = F10, - = F11, = is F12; the function keys
// work as before. Not in debug mode (its numbers are its own), not in a track editor session, not with Command / Control / Alt held, and not a
// number that keys.ini gives to a button.
void number_as_function(SDL_Event &e) {
    if (e.type != SDL_KEYDOWN || debug_mode() || g_editor_session.load() || (e.key.keysym.mod & (KMOD_CTRL | KMOD_ALT | KMOD_GUI))) return;
    const int key = e.key.keysym.scancode;
    if (!((key >= SDL_SCANCODE_1 && key <= SDL_SCANCODE_0) || key == SDL_SCANCODE_MINUS || key == SDL_SCANCODE_EQUALS)) return;
    for (const auto *layout : {&g_keys, &g_keys_race})
        for (const auto &inputs : layout->inputs)
            if (std::find(inputs.begin(), inputs.end(), key) != inputs.end()) return;
    e.key.keysym.scancode = key == SDL_SCANCODE_MINUS ? SDL_SCANCODE_F11 : key == SDL_SCANCODE_EQUALS ? SDL_SCANCODE_F12 : static_cast<SDL_Scancode>(SDL_SCANCODE_F1 + (key - SDL_SCANCODE_1));
}

void cycle_look() {
    g_look = (g_look + 1) % keymap::kLookCount;
    g_keys.look = g_look;
    ps2::set_video_options(static_cast<std::uint32_t>(g_look));
    g_notice_text = std::string("Picture look (F2): ") + keymap::look_name(g_look);
    g_notice_until = SDL_GetTicks() + 4000;
    refresh_title();
    std::fprintf(stderr, "[video] picture look %d: %s\n", g_look, keymap::look_name(g_look));
    if (g_keys_path.empty() || g_look_forced) return;
    std::string text;
    if (std::FILE *f = ps2::os::open(g_keys_path, "rb")) {
        char buffer[4096];
        std::size_t n;
        while ((n = std::fread(buffer, 1, sizeof buffer, f)) > 0) text.append(buffer, n);
        std::fclose(f);
    } else {
        text = keymap::default_file_text();
    }
    text = keymap::with_look(text, g_look);
    if (std::FILE *out = ps2::os::open(g_keys_path, "wb")) {
        std::fwrite(text.data(), 1, text.size(), out);
        std::fclose(out);
        remember_keys_time();
    } else {
        std::fprintf(stderr, "[keys] cannot write %s: the look is kept until the game closes\n", g_keys_path.c_str());
    }
}



void show_notice() {
    ps2::QuickNotice n;
    if (ps2::quick_notice(n)) {
        g_notice_text = n.text;
        g_notice_until = SDL_GetTicks() + (n.kind == 0 ? 5000u : 6000u);
        if (n.kind == 2 && g_pipe) g_pipe->flush();  // the sound from before the load (the tone comes on top of the game's sound, so it stays)
        if (g_beep_on && n.kind > 0) g_beep_request = n.kind;
        refresh_title();
    } else if (!g_notice_text.empty() && static_cast<Sint32>(SDL_GetTicks() - g_notice_until) >= 0) {
        g_notice_text.clear();
        refresh_title();
    }
}

// PS2_HITCH_LOG=<ms>: SDL_PollEvent also pumps the system's messages and looks for controllers; say when it, or the handling of
// one event, took long (docs/hitches.md).
bool timed_poll_event(SDL_Event &e) {
    window_stage("asking the system for window events (SDL_PollEvent)");
    if (ps2::live::on()) {  // PS2_LIVE_LOG (H23)
        const ps2::live::Scope live(ps2::live::kPollEvents);
        const bool got = SDL_PollEvent(&e) != 0;
        if (got) ps2::live::note_event(e.type);
        return got;
    }
    if (!ps2::hitch::on()) return SDL_PollEvent(&e) != 0;
    const auto t0 = ps2::hitch::Clock::now();
    const bool got = SDL_PollEvent(&e) != 0;
    const double ms = ps2::hitch::ms_since(t0);
    if (ms > ps2::hitch::threshold_ms() / 3)
        std::fprintf(stderr, "[hitch] SDL_PollEvent took %.1f ms (it returned %s, event type 0x%x)%s", ms, got ? "an event" : "nothing", got ? e.type : 0u, "\n");
    return got;
}

struct EventTimer {
    Uint32 type;
    ps2::hitch::Clock::time_point t0 = ps2::hitch::on() ? ps2::hitch::Clock::now() : ps2::hitch::Clock::time_point{};
    ~EventTimer() {
        if (!ps2::hitch::on()) return;
        const double ms = ps2::hitch::ms_since(t0);
        if (ms > ps2::hitch::threshold_ms() / 3) std::fprintf(stderr, "[hitch] handling the event of type 0x%x took %.1f ms%s", type, ms, "\n");
    }
};

void poll() {
    window_stage("window thread: starting a pass of poll()");
    if (!g_script.empty()) play_pad_script();
    ps2::quick_watchdog();
    take_key_card_answer();
    if (const int asked = g_display_request.exchange(-1); asked >= 0 && asked != g_display_mode) apply_display_mode(asked);
    save_place(false);
    SDL_Event e;
    while (timed_poll_event(e)) {
        window_stage("handling a window event");
        number_as_function(e);
        const EventTimer event_timer{e.type};
        const ps2::live::Scope live_event(ps2::live::kEvents);
        if (e.type == SDL_QUIT) {
            save_place(true);
            ps2::flush_memory_card();  // right away: a save made a moment ago must not wait for the emulation to wind down
            ps2::halt("window closed");
        }
        // (2026-12-24) the device the player touched last: the button icons follow it
        if ((e.type == SDL_KEYDOWN && !e.key.repeat) || e.type == SDL_MOUSEBUTTONDOWN) touched(0);
        if (e.type == SDL_KEYUP && e.key.keysym.scancode > 0 && e.key.keysym.scancode < SDL_NUM_SCANCODES)
            g_key_up_at[e.key.keysym.scancode].store(std::max<Uint32>(1u, SDL_GetTicks()), std::memory_order_relaxed);
        if (e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.scancode > 0 && e.key.keysym.scancode < SDL_NUM_SCANCODES) {
            static bool told = false;
            const Uint32 up = g_key_up_at[e.key.keysym.scancode].load(std::memory_order_relaxed);
            if (!told && up && SDL_GetTicks() - up < kBridgeMs)
                told = true, std::fprintf(stderr, "[keys] a held key repeats as release + press here (%s): bridged, held\n", SDL_GetScancodeName(e.key.keysym.scancode));
        }
        if (e.type == SDL_CONTROLLERBUTTONDOWN || (e.type == SDL_CONTROLLERAXISMOTION && std::abs(e.caxis.value) > 16000)) {
            const SDL_JoystickID id = e.type == SDL_CONTROLLERBUTTONDOWN ? e.cbutton.which : e.caxis.which;
            const SDL_GameControllerType type = SDL_GameControllerGetType(SDL_GameControllerFromInstanceID(id));
            touched(type == SDL_CONTROLLER_TYPE_PS3 || type == SDL_CONTROLLER_TYPE_PS4 || type == SDL_CONTROLLER_TYPE_PS5 ? 2 : 1);
        }
        if (e.type == SDL_KEYDOWN && !e.key.repeat &&
            (e.key.keysym.scancode == SDL_SCANCODE_F11 ||
             ((e.key.keysym.scancode == SDL_SCANCODE_RETURN || e.key.keysym.scancode == SDL_SCANCODE_KP_ENTER) && (e.key.keysym.mod & KMOD_ALT)) ||
             (e.key.keysym.scancode == SDL_SCANCODE_F && (e.key.keysym.mod & KMOD_GUI) && (e.key.keysym.mod & KMOD_CTRL))))
            apply_display_mode(g_display_mode ? 0 : g_full_mode);
        if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_F4 && !e.key.repeat) {
            const auto tell = [](const char *text) {  // in the window's title, as the other notices
                g_notice_text = text;
                g_notice_until = SDL_GetTicks() + 4000u;
                refresh_title();
            };
            if (!g_editor_session.load()) {
                // (outside the main menu's Track Editor F4 is not the editor's: the lead, 2026-11-17)
            } else if (!modern_mode()) tell("The track editor needs Modern mode (NFS_MODE=modern)");
            else if (!g_edit_mode.load() && !g_in_race.load()) tell("The track editor: start a race first");
            else {
                g_edit_mode.store(!g_edit_mode.load());
                std::fprintf(stderr, "[editor] F4: edit mode %s\n", g_edit_mode.load() ? "on" : "off");
                tell(g_edit_mode.load() ? "EDIT MODE: left stick fly, right stick look, L2 / R2 down / up, L1 faster; F4 back to the race"
                                        : "Back to the race");
            }
        }
        // F3: photo mode (a quick way in for tests; Modern mode, in a race); F10: the debug free cam on / off (H119)
        if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_F3 && !e.key.repeat && modern_mode()) g_photo_key.store(true);
        if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_F10 && !e.key.repeat && modern_mode()) {
            if (!g_free_cam_mode.load() && !g_in_race.load()) {
                g_notice_text = "The free camera: start a race first";
            } else {
                g_free_cam_mode.store(!g_free_cam_mode.load());
                g_notice_text = g_free_cam_mode.load() ? "FREE CAMERA: W A S D move, Q E down / up, shift faster, mouse look, F follow the car; F10 back"
                                                       : "Back to the race camera";
                std::fprintf(stderr, "[free_cam] F10: the debug free cam %s\n", g_free_cam_mode.load() ? "on" : "off");
            }
            g_notice_until = SDL_GetTicks() + 4000u;
            refresh_title();
            apply_mouse_mode();
        }
        if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_F && !e.key.repeat && g_free_cam_mode.load()) g_free_cam_follow.store(true);
        if (e.type == SDL_MOUSEMOTION && g_free_cam_mode.load()) {
            g_free_cam_mouse_x.fetch_add(e.motion.xrel);
            g_free_cam_mouse_y.fetch_add(e.motion.yrel);
        }
        // F9: the problem report, as R1 (the lead, 2026-11-16: back after the keyboard went)
        if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_F9 && !e.key.repeat) ps2::quick_request(ps2::QuickKey::report);
        // (PS2_HDR=1, the lead 2026-12-11) the pad's right stick pressed in (R3): HDR on / off - select is ray tracing's
        // switch already ("that is toggling even RT"). The game still gets the button
        if (e.type == SDL_CONTROLLERBUTTONDOWN && e.cbutton.button == SDL_CONTROLLER_BUTTON_RIGHTSTICK) ps2::gs::gpu::hdr_toggle();
        // F1 the key card, F2 the looks, F5 quick save, F8 quick load, F6 the fog, F7 the track file, F12 the screenshot, the
        // debug keys (keys.ini, host/keymap.cpp) - not in a track editor session (the lead, 2026-11-17: the keyboard is off
        // there; F4, F9 and F11 stay)
        if (e.type == SDL_KEYDOWN && !e.key.repeat && !g_editor_session.load()) {
            const std::vector<int> &help = g_keys.inputs[keymap::Help];
            if (e.key.keysym.scancode == SDL_SCANCODE_F1 || std::find(help.begin(), help.end(), static_cast<int>(e.key.keysym.scancode)) != help.end())
                show_key_card((std::string("key ") + SDL_GetScancodeName(e.key.keysym.scancode) + " went down").c_str());
            if (e.key.keysym.scancode == SDL_SCANCODE_F2) cycle_look();
            if (e.key.keysym.scancode == SDL_SCANCODE_F5) ps2::quick_request(ps2::QuickKey::save);
            else if (e.key.keysym.scancode == SDL_SCANCODE_F8) ps2::quick_request(ps2::QuickKey::load);
            else if (e.key.keysym.scancode == SDL_SCANCODE_F12) ps2::quick_request(ps2::QuickKey::screenshot);  // anywhere
            else if (e.key.keysym.scancode == SDL_SCANCODE_F6) toggle_fog();  // the game port's fog, live (NFSHP2: native <-> off)
            else if (e.key.keysym.scancode == SDL_SCANCODE_F7) reload_track_file();  // the game port's track editor file (NFSHP2, H78)
            else if ((e.key.keysym.scancode == SDL_SCANCODE_INSERT || e.key.keysym.scancode == SDL_SCANCODE_N) && modern_mode()) cycle_driven_player();  // (H109) player 1 -> 4 (Insert since 2026-12-24: C is look back; N too since 2026-12-25 - free in both layouts, the lead)
            else if ((e.key.keysym.scancode == SDL_SCANCODE_0 || e.key.keysym.scancode == SDL_SCANCODE_I) && debug_mode())
                g_debug_keys.fetch_or(1u);  // I or 0: the next car to follow (I still moves the right stick too)
            else if (e.key.keysym.scancode == SDL_SCANCODE_O && debug_mode()) g_debug_keys.fetch_or(1u << 10);  // O: effect intensity
            else if (e.key.keysym.scancode >= SDL_SCANCODE_1 && e.key.keysym.scancode <= SDL_SCANCODE_9 && debug_mode())
                g_debug_keys.fetch_or(1u << (e.key.keysym.scancode - SDL_SCANCODE_1 + 1));
        }
        if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED && g_gpu_present) {
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(g_window, &w, &h);
            ps2::resize_window(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
        }
        if (e.type == SDL_WINDOWEVENT && (e.window.event == SDL_WINDOWEVENT_MOVED || e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED)) g_place_changed = std::max<Uint32>(1u, SDL_GetTicks());
        if (e.type == SDL_WINDOWEVENT && (e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED || e.window.event == SDL_WINDOWEVENT_FOCUS_LOST)) {
            if (e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
                g_focus_gained_ticks = SDL_GetTicks();
                reload_keys_if_changed();
            }
            apply_mouse_mode();
        }
        if (e.type == SDL_MOUSEMOTION && g_keys.mouse_stick) {
            g_mouse_sum_x += e.motion.xrel;
            g_mouse_sum_y += e.motion.yrel;
        }
        if (e.type == SDL_MOUSEWHEEL) {
            // a turn of the wheel is a press of about a tenth of a second, which the game sees for a few frames
            (e.wheel.y > 0 ? g_wheel_up_until : g_wheel_down_until) = SDL_GetTicks() + 100;
        }
        if (e.type == SDL_CONTROLLERDEVICEADDED) open_pad(e.cdevice.which);
        if (e.type == SDL_CONTROLLERDEVICEREMOVED) close_pad(e.cdevice.which);
        if (e.type == SDL_JOYDEVICEADDED && !SDL_IsGameController(e.jdevice.which))
            std::fprintf(stderr, "[pad] %s is not used: SDL knows no button layout for it (docs/sound-pad.md: gamecontrollerdb.txt)\n",
                         or_unknown(SDL_JoystickNameForIndex(e.jdevice.which)));
    }
    window_stage("reading the controllers");
    const auto after_events = ps2::hitch::on() ? ps2::hitch::Clock::now() : ps2::hitch::Clock::time_point{};
    {  // PS2_HITCH_LOG: reading the keyboard and the controllers (and rumble)
        const ps2::live::Scope live(ps2::live::kPads);
        const auto t0 = ps2::hitch::on() ? ps2::hitch::Clock::now() : ps2::hitch::Clock::time_point{};
        for (int port = 0; port < ps2::kHostPads; ++port) poll_port(port);
        ps2::pads_were_read();
        if (ps2::hitch::on())
            if (const double ms = ps2::hitch::ms_since(t0); ms > ps2::hitch::threshold_ms() / 3)
                std::fprintf(stderr, "[hitch] reading the keyboard and controllers took %.1f ms (frame %llu)\n", ms, static_cast<unsigned long long>(ps2::frames_run()));
    }
    show_notice();
    if (ps2::hitch::on() && ps2::hitch::ms_since(after_events) > ps2::hitch::threshold_ms() / 3)
        std::fprintf(stderr, "[hitch] reading the controllers and the notice took %.1f ms%s", ps2::hitch::ms_since(after_events), "\n");
}

void show_pixels(const std::uint32_t *rgba, std::uint32_t w, std::uint32_t h) {
    if (w != g_tex_w || h != g_tex_h) {
        if (g_texture) SDL_DestroyTexture(g_texture);
        g_texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, static_cast<int>(w), static_cast<int>(h));
        SDL_RenderSetLogicalSize(g_renderer, static_cast<int>(w), static_cast<int>(w) * (ps2::g_options.widescreen ? 9 : 3) / (ps2::g_options.widescreen ? 16 : 4));
        g_tex_w = w;
        g_tex_h = h;
    }
    SDL_UpdateTexture(g_texture, nullptr, rgba, static_cast<int>(w * 4));
    SDL_RenderClear(g_renderer);
    SDL_RenderCopy(g_renderer, g_texture, nullptr, nullptr);
    SDL_RenderPresent(g_renderer);
}

void present() {
    if (g_gpu_present) {
        ps2::present_frame();
        return;
    }
    std::uint32_t w = 0, h = 0;
    if (ps2::display_frame(g_pixels, w, h)) show_pixels(g_pixels.data(), w, h);
}

double audio_seconds() { return static_cast<double>(SDL_GetPerformanceCounter()) / static_cast<double>(SDL_GetPerformanceFrequency()); }

double queued_ms() { return g_pipe ? g_pipe->queued_ms() : 0.0; }  // the game's sound waiting for the device, in milliseconds of game time

void write_audio_dumps();
void note_audio();

// Clock pacing (the default): one emulated frame every 1/60 s (1/50 PAL) of the PC's clock, to a precise deadline:
// sleep until just before it, then spin. The emulated machine makes exactly a second of sound per 60 frames, but the
// sound device's clock drifts a little from the PC's, so the period is trimmed by up to 0.05% to hold the sound queue
// at the pipe's target (real drift is far smaller; a larger trim makes the game's rate swing against the screen's
// refresh, a picture shown twice every few seconds); only a queue far above it (250 ms) still waits. Pacing by the sound queue alone
// (PS2_PACE=audio, the old way) follows the device's buffer: frames come in bursts, visible as microstutter.
// With the presenter (runtime/src/vk) timing the screen, the period follows the screen's instead (59.98 Hz screens: 0.03%
// slower, the sound pipe's stretcher takes that up) when it is within 0.5% of the game's, and the frames are nudged so
// that pictures arrive 40% into a refresh interval: every picture is shown once, none skipped, at a steady lag.
// Each frame's deadline is also the next tick's moment for the blend clock (ps2/tick_clock.hpp).
extern "C" __attribute__((weak)) bool ps2vk_display_timing(double *period_ms, double *phase_error_ms);
extern "C" __attribute__((weak)) void ps2vk_screen_refresh(double hz);  // (H141) the display mode's rate, where the presenter's period estimate starts

// H125 step 3: the guard (the game held while more than 250 ms of sound waits) only without the sound pipe's steering
// (PS2_AUDIO_STEER=0): with it the device plays faster until the queue is near its 60 ms target, and a stopped device
// costs dropped sound (the pipe's 500 ms limit), never a held game thread
bool audio_guard() {
    static const bool on = ps2::os::env("PS2_AUDIO_STEER") == "0";
    return on;
}

bool clock_pace() {
    using Clock = std::chrono::steady_clock;
    static const bool on = ps2::os::env("PS2_PACE") != "audio";
    if (!on || !sound_open()) return false;
    if (display_paced()) {  // the presents pace the game; the sound pipe still gets its frame and the guard
        g_pipe->frame(audio_seconds());
        const double started = audio_seconds();
        while (audio_guard() && g_pipe->queued_ms() > 250.0 && audio_seconds() - started < 1.0) SDL_Delay(1);
        g_pipe->note_wait(audio_seconds() - started);
        ps2::tick_clock::released(ps2::frame_count() + 1, Clock::now());  // the blend clock: the next tick starts now
        note_audio();
        return true;
    }
    static Clock::time_point next{};
    // more sound waiting than the target: frames a little longer, so less is made, and the other way round
    const double queued = g_pipe->queued_ms(), target = g_pipe->target_ms();
    const double trim = std::clamp((queued - target) / 100.0 * 0.0005, -0.0005, 0.0005);
    const double nominal = 1.0 / ps2::field_hz();  // (H141: 120 when the game port runs 120 fields a second)
    double seconds = (1.0 + trim) * nominal, nudge = 0.0;
    double screen_ms = 0.0, phase_error_ms = 0.0;
    int locked = 0;  // PS2_PACE_LOG: 0 no screen timing, 1 timing but too far from the game's rate, 2 following the screen
    if (ps2vk_display_timing && ps2vk_display_timing(&screen_ms, &phase_error_ms)) {
        locked = 1;
        const double n = std::max(1.0, std::round(nominal * 1000.0 / screen_ms));  // refreshes per frame
        if (std::fabs(n * screen_ms / 1000.0 / nominal - 1.0) < 0.005) {
            seconds = n * screen_ms / 1000.0;
            nudge = std::clamp(phase_error_ms * 0.02, -0.1, 0.1) / 1000.0;  // late pictures: the next frame a little earlier
            locked = 2;
        }
    }
    // PS2_PACE_LOG=1 (H41): once a second, the game clock against the screen: the frames' average period, the screen period
    // the presenter measured, the phase error (smoothed) and the nudge, min / max over the second, and how often it followed
    static const bool pace_log = [] { const char *v = std::getenv("PS2_PACE_LOG"); return v && *v == '1'; }();
    if (pace_log) {
        static Clock::time_point since = Clock::now(), last_frame{};
        static double sum_period = 0, min_err = 1e9, max_err = -1e9, sum_nudge = 0, min_nudge = 1e9, max_nudge = -1e9;
        static int frames = 0, follow = 0, timing = 0;
        const auto t = Clock::now();
        if (last_frame != Clock::time_point{}) sum_period += std::chrono::duration<double, std::milli>(t - last_frame).count();
        last_frame = t;
        ++frames, follow += locked == 2, timing += locked >= 1;
        min_err = std::min(min_err, phase_error_ms), max_err = std::max(max_err, phase_error_ms);
        sum_nudge += nudge * 1000.0, min_nudge = std::min(min_nudge, nudge * 1000.0), max_nudge = std::max(max_nudge, nudge * 1000.0);
        if (t - since >= std::chrono::seconds(1)) {
            std::fprintf(stderr, "[pace] frame %llu: %d frames, period %.5f ms (asked %.5f); screen %.5f ms; phase error %.3f (%.3f..%.3f) ms; nudge %.4f (%.4f..%.4f) ms; "
                                 "following the screen %d, timing %d; sound queued %.1f ms (trim %.5f)\n",
                         static_cast<unsigned long long>(ps2::frame_count()), frames, frames > 0 ? sum_period / frames : 0.0, (seconds - nudge) * 1000.0, screen_ms,
                         phase_error_ms, min_err, max_err, sum_nudge / frames, min_nudge, max_nudge, follow, timing, queued, trim);
            since = t, sum_period = 0, frames = 0, follow = 0, timing = 0, min_err = 1e9, max_err = -1e9, sum_nudge = 0, min_nudge = 1e9, max_nudge = -1e9;
        }
    }
    const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds - nudge));
    g_pipe->frame(audio_seconds());
    const double started = audio_seconds();
    auto now = Clock::now();
    if (next == Clock::time_point{} || now - next > 2 * period) next = now;  // first frame, or far behind (a hitch): start again from now
    if (now < next - std::chrono::microseconds(1500)) std::this_thread::sleep_until(next - std::chrono::microseconds(1500));
    while ((now = Clock::now()) < next) std::this_thread::yield();
    // (H141) the step a port that follows real time hands its world: between this release and the last. On time that is
    // the deadline grid; a loop that starts over a tenth of a period late is stamped at its start, and the deadlines
    // already past are left out (the next one stays on the grid)
    static Clock::time_point last_release{};
    Clock::time_point release = next;
    if (ps2::tick_clock::g_follow.load(std::memory_order_relaxed) && now - next > period / 10) {
        release = now;
        while (next + period <= now) next += period;
    }
    ps2::tick_clock::g_step_ns.store(last_release != Clock::time_point{} ? std::chrono::duration_cast<std::chrono::nanoseconds>(release - last_release).count() : 0, std::memory_order_relaxed);
    last_release = release;
    ps2::tick_clock::released(ps2::frame_count() + 1, release);  // the blend clock: the next tick's moment is its deadline
    next += period;
    while (audio_guard() && g_pipe->queued_ms() > 250.0 && audio_seconds() - started < 1.0) SDL_Delay(1);  // the guard
    g_pipe->note_wait(audio_seconds() - started);
    note_audio();
    return true;
}

void pace() {
    if (clock_pace()) return;
    static bool stuck = false;  // the device took no sound for a second; the clock paces the game until it takes some again
    if (sound_open() && !(stuck && g_pipe->full())) {
        // The audio device clock paces emulation: wait while more than ~80 ms of sound is waiting. The pipe times the game between
        // the frames (how much it slows down decides how much the sound is stretched) and does not count this wait as slowness.
        g_pipe->frame(audio_seconds());
        const double started = audio_seconds();
        while (g_pipe->full() && audio_seconds() - started < 1.0) SDL_Delay(1);  // at most a second: a stopped device must not hold the game
        const double waited = audio_seconds() - started;
        g_pipe->note_wait(waited);
        note_audio();
        if (!stuck && waited >= 1.0) std::fprintf(stderr, "[audio] the sound device took no sound for a second (unplugged?); the clock paces the game until it does\n");
        stuck = waited >= 1.0;
        return;
    }
    const std::uint64_t frequency = SDL_GetPerformanceFrequency();
    const std::uint64_t period = frequency / ps2::field_hz();
    const std::uint64_t now = SDL_GetPerformanceCounter();
    if (g_last && now - g_last < period) {
        SDL_Delay(static_cast<Uint32>((period - (now - g_last)) * 1000 / frequency));
        g_last += period;
    } else {
        g_last = now;
    }
}

double process_cpu_seconds() {
#ifdef _WIN32
    FILETIME created, exited, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    const auto ticks = [](const FILETIME &t) { return static_cast<double>((static_cast<std::uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime); };
    return (ticks(kernel) + ticks(user)) / 1e7;
#else
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) + static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
#endif
}

double resident_mb() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS counters{};
    GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof counters);
    return static_cast<double>(counters.WorkingSetSize) / (1024.0 * 1024.0);
#else
    long pages = 0, resident = 0;
    if (std::FILE *f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%ld %ld", &pages, &resident) != 2) resident = 0;
        std::fclose(f);
    }
    return static_cast<double>(resident) * static_cast<double>(sysconf(_SC_PAGESIZE)) / (1024.0 * 1024.0);
#endif
}

void show_speed() {}  // (was: fps, CPU, GPU, RAM and the waiting sound into the title once a second)

// PS2_PRESENT_LOG=1: once a second, how long the emulation thread waited per frame for the window thread (post_present: the
// window thread is two pictures behind) and for the sound (pace), and how the window thread's time was spent (docs/speed.md).
struct WaitLog {
    using Clock = std::chrono::steady_clock;
    bool on = std::getenv("PS2_PRESENT_LOG") != nullptr;
    Clock::time_point since = Clock::now();
    double post = 0, sound = 0, seen_working = 0, seen_idle = 0;
    std::atomic<double> working{0}, idle{0};  // written by the window thread, read by the emulation thread
    std::uint32_t frames = 0;
    static double ms(Clock::time_point from) { return std::chrono::duration<double, std::milli>(Clock::now() - from).count(); }
    void emulation_frame() {
        if (++frames < 60) return;
        const double seconds = std::chrono::duration<double>(Clock::now() - since).count();
        std::fprintf(stderr, "[waits] %.1f frames/s; emulation thread per frame: waiting for the window thread %.2f ms, for the sound %.2f ms; window thread per second: rendering %.0f ms, no work %.0f ms\n",
                     frames / seconds, post / frames, sound / frames, (working.load() - seen_working) / seconds, (idle.load() - seen_idle) / seconds);
        since = Clock::now();
        post = sound = 0;
        seen_working = working.load();
        seen_idle = idle.load();
        frames = 0;
    }
};
WaitLog g_waits;

// PS2_FRAME_LOG=<file>: one line per emulated frame, to find what happens when a scene suddenly gets slow (docs/speed.md, the arena).
// Columns: frame number, milliseconds since the previous frame, CPU milliseconds all the threads used meanwhile, milliseconds the emulation
// thread waited for the window thread and for the sound, shapes drawn, vector programs run by the slow interpreter, sound queued (ms).
// The same lines go into an F9 report's frames.txt while it records the pad (H62), with or without the file.
struct FrameLog {
    std::FILE *file = nullptr;
    bool noting = false;  // writing into a report's frames.txt (its header written)
    std::uint64_t last_counter = 0, last_prims = 0, last_interpreted = 0;
    double last_cpu = 0;
    FrameLog() {
        const std::string path = ps2::os::env("PS2_FRAME_LOG");
        if (!path.empty()) {
            file = ps2::os::open(path, "w");
            if (file) std::fprintf(file, "frame wall_ms cpu_ms wait_window_ms wait_sound_ms shapes interpreted audio_ms\n");
        }
    }
    void frame(double wait_window_ms, double wait_sound_ms, double queued_ms) {
        const std::uint64_t now = SDL_GetPerformanceCounter();
        const double cpu = process_cpu_seconds();
        const std::uint64_t prims = ps2::primitives_drawn(), interpreted = ps2::vu1_interpreted_calls();
        const bool capturing = ps2::report_capturing();
        if (capturing && !noting) ps2::report_note("frames.txt", "frame wall_ms cpu_ms wait_window_ms wait_sound_ms shapes interpreted audio_ms\n");
        if (last_counter) {
            char line[200];
            std::snprintf(line, sizeof line, "%llu %.2f %.2f %.2f %.2f %llu %llu %.0f\n", static_cast<unsigned long long>(ps2::frames_run()),
                          static_cast<double>(now - last_counter) * 1000.0 / static_cast<double>(SDL_GetPerformanceFrequency()), (cpu - last_cpu) * 1000.0,
                          wait_window_ms, wait_sound_ms, static_cast<unsigned long long>(prims - last_prims), static_cast<unsigned long long>(interpreted - last_interpreted), queued_ms);
            if (file) std::fputs(line, file);
            if (capturing && noting) ps2::report_note("frames.txt", line);
        }
        noting = capturing;
        last_counter = now;
        last_cpu = cpu;
        last_prims = prims;
        last_interpreted = interpreted;
        if (file && ps2::frames_run() % 60 == 0) std::fflush(file);
    }
};
FrameLog g_frame_log;

void on_vblank() {
    show_speed();
    poll();
    present();
    {
        const ps2::live::Scope live(ps2::live::kPace);
        pace();
    }
    ps2::live::frame_end(ps2::frames_run());
    if (g_frame_log.file || ps2::report_capturing()) g_frame_log.frame(0.0, 0.0, queued_ms());
}

// PS2_AUDIO_DUMP=<file.wav>: the sound exactly as the stretcher hands it to the sound device (no silence where it ran short),
// PS2_AUDIO_HEARD=<file.wav>: what the speaker got, silence included. 48000 Hz 16-bit stereo (S5: or the device's surround
// layout, WAVE_FORMAT_EXTENSIBLE with its speakers). The header is brought up to date
// about once a second, so a run that is killed keeps a file that plays up to there.
class WavOut {
public:
    ~WavOut() { close(); }
    bool open(const std::string &path, unsigned channels = 2) {
        channels_ = channels;
        file_ = ps2::os::open(path, "wb");
        if (!file_) std::fprintf(stderr, "[audio] cannot write %s\n", path.c_str());
        path_ = path;
        if (file_) header();
        return file_ != nullptr;
    }
    void write(const std::int16_t *samples, std::size_t frames) {
        if (!file_ || frames_ + frames > (0xFFFFFFFFull - 80) / (2 * channels_)) return;
        std::fwrite(samples, 2 * channels_, frames, file_);
        frames_ += frames;
        if (frames_ - synced_ >= 48000) header();
    }
    void close() {
        if (!file_) return;
        header();
        std::fclose(file_);
        file_ = nullptr;
        std::fprintf(stderr, "[audio] wrote %llu samples (%.2f s) to %s\n", static_cast<unsigned long long>(frames_), static_cast<double>(frames_) / 48000.0, path_.c_str());
    }

private:
    void header() {
        std::fseek(file_, 0, SEEK_SET);
        if (channels_ == 2) {
            const std::uint32_t bytes = static_cast<std::uint32_t>(frames_ * 4);
            const std::uint32_t words[] = {0x46464952u, 36 + bytes, 0x45564157u, 0x20746D66u, 16, 0x00020001u, 48000, 48000 * 4, 0x00100004u, 0x61746164u, bytes};
            std::fwrite(words, 4, sizeof words / 4, file_);
        } else {  // (S5) WAVE_FORMAT_EXTENSIBLE: 5.1 (side surrounds, as SDL's order) or 7.1
            const std::uint32_t bytes = static_cast<std::uint32_t>(frames_ * 2 * channels_), align = 2 * channels_;
            const std::uint32_t mask = channels_ == 6 ? 0x60Fu : channels_ == 8 ? 0x63Fu : 0u;
            const std::uint32_t words[] = {0x46464952u, 60 + bytes, 0x45564157u, 0x20746D66u, 40, 0xFFFEu | (channels_ << 16), 48000, 48000 * align, align | (16u << 16),
                                           22u | (16u << 16), mask, 0x00000001u, 0x00100000u, 0xAA000080u, 0x719B3800u, 0x61746164u, bytes};
            std::fwrite(words, 4, sizeof words / 4, file_);
        }
        std::fseek(file_, 0, SEEK_END);
        std::fflush(file_);
        synced_ = frames_;
    }
    std::FILE *file_ = nullptr;
    std::string path_;
    std::uint64_t frames_ = 0, synced_ = 0;
    unsigned channels_ = 2;
};

WavOut g_dump, g_heard;

// PS2_AUDIO_PUSHLOG=<file>: when the sound chip pushed its sound and when each video frame ended (time in seconds, kind and size, waiting
// ms, frame), written at the end. tests/stretch_test.cpp replay <file> runs the sound pipe on the real timing (docs/sound.md).
struct PushLog {
    struct Row {
        double time;
        int kind, frames;
        float waiting;
        unsigned frame;
    };
    std::vector<Row> rows;
    std::string path = ps2::os::env("PS2_AUDIO_PUSHLOG");
    void add(int kind, int frames, double now) {
        if (!path.empty()) rows.push_back({now, kind, frames, static_cast<float>(queued_ms()), static_cast<unsigned>(ps2::frames_run())});
    }
    void write() {
        if (path.empty()) return;
        if (std::FILE *f = ps2::os::open(path, "w")) {
            for (const Row &r : rows) std::fprintf(f, "%.6f %d %.1f %u\n", r.time, r.kind * 100000 + r.frames, static_cast<double>(r.waiting), r.frame);
            std::fclose(f);
        }
        path.clear();
    }
};
PushLog g_pushlog;

struct Tone {
    int hz, ms;
};
constexpr Tone kBeepSaved[] = {{1047, 90}};
constexpr Tone kBeepLoaded[] = {{784, 80}, {0, 40}, {1047, 80}};
constexpr Tone kBeepReport[] = {{1047, 70}, {0, 40}, {784, 70}, {0, 40}, {523, 110}};
constexpr Tone kBeepTrouble[] = {{196, 300}};
bool g_beep_running = false;
int g_audio_channels = 2;  // (S5) the device's channels: the tone goes to its front left / right

// Adds the tone that was asked for to the game's sound (48000 Hz stereo), in place. Runs on the sound device's thread.
void mix_beep(std::int16_t *samples, std::size_t frames) {
    static const Tone *seq = nullptr;
    static std::size_t count = 0, index = 0;
    static int left = 0, total = 0;
    static double phase = 0.0;
    if (const int kind = g_beep_request.exchange(0)) {
        seq = kind == 1 ? kBeepSaved : kind == 2 ? kBeepLoaded : kind == 3 ? kBeepReport : kBeepTrouble;
        count = kind == 1 ? std::size(kBeepSaved) : kind == 2 ? std::size(kBeepLoaded) : kind == 3 ? std::size(kBeepReport) : std::size(kBeepTrouble);
        index = 0;
        total = left = seq[0].ms * 48;
        phase = 0.0;
    }
    g_beep_running = seq != nullptr;
    for (std::size_t i = 0; seq && i < frames; ++i) {
        while (left == 0) {
            if (++index >= count) {
                seq = nullptr;
                g_beep_running = false;
                return;
            }
            total = left = seq[index].ms * 48;
            phase = 0.0;
        }
        const int position = total - left--;
        if (!seq[index].hz) continue;
        const double ramp = std::min({1.0, position / 240.0, left / 240.0});  // 5 ms in and out, so the tone does not click
        const int v = static_cast<int>(std::sin(phase) * ramp * 3500.0);
        phase += 2.0 * 3.14159265358979 * seq[index].hz / 48000.0;
        for (int ch = 0; ch < 2; ++ch) samples[i * g_audio_channels + ch] = static_cast<std::int16_t>(std::clamp(samples[i * g_audio_channels + ch] + v, -32768, 32767));
    }
}

// The sound chip's batches of 32 frames arrive here on the emulation thread, `channels` a frame (2, or the device's wider bus;
// a batch made before the speaker layout changed is fitted to the pipe's count: the channels both have, the rest silent)
void queue_audio(const std::int16_t *samples, std::size_t frames, unsigned channels) {
    const double now = audio_seconds();
    g_pushlog.add(0, static_cast<int>(frames), now);
    const unsigned have = static_cast<unsigned>(g_pipe->channels());
    if (channels == have) {
        g_pipe->push(samples, frames, now);
        return;
    }
    static std::vector<std::int16_t> fitted;
    fitted.assign(frames * have, 0);
    for (std::size_t n = 0; n < frames; ++n)
        for (unsigned c = 0; c < std::min(channels, have); ++c) fitted[n * have + c] = samples[n * channels + c];
    g_pipe->push(fitted.data(), frames, now);
}

// The sound device asks for its next block (its own thread): the pipe hands over the game's sound, stretched when the game is slow,
// and the tone for F5, F8 and F9 is mixed on top.
void audio_callback(void *, Uint8 *stream, int length) {
    const ps2::live::Scope live(ps2::live::kAudioCallback);
    g_pipe->render(reinterpret_cast<std::int16_t *>(stream), static_cast<std::size_t>(length) / (2u * static_cast<unsigned>(g_audio_channels)), audio_seconds(), mix_beep);
    // PS2_MUTE=1 (test runs beside someone): the sound is made and paced as always, only the speakers get silence
    static const bool mute = [] { const char *v = std::getenv("PS2_MUTE"); return v && *v == '1'; }();
    if (mute) std::memset(stream, 0, static_cast<std::size_t>(length));
}

void write_audio_dumps() {
    static std::vector<std::int16_t> chunk;
    if (g_pipe->device_tap.on) {
        chunk.clear();
        g_pipe->device_tap.take(chunk);
        g_dump.write(chunk.data(), chunk.size() / static_cast<std::size_t>(g_audio_channels));
    }
    if (g_pipe->heard_tap.on) {
        chunk.clear();
        g_pipe->heard_tap.take(chunk);
        g_heard.write(chunk.data(), chunk.size() / static_cast<std::size_t>(g_audio_channels));
    }
}

// (native audio, the speaker layouts in the game's menu) the game port asked for another channel count: the device closed and
// opened again with it, a new pipe (what was waiting in the old one is dropped: a few ms), the mixer told the new layout.
// The dump files (PS2_AUDIO_DUMP / PS2_AUDIO_HEARD) keep the count they were opened with: they stop at the change.
SDL_AudioSpec g_want{};
ps2sound::PipeConfig *g_pipe_config = nullptr;

// Opens the sound device. (native audio S5) Two things for the surround layouts:
// - SDL2's PulseAudio backend gives an 8-channel stream the WAVEFORMATEX order (pa_channel_map_init_auto(.., WAVEEX)): its
//   channels 7 / 8 are "front left / right of centre", which the server folds into front left / right on a 7.1 device - the
//   side pair was lost (measured 2026-12-18 on a silent 8-channel null sink: SDL's channels 7 / 8 arrived on FL / FR with the
//   pulseaudio driver, on SL / SR with the pipewire driver). So a layout wider than stereo moves SDL to its PipeWire backend
//   when it is there and SDL_AUDIODRIVER does not choose a driver.
// - PS2_AUDIO_DEVICE=<name>: that device only (SDL's name for it, e.g. a test sink); not listed: no sound device at all.
SDL_AudioDeviceID open_audio_device(const SDL_AudioSpec &want, SDL_AudioSpec &have) {
    const char *driver = SDL_GetCurrentAudioDriver();
    if (want.channels > 2 && driver && std::strcmp(driver, "pulseaudio") == 0 && ps2::os::env("SDL_AUDIODRIVER").empty()) {
        SDL_AudioQuit();
        if (SDL_AudioInit("pipewire") == 0) std::fprintf(stderr, "[audio] %d channels: SDL's PipeWire driver (its PulseAudio driver folds 7.1's sides into the fronts)\n", want.channels);
        else if (SDL_AudioInit("pulseaudio") == 0) std::fprintf(stderr, "[audio] %d channels on SDL's PulseAudio driver (no PipeWire): 7.1's sides go to the fronts\n", want.channels);
    }
    const std::string name = ps2::os::env("PS2_AUDIO_DEVICE");
    if (!name.empty()) {
        bool listed = false;
        for (int i = 0; i < SDL_GetNumAudioDevices(0); ++i)
            if (const char *n = SDL_GetAudioDeviceName(i, 0); n && name == n) listed = true;
        if (!listed) {
            std::fprintf(stderr, "[audio] PS2_AUDIO_DEVICE=%s is not a sound device here: no sound device\n", name.c_str());
            return 0;
        }
    }
    return SDL_OpenAudioDevice(name.empty() ? nullptr : name.c_str(), 0, &want, &have, 0);
}
// The sink for all 14 channels: PS2_AUDIO_DEVICE's, else the default one, when it has that many. `node`: its PipeWire name
// (empty: the default). PS2_AUDIO_WIDE=1: the default sink taken at its word (whatever it says it has); =0: never.
bool wide_sink(std::string &node) {
#if defined(PS2_AUDIO_WIDE)
    const std::string force = ps2::os::env("PS2_AUDIO_WIDE"), name = ps2::os::env("PS2_AUDIO_DEVICE");
    if (force == "0") return false;
    std::FILE *p = popen("pw-dump 2>/dev/null", "r");  // (SDL knows a sink by its description only, and 8 channels at most)
    if (!p) return false;
    std::string text;
    char part[4096];
    for (std::size_t n; (n = std::fread(part, 1, sizeof part, p)) > 0;) text.append(part, n);
    pclose(p);
    const auto value = [](const std::string &o, const char *key) {
        const std::size_t k = o.find(std::string("\"") + key + "\":");
        if (k == std::string::npos) return std::string();
        std::size_t at = o.find_first_not_of(" \"", k + std::strlen(key) + 3);
        const std::size_t end = o.find_first_of(",\"\n", at);
        return at == std::string::npos || end == std::string::npos ? std::string() : o.substr(at, end - at);
    };
    std::string standard;
    if (const std::size_t k = text.find("\"default.audio.sink\""); k != std::string::npos) standard = value(text.substr(k, 400), "name");
    // the objects one by one: each starts at the dump's first indent
    for (std::size_t at = 0; (at = text.find("\n  {", at)) != std::string::npos;) {
        const std::size_t end = text.find("\n  }", at), next = end == std::string::npos ? text.size() : end;
        const std::string o = text.substr(at, next - at);
        at = next;
        if (o.find("\"media.class\": \"Audio/Sink\"") == std::string::npos) continue;
        const std::string id = value(o, "node.name");
        if (name.empty() ? id != standard : name != id && name != value(o, "node.description")) continue;
        const int channels = std::atoi(value(o, "audio.channels").c_str());
        std::fprintf(stderr, "[audio] the sink %s has %d channels\n", id.c_str(), channels);
        if (channels < static_cast<int>(ps2sound::kWideChannels) && force != "1") return false;
        node = name.empty() ? "" : id;
        return true;
    }
#else
    (void)node;
#endif
    return false;
}

// The sound device for `asked` channels: 14 (a layout with ceiling speakers or wides) when the sink has them, else 7.1 (the
// mixer folds the layout down). Returns the channels the game's sound is made with; 0: no device.
int open_sound(int asked, ps2sound::PipeConfig &config, SDL_AudioSpec &have) {
    static std::unique_ptr<ps2sound::SoundPipe> made;
    const auto pipe = [&](int channels) {
        auto next = std::make_unique<ps2sound::SoundPipe>(config, channels);
        g_pipe = next.get();
        made = std::move(next);
        g_audio_channels = channels;
    };
    if (asked > 8) {
        std::string node;
        if (wide_sink(node)) {
            pipe(static_cast<int>(ps2sound::kWideChannels));
            if (g_wide.open(node, audio_callback)) {
                std::fprintf(stderr, "[audio] 14 channels, each labelled (9.1.4), through ALSA to %s\n", node.empty() ? "the default sink" : node.c_str());
                have = g_want;
                return g_audio_channels;
            }
        }
        std::fprintf(stderr, "[audio] no 14-channel sound device: the layout folded down to 7.1\n");
        asked = 8;
    }
    for (const int channels : {asked, 2}) {
        pipe(channels);
        SDL_AudioSpec want = g_want;
        want.channels = static_cast<Uint8>(channels);
        g_audio = open_audio_device(want, have);
        if (g_audio) return g_audio_channels;
        std::fprintf(stderr, "[audio] the sound device did not open with %d channels (%s)\n", channels, SDL_GetError());
        if (asked == 2) break;
    }
    return 0;
}

int g_audio_asked = 2;  // the count the game port asked for (the device may have fewer)
void reopen_audio_if_asked() {
    const int asked = static_cast<int>(ps2::requested_audio_channels());
    if (!sound_open() || !g_pipe_config || asked == g_audio_asked) return;
    g_audio_asked = asked;
    close_sound();
    write_audio_dumps();
    if (g_pipe->device_tap.on || g_pipe->heard_tap.on) std::fprintf(stderr, "[audio] the dump files keep %d channels: they end here\n", g_audio_channels);
    SDL_AudioSpec have{};
    if (!open_sound(asked, *g_pipe_config, have)) {
        std::fprintf(stderr, "[audio] no sound device after the change: %s\n", SDL_GetError());
        return;
    }
    if (g_audio) SDL_PauseAudioDevice(g_audio, 0);
    ps2::set_audio_layout(static_cast<unsigned>(g_audio_channels));
    std::fprintf(stderr, "[audio] the sound device opened again with %d channels (the speaker layout changed)\n", g_audio_channels);
}

// once per video frame (from pace): the dump files, and a line when the sound had to stop for lack of sound
void note_audio() {
    static std::uint64_t seen = 0, last_report = 0;
    reopen_audio_if_asked();
    write_audio_dumps();
    g_pushlog.add(1, 0, audio_seconds());
    const std::uint64_t dry = g_pipe->stats().dry;
    const std::uint64_t now = SDL_GetPerformanceCounter();
    if (dry > seen && (!last_report || now - last_report > 5 * SDL_GetPerformanceFrequency())) {
        std::fprintf(stderr, "[audio] the sound ran dry at frame %llu (%llu times so far): the game runs slower than real time%s\n", static_cast<unsigned long long>(ps2::frames_run()),
                     static_cast<unsigned long long>(dry), g_pipe->config().stretch ? " than the sound can be stretched to" : "");
        last_report = now;
    }
    seen = dry;
}

// at the end of a window run: how much sound the game made, how it was played, and how much silence there was
void finish_audio() {
    if (sound_open() && g_pipe) {
        close_sound();
        write_audio_dumps();
        const ps2sound::PipeStats s = g_pipe->stats();
        const double wall = s.first >= 0.0 ? s.last - s.first : 0.0;
        std::fprintf(stderr, "[audio] the device got %.2f s of sound in %.2f s; the queue ran dry %llu times (about %.2f s of silence in between), %llu samples dropped\n",
                     static_cast<double>(s.pushed) / 48000.0, wall, static_cast<unsigned long long>(s.dry), static_cast<double>(s.silence) / 48000.0,
                     static_cast<unsigned long long>(s.dropped));
        if (g_pipe->config().stretch)
        {
            std::fprintf(stderr, "[audio] stretching: %.2f s of game sound played as %.2f s, %.2f s of that stretched (slowest tempo x%.2f; %.2f s at the limit of x%.1f, where it runs dry like without stretching)\n",
                         s.consumed / 48000.0, static_cast<double>(s.played) / 48000.0, static_cast<double>(s.stretched) / 48000.0, 1.0 / s.slowest,
                         static_cast<double>(s.at_cap) / 48000.0, g_pipe->config().max_ratio);
            std::fprintf(stderr, "[audio] %.2f s of it clearly slower (under 0.95); the waiting sound's target %.0f ms now, %.0f at most; dips %.0f ms under the average, %.0f ms at most between two blocks\n",
                         static_cast<double>(s.slowed) / 48000.0, g_pipe->target_ms(), s.target_top, s.dip_top, s.block_gap_top);
        }
        else
            std::fprintf(stderr, "[audio] stretching is off (PS2_AUDIO_STRETCH=0)\n");
        g_pushlog.write();
        g_dump.close();
        g_heard.close();
    }
}

}

void poll_input() { poll(); }

bool open_window(bool fullscreen) {
    const std::string script = ps2::os::env("PS2_PAD_SCRIPT"), pad_log = ps2::os::env("PS2_PAD_LOG"), no_beep = ps2::os::env("PS2_NO_BEEP");
    g_beep_on = no_beep.empty() || no_beep == "0";
    g_pad_log = !pad_log.empty() && pad_log != "0";
    // the controller drives the game whatever window is in front (the lead, 2026-12-16: "if i edit i always have to press the game
    // window to control using controller"); PS2_PAD_BACKGROUND=0: only with the game's window in front, as before
    if (!script.empty() || ps2::os::env("PS2_PAD_BACKGROUND") != "0") SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    // Windows: the window in real pixels on a scaled desktop (125 %, 150 % ...), not a small picture enlarged by the system (blurry)
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
    // (2026-12-23, the lead's Mac race: full screen through a macOS Space - its slide and the resize - kept the window's drawables back
    // for ~10 s each way, frames piling up and one waiting out QuartzCore's whole second) full screen in place on the desktop, at once
    SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, "0");
    // PS2_WAYLAND=1: native Wayland when the desktop is Wayland (SDL picks X11 by default, and XWayland on a scaled desktop
    // hands the game a buffer of the scaled size that the compositor shrinks every frame: 4608x2592 for a 3840x2160 TV at
    // 166 %). Off by default (H41): on native Wayland a refresh repeats every 600 / 660 frames (5-7 per 3000-frame replay
    // vs 0-3 through XWayland). SDL_VIDEODRIVER set by the user wins
    const char *wayland = std::getenv("PS2_WAYLAND");
    // (PS2_HDR=1 asks for it too: XWayland has no HDR10 picture to offer, only the Wayland surface does)
    const char *hdr = std::getenv("PS2_HDR");
    const bool try_wayland = !std::getenv("SDL_VIDEODRIVER") && std::getenv("WAYLAND_DISPLAY") && ((wayland && *wayland == '1') || (hdr && *hdr == '1' && !(wayland && *wayland == '0')));
    if (try_wayland) SDL_SetHint(SDL_HINT_VIDEODRIVER, "wayland");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
        if (try_wayland) {
            std::fprintf(stderr, "[window] Wayland: %s, trying X11\n", SDL_GetError());
            SDL_SetHint(SDL_HINT_VIDEODRIVER, "x11");
        }
        if (!try_wayland || SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
            std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
            return false;
        }
    }
    std::fprintf(stderr, "[window] video driver %s\n", SDL_GetCurrentVideoDriver());
    // button layouts for pads SDL does not know by itself: a gamecontrollerdb.txt next to ps2run (SDL_GAMECONTROLLERCONFIG_FILE
    // and SDL_GAMECONTROLLERCONFIG work too)
    if (char *base = SDL_GetBasePath()) {
        const std::string db = std::string(base) + "gamecontrollerdb.txt";
        SDL_free(base);
        if (SDL_RWops *file = SDL_RWFromFile(db.c_str(), "rb")) std::fprintf(stderr, "[pad] %d button layouts from %s\n", SDL_GameControllerAddMappingsFromRW(file, 1), db.c_str());
    }
    if (!script.empty()) load_pad_script(script);
    g_keys_path = ps2::os::env("PS2_KEYS");
    if (g_keys_path.empty()) g_keys_path = ps2::quick_folder("keys.ini");  // next to the memory card, like the quick saves
    if (const std::string word = ps2::os::env("PS2_LOOK"); !word.empty()) {
        for (int i = 0; i < keymap::kLookCount; ++i)
            if (word == keymap::look_word(i) || word == std::to_string(i)) g_look = i, g_look_forced = true;
        if (!g_look_forced) std::fprintf(stderr, "[video] PS2_LOOK=%s is not crisp, crisp_edges, soft, soft_edges, sharp, sharp_edges or 0 to 5, ignored\n", word.c_str());
    }
    load_keys();
    const int mode_asked = display_mode_of(ps2::os::env("PS2_DISPLAY_MODE"));
    const int mode = mode_asked >= 0 ? mode_asked : fullscreen ? 1 : 0;
    if (mode) g_full_mode = mode;
    fullscreen = mode == 1;  // (full screen proper is set once the window is made: it needs the window's display)
    const Uint32 flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | (fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0u)
#ifdef __APPLE__
                         | SDL_WINDOW_METAL
#endif
        ;
    // PS2_WINDOW_AT="x,y[,w,h]": the window's place (and size) on the desktop (two games side by side: LAN play's test, scripts/lan_test.sh)
    int at_x = SDL_WINDOWPOS_CENTERED, at_y = SDL_WINDOWPOS_CENTERED, at_w = ps2::g_options.widescreen ? 1280 : 960, at_h = 720;
    if (const std::string at = ps2::os::env("PS2_WINDOW_AT"); !at.empty()) {
        int x = 0, y = 0, w = 0, h = 0;
        const int n = std::sscanf(at.c_str(), "%d,%d,%d,%d", &x, &y, &w, &h);
        if (n >= 2) at_x = x, at_y = y;
        if (n == 4 && w >= 160 && h >= 90) at_w = w, at_h = h;
    }
    g_window = SDL_CreateWindow(window_title(), at_x, at_y, at_w, at_h, flags);
    if (!g_window) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    // (2026-12-24, the lead's race: the game stopped for 7 s) SDL starts text input with the window, and then hands every key
    // to the desktop's input method (IBus over D-Bus) and waits for its answer, inside the event poll: a slow answer held the
    // window thread and the game with it. The game types no text through the system: no text input
    SDL_StopTextInput();
    g_display_mode = mode == 1 ? 1 : 0;
    if (!mode && load_place()) {  // (after it is made: the place is the picture's, SDL takes the title bar off)
        SDL_SetWindowSize(g_window, g_place.w, g_place.h);
        SDL_SetWindowPosition(g_window, g_place.x, g_place.y);
        std::fprintf(stderr, "[window] opened where it was: %d,%d %dx%d (window.ini)\n", g_place.x, g_place.y, g_place.w, g_place.h);
    }
    if (mode == 2) apply_display_mode(2);
    // (H131 R6) PS2_OUTPUT=auto: the resolution picker's default - the picture at exactly the screen's picture area, in the
    // display's highest mode: 3840x2160 at 16:9 -> PS2_OUTPUT=3840x2160 (7.5 x 4.86 samples a GS pixel), a 3440x1440 screen
    // with NFS_ASPECT=21:9 -> 3440x1440, a 16:9 picture on it -> 2560x1440. PS2_OUTPUT=<w>x<h> is taken as given (the GPU's
    // init reads it, after this); PS2_OUTPUT=list prints the display's modes and goes on without it.
    if (const char *v = std::getenv("PS2_OUTPUT"); v && (std::strcmp(v, "auto") == 0 || std::strcmp(v, "list") == 0)) {
        const bool list = std::strcmp(v, "list") == 0;
        const int display = SDL_GetWindowDisplayIndex(g_window);
        SDL_DisplayMode desktop{};
        int best_w = 0, best_h = 0;
        if (SDL_GetDesktopDisplayMode(display, &desktop) == 0 && desktop.w > 0 && desktop.h > 0) {
            // (a scaled Wayland desktop gives logical points: to pixels as PS2_DISPLAY_SCALE=auto does below)
            int points_w = 0, points_h = 0, pixels_w = 0, pixels_h = 0;
            SDL_GetWindowSize(g_window, &points_w, &points_h);
            SDL_GetWindowSizeInPixels(g_window, &pixels_w, &pixels_h);
            if (points_w > 0 && pixels_w > points_w) {
                const double scale = std::round(120.0 * pixels_w / points_w) / 120.0;
                desktop.w = static_cast<int>(std::lround(desktop.w * scale)), desktop.h = static_cast<int>(std::lround(desktop.h * scale));
            }
            best_w = desktop.w, best_h = desktop.h;
        }
        const int modes = SDL_GetNumDisplayModes(display);
        for (int i = 0; i < modes; ++i) {
            SDL_DisplayMode m{};
            if (SDL_GetDisplayMode(display, i, &m) != 0) continue;
            if (list) std::fprintf(stderr, "[window] display %d mode %d: %dx%d at %d Hz\n", display, i, m.w, m.h, m.refresh_rate);
            if (static_cast<long long>(m.w) * m.h > static_cast<long long>(best_w) * best_h) best_w = m.w, best_h = m.h;
        }
#ifdef __linux__
        // The panel's own modes from the kernel (/sys/class/drm/<card>-<connector>/modes, the first line its preferred one):
        // through XWayland on a scaled desktop SDL sees an invented screen (this 3840x2160 TV at 166 %: "4608x2592" with a
        // made-up mode list), and a picture of that size is shrunk again by the compositor. The connector SDL names when it
        // does, else the largest connected one; a panel mode found wins over SDL's.
        {
            const char *name = SDL_GetDisplayName(display);
            int panel_w = 0, panel_h = 0;
            bool named = false;
            std::error_code ec;
            for (const auto &entry : std::filesystem::directory_iterator("/sys/class/drm", ec)) {
                const std::string connector = entry.path().filename().string();
                const std::size_t dash = connector.find('-');
                if (dash == std::string::npos) continue;
                std::ifstream status(entry.path() / "status"), modes_file(entry.path() / "modes");
                std::string word;
                if (!(status >> word) || word != "connected") continue;
                int w = 0, h = 0;
                for (std::string line; std::getline(modes_file, line);) {
                    int mw = 0, mh = 0;
                    if (std::sscanf(line.c_str(), "%dx%d", &mw, &mh) == 2 && static_cast<long long>(mw) * mh > static_cast<long long>(w) * h) w = mw, h = mh;
                }
                if (list) std::fprintf(stderr, "[window] %s: connected, its highest mode %dx%d\n", connector.c_str(), w, h);
                const bool is_named = name && std::strstr(name, connector.c_str() + dash + 1) != nullptr;
                if (w > 0 && (is_named ? !named || static_cast<long long>(w) * h > static_cast<long long>(panel_w) * panel_h
                                       : !named && static_cast<long long>(w) * h > static_cast<long long>(panel_w) * panel_h))
                    panel_w = w, panel_h = h, named = named || is_named;
            }
            if (panel_w > 0) best_w = panel_w, best_h = panel_h;
        }
#endif
        if (list) std::fprintf(stderr, "[window] display %d: the desktop %dx%d, the highest mode %dx%d\n", display, desktop.w, desktop.h, best_w, best_h);
        if (!list && best_w > 0 && best_h > 0) {
            const double aspect = ps2::screen_aspect();
            const int area_w = std::min(best_w, static_cast<int>(std::lround(best_h * aspect)));
            const int area_h = std::min(best_h, static_cast<int>(std::lround(best_w / aspect)));
            const std::string size = std::to_string(area_w) + "x" + std::to_string(area_h);
            setenv("PS2_OUTPUT", size.c_str(), 1);
            std::fprintf(stderr, "[window] screen %dx%d: the picture at %s (PS2_OUTPUT=auto)\n", best_w, best_h, size.c_str());
        } else {
            unsetenv("PS2_OUTPUT");
            if (!list) std::fprintf(stderr, "[window] screen size unknown: PS2_OUTPUT=auto ignored\n");
        }
    }
    // PS2_DISPLAY_SCALE=auto: the smallest whole scales whose picture covers the screen's picture area (4:3 or 16:9, the
    // PS2 picture 512 x 444), across and down apart: 3840x2160 at 16:9 -> 8 x 5 (4096 x 2220). Read by the GPU's init,
    // which comes after this.
    if (const char *v = std::getenv("PS2_DISPLAY_SCALE"); v && std::strcmp(v, "auto") == 0) {
        SDL_DisplayMode mode{};
        if (SDL_GetDesktopDisplayMode(SDL_GetWindowDisplayIndex(g_window), &mode) == 0 && mode.w > 0 && mode.h > 0) {
            // on a scaled Wayland desktop the mode is in logical points (3840x2160 at 166 % -> 2304x1296): to pixels with
            // the window's pixels-per-point
            int points_w = 0, points_h = 0, pixels_w = 0, pixels_h = 0;
            SDL_GetWindowSize(g_window, &points_w, &points_h);
            SDL_GetWindowSizeInPixels(g_window, &pixels_w, &pixels_h);
            // (the scale snapped to Wayland's 1/120 steps: the window's own pixel size is rounded, 1280 points -> 2133 pixels at
            // 166 %, which made the screen 3839 pixels across, H41)
            if (points_w > 0 && pixels_w > points_w) {
                const double scale = std::round(120.0 * pixels_w / points_w) / 120.0;
                mode.w = static_cast<int>(std::lround(mode.w * scale));
                mode.h = static_cast<int>(std::lround(mode.h * scale));
            }
            const int aspect_w = ps2::g_options.widescreen ? 16 : 4, aspect_h = ps2::g_options.widescreen ? 9 : 3;
            const int area_w = std::min(mode.w, mode.h * aspect_w / aspect_h), area_h = std::min(mode.h, mode.w * aspect_h / aspect_w);
            const int sx = std::clamp((area_w + 511) / 512, 1, 12), sy = std::clamp((area_h + 443) / 444, 1, 6);
            setenv("PS2_DISPLAY_SCALE", std::to_string(sy).c_str(), 1);
            setenv("PS2_DISPLAY_SCALE_X", std::to_string(sx).c_str(), 1);
            std::fprintf(stderr, "[window] screen %dx%d: display scale %d across x %d down (%dx%d pictures)\n", mode.w, mode.h, sx, sy, 512 * sx, 444 * sy);
        } else {
            setenv("PS2_DISPLAY_SCALE", "3", 1);
            std::fprintf(stderr, "[window] screen size unknown: display scale 3\n");
        }
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    SDL_AudioSpec want{}, have{};
    want.freq = 48000;
    want.format = AUDIO_S16SYS;
    // (native audio S5) the channels the game port asked for: 2 (today's stereo), 6 = 5.1, 8 = 7.1 in SDL's order (FL FR FC LFE,
    // then the surrounds; 7.1: back L / R, side L / R); SDL converts to what the device really has; 14: open_sound
    g_audio_asked = static_cast<int>(ps2::requested_audio_channels());
    want.samples = 1024;
    // PS2_AUDIO_STRETCH=0 plays the sound as it comes (silence where it runs short); PS2_AUDIO_STRETCH_MAX=<ratio> changes the limit
    static ps2sound::PipeConfig config;
    const std::string stretch = ps2::os::env("PS2_AUDIO_STRETCH"), stretch_max = ps2::os::env("PS2_AUDIO_STRETCH_MAX");
    config.stretch = stretch != "0";
    config.steer = ps2::os::env("PS2_AUDIO_STEER") != "0";  // (H125 step 3, stretch.hpp)
    if (const double limit = std::atof(stretch_max.c_str()); limit >= 1.5 && limit <= 20.0) config.max_ratio = limit;
    if (ps2::os::env("PS2_AUDIO_TARGET_MAX") == "0") config.target_max_ms = 0.0;  // (D5) =0: the target fixed at 60 ms, as before
    g_pipe_config = &config;
    want.callback = audio_callback;
    g_want = want;
    if (open_sound(g_audio_asked, config, have)) {
        // SDL converts the 48000 Hz stereo queue to whatever the device itself runs at
        SDL_AudioSpec device{};
        char *name = nullptr;
        if (SDL_GetDefaultAudioInfo(&name, &device, 0) == 0)
            std::fprintf(stderr, "[audio] sound device %s (%s): %d Hz, %d channels; the game's sound is 48000 Hz, %d channels\n", name ? name : "?",
                         SDL_GetCurrentAudioDriver(), device.freq, device.channels, g_audio_channels);
        SDL_free(name);
        const std::string dump = ps2::os::env("PS2_AUDIO_DUMP");
        if (!dump.empty() && g_dump.open(dump, static_cast<unsigned>(g_audio_channels))) {
            g_pipe->device_tap.on = true;
            std::fprintf(stderr, "[audio] writing the sound that goes to the device to %s\n", dump.c_str());
        }
        const std::string heard = ps2::os::env("PS2_AUDIO_HEARD");
        if (!heard.empty() && g_heard.open(heard, static_cast<unsigned>(g_audio_channels))) {
            g_pipe->heard_tap.on = true;
            std::fprintf(stderr, "[audio] writing what the speaker plays (silence included) to %s\n", heard.c_str());
        }
        std::fprintf(stderr, "[audio] %s\n", config.stretch ? "when the game runs slower than real time its sound is played slower, with the same pitch (PS2_AUDIO_STRETCH=0 switches that off)"
                                                          : "stretching is off: the sound is played as it comes, with silence where the game was too slow");
        if (g_audio) SDL_PauseAudioDevice(g_audio, 0);
        ps2::set_audio_layout(static_cast<unsigned>(g_audio_channels));  // (H125 step 7: the mixer's bus, which the pipe carries; S5: the asked-for channels)
        ps2::set_audio_sink_layout(queue_audio);
    } else {
        std::fprintf(stderr, "[audio] no sound device: %s\n", SDL_GetError());
    }
    for (int i = 0; i < SDL_NumJoysticks(); ++i)
        if (SDL_IsGameController(i)) open_pad(i);
    SDL_ShowCursor(SDL_DISABLE);  // no pointer over the game (the title bar and the window's edge still show it)
    g_notice_text = "F1 = keys";
    g_notice_until = SDL_GetTicks() + 30000;
    refresh_title();
    apply_mouse_mode();
    return true;
}

#ifdef __linux__
// A window run whose game stops (no new frame) used to stay silent: the owner closed the window, nothing answered, the compositor's
// "not responding" window killed the process, and the log ended without a word about where the threads were. This watches the frame
// counter; after kWatchdogSeconds without a new frame it writes one line and the stack of every thread (each thread is sent SIGUSR2 and
// writes its own, which is what the unwinder needs), once per stall. Nothing here touches the game.
namespace {
constexpr int kWatchdogSeconds = 10;
std::atomic<int> g_stack_done{0};

void write_number(long long value) {
    char digits[24];
    int n = 0;
    unsigned long long v = value < 0 ? 0ull : static_cast<unsigned long long>(value);
    do digits[n++] = static_cast<char>('0' + v % 10);
    while ((v /= 10) && n < 23);
    char text[24];
    for (int i = 0; i < n; ++i) text[i] = digits[n - 1 - i];
    ssize_t ignored = write(2, text, static_cast<std::size_t>(n));
    (void)ignored;
}

void on_stack_request(int) {
    const int saved = errno;
    char name[32] = {};
    prctl(PR_GET_NAME, name, 0, 0, 0);
    ssize_t ignored = write(2, "[watchdog] thread ", 18);
    write_number(syscall(SYS_gettid));
    ignored = write(2, " (", 2);
    ignored = write(2, name, std::strlen(name));
    ignored = write(2, "):\n", 3);
    (void)ignored;
#ifdef __GLIBC__
    void *frames[48];
    const int count = backtrace(frames, 48);
    backtrace_symbols_fd(frames, count, 2);
#endif
    g_stack_done.fetch_add(1);
    errno = saved;
}

void report_threads(std::uint64_t frame, int stalled_seconds) {
    std::fprintf(stderr, "[watchdog] no new frame for %d s (stuck at frame %llu); the stack of every thread, as addresses in ps2run (addr2line -f -C -e ps2run <address>):\n", stalled_seconds,
                 static_cast<unsigned long long>(frame));
    {
        const ps2::hitch::PresentStage &stage = ps2::hitch::present_stage();
        const char *where = stage.name.load(std::memory_order_acquire);
        if (where)
            std::fprintf(stderr, "[watchdog] the window thread has been in \"%s\" for %.1f s\n", where,
                         static_cast<double>(ps2::hitch::now_ns() - stage.since_ns.load(std::memory_order_relaxed)) / 1e9);
        else
            std::fprintf(stderr, "[watchdog] the window thread is not in the hand-over of a picture to the screen\n");
        const char *loop = g_window_stage.load(std::memory_order_acquire);
        if (loop)
            std::fprintf(stderr, "[watchdog] the window thread's loop has been in \"%s\" for %.1f s\n", loop,
                         static_cast<double>(ps2::hitch::now_ns() - g_window_stage_since_ns.load(std::memory_order_relaxed)) / 1e9);
        if (g_card.state.load() == 1) std::fprintf(stderr, "[watchdog] the key card is open (its box runs on a thread of its own)\n");
    }
    std::fflush(stderr);
    const pid_t self = getpid();
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator("/proc/self/task", error)) {
        const long tid = std::strtol(entry.path().filename().string().c_str(), nullptr, 10);
        if (tid <= 0 || tid == syscall(SYS_gettid)) continue;
        const int before = g_stack_done.load();
        if (syscall(SYS_tgkill, self, tid, SIGUSR2) != 0) continue;
        for (int waited = 0; g_stack_done.load() == before && waited < 500; ++waited) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (g_stack_done.load() == before) std::fprintf(stderr, "[watchdog] thread %ld did not answer in 1 s (blocked inside the kernel)\n", tid);
    }
}

// THE FLIGHT RECORDER (the lead, 2026-12-14: "we have even more cpu power right? and we run a program alongside the game
// that does all you want in realtime for better debugging? ... theres lots of spare cores"). PS2_FLIGHT=<ms> (1: 30):
// a thread of its own asks the busy threads for their stack every 2 ms (PS2_FLIGHT_HZ, 500 a second) and the rest every
// 16 ms - a signal, the handler stores the time and up to 24 return addresses in a ring (no names looked up, no file
// written: ~10 us) - and when a frame after 400 took longer than <ms>, the ring's samples from 30 ms before that frame to
// its end go into states/flight_<date>_f<frame>.txt with the threads' names and the process's map
// (scripts/flight_report.py names the addresses and prints each thread's time line). 60 files a run at most (5 per phase and trigger). So a stall
// is caught the first time, in a drive, and every thread is seen DURING it (PS2_STALL_STACKS reaches the last thread
// seconds later: backtrace_symbols_fd takes ~250 ms a thread). Busy = over 2 % of a core in the last second.
namespace flight {
constexpr int kDepth = 24;
std::atomic<std::int32_t> g_game_tid{0};  // the emulation thread (it notes the frame channel)
constexpr std::uint32_t kSlots = 1u << 16;
struct Sample {
    std::atomic<std::uint32_t> ready{0};
    std::int32_t tid = 0, count = 0;
    std::int64_t ns = 0;
    void *pc[kDepth];
};
Sample *g_ring = nullptr;
std::atomic<std::uint32_t> g_next{0};
int g_signal = 0;
// a thread is asked again only when it has answered the last time (a thread held inside the kernel where no signal
// reaches it - a disk read, a page read back - answers when it comes out); while it does not answer, where the
// kernel holds it is read instead (/proc/self/task/<tid>/wchan: one kernel function's name) and kept as a sample
constexpr int kThreads = 96;
std::atomic<std::int32_t> g_tids[kThreads];
std::atomic<std::uint32_t> g_answers[kThreads];

std::int64_t now_ns() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<std::int64_t>(t.tv_sec) * 1000000000ll + t.tv_nsec;
}

void on_sample(int) {
    const int saved = errno;
    Sample &s = g_ring[g_next.fetch_add(1, std::memory_order_relaxed) & (kSlots - 1)];
    s.ready.store(0, std::memory_order_relaxed);
    s.tid = static_cast<std::int32_t>(syscall(SYS_gettid));
    s.ns = now_ns();
#ifdef __GLIBC__
    s.count = backtrace(s.pc, kDepth);
#else
    s.count = 0;
#endif
    s.ready.store(1, std::memory_order_release);
    for (int i = 0; i < kThreads; ++i)
        if (g_tids[i].load(std::memory_order_relaxed) == s.tid) {
            g_answers[i].fetch_add(1, std::memory_order_release);
            break;
        }
    errno = saved;
}

// where the kernel holds a thread that does not answer: a sample of count -1, the name in the addresses' place
void note_kernel(long tid) {
    char path[64], text[kDepth * sizeof(void *)] = {};
    std::snprintf(path, sizeof path, "/proc/self/task/%ld/wchan", tid);
    std::FILE *f = std::fopen(path, "r");
    if (!f) return;
    const std::size_t n = std::fread(text, 1, sizeof text - 1, f);
    std::fclose(f);
    if (!n || (n == 1 && text[0] == '0')) return;  // ("0": not waiting - running, or on its way out)
    Sample &s = g_ring[g_next.fetch_add(1, std::memory_order_relaxed) & (kSlots - 1)];
    s.ready.store(0, std::memory_order_relaxed);
    s.tid = static_cast<std::int32_t>(tid), s.ns = now_ns(), s.count = -1;
    std::memcpy(s.pc, text, sizeof text);
    s.ready.store(1, std::memory_order_release);
}

struct Thread {
    long tid = 0;
    unsigned long long cpu = 0;  // utime + stime, clock ticks
    bool busy = true;
    std::string name;
};

// the process's threads; busy when it used over 2 % of a core since the list before
void list_threads(std::vector<Thread> &threads, double seconds) {
    std::vector<Thread> now;
    std::error_code error;
    const long self = syscall(SYS_gettid);
    for (const auto &entry : std::filesystem::directory_iterator("/proc/self/task", error)) {
        Thread t;
        t.tid = std::strtol(entry.path().filename().string().c_str(), nullptr, 10);
        if (t.tid <= 0 || t.tid == self) continue;
        std::ifstream stat(entry.path() / "stat");
        std::string line;
        std::getline(stat, line);
        const std::size_t open = line.find('('), close = line.rfind(')');
        if (open == std::string::npos || close == std::string::npos) continue;
        t.name = line.substr(open + 1, close - open - 1);
        unsigned long long utime = 0, stime = 0;
        // (after the name: state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime)
        if (std::sscanf(line.c_str() + close + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &utime, &stime) != 2) continue;
        t.cpu = utime + stime;
        for (const Thread &old : threads)
            if (old.tid == t.tid) t.busy = seconds <= 0 || static_cast<double>(t.cpu - old.cpu) / static_cast<double>(sysconf(_SC_CLK_TCK)) > 0.02 * seconds;
        now.push_back(std::move(t));
    }
    threads.swap(now);
}

// (2026-12-14, the lead's "peek") what the slow window held besides the stacks, and the recorder's own reading of it
struct Window {
    std::int32_t game_tid = 0;
    double alloc_ms = 0, gpu_max = 0, wait_window = 0, present_gap = 0, faults_major = 0, frame_max = 0;
    bool late = false;           // the trigger was a late picture on the screen
    int game_outside = 0;        // the game thread's samples in a library (libc's waits: sem_trywait, sched_yield ...), not our code
    std::string alloc_what, gpu_kind, kernel_where;
    int game_samples = 0, game_kernel = 0;
};
std::string verdict(const Window &w, double frame_ms, double gpu_budget) {
    char text[200];
    if (w.alloc_ms >= 0.3 * frame_ms) std::snprintf(text, sizeof text, "driver allocation (%.0f ms: %s)", w.alloc_ms, w.alloc_what.c_str());
    else if (w.game_samples && w.game_kernel * 4 >= w.game_samples) std::snprintf(text, sizeof text, "game thread held by the kernel (%s)", w.kernel_where.c_str());
    else if (w.faults_major > 0) std::snprintf(text, sizeof text, "pages read back from disk (%.0f major faults)", w.faults_major);
    else if (w.late && w.frame_max > 0 && w.frame_max < 0.75 * frame_ms && w.gpu_max <= gpu_budget)
        std::snprintf(text, sizeof text, "the presenter missed a refresh (frames %.1f ms at most, GPU %.1f ms - both on time)", w.frame_max, w.gpu_max);
    else if (w.game_samples >= 4 && w.game_outside * 2 >= w.game_samples)
        std::snprintf(text, sizeof text, "game thread mostly waiting (%d of %d samples outside our code)", w.game_outside, w.game_samples);
    else if (w.wait_window >= 0.5 * frame_ms && w.gpu_max > gpu_budget) std::snprintf(text, sizeof text, "GPU over budget (%.1f ms, %s)", w.gpu_max, w.gpu_kind.c_str());
    else if (w.wait_window >= 0.5 * frame_ms) std::snprintf(text, sizeof text, "game waited for the render / present side (%.0f ms)", w.wait_window);
    else if (w.gpu_max > gpu_budget) std::snprintf(text, sizeof text, "GPU over budget (%.1f ms, %s)", w.gpu_max, w.gpu_kind.c_str());
    else std::snprintf(text, sizeof text, "game thread's own work");
    return text;
}

std::string dump(std::uint64_t frame, std::int64_t from_ns, std::int64_t to_ns, double frame_ms, const std::vector<Thread> &threads,
                 const char *reason, std::int32_t game_tid, double gpu_budget, std::string *written_path = nullptr) {
    char stamp[32];
    const std::time_t t = std::time(nullptr);
    std::strftime(stamp, sizeof stamp, "%Y-%m-%d_%H-%M-%S", std::localtime(&t));
    std::error_code error;
    std::filesystem::create_directories("states", error);
    char path[160];
    std::snprintf(path, sizeof path, "states/flight_%s_f%06llu_%c.txt", stamp, static_cast<unsigned long long>(frame),
                  std::strstr(reason, "late") ? 's' : std::strstr(reason, "GPU") ? 'g' : 'f');  // (f: a long frame, s: late on the screen, g: GPU)
    std::FILE *f = std::fopen(path, "w");
    if (!f) return {};
    if (written_path) *written_path = path;
    std::fprintf(f, "# flight recorder: frame %llu took %.1f ms; samples from %.1f ms before it to its end; times in ms from the frame's start\n",
                 static_cast<unsigned long long>(frame), frame_ms, 30.0);
    std::fprintf(f, "# trigger: %s\n# phase: %s\n", reason, ps2::flight::phase());
    for (const Thread &th : threads) std::fprintf(f, "thread %ld %s %s\n", th.tid, th.busy ? "busy" : "idle", th.name.c_str());
    {
        std::ifstream maps("/proc/self/maps");
        std::string line;
        while (std::getline(maps, line))
            if (line.find(" r-xp ") != std::string::npos) std::fprintf(f, "map %s\n", line.c_str());
    }
    const std::int64_t start = to_ns - static_cast<std::int64_t>(frame_ms * 1e6);
    int written = 0;
    const std::uint32_t head = g_next.load(std::memory_order_relaxed);
    for (std::uint32_t k = 0; k < kSlots; ++k) {
        const Sample &s = g_ring[(head + k) & (kSlots - 1)];  // oldest first
        if (!s.ready.load(std::memory_order_acquire) || s.ns < from_ns || s.ns > to_ns) continue;
        if (s.count < 0) {
            std::fprintf(f, "k %.2f %d %.*s\n", static_cast<double>(s.ns - start) / 1e6, s.tid, static_cast<int>(sizeof s.pc) - 1, reinterpret_cast<const char *>(s.pc));
            ++written;
            continue;
        }
        std::fprintf(f, "s %.2f %d", static_cast<double>(s.ns - start) / 1e6, s.tid);
        for (int i = 0; i < s.count && i < kDepth; ++i) std::fprintf(f, " %llx", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(s.pc[i])));
        std::fputc('\n', f);
        ++written;
    }
    // the events of the same window (ps2/flight.hpp), and the window read for the verdict
    struct Ctx {
        std::FILE *f;
        std::int64_t start, frame_from;
        Window w;
        int events = 0;
    } ctx{f, start, start, {}, 0};
    ctx.w.game_tid = game_tid;
    ctx.w.late = std::strstr(reason, "late") != nullptr;
    // our own code's addresses (ps2run's executable mapping): a sample whose place is outside it is in a library
    static const std::pair<std::uintptr_t, std::uintptr_t> own = [] {
        std::ifstream maps("/proc/self/maps");
        std::string line;
        std::uintptr_t lo = 0, hi = 0;
        while (std::getline(maps, line))
            if (line.find(" r-xp ") != std::string::npos && line.size() > 7 && line.compare(line.size() - 7, 7, "/ps2run") == 0) {
                unsigned long long a = 0, b = 0;
                if (std::sscanf(line.c_str(), "%llx-%llx", &a, &b) == 2) lo = static_cast<std::uintptr_t>(a), hi = static_cast<std::uintptr_t>(b);
            }
        return std::make_pair(lo, hi);
    }();
    ps2::flight::each(from_ns, to_ns, [](const ps2::flight::Event &e, void *p) {
        Ctx &c = *static_cast<Ctx *>(p);
        std::fprintf(c.f, "e %.2f %d %s %.3f %.3f %s\n", static_cast<double>(e.ns - c.start) / 1e6, e.tid, ps2::flight::channel_name(e.channel), e.a, e.b, e.tag[0] ? e.tag : "-");
        ++c.events;
        if (e.ns < c.frame_from) return;  // (the verdict reads the slow frame itself, not the 30 ms before it)
        switch (e.channel) {
            case ps2::flight::kAlloc: c.w.alloc_ms += e.a; if (c.w.alloc_what.empty()) c.w.alloc_what = e.tag; break;
            case ps2::flight::kGpuPicture: if (e.a > c.w.gpu_max) c.w.gpu_max = e.a, c.w.gpu_kind = e.tag[0] ? e.tag : "?"; break;
            case ps2::flight::kFrame: c.w.wait_window = std::max(c.w.wait_window, e.b), c.w.frame_max = std::max(c.w.frame_max, e.a); break;
            case ps2::flight::kFaults: c.w.faults_major += e.b; break;
            default: break;
        }
    }, &ctx);
    // the game thread's samples in the slow frame: how many, and how many in the kernel
    std::map<std::uintptr_t, int> leaves;  // the game thread's samples by where they were (the first return address)
    for (std::uint32_t k = 0; k < kSlots; ++k) {
        const Sample &s = g_ring[(head + k) & (kSlots - 1)];
        if (!s.ready.load(std::memory_order_acquire) || s.ns < start || s.ns > to_ns || s.tid != game_tid) continue;
        ++ctx.w.game_samples;
        if (s.count > 2) {  // (0, 1: the signal handler and its trampoline)
            const auto at = reinterpret_cast<std::uintptr_t>(s.pc[2]);
            ++leaves[at];
            if (own.second && (at < own.first || at >= own.second)) ++ctx.w.game_outside;
        }
        if (s.count < 0) {
            ++ctx.w.game_kernel;
            if (ctx.w.kernel_where.empty()) ctx.w.kernel_where.assign(reinterpret_cast<const char *>(s.pc), strnlen(reinterpret_cast<const char *>(s.pc), sizeof s.pc - 1));
        }
    }
    const std::string why = verdict(ctx.w, frame_ms, gpu_budget);
    std::fprintf(f, "# verdict: %s\n", why.c_str());
    std::vector<std::pair<int, std::uintptr_t>> hot;
    for (const auto &[pc, n] : leaves) hot.emplace_back(n, pc);
    std::sort(hot.rbegin(), hot.rend());
    for (std::size_t i = 0; i < hot.size() && i < 5; ++i)  // (flight_report.py names them)
        std::fprintf(f, "# game thread hot %llx %d of %d samples\n", static_cast<unsigned long long>(hot[i].second), hot[i].first, ctx.w.game_samples);
    std::fclose(f);
    std::fprintf(stderr, "[flight] frame %llu (%s, %.1f ms): %s - %d samples, %d events in %s (scripts/flight_report.py)\n", static_cast<unsigned long long>(frame),
                 reason, frame_ms, why.c_str(), written, ctx.events, path);
    return why;
}

void run(int over_ms) {
    prctl(PR_SET_NAME, "flight", 0, 0, 0);
    g_ring = new Sample[kSlots];
    g_signal = SIGRTMIN + 5;
    struct sigaction action {};
    action.sa_handler = on_sample;
    action.sa_flags = SA_RESTART;
    sigemptyset(&action.sa_mask);
    sigaction(g_signal, &action, nullptr);
    const char *hz_env = std::getenv("PS2_FLIGHT_HZ");
    const int hz = hz_env && *hz_env ? std::clamp(std::atoi(hz_env), 50, 2000) : 500;
    std::fprintf(stderr, "[flight] PS2_FLIGHT: the busy threads' stacks %d times a second (the rest every 8th time), written when a frame takes over %d ms (states/flight_*.txt)\n", hz, over_ms);
    const pid_t self = getpid();
    std::vector<Thread> threads;
    std::uint32_t asked[kThreads] = {}, silent[kThreads] = {};
    const auto relist = [&](double seconds) {
        list_threads(threads, seconds);
        if (threads.size() > kThreads) threads.resize(kThreads);
        for (int i = 0; i < kThreads; ++i) {
            g_tids[i].store(i < static_cast<int>(threads.size()) ? static_cast<std::int32_t>(threads[static_cast<std::size_t>(i)].tid) : 0, std::memory_order_relaxed);
            asked[i] = g_answers[i].load(std::memory_order_acquire), silent[i] = 0;  // (an answer still on its way is one sample not counted)
        }
    };
    relist(0);
    ps2::flight::start();  // the event ring (ps2/flight.hpp): the runtime's and the port's channels from now on
    // (2026-12-14) more triggers than a long frame: a NEW picture reaching the screen later than <ms> after the one before
    // (a hitch on screen whose frames were each short), a picture's GPU work over PS2_FLIGHT_GPU_MS (default 2 x 16.7)
    static const double gpu_budget = [] { const char *v = std::getenv("PS2_FLIGHT_GPU_MS"); return v && *v ? std::atof(v) : 33.4; }();
    std::map<std::string, int> verdicts;  // the drive's summary: what the recorder found, how often
    // THE POKES (PS2_FLIGHT_POKE=1; ps2/flight.hpp's live switches): when one kind of catch has come 3 times, each untried
    // switch of its area is flipped for PS2_FLIGHT_POKE_S (10 s) and the late pictures on the screen counted - the same time
    // before against the time with it - then put back. Engine switches only: the game's state is never touched.
    static const bool poking = [] { const char *v = std::getenv("PS2_FLIGHT_POKE"); return v && *v == '1'; }();
    std::deque<std::int64_t> late_times;  // every late picture's moment (not only the dumped ones)
    std::vector<std::string> pokes;       // the experiments' results
    std::set<std::string> tried;
    ps2::flight::Switch *poke_switch = nullptr;
    std::int64_t poke_from = 0;
    int poke_before = 0;
    // PS2_FLIGHT_POKE_S=<seconds>: an experiment's length, and the stretch before it compared (default 10)
    static const std::int64_t poke_ns = [] { const char *v = std::getenv("PS2_FLIGHT_POKE_S"); return static_cast<std::int64_t>(v && *v ? std::max(3, std::atoi(v)) : 10) * 1000000000ll; }();
    char summary_path[160];
    {
        char stamp[32];
        const std::time_t t0 = std::time(nullptr);
        std::strftime(stamp, sizeof stamp, "%Y-%m-%d_%H-%M-%S", std::localtime(&t0));
        std::snprintf(summary_path, sizeof summary_path, "states/flight_summary_%s.txt", stamp);
    }
    // (2026-12-15, boot 6: the quota of 5 per phase and trigger was used up by frame ~4261 and the run's 3.7 s stall at
    // 8401 was never written) THE WORST CATCHES KEPT: 5 per phase and trigger; once there are 5, a catch longer than the
    // mildest kept one replaces it (that file deleted). So a run ends with its worst moments, wherever they came.
    std::map<std::string, std::vector<std::pair<double, std::string>>> kept;
    std::string kept_key;
    double kept_ms = 0;
    const auto record = [&](std::uint64_t frame, std::int64_t from, std::int64_t to, double ms, const char *reason) {
        std::string path;
        const std::string why = dump(frame, from, to, ms, threads, reason, g_game_tid.load(std::memory_order_relaxed), gpu_budget, &path);
        if (why.empty()) return;
        auto &list = kept[kept_key];
        if (list.size() >= 5) {  // (may() let it in: longer than the mildest kept)
            const auto mildest = std::min_element(list.begin(), list.end());
            std::remove(mildest->second.c_str());
            *mildest = {kept_ms, path};
        } else {
            list.emplace_back(kept_ms, path);
        }
        // grouped by phase and the verdict's kind (its text before the numbers in brackets)
        ++verdicts[std::string(ps2::flight::phase()) + ": " + why.substr(0, why.find(" ("))];
        if (std::FILE *f = std::fopen(summary_path, "w")) {  // rewritten at each catch: the drive's list so far, most first
            std::vector<std::pair<int, std::string>> rows;
            for (const auto &[w, n] : verdicts) rows.emplace_back(n, w);
            std::sort(rows.rbegin(), rows.rend());
            std::fprintf(f, "# flight recorder: what the slow frames were, most first (states/flight_*.txt hold each)\n");
            for (const auto &[n, w] : rows) std::fprintf(f, "%4d  %s\n", n, w.c_str());
            for (const std::string &r : pokes) std::fprintf(f, "poke: %s\n", r.c_str());
            std::fclose(f);
        }
    };
    // a drive's catches spread over it: 1 s at least between dumps, 10 a trigger at most (30 in all)
    // (the lead 2026-12-14: "throughout the game, not just the 3d ingame stuff") from the first frame, in every phase (boot,
    // menus, loading, the race): 5 catches per phase and trigger (loading's long frames do not use up the race's), 1 s
    // apart, 60 a run; the summary per phase
    std::int64_t last_dump = 0;
    // may: a free place among the 5 kept for this phase and trigger, or longer than the mildest kept; 1 s apart unless
    // it is a big one (over 250 ms: never skipped for the spacing)
    const auto may = [&](int kind, std::int64_t now, double ms) {
        kept_key = std::string(ps2::flight::phase()) + char('0' + kind), kept_ms = ms;
        if (now - last_dump <= 1000000000ll && ms < 250.0) return false;
        const auto it = kept.find(kept_key);
        if (it == kept.end() || it->second.size() < 5) return true;
        return ms > std::min_element(it->second.begin(), it->second.end())->first;
    };
    const auto count = [&](int) {};
    const char *phase_was = nullptr;
    std::vector<double> gaps;  // the recent new pictures' spacing: a picture is late past 1.6 x its median (and <ms>)
    long minor_before = 0, major_before = 0;
    std::int64_t scanned = now_ns(), last_new_picture = 0;
    std::int64_t listed = now_ns(), frame_since = listed, next = listed;
    std::uint64_t seen = ps2::frames_run();
    int dumps = 0;
    for (unsigned tick = 0;; ++tick) {
        next += 1000000000ll / hz;
        const std::int64_t now = now_ns();
        if (next > now) std::this_thread::sleep_for(std::chrono::nanoseconds(next - now));
        else next = now;
        for (std::size_t i = 0; i < threads.size(); ++i) {
            const Thread &t = threads[i];
            if (!(t.busy || (tick & 7u) == 0)) continue;
            if (g_answers[i].load(std::memory_order_acquire) >= asked[i]) {
                if (syscall(SYS_tgkill, self, t.tid, g_signal) == 0) ++asked[i];
                silent[i] = 0;
            } else if (++silent[i] >= 2 && t.busy) {
                note_kernel(t.tid);
            }
        }
        const std::int64_t at = now_ns();
        const std::uint64_t frame = ps2::frames_run();
        if (frame != seen) {
            const double ms = static_cast<double>(at - frame_since) / 1e6;
            if (ms > over_ms && dumps < 400 && may(0, at, ms))
                ++dumps, count(0), last_dump = at, record(seen, frame_since - 30000000ll, at, ms, "a long frame"), next = now_ns();
            seen = frame, frame_since = at;
        }
        if ((tick & 7u) == 0) {
            if (const char *now_phase = ps2::flight::phase(); now_phase != phase_was) {  // (a mark on the time line: the game changed phase)
                ps2::flight::note(ps2::flight::kMark, static_cast<double>(seen), 0, now_phase);
                phase_was = now_phase;
            }
            // page faults (major: read back from disk) and the game thread's core clock, every 16 ms
            rusage use{};
            if (getrusage(RUSAGE_SELF, &use) == 0) {
                const long minor = use.ru_minflt - minor_before, major = use.ru_majflt - major_before;
                if (minor_before && (major > 0 || minor > 2000)) ps2::flight::note(ps2::flight::kFaults, static_cast<double>(minor), static_cast<double>(major));
                minor_before = use.ru_minflt, major_before = use.ru_majflt;
            }
            if (const std::int32_t game = g_game_tid.load(std::memory_order_relaxed)) {
                char path[64];
                std::snprintf(path, sizeof path, "/proc/self/task/%d/stat", game);
                std::ifstream stat(path);
                std::string line;
                std::getline(stat, line);
                const std::size_t close = line.rfind(')');
                int core = -1;
                if (close != std::string::npos) {  // field 39: the core it last ran on
                    const char *p = line.c_str() + close + 2;
                    for (int field = 3; field < 39 && *p; ++field) p = std::strchr(p, ' ') ? std::strchr(p, ' ') + 1 : "";
                    core = std::atoi(p);
                }
                if (core >= 0) {
                    std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", core);
                    std::ifstream freq(path);
                    long khz = 0;
                    if (freq >> khz) ps2::flight::note(ps2::flight::kClock, static_cast<double>(khz) / 1000.0, core);
                }
            }
            // the new triggers, from the events since the last look
            std::vector<double> sorted_gaps = gaps;
            std::sort(sorted_gaps.begin(), sorted_gaps.end());
            const double median = sorted_gaps.empty() ? 0.0 : sorted_gaps[sorted_gaps.size() / 2];
            struct Look {
                std::int64_t *last_new;
                std::deque<std::int64_t> *late_times;
                std::vector<double> *gaps;
                double over, budget;
                std::int64_t late_at = 0, gpu_at = 0;
                double late_ms = 0, gpu_ms = 0;
            } look{&last_new_picture, &late_times, &gaps, std::max(static_cast<double>(over_ms), 1.6 * median), gpu_budget};
            ps2::flight::each(scanned + 1, at, [](const ps2::flight::Event &e, void *p) {
                Look &l = *static_cast<Look *>(p);
                if (e.channel == ps2::flight::kPresent && e.b == 0.0) {
                    if (*l.last_new) {
                        const double gap = static_cast<double>(e.ns - *l.last_new) / 1e6;
                        if (gap > l.over) l.late_times->push_back(e.ns);
                        if (gap > l.over && gap > l.late_ms) l.late_ms = gap, l.late_at = e.ns;
                        l.gaps->push_back(gap);
                        if (l.gaps->size() > 240) l.gaps->erase(l.gaps->begin());
                    }
                    *l.last_new = e.ns;
                } else if (e.channel == ps2::flight::kGpuPicture && e.a > l.budget && e.a > l.gpu_ms) {
                    l.gpu_ms = e.a, l.gpu_at = e.ns;
                }
            }, &look);
            scanned = at;
            if (dumps < 400 && look.late_at && may(1, at, look.late_ms))
                ++dumps, count(1), last_dump = at,
                    record(seen, look.late_at - static_cast<std::int64_t>(look.late_ms * 1e6) - 30000000ll, look.late_at, look.late_ms, "a late picture on the screen"), next = now_ns();
            else if (dumps < 400 && look.gpu_at && may(2, at, look.gpu_ms))
                ++dumps, count(2), last_dump = at,
                    record(seen, look.gpu_at - static_cast<std::int64_t>(look.gpu_ms * 1e6) - 30000000ll, look.gpu_at, look.gpu_ms, "a picture's GPU work over budget"), next = now_ns();
            // the experiments (PS2_FLIGHT_POKE=1)
            while (!late_times.empty() && late_times.front() < at - 60000000000ll) late_times.pop_front();
            const auto late_since = [&](std::int64_t from) { return static_cast<int>(std::count_if(late_times.begin(), late_times.end(), [&](std::int64_t t) { return t >= from; })); };
            if (poking && poke_switch && at - poke_from >= poke_ns) {
                const int during = late_since(poke_from);
                poke_switch->value.store(poke_switch->initial, std::memory_order_relaxed);
                char line[200];
                std::snprintf(line, sizeof line, "%s %d -> %d for %lld s (%s): late pictures %d in the %lld s before, %d with it%s", poke_switch->name, poke_switch->initial,
                              poke_switch->other, static_cast<long long>(poke_ns / 1000000000ll), ps2::flight::phase(), poke_before, static_cast<long long>(poke_ns / 1000000000ll), during, during * 2 < poke_before ? " - IT HELPS" : during > poke_before * 2 + 2 ? " - worse" : "");
                pokes.emplace_back(line);
                std::fprintf(stderr, "[flight] poke: %s\n", line);
                ps2::flight::note(ps2::flight::kMark, static_cast<double>(seen), poke_switch->initial, "poke back");
                poke_switch = nullptr;
            } else if (poking && !poke_switch) {
                for (const auto &[w, n] : verdicts) {
                    if (n < 3 || w.find("presenter") == std::string::npos) continue;  // (a kind seen 3 times)  // (the areas with switches so far: the presenter's)
                    for (int i = 0; i < ps2::flight::switch_count() && !poke_switch; ++i) {
                        ps2::flight::Switch *sw = ps2::flight::switch_at(i);
                        if (!sw || std::strcmp(sw->area, "presenter") != 0 || !tried.insert(sw->name).second) continue;
                        poke_switch = sw, poke_from = at, poke_before = late_since(at - poke_ns);
                        sw->value.store(sw->other, std::memory_order_relaxed);
                        ps2::flight::note(ps2::flight::kMark, static_cast<double>(seen), sw->other, sw->name);
                        std::fprintf(stderr, "[flight] poke: trying %s = %d for %lld s (%d late pictures in the same time before)\n", sw->name, sw->other, static_cast<long long>(poke_ns / 1000000000ll), poke_before);
                    }
                    if (poke_switch) break;
                }
            }
        }
        if (at - listed > 1000000000ll) relist(static_cast<double>(at - listed) / 1e9), listed = at;
    }
}
}  // namespace flight

void watchdog() {
    std::signal(SIGUSR2, on_stack_request);
#ifdef __GLIBC__
    void *warm[2];
    backtrace(warm, 2);  // loads the unwinder now, not inside the handler
#endif
    // (the lead, 2026-12-15: "turn on whatever recording we implemented": was on by default; PS2_FLIGHT=<ms> its threshold)
    // (the lead, 2026-12-26: "make linux the same as others") as on the Mac and Windows: only when PS2_FLIGHT is set and not 0
    if (const char *v = std::getenv("PS2_FLIGHT"); v && *v && *v != '0')
        std::thread(flight::run, v && std::atoi(v) > 1 ? std::atoi(v) : 30).detach();
    std::uint64_t seen = ps2::frames_run();
    auto since = std::chrono::steady_clock::now();
    bool reported = false;
    // PS2_STALL_STACKS=<ms> (the lead's 100 - 250 ms stalls with every thread idle, 2026-12-14): no new frame for that
    // long and every thread's stack is written, once a stall, 40 times a run at most (looked at every 5 ms)
    static const int stall_ms = [] { const char *v = std::getenv("PS2_STALL_STACKS"); return v && *v ? std::max(20, std::atoi(v)) : 0; }();
    if (stall_ms) {
        int dumps = 0;
        bool dumped = false;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            const std::uint64_t frame = ps2::frames_run();
            const auto now = std::chrono::steady_clock::now();
            if (frame != seen) {
                if (dumped) std::fprintf(stderr, "[stall] the game runs again at frame %llu after %.0f ms\n", static_cast<unsigned long long>(frame), std::chrono::duration<double, std::milli>(now - since).count());
                seen = frame, since = now, dumped = false;
            } else if (!dumped && frame > 400 && dumps < 40 && now - since >= std::chrono::milliseconds(stall_ms)) {
                dumped = true, ++dumps;
                std::fprintf(stderr, "[stall] no new frame for %d ms at frame %llu:\n", stall_ms, static_cast<unsigned long long>(frame));
                report_threads(frame, 0);
            }
        }
    }
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const std::uint64_t frame = ps2::frames_run();
        const auto now = std::chrono::steady_clock::now();
        const int stalled = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(now - since).count());
        if (frame != seen) {
            if (reported) std::fprintf(stderr, "[watchdog] the game runs again at frame %llu after %d s\n", static_cast<unsigned long long>(frame), stalled);
            seen = frame;
            since = now;
            reported = false;
        } else if (!reported && stalled >= kWatchdogSeconds) {
            reported = true;
            report_threads(frame, stalled);
        }
    }
}
}  // namespace
#endif

// Display pacing (PS2_PACE=display, on a screen whose refresh is the game's own rate: ~60 Hz NTSC, ~50 Hz PAL): the
// pictures are presented with vsync (FIFO, one in flight, a swap chain of one) and the presents pace the game, so every
// frame lands on exactly one refresh. It costs input lag (the vsync queue) and, on a screen a little off 60 Hz, the
// game makes its sound a little slowly, which the sound pipe stretches: audible. So the default is clock pacing
// (clock_pace), where the game's 60 Hz and the screen's drift past each other only slowly (a picture shown twice now
// and then) until the renderer interpolates between ticks (step 2).
void choose_pacing() {
    if (ps2::os::env("PS2_PACE") != "display" || !ps2::os::env("PS2_PRESENT_MODE").empty() || !g_window) return;
    SDL_DisplayMode mode{};
    if (SDL_GetCurrentDisplayMode(SDL_GetWindowDisplayIndex(g_window), &mode) != 0 || mode.refresh_rate <= 0) return;
    if (std::abs(mode.refresh_rate - 60) > 1 && std::abs(mode.refresh_rate - 50) > 1) {
        std::fprintf(stderr, "[window] the screen refreshes at %d Hz: the game is paced by the clock\n", mode.refresh_rate);
        return;
    }
#if defined(_WIN32)
    _putenv_s("PS2_PRESENT_MODE", "fifo");
    _putenv_s("PS2_FRAME_LATENCY", "1");
#else
    setenv("PS2_PRESENT_MODE", "fifo", 0);
    setenv("PS2_FRAME_LATENCY", "1", 0);
#endif
    ps2::set_presents_in_flight(1);
    g_vsync_refresh = mode.refresh_rate;
    std::fprintf(stderr, "[window] the screen refreshes at %d Hz: pictures with vsync, the game paced by the screen while its video rate matches\n",
                 mode.refresh_rate);
}

void show_message_box(const std::string &title, const std::string &text) {
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title.c_str(), text.c_str(), g_window);
}

int run_window(const std::function<int()> &emulate) {
    ps2::stutter_log_window();  // H68: late frames explained in states/hitches.log (PS2_STUTTER_LOG=0 off)
    choose_pacing();
    if (SDL_DisplayMode mode{}; ps2vk_screen_refresh && g_window && SDL_GetCurrentDisplayMode(SDL_GetWindowDisplayIndex(g_window), &mode) == 0 && mode.refresh_rate > 0) {
        std::fprintf(stderr, "[window] the screen refreshes at %d Hz\n", mode.refresh_rate);
        ps2vk_screen_refresh(mode.refresh_rate);
    }
    ps2::init_graphics();
    g_gpu_present = attach_gpu();
    std::fprintf(stderr, "[window] %s\n", g_gpu_present ? "presenting through WebGPU" : "presenting through SDL");
    if (!g_gpu_present && !create_renderer()) return 1;
    const bool threads = !std::getenv("PS2_ONE_THREAD") && !std::getenv("PS2_TIME") && ps2::g_options.frames_dir.empty();
    if (!threads) {
        ps2::g_options.on_vblank = on_vblank;
        const int result = emulate();
        finish_audio();
        return result;
    }
    if (const char *v = std::getenv("PS2_PAD_FRESH"); v && *v == '1') {
        ps2::g_options.before_pads = fresh_sticks;
        std::fprintf(stderr, "[pad] PS2_PAD_FRESH=1: player 1's sticks and triggers are read again as each frame takes the pads\n");
    }
    ps2::g_options.on_vblank = [] {
        const auto t0 = WaitLog::Clock::now();
        {
            const ps2::live::Scope live(ps2::live::kPostPresent);
            ps2::post_present();
        }
        const auto t1 = WaitLog::Clock::now();
        {
            const ps2::live::Scope live(ps2::live::kPace);
            pace();
        }
        ps2::live::frame_end(ps2::frames_run());  // PS2_LIVE_LOG (H23)
        if (ps2::hitch::on()) {  // PS2_HITCH_LOG=<ms>: a frame of the emulation thread that took long, and what it waited for (docs/hitches.md)
            static auto last = WaitLog::Clock::now();
            static double last_cpu = ps2::hitch::thread_cpu_ms();
            const auto now = WaitLog::Clock::now();
            const double frame_ms = std::chrono::duration<double, std::milli>(now - last).count(), cpu = ps2::hitch::thread_cpu_ms();
            if (frame_ms > ps2::hitch::threshold_ms())
                std::fprintf(stderr, "[hitch] frame %llu took %.1f ms: waited for the window thread %.1f ms, for the sound %.1f ms; the emulation thread itself used %.1f ms of CPU; sound queued %.0f ms\n",
                             static_cast<unsigned long long>(ps2::frames_run()), frame_ms, std::chrono::duration<double, std::milli>(t1 - t0).count(), WaitLog::ms(t1), cpu - last_cpu, queued_ms());
            last = now;
            last_cpu = cpu;
        }
        if (ps2::flight::on()) {  // the flight recorder's frame channel: the frame's wall time, the wait for the window thread
#ifdef __linux__
            if (!flight::g_game_tid.load(std::memory_order_relaxed)) flight::g_game_tid.store(static_cast<std::int32_t>(syscall(SYS_gettid)), std::memory_order_relaxed);
#endif
            static auto flight_last = WaitLog::Clock::now();
            const auto flight_now = WaitLog::Clock::now();
            ps2::flight::note(ps2::flight::kFrame, std::chrono::duration<double, std::milli>(flight_now - flight_last).count(),
                              std::chrono::duration<double, std::milli>(t1 - t0).count());
            flight_last = flight_now;
        }
        if (g_frame_log.file || ps2::report_capturing())  // also an F9 report's frames.txt (H62)
            g_frame_log.frame(std::chrono::duration<double, std::milli>(t1 - t0).count(), WaitLog::ms(t1), queued_ms());
        if (g_waits.on) {
            g_waits.post += std::chrono::duration<double, std::milli>(t1 - t0).count();
            g_waits.sound += WaitLog::ms(t1);
            g_waits.emulation_frame();
        }
    };
    ps2::start_render_thread();
    if (!std::getenv("PS2_NO_VU_THREAD")) {
        ps2::start_vu_thread();
        std::thread(ps2::run_vu_thread).detach();
    }
#ifdef __linux__
    if (!std::getenv("PS2_NO_WATCHDOG")) std::thread(watchdog).detach();
#elif defined(_WIN32)
    start_flight_recorder();
    if (std::getenv("PS2_TEST_CRASH"))  // (the crash report's own test: 20 s in, on the thread that draws the window)
        std::thread([] { std::this_thread::sleep_for(std::chrono::seconds(20)), *reinterpret_cast<volatile int *>(16) = 1; }).detach();
#elif defined(__APPLE__)
    start_flight_recorder();
#endif
    std::atomic<bool> done{false};
    int result = 0;
    std::thread emulation([&] {
        result = emulate();
        done.store(true);
        ps2::wake_render_thread();
    });
    const std::function<void(const std::uint32_t *, std::uint32_t, std::uint32_t)> copy = show_pixels, none;
    while (!done.load()) {
        if (ps2::hitch::on()) {  // PS2_HITCH_LOG=<ms>: the window's own event handling
            const auto p0 = WaitLog::Clock::now();
            poll();
            const double p_ms = WaitLog::ms(p0);
            if (p_ms > ps2::hitch::threshold_ms() / 3) std::fprintf(stderr, "[hitch] window event polling took %.1f ms (around frame %llu)\n", p_ms, static_cast<unsigned long long>(ps2::frames_run()));
        } else {
            poll();
        }
        window_stage("drawing the pictures of the emulation (render_pending)");
        if (!g_waits.on) {
            ps2::Rendered rendered;
            {
                const ps2::live::Scope live(ps2::live::kGsWork);
                rendered = ps2::render_pending(g_gpu_present, g_gpu_present ? none : copy, show_speed, 8.0);
            }
            if (rendered == ps2::Rendered::idle) {
                window_stage("waiting for the emulation to post work (wait_render_work)");
                const ps2::live::Scope live(ps2::live::kGsIdle);
                ps2::wait_render_work(4);
            }
            continue;
        }
        const auto t0 = WaitLog::Clock::now();
        const bool idle = ps2::render_pending(g_gpu_present, g_gpu_present ? none : copy, show_speed, 8.0) == ps2::Rendered::idle;
        const auto t1 = WaitLog::Clock::now();
        if (idle) {
            window_stage("waiting for the emulation to post work (wait_render_work)");
            ps2::wait_render_work(4);
        }
        g_waits.working.store(g_waits.working.load() + std::chrono::duration<double, std::milli>(t1 - t0).count());
        if (idle) g_waits.idle.store(g_waits.idle.load() + WaitLog::ms(t1));
    }
    emulation.join();
    ps2::flush_memory_card();
    finish_audio();
    if (g_card.state.load() == 0) SDL_Quit();  // a key card still open is on a thread inside SDL: the program ends without taking SDL down under it
    if (ps2::g_options.on_exit) ps2::g_options.on_exit();  // the host's log copy hands over the last lines before the process ends
    if (__llvm_profile_write_file) __llvm_profile_write_file();  // (a -fprofile-generate build: _Exit skips its own writer)
    std::fflush(nullptr);
    std::_Exit(result);
}

namespace ps2 {
std::uint32_t debug_keys_take() { return g_debug_keys.exchange(0); }
std::uint32_t modern_keys_take() { return g_modern_keys.exchange(0); }
void set_in_race(bool in_race) { g_in_race.store(in_race); }
bool in_race() { return g_in_race.load(); }
std::atomic<bool> g_driving{false};
void set_driving(bool driving) { g_driving.store(driving); }
bool driving() { return g_driving.load(); }
std::atomic<bool> g_race_menu{false};
void set_race_menu(bool race_menu) { g_race_menu.store(race_menu); }
bool race_menu() { return g_race_menu.load(); }
int input_device() { return g_input_device.load(); }
std::string key_name_for(int action, bool race) {
    std::lock_guard lock(g_keys_lock);
    const keymap::Config &layout = race ? g_keys_race : g_keys;
    if (action < 0 || action >= keymap::ActionCount) return {};
    for (int input : layout.inputs[action])
        if (input > 0 && input < SDL_NUM_SCANCODES) return SDL_GetScancodeName(static_cast<SDL_Scancode>(input));
    return {};
}
unsigned input_generation() { return g_input_generation.load(); }
bool edit_mode() { return g_edit_mode.load(); }
void set_edit_mode(bool on) { g_edit_mode.store(on); }
bool editor_session() { return g_editor_session.load(); }
void set_editor_session(bool on) {
    if (g_editor_session.exchange(on) != on) std::fprintf(stderr, "[editor] track editor session %s\n", on ? "on (the keyboard off)" : "off");
    if (!on) g_edit_mode.store(false);
}
std::uint64_t edit_pad() { return g_edit_pad.load(); }
std::uint16_t host_buttons() { return g_host_buttons.load(); }
bool host_ps_button() { return g_host_ps_button.load(); }
void set_pad_capture(bool on, std::uint16_t pass) { g_pad_pass.store(pass), g_pad_capture.store(on); }
bool photo_key_take() { return g_photo_key.exchange(false); }
bool free_cam_mode() { return g_free_cam_mode.load(); }
void set_free_cam_mode(bool on) { g_free_cam_mode.store(on); }
FreeCamInput free_cam_input() {
    FreeCamInput in;
    if (!g_free_cam_mode.load()) return in;
    const bool focus = g_window && (SDL_GetWindowFlags(g_window) & SDL_WINDOW_INPUT_FOCUS);  // (no window: no keys)
    if (focus) {
        const Uint8 *k = SDL_GetKeyboardState(nullptr);
        in.forward = (k[SDL_SCANCODE_W] ? 1 : 0) - (k[SDL_SCANCODE_S] ? 1 : 0);
        in.right = (k[SDL_SCANCODE_D] ? 1 : 0) - (k[SDL_SCANCODE_A] ? 1 : 0);
        in.up = (k[SDL_SCANCODE_E] ? 1 : 0) - (k[SDL_SCANCODE_Q] ? 1 : 0);
        in.fast = k[SDL_SCANCODE_LSHIFT] || k[SDL_SCANCODE_RSHIFT];
    }
    in.mouse_x = g_free_cam_mouse_x.exchange(0);
    in.mouse_y = g_free_cam_mouse_y.exchange(0);
    in.follow = g_free_cam_follow.exchange(false);
    return in;
}
}

// The screen's own sizes for the Graphics menu's Resolution list (native/settings_menu.cpp, the lead 2026-12-24: "read the actual
// available resolutions that macOS presents"): the desktop first, then the display modes, in pixels, each once. On the Mac and Windows
// only: their modes are the panel's pixels (the MacBook: 3456x2234 down to 960x600, not the fixed list's 3840x2400); on Linux a scaled
// desktop through XWayland makes its modes up (see PS2_OUTPUT=auto above), so the menu keeps its fixed lists there.
// the Graphics menu's Display Mode row (native/settings_menu.cpp): 0 a window, 1 borderless, 2 full screen - at the window thread's next pass
extern "C" void ps2_set_display_mode(int mode) { g_display_request.store(mode); }
// the Controller page's Manage row (native/controls_menu.cpp): 0 Key/Pad, 1 Keyboard - at once
extern "C" void ps2_set_pad_manage(int mode) { g_manage.store(mode == 1 ? 1 : 0); }
#if defined(__APPLE__) || defined(_WIN32)
extern "C" int ps2_screen_sizes(int *wh, int max) {
    const int display = g_window ? std::max(0, SDL_GetWindowDisplayIndex(g_window)) : 0;
    int n = 0;
    const auto add = [&](int w, int h) {
        if (w <= 0 || h <= 0) return;
        for (int i = 0; i < n; ++i)
            if (wh[2 * i] == w && wh[2 * i + 1] == h) return;
        if (n < max) wh[2 * n] = w, wh[2 * n + 1] = h, ++n;
    };
    SDL_DisplayMode m{};
    if (SDL_GetDesktopDisplayMode(display, &m) == 0) add(m.w, m.h);
    for (int i = 0, k = SDL_GetNumDisplayModes(display); i < k; ++i)
        if (SDL_GetDisplayMode(display, i, &m) == 0) add(m.w, m.h);
    return n;
}
#endif

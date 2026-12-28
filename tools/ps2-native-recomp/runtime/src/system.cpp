#include "ps2/fpmode.hpp"

#include <cstdarg>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#undef near
#undef far
#undef small
#endif
#ifndef _WIN32
#include <dirent.h>
#include <sched.h>
#include <sys/mman.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#ifdef __APPLE__
#include <pthread/qos.h>
#include <mach/mach_time.h>
#include <mach/thread_act.h>
#include <mach/thread_policy.h>
#endif
#include <unistd.h>
extern "C" {
extern char **environ;  // (quick_keys.inc's settings list; FreeBSD's unistd.h - the PS5 build - does not declare it)
}
#endif
#include "ps2/live_log.hpp"
#include "dmac.hpp"
#include "gs/gif.hpp"
#include "vif.hpp"
#include "vu_micro.hpp"
#include "gs/gs.hpp"
#include "gs/queue.hpp"
#include "hw.hpp"
#include "ps2/native.hpp"
#include "iop/iop.hpp"
#include "iop/recomp.hpp"
#include "iop/sif.hpp"
#include "iop/sio2.hpp"
#include "iop/spu2.hpp"
#include "ipu/ipu.hpp"
#include "ps2/disc.hpp"
#include "ps2/ee_live.hpp"
#include "kernel.hpp"
#include "load_stats.hpp"
#include "ps2/fit_log.hpp"
#include "ps2/hitch.hpp"
#include "ps2/input_lag.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/state.hpp"
#include "ps2/state_request.hpp"
#include "ps2/system.hpp"
#include "ps2/video.hpp"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include <algorithm>
#if defined(__linux__) && defined(__x86_64__)  // PS2_TICK_PROFILE
#include <csignal>
#include <ctime>
#include <map>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include <dlfcn.h>
#include <pthread.h>
extern "C" char __executable_start;
extern "C" char etext;
#endif
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#if defined(__linux__)
#include <sys/resource.h>  // (stutter.inc: the page faults)
#endif
#include <fstream>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <stdexcept>
#ifndef __EMSCRIPTEN__
#include "ps2/sockets.hpp"
#include <condition_variable>
#include <ctime>
#include <deque>
#include <initializer_list>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#endif

#ifdef __linux__
extern "C" char __executable_start, etext;  // (the linker's: the program's code, for huge_pages)
#endif

namespace ps2 {

void hook_profile_frame(std::uint64_t frame, bool slow, double cpu_ms);  // native.cpp (PS2_HOOK_PROFILE)
void hook_profile_end(std::uint64_t frame);
void hook_frame_close();  // native.cpp: the frame's hook times (PS2_HOOK_PROFILE, the stutter log), before the logs read them

Cpu g_cpu;
Options g_options;

void fatal(const std::string &text) {
    static std::atomic<bool> once{false};
    if (once.exchange(true))
        for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
    std::string line = text;
    for (char &c : line)
        if (c == '\n') c = ' ';
    std::fprintf(stderr, "[fatal] %s\n", line.c_str());
    std::fflush(stderr);
    if (g_options.fatal_message) g_options.fatal_message("Need For Speed Hot Pursuit 2", text);  // (the host: the box, the report, the end)
    if (g_options.on_exit) g_options.on_exit();
    std::_Exit(3);
}

// What the game's controller port gets: the pad state of one port as the host tells it. The host (window thread) writes g_pad_in at any
// time; the emulation takes it over once per frame (latch_pads), so a run is the same however the host's timing falls. The recording
// (quick_keys.inc) notes what was taken over.
struct PadSample {
    std::uint16_t buttons = 0;
    std::uint8_t axes[4] = {0x80, 0x80, 0x80, 0x80};  // right x, right y, left x, left y (as set_pad_axis numbers them)
    std::uint8_t l2 = 0xFF, r2 = 0xFF;                // pressure of L2 and R2
    bool connected = false;
    bool operator==(const PadSample &o) const {
        return buttons == o.buttons && std::memcmp(axes, o.axes, 4) == 0 && l2 == o.l2 && r2 == o.r2 && connected == o.connected;
    }
};

// the quick keys F5, F8 and F9 (quick_keys.inc, further down in this file)
namespace quick {
// Called by vblank with the pad state the host asked for; a recording notes it, a replay replaces it by the recorded one. `apply` is the
// set of ports (bit 0 = port 1) that must be given to the game: the ones the host changed, and all of them at the first frame.
void pads_hook(PadSample (&pads)[2], unsigned &apply);
std::uint64_t frame_digest();
std::uint64_t mix(std::uint64_t h, std::uint64_t v);
// every frame: the checkpoints of a recording or a replay
void frame_check();
bool vblank_tick();
}  // namespace quick
// LAN play (lan_play.inc, further down): the session's pads for this frame
namespace lan {
bool on();
int local_pad();
int player();
int players();
bool lost(int player);
void gameplay(std::uint64_t hash);
bool paused(int player);
void racing(bool on);
void tap_start();
void leave();
void pads_hook(PadSample (&pads)[2], const PadSample *mine_now, unsigned &apply);
int local_players();
int machines();
bool begin(const std::string &spec);
void end();
bool by_steps();
PadSample pad_of(int player);
void step(std::uint64_t key, const PadSample *mine_now);
}
namespace quick {
void service();
void finish();
void on_present(const gs::DisplayRegs &regs);
std::string card_note(const std::filesystem::path &state_file);
}
// the stutter log (H68, stutter.inc, further down in this file)
namespace stutter {
void frame_ends();
void run_ends();
}

namespace {

constexpr std::int64_t kMaxSlice = 20000;

struct Event {
    int id;
    std::uint64_t at;
    std::function<void()> action;
};

std::uint64_t g_base = 0;
std::int64_t g_given = 0;
// PS2_EE_SPEED=<k> (1 by default): the main processor runs k times as many of its cycles per cycle of every other
// part (vblank, timers, DMA, the IOP and sound keep their timing): budget units are 1/k cycle. A game port that wants
// the game never to run out of time within a video field (a PS2 that never drops a frame) raises it.
const std::int64_t g_ee_speed = [] {
    const char *v = std::getenv("PS2_EE_SPEED");
    // A LAN session (PS2_LAN, lan_play.inc): 4. The machines' emulated clocks are not the same to the cycle (each draws its own view: a few hundred
    // cycles a loop), so a game loop whose work ends near a field's end took one field on one machine and two on another - and the pads go by the
    // field: with 3 players the games parted within 15 seconds (2026-12-22). With the processor four times as fast no loop comes near a field's end.
    const char *lan_session = std::getenv("PS2_LAN");
    const long k = v ? std::strtol(v, nullptr, 10) : lan_session && *lan_session ? 4 : 1;
    return static_cast<std::int64_t>(std::clamp<long>(k, 1, 16));
}();
std::int64_t g_given_rest = 0;  // budget units used since g_base that make up less than a cycle
std::vector<Event> g_events;
std::atomic<bool> g_halted{false};  // set by the window thread when it is closed, read by the emulation thread (and the vector unit loops)
std::string g_halt_reason;
std::uint64_t g_frames = 0;
std::uint64_t g_iop_synced = 0;
bool g_state_request = false;
bool g_file_state_request = false;  // the request is for --save-state, not (only) for a key
bool g_resumed = false;
std::atomic<int> g_state_operation{0};
std::mutex g_state_mutex;
std::string g_state_path;
void (*g_state_complete)(bool, bool) = nullptr;

std::atomic<std::uint32_t> g_video_options{0};
std::atomic<std::uint32_t> g_compare_look{0};  // (set_compare_look)

std::uint64_t next_event_time() {
    std::uint64_t t = UINT64_MAX;
    for (const Event &e : g_events) t = std::min(t, e.at);
    return t;
}

void run_due_events() {
    sync_iop();
    for (;;) {
        const std::uint64_t t = now();
        auto it = std::min_element(g_events.begin(), g_events.end(), [](const Event &a, const Event &b) { return a.at < b.at; });
        if (it == g_events.end() || it->at > t) return;
        auto action = std::move(it->action);
        g_events.erase(it);
        action();
    }
}

void refill(Cpu &c) {
    const std::uint64_t t = now(), next = next_event_time();
    std::int64_t slice = kMaxSlice;
    if (next != UINT64_MAX) slice = std::clamp<std::int64_t>(static_cast<std::int64_t>(next - std::min(next, t)), 1, kMaxSlice);
    set_budget(c, slice);
}

// The video fields a second (H141): the machine's own 60 (50 PAL), or what a game port asks for (set_field_hz: the
// NFS port's Modern mode at 120 - a vblank every 1/120 s of emulated time, so timers, the IOP and the sound keep real
// time and the game's loop, one a vblank, runs 120 times a second). The hblank's rate stays the machine's.
std::atomic<unsigned> g_field_hz{0};
std::uint64_t frame_cycles() { return kEeClock / field_hz(); }

void dump_frame() {
    std::vector<std::uint32_t> rgba;
    std::uint32_t w = 0, h = 0;
    if (!gs::display(rgba, w, h)) return;
    char name[32];
    std::snprintf(name, sizeof name, "/frame_%05llu.ppm", static_cast<unsigned long long>(g_frames));
    std::FILE *f = os::open(g_options.frames_dir + name, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (std::uint32_t p : rgba) {
        const std::uint8_t px[3] = {static_cast<std::uint8_t>(p), static_cast<std::uint8_t>(p >> 8), static_cast<std::uint8_t>(p >> 16)};
        std::fwrite(px, 1, 3, f);
    }
    std::fclose(f);
}

void apply_presses() {
    // Once the last press is over the pad is left alone, so the web page's live input works after a scripted start.
    std::uint64_t last = 0;
    for (const Press &p : g_options.presses) last = std::max<std::uint64_t>(last, p.frame + p.frames);
    if (!g_options.presses.empty() && g_frames <= last) {
        std::uint16_t mask[kHostPads] = {};
        std::uint8_t stick[kHostPads] = {};
        bool used[kHostPads] = {true};
        for (const Press &p : g_options.presses) {
            used[p.port] = true;
            if (g_frames >= p.frame && g_frames < p.frame + p.frames) {
                mask[p.port] |= p.buttons;
                stick[p.port] |= p.stick;
            }
        }
        for (int pad = 0; pad < kHostPads; ++pad) {
            if (!used[pad]) continue;
            set_pad_buttons(mask[pad], pad);
            set_pad_axis(2, (stick[pad] & 4u) ? 0x00 : (stick[pad] & 8u) ? 0xFF : 0x80, pad);
            set_pad_axis(3, (stick[pad] & 1u) ? 0x00 : (stick[pad] & 2u) ? 0xFF : 0x80, pad);
        }
    }
    if (!g_options.axis_presses.empty()) {
        // Outside a hold the stick rests; within one it takes the given tilt.
        std::uint8_t axes[4] = {0x80, 0x80, 0x80, 0x80};
        for (const AxisPress &p : g_options.axis_presses)
            if (g_frames >= p.frame && g_frames < p.frame + p.frames) axes[p.axis] = p.value;
        for (int a = 0; a < 4; ++a) set_pad_axis(a, axes[a], 0);
    }
}

std::mutex g_pad_lock;
// (H109, NFSHP2's 3 / 4 player split screen) four players: pads 0 / 1 are the PS2's controller ports; pads 2 / 3 have no
// port (the game knows two), the game port reads them natively (extra_pad) at the same frame boundary
PadSample g_pad_in[kHostPads];
PadSample g_extra_latched[kHostPads - 2];
unsigned g_pad_dirty = 0;
std::atomic<std::uint16_t> g_extra_rumble[kHostPads - 2] = {};  // (H109) players 3 / 4's motors, set by the game port  // ports whose state the host changed since the last frame

void pad_init() {
    static const bool once = [] {
        g_pad_in[0].connected = true;  // port 1 is plugged in from the start (g_plugged in sio2.cpp), port 2 is not
        // (H109) PS2_PADS_CONNECTED=<n>: the first n pads plugged in from the start, idle (headless checks of 3-4 players:
        // no window to plug them; the game pauses for a player's missing controller)
        if (const char *v = std::getenv("PS2_PADS_CONNECTED"))
            for (int p = 1; p < std::min(std::atoi(v), kHostPads); ++p) {
                g_pad_in[p].connected = true;
                for (int a = 0; a < 4; ++a) g_pad_in[p].axes[a] = 0x80;
                if (p < 2) g_pad_dirty |= 1u << p;
            }
        return true;
    }();
    (void)once;
}

// PS2_PAD_LOG=1: every 600 frames, how the host's reads of the controller (the window thread's poll, once a pass of its
// loop) fell against the frames that took them: the frames with no read since the frame before (the game gets the same
// stick twice, then two reads' change at once), with one, with more; the newest read's age when the frame took it
std::atomic<std::uint64_t> g_pad_reads{0};
std::atomic<std::int64_t> g_pad_read_ns{0};
void pad_log() {
    static const bool on = std::getenv("PS2_PAD_LOG") != nullptr;
    if (!on) return;
    static std::uint64_t last_reads = 0, none = 0, one = 0, more = 0, frames = 0, run = 0, longest = 0;
    static double age_sum = 0, age_max = 0;
    static std::vector<double> ages;
    const std::uint64_t reads = g_pad_reads.load();
    const double age = static_cast<double>(std::chrono::steady_clock::now().time_since_epoch().count() - g_pad_read_ns.load()) / 1e6;
    const std::uint64_t got = reads - last_reads;
    last_reads = reads;
    (got == 0 ? none : got == 1 ? one : more)++;
    run = got == 0 ? run + 1 : 0, longest = std::max(longest, run);
    age_sum += age, age_max = std::max(age_max, age), ages.push_back(age);
    if (++frames == 600) {
        std::sort(ages.begin(), ages.end());
        std::fprintf(stderr, "[pad] frames %llu-%llu: no read of the controller before %llu of 600 frames (longest run %llu), one before %llu, more before %llu; the newest read's age avg %.1f ms, middle %.1f, 1 %% worst %.1f, worst %.1f\n",
                     static_cast<unsigned long long>(g_frames - 599), static_cast<unsigned long long>(g_frames), static_cast<unsigned long long>(none),
                     static_cast<unsigned long long>(longest), static_cast<unsigned long long>(one), static_cast<unsigned long long>(more), age_sum / 600, ages[300], ages[593], age_max);
        none = one = more = frames = run = longest = 0, age_sum = age_max = 0, ages.clear();
    }
}

void latch_pads() {
    const live::Scope live_scope(live::kLatchPads);  // PS2_LIVE_LOG
    if (g_options.before_pads && !replay_active()) g_options.before_pads();
    pad_log();
    PadSample pads[2], mine[4];
    unsigned apply;
    {
        std::lock_guard<std::mutex> hold(g_pad_lock);
        pad_init();
        pads[0] = g_pad_in[0];
        pads[1] = g_pad_in[1];
        for (int j = 0; j < 4; ++j) mine[j] = g_pad_in[(lan::local_pad() + j) % kHostPads];  // (this machine's players: its host pads from the session's one on)
        for (int p = 2; p < kHostPads; ++p) g_extra_latched[p - 2] = g_pad_in[p];  // (H109; not recorded yet: replays hold ports 1 / 2)
        apply = g_pad_dirty;
        g_pad_dirty = 0;
    }
    if (lan::on() && !replay_active()) lan::pads_hook(pads, mine, apply);  // (before the recording: a session's run replays as any other)
    quick::pads_hook(pads, apply);
    for (int p = 0; p < 2; ++p) {
        if (!(apply & (1u << p))) continue;
        input_lag::latched(p, pads[p].buttons, g_frames, replay_active());  // PS2_INPUT_LAG
        iop::sio2::set_buttons(p, pads[p].buttons);
        for (int a = 0; a < 4; ++a) iop::sio2::set_axis(p, a, pads[p].axes[a]);
        iop::sio2::set_pressure(p, 8, pads[p].l2);
        iop::sio2::set_pressure(p, 9, pads[p].r2);
        iop::sio2::set_connected(p, pads[p].connected);
    }
    sif::commit_pad_writes();  // the pad lock: what PADMAN wrote since the last vblank reaches the game now (sif.cpp)
    if (fit::on()) {  // (PS2_FIT_DIR) what the game's two ports hold now, and the pads the game port reads itself
        static PadSample held[2];
        for (int p = 0; p < 2; ++p)
            if (apply & (1u << p)) held[p] = pads[p];
        std::uint8_t bytes[9 * kHostPads];
        for (int p = 0; p < kHostPads; ++p) {
            const PadSample &s = p < 2 ? held[p] : g_extra_latched[p - 2];
            std::uint8_t *b = bytes + 9 * p;
            b[0] = static_cast<std::uint8_t>(s.buttons), b[1] = static_cast<std::uint8_t>(s.buttons >> 8), std::memcpy(b + 2, s.axes, 4);
            b[6] = s.l2, b[7] = s.r2, b[8] = s.connected ? 1 : 0;
        }
        fit::field(g_frames, now(), bytes, sizeof bytes);
    }
}

void time_frames() {
    static const char *spec = std::getenv("PS2_TIME");
    if (!spec) return;
    static const std::uint64_t from = std::strtoull(spec, nullptr, 10);
    static const std::uint64_t count = std::strchr(spec, ',') ? std::strtoull(std::strchr(spec, ',') + 1, nullptr, 10) : 500;
    static std::chrono::steady_clock::time_point start;
    if (g_frames == from) {
        gs::flush_and_wait();
        start = std::chrono::steady_clock::now();
    } else if (g_frames == from + count) {
        gs::flush_and_wait();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        std::fprintf(stderr, "[time] frames %llu-%llu: %.2f ms per frame\n", static_cast<unsigned long long>(from), static_cast<unsigned long long>(from + count), ms / static_cast<double>(count));
    }
}

void apply_patches(bool boot) {
    for (const Patch &p : g_options.patches) {
        if (boot ? p.place == 1 : p.place == 0) continue;
        switch (p.bytes) {
        case 1: st8(p.address, static_cast<std::uint8_t>(p.value)); break;
        case 2: st16(p.address, static_cast<std::uint16_t>(p.value)); break;
        case 4: st32(p.address, static_cast<std::uint32_t>(p.value)); break;
        default: st64(p.address, p.value); break;
        }
    }
}

// PS2_TRACK=address,length (hex, bytes of main memory): at every frame print the words of that range that changed since the
// last frame ("[track] frame N addr value"), the first frame prints them all. For finding what a game keeps in a state variable.
void track_words() {
    static const char *spec = std::getenv("PS2_TRACK");
    static const bool small_only = std::getenv("PS2_TRACK_SMALL") != nullptr;  // only changes between two values below 256 (state numbers, flags)
    static std::uint32_t base = 0, len = 0;
    static std::vector<std::uint32_t> last;
    static bool first = true;
    if (!spec) return;
    if (first) {
        first = false;
        if (std::sscanf(spec, "%x,%x", &base, &len) != 2) len = 0;
        len &= ~3u;
        last.assign(len / 4, 0);
    }
    for (std::uint32_t i = 0; i < len / 4; ++i) {
        const std::uint32_t v = ld32(base + i * 4);
        if (v != last[i] || g_frames == 0) {
            if (small_only && (v >= 256 || last[i] >= 256)) { last[i] = v; continue; }
            std::fprintf(stderr, "[track] frame %llu %08X %08X\n", static_cast<unsigned long long>(g_frames), base + i * 4, v);
            last[i] = v;
        }
    }
}

// PS2_IOP_LOAD=1: every 100 frames, the real time per frame the emulation thread spent on the IOP side (see load_stats.hpp)
void report_load() {
    if (!cost::g_on || g_frames % 100 != 0) return;
    static std::uint64_t last_ns[cost::kParts] = {}, last_count[cost::kParts] = {}, last_cycles = 0, last_bytes = 0, last_frame = 0;
    const double frames = static_cast<double>(g_frames - last_frame);
    if (frames <= 0) return;
    auto ms = [&](int p) { return static_cast<double>(cost::g_ns[p] - last_ns[p]) / 1e6 / frames; };
    auto calls = [&](int p) { return static_cast<double>(cost::g_count[p] - last_count[p]) / frames; };
    std::fprintf(stderr,
                 "[load] frames %llu-%llu, ms per frame: sync_iop %.2f (%.0f calls) = iop run %.2f [interpreter %.2f for %.0f k cycles, jobs %.2f of which sound chip %.2f (%.0f ticks)] + sif pump %.2f; disc %.3f (%.2f reads, %.1f KB)\n",
                 static_cast<unsigned long long>(last_frame), static_cast<unsigned long long>(g_frames), ms(cost::kSync), calls(cost::kSync), ms(cost::kIopRun), ms(cost::kIopExec),
                 static_cast<double>(cost::g_exec_cycles - last_cycles) / 1000.0 / frames, ms(cost::kIopJobs), ms(cost::kSpuTick), calls(cost::kSpuTick), ms(cost::kSifPump), ms(cost::kDisc),
                 calls(cost::kDisc), static_cast<double>(cost::g_disc_bytes - last_bytes) / 1024.0 / frames);
    for (int p = 0; p < cost::kParts; ++p) {
        last_ns[p] = cost::g_ns[p];
        last_count[p] = cost::g_count[p];
    }
    last_cycles = cost::g_exec_cycles;
    last_bytes = cost::g_disc_bytes;
    last_frame = g_frames;
}

// PS2_LATE_LOG=<ms>: each frame of the emulation thread (from the end of one vblank callback, where the window paces,
// to the start of the next) that took longer, split into the timed parts (load_stats.hpp) and the rest, with the
// thread's CPU time over the frame: a frame with much less CPU than wall time was held up (a lock, the system).
struct LateLog {
    double limit = 0;
    std::chrono::steady_clock::time_point mark{};
    double mark_cpu = 0;
    std::uint64_t ns[cost::kParts] = {};
    LateLog() {
        if (const char *v = std::getenv("PS2_LATE_LOG")) limit = std::atof(v);
    }
    void frame_ends() {
        if (limit <= 0) return;
        const auto now = std::chrono::steady_clock::now();
        const double cpu = hitch::thread_cpu_ms();
        if (mark != std::chrono::steady_clock::time_point{}) {
            const double wall = std::chrono::duration<double, std::milli>(now - mark).count();
            if (wall > limit) {
                double part[cost::kParts], timed = 0;  // (waits: see below)
                for (int p = 0; p < cost::kParts; ++p) part[p] = static_cast<double>(cost::g_ns[p] - ns[p]) / 1e6;
                // kIopRun holds kIopJobs and kIopExec, kSync holds kIopRun and kSifPump: count the outer ones
                timed = part[cost::kSync] + part[cost::kDisc] + part[cost::kGsPost] + part[cost::kNative] + part[cost::kSpuTick] + part[cost::kVuWait] +
                        part[cost::kDownloadWait] + part[cost::kPresentWait];
                std::fprintf(stderr, "[late] frame %llu: %.1f ms (thread CPU %.1f): IOP %.1f (exec %.1f, jobs %.1f, SIF %.1f), sound %.1f, disc %.1f, "
                             "GS hand-off %.1f, native handlers %.1f; waits: VU thread %.1f, GS download %.1f, present %.1f; the rest (game code, DMA) %.1f\n",
                             static_cast<unsigned long long>(g_frames), wall, cpu - mark_cpu, part[cost::kSync], part[cost::kIopExec], part[cost::kIopJobs],
                             part[cost::kSifPump], part[cost::kSpuTick], part[cost::kDisc], part[cost::kGsPost], part[cost::kNative], part[cost::kVuWait],
                             part[cost::kDownloadWait], part[cost::kPresentWait], wall - timed);
            }
        }
        (void)now;
    }
    void frame_starts() {
        if (limit <= 0) return;
        mark = std::chrono::steady_clock::now();
        mark_cpu = hitch::thread_cpu_ms();
        std::copy(std::begin(cost::g_ns), std::end(cost::g_ns), ns);
    }
};
LateLog g_late;

// PS2_TICK_PROFILE=<ms> (NFS_TICK_PROFILE too; H35 / TRACK1_PLAN.md A8): what the emulation thread ran in each frame
// whose thread CPU time (same frame as PS2_LATE_LOG) went over <ms>. A timer (the monotonic clock, every
// PS2_TICK_PROFILE_US microseconds, 200 by default: the thread CPU clock only ticked once a millisecond here; samples
// while the thread waits show where it waits) records the host program counter and the guest's return address ($ra);
// at the end of a slow frame the
// samples are counted and printed: `[tick] frame F: cpu C ms, wall W ms, N samples` then one line per (host place, game
// function) with its count: host offset (into ps2run, for nm: scripts/tick_profile.py resolves it), and for the
// recompiled game code the game function being run (the jal target just before $ra, read from guest memory; 0 when
// $ra follows a jalr) and $ra itself; a place outside ps2run's code (a shared library: libc, the Vulkan driver, ...)
// prints as `lib <file>:<symbol>` instead. Native handlers' own times: PS2_HOOK_PROFILE (native.cpp), on with this.
// Diagnostic only: the signal interrupts the thread's own CPU time, never what the
// game computes. Linux / x86-64 only.
#if defined(__linux__) && defined(__x86_64__)
struct TickProfile {
    static constexpr int kMax = 16384;
    double limit = 0;
    bool armed = false, last_slow = false;
    double last_cpu = 0;
    timer_t timer{};
    std::chrono::steady_clock::time_point mark{};
    double mark_cpu = 0;
    static inline std::atomic<int> n{0};
    static inline std::uintptr_t pcs[kMax];
    static inline std::uint32_t ras[kMax];
    TickProfile() {
        const char *v = std::getenv("PS2_TICK_PROFILE");
        if (!v) v = std::getenv("NFS_TICK_PROFILE");
        if (v) limit = std::atof(v);
    }
    static void sample(int, siginfo_t *, void *context) {
        const int i = n.fetch_add(1, std::memory_order_relaxed);
        if (i >= kMax) return;
        pcs[i] = static_cast<std::uintptr_t>(static_cast<ucontext_t *>(context)->uc_mcontext.gregs[REG_RIP]);
        ras[i] = g_cpu.r[31].w[0];
    }
    void arm() {
        armed = true;
        struct sigaction sa{};
        sa.sa_sigaction = sample;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGPROF, &sa, nullptr);
        sigevent ev{};
        ev.sigev_notify = SIGEV_THREAD_ID;
        ev.sigev_signo = SIGPROF;
        ev._sigev_un._tid = static_cast<pid_t>(::syscall(SYS_gettid));
        if (timer_create(CLOCK_MONOTONIC, &ev, &timer) != 0) {
            std::fprintf(stderr, "[tick] PS2_TICK_PROFILE: no CPU timer for this thread\n");
            limit = 0;
            return;
        }
        long us = 200;
        if (const char *v = std::getenv("PS2_TICK_PROFILE_US")) us = std::clamp(std::atol(v), 20L, 10000L);
        itimerspec its{};
        its.it_interval.tv_nsec = its.it_value.tv_nsec = us * 1000;
        timer_settime(timer, 0, &its, nullptr);
        std::fprintf(stderr, "[tick] PS2_TICK_PROFILE=%.1f: frames over %.1f ms of thread CPU are profiled (a sample every %ld us)\n", limit, limit, us);
    }
    // the game function a sample was in: the target of the jal just before $ra (guest code is in RAM)
    static std::uint32_t callee(std::uint32_t ra) {
        if (ra < 8 || (ra & 3) || ra >= ram_size()) return 0;
        std::uint32_t op;
        std::memcpy(&op, g_ram + ra - 8, 4);
        if ((op >> 26) != 3) return 0;  // jal
        return ((ra - 4) & 0xF0000000u) | ((op & 0x03FFFFFFu) << 2);
    }
    void frame_ends() {
        last_slow = false;
        if (limit <= 0 || !armed) return;
        const double cpu = hitch::thread_cpu_ms() - mark_cpu;
        last_cpu = cpu;
        const int count = std::min(n.load(), kMax);
        if (cpu <= limit || mark == std::chrono::steady_clock::time_point{}) return;
        last_slow = true;
        const double wall = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mark).count();
        std::map<std::pair<std::uintptr_t, std::uint32_t>, std::pair<int, std::uint32_t>> places;  // (host fn place, callee) -> (count, an ra)
        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(&__executable_start);
        for (int i = 0; i < count; ++i) {
            const std::uintptr_t off = pcs[i] - base;
            auto &e = places[{off, callee(ras[i])}];
            ++e.first, e.second = ras[i];
        }
        std::fprintf(stderr, "[tick] frame %llu: cpu %.1f ms, wall %.1f ms, %d samples\n", static_cast<unsigned long long>(g_frames), cpu, wall, count);
        const std::uintptr_t end = reinterpret_cast<std::uintptr_t>(&etext) - base;
        std::map<std::string, int> libs;  // places outside ps2run's code, by library and symbol
        for (const auto &[key, v] : places) {
            if (key.first < end) {
                std::fprintf(stderr, "[tick]   %d host+%zx fn %08X ra %08X\n", v.first, static_cast<std::size_t>(key.first), key.second, v.second);
                continue;
            }
            Dl_info info{};
            std::string where = "?";
            if (dladdr(reinterpret_cast<void *>(key.first + base), &info) && info.dli_fname) {
                const char *file = std::strrchr(info.dli_fname, '/');
                where = std::string(file ? file + 1 : info.dli_fname) + ":" + (info.dli_sname ? info.dli_sname : "?");
            }
            libs[where] += v.first;
        }
        for (const auto &[where, count_here] : libs) std::fprintf(stderr, "[tick]   %d lib %s\n", count_here, where.c_str());
    }
    void frame_starts() {
        if (limit <= 0) return;
        if (!armed) arm();
        n.store(0);
        mark = std::chrono::steady_clock::now();
        mark_cpu = hitch::thread_cpu_ms();
    }
};
#else
struct TickProfile {
    bool last_slow = false;
    double last_cpu = 0;
    void frame_ends() {}
    void frame_starts() {}
};
#endif
TickProfile g_tick_profile;

// PS2_GAME_CPU_LOG=<file> (H37, the benchmark): one line per frame of the emulation thread (the same frame as
// PS2_LATE_LOG: from the end of one vblank callback to the start of the next, so the window's pacing is left out):
// emulated frame, the thread's own CPU ms over it, wall ms; (H125 step 0) the CPU it ended on and how often it was preempted
// in it (involuntary context switches)
struct GameCpuLog {
    std::FILE *file = nullptr;
    double mark_cpu = 0;
    long mark_preempted = 0;
    std::chrono::steady_clock::time_point mark{};
    GameCpuLog() {
        if (const char *p = std::getenv("PS2_GAME_CPU_LOG"); p && *p) {
            file = std::fopen(p, "w");
            if (file) setvbuf(file, nullptr, _IOLBF, 0), std::fprintf(file, "frame cpu_ms wall_ms cpu_id preempted end_s\n");
        }
    }
    void frame_ends() {
        if (!file || mark == std::chrono::steady_clock::time_point{}) return;
        // (end_s, 2026-12-14: the frame's end on the steady clock - perf's -k CLOCK_MONOTONIC - so a profile's samples can be
        // put in their frames)
        const auto now = std::chrono::steady_clock::now();
        std::fprintf(file, "%llu %.3f %.3f %d %ld %.6f\n", static_cast<unsigned long long>(g_frames), hitch::thread_cpu_ms() - mark_cpu,
                     std::chrono::duration<double, std::milli>(now - mark).count(), hitch::thread_cpu_id(),
                     hitch::thread_preemptions() - mark_preempted, std::chrono::duration<double>(now.time_since_epoch()).count());
    }
    void frame_starts() {
        if (!file) return;
        mark = std::chrono::steady_clock::now();
        mark_cpu = hitch::thread_cpu_ms();
        mark_preempted = hitch::thread_preemptions();
    }
};
GameCpuLog g_game_cpu;

void vblank() {
    ++g_frames;
    report_load();
    time_frames();
    apply_presses();
    latch_pads();
    quick::frame_check();
    apply_patches(false);
    track_words();
    {
        const cost::Timer timed(cost::kLive);  // the stutter log
        ee::live::frame_tick();   // code windows that settled are translated in the background, finished libraries come in here (docs/gvz.md)
    }
    cost::calibrate();
    hook_frame_close();
    g_late.frame_ends();
    g_tick_profile.frame_ends();
    g_game_cpu.frame_ends();
    stutter::frame_ends();  // the stutter log (H68): a late frame's block in states/hitches.log
    hook_profile_frame(g_frames, g_tick_profile.last_slow, g_tick_profile.last_cpu);  // PS2_HOOK_PROFILE (native.cpp)
    if (g_options.on_vblank) {
        const cost::Timer timed(cost::kHostVblank);  // the stutter log: the window's present hand-off and pacing
        g_options.on_vblank();
    }
    g_late.frame_starts();
    g_tick_profile.frame_starts();
    g_game_cpu.frame_starts();
    iop::sio2::flush_cards();
    if (g_options.trace_iop_modules && g_frames % 25 == 0) std::fprintf(stderr, "[frame] %llu prims %llu\n", static_cast<unsigned long long>(g_frames), static_cast<unsigned long long>(gs::primitives_drawn()));
    if (!g_options.frames_dir.empty() && g_options.frame_every && g_frames % g_options.frame_every == 0) dump_frame();
    hw::vblank_start();
    iop::vblank(true);
    schedule(hw::kEventVblankEnd + 100, now() + hblank_cycles() * 22u, [] { iop::vblank(false); });
    kernel::on_vblank_start();
    if (g_options.max_frames && g_frames >= g_options.max_frames) hook_profile_end(g_frames), halt("frame limit reached");
    if (g_options.save_state_frame && g_frames == g_options.save_state_frame) g_state_request = g_file_state_request = true;
    // PS2_QUICK_SAVE_AT=<frame>: a quick save (as F5 / R1: the state, its card copy and the recording from it) at that frame,
    // to test that a quick save's replay goes as the run that saved it (H20b)
    static const std::uint64_t quick_save_at = [] { const char *v = std::getenv("PS2_QUICK_SAVE_AT"); return v ? std::strtoull(v, nullptr, 10) : 0ull; }();
    if (quick_save_at && g_frames == quick_save_at) quick_request(QuickKey::save);
    if (quick::vblank_tick()) g_state_request = true;  // F5, F8 or F9 was pressed: served at the same safe point
    schedule(hw::kEventVblank, now() + frame_cycles(), vblank);
}

void idle(Cpu &c) {
    std::uint64_t next = next_event_time();
    if (next == UINT64_MAX && iop::idle()) {
        halt("deadlock: every thread waits and no event is pending");
        return;
    }
    next = std::min(next, now() + kEeClock / 2000);
    g_base = std::max(now(), next);
    g_given = 0;
    g_given_rest = 0;
    c.budget = 0;
    run_due_events();
}

}

void save_context(const Cpu &c, ThreadContext &t) {
    std::memcpy(t.r, c.r, sizeof t.r);
    t.hi = c.hi;
    t.lo = c.lo;
    t.sa = c.sa;
    t.pc = c.pc & ~kUnwind;
    std::memcpy(t.f, c.f, sizeof t.f);
    t.facc = c.facc;
    t.fcr31 = c.fcr31;
}

void load_context(Cpu &c, const ThreadContext &t) {
    std::memcpy(c.r, t.r, sizeof t.r);
    c.hi = t.hi;
    c.lo = t.lo;
    c.sa = t.sa;
    c.pc = t.pc;
    std::memcpy(c.f, t.f, sizeof t.f);
    c.facc = t.facc;
    c.fcr31 = t.fcr31;
}

std::uint64_t now() {
    if (g_ee_speed == 1) return g_base + static_cast<std::uint64_t>(g_given - g_cpu.budget);
    return g_base + static_cast<std::uint64_t>((g_given - g_cpu.budget + g_given_rest) / g_ee_speed);
}

std::uint64_t rtc_seconds() {
    if (g_options.rtc_epoch) return g_options.rtc_epoch + now() / kEeClock;
    return static_cast<std::uint64_t>(std::time(nullptr));
}

std::uint64_t hblank_cycles() { return kEeClock / (g_options.pal ? 50u : 60u) * 2u / (g_options.pal ? 625u : 525u); }

void set_budget(Cpu &c, std::int64_t cycles) {
    if (g_ee_speed == 1) {
        g_base = now();
        g_given = cycles;
        c.budget = static_cast<std::int32_t>(cycles);
        return;
    }
    const std::int64_t used = g_given - c.budget + g_given_rest;
    g_base += static_cast<std::uint64_t>(used / g_ee_speed);
    g_given_rest = used % g_ee_speed;
    g_given = cycles * g_ee_speed;
    c.budget = static_cast<std::int32_t>(g_given);
}

void schedule(int event, std::uint64_t at, std::function<void()> action) {
    g_events.erase(std::remove_if(g_events.begin(), g_events.end(), [&](const Event &e) { return e.id == event; }), g_events.end());
    g_events.push_back({event, at, std::move(action)});
}

std::uint64_t scheduled_at(int event) {
    for (const Event &e : g_events)
        if (e.id == event) return e.at;
    return UINT64_MAX;
}

#ifdef PS2_FPMODE
namespace fpmode {
thread_local bool t_in_guest = false;
bool g_check = [] { const char *v = std::getenv("PS2_FPMODE_CHECK"); return v && *v == '1'; }();
void wrong(const char *where, unsigned have, unsigned want) {
    static std::atomic<int> said{0};
    if (said.fetch_add(1) < 20) std::fprintf(stderr, "[fpmode] WRONG MODE at %s: MXCSR %04X, expected %04X\n", where, have, want);
}
}  // namespace fpmode
#endif

bool preempt(Cpu &c) {
    PS2_FPMODE_HOST("preempt");
    run_due_events();
    refill(c);
    const bool unwind = g_halted || g_state_request || g_state_operation.load(std::memory_order_relaxed) || kernel::must_unwind();
    if (unwind && unwinding_held()) {  // inside a native handler's guest call (native.hpp NoUnwind): later
        note_unwind_held();
        return false;
    }
    return unwind;
}

void halt(const std::string &reason) {
    if (!g_halted) std::fprintf(stderr, "[ee] halted: %s\n", reason.c_str());
    g_halted = true;
    g_halt_reason = reason;
}

bool halted() { return g_halted; }
const std::string &halt_reason() { return g_halt_reason; }

bool request_state_operation(bool loading, const char *path, void (*complete)(bool, bool)) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (g_state_operation.load(std::memory_order_acquire)) return false;
    g_state_path = path;
    g_state_complete = complete;
    g_state_operation.store(loading ? 2 : 1, std::memory_order_release);
    return true;
}

void set_video_options(std::uint32_t options) { g_video_options.store(options, std::memory_order_relaxed); }
std::uint32_t video_options() { return g_video_options.load(std::memory_order_relaxed); }
void set_compare_look(std::uint32_t look) { g_compare_look.store(look & 3u, std::memory_order_relaxed); }
std::uint32_t compare_look() { return g_compare_look.load(std::memory_order_relaxed); }

namespace {

constexpr char kStateMagic[8] = {'P', 'S', '2', 'S', 'T', 'A', 'T', 'E'};
constexpr std::uint32_t kStateVersion = 7;

std::function<void()> event_action(int id, std::uint64_t at) {
    if (id == hw::kEventVblank) return vblank;
    if (id == hw::kEventVblankEnd + 100) return [] { iop::vblank(false); };
    if (id >= hw::kEventCount) return kernel::alarm_action(id - hw::kEventCount);
    return hw::event_action(id, at);
}

std::atomic<std::uint32_t> g_vu_fence{0};

void sync_vu_thread() {
    if (!gs::queue::vu_active()) return;
    const std::uint32_t seen = g_vu_fence.load();
    gs::queue::vu().post(gs::queue::kVuFence, 0, 0, nullptr, 0);
    const cost::Timer timed(cost::kVuWait);
    while (g_vu_fence.load() == seen) gs::queue::wait(g_vu_fence, seen);
}

std::vector<void (*)(bool)> &state_hooks() {
    static std::vector<void (*)(bool)> hooks;  // ps2::on_state (filled by static initialisers of ports)
    return hooks;
}

void machine_state(state::Stream &s) {
    char magic[8];
    std::memcpy(magic, kStateMagic, sizeof magic);
    s.bytes(magic, sizeof magic);
    std::uint32_t version = kStateVersion;
    s.pod(version);
    if (std::memcmp(magic, kStateMagic, sizeof magic) != 0) throw std::runtime_error("not a state file");
    // Our version 4 differs from upstream's 4 (Cpu and thread layouts); 5 adds upstream's waiting HLE RPC replies; 6 adds the disc stream
    // of the IOP (sceCdSt*, where it is and whether it runs), so a state saved while a film or a music stream plays goes on streaming;
    // 7 adds the SIF RPC endpoints kept per server (guest servers, their order) and the IOP-to-EE request packet ring (SIF RPC rework, PR #27).
    if (version != kStateVersion && !(s.loading() && (version >= 4 && version <= 6))) throw std::runtime_error("state file from another version");
    s.set_version(version);
    // the pad lock (sif.cpp): states are served just after a vblank, when nothing is held; should a save come between a
    // write of the pad driver and its vblank, the write lands first (the state cannot hold it), and a load drops any
    if (s.saving() && sif::pad_writes_held()) {
        std::fprintf(stderr, "[pads] a state is saved while a pad write waits for its vblank: written now\n");
        sif::commit_pad_writes();
    }
    if (s.loading()) sif::drop_pad_writes();
    s.tag("ee");
    s.pod(g_cpu);
    s.bytes(g_ram, ram_size());  // (32 MB in Original: the states as before)
    s.bytes(g_spr, kScratchpadSize);
    s.pod(g_base);
    s.pod(g_given);
    s.pod(g_frames);
    s.pod(g_iop_synced);
    const bool forced_rate = g_options.rate_forced, forced_pal = g_options.pal;
    s.pod(g_options.pal);
    if (forced_rate) g_options.pal = forced_pal;  // --pal / --ntsc win over the state (a 50 Hz disc can be run at 60 Hz to see what a 60 Hz one asks)
    s.vec(g_events, [&s](Event &e) {
        s.pod(e.id);
        s.pod(e.at);
        if (s.loading()) e.action = event_action(e.id, e.at);
    });
    kernel::state(s);
    hw::state(s);
    dmac::state(s);
    sync_vu_thread();
    vif::state(s);
    vu::state(s);
    ipu::state(s);
    gs::state(s);
    gif::state(s);
    iop::state(s);
    sif::state(s);
    s.tag("end");
    // every way a state is written or read (save_state / load_state, the quick keys, F9's report) runs the ports' hooks,
    // so the program that goes on after a save does as one that loads it (H20b)
    for (const auto hook : state_hooks()) hook(s.loading());
}

}

void on_state(void (*hook)(bool loading)) { state_hooks().push_back(hook); }

bool save_state(const std::string &path) {
    try {
        state::Writer w;
        machine_state(w);
        std::ofstream out(os::path(path), std::ios::binary);
        out.write(reinterpret_cast<const char *>(w.out.data()), static_cast<std::streamsize>(w.out.size()));
        if (!out) throw std::runtime_error("cannot write " + path);
        std::fprintf(stderr, "[state] saved frame %llu to %s (%zu KB)\n", static_cast<unsigned long long>(g_frames), path.c_str(), w.out.size() >> 10);
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[state] cannot save: %s\n", e.what());
        return false;
    }
}

bool load_state(const std::uint8_t *data, std::size_t size) {
    try {
        state::Reader r(data, size);
        machine_state(r);
        g_resumed = true;
        std::fprintf(stderr, "[state] loaded frame %llu\n", static_cast<unsigned long long>(g_frames));
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[state] cannot load: %s\n", e.what());
        return false;
    }
}

bool load_state(const std::string &path) {
    std::ifstream in(os::path(path), std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "[state] cannot open %s\n", path.c_str());
        return false;
    }
    const std::vector<std::uint8_t> data{std::istreambuf_iterator<char>(in), {}};
    if (!load_state(data.data(), data.size())) return false;
    quick::card_note(os::path(path));  // a state made by a quick key has a copy of its memory card beside it; says so if the card differs
    return true;
}

#ifndef __EMSCRIPTEN__
#include "quick_keys.inc"
#include "stutter.inc"
#include "lan_play.inc"
#include "net_stream.inc"
#else
namespace lan {
bool on() { return false; }
int local_pad() { return 0; }
int player() { return -1; }
int players() { return 0; }
bool lost(int) { return false; }
void gameplay(std::uint64_t) {}
bool paused(int) { return false; }
void racing(bool) {}
void tap_start() {}
void pads_hook(PadSample (&)[2], const PadSample &, unsigned &) {}
}
namespace quick {
void pads_hook(PadSample (&)[2], unsigned &) {}
void frame_check() {}
bool vblank_tick() { return false; }
void service() {}
void finish() {}
void on_present(const gs::DisplayRegs &) {}
std::string card_note(const std::filesystem::path &) { return {}; }
}
bool replay_begin() { return false; }
bool replay_active() { return false; }
int replay_status() { return 0; }
void record_begin_run() {}
void quick_request(QuickKey, bool) {}
void screenshot_as(const std::string &, bool) {}
bool quick_notice(QuickNotice &) { return false; }
void quick_watchdog() {}
std::string quick_folder(const char *) { return {}; }
std::string quick_newest_state() { return {}; }
namespace stutter {
void frame_ends() {}
void run_ends() {}
}
void stutter_log_window() {}
#endif

std::uint64_t frame_count() { return g_frames; }

bool load_elf(const std::string &path, std::uint32_t &entry) {
    std::ifstream file(os::path(path), std::ios::binary);
    if (!file) return false;
    const std::vector<std::uint8_t> data{std::istreambuf_iterator<char>(file), {}};
    if (data.size() < 52 || std::memcmp(data.data(), "\x7f" "ELF", 4) != 0) return false;
    const auto u32 = [&](std::size_t o) { std::uint32_t v; std::memcpy(&v, data.data() + o, 4); return v; };
    const auto u16 = [&](std::size_t o) { std::uint16_t v; std::memcpy(&v, data.data() + o, 2); return v; };
    entry = u32(24);
    const std::uint32_t phoff = u32(28);
    // The zero fill of every segment comes first and the file contents after it, so a later segment's zero fill (Tekken 5's
    // overlay area is a 24 MiB segment with no file contents that lies over its own loader code) never wipes the contents of an
    // earlier one. Memory is zero at power-on, so this is what a loader that only copies the file contents gives.
    for (const bool copy : {false, true}) {
        for (std::uint32_t i = 0; i < u16(44); ++i) {
            const std::size_t ph = phoff + i * u16(42);
            if (u32(ph) != 1) continue;
            // (Ford Street Racing, H160) a segment in the scratchpad with no file contents: zero at power-on already
            if (u32(ph + 8) >> 28 == 7 && u32(ph + 16) == 0) continue;
            const std::uint32_t offset = u32(ph + 4), vaddr = physical(u32(ph + 8)), filesz = u32(ph + 16), memsz = u32(ph + 20);
            if (vaddr + memsz > ram_size() || offset + filesz > data.size()) return false;
            if (copy) {
                std::memcpy(g_ram + vaddr, data.data() + offset, filesz);
                watch_span(vaddr, filesz, "boot:load_exec");
            } else if (memsz > filesz) {
                std::memset(g_ram + vaddr + filesz, 0, memsz - filesz);
            }
        }
    }
    return true;
}

void sync_iop() {
    const cost::Timer whole(cost::kSync);
    const std::uint64_t t = now();
    if (t > g_iop_synced) {
        iop::run(t - g_iop_synced);
        g_iop_synced = t;
    }
    const cost::Timer pump_time(cost::kSifPump);
    sif::pump();
}

void request_iop_sync() {
    if (g_cpu.budget > 64) set_budget(g_cpu, 64);
}

void boot(std::uint32_t entry, const std::vector<std::string> &args) {
    init_watch();
    hw::reset();
    kernel::reset();
    if (!g_options.disc_path.empty() && !disc::open(g_options.disc_path))
        std::fprintf(stderr, "[ee] cannot open disc image %s\n", g_options.disc_path.c_str());
    iop::set_trace(g_options.trace_iop_modules, g_options.trace_iop_hle);
    iop::reset();
    std::vector<std::string> guest_args = args;
    std::size_t device = guest_args.empty() ? 0 : guest_args[0].find(':');
#ifdef _WIN32
    if (device == 1) device = std::string::npos;
#endif
    if (!guest_args.empty() && device == std::string::npos) {
        std::string name = guest_args[0].substr(guest_args[0].find_last_of("/\\") + 1);
        for (char &ch : name) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        guest_args[0] = "cdrom0:\\" + name + ";1";
    }
    std::uint32_t argv = 0x00000800u, payload = argv + 4u * static_cast<std::uint32_t>(guest_args.size() + 1);
    for (std::size_t i = 0; i < guest_args.size(); ++i) {
        store<std::uint32_t>(g_ram + argv + 4 * i, payload);
        std::memcpy(g_ram + payload, guest_args[i].c_str(), guest_args[i].size() + 1);
        payload += static_cast<std::uint32_t>(guest_args[i].size() + 1);
    }
    store<std::uint32_t>(g_ram + argv + 4 * guest_args.size(), 0);
    kernel::start_main_thread(entry, 0, static_cast<std::uint32_t>(guest_args.size()), argv);
    apply_patches(true);
    schedule(hw::kEventVblank, frame_cycles(), vblank);
}

// ---------------------------------------------------------------------------------------------------------------------
// Where the three threads run (Windows). The laptop has 2 fast cores (4 logical processors, 0 to 3) and 8 small ones; the
// switches below are for trying placements without a new build, and PS2_CORES=1 shows where each thread really ran.
//   PS2_QOS=1          the runner opts out of Windows' power throttling (EcoQoS) for the process and for each of its three threads
//   PS2_IDEAL=a,b,c    ideal logical processor of the emulation, vector-unit and window threads ('-' leaves one alone)
//   PS2_AFFINITY=a,b,c hex masks of the logical processors each of the same three threads may use ('-' leaves one alone)
//   PS2_PRIO=a,b,c     thread priority (-2 to 2) of the same three
//   PS2_CORES=1        every 3 s: on which logical processors each thread was, from samples taken once per frame or work item
#ifdef _WIN32
extern "C" {
void *__stdcall GetCurrentThread(void);
void *__stdcall GetCurrentProcess(void);
unsigned long __stdcall SetThreadIdealProcessor(void *, unsigned long);
unsigned long long __stdcall SetThreadAffinityMask(void *, unsigned long long);
int __stdcall SetThreadPriority(void *, int);
int __stdcall SetThreadInformation(void *, int, void *, unsigned long);
int __stdcall SetProcessInformation(void *, int, void *, unsigned long);
unsigned long __stdcall GetCurrentProcessorNumber(void);
}
#endif

namespace {

enum class Who { Emulation = 0, Vu = 1, Render = 2 };

struct CoreLog {
    std::atomic<std::uint32_t> seen[3][64];
    std::uint64_t last_print = 0;
};
CoreLog g_core_log;

#ifdef _WIN32
std::string tune_item(const char *name, int index) {
    std::string text = os::env(name);
    for (int i = 0; i < index && !text.empty(); ++i) {
        const auto comma = text.find(',');
        text = comma == std::string::npos ? std::string() : text.substr(comma + 1);
    }
    const auto comma = text.find(',');
    return comma == std::string::npos ? text : text.substr(0, comma);
}
#endif

#ifdef _WIN32
// (Windows) PS2_PIN_GAME=<cpu>, as on Linux below: the emulation thread alone on that logical processor, the others kept off it and
// its sibling (taken as cpu ^ 1). And no power throttling for the process: its threads ask for the full clock
DWORD g_game_tid = 0;
DWORD_PTR g_others = 0;
void pin_others() {
    if (!g_others) return;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 e{};
    e.dwSize = sizeof e;
    const DWORD process = GetCurrentProcessId();
    for (BOOL more = Thread32First(snap, &e); more; more = Thread32Next(snap, &e)) {
        if (e.th32OwnerProcessID != process || e.th32ThreadID == g_game_tid) continue;
        if (const HANDLE t = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, e.th32ThreadID)) SetThreadAffinityMask(t, g_others), CloseHandle(t);
    }
    CloseHandle(snap);
}
void pin_game() {
    PROCESS_POWER_THROTTLING_STATE full{};
    full.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    full.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &full, sizeof full);
    // (2026-12-24, the lead: "pins on") by default on a PC of 8 logical processors or more: CPU 7 (the 16-car stress test: the
    // frames over budget 32 % -> 17.6 %, the game thread's 1 % low 27 -> 18 ms); PS2_PIN_GAME=off: none
    std::string v = os::env("PS2_PIN_GAME");
    if (v == "off" || v == "-1") return;
    if (v.empty()) {
        if (GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) < 8) return;
        v = "7";
    }
    const int cpu = std::atoi(v.c_str());
    DWORD_PTR ours = 0, all = 0;
    if (cpu < 0 || cpu > 63 || !GetProcessAffinityMask(GetCurrentProcess(), &ours, &all) || !(ours >> cpu & 1)) return;
    const DWORD_PTR others = ours & ~((DWORD_PTR{1} << cpu) | (DWORD_PTR{1} << (cpu ^ 1)));
    if (!others || !SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << cpu)) return;
    g_game_tid = GetCurrentThreadId(), g_others = others;
    pin_others();
    std::fprintf(stderr, "[cores] PS2_PIN_GAME: the emulation thread on CPU %d alone (its sibling %d left empty)\n", cpu, cpu ^ 1);
}
#endif

#ifdef __linux__
// (Linux) PS2_PIN_GAME=<cpu>: the emulation thread alone on that logical processor, every other thread of the process kept
// off it and its SMT sibling (a whole core to the game: with ray tracing the render / recording threads work harder, and a
// busy sibling slowed the game thread ~1 ms a frame in the 16-car fly-by). Threads made later are moved off again every
// 600 frames (pin_others). Off unless set
// PS2_PIN_RENDER=<cpu> (with PS2_PIN_GAME; 2026-12-14): the render thread (the process's first thread) alone on that
// processor too, its sibling left empty as well. Why: this machine's governor (schedutil) leaves idle processors at
// 0.85 - 1.4 GHz of 3.2, and the render thread moved between 14 of them - a picture begun on a slow one took twice the
// CPU time (the render thread's worst 1 %: its own work 18 - 22 ms for 10 on average)
int g_pin_cpu = -1;
pid_t g_game_tid = 0, g_render_tid = 0;
cpu_set_t g_others, g_render_set;
void pin_others() {
    if (g_pin_cpu < 0) return;
    if (DIR *d = opendir("/proc/self/task")) {
        while (const dirent *e = readdir(d)) {
            const pid_t tid = static_cast<pid_t>(std::atoi(e->d_name));
            if (tid > 0 && tid == g_render_tid) sched_setaffinity(tid, sizeof g_render_set, &g_render_set);
            else if (tid > 0 && tid != g_game_tid) sched_setaffinity(tid, sizeof g_others, &g_others);
        }
        closedir(d);
    }
}
void pin_game() {
    // (2026-12-24, the lead: "pins on") by default on a PC of 8 logical processors or more: the game thread on CPU 7, the render
    // thread on CPU 5 (the 16-car stress test, 4K 21:9 RT: the frames over budget 32 % -> 17.6 %, the game thread's 1 % low
    // 27 -> 18 ms - the governor's idle processors at 1.0 - 1.5 GHz); PS2_PIN_GAME=off: none
    std::string v = os::env("PS2_PIN_GAME"), render = os::env("PS2_PIN_RENDER");
    const int count = static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN));
    if (v == "off" || v == "-1") return;
    if (v.empty()) {
        if (count < 8) return;
        v = "7";
        if (render.empty()) render = "5";
    }
    const int cpu = std::atoi(v.c_str());
    if (cpu < 0 || cpu >= count) return;
    int sibling = cpu ^ 1;  // (this machine's pairs: 0-1, 2-3, ...: /sys/devices/system/cpu/cpuN/topology/thread_siblings_list)
    if (std::FILE *f = std::fopen(("/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/topology/thread_siblings_list").c_str(), "r")) {
        int a = -1, b = -1;
        if (std::fscanf(f, "%d%*[-,]%d", &a, &b) == 2) sibling = a == cpu ? b : a;
        std::fclose(f);
    }
    CPU_ZERO(&g_others);
    for (int c = 0; c < count && c < CPU_SETSIZE; ++c)
        if (c != cpu && c != sibling) CPU_SET(c, &g_others);
    if (const std::string r = render; !r.empty()) {
        const int rc = std::atoi(r.c_str());
        if (rc >= 0 && rc < count && rc != cpu && rc != sibling) {
            int rs = rc ^ 1;
            if (std::FILE *f = std::fopen(("/sys/devices/system/cpu/cpu" + std::to_string(rc) + "/topology/thread_siblings_list").c_str(), "r")) {
                int a = -1, b = -1;
                if (std::fscanf(f, "%d%*[-,]%d", &a, &b) == 2) rs = a == rc ? b : a;
                std::fclose(f);
            }
            CPU_CLR(rc, &g_others);
            if (rs >= 0 && rs < CPU_SETSIZE) CPU_CLR(rs, &g_others);
            CPU_ZERO(&g_render_set);
            CPU_SET(rc, &g_render_set);
            g_render_tid = getpid();
            std::fprintf(stderr, "[cores] PS2_PIN_RENDER: the render thread on CPU %d alone (its sibling %d left empty)\n", rc, rs);
        }
    }
    cpu_set_t mine;
    CPU_ZERO(&mine);
    CPU_SET(cpu, &mine);
    g_game_tid = static_cast<pid_t>(::syscall(SYS_gettid));  // (::: the runtime has a syscall of its own, the PS2 one)
    sched_setaffinity(0, sizeof mine, &mine);
    g_pin_cpu = cpu;
    pin_others();
    std::fprintf(stderr, "[cores] PS2_PIN_GAME: the emulation thread on CPU %d alone (its sibling %d left empty)\n", cpu, sibling);
}
#endif

#ifdef __linux__
// (2026-12-14) Every thread of the game asks for its processor's full clock while it runs: sched_setattr's utilisation
// clamp (uclamp.min 1024; no privilege needed). This machine's governor (schedutil, ps5-cpufreq) follows a thread's
// load, and a thread that works 10 - 13 ms of each 16.7 looks 60 - 80 % busy to it: the 16-car night race's game thread
// ran at 3.00 GHz of 3.2 on average and the render thread at 2.47. PS2_FULL_CLOCK=0: off. Again every 600 frames for
// the threads made since (full_clock from core_sample).
void full_clock() {
    static const bool on = os::env("PS2_FULL_CLOCK") != "0";
    if (!on) return;
    struct {
        std::uint32_t size, policy;
        std::uint64_t flags;
        std::int32_t nice;
        std::uint32_t priority;
        std::uint64_t runtime, deadline, period;
        std::uint32_t util_min, util_max;
    } attr{};
    attr.size = sizeof attr;
    attr.flags = 0x08u | 0x10u | 0x20u;  // SCHED_FLAG_KEEP_POLICY | KEEP_PARAMS | UTIL_CLAMP_MIN
    attr.util_min = 1024;
    int set = 0, failed = 0;
    if (DIR *d = opendir("/proc/self/task")) {
        while (const dirent *e = readdir(d)) {
            const pid_t tid = static_cast<pid_t>(std::atoi(e->d_name));
            if (tid <= 0) continue;
            if (::syscall(SYS_sched_setattr, tid, &attr, 0) == 0) ++set;
            else ++failed;
        }
        closedir(d);
    }
    static bool told = false;
    if (!told) {
        told = true;
        std::fprintf(stderr, "[cores] full clock asked for %d threads (uclamp.min 1024; PS2_FULL_CLOCK=0: off)%s\n", set, failed ? ": refused for some" : "");
    }
}
#endif

#ifdef __linux__
// (2026-12-14) Huge pages for the guest's memory and the program's own code. The system gives 2 MB pages only where a
// program asks (transparent_hugepage: madvise) and nothing here asked: the guest's RAM (128 MB in Modern mode) and the
// ~100 MB of generated code sat on 4 KB pages, 57,000 of them for a 512-entry translation cache. Asked for here, once,
// from the emulation thread at its start (the RAM is loaded by then: MADV_COLLAPSE puts what is there on huge pages
// at once; where the kernel cannot - no file-backed huge pages - the call fails and nothing changes).
// **OFF unless PS2_HUGE_PAGES=1 (=ram / =code: one of the two) - measured at nothing**: the RAM does come on huge
// pages (AnonHugePages 129 MB; the code does not: this kernel has no file-backed ones, MADV_COLLAPSE says EINVAL) and
// the 16-car night race's game thread is 9.9 - 10.0 ms / 0.1 % low 16.2 - 16.8 with it, 10.0 - 10.1 / 16.5 - 16.9 without:
// inside the runs' spread. Left off: a huge page made at a fault can stall on compaction when memory is short.
void huge_pages() {
    const std::string v = os::env("PS2_HUGE_PAGES");
    if (v.empty() || v == "0") return;
    constexpr std::uintptr_t kHuge = 2u << 20;
    const auto ask = [&](const void *from, const void *to, const char *what) {
        const std::uintptr_t lo = (reinterpret_cast<std::uintptr_t>(from) + kHuge - 1) & ~(kHuge - 1), hi = reinterpret_cast<std::uintptr_t>(to) & ~(kHuge - 1);
        if (hi <= lo) return;
        const int advised = madvise(reinterpret_cast<void *>(lo), hi - lo, 14 /* MADV_HUGEPAGE */);
        const int collapsed = madvise(reinterpret_cast<void *>(lo), hi - lo, 25 /* MADV_COLLAPSE */);
        const int why = errno;
        std::fprintf(stderr, "[mem] huge pages for %s (%zu MB): %s, %s%s\n", what, static_cast<std::size_t>((hi - lo) >> 20),
                     advised == 0 ? "asked" : "refused", collapsed == 0 ? "in place now" : "not collapsed at once: ", collapsed == 0 ? "" : std::strerror(why));
    };
    if (v != "code") ask(g_ram, g_ram + ram_size(), "the guest's RAM");
    if (v != "ram") {
        ask(&::__executable_start, &::etext, "the program's code");
    }
}
#endif

#ifdef PS2_PLATFORM_PS5
extern "C" void ps5_thread_tune(int who);  // host/ps5.cpp: the IEEE float mode and the thread's processor on the console
#endif
void thread_tune(Who who) {
#ifdef PS2_PLATFORM_PS5
    ps5_thread_tune(static_cast<int>(who));
#endif
#if defined(__linux__) || defined(_WIN32)
    if (who == Who::Emulation) pin_game();
#endif
#ifdef __linux__
    if (who == Who::Emulation) full_clock();
    if (who == Who::Emulation) huge_pages();
#endif
#ifdef __linux__
    // the threads by name in /proc (H125 step 0: telemetry.py's per-thread run / wait / migration / cache counters find them).
    // Never the main thread (the window run renders on it): its name is the process's, which pgrep -x ps2run looks for
    static const char *const kThreadNames[3] = {"game", "vu", "render"};
    if (::gettid() != ::getpid()) pthread_setname_np(pthread_self(), kThreadNames[static_cast<int>(who)]);
#endif
#ifdef __APPLE__  // the fast cores at their full clock: macOS chooses by what a thread says it is for
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    if (who != Who::Render) pthread_setname_np(who == Who::Emulation ? "game" : "vu");
    // the game's clock is this thread's sleep: macOS woke it about 10 ms late every second or so in the menus (the flight recorder, 2026-12-19).
    // A time-constraint thread is woken on time (Apple's TN2169). PS2_MAC_REALTIME=0: without.
    if (const std::string v = os::env("PS2_MAC_REALTIME"); who == Who::Emulation && v != "0") {
        mach_timebase_info_data_t base{};
        mach_timebase_info(&base);
        const auto ticks = [&](double ms) { return static_cast<std::uint32_t>(ms * 1e6 * base.denom / base.numer); };
        thread_time_constraint_policy_data_t policy{ticks(1000.0 / 60.0), ticks(6.0), ticks(12.0), 1};
        const kern_return_t r = thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, reinterpret_cast<thread_policy_t>(&policy), THREAD_TIME_CONSTRAINT_POLICY_COUNT);
        std::fprintf(stderr, "[mac] the game thread is woken on time: %s\n", r == KERN_SUCCESS ? "on" : "refused");
    }
#endif
#ifdef _WIN32
    static const bool cores = !os::env("PS2_CORES").empty();
    (void)cores;
    struct Throttling {
        unsigned long version, control, state;
    };
    if (!os::env("PS2_QOS").empty()) {
        Throttling t{1, 1, 0};  // control EXECUTION_SPEED, state 0: never throttle
        static const bool process = SetProcessInformation(GetCurrentProcess(), 4, &t, sizeof t) != 0;  // ProcessPowerThrottling
        (void)process;
        SetThreadInformation(GetCurrentThread(), 4, &t, sizeof t);  // ThreadPowerThrottling
    }
    const std::string ideal = tune_item("PS2_IDEAL", static_cast<int>(who));
    if (!ideal.empty() && ideal != "-") SetThreadIdealProcessor(GetCurrentThread(), static_cast<unsigned long>(std::atoi(ideal.c_str())));
    const std::string mask = tune_item("PS2_AFFINITY", static_cast<int>(who));
    if (!mask.empty() && mask != "-") SetThreadAffinityMask(GetCurrentThread(), std::strtoull(mask.c_str(), nullptr, 16));
    const std::string prio = tune_item("PS2_PRIO", static_cast<int>(who));
    if (!prio.empty() && prio != "-") SetThreadPriority(GetCurrentThread(), std::atoi(prio.c_str()));
#else
    (void)who;
#endif
}

// Called once per frame (emulation thread), per work item (vector-unit thread) or per loop (window thread); cheap.
void core_sample(Who who) {
#ifdef _WIN32
    if (who == Who::Emulation && g_others) {  // (threads made since: off the game's core)
        static std::uint32_t n = 0;
        if (++n % 600 == 0) pin_others();
    }
#endif
#ifdef __linux__
    if (who == Who::Emulation && g_pin_cpu >= 0) {  // (threads made since: off the game's core)
        static std::uint32_t n = 0;
        if (++n % 600 == 0) pin_others();
    }
#endif
#ifdef __linux__
    if (who == Who::Emulation) {  // (threads made since)
        static std::uint32_t n = 0;
        if (++n % 600 == 0) full_clock();
    }
#endif
#ifdef _WIN32
    static const bool on = !os::env("PS2_CORES").empty();
    if (!on) return;
    const unsigned long cpu = GetCurrentProcessorNumber();
    g_core_log.seen[static_cast<int>(who)][cpu & 63u].fetch_add(1, std::memory_order_relaxed);
    if (who != Who::Emulation) return;
    const std::uint64_t t = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (t - g_core_log.last_print < 3000) return;
    if (g_core_log.last_print) {
        static const char *const kNames[3] = {"emulation", "vector units", "window"};
        for (int w = 0; w < 3; ++w) {
            std::uint32_t total = 0, n[64];
            for (int i = 0; i < 64; ++i) total += n[i] = g_core_log.seen[w][i].exchange(0);
            if (!total) continue;
            std::string line;
            for (int i = 0; i < 64; ++i)
                if (n[i] * 50 >= total) line += " #" + std::to_string(i) + ":" + std::to_string(n[i] * 100 / total) + "%";
            std::fprintf(stderr, "[cores] %-12s%s\n", kNames[w], line.c_str());
        }
    }
    g_core_log.last_print = t;
#else
    (void)who;
#endif
}

}

int run() {
    thread_tune(Who::Emulation);
    Cpu &c = g_cpu;
    const std::uint64_t started_at = now();  // for the share of waiting loops skipped (hw.cpp)
    if (!g_resumed) set_budget(c, kMaxSlice);
    while (!g_halted) {
        core_sample(Who::Emulation);
        if (const int operation = g_state_operation.load(std::memory_order_acquire)) {
            // Request fields stay immutable until completion; never serialize
            // from the browser thread while the emulated CPUs are running.
            const bool loading = operation == 2;
            const bool success = loading ? load_state(g_state_path) : save_state(g_state_path);
            const auto complete = g_state_complete;
            g_state_operation.store(0, std::memory_order_release);
            if (complete) complete(loading, success);
            // A malformed state may have partially replaced machine memory.
            if (loading && !success) halt("Quick load failed. Reload the player to continue safely.");
            if (g_halted) break;
        }
        if (g_state_request) {
            g_state_request = false;
            if (g_file_state_request) {
                g_file_state_request = false;
                save_state(g_options.save_state_path);
            }
            {
                const live::Scope live_scope(live::kQuickKeys);  // PS2_LIVE_LOG
                quick::service();
            }
        }
        c.pc &= ~kUnwind;
        run_due_events();
        kernel::service(c);
        if (g_halted) break;
        if (c.pc == kIdle) {
            idle(c);
            continue;
        }
        if (c.budget <= 0) refill(c);
        dispatch(c, 0, 0);
    }
    stutter::run_ends();  // the stutter log's summary line
    quick::finish();  // a quick save or a report that is still being written to the disk
    kernel::dump();
    iop::dump();
    sif::dump();
    if (const char *peek = std::getenv("PS2_PEEK")) {
        std::uint32_t at = 0, len = 0;
        if (std::sscanf(peek, "%x,%x", &at, &len) == 2)
            for (std::uint32_t i = 0; i < len; i += 16) {
                std::fprintf(stderr, "[peek] %08X:", at + i);
                for (std::uint32_t j = 0; j < 16 && i + j < len; j += 4) std::fprintf(stderr, " %08X", ld32(at + i + j));
                std::fprintf(stderr, "\n");
            }
    }
    if (const std::string path = os::env("PS2_DUMP"); !path.empty()) {
        if (std::FILE *f = os::open(path, "wb")) {
            std::fwrite(g_ram, 1, ram_size(), f);
            std::fwrite(iop::ram_ptr(0), 1, iop::kRamSize, f);
            std::fwrite(iop::spu2::ram(), 2, 1u << 20, f);
            std::fclose(f);
        }
    }
    gs::stats();
    ipu::stats();
    iop::spu2::finish();
    iop::rc::report();
    if (const std::string path = os::env("PS2_DUMP_AUDIO"); !path.empty()) iop::spu2::dump_audio(path.c_str());
    if (std::getenv("PS2_TRACE_SPU2")) iop::spu2::dump_voices();
    iop::profile_write();
    iop::sample::write();
    dmac::stats();
    gif::stats();
    vif::stats();
    if (const std::uint64_t skipped = hw::spin_skipped_cycles())
        std::fprintf(stderr, "[spin] %llu cycles of waiting loops skipped (%.1f %% of the time since this run started)\n", static_cast<unsigned long long>(skipped),
                     100.0 * static_cast<double>(skipped) / static_cast<double>(std::max<std::uint64_t>(now() - started_at, 1)));
    std::fprintf(stderr, "[ee] stopped after %llu frames, %llu cycles: %s\n",
                 static_cast<unsigned long long>(g_frames), static_cast<unsigned long long>(now()), g_halt_reason.c_str());
    return 0;
}

bool display_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) { return gs::display(rgba, width, height); }
bool attach_window(const WindowTarget &t) { return gs::attach_window(static_cast<int>(t.kind), t.display, t.window, t.surface, t.selector, t.width, t.height); }
void resize_window(std::uint32_t width, std::uint32_t height) { gs::resize_window(width, height); }
bool present_frame() { return gs::present(); }
void init_graphics() { gs::init(); }
void start_render_thread() { gs::start_thread(); }
void start_vu_thread() { gs::queue::vu().start(32u << 20); }

void drain_vu_thread() {
    if (gs::queue::role() != gs::queue::Role::Emulation || !gs::queue::vu_active() || gs::queue::vu().empty()) return;
    sync_vu_thread();
}

std::atomic<double> g_vu_idle_ms{0.0};

double vu_thread_idle_ms() { return g_vu_idle_ms.load(); }
std::uint64_t vu1_interpreted_calls() { return vu::interpreted_calls(); }

void run_vu_thread() {
    gs::queue::role() = gs::queue::Role::Vu;
    gs::queue::Ring &in = gs::queue::vu();
    thread_tune(Who::Vu);
    // PS2_VU_SPIN=<microseconds>: look for new work this long before going to sleep (a sleep and a wake-up cost a system call each)
    static const long spin_us = std::atol(os::env("PS2_VU_SPIN").c_str());
    for (;;) {
        gs::queue::Header h;
        const std::uint8_t *payload = nullptr;
        core_sample(Who::Vu);
        // PS2_PRESENT_LAG (the hitch hunt): a message that takes long on this thread, and sleeps that end with work waiting
        static const bool vu_log = std::getenv("PS2_PRESENT_LAG") != nullptr;
        const auto busy_from = std::chrono::steady_clock::now();
        unsigned busy_messages = 0;
        while (in.peek(h, payload)) {
            ++busy_messages;
            const auto msg_from = vu_log ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            switch (h.type) {
            case gs::queue::kVif1: vif::transfer_words(1, reinterpret_cast<const std::uint32_t *>(payload), h.arg0); break;
            case gs::queue::kVif1Write: vif::write(1, h.arg0, h.arg1); break;
            case gs::queue::kGif: gif::transfer(static_cast<int>(h.arg0), payload, h.arg1); break;
            case gs::queue::kPath3Idle: gif::vif1_idle(); break;
            case gs::queue::kGifReset:
                gif::drop_held();
                gs::queue::render().post(gs::queue::kGifReset, h.arg0, h.arg1, payload, h.bytes);
                break;
            case gs::queue::kVuReset:
                vif::reset_vu_side();
                vu::reset();
                break;
            case gs::queue::kVuFence:
                g_vu_fence.fetch_add(1);
                gs::queue::notify(g_vu_fence);
                break;
            default: gs::queue::render().post(static_cast<gs::queue::Type>(h.type), h.arg0, h.arg1, payload, h.bytes); break;
            }
            if (vu_log)
                if (const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - msg_from).count(); ms > 5.0)
                    std::fprintf(stderr, "[vu-thread] frame %llu: a message of type %u (%u bytes) took %.1f ms\n", static_cast<unsigned long long>(frame_count()), h.type, h.bytes, ms);
            in.pop(h);
        }
        const auto start = std::chrono::steady_clock::now();
        if (gs::queue::trace_ms() >= 0 && busy_messages)
            if (const double ms = std::chrono::duration<double, std::milli>(start - busy_from).count(); ms > gs::queue::trace_ms())
                std::fprintf(stderr, "[queue vu] frame %llu: busy %.1f ms without a break (%u messages)\n", static_cast<unsigned long long>(frame_count()), ms, busy_messages);
        bool found = false;
        if (spin_us > 0) {
            const auto until = start + std::chrono::microseconds(spin_us);
            while (!(found = in.peek(h, payload)) && std::chrono::steady_clock::now() < until) {
#if defined(__x86_64__) || defined(_M_X64)
                __builtin_ia32_pause();
#elif defined(__aarch64__)
                __asm__ __volatile__("yield");
#endif
            }
        }
        if (!found) in.wait_for_work(2);  // short: a wake-up that gets lost (PS2_QUEUE_TRACE) costs at most this
        if (vu_log)
            if (const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); ms > 20.0)
                std::fprintf(stderr, "[vu-thread] frame %llu: slept %.1f ms, woke with %s\n", static_cast<unsigned long long>(frame_count()), ms, in.peek(h, payload) ? "work waiting" : "nothing");
        g_vu_idle_ms.store(g_vu_idle_ms.load() + std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
}
void post_present() { gs::post_present(); }
void set_presents_in_flight(std::uint32_t n) { gs::set_presents_in_flight(n); }
std::uint32_t picture_frame() { return gs::present_frame(); }

Rendered render_pending(bool surface, const std::function<void(const std::uint32_t *, std::uint32_t, std::uint32_t)> &copy,
                        const std::function<void()> &before_present, double budget_ms) {
    static std::vector<std::uint32_t> frame;
    static thread_local bool tuned = false;
    if (!tuned) {
        tuned = true;
        thread_tune(Who::Render);
    }
    core_sample(Who::Render);
    return gs::render_pending([&](const gs::DisplayRegs &regs) {
        quick::on_present(regs);  // the picture for an F9 report is taken here, on the thread that may read the GPU
        if (before_present) before_present();
        if (surface) {
            gs::present(regs);
            if (!copy) return;
        }
        std::uint32_t width = 0, height = 0;
        if (copy && (g_options.sync_pictures ? gs::display(regs, frame, width, height) : gs::copy_frame(regs, frame, width, height))) copy(frame.data(), width, height);
    }, budget_ms);
}

void wait_render_work(int timeout_ms) { gs::queue::render().wait_for_work(timeout_ms); }
void wake_render_thread() { gs::queue::render().wake(); }
bool copy_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) { return gs::copy_frame(rgba, width, height); }

bool parse_press(const std::string &spec, Press &press) {
    static const char *const kNames[16] = {"select", "l3", "r3", "start", "up", "right", "down", "left",
                                           "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"};
    const auto colon = spec.find(':');
    if (colon == std::string::npos) return false;
    press.port = 0;
    std::size_t at = 0;
    if (spec.size() > 3 && spec[0] == 'p' && spec[2] == '/' && spec[1] >= '1' && spec[1] <= '4') press.port = static_cast<std::uint8_t>(spec[1] - '1'), at = 3;
    press.frame = std::strtoull(spec.c_str() + at, nullptr, 10);
    std::string rest = spec.substr(colon + 1);
    press.frames = 6;
    const auto second = rest.find(':');
    if (second != std::string::npos) {
        press.frames = static_cast<std::uint32_t>(std::strtoul(rest.c_str() + second + 1, nullptr, 10));
        rest = rest.substr(0, second);
    }
    press.buttons = 0;
    press.stick = 0;
    static const char *const kStick[4] = {"lup", "ldown", "lleft", "lright"};
    std::size_t start = 0;
    while (start <= rest.size()) {
        const auto plus = rest.find('+', start);
        const std::string name = rest.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        int bit = -1;
        for (int i = 0; i < 16; ++i)
            if (name == kNames[i]) bit = i;
        int axis = -1;
        for (int i = 0; i < 4; ++i)
            if (name == kStick[i]) axis = i;
        if (bit < 0 && axis < 0) return false;
        if (bit >= 0) press.buttons |= static_cast<std::uint16_t>(1u << bit);
        else press.stick |= static_cast<std::uint8_t>(1u << axis);
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    return true;
}

bool load_patches(const std::string &path) {
    std::FILE *f = os::open(path, "r");
    if (!f) return false;
    unsigned place = 0, bytes = 0;
    unsigned long address = 0;
    unsigned long long value = 0;
    while (std::fscanf(f, "%u %lx %u %llx", &place, &address, &bytes, &value) == 4)
        g_options.patches.push_back({static_cast<std::uint8_t>(place), static_cast<std::uint8_t>(bytes), static_cast<std::uint32_t>(address), value});
    std::fclose(f);
    return true;
}

bool parse_axis(const std::string &spec, AxisPress &press) {
    static const char *const kNames[4] = {"rx", "ry", "lx", "ly"};
    std::size_t at = 0;
    const auto field = [&](std::string &out) {
        const auto colon = spec.find(':', at);
        if (colon == std::string::npos) return false;
        out = spec.substr(at, colon - at);
        at = colon + 1;
        return true;
    };
    std::string frame, axis, value;
    if (!field(frame) || !field(axis)) return false;
    const auto tail = spec.find(':', at);
    value = spec.substr(at, tail == std::string::npos ? std::string::npos : tail - at);
    press.frame = std::strtoull(frame.c_str(), nullptr, 10);
    press.axis = -1;
    for (int i = 0; i < 4; ++i)
        if (axis == kNames[i]) press.axis = i;
    if (press.axis < 0) return false;
    press.value = static_cast<std::uint8_t>(std::strtoul(value.c_str(), nullptr, 0));
    press.frames = 6;
    if (tail != std::string::npos) press.frames = static_cast<std::uint32_t>(std::strtoul(spec.c_str() + tail + 1, nullptr, 10));
    return press.frame || press.frames;
}

double gpu_busy_ms() { return gs::gpu_busy_ms(); }

#ifdef __EMSCRIPTEN__
EM_ASYNC_JS(void, ps2_browser_yield, (), {
    if (!Module.yieldPort) {
        const channel = new MessageChannel();
        Module.yieldWaiters = [];
        channel.port1.onmessage = () => Module.yieldWaiters.shift()();
        Module.yieldPort = channel.port2;
    }
    await new Promise((resolve) => { Module.yieldWaiters.push(resolve); Module.yieldPort.postMessage(0); });
});
void browser_yield() { ps2_browser_yield(); }
#else
void browser_yield() {}
#endif

std::uint64_t frames_run() { return g_frames; }
std::uint64_t primitives_drawn() { return gs::primitives_drawn(); }
// The host's pad state waits in g_pad_in until the next frame (latch_pads); only the values that change mark a port as changed.
void pads_were_read() { g_pad_reads.fetch_add(1), g_pad_read_ns.store(std::chrono::steady_clock::now().time_since_epoch().count()); }  // PS2_PAD_LOG
void set_pad_buttons(std::uint16_t pressed, int pad) {
    if (pad < 0 || pad >= kHostPads) return;
    std::lock_guard<std::mutex> hold(g_pad_lock);
    pad_init();
    if (g_pad_in[pad].buttons != pressed) g_pad_dirty |= 1u << pad;
    g_pad_in[pad].buttons = pressed;
    input_lag::host_buttons(pad, pressed);
}
void set_pad_axis(int axis, std::uint8_t value, int pad) {
    if (pad < 0 || pad >= kHostPads || axis < 0 || axis > 3) return;
    std::lock_guard<std::mutex> hold(g_pad_lock);
    pad_init();
    if (g_pad_in[pad].axes[axis] != value) g_pad_dirty |= 1u << pad;
    g_pad_in[pad].axes[axis] = value;
}
void set_pad_pressure(int button, std::uint8_t value, int pad) {
    if (pad < 0 || pad >= kHostPads || (button != 8 && button != 9)) return;
    std::lock_guard<std::mutex> hold(g_pad_lock);
    pad_init();
    std::uint8_t &slot = button == 8 ? g_pad_in[pad].l2 : g_pad_in[pad].r2;
    if (slot != value) g_pad_dirty |= 1u << pad;
    slot = value;
}
void set_pad_connected(int pad, bool connected) {
    if (pad < 0 || pad >= kHostPads) return;
    std::lock_guard<std::mutex> hold(g_pad_lock);
    pad_init();
    if (g_pad_in[pad].connected != connected) g_pad_dirty |= 1u << pad;
    g_pad_in[pad].connected = connected;
}
void set_pad_buffer(std::uint32_t ee_addr, std::uint32_t size) { sif::set_pad_buffer(ee_addr, size); }

std::uint16_t pad_rumble(int pad) { return pad < 2 ? iop::sio2::rumble(pad) : g_extra_rumble[pad - 2].load(); }
ExtraPad extra_pad(int pad) {
    ExtraPad e;
    if (pad < 2 || pad >= kHostPads) return e;
    const PadSample &s = g_extra_latched[pad - 2];  // (written by latch_pads on the emulation thread, read there too)
    e.buttons = s.buttons, e.l2 = s.l2, e.r2 = s.r2, e.connected = s.connected;
    for (int a = 0; a < 4; ++a) e.axes[a] = s.axes[a];
    return e;
}
int lan_player() { return lan::on() ? lan::player() : -1; }
int lan_players() { return lan::on() ? lan::players() : 0; }
int lan_local_players() { return lan::on() ? lan::local_players() : 0; }
int lan_machines() { return lan::on() ? lan::machines() : 0; }
bool lan_lost(int player) { return lan::on() && lan::lost(player); }
void lan_gameplay(std::uint64_t hash) { if (lan::on()) lan::gameplay(hash); }
bool lan_paused(int player) { return lan::on() && lan::paused(player); }
void lan_racing(bool on) { if (lan::on()) lan::racing(on); }
void lan_tap_start() { if (lan::on()) lan::tap_start(); }
void lan_leave() { if (lan::on()) lan::leave(); }
bool lan_begin(const char *spec) { return lan::begin(spec ? spec : ""); }
void lan_end() { lan::end(); }
bool lan_by_steps() { return lan::by_steps(); }
void lan_step(std::uint64_t key) {
    if (!lan::by_steps()) return;
    PadSample mine[4];
    {
        std::lock_guard<std::mutex> hold(g_pad_lock);
        for (int j = 0; j < 4; ++j) mine[j] = g_pad_in[(lan::local_pad() + j) % kHostPads];
    }
    lan::step(key, mine);
}
ExtraPad lan_pad(int player) {
    ExtraPad e;
    const PadSample s = lan::pad_of(player);
    e.buttons = s.buttons, e.l2 = s.l2, e.r2 = s.r2, e.connected = s.connected;
    for (int a = 0; a < 4; ++a) e.axes[a] = s.axes[a];
    return e;
}
bool net_begin(const char *spec) { return stream::begin(spec ? spec : ""); }
void net_end() { stream::end(); }
bool net_on() { return stream::g.on.load(); }
int net_device() { return stream::g.on.load() ? stream::g.me : -1; }
int net_devices() { return stream::g.on.load() ? stream::g.count : 0; }
void net_send(int kind, const void *data, int bytes) { stream::send(kind, data, bytes); }
void net_flush() { stream::flush(); }
int net_get(int device, int kind, void *out, int max, double *age_ms, std::uint32_t *seq) { return stream::get(device, kind, out, max, age_ms, seq); }
int net_get_back(int device, int kind, int back, void *out, int max) { return stream::get_back(device, kind, back, out, max); }
double net_quiet_ms(int device) { return stream::quiet_ms(device); }
double net_clock_ms(bool *sure) { return stream::clock_ms(sure); }
bool net_ping(int device, double *average, double *worst) { return stream::ping(device, average, worst); }
std::atomic<int> g_player_offset{0};
void set_player_offset(int k) { g_player_offset.store(((k % kHostPads) + kHostPads) % kHostPads); }
int player_offset() { return g_player_offset.load(); }
void set_extra_rumble(int pad, std::uint16_t motors) {
    if (pad >= 2 && pad < kHostPads) g_extra_rumble[pad - 2].store(motors);
}
void set_audio_sink(std::function<void(const std::int16_t *, std::size_t)> sink) { iop::spu2::set_sink(std::move(sink)); }
void set_audio_sink_layout(std::function<void(const std::int16_t *, std::size_t, unsigned)> sink) { iop::spu2::set_sink_layout(std::move(sink)); }
void set_audio_voice_quality(bool high) { iop::spu2::set_voice_quality(high); }
void set_audio_mix(std::function<void(std::int32_t *, std::size_t)> mix) { iop::spu2::set_mix(std::move(mix)); }
void set_audio_voice_mixer(std::function<void(const VoiceFrame &, std::int16_t *)> mixer) { iop::spu2::set_voice_mixer(std::move(mixer)); }
void set_audio_register_tap(std::function<void(std::uint32_t, std::uint32_t)> tap) { iop::spu2::set_register_tap(std::move(tap)); }
std::atomic<unsigned> g_audio_layout{2};
void set_audio_layout(unsigned channels) { g_audio_layout.store(channels ? channels : 2, std::memory_order_relaxed); }
unsigned audio_layout() { return g_audio_layout.load(std::memory_order_relaxed); }
std::atomic<unsigned> g_audio_request{2};
void request_audio_channels(unsigned channels) { g_audio_request.store(channels >= 2 && channels <= kMaxAudioChannels ? channels : 2, std::memory_order_relaxed); }
unsigned requested_audio_channels() { return g_audio_request.load(std::memory_order_relaxed); }
std::int16_t *audio_bus_claim() { return iop::spu2::bus_claim(); }


// for iop::kernel::cd_completion_at (PS2_CD_AT_VBLANK): the EE time the IOP was last run up to, the next vblank's EE
// time, the field length
std::uint64_t iop_synced_ee_time() { return g_iop_synced; }
std::uint64_t next_vblank_ee_time() { return scheduled_at(hw::kEventVblank); }
std::uint64_t field_ee_cycles() { return frame_cycles(); }
unsigned field_hz() { const unsigned hz = g_field_hz.load(std::memory_order_relaxed); return hz ? hz : g_options.pal ? 50u : 60u; }
void set_field_hz(unsigned hz) { g_field_hz.store(hz >= 20 && hz <= 480 ? hz : 0, std::memory_order_relaxed); }

}

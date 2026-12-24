#pragma once
// PS2_IOP_LOAD=1 (porting work): how much real time the emulation thread spends in each part of the sound side of the console
// (the IOP processor and its modules, the sound chip, the disc), printed every 100 frames by report() in system.cpp.
// PS2_LATE_LOG=<ms>: for every frame of the emulation thread that took longer, the same parts plus the hand-off to the
// GS thread and the game port's native handlers, the thread's CPU time and the rest (the game's own code), printed by
// late_report() in system.cpp. Nothing is timed when neither is set; the checks cost one load and a bit test.
// The stutter log (H68, stutter.inc; on in window runs) times only the light parts (kLight below: the ones entered a
// few times a frame, or only when something waits): it has to cost next to nothing in every frame.
//
// The clock is the TSC on x86-64 (a pair of reads ~24 ns here, the steady clock's pair ~60 ns), turned into ns with
// g_ns_per_tick, which calibrate() keeps up to date against the steady clock (the emulation thread, every frame).
#include <chrono>
#include <cstdint>
#include <cstdlib>
#if defined(__x86_64__)
#include <x86intrin.h>
#endif

namespace ps2::cost {

// kGsFull: the emulation thread waited for room in a GS / VU queue (inside kGsPost). kHostVblank: the host's vblank
// callback (the window: the present hand-off, kPresentWait in it, and the pacing to the clock or the sound). kQuickKeys:
// F5 / F8 / F9 served at the safe point. kLive: ee-live's look at the code windows and the translations the game waits
// for. kRecFlush: the window run's recording written to its file.
enum Part { kSync, kIopRun, kIopExec, kIopJobs, kSpuTick, kSifPump, kDisc, kGsPost, kNative, kVuWait, kDownloadWait, kPresentWait,
            kGsFull, kHostVblank, kQuickKeys, kLive, kRecFlush, kParts };

constexpr std::uint32_t bit(Part p) { return 1u << p; }
constexpr std::uint32_t kAll = (1u << kParts) - 1;
constexpr std::uint32_t kLight = bit(kSync) | bit(kSpuTick) | bit(kDisc) | bit(kVuWait) | bit(kDownloadWait) | bit(kPresentWait) | bit(kGsFull) |
                                 bit(kHostVblank) | bit(kQuickKeys) | bit(kLive) | bit(kRecFlush);

inline bool env_on(const char *name) {
    const char *v = std::getenv(name);
    return v && *v && !(v[0] == '0' && v[1] == '\0');
}
// g_on: everything is timed (PS2_IOP_LOAD, PS2_LATE_LOG; the code that counts more than time asks this one);
// g_parts: the parts timed now (the stutter log adds kLight: stutter_log_window, or PS2_STUTTER_LOG=<ms> in any run)
inline const bool g_on = std::getenv("PS2_IOP_LOAD") != nullptr || std::getenv("PS2_LATE_LOG") != nullptr;
inline std::uint32_t g_parts = g_on ? kAll : env_on("PS2_STUTTER_LOG") ? kLight : 0;
inline bool g_hook_frames = env_on("PS2_STUTTER_LOG");  // native.cpp keeps each hook's time per frame (sampled) for the stutter log
inline std::uint64_t g_ns[kParts] = {}, g_count[kParts] = {}, g_exec_cycles = 0, g_disc_bytes = 0;
inline bool timed(Part p) { return (g_parts >> p) & 1u; }

#if defined(__x86_64__)
inline std::uint64_t ticks() { return __rdtsc(); }
inline double g_ns_per_tick = 1.0 / 3.0;  // a guess until the first calibration (the first 50 ms)
#else
inline std::uint64_t ticks() { return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
inline double g_ns_per_tick = 1.0;
#endif

// the TSC's rate against the steady clock over the run so far (emulation thread, once a frame: ~30 ns)
inline void calibrate() {
#if defined(__x86_64__)
    static const std::uint64_t t0 = ticks();
    static const std::chrono::steady_clock::time_point s0 = std::chrono::steady_clock::now();
    const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - s0).count();
    const std::uint64_t dt = ticks() - t0;
    if (ns >= 50e6 && dt) g_ns_per_tick = ns / static_cast<double>(dt);
#endif
}

inline std::uint64_t to_ns(std::uint64_t t) { return static_cast<std::uint64_t>(static_cast<double>(t) * g_ns_per_tick); }

class Timer {
public:
    explicit Timer(Part part) : part_(part), on_(timed(part)) {
        if (on_) start_ = ticks();
    }
    ~Timer() {
        if (!on_) return;
        g_ns[part_] += to_ns(ticks() - start_);
        ++g_count[part_];
    }

private:
    Part part_;
    bool on_;
    std::uint64_t start_ = 0;
};

}

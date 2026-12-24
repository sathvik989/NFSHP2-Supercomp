#pragma once

// The ticks' moments on the host clock (H18, the blend clock): when the emulation was released to simulate the tick whose
// picture is posted at vblank F (post_present's frame number), on the steady clock. The pads were latched at vblank F-1 just
// before; clock pacing (host/window.cpp clock_pace) releases the frame at its deadline, so the stamps are that deadline grid
// (the screen's measured period on a locked screen), not the jittery moments the simulation happened to finish.
// Written by the emulation thread, read by the render thread at the picture's hand-over (gpu.cpp), which passes the tick's
// stamp and its previous tick's to the presenter (runtime/src/vk, ps2vk_present_picture). Without clock pacing
// (PS2_PACE=audio) there are no stamps: the presenter uses the pictures' hand-over times instead.

#include <atomic>
#include <chrono>
#include <cstdint>

namespace ps2::tick_clock {

using Clock = std::chrono::steady_clock;

struct Slot {
    std::atomic<std::uint64_t> frame{~0ull};
    std::atomic<std::int64_t> ns{0};
};
inline Slot g_slots[64];  // by frame % 64; the reader is a few frames behind the writer at most

inline std::int64_t ns_of(Clock::time_point t) { return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count(); }

// the tick whose picture is posted at vblank `frame` was released at `at` (the emulation thread)
inline void released(std::uint64_t frame, Clock::time_point at) {
    Slot &s = g_slots[frame % 64];
    s.frame.store(~0ull, std::memory_order_relaxed);
    s.ns.store(ns_of(at), std::memory_order_release);
    s.frame.store(frame, std::memory_order_release);
}

// (H141) The time between the last two releases, ns (0: none yet, or not clock-paced) - what a game port that steps its
// world by real time hands its simulation (the NFS port at 120 loops a second: a late loop is a longer step, not a
// slower game). g_follow: the port asked for it - a loop that starts late is then stamped at its real start and the
// deadlines that have passed are skipped (without it a late loop keeps its deadline and the next ones catch up).
inline std::atomic<std::int64_t> g_step_ns{0};
inline std::atomic<bool> g_follow{false};

// its stamp (steady clock ns), 0 when there is none
inline std::int64_t at(std::uint64_t frame) {
    const Slot &s = g_slots[frame % 64];
    if (s.frame.load(std::memory_order_acquire) != frame) return 0;
    const std::int64_t ns = s.ns.load(std::memory_order_acquire);
    return s.frame.load(std::memory_order_acquire) == frame ? ns : 0;
}

}

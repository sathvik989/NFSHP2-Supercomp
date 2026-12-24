#pragma once

// PS2_LIVE_LOG=1 (H23): what the host does around the emulation, per emulated frame, to find stutters that happen in a live
// run but not in a replay of it (the controllers, the system's event queue, the sound device, the desktop). Each host call
// that can block is timed into a slot by the thread that makes it; the emulation thread closes each frame (frame_end): a line
// "[live] frame F: ..." when a host call took over 2 ms in all during the frame or the frame took over 20 ms, with every slot
// that took time, and every 600 frames (10 s) a line with each slot's largest frame. Off: one load of a flag per call.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace ps2::live {

enum Slot : int {
    // window thread
    kPollEvents,  // SDL_PollEvent (pumps the system's messages, controller hot-plug, HIDAPI reports)
    kEvents,      // handling the events it returned
    kPads,        // reading the keyboard and the controllers (poll_port)
    kRumble,      // SDL_GameControllerRumble
    kTitle,       // SDL_SetWindowTitle (the speed line, notices)
    // emulation thread
    kQuickKeys,   // quick save / load / report service
    kRecording,   // writing the pad recording (rec_flush)
    kCard,        // writing the memory card file
    kLatchPads,   // taking the host's pads at the frame boundary
    // audio device thread
    kAudioCallback,
    // waits and work, for context (not host calls: never alone a reason to print)
    kGsWork,       // the window thread drawing (render_pending)
    kGsIdle,       // the window thread waiting for work
    kPostPresent,  // the emulation thread waiting for the window thread
    kPace,         // the emulation thread waiting for its clock
    kSlots
};
constexpr int kFirstContext = kGsWork;

inline const char *name(int slot) {
    static const char *const names[kSlots] = {"poll events", "handle events", "read pads", "rumble", "window title", "quick keys", "recording",
                                              "card file", "latch pads", "audio callback", "GS work", "GS idle", "wait window thread", "pace"};
    return names[slot];
}

inline bool on() {
    static const bool value = [] {
        const char *v = std::getenv("PS2_LIVE_LOG");
        return v && *v && *v != '0';
    }();
    return value;
}

inline std::atomic<std::int64_t> g_ns[kSlots];     // this frame
inline std::atomic<std::uint32_t> g_calls[kSlots];
inline std::int64_t g_worst_ns[kSlots];             // the largest frame, per 600 frames (emulation thread)
inline std::uint64_t g_worst_frame[kSlots];
inline std::atomic<std::uint32_t> g_event_types[8];  // the event types SDL_PollEvent returned this frame (first few)
inline std::atomic<std::uint32_t> g_event_count{0};

using Clock = std::chrono::steady_clock;

inline void add(int slot, std::int64_t ns) {
    g_ns[slot].fetch_add(ns, std::memory_order_relaxed);
    g_calls[slot].fetch_add(1, std::memory_order_relaxed);
}

inline void note_event(std::uint32_t type) {
    const std::uint32_t n = g_event_count.fetch_add(1, std::memory_order_relaxed);
    if (n < 8) g_event_types[n].store(type, std::memory_order_relaxed);
}

struct Scope {
    int slot;
    Clock::time_point t0;
    explicit Scope(int s) : slot(s), t0(on() ? Clock::now() : Clock::time_point{}) {}
    ~Scope() {
        if (on()) add(slot, std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    }
};

// the emulation thread, once per emulated frame
inline void frame_end(std::uint64_t frame) {
    if (!on()) return;
    static Clock::time_point last = Clock::now();
    static std::uint64_t summary_from = frame;
    const Clock::time_point now = Clock::now();
    const double frame_ms = std::chrono::duration<double, std::milli>(now - last).count();
    last = now;
    std::int64_t ns[kSlots];
    std::uint32_t calls[kSlots];
    double host_ms = 0;
    for (int s = 0; s < kSlots; ++s) {
        ns[s] = g_ns[s].exchange(0, std::memory_order_relaxed);
        calls[s] = g_calls[s].exchange(0, std::memory_order_relaxed);
        if (s < kFirstContext) host_ms += static_cast<double>(ns[s]) / 1e6;
        if (ns[s] > g_worst_ns[s]) g_worst_ns[s] = ns[s], g_worst_frame[s] = frame;
    }
    const std::uint32_t events = g_event_count.exchange(0, std::memory_order_relaxed);
    if (host_ms > 2.0 || frame_ms > 20.0) {
        char line[1024];
        int at = std::snprintf(line, sizeof line, "[live] frame %llu: %.1f ms (host calls %.1f ms):", static_cast<unsigned long long>(frame), frame_ms, host_ms);
        for (int s = 0; s < kSlots && at < static_cast<int>(sizeof line) - 64; ++s)
            if (ns[s] >= 100000)  // 0.1 ms
                at += std::snprintf(line + at, sizeof line - static_cast<std::size_t>(at), " %s %.1f ms (%u)%s", name(s), static_cast<double>(ns[s]) / 1e6, calls[s], s + 1 < kSlots ? ";" : "");
        if (events) {
            at += std::snprintf(line + at, sizeof line - static_cast<std::size_t>(at), " | %u events, types", events);
            for (std::uint32_t i = 0; i < events && i < 8 && at < static_cast<int>(sizeof line) - 16; ++i)
                at += std::snprintf(line + at, sizeof line - static_cast<std::size_t>(at), " 0x%x", g_event_types[i].load(std::memory_order_relaxed));
        }
        std::fprintf(stderr, "%s\n", line);
    }
    if (frame - summary_from >= 600) {
        char line[1024];
        int at = std::snprintf(line, sizeof line, "[live] frames %llu-%llu, largest frame per call:", static_cast<unsigned long long>(summary_from), static_cast<unsigned long long>(frame));
        for (int s = 0; s < kSlots && at < static_cast<int>(sizeof line) - 64; ++s) {
            if (g_worst_ns[s])
                at += std::snprintf(line + at, sizeof line - static_cast<std::size_t>(at), " %s %.1f ms (frame %llu);", name(s), static_cast<double>(g_worst_ns[s]) / 1e6,
                                    static_cast<unsigned long long>(g_worst_frame[s]));
            g_worst_ns[s] = 0;
        }
        std::fprintf(stderr, "%s\n", line);
        summary_from = frame;
    }
}

}

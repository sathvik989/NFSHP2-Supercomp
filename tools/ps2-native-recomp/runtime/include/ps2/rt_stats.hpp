#pragma once

// PS2_RT_STATS=1 (off unless set): where the render ("window") thread's time goes, by kind of work. Each kind is timed by a Scope on the
// steady clock, exclusively (a scope inside another pauses the outer one's clock, so the kinds add up to the thread's busy time), and
// counted work (GIF messages, emulated GS primitives, native markers and draws) is counted. At each picture (gs.cpp, after its present
// message) the picture's totals are added up, with the thread's CPU time over the picture (one hitch::thread_cpu_ms call per picture) and
// the wall time between pictures; once a second one "[rt] ..." line prints the averages per picture. Off: a Scope is one test of a static.
#include "ps2/flight.hpp"
#include "ps2/hitch.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace ps2 {
std::uint64_t frame_count();
}

namespace ps2::rt_stats {

enum Kind : unsigned {
    kGifDecode,      // GIF packets: tag parsing and GS register writes (what the messages do outside the kinds below)
    kGsDraw,         // gpu::draw: an emulated GS primitive queued for the GPU
    kGsUpload,       // gpu::image_begin / image_data: host -> GS memory transfers
    kGsCopy,         // gpu::local_copy: GS memory -> GS memory transfers
    kGsClut,         // gpu::load_clut
    kGsBatch,        // gpu flush_batch: binning a batch of primitives into raster work
    kGsEncode,       // gpu submit: recording the emulated GS work into the command encoder
    kNativeMarkers,  // the port's marker handler (native draws composed at their GS marker: compose_draw)
    kNativeEncode,   // the port's native work recorded into the GS encoder (set_external: encode_run)
    kSubmit,         // wgpuQueueSubmit
    kPresent,        // handing the picture over: the display read-out, acquiring the swap chain image, present
    kDownload,       // GS memory read back for the game (download messages)
    kOtherMessages,  // vblank flushes, state, resets and the other queue messages
    // (H131) the thread's waits, apart from its work: for the GPU to finish the picture in flight before this one's submit
    // (H130, ps2vk_pictures_in_flight_wait - not counted against the render budget), and for its recording threads / the
    // renderer's workers to finish their part of a pass (counted: a picture waiting on its workers is not ready sooner)
    kInFlightWait,
    kJobsWait,
    kStageWait,      // (H131 the encode stage) for the stage to be empty: before a hand-over or any other submit
    kKinds
};
inline const char *kind_name(unsigned k) {
    static const char *const names[kKinds] = {"gif decode", "gs draw",       "gs upload", "gs copy", "gs clut", "gs batch",  "gs encode",
                                              "native markers", "native encode", "submit", "present", "downloads", "other msgs",
                                              "inflight wait", "jobs wait", "stage wait"};
    return k < kKinds ? names[k] : "?";
}

enum Count : unsigned { kGifMessages, kPrimitives, kMarkers, kNativeDraws, kCounts };

inline bool on() {
    static const bool value = [] {
        const char *text = std::getenv("PS2_RT_STATS"), *log = std::getenv("PS2_RT_PICTURE_LOG");
        const char *keep = std::getenv("PS2_RT_KEEP");  // (=1: measured for last() alone, no lines - the console's frame log, H149)
        return (text && *text && std::strcmp(text, "0") != 0) || (log && *log) || (keep && *keep == '1');
    }();
    return value;
}

using Clock = std::chrono::steady_clock;
inline double ms(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }

// per thread: the kind being timed and since when, and this picture's totals
struct Thread {
    unsigned current = kKinds;
    Clock::time_point since{};
    double ms[kKinds] = {};
    std::uint64_t counts[kCounts] = {};
    std::uint32_t submits = 0;                // (H149) this thread's vkQueueSubmit2 calls, their wall and their thread CPU ms
    double submit_ms = 0, submit_cpu_ms = 0;  // (wall less CPU: suspended in the driver)
};
inline Thread &thread() {
    thread_local Thread t;
    return t;
}

class Scope {
public:
    explicit Scope(unsigned kind) {
        if (!on()) return;
        Thread &t = thread();
        const Clock::time_point now = Clock::now();
        if (t.current != kKinds) t.ms[t.current] += rt_stats::ms(t.since, now);
        previous_ = t.current, t.current = kind, t.since = now, active_ = true;
    }
    ~Scope() {
        if (!active_) return;
        Thread &t = thread();
        const Clock::time_point now = Clock::now();
        t.ms[t.current] += rt_stats::ms(t.since, now);
        t.current = previous_, t.since = now;
    }
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;

private:
    unsigned previous_ = kKinds;
    bool active_ = false;
};

// (H149 step 0) round the driver's submit call: what it costs the thread that makes it
class SubmitScope {
public:
    SubmitScope() {
        if (on()) active_ = true, cpu_ = hitch::thread_cpu_ms(), since_ = Clock::now();
    }
    ~SubmitScope() {
        if (!active_) return;
        const double wall = rt_stats::ms(since_, Clock::now());
        Thread &t = thread();
        ++t.submits, t.submit_ms += wall, t.submit_cpu_ms += hitch::thread_cpu_ms() - cpu_;
    }
    SubmitScope(const SubmitScope &) = delete;
    SubmitScope &operator=(const SubmitScope &) = delete;

private:
    bool active_ = false;
    double cpu_ = 0;
    Clock::time_point since_{};
};

// (H149 step 0) the drawing thread's last picture, for the host's frame log and the flight recorder: its busy ms (its waits
// for the GPU and the encode stage not in it), the submits (the encode stage's with them) and the driver's wall / CPU ms in them
struct Last {
    std::atomic<float> busy{0}, driver{0}, driver_cpu{0};
    std::atomic<std::uint32_t> submits{0};
};
inline Last &last() {
    static Last l;
    return l;
}

inline void count(unsigned what, std::uint64_t n = 1) {
    if (on()) thread().counts[what] += n;
}

// (H131 the encode stage) the stage thread's last picture: its work (its kinds' sum without its waits), its wait for the
// picture in flight on the GPU and for its recording threads; written by stage_picture() at the job's end, read by the GS
// thread's next picture line (three columns: a picture behind)
struct StageLast {
    std::atomic<float> work{0}, inflight{0}, jobs{0};
    std::atomic<float> submit{0}, submit_cpu{0};  // (H149: its submits, SubmitScope's)
    std::atomic<std::uint32_t> submits{0};
};
inline StageLast &stage_last() {
    static StageLast s;
    return s;
}
inline void stage_picture() {
    if (!on()) return;
    Thread &t = thread();
    double sum = 0;
    for (unsigned k = 0; k < kKinds; ++k) sum += t.ms[k];
    StageLast &s = stage_last();
    s.work.store(static_cast<float>(sum - t.ms[kInFlightWait] - t.ms[kJobsWait]), std::memory_order_relaxed);
    s.inflight.store(static_cast<float>(t.ms[kInFlightWait]), std::memory_order_relaxed);
    s.jobs.store(static_cast<float>(t.ms[kJobsWait]), std::memory_order_relaxed);
    s.submit.store(static_cast<float>(t.submit_ms), std::memory_order_relaxed), s.submit_cpu.store(static_cast<float>(t.submit_cpu_ms), std::memory_order_relaxed);
    s.submits.store(t.submits, std::memory_order_relaxed);
    t.submits = 0, t.submit_ms = t.submit_cpu_ms = 0;
    for (unsigned k = 0; k < kKinds; ++k) t.ms[k] = 0;
    for (unsigned c = 0; c < kCounts; ++c) t.counts[c] = 0;
}

// The end of a picture on this thread (outside every Scope): its totals into the second's, and the line once a second.
inline void picture() {
    if (!on()) return;
    struct Second {
        Clock::time_point start = Clock::now(), last_picture = start;
        double cpu_at_last = hitch::thread_cpu_ms();
        std::uint32_t pictures = 0;
        double wall = 0, cpu = 0, worst_busy = 0, worst_wall = 0;
        double ms[kKinds] = {};
        std::uint64_t counts[kCounts] = {};
    };
    thread_local Second s;
    Thread &t = thread();
    const Clock::time_point now = Clock::now();
    const double cpu = hitch::thread_cpu_ms(), wall = rt_stats::ms(s.last_picture, now);
    double busy = 0, mine[kKinds];
    for (unsigned k = 0; k < kKinds; ++k) mine[k] = t.ms[k], busy += t.ms[k], s.ms[k] += t.ms[k], t.ms[k] = 0;
    for (unsigned c = 0; c < kCounts; ++c) s.counts[c] += t.counts[c], t.counts[c] = 0;
    const StageLast &stage = stage_last();
    const std::uint32_t submits = t.submits + stage.submits.load(std::memory_order_relaxed);
    const double submit_ms = t.submit_ms + static_cast<double>(stage.submit.load(std::memory_order_relaxed));
    const double submit_cpu_ms = t.submit_cpu_ms + static_cast<double>(stage.submit_cpu.load(std::memory_order_relaxed));
    t.submits = 0, t.submit_ms = t.submit_cpu_ms = 0;
    {
        const double work = busy - mine[kInFlightWait] - mine[kStageWait];  // (its wait for the workers stays in: the budget's)
        Last &l = last();
        l.busy.store(static_cast<float>(work), std::memory_order_relaxed), l.driver.store(static_cast<float>(submit_ms), std::memory_order_relaxed);
        l.driver_cpu.store(static_cast<float>(submit_cpu_ms), std::memory_order_relaxed), l.submits.store(submits, std::memory_order_relaxed);
        if (flight::on()) {
            char tag[32];
            std::snprintf(tag, sizeof tag, "%u submits, %.2f cpu", submits, submit_cpu_ms);
            flight::note(flight::kDrawing, work, submit_ms, tag);
        }
    }
    ++s.pictures;
    s.wall += wall, s.cpu += cpu - s.cpu_at_last;
    if (busy > s.worst_busy) s.worst_busy = busy, s.worst_wall = wall;
    // PS2_RT_PICTURE_LOG=<file> (H29, the benchmark): one line per picture: game frame, busy ms (the kinds' sum), wall ms
    // since the previous picture, thread CPU ms over it, then (H40) each kind's ms in kind_name order
    static std::FILE *const picture_log = [] {
        const char *path = std::getenv("PS2_RT_PICTURE_LOG");
        std::FILE *f = path && *path ? std::fopen(path, "w") : nullptr;
        if (f) {
            setvbuf(f, nullptr, _IOLBF, 0);  // line by line: nothing lost at exit
            std::fprintf(f, "frame busy_ms wall_ms cpu_ms");
            for (unsigned k = 0; k < kKinds; ++k) {
                std::string name = kind_name(k);
                for (char &ch : name) if (ch == ' ') ch = '_';
                std::fprintf(f, " %s", name.c_str());
            }
            std::fprintf(f, " stage_work stage_inflight stage_jobs cpu_id preempted submits submit_ms submit_cpu_ms\n");  // (H131: the encode stage's last picture; H125 step 0: the CPU it is on, involuntary switches since the last picture)
        }
        return f;
    }();
    if (picture_log) {
        static long preempted_at_last = 0;
        const long preempted = hitch::thread_preemptions();
        std::fprintf(picture_log, "%llu %.3f %.3f %.3f", static_cast<unsigned long long>(frame_count()), busy, wall, cpu - s.cpu_at_last);
        for (unsigned k = 0; k < kKinds; ++k) std::fprintf(picture_log, " %.3f", mine[k]);
        std::fprintf(picture_log, " %.3f %.3f %.3f %d %ld %u %.3f %.3f\n", static_cast<double>(stage_last().work.load(std::memory_order_relaxed)),
                     static_cast<double>(stage_last().inflight.load(std::memory_order_relaxed)), static_cast<double>(stage_last().jobs.load(std::memory_order_relaxed)),
                     hitch::thread_cpu_id(), preempted - preempted_at_last, submits, submit_ms, submit_cpu_ms);
        preempted_at_last = preempted;
    }
    static const bool lines = [] { const char *text = std::getenv("PS2_RT_STATS"); return text && *text && std::strcmp(text, "0") != 0; }();
    s.last_picture = now, s.cpu_at_last = cpu;
    if (!lines) {
        if (rt_stats::ms(s.start, now) >= 1000.0) s = Second{}, s.start = s.last_picture = now, s.cpu_at_last = cpu;
        return;
    }
    const double seconds = rt_stats::ms(s.start, now) / 1000.0;
    if (seconds < 1.0) return;
    const double n = s.pictures;
    double sum = 0;
    for (const double v : s.ms) sum += v;
    char line[1024];
    int len = std::snprintf(line, sizeof line, "[rt] frame %llu, %u pictures in %.2f s, per picture: wall %.2f ms, busy %.2f (thread CPU %.2f), outside messages %.2f",
                            static_cast<unsigned long long>(frame_count()), s.pictures, seconds, s.wall / n, sum / n, s.cpu / n, std::max(0.0, s.wall - sum) / n);
    for (unsigned k = 0; k < kKinds && len < static_cast<int>(sizeof line); ++k)
        len += std::snprintf(line + len, sizeof line - static_cast<std::size_t>(len), " | %s %.2f", kind_name(k), s.ms[k] / n);
    if (len < static_cast<int>(sizeof line))
        std::snprintf(line + len, sizeof line - static_cast<std::size_t>(len),
                      " | per picture: gif msgs %.0f, gs prims %.0f, markers %.0f, native draws %.0f | busiest picture %.2f ms (wall %.2f)",
                      static_cast<double>(s.counts[kGifMessages]) / n, static_cast<double>(s.counts[kPrimitives]) / n, static_cast<double>(s.counts[kMarkers]) / n,
                      static_cast<double>(s.counts[kNativeDraws]) / n, s.worst_busy, s.worst_wall);
    std::fprintf(stderr, "%s\n", line);
    s = Second{};
    s.start = s.last_picture = now, s.cpu_at_last = cpu;
}

}  // namespace ps2::rt_stats

// The stutter log (H68): every window run explains its own stutters, in states/hitches.log beside the presenter's lines.
//
// This is not a header of its own. system.cpp includes it once, inside namespace ps2, after quick_keys.inc (it uses its files, the
// recording, the worker and the game port's report lines); vblank calls frame_ends at every frame boundary, run() calls run_ends.
//
// A frame of the emulation thread runs from one vblank to the next (taken where PS2_LATE_LOG takes it, before the host's vblank
// callback, so a frame holds the window's present hand-off and pacing after the picture before it, then the game's work up to its own
// vblank). A frame whose wall time is over the limit (PS2_STUTTER_LOG=<ms>, 25 by default), or a frame after the presenter said the
// screen repeated a picture or never showed one (ps2_note_visible_hitch, at most one such block a second), writes ONE block:
//   - the frame, the time, the recording and the frame in it (to replay the spot), wall against the thread's CPU time (busy or held up)
//   - the parts of the frame (load_stats.hpp: the light ones; they can overlap: a hook that hands work to the GS counts in both) and
//     what is left: the game's own code, and the time the thread was off the CPU outside every known wait (the system held it up)
//   - the 5 hooks with the most own time in the frame (native.cpp, sampled), the 3 frames before (a slow build-up or one spike)
//   - what ran beside it: the worker thread's files (quick save, report), ee-live's background translation, the pictures queued for
//     the drawing thread and the bytes waiting in the GS / VU queues
//   - the game's state from the port's report lines (set_report_lines), read here, on the emulation thread, at the frame boundary
// A frame within 10 frames of the last block gets one line only (a loading screen is many late frames, not many blocks), and after 300
// blocks in a run every late frame gets one line. The run's end writes a summary line (how many, the most common biggest part).
// Cost of a frame that is not late: two clock reads, the thread CPU clock (~0.2 us), the parts copied; the timers themselves are the
// light parts (load_stats.hpp) and the sampled hook times (native.cpp). Nothing is printed then.

std::string hook_frame_top(int count);  // native.cpp

extern "C" __attribute__((weak)) int ps2vk_stutter_text(char *out, int size);  // runtime/src/vk/webgpu_vk.cpp (H71)

namespace stutter {

using Clock = std::chrono::steady_clock;

// what a late frame's time went to, one each (the summary counts the biggest)
enum Kind { kIop, kSound, kDisc, kGsFull, kHooks, kVuWait, kDownload, kPresent, kPace, kQuickKeys, kLive, kRecFlush, kHeldUp, kGame, kKinds };
const char *const kKindNames[kKinds] = {"IOP",          "sound",        "disc",       "GS queue full", "native hooks",      "VU thread wait",  "GS download wait",
                                        "present wait", "pacing",       "quick keys", "ee-live",       "recording flush",   "held up (off the CPU)", "game code"};

constexpr std::uint64_t kBurstFrames = 10;      // a late frame this close to the last block gets one line
constexpr std::uint64_t kMaxBlocks = 300;       // full blocks in a run; one line each after that
constexpr std::uint64_t kPresenterEvery = 60;   // frames between two blocks written for the presenter alone

struct Recent {
    std::uint64_t frame = 0;
    float wall = 0, cpu = 0;
};

struct Log {
    bool on = false;
    double limit = 25.0;
    Clock::time_point mark{};
    double mark_cpu = 0;
    std::uint64_t ns[cost::kParts] = {};
    Recent recent[3];
    unsigned recent_n = 0;
    unsigned worker_seen = 0;
    std::uint64_t disc_reads = 0;
    std::uint64_t late = 0, blocks = 0, presenter = 0, last_block = 0, worst_frame = 0;
    double worst_ms = 0;
    std::uint64_t biggest[kKinds] = {};
    Log() {
        const char *v = std::getenv("PS2_STUTTER_LOG");
        if (v && *v && cost::env_on("PS2_STUTTER_LOG")) switch_on(std::atof(v));
    }
    void switch_on(double ms) {
        on = true;
        limit = ms >= 5.0 ? ms : 25.0;  // PS2_STUTTER_LOG=1: the default
        cost::g_parts |= cost::kLight;
        cost::g_hook_frames = true;
    }
};
Log g_log;

double ms_of(std::uint64_t ns) { return static_cast<double>(ns) / 1e6; }

std::string recording_text() {
    if (!quick::g_rec.file) return "no recording (--no-record / PS2_RECORD=0 / a replay)";
    char text[400];
    std::snprintf(text, sizeof text, "%s, frame %llu is +%llu in it (--replay <it> --replay-continue, its .ps2 as the card)", os::utf8(quick::g_rec.path.filename()).c_str(),
                  static_cast<unsigned long long>(g_frames), static_cast<unsigned long long>(g_frames >= quick::g_rec.began ? g_frames - quick::g_rec.began : 0));
    return text;
}

// what ran beside the frame and may have held it up
// H71: the drawing / presenting side, for the presenter's periodic hitch (~every 10 s in the lead's 22:48 run while the
// game's frames were 16 ms): the drawing thread's last pictures (gs::drawing_text) and what the Vulkan backend did since the
// last block (ps2vk_stutter_text, weak: absent in a build without it): GPU waits, pipelines made, the pipeline cache written.
std::string drawing_side_text() {
    std::string t = "    drawing thread (the last pictures, newest first: frame gap / in its present ms / messages):" + gs::drawing_text(6) + "\n";
    if (ps2vk_stutter_text) {
        char line[512];
        if (ps2vk_stutter_text(line, sizeof line) > 0) t += std::string("    the Vulkan backend since the block before: ") + line + "\n";
    }
#if defined(__linux__)
    // the machine's memory since the block before (the lead's 100 - 250 ms stalls with every thread idle, 2026-12-14, 4.5 GB
    // in swap): this process's page faults that read from the disk or the swap, and the pages the whole machine swapped
    {
        static long last_major = 0;
        static unsigned long long last_in = 0, last_out = 0;
        rusage u{};
        getrusage(RUSAGE_SELF, &u);
        unsigned long long in = 0, out = 0;
        if (std::FILE *f = std::fopen("/proc/vmstat", "r")) {
            char name[64];
            unsigned long long v = 0;
            while (std::fscanf(f, "%63s %llu", name, &v) == 2) {
                if (!std::strcmp(name, "pswpin")) in = v;
                else if (!std::strcmp(name, "pswpout")) out = v;
            }
            std::fclose(f);
        }
        char line[200];
        std::snprintf(line, sizeof line, "    memory since the block before: this process read %ld page(s) back from the disk / the swap (major faults); the machine swapped %llu page(s) in, %llu out\n",
                      u.ru_majflt - last_major, in - last_in, out - last_out);
        t += line;
        last_major = u.ru_majflt, last_in = in, last_out = out;
    }
#endif
    return t;
}

std::string beside_text(unsigned worker_jobs) {
    std::string t;
    char part[200];
    if (const char *doing = quick::worker().doing()) t += std::string("the worker thread is writing ") + doing + "; ";
    else if (worker_jobs) std::snprintf(part, sizeof part, "the worker thread wrote %u file job(s) in the frame; ", worker_jobs), t += part;
    if (ee::live::background_busy()) t += "ee-live translates a code window in the background (compilers running); ";
    std::snprintf(part, sizeof part, "pictures queued for the drawing thread %u; GS queue %.1f KB", gs::presents_queued(),
                  gs::queue::render().active() ? static_cast<double>(gs::queue::render().backlog()) / 1024.0 : 0.0);
    t += part;
    if (gs::queue::vu().active()) std::snprintf(part, sizeof part, ", VU queue %.1f KB", static_cast<double>(gs::queue::vu().backlog()) / 1024.0), t += part;
    return t;
}

// the game port's lines (H62's report lines), without the commits (the run's log has them)
std::string game_text() {
    if (!quick::g_game_lines) return "    (no report lines from a game port)\n";
    const std::string all = quick::g_game_lines();
    std::string t;
    std::size_t at = 0;
    while (at < all.size()) {
        std::size_t end = all.find('\n', at);
        if (end == std::string::npos) end = all.size();
        const std::string line = all.substr(at, end - at);
        if (!line.empty() && line.find("commit:") == std::string::npos) t += "    " + line + "\n";
        at = end + 1;
    }
    return t;
}

void write(const std::string &text) {
    std::lock_guard<std::mutex> lock(quick::g_hitch_lock);
    std::FILE *file = quick::hitch_file();
    if (!file) return;
    std::fputs(text.c_str(), file);
    std::fflush(file);
}

// every frame, on the emulation thread, after hook_frame_close and before hook_profile_frame (native.cpp)
void frame_ends() {
    Log &L = g_log;
    if (!L.on) return;
    const Clock::time_point now = Clock::now();
    const double cpu_now = hitch::thread_cpu_ms();
    const unsigned worker_started = quick::worker().started(), worker_jobs = worker_started - L.worker_seen;
    L.worker_seen = worker_started;
    bool wrote = false;
    if (L.mark != Clock::time_point{}) {
        const double wall = std::chrono::duration<double, std::milli>(now - L.mark).count(), cpu = cpu_now - L.mark_cpu;
        const unsigned presenter = quick::g_presenter_hitches.load(std::memory_order_relaxed) ? quick::g_presenter_hitches.exchange(0) : 0u;
        const double gap = presenter ? quick::g_presenter_gap_ms.exchange(0.0) : 0.0;
        const bool late = wall > L.limit;
        L.presenter += presenter;
        if (late || (presenter && g_frames - L.last_block >= kPresenterEvery)) {
            std::uint64_t d[cost::kParts];
            for (int p = 0; p < cost::kParts; ++p) d[p] = cost::g_ns[p] - L.ns[p];
            // the parts, one each: the IOP without the sound and the disc in it, the pacing without the present hand-off in it
            double k[kKinds] = {};
            k[kSound] = ms_of(d[cost::kSpuTick]);
            k[kDisc] = ms_of(d[cost::kDisc]);
            k[kIop] = std::max(0.0, ms_of(d[cost::kSync]) - k[kSound] - k[kDisc]);
            k[kGsFull] = ms_of(d[cost::kGsFull]);
            k[kHooks] = ms_of(d[cost::kNative]);
            k[kVuWait] = ms_of(d[cost::kVuWait]);
            k[kDownload] = ms_of(d[cost::kDownloadWait]);
            k[kPresent] = ms_of(d[cost::kPresentWait]);
            k[kPace] = std::max(0.0, ms_of(d[cost::kHostVblank]) - k[kPresent]);
            k[kQuickKeys] = ms_of(d[cost::kQuickKeys]);
            k[kLive] = ms_of(d[cost::kLive]);
            k[kRecFlush] = ms_of(d[cost::kRecFlush]);
            double timed = 0;
            for (int i = 0; i < kHeldUp; ++i) timed += k[i];
            const double rest = std::max(0.0, wall - timed);
            // off the CPU outside the waits we know of (the waits and the disc are off the CPU by themselves)
            const double waits = k[kGsFull] + k[kVuWait] + k[kDownload] + k[kPresent] + k[kPace] + k[kDisc];
            k[kHeldUp] = std::min(rest, std::max(0.0, wall - cpu - waits));
            k[kGame] = rest - k[kHeldUp];
            int big = 0;
            for (int i = 1; i < kKinds; ++i)
                if (k[i] > k[big]) big = i;
            if (late) {
                ++L.late;
                ++L.biggest[big];
                if (wall > L.worst_ms) L.worst_ms = wall, L.worst_frame = g_frames;
            }
            char line[1200];
            std::string t;
            const bool full = L.blocks < kMaxBlocks && (L.last_block == 0 || g_frames - L.last_block > kBurstFrames || !late);
            if (!full) {
                char why[64];
                if (L.blocks >= kMaxBlocks) std::snprintf(why, sizeof why, "%llu blocks written already", static_cast<unsigned long long>(kMaxBlocks));
                else std::snprintf(why, sizeof why, "near frame %llu's", static_cast<unsigned long long>(L.last_block));
                std::snprintf(line, sizeof line, "%s  stutter frame %llu: %.1f ms, CPU %.1f; biggest: %s %.1f ms (one line: %s)\n", quick::stamp().c_str(),
                              static_cast<unsigned long long>(g_frames), wall, cpu, kKindNames[big], k[big], why);
                t = line;
            } else {
                ++L.blocks;
                if (late)
                    std::snprintf(line, sizeof line, "%s  stutter frame %llu: %.1f ms (over %.0f), the emulation thread's CPU %.1f ms: %s%s\n", quick::stamp().c_str(),
                                  static_cast<unsigned long long>(g_frames), wall, L.limit, cpu, cpu < wall * 0.6 ? "held up (waiting or off the CPU)" : "busy",
                                  presenter ? "; the presenter saw a hitch too" : "");
                else
                    std::snprintf(line, sizeof line, "%s  stutter frame %llu: the presenter's hitch (%u, gap %.1f ms); this frame %.1f ms, CPU %.1f ms\n", quick::stamp().c_str(),
                                  static_cast<unsigned long long>(g_frames), presenter, gap, wall, cpu);
                t = line;
                t += "    recording: " + recording_text() + "\n";
                t += "    frames before (wall / CPU ms):";
                for (unsigned i = 0; i < 3; ++i) {
                    if (i >= L.recent_n) break;
                    const Recent &r = L.recent[(L.recent_n - 1 - i) % 3];
                    std::snprintf(line, sizeof line, "%s %llu %.1f / %.1f", i ? "," : "", static_cast<unsigned long long>(r.frame), r.wall, r.cpu);
                    t += line;
                }
                t += L.recent_n ? "\n" : " none\n";
                std::snprintf(line, sizeof line,
                              "    parts (ms): IOP %.1f, sound %.1f, disc %.1f (%llu reads), native hooks %.1f; waits: GS queue full %.1f, VU thread %.1f, GS download %.1f, "
                              "present %.1f, pacing %.1f; quick keys %.1f, ee-live %.1f, recording flush %.1f; game code %.1f, held up (off the CPU) %.1f; biggest: %s\n",
                              k[kIop], k[kSound], k[kDisc], static_cast<unsigned long long>(cost::g_count[cost::kDisc] - L.disc_reads), k[kHooks], k[kGsFull], k[kVuWait],
                              k[kDownload], k[kPresent], k[kPace], k[kQuickKeys], k[kLive], k[kRecFlush], k[kGame], k[kHeldUp], kKindNames[big]);
                t += line;
                t += "    hooks (own ms, calls): " + hook_frame_top(5) + "\n";
                t += "    beside it: " + beside_text(worker_jobs) + "\n";
                t += drawing_side_text();
                t += "    the game:\n" + game_text();
            }
            write(t);
            L.last_block = g_frames;
            wrote = true;
        }
        L.recent[L.recent_n % 3] = {g_frames, static_cast<float>(wall), static_cast<float>(cpu)};
        ++L.recent_n;
    }
    std::copy(std::begin(cost::g_ns), std::end(cost::g_ns), L.ns);
    L.disc_reads = cost::g_count[cost::kDisc];
    // the next frame starts now; after a block, once it is written (writing it is not the next frame's)
    L.mark = wrote ? Clock::now() : now;
    L.mark_cpu = wrote ? hitch::thread_cpu_ms() : cpu_now;
}

// the run's end (run(), the emulation thread): one summary line, in the file and the log
void run_ends() {
    Log &L = g_log;
    if (!L.on) return;
    std::string most = "none";
    std::uint64_t counts[kKinds];
    std::copy(std::begin(L.biggest), std::end(L.biggest), counts);
    for (int rank = 0; rank < 2; ++rank) {
        int best = 0;
        for (int i = 1; i < kKinds; ++i)
            if (counts[i] > counts[best]) best = i;
        if (!counts[best]) break;
        char part[120];
        std::snprintf(part, sizeof part, "%s%s (%llu)", rank ? ", then " : "", kKindNames[best], static_cast<unsigned long long>(counts[best]));
        most = rank ? most + part : std::string(part);
        counts[best] = 0;
    }
    char line[600];
    std::snprintf(line, sizeof line, "the run ended at frame %llu: %llu frame(s) over %.0f ms (worst %.1f ms at frame %llu), %llu visible hitch(es) from the presenter; "
                  "the biggest part of a late frame most often: %s",
                  static_cast<unsigned long long>(g_frames), static_cast<unsigned long long>(L.late), L.limit, L.worst_ms, static_cast<unsigned long long>(L.worst_frame),
                  static_cast<unsigned long long>(L.presenter), most.c_str());
    std::fprintf(stderr, "[stutter] %s\n", line);
    write("# " + quick::stamp() + ": " + line + "\n");
}

}  // namespace stutter

void stutter_log_window() {
    if (std::getenv("PS2_STUTTER_LOG") || stutter::g_log.on) return;  // set: the Log read it (=0: off)
    if (!quick::hitch_file_on() || !quick::hitch_file_default()) return;  // no file, or the benchmark's own file
    stutter::g_log.switch_on(25.0);
}

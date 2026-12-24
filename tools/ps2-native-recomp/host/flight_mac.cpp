// The flight recorder on macOS (PS2_FLIGHT=1, or =<ms> the slow frame's length), as on Windows (flight_win.cpp: the files and their readers are
// the same): the busy threads' stacks PS2_FLIGHT_HZ times a second (250), a file per slow frame (states/flight_*.txt,
// scripts/flight_report.py), the whole run by place and phase (states/flight_profile_*.txt, scripts/flight_profile.py), rewritten every 5 s.
//
// A thread is suspended, its registers read and its frame pointers followed (Apple's compilers and ours keep them), and resumed. Nothing that
// can take a lock runs while it stands still: it may hold that lock.

#include "flight_win.hpp"

#include "ps2/flight.hpp"
#include "ps2/system.hpp"

#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach_init.h>
#include <mach/mach_port.h>
#include <mach/task.h>
#include <mach/thread_act.h>
#include <mach/thread_info.h>
#include <pthread.h>
#include <pthread/qos.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <vector>

extern "C" int mach_vm_deallocate(unsigned, std::uint64_t, std::uint64_t);

namespace {

using Tid = std::uint32_t;
constexpr int kDepth = 24;
constexpr std::uint32_t kSlots = 1u << 14;

struct Sample {
    std::int64_t ns = 0;
    Tid tid = 0;
    int count = 0;
    std::uintptr_t pc[kDepth];
};
struct Thread {
    Tid tid = 0;  // pthread_threadid_np's (the events': launch_mac.cpp ps2_flight_thread_id)
    thread_act_t port = 0;
    std::uintptr_t stack_top = 0;
    std::uint64_t cpu = 0;  // us
    bool busy = true, seen = true;
    std::string name;
};

std::vector<Sample> g_ring;
std::uint32_t g_next = 0;
std::uintptr_t g_own_lo = 0, g_own_hi = 0;  // the program's own code
const std::vector<Thread> *g_threads = nullptr;
pthread_t g_window_thread = nullptr;

std::string name_of(Tid tid) {
    if (g_threads)
        for (const Thread &t : *g_threads)
            if (t.tid == tid && !t.name.empty()) return t.name;
    return "-";
}

std::uint64_t cpu_of(thread_act_t port) {
    thread_basic_info_data_t info{};
    mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
    if (thread_info(port, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &n) != KERN_SUCCESS) return 0;
    return static_cast<std::uint64_t>(info.user_time.seconds + info.system_time.seconds) * 1000000u + static_cast<std::uint64_t>(info.user_time.microseconds + info.system_time.microseconds);
}

void list_threads(std::vector<Thread> &threads, double seconds) {
    for (Thread &t : threads) t.seen = false;
    thread_act_array_t ports = nullptr;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &ports, &count) != KERN_SUCCESS) return;
    const thread_act_t self = pthread_mach_thread_np(pthread_self());
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        const thread_act_t port = ports[i];
        const auto old = std::find_if(threads.begin(), threads.end(), [&](const Thread &t) { return t.port == port; });
        if (old != threads.end()) {  // (known: the list's own right on it is enough, this one goes back)
            const std::uint64_t cpu = cpu_of(port);
            old->busy = static_cast<double>(cpu - old->cpu) / 1e6 > 0.02 * seconds, old->cpu = cpu, old->seen = true;
            mach_port_deallocate(mach_task_self(), port);
            continue;
        }
        Thread t;
        t.port = port;
        thread_identifier_info_data_t id{};
        mach_msg_type_number_t n = THREAD_IDENTIFIER_INFO_COUNT;
        const pthread_t p = port == self ? nullptr : pthread_from_mach_thread_np(port);
        if (!p || thread_info(port, THREAD_IDENTIFIER_INFO, reinterpret_cast<thread_info_t>(&id), &n) != KERN_SUCCESS) {
            mach_port_deallocate(mach_task_self(), port);
            continue;
        }
        t.tid = static_cast<Tid>(id.thread_id), t.stack_top = reinterpret_cast<std::uintptr_t>(pthread_get_stackaddr_np(p)), t.cpu = cpu_of(port);
        char name[64] = {};
        if (pthread_getname_np(p, name, sizeof name) == 0) t.name = name;
        if (p == g_window_thread) t.name = "window";
        threads.push_back(t);
    }
    mach_vm_deallocate(mach_task_self(), reinterpret_cast<std::uint64_t>(ports), count * sizeof *ports);
    for (const Thread &t : threads)
        if (!t.seen) mach_port_deallocate(mach_task_self(), t.port);
    threads.erase(std::remove_if(threads.begin(), threads.end(), [](const Thread &t) { return !t.seen; }), threads.end());
}

bool sample(const Thread &t) {
    std::uintptr_t pc = 0, sp = 0, fp = 0, link = 0, frames[kDepth];
    int n = 0;
    if (thread_suspend(t.port) != KERN_SUCCESS) return false;
#if defined(__aarch64__)
    arm_thread_state64_t s{};
    mach_msg_type_number_t words = ARM_THREAD_STATE64_COUNT;
    const bool ok = thread_get_state(t.port, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&s), &words) == KERN_SUCCESS;
    pc = s.__pc, sp = s.__sp, fp = s.__fp, link = s.__lr;
#else
    x86_thread_state64_t s{};
    mach_msg_type_number_t words = x86_THREAD_STATE64_COUNT;
    const bool ok = thread_get_state(t.port, x86_THREAD_STATE64, reinterpret_cast<thread_state_t>(&s), &words) == KERN_SUCCESS;
    pc = s.__rip, sp = s.__rsp, fp = s.__rbp;
#endif
    if (ok)
        while (n < kDepth - 2 && fp >= sp && fp + 16 <= t.stack_top && !(fp & 7u)) {  // (its stack from sp up is there to read)
            const auto *at = reinterpret_cast<const std::uintptr_t *>(fp);
            if (!at[1]) break;
            frames[n++] = at[1];
            if (at[0] <= fp) break;
            fp = at[0];
        }
    thread_resume(t.port);
    if (!ok || !pc) return false;
    const auto place = [](std::uintptr_t a) { return a & 0x00007FFFFFFFFFFFull; };  // (without a system library's pointer signature)
    Sample &out = g_ring[g_next++ & (kSlots - 1)];
    out.ns = ps2::flight::now_ns(), out.tid = t.tid, out.count = 0;
    out.pc[out.count++] = place(pc);
    // a system call's stub has no frame: its caller is in the link register
    if (link && (pc < g_own_lo || pc >= g_own_hi) && (!n || place(link) != place(frames[0]))) out.pc[out.count++] = place(link);
    for (int i = 0; i < n; ++i) out.pc[out.count++] = place(frames[i]);
    return true;
}

// --- names --------------------------------------------------------------------------------------------------------------
// the program's and the libraries' code (the linked address of a place: place - lo + linked), then each library place's name
void write_places(std::FILE *f, const std::vector<std::uintptr_t> &places) {
    for (std::uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const auto *h = reinterpret_cast<const mach_header_64 *>(_dyld_get_image_header(i));
        const char *path = _dyld_get_image_name(i);
        if (!h || h->magic != MH_MAGIC_64) continue;
        const char *at = reinterpret_cast<const char *>(h + 1);
        for (std::uint32_t c = 0; c < h->ncmds; ++c) {
            const auto *command = reinterpret_cast<const load_command *>(at);
            at += command->cmdsize;
            const auto *seg = reinterpret_cast<const segment_command_64 *>(command);
            if (command->cmd != LC_SEGMENT_64 || std::strcmp(seg->segname, "__TEXT") != 0) continue;
            const std::uintptr_t lo = seg->vmaddr + static_cast<std::uintptr_t>(_dyld_get_image_vmaddr_slide(i)), hi = lo + seg->vmsize;
            const bool own = h->filetype == MH_EXECUTE;
            if (own) g_own_lo = lo, g_own_hi = hi;
            const char *file = path ? std::strrchr(path, '/') : nullptr;  // (the file's name alone: no folder of the user's)
            if (f && (own || std::any_of(places.begin(), places.end(), [&](std::uintptr_t a) { return a >= lo && a < hi; })))
                std::fprintf(f, "map %llx-%llx r-xp %llx 0 0 %s\n", static_cast<unsigned long long>(lo), static_cast<unsigned long long>(hi), static_cast<unsigned long long>(seg->vmaddr),
                             own ? "/ps2run" : file ? file : "/?");
        }
    }
    for (const std::uintptr_t a : places) {
        Dl_info info{};
        if (!f || (a >= g_own_lo && a < g_own_hi) || !dladdr(reinterpret_cast<const void *>(a), &info)) continue;
        const char *file = info.dli_fname ? std::strrchr(info.dli_fname, '/') : nullptr;
        std::string symbol = info.dli_sname ? info.dli_sname : "?";
        std::replace(symbol.begin(), symbol.end(), ' ', '_');  // (Objective-C's names)
        std::fprintf(f, "name %llx %s:%s\n", static_cast<unsigned long long>(a), file ? file + 1 : "?", symbol.c_str());
    }
}

// --- the whole run, by phase, thread and place ---------------------------------------------------------------------------
struct Count {
    std::uint32_t top = 0, in = 0;  // where the thread was; anywhere on its stack
};
struct Phase {
    std::map<Tid, std::uint32_t> samples;
    std::map<std::pair<Tid, std::uintptr_t>, Count> places;
    std::uint64_t frames = 0;
};
std::map<std::string, Phase> g_phases;

void count(const Sample &s, Phase &p) {
    ++p.samples[s.tid];
    for (int i = 0; i < s.count; ++i) {
        if (std::find(s.pc, s.pc + i, s.pc[i]) != s.pc + i) continue;
        Count &c = p.places[{s.tid, s.pc[i]}];
        ++c.in;
        if (i == 0) ++c.top;
    }
}

void write_profile(const std::string &path, int hz) {
    std::FILE *f = std::fopen((path + ".part").c_str(), "w");
    if (!f) return;
    std::fprintf(f, "# flight recorder: the whole run by phase, thread and place; %d samples a second of each busy thread (scripts/flight_profile.py)\n", hz);
    std::vector<std::uintptr_t> places;
    for (const auto &[name, p] : g_phases) {
        std::fprintf(f, "phase %llu %s\n", static_cast<unsigned long long>(p.frames), name.c_str());
        for (const auto &[tid, n] : p.samples) std::fprintf(f, "thread %u %u %s\n", tid, n, name_of(tid).c_str());
        for (const auto &[key, c] : p.places) std::fprintf(f, "p %u %llx %u %u\n", key.first, static_cast<unsigned long long>(key.second), c.top, c.in), places.push_back(key.second);
    }
    std::sort(places.begin(), places.end());
    places.erase(std::unique(places.begin(), places.end()), places.end());
    write_places(f, places);
    std::fclose(f);
    std::error_code error;
    std::filesystem::rename(path + ".part", path, error);
}

std::string stamp() {
    char s[32];
    const std::time_t t = std::time(nullptr);
    std::strftime(s, sizeof s, "%Y-%m-%d_%H-%M-%S", std::localtime(&t));
    return s;
}

void write_frame(std::uint64_t frame, double ms, std::int64_t from, std::int64_t to, const std::vector<Thread> &threads) {
    char path[160];
    std::snprintf(path, sizeof path, "states/flight_%s_f%06llu_f.txt", stamp().c_str(), static_cast<unsigned long long>(frame));
    std::FILE *f = std::fopen(path, "w");
    if (!f) return;
    std::fprintf(f, "# flight recorder: frame %llu took %.1f ms; samples from 30 ms before it to its end; times in ms from the frame's start\n# phase: %s\n",
                 static_cast<unsigned long long>(frame), ms, ps2::flight::phase());
    for (const Thread &t : threads) std::fprintf(f, "thread %u %s\n", t.tid, t.name.empty() ? (t.busy ? "busy thread" : "idle thread") : t.name.c_str());
    std::vector<std::uintptr_t> places;
    for (std::uint32_t k = 0; k < kSlots; ++k) {
        const Sample &s = g_ring[(g_next + k) & (kSlots - 1)];
        if (!s.tid || s.ns < from - 30000000 || s.ns > to) continue;
        std::fprintf(f, "s %.2f %u 0 0", static_cast<double>(s.ns - from) / 1e6, s.tid);  // (two places the Linux handler has first)
        for (int i = 0; i < s.count; ++i) std::fprintf(f, " %llx", static_cast<unsigned long long>(s.pc[i])), places.push_back(s.pc[i]);
        std::fputc('\n', f);
    }
    struct Out {
        std::FILE *f;
        std::int64_t from;
    } out{f, from};
    ps2::flight::each(from - 30000000, to, [](const ps2::flight::Event &e, void *p) {
        const Out &o = *static_cast<Out *>(p);
        std::fprintf(o.f, "e %.2f %d %s %.3f %.3f %s\n", static_cast<double>(e.ns - o.from) / 1e6, e.tid, ps2::flight::channel_name(e.channel), e.a, e.b, e.tag[0] ? e.tag : "-");
    }, &out);
    std::sort(places.begin(), places.end());
    places.erase(std::unique(places.begin(), places.end()), places.end());
    write_places(f, places);
    std::fclose(f);
    std::fprintf(stderr, "[flight] frame %llu took %.1f ms: %s (scripts/flight_report.py)\n", static_cast<unsigned long long>(frame), ms, path);
}

void run(int over_ms, int hz) {
    pthread_setname_np("flight recorder");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    g_ring.assign(kSlots, Sample{});
    std::error_code error;
    std::filesystem::create_directories("states", error);
    write_places(nullptr, {});  // (where the program's own code is)
    const std::string profile = "states/flight_profile_" + stamp() + ".txt";
    std::fprintf(stderr, "[flight] PS2_FLIGHT: the busy threads' stacks %d times a second; a frame over %d ms is written to states/flight_*.txt, the run to %s\n", hz, over_ms, profile.c_str());
    ps2::flight::start();
    std::vector<Thread> threads;
    list_threads(threads, 1.0);
    g_threads = &threads;
    std::int64_t listed = ps2::flight::now_ns(), written = listed, frame_from = listed, next = listed, last_frame_file = 0;
    std::uint64_t seen = ps2::frames_run();
    int files = 0;
    for (unsigned tick = 0;; ++tick) {
        next += 1000000000ll / hz;
        if (const std::int64_t now = ps2::flight::now_ns(); next > now) std::this_thread::sleep_for(std::chrono::nanoseconds(next - now));
        else next = now;
        const char *const name = ps2::flight::phase();
        Phase &phase = g_phases[name ? name : "?"];
        for (const Thread &t : threads)
            if ((t.busy || (tick & 31u) == 0) && sample(t) && t.busy) count(g_ring[(g_next - 1) & (kSlots - 1)], phase);
        const std::int64_t at = ps2::flight::now_ns();
        if (const std::uint64_t frame = ps2::frames_run(); frame != seen) {
            const double ms = static_cast<double>(at - frame_from) / 1e6;
            phase.frames += frame - seen;
            if (ms > over_ms && files < 40 && at - last_frame_file > 1000000000ll) ++files, last_frame_file = at, write_frame(seen, ms, frame_from, at, threads);
            seen = frame, frame_from = ps2::flight::now_ns();
        }
        if (at - listed > 1000000000ll) list_threads(threads, static_cast<double>(at - listed) / 1e9), listed = at;
        if (at - written > 5000000000ll) write_profile(profile, hz), written = ps2::flight::now_ns(), next = written, frame_from = written;
    }
}

}  // namespace

void start_flight_recorder() {
    const char *v = std::getenv("PS2_FLIGHT"), *h = std::getenv("PS2_FLIGHT_HZ");
    if (!v || !*v || *v == '0') return;
    const int over = std::atoi(v) > 1 ? std::atoi(v) : 30, hz = h && *h ? std::clamp(std::atoi(h), 20, 1000) : 250;
    g_window_thread = pthread_self();  // (started from the thread that draws)
    std::thread(run, over, hz).detach();
}

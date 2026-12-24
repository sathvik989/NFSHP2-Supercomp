// The flight recorder on Windows (PS2_FLIGHT=1, or =<ms> the slow frame's length; the Linux one is in window.cpp, the event ring is
// ps2/flight.hpp): the busy threads' stacks PS2_FLIGHT_HZ times a second (250), a file per slow frame in the same format
// (states/flight_*.txt, scripts/flight_report.py), and the whole run counted by place and phase (states/flight_profile_*.txt,
// scripts/flight_profile.py), rewritten every 5 s. Off unless asked: stopping a thread costs more here than a signal does on Linux.
//
// A thread is suspended, its registers and the top of its stack copied, and resumed; the copy is unwound afterwards. Nothing that can take
// a lock runs while it stands still: it may hold that lock.

#include "flight_win.hpp"

#include "ps2/flight.hpp"
#include "ps2/system.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <timeapi.h>
#include <tlhelp32.h>
#include <winternl.h>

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
#include <unordered_map>
#include <vector>

namespace {

constexpr int kDepth = 24;
constexpr std::uint32_t kSlots = 1u << 14;
constexpr std::size_t kRoom = 4u << 20, kCopy = 48u << 10;  // the copy's room (zeros after it: a frame larger than the copy reads those)

struct Sample {
    std::int64_t ns = 0;
    DWORD tid = 0;
    int count = 0;
    std::uintptr_t pc[kDepth];
};
struct Thread {
    DWORD tid = 0;
    HANDLE handle = nullptr;
    std::uintptr_t stack_top = 0;
    std::uint64_t cpu = 0;  // 100 ns units
    bool busy = true, seen = true;
};

std::vector<Sample> g_ring;
std::uint32_t g_next = 0;
char *g_room = nullptr;

std::uint64_t cpu_of(HANDLE h) {
    FILETIME a, b, kernel, user;
    if (!GetThreadTimes(h, &a, &b, &kernel, &user)) return 0;
    const auto wide = [](const FILETIME &t) { return (static_cast<std::uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    return wide(kernel) + wide(user);
}

std::uintptr_t stack_top_of(HANDLE h) {
    struct Basic {  // THREAD_BASIC_INFORMATION
        LONG status;
        void *teb;
        void *process, *thread;
        ULONG_PTR affinity;
        LONG priority, base_priority;
    } basic{};
    using Query = LONG(WINAPI *)(HANDLE, int, void *, ULONG, ULONG *);
    static const auto query = reinterpret_cast<Query>(reinterpret_cast<void *>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread")));
    if (!query || query(h, 0, &basic, sizeof basic, nullptr) < 0 || !basic.teb) return 0;
    return reinterpret_cast<std::uintptr_t>(static_cast<const NT_TIB *>(basic.teb)->StackBase);
}

void list_threads(std::vector<Thread> &threads, double seconds) {
    for (Thread &t : threads) t.seen = false;
    const DWORD self = GetCurrentThreadId(), process = GetCurrentProcessId();
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 e{};
    e.dwSize = sizeof e;
    for (BOOL more = Thread32First(snap, &e); more; more = Thread32Next(snap, &e)) {
        if (e.th32OwnerProcessID != process || e.th32ThreadID == self) continue;
        const auto old = std::find_if(threads.begin(), threads.end(), [&](const Thread &t) { return t.tid == e.th32ThreadID; });
        if (old != threads.end()) {
            const std::uint64_t cpu = cpu_of(old->handle);
            old->busy = static_cast<double>(cpu - old->cpu) / 1e7 > 0.02 * seconds, old->cpu = cpu, old->seen = true;
            continue;
        }
        Thread t;
        t.tid = e.th32ThreadID;
        t.handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, t.tid);
        if (!t.handle) continue;
        t.stack_top = stack_top_of(t.handle), t.cpu = cpu_of(t.handle);
        if (t.stack_top) threads.push_back(t);
        else CloseHandle(t.handle);
    }
    CloseHandle(snap);
    for (const Thread &t : threads)
        if (!t.seen) CloseHandle(t.handle);
    threads.erase(std::remove_if(threads.begin(), threads.end(), [](const Thread &t) { return !t.seen; }), threads.end());
}

int unwind(CONTEXT c, std::uintptr_t from, std::size_t size, const char *copy, std::uintptr_t *pc) {
    // a register that points into the copied stack points into the copy
    const auto move = [&](DWORD64 &r) { if (r >= from && r < from + size) r = r - from + reinterpret_cast<std::uintptr_t>(copy); };
    const auto move_all = [&] { for (DWORD64 *r : {&c.Rsp, &c.Rbp, &c.Rbx, &c.Rsi, &c.Rdi, &c.R12, &c.R13, &c.R14, &c.R15}) move(*r); };
    const std::uintptr_t lo = reinterpret_cast<std::uintptr_t>(copy), hi = lo + size;
    int n = 0;
    pc[n++] = c.Rip;
    move_all();
    while (n < kDepth && c.Rsp >= lo && c.Rsp + 8 <= hi) {
        DWORD64 base = 0;
        if (PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &base, nullptr)) {
            // a function with a frame register is unwound from that register: it must be in the copy (a place in the middle of a
            // prologue or of a library's own assembly has anything in it, and the unwinder reads what it points to)
            const auto *info = reinterpret_cast<const std::uint8_t *>(base + f->UnwindData);
            if (const int reg = info[3] & 15; reg) {
                const DWORD64 v = (&c.Rax)[reg];
                if (v < lo || v + 256 > hi) break;
            }
            void *handler = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &handler, &frame, nullptr);
            move_all();
        } else {  // a leaf: the return address on top
            c.Rip = *reinterpret_cast<const DWORD64 *>(c.Rsp), c.Rsp += 8;
        }
        if (!c.Rip) break;
        pc[n++] = c.Rip;
    }
    return n;
}

bool sample(const Thread &t) {
    CONTEXT c{};
    c.ContextFlags = CONTEXT_FULL;
    std::size_t size = 0;
    std::uintptr_t from = 0;
    char *copy = nullptr;
    if (SuspendThread(t.handle) == static_cast<DWORD>(-1)) return false;
    if (GetThreadContext(t.handle, &c) && c.Rsp < t.stack_top && t.stack_top - c.Rsp < (64u << 20)) {
        from = c.Rsp, size = std::min<std::size_t>(kCopy, t.stack_top - from);
        copy = g_room + (from & 63u);  // (the same alignment)
        std::memcpy(copy, reinterpret_cast<const void *>(from), size);
    }
    ResumeThread(t.handle);
    if (!size) return false;
    Sample &s = g_ring[g_next++ & (kSlots - 1)];
    s.ns = ps2::flight::now_ns(), s.tid = t.tid;
    s.count = unwind(c, from, size, copy, s.pc);
    return true;
}

// --- names --------------------------------------------------------------------------------------------------------------
struct Module {
    std::uintptr_t lo = 0, hi = 0;
    std::uint64_t linked = 0;  // the image base in the file: what a symbol reader counts from
    std::string path;
    bool own = false;
    std::vector<std::pair<std::uint32_t, std::string>> exports;
};
std::vector<Module> modules() {
    std::vector<Module> out;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return out;
    MODULEENTRY32 e{};
    e.dwSize = sizeof e;
    const HMODULE program = GetModuleHandleA(nullptr);
    for (BOOL more = Module32First(snap, &e); more; more = Module32Next(snap, &e)) {
        Module m;
        m.lo = reinterpret_cast<std::uintptr_t>(e.modBaseAddr), m.hi = m.lo + e.modBaseSize, m.path = e.szExePath, m.own = e.hModule == program;
        if (std::FILE *f = std::fopen(e.szExePath, "rb")) {
            unsigned char head[4096] = {};
            const std::size_t n = std::fread(head, 1, sizeof head, f);
            std::fclose(f);
            std::uint32_t pe = 0;
            if (n > 0x40) std::memcpy(&pe, head + 0x3C, 4);
            if (pe && pe + 24 + 32 <= n) std::memcpy(&m.linked, head + pe + 24 + 24, 8);
        }
        const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(m.lo + reinterpret_cast<const IMAGE_DOS_HEADER *>(m.lo)->e_lfanew);
        const IMAGE_DATA_DIRECTORY &d = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (!m.own && d.VirtualAddress && d.Size) {
            const auto *x = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY *>(m.lo + d.VirtualAddress);
            const auto *names = reinterpret_cast<const std::uint32_t *>(m.lo + x->AddressOfNames), *places = reinterpret_cast<const std::uint32_t *>(m.lo + x->AddressOfFunctions);
            const auto *index = reinterpret_cast<const std::uint16_t *>(m.lo + x->AddressOfNameOrdinals);
            for (std::uint32_t i = 0; i < x->NumberOfNames; ++i) m.exports.emplace_back(places[index[i]], reinterpret_cast<const char *>(m.lo + names[i]));
            std::sort(m.exports.begin(), m.exports.end());
        }
        out.push_back(std::move(m));
    }
    CloseHandle(snap);
    return out;
}
// the module lines (the linked address of a place: place - lo + linked), then each library place's nearest export
void write_places(std::FILE *f, const std::vector<std::uintptr_t> &places) {
    const std::vector<Module> all = modules();
    for (const Module &m : all)
        std::fprintf(f, "map %llx-%llx r-xp %llx 0 0 %s\n", static_cast<unsigned long long>(m.lo), static_cast<unsigned long long>(m.hi), static_cast<unsigned long long>(m.linked),
                     m.own ? "/ps2run" : m.path.c_str());
    for (const std::uintptr_t a : places)
        for (const Module &m : all) {
            if (a < m.lo || a >= m.hi || m.own) continue;
            const auto it = std::upper_bound(m.exports.begin(), m.exports.end(), static_cast<std::uint32_t>(a - m.lo), [](std::uint32_t v, const auto &e) { return v < e.first; });
            const std::string file = m.path.substr(m.path.find_last_of("\\/") + 1);
            std::fprintf(f, "name %llx %s:%s\n", static_cast<unsigned long long>(a), file.c_str(), it == m.exports.begin() ? "?" : std::prev(it)->second.c_str());
        }
}

// --- the whole run, by phase, thread and place ---------------------------------------------------------------------------
struct Count {
    std::uint32_t top = 0, in = 0;  // where the thread was; anywhere on its stack
};
struct Phase {
    std::map<DWORD, std::uint32_t> samples;
    std::map<std::pair<DWORD, std::uintptr_t>, Count> places;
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
        for (const auto &[tid, n] : p.samples) std::fprintf(f, "thread %lu %u\n", tid, n);
        for (const auto &[key, c] : p.places) std::fprintf(f, "p %lu %llx %u %u\n", key.first, static_cast<unsigned long long>(key.second), c.top, c.in), places.push_back(key.second);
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
    for (const Thread &t : threads) std::fprintf(f, "thread %lu %s thread\n", t.tid, t.busy ? "busy" : "idle");
    std::vector<std::uintptr_t> places;
    for (std::uint32_t k = 0; k < kSlots; ++k) {
        const Sample &s = g_ring[(g_next + k) & (kSlots - 1)];
        if (!s.tid || s.ns < from - 30000000 || s.ns > to) continue;
        std::fprintf(f, "s %.2f %lu 0 0", static_cast<double>(s.ns - from) / 1e6, s.tid);  // (two places the Linux handler has first)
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
    timeBeginPeriod(1);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    g_ring.assign(kSlots, Sample{});
    g_room = static_cast<char *>(VirtualAlloc(nullptr, kRoom, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!g_room) return;
    std::error_code error;
    std::filesystem::create_directories("states", error);
    const std::string profile = "states/flight_profile_" + stamp() + ".txt";
    std::fprintf(stderr, "[flight] PS2_FLIGHT: the busy threads' stacks %d times a second; a frame over %d ms is written to states/flight_*.txt, the run to %s\n", hz, over_ms, profile.c_str());
    ps2::flight::start();
    std::vector<Thread> threads;
    list_threads(threads, 1.0);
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
    std::thread(run, over, hz).detach();
}

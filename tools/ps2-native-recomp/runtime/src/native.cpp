#include "ps2/fpmode.hpp"
#include "ps2/native.hpp"
#include "ps2/generated.hpp"
#include "load_stats.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <cstring>
#include <string>
#include <unordered_map>

namespace ps2 {

namespace {

struct Native {
    const char *name;
    NativeHandler handler;
    bool enabled;
    std::uint32_t id;  // PS2_HOOK_PROFILE's slot
};

// PS2_HOOK_PROFILE=1 (H35; on with PS2_TICK_PROFILE too): each native handler's own time on the emulation thread
// (a handler's time minus the handlers it reaches through guest calls), per frame: calls and ms per hook. The frames
// over PS2_TICK_PROFILE's limit print their top hooks; every 1200 frames (and at the end) a table of each hook's
// calls per frame and own ms per frame: average, p99, worst. Off: one test per hook call.
// The stutter log (H68, stutter.inc) keeps the same per-frame times in every window run, sampled to stay cheap: a hook's
// first kTimeAll calls of a frame are timed, after that one call in kSampleEvery (ClassifyAABB's ~3500 calls a frame
// would cost ~80 us of clock reads timed all), and its own time is the timed calls' scaled to all of them; a call that
// is not timed counts as the hook's average call of the last frame in the time of the handler around it.
struct HookStats {
    const char *name = "";
    std::uint64_t frame_ns = 0, frame_calls = 0, total_calls = 0;  // frame_ns: in ticks while the frame runs, then ns
    std::uint64_t frame_timed = 0;                                  // calls timed this frame
    std::uint64_t avg_ticks = 0;                                    // own time of an average call (the last frame that timed one)
    std::vector<float> per_frame_ms;  // since the last table
};
constexpr std::uint64_t kTimeAll = 64, kSampleEvery = 16;
std::vector<HookStats> &hook_stats() {
    static std::vector<HookStats> v;
    return v;
}
bool hook_profile_on() {
    static const bool on = [] {
        const char *a = std::getenv("PS2_HOOK_PROFILE"), *b = std::getenv("PS2_TICK_PROFILE"), *c = std::getenv("NFS_TICK_PROFILE");
        return (a && *a == '1') || (b && *b) || (c && *c);
    }();
    return on;
}
// 0: no hook times (PS2_LATE_LOG's whole-handler timer only); 1: every call (PS2_HOOK_PROFILE); 2: sampled (the stutter log)
int g_hook_timing = -1;
inline int hook_timing() {
    if (g_hook_timing < 0) g_hook_timing = hook_profile_on() ? 1 : cost::g_hook_frames ? 2 : 0;
    return g_hook_timing;
}
std::uint64_t g_child_ns = 0;  // own time of the handlers called inside the running one (in ticks)

using cost::ticks;  // the hook clock: the TSC on x86-64 (clock_gettime was 8 % of the samples), see load_stats.hpp

// Function-local so handlers registering from other translation units' static initialisers find it constructed.
std::unordered_map<std::uint32_t, Native> &table() {
    static std::unordered_map<std::uint32_t, Native> natives;
    return natives;
}

// PS2_NATIVE_OFF: "all", or comma-separated hex addresses and/or handler names.
bool switched_off(std::uint32_t pc, const char *name) {
    const char *off = std::getenv("PS2_NATIVE_OFF");
    if (!off || !*off) return false;
    if (std::strcmp(off, "all") == 0) return true;
    std::string list(off);
    std::size_t at = 0;
    while (at <= list.size()) {
        const std::size_t comma = list.find(',', at);
        const std::string item = list.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        if (!item.empty()) {
            if (item == name) return true;
            char *end = nullptr;
            const unsigned long value = std::strtoul(item.c_str(), &end, 16);
            if (end && *end == '\0' && static_cast<std::uint32_t>(value) == pc) return true;
        }
        if (comma == std::string::npos) break;
        at = comma + 1;
    }
    return false;
}

}

bool register_native(std::uint32_t pc, const char *name, NativeHandler handler) {
    const bool enabled = !switched_off(pc, name);
    std::vector<HookStats> &stats = hook_stats();
    const auto old = table().find(pc);
    const std::uint32_t id = old != table().end() ? old->second.id : static_cast<std::uint32_t>(stats.size());
    if (id == stats.size()) stats.emplace_back();
    stats[id].name = name;
    table()[pc] = Native{name, handler, enabled, id};
    std::fprintf(stderr, "[native] 0x%08X %s%s\n", pc, name, enabled ? "" : " (off: PS2_NATIVE_OFF)");
    return true;
}

bool native_enabled(std::uint32_t pc) {
    const auto it = table().find(pc);
    return it != table().end() && it->second.enabled;
}

namespace {
thread_local int g_no_unwind = 0;
std::uint64_t g_unwinds_held = 0;
}

NoUnwind::NoUnwind() { ++g_no_unwind; }
NoUnwind::~NoUnwind() { --g_no_unwind; }
bool unwinding_held() { return g_no_unwind > 0; }
std::uint64_t unwinds_held() { return g_unwinds_held; }
void note_unwind_held() { ++g_unwinds_held; }

bool native_call(Cpu &c, const Native &n) {
    const int timing = hook_timing();
    if (!timing) {
        const cost::Timer timed(cost::kNative);  // PS2_LATE_LOG
        return n.handler(c);
    }
    HookStats &h = hook_stats()[n.id];
    const bool timed = timing == 1 || h.frame_calls < kTimeAll || h.frame_calls % kSampleEvery == 0;
    ++h.frame_calls;
    if (!timed) {
        const bool handled = n.handler(c);
        g_child_ns += h.avg_ticks;  // the handler around this one (if any) leaves out an average call of this one
        return handled;
    }
    const std::uint64_t outer_child = g_child_ns;
    g_child_ns = 0;
    const std::uint64_t t0 = ticks();
    const bool handled = n.handler(c);
    const std::uint64_t ns = ticks() - t0;  // in ticks: turned into ns at the frame's end
    h.frame_ns += ns > g_child_ns ? ns - g_child_ns : 0;
    ++h.frame_timed;
    g_child_ns = outer_child + ns;  // all of this one is a child of the one around it
    return handled;
}

// H37: the hooked functions' entries call this thousands of times a frame (ClassifyAABB alone ~3500): a direct-mapped
// table by address instead of the map's hashed lookup, made at the first call (every handler registers in a static
// initialiser, before the game runs); an address whose slot another took goes through the map as before.
struct FastSlot {
    std::uint32_t pc = 0;
    const Native *native = nullptr;
};
constexpr std::uint32_t kFastSlots = 1024;
const FastSlot *fast_table() {
    static const FastSlot *const slots = [] {
        auto *t = new FastSlot[kFastSlots];
        for (const auto &[pc, n] : table()) {
            FastSlot &f = t[(pc >> 2) & (kFastSlots - 1)];
            if (!f.native) f.pc = pc, f.native = &n;
        }
        return t;
    }();
    return slots;
}

bool native_hook(Cpu &c, std::uint32_t pc) {
    PS2_FPMODE_HOST("native_hook");
    static const bool fast = [] { const char *v = std::getenv("PS2_NATIVE_FAST"); return !(v && *v == '0'); }();  // =0: the map only (H37 off)
    const Native *native = nullptr;
    if (fast) {
        const FastSlot &f = fast_table()[(pc >> 2) & (kFastSlots - 1)];
        if (f.native && f.pc == pc) native = f.native;
    }
    if (!native) {
        const auto found = table().find(pc);
        if (found == table().end()) return false;
        native = &found->second;
    }
    if (!native->enabled) return false;
    return native_call(c, *native);
}

namespace {
void hook_table(std::uint64_t frame) {
    std::vector<HookStats> &stats = hook_stats();
    std::vector<std::size_t> order;
    for (std::size_t i = 0; i < stats.size(); ++i)
        if (!stats[i].per_frame_ms.empty() && stats[i].total_calls) order.push_back(i);
    if (order.empty()) return;
    const auto avg = [&](std::size_t i) {
        double sum = 0;
        for (float v : stats[i].per_frame_ms) sum += v;
        return sum / static_cast<double>(stats[i].per_frame_ms.size());
    };
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return avg(a) > avg(b); });
    std::fprintf(stderr, "[hooks] to frame %llu, %zu frames: own ms per frame (avg / p99 / worst), calls per frame\n",
                 static_cast<unsigned long long>(frame), stats[order[0]].per_frame_ms.size());
    for (std::size_t i : order) {
        std::vector<float> v = stats[i].per_frame_ms;
        std::sort(v.begin(), v.end());
        const double a = avg(i);
        if (a < 0.005 && v.back() < 0.05) continue;
        std::fprintf(stderr, "[hooks]   %-40s %6.3f / %6.3f / %6.3f ms, %7.1f calls\n", stats[i].name, a, v[std::min(v.size() - 1, v.size() * 99 / 100)], v.back(),
                     static_cast<double>(stats[i].total_calls) / static_cast<double>(v.size()));
    }
    for (HookStats &h : stats) h.per_frame_ms.clear(), h.total_calls = 0;
}
}  // namespace

// The end of an emulation-thread frame (system.cpp, before the late log and the stutter log): each hook's own time of
// the frame in ns (scaled up to all its calls when sampled), their sum into the late log's "native handlers"
// (cost::kNative: the own times add up to the outermost handlers' time, so a handler inside another is not counted twice)
void hook_frame_close() {
    if (hook_timing() == 0) return;
    std::uint64_t sum = 0, calls = 0;
    for (HookStats &h : hook_stats()) {
        if (!h.frame_calls) continue;
        if (h.frame_timed) {
            h.avg_ticks = h.frame_ns / h.frame_timed;
            h.frame_ns = cost::to_ns(h.frame_ns) * h.frame_calls / h.frame_timed;
        }
        sum += h.frame_ns;
        calls += h.frame_calls;
    }
    cost::g_ns[cost::kNative] += sum;
    cost::g_count[cost::kNative] += calls;
}

// The stutter log's line of the frame's top hooks (after hook_frame_close, before hook_profile_frame): "name own-ms (calls); ..."
std::string hook_frame_top(int count) {
    std::vector<HookStats> &stats = hook_stats();
    std::vector<std::size_t> order;
    for (std::size_t i = 0; i < stats.size(); ++i)
        if (stats[i].frame_calls) order.push_back(i);
    const std::size_t n = std::min<std::size_t>(order.size(), static_cast<std::size_t>(count));
    std::partial_sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(n), order.end(), [&](std::size_t a, std::size_t b) { return stats[a].frame_ns > stats[b].frame_ns; });
    std::string line;
    char part[160];
    for (std::size_t k = 0; k < n; ++k) {
        std::snprintf(part, sizeof part, "%s%s %.2f (%llu)", k ? "; " : "", stats[order[k]].name, static_cast<double>(stats[order[k]].frame_ns) / 1e6,
                      static_cast<unsigned long long>(stats[order[k]].frame_calls));
        line += part;
    }
    return line.empty() ? std::string("none ran") : line;
}

// After hook_frame_close: the frame's hook times into the history (PS2_HOOK_PROFILE); `slow` frames print their top
// hooks. Then the frame's counts start again (the stutter log's too).
void hook_profile_frame(std::uint64_t frame, bool slow, double cpu_ms) {
    std::vector<HookStats> &stats = hook_stats();
    if (!hook_profile_on()) {
        if (hook_timing() == 2)
            for (HookStats &h : stats) h.frame_ns = h.frame_calls = h.frame_timed = 0;
        return;
    }
    if (slow) {
        std::vector<std::size_t> order;
        double sum = 0;
        for (std::size_t i = 0; i < stats.size(); ++i)
            if (stats[i].frame_calls) order.push_back(i), sum += static_cast<double>(stats[i].frame_ns) / 1e6;
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return stats[a].frame_ns > stats[b].frame_ns; });
        std::string line;
        char part[160];
        std::snprintf(part, sizeof part, "[hooks] frame %llu (cpu %.1f ms): native handlers %.2f ms:", static_cast<unsigned long long>(frame), cpu_ms, sum);
        line += part;
        for (std::size_t k = 0; k < order.size() && k < 8; ++k) {
            std::snprintf(part, sizeof part, " %s %.2f (%llu)%s", stats[order[k]].name, static_cast<double>(stats[order[k]].frame_ns) / 1e6,
                          static_cast<unsigned long long>(stats[order[k]].frame_calls), k + 1 < order.size() && k < 7 ? ";" : "");
            line += part;
        }
        std::fprintf(stderr, "%s\n", line.c_str());
    }
    for (HookStats &h : stats) {
        h.per_frame_ms.push_back(static_cast<float>(static_cast<double>(h.frame_ns) / 1e6));
        h.total_calls += h.frame_calls;
        h.frame_ns = h.frame_calls = h.frame_timed = 0;
    }
    if (frame % 1200 == 0) hook_table(frame);
}

void hook_profile_end(std::uint64_t frame) {
    if (hook_profile_on()) hook_table(frame);
}

}

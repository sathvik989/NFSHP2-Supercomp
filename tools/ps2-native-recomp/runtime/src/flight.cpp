// The flight recorder's event ring: see ps2/flight.hpp.

#include "ps2/flight.hpp"

#include <cstring>
#include <ctime>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif

#if defined(_WIN32)
extern "C" __declspec(dllimport) unsigned long GetCurrentThreadId();
#elif !defined(__linux__)
extern "C" __attribute__((weak)) int ps2_flight_thread_id();
#endif

namespace ps2::flight {

std::atomic<bool> g_on{false};

namespace {
constexpr std::uint32_t kSlots = 1u << 15;
Event *g_ring = nullptr;
std::atomic<std::uint32_t> g_next{0};

std::int32_t thread_id() {
#if defined(__linux__)
    thread_local const std::int32_t tid = static_cast<std::int32_t>(syscall(SYS_gettid));
    return tid;
#elif defined(_WIN32)
    return static_cast<std::int32_t>(GetCurrentThreadId());
#else
    return ps2_flight_thread_id ? ps2_flight_thread_id() : 0;  // (the console's recorder numbers its threads itself: host/ps5.cpp)
#endif
}
}  // namespace

void start() {
    if (!g_ring) g_ring = new Event[kSlots];
    g_on.store(true, std::memory_order_release);
}

std::int64_t now_ns() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<std::int64_t>(t.tv_sec) * 1000000000ll + t.tv_nsec;
}

void note_at(std::int64_t ns, Channel channel, double a, double b, const char *tag) {
    if (!g_ring) return;
    Event &e = g_ring[g_next.fetch_add(1, std::memory_order_relaxed) & (kSlots - 1)];
    e.ready.store(0, std::memory_order_relaxed);
    e.channel = channel, e.tid = thread_id(), e.ns = ns, e.a = a, e.b = b;
    if (tag) std::strncpy(e.tag, tag, sizeof e.tag - 1), e.tag[sizeof e.tag - 1] = 0;
    else e.tag[0] = 0;
    e.ready.store(1, std::memory_order_release);
}

void each(std::int64_t from_ns, std::int64_t to_ns, void (*fn)(const Event &, void *), void *context) {
    if (!g_ring) return;
    const std::uint32_t head = g_next.load(std::memory_order_acquire);
    for (std::uint32_t k = 0; k < kSlots; ++k) {
        const Event &e = g_ring[(head + k) & (kSlots - 1)];  // oldest first
        if (!e.ready.load(std::memory_order_acquire) || e.ns < from_ns || e.ns > to_ns) continue;
        fn(e, context);
    }
}

namespace {
std::atomic<const char *(*)()> g_phase{nullptr};
constexpr int kSwitches = 16;
Switch g_switches[kSwitches];
std::atomic<int> g_switch_count{0};
std::atomic_flag g_switch_lock = ATOMIC_FLAG_INIT;
}

Switch &live_switch(const char *name, const char *area, int initial, int other) {
    while (g_switch_lock.test_and_set(std::memory_order_acquire)) {}
    const int n = g_switch_count.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i)
        if (std::strcmp(g_switches[i].name, name) == 0) return g_switch_lock.clear(std::memory_order_release), g_switches[i];
    Switch &s = g_switches[n < kSwitches ? n : kSwitches - 1];
    if (n < kSwitches) {
        s.name = name, s.area = area, s.initial = initial, s.other = other < 0 ? (initial ? 0 : 1) : other;  // (-1: the opposite)
        s.value.store(initial, std::memory_order_relaxed);
        g_switch_count.store(n + 1, std::memory_order_release);
    }
    g_switch_lock.clear(std::memory_order_release);
    return s;
}
int switch_count() { return g_switch_count.load(std::memory_order_acquire); }
Switch *switch_at(int i) { return i >= 0 && i < switch_count() ? &g_switches[i] : nullptr; }
void set_phase_reader(const char *(*reader)()) { g_phase.store(reader, std::memory_order_release); }
const char *phase() {
    const auto reader = g_phase.load(std::memory_order_acquire);
    return reader ? reader() : "game";
}

const char *channel_name(std::uint8_t channel) {
    static const char *const names[kChannels] = {"frame", "present", "gpu", "alloc", "faults", "clock", "sound", "wait", "drawing", "mark"};
    return channel < kChannels ? names[channel] : "?";
}

}  // namespace ps2::flight

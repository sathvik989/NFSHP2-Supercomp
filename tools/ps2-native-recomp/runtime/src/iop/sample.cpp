// PS2_IOP_SAMPLE=<file> (H125 step 5): where the host's time goes while the IOP runs. A sampling thread signals the thread
// that runs the IOP (iop::run) every 50 us of wall time (a CPU-time timer only fires at the scheduler's tick); while it is
// inside iop::run the interrupted instruction's address is kept. At the end the addresses (relative to the executable's load address) go to <file>, one per line, for
// scripts/host_samples.py (names them with nm). Leaf addresses only: a sample in memcpy counts for memcpy.
#include "iop.hpp"

#ifndef __linux__  // (signals + the context's registers: Linux only; nothing on the PS5 build - H145)
namespace ps2::iop::sample {
void begin() {}
void end() {}
void write() {}
}  // namespace ps2::iop::sample
#else

#include <dlfcn.h>
#include <link.h>
#include <signal.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <pthread.h>

#include <atomic>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace ps2::iop::sample {

namespace {

constexpr std::size_t kMax = 1u << 22;
std::uintptr_t *g_buf = nullptr;
std::atomic<std::size_t> g_n{0};
volatile sig_atomic_t g_inside = 0;
std::uint64_t g_outside = 0;

void on_signal(int, siginfo_t *, void *uc) {
    if (!g_inside) { ++g_outside; return; }
    const std::size_t i = g_n.fetch_add(1, std::memory_order_relaxed);
    if (i < kMax) g_buf[i] = static_cast<std::uintptr_t>(static_cast<ucontext_t *>(uc)->uc_mcontext.gregs[REG_RIP]);
}

const char *path() {
    static const char *const p = [] { const char *v = std::getenv("PS2_IOP_SAMPLE"); return v && *v ? v : nullptr; }();
    return p;
}

}  // namespace

void begin() {
    if (!path()) return;
    static const bool started = [] {
        g_buf = new std::uintptr_t[kMax];
        struct sigaction sa{};
        sa.sa_sigaction = on_signal;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGRTMIN + 3, &sa, nullptr);
        const pthread_t target = pthread_self();
        std::thread([target] {
            timespec at{};
            clock_gettime(CLOCK_MONOTONIC, &at);
            for (;;) {
                at.tv_nsec += 50000;
                if (at.tv_nsec >= 1000000000) at.tv_nsec -= 1000000000, ++at.tv_sec;
                clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, nullptr);
                if (g_inside) pthread_kill(target, SIGRTMIN + 3);
            }
        }).detach();
        std::fprintf(stderr, "[iop-sample] sampling the IOP's host time every 50 us\n");
        return true;
    }();
    if (started) g_inside = 1;
}

void end() { g_inside = 0; }

void write() {
    if (!path() || !g_buf) return;
    std::FILE *f = std::fopen(path(), "w");
    if (!f) return;
    Dl_info info{};
    dladdr(reinterpret_cast<void *>(&write), &info);
    const auto base = reinterpret_cast<std::uintptr_t>(info.dli_fbase);
    const std::size_t n = std::min(g_n.load(), kMax);
    std::fprintf(f, "# samples %zu (outside iop::run %llu), every 50 us\n", n, static_cast<unsigned long long>(g_outside));
    for (std::size_t i = 0; i < n; ++i) std::fprintf(f, "%zx\n", g_buf[i] - base);
    std::fclose(f);
    std::fprintf(stderr, "[iop-sample] %zu samples written to %s\n", n, path());
}

}  // namespace ps2::iop::sample

#endif

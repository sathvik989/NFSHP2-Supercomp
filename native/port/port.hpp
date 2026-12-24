#pragma once

// Native ports of game functions (NATIVE_PORT.md): each replaces a recompiled function through a native hook and must
// leave exactly the state the original leaves: every general / FPU / VU0 register, the flags, the cycle budget and
// memory.
//
// NFS_PORT_CHECK=1 checks that on real game data: each call runs the port on a copy of the CPU state and the original
// (recompiled) function on the real state, compares the two and reports the first differences per function. Memory
// is not compared, so a port that stores to memory must check its stores itself (none of the current ones store).
// NFS_PORT_OFF=<name,...> or all leaves those functions to the recompiled code.

#include "ps2/cpu.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace ps2 {
void call(Cpu &c, std::uint32_t target, std::uint32_t depth);
}

namespace native::port {

inline bool check_mode() {
    static const bool on = [] { const char *v = std::getenv("NFS_PORT_CHECK"); return v && *v == '1'; }();
    return on;
}

inline bool switched_off(const char *name) {
    const char *v = std::getenv("NFS_PORT_OFF");
    if (!v) return false;
    const std::string list = std::string(",") + v + ",";
    return list == ",all," || list.find(std::string(",") + name + ",") != std::string::npos;
}

struct CheckStats {
    const char *name;
    unsigned long calls = 0, mismatches = 0;
};

// Fields of the two states that differ, for the report.
inline std::string differences(const ps2::Cpu &port, const ps2::Cpu &original) {
    std::string out;
    const auto add = [&](const char *what, int index) {
        if (out.size() < 300) out += std::string(" ") + what + (index >= 0 ? "[" + std::to_string(index) + "]" : "");
    };
    for (int i = 0; i < 32; ++i)
        if (std::memcmp(&port.r[i], &original.r[i], sizeof port.r[i])) add("r", i);
    if (std::memcmp(&port.hi, &original.hi, sizeof port.hi) || std::memcmp(&port.lo, &original.lo, sizeof port.lo)) add("hi/lo", -1);
    if (port.sa != original.sa) add("sa", -1);
    if (port.budget != original.budget) add("budget", -1);
    for (int i = 0; i < 32; ++i)
        if (port.f[i] != original.f[i]) add("f", i);
    if (port.facc != original.facc || port.fcr31 != original.fcr31) add("facc/fcr31", -1);
    const ps2::Vu0Regs &a = port.vu0, &b = original.vu0;
    for (int i = 0; i < 32; ++i)
        if (std::memcmp(&a.vf[i], &b.vf[i], sizeof a.vf[i])) add("vf", i);
    if (std::memcmp(&a.acc, &b.acc, sizeof a.acc)) add("acc", -1);
    if (std::memcmp(a.vi, b.vi, sizeof a.vi)) add("vi", -1);
    if (a.q != b.q || a.p != b.p || a.i != b.i || a.r != b.r) add("q/p/i/r", -1);
    if (a.mac != b.mac) add("mac", -1);
    if (a.status != b.status) add("status", -1);
    if (a.clip != b.clip) add("clip", -1);
    return out;
}

// Runs `port` in place of the recompiled function at `address` (a native hook handler: true = replaced), or in check
// mode both, as described above. `bypass` is the port's own flag: while set, the hook lets the original run.
template <typename Port>
bool run(ps2::Cpu &c, std::uint32_t address, bool &bypass, CheckStats &stats, Port port) {
    if (bypass) return false;  // check mode: the original's own run
    if (!check_mode()) {
        port(c);
        return true;
    }
    ps2::Cpu copy = c;
    port(copy);
    bypass = true;
    ps2::call(c, address, 32);  // the original, on the real state
    bypass = false;
    copy.pc = c.pc;
    ++stats.calls;
    if (std::memcmp(&copy, &c, sizeof c) != 0) {
        const std::string diff = differences(copy, c);
        if (!diff.empty() && ++stats.mismatches <= 10)
            std::fprintf(stderr, "[port] %s differs from the original at call %lu:%s\n", stats.name, stats.calls, diff.c_str());
    }
    if ((stats.calls & ((1ul << 20) - 1)) == 0)
        std::fprintf(stderr, "[port] %s: %lu calls checked, %lu differ\n", stats.name, stats.calls, stats.mismatches);
    return true;
}

}

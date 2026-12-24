// The AI's collision prediction (2026-12-13, the lead: "port the AI collision prediction"; NATIVE_PORT.md).
//
// CarCollisionPredict::WillIHitThisCar (release 0x001E60A0) walks two cars' predicted paths box against box: its pair loop
// (0x001E64B0 .. 0x001E66F4: two bNormalize, one WhenWillOverlapOccur2D with four TimeIntervalForSeparatingAxis and up to
// three IntervalOverlap, ~20 times a call) is where a pack's AI time goes - 31 calls a frame in the 16-car night race
// (1.1 ms), 275 in one AICarController::InterruptAction (16.8 ms: the lead's stutter in the pack).
//
// From the loop's head to the function's return it is a fast region (scripts/fast_regions.py -> <generated>/
// fast_regions.cpp, gen::fast::willihit_loop): the same recompiled statements, compiled as one native function with the
// callees inlined and the registers local. The hook at the loop's head runs it and returns as the function does (the
// hook's own "return to r31": the function's return address by then). Everything it leaves is the original's: registers,
// hi / lo, FCR31, the cycle budget, the stack frames. (Continuing the game's code at the loop's exit label instead - the
// first try - cannot work: under a handler's ps2::call the unwinding that takes comes back to the handler half way.)
//
//   (unset)             on in Modern mode, off in Original (NFS_FAST_AI=1: on in both)
//   NFS_FAST_AI=0       the game's own code (also when the generated folder has no fast_regions.cpp)
//   NFS_FAST_AI=check   both, every call: the game's own code from the loop's head to the return (ps2::call), then - the
//                       registers and the stack put back - the fast region; compared (registers, hi / lo, FCR31, cycles,
//                       the stack from 256 bytes under the frame to its top). A line for the first 10 that differ, a count
//                       every 20,000 calls. A difference in the cycles alone, by a constant: an interrupt's handler that
//                       ran inside the game's loop (the fast region takes it after its end).

#include "game/game.hpp"
#include "modern_mode.hpp"
#include "port/port.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(PS2_FAST_REGIONS) && defined(PS2_GAME_nfshp2release)
namespace gen::fast {
void willihit_loop(ps2::Cpu &cpu);
}
#define NFS_HAVE_WILLIHIT_LOOP 1
#endif

namespace native::port {

namespace {

#ifdef NFS_HAVE_WILLIHIT_LOOP

enum class Mode { off, on, check };

Mode mode() {
    static const Mode m = [] {
        const char *e = std::getenv("NFS_FAST_AI");
        if (switched_off("WillIHitLoop") || (e && *e == '0')) return Mode::off;
        // (unset: on in Modern mode only - in Original the whole-memory oracle goes another way with it, frames 3255 - 3270:
        // an interrupt due inside the loop is taken after the function instead. NFS_FAST_AI=1: on in Original too)
        if (!e || !*e) return native::modern_mode::on() ? Mode::on : Mode::off;
        return std::strcmp(e, "check") == 0 ? Mode::check : Mode::on;
    }();
    return m;
}

constexpr std::uint32_t kFrame = 4720u;  // WillIHitThisCar's stack frame
constexpr std::uint32_t kBelow = 256u;   // under it: the callees' frames (WhenWillOverlapOccur2D 160, IntervalOverlap 16)

bool g_checking = false;  // check mode: the game's own code is running from the loop's head
std::vector<std::uint8_t> g_before, g_theirs;
unsigned long g_calls = 0, g_differ = 0;

bool head(ps2::Cpu &c) {
    const Mode m = mode();
    if (m == Mode::off || g_checking) return false;
    if (m == Mode::on) {
        gen::fast::willihit_loop(c);
        return true;
    }
    const std::uint32_t sp = c.r[29].w[0];
    std::uint8_t *stack = ps2::fast<std::uint8_t>(sp - kBelow);
    if (!stack || !ps2::fast<std::uint8_t>(sp + kFrame)) return false;
    const ps2::Cpu before = c;
    g_before.assign(stack, stack + kBelow + kFrame);
    const std::uint64_t now0 = ps2::now();
    {
        ps2::NoUnwind hold;
        g_checking = true;
        ps2::call(c, game::CarCollisionPredict_WillIHitThisCar_Loop, 64);  // the game's own, to the function's return
        g_checking = false;
    }
    const std::int64_t their_cycles = static_cast<std::int64_t>(ps2::now() - now0);
    const ps2::Cpu theirs = c;
    g_theirs.assign(stack, stack + kBelow + kFrame);
    c = before;
    c.budget = theirs.budget + static_cast<std::int32_t>(their_cycles);  // (so the fast region ends on the budget the game's did)
    std::memcpy(stack, g_before.data(), kBelow + kFrame);
    const std::int32_t budget0 = c.budget;
    gen::fast::willihit_loop(c);
    ++g_calls;
    std::string diff;
    const auto add = [&](const std::string &what) {
        if (diff.size() < 400) diff += " " + what;
    };
    for (int i = 0; i < 32; ++i)
        if (std::memcmp(&theirs.r[i], &c.r[i], sizeof c.r[i])) add("r" + std::to_string(i));
    if (std::memcmp(&theirs.hi, &c.hi, sizeof c.hi) || std::memcmp(&theirs.lo, &c.lo, sizeof c.lo)) add("hi/lo");
    for (int i = 0; i < 32; ++i)
        if (theirs.f[i] != c.f[i]) add("f" + std::to_string(i));
    if (theirs.fcr31 != c.fcr31) add("fcr31");
    if (theirs.pc != c.r[31].w[0]) add("return");
    const std::int64_t cycles = static_cast<std::int64_t>(budget0) - c.budget;
    if (cycles != their_cycles) add("cycles(" + std::to_string(cycles) + " for " + std::to_string(their_cycles) + ")");
    int shown = 0;
    for (std::uint32_t i = 0; i < kBelow + kFrame; i += 4)
        if (std::memcmp(stack + i, g_theirs.data() + i, 4) && shown++ < 6) add("stack" + std::to_string(static_cast<int>(i) - static_cast<int>(kBelow)));
    if (!diff.empty() && ++g_differ <= 10)
        std::fprintf(stderr, "[fast ai] WillIHitThisCar's loop differs from the game's at call %lu (frame %llu):%s\n", g_calls,
                     static_cast<unsigned long long>(ps2::frame_count()), diff.c_str());
    if (g_calls % 20000 == 0) std::fprintf(stderr, "[fast ai] WillIHitThisCar's loop: %lu calls checked, %lu differ\n", g_calls, g_differ);
    // (the game's own result stands: the same unless a line said otherwise)
    c = theirs;
    c.r[31].sd[0] = static_cast<std::int32_t>(theirs.pc);
    std::memcpy(stack, g_theirs.data(), kBelow + kFrame);
    return true;
}

#else

bool head(ps2::Cpu &) { return false; }

#endif

}  // namespace

}  // namespace native::port

NFS_NATIVE(game::CarCollisionPredict_WillIHitThisCar_Loop_hook, "CarCollisionPredict::WillIHitThisCar's pair loop", native::port::head);

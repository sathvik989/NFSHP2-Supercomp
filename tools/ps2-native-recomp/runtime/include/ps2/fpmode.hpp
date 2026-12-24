#pragma once

// (H137, NATIVE_ENGINE_PLAN.md "S") PS2_FPMODE (a CMake option, OFF by default): the PC's float unit in the PS2's mode while the
// generated game code runs on the game thread - round toward zero, denormal operands as zero, underflow to zero (MXCSR
// RC = 11, DAZ, FTZ) - so the generated code's float operations can be the hardware's (fpu.hpp / fpu_simd.hpp under
// PS2_FPMODE_UNIT). The PC's own mode is put back around EVERY way out of the generated code:
//  - in: ps2::dispatch (the only caller of a unit's function), when it is entered from host code;
//  - out: every runtime function a unit calls (the list is the units' undefined symbols: preempt, native_hook, the slow
//    memory paths, syscall, the COP0 / COP2 moves, vcallms, eret, cpcond0, bad_entry, breakpoint, watch_hit, and dispatch's
//    own "no code here" path) holds a Host guard; a unit's return to its caller's dispatch ends the Guest guard.
// While fp::g_relaxed is set (a render window: the generated code's relaxed operations are the PC's own, round to nearest)
// the generated code runs in the PC's mode; every switch back into it picks the mode by g_relaxed at that moment.
// PS2_FPMODE_CHECK=1 (an environment switch): every guard checks the mode it finds against the one it expects and says
// so on stderr (the first 20).
#ifdef PS2_FPMODE

#include <xmmintrin.h>

#include "fpu.hpp"

namespace ps2::fpmode {

inline constexpr unsigned kHost = 0x1F80u;   // every exception masked, round to nearest
inline constexpr unsigned kGuest = 0xFFC0u;  // + round toward zero, flush to zero, denormals are zero
inline constexpr unsigned kMode = 0xFFC0u;   // (without the sticky exception flags)

extern thread_local bool t_in_guest;
extern bool g_check;
void wrong(const char *where, unsigned have, unsigned want);

inline unsigned guest_mode() { return fp::g_relaxed ? kHost : kGuest; }

// A runtime function the generated code calls: the PC's mode inside it, the generated code's back on the way out. Called
// from host code (the flag clear) it changes nothing.
struct Host {
    bool was;
    explicit Host(const char *where) : was(t_in_guest) {
        if (g_check) {
            const unsigned have = _mm_getcsr() & kMode, want = was ? guest_mode() : kHost;
            if (have != want) wrong(where, have, want);
        }
        if (was) t_in_guest = false, _mm_setcsr(kHost);
    }
    ~Host() {
        if (was) t_in_guest = true, _mm_setcsr(guest_mode());
    }
    Host(const Host &) = delete;
    Host &operator=(const Host &) = delete;
};

// ps2::dispatch about to call a unit: the generated code's mode, when it comes from host code
struct Guest {
    bool was;
    Guest() : was(t_in_guest) {
        if (g_check) {
            const unsigned have = _mm_getcsr() & kMode, want = was ? guest_mode() : kHost;
            if (have != want) wrong("dispatch", have, want);
        }
        if (!was) t_in_guest = true, _mm_setcsr(guest_mode());
    }
    ~Guest() {
        if (!was) t_in_guest = false, _mm_setcsr(kHost);
    }
    Guest(const Guest &) = delete;
    Guest &operator=(const Guest &) = delete;
};

}  // namespace ps2::fpmode

#define PS2_FPMODE_HOST(where) const ::ps2::fpmode::Host ps2_fpmode_host_(where)
#define PS2_FPMODE_GUEST() const ::ps2::fpmode::Guest ps2_fpmode_guest_
#else
#define PS2_FPMODE_HOST(where) ((void)0)
#define PS2_FPMODE_GUEST() ((void)0)
#endif

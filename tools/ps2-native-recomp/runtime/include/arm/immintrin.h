// ARM (Apple's chips): Intel's vector instructions by their own names through SIMDe (github.com/simd-everywhere/simde, MIT; the folder is on
// the include path, not in git), so fpu_simd.hpp, vu_ops.hpp and the port's few vector files stay one source for both. Only on the include
// path of ARM builds (CMakeLists.txt, PS2_SIMDE_DIR). The float unit's mode: the default (to nearest, denormals kept) everywhere -
// PS2_FPMODE is off - so _mm_getcsr / _mm_setcsr only keep the value.
#pragma once
#if !defined(__aarch64__)
#error "runtime/include/arm is for ARM builds only"
#endif
#define SIMDE_ENABLE_NATIVE_ALIASES
#include <simde/x86/avx2.h>

#include <cstdint>
#include <time.h>

#undef _mm_getcsr
#undef _mm_setcsr
inline unsigned ps2_arm_getcsr() { return 0x1F80u; }
inline void ps2_arm_setcsr(unsigned) {}
#define _mm_getcsr ps2_arm_getcsr
#define _mm_setcsr ps2_arm_setcsr
#undef _mm_pause
#define _mm_pause() __asm__ __volatile__("yield")
// a steady counter (the code that uses it measures its rate): the chip's timer
inline std::uint64_t ps2_arm_ticks() {
    std::uint64_t v;
    __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(v));
    return v;
}
#define __rdtsc ps2_arm_ticks
#define PS2_VECTOR_AVX2 1

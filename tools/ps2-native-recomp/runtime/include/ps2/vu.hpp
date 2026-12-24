#pragma once

#include "cpu.hpp"
#include "fpu.hpp"
#include "fpu_simd.hpp"

#include <cstdint>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace ps2::vu {

// (2026-12-14) VU0's MAC and status flags after a macro instruction (macro_flags below) are 25 - 30 operations behind
// every vector add / multiply the game's code does, and a game reads them only through cfc2 of control register 16 /
// 17 or a VU0 microprogram's flag instructions. A port whose game has no such reader (shown from its code: the port's
// word, macro_flags_unread(true)) has them left as they are: nothing the game can see changes. Should a reader run
// after all (cfc2 / ctc2 of 16 / 17, a VU0 microprogram), macro_flags_read() says so once and the flags are kept from
// there on. Not in live-compiled code (it has the runtime's functions only): it keeps them always.
#ifndef PS2_LIVE_EE
extern bool g_macro_flags_unread;
#endif
void macro_flags_unread(bool on);
void macro_flags_read(const char *by);

PS2_HOT_INLINE bool lane(unsigned dest, int i) { return dest & (8u >> i); }

template <typename F>
PS2_HOT_INLINE void apply(Vu0Regs &v, unsigned dest, unsigned fd, F f) {
    Reg128 r = v.vf[fd];
    for (int i = 0; i < 4; ++i)
        if (lane(dest, i)) r.w[i] = f(i);
    if (fd) v.vf[fd] = r;
}

// MAC flags of the lanes in dest (lane i -> bit 3 - i): zero (exponent 0), sign, overflow (|x| the largest value);
// status: their Z / S / O summary and the sticky copies, D and I kept.
PS2_HOT_INLINE void macro_flags(Vu0Regs &v, const Reg128 &r, unsigned dest) {
#ifndef PS2_LIVE_EE
    if (g_macro_flags_unread) return;
#endif
#if defined(__SSE2__)
    // branch-free: the three tests on all four lanes at once (the same flags as the loop below)
    static constexpr std::uint8_t reverse[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
    const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i *>(r.w));
    const __m128i abs = _mm_and_si128(x, _mm_set1_epi32(0x7FFFFFFF));
    const unsigned zero = reverse[_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_and_si128(x, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128())))];
    const unsigned sign = reverse[_mm_movemask_ps(_mm_castsi128_ps(x))];
    const unsigned over = reverse[_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(abs, _mm_set1_epi32(0x7FFFFFFF))))];
    dest &= 0xFu;
    const std::uint32_t mac = (zero & dest) | (sign & dest) << 4 | (over & dest) << 12;
#else
    std::uint32_t mac = 0;
    for (int i = 0; i < 4; ++i) {
        if (!lane(dest, i)) continue;
        const std::uint32_t bit = 3u - static_cast<std::uint32_t>(i);
        const std::uint32_t x = r.w[i];
        if (!(x & 0x7F800000u)) mac |= 1u << bit;
        if (x & 0x80000000u) mac |= 1u << (bit + 4);
        if ((x & 0x7FFFFFFFu) == 0x7FFFFFFFu) mac |= 1u << (bit + 12);
    }
#endif
    v.mac = mac;
    std::uint32_t status = v.status & 0xFF0u;
    status |= ((mac & 0x000Fu) != 0) | ((mac & 0x00F0u) != 0) << 1 | ((mac & 0xF000u) != 0) << 3;
    status |= (status & 0xFu) << 6;
    v.status = (status & ~0x30u) | (v.status & 0x30u);
}

template <typename F>
PS2_HOT_INLINE void arith(Vu0Regs &v, unsigned dest, unsigned fd, F f) {
    Reg128 r = v.vf[fd];
    for (int i = 0; i < 4; ++i)
        if (lane(dest, i)) r.w[i] = f(i);
    macro_flags(v, r, dest);
    if (fd) v.vf[fd] = r;
}

template <typename F>
PS2_HOT_INLINE void arith_acc(Vu0Regs &v, unsigned dest, F f) {
    Reg128 r = v.acc;
    for (int i = 0; i < 4; ++i)
        if (lane(dest, i)) r.w[i] = f(i);
    macro_flags(v, r, dest);
    v.acc = r;
}

#if defined(__AVX2__) || defined(__aarch64__)  // (ARM: the same names through runtime/include/arm)
// The arithmetic macro instructions four lanes at a time (fp4: the same bits as fp::add / fp::mul per lane); the
// lanes outside dest keep the destination's value, flags as before.
PS2_HOT_INLINE __m128i dest_lanes(unsigned dest) {
    return _mm_set_epi32(dest & 1u ? -1 : 0, dest & 2u ? -1 : 0, dest & 4u ? -1 : 0, dest & 8u ? -1 : 0);  // lane 0 = x = bit 3
}
PS2_HOT_INLINE void arith4(Vu0Regs &v, unsigned dest, unsigned fd, __m128i value) {
    Reg128 r;
    fp4::store(r.w, fp4::select(dest_lanes(dest), value, fp4::load(v.vf[fd].w)));
    macro_flags(v, r, dest);
    if (fd) v.vf[fd] = r;
}
PS2_HOT_INLINE void arith_acc4(Vu0Regs &v, unsigned dest, __m128i value) {
    Reg128 r;
    fp4::store(r.w, fp4::select(dest_lanes(dest), value, fp4::load(v.acc.w)));
    macro_flags(v, r, dest);
    v.acc = r;
}

PS2_HOT_INLINE void add(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { arith4(v, dest, fd, fp4::vadd(fp4::load(v.vf[fs].w), fp4::load(v.vf[ft].w))); }
PS2_HOT_INLINE void addbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) { arith4(v, dest, fd, fp4::vadd(fp4::load(v.vf[fs].w), fp4::splat(t))); }
PS2_HOT_INLINE void sub(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { arith4(v, dest, fd, fp4::vsub(fp4::load(v.vf[fs].w), fp4::load(v.vf[ft].w))); }
PS2_HOT_INLINE void subbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) { arith4(v, dest, fd, fp4::vsub(fp4::load(v.vf[fs].w), fp4::splat(t))); }
PS2_HOT_INLINE void mul(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { arith4(v, dest, fd, fp4::vmul(fp4::load(v.vf[fs].w), fp4::load(v.vf[ft].w))); }
PS2_HOT_INLINE void mulbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) { arith4(v, dest, fd, fp4::vmul(fp4::load(v.vf[fs].w), fp4::splat(t))); }
PS2_HOT_INLINE void madd(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { arith4(v, dest, fd, fp4::vadd(fp4::load(v.acc.w), fp4::vmul(fp4::load(v.vf[fs].w), fp4::load(v.vf[ft].w)))); }
PS2_HOT_INLINE void maddbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) { arith4(v, dest, fd, fp4::vadd(fp4::load(v.acc.w), fp4::vmul(fp4::load(v.vf[fs].w), fp4::splat(t)))); }
PS2_HOT_INLINE void msub(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) { arith4(v, dest, fd, fp4::vsub(fp4::load(v.acc.w), fp4::vmul(fp4::load(v.vf[fs].w), fp4::load(v.vf[ft].w)))); }
PS2_HOT_INLINE void msubbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) { arith4(v, dest, fd, fp4::vsub(fp4::load(v.acc.w), fp4::vmul(fp4::load(v.vf[fs].w), fp4::splat(t)))); }

PS2_HOT_INLINE void adda(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) { arith_acc4(v, dest, fp4::vadd(fp4::load(v.vf[fs].w), fp4::load(v.vf[ft].w))); }
PS2_HOT_INLINE void addabc(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t t) { arith_acc4(v, dest, fp4::vadd(fp4::load(v.vf[fs].w), fp4::splat(t))); }
PS2_HOT_INLINE void suba(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) { arith_acc4(v, dest, fp4::vsub(fp4::load(v.vf[fs].w), fp4::load(v.vf[ft].w))); }
PS2_HOT_INLINE void subabc(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t t) { arith_acc4(v, dest, fp4::vsub(fp4::load(v.vf[fs].w), fp4::splat(t))); }
PS2_HOT_INLINE void mula(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) { arith_acc4(v, dest, fp4::vmul(fp4::load(v.vf[fs].w), fp4::load(v.vf[ft].w))); }
PS2_HOT_INLINE void mulabc(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t t) { arith_acc4(v, dest, fp4::vmul(fp4::load(v.vf[fs].w), fp4::splat(t))); }
PS2_HOT_INLINE void madda(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) { arith_acc4(v, dest, fp4::vadd(fp4::load(v.acc.w), fp4::vmul(fp4::load(v.vf[fs].w), fp4::load(v.vf[ft].w)))); }
PS2_HOT_INLINE void maddabc(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t t) { arith_acc4(v, dest, fp4::vadd(fp4::load(v.acc.w), fp4::vmul(fp4::load(v.vf[fs].w), fp4::splat(t)))); }
PS2_HOT_INLINE void msuba(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) { arith_acc4(v, dest, fp4::vsub(fp4::load(v.acc.w), fp4::vmul(fp4::load(v.vf[fs].w), fp4::load(v.vf[ft].w)))); }
PS2_HOT_INLINE void msubabc(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t t) { arith_acc4(v, dest, fp4::vsub(fp4::load(v.acc.w), fp4::vmul(fp4::load(v.vf[fs].w), fp4::splat(t)))); }
#else
PS2_HOT_INLINE void add(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) {
    arith(v, dest, fd, [&](int i) { return fp::add(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
PS2_HOT_INLINE void addbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) {
    arith(v, dest, fd, [&](int i) { return fp::add(v.vf[fs].w[i], t); });
}
PS2_HOT_INLINE void sub(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) {
    arith(v, dest, fd, [&](int i) { return fp::sub(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
PS2_HOT_INLINE void subbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) {
    arith(v, dest, fd, [&](int i) { return fp::sub(v.vf[fs].w[i], t); });
}
PS2_HOT_INLINE void mul(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) {
    arith(v, dest, fd, [&](int i) { return fp::mul(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
PS2_HOT_INLINE void mulbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) {
    arith(v, dest, fd, [&](int i) { return fp::mul(v.vf[fs].w[i], t); });
}
PS2_HOT_INLINE void madd(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) {
    arith(v, dest, fd, [&](int i) { return fp::add(v.acc.w[i], fp::mul(v.vf[fs].w[i], v.vf[ft].w[i])); });
}
PS2_HOT_INLINE void maddbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) {
    arith(v, dest, fd, [&](int i) { return fp::add(v.acc.w[i], fp::mul(v.vf[fs].w[i], t)); });
}
PS2_HOT_INLINE void msub(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) {
    arith(v, dest, fd, [&](int i) { return fp::sub(v.acc.w[i], fp::mul(v.vf[fs].w[i], v.vf[ft].w[i])); });
}
PS2_HOT_INLINE void msubbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) {
    arith(v, dest, fd, [&](int i) { return fp::sub(v.acc.w[i], fp::mul(v.vf[fs].w[i], t)); });
}
PS2_HOT_INLINE void adda(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) {
    arith_acc(v, dest, [&](int i) { return fp::add(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
PS2_HOT_INLINE void addabc(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t t) {
    arith_acc(v, dest, [&](int i) { return fp::add(v.vf[fs].w[i], t); });
}
PS2_HOT_INLINE void suba(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) {
    arith_acc(v, dest, [&](int i) { return fp::sub(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
PS2_HOT_INLINE void subabc(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t t) {
    arith_acc(v, dest, [&](int i) { return fp::sub(v.vf[fs].w[i], t); });
}
PS2_HOT_INLINE void mula(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) {
    arith_acc(v, dest, [&](int i) { return fp::mul(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
PS2_HOT_INLINE void mulabc(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t t) {
    arith_acc(v, dest, [&](int i) { return fp::mul(v.vf[fs].w[i], t); });
}
PS2_HOT_INLINE void madda(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) {
    arith_acc(v, dest, [&](int i) { return fp::add(v.acc.w[i], fp::mul(v.vf[fs].w[i], v.vf[ft].w[i])); });
}
PS2_HOT_INLINE void maddabc(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t t) {
    arith_acc(v, dest, [&](int i) { return fp::add(v.acc.w[i], fp::mul(v.vf[fs].w[i], t)); });
}
PS2_HOT_INLINE void msuba(Vu0Regs &v, unsigned dest, unsigned fs, unsigned ft) {
    arith_acc(v, dest, [&](int i) { return fp::sub(v.acc.w[i], fp::mul(v.vf[fs].w[i], v.vf[ft].w[i])); });
}
PS2_HOT_INLINE void msubabc(Vu0Regs &v, unsigned dest, unsigned fs, std::uint32_t t) {
    arith_acc(v, dest, [&](int i) { return fp::sub(v.acc.w[i], fp::mul(v.vf[fs].w[i], t)); });
}
#endif

PS2_HOT_INLINE void max(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) {
    apply(v, dest, fd, [&](int i) { return fp::vu_max(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
PS2_HOT_INLINE void maxbc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) {
    apply(v, dest, fd, [&](int i) { return fp::vu_max(v.vf[fs].w[i], t); });
}
PS2_HOT_INLINE void mini(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, unsigned ft) {
    apply(v, dest, fd, [&](int i) { return fp::vu_min(v.vf[fs].w[i], v.vf[ft].w[i]); });
}
PS2_HOT_INLINE void minibc(Vu0Regs &v, unsigned dest, unsigned fd, unsigned fs, std::uint32_t t) {
    apply(v, dest, fd, [&](int i) { return fp::vu_min(v.vf[fs].w[i], t); });
}

PS2_HOT_INLINE void opmula(Vu0Regs &v, unsigned fs, unsigned ft) {
    const Reg128 s = v.vf[fs], t = v.vf[ft];
    v.acc.w[0] = fp::mul(s.w[1], t.w[2]);
    v.acc.w[1] = fp::mul(s.w[2], t.w[0]);
    v.acc.w[2] = fp::mul(s.w[0], t.w[1]);
    macro_flags(v, v.acc, 14u);
}

PS2_HOT_INLINE void opmsub(Vu0Regs &v, unsigned fd, unsigned fs, unsigned ft) {
    const Reg128 s = v.vf[fs], t = v.vf[ft];
    Reg128 r = v.vf[fd];
    r.w[0] = fp::sub(v.acc.w[0], fp::mul(s.w[1], t.w[2]));
    r.w[1] = fp::sub(v.acc.w[1], fp::mul(s.w[2], t.w[0]));
    r.w[2] = fp::sub(v.acc.w[2], fp::mul(s.w[0], t.w[1]));
    macro_flags(v, r, 14u);
    if (fd) v.vf[fd] = r;
}

PS2_HOT_INLINE void abs(Vu0Regs &v, unsigned dest, unsigned ft, unsigned fs) {
    apply(v, dest, ft, [&](int i) { return v.vf[fs].w[i] & fp::kAbs; });
}
PS2_HOT_INLINE void move(Vu0Regs &v, unsigned dest, unsigned ft, unsigned fs) {
    apply(v, dest, ft, [&](int i) { return v.vf[fs].w[i]; });
}
PS2_HOT_INLINE void mr32(Vu0Regs &v, unsigned dest, unsigned ft, unsigned fs) {
    const Reg128 s = v.vf[fs];
    apply(v, dest, ft, [&](int i) { return s.w[(i + 1) & 3]; });
}
PS2_HOT_INLINE void ftoi(Vu0Regs &v, unsigned dest, unsigned ft, unsigned fs, int fraction) {
    apply(v, dest, ft, [&](int i) { return fp::to_fixed(v.vf[fs].w[i], fraction); });
}
PS2_HOT_INLINE void itof(Vu0Regs &v, unsigned dest, unsigned ft, unsigned fs, int fraction) {
    apply(v, dest, ft, [&](int i) { return fp::from_fixed(v.vf[fs].sw[i], fraction); });
}

PS2_HOT_INLINE void clip(Vu0Regs &v, unsigned fs, unsigned ft) {
    const std::int32_t w = fp::key(v.vf[ft].w[3] & fp::kAbs);
    std::uint32_t flags = 0;
    for (int i = 0; i < 3; ++i) {
        const std::int32_t x = fp::key(v.vf[fs].w[i]);
        if (x > w) flags |= 1u << (i * 2);
        if (x < -w) flags |= 2u << (i * 2);
    }
    v.clip = ((v.clip << 6) | flags) & 0xFFFFFFu;
}

PS2_HOT_INLINE void div(Vu0Regs &v, std::uint32_t s, std::uint32_t t) {
    const fp::Result r = fp::div(s, t);
    v.q = r.value;
    v.status = (v.status & ~0x30u) | (r.invalid ? 0x20u : 0u);
}
PS2_HOT_INLINE void sqrt(Vu0Regs &v, std::uint32_t t) { v.q = fp::sqrt(t); }
PS2_HOT_INLINE void rsqrt(Vu0Regs &v, std::uint32_t s, std::uint32_t t) {
    const fp::Result r = fp::rsqrt(s, t);
    v.q = r.value;
    v.status = (v.status & ~0x30u) | (r.invalid ? 0x20u : 0u);
}

PS2_HOT_INLINE void mfir(Vu0Regs &v, unsigned dest, unsigned ft, unsigned is) {
    const std::uint32_t value = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(v.vi[is])));
    apply(v, dest, ft, [&](int) { return value; });
}

PS2_HOT_INLINE void set_vi(Vu0Regs &v, unsigned index, std::uint32_t value) {
    if (index) v.vi[index] = static_cast<std::uint16_t>(value);
}

inline std::uint32_t rand_next(std::uint32_t r) {
    const std::uint32_t bit = ((r >> 4) ^ (r >> 22)) & 1u;
    return ((r << 1) | bit) & 0x7FFFFFu;
}

}

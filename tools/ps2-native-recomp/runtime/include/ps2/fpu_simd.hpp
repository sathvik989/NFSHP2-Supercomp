#pragma once

// The PS2 single precision add and multiply of fpu.hpp (fp::add, fp::mul: round toward zero, no denormals, no
// infinities or NaNs, the largest value on overflow), four lanes at a time with AVX2. Every lane gives exactly the
// bits the scalar functions give (tests/fpu_simd_test.cpp compares them over random and boundary inputs); vu.hpp
// uses these for the VU0 macro instructions.

#if defined(__AVX2__) || defined(__aarch64__)  // (ARM: the same names through runtime/include/arm)

#include <cstdint>
#include <immintrin.h>

#include "fpu.hpp"

namespace ps2::fp4 {

#define PS2_FP4_INLINE inline __attribute__((always_inline))

PS2_FP4_INLINE __m128i splat(std::uint32_t v) { return _mm_set1_epi32(static_cast<int>(v)); }
PS2_FP4_INLINE __m128i select(__m128i mask, __m128i if_set, __m128i if_clear) { return _mm_blendv_epi8(if_clear, if_set, mask); }

// fp::pack: sign | e << 23 | the mantissa's low 23 bits; e > 255 gives the largest value, e <= 0 zero
PS2_FP4_INLINE __m128i pack(__m128i sign, __m128i e, __m128i m) {
    const __m128i normal = _mm_or_si128(sign, _mm_or_si128(_mm_slli_epi32(e, 23), _mm_and_si128(m, splat(0x7FFFFFu))));
    const __m128i over = _mm_cmpgt_epi32(e, splat(255u));
    const __m128i under = _mm_cmpgt_epi32(splat(1u), e);  // e <= 0
    return select(over, _mm_or_si128(sign, splat(0x7FFFFFFFu)), select(under, sign, normal));
}

// fp::flush: a zero exponent leaves only the sign
PS2_FP4_INLINE __m128i flush(__m128i x) {
    const __m128i zero_exponent = _mm_cmpeq_epi32(_mm_and_si128(x, splat(0x7F800000u)), _mm_setzero_si128());
    return select(zero_exponent, _mm_and_si128(x, splat(0x80000000u)), x);
}

PS2_FP4_INLINE __m128i add(__m128i a, __m128i b) {
    const __m128i kSign = splat(0x80000000u), kAbs = splat(0x7FFFFFFFu), zero = _mm_setzero_si128();
    a = flush(a);
    b = flush(b);
    const __m128i aa = _mm_and_si128(a, kAbs), ba = _mm_and_si128(b, kAbs);
    // the larger magnitude first (both below 2^31: signed compares are unsigned ones here)
    const __m128i swap = _mm_cmpgt_epi32(ba, aa);
    const __m128i hi = select(swap, b, a), lo = select(swap, a, b);
    const __m128i hia = _mm_max_epi32(aa, ba), loa = _mm_min_epi32(aa, ba);
    const __m128i e = _mm_srli_epi32(hia, 23);
    const __m128i diff = _mm_sub_epi32(e, _mm_srli_epi32(loa, 23));
    const __m128i ma = _mm_slli_epi32(_mm_or_si128(_mm_and_si128(hia, splat(0x7FFFFFu)), splat(0x800000u)), 1);
    // shifts of 32 or more give 0, as the scalar diff > 25 does (the mantissa is below 2^25)
    const __m128i mb = _mm_srlv_epi32(_mm_slli_epi32(_mm_or_si128(_mm_and_si128(loa, splat(0x7FFFFFu)), splat(0x800000u)), 1), diff);
    // opposite signs: ma - mb, normalised so its top bit is bit 24
    const __m128i ms = _mm_sub_epi32(ma, mb);
    const __m128i half = _mm_srli_epi32(ms, 1);  // below 2^24: exact as a float, whose exponent is log2 of it
    const __m128i log_half = _mm_sub_epi32(_mm_srli_epi32(_mm_castps_si128(_mm_cvtepi32_ps(half)), 23), splat(127u));
    const __m128i lg = select(_mm_cmpeq_epi32(half, zero), zero, _mm_add_epi32(log_half, splat(1u)));  // log2(ms) (ms 1: 0)
    const __m128i shift = _mm_sub_epi32(splat(24u), lg);
    const __m128i m_sub = _mm_sllv_epi32(ms, shift);
    const __m128i e_sub = _mm_sub_epi32(e, shift);
    // same signs: ma + mb, one bit down when it carried into bit 25
    const __m128i msum = _mm_add_epi32(ma, mb);
    const __m128i carry = _mm_srli_epi32(_mm_and_si128(msum, splat(0x2000000u)), 25);
    const __m128i m_add = _mm_srlv_epi32(msum, carry);
    const __m128i e_add = _mm_add_epi32(e, carry);
    const __m128i opposite = _mm_cmpgt_epi32(zero, _mm_xor_si128(hi, lo));  // sign bits differ
    __m128i r = pack(_mm_and_si128(hi, kSign), select(opposite, e_sub, e_add), _mm_srli_epi32(select(opposite, m_sub, m_add), 1));
    r = select(_mm_and_si128(opposite, _mm_cmpeq_epi32(ms, zero)), zero, r);  // exact cancellation: +0
    // a zero operand: b zero gives a (both zero: a & b), a zero gives b
    const __m128i a_zero = _mm_cmpeq_epi32(aa, zero), b_zero = _mm_cmpeq_epi32(ba, zero);
    r = select(a_zero, b, r);
    r = select(b_zero, select(a_zero, _mm_and_si128(a, b), a), r);
    return r;
}

PS2_FP4_INLINE __m128i sub(__m128i a, __m128i b) { return add(a, _mm_xor_si128(b, splat(0x80000000u))); }

PS2_FP4_INLINE __m128i mul(__m128i a, __m128i b) {
    const __m128i sign = _mm_and_si128(_mm_xor_si128(a, b), splat(0x80000000u));
    const __m128i ea = _mm_and_si128(_mm_srli_epi32(a, 23), splat(0xFFu)), eb = _mm_and_si128(_mm_srli_epi32(b, 23), splat(0xFFu));
    const __m128i zero_input = _mm_or_si128(_mm_cmpeq_epi32(ea, _mm_setzero_si128()), _mm_cmpeq_epi32(eb, _mm_setzero_si128()));
    const __m128i ma = _mm_or_si128(_mm_and_si128(a, splat(0x7FFFFFu)), splat(0x800000u));
    const __m128i mb = _mm_or_si128(_mm_and_si128(b, splat(0x7FFFFFu)), splat(0x800000u));
    // 48-bit products: lanes 0, 2 and 1, 3 as 64-bit lanes
    const __m128i p_even = _mm_mul_epu32(ma, mb);
    const __m128i p_odd = _mm_mul_epu32(_mm_srli_epi64(ma, 32), _mm_srli_epi64(mb, 32));
    const __m128i top_even = _mm_srli_epi64(p_even, 47), top_odd = _mm_srli_epi64(p_odd, 47);  // 1: the product reached bit 47
    const __m128i m_even = _mm_srlv_epi64(p_even, _mm_add_epi64(top_even, _mm_set1_epi64x(23)));
    const __m128i m_odd = _mm_srlv_epi64(p_odd, _mm_add_epi64(top_odd, _mm_set1_epi64x(23)));
    const __m128i m = _mm_blend_epi32(m_even, _mm_slli_epi64(m_odd, 32), 0xA);
    const __m128i top = _mm_blend_epi32(top_even, _mm_slli_epi64(top_odd, 32), 0xA);
    const __m128i e = _mm_add_epi32(_mm_sub_epi32(_mm_add_epi32(ea, eb), splat(127u)), top);
    return select(zero_input, sign, pack(sign, e, m));
}

// Relaxed arithmetic for code whose results only reach the picture (a game port's render code, while
// fp::g_relaxed is set): the PC's own float add / multiply (round to nearest, so the last bit may differ from the PS2's
// round toward zero). Vectors with a PS2-only value (exponent 255: a large number on the PS2, infinity / NaN on a
// PC) in an operand or the result take the exact path; results below the PS2's range become zero as there.
using fp::g_relaxed;  // fpu.hpp

PS2_FP4_INLINE __m128i special_lanes(__m128i a, __m128i b, __m128i r) {
    const __m128i e = splat(0x7F800000u);
    return _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi32(_mm_and_si128(a, e), e), _mm_cmpeq_epi32(_mm_and_si128(b, e), e)),
                        _mm_cmpeq_epi32(_mm_and_si128(r, e), e));
}

PS2_FP4_INLINE __m128i flush_result(__m128i r) {
    const __m128i tiny = _mm_cmpeq_epi32(_mm_and_si128(r, splat(0x7F800000u)), _mm_setzero_si128());
    return select(tiny, _mm_and_si128(r, splat(0x80000000u)), r);
}

PS2_FP4_INLINE __m128i relaxed_add(__m128i a, __m128i b) {
    const __m128i r = _mm_castps_si128(_mm_add_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b)));
    const __m128i special = special_lanes(a, b, r);
    if (!_mm_testz_si128(special, special)) [[unlikely]] return add(a, b);
    return flush_result(r);
}

PS2_FP4_INLINE __m128i relaxed_mul(__m128i a, __m128i b) {
    const __m128i r = _mm_castps_si128(_mm_mul_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b)));
    const __m128i special = special_lanes(a, b, r);
    if (!_mm_testz_si128(special, special)) [[unlikely]] return mul(a, b);
    return flush_result(r);
}

// (H134, NATIVE_ENGINE_PLAN.md "S") The host's float unit where it gives the PS2's bits, four lanes at once: the operation in
// double (a product of two floats is exact there; a sum is exact or off far below the float's last bit), to float, one
// step back in the lanes whose rounding went away from zero - the PS2's truncation. Taken only when EVERY lane is safe:
// operands that are true zeros or have exponents 1 .. 254 (no denormal, none of the PS2's exponent-255 numbers), for a
// sum equal signs or exponents at most 1 apart (further apart with opposite signs the PS2 drops bits before it subtracts),
// and a result with exponent 2 .. 253 - or the zero / the other operand a zero operand gives. Any other lane: the whole
// vector through the exact integer code above. Checked lane by lane against it (scripts/fp_fast_check.cpp): identical.
// PS2_FP_EXACT_ONLY: the exact code alone.
// **OFF unless PS2_FP4_FAST is defined - measured SLOWER** (H134, 2026-12-10: the game thread racers16 9.06 -> 9.37 ms a tick,
// the drive 5.55 -> 5.76, dust1 6.39 -> 6.55): the two conversions to double and back, the compare and the cross-lane
// narrowing cost more than the integer path's shifts, and a vector with one unsafe lane pays both.
PS2_FP4_INLINE __m128i lanes_true_zero(__m128i x) { return _mm_cmpeq_epi32(_mm_and_si128(x, splat(0x7FFFFFFFu)), _mm_setzero_si128()); }
PS2_FP4_INLINE __m128i lanes_exponent_in(__m128i x, std::uint32_t first, std::uint32_t count) {  // exponent - first < count (unsigned)
    const __m128i e = _mm_sub_epi32(_mm_and_si128(_mm_srli_epi32(x, 23), splat(0xFFu)), splat(first));
    return _mm_cmpeq_epi32(_mm_min_epu32(e, splat(count - 1u)), e);
}
// the double result d truncated to float toward zero (the bits)
PS2_FP4_INLINE __m128i truncated(__m256d d) {
    const __m128 f = _mm256_cvtpd_ps(d);
    const __m256d back = _mm256_cvtps_pd(f);
    const __m256d abs_mask = _mm256_castsi256_pd(_mm256_set1_epi64x(0x7FFFFFFFFFFFFFFFll));
    const __m256i away = _mm256_castpd_si256(_mm256_cmp_pd(_mm256_and_pd(back, abs_mask), _mm256_and_pd(d, abs_mask), _CMP_GT_OQ));
    const __m128i away32 = _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(away, _mm256_setr_epi32(0, 2, 4, 6, 0, 2, 4, 6)));
    return _mm_add_epi32(_mm_castps_si128(f), away32);  // (-1 in those lanes: one step toward zero)
}
PS2_FP4_INLINE bool fast_add(__m128i a, __m128i b, __m128i &r) {
#if defined(PS2_FP_EXACT_ONLY) || !defined(PS2_FP4_FAST)
    return false;
#else
    const __m128i za = lanes_true_zero(a), zb = lanes_true_zero(b);
    const __m128i operands = _mm_and_si128(_mm_or_si128(za, lanes_exponent_in(a, 1u, 254u)), _mm_or_si128(zb, lanes_exponent_in(b, 1u, 254u)));
    const __m128i same_sign = _mm_cmpgt_epi32(_mm_xor_si128(a, b), _mm_set1_epi32(-1));  // sign bits equal
    const __m128i ediff = _mm_add_epi32(_mm_sub_epi32(_mm_and_si128(_mm_srli_epi32(a, 23), splat(0xFFu)), _mm_and_si128(_mm_srli_epi32(b, 23), splat(0xFFu))), splat(1u));
    const __m128i near = _mm_cmpeq_epi32(_mm_min_epu32(ediff, splat(2u)), ediff);  // exponents at most 1 apart
    const __m128i any_zero = _mm_or_si128(za, zb);
    const __m128i sum = truncated(_mm256_add_pd(_mm256_cvtps_pd(_mm_castsi128_ps(a)), _mm256_cvtps_pd(_mm_castsi128_ps(b))));
    const __m128i exact_zero = _mm_cmpeq_epi32(sum, _mm_setzero_si128());  // x - x: +0 on both
    const __m128i result = _mm_or_si128(_mm_or_si128(any_zero, exact_zero), lanes_exponent_in(sum, 2u, 252u));
    const __m128i ok = _mm_and_si128(_mm_and_si128(operands, result), _mm_or_si128(_mm_or_si128(same_sign, near), any_zero));
    r = sum;
    return _mm_movemask_epi8(ok) == 0xFFFF;
#endif
}
PS2_FP4_INLINE bool fast_mul(__m128i a, __m128i b, __m128i &r) {
#if defined(PS2_FP_EXACT_ONLY) || !defined(PS2_FP4_FAST)
    return false;
#else
    const __m128i za = lanes_true_zero(a), zb = lanes_true_zero(b);
    const __m128i operands = _mm_and_si128(_mm_or_si128(za, lanes_exponent_in(a, 1u, 254u)), _mm_or_si128(zb, lanes_exponent_in(b, 1u, 254u)));
    const __m128i product = truncated(_mm256_mul_pd(_mm256_cvtps_pd(_mm_castsi128_ps(a)), _mm256_cvtps_pd(_mm_castsi128_ps(b))));
    const __m128i ok = _mm_and_si128(operands, _mm_or_si128(_mm_or_si128(za, zb), lanes_exponent_in(product, 2u, 252u)));
    r = product;
    return _mm_movemask_epi8(ok) == 0xFFFF;
#endif
}

#if defined(PS2_FPMODE_UNIT) && !defined(PS2_FP_EXACT_ONLY)
// (H137, ps2/fpmode.hpp) the generated game code's VU0 add / multiply while the PC's float unit is in the PS2's mode: addps
// after the smaller operand of each lane is cut off as the PS2 cuts it (fpu.hpp mode_add), mulps as it is (the vector
// units' multiply has no Booth term). A lane with exponent 255 in the larger operand or in the result: the whole vector
// through the exact code.
PS2_FP4_INLINE bool mode_add(__m128i a, __m128i b, __m128i &r) {
    const __m128i kAbs = splat(0x7FFFFFFFu), kSign = splat(0x80000000u), kExp = splat(0x7F800000u);
    const __m128i aa = _mm_and_si128(a, kAbs), ba = _mm_and_si128(b, kAbs);
    const __m128i swap = _mm_cmpgt_epi32(ba, aa);
    const __m128i hi = select(swap, b, a);
    __m128i lo = select(swap, a, b);
    const __m128i eh = _mm_srli_epi32(_mm_max_epi32(aa, ba), 23), el = _mm_srli_epi32(_mm_min_epi32(aa, ba), 23);
    const __m128i diff = _mm_sub_epi32(eh, el);
    const __m128i shift = _mm_max_epi32(_mm_sub_epi32(diff, splat(1u)), _mm_setzero_si128());
    const __m128i cut = _mm_and_si128(lo, _mm_sllv_epi32(_mm_set1_epi32(-1), shift));  // (the low diff - 1 bits cleared)
    const __m128i all = _mm_cmpgt_epi32(diff, splat(24u));                             // (25 apart or more: nothing of it left)
    const __m128i lo_zero = _mm_cmpeq_epi32(el, _mm_setzero_si128());                  // (a zero / denormal: as it is - a zero here)
    lo = select(lo_zero, lo, select(all, _mm_and_si128(lo, kSign), cut));
    const __m128i sum = _mm_castps_si128(_mm_add_ps(_mm_castsi128_ps(hi), _mm_castsi128_ps(lo)));
    // (round toward zero overflows to the PC's largest number, 0x7F7FFFFF: the PS2 goes on to exponent 255 - the exact code)
    const __m128i bad = _mm_or_si128(_mm_cmpeq_epi32(eh, splat(255u)), _mm_cmpgt_epi32(_mm_and_si128(sum, kAbs), splat(0x7F7FFFFEu)));
    r = sum;
    return _mm_testz_si128(bad, bad);
}
PS2_FP4_INLINE bool mode_mul(__m128i a, __m128i b, __m128i &r) {
    const __m128i kExp = splat(0x7F800000u);
    const __m128i p = _mm_castps_si128(_mm_mul_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b)));
    const __m128i bad = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi32(_mm_and_si128(a, kExp), kExp), _mm_cmpeq_epi32(_mm_and_si128(b, kExp), kExp)),
                                     _mm_cmpgt_epi32(_mm_and_si128(p, splat(0x7FFFFFFFu)), splat(0x7F7FFFFEu)));  // (overflow: the PC's largest number)
    r = p;
    return _mm_testz_si128(bad, bad);
}
PS2_FP4_INLINE __m128i vadd(__m128i a, __m128i b) {
    if (g_relaxed) [[unlikely]] return relaxed_add(a, b);
    if (__m128i r; mode_add(a, b, r)) [[likely]] return r;
    return add(a, b);
}
PS2_FP4_INLINE __m128i vsub(__m128i a, __m128i b) { return vadd(a, _mm_xor_si128(b, splat(0x80000000u))); }
PS2_FP4_INLINE __m128i vmul(__m128i a, __m128i b) {
    if (g_relaxed) [[unlikely]] return relaxed_mul(a, b);
    if (__m128i r; mode_mul(a, b, r)) [[likely]] return r;
    return mul(a, b);
}
#else
// The operations the VU0 macro instructions use: exact (the host's float unit where it is the same), or relaxed while
// g_relaxed is set
PS2_FP4_INLINE __m128i vadd(__m128i a, __m128i b) {
    if (g_relaxed) [[unlikely]] return relaxed_add(a, b);
    if (__m128i r; fast_add(a, b, r)) [[likely]] return r;
    return add(a, b);
}
PS2_FP4_INLINE __m128i vsub(__m128i a, __m128i b) { return vadd(a, _mm_xor_si128(b, splat(0x80000000u))); }
PS2_FP4_INLINE __m128i vmul(__m128i a, __m128i b) {
    if (g_relaxed) [[unlikely]] return relaxed_mul(a, b);
    if (__m128i r; fast_mul(a, b, r)) [[likely]] return r;
    return mul(a, b);
}
#endif

PS2_FP4_INLINE __m128i load(const std::uint32_t *w) { return _mm_loadu_si128(reinterpret_cast<const __m128i *>(w)); }
PS2_FP4_INLINE void store(std::uint32_t *w, __m128i v) { _mm_storeu_si128(reinterpret_cast<__m128i *>(w), v); }

}

#endif

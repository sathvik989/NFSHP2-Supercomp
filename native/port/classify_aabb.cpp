// ClassifyAABB(bVector4 const *aabb_min, bVector4 const *aabb_max, bMatrix4 const *clip_matrix) at 0x0010D0A8
// (Ecstasy, 0x124 bytes): the box's 8 corners through the clip matrix, VU0 CLIP on each; returns 2 when every corner
// is inside, 1 when all are outside one plane, 0 otherwise.
//
// The recompiled code runs 16 VU0 arithmetic instructions, each storing to the VU0 register file and setting the
// MAC / status flags. Here the values stay in registers (fp4: the same bits as the VU0 instructions; in the render
// window, port/render_window.cpp, the PC's float arithmetic as there) and the architectural state is written once: VF2-VF11, VF17-VF19, ACC, MAC, status, CLIP, the general registers and the
// cycle budget, exactly as the original leaves them.

#include "port/classify_aabb.hpp"
#include "game/game.hpp"
#include "port/port.hpp"

#include "ps2/fpu_simd.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/vu.hpp"

namespace native::port {

namespace {

// (2026-12-27, GitHub issue 1: a PC without AVX2 - the setup builds without -mavx2 there - stopped at this file: ps2::fp4 exists only with
// AVX2 or on ARM) without it the game's own ClassifyAABB runs (exact by definition, a little slower) and the native scenery is off
#if defined(__AVX2__) || defined(__aarch64__)
using ps2::fp4::load;
using ps2::fp4::splat;
using ps2::fp4::store;

constexpr std::uint32_t kAddress = game::ClassifyAABB;

// The flags one arithmetic instruction with all four lanes (dest xyzw) sets: Z / S / O per lane, as vu::macro_flags.
struct Flags {
    __m128i zero = _mm_setzero_si128(), sign = _mm_setzero_si128(), over = _mm_setzero_si128();  // any instruction so far
    __m128i last;
    void note(__m128i x) {
        zero = _mm_or_si128(zero, _mm_cmpeq_epi32(_mm_and_si128(x, splat(0x7F800000u)), _mm_setzero_si128()));
        sign = _mm_or_si128(sign, x);
        over = _mm_or_si128(over, _mm_cmpeq_epi32(_mm_and_si128(x, splat(0x7FFFFFFFu)), splat(0x7FFFFFFFu)));
        last = x;
    }
    // MAC from the last instruction; status: its Z / S / O, the sticky copies of every instruction's, D and I kept
    void apply(ps2::Vu0Regs &v) const {
        ps2::Reg128 r;
        store(r.w, last);
        const std::uint32_t old = v.status;
        ps2::vu::macro_flags(v, r, 15u);  // MAC and status of the last instruction, sticky from `old`
        const auto any = [](__m128i m) { return _mm_movemask_ps(_mm_castsi128_ps(m)) != 0; };
        const std::uint32_t sticky = (any(zero) ? 1u : 0u) | (any(sign) ? 2u : 0u) | (any(over) ? 8u : 0u);
        v.status = (v.status | sticky << 6 | (old & 0xFC0u));
    }
};

// VU0 CLIP of fs.xyz against |ft.w| (fp::key order: denormals as zero, signed magnitudes), four corners onto the
// 24-bit history in `clip`, as vu::clip does them one by one
inline std::uint32_t clip(std::uint32_t history, __m128i v) {
    static constexpr std::uint8_t spread[8] = {0, 1, 4, 5, 16, 17, 20, 21};  // bits 0, 1, 2 -> 0, 2, 4
    const __m128i flushed = ps2::fp4::flush(v);
    const __m128i magnitude = _mm_and_si128(flushed, splat(0x7FFFFFFFu));
    const __m128i keys = _mm_sign_epi32(magnitude, flushed);   // signed magnitudes
    const __m128i w = _mm_shuffle_epi32(magnitude, 0xFF);       // key(|w|)
    const unsigned plus = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(keys, w)))) & 7u;
    const unsigned minus = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(_mm_sub_epi32(_mm_setzero_si128(), w), keys)))) & 7u;
    return ((history << 6) | spread[plus] | spread[minus] << 1) & 0xFFFFFFu;
}

inline std::uint32_t clip4(std::uint32_t history, __m128i a, __m128i b, __m128i c, __m128i d) {
    return clip(clip(clip(clip(history, a), b), c), d);
}

void classify_aabb(ps2::Cpu &c) {
    using namespace ps2::fp4;
    ps2::Vu0Regs &v = c.vu0;
    const std::uint32_t pmin = c.r[4].w[0], pmax = c.r[5].w[0], pm = c.r[6].w[0];
    ps2::Reg128 in[6];
    ps2::ld128(pmin & ~15u, in[0]);
    ps2::ld128(pmax & ~15u, in[1]);
    for (int k = 0; k < 4; ++k) ps2::ld128((pm + 16u * static_cast<std::uint32_t>(k)) & ~15u, in[2 + k]);
    const __m128i v2 = load(in[0].w), row0 = load(in[2].w), row1 = load(in[3].w), row2 = load(in[4].w), row3 = load(in[5].w);
    std::uint32_t history = pmax & 0xFFFFFFu;  // ctc2 CLIP, a1
    Flags flags;
    const __m128i v3 = vsub(load(in[1].w), v2);  // size = max - min
    flags.note(v3);
    alignas(16) std::uint32_t mn[4], sz[4];
    store(mn, v2), store(sz, v3);
    __m128i acc = vmul(row0, splat(mn[0]));
    flags.note(acc);
    acc = vadd(acc, vmul(row1, splat(mn[1])));
    flags.note(acc);
    acc = vadd(acc, vmul(row2, splat(mn[2])));
    flags.note(acc);
    __m128i v8 = vadd(acc, vmul(row3, splat(v.vf[0].w[3])));  // + row 3 * VF0.w: the min corner in clip space
    flags.note(v8);
    const __m128i v9 = vmul(row0, splat(sz[0]));
    flags.note(v9);
    const __m128i v10 = vmul(row1, splat(sz[1]));
    flags.note(v10);
    const __m128i v11 = vmul(row2, splat(sz[2]));
    flags.note(v11);
    __m128i v17 = vadd(v8, v9);
    flags.note(v17);
    __m128i v18 = vadd(v8, v9);
    flags.note(v18);
    v18 = vadd(v18, v10);
    flags.note(v18);
    __m128i v19 = vadd(v8, v10);
    flags.note(v19);
    history = clip4(history, v8, v17, v18, v19);  // the corners at min.z
    v8 = vadd(v8, v11);
    flags.note(v8);
    v17 = vadd(v17, v11);
    flags.note(v17);
    v18 = vadd(v18, v11);
    flags.note(v18);
    v19 = vadd(v19, v11);
    flags.note(v19);
    const std::uint32_t first = history;
    history = clip4(history, v8, v17, v18, v19);  // the corners at max.z
    const std::uint32_t second = history;

    // the architectural state the original leaves
    store(v.vf[2].w, v2), store(v.vf[3].w, v3);
    for (int k = 0; k < 4; ++k) v.vf[4 + k] = in[2 + k];
    store(v.vf[8].w, v8), store(v.vf[9].w, v9), store(v.vf[10].w, v10), store(v.vf[11].w, v11);
    store(v.vf[17].w, v17), store(v.vf[18].w, v18), store(v.vf[19].w, v19);
    store(v.acc.w, acc);
    flags.apply(v);
    v.clip = history;
    ps2::set32(c.r[5], first);
    ps2::set32(c.r[6], second);
    c.r[2].d[0] = c.r[5].d[0] & 63ull;
    if (c.r[5].d[0] == 0 && c.r[6].d[0] == 0) {
        c.budget -= 48;
        ps2::set32(c.r[2], 2u);
        return;
    }
    c.budget -= c.r[5].d[0] != 0 ? 69 : 71;
    // the outside test: some plane bit set in all 8 corners' flags (the six-bit fields of both CLIP readings)
    const auto field = [](std::uint64_t x, int shift) { return static_cast<std::uint64_t>(static_cast<std::int64_t>(x << shift) >> 32); };
    const std::uint64_t r5 = c.r[5].d[0], r6 = c.r[6].d[0];
    std::uint64_t r2 = field(c.r[2].d[0], 32) & field(r5, 26) & field(r5, 20) & field(r5, 14);
    r2 = r2 & field(r6, 32) & field(r6, 26) & field(r6, 20) & field(r6, 14);
    c.r[3].d[0] = field(r6, 14);
    c.r[4].d[0] = field(r6, 26);
    c.r[5].d[0] = field(r6, 20);
    c.r[2].d[0] = r2 < 1ull ? 1ull : 0ull;
}

}

// The same classification without the CPU (H14: the scenery walks on worker threads): the same fp4 operations in the
// same order, so the same result in the exact and the relaxed render window; `cycles` what the port charges (48 when all
// inside, else 69 / 71). The VU0 registers and flags are not touched.
std::uint32_t classify_aabb_pure(const ps2::Reg128 &min, const ps2::Reg128 &max, const ps2::Reg128 *rows, int &cycles) {
    using namespace ps2::fp4;
    const __m128i v2 = load(min.w), row0 = load(rows[0].w), row1 = load(rows[1].w), row2 = load(rows[2].w), row3 = load(rows[3].w);
    const __m128i v3 = vsub(load(max.w), v2);
    alignas(16) std::uint32_t mn[4], sz[4];
    store(mn, v2), store(sz, v3);
    __m128i acc = vmul(row0, splat(mn[0]));
    acc = vadd(acc, vmul(row1, splat(mn[1])));
    acc = vadd(acc, vmul(row2, splat(mn[2])));
    __m128i v8 = vadd(acc, vmul(row3, splat(0x3F800000u)));  // VF0.w
    const __m128i v9 = vmul(row0, splat(sz[0])), v10 = vmul(row1, splat(sz[1])), v11 = vmul(row2, splat(sz[2]));
    __m128i v17 = vadd(v8, v9);
    __m128i v18 = vadd(v8, v9);
    v18 = vadd(v18, v10);
    __m128i v19 = vadd(v8, v10);
    std::uint32_t history = clip4(0, v8, v17, v18, v19);  // the 24-bit history holds only these 8 corners at the end
    v8 = vadd(v8, v11), v17 = vadd(v17, v11), v18 = vadd(v18, v11), v19 = vadd(v19, v11);
    const std::uint32_t first = history;
    history = clip4(history, v8, v17, v18, v19);
    const std::uint64_t r5 = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(first)));
    const std::uint64_t r6 = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(history)));
    if (r5 == 0 && r6 == 0) {
        cycles = 48;
        return 2;
    }
    cycles = r5 != 0 ? 69 : 71;
    const auto field = [](std::uint64_t x, int shift) { return static_cast<std::uint64_t>(static_cast<std::int64_t>(x << shift) >> 32); };
    std::uint64_t r2 = field(r5 & 63ull, 32) & field(r5, 26) & field(r5, 20) & field(r5, 14);
    r2 = r2 & field(r6, 32) & field(r6, 26) & field(r6, 20) & field(r6, 14);
    return r2 < 1ull ? 1u : 0u;
}

#else  // no fp4 here
constexpr std::uint32_t kAddress = game::ClassifyAABB;
void classify_aabb(ps2::Cpu &) {}  // (never run: hook() hands ClassifyAABB to the game's own code)
}  // namespace (anonymous)
std::uint32_t classify_aabb_pure(const ps2::Reg128 &, const ps2::Reg128 &, const ps2::Reg128 *, int &cycles) {
    cycles = 0;  // (never called: scenery.cpp's native walk is off without fp4)
    return 2;
}
#endif

namespace {

bool g_bypass = false;
CheckStats g_stats{"ClassifyAABB"};

bool hook(ps2::Cpu &c) {
#if !(defined(__AVX2__) || defined(__aarch64__))
    (void)c;
    return false;  // (no fp4: the game's own ClassifyAABB)
#endif
    static const bool off = switched_off("ClassifyAABB");
    if (off) return false;
    return run(c, kAddress, g_bypass, g_stats, classify_aabb);
}

}

}

NFS_NATIVE(game::ClassifyAABB_hook, "ClassifyAABB", native::port::hook);

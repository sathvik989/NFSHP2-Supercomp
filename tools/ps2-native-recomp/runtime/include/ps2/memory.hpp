#pragma once

#include "cpu.hpp"

#include <cstdint>
#include <cstring>

namespace ps2 {

// Main memory: kRamSize is the host array's capacity (the fast path compares against it, a constant); ram_size() is the
// PS2's memory size the game sees (the kernel's GetMemorySize and top of the stack, mirrors, DMA, save states): 32 MB as
// the PS2 unless PS2_RAM_MB=<64|128> (NFS_MODE=modern without PS2_RAM_MB: 128). Addresses in [ram_size(), kRamSize)
// reach the array directly on the fast path (the PS2 mirrors them, which no game here does).
inline constexpr std::uint32_t kRamSize = 128u << 20;
extern std::uint32_t g_ram_size;
inline std::uint32_t ram_size() { return g_ram_size; }
void init_ram_size();  // from the environment, before the ELF is loaded
inline constexpr std::uint32_t kScratchpadBase = 0x70000000u;
inline constexpr std::uint32_t kScratchpadSize = 16u << 10;

#ifdef PS2_LIVE_EE
// A library of main processor code compiled while the game runs (ee_live_abi.hpp) reaches the memory through a pointer it is handed
// when it is loaded: it is not linked to the runner's g_ram.
extern std::uint8_t *g_live_ram;
extern std::uint8_t *g_live_spr;
#define PS2_RAM g_live_ram
#define PS2_SPR g_live_spr
#else
extern std::uint8_t g_ram[];
extern std::uint8_t g_spr[];
#define PS2_RAM g_ram
#define PS2_SPR g_spr
#endif

extern bool g_watch_on;
extern std::uint32_t g_watch_base, g_watch_end;
void watch_hit(std::uint32_t a, std::uint32_t v, const char *via);
void watch_span(std::uint32_t a, std::uint32_t n, const char *via);
void init_watch();

template <typename T>
inline bool watched(std::uint32_t a, std::uint32_t v) {
    if (g_watch_on && a >= g_watch_base && a < g_watch_end) [[unlikely]] watch_hit(a, v, "store");
    return false;
}

std::uint8_t slow_ld8(std::uint32_t a);
std::uint16_t slow_ld16(std::uint32_t a);
std::uint32_t slow_ld32(std::uint32_t a);
std::uint64_t slow_ld64(std::uint32_t a);
void slow_ld128(std::uint32_t a, Reg128 &out);
void slow_st8(std::uint32_t a, std::uint8_t v);
void slow_st16(std::uint32_t a, std::uint16_t v);
void slow_st32(std::uint32_t a, std::uint32_t v);
void slow_st64(std::uint32_t a, std::uint64_t v);
void slow_st128(std::uint32_t a, const Reg128 &v);

template <typename T>
inline T *fast(std::uint32_t a) {
    if (a < kRamSize) [[likely]] return reinterpret_cast<T *>(PS2_RAM + a);
    if ((a >> 14) == (kScratchpadBase >> 14)) return reinterpret_cast<T *>(PS2_SPR + (a & (kScratchpadSize - 1)));
    return nullptr;
}

template <typename T>
inline T load(const void *p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

template <typename T>
inline void store(void *p, T v) { std::memcpy(p, &v, sizeof v); }

inline std::uint8_t ld8(std::uint32_t a) {
    if (auto *p = fast<std::uint8_t>(a)) return *p;
    return slow_ld8(a);
}

inline std::uint16_t ld16(std::uint32_t a) {
    if (auto *p = fast<std::uint8_t>(a)) return load<std::uint16_t>(p);
    return slow_ld16(a);
}

inline std::uint32_t ld32(std::uint32_t a) {
    if (auto *p = fast<std::uint8_t>(a)) return load<std::uint32_t>(p);
    return slow_ld32(a);
}

inline std::uint64_t ld64(std::uint32_t a) {
    if (auto *p = fast<std::uint8_t>(a)) return load<std::uint64_t>(p);
    return slow_ld64(a);
}

inline void ld128(std::uint32_t a, Reg128 &out) {
    if (auto *p = fast<std::uint8_t>(a)) { std::memcpy(&out, p, 16); return; }
    slow_ld128(a, out);
}

// (H135, NATIVE_ENGINE_PLAN.md "S") The stores' slim path: one compare against g_store_limit (the main memory's size; 0
// while a watch is on, so every store then takes the checked path) and the store, forced inline; everything else - the
// watch, the scratchpad, the hardware registers - out of line in st*_checked (memory.cpp), which is the store as it was.
// Before: each store tested the watch switch and both ranges, and the compiler kept st32 / st64 / st128 as calls from the
// big units (0.4 ms a tick in them at 16 racers). The same bytes written. Not in live-compiled code (its memory comes
// through pointers).
// **OFF unless PS2_SLIM_STORES_ON is defined - measured SLOWER** (H135, 2026-12-10, two runs each: the game thread racers16
// 8.97 -> 9.42 / 9.46 ms a tick, the drive 5.46 -> 5.69 / 5.71): the limit is a load at every store where the old test
// compares against a constant, and the inlined sequence at thousands of sites costs more than the calls saved.
#if !defined(PS2_LIVE_EE) && defined(PS2_SLIM_STORES_ON)
#define PS2_SLIM_STORES 1
extern std::uint32_t g_store_limit;
void st8_checked(std::uint32_t a, std::uint8_t v);
void st16_checked(std::uint32_t a, std::uint16_t v);
void st32_checked(std::uint32_t a, std::uint32_t v);
void st64_checked(std::uint32_t a, std::uint64_t v);
void st128_checked(std::uint32_t a, const Reg128 &v);
#define PS2_STORE_INLINE inline __attribute__((always_inline))
PS2_STORE_INLINE void st8(std::uint32_t a, std::uint8_t v) {
    if (a < g_store_limit) [[likely]] { PS2_RAM[a] = v; return; }
    st8_checked(a, v);
}
PS2_STORE_INLINE void st16(std::uint32_t a, std::uint16_t v) {
    if (a < g_store_limit) [[likely]] { store(PS2_RAM + a, v); return; }
    st16_checked(a, v);
}
PS2_STORE_INLINE void st32(std::uint32_t a, std::uint32_t v) {
    if (a < g_store_limit) [[likely]] { store(PS2_RAM + a, v); return; }
    st32_checked(a, v);
}
PS2_STORE_INLINE void st64(std::uint32_t a, std::uint64_t v) {
    if (a < g_store_limit) [[likely]] { store(PS2_RAM + a, v); return; }
    st64_checked(a, v);
}
PS2_STORE_INLINE void st128(std::uint32_t a, const Reg128 &v) {
    if (a < g_store_limit) [[likely]] { std::memcpy(PS2_RAM + a, &v, 16); return; }
    st128_checked(a, v);
}
#else
inline void st8(std::uint32_t a, std::uint8_t v) {
    watched<std::uint8_t>(a, v);
    if (auto *p = fast<std::uint8_t>(a)) { *p = v; return; }
    slow_st8(a, v);
}

inline void st16(std::uint32_t a, std::uint16_t v) {
    watched<std::uint16_t>(a, v);
    if (auto *p = fast<std::uint8_t>(a)) { store(p, v); return; }
    slow_st16(a, v);
}

inline void st32(std::uint32_t a, std::uint32_t v) {
    watched<std::uint32_t>(a, v);
    if (auto *p = fast<std::uint8_t>(a)) { store(p, v); return; }
    slow_st32(a, v);
}

inline void st64(std::uint32_t a, std::uint64_t v) {
    watched<std::uint32_t>(a, static_cast<std::uint32_t>(v));
    if (auto *p = fast<std::uint8_t>(a)) { store(p, v); return; }
    slow_st64(a, v);
}

inline void st128(std::uint32_t a, const Reg128 &v) {
    watched<std::uint32_t>(a, v.w[0]);
    if (auto *p = fast<std::uint8_t>(a)) { std::memcpy(p, &v, 16); return; }
    slow_st128(a, v);
}
#endif

inline std::uint64_t mask_below(std::uint32_t bits) { return bits >= 64 ? ~0ull : (1ull << bits) - 1; }

inline void lwl(Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (3u - (a & 3u)) * 8u;
    const std::uint32_t mem = ld32(a & ~3u);
    const std::uint32_t v = (mem << shift) | (rt.w[0] & static_cast<std::uint32_t>(mask_below(shift)));
    rt.sd[0] = static_cast<std::int32_t>(v);
}

inline void lwr(Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (a & 3u) * 8u;
    const std::uint32_t mem = ld32(a & ~3u);
    const std::uint32_t v = (mem >> shift) | (rt.w[0] & ~static_cast<std::uint32_t>(mask_below(32 - shift)));
    if (shift == 0) rt.sd[0] = static_cast<std::int32_t>(v);
    else rt.w[0] = v;
}

inline void ldl(Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (7u - (a & 7u)) * 8u;
    const std::uint64_t mem = ld64(a & ~7u);
    rt.d[0] = (mem << shift) | (rt.d[0] & mask_below(shift));
}

inline void ldr(Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (a & 7u) * 8u;
    const std::uint64_t mem = ld64(a & ~7u);
    rt.d[0] = (mem >> shift) | (rt.d[0] & ~mask_below(64 - shift));
}

inline void swl(const Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (3u - (a & 3u)) * 8u;
    const std::uint32_t mem = ld32(a & ~3u);
    st32(a & ~3u, (rt.w[0] >> shift) | (mem & ~static_cast<std::uint32_t>(mask_below(32 - shift))));
}

inline void swr(const Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (a & 3u) * 8u;
    const std::uint32_t mem = ld32(a & ~3u);
    st32(a & ~3u, (rt.w[0] << shift) | (mem & static_cast<std::uint32_t>(mask_below(shift))));
}

inline void sdl(const Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (7u - (a & 7u)) * 8u;
    const std::uint64_t mem = ld64(a & ~7u);
    st64(a & ~7u, (rt.d[0] >> shift) | (mem & ~mask_below(64 - shift)));
}

inline void sdr(const Reg128 &rt, std::uint32_t a) {
    const std::uint32_t shift = (a & 7u) * 8u;
    const std::uint64_t mem = ld64(a & ~7u);
    st64(a & ~7u, (rt.d[0] << shift) | (mem & mask_below(shift)));
}

}

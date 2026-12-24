// VU0's MAC / status flags are not kept for this game (2026-12-14; NATIVE_PORT.md "VU0's flags nobody reads").
//
// After every COP2 macro instruction that computes (vadd, vmul, vmadd ...) the PS2 sets VU0's MAC flags (zero / sign /
// overflow a lane) and the status register's summary and sticky bits; the runtime did the same (ps2/vu.hpp
// macro_flags: three compares, three masks, the status's bits - behind each of the collision code's vector operations,
// 1.3 ms of a 16-car pack's slow frame). The game can read them in two ways only, and does neither:
//  - cfc2 of control register 16 (status) or 17 (MAC): the executable has ONE of each (release 0x00281454 /
//    0x00281460; beta 0x0027966C / 0x00279678), both in sceDevVu0GetCnd (Sony's debug library: all of VU0's registers
//    into a structure; release 0x00281438), which nothing calls and no table points to (no jal / j to it, its address
//    nowhere in the image); ctc2 of 16 / 17 only in its twin sceDevVu0PutCnd (0x00281518), the same.
//  - a VU0 microprogram's flag instructions: the only vcallms / vcallmsr is in sceDevVu0Exec (0x00281424: the same
//    library, not called), and the game sends VIF0 no microprogram to run.
// So the flags are state no game code can see. The runtime's word for that is ps2::vu::macro_flags_unread: the flags
// stay as they are; should cfc2 / ctc2 of 16 / 17 or a VU0 microprogram run after all, the runtime says so once on
// stderr ("[vu0] ... reads VU0's MAC / status flags") and keeps them from there on.
// What is the same: every register and byte of memory the game reads, both oracles. What is not: the two flag
// registers themselves (in a save state too).
//
//   NFS_VU0_FLAGS=1   the flags kept as the PS2 keeps them

#include "ps2/vu.hpp"

#include <cstdlib>

namespace {

const bool g_set = [] {
    const char *e = std::getenv("NFS_VU0_FLAGS");
    if (!(e && *e == '1')) ps2::vu::macro_flags_unread(true);
    return true;
}();

}  // namespace

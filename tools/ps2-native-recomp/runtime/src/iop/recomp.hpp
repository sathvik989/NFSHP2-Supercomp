#pragma once
// The IOP's modules recompiled ahead of time (H125 step 5; on by default, PS2_IOP_RECOMP=0 the interpreter; NATIVE_ENGINE_PLAN.md "Phase 1"): the generator
// (recomp/ioprecomp.cpp, run by scripts/iop_recomp.py from the user's disc - its output is never committed) turns a module's
// MIPS code into one C++ function per guest function. Each does exactly what the interpreter (cpu.cpp execute) does,
// instruction for instruction: the same registers, memory accesses, budget (one cycle an instruction) and pc / npc; every
// instruction is a place it can stop (the budget ran out, a thread switch is pending) and start again, so a preemption in
// the middle of a function stops and resumes inside compiled code. This header is what the generated code uses.
#include "iop.hpp"
#include "kernel.hpp"

#include <cstdint>
#include <cstring>

namespace ps2::iop::rc {

// A generated function: runs from c.pc (one of its instructions; c.npc the next pc, the branch's decision in a delay slot)
// until the budget is spent or a thread switch is pending (true), or control goes where no recompiled code is (false: the
// interpreter runs the instruction at c.pc next - always the right one). Leaving the function for another recompiled one
// is a tail call (RC_TAIL: no return to the interpreter's loop between them).
using Function = bool (*)(Cpu &c, std::int64_t &budget);
#if defined(__clang__)
#define RC_TAIL [[clang::musttail]]
#else
#define RC_TAIL [[gnu::musttail]]
#endif

struct FunctionEntry {
    std::uint32_t start, end;  // [start, end) guest addresses
    Function fn;
    const char *name;          // the guest function's name (the module's symbols), for hooks and profiles
};

struct Module {
    const char *name;               // the module's name as the IOP knows it (kernel::modules())
    std::uint32_t base;             // where the code was generated for
    std::uint32_t size;             // the bytes it covers from base
    const std::uint32_t *words;     // the relocated code / data as generated (size / 4 words), checked against IOP RAM
    const std::uint8_t *stub_mask;  // per word: 2 code (compared with IOP RAM, run by `functions`), 1 an import stub (patched
                                    // at link time: not compared, stepped as the interpreter would), 0 data (neither)
    const FunctionEntry *functions; // sorted by start
    std::uint32_t function_count;
};

// The generated units register their modules from static initialisers (they are linked straight into the executable).
void register_module(const Module &m);

// on unless PS2_IOP_RECOMP=0 (and not with PS2_WATCH_IOP, whose store watch only the interpreter has)
bool enabled();
// the 4 KB pages of IOP RAM a recompiled module has code in: the interpreter only asks run() there
extern bool g_page[kRamSize >> 12];
inline bool maybe(std::uint32_t pc) {
    const std::uint32_t p = phys(pc);
    return p < kRamSize && g_page[p >> 12];
}

// The interpreter's hook (cpu.cpp execute): when c.pc is in a recompiled module that is loaded where it was generated
// for (and its words match), runs it (and what it goes on to) and returns true when it stopped for the budget or a pending
// switch; false: the interpreter goes on with the instruction at c.pc.
bool run(Cpu &c, std::int64_t &budget);
// for the generated code: goes on at c.pc (c.npc = c.pc + 4) in whatever recompiled code has it, else false
bool next(Cpu &c, std::int64_t &budget);
// for the generated code: an entry it does not have (c.npc not what it expects there): counted, false (the interpreter)
bool decline();
// the interpreter's instructions while the recompiled modules are on, counted by 4 KB page (rc::report says which module)
extern std::uint64_t g_interpreted[(kRamSize >> 12) + 1];
inline void interpreted(std::uint32_t pc) {
    const std::uint32_t p = phys(pc);
    ++g_interpreted[p < kRamSize ? p >> 12 : kRamSize >> 12];
}
// at the end of a run (system.cpp): which modules ran recompiled, and how many instructions of theirs the interpreter took
void report();

// ---- for the generated code: memory as read8..write32 do it (hw.cpp), RAM directly. A non-RAM access goes to the hardware,
// which may reach the kernel: c.pc / c.npc are first set to where the interpreter has them then (the instruction after this
// one: `pc` / `npc` below), and `g_slow` says it happened (a thread switch may be pending now: the generated code looks)
extern bool g_slow;

// IOP RAM's words and halfwords as their own types (packed: any address, as the interpreter's memcpy): the compiler then
// knows a guest store does not change the guest registers in Cpu (type-based alias analysis), and keeps them in host
// registers across it - with char-typed stores it reloads them all after every one
struct __attribute__((packed)) RamWord { std::uint32_t v; };
struct __attribute__((packed)) RamHalf { std::uint16_t v; };
inline std::uint32_t &ram_word(std::uint32_t p) { return reinterpret_cast<RamWord *>(g_ram + (p & (kRamSize - 1)))->v; }
inline std::uint16_t &ram_half(std::uint32_t p) { return reinterpret_cast<RamHalf *>(g_ram + (p & (kRamSize - 1)))->v; }

inline void at(Cpu &c, std::uint32_t pc, std::uint32_t npc) {
    c.pc = pc;
    c.npc = npc;
    g_slow = true;
}
inline std::uint32_t lw(Cpu &c, std::uint32_t a, std::uint32_t pc, std::uint32_t npc) {
    const std::uint32_t p = phys(a);
    if (p < 0x00800000u) return ram_word(p);
    at(c, pc, npc);
    return read32(a);
}
inline std::uint16_t lhu(Cpu &c, std::uint32_t a, std::uint32_t pc, std::uint32_t npc) {
    const std::uint32_t p = phys(a);
    if (p < 0x00800000u) return ram_half(p);
    at(c, pc, npc);
    return read16(a);
}
inline std::uint8_t lbu(Cpu &c, std::uint32_t a, std::uint32_t pc, std::uint32_t npc) {
    const std::uint32_t p = phys(a);
    if (p < 0x00800000u) return g_ram[p & (kRamSize - 1)];
    at(c, pc, npc);
    return read8(a);
}
inline void sw(Cpu &c, std::uint32_t a, std::uint32_t v, std::uint32_t pc, std::uint32_t npc) {
    const std::uint32_t p = phys(a);
    if (p < 0x00800000u) {
        ram_word(p) = v;
        return;
    }
    at(c, pc, npc);
    write32(a, v);
}
inline void sh(Cpu &c, std::uint32_t a, std::uint16_t v, std::uint32_t pc, std::uint32_t npc) {
    const std::uint32_t p = phys(a);
    if (p < 0x00800000u) {
        ram_half(p) = v;
        return;
    }
    at(c, pc, npc);
    write16(a, v);
}
inline void sb(Cpu &c, std::uint32_t a, std::uint8_t v, std::uint32_t pc, std::uint32_t npc) {
    const std::uint32_t p = phys(a);
    if (p < 0x00800000u) {
        g_ram[p & (kRamSize - 1)] = v;
        return;
    }
    at(c, pc, npc);
    write8(a, v);
}
// The generated code's own RAM path (H125 step 5): the test inline, RAM through `ram` (the function's local copy of g_ram's
// address: no GOT load per access), the hardware path out of line (rc::slow_*: c.pc / c.npc set as the interpreter has them,
// then read8..write32) with the kernel-state check only after it
#define RC_RAM(a) (!((a) & 0x1F800000u))
#define RC_W(a) (reinterpret_cast<ps2::iop::rc::RamWord *>(ram + ((a) & 0x1FFFFFu))->v)
#define RC_H(a) (reinterpret_cast<ps2::iop::rc::RamHalf *>(ram + ((a) & 0x1FFFFFu))->v)
#define RC_B(a) (ram[(a) & 0x1FFFFFu])
std::uint32_t slow_lw(Cpu &c, std::uint32_t a, std::uint32_t pc, std::uint32_t npc);
std::uint16_t slow_lhu(Cpu &c, std::uint32_t a, std::uint32_t pc, std::uint32_t npc);
std::uint8_t slow_lbu(Cpu &c, std::uint32_t a, std::uint32_t pc, std::uint32_t npc);
void slow_sw(Cpu &c, std::uint32_t a, std::uint32_t v, std::uint32_t pc, std::uint32_t npc);
void slow_sh(Cpu &c, std::uint32_t a, std::uint16_t v, std::uint32_t pc, std::uint32_t npc);
void slow_sb(Cpu &c, std::uint32_t a, std::uint8_t v, std::uint32_t pc, std::uint32_t npc);

// after a memory access: true when it went to the hardware and a thread switch is now pending (the generated code stops;
// c.pc / c.npc are set already)
inline bool stop_after_access() {
    if (!g_slow) return false;
    g_slow = false;
    return kernel::switch_pending();
}

// what the interpreter does for the instructions that need the kernel (cpu.cpp, the same code): c.pc / c.npc set to the next
// instruction first, as the interpreter has them; the generated code then stops when a switch is pending, else goes on at
// c.pc (a syscall may have moved it)
void syscall(Cpu &c, std::uint32_t pc);
void cop0(Cpu &c, std::uint32_t w);
void bad(Cpu &c, std::uint32_t pc, std::uint32_t w);

}  // namespace ps2::iop::rc

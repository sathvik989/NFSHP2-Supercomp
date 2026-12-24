#include "recomp.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace ps2::iop {
void cop0_exec(Cpu &c, std::uint32_t w);  // cpu.cpp: the interpreter's COP0 case
}

namespace ps2::iop::rc {

bool g_slow = false;
// the runtime kernel's area (kernel.cpp kKernelBase .. kInterruptStack): its HLE stubs run here too
constexpr std::uint32_t kKernelStubs = 0x00001000u, kKernelStubsEnd = 0x0001F000u;
bool g_page[kRamSize >> 12] = {};
std::uint64_t g_interpreted[(kRamSize >> 12) + 1] = {};

namespace {

struct Loaded {
    const Module *m;
    int state = 0;          // 0 not checked yet, 1 runs, -1 not (another module there, or other code)
    std::size_t seen = 0;   // kernel::modules().size() when checked (a module loaded or unloaded since: checked again)
    std::vector<Function> by_word;  // per word: the function that has it, a stub stepper, or null (data)
};

// how often an instruction of a recompiled module went to the interpreter after all (an entry its code does
// not have; printed at the end with rc::report) - 0 in a race is the aim
std::uint64_t g_declined = 0;

std::vector<Loaded> &modules() {
    static std::vector<Loaded> list;
    return list;
}

bool run_stub(Cpu &c, std::int64_t &budget);

// The module is loaded where its code was generated for and its code words are the generated ones (data and the import
// stubs, which the loader patches, are not compared)
bool check(Loaded &l) {
    const Module &m = *l.m;
    l.seen = kernel::modules().size();
    l.state = -1;
    bool found = false;
    for (const auto &[id, k] : kernel::modules())
        if (k.name == m.name && k.base == m.base) found = true;
    if (!found) return false;
    std::uint32_t code = 0;
    for (std::uint32_t i = 0; i < m.size / 4; ++i) {
        if (m.stub_mask[i] != 2) continue;
        ++code;
        if (ram32(m.base + i * 4) != m.words[i]) {
            std::fprintf(stderr, "[iop-recomp] %s at 0x%08X: the word at 0x%08X is 0x%08X, generated from 0x%08X - the interpreter runs it\n", m.name, m.base,
                         m.base + i * 4, ram32(m.base + i * 4), m.words[i]);
            return false;
        }
    }
    l.by_word.assign(m.size / 4, nullptr);
    for (std::uint32_t k = 0; k < m.function_count; ++k)
        for (std::uint32_t a = m.functions[k].start; a < m.functions[k].end; a += 4) l.by_word[(a - m.base) / 4] = m.functions[k].fn;
    for (std::uint32_t i = 0; i < m.size / 4; ++i)
        if (m.stub_mask[i] == 1) l.by_word[i] = run_stub;
    l.state = 1;
    std::fprintf(stderr, "[iop-recomp] %s at 0x%08X runs recompiled (%u functions, %u code words checked)\n", m.name, m.base, m.function_count, code);
    return true;
}

// The recompiled code that has `pc`, or null
Function find(std::uint32_t pc) {
    for (Loaded &l : modules()) {
        const std::uint32_t off = pc - l.m->base;
        if (off >= l.m->size || (off & 3u)) continue;
        if (l.state == 0 || l.seen != kernel::modules().size()) check(l);
        if (l.state != 1) return nullptr;
        return l.by_word[off / 4];
    }
    // the runtime kernel's own HLE stubs (kernel.cpp hle_stub: one trap word each in its area 0x1000-0x1F000 - the interrupt
    // and callback return, the RPC loop / finish, a thread's exit): stepped like an import stub
    const std::uint32_t p = phys(pc);
    if (p >= kKernelStubs && p < kKernelStubsEnd && !(p & 3u) && (ram32(p) >> 26) == kHleOpcode) return run_stub;
    return nullptr;
}

// One instruction of an import stub as the interpreter runs it: the loader patched it to `j <export>` (a guest library) with
// a nop behind it, or to the HLE opcode (a library the runtime answers); the word behind an HLE stub (addiu zero, zero, n)
// does nothing. Anything else: the interpreter.
bool run_stub(Cpu &c, std::int64_t &budget) {
    const std::uint32_t pc = c.pc, w = ram32(pc);
    const std::uint32_t op = w >> 26;
    if (!(w == 0 || op == 0x02u || op == kHleOpcode || (w & 0xFFFF0000u) == 0x24000000u)) return false;
    if (budget-- <= 0) return true;
    c.pc = c.npc;
    c.npc += 4;
    if (op == 0x02u) c.npc = (pc & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
    if (op == kHleOpcode) {
        c.pc = c.r[31];
        c.npc = c.pc + 4;
        c.r[0] = 0;
        call_hle(c, w & 0x03FFFFFFu);
        c.r[0] = 0;
        if (kernel::switch_pending()) return true;
    }
    c.r[0] = 0;
    // (after `j`, c.npc is the target: the nop behind it runs here next, then the target)
    if (c.npc != c.pc + 4) {
        if (c.pc - pc != 4 || ram32(c.pc) != 0) return false;
        if (budget-- <= 0) return true;
        c.pc = c.npc;
        c.npc += 4;
    }
    RC_TAIL return next(c, budget);
}

}  // namespace

// The recompiled modules run instead of the interpreter (default; shown exact 2026-12-08: the chip's write log, the RPC reply
// times, the audio, gameplay_check and the release oracle); PS2_IOP_RECOMP=0: the interpreter
bool enabled() {
    static const bool on = [] {
        const char *v = std::getenv("PS2_IOP_RECOMP");
        return !(v && *v == '0') && !std::getenv("PS2_WATCH_IOP");
    }();
    return on;
}

void register_module(const Module &m) {
    for (std::uint32_t a = kKernelStubs; a < kKernelStubsEnd; a += 0x1000u) g_page[a >> 12] = true;
    modules().push_back(Loaded{&m});
    for (std::uint32_t a = phys(m.base) & ~0xFFFu; a < phys(m.base) + m.size; a += 0x1000u) g_page[(a & (kRamSize - 1)) >> 12] = true;
}

bool next(Cpu &c, std::int64_t &budget) {
    const Function f = find(c.pc);
    if (!f) return false;
    RC_TAIL return f(c, budget);
}

bool decline() {
    ++g_declined;
    return false;
}

// PS2_IOP_RECOMP_TIME=1: the host time inside the recompiled code (with the kernel calls it makes), and how often it is entered
std::uint64_t g_time_ns = 0, g_calls = 0, g_cycles = 0;
bool run(Cpu &c, std::int64_t &budget) {
    static const bool timing = std::getenv("PS2_IOP_RECOMP_TIME") != nullptr;
    if (!timing) return next(c, budget);
    const auto t0 = std::chrono::steady_clock::now();
    const std::int64_t b0 = budget;
    const bool r = next(c, budget);
    g_time_ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    g_cycles += static_cast<std::uint64_t>(b0 - std::max<std::int64_t>(budget, 0));
    ++g_calls;
    return r;
}

void report() {
    if (!enabled()) return;
    for (const Loaded &l : modules())
        std::fprintf(stderr, "[iop-recomp] %s: %s\n", l.m->name, l.state == 1 ? "ran recompiled" : l.state == 0 ? "never entered" : "NOT run (did not match)");
    std::fprintf(stderr, "[iop-recomp] instructions of the recompiled modules the interpreter took: %llu\n", static_cast<unsigned long long>(g_declined));
    // everything the interpreter ran, by the module its page is in (the aim: nothing in a race; the count is the whole run)
    std::map<std::string, std::uint64_t> by;
    for (std::uint32_t i = 0; i <= (kRamSize >> 12); ++i) {
        if (!g_interpreted[i]) continue;
        char page[48];
        std::snprintf(page, sizeof page, "kernel / other (page 0x%05X)", i << 12);
        std::string name = i == (kRamSize >> 12) ? "outside RAM" : page;
        for (const auto &[id, m] : kernel::modules())
            if ((i << 12) + 0xFFFu >= phys(m.base) && (i << 12) < phys(m.base) + m.size) name = m.name;
        by[name] += g_interpreted[i];
    }
    for (const auto &[name, n] : by) std::fprintf(stderr, "[iop-recomp] interpreted in %s: %llu instructions\n", name.c_str(), static_cast<unsigned long long>(n));
    if (g_calls) std::fprintf(stderr, "[iop-recomp] time in the recompiled code: %.3f ms in all, %llu entries, %llu cycles (%.1f ns a cycle, %.0f cycles an entry)\n",
                              g_time_ns / 1e6, static_cast<unsigned long long>(g_calls), static_cast<unsigned long long>(g_cycles), double(g_time_ns) / double(g_cycles ? g_cycles : 1),
                              double(g_cycles) / double(g_calls));
}

std::uint32_t slow_lw(Cpu &c, std::uint32_t a, std::uint32_t pc, std::uint32_t npc) { c.pc = pc, c.npc = npc; return read32(a); }
std::uint16_t slow_lhu(Cpu &c, std::uint32_t a, std::uint32_t pc, std::uint32_t npc) { c.pc = pc, c.npc = npc; return read16(a); }
std::uint8_t slow_lbu(Cpu &c, std::uint32_t a, std::uint32_t pc, std::uint32_t npc) { c.pc = pc, c.npc = npc; return read8(a); }
void slow_sw(Cpu &c, std::uint32_t a, std::uint32_t v, std::uint32_t pc, std::uint32_t npc) { c.pc = pc, c.npc = npc; write32(a, v); }
void slow_sh(Cpu &c, std::uint32_t a, std::uint16_t v, std::uint32_t pc, std::uint32_t npc) { c.pc = pc, c.npc = npc; write16(a, v); }
void slow_sb(Cpu &c, std::uint32_t a, std::uint8_t v, std::uint32_t pc, std::uint32_t npc) { c.pc = pc, c.npc = npc; write8(a, v); }

void syscall(Cpu &c, std::uint32_t pc) { kernel::syscall(c, pc); }
void cop0(Cpu &c, std::uint32_t w) { cop0_exec(c, w); }
void bad(Cpu &c, std::uint32_t pc, std::uint32_t w) {
    std::fprintf(stderr, "[iop] unknown instruction %08X at 0x%08X (ra 0x%08X)\n", w, pc, c.r[31]);
    kernel::fault("unknown instruction");
}

}  // namespace ps2::iop::rc

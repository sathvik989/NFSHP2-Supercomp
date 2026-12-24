// ioprecomp: an IOP module (an IRX from the user's disc) -> C++ the runtime runs instead of its interpreter (H125 step 5,
// PS2_IOP_RECOMP; runtime/src/iop/recomp.hpp says what the generated code must do). The output is made from the game's
// files and is never committed (scripts/iop_recomp.py runs this at setup, into <generated>/iop/).
//
//   ioprecomp <module.irx> <name> <base> <out.cpp>
//
// <name> / <base>: the module's name as the IOP kernel knows it and the address its loader puts it at (the runtime checks
// both, and every code word, before it runs the generated code). The module is relocated here exactly as the runtime's
// loader does it (runtime/src/iop/kernel.cpp relocate / link_imports), so the generated code carries the same words.
//
// Semantics: the runtime's interpreter (runtime/src/iop/cpu.cpp execute), instruction for instruction - not the R3000A's
// (the interpreter has no load-delay slot: a load's register is written at once, so neither has the generated code). The
// decoder of the EE recompiler (r5900.hpp) finds the instructions' kinds, targets and names; the C++ for each is written
// from the same instruction fields the interpreter switches on (an R5900 decoding differs for a few R3000 encodings the
// interpreter runs its own way: REGIMM's link / taken bits, opcode 0x3F = the runtime's HLE trap, no likely branches).
#include "r5900.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::vector<std::uint8_t> g_file;
std::uint32_t f32(std::size_t o) { std::uint32_t v; std::memcpy(&v, g_file.data() + o, 4); return v; }
std::uint16_t f16(std::size_t o) { std::uint16_t v; std::memcpy(&v, g_file.data() + o, 2); return v; }

// the module as the runtime's loader leaves it in IOP RAM (relative to its base)
std::vector<std::uint8_t> g_image;
std::uint32_t img32(std::int64_t o) {
    if (o < 0 || o + 4 > static_cast<std::int64_t>(g_image.size())) return 0;
    std::uint32_t v; std::memcpy(&v, g_image.data() + o, 4); return v;
}
void set_img32(std::int64_t o, std::uint32_t v) {
    if (o < 0 || o + 4 > static_cast<std::int64_t>(g_image.size())) return;
    std::memcpy(g_image.data() + o, &v, 4);
}

// kernel.cpp relocate(), the same steps
void relocate(std::uint32_t base, bool v2) {
    const std::uint32_t shoff = f32(32);
    const std::uint16_t shentsize = f16(46), shnum = f16(48);
    for (std::uint32_t i = 0; i < shnum; ++i) {
        const std::size_t sh = shoff + i * shentsize;
        if (f32(sh + 4) != 9) continue;
        const std::uint32_t off = f32(sh + 16), count = f32(sh + 20) / 8;
        std::int64_t hi_at = -1;
        std::uint32_t hi_word = 0;
        for (std::uint32_t k = 0; k < count; ++k) {
            const auto at = static_cast<std::int64_t>(static_cast<std::int32_t>(f32(off + k * 8)));
            const std::uint32_t type = f32(off + k * 8 + 4) & 0xFFu;
            const std::uint32_t insn = img32(at);
            switch (type) {
            case 2: set_img32(at, insn + base); break;
            case 4: set_img32(at, (insn & ~0x03FFFFFFu) | (((insn & 0x03FFFFFFu) + (base >> 2)) & 0x03FFFFFFu)); break;
            case 5:
                if (v2 && k + 1 < count) {
                    const auto next = static_cast<std::int64_t>(static_cast<std::int32_t>(f32(off + (k + 1) * 8)));
                    std::uint32_t value = static_cast<std::uint32_t>(static_cast<std::int16_t>(img32(next))) + (insn << 16) + base;
                    if (value & 0x8000u) value += 0x10000u;
                    set_img32(at, (insn & ~0xFFFFu) | (value >> 16));
                } else {
                    hi_at = at;
                    hi_word = insn;
                }
                break;
            case 6:
                if (v2) {
                    set_img32(at, (insn & ~0xFFFFu) | ((static_cast<std::uint32_t>(static_cast<std::int16_t>(insn)) + base) & 0xFFFFu));
                } else if (hi_at >= 0) {
                    std::uint32_t value = static_cast<std::uint32_t>(static_cast<std::int16_t>(insn)) + (hi_word << 16) + base;
                    set_img32(at, (insn & ~0xFFFFu) | (value & 0xFFFFu));
                    if (value & 0x8000u) value += 0x10000u;
                    set_img32(hi_at, (hi_word & ~0xFFFFu) | (value >> 16));
                    hi_at = -1;
                } else {
                    set_img32(at, (insn & ~0xFFFFu) | ((static_cast<std::uint32_t>(static_cast<std::int16_t>(insn)) + base) & 0xFFFFu));
                }
                break;
            default: break;
            }
        }
    }
}

// What an instruction does to control flow, read from the fields the interpreter uses
enum class Kind { Plain, Branch, Jump, JumpReg, Kernel, Bad };

Kind kind_of(std::uint32_t w) {
    const std::uint32_t op = w >> 26, fn = w & 63u;
    switch (op) {
    case 0x00:
        switch (fn) {
        case 0x08: case 0x09: return Kind::JumpReg;
        case 0x0C: return Kind::Kernel;
        case 0x00: case 0x02: case 0x03: case 0x04: case 0x06: case 0x07: case 0x0D: case 0x0F:
        case 0x10: case 0x11: case 0x12: case 0x13: case 0x18: case 0x19: case 0x1A: case 0x1B:
        case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25: case 0x26: case 0x27: case 0x2A: case 0x2B:
            return Kind::Plain;
        default: return Kind::Bad;
        }
    case 0x01: case 0x04: case 0x05: case 0x06: case 0x07: return Kind::Branch;
    case 0x02: case 0x03: return Kind::Jump;
    case 0x10: case 0x3F: return Kind::Kernel;
    case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x0E: case 0x0F:
    case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25: case 0x26:
    case 0x28: case 0x29: case 0x2A: case 0x2B: case 0x2E: case 0x2F:
        return Kind::Plain;
    default: return Kind::Bad;
    }
}
bool has_slot(std::uint32_t w) {
    const Kind k = kind_of(w);
    return k == Kind::Branch || k == Kind::Jump || k == Kind::JumpReg;
}

std::string hex(std::uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08Xu", v);
    return b;
}
std::string R(std::uint32_t n) { return "r[" + std::to_string(n) + "]"; }

// After a kernel call or a hardware access: as the interpreter - stop when a thread switch is pending, and go on where c.pc
// says when the call moved it
std::string after_kernel(const std::string &next, const std::string &npc) {
    return "if (ps2::iop::kernel::switch_pending()) return (budget = b, true); if (c.pc != (" + next + ") || c.npc != (" + npc + ")) goto redispatch;";
}

// The C++ of one instruction at `pc` (not its budget step, not a branch's continuation). `next` / `npc`: C expressions for
// c.pc / c.npc as the interpreter has them while it runs this instruction (the instruction after it, the one after that).
// Branches: sets `t` (taken) / `tgt` (where the delay slot goes next) for the caller.
std::string body(std::uint32_t pc, std::uint32_t w, const std::string &next, const std::string &npc) {
    const std::uint32_t op = w >> 26, rs = (w >> 21) & 31u, rt = (w >> 16) & 31u, rd = (w >> 11) & 31u, sa = (w >> 6) & 31u;
    const auto simm = static_cast<std::int32_t>(static_cast<std::int16_t>(w & 0xFFFFu));
    const std::string ea = "(" + R(rs) + " + " + hex(static_cast<std::uint32_t>(simm)) + ")";
    const std::string at = ", " + next + ", " + npc;
    const std::string slow = " if (rc::g_slow) { rc::g_slow = false; " + after_kernel(next, npc) + " }";
    std::ostringstream o;
    auto set = [&](std::uint32_t reg, const std::string &value) {
        if (reg) o << R(reg) << " = " << value << ";";
    };
    switch (op) {
    case 0x00:
        switch (w & 63u) {
        case 0x00: set(rd, R(rt) + " << " + std::to_string(sa)); break;
        case 0x02: set(rd, R(rt) + " >> " + std::to_string(sa)); break;
        case 0x03: set(rd, "static_cast<std::uint32_t>(static_cast<std::int32_t>(" + R(rt) + ") >> " + std::to_string(sa) + ")"); break;
        case 0x04: set(rd, R(rt) + " << (" + R(rs) + " & 31u)"); break;
        case 0x06: set(rd, R(rt) + " >> (" + R(rs) + " & 31u)"); break;
        case 0x07: set(rd, "static_cast<std::uint32_t>(static_cast<std::int32_t>(" + R(rt) + ") >> (" + R(rs) + " & 31u))"); break;
        case 0x08: o << "tgt = " << R(rs) << ";"; break;
        case 0x09: o << "tgt = " << R(rs) << ";"; set(rd, hex(pc + 8)); break;
        case 0x0C: o << "c.pc = " << next << "; c.npc = " << npc << "; rc::syscall(c, " << hex(pc) << "); r[0] = 0; " << after_kernel(next, npc); break;
        case 0x0D: o << "std::fprintf(stderr, \"[iop] break at 0x%08X\\n\", " << hex(pc) << ");"; break;
        case 0x0F: break;
        case 0x10: set(rd, "c.hi"); break;
        case 0x11: o << "c.hi = " << R(rs) << ";"; break;
        case 0x12: set(rd, "c.lo"); break;
        case 0x13: o << "c.lo = " << R(rs) << ";"; break;
        case 0x18:
            o << "{ const std::int64_t p = static_cast<std::int64_t>(static_cast<std::int32_t>(" << R(rs) << ")) * static_cast<std::int32_t>(" << R(rt)
              << "); c.lo = static_cast<std::uint32_t>(p); c.hi = static_cast<std::uint32_t>(static_cast<std::uint64_t>(p) >> 32); }";
            break;
        case 0x19:
            o << "{ const std::uint64_t p = static_cast<std::uint64_t>(" << R(rs) << ") * " << R(rt)
              << "; c.lo = static_cast<std::uint32_t>(p); c.hi = static_cast<std::uint32_t>(p >> 32); }";
            break;
        case 0x1A:
            o << "{ const auto n = static_cast<std::int32_t>(" << R(rs) << "), d = static_cast<std::int32_t>(" << R(rt) << "); "
              << "if (d == 0) { c.lo = n < 0 ? 1u : 0xFFFFFFFFu; c.hi = static_cast<std::uint32_t>(n); } "
              << "else if (n == INT32_MIN && d == -1) { c.lo = static_cast<std::uint32_t>(INT32_MIN); c.hi = 0; } "
              << "else { c.lo = static_cast<std::uint32_t>(n / d); c.hi = static_cast<std::uint32_t>(n % d); } }";
            break;
        case 0x1B:
            o << "if (" << R(rt) << " == 0) { c.lo = 0xFFFFFFFFu; c.hi = " << R(rs) << "; } else { c.lo = " << R(rs) << " / " << R(rt) << "; c.hi = " << R(rs)
              << " % " << R(rt) << "; }";
            break;
        case 0x20: case 0x21: set(rd, R(rs) + " + " + R(rt)); break;
        case 0x22: case 0x23: set(rd, R(rs) + " - " + R(rt)); break;
        case 0x24: set(rd, R(rs) + " & " + R(rt)); break;
        case 0x25: set(rd, R(rs) + " | " + R(rt)); break;
        case 0x26: set(rd, R(rs) + " ^ " + R(rt)); break;
        case 0x27: set(rd, "~(" + R(rs) + " | " + R(rt) + ")"); break;
        case 0x2A: set(rd, "static_cast<std::int32_t>(" + R(rs) + ") < static_cast<std::int32_t>(" + R(rt) + ")"); break;
        case 0x2B: set(rd, R(rs) + " < " + R(rt)); break;
        }
        break;
    case 0x01: {
        // the interpreter's rule: any rt; bit 0 >= 0 / < 0, link when (rt & 0x1E) == 0x10 (r31 written after the test)
        o << "t = static_cast<std::int32_t>(" << R(rs) << ") " << ((rt & 1u) ? ">= 0" : "< 0") << ";";
        if ((rt & 0x1Eu) == 0x10u) o << " r[31] = " << hex(pc + 8) << ";";
        break;
    }
    case 0x02: break;
    case 0x03: o << "r[31] = " << hex(pc + 8) << ";"; break;
    case 0x04: o << "t = " << R(rs) << " == " << R(rt) << ";"; break;
    case 0x05: o << "t = " << R(rs) << " != " << R(rt) << ";"; break;
    case 0x06: o << "t = static_cast<std::int32_t>(" << R(rs) << ") <= 0;"; break;
    case 0x07: o << "t = static_cast<std::int32_t>(" << R(rs) << ") > 0;"; break;
    case 0x08: case 0x09: set(rt, R(rs) + " + " + hex(static_cast<std::uint32_t>(simm))); break;
    case 0x0A: set(rt, "static_cast<std::int32_t>(" + R(rs) + ") < " + std::to_string(simm)); break;
    case 0x0B: set(rt, R(rs) + " < " + hex(static_cast<std::uint32_t>(simm))); break;
    case 0x0C: set(rt, R(rs) + " & " + hex(w & 0xFFFFu)); break;
    case 0x0D: set(rt, R(rs) + " | " + hex(w & 0xFFFFu)); break;
    case 0x0E: set(rt, R(rs) + " ^ " + hex(w & 0xFFFFu)); break;
    case 0x0F: set(rt, hex(w << 16)); break;
    case 0x10: o << "c.pc = " << next << "; c.npc = " << npc << "; rc::cop0(c, " << hex(w) << "); r[0] = 0; " << after_kernel(next, npc); break;
    // loads: RAM inline, the hardware out of line (the access is made even into r0: a hardware read may do something)
    case 0x20: case 0x21: case 0x23: case 0x24: case 0x25: {
        const bool word = op == 0x23, half = op == 0x21 || op == 0x25;
        std::string fast = word ? "RC_W(a)" : half ? "RC_H(a)" : "RC_B(a)";
        std::string slowv = std::string(word ? "rc::slow_lw" : half ? "rc::slow_lhu" : "rc::slow_lbu") + "(c, a" + at + ")";
        auto ext = [&](const std::string &v) {
            if (op == 0x20) return "static_cast<std::uint32_t>(static_cast<std::int8_t>(" + v + "))";
            if (op == 0x21) return "static_cast<std::uint32_t>(static_cast<std::int16_t>(" + v + "))";
            return v;
        };
        o << "{ const std::uint32_t a = " << ea << "; ";
        if (rt) o << "if (RC_RAM(a)) [[likely]] " << R(rt) << " = " << ext(fast) << "; else { " << R(rt) << " = " << ext(slowv) << "; " << after_kernel(next, npc) << " } }";
        else o << "if (!RC_RAM(a)) [[unlikely]] { (void)" << slowv << "; " << after_kernel(next, npc) << " } }";
        break;
    }
    case 0x22:
        o << "{ const std::uint32_t a = " << ea << ", shift = (3u - (a & 3u)) * 8u; const std::uint32_t mem = rc::lw(c, a & ~3u" << at << "); ";
        if (rt) o << R(rt) << " = (mem << shift) | (shift ? (" << R(rt) << " & ((1u << shift) - 1u)) : 0u);";
        else o << "(void)mem;";
        o << " }" << slow;
        break;
    case 0x26:
        o << "{ const std::uint32_t a = " << ea << ", shift = (a & 3u) * 8u; const std::uint32_t mem = rc::lw(c, a & ~3u" << at << "); ";
        if (rt) o << R(rt) << " = (mem >> shift) | (shift ? (" << R(rt) << " & ~(0xFFFFFFFFu >> shift)) : 0u);";
        else o << "(void)mem;";
        o << " }" << slow;
        break;
    case 0x28: case 0x29: case 0x2B: {
        const char *fast = op == 0x2B ? "RC_W(a)" : op == 0x29 ? "RC_H(a)" : "RC_B(a)";
        const char *fn = op == 0x2B ? "rc::slow_sw" : op == 0x29 ? "rc::slow_sh" : "rc::slow_sb";
        const std::string v = op == 0x2B ? R(rt) : op == 0x29 ? "static_cast<std::uint16_t>(" + R(rt) + ")" : "static_cast<std::uint8_t>(" + R(rt) + ")";
        o << "{ const std::uint32_t a = " << ea << "; if (RC_RAM(a)) [[likely]] " << fast << " = " << v << "; else { " << fn << "(c, a, " << v << at << "); "
          << after_kernel(next, npc) << " } }";
        break;
    }
    case 0x2A:
        o << "{ const std::uint32_t a = " << ea << ", shift = (3u - (a & 3u)) * 8u; const std::uint32_t mem = rc::lw(c, a & ~3u" << at << "); "
          << "rc::sw(c, a & ~3u, (" << R(rt) << " >> shift) | (shift ? (mem & ~(0xFFFFFFFFu >> shift)) : 0u)" << at << "); }" << slow;
        break;
    case 0x2E:
        o << "{ const std::uint32_t a = " << ea << ", shift = (a & 3u) * 8u; const std::uint32_t mem = rc::lw(c, a & ~3u" << at << "); "
          << "rc::sw(c, a & ~3u, (" << R(rt) << " << shift) | (shift ? (mem & ((1u << shift) - 1u)) : 0u)" << at << "); }" << slow;
        break;
    case 0x2F: break;
    case 0x3F:
        o << "c.pc = r[31]; c.npc = c.pc + 4; r[0] = 0; ps2::iop::call_hle(c, " << hex(w & 0x03FFFFFFu)
          << "); r[0] = 0; if (ps2::iop::kernel::switch_pending()) return (budget = b, true); goto redispatch;";
        break;
    }
    return o.str();
}

std::string bad(std::uint32_t pc, std::uint32_t w, const std::string &next, const std::string &npc) {
    return "c.pc = " + next + "; c.npc = " + npc + "; rc::bad(c, " + hex(pc) + ", " + hex(w) + "); return (budget = b, true);";
}

std::string ident(const std::string &s) {
    std::string out;
    for (const char ch : s) out += (std::isalnum(static_cast<unsigned char>(ch)) || ch == '_') ? ch : '_';
    return out;
}

}  // namespace

int main(int argc, char **argv) {
    if (argc != 5) {
        std::fprintf(stderr, "usage: ioprecomp <module.irx> <name> <base> <out.cpp>\n");
        return 2;
    }
    {
        std::ifstream in(argv[1], std::ios::binary);
        if (!in) { std::fprintf(stderr, "ioprecomp: cannot read %s\n", argv[1]); return 1; }
        g_file.assign(std::istreambuf_iterator<char>(in), {});
    }
    const std::string name = argv[2];
    const auto base = static_cast<std::uint32_t>(std::stoul(argv[3], nullptr, 0));
    if (g_file.size() < 52 || std::memcmp(g_file.data(), "\x7F" "ELF", 4) != 0) { std::fprintf(stderr, "ioprecomp: %s is not an ELF\n", argv[1]); return 1; }

    // the loader's steps (kernel.cpp load_module): the first load segment, the iopmod record's sizes, relocation
    const std::uint16_t type = f16(16), phnum = f16(44), phentsize = f16(42);
    const std::uint32_t phoff = f32(28);
    std::uint32_t iopmod = 0, load_off = 0, load_size = 0, mem_size = 0;
    for (std::uint32_t i = 0; i < phnum; ++i) {
        const std::size_t ph = phoff + i * phentsize;
        if (f32(ph) == 0x70000080u) iopmod = f32(ph + 4);
        if (f32(ph) == 1 && !load_size) load_off = f32(ph + 4), load_size = f32(ph + 16), mem_size = f32(ph + 20);
    }
    if (!iopmod || !load_size) { std::fprintf(stderr, "ioprecomp: %s has no iopmod / load segment\n", argv[1]); return 1; }
    const std::uint32_t total = std::max(mem_size, f32(iopmod + 12) + f32(iopmod + 16) + f32(iopmod + 20));
    g_image.assign(total, 0);
    std::memcpy(g_image.data(), g_file.data() + load_off, load_size);
    relocate(base, type == 0xFF81u);

    // .text and the symbols (a stripped module has none: its functions are named by address)
    const std::uint32_t shoff = f32(32);
    const std::uint16_t shentsize = f16(46), shnum = f16(48), shstrndx = f16(50);
    const std::uint32_t shstr = f32(shoff + shstrndx * shentsize + 16);
    std::uint32_t text_lo = 0, text_hi = 0;
    std::map<std::uint32_t, std::string> names;
    for (std::uint32_t i = 0; i < shnum; ++i) {
        const std::size_t sh = shoff + i * shentsize;
        const std::string sname(reinterpret_cast<const char *>(g_file.data() + shstr + f32(sh)));
        if (sname == ".text") text_lo = f32(sh + 12), text_hi = text_lo + f32(sh + 20);
        if (f32(sh + 4) == 2) {
            const std::size_t strtab = f32(shoff + f32(sh + 24) * shentsize + 16);
            for (std::uint32_t o = f32(sh + 16); o + 16 <= f32(sh + 16) + f32(sh + 20); o += 16)
                if ((g_file[o + 12] & 15u) == 2u && f32(o + 4) < 0x01000000u)
                    names.emplace(f32(o + 4), reinterpret_cast<const char *>(g_file.data() + strtab + f32(o)));
        }
    }
    if (text_hi <= text_lo) { std::fprintf(stderr, "ioprecomp: %s has no .text\n", argv[1]); return 1; }

    // what each word of .text is: 2 code, 1 an import stub (the loader patches it), 0 data (import / export tables)
    const std::uint32_t nwords = text_hi / 4;
    std::vector<std::uint8_t> kind(nwords, 0);
    for (std::uint32_t i = text_lo / 4; i < nwords; ++i) kind[i] = 2;
    for (std::uint32_t a = text_lo; a + 20 <= text_hi; a += 4) {
        const std::uint32_t w = img32(a);
        if (w == 0x41E00000u) {  // imports: the header, then (jr ra, addiu zero, zero, index) pairs, then the end mark
            for (std::uint32_t k = 0; k < 5; ++k) kind[a / 4 + k] = 0;
            std::uint32_t stub = a + 20;
            for (; stub + 8 <= text_hi && img32(stub) == 0x03E00008u && (img32(stub + 4) & 0xFFFF0000u) == 0x24000000u; stub += 8)
                kind[stub / 4] = kind[stub / 4 + 1] = 1;
            for (std::uint32_t k = 0; k < 2 && stub + 4 * k < text_hi; ++k) kind[stub / 4 + k] = 0;
        } else if (w == 0x41C00000u) {  // exports: the header, then the function table up to a 0
            for (std::uint32_t k = 0; k < 5; ++k) kind[a / 4 + k] = 0;
            std::uint32_t e = a + 20;
            for (; e < text_hi && img32(e); e += 4) {
                kind[e / 4] = 0;
                const std::uint32_t f = img32(e) - base;
                if (f < text_hi && !names.count(f)) names.emplace(f, "export_" + std::to_string((e - a - 20) / 4));
            }
            if (e < text_hi) kind[e / 4] = 0;
        }
    }

    // the function starts: the symbols, every jal target, the start of each run of code; a function runs to the next start
    std::set<std::uint32_t> starts;
    for (const auto &[a, n] : names)
        if (a < text_hi && kind[a / 4] == 2) starts.insert(a);
    for (std::uint32_t i = text_lo / 4; i < nwords; ++i) {
        if (kind[i] != 2) continue;
        if (i == 0 || kind[i - 1] != 2) starts.insert(i * 4);
        const std::uint32_t w = img32(i * 4);
        if ((w >> 26) == 3u) {
            const std::uint32_t t = (((base + i * 4) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2)) - base;
            if (t < text_hi && kind[t / 4] == 2) starts.insert(t);
        }
    }

    std::ofstream out(argv[4]);
    out << "// generated by ioprecomp from " << name << " (" << argv[1] << "): the game's code - never commit this file\n"
        << "#include \"iop/recomp.hpp\"\n\n#include <cstdint>\n#include <cstdio>\n\n"
        << "namespace {\nusing ps2::iop::Cpu;\nnamespace rc = ps2::iop::rc;\n\n";

    struct Fn { std::uint32_t lo, hi; std::string cname, gname; };
    std::vector<Fn> fns;
    std::uint32_t slot_branches = 0, bads = 0, odd_decodes = 0;
    for (auto it = starts.begin(); it != starts.end(); ++it) {
        const std::uint32_t lo = *it;
        std::uint32_t hi = std::next(it) == starts.end() ? text_hi : *std::next(it);
        for (std::uint32_t a = lo; a < hi; a += 4)
            if (kind[a / 4] != 2) { hi = a; break; }
        const auto found = names.find(lo);
        char buf[32];
        std::snprintf(buf, sizeof buf, "fn_%08X", base + lo);
        const std::string gname = found != names.end() ? found->second : buf;
        std::snprintf(buf, sizeof buf, "_%08X", base + lo);
        fns.push_back({lo, hi, "f_" + ident(gname) + buf, gname});
    }

    auto label = [&](std::uint32_t a) { char b[24]; std::snprintf(b, sizeof b, "L_%08X", base + a); return std::string(b); };
    auto entry = [&](std::uint32_t a) { char b[24]; std::snprintf(b, sizeof b, "E_%08X", base + a); return std::string(b); };
    auto in_code = [&](std::uint32_t rel) { return rel < text_hi && kind[rel / 4] == 2; };
    auto is_slot = [&](std::uint32_t rel) { return rel >= 4 && in_code(rel) && in_code(rel - 4) && has_slot(img32(rel - 4)); };

    for (const Fn &f : fns) out << "bool " << f.cname << "(Cpu &c, std::int64_t &budget);\n";
    out << "\n";
    // the function that has a module-relative address, or null
    auto owner = [&](std::uint32_t rel) -> const Fn * {
        for (const Fn &g : fns)
            if (rel >= g.lo && rel < g.hi) return &g;
        return nullptr;
    };
    for (const Fn &f : fns) {
        auto inside = [&](std::uint32_t abs) { return abs >= base + f.lo && abs < base + f.hi && !((abs - base) & 3u); };
        // a jump to a guest address: to its label when it is in this function, else a tail call into the recompiled code
        // that has it (another function of this module directly, anything else through rc::next)
        auto go = [&](std::uint32_t abs) {
            if (inside(abs)) return "goto " + label(abs - base) + ";";
            const std::string set = "c.pc = " + hex(abs) + "; c.npc = " + hex(abs + 4) + "; ";
            if (const Fn *g = (abs - base) < text_hi && !((abs - base) & 3u) ? owner(abs - base) : nullptr) return set + "budget = b; RC_TAIL return " + g->cname + "(c, budget);";
            return set + "budget = b; RC_TAIL return rc::next(c, budget);";
        };
        out << "// " << f.gname << " 0x" << std::hex << base + f.lo << "-0x" << base + f.hi << std::dec << "\n"
            << "bool " << f.cname << "(Cpu &c, std::int64_t &budget) {\n"
            << "    std::uint32_t *const r = c.r;\n    std::uint8_t *const ram = ps2::iop::g_ram;\n    std::int64_t b = budget;\n    bool t = false;\n    std::uint32_t tgt = 0;\n"
            << "    (void)t; (void)tgt;\n    goto dispatch;\nredispatch:\ndispatch:\n    switch (c.pc) {\n";
        for (std::uint32_t a = f.lo; a < f.hi; a += 4) {
            out << "    case " << hex(base + a) << ": if (c.npc == " << hex(base + a + 4) << ") goto " << label(a) << "; ";
            if (is_slot(a) && !has_slot(img32(a))) out << "goto " << entry(a) << ";\n";
            else out << "return (budget = b, rc::decline());\n";
        }
        out << "    default: budget = b; RC_TAIL return rc::next(c, budget);\n    }\n";

        for (std::uint32_t a = f.lo; a < f.hi; a += 4) {
            const std::uint32_t pc = base + a, w = img32(a);
            const recomp::Insn d = recomp::decode(w, pc);
            const Kind k = kind_of(w);
            // the EE decoder's view, for the reader (and a count of the encodings it reads otherwise)
            const recomp::Flow fl = recomp::flow(d.op);
            const bool ee_slot = recomp::has_delay_slot(d.op);
            if (ee_slot != has_slot(w) || fl == recomp::Flow::BranchLikely) ++odd_decodes;
            out << label(a) << ":  // " << std::hex << w << std::dec << " " << recomp::name(d.op) << "\n"
                << "    if (--b < 0) [[unlikely]] { c.pc = " << hex(pc) << "; c.npc = " << hex(pc + 4) << "; return (budget = b, true); }\n";
            if (k == Kind::Bad) {
                ++bads;
                out << "    " << bad(pc, w, hex(pc + 4), hex(pc + 8)) << "\n";
                continue;
            }
            if (!has_slot(w)) {
                const std::string b = body(pc, w, hex(pc + 4), hex(pc + 8));
                if (!b.empty()) out << "    " << b << "\n";
                continue;
            }
            // a branch / jump and its delay slot (the slot runs with c.pc = where it goes on, as in the interpreter)
            out << "    { " << body(pc, w, hex(pc + 4), hex(pc + 8)) << "\n";
            std::string taken_to;
            const std::uint32_t op = w >> 26;
            if (k == Kind::Branch) {
                const std::uint32_t target = pc + 4 + (static_cast<std::uint32_t>(static_cast<std::int16_t>(w & 0xFFFFu)) << 2);
                out << "      tgt = t ? " << hex(target) << " : " << hex(pc + 8) << ";\n";
                taken_to = "if (t) { " + go(target) + " } " + go(pc + 8);
            } else if (k == Kind::Jump) {
                const std::uint32_t target = (pc & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
                out << "      tgt = " << hex(target) << ";\n";
                taken_to = go(target);
            } else {
                taken_to = "c.pc = tgt; c.npc = tgt + 4; goto redispatch;";
            }
            (void)op;
            const std::uint32_t slot = a + 4, sw = in_code(slot) ? img32(slot) : 0;
            if (!in_code(slot) || has_slot(sw) || kind_of(sw) == Kind::Bad) {
                // a slot that is not plain code (a branch in a slot, or past the code): the interpreter runs it
                ++slot_branches;
                out << "      c.pc = " << hex(pc + 4) << "; c.npc = tgt; return (budget = b, true); }\n";
                continue;
            }
            out << "      if (--b < 0) [[unlikely]] { c.pc = " << hex(pc + 4) << "; c.npc = tgt; return (budget = b, true); }\n";
            const std::string sb = body(pc + 4, sw, "tgt", "tgt + 4");
            if (!sb.empty()) out << "      " << sb << "\n";
            out << "      " << taken_to << " }\n";
        }
        out << "    " << go(base + f.hi) << "\n";
        // the delay slots entered from outside (a preemption between a branch and its slot): c.npc holds the branch's decision
        for (std::uint32_t a = f.lo; a < f.hi; a += 4) {
            if (!is_slot(a) || has_slot(img32(a)) || kind_of(img32(a)) == Kind::Bad) continue;
            out << entry(a) << ":\n    tgt = c.npc;\n    if (--b < 0) [[unlikely]] return (budget = b, true);\n";
            const std::string sb = body(base + a, img32(a), "tgt", "tgt + 4");
            if (!sb.empty()) out << "    " << sb << "\n";
            out << "    c.pc = tgt; c.npc = tgt + 4; goto redispatch;\n";
        }
        out << "}\n\n";
    }

    out << "const std::uint32_t kWords[] = {";
    for (std::uint32_t i = 0; i < nwords; ++i) out << (i % 8 ? " " : "\n    ") << hex(kind[i] == 2 ? img32(i * 4) : 0) << ",";
    out << "\n};\nconst std::uint8_t kKind[] = {";
    for (std::uint32_t i = 0; i < nwords; ++i) out << (i % 32 ? "" : "\n    ") << int(kind[i]) << ",";
    out << "\n};\nconst rc::FunctionEntry kFunctions[] = {\n";
    for (const Fn &f : fns) out << "    {" << hex(base + f.lo) << ", " << hex(base + f.hi) << ", " << f.cname << ", \"" << f.gname << "\"},\n";
    out << "};\nconst rc::Module kModule{\"" << name << "\", " << hex(base) << ", " << hex(text_hi) << ", kWords, kKind, kFunctions, "
        << fns.size() << "};\nstruct Register {\n    Register() { rc::register_module(kModule); }\n} g_register;\n\n}  // namespace\n";
    std::fprintf(stderr, "ioprecomp: %s at 0x%08X: %zu functions, %u code words; %u slots left to the interpreter, %u unknown instructions, %u read otherwise by the EE decoder\n",
                 name.c_str(), base, fns.size(), static_cast<unsigned>(std::count(kind.begin(), kind.end(), 2)), slot_branches, bads, odd_decodes);
    return 0;
}

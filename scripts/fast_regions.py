#!/usr/bin/env python3
"""Fast regions: hot pieces of the recompiled game code compiled a second time as one tight native function each.

    fast_regions.py <generated dir>        writes <generated dir>/fast_regions.cpp (built into ps2game with the units)

Why (2026-12-13, the AI's collision prediction - CarCollisionPredict::WillIHitThisCar's pair loop, up to 17 ms in one
AICarController::InterruptAction with 16 cars): the recompiled code keeps every register in the Cpu structure and goes
through the unit dispatch for every call; a loop of small float functions pays that hundreds of times. Here the SAME
recompiled statements (taken from the units' text, nothing written by hand) run on a local copy of the registers with
the callees inlined, so the compiler keeps them in machine registers. The result is the original's in every respect by
construction: each register, hi / lo, FCR31, the cycle budget and every store (the stack frames included) - only where
a thread switch could have happened inside the region moves to its end (as with every native port).

A region: its entry label, its end (exclusive: the end of the function it lies in, so the region ends with that
function's return), extra blocks outside that range it jumps to, and the functions it calls that are inlined (each
start / end; no dispatch). A call or a jump to any other function is run by the game's own code on the real registers
(`outside`). The text forms the units use for calls, returns and back-branches are rewritten; anything else that would
leave the region is an error (the script fails, nothing is written). The native side (native/port/collision_predict.cpp)
hooks the entry label and calls the function, which returns as the game's function does; without this file (not
generated) the hook lets the game's own code run. Run it after every eerecomp run (the units' text changes with the
hook lists).
The game's code is not in git: this file is written into the generated folder, like the units.
"""
import glob
import os
import re
import sys

# name: entry, end, [extra blocks (start, end)], exit, {callee: end}
REGIONS = {
    'nfshp2release': [
        # CarCollisionPredict::WillIHitThisCar from its pair loop's head to its return (the block at 1E62C8 is the loop's
        # "they meet" way out, placed earlier in the function)
        dict(name='willihit_loop', entry=0x1E64B0, end=0x1E6860, extra=[(0x1E62C8, 0x1E62D0)], exit=None,
             callees={0x2588F8: 0x258954,    # bNormalize(bVector2*, const bVector2*, float)
                      0x1E72F8: 0x1E7644,    # WhenWillOverlapOccur2D
                      0x1E7238: 0x1E72F4,    # TimeIntervalForSeparatingAxis
                      0x1E6AC0: 0x1E6BA4,    # IntervalOverlap
                      0x21DC50: 0x21DCA8,    # OBB::~OBB (its WorldObject, when it has one: the game's code, outside)
                      0x21B988: 0x21B9A4}),  # DriveTarget::~DriveTarget
    ],
}

LABEL = re.compile(r'^L_([0-9A-F]{8}):$')
CALL = re.compile(r'\{ c\.r\[31\]\.sd\[0\] = static_cast<std::int32_t>\((0x[0-9A-F]{8})u\); (.*?) ?if \(depth < kMaxDepth\) '
                  r'unit_[0-9A-F]+\(c, \d+u, depth \+ 1u\); else \{ c\.pc = (0x[0-9A-F]{8})u; return; \} '
                  r'if \(c\.pc != \1u\) \[\[unlikely\]\] return; \}')
TAIL = re.compile(r'\{ (.*?) ?if \(c\.budget < 0 && preempt\(c\)\) \{ c\.pc = (0x[0-9A-F]{8})u \| kUnwind; return; \} '
                  r'\[\[clang::musttail\]\] return unit_[0-9A-F]+\(c, \d+u, depth\); \}')
RETURN = re.compile(r'\{ const std::uint32_t t = c\.r\[31\]\.w\[0\]; (.*?) ?c\.pc = t; return; \}')
PREEMPT = re.compile(r'if \(c\.budget < 0 && preempt\(c\)\) \{ c\.pc = 0x[0-9A-F]{8}u \| kUnwind; return; \} ')
HOOK = re.compile(r'^\s*if \(native_hook\(c, 0x[0-9A-F]{8}u\)\) \{ c\.pc = c\.r\[31\]\.w\[0\]; return; \}\s*$')
GOTO = re.compile(r'goto L_([0-9A-F]{8});')


def unit_lines(gen):
    """label address -> (file, line index), and each file's lines."""
    files, where = {}, {}
    for path in sorted(glob.glob(os.path.join(gen, 'unit_*.cpp'))):
        lines = open(path).read().split('\n')
        files[path] = lines
        for i, l in enumerate(lines):
            m = LABEL.match(l)
            if m:
                where[int(m.group(1), 16)] = (path, i)
    return files, where


def block(files, where, start, end):
    """the unit's lines from label `start` up to the first label at or past `end`."""
    if start not in where:
        sys.exit(f'fast_regions: no label L_{start:08X} in the units')
    path, i = where[start]
    out = []
    for l in files[path][i:]:
        m = LABEL.match(l)
        if m and int(m.group(1), 16) >= end:
            return out
        if l.startswith('}'):
            break
        out.append(l)
    sys.exit(f'fast_regions: L_{start:08X}: the unit ends before {end:08X}')


def rewrite(lines, inside, callees, leave, what):
    """the units' statements on the local registers: calls to inlined callees, returns, exits; errors otherwise."""
    out = []
    for l in lines:
        if HOOK.match(l):
            continue  # (the entry's own hook, and the callees' profiling hooks)
        # (a jump to another function - `j` - is that function run by the game's own code, then this one's return)
        l = TAIL.sub(lambda m: f'{{ {m.group(1)} outside(c, fcr, cpu, {m.group(2)}u); return; }}', l)
        l = PREEMPT.sub('', l)

        def call(m):
            target = int(m.group(3), 16)
            head = f'{{ c.r[31].sd[0] = static_cast<std::int32_t>({m.group(1)}u); {m.group(2)}'
            if target not in callees:  # (not inlined: the game's own code runs it, on the real registers)
                return f'{head} outside(c, fcr, cpu, 0x{target:08X}u); }}'
            return f'{head} f_{target:08X}(c, fcr, cpu); }}'
        l = CALL.sub(call, l)
        l = RETURN.sub(lambda m: f'{{ {m.group(1)} return; }}', l)

        def goto(m):
            a = int(m.group(1), 16)
            if a == leave:
                return 'return;'
            if not any(lo <= a < hi for lo, hi in inside):
                sys.exit(f'fast_regions: {what}: a jump to {a:08X}, outside the region')
            return m.group(0)
        l = GOTO.sub(goto, l)
        l = l.replace('fpu_compare(c, ', 'fcmp(fcr, ').replace('mmi::mult(c, 0, ', 'mult0(c, ').replace('c.fcr31', 'fcr')
        for bad in ('c.pc', 'depth', 'unit_', 'preempt', 'native_hook', 'c.vu0', 'c.sa', 'c.cop0', 'syscall', 'mmi::'):
            if bad in l:
                sys.exit(f'fast_regions: {what}: a form this script does not know ({bad}): {l.strip()[:160]}')
        out.append(l)
    return out


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    gen = sys.argv[1].rstrip('/')
    game = os.path.basename(gen)
    regions = REGIONS.get(game)
    if regions is None:
        sys.exit(f'fast_regions: no regions for {game}')
    files, where = unit_lines(gen)
    text = ['// Made by scripts/fast_regions.py from the units in this folder (the game\'s code: not in git). Do not edit.',
            '#define PS2_FP_WRAP_INLINE', '#include "units.hpp"', '', '#include "ps2/native.hpp"', '#include "ps2/system.hpp"', '', '#include <cstring>', '', 'namespace gen::fast {', '',
            'using namespace ps2;', '', 'namespace {', '',
            '// the registers a region works on (the Cpu\'s names, so the units\' statements read the same); FCR31 apart',
            'struct Regs {', '    Reg128 r[32];', '    Reg128 hi, lo;', '    std::uint32_t f[32];', '    std::int32_t budget;', '};', '',
            '[[gnu::always_inline]] inline void fcmp(std::uint32_t &fcr, bool condition) { fcr = condition ? (fcr | kFpuCondition) : (fcr & ~kFpuCondition); }',
            '[[gnu::always_inline]] inline void mult0(Regs &c, std::uint32_t s, std::uint32_t t) {  // (mmi::mult, pipe 0)',
            '    const std::uint64_t v = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(s)) * static_cast<std::int32_t>(t));',
            '    c.lo.sd[0] = static_cast<std::int32_t>(static_cast<std::uint32_t>(v));',
            '    c.hi.sd[0] = static_cast<std::int32_t>(static_cast<std::uint32_t>(v >> 32));', '}', '']
    text += ['[[gnu::always_inline]] inline void put(Regs &c, const Cpu &cpu) {', '    std::memcpy(c.r, cpu.r, sizeof c.r);', '    c.hi = cpu.hi, c.lo = cpu.lo;',
             '    std::memcpy(c.f, cpu.f, sizeof c.f);', '    c.budget = cpu.budget;', '}',
             '[[gnu::always_inline]] inline void take(Cpu &cpu, const Regs &c) {', '    std::memcpy(cpu.r, c.r, sizeof c.r);', '    cpu.hi = c.hi, cpu.lo = c.lo;',
             '    std::memcpy(cpu.f, c.f, sizeof c.f);', '    cpu.budget = c.budget;', '}', '',
             '// a function the region does not hold: the game\'s own code runs it to its return, on the real registers',
             '// (the local registers\' address never goes to a function that is not inlined: they stay in machine registers)',
             '[[gnu::noinline]] void outside_run(Cpu &cpu, std::uint32_t target) {',
             '    const std::uint32_t back = cpu.r[31].w[0];', '    {', '        NoUnwind hold;', '        call(cpu, target, 64);', '    }',
             '    if (cpu.pc != back) halt("a fast region\'s outside call did not come back");', '}',
             '[[gnu::always_inline]] inline void outside(Regs &c, std::uint32_t &fcr, Cpu &cpu, std::uint32_t target) {', '    take(cpu, c);',
             '    cpu.fcr31 = fcr;', '    outside_run(cpu, target);', '    put(c, cpu);', '    fcr = cpu.fcr31;', '}', '']
    exported = []
    for r in regions:
        callees = r['callees']
        # callees first, the ones that call nothing before their callers (a callee's text names the others it calls)
        bodies = {a: block(files, where, a, e) for a, e in callees.items()}
        calls = {a: {t for l in b for m in CALL.finditer(l) if (t := int(m.group(3), 16)) in bodies} for a, b in bodies.items()}
        done, order = set(), []
        while len(order) < len(bodies):
            ready = [a for a in bodies if a not in done and calls[a] <= done]
            if not ready:
                sys.exit(f'fast_regions: {r["name"]}: the callees call each other in a circle')
            for a in sorted(ready):
                done.add(a), order.append(a)
        for a in order:
            body = rewrite(bodies[a], [(a, callees[a])], callees, None, f'{r["name"]}: callee {a:08X}')
            text += [f'[[gnu::always_inline]] inline void f_{a:08X}(Regs &c, std::uint32_t &fcr, Cpu &cpu) {{'] + body + ['}', '']
        inside = [(r['entry'], r['end'])] + list(r['extra'])
        main_lines = rewrite(block(files, where, r['entry'], r['end']), inside, callees, r['exit'], r['name'])
        text += [f'void body_{r["name"]}(Regs &c, std::uint32_t &fcr, Cpu &cpu) {{'] + main_lines + ['    return;']
        for lo, hi in r['extra']:
            text += rewrite(block(files, where, lo, hi), inside, callees, r['exit'], r['name'])
            text += ['    return;']
        text += ['}', '']
        exported.append(r['name'])
    text += ['}  // namespace', '']
    for name in exported:
        text += [f'// the region on the real state: in at its entry label, out as the game\'s code is at its exit label',
                 f'void {name}(Cpu &cpu) {{', '    Regs c;', '    put(c, cpu);', '    std::uint32_t fcr = cpu.fcr31;',
                 f'    body_{name}(c, fcr, cpu);', '    take(cpu, c);', '    cpu.fcr31 = fcr;', '}', '']
    text += ['}  // namespace gen::fast', '']
    out = os.path.join(gen, 'fast_regions.cpp')
    new = '\n'.join(text)
    if not os.path.exists(out) or open(out).read() != new:
        open(out, 'w').write(new)
        print(f'wrote {out}: {", ".join(exported)}')
    else:
        print(f'{out}: unchanged')


if __name__ == '__main__':
    main()

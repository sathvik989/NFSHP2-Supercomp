#!/usr/bin/env python3
"""The IOP's modules recompiled ahead of time from the user's disc (H125 step 5, PS2_IOP_RECOMP; NATIVE_ENGINE_PLAN.md
"Phase 1").

  scripts/iop_recomp.py [--disc ISO] [--generated DIR] [--ioprecomp EXE] [MODULE ...]

Reads each module's IRX from the disc image (ISO 9660, no other tool), runs the recompiler's `ioprecomp` on it and writes
<generated>/iop/<module>.cpp, which the game build links into ps2run (tools/ps2-native-recomp/CMakeLists.txt); then rebuild
(ninja -C build/native-nfshp2release-vk ps2run). The output is the game's code: it is never committed.

The modules and where the IOP kernel loads them (fixed by the game's load order; the runtime checks the address, the name
and every code word before it runs a module recompiled, and runs the interpreter otherwise). Step 5: STREAM + LIBSD;
step 6: PADMAN, SIO2MAN, MTAPMAN, LGDEV.
"""
import argparse
import os
import pathlib
import struct
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
TOOLS = ROOT / 'tools' / 'ps2-native-recomp'
IRX_DIR = 'NFSHP2/IRX253'
MODULES = {'STREAM': 0x0007FA00, 'LIBSD': 0x0002CE00,
           # step 6: the pads (and LGDEV, the wheel driver, whose RPC runs 30 times a second in a race)
           'PADMAN': 0x00023000, 'SIO2MAN': 0x00020000, 'MTAPMAN': 0x00021000, 'LGDEV': 0x00074F00}


def iso_read(iso, path):
    """One file of an ISO 9660 image by its path (the primary volume descriptor's directory tree)."""
    with open(iso, 'rb') as f:
        f.seek(16 * 2048)
        pvd = f.read(2048)
        if pvd[1:6] != b'CD001':
            raise SystemExit(f'{iso}: not an ISO 9660 image')
        rec = pvd[156:156 + 34]
        lba, size = struct.unpack_from('<I', rec, 2)[0], struct.unpack_from('<I', rec, 10)[0]
        for part in path.strip('/').split('/'):
            f.seek(lba * 2048)
            data = f.read(size)
            o, found = 0, None
            while o < len(data):
                n = data[o]
                if n == 0:  # the rest of this sector is padding
                    o = (o // 2048 + 1) * 2048
                    continue
                name = data[o + 33:o + 33 + data[o + 32]].decode('ascii', 'replace').split(';')[0].rstrip('.')
                if name.upper() == part.upper():
                    found = (struct.unpack_from('<I', data, o + 2)[0], struct.unpack_from('<I', data, o + 10)[0])
                    break
                o += n
            if not found:
                raise SystemExit(f'{iso}: no {path}')
            lba, size = found
        f.seek(lba * 2048)
        return f.read(size)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('modules', nargs='*', help=f'default: {" ".join(MODULES)}')
    ap.add_argument('--disc', default=str(TOOLS / 'games' / 'nfshp2release' / 'disc.iso'))
    ap.add_argument('--build', default=str(TOOLS / 'build' / 'native-nfshp2release-vk'))
    ap.add_argument('--generated', help="the game's generated folder (default: the build's PS2_GENERATED)")
    ap.add_argument('--ioprecomp', help='default: <build>/ioprecomp (built with: ninja -C <build> ioprecomp)')
    a = ap.parse_args()
    build = pathlib.Path(a.build)
    gen = a.generated
    if not gen:
        for line in open(build / 'CMakeCache.txt'):
            if line.startswith('PS2_GENERATED:'):
                gen = line.split('=', 1)[1].strip()
    if not gen:
        raise SystemExit('no generated folder: pass --generated')
    exe = a.ioprecomp or str(build / 'ioprecomp')
    if not os.path.exists(exe):
        subprocess.run(['ninja', '-C', str(build), 'ioprecomp'], check=True)
    out = pathlib.Path(gen) / 'iop'
    out.mkdir(parents=True, exist_ok=True)
    work = out / 'irx'
    work.mkdir(exist_ok=True)
    for m in a.modules or list(MODULES):
        if m not in MODULES:
            raise SystemExit(f'{m}: not one of {", ".join(MODULES)}')
        irx = work / f'{m}.IRX'
        irx.write_bytes(iso_read(a.disc, f'{IRX_DIR}/{m}.IRX'))
        subprocess.run([exe, str(irx), m, hex(MODULES[m]), str(out / f'{m.lower()}.cpp')], check=True)
    print(f'written to {out}; now: ninja -C {build} ps2run (the build picks the files up at its next configure)')
    return 0


if __name__ == '__main__':
    sys.exit(main())

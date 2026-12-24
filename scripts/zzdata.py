#!/usr/bin/env python3
"""List and extract NFSHP2's ZZDATA.BIN archive.

NFSHP2/ZDIR.BIN is an array of 12-byte DirectoryEntry records:
    u32 hash   bStringHash(path)  (h = 0xFFFFFFFF; h = h*33 + byte, path as the game spells it)
    u32 sector start, in 2048-byte sectors from the beginning of ZZDATA.BIN
    u32 size   bytes
(see bLoadDirectoryFile in decomp/bware/bFileE.c).

The archive can be read straight out of the disc image, or from extracted ZDIR.BIN/ZZDATA.BIN.
Names come from a names file (one path per line); unnamed entries are written as
_unnamed/<hash>.<guessed ext>.

  zzdata.py list    --iso game.iso [--names names.txt]
  zzdata.py extract --iso game.iso --out assets [--names names.txt]
  zzdata.py extract --zdir ZDIR.BIN --zzdata ZZDATA.BIN --out assets
"""
import argparse
import os
import struct
import sys

SECTOR = 2048


def bstring_hash(s):
    h = 0xFFFFFFFF
    for c in s.encode('latin-1'):
        h = (h * 33 + c) & 0xFFFFFFFF
    return h


class Iso9660:
    """Just enough ISO 9660 to find a file's extent."""

    def __init__(self, path):
        self.f = open(path, 'rb')
        pvd = self.read(16 * SECTOR, SECTOR)
        if pvd[1:6] != b'CD001':
            sys.exit(f'{path}: no ISO 9660 primary volume descriptor')
        self.root = self._record(pvd, 156)

    def read(self, off, n):
        self.f.seek(off)
        return self.f.read(n)

    @staticmethod
    def _record(buf, off):
        ln = buf[off]
        lba, size = struct.unpack_from('<I', buf, off + 2)[0], struct.unpack_from('<I', buf, off + 10)[0]
        flags, nlen = buf[off + 25], buf[off + 32]
        name = buf[off + 33:off + 33 + nlen].decode('latin-1').split(';')[0]
        return dict(len=ln, lba=lba, size=size, dir=bool(flags & 2), name=name)

    def find(self, path):
        cur = self.root
        for part in path.replace('\\', '/').strip('/').split('/'):
            data, off, hit = self.read(cur['lba'] * SECTOR, cur['size']), 0, None
            while off < len(data):
                if data[off] == 0:  # records never straddle sectors
                    off = (off // SECTOR + 1) * SECTOR
                    continue
                rec = self._record(data, off)
                if rec['name'].upper() == part.upper():
                    hit = rec
                    break
                off += rec['len']
            if hit is None:
                sys.exit(f'{path}: not found in ISO')
            cur = hit
        return cur


class Archive:
    def __init__(self, args):
        if args.iso:
            self.iso = Iso9660(args.iso)
            zdir = self.iso.find('NFSHP2/ZDIR.BIN')
            self.zdir = self.iso.read(zdir['lba'] * SECTOR, zdir['size'])
            self.base = self.iso.find('NFSHP2/ZZDATA.BIN')['lba'] * SECTOR
            self.f = self.iso.f
        else:
            self.zdir = open(args.zdir, 'rb').read()
            self.base = 0
            self.f = open(args.zzdata, 'rb')
        self.entries = [struct.unpack_from('<III', self.zdir, i) for i in range(0, len(self.zdir) - 11, 12)]

    def read(self, sector, size):
        self.f.seek(self.base + sector * SECTOR)
        return self.f.read(size)


def load_names(path):
    names = {}
    if path and os.path.exists(path):
        for line in open(path, encoding='latin-1'):
            line = line.strip()
            if line and not line.startswith('#'):
                names[bstring_hash(line)] = line
    return names


def guess_ext(head):
    if head.startswith(b'RIFF'):
        return 'avi' if head[8:12] == b'AVI ' else 'wav'
    for magic, ext in ( (b'SCHl', 'asf'), (b'MVhd', 'mv'), (b'\x89PNG', 'png'),
                       (b'BIGF', 'big'), (b'EAC', 'lzc')):
        if head.startswith(magic):
            return ext
    return 'bin'


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('command', choices=['list', 'extract'])
    ap.add_argument('--iso', help='disc image containing NFSHP2/ZDIR.BIN and ZZDATA.BIN')
    ap.add_argument('--zdir', help='extracted ZDIR.BIN (with --zzdata)')
    ap.add_argument('--zzdata', help='extracted ZZDATA.BIN (with --zdir)')
    ap.add_argument('--names', default=os.path.join(os.path.dirname(__file__), 'zzdata_names.txt'))
    ap.add_argument('--out', default='assets')
    args = ap.parse_args()
    if not args.iso and not (args.zdir and args.zzdata):
        ap.error('give --iso, or --zdir and --zzdata')

    arc, names = Archive(args), load_names(args.names)
    # A few hashes appear twice with different data. Every entry is kept; later copies of a
    # hash (in directory order) get ".dupN" added so nothing is overwritten.
    copies, named, total = {}, 0, 0
    for index, (h, sector, size) in enumerate(arc.entries):
        n = copies[h] = copies.get(h, 0) + 1
        name = names.get(h)
        named += name is not None
        total += size
        dup = f'.dup{n - 1}' if n > 1 else ''
        if args.command == 'list':
            print(f'{index:4d} {h:08X} {sector:8d} {size:10d}  {(name or "?") + dup}')
            continue
        data = arc.read(sector, size)
        rel = name.replace('\\', '/') if name else f'_unnamed/{h:08X}.{guess_ext(data[:16])}'
        rel += dup
        path = os.path.join(args.out, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as fh:
            fh.write(data)
    print(f'{len(arc.entries)} entries ({len(copies)} unique hashes), {named} named, {total / 2**20:.1f} MiB',
          file=sys.stderr)


if __name__ == '__main__':
    main()

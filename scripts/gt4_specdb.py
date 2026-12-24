#!/usr/bin/env python3
"""Read-only Gran Turismo 4 SpecDB rows (GT_CAR_PIPELINE.md section 2 / 11; H85): a car's label -> its GT4 model code
(CAR_VARIATION -> VARIATION.ModelCode), and raw rows of any table. Formats ported from Nenkai's PDTools (MIT):
PDTools.SpecDB/Core/Table.cs, Formats/DBT_DatabaseTable.cs, IDI_LabelInformation.cs, SDB_StringDatabase.cs.
Game data (the specdb folder) stays in exports/gt4/extracted, never in git.

  gt4_specdb.py SPECDB_DIR labels TABLE            the table's labels and row ids (its .idi)
  gt4_specdb.py SPECDB_DIR row TABLE LABEL         the label's row (hex)
  gt4_specdb.py SPECDB_DIR model LABEL [LANG]      the car label's model code(s) and its name (default american)
"""
import struct
import sys
import os


def u32(d, at):
    return struct.unpack_from('<I', d, at)[0]


def s32(d, at):
    return struct.unpack_from('<i', d, at)[0]


class Idi:  # "GTDI": +4 count, +0xC table id; entries 8 bytes (name offset, row id) from 0x10; names after (u16 len, chars)
    def __init__(self, path):
        self.d = open(path, 'rb').read()
        self.count, self.table = u32(self.d, 4), u32(self.d, 0xC)

    def labels(self):
        base = 0x10 + self.count * 8
        for i in range(self.count):
            off, rid = s32(self.d, 0x10 + i * 8), s32(self.d, 0x14 + i * 8)
            n = struct.unpack_from('<h', self.d, base + off)[0]
            yield self.d[base + off + 2:base + off + 2 + n].split(b'\0')[0].decode('latin-1'), rid


class Dbt:  # "GTDB"
    def __init__(self, path):
        d = self.d = open(path, 'rb').read()
        self.attr, _, self.count, self.size = struct.unpack_from('<HHIi', d, 4)
        p = 0x10 + self.count * 8
        self.codebook = p
        if self.attr & 1:
            self.datalist, self.codelist = p + 8, p + 0x208
            p += s32(d, p)
            self.tmpl_data = p + 8
            self.data = p + s32(d, p)
        else:
            self.data = p

    def index_of(self, rid):
        for i in range(self.count):
            if s32(self.d, 0x10 + i * 8) == rid:
                return i
        return -1

    def rows_of(self, rid):  # (row ids may repeat: every physical row with it, in order)
        return [i for i in range(self.count) if s32(self.d, 0x10 + i * 8) == rid]

    def row(self, index):
        at = self.data + s32(self.d, 0x14 + index * 8)
        if not self.attr & 1:
            return self.d[at:at + self.size]
        return self.diff(self.huffman(at))

    def huffman(self, at):
        d, n, bit, out = self.d, self.d[at], 0, bytearray()
        for _ in range(n):
            byte = bit // 8
            raw = d[at + 1 + byte:at + 5 + byte] + b'\0\0\0\0'
            val = struct.unpack_from('<I', raw)[0] >> (bit - byte * 8)
            look = self.datalist + (val & 0xFF) * 2
            size = d[look + 1]
            if size:
                out.append(d[look])
            else:
                size = self.search(val, out)
            bit += size
        return bytes(out)

    def search(self, code, out):
        count = s32(self.d, self.codebook + 4)
        for bits in range(9, 32):
            target = code & ((1 << bits) - 1)
            lo, hi = -1, count
            while lo + 1 != hi:
                mid = (lo + hi) // 2
                e = self.codelist + mid * 8
                size, data, c = self.d[e], self.d[e + 1], s32(self.d, e + 4)
                if c == target and size == bits:
                    out.append(data)
                    return bits
                if bits > size or (bits == size and target > c):
                    lo = mid
                else:
                    hi = mid
        raise ValueError('huffman code not found')

    def diff(self, e):
        kind, idx, size = e[0] >> 6, e[0] & 0x3F, self.size
        base = self.d[self.tmpl_data + idx * size:self.tmpl_data + (idx + 1) * size]
        if kind == 0:
            return base
        if kind == 1:
            return e[1:1 + size]
        row, rep = bytearray(base), 1 + size // 8 + (1 if size % 8 else 0)
        for i in range(size):
            if (e[1 + i // 8] >> (i % 8)) & 1 and rep < len(e):
                row[i] = e[rep]
                rep += 1
        return bytes(row)


class Sdb:  # "GTST": +4 count, offsets at 0x10 (from the table's end), each string: u16 length, chars
    def __init__(self, path):
        self.d = open(path, 'rb').read()

    def get(self, i):  # (offsets relative to the end of the offset table)
        count = u32(self.d, 4)
        off = 0x10 + count * 4 + u32(self.d, 0x10 + i * 4)
        n = struct.unpack_from('<H', self.d, off)[0]
        return self.d[off + 2:off + 2 + n].split(b'\0')[0].decode('latin-1')


def label_id(folder, table, label):
    for l, rid in Idi(os.path.join(folder, table + '.idi')).labels():
        if l == label:
            return rid
    return None


def main():
    folder, cmd = sys.argv[1], sys.argv[2]
    if cmd == 'labels':
        for l, rid in Idi(os.path.join(folder, sys.argv[3] + '.idi')).labels():
            print(rid, l)
    elif cmd == 'row':
        t, label = sys.argv[3], sys.argv[4]
        dbt = Dbt(os.path.join(folder, t + '.dbt'))
        for i in dbt.rows_of(label_id(folder, t, label)):
            print(i, dbt.row(i).hex())
    elif cmd == 'model':
        label, lang = sys.argv[3], sys.argv[4] if len(sys.argv) > 4 else 'american'
        cv = Dbt(os.path.join(folder, f'CAR_VARIATION_{lang}.dbt'))
        rid = label_id(folder, f'CAR_VARIATION_{lang}', label)
        var = Dbt(os.path.join(folder, f'VARIATION{lang}.dbt'))
        strs = Sdb(os.path.join(folder, f'{lang}_StrDB.sdb'))
        for i in cv.rows_of(rid):
            key_row, key_table = struct.unpack_from('<ii', cv.row(i))
            for k in var.rows_of(key_row):
                vrow = var.row(k)
                codes = [strs.get(s) for (s,) in struct.iter_unpack('<i', vrow[:len(vrow) // 4 * 4]) if 0 <= s < 4000]
                print(label, 'variation row', key_row, '->', [c for c in codes if c][:6])
        name = Dbt(os.path.join(folder, f'CAR_NAME_{lang}.dbt'))
        nid = label_id(folder, f'CAR_NAME_{lang}', label)
        for i in name.rows_of(nid):
            r = name.row(i)
            print(label, 'names', [strs.get(s) for (s,) in struct.iter_unpack('<i', r[:len(r) // 4 * 4]) if 0 <= s < 4000][:3])


if __name__ == '__main__':
    main()

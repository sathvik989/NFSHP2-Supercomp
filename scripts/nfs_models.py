#!/usr/bin/env python3
"""Decode NFSHP2 eSolid models (SolidList chunks) and export them as Wavefront OBJ.

Strip data is the VIF stream the game sends to VU1 (see NOTES.md). Layout follows the game's own
eStripDataE accessors; triangle-strip restarts (GS ADC bits) follow the VU1 microcode (vu/vu1.lst):
the ADC qword seeds the VU random register R (`rinit`), every vertex takes `rnext` and the
GS ADC flag is bit 15 of R. Seeds: x before group-slot 1, z before slot 5, w before slot 9 of a
12-slot unrolled table entered at slot 13-groups; the software-pipelined loop runs 3 vertices
ahead, so the first call steps R 7 times and later calls 4 times. Verified: for all 425,601 strips
in the beta, drawn triangles == eStripEntry.NumPolys.

  nfs_models.py info  FILE                 list solids
  nfs_models.py obj   FILE OUT.obj [--yup] export every solid in FILE
"""
import argparse
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(__file__))
from nfs_formats import load, walk  # noqa: E402

M23 = (1 << 23) - 1
SOLID, SOLID_HDR, STRIP_TABLE, STRIP_DATA, TEX_TABLE = 0x80034002, 0x34003, 0x34004, 0x34005, 0x34006
LIGHT_TABLE = 0x3401D  # the solid's eLightMaterialEntry table


def aligned(chunk_off):
    """Payload start aligned to 16, as LoaderSolidList does ((p + 0x17) & ~0xF relative to the chunk)."""
    return (chunk_off + 8 + 15) & ~15


def vif_unpacks(d, pos, end):
    """Yield (vn, vl, count, vu_addr, payload) for each VIF UNPACK in d[pos:end]."""
    while pos < end:
        w = struct.unpack_from('<I', d, pos)[0]
        pos += 4
        cmd, num, imm = w >> 24, (w >> 16) & 0xFF, w & 0xFFFF
        c = cmd & 0x7F
        if c >= 0x60:
            vn, vl, n = (c >> 2) & 3, c & 3, num or 256
            size = ((vn + 1) * (32 >> vl) * n + 31) // 32 * 4 if vl < 3 else (2 * n + 3) & ~3
            yield vn, vl, n, imm & 0x3FF, d[pos:pos + size]
            pos += size
        elif c in (0x50, 0x51):
            pos += imm * 16
        elif c == 0x20:
            pos += 4
        elif c in (0x30, 0x31):
            pos += 16


def adc_flags(seed_words, nv):
    rnext = lambda r: ((r << 1) | (((r >> 4) ^ (r >> 22)) & 1)) & M23
    groups = (nv + 3) // 4
    r, out = seed_words[0] & M23, []
    for call in range(groups):
        slot = 13 - groups + call
        if slot in (1, 5, 9):
            r = seed_words[{1: 0, 5: 2, 9: 3}[slot]] & M23
        for _ in range(7 if call == 0 else 4):
            r = rnext(r)
            out.append((r >> 15) & 1)
    return out[:nv]


def soa3(values, nv):
    """x4 y4 z4 per full group of 4, then x[r] y[r] z[r] for the tail (eStripDataE::GetElementXYZ)."""
    out, full, r = [], nv // 4, nv % 4
    for g in range(full):
        b = g * 12
        out += [(values[b + j], values[b + 4 + j], values[b + 8 + j]) for j in range(4)]
    b = full * 12
    out += [(values[b + j], values[b + r + j], values[b + 2 * r + j]) for j in range(r)]
    return out


def decode_strip(d, pos, qwords):
    blocks = {addr: (vn, vl, n, data) for vn, vl, n, addr, data in vif_unpacks(d, pos, pos + qwords * 16)}
    nv = blocks[0][3][0]
    seed_raw = blocks[1][3]
    if len(seed_raw) >= 16:
        seeds = struct.unpack('<4I', seed_raw[:16])
    else:  # (the alpha A0.98: three seed words, a V3-32 unpack - the release's four without its unused second; with that
        # the triangle counts match the solids' headers: track 11, 80902 of 80912 as the release's own files do)
        a, b, c = struct.unpack('<3I', seed_raw[:12])
        seeds = (a, 0, b, c)
    xyz = b''.join(blocks[a][3] for a in sorted(blocks) if 2 <= a < 32)
    pos3 = soa3(struct.unpack(f'<{len(xyz) // 4}f', xyz), nv)
    st_raw = blocks[32][3] if 32 in blocks else b''
    st = struct.unpack(f'<{len(st_raw) // 4}f', st_raw)
    # an odd strip's last vertex: its (s, t) in its own V2 unpack at the next VU address after the pairs (32 + nv / 2),
    # not in the pairs' block (2026-11-26: read as (0, 0) before - the Corvette's nose badge streaked to the corner texel)
    tail = blocks.get(32 + (nv >> 1))
    tail_st = struct.unpack('<2f', tail[3][:8]) if nv % 2 and tail and len(tail[3]) >= 8 else None
    uv = []
    for k in range(nv):  # eStripDataE::GetElementST0: pairs as (s0, t0, t1, s1)
        q = (k >> 1) * 4
        if k < (nv >> 1) << 1:
            uv.append((st[q], st[q + 1]) if k % 2 == 0 else (st[q + 3], st[q + 2]))
        elif tail_st:
            uv.append(tail_st)
        else:
            uv.append((st[q + 1], st[q + 2]) if q + 2 < len(st) else (0.0, 0.0))
    col_raw = blocks[52][3] if 52 in blocks else b''
    cols = struct.unpack(f'<{nv}H', col_raw[:2 * nv]) if len(col_raw) >= 2 * nv else [0xFFFF] * nv
    nrm_raw = blocks[92][3] if 92 in blocks else b''
    # normals: x4 y4 z4 per group of 4, the last group padded to 4 (VU1 reads whole groups), unlike positions
    nb = struct.unpack(f'<{len(nrm_raw)}b', nrm_raw)
    nrm = [(nb[(k // 4) * 12 + k % 4], nb[(k // 4) * 12 + 4 + k % 4], nb[(k // 4) * 12 + 8 + k % 4]) for k in range(nv)] \
        if len(nrm_raw) >= (nv + 3) // 4 * 12 else [(0, 0, 127)] * nv
    adc = adc_flags(seeds, nv)
    tris, start = [], 0
    for k in range(nv):
        if adc[k] and (k == 0 or not adc[k - 1]):
            start = k  # a new strip begins at the first of an ADC pair
        if k >= 2 and not adc[k]:
            a, b = (k - 2, k - 1) if (k - start) % 2 == 0 else (k - 1, k - 2)
            tris.append((a, b, k))
    return dict(pos=pos3, uv=uv, col=cols, nrm=nrm, tris=tris, adc=adc)


def solids(d):
    """Yield dicts describing each eSolid in a decoded chunk file."""
    cur = None
    for _depth, off, cid, size in walk(d):
        if cid == SOLID:
            if cur:
                yield cur
            cur = {}
        elif cur is not None and cid in (SOLID_HDR, STRIP_TABLE, STRIP_DATA, TEX_TABLE, LIGHT_TABLE):
            cur[cid] = (off, size)
    if cur:
        yield cur


def decode_solid(d, s):
    h = aligned(s[SOLID_HDR][0])
    name = d[h + 0x10:h + 0x28].split(b'\0')[0].decode('latin-1')
    nstrips, npolys, nverts = struct.unpack_from('<hhh', d, h + 0x34)
    tex_hashes = []
    if TEX_TABLE in s:
        off, size = s[TEX_TABLE]
        tex_hashes = [struct.unpack_from('<I', d, off + 8 + 8 * i)[0] for i in range(size // 8)]
    lights = []  # the eLightMaterialEntry table: (NameHash, pointer) each
    if LIGHT_TABLE in s:
        off, size = s[LIGHT_TABLE]
        lights = [struct.unpack_from('<I', d, off + 8 + 8 * i)[0] for i in range((size - 8) // 8)]
    table, data = aligned(s[STRIP_TABLE][0]), aligned(s[STRIP_DATA][0])
    strips = []
    for i in range(nstrips):
        e = table + i * 64
        tex = struct.unpack_from('<b', d, e)[0]
        ptr, qw = struct.unpack_from('<IH', d, e + 8)
        st = decode_strip(d, data + ptr, qw)
        st['texture'] = tex_hashes[tex] if 0 <= tex < len(tex_hashes) else None
        st['polys'] = d[e + 0x1E]
        st['flags'] = struct.unpack_from('<H', d, e + 0x0E)[0]  # eStripEntry.Flags (the VU1 flags)
        light = struct.unpack_from('<b', d, e + 0x1F)[0]  # eStripEntry.LightMaterialIndex
        st['light'] = lights[light] if 0 <= light < len(lights) else 0
        strips.append(st)
    return dict(name=name, strips=strips, npolys=npolys, nverts=nverts)


def write_obj(models, path, yup=False):
    base = os.path.splitext(path)[0]
    mats = sorted({st['texture'] for m in models for st in m['strips']}, key=lambda t: (t is None, t or 0))
    matname = lambda t: f'tex_{t:08X}' if t is not None else 'untextured'
    with open(base + '.mtl', 'w') as fh:
        for t in mats:
            fh.write(f'newmtl {matname(t)}\nKd 1 1 1\n# texture hash {t if t is None else hex(t)}\n\n')
    vi = 1
    with open(path, 'w') as fh:
        fh.write(f'mtllib {os.path.basename(base)}.mtl\n')
        for m in models:
            fh.write(f'o {m["name"]}\n')
            for st in m['strips']:
                for (x, y, z), c in zip(st['pos'], st['col']):
                    if yup:
                        x, y, z = x, z, -y
                    r, g, b = (c & 31) / 31, ((c >> 5) & 31) / 31, ((c >> 10) & 31) / 31
                    fh.write(f'v {x:.6f} {y:.6f} {z:.6f} {r:.3f} {g:.3f} {b:.3f}\n')
                for s, t in st['uv']:
                    fh.write(f'vt {s:.6f} {1 - t:.6f}\n')
                for nx, ny, nz in st['nrm']:
                    if yup:
                        nx, ny, nz = nx, nz, -ny
                    fh.write(f'vn {nx / 127:.4f} {ny / 127:.4f} {nz / 127:.4f}\n')
                fh.write(f'usemtl {matname(st["texture"])}\n')
                for a, b, c in st['tris']:
                    fh.write('f ' + ' '.join(f'{vi + i}/{vi + i}/{vi + i}' for i in (a, b, c)) + '\n')
                vi += len(st['pos'])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('info')
    p.add_argument('file')
    p = sub.add_parser('obj')
    p.add_argument('file')
    p.add_argument('out')
    p.add_argument('--yup', action='store_true', help='convert from the game\'s Z-up to Y-up')
    args = ap.parse_args()

    d = load(args.file)
    models = [decode_solid(d, s) for s in solids(d) if {SOLID_HDR, STRIP_TABLE, STRIP_DATA} <= s.keys()]
    if args.cmd == 'info':
        for m in models:
            tris = sum(len(st['tris']) for st in m['strips'])
            print(f'{m["name"]:24s} strips {len(m["strips"]):4d} tris {tris:6d} (header {m["npolys"]})')
    else:
        write_obj(models, args.out, args.yup)
        tris = sum(len(st['tris']) for m in models for st in m['strips'])
        print(f'{args.out}: {len(models)} solids, {tris} triangles')


if __name__ == '__main__':
    main()

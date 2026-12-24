#!/usr/bin/env python3
"""H115 (the lead: Be A Cop's chopper never came on the leg): the chopper's flying sheet for a stitched track (stitch_track.py
calls merge()).

Chunk 0x80034800 (LoaderHeliSheet, HeliSheet.c): sub-chunk 0x34801 the HeliSheet (0x218: int16 NumPolys - set at load -,
int16 LastPolys[3], HeliPoly *pPolys - set at load -, float PolyMinX +0xC, PolyMaxX +0x10, LargestPolyWidth +0x14, int16
PolyHashTable[256] +0x18), sub-chunk 0x34802 the HeliPolys (0x40 each: Vertex0[3], MinX +0xC, Vertex1[3], MaxX +0x1C,
Vertex2[3], int8 NumVertices +0x2C (3 / 4), uint8 FlagBits +0x2D, Vertex3[3] +0x30), 16-aligned in memory (padding
first, inside the sub-chunk), sorted by MinX. The tables are the file's (HeliSheet::BuildTables never runs in the game):
PolyHashTable[b] = the first poly whose MinX falls in x-bucket b or later (256 buckets over PolyMinX..PolyMaxX), at most
NumPolys - 1. The chopper starts a chase (Chopper::HighLevelPlanning -> StartChaseLogic) only over the sheet
(HeliSheet::FindZValue at the spot ahead of the car): a road without sheet gets no chopper.

The stitched track: the base's polys, plus the donor's whose centre the base's sheet does not cover and that lie near the
lap; sorted by MinX, the tables built again.
"""
import math
import struct

F = lambda v: struct.unpack('<f', struct.pack('<f', v))[0]  # (float32, as the game's tool computed them)


def say(*a):
    print('[heli]', *a, flush=True)


def read(d, top):
    """(sheet header bytes, polys [bytes 0x40], padding before the polys) or None"""
    for cid, o, size in top(d):
        if cid != 0x80034800:
            continue
        head, polys, pad = None, [], 0
        a = o
        while a + 8 <= o + size:
            sid, ss = struct.unpack_from('<Ii', d, a)
            if sid == 0x34801:
                head = bytes(d[a + 8:a + 8 + ss])
            elif sid == 0x34802:
                pad = ss % 0x40
                polys = [bytes(d[a + 8 + pad + k * 0x40:a + 8 + pad + (k + 1) * 0x40]) for k in range(ss // 0x40)]
            a += 8 + ss
        return head, polys, pad
    return None


def tables(polys):
    """PolyMinX, PolyMaxX, LargestPolyWidth, PolyHashTable[256] (HeliSheet::BuildTables)"""
    mins = [struct.unpack_from('<f', p, 0xC)[0] for p in polys]
    maxs = [struct.unpack_from('<f', p, 0x1C)[0] for p in polys]
    lo, hi = min(mins), max(maxs)
    wide = max(F(b - a) for a, b in zip(mins, maxs))
    span = F(hi - lo)

    def bucket(x):
        return max(0, min(255, int(F(F(F(x - lo) / span) * 256.0))))
    out, i, n = [], 0, len(polys)
    for b in range(256):
        while i < n - 1 and bucket(mins[i]) < b:
            i += 1
        out.append(i)
    return lo, hi, wide, out


def verts(p):
    nv = struct.unpack_from('<b', p, 0x2C)[0]
    return [struct.unpack_from('<ff', p, o) for o in (0x0, 0x10, 0x20, 0x30)[:max(3, min(4, nv))]]


def inside(p, x, y):
    vs = verts(p)
    hit = False
    for k in range(len(vs)):
        (x0, y0), (x1, y1) = vs[k], vs[(k + 1) % len(vs)]
        if (y0 > y) != (y1 > y) and x < x0 + (y - y0) * (x1 - x0) / (y1 - y0):
            hit = not hit
    return hit


def blob(head, polys, pad):
    lo, hi, wide, hashes = tables(polys)
    h = bytearray(head)
    struct.pack_into('<h', h, 0, len(polys))
    struct.pack_into('<fff', h, 0xC, lo, hi, wide)
    struct.pack_into('<256h', h, 0x18, *hashes)
    body = b'\0' * pad + b''.join(polys)
    return struct.pack('<Ii', 0x34801, len(h)) + bytes(h) + struct.pack('<Ii', 0x34802, len(body)) + body


def merge(db, dd, top, lap_points, reach=150.0):
    """lap_points: (x, y) of the stitched track's racing route points. Returns the chunk's data, or None"""
    b, d = read(db, top), read(dd, top)
    if b is None:
        return None
    head, polys, pad = b
    added = 0
    if d is not None:
        grid = {}
        for x, y in lap_points:
            grid.setdefault((int(x // 64), int(y // 64)), []).append((x, y))

        def near(x, y):
            k = int(reach // 64) + 1
            return any(math.dist(q, (x, y)) < reach for i in range(int(x // 64) - k, int(x // 64) + k + 1)
                       for j in range(int(y // 64) - k, int(y // 64) + k + 1) for q in grid.get((i, j), ()))
        have = set(polys)
        for p in d[1]:
            if p in have:
                continue
            vs = verts(p)
            cx, cy = sum(v[0] for v in vs) / len(vs), sum(v[1] for v in vs) / len(vs)
            if not near(cx, cy) or any(inside(q, cx, cy) for q in polys if struct.unpack_from('<f', q, 0xC)[0] <= cx <= struct.unpack_from('<f', q, 0x1C)[0]):
                continue
            polys.append(p)
            added += 1
    polys.sort(key=lambda p: struct.unpack_from('<f', p, 0xC)[0])
    say(f'chopper sheet: {len(polys) - added} polys of the base + {added} of the donor near the lap')
    return blob(head, polys, pad)


if __name__ == '__main__':  # check: the tables built again equal the files' own
    import sys, os
    sys.path.insert(0, os.path.dirname(__file__))
    import track_maps as tm, stitch_track
    for t in (int(a) for a in sys.argv[1:]):
        dd = tm.unpacked(t)
        head, polys, pad = read(dd, stitch_track.top)
        lo, hi, wide, hashes = tables(polys)
        fl = struct.unpack_from('<fff', head, 0xC)
        print(t, 'min/max/wide same:', (lo, hi, wide) == fl, 'hash same:', hashes == list(struct.unpack_from('<256h', head, 0x18)), 'pad', pad)

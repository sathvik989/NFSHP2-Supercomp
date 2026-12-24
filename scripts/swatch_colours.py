#!/usr/bin/env python3
"""The colour swatch of each paint of an added car whose body file has one texture set a paint (GT3's bodies): the median
by brightness of the paint's texels that another paint has different, as gt3_body.cpp's paint_medians finds it once the
body is loaded. Written down here so that the swatch never depends on whether the body is loaded yet.

usage: swatch_colours.py > native/roster/swatch_rgb.inc     (--check <file>: compare with a log's "[gt3] car .. paint .." lines)

A body without such sets (GT4's, Ford Street Racing's: their paint table has the game's own UI colour) is left out, but for
the cars whose one paint has no name or colour in GT3's table ("-", 0x000000): the commonest colour over the body's area,
its dark parts (trim, underside, cabin) not counted.
"""
import os
import re
import struct
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
NATIVE = os.path.join(HERE, '..', 'native')
ROSTER = os.environ.get('NFS_ROSTER_DIR') or os.path.join(NATIVE, 'roster')   # (the setup: its filled tables)
EXPORTS = os.environ.get('NFS_EXPORTS_DIR') or os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), 'other_game_sources/exports')


def paint_sets(path):
    """per paint {texture: RGBA array}, over the file's own textures; None: not a file with paint sets (version 2)"""
    d = open(path, 'rb').read()
    magic, version, ntex, nprim = struct.unpack_from('<4sIII', d, 0)
    if version != 2:
        return None
    at, base = 16, []
    for _ in range(ntex):
        w, h = (v & 0x7FFF for v in struct.unpack_from('<HH', d, at))
        base.append(np.frombuffer(d, np.uint8, w * h * 4, at + 4).reshape(-1, 4))
        at += 4 + w * h * 4
    for _ in range(nprim):
        nv, ni = struct.unpack_from('<II', d, at + 8)
        at += 16 + nv * 36 + ni * 2
    n, = struct.unpack_from('<I', d, at)
    at += 4
    sets = []
    for _ in range(n):
        own = list(base)
        count, = struct.unpack_from('<I', d, at)
        at += 4
        for _ in range(count):
            index, w, h = struct.unpack_from('<IHH', d, at)
            if index < ntex:
                own[index] = np.frombuffer(d, np.uint8, w * h * 4, at + 8).reshape(-1, 4)
            at += 8 + w * h * 4
        sets.append(own)
    return sets


def medians(sets):
    out = []
    for p, mine in enumerate(sets):
        px = []
        for a, b in zip(mine, sets[1 if p == 0 else 0]):
            if a is b or a.shape != b.shape:
                continue
            d = np.abs(a[:, :3].astype(np.int16) - b[:, :3]).sum(1)
            px.append(a[(d > 12) & (a[:, 3] > 0)][:, :3])
        px = np.concatenate(px) if px else np.zeros((0, 3), np.uint8)
        if not len(px):
            out.append(None)
            continue
        luma = px.astype(np.int32) @ np.array([2, 5, 1])
        mid = np.partition(luma, len(px) // 2)[len(px) // 2]
        same, counts = np.unique(px[luma == mid], axis=0, return_counts=True)  # (of that brightness the commonest)
        out.append(tuple(int(v) for v in same[counts.argmax()]))
    return out


def main_colour(path):
    """the commonest colour (to 8 steps a channel) by area over the body, texels with no channel above 64 not counted"""
    d = open(path, 'rb').read()
    _, version, ntex, nprim = struct.unpack_from('<4sIII', d, 0)
    at, tex = 16, []
    for _ in range(ntex):
        w, h = (v & 0x7FFF for v in struct.unpack_from('<HH', d, at))
        tex.append(np.frombuffer(d, np.uint8, w * h * 4, at + 4).reshape(h, w, 4))
        at += 4 + w * h * 4
    colours, areas = [], []
    for _ in range(nprim):
        t, mode, _role, _state, nv, ni = struct.unpack_from('<iBBHII', d, at)
        at += 16 + (64 if version == 3 else 0)
        v = np.frombuffer(d, np.float32, nv * 9, at).reshape(nv, 9)
        tri = np.frombuffer(d, np.uint16, ni // 3 * 3, at + nv * 36).astype(int).reshape(-1, 3)
        at += nv * 36 + ni * 2
        if not 0 <= t < ntex or mode or not len(tri):
            continue
        a, b, c = (v[tri[:, k], :3] for k in range(3))
        uv = np.nan_to_num(v[tri, 6:8].mean(1))
        h, w = tex[t].shape[:2]
        colours.append(tex[t][(uv[:, 1] % 1 * h).astype(int) % h, (uv[:, 0] % 1 * w).astype(int) % w, :3].astype(int))
        areas.append(np.nan_to_num(np.linalg.norm(np.cross(b - a, c - a), axis=1)))
    colours, areas = np.concatenate(colours), np.concatenate(areas)
    lit = colours.max(1) > 64
    colours, areas = colours[lit], areas[lit]
    key = (colours // 8) @ np.array([1024, 32, 1])
    best = np.bincount(key, areas).argmax()
    return tuple(int(round(v)) for v in np.average(colours[key == best], axis=0, weights=areas[key == best]))


def unnamed():
    """the car types whose one paint is GT3's "-" (no name, no colour)"""
    read = lambda f: open(os.path.join(ROSTER, f)).read()
    tables = re.findall(r'constexpr Paint (k\w+)\[\] = \{\s*\{1, 0, "-", 0x000000', read('new_cars_defs.inc'))
    return {int(re.match(r'\s*\{(\d+), ', row)[1]) for row in re.split(r'\n(?=\s*\{\d+, )', read('new_cars_rows.inc'))
            if re.match(r'\s*\{\d+, ', row) and any(re.search(r'\b%s\b' % t, row) for t in tables)}


def cars():
    """type -> exports id, GT4's body where the car wears one (gt3_body.cpp's kCars and kGt4Bodies)"""
    text = open(os.path.join(NATIVE, 'gt3_body.cpp')).read()
    rows = open(os.path.join(ROSTER, 'gt3_body_rows.inc')).read()
    ids = {int(t): i for t, i in re.findall(r'^\s*\{(\d+), "[^"]*", "([A-Za-z0-9_]+)"', text + '\n' + rows, re.M)}
    swaps = text.split('constexpr Gt4Body kGt4Bodies[] = {', 1)[1].split('};', 1)[0]
    ids.update({int(t): i for t, i in re.findall(r'\{(\d+), "([a-z0-9_]+)"', swaps)})
    return ids


def main():
    found, nameless = {}, unnamed()
    for car, name in sorted(cars().items()):
        path = next((p for p in (os.path.join(EXPORTS, name, name + s) for s in ('_body3.gt3m', '_body_paints.gt3m', '_body.gt3m')) if os.path.exists(p)), None)
        sets = paint_sets(path) if path else None
        if sets and len(sets) > 1:
            found[car] = medians(sets)
        elif path and car in nameless:
            found[car] = [main_colour(path)]
    if len(sys.argv) > 2 and sys.argv[1] == '--check':
        for car, paint, rgb in re.findall(r"car (\d+) paint (\d+)'s colour from its own texels: #([0-9A-F]{6})", open(sys.argv[2]).read()):
            got = found.get(int(car), [])[int(paint):][:1]
            print(car, paint, rgb, '%02X%02X%02X' % got[0] if got and got[0] else None)
        return
    print('// {car type, its paint, its swatch colour 0xBBGGRR in the body texels\' units}: scripts/swatch_colours.py, do not edit')
    for car, colours in found.items():
        for p, rgb in enumerate(colours):
            if rgb:
                print(f'{{{car}, {p}, 0x{rgb[2]:02X}{rgb[1]:02X}{rgb[0]:02X}}},')


main()

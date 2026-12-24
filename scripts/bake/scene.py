#!/usr/bin/env python3
"""The colour bake's scene (H157 step 2, COLOR_BAKE_SPEC.md section 3): a route's placed models as one file for the tracer.

  scene.py <route>   -> bakes/route<N>.scene.bin (game data: not in git); needs bakes/route<N>.materials.json (material_map.py)

Every instance of every section, its matrix applied. Left out: EA's shadow overlays, the tyre marks, the sky, textures without a material.
The file, little endian: "NFSSCEN1", uint32 materials, points, triangles, models;
materials: 3 f albedo, 3 f emission, f coverage, uint32 flags (1 does not occlude: foliage cut-outs, 2 blended or added);
points: 3 f position, 3 f normal, uint32 model, strip, vertex, instance; triangles: 3 uint32 points, uint32 material; models: uint32 name hash."""
import json
import os
import struct
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [os.path.dirname(HERE), HERE]
import material_map as mm  # noqa: E402
import nfs_models as nm  # noqa: E402
import stitch_track as st  # noqa: E402
import track_maps as tm  # noqa: E402


def solids_by_hash(d):
    out, failed = {}, 0
    for s in nm.solids(d):
        if nm.SOLID_HDR not in s:
            continue
        h = struct.unpack_from('<I', d, nm.aligned(s[nm.SOLID_HDR][0]) + 8)[0]
        if h in out:
            continue
        try:
            out[h] = nm.decode_solid(d, s)
        except Exception:  # (a model the decoder does not take)
            failed += 1
    return out, failed


def shape_normals(strip):
    """The points' directions from the triangles, not from the file: EA's scenery is painted with its light and most of it stores a plain "up"
    (2026-12-16: of route 63's steep triangles 61 %; rocks, rails and huts were baked looking into themselves). Which side is out is not known
    from the winding: the tracer looks out of both"""
    p, t = np.array(strip['pos'], float), np.array(strip['tris'])
    g = np.cross(p[t[:, 1]] - p[t[:, 0]], p[t[:, 2]] - p[t[:, 0]])
    n = np.zeros_like(p)
    for k in np.argsort(-np.linalg.norm(g, axis=1)):  # the largest first: it says which way the point faces
        for v in t[k]:
            n[v] += g[k] if n[v] @ g[k] >= 0 else -g[k]
    size = np.linalg.norm(n, axis=1)
    n[size < 1e-9] = (0, 0, 1)
    return n / np.maximum(np.linalg.norm(n, axis=1, keepdims=True), 1e-12)


def build(route):
    d = tm.unpacked(route)
    entries = [e for e in json.load(open(os.path.join(mm.BAKES, f'route{route}.materials.json'))) if e['alpha'] != 'add']
    slot = {int(e['hash'], 16): k for k, e in enumerate(entries)}
    models, failed = solids_by_hash(d)
    points, tris, used, seen, uvs = [], [], {}, set(), []
    count = missing = instance = 0
    for cid, o, size in st.top(d):
        if cid != 0x80034100:
            continue
        sec = st.section(d, o, size)
        for inst in sec.get('insts', []):
            h = struct.unpack_from('<I', sec['infos'][struct.unpack_from('<h', inst, 0xC)[0]], 0)[0]
            m = models.get(h)
            if m is None:
                missing += 1
                continue
            world = struct.unpack_from('<H', inst, 0xE)[0] & 0x200
            pos = st.inst_pos(inst)
            key = (h,) if world else (h,) + tuple(round(v, 2) for v in pos)  # (a piece can be listed by several sections)
            if key in seen:
                continue
            seen.add(key)
            rows = np.eye(3) if world else np.array(st.inst_rows(inst))
            at = np.zeros(3) if world else np.array(pos)
            placed = False
            for k, strip in enumerate(m['strips']):
                if strip['texture'] not in slot or not strip['tris']:
                    continue
                p = np.array(strip['pos'], float) @ rows + at
                if 'shape' not in strip:
                    strip['shape'] = shape_normals(strip)
                n = strip['shape'] @ rows
                n /= np.maximum(np.linalg.norm(n, axis=1, keepdims=True), 1e-6)
                rec = np.zeros(len(p), POINT)
                rec['p'], rec['n'] = p, n
                rec['model'], rec['strip'], rec['vertex'], rec['inst'] = used.setdefault(h, len(used)), k, np.arange(len(p)), instance
                t = np.array(strip['tris'], np.uint32) + count
                points.append(rec)
                uvs.append(np.array(strip['uv'], '<f4').reshape(-1, 2) if len(strip['uv']) == len(p) else np.zeros((len(p), 2), '<f4'))
                tris.append(np.column_stack([t, np.full(len(t), slot[strip['texture']], np.uint32)]))
                count += len(p)
                placed = True
            instance += placed
    return entries, np.concatenate(points), np.concatenate(tris).astype('<u4'), used, dict(instances=instance, missing=missing, failed=failed, uv=np.concatenate(uvs))


POINT = np.dtype([('p', '<f4', 3), ('n', '<f4', 3), ('model', '<u4'), ('strip', '<u4'), ('vertex', '<u4'), ('inst', '<u4')])


def road(route, entries, points, tris):
    """route<N>.road.bin, for the side of a surface that counts (the lead, 2026-12-16: a bridge is a hollow shell, its inside open to the sky
    below: light bled through to the side one sees): "NFSROADS", 2 f the corner, 1 f the cells' size, 3 uint32 across, up, K; K places 1.5 m
    over the road a cell (3 f), the near ones first choice; then 3 f a point: where along its surface to look from instead of its own
    corner (the way to the middle of its triangles, flat on the surface; the length: that way's)"""
    K, size = 32, 40.0
    p = points['p'].astype(float)
    a, b, c = (p[tris[:, k]] for k in range(3))
    g = np.cross(b - a, c - a)
    area = np.linalg.norm(g, axis=1)
    middle = (a + b + c) / 3
    on = np.isin(tris[:, 3], [k for k, e in enumerate(entries) if e['class'] == 'road']) & (np.abs(g[:, 2]) > 0.7 * np.maximum(area, 1e-9)) & (area > 0.2)
    at = middle[on] + (0, 0, 1.5)
    at = at[np.unique(np.round(at / 4), axis=0, return_index=True)[1]]  # (one in 4 m)
    lo = p[:, :2].min(0) - 1
    n = np.ceil((p[:, :2].max(0) + 1 - lo) / size).astype(int)
    rng, cells = np.random.default_rng(1), np.zeros((n[1], n[0], K, 3), '<f4')
    for y in range(n[1]):
        for x in range(n[0]):
            far = np.linalg.norm(at[:, :2] - (lo + (np.array((x, y)) + 0.5) * size), axis=1)
            near, wide = np.where(far < 60)[0], np.where((far >= 60) & (far < 220))[0]
            pick = np.concatenate([rng.permutation(near)[:K * 3 // 4], rng.permutation(wide)])[:K]
            if len(pick) < K:
                pick = np.concatenate([pick, np.argsort(far)[:K]])[:K]
            cells[y, x] = at[np.resize(pick, K)]
    way, weight = np.zeros_like(p), np.zeros(len(p))
    for k in range(3):
        np.add.at(way, tris[:, k], (middle - p[tris[:, k]]) * area[:, None])
        np.add.at(weight, tris[:, k], area)
    way /= np.maximum(weight, 1e-9)[:, None]
    nrm = points['n'] / np.maximum(np.linalg.norm(points['n'], axis=1, keepdims=True), 1e-9)
    way -= nrm * (way * nrm).sum(1, keepdims=True)
    with open(os.path.join(mm.BAKES, f'route{route}.road.bin'), 'wb') as f:
        f.write(b'NFSROADS' + struct.pack('<3f3I', *lo, size, n[0], n[1], K) + cells.tobytes() + way.astype('<f4').tobytes())
    print(f'  {len(at)} places on the road, {n[0]} x {n[1]} cells')


def holes(route, entries, uv):
    """route<N>.holes.bin, the leaves and fences as drawn (the lead, 2026-12-16: "passing though the tree as seen and not the PS2 PLUS shaped"):
    "NFSHOLES", uint32 materials, points, words; a material: int32 its first word (-1: no holes), w, h; 2 f a point: its place on the
    picture; the pictures, a bit a texel, set where it shows (alpha over 32 of 255, as material_map.py counts them)"""
    textures, head, words = mm.load_textures(route), [], []
    for e in entries:
        t = textures.get(int(e['hash'], 16)) if e['cutout'] else None
        if t is None:
            head.append((-1, 0, 0))
            continue
        shown = np.frombuffer(bytes(t.rgba()), np.uint8).reshape(-1, 4)[:, 3] > 32
        head.append((sum(map(len, words)), t.w, t.h))
        words.append(np.frombuffer(np.packbits(np.pad(shown, (0, -len(shown) % 32)), bitorder='little').tobytes(), '<u4'))
    bits = np.concatenate(words) if words else np.zeros(1, '<u4')
    with open(os.path.join(mm.BAKES, f'route{route}.holes.bin'), 'wb') as f:
        f.write(b'NFSHOLES' + struct.pack('<3I', len(head), len(uv), len(bits)) + np.array(head, '<i4').tobytes() + uv.tobytes() + bits.tobytes())
    print(f'  {sum(h[0] >= 0 for h in head)} pictures with holes, {len(bits) * 4 / 1e6:.1f} MB')


def main():
    route = int(sys.argv[1])
    entries, points, tris, used, info = build(route)
    out = os.path.join(mm.BAKES, f'route{route}.scene.bin')
    with open(out, 'wb') as f:
        f.write(b'NFSSCEN1' + struct.pack('<4I', len(entries), len(points), len(tris), len(used)))
        for e in entries:
            flags = (1 if e['cutout'] and e['class'] == 'foliage' else 0) | (2 if e['alpha'] == 'blend' else 0)
            f.write(struct.pack('<7fI', *e['albedo'], *(e['emission'] or (0, 0, 0)), e['coverage'], flags))
        f.write(points.tobytes() + tris.tobytes() + np.array(list(used), '<u4').tobytes())
    holes(route, entries, info['uv'])
    road(route, entries, points, tris)
    n = np.linalg.norm(points['n'], axis=1)
    e1, e2 = (points['p'][tris[:, k]] - points['p'][tris[:, 0]] for k in (1, 2))
    g = np.cross(e1, e2)
    mean = points['n'][tris[:, :3]].sum(axis=1)
    side = (g * mean).sum(axis=1)
    inst = np.unique(np.stack([points['model'], points['inst']], 1), axis=0)
    places = np.bincount(inst[:, 0])
    print(f'{out}: {os.path.getsize(out) / 1e6:.1f} MB, {len(points)} points, {len(tris)} triangles, {len(used)} models in {info["instances"]} places')
    print(f'  instances without a model {info["missing"]}, models not decoded {info["failed"]}, points without a normal {(n < 0.5).sum()}')
    print(f'  models placed once {(places == 1).sum()}, more than once {(places > 1).sum()} (at most {places.max()})')
    print(f'  box {points["p"].min(0).round()} .. {points["p"].max(0).round()}; triangles wound with their normals {100 * (side > 0).mean():.1f} %')


if __name__ == '__main__':
    main()

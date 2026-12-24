#!/usr/bin/env python3
"""Where the wheel tracks run on Parklands' side roads in the snow (the lead, 2026-12-16, his drawing: the tracks must follow the way cars turn from one road
into the other, "it is a road that we use in parkland curve").

  snow_roads.py [--map out.png x y reach]   -> track_editor/stitched/SNOW_ROADS.bin

ST_ROAD lies across a whole side road (8 m, u 0..1), but where it meets a main road its pieces run along that one. Here each side road's middle line: u = 0.5 of
its 8 m pieces, chained, each end led on in one curve into the main road's middle (u = 0 of the T_ROAD lanes) at the tip of the join. The game lays those
pieces' texture again along the line when it decodes them (native/snow_roads.cpp). File: "NFSROAD1", u32 lines, per line u32 points, x y floats (2 m apart);
u32 pieces, per piece u32 the solid's name hash, u32 its strip."""
import argparse
import collections
import os
import struct
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [HERE, os.path.join(HERE, 'bake')]
import material_map as mm  # noqa: E402
import scene  # noqa: E402
import track_maps as tm  # noqa: E402

OUT = os.path.join(os.path.dirname(HERE), 'track_editor', 'stitched', 'SNOW_ROADS.bin')


def pieces(route):
    d = tm.unpacked(route)
    names = {h: t.name for h, t in mm.load_textures(route).items()}
    models, _ = scene.solids_by_hash(d)
    for h, m in models.items():
        if not m['name'].startswith(('RD', 'RDDRT')):
            continue
        for k, s in enumerate(m['strips']):
            n = names.get(s['texture'], '')
            if n.startswith(('ST_ROAD', 'T_RD2RD', 'T_ROAD')) and len(s['tris']):
                yield h, k, n, np.array(s['pos'], float), np.array(s['uv'], float), np.array(s['tris'])


def across(p, uv, t, at):  # where u = at crosses the triangles: segments (2 x 3)
    out = []
    for tri in t:
        hit = []
        for a, b in ((0, 1), (1, 2), (2, 0)):
            ua, ub = uv[tri[a]][0] - at, uv[tri[b]][0] - at
            if (ua <= 0) != (ub <= 0):
                hit.append(p[tri[a]] + (p[tri[b]] - p[tri[a]]) * (ua / (ua - ub)))
            elif abs(ua) < 1e-4 and abs(ub) < 1e-4:
                hit = [p[tri[a]], p[tri[b]]]
                break
        if len(hit) == 2 and np.linalg.norm(hit[0] - hit[1]) > 0.2:
            out.append(hit)
    return out


def width(p, uv, t):  # metres for u 0..1, by area
    e1, e2 = p[t[:, 1]] - p[t[:, 0]], p[t[:, 2]] - p[t[:, 0]]
    a, b = uv[t[:, 1]] - uv[t[:, 0]], uv[t[:, 2]] - uv[t[:, 0]]
    det = a[:, 0] * b[:, 1] - a[:, 1] * b[:, 0]
    ok = np.abs(det) > 1e-6
    du = (e1 * b[:, 1:2] - e2 * a[:, 1:2])[ok] / det[ok][:, None]
    area = np.linalg.norm(np.cross(e1, e2), axis=1)[ok]
    return float(np.average(np.linalg.norm(du, axis=1), weights=area)) if ok.any() else 0.0


def true_road(p, uv, t):  # the triangles where the texture is laid square across a road 8 m wide (not the joins' wedges)
    keep = []
    for tri in t:
        w = width(p, uv, tri[None])
        e1, e2, a, b = p[tri[1]] - p[tri[0]], p[tri[2]] - p[tri[0]], uv[tri[1]] - uv[tri[0]], uv[tri[2]] - uv[tri[0]]
        det = a[0] * b[1] - a[1] * b[0]
        if abs(det) < 1e-6:
            continue
        du, dv = (e1 * b[1] - e2 * a[1]) / det, (e2 * a[0] - e1 * b[0]) / det
        skew = abs(du @ dv) / max(np.linalg.norm(du) * np.linalg.norm(dv), 1e-9)
        if 7.2 < w < 8.9 and skew < 0.35:
            keep.append(tri)
    return np.array(keep, int).reshape(-1, 3)


def smooth(line, n=4):
    for _ in range(n):
        line = np.r_[line[:1], line[:-2] * 0.25 + line[1:-1] * 0.5 + line[2:] * 0.25, line[-1:]]
    return line


def bridged(lines, reach=45.0):  # lines whose ends look at each other made one, the gap a curve
    lines = [even(x) for x in lines if np.linalg.norm(np.diff(x, axis=0), axis=1).sum() > 6]
    while True:
        best = None
        for i in range(len(lines)):
            for j in range(i + 1, len(lines)):
                for a in (lines[i], lines[i][::-1]):
                    for b in (lines[j], lines[j][::-1]):
                        g = b[0] - a[-1]
                        d = np.linalg.norm(g)
                        ta, tb = a[-1] - a[-3], b[2] - b[0]
                        ta, tb = ta / np.linalg.norm(ta), tb / np.linalg.norm(tb)
                        if d < reach and ta @ tb > 0.5 and (d < 1 or (ta @ g > 0.85 * d and tb @ g > 0.85 * d)) and (best is None or d < best[0]):
                            best = (d, i, j, a, b, ta, tb)
        if best is None:
            return lines
        d, i, j, a, b, ta, tb = best
        t = np.linspace(0, 1, max(3, int(d / 2)))[1:-1, None]
        mid = (2 * t**3 - 3 * t**2 + 1) * a[-1] + (t**3 - 2 * t**2 + t) * ta * d + (3 * t**2 - 2 * t**3) * b[0] + (t**3 - t**2) * tb * d
        lines = [x for k, x in enumerate(lines) if k not in (i, j)] + [even(np.r_[a, mid, b])]


def chain(segs, gap=1.0):  # segments -> polylines, their ends within `gap`
    left, lines = [np.array(s)[:, :2] for s in segs], []
    while left:
        line = list(left.pop())
        grew = True
        while grew:
            grew = False
            for i, s in enumerate(left):
                for end in (0, -1):
                    for k in (0, 1):
                        if np.linalg.norm(line[end] - s[k]) < gap:
                            (line.insert(0, s[1 - k]) if end == 0 else line.append(s[1 - k]))
                            left.pop(i)
                            grew = True
                            break
                    if grew:
                        break
                if grew:
                    break
        lines.append(np.array(line))
    return lines


def even(line, step=2.0):
    d = np.r_[0, np.cumsum(np.linalg.norm(np.diff(line, axis=0), axis=1))]
    at = np.linspace(0, d[-1], max(2, int(round(d[-1] / step)) + 1))
    return np.stack([np.interp(at, d, line[:, k]) for k in (0, 1)], 1)


def lead_on(line, tips, main, way):  # the line's end (its last point, outwards) led into the main road
    p = line[-1]
    d = p - line[max(0, len(line) - 6)]
    d = d / np.linalg.norm(d)
    rel = tips - p
    near = np.linalg.norm(rel, axis=1) < 70
    score = np.where(near & (rel @ d > 0), rel @ d - 0.5 * np.abs(rel @ np.array([-d[1], d[0]])), -1e9)
    if score.max() < 2:
        return line
    tip = tips[score.argmax()]
    k = np.linalg.norm(main - tip, axis=1).argmin()
    if np.linalg.norm(main[k] - tip) > 14:
        return line
    m = way[k] if way[k] @ d > 0 else -way[k]
    q, size = main[k], np.linalg.norm(main[k] - p)
    t = np.linspace(0, 1, max(8, int(size)))[1:, None]
    curve = (2 * t**3 - 3 * t**2 + 1) * p + (t**3 - 2 * t**2 + t) * d * size + (3 * t**2 - 2 * t**3) * q + (t**3 - t**2) * m * size
    return np.r_[line, curve, q + m * np.arange(2, 14, 2)[:, None]]


def lines_of(route):
    road, main, way, joins = [], [], [], []
    for h, k, n, p, uv, t in pieces(route):
        if n.startswith('T_ROAD'):
            for a, b in across(p, uv, t, 0.004):
                d = (b - a)[:2]
                main += [a[:2], b[:2], (a + b)[:2] / 2]
                way += [d / max(np.linalg.norm(d), 1e-9)] * 3
        else:
            (road if n == 'ST_ROAD' else joins).append((h, k, p, uv, t, width(p, uv, t)))
    main, way = np.array(main), np.array(way)
    segs = [s for _, _, p, uv, t, w in road if w > 6 for s in across(p, uv, true_road(p, uv, t), 0.5)]
    tips = np.concatenate([p[:, :2] for _, _, p, _, _, _ in road])
    lines = []
    for line in sorted(bridged(chain(segs)), key=len, reverse=True):
        if len(line) < 10 or (lines and np.mean(np.min([np.linalg.norm(line[:, None] - l[None], axis=2).min(1) for l in lines], axis=0) < 4) > 0.5):
            continue  # (a scrap, or the same road again)
        line = smooth(line)
        line = lead_on(line, tips, main, way)
        line = lead_on(line[::-1], tips, main, way)
        lines.append(smooth(even(line), 2))
        g = np.gradient(lines[-1], axis=0)  # (the next, shorter ones may lead into this one: two side roads that meet)
        main, way = np.r_[main, lines[-1]], np.r_[way, g / np.linalg.norm(g, axis=1, keepdims=True)]
    used = []
    for h, k, p, uv, t, w in road + joins:
        c = p[t].mean(1)[:, :2]
        dist = np.min([np.linalg.norm(c[:, None] - l[None], axis=2).min(1) for l in lines], axis=0)
        if dist.min() < 4.0:
            used.append((h, k))
    return lines, used


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--map', nargs=4)
    a = ap.parse_args()
    lines, used = lines_of(14)
    for l in lines:
        print(f'{len(l)} points, {np.linalg.norm(np.diff(l, axis=0), axis=1).sum():.0f} m, from {l[0].round()} to {l[-1].round()}')
    print(len(used), 'pieces')
    with open(OUT, 'wb') as f:
        f.write(b'NFSROAD1' + struct.pack('<I', len(lines)))
        for l in lines:
            f.write(struct.pack('<I', len(l)) + l.astype('<f4').tobytes())
        f.write(struct.pack('<I', len(used)) + b''.join(struct.pack('<II', *u) for u in used))
    if a.map:
        from PIL import Image, ImageDraw
        c, R, W = np.array([float(a.map[1]), float(a.map[2])]), float(a.map[3]), 1200
        im = Image.new('RGB', (W, W), (228, 232, 240))
        d = ImageDraw.Draw(im)
        px = lambda q: tuple(((np.array(q[:2]) - c) / R * [1, -1] * W / 2 + W / 2).tolist())  # noqa: E731
        us = set(used)
        for h, k, n, p, uv, t in pieces(14):
            col = (90, 110, 170) if n.startswith('T_ROAD') else (235, 130, 70) if n == 'ST_ROAD' else (240, 215, 60)
            if not n.startswith('T_ROAD') and (h, k) not in us:
                col = tuple((x + 255) // 2 for x in col)
            for tri in t:
                d.polygon([px(p[i]) for i in tri], fill=col, outline=tuple(int(x * .8) for x in col))
        for l in lines:
            for off in (-2.64, -1.04, 1.04, 2.64):
                g = np.gradient(l, axis=0)
                g /= np.linalg.norm(g, axis=1, keepdims=True)
                d.line([px(q) for q in l + off * np.stack([-g[:, 1], g[:, 0]], 1)], fill=(20, 20, 30), width=2)
        im.save(a.map[0])


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""The track select's 3D maps as roads in the world (M-WC, the lead 2026-12-11: "remake the minimap using the trackselect
3d map because that one has all the roads including the complex city routes near the stadium").

FRONTEND/FRONTB.BUN holds one solid per route, TRACK<n>_MINI (TRACK_BUILDER.md section 3): the roads as a ribbon with low
side walls, ~252 world units a model unit, no turn. roads(n) gives the ribbon's top faces (the triangles facing up) in
world units: the model fitted to route n's own racing routes (scale and shift, a closest-point fit over the route points
that lie on it; the model also has roads no route drives). Game data: nothing written to git.

    track_mini3d.py <route> [out.png]     the fit's numbers, and a picture of the roads over the route's points
"""
import math
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import nfs_models as nm  # noqa: E402
import stitch_routes as sr  # noqa: E402
import stitch_track as st  # noqa: E402
import track_maps as tm  # noqa: E402

_CACHE = {}


def model(route):
    d = open(os.path.join(tm.DISC, 'FRONTEND', 'FRONTB.BUN'), 'rb').read()
    for s in nm.solids(d):
        try:
            m = nm.decode_solid(d, s)
        except Exception:  # (a solid the reader does not take: not a map)
            continue
        if m['name'] == f'TRACK{route}_MINI':
            return m
    raise SystemExit(f'[mini3d] no TRACK{route}_MINI in FRONTB.BUN')


def tops(m):
    """the ribbon's top faces: triangles facing up (not the side walls), as model x, y"""
    out = []
    for s in m['strips']:
        for a, b, c in s['tris']:
            p, q, r = s['pos'][a], s['pos'][b], s['pos'][c]
            ux, uy, uz = q[0] - p[0], q[1] - p[1], q[2] - p[2]
            vx, vy, vz = r[0] - p[0], r[1] - p[1], r[2] - p[2]
            nx, ny, nz = uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx
            L = math.sqrt(nx * nx + ny * ny + nz * nz)
            if L > 1e-9 and abs(nz) / L > 0.7:
                out.append((p[:2], q[:2], r[:2]))
    return out


def fit(route, tris):
    """model -> world: x * s + tx, y * s + ty (no turn), from the route's racing points nearest the ribbon"""
    routes, _ = sr.read(tm.unpacked(route), st.top)
    W = [r.pos(i) for r in routes.values() if r.type == 0 for i in range(len(r.pts))]
    C = [((a[0] + b[0] + c[0]) / 3, (a[1] + b[1] + c[1]) / 3) for a, b, c in tris]
    s = 252.0
    tx = (min(p[0] for p in W) + max(p[0] for p in W)) / 2 - s * (min(p[0] for p in C) + max(p[0] for p in C)) / 2
    ty = (min(p[1] for p in W) + max(p[1] for p in W)) / 2 - s * (min(p[1] for p in C) + max(p[1] for p in C)) / 2
    err = 0.0
    for rnd in range(40):
        reach = 80.0 if rnd < 10 else 40.0 if rnd < 25 else 20.0
        grid = {}
        for k, c in enumerate(C):
            w = (c[0] * s + tx, c[1] * s + ty)
            grid.setdefault((int(w[0] // 64), int(w[1] // 64)), []).append((w, k))
        pairs = []
        for p in W:
            best = None
            for i in (-1, 0, 1):
                for j in (-1, 0, 1):
                    for w, k in grid.get((int(p[0] // 64) + i, int(p[1] // 64) + j), ()):
                        dd = math.dist(p, w)
                        if dd < reach and (best is None or dd < best[0]):
                            best = (dd, k)
            if best:
                pairs.append((p, C[best[1]], best[0]))
        if len(pairs) < 20:
            raise SystemExit('[mini3d] the fit found no pairs: stop')
        # least squares for s, tx, ty: world = s * model + t
        n = len(pairs)
        mx = sum(c[0] for _, c, _ in pairs) / n
        my = sum(c[1] for _, c, _ in pairs) / n
        wx = sum(p[0] for p, _, _ in pairs) / n
        wy = sum(p[1] for p, _, _ in pairs) / n
        num = sum((c[0] - mx) * (p[0] - wx) + (c[1] - my) * (p[1] - wy) for p, c, _ in pairs)
        den = sum((c[0] - mx) ** 2 + (c[1] - my) ** 2 for _, c, _ in pairs)
        s = num / den
        tx, ty = wx - s * mx, wy - s * my
        err = sum(d for _, _, d in pairs) / n
    return s, tx, ty, err, len(pairs), len(W)


def roads(route):
    """the map model's road triangles in world units: [((x, y), (x, y), (x, y)), ...], and the fit (s, tx, ty, mean error)"""
    if route not in _CACHE:
        tris = tops(model(route))
        s, tx, ty, err, n, total = fit(route, tris)
        print(f'[mini3d] TRACK{route}_MINI: {len(tris)} road triangles; world = model x {s:.2f} + ({tx:.1f}, {ty:.1f}); '
              f'{n} of {total} racing points on it, {err:.1f} units off on average', flush=True)
        _CACHE[route] = ([tuple((p[0] * s + tx, p[1] * s + ty) for p in t) for t in tris], (s, tx, ty, err))
    return _CACHE[route]


if __name__ == '__main__':
    n = int(sys.argv[1])
    tris, _f = roads(n)
    if len(sys.argv) > 2:
        from PIL import Image, ImageDraw
        routes, _ = sr.read(tm.unpacked(n), st.top)
        xs = [p[0] for t in tris for p in t]
        ys = [p[1] for t in tris for p in t]
        k = 1600 / max(max(xs) - min(xs), max(ys) - min(ys))
        im = Image.new('RGB', (1640, 1640), 'black')
        dr = ImageDraw.Draw(im)
        px = lambda p: (20 + (p[0] - min(xs)) * k, 1620 - (p[1] - min(ys)) * k)
        for t in tris:
            dr.polygon([px(p) for p in t], fill=(255, 160, 0))
        for r in routes.values():
            for i in range(len(r.pts)):
                x, y = px(r.pos(i))
                dr.point((x, y), fill=(0, 255, 255) if r.type == 0 else (90, 90, 255))
        im.save(sys.argv[2])

#!/usr/bin/env python3
"""The track select's spinning 3D map of a new (stitched) track: track_editor/stitched/TRACK<n>_MINI.bin.

EA's maps are FRONTB.BUN's solids TRACK<route>_MINI: the roads as a ribbon ~24 world units wide with walls down to
z = 0, at 1 model unit = 252 world units (x, y and z alike), the lowest road at z = 0.4, and centred on the MEAN of
their vertices (2026-12-13, the lead: "the maps we implemented are rotating around a different center as with the game":
the mean of every EA model's vertices is within 0.05 of 0, 0 - 13's and 61's 0.5 / 0.2 - while the middle of its bounds
is up to 1.2 off: Rocky Canyons' -0.12, +0.62; the track select spins the model about its origin; ours were centred on
their bounds - recentre() below); top faces white (colour 0xFFFF), walls 0x9084 at the foot to 0xB9CE at the top; one texture, laid flat
over the place (u, v linear in x, y: fitted here from the base's model). A new track's map is its own lap in that
form: the lap's path (the stitched file's chunk 0x34147) with the heights of its racing routes' points, drawn by
the port in place of its base's model (native/new_tracks.cpp mini_mesh).

    python3 scripts/track_mini_model.py 73 33 [picture.png]     (the track, its base route: the automatic splice)
    python3 scripts/track_mini_model.py --edit 73               (from the model editor's layers, track_map_ui.py /models)
    python3 scripts/track_mini_model.py --recentre 67 68 70 73  (maps already written: centred as EA's; both builds do it)
"""
import json
import math
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import stitch_routes as sr
import stitch_track as st
import track_maps as tm
import track_mini3d as t3

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
UNIT = 252.0      # world units per model unit
FOOT = 0.4        # the lowest road's model height
HALF = 12.0       # half the ribbon's width, world units
STEP = 20.0       # a cross section every so many world units
SMALL = 7.0       # a lap narrower than this (model units, its longer side) is drawn larger, up to it


def lsq3(rows, ys):
    A = [[sum(r[i] * r[j] for r in rows) for j in range(3)] + [sum(r[i] * y for r, y in zip(rows, ys))] for i in range(3)]
    for i in range(3):
        p = max(range(i, 3), key=lambda r: abs(A[r][i]))
        A[i], A[p] = A[p], A[i]
        for r in range(3):
            if r != i:
                f = A[r][i] / A[i][i]
                A[r] = [a - f * c for a, c in zip(A[r], A[i])]
    return [A[i][3] / A[i][i] for i in range(3)]


def lap_of(num):
    d = open(os.path.join(ROOT, 'track_editor', 'stitched', f'TRACKB{num}.BUN'), 'rb').read()
    path = None
    for cid, o, s in st.top(d):
        if cid == 0x80034147:
            p = o
            while p < o + s:
                c, n = struct.unpack_from('<Ii', d, p)
                if c == 0x34149:
                    path = [struct.unpack_from('<ff', d, p + 8 + k * 20) for k in range(n // 20)]
                p += 8 + n
    if not path:
        raise SystemExit(f'[mini] TRACKB{num}.BUN has no path')
    routes, _ = sr.read(d, st.top)
    pts = [struct.unpack_from('<fff', r.pts[i], 0) for r in routes.values() if r.type == 0 for i in range(len(r.pts))]
    grid = {}
    for q in pts:
        grid.setdefault((int(q[0] // 64), int(q[1] // 64)), []).append(q)

    def z_at(x, y):
        best = None
        for i in (-1, 0, 1):
            for j in (-1, 0, 1):
                for q in grid.get((int(x // 64) + i, int(y // 64) + j), ()):
                    dd = (q[0] - x) ** 2 + (q[1] - y) ** 2
                    if best is None or dd < best[0]:
                        best = (dd, q[2])
        return best[1] if best else None

    if math.dist(path[0], path[-1]) < 1.0:
        path = path[:-1]
    # every STEP units round the closed lap
    out, n = [], len(path)
    lens = [math.dist(path[k], path[(k + 1) % n]) for k in range(n)]
    total = sum(lens)
    count = max(16, int(total / STEP))
    k, acc = 0, 0.0
    for i in range(count):
        want = total * i / count
        while acc + lens[k] < want:
            acc += lens[k]
            k += 1
        f = (want - acc) / lens[k] if lens[k] else 0.0
        a, b = path[k], path[(k + 1) % n]
        out.append((a[0] + (b[0] - a[0]) * f, a[1] + (b[1] - a[1]) * f))
    zs = [z_at(x, y) for x, y in out]
    known = [z for z in zs if z is not None]
    if not known:
        raise SystemExit('[mini] no racing route point near the lap')
    for i in range(len(zs)):  # (a gap: the last height before it)
        if zs[i] is None:
            zs[i] = next(zs[(i - j) % len(zs)] for j in range(1, len(zs)) if zs[(i - j) % len(zs)] is not None)
    m = len(zs)
    zs = [sum(zs[(i + j) % m] for j in range(-3, 4)) / 7 for i in range(m)]
    # the roads of the track: its racing routes with a point within 12 units of the lap or inside its loop (the lap and
    # its shortcuts; a file that keeps its base's other routes, as 67's, has them left out)
    def in_loop(x, y):
        c = False
        for k in range(len(out)):
            (ax, ay), (bx, by) = out[k], out[(k + 1) % len(out)]
            if (ay > y) != (by > y) and x < ax + (y - ay) * (bx - ax) / (by - ay):
                c = not c
        return c
    lg = {}
    for q in out:
        lg.setdefault((int(q[0] // 64), int(q[1] // 64)), []).append(q)

    def on_lap(x, y):
        return any(math.dist((x, y), q) < 12.0 for i in (-1, 0, 1) for j in (-1, 0, 1) for q in lg.get((int(x // 64) + i, int(y // 64) + j), ()))
    roads = []
    for r in routes.values():
        if r.type != 0:
            continue
        rp = [struct.unpack_from('<fff', r.pts[i], 0) for i in range(len(r.pts))]
        if any(on_lap(q[0], q[1]) or in_loop(q[0], q[1]) for q in rp):
            roads += rp
    return [(x, y, z) for (x, y), z in zip(out, zs)], total, roads


def donor(route):
    """a stock map model in world units: [(triangle of (x, y, z, u, v, colour, normal)), ...] and whether each is a top face"""
    try:
        m = t3.model(route)
    except SystemExit:
        return None
    s, tx, ty, err, _n, _t = t3.fit(route, t3.tops(m))
    routes, _ = sr.read(tm.unpacked(route), st.top)
    low = min(struct.unpack_from('<f', r.pts[i], 8)[0] for r in routes.values() if r.type == 0 for i in range(len(r.pts)))
    tris = []
    for sp in m['strips']:
        vs = []
        for p, uv, c, nr in zip(sp['pos'], sp['uv'], sp['col'], sp['nrm']):
            col = ((c & 31) * 8, ((c >> 5) & 31) * 8, ((c >> 10) & 31) * 8, 0x80 if c & 0x8000 else 0)
            # (the model's z: 0 at the walls' feet, FOOT at the lowest road, world heights / UNIT above it)
            vs.append((p[0] * s + tx, p[1] * s + ty, p[2], uv[0], uv[1], col, tuple(nr), low))
        for a, b, c in sp['tris']:
            tris.append((vs[a], vs[b], vs[c]))
    return tris, (s, tx, ty, err), m


def build(num, base, picture=None):
    lap, total, roads = lap_of(num)
    x0, x1 = min(p[0] for p in lap), max(p[0] for p in lap)
    y0, y1 = min(p[1] for p in lap), max(p[1] for p in lap)
    zlow = min(p[2] for p in lap)
    cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
    size = max(x1 - x0, y1 - y0) / UNIT
    grow = max(1.0, min(2.0, SMALL / size))
    n = len(lap)
    verts, idx = [], []

    # ---- EA's own models of the place, where the track runs on their roads (the lead 2026-12-12: "use the older tracks
    # as reference ... splice in and join from different ones, overlaying"): the base's first, then the location's other
    # routes' for the roads the base's does not have. A triangle is taken when its highest corner is within REACH of a
    # road point of the track (and LEVEL of its height: not the road passing over or under)
    REACH, LEVEL = 26.0, 14.0
    rg = {}
    for k, q in enumerate(roads + lap):
        rg.setdefault((int(q[0] // 64), int(q[1] // 64)), []).append(k)
    allp = roads + lap
    covered = [False] * len(allp)

    def near(x, y, z, reach):
        out = []
        for i in (-1, 0, 1):
            for j in (-1, 0, 1):
                for k in rg.get((int(x // 64) + i, int(y // 64) + j), ()):
                    q = allp[k]
                    if math.dist((x, y), q[:2]) < reach and (z is None or abs(q[2] - z) < LEVEL):
                        out.append(k)
        return out

    fit0 = None
    taken = {}
    loc = base // 10 * 10
    for route in [base] + [r for r in (loc + 1, loc + 2, loc + 3) if r != base]:
        got = donor(route)
        if not got:
            continue
        tris, fit, model = got
        if route == base:
            fit0, model0 = fit, model
        was = covered[:]
        count = 0
        for t in tris:
            top = max(t, key=lambda v: v[2])
            wz = (top[2] - FOOT) * UNIT + top[7]
            if top[2] < 0.01:
                continue
            ks = near(top[0], top[1], wz, REACH)
            if not ks or all(was[k] for k in ks):  # (off the track, or a road an earlier model gave)
                continue
            for k in near(top[0], top[1], wz, REACH + 14.0):
                covered[k] = True
            base_i = len(verts)
            for v in t:
                z = 0.0 if v[2] < 0.01 else FOOT + ((v[2] - FOOT) * UNIT + v[7] - zlow) / UNIT * grow
                verts.append(((v[0] - cx) / UNIT * grow, (v[1] - cy) / UNIT * grow, max(z, 0.0), v[3], v[4], v[5], v[6]))
            idx += [base_i, base_i + 1, base_i + 2]
            count += 1
        taken[route] = count
    ea_tris = len(idx) // 3
    s, tx, ty, err = fit0
    P = [(v[0], v[1], 1.0) for sp in model0['strips'] for v in sp['pos']]
    U = [uv for sp in model0['strips'] for uv in sp['uv']]
    cu, cv = lsq3(P, [u[0] for u in U]), lsq3(P, [u[1] for u in U])

    def vert(w, z, col, nrm):
        bx, by = (w[0] - tx) / s, (w[1] - ty) / s  # (in the base's model: where its texture lies)
        L = math.sqrt(sum(c * c for c in nrm)) or 1.0
        verts.append(((w[0] - cx) / UNIT * grow, (w[1] - cy) / UNIT * grow, z,
                      cu[0] * bx + cu[1] * by + cu[2], cv[0] * bx + cv[1] * by + cv[2], col,
                      tuple(int(round(c / L * 126)) for c in nrm)))

    # ---- the lap where no model has its road (the joins the track's builder made): a ribbon of our own, a section into
    # the models' roads at each end
    WHITE, TOP, LOW = (248, 248, 248, 0x80), (112, 112, 112, 0x80), (32, 32, 32, 0x80)
    bare = [not covered[len(roads) + i] for i in range(n)]
    need = [bare[i] or bare[(i - 1) % n] or bare[(i + 1) % n] for i in range(n)]
    at = {}
    for i in range(n):
        if not need[i]:
            continue
        a, b, c = lap[(i - 1) % n], lap[i], lap[(i + 1) % n]
        dx, dy = c[0] - a[0], c[1] - a[1]
        L = math.hypot(dx, dy) or 1.0
        lx, ly = -dy / L, dx / L
        z = FOOT + (b[2] - zlow) / UNIT * grow
        left, right = (b[0] + lx * HALF, b[1] + ly * HALF), (b[0] - lx * HALF, b[1] - ly * HALF)
        at[i] = len(verts)
        vert(left, z, WHITE, (lx * 0.7, ly * 0.7, 0.72))     # 0 top, left edge
        vert(right, z, WHITE, (-lx * 0.7, -ly * 0.7, 0.72))  # 1 top, right edge
        vert(left, z, TOP, (lx, ly, 0.9))                    # 2 left wall, top
        vert(left, 0.0, LOW, (lx, ly, 0.0))                  # 3 left wall, foot
        vert(right, z, TOP, (-lx, -ly, 0.9))                 # 4 right wall, top
        vert(right, 0.0, LOW, (-lx, -ly, 0.0))               # 5 right wall, foot
    for i in range(n):
        if i not in at or (i + 1) % n not in at:
            continue
        p, q = at[i], at[(i + 1) % n]
        idx += [p, p + 1, q, p + 1, q + 1, q]                   # top (up)
        idx += [p + 2, q + 2, p + 3, p + 3, q + 2, q + 3]       # left wall (out to the left)
        idx += [p + 4, p + 5, q + 4, p + 5, q + 5, q + 4]       # right wall (out to the right)
    if len(verts) > 65535:
        raise SystemExit(f'[mini] {len(verts)} vertices: more than the 16-bit indices reach')
    out = os.path.join(ROOT, 'track_editor', 'stitched', f'TRACK{num}_MINI.bin')
    with open(out, 'wb') as f:
        f.write(b'NFSMINI1' + struct.pack('<II', len(verts), len(idx)))
        for x, y, z, u, v, col, nr in verts:
            f.write(struct.pack('<5f4B3bx', x, y, z, u, v, *col, *nr))
        f.write(struct.pack(f'<{len(idx)}H', *idx))
    recentre(out)
    print(f'[mini] TRACK{num}_MINI.bin: {ea_tris} triangles of EA\'s models (' + ', '.join(f'route {r}: {c}' for r, c in taken.items()) +
          f'), {len(idx) // 3 - ea_tris} of our own on {sum(bare)} of the lap\'s {n} sections ({total:.0f} units); {len(verts)} vertices; '
          f'{(x1 - x0) / UNIT:.2f} x {(y1 - y0) / UNIT:.2f} model units drawn x {grow:.2f}; texture as route {base}\'s (fit {err:.1f} units off)', flush=True)
    if picture:
        from PIL import Image, ImageDraw
        im = Image.new('RGB', (1200, 1200), 'black')
        dr = ImageDraw.Draw(im)
        k = 1100 / max(max(v[0] for v in verts) - min(v[0] for v in verts), max(v[1] for v in verts) - min(v[1] for v in verts))
        for t in range(0, len(idx), 3):
            dr.polygon([(600 + verts[i][0] * k, 600 - verts[i][1] * k) for i in idx[t:t + 3]],
                       outline=(255, 160, 0) if t >= ea_tris * 3 else (200, 200, 200) if verts[idx[t]][5][0] > 200 else (70, 90, 130))
        im.save(picture)


def recentre(path):
    """the written map moved so that the mean of its vertices is at x, y = 0 (EA's models: the track select spins the model
    about its origin); returns the shift, model units"""
    d = bytearray(open(path, 'rb').read())
    nv, = struct.unpack_from('<I', d, 8)
    xs = [struct.unpack_from('<ff', d, 16 + 28 * k) for k in range(nv)]
    mx, my = sum(p[0] for p in xs) / nv, sum(p[1] for p in xs) / nv
    for k, (x, y) in enumerate(xs):
        struct.pack_into('<ff', d, 16 + 28 * k, x - mx, y - my)
    open(path, 'wb').write(bytes(d))
    print(f'[mini] {os.path.basename(path)}: centred on its vertices\' mean (moved {-mx:+.3f}, {-my:+.3f} model units)', flush=True)
    return mx, my


# ---- the model editor (scripts/track_map_ui.py /models; the lead 2026-12-12: "let me do it in the webui, implement a track
# model viewer ... where i can cut, overlay etc"). A track's map is then what the lead put together:
# track_editor/mini<n>.json = {"layers": [{"source": "ea:33" | "ribbon:73", "visible", "dx", "dy", "dz", "rot",
# "deleted": [triangle numbers], "added": [the layer's own triangles, numbered after the source's]}]}; build_edit writes
# it as TRACK<n>_MINI.bin.
# A source is triangles in WORLD units, 3 vertices each of 12 numbers: x, y, z, foot (1: a wall's foot, drawn at the
# floor), u, v, r, g, b, nx, ny, nz.
TRACKS = {67: ('Palm City Street', 62), 68: ('Parkland Curve', 11), 70: ('Canyon Circuit', 23), 73: ('Wine Country', 33)}
MAPS = os.path.join(ROOT, 'track_editor', 'maps')
_SRC = {}


def ea_routes():
    f = os.path.join(MAPS, 'mini_list.json')
    if os.path.exists(f):
        return json.load(open(f))
    import nfs_models as nm
    d = open(os.path.join(tm.DISC, 'FRONTEND', 'FRONTB.BUN'), 'rb').read()
    out = []
    for sd in nm.solids(d):
        try:
            name = nm.decode_solid(d, sd)['name']
        except Exception:
            continue
        if name.startswith('TRACK') and name.endswith('_MINI') and name[5:-5].isdigit():
            out.append(int(name[5:-5]))
    out.sort()
    json.dump(out, open(f, 'w'))
    return out


def ribbon(num):
    """the whole lap of a track as our own ribbon (top, two walls), the texture where its base's lies"""
    base = TRACKS[num][1]
    lap = lap_of(num)[0]
    bm = t3.model(base)
    s, tx, ty, _e, _n, _t = t3.fit(base, t3.tops(bm))
    P = [(v[0], v[1], 1.0) for sp in bm['strips'] for v in sp['pos']]
    U = [uv for sp in bm['strips'] for uv in sp['uv']]
    cu, cv = lsq3(P, [u[0] for u in U]), lsq3(P, [u[1] for u in U])
    n = len(lap)
    rows = []
    for i in range(n):
        a, b, c = lap[(i - 1) % n], lap[i], lap[(i + 1) % n]
        dx, dy = c[0] - a[0], c[1] - a[1]
        L = math.hypot(dx, dy) or 1.0
        lx, ly = -dy / L, dx / L

        def vert(side, foot, col, nz):
            wx, wy = b[0] + side * lx * HALF, b[1] + side * ly * HALF
            bx, by = (wx - tx) / s, (wy - ty) / s
            nr = (side * lx, side * ly, nz)
            k = math.sqrt(sum(q * q for q in nr))
            return [wx, wy, b[2], foot, cu[0] * bx + cu[1] * by + cu[2], cv[0] * bx + cv[1] * by + cv[2], *col,
                    *(int(round(q / k * 126)) for q in nr)]
        rows.append((vert(1, 0, (248, 248, 248), 1.0), vert(-1, 0, (248, 248, 248), 1.0), vert(1, 0, (112, 112, 112), 0.9),
                     vert(1, 1, (32, 32, 32), 0.0), vert(-1, 0, (112, 112, 112), 0.9), vert(-1, 1, (32, 32, 32), 0.0)))
    tris = []
    for i in range(n):
        p, q = rows[i], rows[(i + 1) % n]
        tris += [(p[0], p[1], q[0]), (p[1], q[1], q[0]), (p[2], q[2], p[3]), (p[3], q[2], q[3]), (p[4], p[5], q[4]), (p[5], q[5], q[4])]
    return tris


def source(src):
    """a source's triangles (see above), cached in track_editor/maps/mini_<source>.json"""
    if src in _SRC:
        return _SRC[src]
    kind, n = src.split(':')
    n = int(n)
    f = os.path.join(MAPS, f'mini_{kind}_{n}.json')
    if kind == 'ea' and os.path.exists(f):
        tris = json.load(open(f))
    elif kind == 'ea':
        got = donor(n)
        if not got:
            raise ValueError(f'no model of route {n}')
        tris = [[[v[0], v[1], 0.0 if v[2] < 0.01 else (v[2] - FOOT) * UNIT + v[7], 1 if v[2] < 0.01 else 0, v[3], v[4], *v[5][:3], *v[6]]
                 for v in t] for t in got[0]]
        json.dump(tris, open(f, 'w'))
    elif kind == 'ribbon':
        tris = ribbon(n)
    else:
        raise ValueError(src)
    _SRC[src] = tris
    return tris


def pivot(tris):
    vs = [v for t in tris for v in t if not v[3]]
    return sum(v[0] for v in vs) / len(vs), sum(v[1] for v in vs) / len(vs)


def edit_file(num):
    return os.path.join(ROOT, 'track_editor', f'mini{num}.json')


def build_edit(num):
    """TRACK<n>_MINI.bin from the lead's layers (track_editor/mini<n>.json); returns the line it prints"""
    edit = json.load(open(edit_file(num)))
    out = []
    for layer in edit.get('layers', []):
        if not layer.get('visible', True):
            continue
        tris = source(layer['source'])
        px, py = pivot(tris)
        tris = tris + layer.get('added', [])  # (the layer's own: cut pieces, filled and adjusted triangles)
        a = math.radians(layer.get('rot', 0.0))
        ca, sa = math.cos(a), math.sin(a)
        gone = set(layer.get('deleted', []))
        for k, t in enumerate(tris):
            if k in gone:
                continue
            tv = []
            for v in t:
                x, y = v[0] - px, v[1] - py
                tv.append((px + x * ca - y * sa + layer.get('dx', 0.0), py + x * sa + y * ca + layer.get('dy', 0.0), v[2] + layer.get('dz', 0.0), v[3],
                           v[4], v[5], (int(round(v[6])), int(round(v[7])), int(round(v[8])), 0x80),
                           (int(round(v[9] * ca - v[10] * sa)), int(round(v[9] * sa + v[10] * ca)), int(round(v[11])))))
            out.append(tv)
    road = [v for t in out for v in t if v[3] < 1]
    if not road:
        raise ValueError('nothing left to build')
    if len(out) * 3 > 65535:
        raise ValueError(f'{len(out)} triangles: more than 21845')
    x0, x1 = min(v[0] for v in road), max(v[0] for v in road)
    y0, y1 = min(v[1] for v in road), max(v[1] for v in road)
    zlow = min(v[2] for v in road)
    cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
    grow = max(1.0, min(2.0, SMALL / (max(x1 - x0, y1 - y0) / UNIT)))
    path = os.path.join(ROOT, 'track_editor', 'stitched', f'TRACK{num}_MINI.bin')
    with open(path, 'wb') as f:
        f.write(b'NFSMINI1' + struct.pack('<II', len(out) * 3, len(out) * 3))
        for t in out:
            for v in t:
                # (foot: 0 at its height, 1 at the floor, between - a cut through a wall - that far down)
                z = (1.0 - v[3]) * (FOOT + (v[2] - zlow) / UNIT * grow)
                f.write(struct.pack('<5f4B3bx', (v[0] - cx) / UNIT * grow, (v[1] - cy) / UNIT * grow, z, v[4], v[5], *v[6],
                                    *(max(-127, min(127, q)) for q in v[7])))
        f.write(struct.pack(f'<{len(out) * 3}H', *range(len(out) * 3)))
    recentre(path)
    line = (f'[mini] TRACK{num}_MINI.bin from the editor\'s layers: {len(out)} triangles, {(x1 - x0) / UNIT:.2f} x {(y1 - y0) / UNIT:.2f} '
            f'model units drawn x {grow:.2f} (the game shows it at its next start)')
    print(line, flush=True)
    return line


def repair(num, path=None, out=None):
    """(the lead 2026-12-12: "made my hand edits, could you smoothen them up? fill holes where the intersecting tracks were
    removed?") the editor's layers of a track tidied, in the edit file itself (a dated copy first, track_editor/mini_backups):
    - road (and its walls) that lies on a layer before it - the base's layer first - is cut: the same road is kept once;
    - a road edge with nothing beside it - no wall under it, no road beyond it - gets a wall down to the floor (the mouth a
      side road left, a cut end);
    - a run of such edges between two straight-on stretches of the road's edge is laid on a smooth curve between its ends
      (the kink of a junction's mouth, hand-filled slivers).
    Returns the line it prints."""
    path = path or edit_file(num)
    edit = json.load(open(path))
    layers = [l for l in edit.get('layers', []) if l.get('visible', True)]
    info = []
    for l in layers:
        src = source(l['source'])
        l.setdefault('added', [])
        a = math.radians(l.get('rot', 0.0))
        info.append((src, pivot(src), math.cos(a), math.sin(a)))

    def world(li, v):
        l, (src, (px, py), ca, sa) = layers[li], info[li]
        x, y = v[0] - px, v[1] - py
        return (px + x * ca - y * sa + l.get('dx', 0.0), py + x * sa + y * ca + l.get('dy', 0.0), v[2] + l.get('dz', 0.0))

    def local(li, w):
        l, (src, (px, py), ca, sa) = layers[li], info[li]
        x, y = w[0] - l.get('dx', 0.0) - px, w[1] - l.get('dy', 0.0) - py
        return (px + x * ca + y * sa, py - x * sa + y * ca, w[2] - l.get('dz', 0.0))

    def tri(li, k):
        n = len(info[li][0])
        return info[li][0][k] if k < n else layers[li]['added'][k - n]

    key = lambda w: (round(w[0], 1), round(w[1], 1), round(w[2], 1))

    def shift(moves, recs):
        """corners moved: {its key: the new world place}, in every triangle of recs (a source triangle moved is the layer's
        own from then: a copy, the original cut)"""
        for li, k, ws, fs in recs:
            hit = [i for i in range(3) if fs[i] < 1 and key(ws[i]) in moves]
            if not hit:
                continue
            l, n = layers[li], len(info[li][0])
            if k < n:
                l['deleted'].append(k)
                l['added'].append([list(v) for v in info[li][0][k]])
                t = l['added'][-1]
            else:
                t = l['added'][k - n]
            for i in hit:
                t[i][0], t[i][1], t[i][2] = local(li, moves[key(ws[i])])

    def gather():
        recs = []
        for li, l in enumerate(layers):
            gone = set(l['deleted'])
            for k in range(len(info[li][0]) + len(l['added'])):
                if k not in gone:
                    t = tri(li, k)
                    recs.append((li, k, [world(li, v) for v in t], [v[3] for v in t]))
        return recs

    def top_edges(recs):
        use = {}
        for r in recs:
            if all(f < 1 for f in r[3]):
                for i in range(3):
                    e = frozenset((key(r[2][i]), key(r[2][(i + 1) % 3])))
                    if len(e) == 2:
                        use.setdefault(e, []).append((r, i))
        return use

    # ---- the same road in two layers (EA's models of one place share their roads: 73's hand edit had route 31's and
    # 32's lying on route 33's nearly whole): kept once - the base's layer first, then the layers in their order
    recs = gather()
    base_src = f'ea:{TRACKS[num][1]}'
    order = sorted(range(len(layers)), key=lambda li: (layers[li]['source'] != base_src, li))
    rank = {li: n for n, li in enumerate(order)}

    def bary(r, x, y):
        (ax, ay, az), (bx, by, bz), (cx, cy, cz) = r[2]
        d = (by - cy) * (ax - cx) + (cx - bx) * (ay - cy)
        if abs(d) < 1e-9:
            return None
        u = ((by - cy) * (x - cx) + (cx - bx) * (y - cy)) / d
        v = ((cy - ay) * (x - cx) + (ax - cx) * (y - cy)) / d
        return u, v, u * az + v * bz + (1 - u - v) * cz
    tgrid, wgrid = {}, {}
    for r in recs:
        xs, ys = [w[0] for w in r[2]], [w[1] for w in r[2]]
        g = tgrid if all(f < 1 for f in r[3]) else wgrid
        for gx in range(int(min(xs) // 64), int(max(xs) // 64) + 1):
            for gy in range(int(min(ys) // 64), int(max(ys) // 64) + 1):
                g.setdefault((gx, gy), []).append(r)

    def on_road(li, x, y, z, reach=0.0):
        for gx in (-1, 0, 1):
            for gy in (-1, 0, 1):
                for r in tgrid.get((int(x // 64) + gx, int(y // 64) + gy), ()):
                    if rank[r[0]] >= rank[li]:
                        continue
                    b = bary(r, x, y)
                    if not b or abs(b[2] - z) >= 10.0:
                        continue
                    if b[0] >= 0 and b[1] >= 0 and b[0] + b[1] <= 1:
                        return True
                    for i in range(3):  # (a model's fit is some units off another's: within reach of its road counts)
                        a, c = r[2][i], r[2][(i + 1) % 3]
                        dx, dy = c[0] - a[0], c[1] - a[1]
                        L2 = dx * dx + dy * dy
                        t = max(0.0, min(1.0, ((x - a[0]) * dx + (y - a[1]) * dy) / L2)) if L2 else 0.0
                        if math.hypot(x - a[0] - dx * t, y - a[1] - dy * t) < reach:
                            return True
        return False

    lone = 0  # (the count of doubled triangles cut)
    left, cover = {}, {}  # a later layer's road pieces off the earlier layers' roads: {layer: [rec]}
    for r in recs:
        li, k, ws, fs = r
        if rank[li] == 0 or not all(f < 1 for f in fs):
            continue
        m = [sum(w[i] for w in ws) / 3 for i in range(3)]
        pts = [m] + [[m[i] + (w[i] - m[i]) * 0.6 for i in range(3)] for w in ws]
        pts += [[m[i] + ((ws[j][i] + ws[(j + 1) % 3][i]) / 2 - m[i]) * 0.8 for i in range(3)] for j in range(3)]
        cover[id(r)] = sum(1 for q in pts if on_road(li, *q)) / len(pts)  # (how much of it lies on an earlier layer's road)
        if cover[id(r)] >= 0.5:
            layers[li]['deleted'].append(k)
            lone += 1
        else:
            left.setdefault(li, []).append(r)
    stays = {}  # (their corners: a wall stays with the road it stands under)
    for li, rs in left.items():  # (scraps - under 6 triangles hanging together, partly on the earlier road - were the doubled
        # road's fringe, the two models some units apart; a patch in a hole of the earlier road lies clear of it and stays)
        group = {}
        find = lambda q: q if group[q] == q else find(group[q])
        for r in rs:
            ks = [key(w) for w in r[2]]
            for q in ks:
                group.setdefault(q, q)
            for q in ks[1:]:
                group[find(q)] = find(ks[0])
        size, on = {}, {}
        for r in rs:
            g = find(key(r[2][0]))
            size[g] = size.get(g, 0) + 1
            on[g] = on.get(g, 0.0) + cover[id(r)]
        for r in rs:
            g = find(key(r[2][0]))
            if size[g] < 6 and on[g] / size[g] > 0.15:
                layers[li]['deleted'].append(r[1])
                lone += 1
            else:
                stays.setdefault(li, set()).update(key(w) for w in r[2])
    for r in recs:
        li, k, ws, fs = r
        if rank[li] == 0 or all(f < 1 for f in fs):
            continue
        tv = [ws[i] for i in range(3) if fs[i] < 1]
        if not tv or not all(key(w) in stays.get(li, ()) for w in tv):
            layers[li]['deleted'].append(k)
            lone += 1
    recs = gather()
    use = top_edges(recs)
    # ---- where two layers meet: a later layer's corner on its open edge within 12 units of an earlier layer's corner goes
    # onto it (the models' fits are some units apart: a step, a sliver of a hole)
    joined = 0
    if len(layers) > 1:
        mine = {}
        for r in recs:
            if all(f < 1 for f in r[3]):
                for i in range(3):
                    e = (r[0], frozenset((key(r[2][i]), key(r[2][(i + 1) % 3]))))
                    mine[e] = mine.get(e, 0) + 1
        vgrid = {}
        for r in recs:
            if all(f < 1 for f in r[3]):
                for w in r[2]:
                    vgrid.setdefault((int(w[0] // 16), int(w[1] // 16)), set()).add((r[0], w))
        snap = {}
        for (li, e), n in mine.items():
            if n != 1 or rank[li] == 0:
                continue
            for q in e:
                if (li, q) in snap:
                    continue
                best = None
                for gx in (-1, 0, 1):
                    for gy in (-1, 0, 1):
                        for l2, w in vgrid.get((int(q[0] // 16) + gx, int(q[1] // 16) + gy), ()):
                            d = math.dist(q[:2], w[:2])
                            if rank[l2] < rank[li] and 0.05 < d < 12.0 and abs(w[2] - q[2]) < 10.0 and (best is None or d < best[0]):
                                best = (d, w)
                if best:
                    snap[(li, q)] = best[1]
        for li in {k[0] for k in snap}:
            shift({q: w for (l2, q), w in snap.items() if l2 == li}, [r for r in recs if r[0] == li])
        joined = len(snap)
        if joined:
            recs = gather()
            use = top_edges(recs)
    # ---- the road's edges with nothing beside them
    walled = set()
    for r in recs:
        if any(f >= 1 for f in r[3]):
            ks = [key(r[2][i]) for i in range(3) if r[3][i] < 1]
            for i in range(len(ks)):
                for j in range(i + 1, len(ks)):
                    walled.add(frozenset((ks[i], ks[j])))
    tops = [r for r in recs if all(f < 1 for f in r[3])]
    grid = {}
    for r in tops:
        xs, ys = [w[0] for w in r[2]], [w[1] for w in r[2]]
        for gx in range(int(min(xs) // 64), int(max(xs) // 64) + 1):
            for gy in range(int(min(ys) // 64), int(max(ys) // 64) + 1):
                grid.setdefault((gx, gy), []).append(r)

    def road_at(x, y, z, skip):
        for r in grid.get((int(x // 64), int(y // 64)), ()):
            if r is skip:
                continue
            (ax, ay, az), (bx, by, bz), (cx, cy, cz) = r[2]
            d = (by - cy) * (ax - cx) + (cx - bx) * (ay - cy)
            if abs(d) < 1e-9:
                continue
            u = ((by - cy) * (x - cx) + (cx - bx) * (y - cy)) / d
            v = ((cy - ay) * (x - cx) + (ax - cx) * (y - cy)) / d
            if u >= -0.02 and v >= -0.02 and u + v <= 1.02 and abs(u * az + v * bz + (1 - u - v) * cz - z) < 10.0:
                return True
        return False
    edges = {}  # the open ones: {edge: (rec, i, outward normal)}
    for e, us in use.items():
        if len(us) != 1 or e in walled:
            continue
        r, i = us[0]
        a, b, c = r[2][i], r[2][(i + 1) % 3], r[2][(i + 2) % 3]
        L = math.hypot(b[0] - a[0], b[1] - a[1])
        if L < 0.5:
            continue
        nx, ny = (b[1] - a[1]) / L, -(b[0] - a[0]) / L
        mx, my, mz = (a[0] + b[0]) / 2, (a[1] + b[1]) / 2, (a[2] + b[2]) / 2
        if nx * (c[0] - mx) + ny * (c[1] - my) > 0:
            nx, ny = -nx, -ny
        if any(road_at(mx + nx * d + tx * (b[0] - a[0]), my + ny * d + tx * (b[1] - a[1]), mz, r) for d in (2.0, 5.0) for tx in (-0.25, 0.0, 0.25)):
            continue  # (road goes on beyond it: a seam between two pieces, not an edge)
        edges[e] = (r, i, (nx, ny))
    # ---- runs of them, smoothed
    at = {}
    for e in edges:
        for k in e:
            at.setdefault(k, []).append(e)
    border = {}  # every edge of the road's surface at a vertex (walled or not)
    for e, us in use.items():
        if len(us) == 1:
            for k in e:
                border.setdefault(k, []).append(e)
    pos = {}
    for r in tops:
        for w in r[2]:
            pos[key(w)] = w
    moves, smoothed, seen = {}, 0, set()
    for start in [k for k, es in at.items() if len(es) == 1]:
        if start in seen:
            continue
        run, prev = [start], None
        while True:
            nxt = [e for e in at[run[-1]] if e != prev]
            if not nxt or len(at[run[-1]]) > 2:
                break
            prev = nxt[0]
            run.append(next(k for k in prev if k != run[-1]))
            if len(at[run[-1]]) != 2:
                break
        seen.update((run[0], run[-1]))
        if len(run) < 3:
            continue
        p0, p1 = pos[run[0]], pos[run[-1]]
        chord = math.dist(p0[:2], p1[:2])
        if chord < 1.0:
            continue
        cx, cy = (p1[0] - p0[0]) / chord, (p1[1] - p0[1]) / chord

        def tangent(k, inner, sign):
            for e in border.get(k, ()):
                o = next(q for q in e if q != k)
                if o != inner and e not in edges:
                    d = math.dist(pos[k][:2], pos[o][:2])
                    if d > 0.5:
                        return (sign * (pos[k][0] - pos[o][0]) / d, sign * (pos[k][1] - pos[o][1]) / d)
            return (cx, cy)
        t0, t1 = tangent(run[0], run[1], 1.0), tangent(run[-1], run[-2], -1.0)
        if t0[0] * cx + t0[1] * cy < 0.5 or t1[0] * cx + t1[1] * cy < 0.5:
            continue  # (the run turns a corner - a cut end with its sides: left as it is)
        lens = [math.dist(pos[run[i]][:2], pos[run[i + 1]][:2]) for i in range(len(run) - 1)]
        acc = 0.0
        for i in range(1, len(run) - 1):
            acc += lens[i - 1]
            t = acc / sum(lens)
            h00, h10, h01, h11 = 2 * t ** 3 - 3 * t ** 2 + 1, t ** 3 - 2 * t ** 2 + t, -2 * t ** 3 + 3 * t ** 2, t ** 3 - t ** 2
            moves[run[i]] = (h00 * p0[0] + h10 * t0[0] * chord + h01 * p1[0] + h11 * t1[0] * chord,
                             h00 * p0[1] + h10 * t0[1] * chord + h01 * p1[1] + h11 * t1[1] * chord, p0[2] + (p1[2] - p0[2]) * t)
            smoothed += 1
    shift(moves, recs)
    # ---- the walls
    walls = 0
    for e, (r, i, (nx, ny)) in edges.items():
        li, k = r[0], r[1]
        src_t = tri(li, k)
        ca, sa = info[li][2], info[li][3]
        lnx, lny = nx * ca + ny * sa, -nx * sa + ny * ca
        quad = []
        for j in (i, (i + 1) % 3):
            w = moves.get(key(r[2][j]), r[2][j])
            x, y, z = local(li, w)
            quad.append(([x, y, z, 0, src_t[j][4], src_t[j][5], 112, 112, 112, round(lnx * 94), round(lny * 94), 84],
                         [x, y, z, 1, src_t[j][4], src_t[j][5], 32, 32, 32, round(lnx * 126), round(lny * 126), 0]))
        (at_, af), (bt, bf) = quad
        layers[li]['added'] += [[list(at_), list(bt), list(af)], [list(af), list(bt), list(bf)]]
        walls += 1
    for l in layers:
        l['deleted'] = sorted(set(l['deleted']))
    if out is None:
        back = os.path.join(ROOT, 'track_editor', 'mini_backups')
        os.makedirs(back, exist_ok=True)
        import shutil
        import time
        shutil.copy2(path, os.path.join(back, f'mini{num}_{time.strftime("%Y%m%d_%H%M%S")}_before_tidy.json'))
    with open((out or path) + '.tmp', 'w') as f:
        json.dump(edit, f)
    os.replace((out or path) + '.tmp', out or path)
    line = (f'[mini] track {num} tidied: {walls} road edges given a wall, {smoothed} corners of the edge laid on smooth curves, '
            f'{lone} triangles cut that doubled another layer\'s road, {joined} corners joined onto the layer before')
    print(line, flush=True)
    return line


if __name__ == '__main__':
    if sys.argv[1] == '--tidy':  # (walls for the open road edges, the kinks smoothed: track_mini_model.py --tidy 73 [in.json out.json])
        repair(int(sys.argv[2]), *sys.argv[3:5])
        sys.exit(0)
    if sys.argv[1] == '--recentre':  # (a map already written: track_mini_model.py --recentre 70 ...)
        for n in sys.argv[2:]:
            recentre(os.path.join(ROOT, 'track_editor', 'stitched', f'TRACK{int(n)}_MINI.bin'))
        sys.exit(0)
    if sys.argv[1] == '--edit':  # (the web UI's layers of a track: track_mini_model.py --edit 73)
        build_edit(int(sys.argv[2]))
        sys.exit(0)
    build(int(sys.argv[1]), int(sys.argv[2]), sys.argv[3] if len(sys.argv) > 3 else None)

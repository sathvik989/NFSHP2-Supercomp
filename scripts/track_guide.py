#!/usr/bin/env python3
"""A LINE guide and a RACE start made from the road itself (M-WC, the lead 2026-12-11: "work on wine country yourself" -
73 had no guide of his: its AI line ran 10 units left of the tarmac round the ramp loop near (800, 20), at heights
jumping between the ramp and the road under it).

    track_guide.py <track> line <x0> <y0> <x1> <y1>    the guide between the lap points nearest those two places
    track_guide.py <track> start <x> <y>               the RACE start at the lap point nearest there
    track_guide.py <track> turn <ax> <ay> <bx> <by> <cx> <cy> <dx> <dy> <radius> [verge]
                                                       a rounded turn: in along a -> b, out along c -> d, an arc of that
                                                       radius touching both (a hairpin: Wine Country's fork at (750, -95),
                                                       where the lead's drawn line turns back up the ramp); the guide runs
                                                       a .. arc .. d, a point every 2 units; it prints the room it has

Reads the built track (track_editor/stitched/TRACKB<n>.BUN: its racing routes 0.. in lap order, its collision) and walks
the lap between the two places: at each lap point the TARMAC (ground polygons of surface 1) is looked for across the lap's
direction, at the road's own level (within 3.5 units of the last point's: a road over or under is another road), and the
point is put in the middle of the strip nearest it; twice (the direction taken again from the centred points), then
smoothed. Writes track_editor/line<n>.txt ("line <points> x y z ...", what the editor's LINE tab writes; the builder
splices it into the drawn line) / track_editor/race<n>.txt ("start x y z heading width"). Editor data: not in git.
"""
import math
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import stitch_routes as sr  # noqa: E402
import stitch_track as st  # noqa: E402

TARMAC = (1,)


def load(num):
    d = open(os.path.join(ROOT, 'track_editor', 'stitched', f'TRACKB{num}.BUN'), 'rb').read()
    routes, _ = sr.read(d, st.top)
    lap = []
    for n in sorted(routes):
        if routes[n].type == 0 and n < 20:  # (the lap's chained routes 0..; shortcuts are 40+)
            lap += [struct.unpack_from('<3f', q, 0) for q in routes[n].pts]
    return lap, st.Grid(st.read_tree(d)[0])


def levels(g, x, y):
    out = []
    for i in g.cells.get((math.floor((x - st.ORIGIN) / st.CELL), math.floor((y - st.ORIGIN) / st.CELL)), []):
        p = g.polys[i]
        if st.is_wall(p):
            continue
        h = st.ground_z(p, x, y)
        if h is not None:
            out.append((h, p[2]))
    return out


def strip(g, p, t, z, reach=30.0, climb=3.5):
    """the tarmac across the road at p (t: the lap's direction there, z: the road's level): (left end, right end, height at
    its middle) of the run of tarmac nearest p, offsets along the right-hand normal; None when there is none"""
    nx, ny = t[1], -t[0]
    on = []
    o = -reach
    while o <= reach:
        hs = [h for h, s in levels(g, p[0] + nx * o, p[1] + ny * o) if s in TARMAC and abs(h - z) < climb]
        on.append((o, min(hs, key=lambda h: abs(h - z)) if hs else None))
        o += 0.5
    runs, cur = [], []
    for o, h in on:
        if h is None:
            if cur:
                runs.append(cur)
            cur = []
        else:
            cur.append((o, h))
    if cur:
        runs.append(cur)
    runs = [r for r in runs if r[-1][0] - r[0][0] >= 3.0]
    if not runs:
        return None
    r = min(runs, key=lambda r: 0.0 if r[0][0] <= 0 <= r[-1][0] else min(abs(r[0][0]), abs(r[-1][0])))
    mid = (r[0][0] + r[-1][0]) / 2
    return r[0][0], r[-1][0], min(r, key=lambda e: abs(e[0] - mid))[1]


def tangent(P, k):
    a, b = P[max(0, k - 1)], P[min(len(P) - 1, k + 1)]
    L = math.hypot(b[0] - a[0], b[1] - a[1]) or 1.0
    return ((b[0] - a[0]) / L, (b[1] - a[1]) / L)


def nearest(lap, x, y):
    return min(range(len(lap)), key=lambda k: math.dist(lap[k][:2], (x, y)))


def line(num, x0, y0, x1, y1):
    lap, g = load(num)
    ka, kb = nearest(lap, x0, y0), nearest(lap, x1, y1)
    P = [lap[k % len(lap)] for k in range(ka, kb + 1 if kb >= ka else kb + len(lap) + 1)]
    z = min((h for h, s in levels(g, P[0][0], P[0][1])), key=lambda h: abs(h - P[0][2]), default=P[0][2])
    moved, widths, lost = [], [], 0
    for rnd in range(2):
        out, zc = [], z
        for k, p in enumerate(P):
            t = tangent(P, k)
            s = strip(g, p, t, zc)
            if s is None:
                lost += rnd
                out.append((p[0], p[1], zc))
                continue
            mid = (s[0] + s[1]) / 2
            out.append((p[0] + t[1] * mid, p[1] - t[0] * mid, s[2]))
            zc = s[2]
            if rnd:
                moved.append(abs(mid))
                widths.append(s[1] - s[0])
        P = out
        for _ in range(6):  # (smoothed: 3-point means, the ends held)
            P = [P[0]] + [((P[k - 1][0] + 2 * P[k][0] + P[k + 1][0]) / 4, (P[k - 1][1] + 2 * P[k][1] + P[k + 1][1]) / 4, P[k][2])
                          for k in range(1, len(P) - 1)] + [P[-1]]
    # the heights again at the smoothed places, level by level
    out, zc = [], z
    for p in P:
        hs = [h for h, s in levels(g, p[0], p[1]) if abs(h - zc) < 3.5]
        zc = min(hs, key=lambda h: abs(h - zc)) if hs else zc
        out.append((p[0], p[1], zc))
    path = write_guide(num, out)
    print(f'[guide] track {num}: lap points {ka}..{kb}, {len(out)} guide points from ({out[0][0]:.0f}, {out[0][1]:.0f}, {out[0][2]:.1f}) to '
          f'({out[-1][0]:.0f}, {out[-1][1]:.0f}, {out[-1][2]:.1f}); the tarmac {min(widths):.1f}..{max(widths):.1f} wide, its middle up to '
          f'{max(moved):.1f} from the centred line on the last pass, {lost} points with no tarmac; heights {min(p[2] for p in out):.1f}..{max(p[2] for p in out):.1f}; wrote {path}')


def write_guide(num, pts):
    """the guide into track_editor/line<n>.txt: in place of one starting within 30 units of its start, else added"""
    path = os.path.join(ROOT, 'track_editor', f'line{num}.txt')
    keep = []
    for ln in (open(path) if os.path.exists(path) else ()):
        q = ln.split()
        if len(q) > 4 and q[0] == 'line' and math.dist((float(q[2]), float(q[3])), pts[0][:2]) < 30.0:
            continue
        if q and not ln.startswith('#'):
            keep.append(ln if ln.endswith('\n') else ln + '\n')
    with open(path, 'w') as fh:
        fh.write('# LINE guides: line <points> x y z ... (the editor\'s LINE tab writes them; scripts/track_guide.py made these from the road)\n')
        fh.writelines(keep)
        fh.write(f'line {len(pts)} ' + ' '.join(f'{v:.3f}' for p in pts for v in p) + '\n')
    return path


def edits(num):
    """the lead's own walls and barriers (edits<n>.txt 'wall ... path n x y z ...', barriers<n>.txt 'barrier x0 y0 x1 y1')
    as segments, and his cuts ('cut x0 y0 x1 y1'): the game applies them at load, the built file does not hold them"""
    walls, cuts = [], []
    for name in (f'edits{num}.txt', f'barriers{num}.txt'):
        path = os.path.join(ROOT, 'track_editor', name)
        for ln in (open(path) if os.path.exists(path) else ()):
            q = ln.split()
            if not q:
                continue
            if q[0] == 'barrier':
                walls.append(((float(q[1]), float(q[2])), (float(q[3]), float(q[4]))))
            elif q[0] == 'cut':
                cuts.append(((float(q[1]), float(q[2])), (float(q[3]), float(q[4]))))
            elif q[0] == 'wall' and 'path' in q:
                k = q.index('path')
                v = [float(x) for x in q[k + 2:k + 2 + 3 * int(q[k + 1])]]
                P = [(v[i], v[i + 1]) for i in range(0, len(v), 3)]
                walls += list(zip(P, P[1:]))
    return walls, cuts


def seg_dist(p, a, b):
    vx, vy = b[0] - a[0], b[1] - a[1]
    L2 = vx * vx + vy * vy or 1e-9
    t = max(0.0, min(1.0, ((p[0] - a[0]) * vx + (p[1] - a[1]) * vy) / L2))
    return math.hypot(p[0] - a[0] - vx * t, p[1] - a[1] - vy * t)


def turn(num, ax, ay, bx, by, cx, cy, dx, dy, radius, road=None):
    """road: 'verge' counts the kerb / verge / median surfaces (9, 3, 6) as road too - the game's own driving lines lie
    on them 45 % of the time (route 33: line 0 on type 1 1002 points, 9 559, 3 324, 6 95)"""
    global TARMAC
    if road == 'verge':
        TARMAC = (1, 9, 3, 6)
    _lap, g = load(num)
    unit = lambda vx, vy: (vx / math.hypot(vx, vy), vy / math.hypot(vx, vy))
    d1, d2 = unit(bx - ax, by - ay), unit(dx - cx, dy - cy)
    s = 1.0 if d1[0] * d2[1] - d1[1] * d2[0] > 0 else -1.0  # (+1: a left turn)
    n1, n2 = (-d1[1], d1[0]), (-d2[1], d2[0])  # (the left normals)
    # the centre: radius to the turn's side of both lines
    r1, r2 = n1[0] * ax + n1[1] * ay + s * radius, n2[0] * cx + n2[1] * cy + s * radius
    det = n1[0] * n2[1] - n1[1] * n2[0]
    C = ((r1 * n2[1] - r2 * n1[1]) / det, (n1[0] * r2 - n2[0] * r1) / det)
    T1 = (C[0] - s * radius * n1[0], C[1] - s * radius * n1[1])
    T2 = (C[0] - s * radius * n2[0], C[1] - s * radius * n2[1])
    if (T1[0] - ax) * d1[0] + (T1[1] - ay) * d1[1] < 0 or (dx - T2[0]) * d2[0] + (dy - T2[1]) * d2[1] < 0:
        raise SystemExit(f'[guide] the arc does not fit between the given points: it would start at ({T1[0]:.1f}, {T1[1]:.1f}) and end at ({T2[0]:.1f}, {T2[1]:.1f})')
    a1, a2 = math.atan2(T1[1] - C[1], T1[0] - C[0]), math.atan2(T2[1] - C[1], T2[0] - C[0])
    sweep = ((a2 - a1) * s) % (2 * math.pi)
    P = []
    L = math.dist((ax, ay), T1)
    P += [(ax + d1[0] * L * k / max(1, round(L / 2)), ay + d1[1] * L * k / max(1, round(L / 2))) for k in range(max(1, round(L / 2)))]
    n = max(2, round(radius * sweep / 2))
    P += [(C[0] + radius * math.cos(a1 + s * sweep * k / n), C[1] + radius * math.sin(a1 + s * sweep * k / n)) for k in range(n)]
    L = math.dist(T2, (dx, dy))
    P += [(T2[0] + d2[0] * L * k / max(1, round(L / 2)), T2[1] + d2[1] * L * k / max(1, round(L / 2))) for k in range(max(1, round(L / 2)) + 1)]
    # heights: the tarmac's, level by level from the first point's
    out, zc = [], None
    room_l, room_r, off_road = 99.0, 99.0, 0
    for k, p in enumerate(P):
        lv = levels(g, p[0], p[1])
        if zc is None:
            zc = min((h for h, sf in lv if sf in TARMAC), default=min((h for h, _ in lv), default=0.0))
        hs = [h for h, sf in lv if abs(h - zc) < 3.5]
        zc = min(hs, key=lambda h: abs(h - zc)) if hs else zc
        out.append((p[0], p[1], zc))
        t = tangent(P, k)
        st_ = strip(g, p, t, zc, reach=12.0)
        if st_ is None or not (st_[0] <= 0 <= st_[1]):
            off_road += 1
        else:
            room_l, room_r = min(room_l, -st_[0]), min(room_r, st_[1])
    walls, cuts = edits(num)
    wall_room = min((seg_dist(p, a, b) for p in P for a, b in walls), default=99.0)
    # the built file's own walls within 4 units of the line that none of his cuts lies on
    left = []
    for w in g.polys:
        if not st.is_wall(w):
            continue
        a, b = st.wall_seg(w)
        if min(abs(a[0] - C[0]), abs(a[1] - C[1])) > 80:
            continue
        dmin = min(seg_dist(p, a[:2], b[:2]) for p in P)
        if dmin < 4.0:
            mid = ((a[0] + b[0]) / 2, (a[1] + b[1]) / 2)
            cut = any(seg_dist(mid, c0, c1) < 2.5 for c0, c1 in cuts)
            left.append((round(dmin, 1), (round(a[0], 1), round(a[1], 1)), (round(b[0], 1), round(b[1], 1)), 'cut by him' if cut else 'STANDING'))
    path = write_guide(num, out)
    print(f'[guide] track {num}: a {"left" if s > 0 else "right"} turn of {math.degrees(sweep):.0f} degrees, radius {radius:.1f}, centre ({C[0]:.1f}, {C[1]:.1f}), '
          f'from ({T1[0]:.1f}, {T1[1]:.1f}) to ({T2[0]:.1f}, {T2[1]:.1f}); {len(out)} guide points, heights {min(p[2] for p in out):.1f}..{max(p[2] for p in out):.1f}')
    print(f'[guide] room: tarmac at least {room_l:.1f} to the left and {room_r:.1f} to the right of the line, {off_road} points off the tarmac; '
          f'his own walls / barriers no nearer than {wall_room:.1f}; the built file\'s walls within 4: {left or "none"}')
    print(f'[guide] wrote {path}')


def start(num, x, y):
    lap, g = load(num)
    k = nearest(lap, x, y)
    p, t = lap[k], tangent(lap, k)
    s = strip(g, p, t, p[2])
    if s is None:
        raise SystemExit('[guide] no tarmac at the lap point nearest the start')
    mid = (s[0] + s[1]) / 2
    c = (p[0] + t[1] * mid, p[1] - t[0] * mid, s[2])
    path = os.path.join(ROOT, 'track_editor', f'race{num}.txt')
    rest = [ln for ln in (open(path) if os.path.exists(path) else ()) if not ln.startswith('start ')]
    head = [ln for ln in rest if ln.startswith('#')] or ['# the track editor\'s race (track_editor.cpp): start x y z heading width | checkpoint x0 y0 x1 y1 z [off] [nosplit] | finish x0 y0 x1 y1 z | checkpoints off\n']
    with open(path, 'w') as fh:
        fh.writelines(head)
        fh.write(f'start {c[0]:.3f} {c[1]:.3f} {c[2]:.3f} {math.atan2(t[1], t[0]):.5f} {s[1] - s[0]:.3f}\n')
        fh.writelines(ln for ln in rest if not ln.startswith('#'))
    print(f'[guide] track {num}: the start at lap point {k}: the tarmac {s[1] - s[0]:.1f} wide, its middle {mid:+.1f} from the lap point ({p[0]:.1f}, {p[1]:.1f}) '
          f'-> ({c[0]:.1f}, {c[1]:.1f}, {c[2]:.1f}), heading {math.degrees(math.atan2(t[1], t[0])):.0f} degrees; wrote {path}')


if __name__ == '__main__':
    n = int(sys.argv[1])
    if sys.argv[2] == 'line':
        line(n, *map(float, sys.argv[3:7]))
    elif sys.argv[2] == 'turn':
        turn(n, *map(float, sys.argv[3:12]), *sys.argv[12:13])
    elif sys.argv[2] == 'start':
        start(n, *map(float, sys.argv[3:5]))

#!/usr/bin/env python3
"""H111 (the lead 2026-11-22): a new route file stitched from two of the game's routes, for a new looping track
(native/new_tracks.cpp kNew's `file`: served to the game past the disc image's end). First: track 70 "Canyon Circuit" -
Rocky Canyons (23) forward, closed into a lap over Wild Water's (21) bottom road (scripts/tracks/canyon_circuit.json).

Why a file of its own: a route is ONE file (TRACKS\\TRACKB<n>.LZC, BeginGameFlowLoadingTrackSpecific), and the bottom road
is not in 23's at all (no ground, no scenery). Every piece the game needs is data that merges (all read statically from
the disc, scripts/track_maps.py):
  - the base route's file as it is, chunk by chunk (each chunk kept at its own offset mod 16: the loaders align their
    data from the chunk's place, (chunk + 0x17) & ~0xF; id 0 chunks pad, as the game's own files do);
  - the donor's scenery sections that the base lacks (whole 0x80034100 chunks) and its model lists holding their models
    (whole 0x80034000 chunks: no model in both);
  - VisibleZones (0x34106, 0x120 each: +8 zone, +0x18 count, +0x1C sections s16[64], +0x9C perimeter count, +0xA0 points):
    both files have the same 49 perimeters, so each zone's section list is the union of the two;
  - the collision (TopologyTree 0x34130-3): the base's polygons + the donor's around its leg of the lap where the base has
    no ground; every wall across the lap line out (barriers, the routes' edges), and the walls chained to it across the
    road; new barrier walls at the shortcuts the recipe blocks; the quadtree (u16[4] nodes, 10 levels from -16384, 32 x 32
    squares 0xC each: centre, FirstPolygonIndex, NumPolygons; square 0 a dummy) and index table rebuilt;
  - the barrier pieces (section 99, XS_TRACK_BARRIER*): both routes' except those on the lap line, new ones at the blocked
    shortcuts (copies of the removed ones, turned), the section's tree (0x18 nodes: s16 box, NumChildren, 5 ChildCodes)
    rebuilt;
  - one looping TrackPath (base path + donor leg, as the game's own loops: an extra closing point, Looping 1);
  - markers: the base's, the finish lines out, SplitTimeBoundary1 / 2 at 1/3 and 2/3 of the lap from the start line;
  - the route's TrackInfo (0x34200) a loop (Point2Point +0x43 = 0).
The rest (cameras, cops, sound zones, AI lines) is the base's: no AI on the donor leg yet (solo first, the lead's order).

    stitch_track.py scripts/tracks/canyon_circuit.json [--out track_editor/stitched]   (game data: never in git)
"""
import argparse
import json
import math
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import nfs_formats  # noqa: E402
import track_maps as tm  # noqa: E402

BARRIER = 'XS_TRACK_BARRIER'
CELL, ORIGIN, DEPTH = 32.0, -16384.0, 10


NAME_TEXT = 0x7F0E0300  # + 2 x track (+1 reversed): our language ids for the new tracks' names (native/new_tracks.cpp)


def say(*a):
    print('[stitch]', *a)


def top(d):
    out, a = [], 0
    while a + 8 <= len(d):
        cid, size = struct.unpack_from('<Ii', d, a)
        out.append((cid, a + 8, size))  # (the data's offset, as track_maps.chunks)
        a += 8 + size
    return out


def aligned(o):  # a loader's 16-aligned data start for a chunk whose data is at file offset o
    return (o + 0xF) & ~0xF


class Out:
    def __init__(self):
        self.b = bytearray()

    def pad_to(self, mod):  # the next chunk's DATA at offset = mod (mod 16)
        delta = (mod - (len(self.b) + 8)) % 16
        if delta:
            n = (delta - 8) % 16
            self.b += struct.pack('<Ii', 0, n) + b'\0' * n

    def raw(self, d, cid, o, size):  # a source chunk as it is, at its own offset mod 16
        self.pad_to(o % 16)
        self.b += d[o - 8:o + size]

    def chunk(self, cid, payload, mod=None):
        if mod is not None:
            self.pad_to(mod)
        self.b += struct.pack('<Ii', cid, len(payload)) + payload


def kids_blob(kids, start_mod):
    """Children of a container as bytes, each placed so that an aligned child's data start keeps 16-alignment: kids =
    [(cid, payload, needs_align)]; start_mod = the container's data offset mod 16. Aligned children get their leading
    pad inside their own data (as the game's files: the loaders skip to (chunk + 0x17) & ~0xF)."""
    b = bytearray()
    for cid, payload, al in kids:
        if al:
            o = start_mod + len(b) + 8
            pad = aligned(o) - o
            payload = b'\x11' * pad + payload
        b += struct.pack('<Ii', cid, len(payload)) + payload
    return bytes(b)


# ---- geometry ----
def seg_dist(px, py, ax, ay, bx, by):
    dx, dy = bx - ax, by - ay
    L = dx * dx + dy * dy
    t = 0 if L == 0 else max(0.0, min(1.0, ((px - ax) * dx + (py - ay) * dy) / L))
    return math.hypot(px - ax - t * dx, py - ay - t * dy), t


def poly_dist(px, py, line, closed=False):
    best, at = 1e18, 0
    n = len(line)
    for i in range(n if closed else n - 1):
        a, b = line[i], line[(i + 1) % n]
        dd, _ = seg_dist(px, py, a[0], a[1], b[0], b[1])
        if dd < best:
            best, at = dd, i
    return best, at


def crosses(a, b, c, d):
    def o(p, q, r):
        return (q[0] - p[0]) * (r[1] - p[1]) - (q[1] - p[1]) * (r[0] - p[0])
    return (o(a, b, c) > 0) != (o(a, b, d) > 0) and (o(c, d, a) > 0) != (o(c, d, b) > 0)


# ---- collision polygons (0x20: +2 Type, +3 Flags (1 overlapping, 2 vertical, 4 infinite, 0x10 four vertices), +4 ZBase,
# +6 TrackPolygonNumber, VX / VY / VZ s16[4] at +8 / +0x10 / +0x18) ----
def poly_verts(p):
    zb = struct.unpack_from('<h', p, 4)[0]
    vx, vy, vz = struct.unpack_from('<4h', p, 8), struct.unpack_from('<4h', p, 0x10), struct.unpack_from('<4h', p, 0x18)
    n = 4 if p[3] & 0x10 else 3
    return [(vx[k] / 8, vy[k] / 8, zb + vz[k] / 256) for k in range(n)]


def is_wall(p):
    return bool(p[3] & 2)


def wall_seg(p):  # a vertical quad: v0 P bottom, v1 P top, v2 Q top, v3 Q bottom
    v = poly_verts(p)
    return (v[0][0], v[0][1]), (v[-1][0], v[-1][1])


def ground_z(p, x, y):
    v = poly_verts(p)
    for t in range(len(v) - 2):
        a, b, c = v[0], v[t + 1], v[t + 2]
        den = (b[1] - c[1]) * (a[0] - c[0]) + (c[0] - b[0]) * (a[1] - c[1])
        if abs(den) < 1e-9:
            continue
        l0 = ((b[1] - c[1]) * (x - c[0]) + (c[0] - b[0]) * (y - c[1])) / den
        l1 = ((c[1] - a[1]) * (x - c[0]) + (a[0] - c[0]) * (y - c[1])) / den
        l2 = 1 - l0 - l1
        if l0 >= -0.01 and l1 >= -0.01 and l2 >= -0.01:
            return l0 * a[2] + l1 * b[2] + l2 * c[2]
    return None


def clip_walls(polys, segs, keep_off=8.0, any_wall=False, only=None):
    """infinitely high walls crossing any of segs: the part within keep_off of the crossing taken out (each remaining end
    a wall of its own when over a unit long)"""
    grid = {}
    for a, b in segs:
        for i in range(int(min(a[0], b[0]) // 32), int(max(a[0], b[0]) // 32) + 1):
            for j in range(int(min(a[1], b[1]) // 32), int(max(a[1], b[1]) // 32) + 1):
                grid.setdefault((i, j), []).append((a, b))
    out, n = [], 0
    for p in polys:
        if not (is_wall(p) and (any_wall or p[3] & 4)) or (only and not only(p)):
            out.append(p)
            continue
        v = poly_verts(p)
        P, Q = (v[0][0], v[0][1]), (v[3][0], v[3][1])
        ts = []
        for i in range(int(min(P[0], Q[0]) // 32), int(max(P[0], Q[0]) // 32) + 1):
            for j in range(int(min(P[1], Q[1]) // 32), int(max(P[1], Q[1]) // 32) + 1):
                for a, b in grid.get((i, j), ()):
                    if crosses(P, Q, a, b):
                        dx, dy, ex, ey = Q[0] - P[0], Q[1] - P[1], b[0] - a[0], b[1] - a[1]
                        den = dx * ey - dy * ex
                        if den:
                            ts.append(((a[0] - P[0]) * ey - (a[1] - P[1]) * ex) / den)
        if not ts:
            out.append(p)
            continue
        n += 1
        L = math.dist(P, Q) or 1.0
        lo, hi = min(ts) - keep_off / L, max(ts) + keep_off / L

        def at(t):  # (bottom, top) at t along the wall
            return [(v[0][0] + t * (v[3][0] - v[0][0]), v[0][1] + t * (v[3][1] - v[0][1]), v[0][2] + t * (v[3][2] - v[0][2])),
                    (v[1][0] + t * (v[2][0] - v[1][0]), v[1][1] + t * (v[2][1] - v[1][1]), v[1][2] + t * (v[2][2] - v[1][2]))]
        for t0, t1 in ((0.0, lo), (hi, 1.0)):
            if (t1 - t0) * L > 1.0:
                b0, top0 = at(t0)
                b1, top1 = at(t1)
                q = bytearray(p)  # (the wall's own ZBase and number; only its corners moved)
                zb = struct.unpack_from('<h', p, 4)[0]
                vs = [b0, top0, top1, b1]
                vx = [round(c[0] * 8) for c in vs]
                vy = [round(c[1] * 8) for c in vs]
                vz = [max(-32768, min(32767, round((c[2] - zb) * 256))) for c in vs]
                struct.pack_into('<4h', q, 8, *vx)
                struct.pack_into('<4h', q, 0x10, *vy)
                struct.pack_into('<4h', q, 0x18, *vz)
                mins, maxs = [0, 0], [0, 0]
                for k in range(1, 4):
                    for ax, arr in ((0, vx), (1, vy)):
                        if arr[k] <= arr[mins[ax]]:
                            mins[ax] = k
                        if arr[k] >= arr[maxs[ax]]:
                            maxs[ax] = k
                q[1] = mins[0] | mins[1] << 2 | maxs[0] << 4 | maxs[1] << 6
                out.append(bytes(q))
    return out, n


def encode(ptype, flags, verts):
    v = list(verts) + [verts[-1]] * (4 - len(verts))
    zb = math.floor(min(q[2] for q in v))
    p = bytearray(0x20)
    p[2], p[3] = ptype, flags
    struct.pack_into('<hh', p, 4, zb, -1)
    vx = [round(q[0] * 8) for q in v]
    vy = [round(q[1] * 8) for q in v]
    vz = [round((q[2] - zb) * 256) for q in v]
    struct.pack_into('<4h', p, 8, *vx)
    struct.pack_into('<4h', p, 0x10, *vy)
    struct.pack_into('<4h', p, 0x18, *vz)
    mins, maxs = [0, 0], [0, 0]
    for k in range(1, 4):
        for ax, arr in ((0, vx), (1, vy)):
            if arr[k] <= arr[mins[ax]]:
                mins[ax] = k
            if arr[k] >= arr[maxs[ax]]:
                maxs[ax] = k
    p[1] = mins[0] | mins[1] << 2 | maxs[0] << 4 | maxs[1] << 6
    return bytes(p)


class Grid:  # polygons by 32 x 32 cell (as the game's squares), for lookups
    def __init__(self, polys):
        self.cells = {}
        for i, p in enumerate(polys):
            for c in cells_of(p):
                self.cells.setdefault(c, []).append(i)
        self.polys = polys

    def ground_at(self, x, y, z=None, tol=3.0):
        c = (math.floor((x - ORIGIN) / CELL), math.floor((y - ORIGIN) / CELL))
        for i in self.cells.get(c, []):
            p = self.polys[i]
            if is_wall(p) or p[3] & 8:
                continue
            h = ground_z(p, x, y)
            if h is not None and (z is None or abs(h - z) < tol):
                return h
        return None


def touches(pts, x0, y0, x1, y1):
    """A convex polygon (or a wall's segment) and a square overlap, touching included (separating axes): the game's own
    rule - it gives route 23's square lists exactly (966 of 966)."""
    xs, ys = [p[0] for p in pts], [p[1] for p in pts]
    if max(xs) < x0 or min(xs) > x1 or max(ys) < y0 or min(ys) > y1:
        return False
    box = ((x0, y0), (x1, y0), (x1, y1), (x0, y1))
    n = len(pts)
    for i in range(n if n > 2 else 1):
        a, b = pts[i], pts[(i + 1) % n]
        nx, ny = a[1] - b[1], b[0] - a[0]
        if nx == 0 and ny == 0:
            continue
        pp, bb = [nx * p[0] + ny * p[1] for p in pts], [nx * p[0] + ny * p[1] for p in box]
        if max(pp) < min(bb) or max(bb) < min(pp):
            return False
    return True


def cells_of(p):
    v = poly_verts(p)
    pts = [(q[0], q[1]) for q in v]
    if is_wall(p):
        pts = [pts[0], pts[-1]]
    else:
        u = []
        for q in pts:
            if q not in u:
                u.append(q)
        pts = u
    xs, ys = [q[0] for q in pts], [q[1] for q in pts]
    x0, x1 = math.floor((min(xs) - ORIGIN) / CELL), math.floor((max(xs) - ORIGIN) / CELL)
    y0, y1 = math.floor((min(ys) - ORIGIN) / CELL), math.floor((max(ys) - ORIGIN) / CELL)
    return [(i, j) for i in range(x0, x1 + 1) for j in range(y0, y1 + 1)
            if touches(pts, ORIGIN + i * CELL, ORIGIN + j * CELL, ORIGIN + (i + 1) * CELL, ORIGIN + (j + 1) * CELL)]


def build_tree(polys):
    """The TopologyTree tables for these polygons (road_collision.inc's layout): nodes u16[4] (root 0; children by
    quadrant (x >= mid) | 2 (y >= mid), 0 = none; the 10th level a square number), squares (centre f32 x / y,
    FirstPolygonIndex u16, NumPolygons s16; square 0 the dummy at 999999), index u16."""
    lists = {}
    for i, p in enumerate(polys):
        for c in cells_of(p):
            lists.setdefault(c, []).append(i)
    nodes = [[0, 0, 0, 0]]
    squares = [(999999.0, 999999.0, 0, 0)]
    index = []
    for (ci, cj) in sorted(lists):
        cx, cy = ORIGIN + (ci + 0.5) * CELL, ORIGIN + (cj + 0.5) * CELL
        node, x0, y0, size = 0, ORIGIN, ORIGIN, 32768.0
        for depth in range(DEPTH):
            half = size / 2
            q = (1 if cx >= x0 + half else 0) | (2 if cy >= y0 + half else 0)
            nx, ny = x0 + (half if q & 1 else 0), y0 + (half if q & 2 else 0)
            if depth == DEPTH - 1:
                assert nodes[node][q] == 0
                nodes[node][q] = len(squares)
                ids = lists[(ci, cj)]
                squares.append((cx, cy, len(index), len(ids)))
                index += ids
                break
            if not nodes[node][q]:
                nodes[node][q] = len(nodes)
                nodes.append([0, 0, 0, 0])
            node, size, x0, y0 = nodes[node][q], half, nx, ny
    assert len(nodes) < 65536 and len(squares) < 65536 and len(index) < 65536 and len(polys) < 65536
    return nodes, squares, index


def read_tree(d):
    T = {cid: (o, s) for cid, o, s in tm.chunks(d) if cid in (0x34130, 0x34131, 0x34132, 0x34133)}
    o, s = T[0x34132]
    polys = [d[o + k * 0x20:o + (k + 1) * 0x20] for k in range(s // 0x20)]
    o, s = T[0x34131]
    a = aligned(o)
    squares = [struct.unpack_from('<ffHh', d, a + k * 0xC) for k in range((s - (a - o)) // 0xC)]
    o, s = T[0x34133]
    index = struct.unpack_from(f'<{s // 2}H', d, o)
    return polys, squares, index


def check_tree_rule(d):
    """Our square rule (cells_of) gives the game's own lists for its own polygons."""
    polys, squares, index = read_tree(d)
    want = {}
    for cx, cy, first, n in squares[1:]:
        want[(math.floor((cx - ORIGIN) / CELL), math.floor((cy - ORIGIN) / CELL))] = set(index[first:first + n])
    got = {}
    for i, p in enumerate(polys):
        for c in cells_of(p):
            got.setdefault(c, set()).add(i)
    same = sum(1 for c in want if got.get(c) == want[c])
    return same, len(want), len(got)


# ---- scenery ----
def solid_names(d):
    names = {}
    for cid, o, s in tm.chunks(d):
        if cid == 0x34003:
            a = aligned(o)
            m = re.match(rb'[\x20-\x7e]{3,}', d[a + 0x10:a + 0x50])
            names[struct.unpack_from('<I', d, a + 8)[0]] = (m.group().decode() if m else '', a)
    return names


def section(d, o, s):
    sec = dict(o=o, s=s, kids=[])
    for c2, o2, s2 in tm.chunks(d, o, o + s):
        sec['kids'].append((c2, o2, s2))
        if c2 == 0x34101:
            sec['num'] = struct.unpack_from('<i', d, aligned(o2) + 8)[0]
            sec['header'] = d[aligned(o2):o2 + s2]
        elif c2 == 0x34102:
            sec['infos'] = [d[o2 + k * 0x28:o2 + (k + 1) * 0x28] for k in range(s2 // 0x28)]
        elif c2 == 0x34103:
            a = aligned(o2)
            sec['insts'] = [bytearray(d[a + k * 0x30:a + (k + 1) * 0x30]) for k in range((s2 - (a - o2)) // 0x30)]
    return sec


def inst_pos(inst):
    return struct.unpack_from('<3f', inst, 0x10)


def inst_rows(inst):
    r = struct.unpack_from('<9h', inst, 0x1C)
    return [[r[0] / 16384, r[1] / 16384, r[2] / 16384], [r[3] / 16384, r[4] / 16384, r[5] / 16384], [r[6] / 16384, r[7] / 16384, r[8] / 16384]]


def set_inst(inst, pos, rows, box):
    struct.pack_into('<3f', inst, 0x10, *pos)
    struct.pack_into('<9h', inst, 0x1C, *[max(-32768, min(32767, round(v * 16384))) for row in rows for v in row])
    struct.pack_into('<3h', inst, 0, *[max(-32768, min(32767, math.floor(v))) for v in box[0]])
    struct.pack_into('<3h', inst, 6, *[max(-32768, min(32767, math.ceil(v))) for v in box[1]])


def world_box(local_min, local_max, rows, pos):
    pts = []
    for x in (local_min[0], local_max[0]):
        for y in (local_min[1], local_max[1]):
            for z in (local_min[2], local_max[2]):
                pts.append([x * rows[0][k] + y * rows[1][k] + z * rows[2][k] + pos[k] for k in range(3)])
    return [min(p[k] for p in pts) for k in range(3)], [max(p[k] for p in pts) for k in range(3)]


def scenery_tree(insts):
    """A section's culling tree (SceneryTreeNode 0x18: BBoxMin s16[3], BBoxMax s16[3], NumChildren s16, ChildCodes s16[5]:
    >= 0 an instance, < 0 node -code; node 0 the root): leaves of up to 5 instances by position, then nodes of 5."""
    def box_of(items):
        return [min(b[0][k] for b in items) for k in range(3)], [max(b[1][k] for b in items) for k in range(3)]
    level = []
    order = sorted(range(len(insts)), key=lambda i: (inst_pos(insts[i])[0], inst_pos(insts[i])[1]))
    for k in range(0, len(order), 5):
        ids = order[k:k + 5]
        boxes = [(struct.unpack_from('<3h', insts[i], 0), struct.unpack_from('<3h', insts[i], 6)) for i in ids]
        level.append((box_of(boxes), ids))
    nodes = []  # (box, child codes); the root must be index 0: built top-down at the end
    groups = [('leaf', box, ids) for box, ids in level]
    while len(groups) > 5:
        nxt = []
        for k in range(0, len(groups), 5):
            g = groups[k:k + 5]
            nxt.append(('node', box_of([x[1] for x in g]), g))
        groups = nxt
    root = ('node', box_of([x[1] for x in groups]), groups) if groups else ('leaf', ([0, 0, 0], [0, 0, 0]), [])
    out = []

    def emit(g):
        me = len(out)
        out.append(None)
        kind, box, kids = g
        codes = list(kids) if kind == 'leaf' else [-emit(c) for c in kids]
        out[me] = (box, codes)
        return me
    emit(root)
    blob = bytearray()
    for (mn, mx), codes in out:
        blob += struct.pack('<3h3hh', *[math.floor(v) for v in mn], *[math.ceil(v) for v in mx], len(codes))
        blob += struct.pack(f'<{len(codes)}h', *codes) + b'\0' * (2 * (5 - len(codes)))
    return bytes(blob)


# ---- the lap ----
def route_points(d):
    r = tm.read_route(d)
    return r, [(p['x'], p['y']) for p in r['points'] if p['path'] == 0]


def trace_road(grid, start, heading, step=4.0, most=200):
    """The road's centre line driven on from start (a route's end) the way heading points, on the ground at start's
    level (under a bridge the lower road: each step keeps within 2 units of the last height), until the road opens out
    (its width over twice its usual: a junction). [(x, y, z, left, right)] - left / right: the road's edges either side."""
    x, y = start
    z = grid.ground_at(x, y)
    hx, hy = heading
    out = []
    for _ in range(most):
        px, py = x + hx * step, y + hy * step
        zz = grid.ground_at(px, py, z, 2.0)
        if zz is None:
            break
        nx, ny = hy, -hx  # (right of the heading)

        def edge(sgn):
            d = 0.0
            while d < 40 and grid.ground_at(px + nx * sgn * (d + 0.5), py + ny * sgn * (d + 0.5), zz, 2.0) is not None:
                d += 0.5
            return d
        rr, ll = edge(1), edge(-1)
        widths = sorted(q[3] + q[4] for q in out)
        if len(widths) > 5 and ll + rr > 2 * widths[len(widths) // 2]:
            break
        off = (rr - ll) / 2
        cx, cy = px + nx * off, py + ny * off
        z = grid.ground_at(cx, cy, zz, 2.0) or zz
        dx, dy = cx - x, cy - y
        L = math.hypot(dx, dy) or 1.0
        hx, hy = 0.6 * hx + 0.4 * dx / L, 0.6 * hy + 0.4 * dy / L
        n = math.hypot(hx, hy)
        hx, hy = hx / n, hy / n
        x, y = cx, cy
        out.append((x, y, z, ll + off, rr - off))
    return out


def make_lap(base_pts, donor_pts, base_grid):
    """The base's path 0, then the donor's path from the point nearest the base's end round to the point nearest the
    base's start, the way that runs off the base's ground."""
    p21 = donor_pts[:-1] if math.dist(donor_pts[0], donor_pts[-1]) < 20 else donor_pts
    n = len(p21)
    a = min(range(n), key=lambda i: math.dist(p21[i], base_pts[-1]))
    b = min(range(n), key=lambda i: math.dist(p21[i], base_pts[0]))
    best = None
    for step in (1, -1):
        leg, i = [], a
        while True:
            leg.append(p21[i])
            if i == b or len(leg) > n:
                break
            i = (i + step) % n
        off = sum(1 for q in leg if base_grid.ground_at(*q) is None)
        if best is None or off > best[0]:
            best = (off, leg)
    leg = best[1]
    lap = list(base_pts)
    for q in leg[1:-1]:
        if math.dist(q, lap[-1]) > 25 and math.dist(q, base_pts[0]) > 25:
            lap.append(q)
    return lap, leg


def lz_compress(data):
    """COMP (LZDecompress, decomp/game/LZCompress.c): 16-bit flag words, LSB first; 0 a literal byte, 1 a reference b0 b1:
    distance (b0 & 0xF0) << 4 | b1 (1..4095), length (b0 & 0xF) + 3 (3..18). Greedy, one candidate per 3-byte key."""
    out = bytearray()
    last = {}
    i, n = 0, len(data)
    items, flags = bytearray(), 0
    count = 0

    def flush():
        nonlocal items, flags, count
        out.extend(struct.pack('<H', flags))
        out.extend(items)
        items, flags, count = bytearray(), 0, 0
    while i < n:
        best_len, best_d = 0, 0
        if i + 3 <= n:
            key = data[i:i + 3]
            j = last.get(key)
            if j is not None and 0 < i - j <= 4095:
                L = 3
                while L < 18 and i + L < n and data[j + L] == data[i + L]:
                    L += 1
                best_len, best_d = L, i - j
            last[key] = i
        if best_len >= 3:
            items += bytes(((best_d >> 4) & 0xF0 | (best_len - 3), best_d & 0xFF))
            flags |= 1 << count
            for k in range(i + 1, min(i + best_len, n - 2)):
                last[data[k:k + 3]] = k
            i += best_len
        else:
            items.append(data[i])
            i += 1
        count += 1
        if count == 16:
            flush()
    if count:
        flush()
    return bytes(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('recipe')
    ap.add_argument('--out', default=os.path.join(ROOT, 'track_editor', 'stitched'))
    ap.add_argument('--stored', action='store_true', help='write the COMP file stored (method 1), not compressed')
    a = ap.parse_args()
    R = json.load(open(a.recipe))
    # (H116, the lead 2026-11-24: the track select's time-of-day choice) the recipe's "times_of_day": the same lap built
    # again on another time of day's routes (EA's copies: units 4-6 of a location, e.g. 26 = 23 overcast, each its own
    # files), under its own number, its TrackInfo's SameAsTrackNumber the layout's (the track select then lists it under it)
    for tod in [{}] + R.get('times_of_day', []):
        build(dict(R, **{k: v for k, v in tod.items() if not k.startswith('_')}, same_as=R['number']), a)


def build(R, a):
    base, donor = R['base'], R['donor']
    db, dd = tm.unpacked(base), tm.unpacked(donor)

    same, want, got = check_tree_rule(db)
    say(f'square rule on route {base}\'s own collision: {same} of {want} squares the same (ours {got})')
    if same != want:
        sys.exit('the square rule does not give the game\'s lists: stop')

    # the lap
    bpolys, _, _ = read_tree(db)
    dpolys, _, _ = read_tree(dd)
    bgrid = Grid(bpolys)
    rb, base_pts = route_points(db)
    rd, donor_pts = route_points(dd)
    lap, leg = make_lap(base_pts, donor_pts, bgrid)
    # the road on past the base's end (the lead 2026-11-23: Rocky Canyons' road goes on under the bridge, round the
    # hairpin and up to the junction west of pin 2 - the way the cars drive, not a jump on to the bridge): its centre line
    # traced on the base's ground, into the lap and (stitch_routes.py) the AI's line
    hair = []
    if R.get('drive_on_past_base_end'):
        e0, e1 = base_pts[-2], base_pts[-1]
        L = math.dist(e0, e1)
        hair = trace_road(bgrid, e1, ((e1[0] - e0[0]) / L, (e1[1] - e0[1]) / L))
        hx, hy = hair[-1][0] - hair[-4][0], hair[-1][1] - hair[-4][1]
        rest = lap[len(base_pts):]
        k = next(i for i, q in enumerate(rest) if (q[0] - hair[-1][0]) * hx + (q[1] - hair[-1][1]) * hy > 0
                 and math.dist(q, hair[-1][:2]) > 25)
        lap = list(base_pts) + [q[:2] for q in hair[3::4]] + rest[k:]
        R['_hair'] = hair
        say(f'the road past route {base}\'s end: {len(hair)} steps to {hair[-1][0]:.0f}, {hair[-1][1]:.0f} (the lap and the AI '
            f'follow it)')
    dist = [0.0]
    for k in range(1, len(lap)):
        dist.append(dist[-1] + math.dist(lap[k - 1], lap[k]))
    total = dist[-1] + math.dist(lap[-1], lap[0])
    say(f'lap: {len(lap)} points, {total:.0f} units (route {base}: {len(base_pts)} points, route {donor}\'s leg: {len(leg)} points)')

    # the donor's barrier pieces (its route-closing tyre walls, section 99): only those near the leg and not standing on
    # the base's road (the lead's run 2026-11-23: one of Wild Water's closed Rocky Canyons' road at 1480 220 - Wild Water
    # shares that road; the AI piled up at it); the walls of every other one left out with it
    nd0 = solid_names(dd)
    d99_0 = {s['num']: s for s in (section(dd, o, sz) for cid, o, sz in top(dd) if cid == 0x80034100)}[99]
    donor_pieces_kept, donor_pieces_out = [], []
    for inst in d99_0['insts']:
        h = struct.unpack_from('<I', d99_0['infos'][struct.unpack_from('<h', inst, 0xC)[0]], 0)[0]
        if not nd0.get(h, ('', 0))[0].startswith(BARRIER):
            continue
        x, y, z = inst_pos(inst)
        on_base = any(bgrid.ground_at(x + ox, y + oy, z, 3) is not None for ox, oy in ((0, 0), (4, 0), (-4, 0), (0, 4), (0, -4)))
        if poly_dist(x, y, leg)[0] > R.get('donor_barrier_radius', 150) or on_base:
            donor_pieces_out.append((x, y))
        else:
            donor_pieces_kept.append(bytes(inst))
    say(f'route {donor}\'s barrier pieces: {len(donor_pieces_kept)} near the leg and off route {base}\'s road, '
        f'{len(donor_pieces_out)} left out with their walls')
    pieces_out_grid = {}
    for q in donor_pieces_out:
        pieces_out_grid.setdefault((int(q[0] // 16), int(q[1] // 16)), []).append(q)

    def near_piece_out(a, b):
        mx, my = (a[0] + b[0]) / 2, (a[1] + b[1]) / 2
        for i in range(int(mx // 16) - 1, int(mx // 16) + 2):
            for j in range(int(my // 16) - 1, int(my // 16) + 2):
                for q in pieces_out_grid.get((i, j), ()):
                    if seg_dist(q[0], q[1], a[0], a[1], b[0], b[1])[0] < 6:
                        return True
        return False

    # collision: the base's + the donor's around its leg where the base has no ground
    polys = list(bpolys)
    src = ['b'] * len(polys)
    bset = set(p[2:] for p in bpolys)
    added_ground, added_walls = [], []
    for p in dpolys:
        v = poly_verts(p)
        cx, cy, cz = sum(q[0] for q in v) / len(v), sum(q[1] for q in v) / len(v), sum(q[2] for q in v) / len(v)
        if poly_dist(cx, cy, leg)[0] > R['donor_radius'] or p[2:] in bset:
            continue
        if is_wall(p):
            # not a wall standing in the base's own road (the donor's route edges across the base's roads): ground of the
            # base at the same level on both sides of it
            (x0, y0), (x1, y1) = wall_seg(p)
            L = math.hypot(x1 - x0, y1 - y0) or 1
            nx, ny = -(y1 - y0) / L * 1.5, (x1 - x0) / L * 1.5
            # (an infinitely high route edge, flags 4: its height says nothing - the base's ground at any level counts;
            # Wild Water's edges across Rocky Canyons' road at 1497 220, the lead's run 2026-11-23)
            wz = None if p[3] & 4 else cz
            if bgrid.ground_at(cx + nx, cy + ny, wz, 6) is not None and bgrid.ground_at(cx - nx, cy - ny, wz, 6) is not None:
                continue
            # nor one on the base's own road (its route edges standing across it: the base's own walls are there already)
            if poly_dist(cx, cy, base_pts)[0] < R.get('base_clear', 20):
                continue
            # nor a left-out barrier piece's
            if near_piece_out((x0, y0), (x1, y1)):
                continue
            added_walls.append(p)
        elif bgrid.ground_at(cx, cy, cz) is None:
            added_ground.append(p)
    polys += added_ground + added_walls
    src += ['d'] * (len(added_ground) + len(added_walls))
    say(f'collision: route {base}\'s {len(bpolys)} polygons + route {donor}\'s {len(added_ground)} ground, {len(added_walls)} walls round its leg')

    # walls across the lap line where the two routes join out (the base's finish / start closures, both routes' edges and
    # barriers there), and the walls chained to them across the road. Only at the joins: elsewhere each route's own road
    # is open, and the lap's coarse line (points ~100 apart) cuts across the roadside walls on curves.
    lap_segs = [(lap[k], lap[(k + 1) % len(lap)]) for k in range(len(lap))]
    joins = [base_pts[-1], base_pts[0]]
    drop = set()

    def crosswise(s0, s1):
        dx, dy = s1[0] - s0[0], s1[1] - s0[1]
        L = math.hypot(dx, dy) or 1
        _, k = poly_dist((s0[0] + s1[0]) / 2, (s0[1] + s1[1]) / 2, lap, True)
        a0, a1 = lap[k], lap[(k + 1) % len(lap)]
        tx, ty = a1[0] - a0[0], a1[1] - a0[1]
        T = math.hypot(tx, ty) or 1
        return abs((dx * tx + dy * ty) / (L * T)) < R.get('crosswise', 0.8)
    for i, p in enumerate(polys):
        if is_wall(p):
            s0, s1 = wall_seg(p)
            mid = ((s0[0] + s1[0]) / 2, (s0[1] + s1[1]) / 2)
            hairpin_end = R.get('drive_on_past_base_end') and math.dist(mid, base_pts[-1]) < R.get('join_radius', 80)
            # a low closure piece in the road at the base's end (its ground both sides; pin 1: the finish barrier out)
            if hairpin_end and not p[3] & 4 and math.dist(mid, base_pts[-1]) < 12:
                L = math.dist(s0, s1) or 1
                nx, ny = -(s1[1] - s0[1]) / L * 1.5, (s1[0] - s0[0]) / L * 1.5
                if bgrid.ground_at(mid[0] + nx, mid[1] + ny) is not None and bgrid.ground_at(mid[0] - nx, mid[1] - ny) is not None:
                    drop.add(i)
                    continue
            if min(math.dist(mid, j) for j in joins) > R.get('join_radius', 80) or not crosswise(s0, s1):
                continue
            if hairpin_end and p[3] & 4:  # (a road's edge there: cut back only where the AI's lines cross it, below -
                continue                  # Wild Water's bridge edge runs on over the lower road)
            # across the lap line, or standing across the lap's road near it (a closure's pieces that miss the line). The
            # near rule only for low walls (closure pieces): an infinitely high wall is a road's edge - out only where
            # the line crosses it (at the hairpin's end: the lead's pin 2 - the edge from 786 -829 east closes the bridge off
            # the hairpin's top)
            if any(crosses(s0, s1, a0, a1) for a0, a1 in lap_segs if min(math.dist(s0, a0), math.dist(s0, a1)) < 400) or \
                    (not (hairpin_end and p[3] & 4) and poly_dist(mid[0], mid[1], lap, True)[0] < R.get('join_road', 14)):
                drop.add(i)
    seeds = len(drop)
    ends = {}
    for i, p in enumerate(polys):
        if is_wall(p):
            for e in wall_seg(p):
                ends.setdefault((round(e[0]), round(e[1])), []).append(i)
    grow = list(drop)
    while grow:
        i = grow.pop()
        for e in wall_seg(polys[i]):
            for dx in (-1, 0, 1):
                for dy in (-1, 0, 1):
                    for j in ends.get((round(e[0]) + dx, round(e[1]) + dy), []):
                        if j in drop or polys[j][2] != polys[i][2] or polys[j][3] != polys[i][3]:
                            continue
                        s0, s1 = wall_seg(polys[j])
                        if min(math.dist(s0, e), math.dist(s1, e)) > 1.5:
                            continue
                        mid = ((s0[0] + s1[0]) / 2, (s0[1] + s1[1]) / 2)
                        if poly_dist(mid[0], mid[1], lap, True)[0] < 25 and crosswise(s0, s1) and \
                                not (R.get('drive_on_past_base_end') and polys[j][3] & 4 and
                                     math.dist(mid, base_pts[-1]) < R.get('join_radius', 80)):
                            drop.add(j)
                            grow.append(j)
    say(f'walls across the lap line taken out: {seeds} crossing it, {len(drop) - seeds} chained to them across the road')

    # barrier pieces (section 99): both routes', those on the lap line out; new ones at the blocked shortcuts
    nb, nd = solid_names(db), solid_names(dd)
    tops_b, tops_d = top(db), top(dd)
    secs_b = {s['num']: s for s in (section(db, o, sz) for cid, o, sz in tops_b if cid == 0x80034100)}
    secs_d = {s['num']: s for s in (section(dd, o, sz) for cid, o, sz in tops_d if cid == 0x80034100)}
    s99, d99 = secs_b[99], secs_d[99]
    infos = list(s99['infos'])
    info_of = {struct.unpack_from('<I', x, 0)[0]: k for k, x in enumerate(infos)}
    insts, removed = [], []
    for inst in s99['insts']:
        h = struct.unpack_from('<I', infos[struct.unpack_from('<h', inst, 0xC)[0]], 0)[0]
        name = nb.get(h, ('', 0))[0]
        x, y, _ = inst_pos(inst)
        if name in R.get('drop_models', []) or (name.startswith(BARRIER) and poly_dist(x, y, lap, True)[0] < 12):
            removed.append((name, inst))
            continue
        insts.append(inst)
    kept_d = 0
    for inst in d99['insts']:
        h = struct.unpack_from('<I', d99['infos'][struct.unpack_from('<h', inst, 0xC)[0]], 0)[0]
        name = nd.get(h, ('', 0))[0]
        x, y, _ = inst_pos(inst)
        if not name.startswith(BARRIER) or bytes(inst) not in donor_pieces_kept or poly_dist(x, y, lap, True)[0] < 12:
            continue
        if h not in info_of:
            info_of[h] = len(infos)
            infos.append(d99['infos'][struct.unpack_from('<h', inst, 0xC)[0]])
        inst = bytearray(inst)
        struct.pack_into('<h', inst, 0xC, info_of[h])
        insts.append(inst)
        kept_d += 1
    say(f'barrier pieces: {len(removed)} of route {base}\'s out (on the lap line or {R.get("drop_models")}), {kept_d} of route {donor}\'s in')

    # new barriers at the blocked shortcuts: copies of the removed pieces, turned across the shortcut; walls both sides
    tpl = [inst for name, inst in removed if name.startswith(BARRIER)]
    walls_new = []
    if R.get('block_shortcuts'):
        if not tpl:
            sys.exit('no removed barrier pieces to copy for the new barriers')
        # the template: one slot of the removed run (its pieces at one place), the run's spacing and direction
        pos = [inst_pos(i) for i in tpl]
        first = pos[0]
        slot = [i for i in tpl if math.dist(inst_pos(i)[:2], first[:2]) < 0.5]
        gaps = sorted(d for d in (math.dist(p[:2], first[:2]) for p in pos) if d > 0.5)
        spacing = gaps[0] if gaps else 4.0
        r0 = inst_rows(slot[0])
        along = math.atan2(r0[0][1], r0[0][0])  # the piece's x axis in the world
        allpolys = [p for i, p in enumerate(polys) if i not in drop]
        agrid = Grid(allpolys)
        branches = [[(p['x'], p['y']) for p in rd['points'] if p['path'] == n['number']] for n in rd['paths'] if n['number'] > 0]
        # the removed barrier walls' height over the ground: the game's own
        hb = [poly_verts(p) for i, p in enumerate(polys) if i in drop and src[i] == 'b' and not p[3] & 4]
        heights = sorted(max(q[2] for q in v) - min(q[2] for q in v) for v in hb) or [6.0]
        height = heights[len(heights) // 2]
        for blk in R['block_shortcuts']:
            br = min(branches, key=lambda b: poly_dist(blk['x'], blk['y'], b)[0])
            # along the shortcut's own path, from the pin away from the lap, to where its road stands clear of the lap's
            # (block_clear units from the lap's line: the roads part at a shallow angle)
            dense = []
            for k in range(len(br) - 1):
                L = math.dist(br[k], br[k + 1])
                for m in range(max(1, int(L / 2))):
                    t = m / max(1, int(L / 2))
                    dense.append((br[k][0] + (br[k + 1][0] - br[k][0]) * t, br[k][1] + (br[k + 1][1] - br[k][1]) * t))
            dense.append(br[-1])
            k = min(range(len(dense)), key=lambda i: math.dist(dense[i], (blk['x'], blk['y'])))
            step = 1 if poly_dist(*dense[min(k + 5, len(dense) - 1)], lap, True)[0] > poly_dist(*dense[max(k - 5, 0)], lap, True)[0] else -1
            while 0 < k < len(dense) - 1 and poly_dist(*dense[k], lap, True)[0] < R.get('block_clear', 30):
                k += step
            c = dense[k]
            a0, a1 = dense[max(k - 2, 0)], dense[min(k + 2, len(dense) - 1)]
            tx, ty = a1[0] - a0[0], a1[1] - a0[1]
            T = math.hypot(tx, ty) or 1
            tx, ty = tx / T, ty / T
            nx, ny = -ty, tx
            # across the shortcut's road: each side to its edge - the first wall the line meets or where the ground ends
            # (both routes' ground) - and never nearer than 10 to the lap's line; then centred between the two edges
            fgrid = Grid([p for p in bpolys + dpolys if not is_wall(p)])
            if fgrid.ground_at(*c) is None:
                c = min(((c[0] + sg * nx * e, c[1] + sg * ny * e) for e in range(1, 30) for sg in (1, -1)
                         if fgrid.ground_at(c[0] + sg * nx * e, c[1] + sg * ny * e) is not None),
                        key=lambda q: math.dist(q, c), default=c)
            wl = [wall_seg(p) for p in allpolys if is_wall(p) and min(math.dist(wall_seg(p)[0], c), math.dist(wall_seg(p)[1], c)) < 60]

            def reach(sgn):
                e = 0.0
                while e < 40:
                    q0 = (c[0] + sgn * nx * e, c[1] + sgn * ny * e)
                    q1 = (c[0] + sgn * nx * (e + 0.5), c[1] + sgn * ny * (e + 0.5))
                    if fgrid.ground_at(*q1) is None or poly_dist(q1[0], q1[1], lap, True)[0] < 10 or \
                            any(crosses(q0, q1, w0, w1) for w0, w1 in wl):
                        break
                    e += 0.5
                return e
            e_plus, e_minus = reach(1), reach(-1)
            shift = (e_plus - e_minus) / 2
            c = (c[0] + nx * shift, c[1] + ny * shift)
            half = (e_plus + e_minus) / 2 + 0.5
            ext = [half, half]
            p0 = (c[0] - nx * ext[1], c[1] - ny * ext[1])
            p1 = (c[0] + nx * ext[0], c[1] + ny * ext[0])
            L = math.dist(p0, p1)
            gz = [agrid.ground_at(*q) for q in (p0, c, p1)]
            gz = [g for g in gz if g is not None] or [0.0]
            ground = sum(gz) / len(gz)
            # walls: panels every ~2 units, from 1 under the ground to the game's barrier height over it, both ways
            steps = max(1, math.ceil(L / 2))
            for s in range(steps):
                q0 = (p0[0] + (p1[0] - p0[0]) * s / steps, p0[1] + (p1[1] - p0[1]) * s / steps)
                q1 = (p0[0] + (p1[0] - p0[0]) * (s + 1) / steps, p0[1] + (p1[1] - p0[1]) * (s + 1) / steps)
                g0 = agrid.ground_at(*q0) or ground
                g1 = agrid.ground_at(*q1) or ground
                for P, Q, gp, gq in ((q0, q1, g0, g1), (q1, q0, g1, g0)):
                    walls_new.append(encode(17, 0x12, [(P[0], P[1], gp - 1), (P[0], P[1], gp + height), (Q[0], Q[1], gq + height), (Q[0], Q[1], gq - 1)]))
            # pieces: the template slot every `spacing` along the line, turned from its run's direction to this one
            turn = math.atan2(p1[1] - p0[1], p1[0] - p0[0]) - along
            ct, st = math.cos(turn), math.sin(turn)
            nslots = max(1, math.ceil(L / spacing))
            for s in range(nslots):
                at = ((s + 0.5) / nslots)
                cx, cy = p0[0] + (p1[0] - p0[0]) * at, p0[1] + (p1[1] - p0[1]) * at
                cz = agrid.ground_at(cx, cy) or ground
                for t in slot:
                    i2 = bytearray(t)
                    rows = inst_rows(t)
                    rows = [[r[0] * ct - r[1] * st, r[0] * st + r[1] * ct, r[2]] for r in rows]
                    tz = inst_pos(t)[2] - (bgrid.ground_at(*inst_pos(t)[:2]) or inst_pos(t)[2])
                    h = struct.unpack_from('<I', infos[struct.unpack_from('<h', t, 0xC)[0]], 0)[0]
                    sa = nb[h][1]
                    lo, hi = struct.unpack_from('<3f', db, sa + 0x40), struct.unpack_from('<3f', db, sa + 0x50)
                    p = (cx, cy, cz + tz)
                    set_inst(i2, p, rows, world_box(lo, hi, rows, p))
                    insts.append(i2)
            say(f'shortcut blocked at {c[0]:.0f}, {c[1]:.0f}: a {L:.1f}-unit barrier ({nslots} pieces x {len(slot)}), walls {height:.1f} high')
    polys = [p for i, p in enumerate(polys) if i not in drop] + walls_new
    # walls where the cars drive: the AI's racing lines (stitch_routes.py, from the start every way they can go, joins
    # included) cross no infinitely high wall - the old route closures at the joins (the lead cut them by hand in the
    # editor, 2026-11-22: the coarse lap line missed them); each crossed wall cut back 8 units either side of the line
    import stitch_routes
    dgrid = Grid(dpolys)

    def in_donor_road(p):
        (x0, y0), (x1, y1) = wall_seg(p)
        L = math.hypot(x1 - x0, y1 - y0) or 1
        nx, ny = -(y1 - y0) / L * 1.5, (x1 - x0) / L * 1.5
        mx, my = (x0 + x1) / 2, (y0 + y1) / 2
        return dgrid.ground_at(mx + nx, my + ny) is not None and dgrid.ground_at(mx - nx, my - ny) is not None
    cut_n = cut_j = cut_l = 0

    def in_any_ground(x, y):
        return bgrid.ground_at(x, y) is not None or dgrid.ground_at(x, y) is not None
    for _round in range(4):  # (again with the lanes as the traffic will lie: kept clear of the walls left)
        tall = [wall_seg(p) for p in polys if is_wall(p) and p[3] & 4]
        drive, joins, lanes = stitch_routes.build(db, dd, top, R, lap + [lap[0]], dist + [total], leg, tall, segments=True)
        polys, a1 = clip_walls(polys, drive)
        polys, a2 = clip_walls(polys, joins, 4.0, any_wall=True)  # (the joins: no wall of any height across them)
        polys, a3 = clip_walls(polys, lanes, 4.0, only=in_donor_road)
        # (H112: and any wall, of any height, standing on road on both sides at a lane's own height - Rocky Canyons' old
        # closure stub at its start, (1596, -1446) .. (1593, -1460), stood in the with-the-race lane: the traffic hit it
        # and left their lane, the AI stuck on it; road edges (ground one side) and walls on a bridge above stay)
        lane_z = {}
        for seg in lanes:
            for q in seg:
                lane_z.setdefault((int(q[0] // 32), int(q[1] // 32)), []).append(q)

        def in_road_at_lane(p):
            v = poly_verts(p)
            zb = min(q[2] for q in v)
            (x0, y0), (x1, y1) = wall_seg(p)
            L = math.hypot(x1 - x0, y1 - y0) or 1
            nx, ny = -(y1 - y0) / L * 1.5, (x1 - x0) / L * 1.5
            mx, my = (x0 + x1) / 2, (y0 + y1) / 2
            near = [q for i in range(int(mx // 32) - 1, int(mx // 32) + 2) for j in range(int(my // 32) - 1, int(my // 32) + 2)
                    for q in lane_z.get((i, j), ()) if math.hypot(q[0] - mx, q[1] - my) < 20 and abs(q[2] - zb) < 4]
            if not near:
                return False
            side = [bgrid.ground_at(mx + sx, my + sy, zb) is not None or dgrid.ground_at(mx + sx, my + sy, zb) is not None
                    for sx, sy in ((nx, ny), (-nx, -ny))]
            return all(side)
        polys, a5 = clip_walls(polys, lanes, 4.0, any_wall=True, only=in_road_at_lane)
        a3 += a5
        a4 = 0
        if R.get('drive_on_past_base_end'):
            # at the hairpin's top: the base's route-edge walls (invisible, infinitely high) that any driving line crosses,
            # with road both sides (Rocky Canyons' edge between its dead-end arm and Wild Water's road it merges into)
            segs = [sg for sg in R['_line_segs'] if math.dist(sg[0], base_pts[-1]) < 2 * R.get('join_radius', 80)]
            keep = []
            for p in polys:
                if is_wall(p) and p[3] & 4:
                    s0, s1 = wall_seg(p)
                    mid = ((s0[0] + s1[0]) / 2, (s0[1] + s1[1]) / 2)
                    if math.dist(mid, base_pts[-1]) < 2 * R.get('join_radius', 80) and any(crosses(s0, s1, a, b) for a, b in segs):
                        L = math.dist(s0, s1) or 1
                        nx, ny = -(s1[1] - s0[1]) / L * 1.5, (s1[0] - s0[0]) / L * 1.5
                        g1 = in_any_ground(mid[0] + nx, mid[1] + ny)
                        g2 = in_any_ground(mid[0] - nx, mid[1] - ny)
                        if g1 and g2:
                            a4 += 1
                            continue
                keep.append(p)
            polys = keep
            cut_l += a4
        cut_n, cut_j, cut_l = cut_n + a1, cut_j + a2, cut_l + a3
        if not a1 + a2 + a3 + a4:
            break
    # (the traffic lanes: closure pieces standing in the donor's road, its ground on both sides - Rocky Canyons' old
    # closure of the road west of the junction, 737 -788 .. 787 -819, the lead cut by hand - cut back too)
    say(f'walls cut back: {cut_n} across the AI\'s racing lines, {cut_j} across the joins, {cut_l} closure pieces in '
        f'the traffic lanes / route edges across the driving lines at the hairpin\'s top')
    nodes, squares, index = build_tree(polys)
    say(f'collision: {len(polys)} polygons, {len(squares)} squares, {len(nodes)} nodes, {len(index)} index entries')

    # zones: each zone's sections, both routes'
    def zones(d):
        z = {}
        for cid, o, s in tm.chunks(d):
            if cid == 0x34106:
                for k in range(s // 0x120):
                    r = bytearray(d[o + k * 0x120:o + (k + 1) * 0x120])
                    z[struct.unpack_from('<i', r, 8)[0]] = r
        return z
    zb_, zd_ = zones(db), zones(dd)
    zone_blob = bytearray()
    have_secs = set(secs_b) | set(R['donor_sections'])
    for num, r in zb_.items():
        ns = struct.unpack_from('<i', r, 0x18)[0]
        mine = list(struct.unpack_from(f'<{ns}h', r, 0x1C))
        if num in zd_:
            nd_ = struct.unpack_from('<i', zd_[num], 0x18)[0]
            for s in struct.unpack_from(f'<{nd_}h', zd_[num], 0x1C):
                if s not in mine and (s in have_secs or s >= 100):
                    mine.append(s)
        assert len(mine) <= 64
        struct.pack_into('<i', r, 0x18, len(mine))
        struct.pack_into(f'<{len(mine)}h', r, 0x1C, *mine)
        zone_blob += r

    # the path: one loop, as the game's own (an extra closing point; Looping 1)
    n = len(lap)
    path_rec = struct.pack('<bbhhhfff', 0, 1, 0, n, n, 0.0, total, 1.0) + struct.pack('<4f', *lap[0], *lap[-1]) + b'\0' * 4
    pts = b''.join(struct.pack('<ffbbhhhf', x, y, 0, 0, -1, -1, -1, dist[k]) for k, (x, y) in enumerate(lap))
    pts += struct.pack('<ffbbhhhf', lap[0][0], lap[0][1], 0, 0, -1, -1, -1, 0.0)
    path_blob = struct.pack('<Ii', 0x34148, len(path_rec)) + path_rec + struct.pack('<Ii', 0x34149, len(pts)) + pts

    # markers: the base's without finish lines and splits; splits at 1/3 and 2/3 of the lap from the start line
    mk = bytearray()
    start = None
    grid, back = [], {}  # (H115: the base's forward grid; its point-to-point reverse markers, rebuilt below)
    for cid, o, s in tm.chunks(db):
        if cid == 0x34146:
            for k in range(s // 0x18):
                rec = db[o + k * 0x18:o + (k + 1) * 0x18]
                name = tm.MARKER_OF.get(struct.unpack_from('<I', rec, 8)[0], '')
                if name in ('ForwardFinishLine', 'BackwardFinishLine', 'FinishLine') or name.startswith('SplitTimeBoundary'):
                    continue
                if name == 'ForwardStartLine':
                    start = struct.unpack_from('<ff', rec, 0x10)
                if name == 'ForwardStartingPosition':
                    grid.append(bytes(rec))
                if name in ('BackwardStartLine', 'BackwardStartingPosition'):
                    back[name] = bytes(rec)
                    continue
                mk += rec
    _, k0 = poly_dist(start[0], start[1], lap, True)
    d0 = dist[k0] + math.dist(lap[k0], start)

    def at_dist(want):
        want %= total
        for k in range(n):
            a0, a1 = lap[k], lap[(k + 1) % n]
            seg = math.dist(a0, a1)
            if dist[k] <= want <= dist[k] + seg:
                t = (want - dist[k]) / seg if seg else 0
                return (a0[0] + (a1[0] - a0[0]) * t, a0[1] + (a1[1] - a0[1]) * t)
        return lap[0]
    for i, frac in ((1, 1 / 3), (2, 2 / 3)):
        x, y = at_dist(d0 + frac * total)
        mk += struct.pack('<IIIiff', 0, 0, tm.bhash(f'SplitTimeBoundary{i}'), 0, x, y)
        say(f'split {i} at {x:.0f}, {y:.0f}')

    # the reverse start (H115, the lead: a reverse race started on the base's point-to-point reverse grid): laid out as
    # EA's circuits have it (21, 22, 31, 61 ...): the BackwardStartLine ~72 units back along the lap from the
    # ForwardStartLine (just behind the forward grid's last slot), the reverse grid the forward grid's slots in reverse
    # order (the reverse pole where the forward last car stands); the game turns the cars with the race's direction
    if grid and back:
        grid.sort(key=lambda r: struct.unpack_from('<i', r, 12)[0])
        bx, by = at_dist(d0 - 72.4)
        rec = bytearray(back.get('BackwardStartLine', grid[0]))
        struct.pack_into('<Iiff', rec, 8, tm.bhash('BackwardStartLine'), 0, bx, by)
        mk += rec
        for k, f in enumerate(reversed(grid)):
            rec = bytearray(back.get('BackwardStartingPosition', f))
            struct.pack_into('<Iiff', rec, 8, tm.bhash('BackwardStartingPosition'), k, *struct.unpack_from('<ff', f, 0x10))
            mk += rec
        say(f'reverse start line at {bx:.0f}, {by:.0f} (72 back from the forward one), the reverse grid on the forward grid\'s '
            f'{len(grid)} slots')
        # (the lead 2026-12-18, Canyon Circuit II: "the car ... starts in front of the finish line") a base with one checkered strip
        # for both ways (Rocky Canyons: TRACK23_STARTLINE_FORW, ExcludeFlags 0; its own reverse start is elsewhere, with none) showed
        # it in the reverse race too, behind the reverse grid: the strip now forward only (ExcludeFlags 4, as EA's FORW strips) and a
        # copy of it at the reverse start line, turned with the road there, reverse only (8, as their BACK strips)
        strips = {nb.get(struct.unpack_from('<I', infos[struct.unpack_from('<h', i, 0xC)[0]], 0)[0], ('', 0))[0]: i for i in insts}
        fw = next((i for n_, i in strips.items() if n_.endswith('_STARTLINE_FORW')), None)
        if fw is not None and not any(n_.endswith('_STARTLINE_BACK') for n_ in strips):
            fl = struct.unpack_from('<H', fw, 0xE)[0]
            k = insts.index(fw)
            insts[k] = fw = bytearray(fw)
            struct.pack_into('<H', fw, 0xE, (fl & ~0xC) | 4)
            def heading_at(x, y):
                _, kk = poly_dist(x, y, lap, True)
                a_, b_ = lap[kk], lap[(kk + 1) % len(lap)]
                return math.atan2(b_[1] - a_[1], b_[0] - a_[0])
            fx, fy, fz = inst_pos(fw)
            turn = heading_at(bx, by) + math.pi - heading_at(fx, fy)
            ct, sn = math.cos(turn), math.sin(turn)
            rows = [[r_[0] * ct - r_[1] * sn, r_[0] * sn + r_[1] * ct, r_[2]] for r_ in inst_rows(fw)]
            bz = Grid([p_ for i_, p_ in enumerate(polys) if i_ not in drop]).ground_at(bx, by, fz, 6.0)
            bz = (bz + 0.05) if bz is not None else fz
            lo, hi = struct.unpack_from('<3h', fw, 0), struct.unpack_from('<3h', fw, 6)
            half = max(hi[0] - lo[0], hi[1] - lo[1]) / 2 + 1
            piece = bytearray(fw)
            set_inst(piece, (bx, by, bz), rows, ((bx - half, by - half, bz - 2), (bx + half, by + half, bz + 2)))
            struct.pack_into('<H', piece, 0xE, (fl & ~0xC) | 8)
            insts.append(piece)
            say(f'start strip: the base\'s one forward only; a copy at the reverse start line ({bx:.0f}, {by:.0f}, {bz:.1f}), reverse only')

    # smashable props (Smokeables, Smokeable.c): SmokeableInfo records (0x34026, 0xE0 each, 16-aligned; NameHash +0x70) and
    # one spawner table (0x34027, 8 each: info NameHash, scenery section s16, instance s16) - the base's names none of the
    # donor's sections' props (the lead's R1 23:36: the signs stood as the car drove through them). The donor's spawners on
    # sections the file has from the donor or identical in both are added; its infos those need with them
    def smoke(d):
        infos, spawners = [], []
        for cid, o, s in top(d):
            if cid == 0x34026:
                a2 = aligned(o)
                infos += [d[a2 + k * 0xE0:a2 + (k + 1) * 0xE0] for k in range((s - (a2 - o)) // 0xE0)]
            elif cid == 0x34027:
                spawners += [struct.unpack_from('<Ihh', d, o + k * 8) for k in range(s // 8)]
        return infos, spawners
    bi, bsp = smoke(db)
    di, dsp = smoke(dd)
    same_secs = {k for k in secs_b if k in secs_d and db[secs_b[k]['o']:secs_b[k]['o'] + secs_b[k]['s']] == dd[secs_d[k]['o']:secs_d[k]['o'] + secs_d[k]['s']]}
    ok_secs = same_secs | set(R['donor_sections'])
    have = {(sp[1], sp[2]) for sp in bsp}
    new_sp = [sp for sp in dsp if sp[1] in ok_secs and (sp[1], sp[2]) not in have]
    bnames = {struct.unpack_from('<I', x, 0x70)[0] for x in bi}
    need = {sp[0] for sp in new_sp} - bnames
    new_infos = [x for x in di if struct.unpack_from('<I', x, 0x70)[0] in need]
    spawners = bsp + new_sp
    say(f'smashables: route {base}\'s {len(bsp)} spawners + route {donor}\'s {len(new_sp)} (its sections here), {len(new_infos)} kinds of prop added')

    # the length on the track select (TrackInfo +0x50, miles; the game's: ~1.47 x its route's path in units - the path's
    # points cut the corners): the base's own Length for its whole path, the donor's leg at the donor's Length / path
    def table_length(n):
        g = open(os.path.join(tm.DISC, 'GLOBAL', 'GLOBALB.BUN'), 'rb').read()
        for cid, o2, s2 in tm.chunks(g):
            if cid == 0x34201:
                return struct.unpack_from('<f', g, o2 + (n - 1) * tm.ROW + 0x50)[0]
    plen = lambda p: sum(math.dist(u, v) for u, v in zip(p, p[1:]))
    leg_units = plen(lap) - plen(base_pts)
    lap_miles = table_length(base) + leg_units * table_length(donor) / plen(donor_pts)
    say(f'length: {lap_miles:.2f} (route {base}\'s {table_length(base):.2f} + its leg on route {donor}, {leg_units:.0f} units)')

    # the AI's racing routes and signposts (stitch_routes.py): the base's + the donor's along the leg, joined
    import stitch_routes
    tall_walls = [wall_seg(p) for p in polys if is_wall(p) and p[3] & 4]  # (the traffic lanes kept clear of them)
    routes_blob, signs_blob = stitch_routes.build(db, dd, top, R, lap + [lap[0]], dist + [total], leg, tall_walls)

    # the cops' chunk (stitch_cops.py, H113): the base's traps / roadblocks / landmarks + the donor's on the leg
    import stitch_cops
    lap_racing, lap_lanes = [], []
    p = 0
    while p < len(routes_blob):
        rt = stitch_routes.Route(routes_blob, p)
        if rt.type == 0:
            lap_racing += [rt.pos(i) + (struct.unpack_from('<f', rt.pts[i], 0x28)[0],) for i in range(len(rt.pts))]
        else:
            lap_lanes += [rt.pos(i) for i in range(len(rt.pts))]
        p += stitch_routes.HDR + len(rt.pts) * stitch_routes.PT
    def ahead_of_start(x, y):  # (H115: how far along the lap past the start line, forward and reverse; off the lap line)
        best = None
        for k in range(n):
            a0, a1 = lap[k], lap[(k + 1) % n]
            sx, sy = a1[0] - a0[0], a1[1] - a0[1]
            ll = sx * sx + sy * sy
            t = 0.0 if ll == 0 else max(0.0, min(1.0, ((x - a0[0]) * sx + (y - a0[1]) * sy) / ll))
            e = math.dist((x, y), (a0[0] + sx * t, a0[1] + sy * t))
            if best is None or e < best[0]:
                best = (e, dist[k] + math.sqrt(ll) * t)
        return (best[1] - d0) % total, (d0 - best[1]) % total, best[0]
    cops_blob = stitch_cops.build(db, dd, top, lap_racing, lap_lanes, R.get('_leg_backwards', False), ahead_of_start)
    import stitch_heli  # (H115: the chopper flies only over its sheet: the leg's from the donor)
    heli_blob = stitch_heli.merge(db, dd, top, [q[:2] for q in lap_racing])
    if cops_blob is not None:
        cops_blob = stitch_cops.fit_blocks(routes_blob, signs_blob, cops_blob, total)
        routes_blob = stitch_cops.number_points(routes_blob, cops_blob)

    # the in-race map: TEX<n>TRACK.BIN with TRACK<n>_MAP, and where it lies (the row below)
    import track_minimap
    mapcal = track_minimap.build(R, lap[:-1] if math.dist(lap[0], lap[-1]) < 1 else lap, a.out, start=start)

    # the file
    out = Out()
    done_tree = False
    for cid, o, s in tops_b:
        if cid in (0x34130, 0x34131, 0x34132, 0x34133):
            if done_tree:
                continue
            done_tree = True
            out.chunk(0x34130, b''.join(struct.pack('<4H', *q) for q in nodes), 0)
            out.chunk(0x34131, b''.join(struct.pack('<ffHh', *q) for q in squares), 0)
            out.chunk(0x34132, b''.join(polys), 0)
            out.chunk(0x34133, struct.pack(f'<{len(index)}H', *index), 0)
        elif cid == 0x34106:
            out.chunk(0x34106, bytes(zone_blob), 0)
        elif cid == 0x34146:
            out.chunk(0x34146, bytes(mk), 0)
        elif cid == 0x34027:
            out.chunk(0x34027, b''.join(struct.pack('<Ihh', *sp) for sp in spawners), 0)
            if new_infos:  # (a list of its own: the loader adds each 0x34026 chunk's records and links them all again)
                out.chunk(0x34026, b''.join(new_infos), 0)
        elif cid == 0x80034147:
            out.chunk(0x80034147, path_blob, 0)
        elif cid == 0x34121:
            out.chunk(0x34121, routes_blob, o % 16)
        elif cid == 0x34122:
            out.chunk(0x34122, signs_blob, o % 16)
        elif cid == 0x80034500 and cops_blob is not None:
            out.chunk(0x80034500, cops_blob, o % 16)
        elif cid == 0x80034800 and heli_blob is not None:
            out.chunk(0x80034800, heli_blob, o % 16)
        elif cid == 0x34200:
            info = bytearray(db[o:o + s])
            info[0x43] = 0  # Point2Point: a loop
            # (the game builds the in-race map from this row, not the table's: TrackMap(CurrentTrackInfo) looks up
            # TRACK<TrackNumber>_MAP and lays it by the calibration) its own number, name and map (track_minimap.py)
            name = R['name'].encode()[:31]
            info[0:32] = name + b'\0' * (32 - len(name))
            info[0x41], info[0x42] = R['number'], R['same_as']  # TrackNumber, SameAsTrackNumber (a time of day's: its layout's)
            struct.pack_into('<fff', info, 0x5C, mapcal['left'], mapcal['top'], mapcal['width'])
            # (the lead 2026-12-12) the map's start line mark across the map line at the start: +0x6A / +0x6C (track_minimap.py)
            struct.pack_into('<HH', info, 0x6A, mapcal['start_angle'], mapcal['finish_angle'])
            # its name texts (native/new_tracks.cpp answers these language ids: GetTranslatedString) and its length
            struct.pack_into('<II', info, 0x48, NAME_TEXT + 2 * R['number'], NAME_TEXT + 2 * R['number'] + 1)
            struct.pack_into('<f', info, 0x50, lap_miles)
            out.chunk(0x34200, bytes(info), o % 16)
        elif cid == 0x80034100 and secs_b.get(section(db, o, s)['num']) is s99:
            kids = []
            for c2, o2, s2 in s99['kids']:
                if c2 == 0x34101:
                    kids.append((c2, s99['header'], True))
                elif c2 == 0x34102:
                    kids.append((c2, b''.join(infos), False))
                elif c2 == 0x34103:
                    kids.append((c2, b''.join(bytes(i) for i in insts), True))
                elif c2 == 0x34104:
                    kids.append((c2, scenery_tree(insts), False))
                else:
                    kids.append((c2, db[o2:o2 + s2], False))
            out.pad_to(o % 16)
            out.chunk(0x80034100, kids_blob(kids, o % 16))
        else:
            out.raw(db, cid, o, s)
    for name in R['donor_solid_lists']:
        for cid, o, s in tops_d:
            if cid == 0x80034000 and db is not dd and dd[o + 8:o + 8 + 60].split(b'\0')[0].decode('latin1').endswith(name):
                out.raw(dd, cid, o, s)
    for num in R['donor_sections']:
        sd = secs_d[num]
        out.raw(dd, 0x80034100, sd['o'], sd['s'])
    bun = bytes(out.b)
    if R.get('reverse_lines'):  # (the reversed race's driving lines lie mirrored along a route: back at their places, reverse_line.py)
        import reverse_line
        b = bytearray(bun)
        reverse_line.restore(b, [db, tm.unpacked(donor)], say, bends=R.get('wide_bends', False))
        if R.get('forward_lines'):  # (and the forward race's on the routes turned round)
            reverse_line.restore(b, [db, tm.unpacked(donor)], say, fwd=True, bends=R.get('wide_bends', False))
        bun = bytes(b)

    # self-checks: every chunk walks, the lap and markers read back, every model of the scenery found
    back = tm.read_route(bun)
    assert len([p for p in back['points'] if p['path'] == 0]) == n + 1
    names = solid_names(bun)
    missing = set()
    for cid, o, s in tm.chunks(bun):
        if cid == 0x80034100:
            sc = section(bun, o, s)
            for x in sc.get('infos', []):
                for h in struct.unpack_from('<3I', x, 0):
                    if h and h not in names:
                        missing.add(h)
    say(f'check: {len(top(bun))} top-level chunks, {len(back["markers"])} markers, models missing: {len(missing)}')
    if missing:
        say('  missing model hashes:', ' '.join(f'{h:08X}' for h in sorted(missing)[:12]))

    os.makedirs(a.out, exist_ok=True)
    num = R['number']
    open(os.path.join(a.out, f'TRACKB{num}.BUN'), 'wb').write(bun)
    hdr = open(os.path.join(tm.DISC, 'TRACKS', f'TRACKB{base}.LZC'), 'rb').read(8)
    if a.stored:
        body, method = bun, 1
    else:
        say('compressing ...')
        body, method = lz_compress(bun), struct.unpack_from('<H', hdr, 6)[0]
    comp = hdr[:6] + struct.pack('<HII', method, len(bun), len(body) + 16) + body
    if nfs_formats.lzc_decompress(comp) != bun:
        sys.exit('the compressed file does not unpack to the file: stop')
    open(os.path.join(a.out, f'TRACKB{num}.LZC'), 'wb').write(comp)
    say(f'wrote {a.out}/TRACKB{num}.LZC ({len(comp) / 1e6:.1f} MB; {len(bun) / 1e6:.1f} MB unpacked) and .BUN')


if __name__ == '__main__':
    main()

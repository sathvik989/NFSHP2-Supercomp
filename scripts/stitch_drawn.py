#!/usr/bin/env python3
"""M-WC (the lead 2026-12-10): a new looping track whose lap is the lead's DRAWN line (the track map page's planned tracks,
track_editor/track_notes.json "planned"), built on ONE route file that has ground under (nearly) all of it. First: track 73
"Wine Country" on Mediterranean Paradise's file (33), raced as drawn (scripts/tracks/wine_country.json).

stitch_track.py (Canyon Circuit) makes "a base route forward + a donor's leg"; a drawn lap runs the location's roads in
any order and direction (Wine Country: 32 and 31 backwards, joined over a piece of 33), so here:
  - the TrackPath: the drawn line, from the start pin round, resampled (`path_step`);
  - collision: the base's, plus the ground (and road edges not across the lap) of `ground_donors` where the base has none
    under the lap; every wall standing across the lap's road out (route closures where the base's own route turns off;
    barrier walls), and the infinitely high walls the driving lines cross clipped (stitch_track.clip_walls); the base's
    barrier pieces (section 99) on the lap out. The lead places his own barriers / collision in the in-game editor;
  - the AI: ONE looping racing route (route 0) along the lap, its points copied from the location's racing routes
    (`ai_files`: their own lines, widths, offsets, speeds) wherever one runs the lap's way - forwards, or reversed as the
    game reverses a route (stitch_routes.reverse_route) - keeping to one source while it lasts; traffic: two looping routes
    (50 with the race, 60 against it) laid LANE to the right of the racing line (stitch_routes.lane_points);
  - markers: the base's without its start / finish / split / grid markers; the ForwardStartLine at the start pin, the grid
    the base's forward grid moved there (its slots in the start line's frame), the reverse start as stitch_track lays it,
    SplitTimeBoundary1 / 2 at thirds of the lap (the lead's rule);
  - cops: every location file's traps / roadblocks on the lap (within 15 of a racing point), one per place, their
    direction flipped where the lap runs their file's route backwards; the base's landmarks holding a lap point; Be A Cop
    starts as stitch_cops picks them; the roadblocks chosen and numbered by stitch_cops.fit_blocks / number_points;
  - the chopper's sheet (stitch_heli), the in-race map (track_minimap), the TrackInfo row (a loop, its own number / name /
    map / length), the scenery / zones / smashables the base's as they are (one location: one scenery).

    stitch_drawn.py scripts/tracks/wine_country.json [--out track_editor/stitched] [--stored]   (game data: never in git)
"""
import argparse
import copy
import json
import math
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import nfs_formats  # noqa: E402
import stitch_cops as sc  # noqa: E402
import reverse_line  # noqa: E402
import stitch_routes as sr  # noqa: E402
import stitch_track as st  # noqa: E402
import track_maps as tm  # noqa: E402


def say(*a):
    print('[drawn]', *a, flush=True)


def arc(pts, closed):
    d = [0.0]
    for k in range(1, len(pts)):
        d.append(d[-1] + math.dist(pts[k - 1], pts[k]))
    return d, d[-1] + (math.dist(pts[-1], pts[0]) if closed else 0.0)


def resample(loop, step):
    """a closed line (no closing point) as points every ~step, the first kept"""
    d, total = arc(loop, True)
    n = max(8, round(total / step))
    out, k = [], 0
    for m in range(n):
        want = total * m / n
        while k + 1 < len(loop) and d[k + 1] < want:
            k += 1
        a, b = loop[k], loop[(k + 1) % len(loop)]
        seg = (d[k + 1] if k + 1 < len(loop) else total) - d[k]
        t = (want - d[k]) / seg if seg else 0.0
        out.append((a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t))
    return out


def tangent(loop, k):
    a, b = loop[(k - 1) % len(loop)], loop[(k + 1) % len(loop)]
    dx, dy = b[0] - a[0], b[1] - a[1]
    L = math.hypot(dx, dy) or 1.0
    return dx / L, dy / L


class PointGrid:
    def __init__(self, items, cell=16.0):  # items: (x, y, payload)
        self.cell, self.g = cell, {}
        for it in items:
            self.g.setdefault((int(it[0] // cell), int(it[1] // cell)), []).append(it)

    def near(self, x, y, r):
        k = int(r // self.cell) + 1
        cx, cy = int(x // self.cell), int(y // self.cell)
        for i in range(cx - k, cx + k + 1):
            for j in range(cy - k, cy + k + 1):
                for it in self.g.get((i, j), ()):
                    if math.dist(it[:2], (x, y)) <= r:
                        yield it



STITCH_POINTS = set()  # (route_lap's stitch points, by id: their ground is made below)
RUN_ENDS = set()  # (route_lap's first / last 6 points of each run of a route, by id: EA's lines are not to be trusted there)
OWN_WAY = set()  # (route_lap's points of routes driven their own way round, by id: their speeds are the game's for it)
HANDOVER = set()  # (route_lap's points where one file's line hands over to another's with no stitch, by id: smoothed like one)
GUIDE_EXACT = set()  # (route_lap's points on a LINE guide, by id, with guide_exact: never centred, taken out or smoothed)
GUIDE_HEIGHTS = []  # (every LINE guide's points with their heights: the route points' level near them)
GUIDE_Z = []  # (a closed LINE guide's own points with their heights: the AI line follows it exactly)
BEACOP_OWN = []  # (`beacop_starts: "ea"`: the two start traps made, (name, x, y, forward, reverse))
START_LINES = {}  # (the new start lines: forward / backward -> ((x, y), heading)), 'width'
START_MESH = {}  # (the start line models' own long axis and length, by name hash)


def route_lap(sources, dense, dense_dist, near=25.0, min_run=15, junction=12.0, exact=frozenset(), exact_z=None, prefer=None):
    """(the lead 2026-12-10, Parkland Curve: "keep the line that the coastal parklands map uses and just stitch it to this
    ... just like how you stitched traffic routes", "just use the native lines, and edit / stitch lines") route 0 as the
    game's own route points in WHOLE RUNS: along the drawn lap, each 4-unit sample's route (a source point within `near`
    lying the lap's way; the route already followed kept while it has one), runs of one route under `min_run` samples
    dropped; each run's points from its first to its last, in the route's order (reversed copies for routes the lap drives
    backwards); where the lap jumps from one route to another that does not meet it, a straight STITCH every 8 units
    (copies of the point before, the height blended, the driving lines on the centre). Returns (points, used, 0).
    exact (Wine Country's hairpin, 2026-12-11: the turn came out of the routes' end points and one stitch point, and the
    spike rule then took it away): the dense samples lying on a LINE guide - no route is taken there, the stitch over them
    is the guide's own curve, a point at every sample at exact_z's height, not centred / smoothed afterwards.
    prefer (a label prefix, the base's "33r"): with several files' routes on one road the base's is taken when it is no
    more than 6 units further than the nearest, and a donor's route is left as soon as a base's runs within 6."""
    by_label = dict(sources)
    items = []
    for label, r in sources:
        for i in range(len(r.pts)):
            x, y = r.pos(i)
            z, dx, dy = struct.unpack_from('<3f', r.pts[i], 8)
            items.append((x, y, label, i, dx, dy, z))
    grid = PointGrid(items)
    seq, cur = [], None
    for k, (x, y) in enumerate(dense):
        if k in exact:
            seq.append(None)
            continue
        tx, ty = tangent(dense, k)
        cands = [it for it in grid.near(x, y, near) if it[4] * tx + it[5] * ty > 0.7]
        if not cands:
            seq.append(None)
            continue
        mine = [it for it in cands if it[2] == cur]
        if prefer:
            best = min(cands, key=lambda it: math.dist(it[:2], (x, y)) - (6.0 if it[2].startswith(prefer) else 0.0))
            if not mine or (not cur.startswith(prefer) and best[2].startswith(prefer) and math.dist(best[:2], (x, y)) < 6.0):
                mine = [best]
        pick = min(mine or cands, key=lambda it: math.dist(it[:2], (x, y)))
        cur = pick[2]
        seq.append((pick[2], pick[3]))
    runs = []  # [label, first sample, last sample, [indices]]
    for k, v in enumerate(seq):
        if v is None:
            continue
        if runs and runs[-1][0] == v[0] and k - runs[-1][2] <= 3:
            runs[-1][2] = k
            runs[-1][3].append(v[1])
        else:
            runs.append([v[0], k, k, [v[1]]])
    runs = [r for r in runs if r[2] - r[1] + 1 >= min_run]
    merged = []
    for r in runs:  # (one route again after a short other one: one run)
        if merged and merged[-1][0] == r[0] and r[1] - merged[-1][2] < min_run:
            merged[-1][2] = r[2]
            merged[-1][3] += r[3]
        else:
            merged.append(r)
    out, used, stitched = [], {}, 0
    N = len(dense)

    def stitch(a_pt, ka, b_pt, kb):  # (along the drawn line - the LINE guides in it - from sample ka to kb, its offset from
        # the line blended from the route point at one end to the one at the other; every 8 units)
        a0, a1 = struct.unpack_from('<3f', a_pt, 0), struct.unpack_from('<3f', b_pt, 0)
        span = (kb - ka) % N
        oa = (a0[0] - dense[ka % N][0], a0[1] - dense[ka % N][1])
        ob = (a1[0] - dense[kb % N][0], a1[1] - dense[kb % N][1])
        made = []
        for m in range(1, span):
            if (ka + m) % N in exact:  # (on a LINE guide: the guide's own point)
                x, y = dense[(ka + m) % N]
                if math.dist((x, y), a0[:2]) < 3.0 or math.dist((x, y), a1[:2]) < 3.0:
                    continue
                q = bytearray(a_pt)
                struct.pack_into('<3f', q, 0, x, y, exact_z(x, y))
                struct.pack_into('<21h', q, 0x30, *([0] * 21))
                GUIDE_EXACT.add(id(q))
                made.append(q)
                continue
            if m % 2 or m < 2 or m >= span - 1:
                continue
            f = m / span
            x, y = dense[(ka + m) % N]
            q = bytearray(a_pt)
            struct.pack_into('<3f', q, 0, x + oa[0] * (1 - f) + ob[0] * f, y + oa[1] * (1 - f) + ob[1] * f, a0[2] + (a1[2] - a0[2]) * f)
            struct.pack_into('<21h', q, 0x30, *([0] * 21))
            STITCH_POINTS.add(id(q))
            made.append(q)
        # (the 21 driving lines snapped from the route's own offsets to the centre at the guide's first point: a step
        # sideways for every car off line 0, and a false curve in the line speeds) eased over the guide's first and last
        # 6 points: from the point before's offsets to 0, and from 0 to the point after's
        ex = [q for q in made if id(q) in GUIDE_EXACT]
        oa21, ob21 = struct.unpack_from('<21h', a_pt, 0x30), struct.unpack_from('<21h', b_pt, 0x30)
        for i, q in enumerate(ex):
            wa, wb = max(0.0, 1 - (i + 1) / 7), max(0.0, 1 - (len(ex) - i) / 7)
            struct.pack_into('<21h', q, 0x30, *(int(round(oa21[c] * wa + ob21[c] * wb)) for c in range(21)))
        return made
    prev_k, last_label = None, ''
    for label, k0, k1, idx in merged:
        lo, hi = idx[0], idx[-1]
        if hi < lo:
            lo, hi = min(idx), max(idx)
        pts = [bytearray(by_label[label].pts[i]) for i in range(lo, hi + 1)]
        if not label.endswith('~'):
            OWN_WAY.update(id(q) for q in pts)
        RUN_ENDS.update(id(q) for q in pts[:6] + pts[-6:])
        if out and pts:
            a0, a1 = struct.unpack_from('<3f', out[-1], 0), struct.unpack_from('<3f', pts[0], 0)
            if math.dist(a0[:2], a1[:2]) > junction:
                out.extend(stitch(out[-1], prev_k, pts[0], k0))
                stitched += 1
            elif prefer and label.split('r')[0] != last_label.split('r')[0]:
                HANDOVER.update((id(out[-1]), id(pts[0])))  # (one file's line to another's on one road: a step sideways)
        last_label = label
        out.extend(pts)
        prev_k = k1
        used[label] = used.get(label, 0) + len(pts)
    if merged and out and math.dist(struct.unpack_from('<2f', out[-1], 0), struct.unpack_from('<2f', out[0], 0)) > junction:
        out.extend(stitch(out[-1], merged[-1][2], out[0], merged[0][1]))  # (the lap closed: the last run back to the first)
        stitched += 1
    say('racing route 0: the routes in whole runs - ' + ', '.join(f'{lb} {lo}..{hi}' for lb, lo, hi in
        ((r[0], r[3][0], r[3][-1]) for r in merged)) + f'; {stitched} stitch(es) where the lap jumps between them')
    return out, used, 0

def lap_route(sources, dense, dense_dist, z0, near=16.0, align=0.7, step=8.0, climb=4.0):
    """route 0's points along the lap: at each dense lap sample the nearest source point lying the lap's way (within near,
    its direction . the lap's > align) AT THE LAP'S HEIGHT (within climb of the last point taken: a road over or under the
    lap - a bridge, an underpass - is another road; the lead 2026-12-10: Canyon Circuit's AI took the overhead road), the
    current source kept while it has one; a point taken once, every step along the lap at most. sources: [(label,
    Route)]; z0: the ground's height at the lap's start. Returns (points, used labels with counts, samples with none)."""
    items = []
    for label, r in sources:
        for i in range(len(r.pts)):
            x, y = r.pos(i)
            z, dx, dy = struct.unpack_from('<3f', r.pts[i], 8)
            items.append((x, y, label, i, dx, dy, z))
    grid = PointGrid(items)
    by_label = dict(sources)
    out, used, cur, last_at, taken, none = [], {}, None, -1e9, set(), 0
    zc = z0
    for k, (x, y) in enumerate(dense):
        tx, ty = tangent(dense, k)
        cands = [it for it in grid.near(x, y, near) if it[4] * tx + it[5] * ty > align and abs(it[6] - zc) < climb + (dense_dist[k] - last_at) * 0.15]
        if not cands:
            none += 1
            continue
        mine = [it for it in cands if it[2] == cur]
        pick = min(mine or cands, key=lambda it: math.dist(it[:2], (x, y)))
        cur = pick[2]
        if (pick[2], pick[3]) in taken or dense_dist[k] - last_at < step:
            continue
        taken.add((pick[2], pick[3]))
        last_at, zc = dense_dist[k], pick[6]
        out.append(bytearray(by_label[pick[2]].pts[pick[3]]))
        used[pick[2]] = used.get(pick[2], 0) + 1
    return out, used, none


def build(R, a):
    num, base = R['number'], R['base']
    ed = R.get('editor_number', num)  # (a time of day's copy: the layout's editor files)
    notes = json.load(open(os.path.join(ROOT, 'track_editor', 'track_notes.json')))
    plan = next(p for p in notes['planned'] if p['name'] == R['plan'])
    line = [tuple(p) for p in plan['line']]
    if math.dist(line[0], line[-1]) < 1:
        line = line[:-1]
    if R.get('reverse'):
        line.reverse()
    # (the lead 2026-12-11: "let me put points in the track editor just like the webui as guidelines for where the main
    # road is") the track editor's LINE guides (track_editor/line<n>.txt, in the order the race drives) spliced into the
    # drawn line: each replaces the drawn line between the drawn points nearest its two ends (a guide laid the other way
    # round is turned; one whose ends are over half the lap apart is taken the short way)
    guide_file = os.path.join(ROOT, 'track_editor', f'line{ed}.txt')
    guides = []
    for ln in (open(guide_file) if os.path.exists(guide_file) else ()):
        q = ln.split()
        if len(q) >= 2 and q[0] == 'line':
            v = [float(x) for x in q[2:2 + 3 * int(q[1])]]
            guides.append([(v[k], v[k + 1], v[k + 2]) for k in range(0, len(v), 3)])
    # (the lead 2026-12-17, Parkland Curve II: "new line guide on parkland curve II for AI") an open guide laid against a closed
    # one is the REVERSED race's alone: not in the drawn line, written into its driving lines at the end (reverse_line.py)
    # (no closed guide: against the lap's way round, the drawn line - the lead lays them his way: Palm City Street 2026-12-18, his
    # 8-point guide the reversed race's, the 5-point one the forward race's.) `guides_both_ways`: the guides starting at these
    # points shape the road for both races (Palm City's two of 2026-12-11, laid before this rule), in the drawn line whatever their way
    both = [g for g in guides if any(math.dist(g[0][:2], q) < 3 for q in R.get('guides_both_ways', []))]
    rev_guides = [g for g in reverse_line.against(guides, [(q[0], q[1], 0.0) for q in line]) if g not in both]
    guides = [gd for gd in guides if gd not in rev_guides]
    for gd in guides:
        n = len(line)
        if len(gd) > 10 and math.dist(gd[0][:2], gd[-1][:2]) < 25 and sum(math.dist(gd[k][:2], gd[k + 1][:2]) for k in range(len(gd) - 1)) > 500:
            # (a closed guide - the whole lap: it IS the line; turned if laid against the drawn line's way round)
            area = lambda pl: sum(pl[k][0] * pl[(k + 1) % len(pl)][1] - pl[(k + 1) % len(pl)][0] * pl[k][1] for k in range(len(pl)))
            pts2 = [q[:2] for q in gd[:-1] if True] if math.dist(gd[0][:2], gd[-1][:2]) < 1 else [q[:2] for q in gd]
            if (area(pts2) > 0) != (area(line) > 0):
                pts2 = pts2[::-1]
            # (the lead: "my line is the centre line") a smooth curve THROUGH his points (Catmull-Rom, 8 steps a span)
            cr, m = [], len(pts2)
            for k in range(m):
                p0, p1, p2, p3 = pts2[k - 1], pts2[k], pts2[(k + 1) % m], pts2[(k + 2) % m]
                for j in range(8):
                    t = j / 8
                    cr.append(tuple(0.5 * (2 * p1[c] + (-p0[c] + p2[c]) * t + (2 * p0[c] - 5 * p1[c] + 4 * p2[c] - p3[c]) * t * t
                                           + (-p0[c] + 3 * p1[c] - 3 * p2[c] + p3[c]) * t * t * t) for c in range(2)))
            line = cr
            GUIDE_Z.extend(gd)
            GUIDE_HEIGHTS.extend(gd)
            say(f'LINE guide: the whole lap ({len(gd)} points) - the drawn line replaced by a curve through them')
            continue
        i0 = min(range(n), key=lambda i: math.dist(line[i], gd[0][:2]))
        i1 = min(range(n), key=lambda i: math.dist(line[i], gd[-1][:2]))
        if (i1 - i0) % n > n // 2:  # (laid against the race: turned)
            gd = gd[::-1]
            i0, i1 = i1, i0
        keep = [line[(i1 + 1 + k) % n] for k in range((i0 - i1 - 1) % n)]
        line = [q[:2] for q in gd] + keep
        GUIDE_HEIGHTS.extend(gd)
        say(f'LINE guide: {len(gd)} points from ({gd[0][0]:.0f}, {gd[0][1]:.0f}) to ({gd[-1][0]:.0f}, {gd[-1][1]:.0f}) put in the drawn line')
    pin = tuple(R['start'])
    k0 = min(range(len(line)), key=lambda i: math.dist(line[i], pin))
    line = line[k0:] + line[:k0]
    lap = resample(line, R.get('path_step', 60.0))
    dist, total = arc(lap, True)
    dense = resample(line, 4.0)
    dense_dist, _ = arc(dense, True)
    say(f'lap: the plan "{plan["name"]}" from the start pin ({math.dist(line[0], pin):.1f} off it), {total:.0f} units, '
        f'{len(lap)} path points')

    db = tm.unpacked(base)
    # our square rule against the game's own lists for the base's polygons: every square's list must hold at least the game's
    # (a square with an extra polygon touching it only costs a test; one missing a polygon would lose collision). Palm City's
    # files (61-65) have 1-2 squares where the game left out a triangle touching the square: accepted
    bp0, bsq0, bix0 = st.read_tree(db)
    want_sq = {(math.floor((cx - st.ORIGIN) / st.CELL), math.floor((cy - st.ORIGIN) / st.CELL)): set(bix0[f:f + n])
               for cx, cy, f, n in bsq0[1:]}
    got_sq = {}
    for i, p in enumerate(bp0):
        for c in st.cells_of(p):
            got_sq.setdefault(c, set()).add(i)
    lacking = [c for c in want_sq if not want_sq[c] <= got_sq.get(c, set())]
    extra = sum(1 for c in want_sq if got_sq.get(c) != want_sq[c]) - len(lacking)
    if lacking:
        sys.exit(f'the square rule leaves polygons out of {len(lacking)} of the game\'s squares: stop')
    if extra:
        say(f'the square rule on route {base}: {extra} square(s) with an extra polygon touching it (the game left it out): accepted')

    # ---- collision ----
    bpolys, _, _ = st.read_tree(db)
    bgrid = st.Grid(bpolys)
    gaps = [p for p in dense if bgrid.ground_at(*p) is None]
    gap_grid = PointGrid([(x, y, None) for x, y in gaps])
    say(f'route {base}\'s ground under the lap: all but {len(gaps) * 4} units')
    polys, added_g, added_w = list(bpolys), 0, 0
    lap_segs_dense = [(dense[k], dense[(k + 1) % len(dense)]) for k in range(len(dense))]
    lap_seg_grid = {}
    for s0, s1 in lap_segs_dense:
        lap_seg_grid.setdefault((int(s0[0] // 32), int(s0[1] // 32)), []).append((s0, s1))

    def crosses_lap(s0, s1):
        for i in range(int(min(s0[0], s1[0]) // 32) - 1, int(max(s0[0], s1[0]) // 32) + 2):
            for j in range(int(min(s0[1], s1[1]) // 32) - 1, int(max(s0[1], s1[1]) // 32) + 2):
                for q0, q1 in lap_seg_grid.get((i, j), ()):
                    if st.crosses(s0, s1, q0, q1):
                        return True
        return False
    grids = {base: bgrid}
    for dn in R.get('ground_donors', []):
        dpolys, _, _ = st.read_tree(tm.unpacked(dn))
        grids[dn] = st.Grid(dpolys)
        have = set(p[2:] for p in polys)
        for p in dpolys:
            if p[2:] in have:
                continue
            v = st.poly_verts(p)
            cx, cy = sum(q[0] for q in v) / len(v), sum(q[1] for q in v) / len(v)
            if not any(True for _ in gap_grid.near(cx, cy, R.get('gap_radius', 40.0))):
                continue
            if st.is_wall(p):
                if not crosses_lap(*st.wall_seg(p)):
                    polys.append(p)
                    added_w += 1
            elif bgrid.ground_at(cx, cy) is None:
                polys.append(p)
                added_g += 1
        say(f'route {dn}: {added_g} ground polygons, {added_w} road edges where route {base} has no ground under the lap')
    # (the lead's F9s 2026-12-10, Parkland Curve: roads on the lap the base MODELS but no route drives - no ground in its
    # file, and road_collision.inc builds them only from the sections loaded at the race's start) the scenery's road pieces
    # near the recipe's road points made into ground offline (scripts/road_ground.py), where the file has none
    offline_road, offline_terrain = [], []
    corridor = [q for q in gaps if all(g.ground_at(*q) is None for g in grids.values())]
    if R.get('road_points'):
        import road_ground
        rg_ground, _rg_walls, offline_road, offline_terrain, rg_pieces = road_ground.build(
            base, [tuple(q) for q in R['road_points']], R.get('road_reach', 450.0), bgrid, corridor)
        n_rg = 0
        for kind, tri in rg_ground:
            if max(q[2] for q in tri) - min(q[2] for q in tri) < 120:
                polys.append(st.encode(kind, 0, list(tri)))
                n_rg += 1
        say(f'road points: {n_rg} ground triangles from {rg_pieces} road / terrain pieces where route {base} has none; '
            f'{len(offline_road)} road triangles for the AI line; {len(offline_terrain)} of terrain under {len(corridor) * 4} units of the drawn lap with no road')
    left = sum(1 for p in gaps if all(g.ground_at(*p) is None for g in grids.values()))
    say(f'ground under the lap now: all but {left * 4} units')

    # ---- the AI ----
    ai_files = R.get('ai_files', [base])
    racing_src, traffic_tpl = [], None
    for n in ai_files:
        routes, _signs = sr.read(tm.unpacked(n), st.top)
        for rn, r in sorted(routes.items()):
            if r.type == 0:
                racing_src.append((f'{n}r{rn}', r))
                rr = copy.deepcopy(r)
                sr.reverse_route(rr)
                racing_src.append((f'{n}r{rn}~', rr))
            elif traffic_tpl is None and n == base:
                traffic_tpl = r
    if R.get('ai_line') in ('routes', 'splice'):  # (the game's routes taken whole, joined at their junctions: route_lap)
        line_files = set(str(n) for n in R.get('ai_line_files', [base]))
        # (the lead 2026-12-11, F9 at the bottom corner: the straight road beside his guide's curved one was within 25 and
        # taken) with LINE guides a route counts only where it runs within guide_near of them: the guide decides the road
        # (Wine Country 2026-12-11) guide_exact: the open LINE guides' stretches of the drawn line ARE the AI line there
        # (route_lap: exact); ai_line_files with the donors: their routes where the base has none (the base's preferred)
        exact, exact_z = frozenset(), None
        if R.get('guide_exact') and GUIDE_HEIGHTS and not GUIDE_Z:
            gseg = [(GUIDE_HEIGHTS[k], GUIDE_HEIGHTS[k + 1]) for k in range(len(GUIDE_HEIGHTS) - 1)
                    if math.dist(GUIDE_HEIGHTS[k][:2], GUIDE_HEIGHTS[k + 1][:2]) < 40.0]

            def on_seg(x, y, a, b):
                vx, vy = b[0] - a[0], b[1] - a[1]
                t = max(0.0, min(1.0, ((x - a[0]) * vx + (y - a[1]) * vy) / (vx * vx + vy * vy or 1e-9)))
                return math.hypot(x - a[0] - vx * t, y - a[1] - vy * t), a[2] + (b[2] - a[2]) * t
            exact = frozenset(k for k, (x, y) in enumerate(dense) if min(on_seg(x, y, a, b)[0] for a, b in gseg) < 0.6)
            exact_z = lambda x, y: min((on_seg(x, y, a, b) for a, b in gseg))[1]
            say(f'guide_exact: {len(exact)} of the drawn line\'s {len(dense)} samples lie on a LINE guide: the AI line is the guide there')
        pts, used, none = route_lap([(lb, r) for lb, r in racing_src if lb.split('r')[0] in line_files], dense, dense_dist,
                                    near=R.get('guide_near', 8.0) if guides else 25.0, exact=exact, exact_z=exact_z,
                                    prefer=f'{base}r' if len(line_files) > 1 and R.get('guide_exact') else None)
        if GUIDE_Z:
            # (the lead 2026-12-11: "my line is the centre line") the AI line IS the guide's curve: a point every 8 units
            # along it, each a copy of the nearest game route point (its driving lines' and road's data; offsets kept only
            # where that point lies within 3 units, else centred), its height from the ground nearest the guide's own
            srcs = [(lb, r) for lb, r in racing_src if lb.split('r')[0] in line_files]
            items = []
            for lb, r in srcs:
                for i in range(len(r.pts)):
                    x, y = r.pos(i)
                    dx, dy = struct.unpack_from('<2f', r.pts[i], 0xC)
                    items.append((x, y, lb, i, dx, dy))
            pg = PointGrid(items)
            by = dict(srcs)
            gz = PointGrid([(q[0], q[1], q[2]) for q in GUIDE_Z])
            gsurf = st.Grid(polys)
            step = 8.0
            n = max(8, int(dense_dist[-1] // step))
            new, tally = [], {}
            for m in range(n):
                k = min(range(len(dense)), key=lambda j: abs(dense_dist[j] - dense_dist[-1] * m / n)) if False else int(m * len(dense) / n)
                x, y = dense[k]
                tx, ty = tangent(dense, k)
                cands = [it for it in pg.near(x, y, 40.0) if it[4] * tx + it[5] * ty > 0.5] or [it for it in pg.near(x, y, 200.0)]
                it = min(cands, key=lambda it: math.dist(it[:2], (x, y)))
                q = bytearray(by[it[2]].pts[it[3]])
                zg = min(gz.near(x, y, 60.0), key=lambda g3: math.dist(g3[:2], (x, y)), default=None)
                z0 = zg[2] if zg else struct.unpack_from('<f', q, 8)[0]
                zz = gsurf.ground_at(x, y, z0, 6.0)
                struct.pack_into('<3f', q, 0, x, y, zz if zz is not None else z0)
                if math.dist(it[:2], (x, y)) > 3.0:
                    struct.pack_into('<21h', q, 0x30, *([0] * 21))
                new.append(q)
                tally[it[2]] = tally.get(it[2], 0) + 1
            pts = new
            STITCH_POINTS.clear()  # (route_lap's stitch points are gone: their ids - reused by these - must not mark these)
            used = tally  # (each point's template route: the game's data it carries)
            say(f'racing route 0: the LINE guide itself - {len(new)} points every {step:.0f} units along it')
        # the stitches' ground: the terrain under them (road_ground's corridor), and each stitch point at its height
        sp = [q for q in pts if id(q) in STITCH_POINTS]
        if sp:
            import road_ground
            sxy = [struct.unpack_from('<2f', q, 0) for q in sp]
            g0 = st.Grid(polys)
            sg, _w, _r, s_terrain, _n = road_ground.build(base, [sxy[0]], 0.0, g0, sxy, R.get('stitch_width', 12.0))
            for kind, tri in sg:
                if max(q[2] for q in tri) - min(q[2] for q in tri) < 120:
                    polys.append(st.encode(kind, 0, list(tri)))
            g1 = st.Grid(polys)
            lifted = 0
            for q in sp:
                x, y, z = struct.unpack_from('<3f', q, 0)
                zz = g1.ground_at(x, y, z, 15.0)
                if zz is not None:
                    struct.pack_into('<f', q, 8, zz)
                    lifted += 1
            say(f'racing route 0: the stitches\' ground - {len(sg)} terrain triangles under {len(sp)} stitch points, {lifted} set to its height')
    else:
        pts, used, none = lap_route(racing_src, dense, dense_dist, bgrid.ground_at(*dense[0]) or grids[R['ground_donors'][0]].ground_at(*dense[0]))
    say(f'racing route 0: {len(pts)} points from ' + ', '.join(f'{k} {v}' for k, v in sorted(used.items(), key=lambda kv: -kv[1]))
        + f'; lap samples with no source within 16 units the lap\'s way: {none} ({none * 4} units)')
    # (Parkland Curve: stretches no game route drives the lap's way - 83 .. 211 units with no source) filled along the drawn
    # line: points every 8 units between the two ends, each a copy of the point before the gap moved there, its height
    # blended between the ends, its driving lines on the centre (offsets 0: the source's lines belong to another road); the
    # speeds come from the curves below like every other point's
    proj_d = sr.path_distance(dense + [dense[0]], dense_dist + [dense_dist[-1] + math.dist(dense[-1], dense[0])], closed=False)
    filled, out_pts = 0, []
    for i, p0 in enumerate(pts):
        out_pts.append(p0)
        p1 = pts[(i + 1) % len(pts)]
        a0, a1 = struct.unpack_from('<2f', p0, 0), struct.unpack_from('<2f', p1, 0)
        if math.dist(a0, a1) <= 24 or R.get('ai_line') in ('routes', 'splice'):
            continue
        s0, s1 = proj_d(*a0), proj_d(*a1)
        span = (s1 - s0) % (dense_dist[-1] or 1)
        z0, z1 = struct.unpack_from('<f', p0, 8)[0], struct.unpack_from('<f', p1, 8)[0]
        n = int(span // 8)
        for m in range(1, n):
            want = (s0 + span * m / n) % dense_dist[-1]
            k = min(range(len(dense)), key=lambda j: abs(dense_dist[j] - want))
            q = bytearray(p0)
            struct.pack_into('<3f', q, 0, dense[k][0], dense[k][1], z0 + (z1 - z0) * m / n)
            struct.pack_into('<21h', q, 0x30, *([0] * 21))
            out_pts.append(q)
            filled += 1
    if filled:
        say(f'racing route 0: {filled} points filled along the drawn line where no route drives the lap\'s way')
    # (the lead's F9 2026-12-10, Parkland Curve: "the traffic doesnt line up to the new road") the filled points on the road
    # the game builds collision for at the race's start (road_collision.inc) moved to that road's MIDDLE, at its height:
    # its road triangles from the game's own guess file (track_editor/track<n>_guess.track, written by the game at a race on
    # the track: "ground <type> x y z x y z x y z", 1 / 3 road / dirt road) - across the way the lap runs, to each edge
    guess_file = os.path.join(ROOT, 'track_editor', f'track{ed}_guess.track')
    if True:  # (the road surface: also what the traffic lanes are fitted to, below)
        tris = []
        # the base file's own road ground too (Type 1 road / 3 dirt road: the roads no route drives but the file has)
        for p in bpolys:
            if not st.is_wall(p) and p[2] in (1, 2, 3, 18, 19, 21, 27, 30, 31):  # (road, dirt, dirt road, boardwalk, cobblestone, rough road, autumn road, metal grate, pothole)
                v = st.poly_verts(p)
                tris.append((v[0], v[1], v[2]))
                if len(v) == 4:
                    tris.append((v[0], v[2], v[3]))
        tris.extend(offline_road)
        tris.extend(offline_terrain)  # (the drawn lap over the hills: its ground)
        for ln in (open(guess_file) if os.path.exists(guess_file) else ()):
            q = ln.split()
            if len(q) == 11 and q[0] == 'ground' and q[1] in ('1', '2', '3'):
                v = [float(x) for x in q[2:]]
                tris.append(((v[0], v[1], v[2]), (v[3], v[4], v[5]), (v[6], v[7], v[8])))
        tgrid = {}
        for t in tris:
            for cx in range(int(min(a[0] for a in t) // 16), int(max(a[0] for a in t) // 16) + 1):
                for cy in range(int(min(a[1] for a in t) // 16), int(max(a[1] for a in t) // 16) + 1):
                    tgrid.setdefault((cx, cy), []).append(t)

        def road_z(x, y):
            for t in tgrid.get((int(x // 16), int(y // 16)), ()):
                (ax, ay, az), (bx, by, bz), (cx2, cy2, cz) = t
                den = (by - cy2) * (ax - cx2) + (cx2 - bx) * (ay - cy2)
                if abs(den) < 1e-9:
                    continue
                l0 = ((by - cy2) * (x - cx2) + (cx2 - bx) * (y - cy2)) / den
                l1 = ((cy2 - ay) * (x - cx2) + (ax - cx2) * (y - cy2)) / den
                if l0 >= -0.01 and l1 >= -0.01 and 1 - l0 - l1 >= -0.01:
                    return l0 * az + l1 * bz + (1 - l0 - l1) * cz
            return None
        search = int(R.get('road_search', 15))  # (how far across a filled point looks for its road)

        def road_zs(x, y):  # (every road level at x, y: under an overpass too)
            out = []
            for t in tgrid.get((int(x // 16), int(y // 16)), ()):
                (ax, ay, az), (bx, by, bz), (cx2, cy2, cz) = t
                den = (by - cy2) * (ax - cx2) + (cx2 - bx) * (ay - cy2)
                if abs(den) < 1e-9:
                    continue
                l0 = ((by - cy2) * (x - cx2) + (cx2 - bx) * (y - cy2)) / den
                l1 = ((cy2 - ay) * (x - cx2) + (ax - cx2) * (y - cy2)) / den
                if l0 >= -0.01 and l1 >= -0.01 and 1 - l0 - l1 >= -0.01:
                    out.append(l0 * az + l1 * bz + (1 - l0 - l1) * cz)
            return out

        # (the lead 2026-12-10, Parkland Curve: "it fixed 50% of it" - where the drawn line runs 25-50 units beside the road no
        # route drives, a filled point's search across found no road, or the wrong one) each run of filled points re-routed
        # ALONG the road surface from the source point before it to the one after: a search over a 3-unit grid of the road
        # (levels joined where within 1.5 of height), each step costing more near the road's edge (so the path keeps to the
        # middle), resampled every 8 units; a run whose ends are off the road or with no road path at most 1.3 x the drawn line's
        # length keeps the drawn line (Parkland: two places it crosses a bank between two roads - the terrain's ground above)
        import heapq
        rerouted, runs = 0, 0
        new_pts, i = [], 0
        while i < len(out_pts):
            if any(out_pts[i] is q for q in pts):
                new_pts.append(out_pts[i])
                i += 1
                continue
            j = i
            while j < len(out_pts) and not any(out_pts[j] is q for q in pts):
                j += 1
            run = out_pts[i:j]
            pa, pb = new_pts[-1] if new_pts else out_pts[-1], out_pts[j % len(out_pts)]
            A, B = struct.unpack_from('<3f', pa, 0), struct.unpack_from('<3f', pb, 0)
            path = None
            if len(run) >= 2:
                xs = [struct.unpack_from('<f', q, 0)[0] for q in run] + [A[0], B[0]]
                ys = [struct.unpack_from('<f', q, 4)[0] for q in run] + [A[1], B[1]]
                gx0, gy0, G = min(xs) - 80, min(ys) - 80, 3.0
                W, H = int((max(xs) + 80 - gx0) / G) + 1, int((max(ys) + 80 - gy0) / G) + 1
                cells = {}
                for gx in range(W):
                    for gy in range(H):
                        for zz in road_zs(gx0 + gx * G, gy0 + gy * G):
                            cells.setdefault((gx, gy), []).append(zz)
                clear = {}  # (steps to the nearest non-road cell)
                frontier = []
                for (gx, gy), zl in cells.items():
                    if any((gx + dx, gy + dy) not in cells for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1))):
                        clear[(gx, gy)] = 0
                        frontier.append((gx, gy))
                while frontier:
                    nxt = []
                    for gx, gy in frontier:
                        for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1)):
                            c = (gx + dx, gy + dy)
                            if c in cells and c not in clear:
                                clear[c] = clear[(gx, gy)] + 1
                                nxt.append(c)
                    frontier = nxt

                def node_at(P):
                    c = (round((P[0] - gx0) / G), round((P[1] - gy0) / G))
                    best = None
                    for dx in range(-3, 4):
                        for dy in range(-3, 4):
                            for k, zz in enumerate(cells.get((c[0] + dx, c[1] + dy), ())):
                                e = math.hypot(dx, dy) * G + abs(zz - P[2])
                                if abs(zz - P[2]) < 4 and (best is None or e < best[0]):
                                    best = (e, (c[0] + dx, c[1] + dy, k))
                    return best and best[1]
                n0, n1 = node_at(A), node_at(B)
                if n0 and n1:
                    gdist, prev, heap = {n0: 0.0}, {}, [(0.0, n0)]
                    goal = (B[0] - gx0) / G, (B[1] - gy0) / G
                    while heap:
                        f, u = heapq.heappop(heap)
                        if u == n1:
                            break
                        du = gdist[u]
                        if f - math.hypot(u[0] - goal[0], u[1] - goal[1]) * G > du + 1e-6:
                            continue
                        zu = cells[u[:2]][u[2]]
                        for dx in (-1, 0, 1):
                            for dy in (-1, 0, 1):
                                if dx == dy == 0:
                                    continue
                                c = (u[0] + dx, u[1] + dy)
                                for k, zz in enumerate(cells.get(c, ())):
                                    if abs(zz - zu) > 1.5:
                                        continue
                                    v = c + (k,)
                                    w = math.hypot(dx, dy) * G * (1 + 3.0 / (1 + clear.get(c, 0)))
                                    if du + w < gdist.get(v, 1e18):
                                        gdist[v], prev[v] = du + w, u
                                        heapq.heappush(heap, (du + w + math.hypot(c[0] - goal[0], c[1] - goal[1]) * G, v))
                    if n1 in prev:
                        seq, u = [], n1
                        while u != n0:
                            seq.append(u)
                            u = prev[u]
                        seq.append(n0)
                        seq = [(gx0 + v[0] * G, gy0 + v[1] * G, cells[v[:2]][v[2]]) for v in reversed(seq)]
                        L = sum(math.dist(seq[k][:2], seq[k + 1][:2]) for k in range(len(seq) - 1))
                        if L <= 1.3 * max(sum(math.dist(*pair) for pair in zip([A[:2]] + [struct.unpack_from('<2f', q, 0) for q in run], [struct.unpack_from('<2f', q, 0) for q in run] + [B[:2]])), 1.0):
                            path = (seq, L)
            if path is None:
                new_pts.extend(run)
            else:
                seq, L = path
                # smoothed (a 5-point running mean: the grid's stair steps), then every 8 units
                sm = [tuple(sum(seq[min(max(k + o, 0), len(seq) - 1)][c] for o in range(-2, 3)) / 5 for c in range(3)) for k in range(len(seq))]
                cum = [0.0]
                for k in range(1, len(sm)):
                    cum.append(cum[-1] + math.dist(sm[k - 1][:2], sm[k][:2]))
                n = max(2, round(cum[-1] / 8))
                k = 0
                for m in range(1, n):
                    want = cum[-1] * m / n
                    while k < len(cum) - 2 and cum[k + 1] < want:
                        k += 1
                    f = (want - cum[k]) / max(cum[k + 1] - cum[k], 1e-9)
                    x = sm[k][0] + (sm[k + 1][0] - sm[k][0]) * f
                    y = sm[k][1] + (sm[k + 1][1] - sm[k][1]) * f
                    zl = road_zs(x, y)
                    zr = sm[k][2] + (sm[k + 1][2] - sm[k][2]) * f
                    q = bytearray(run[0])
                    struct.pack_into('<3f', q, 0, x, y, min(zl, key=lambda zz: abs(zz - zr)) if zl else zr)
                    new_pts.append(q)
                rerouted += n - 1
                runs += 1
            i = j
        if runs:
            say(f'racing route 0: {runs} filled runs re-routed along the road ({rerouted} points)')
        out_pts = new_pts
        moved, shifts = 0, []
        for i, p0 in enumerate(out_pts):
            if not GUIDE_Z and id(p0) not in GUIDE_EXACT and (id(p0) in STITCH_POINTS or not any(p0 is q for q in pts)) and len(out_pts) > 2:  # (a LINE guide is exact: never moved)  # (filled points; the stitches: the LINE guides are only roughly on the road)
                x, y = struct.unpack_from('<2f', p0, 0)
                pa = struct.unpack_from('<2f', out_pts[i - 1], 0)
                pb = struct.unpack_from('<2f', out_pts[(i + 1) % len(out_pts)], 0)
                tx, ty = pb[0] - pa[0], pb[1] - pa[1]
                T = math.hypot(tx, ty) or 1.0
                nx, ny = -ty / T, tx / T
                if road_z(x, y) is None:  # (off the road: find it within road_search across)
                    hit = next((o for o in sorted([k * 0.5 for k in range(-2 * search, 2 * search + 1)], key=abs) if road_z(x + nx * o, y + ny * o) is not None), None)
                    if hit is None:
                        continue
                    x, y = x + nx * hit, y + ny * hit

                def edge(sgn):
                    e = 0.0
                    while e < 20 and road_z(x + nx * sgn * (e + 0.5), y + ny * sgn * (e + 0.5)) is not None:
                        e += 0.5
                    return e
                off = (edge(1) - edge(-1)) / 2
                x2, y2 = x + nx * off, y + ny * off
                z2 = road_z(x2, y2)
                if z2 is None:
                    continue
                ox, oy = struct.unpack_from('<2f', p0, 0)
                shifts.append(math.dist((ox, oy), (x2, y2)))
                struct.pack_into('<3f', p0, 0, x2, y2, z2)
                moved += 1
        if moved:
            say(f'racing route 0: {moved} filled points moved to the middle of the road the game builds there ({len(tris)} road '
                f'triangles: the base\'s road ground + {os.path.basename(guess_file)}; moved {sum(shifts) / len(shifts):.1f} on average, at most {max(shifts):.1f})')
    # (Parkland Curve 2026-12-10: where one source route hands over to the next, or a filled run joins a source, the line
    # stepped ~20 units sideways and back - a car on the AI line swerved) spikes taken out: a point where the line turns
    # more than 50 degrees with its neighbours within 40 units of each other, again until none is left
    spikes = 0
    while len(out_pts) > 8 and not GUIDE_Z:  # (a LINE guide is exact: no point taken out)
        P = [struct.unpack_from('<2f', q, 0) for q in out_pts]
        drop = None
        for k in range(len(P)):
            a0, a1, a2 = P[k - 1], P[k], P[(k + 1) % len(P)]
            h0 = math.atan2(a1[1] - a0[1], a1[0] - a0[0])
            h1 = math.atan2(a2[1] - a1[1], a2[0] - a1[0])
            if abs((h1 - h0 + math.pi) % (2 * math.pi) - math.pi) > math.radians(50) and math.dist(a0, a2) < 40 and id(out_pts[k]) not in GUIDE_EXACT:
                drop = k
                break
        if drop is None:
            break
        del out_pts[drop]
        spikes += 1
    if spikes:
        say(f'racing route 0: {spikes} spike points taken out (the line turning > 50 degrees and back)')
    # (the lead 2026-12-11, F9: "the line is still jagged") the stitches and the 3 route points either side of each
    # smoothed: 6 rounds of each point moved half way to its neighbours' middle, its height from the ground there
    near_st = set()
    for k, q in enumerate(out_pts):
        if id(q) in STITCH_POINTS or id(q) in HANDOVER:
            for o in range(-3, 4):
                near_st.add((k + o) % len(out_pts))
    if near_st and len(out_pts) > 8 and not GUIDE_Z:
        gs = st.Grid(polys)
        for _round in range(6):
            P = [struct.unpack_from('<3f', q, 0) for q in out_pts]
            for k in sorted(near_st):
                a0, a1 = P[k - 1], P[(k + 1) % len(P)]
                x = (P[k][0] + (a0[0] + a1[0]) / 2) / 2
                y = (P[k][1] + (a0[1] + a1[1]) / 2) / 2
                zz = gs.ground_at(x, y, P[k][2], 4.0)
                struct.pack_into('<3f', out_pts[k], 0, x, y, zz if zz is not None else P[k][2])
        say(f'racing route 0: {len(near_st)} points at the stitches smoothed')
    pts = out_pts
    head_src = dict(racing_src)[max(used, key=used.get)]
    r0 = copy.deepcopy(head_src)
    r0.number, r0.pts = 0, pts
    sr.fix_points(r0.pts, 0)
    # (fix_points: the direction / length / slope to the next point; the last's to the first - a loop)
    x0, y0, z0 = struct.unpack_from('<3f', r0.pts[-1], 0)
    x1, y1, z1 = struct.unpack_from('<3f', r0.pts[0], 0)
    L = math.hypot(x1 - x0, y1 - y0) or 1.0
    struct.pack_into('<f', r0.pts[-1], 0x14, L)
    struct.pack_into('<2f', r0.pts[-1], 0xC, (x1 - x0) / L, (y1 - y0) / L)
    struct.pack_into('<f', r0.pts[-1], 0x24, (z1 - z0) / L)
    if R.get('guide_min_radius') and GUIDE_EXACT:
        # (Wine Country's junction 2026-12-11: 3 of 8 cars braked to a stop in the radius-18 turn and reversed, 6-9 s. They
        # were 11-16 units INSIDE the line - passing traffic, the points' LeftWidth 16 copied from the road before - where
        # the turn left is a radius of 2: the AI stops and backs up) a LINE guide's points: the width on the inside of a
        # curve no more than its radius less `guide_min_radius` (12: the tightest corner in any of the game's 66 route
        # files), so the inner edge is still a corner the game's lines take; 0.25 a unit more per unit away from the curve
        n_ = len(r0.pts)
        P_ = [struct.unpack_from('<2f', q, 0) for q in r0.pts]
        curve = []  # (index, radius, +1 left / -1 right) of the guide's curved points (under radius 60)
        for i in range(n_):
            if id(r0.pts[i]) not in GUIDE_EXACT:
                continue
            a_, b_, c_ = P_[i - 1], P_[i], P_[(i + 1) % n_]
            cr = (b_[0] - a_[0]) * (c_[1] - b_[1]) - (b_[1] - a_[1]) * (c_[0] - b_[0])
            den = math.dist(a_, b_) * math.dist(b_, c_) * math.dist(a_, c_)
            if den > 1e-6 and abs(2 * cr / den) > 1 / 60.0:
                curve.append((i, den / abs(2 * cr), 1 if cr > 0 else -1))
        # (the next race: five cars ran 12-14 units wide round the radius-24 hairpin and stopped against the lead's barrier:
        # the points' RightWidth 14.7 was the main road's, the real room on the outside 7.5) first each side's width
        # from the place itself: the road's surface (tarmac, kerb, verge: 1 / 9 / 3 / 6) out from the line, and the first
        # wall that way less 1.5 (the built file's, but for the ones the lead cut; his own walls and barriers)
        import track_guide as tg_
        g_ = st.Grid(polys)
        his_walls, his_cuts = tg_.edits(num)

        def on_cut(a, b):  # (road_collision.inc's wall_on_cut: both ends within 1.5 of the cut's line, its stretch touched)
            for c0, c1 in his_cuts:
                dx, dy = c1[0] - c0[0], c1[1] - c0[1]
                l2 = dx * dx + dy * dy
                if l2 < 1e-4:
                    continue
                off = lambda q: abs((q[0] - c0[0]) * dy - (q[1] - c0[1]) * dx) / math.sqrt(l2)
                ua, ub = (((q[0] - c0[0]) * dx + (q[1] - c0[1]) * dy) / l2 for q in (a, b))
                if off(a) <= 1.5 and off(b) <= 1.5 and max(ua, ub) > 0 and min(ua, ub) < 1:
                    return True
            return False
        gx0, gx1 = min(P_[i][0] for i in range(n_) if id(r0.pts[i]) in GUIDE_EXACT) - 40, max(P_[i][0] for i in range(n_) if id(r0.pts[i]) in GUIDE_EXACT) + 40
        gy0, gy1 = min(P_[i][1] for i in range(n_) if id(r0.pts[i]) in GUIDE_EXACT) - 40, max(P_[i][1] for i in range(n_) if id(r0.pts[i]) in GUIDE_EXACT) + 40
        wl = [(a[:2], b[:2]) for a, b in (st.wall_seg(w) for w in polys if st.is_wall(w))
              if gx0 < a[0] < gx1 and gy0 < a[1] < gy1 and not on_cut(a[:2], b[:2])] + list(his_walls)

        def wall_room(p, nv, reach=30.0):
            best = reach
            for a, b in wl:
                ex, ey = b[0] - a[0], b[1] - a[1]
                den = nv[0] * ey - nv[1] * ex
                if abs(den) < 1e-9:
                    continue
                t = ((a[0] - p[0]) * ey - (a[1] - p[1]) * ex) / den
                u = ((a[0] - p[0]) * nv[1] - (a[1] - p[1]) * nv[0]) / den
                if 0 < t < best and 0 <= u <= 1:
                    best = t
            return best
        measured = 0
        tg_.TARMAC = (1, 9, 3, 6)
        for i in range(n_):
            if id(r0.pts[i]) not in GUIDE_EXACT:
                continue
            x, y, z = struct.unpack_from('<3f', r0.pts[i], 0)
            dx, dy = struct.unpack_from('<2f', r0.pts[i], 0xC)
            strip = tg_.strip(g_, (x, y), (dx, dy), z, reach=30.0)
            for off, nv, ground in ((0x18, (-dy, dx), -strip[0] if strip else None), (0x1C, (dy, -dx), strip[1] if strip else None)):
                w = struct.unpack_from('<f', r0.pts[i], off)[0]
                room = max(2.0, min(wall_room((x, y), nv) - 1.5, ground if ground is not None and ground > 0 else 30.0))
                if room < w and R.get('guide_widths') == 'measured':  # (off: a narrower width sends slow cars into GetUnstuck)
                    struct.pack_into('<f', r0.pts[i], off, room)
                    measured += 1
        say(f'LINE guide points: {measured} widths cut to the road and the walls at the place')
        capped = 0
        for i in range(n_):
            if id(r0.pts[i]) not in GUIDE_EXACT:
                continue
            for side, off in ((1, 0x18), (-1, 0x1C)):
                cap = min((max(2.0, rad - R['guide_min_radius']) + 0.25 * max(0.0, math.dist(P_[i], P_[j]) - 4.0)
                           for j, rad, sd in curve if sd == side and abs(j - i) < 60), default=None)
                w = struct.unpack_from('<f', r0.pts[i], off)[0]
                if cap is not None and cap < w:
                    struct.pack_into('<f', r0.pts[i], off, cap)
                    capped += 1
        say(f'LINE guide points: {capped} widths on the inside of a curve cut to its radius less {R["guide_min_radius"]:.0f}')
    # (the lead's first race 2026-12-10: the AI "smashed straight into the wall at the first sharp turn") the speeds came
    # from whichever source route ran there - at a junction one going STRAIGHT on at full speed where the lap turns (88 /s
    # into a 20-unit corner at (746, -94)). Every driving line's speeds again from the lap's own curves, with the limits
    # EA's lines use (stitch_routes.line_limits over the base's routes: cornering v^2 x curvature, braking, speeding up -
    # 90th percentiles): a cap per point from its curvature (over +-2 points, on the line's own offset path), then braking
    # back from each cap, then speeding up forward; never above the source's own speed
    lat, dec, acc = sr.line_limits(sr.read(db, st.top)[0])
    n_pts = len(r0.pts)
    cut = 0
    for k in range(21):
        path = []
        for i in range(n_pts):
            x, y = r0.pos(i)
            dx, dy = struct.unpack_from('<2f', r0.pts[i], 0xC)
            o = struct.unpack_from('<h', r0.pts[i], 0x30 + 2 * k)[0] / 256
            path.append((x + dy * o, y - dx * o))
        v = [float(r0.pts[i][0x5A + k]) for i in range(n_pts)]
        if not any(v):
            continue
        if R.get('run_end_speeds'):
            # (Wine Country 2026-12-11: the autodriven car braked to 1-5 m/s on two straights, (-222, -1383) and
            # (-593, -568)) EA's lines are per route and die away at a route's ends: route 33's r10 ends its reverse lines
            # at 30 26 21 11 6 m/s with offsets near 0 (r9's beside it: 68, 7 units left), r19 starts at 8. In the game a
            # car has changed route by then; in the lap those points are in the middle of a route. Over each run's first
            # and last 6 points the speed is at least the straight line between the points just outside them, and the
            # curve the cap sees is the centre's with the offsets led across (the cap itself still holds there)
            ends = [id(q) in RUN_ENDS for q in r0.pts]
            i = 0
            while i < n_pts:
                if not ends[i] or ends[i - 1]:
                    i += 1
                    continue
                j = i
                while j + 1 < n_pts and ends[j + 1]:
                    j += 1
                a_, b_ = i - 1, (j + 1) % n_pts  # (the points just outside the stretch)
                oa, ob = (struct.unpack_from('<h', r0.pts[m], 0x30 + 2 * k)[0] / 256 for m in (a_, b_))
                for m in range(i, j + 1):
                    f = (m - i + 1) / (j - i + 2)
                    if v[m] and v[a_] and v[b_]:
                        v[m] = max(v[m], v[a_] + (v[b_] - v[a_]) * f)
                    x, y = r0.pos(m)
                    dx, dy = struct.unpack_from('<2f', r0.pts[m], 0xC)
                    o = oa + (ob - oa) * f
                    path[m] = (x + dy * o, y - dx * o)
                i = j + 1
        seg = [math.dist(path[i], path[(i + 1) % n_pts]) or 0.1 for i in range(n_pts)]
        for i in range(n_pts):
            pa, pb, pc = path[i - 2], path[i], path[(i + 2) % n_pts]
            h0 = (pb[0] - pa[0], pb[1] - pa[1])
            h1 = (pc[0] - pb[0], pc[1] - pb[1])
            L = (math.hypot(*h0) + math.hypot(*h1)) or 1.0
            kap = abs(math.atan2(h0[0] * h1[1] - h0[1] * h1[0], h0[0] * h1[0] + h0[1] * h1[1])) / L
            if R.get('corner_speeds') == 'exact':
                # (Wine Country 2026-12-11: its cars came into the radius-11 hairpin at 41-45 and ran into the barrier)
                # the two chords' directions are the line's at their MIDDLES, L / 2 apart: the turn over L is half the
                # curvature (measured on routes 11 / 31 / 32 / 33 / 62: 0.47-0.49 of line_limits' own), the speeds
                # sqrt(2) over the game's standard. A switch: 67 / 68 were driven and signed off with the old speeds
                kap *= 2
            if R.get('corner_speeds') == 'exact' and id(r0.pts[i]) in OWN_WAY and not (R.get('run_end_speeds') and id(r0.pts[i]) in RUN_ENDS):
                continue  # (a route driven its own way: the game's speed for that corner stands; braking for ours below)
            lim = lat[k]
            if R.get('corner_speeds') == 'exact' and kap > 1.0 / R.get('tight_radius', 25.0):
                # (the second run: at the 90 % limit, 29 round the hairpin, seven of eight cars still ran into the barrier)
                # a tight corner by the game's own tight corners: on all 66 route files' lines the corners under radius 25
                # are taken at 25-33 (line 0), speed^2 x curvature 39-41 in the middle (the 90 % limit is the fast sweeps')
                lim = min(lim, R.get('tight_limit', 40.0) * lat[k] / lat[0])
            if kap > 1e-4 and v[i]:
                v[i] = min(v[i], math.sqrt(lim / kap))
        # (the AI brakes only where the bytes fall, and its PID did not hold the 90 % braking: cars were 10-25 over the
        # line at the hairpin) into a LINE guide's points the braking is the game's MIDDLE one into its slow corners
        # (guide_braking: 10 m/s2, the median of 456 steps on the 66 files; the 90 % is 23)
        soft_dec = R.get('guide_braking') if R.get('corner_speeds') == 'exact' else None
        for _ in range(2):  # (round the loop twice: the braking / speeding up carries over the start)
            soft = [False] * n_pts
            for i in range(n_pts - 1, -1, -1):
                j = (i + 1) % n_pts
                if v[i] and v[j]:
                    gentle = soft_dec and (soft[j] or id(r0.pts[j]) in GUIDE_EXACT)
                    cap = math.sqrt(v[j] ** 2 + 2 * (min(dec[k], soft_dec) if gentle else dec[k]) * seg[i])
                    if cap < v[i]:
                        v[i], soft[i] = cap, bool(gentle)
            for i in range(n_pts):
                j = (i + 1) % n_pts
                if v[i] and v[j]:
                    v[j] = min(v[j], math.sqrt(v[i] ** 2 + 2 * acc[k] * seg[i]))
        for i in range(n_pts):
            nv = max(1, min(255, int(v[i]))) if r0.pts[i][0x5A + k] else 0
            cut += nv < r0.pts[i][0x5A + k]
            r0.pts[i][0x5A + k] = nv
    say(f'line speeds from the lap\'s own curves (EA\'s limits: cornering {lat[0]:.0f}, braking {dec[0]:.1f}, speeding up '
        f'{acc[0]:.1f} for line 0): {cut} point speeds lowered over the 21 lines')
    gaps_ai = [math.dist(r0.pos(i), r0.pos((i + 1) % len(r0.pts))) for i in range(len(r0.pts))]
    say(f'racing route 0: steps {min(gaps_ai):.1f} .. {max(gaps_ai):.1f} units (the longest at point {gaps_ai.index(max(gaps_ai))})')
    # walls standing across the ROAD the lap drives - the AI line's centre (the source routes' own points: the road), NOT
    # the drawn line (it runs up to 13 units off the road and cut the game's road edges: the lead's F9s 2026-12-10, five
    # places on Wine Country with their invisible edges gone): low walls (closure / barrier pieces) out with the walls
    # chained to them across the road; infinitely high ones (route edges, closures) clipped where the centre crosses them
    road = [r0.pos(i) for i in range(len(r0.pts))]
    road_segs = [(road[k], road[(k + 1) % len(road)]) for k in range(len(road))]
    road_grid = {}
    for s0, s1 in road_segs:
        road_grid.setdefault((int(s0[0] // 32), int(s0[1] // 32)), []).append((s0, s1))

    def crosses_road(s0, s1):
        for i in range(int(min(s0[0], s1[0]) // 32) - 1, int(max(s0[0], s1[0]) // 32) + 2):
            for j in range(int(min(s0[1], s1[1]) // 32) - 1, int(max(s0[1], s1[1]) // 32) + 2):
                for q0, q1 in road_grid.get((i, j), ()):
                    if st.crosses(s0, s1, q0, q1):
                        return True
        return False
    # (the lead's race 2026-12-10: "i hit an invisible wall") an infinitely high CLOSURE across the road (the base's route
    # turning off there) only clipped 8 either side of the centre left the rest of it across the road for any car off the
    # AI's line: a wall the centre crosses and that stands ACROSS the road (crosswise to it, below) goes whole, of any
    # height, with the walls chained to it; a road's edge runs along the road and the centre does not cross it
    def crosswise(s0, s1):  # (across the road there: the road's own direction at the nearest point of its centre)
        dx, dy = s1[0] - s0[0], s1[1] - s0[1]
        L = math.hypot(dx, dy) or 1
        _, k = st.poly_dist((s0[0] + s1[0]) / 2, (s0[1] + s1[1]) / 2, road, True)
        tx, ty = road[(k + 1) % len(road)][0] - road[k][0], road[(k + 1) % len(road)][1] - road[k][1]
        T = math.hypot(tx, ty) or 1
        return abs((dx * tx + dy * ty) / (L * T)) < 0.8
    drop = set()
    for i, p in enumerate(polys):
        if st.is_wall(p) and crosses_road(*st.wall_seg(p)) and (not p[3] & 4 or crosswise(*st.wall_seg(p))):
            drop.add(i)
    seeds = len(drop)
    ends = {}
    for i, p in enumerate(polys):
        if st.is_wall(p):
            for e in st.wall_seg(p):
                ends.setdefault((round(e[0]), round(e[1])), []).append(i)
    lap_line = road

    grow = list(drop)
    while grow:
        i = grow.pop()
        for e in st.wall_seg(polys[i]):
            for dx in (-1, 0, 1):
                for dy in (-1, 0, 1):
                    for j in ends.get((round(e[0]) + dx, round(e[1]) + dy), []):
                        if j in drop or polys[j][2] != polys[i][2] or polys[j][3] != polys[i][3]:
                            continue
                        s0, s1 = st.wall_seg(polys[j])
                        if min(math.dist(s0, e), math.dist(s1, e)) > 1.5:
                            continue
                        mid = ((s0[0] + s1[0]) / 2, (s0[1] + s1[1]) / 2)
                        if st.poly_dist(mid[0], mid[1], lap_line, True)[0] < 25 and crosswise(s0, s1):
                            drop.add(j)
                            grow.append(j)
    polys = [p for i, p in enumerate(polys) if i not in drop]
    say(f'walls across the lap\'s road taken out: {seeds} crossing it, {len(drop) - seeds} chained to them')

    allr, links = {}, {}

    def chain_loop(route, pts_all, first_number, most):
        """pts_all as routes first_number.. of at most `most` points each (the game's own files: racing <= 252, traffic
        <= 630), each one's last point linked to the next one's first (always taken, its backwards twin there), the last
        route's to the first's: a loop"""
        # (the lead's Parkland race 2026-12-10 hung in AICarController::DoStickyDecisions: it walks the signposts until one
        # is ahead of the car - within half a lap (TrackPathManager::CompareDistances) - and loops for ever when none is;
        # Parkland's loops in 2 routes put every signpost at ~2 places half a lap apart) at least 4 routes a loop, so a
        # signpost (each route's end) is never more than a quarter lap ahead of any car
        k = max(4, math.ceil(len(pts_all) / most))
        size = math.ceil(len(pts_all) / k)
        numbers = []
        for j in range(k):
            r = copy.deepcopy(route)
            r.number, r.pts = first_number + j, pts_all[j * size:(j + 1) * size]
            for p in r.pts:
                p[0x6F] = r.number & 0xFF
            allr[r.number] = r
            numbers.append(r.number)
        for j, n in enumerate(numbers):
            m = numbers[(j + 1) % len(numbers)]
            links[(n, len(allr[n].pts) - 1)] = [m, 0, 2, 0]
            links[(m, 0)] = [n, len(allr[n].pts) - 1, 2, 1]
        return numbers
    splice = R.get('ai_line') == 'splice'
    if splice:
        # (the lead 2026-12-11: "let the original game's route be as it is, we just splice and edit using my lines ... leave
        # the original shortcut and etc lines as is, just edit the curve that we added. That means the south loop is gone,
        # the lines I drew for the corner is absolute, blended into the stock lines") the base's routes and signposts AS
        # THEY ARE (racing with its shortcuts, traffic), the recipe's drop_routes taken out with every link to them, and at
        # each splice [from, to] the from-route cut where it leaves the LINE guide, the guide's own points (the AI line
        # above: the curve through his points) appended up to where the to-route rejoins it, the to-route's points before
        # that cut, the two joined (always taken, the backwards twin); along the spliced points the driving lines' offsets
        # and speeds blended from the stock line at one end to the other's (speeds no faster than the guide's curves allow)
        broutes, bsigns = sr.read(db, st.top)
        allr.update(broutes)
        for rn, r in broutes.items():
            for i in range(len(r.pts)):
                if r.sign(i) != sr.NONE:
                    f = sr.sign_fields(bsigns[r.sign(i)])
                    links[(rn, i)] = [f['route'], f['point'], f['kind'], f['back'], bytes(bsigns[r.sign(i)][8:12])]
        gone = set(R.get('drop_routes', []))
        for n in gone:
            allr.pop(n, None)
        for src, l in list(links.items()):
            if src[0] in gone or l[0] in gone:
                links.pop(src)
        say(f'the base\'s routes kept as they are: {", ".join(f"r{n}" for n in sorted(allr))}; dropped: {sorted(gone)}')
        gpts = [r0.pos(i) for i in range(len(r0.pts))]
        ggrid = PointGrid([(x, y, k) for k, (x, y) in enumerate(gpts)])

        def gdist(x, y):
            best = (1e9, None)
            for it in ggrid.near(x, y, 12.0):
                k = it[2]
                for a0, a1 in ((gpts[k - 1], gpts[k]), (gpts[k], gpts[(k + 1) % len(gpts)])):
                    vx, vy = a1[0] - a0[0], a1[1] - a0[1]
                    L2 = vx * vx + vy * vy or 1e-9
                    t = max(0.0, min(1.0, ((x - a0[0]) * vx + (y - a0[1]) * vy) / L2))
                    dd = math.dist((x, y), (a0[0] + vx * t, a0[1] + vy * t))
                    if dd < best[0]:
                        best = (dd, k)
            return best
        on = R.get('splice_on', 2.5)
        for fa, tb in R.get('splices', []):
            ra, rb2 = allr[fa], allr[tb]
            ia = max(i for i in range(len(ra.pts)) if gdist(*ra.pos(i))[0] < on)
            ib = min(i for i in range(len(rb2.pts)) if gdist(*rb2.pos(i))[0] < on)
            if R.get('splice_tail'):
                # (Palm City Street: the to-route is the old road BESIDE the new one - it comes within reach of the guide here
                # and there long before it joins it) the to-route from where it is on the guide for good: back from its last
                # point on the guide while each point before is on it too (a gap of 2 points allowed)
                on_g = [gdist(*rb2.pos(i))[0] < on for i in range(len(rb2.pts))]
                ib = max(i for i in range(len(on_g)) if on_g[i])
                while ib > 0 and any(on_g[max(0, ib - 3):ib]):
                    ib -= 1
                while not on_g[ib]:
                    ib += 1
            ka, kb = gdist(*ra.pos(ia))[1], gdist(*rb2.pos(ib))[1]
            span = (kb - ka) % len(gpts)
            conn = [bytearray(r0.pts[(ka + m) % len(gpts)]) for m in range(1, span)]
            # (the guide's points up to the to-route's first kept point: any still behind it, so no gap at the hand-over)
            bx, by = rb2.pos(ib)
            bdx, bdy = struct.unpack_from('<2f', rb2.pts[ib], 0xC)
            for m in range(span, span + 3):
                gx, gy = gpts[(ka + m) % len(gpts)]
                if (gx - bx) * bdx + (gy - by) * bdy < -2.0:
                    conn.append(bytearray(r0.pts[(ka + m) % len(gpts)]))
            while conn and (struct.unpack_from('<2f', conn[-1], 0)[0] - bx) * bdx + (struct.unpack_from('<2f', conn[-1], 0)[1] - by) * bdy > -2.0:
                conn.pop()
            oa = struct.unpack_from('<21h', ra.pts[ia], 0x30)
            ob = struct.unpack_from('<21h', rb2.pts[ib], 0x30)
            sa, sb = ra.pts[ia][0x5A:0x5A + 21], rb2.pts[ib][0x5A:0x5A + 21]
            for m, q in enumerate(conn):
                t = (m + 1) / (len(conn) + 1)
                struct.pack_into('<21h', q, 0x30, *(int(round(oa[c] * (1 - t) + ob[c] * t)) for c in range(21)))
                for c in range(21):
                    blend = sa[c] * (1 - t) + sb[c] * t
                    q[0x5A + c] = int(min(blend, q[0x5A + c] or blend)) if blend else 0
                q[0x6F] = fa & 0xFF
            sr.trim_back(allr, links, fa, ia)
            sr.trim_front(allr, links, tb, ib)
            ra.pts.extend(conn)
            for k in range(max(0, ia - 1), len(ra.pts) - 1):  # (lengths / directions / slopes along the new end)
                x0, y0, z0 = struct.unpack_from('<3f', ra.pts[k], 0)
                x1, y1, z1 = struct.unpack_from('<3f', ra.pts[k + 1], 0)
                L = math.hypot(x1 - x0, y1 - y0) or 0.01
                struct.pack_into('<f', ra.pts[k], 0x14, L)
                struct.pack_into('<2f', ra.pts[k], 0xC, (x1 - x0) / L, (y1 - y0) / L)
                struct.pack_into('<f', ra.pts[k], 0x24, (z1 - z0) / L)
            links[(fa, len(ra.pts) - 1)] = [tb, 0, 2, 0, b'\0' * 4]
            links[(tb, 0)] = [fa, len(ra.pts) - 1, 2, 1, b'\0' * 4]
            say(f'splice r{fa} -> r{tb}: r{fa} cut after its point {ia}, {len(conn)} points of the guide, r{tb} from its point {ib} on '
                f'(joins {math.dist(ra.pos(ia), gpts[ka]):.1f} / {math.dist(rb2.pos(0), gpts[kb]):.1f} off the guide)')
        for r in allr.values():  # (signs written again from the links below; roadblocks / traps numbered by the cops' step)
            for q in r.pts:
                w = struct.unpack_from('<I', q, 0x2C)[0]
                struct.pack_into('<I', q, 0x2C, (w & ~0xFF & ~(0x3F << 8) & ~(0x3F << 22)) | sr.NONE | (63 << 8) | (63 << 22))
        for (rn, i), l in links.items():
            if (l[0], l[1]) not in links:
                raise SystemExit(f'[splice] r{rn}.{i} -> r{l[0]}.{l[1]}: its target has no sign: stop')
    else:
        racing_numbers = chain_loop(r0, r0.pts, 0, R.get('racing_most', 230))
        say(f'racing routes {racing_numbers[0]}..{racing_numbers[-1]}: the lap in {len(racing_numbers)} chained routes')
        if R.get('graft'):
            # (the lead 2026-12-11: "shortcuts work" on Parkland's splice - the same for the drawn tracks) every base
            # racing route (either way round) that leaves the lap and rejoins it further on: its stretch between the two
            # (a point within 8 units of the lap lying its way at each end, at least 40 % of it over 15 units off the lap,
            # the rejoin within half a lap ahead), its own number, entered from the lap half the time (sign 4) and
            # always back into the lap at its end (sign 2), each with its backwards twin
            loop = [(n, i) for n in racing_numbers for i in range(len(allr[n].pts))]
            lpos = [allr[n].pos(i) for n, i in loop]
            ldir = [struct.unpack_from('<2f', allr[n].pts[i], 0xC) for n, i in loop]
            lgrid = PointGrid([(x, y, k) for k, (x, y) in enumerate(lpos)])
            N = len(loop)

            def on_loop(x, y, dx, dy, r=8.0):
                c = [it for it in lgrid.near(x, y, r) if ldir[it[2]][0] * dx + ldir[it[2]][1] * dy > 0.7]
                return min(c, key=lambda it: math.dist(it[:2], (x, y)))[2] if c else None
            free = [n for n in range(48, 0, -1) if n not in allr]
            grafted = []
            for lb, r in racing_src:
                if lb.split('r')[0] != str(base) or len(r.pts) < 6 or not free:
                    continue
                P = [r.pos(i) for i in range(len(r.pts))]
                D = [struct.unpack_from('<2f', q, 0xC) for q in r.pts]
                hit = [on_loop(*P[i], *D[i]) for i in range(len(P))]
                offl = [not any(True for _ in lgrid.near(*P[i], 15.0)) for i in range(len(P))]
                # entry: the last on-lap point before its first off-lap run; exit: the first on-lap point after it
                k = next((i for i in range(len(P)) if offl[i]), None)
                if k is None or k == 0:
                    continue
                e = next((i for i in range(k - 1, -1, -1) if hit[i] is not None), None)
                x = next((i for i in range(k, len(P)) if hit[i] is not None), None)
                if e is None or x is None or x - e < 4 or sum(offl[e:x + 1]) < 0.4 * (x - e + 1):
                    continue
                ahead = (hit[x] - hit[e]) % N
                if ahead == 0 or ahead > N // 2:
                    continue
                if any(abs(g[1] - hit[e]) < 3 and abs(g[2] - hit[x]) < 3 for g in grafted):
                    continue  # (the same branch already: its other copy / an overlapping route)
                if GUIDE_HEIGHTS and any(math.dist(P[i], gq[:2]) < 40 for i in range(e, x + 1, 3) for gq in GUIDE_HEIGHTS):
                    continue  # (where his LINE guide sets the road the old road beside it is cut, not a shortcut - Palm City)
                if (loop[hit[e]] in links) or (loop[hit[x]] in links):
                    continue  # (a lap point holds one sign)
                rn = free.pop(0)
                g = copy.deepcopy(r)
                g.number, g.pts = rn, [bytearray(q) for q in r.pts[e:x + 1]]
                sr.fix_points(g.pts, rn)
                allr[rn] = g
                links[loop[hit[e]]] = [rn, 0, 4, 0]
                links[(rn, 0)] = [loop[hit[e]][0], loop[hit[e]][1], 2, 1]
                links[(rn, len(g.pts) - 1)] = [loop[hit[x]][0], loop[hit[x]][1], 2, 0]
                links[loop[hit[x]]] = [rn, len(g.pts) - 1, 2, 1]
                grafted.append((rn, hit[e], hit[x]))
                say(f'shortcut r{rn}: {lb} points {e}..{x} ({x - e + 1}), off the lap at lap point {hit[e]}, back on at {hit[x]} '
                    f'({ahead} lap points on)')
            say(f'shortcuts grafted onto the lap: {len(grafted)}')
    # traffic: with the race (50..) and against it (60..), LANE right of the racing line each way
    centre = [r0.pos(i) for i in range(len(r0.pts))]
    zs = [struct.unpack_from('<f', p, 8)[0] for p in r0.pts]
    # (the lead 2026-12-11, Palm City Street: "reset the cops, ai and traffic lines to the donor map") `traffic: base` - the
    # base's own traffic routes and their links as its file has them, none made along the lap
    base_traffic = splice and R.get('traffic') == 'base'
    if base_traffic:
        say(f'traffic: route {base}\'s own routes as they are ({", ".join(f"r{n}" for n in sorted(allr) if allr[n].type == 1)})')
    if splice and traffic_tpl is not None and not base_traffic:
        # (the lead 2026-12-11: "the traffic will also follow my line splice just like AI") the base's traffic routes out
        # (they only ran half the lap and turned round at the bottom corner): lanes either side of the spliced line below
        for n in [n for n, r in allr.items() if r.type == 1]:
            allr.pop(n)
        for src, l in list(links.items()):
            if src[0] >= 50 or l[0] >= 50:
                links.pop(src)
    if traffic_tpl is not None and not base_traffic:
        for number, cl, z in ((50, centre, zs), (60, centre[::-1], zs[::-1])):
            # (the lead's F9 2026-12-10, Parkland Curve: "the traffic still doesnt have the right path") a lane LANE to the
            # right of the racing line ran off a narrow road: each lane point halfway between the racing line and the
            # road's edge on its right (the road surface above: the base's road ground + the game's guess file), at most
            # LANE, at least 1.5; where no road surface is known, LANE as before
            lane = sr.lane_points(cl, z, traffic_tpl.pts[0])
            narrowed = 0
            for k, q in enumerate(lane):
                cx, cy = cl[k]
                dx, dy = struct.unpack_from('<2f', q, 0xC)
                rx, ry = dy, -dx  # (right of the way it runs)
                def rz(x, y):  # (the road at the centre's level: not a bridge or bank above / below it)
                    zl = [zz for zz in road_zs(x, y) if abs(zz - z[k]) < 3.0]
                    return min(zl, key=lambda zz: abs(zz - z[k])) if zl else None
                if rz(cx, cy) is None:
                    continue
                e = 0.0
                while e < 15 and rz(cx + rx * (e + 0.5), cy + ry * (e + 0.5)) is not None:
                    e += 0.5
                off = min(sr.LANE, max(1.5, e / 2))
                if off < sr.LANE - 0.01:
                    narrowed += 1
                zz = rz(cx + rx * off, cy + ry * off)
                struct.pack_into('<3f', q, 0, cx + rx * off, cy + ry * off, zz if zz is not None else z[k])
            say(f'traffic {number}..: {narrowed} of {len(lane)} lane points brought in from {sr.LANE} to stay on a narrower road')
            if splice or R.get('graft'):
                # (the lead's F9 2026-12-11: traffic stuck where a median starts - the lane ran into its nose) where the base's
                # own traffic runs this way within 10 units, the lane point onto its line (EA's lanes go round medians and
                # islands); our lane only where the base has none
                btr = {n: r for n, r in sr.read(db, st.top)[0].items() if r.type == 1}
                btg = PointGrid([(*btr[n].pos(i), (n, i)) for n in btr for i in range(len(btr[n].pts))])
                match = []
                for q in lane:
                    x, y, zq = struct.unpack_from('<3f', q, 0)
                    dx, dy = struct.unpack_from('<2f', q, 0xC)
                    c = [it for it in btg.near(x, y, R.get("traffic_onto", 5.0))  # (within 5: not a parallel carriageway - the lead's F9)
                         if struct.unpack_from('<2f', btr[it[2][0]].pts[it[2][1]], 0xC)[0] * dx
                         + struct.unpack_from('<2f', btr[it[2][0]].pts[it[2][1]], 0xC)[1] * dy > 0.7
                         and abs(struct.unpack_from('<f', btr[it[2][0]].pts[it[2][1]], 8)[0] - zq) < 4]
                    match.append(min(c, key=lambda it: math.dist(it[:2], (x, y)))[2] if c else None)
                # runs of lane points on one base route, its points in order: that stretch of the base's route instead
                out_l, k, onto = [], 0, 0
                while k < len(lane):
                    if match[k] is None:
                        out_l.append(lane[k])
                        k += 1
                        continue
                    n0, j = match[k][0], k
                    while j + 1 < len(lane) and match[j + 1] is not None and match[j + 1][0] == n0 and match[j + 1][1] >= match[j][1]:
                        j += 1
                    i_a, i_b = match[k][1], match[j][1]
                    ours = [struct.unpack_from('<2f', q, 0) for q in lane[k:j + 1]]
                    if j - k + 1 >= 5 and all(min(math.dist(btr[n0].pos(i), o) for o in ours) < 6.0 for i in range(i_a, i_b + 1)):
                        for i in range(i_a, i_b + 1):
                            q = bytearray(lane[k])
                            q[0:0x28] = btr[n0].pts[i][0:0x28]  # (position, direction, length, widths, slopes: the base's)
                            out_l.append(q)
                        onto += j - k + 1
                    else:
                        out_l.extend(lane[k:j + 1])
                    k = j + 1
                lane[:] = out_l
                # the hand-overs smoothed: a point turning over 25 degrees and 2 either side moved half way to its
                # neighbours' middle (height from the ground there), up to 12 rounds
                gsm = st.Grid(polys)
                for _round in range(12):
                    P = [struct.unpack_from('<3f', q, 0) for q in lane]
                    bad = set()
                    for k in range(1, len(P) - 1):
                        a0, b0, c0 = P[k - 1], P[k], P[k + 1]
                        h0 = math.atan2(b0[1] - a0[1], b0[0] - a0[0])
                        h1 = math.atan2(c0[1] - b0[1], c0[0] - b0[0])
                        if abs((h1 - h0 + math.pi) % (2 * math.pi) - math.pi) > math.radians(25):
                            bad.update(range(max(1, k - 2), min(len(P) - 1, k + 3)))
                    if not bad:
                        break
                    for k in sorted(bad):
                        x = (P[k][0] + (P[k - 1][0] + P[k + 1][0]) / 2) / 2
                        y = (P[k][1] + (P[k - 1][1] + P[k + 1][1]) / 2) / 2
                        zz = gsm.ground_at(x, y, P[k][2], 4.0)
                        struct.pack_into('<3f', lane[k], 0, x, y, zz if zz is not None else P[k][2])
                say(f'traffic {number}..: {onto} lane points on stretches of the base\'s own traffic lanes ({len(lane)} points now)')
            sr.fix_points(lane, number)
            nums = chain_loop(traffic_tpl, lane, number, R.get('traffic_most', 400))
        say(f'traffic: routes 50.. / 60.., {len(centre)} points each way, {sr.LANE} right of the racing line')
    if R.get('collision_frozen'):
        # (the lead 2026-12-11: "stop editing the barriers and collision, i already dialed that in") the collision exactly
        # as in the file he dialled in (his editor's barriers / cuts / walls load on top of it as before)
        fz = os.path.join(ROOT, R['collision_frozen'])
        polys, _, _ = st.read_tree(nfs_formats.lzc_decompress(open(fz, 'rb').read()))
        say(f'collision: as frozen in {R["collision_frozen"]} ({len(polys)} polygons), nothing changed')
        if R.get('restore_walls'):
            # (the lead 2026-12-18, Wine Country's F9s: "Two angles of collision wall gone missing ... put it back, I will edit the ones
            # across the road") the base's own walls put back round these places where the frozen file has none: the first build's
            # "walls across the lap's road" took the side walls chained to them too (the cobblestone road at (254, -379)); his cuts
            # still load on top of them in the game
            have = {}
            for p in polys:
                if st.is_wall(p):
                    a_, b_ = st.wall_seg(p)
                    have.setdefault((round((a_[0] + b_[0]) / 20), round((a_[1] + b_[1]) / 20)), []).append((a_, b_))
            def there(a_, b_):
                k = (round((a_[0] + b_[0]) / 20), round((a_[1] + b_[1]) / 20))
                for i in (-1, 0, 1):
                    for j in (-1, 0, 1):
                        for c_, e_ in have.get((k[0] + i, k[1] + j), ()):
                            if min(math.dist(a_, c_) + math.dist(b_, e_), math.dist(a_, e_) + math.dist(b_, c_)) < 3.0:
                                return True
                return False
            back = 0
            for spot in R['restore_walls']:
                sp, _, _ = st.read_tree(tm.unpacked(spot.get('from', base)))
                for p in sp:
                    if not st.is_wall(p):
                        continue
                    a_, b_ = st.wall_seg(p)
                    if math.hypot((a_[0] + b_[0]) / 2 - spot['x'], (a_[1] + b_[1]) / 2 - spot['y']) < spot['radius'] and not there(a_, b_):
                        polys.append(p)
                        back += 1
            say(f'collision: {back} of the base\'s walls put back (restore_walls)')
        if R.get('collision_reset'):
            # (the lead 2026-12-11, Palm City Street: "except for where the new road is added, reset collisions and barriers
            # to the original track") the base's own collision everywhere but within `radius` of the new road (the lap's
            # points over 8 units from every base racing route), where the frozen one (his dialled-in) stays; the base's walls
            # the lap's centre crosses crosswise (a closure across our road) left out
            rad = R['collision_reset'].get('radius', 25.0)
            bpts = [r_.pos(i) for r_ in sr.read(db, st.top)[0].values() if r_.type == 0 for i in range(len(r_.pts))]
            bgr = PointGrid([(x, y, 0) for x, y in bpts])
            # (the lead: "just graft the new road collision, i dont want the rest of the map being effected") the new road:
            # where the base's own file has no road ground under the lap (its race never drove it), and where the lap is
            # off every base route
            road_types = (1, 2, 3, 18, 19, 21, 27, 30, 31)
            def base_road_under(x, y):
                for pi_ in bgrid.cells.get((math.floor((x - st.ORIGIN) / st.CELL), math.floor((y - st.ORIGIN) / st.CELL)), []):
                    pp = bgrid.polys[pi_]
                    if not st.is_wall(pp) and pp[2] in road_types and st.ground_z(pp, x, y) is not None:
                        return True
                return False
            newroad = [q for q in road if not base_road_under(*q) or not any(True for _ in bgr.near(q[0], q[1], 8.0))]
            ngr = PointGrid([(x, y, 0) for x, y in newroad])
            def in_band(pp):
                v = st.poly_verts(pp)
                cx_, cy_ = sum(q[0] for q in v) / len(v), sum(q[1] for q in v) / len(v)
                return any(True for _ in ngr.near(cx_, cy_, rad))
            kept_base = [pp for pp in bpolys if not in_band(pp) and not (st.is_wall(pp) and crosses_road(*st.wall_seg(pp))
                                                                          and crosswise(*st.wall_seg(pp)))]
            polys = kept_base + [pp for pp in polys if in_band(pp)]
            # the new road's own ground baked in (its road / footpath pieces, where the band has none): the runtime road
            # builder is off for this track (no opened barriers in its row: it took out and lowered route walls 450 units
            # round them - the lead's fence)
            import road_ground
            if newroad:
                fg = st.Grid(polys)
                rgg, rgw, _r, _t, _n = road_ground.build(base, newroad[::4], rad + 15.0, fg, newroad, 14.0)
                n_add = 0
                for kind, tri in rgg:
                    mid = (sum(q[0] for q in tri) / 3, sum(q[1] for q in tri) / 3)
                    if max(q[2] for q in tri) - min(q[2] for q in tri) < 120 and any(True for _ in ngr.near(mid[0], mid[1], rad)):
                        polys.append(st.encode(kind, 0, list(tri)))
                        n_add += 1
                # its railings / guardrails as walls (each rail triangle's long edge, a unit under its foot to 1.5 over its
                # top; once each), only where the base has no wall along it already
                seen_w, n_w = set(), 0
                bwalls = [st.wall_seg(pp) for pp in bpolys if st.is_wall(pp)]
                bwg = PointGrid([((a_[0] + b_[0]) / 2, (a_[1] + b_[1]) / 2, 0) for a_, b_ in bwalls])
                for (P, Q, zl, zh) in rgw:
                    mid = ((P[0] + Q[0]) / 2, (P[1] + Q[1]) / 2)
                    if not any(True for _ in ngr.near(mid[0], mid[1], rad)):
                        continue
                    if math.dist(P[:2], Q[:2]) < 1.0 or crosses_road(P[:2], Q[:2]):  # (a sliver; never across the lap's road)
                        continue
                    key = (round(mid[0]), round(mid[1]), round(math.degrees(math.atan2(Q[1] - P[1], Q[0] - P[0])) % 180 / 10))
                    if key in seen_w or any(True for _ in bwg.near(mid[0], mid[1], 1.0)):
                        continue
                    seen_w.add(key)
                    polys.append(st.encode(17, 0x12, [(P[0], P[1], zl - 1), (P[0], P[1], zh + 1.5), (Q[0], Q[1], zh + 1.5), (Q[0], Q[1], zl - 1)]))
                    n_w += 1
                say(f'the new road\'s own collision: {n_add} ground triangles from its road pieces, {n_w} railing walls')
            say(f'collision reset to route {base}\'s own outside {rad:.0f} units of the new road ({len(newroad)} lap points): '
                f'{len(kept_base)} base polygons + the frozen ones in the band = {len(polys)}')
    # the infinitely high walls the road's centre crosses (route closures where the base's route turns off): clipped 8
    # either side of it (stitch_track's rule). Not the 10 driving lines nor the lanes: their offsets reach past the road's
    # edge on curves and cut the edges the lead found missing
    if not R.get('collision_frozen'):
        polys, cut = st.clip_walls(polys, road_segs)
        say(f'infinitely high walls across the road\'s centre clipped: {cut}')
    # every route point onto the final collision's ground: the nearest level within 12 of its height (a point whose height
    # came from a road over or beside the new one stood 10-16 units over it - Palm City Street's new road)
    gfin = st.Grid(polys)
    resnap = 0
    gzg = PointGrid([(q[0], q[1], q[2]) for q in GUIDE_HEIGHTS]) if GUIDE_HEIGHTS else None
    # (the lead 2026-12-11, Palm City Street: "the racer line seems to go up and down in some places not sticking to the
    # road") a point on his LINE guide (within 6 units of it) takes the guide's own height THERE - along the guide's
    # segment, not its nearest point's (10-20 units apart on a slope) - and the highest ground within 3 of it: the new road
    # has its terrain 2-4 units under the road pieces' ground, and a point within 1 of the terrain was left on it
    gsegs = [(GUIDE_HEIGHTS[k], GUIDE_HEIGHTS[k + 1]) for k in range(len(GUIDE_HEIGHTS) - 1)
             if math.dist(GUIDE_HEIGHTS[k][:2], GUIDE_HEIGHTS[k + 1][:2]) < 40.0]
    gsg = PointGrid([((a_[0] + b_[0]) / 2, (a_[1] + b_[1]) / 2, k) for k, (a_, b_) in enumerate(gsegs)], cell=32.0) if gsegs else None

    def guide_z(x, y):
        best = None
        for it in (gsg.near(x, y, 30.0) if gsg else ()):
            a_, b_ = gsegs[it[2]]
            vx, vy = b_[0] - a_[0], b_[1] - a_[1]
            t = max(0.0, min(1.0, ((x - a_[0]) * vx + (y - a_[1]) * vy) / (vx * vx + vy * vy or 1e-9)))
            dd = math.dist((x, y), (a_[0] + vx * t, a_[1] + vy * t))
            if dd < 6.0 and (best is None or dd < best[0]):
                best = (dd, a_[2] + (b_[2] - a_[2]) * t)
        return best[1] if best else None
    on_guide = 0
    moved_z = set()
    for r_ in allr.values():
        for q in r_.pts:
            x, y, z = struct.unpack_from('<3f', q, 0)
            zg = guide_z(x, y) if R.get('guide_heights') else None
            if zg is not None:
                hs = [st.ground_z(gfin.polys[i], x, y) for i in gfin.cells.get((math.floor((x - st.ORIGIN) / st.CELL), math.floor((y - st.ORIGIN) / st.CELL)), [])
                      if not st.is_wall(gfin.polys[i])]
                hs = [h for h in hs if h is not None and abs(h - zg) < 3.0]
                if hs:
                    if abs(max(hs) - z) > 0.01:
                        struct.pack_into('<f', q, 8, max(hs))
                        on_guide += 1
                        moved_z.add(id(q))
                    continue
            if gfin.ground_at(x, y, z, 1.0) is not None:
                continue
            gq = min(gzg.near(x, y, 30.0), key=lambda it: math.dist(it[:2], (x, y)), default=None) if gzg else None
            if gq is not None:  # (his guide's own height there: where he drove)
                z = gq[2]
            hs = [st.ground_z(gfin.polys[i], x, y) for i in gfin.cells.get((math.floor((x - st.ORIGIN) / st.CELL), math.floor((y - st.ORIGIN) / st.CELL)), [])
                  if not st.is_wall(gfin.polys[i])]
            hs = [h for h in hs if h is not None and abs(h - z) < 12.0]
            if hs:
                struct.pack_into('<f', q, 8, min(hs, key=lambda h: abs(h - z)))
                resnap += 1
                moved_z.add(id(q))
    # (the lead 2026-12-11, Palm City Street: "the collision is not smooth in the added road, its like the cars are jumping")
    # a point's ForwardSlope (+0x24: (the next point's height - its own) / Length, the flat distance) was written before
    # these height changes: on the new road it still held the old jumps (r4.60: slope 1.7, r4.41: -0.26 on a road
    # rising 0.06) and the AI's movers took it (the belt's frame gave a car 176 m/s at r4.5, then it flew). Set again
    # for every point whose own or next point's height moved here.
    reslope = 0
    for r_ in allr.values():
        for k in range(len(r_.pts) - 1):
            if id(r_.pts[k]) not in moved_z and id(r_.pts[k + 1]) not in moved_z:
                continue
            a_, b_ = struct.unpack_from('<3f', r_.pts[k], 0), struct.unpack_from('<3f', r_.pts[k + 1], 0)
            L = math.hypot(b_[0] - a_[0], b_[1] - a_[1])  # (Length is the flat distance: route 62's r4, all 97 points, 0.0000 off)
            if L > 1e-3:
                struct.pack_into('<f', r_.pts[k], 0x24, (b_[2] - a_[2]) / L)
                reslope += 1
    say(f'route points set onto the final ground: {resnap}; ForwardSlope set again after the height changes: {reslope}')
    say(f'route points on a LINE guide set to the road at the guide\'s height: {on_guide}')
    # (the lead 2026-12-11, Palm City Street: "the collision is not smooth in the added road, its like the cars are jumping")
    # TopologyCoordinate::GetElevation (release 0x152070) takes the FIRST polygon of its list that holds the point with a
    # height under the asked z + 1 - unless that polygon's flag bit 0 is set (file byte 3 -> TrackPolygon +10): then it
    # looks on and keeps the highest one under z + 1. The new road's ground lies 4-5 units over the base's terrain (and
    # ~30 over the land), none of it flagged (nothing was above it on the disc): a wheel on the road was given the terrain
    # below whenever that came first in the list. `stack_flags`: bit 0 set on every ground polygon with other ground more
    # than 1 unit above one of its sample points, where one of the two is not the base file's (the builder's terrain
    # under the base's own road at the new road's north end too).
    if R.get('stack_flags'):
        base_set = set(bpolys)
        gst = st.Grid(polys)
        newi = {i for i, pp in enumerate(polys) if pp not in base_set and not st.is_wall(pp)}
        n_flag = 0
        for i, pp in enumerate(polys):
            if st.is_wall(pp) or pp[3] & 1:
                continue
            V = st.poly_verts(pp)
            cx_, cy_ = sum(v[0] for v in V) / len(V), sum(v[1] for v in V) / len(V)
            pts_ = [(cx_, cy_)] + [(cx_ + (v[0] - cx_) * f, cy_ + (v[1] - cy_) * f) for v in V for f in (0.5, 0.97)] + \
                   [(cx_ + ((V[k][0] + V[(k + 1) % len(V)][0]) / 2 - cx_) * 0.97, cy_ + ((V[k][1] + V[(k + 1) % len(V)][1]) / 2 - cy_) * 0.97) for k in range(len(V))]
            under = False
            for (x, y) in pts_:
                me = st.ground_z(pp, x, y)
                if me is None:
                    continue
                for j in gst.cells.get((math.floor((x - st.ORIGIN) / st.CELL), math.floor((y - st.ORIGIN) / st.CELL)), []):
                    if j != i and (j in newi or i in newi) and not st.is_wall(polys[j]):  # (a pair the disc did not have)
                        h = st.ground_z(polys[j], x, y)
                        if h is not None and h > me + 1.0:
                            under = True
                            break
                if under:
                    break
            if under:
                polys[i] = pp[:3] + bytes([pp[3] | 1]) + pp[4:]
                n_flag += 1
        say(f'ground under the new road flagged "look on for a higher one" (flag bit 0): {n_flag} polygons')
    nodes, squares, index = st.build_tree(polys)
    say(f'collision: {len(polys)} polygons, {len(squares)} squares')

    # signposts and distances
    signs = []
    for (rn, i), l in sorted(links.items()):
        sg = bytearray(12)
        sr.set_sign(sg, l[0], l[1], l[2], l[3])
        allr[rn].pts[i][0x2C] = len(signs)
        signs.append(sg)
    proj = sr.path_distance(lap + [lap[0]], dist + [total], closed=False)
    for r in allr.values():
        for i, p in enumerate(r.pts):
            struct.pack_into('<f', p, 0x28, proj(*r.pos(i)))
    if R.get('distance_repair'):
        # (Wine Country 2026-12-11: where the lap crosses itself on a bridge - (780, 100), (254, -382) - the point over the
        # other road took THAT road's distance: 1104 -> 656 -> 1125) a racing point whose distance is not between its
        # neighbours' gets the one between them, by its lengths
        fixed = 0
        for r in allr.values():
            if r.type:
                continue
            D = [struct.unpack_from('<f', p, 0x28)[0] for p in r.pts]
            Ln = [struct.unpack_from('<f', p, 0x14)[0] for p in r.pts]
            for i in range(1, len(D) - 1):
                lo, hi = D[i - 1], D[i + 1]
                if 0 < hi - lo < 4 * (Ln[i - 1] + Ln[i]) + 10 and not (lo - 0.5 <= D[i] <= hi + 0.5):
                    D[i] = lo + (hi - lo) * Ln[i - 1] / ((Ln[i - 1] + Ln[i]) or 1.0)
                    struct.pack_into('<f', r.pts[i], 0x28, D[i])
                    fixed += 1
        say(f'distance round the track: {fixed} racing points that took another road\'s (a bridge over the lap) set between their neighbours\'')
    ZERO_AT = 0  # (the lap point the distances count from: `distance_zero_back`)
    if R.get('distance_zero_back'):
        # (the lead 2026-12-12: "apply that rubberbanding fix ... just in case we miss it"; Wine Country's AI "blasted off"
        # when its grid stood across the lap's zero line: the front row at distance 7, the rest at 13854) the distances'
        # zero is the lap's first point - the start pin - so a grid at the RACE tab's start a few units from it stands
        # ON the zero line one way or the other (measured in races: Wine Country reversed, its front row at the zero and
        # the rest at 13789..13805; Palm City Street forward, the player on it). EA's files keep the zero clear of the
        # whole start zone both ways (33: 25 units behind the last slot; 62: 376; 23: 100). `distance_zero_back`: the
        # zero moved to the lap point that many units BEHIND the start line - the TrackPath written from there (the
        # game's distance round the track is the path's: turning the route points' alone changed nothing in a race) and
        # every route point's DistanceAroundTrack turned by the same amount
        zx, zy = lap[0]
        race_file_ = os.path.join(ROOT, 'track_editor', f'race{ed}.txt')
        for ln in (open(race_file_) if os.path.exists(race_file_) else ()):
            q = ln.split()
            if len(q) >= 5 and q[0] == 'start':
                zx, zy = float(q[1]), float(q[2])
        want = (proj(zx, zy) - float(R['distance_zero_back'])) % total
        ZERO_AT = min(range(len(lap)), key=lambda k: min(abs(dist[k] - want), total - abs(dist[k] - want)))
        turn = dist[ZERO_AT]
        for r in allr.values():
            for p in r.pts:
                struct.pack_into('<f', p, 0x28, (struct.unpack_from('<f', p, 0x28)[0] - turn) % total)
        say(f'distance round the track: the zero moved to lap point {ZERO_AT}, {(proj(zx, zy) - turn) % total:.0f} units behind the '
            f'start line ({zx:.0f}, {zy:.0f}); every distance turned by {turn:.0f} of {total:.0f}')
    routes_blob = b''.join(allr[n].blob() for n in sorted(allr, key=lambda n: (allr[n].type, n)))
    signs_blob = b''.join(bytes(s) for s in signs)

    # ---- markers ----
    mk = bytearray()
    bstart, bgridpos = None, []
    for cid, o, s in tm.chunks(db):
        if cid == 0x34146:
            for k in range(s // 0x18):
                rec = db[o + k * 0x18:o + (k + 1) * 0x18]
                name = tm.MARKER_OF.get(struct.unpack_from('<I', rec, 8)[0], '')
                if name == 'ForwardStartLine':
                    bstart = bytes(rec)
                if name == 'ForwardStartingPosition':
                    bgridpos.append(bytes(rec))
                if 'StartLine' in name or 'StartingPosition' in name or 'FinishLine' in name or name.startswith('SplitTimeBoundary'):
                    continue
                mk += rec
    _, bpath = st.route_points(db)
    sx, sy = struct.unpack_from('<ff', bstart, 0x10)
    _, kb = st.poly_dist(sx, sy, bpath)
    bdx, bdy = bpath[kb + 1][0] - bpath[kb][0], bpath[kb + 1][1] - bpath[kb][1]
    L = math.hypot(bdx, bdy) or 1
    bdx, bdy = bdx / L, bdy / L
    ldx, ldy = tangent(lap, 0)
    start = lap[0]
    rec = bytearray(bstart)
    struct.pack_into('<ff', rec, 0x10, *start)
    mk += rec
    grid = []
    for g in sorted(bgridpos, key=lambda r: struct.unpack_from('<i', r, 12)[0]):
        gx, gy = struct.unpack_from('<ff', g, 0x10)
        along, right = (gx - sx) * bdx + (gy - sy) * bdy, (gx - sx) * bdy - (gy - sy) * bdx
        rec = bytearray(g)
        struct.pack_into('<ff', rec, 0x10, start[0] + ldx * along + ldy * right, start[1] + ldy * along - ldx * right)
        mk += rec
        grid.append(bytes(rec))
    say(f'start line at the pin ({start[0]:.0f}, {start[1]:.0f}), the grid: route {base}\'s {len(grid)} slots moved there')

    def at_dist(want):
        want %= total
        for k in range(len(lap)):
            a0, a1 = lap[k], lap[(k + 1) % len(lap)]
            seg = math.dist(a0, a1)
            if dist[k] <= want <= dist[k] + seg:
                t = (want - dist[k]) / seg if seg else 0
                return (a0[0] + (a1[0] - a0[0]) * t, a0[1] + (a1[1] - a0[1]) * t)
        return lap[0]
    for i, frac in ((1, 1 / 3), (2, 2 / 3)):
        x, y = at_dist(frac * total)
        mk += struct.pack('<IIIiff', 0, 0, tm.bhash(f'SplitTimeBoundary{i}'), 0, x, y)
        say(f'split {i} at {x:.0f}, {y:.0f}')
    bx, by = at_dist(-72.4)
    START_LINES['forward'] = (start, math.atan2(ldy, ldx))
    _, kbk = st.poly_dist(bx, by, lap)
    START_LINES['backward'] = ((bx, by), math.atan2(lap[kbk][1] - lap[(kbk + 1) % len(lap)][1], lap[kbk][0] - lap[(kbk + 1) % len(lap)][0]))
    race_file = os.path.join(ROOT, 'track_editor', f'race{ed}.txt')
    for ln in (open(race_file) if os.path.exists(race_file) else ()):
        q = ln.split()
        if len(q) >= 5 and q[0] == 'start':  # (the RACE tab's start: the game's start line for both ways - track_editor.cpp)
            rx, ry, ryaw = float(q[1]), float(q[2]), float(q[4])
            _, kr = st.poly_dist(rx, ry, lap)  # (the road's heading there, the way the start faces: not the RACE tab's)
            th = math.atan2(lap[(kr + 1) % len(lap)][1] - lap[kr][1], lap[(kr + 1) % len(lap)][0] - lap[kr][0])
            if math.cos(th - ryaw) < 0:
                th += math.pi
            START_LINES['forward'] = ((rx, ry), th)
            START_LINES['backward'] = ((rx, ry), th + math.pi)
            if len(q) >= 6:
                START_LINES['width'] = float(q[5])
            say(f'the start lines\' models at the RACE tab\'s start ({rx:.0f}, {ry:.0f}): race{ed}.txt')
    rec = bytearray(bstart)
    struct.pack_into('<Iiff', rec, 8, tm.bhash('BackwardStartLine'), 0, bx, by)
    mk += rec
    for k, f in enumerate(reversed(grid)):
        rec = bytearray(f)
        struct.pack_into('<Iiff', rec, 8, tm.bhash('BackwardStartingPosition'), k, *struct.unpack_from('<ff', f, 0x10))
        mk += rec

    # ---- cops ----
    lap_racing = [r0.pos(i) + (struct.unpack_from('<f', r0.pts[i], 0x28)[0],) for i in range(len(r0.pts))]
    rgrid = PointGrid([(x, y, k) for k, (x, y, _) in enumerate(lap_racing)])

    def on_lap(x, y):
        return next(iter(rgrid.near(x, y, sc.ON)), None)
    cops = {'traps': [], 'blocks': [], 'landmarks': []}
    names = set()

    def unique(raw):
        n0 = sc.name_of(raw)
        n, k = n0, 0
        while n in names:
            k += 1
            n = (n0[:13] + 'L%d' % k)[:15]
        names.add(n)
        return n.encode('latin1').ljust(16, b'\0')
    for n in [base] + [f for f in ai_files if f != base]:
        d = tm.unpacked(n)
        c = sc.read(d, st.top)
        if c is None:
            continue
        own = [(x, y, dx, dy) for _, r in sr.read(d, st.top)[0].items() if r.type == 0
               for x, y, dx, dy in ((*r.pos(i), *struct.unpack_from('<ff', r.pts[i], 0xC)) for i in range(len(r.pts)))]
        ogrid = PointGrid([(x, y, (dx, dy)) for x, y, dx, dy in own])

        def flipped(x, y):  # (the file's own route there runs against the lap?)
            hit = on_lap(x, y)
            mine = min(ogrid.near(x, y, 20.0), key=lambda it: math.dist(it[:2], (x, y)), default=None)
            if hit is None or mine is None:
                return False
            tx, ty = struct.unpack_from('<ff', r0.pts[hit[2]], 0xC)
            return mine[2][0] * tx + mine[2][1] * ty < 0
        base_cops = R.get('cops') == 'base'  # (the same word: every trap / roadblock / landmark of the base's file, as it is)
        if base_cops and n != base:
            continue
        for raw, x, y, f, r in c['traps']:
            if base_cops:
                cops['traps'].append([unique(raw), x, y, f, r])
                continue
            if on_lap(x, y) and not any(math.dist((t[1], t[2]), (x, y)) < 10 for t in cops['traps']):
                if flipped(x, y):
                    f, r = (1 if r else 0), (1 if f else 0)
                cops['traps'].append([unique(raw), x, y, f, r])
        for raw, x, y, bits in c['blocks']:
            if base_cops:
                cops['blocks'].append([unique(raw), x, y, bits])
                continue
            if on_lap(x, y) and not any(math.dist((b[1], b[2]), (x, y)) < 10 for b in cops['blocks']):
                dd = bits & 3
                if flipped(x, y) and dd in (1, 2):
                    bits = (bits & ~3) | (3 - dd)
                cops['blocks'].append([unique(raw), x, y, bits])
        if n == base:
            for m in c['landmarks']:
                nv = struct.unpack_from('<i', m, 0)[0]
                vs = struct.unpack_from('<12f', m, 4)
                poly = [(vs[2 * i], vs[2 * i + 1]) for i in range(min(nv, 6))]
                if base_cops or any(sc.inside(poly, p[0], p[1]) for p in lap_racing):
                    cops['landmarks'].append(m)
    if len(cops['traps']) > sc.MAX and R.get('cops') != 'base':
        cops['traps'].sort(key=lambda e: lap_racing[on_lap(e[1], e[2])[2]][2])
        cops['traps'] = [cops['traps'][round(k * (len(cops['traps']) - 1) / (sc.MAX - 1))] for k in range(sc.MAX)]

    def ahead_of_start(x, y):
        e, k = st.poly_dist(x, y, lap, True)
        a0, a1 = lap[k], lap[(k + 1) % len(lap)]
        seg = math.dist(a0, a1) or 1
        t = max(0.0, min(1.0, ((x - a0[0]) * (a1[0] - a0[0]) + (y - a0[1]) * (a1[1] - a0[1])) / (seg * seg)))
        s = dist[k] + seg * t
        return s % total, (-s) % total, e
    # (the lead 2026-12-12: "i need to edit the be a cop start location myself. Delete all the default ones ... i will place
    # the player cop start location myself") `beacop_starts: "editor"`: no trap is a Be A Cop start in the built file and
    # none is added - his own, set in the editor's COPS tab (cops<N>.txt, used in place of the file's at load)
    if R.get('beacop_starts') == 'editor':
        for t in cops['traps']:
            t[3] = t[4] = 0
        say('Be A Cop starts: none in the file (beacop_starts: editor) - the lead\'s, from the COPS tab')
    if R.get('beacop_starts') == 'ea':
        # (the lead 2026-12-12: "can you make them yourself given the average distance from spawn?") EA's circuits each
        # have a trap of their own for the player cop's start, by hand but to a pattern - along the lap from the start
        # line, forward 192 / 217 / 210 / 249 / 260 / 217 / 251 (routes 11, 12, 21, 31, 32, 41, 62: 228 on average), the
        # reverse way 274 / 300 / 296 / 273 / 288 / 327 / 274 (290). `beacop_starts: "ea"`: a trap of its own at those
        # two distances from the RACE tab's start line, on the road's centre (the AI line's nearest point); no other trap
        # flagged. BEACOP_OWN: the two, for the editor's cops<N>.txt (which the game loads in place of the file's)
        (sx_, sy_), _ = START_LINES.get('forward', (lap[0], 0))
        s0 = ahead_of_start(sx_, sy_)[0]
        for t in cops['traps']:
            t[3] = t[4] = 0
        for kk, nm, ahead in ((3, b'BeACopFwd', 228.0), (4, b'BeACopRev', -290.0)):
            want = at_dist(s0 + ahead)
            x, y = min(road, key=lambda q: math.dist(q, want))
            t = [unique(nm), x, y, 0, 0]
            t[kk] = 1
            cops['traps'].append(t)
            BEACOP_OWN.append((sc.name_of(t[0]), x, y, t[3], t[4]))
            say(f'Be A Cop {"forward" if kk == 3 else "reverse"} start: {sc.name_of(t[0])} at ({x:.1f}, {y:.1f}), {abs(ahead):.0f} units '
                f'{"past" if kk == 3 else "before"} the start line ({sx_:.0f}, {sy_:.0f}) along the lap (EA\'s average)')
    for kk, side in (() if R.get('beacop_starts') in ('editor', 'ea') else ((3, 0), (4, 1))):
        fits = [(abs(ahead_of_start(t[1], t[2])[side] - sc.START_AHEAD), t) for t in cops['traps']
                if 150 <= ahead_of_start(t[1], t[2])[side] <= 600 and ahead_of_start(t[1], t[2])[2] <= 15]
        pick = min(fits, key=lambda f: f[0])[1] if fits else None
        if pick is None and cops['traps'] and len(cops['traps']) < sc.MAX:
            # (the lead's track had none 150-600 past the line that way) a new trap there for it: START_AHEAD along the lap
            # that way, on the road's centre (the AI line's nearest point), as EA's circuits place theirs
            want = at_dist(sc.START_AHEAD if kk == 3 else -sc.START_AHEAD)
            x, y = min(road, key=lambda q: math.dist(q, want))
            pick = [unique(b'BeACop' + (b'Fwd' if kk == 3 else b'Rev')), x, y, 0, 0]
            cops['traps'].append(pick)
        for t in cops['traps']:
            t[kk] = 1 if t is pick else 0
        say(f'Be A Cop {"forward" if kk == 3 else "reverse"} start: ' + (f'{sc.name_of(pick[0])} ({pick[1]:.0f} {pick[2]:.0f})' if pick else
            'NONE (place one in the editor\'s COPS tab)'))
    say(f'cops: {len(cops["traps"])} traps, {len(cops["blocks"])} roadblocks, {len(cops["landmarks"])} landmarks on the lap')
    sc.BASE_COUNTS.update(blocks=0, traps=0)
    cops_blob = sc.blob(cops)
    cops_blob = sc.fit_blocks(routes_blob, signs_blob, cops_blob, total)
    routes_blob = sc.number_points(routes_blob, cops_blob)
    import stitch_heli
    heli_blob = stitch_heli.merge(db, tm.unpacked(R['donor']), st.top, [q[:2] for q in lap_racing])

    # ---- the map, the length, the file ----
    import track_minimap
    # (the map from the road - the AI line's centre - not the drawn line: it runs up to 13 units off the road, and the map
    # showed that at (-250, 1177))
    if R.get('map') == 'crop':  # (the base map's lines in and round the lap, framed on it)
        mini = None
        if R.get('map_source') == 'mini3d':  # (the track select's 3D map's roads: every road of the place, the city's too)
            import track_mini3d
            mini = track_mini3d.roads(base)[0]
        mapcal = track_minimap.build_crop(R, road, a.out, os.path.join(ROOT, 'track_editor', 'preview', f'track{num}_minimap.png'), guide=GUIDE_HEIGHTS, mini=mini)
    elif R.get('map') == 'loop':  # (a map of the lap alone, framed on it, in the base map's look)
        mapcal = track_minimap.build_loop(R, road, a.out, os.path.join(ROOT, 'track_editor', 'preview', f'track{num}_minimap.png'))
    elif R.get('map') == 'splice':  # (the base's own map: the dropped routes erased, the spliced corner drawn in)
        # (`map_cut_no_ai`, Palm City Street: the file keeps every racing route of route 62, but the race only reaches the
        # ones on its loop) the AI lines that count for the map: a racing route with a point within 12 units of the lap or
        # inside its loop (67: r1 r2 r3 r4 r10 r11 r12 r15 r25; the other 14 have none)
        lap_d = [(road[k][0] + (road[(k + 1) % len(road)][0] - road[k][0]) * j / 8, road[k][1] + (road[(k + 1) % len(road)][1] - road[k][1]) * j / 8)
                 for k in range(len(road)) for j in range(8)]
        lap_g = PointGrid([(q[0], q[1], 0) for q in lap_d])

        def in_loop(x, y):
            c = False
            for k in range(len(road)):
                (x0, y0), (x1, y1) = road[k][:2], road[(k + 1) % len(road)][:2]
                if (y0 > y) != (y1 > y) and x < x0 + (y - y0) * (x1 - x0) / (y1 - y0):
                    c = not c
            return c

        def map_route(n):
            if not R.get('map_cut_no_ai'):
                return True
            return any(any(True for _ in lap_g.near(q[0], q[1], 12.0)) or in_loop(q[0], q[1]) for q in (allr[n].pos(i) for i in range(len(allr[n].pts))))
        if R.get('map_cut_no_ai'):
            say('the map\'s AI lines: racing routes ' + ' '.join(f'r{n}' for n in sorted(allr) if allr[n].type == 0 and map_route(n)))
        b_routes = sr.read(db, st.top)[0]
        drop_n = [n for n in b_routes if b_routes[n].type == 0] if R.get('graft') else R.get('drop_routes', [])
        mapcal = track_minimap.build_splice(R, road, [[b_routes[n].pos(i) for i in range(len(b_routes[n].pts))]
                                                      for n in drop_n if n in b_routes], a.out,
                                            os.path.join(ROOT, 'track_editor', 'preview', f'track{num}_minimap.png'),
                                            [[allr[n].pos(i) for i in range(len(allr[n].pts))] for n in allr if allr[n].type == 0 and map_route(n)],
                                            [[b_routes[n].pos(i) for i in range(len(b_routes[n].pts))] for n in b_routes if b_routes[n].type == 0],
                                            start=START_LINES.get('forward'))
    else:
        mapcal = track_minimap.build(R, resample(road, R.get('path_step', 60.0)), a.out)
    g = open(os.path.join(tm.DISC, 'GLOBAL', 'GLOBALB.BUN'), 'rb').read()
    row = next(o2 for cid, o2, s2 in tm.chunks(g) if cid == 0x34201) + (base - 1) * tm.ROW
    base_miles = struct.unpack_from('<f', g, row + 0x50)[0]
    plen = sum(math.dist(u, v) for u, v in zip(bpath, bpath[1:]))
    miles = total * base_miles / plen
    say(f'length: {miles:.2f} (route {base}\'s {base_miles:.2f} for its {plen:.0f}-unit path)')

    tops_b = st.top(db)
    out = st.Out()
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
        elif cid == 0x34146:
            out.chunk(0x34146, bytes(mk), 0)
        elif cid == 0x80034147:
            n = len(lap)
            plap = lap[ZERO_AT:] + lap[:ZERO_AT]  # (`distance_zero_back`: the path from the zero's point round)
            pdist = [(dv - dist[ZERO_AT]) % total for dv in dist[ZERO_AT:] + dist[:ZERO_AT]]
            path_rec = struct.pack('<bbhhhfff', 0, 1, 0, n, n, 0.0, total, 1.0) + struct.pack('<4f', *plap[0], *plap[-1]) + b'\0' * 4
            pp = b''.join(struct.pack('<ffbbhhhf', x, y, 0, 0, -1, -1, -1, pdist[k]) for k, (x, y) in enumerate(plap))
            pp += struct.pack('<ffbbhhhf', plap[0][0], plap[0][1], 0, 0, -1, -1, -1, 0.0)
            out.chunk(0x80034147, struct.pack('<Ii', 0x34148, len(path_rec)) + path_rec + struct.pack('<Ii', 0x34149, len(pp)) + pp, 0)
        elif cid == 0x34121:
            out.chunk(0x34121, routes_blob, o % 16)
        elif cid == 0x34122:
            out.chunk(0x34122, signs_blob, o % 16)
        elif cid == 0x80034500:
            out.chunk(0x80034500, cops_blob, o % 16)
        elif cid == 0x34106 and R.get('zone_union'):
            # (the lead 2026-12-11, Wine Country: "the world in the rear view mirror is broken" - the ground gone, sky in
            # its place, at the start straight, the ramp loop, (50, -691)) the zones' visible-section lists were the
            # base's alone: what route 33's own roads show. The location's three routes share the 41 zones and the 107
            # sections, but 32 / 31 list more in 21 of them (69 sections in all: what THEIR roads see). Each zone's list:
            # the base's, then the other routes' sections it lacks (stitch_track.py does the same for its two)
            zb = bytearray(db[o:o + s])
            have = {st.section(db, o2, s2).get('num') for c2, o2, s2 in tops_b if c2 == 0x80034100}
            others = {}
            for dn in R['zone_union']:
                dd_ = tm.unpacked(dn)
                for c2, o2, s2 in tm.chunks(dd_):
                    if c2 == 0x34106:
                        for k in range(s2 // 0x120):
                            r_ = dd_[o2 + k * 0x120:o2 + (k + 1) * 0x120]
                            others.setdefault(struct.unpack_from('<i', r_, 8)[0], []).extend(
                                struct.unpack_from(f'<{struct.unpack_from("<i", r_, 0x18)[0]}h', r_, 0x1C))
            added = 0
            for k in range(s // 0x120):
                at = k * 0x120
                ns = struct.unpack_from('<i', zb, at + 0x18)[0]
                mine = list(struct.unpack_from(f'<{ns}h', zb, at + 0x1C))
                for sec in others.get(struct.unpack_from('<i', zb, at + 8)[0], ()):
                    if sec not in mine and sec in have:
                        mine.append(sec)
                        added += 1
                assert len(mine) <= 64
                struct.pack_into('<i', zb, at + 0x18, len(mine))
                struct.pack_into(f'<{len(mine)}h', zb, at + 0x1C, *mine)
            out.chunk(0x34106, bytes(zb), o % 16)
            say(f'zones: {added} sections added to the visible lists from routes {" ".join(str(d) for d in R["zone_union"])}')
        elif cid == 0x80034800 and heli_blob is not None:
            out.chunk(0x80034800, heli_blob, o % 16)
        elif cid == 0x34200:
            info = bytearray(db[o:o + s])
            info[0x43] = 0  # Point2Point: a loop
            name = R['name'].encode()[:31]
            info[0:32] = name + b'\0' * (32 - len(name))
            info[0x41], info[0x42] = num, R.get('same_as', num)  # TrackNumber, SameAsTrackNumber (a time of day's: its layout's)
            if R.get('same_as'):
                info[0x44:0x46] = db[o + 0x44:o + 0x46]  # (TimeOfDay: the copy's base's own, as read)
            struct.pack_into('<fff', info, 0x5C, mapcal['left'], mapcal['top'], mapcal['width'])
            # (the lead 2026-12-12: "the start line needs to be perpendicular to the map line at its placement point") the
            # map's start line mark: TrackMap::Render turns it by THIS row's +0x6A TrackMapStartLineAngle (+0x6C the
            # finish line's) - the loaded track file's own TrackInfo, not the track table's row (tried there first: no
            # change, the map's CurrentTrack is this copy) - track_minimap.py's, the map line's direction at our start
            struct.pack_into('<HH', info, 0x6A, mapcal['start_angle'], mapcal['finish_angle'])
            struct.pack_into('<II', info, 0x48, st.NAME_TEXT + 2 * num, st.NAME_TEXT + 2 * num + 1)
            struct.pack_into('<f', info, 0x50, miles)
            out.chunk(0x34200, bytes(info), o % 16)
        elif cid == 0x80034100 and st.section(db, o, s).get('num') == 99:
            s99 = st.section(db, o, s)
            nb = st.solid_names(db)
            insts = []
            gone = 0
            for inst in s99['insts']:
                h = struct.unpack_from('<I', s99['infos'][struct.unpack_from('<h', inst, 0xC)[0]], 0)[0]
                x, y, _ = st.inst_pos(inst)
                on_line = R.get('drop_barriers_on_line') and nb.get(h, ('', 0))[0].startswith(st.BARRIER) and st.poly_dist(x, y, road, True)[0] < R['drop_barriers_on_line']
                if on_line or (not R.get('keep_barriers') and nb.get(h, ('', 0))[0].startswith(st.BARRIER) and st.poly_dist(x, y, dense, True)[0] < 12):  # (keep_barriers: the lead's Parkland - a V barrier lost half; drop_barriers_on_line: a closure's pieces standing on the AI line)
                    gone += 1
                    continue
                nm = nb.get(h, ('', 0))[0]
                if nm.endswith(('_STARTLINE_FORW', '_STARTLINE_BACK')) and START_LINES:
                    # (the lead 2026-12-11: "the start line has the checkered flag automatically set there"; then: "cut and
                    # not positioned according to the road") the base's checkered strip (a flat strip ~10 units long,
                    # centred on its origin) turned so its long side lies across the road at the new start (its own axis
                    # from its mesh), as many side by side as span the road (the RACE tab's start width, else 24), each
                    # on the ground at its place and rolled to the road's slope; one per race direction (ExcludeFlags)
                    fwd = nm.endswith('_FORW')
                    (nx, ny), nh = START_LINES['forward' if fwd else 'backward']
                    width = START_LINES.get('width', 24.0)
                    mesh = START_MESH.get(h)
                    if mesh is None:
                        import nfs_models
                        for sol in nfs_models.solids(db):
                            if nfs_models.SOLID_HDR in sol and struct.unpack_from('<I', db, nfs_models.aligned(sol[nfs_models.SOLID_HDR][0]) + 8)[0] == h:
                                V = [v for sp in nfs_models.decode_solid(db, sol)['strips'] for v in sp['pos']]
                                mx, my = sum(v[0] for v in V) / len(V), sum(v[1] for v in V) / len(V)
                                cxx = sum((v[0] - mx) ** 2 for v in V); cyy = sum((v[1] - my) ** 2 for v in V)
                                cxy = sum((v[0] - mx) * (v[1] - my) for v in V)
                                ang = 0.5 * math.atan2(2 * cxy, cxx - cyy)
                                long_ = max(v[0] * math.cos(ang) + v[1] * math.sin(ang) for v in V) - min(v[0] * math.cos(ang) + v[1] * math.sin(ang) for v in V)
                                mesh = START_MESH[h] = (ang, long_)
                                break
                    ang, long_ = mesh if mesh else (0.0, 10.0)
                    rows = st.inst_rows(inst)
                    oang = ang + math.atan2(rows[0][1], rows[0][0])  # (its long axis in the world as placed)
                    da = (nh + math.pi / 2) - oang
                    ca, sa = math.cos(da), math.sin(da)
                    base_rows = [[r[0] * ca - r[1] * sa, r[0] * sa + r[1] * ca, r[2]] for r in rows]
                    ox, oy, oz = st.inst_pos(inst)
                    lo, hi = struct.unpack_from('<3h', inst, 0), struct.unpack_from('<3h', inst, 6)
                    gnd = START_MESH.setdefault('grid', st.Grid(polys))
                    ax_, ay_ = -math.sin(nh), math.cos(nh)
                    # (the lead: "just use one texture neatly placed ... equidistant on both sides") ONE strip, centred
                    # between the tarmac's two edges across the start (road ground, types 1 / 3 / 19 / 21 / 27: not the
                    # shoulders), its long side straight across
                    def tarmac(x, y):
                        for pi_ in gnd.cells.get((math.floor((x - st.ORIGIN) / st.CELL), math.floor((y - st.ORIGIN) / st.CELL)), []):
                            pp = gnd.polys[pi_]
                            if not st.is_wall(pp) and pp[2] in (1, 3, 19, 21, 27) and st.ground_z(pp, x, y) is not None:
                                return True
                        return False
                    if not tarmac(nx, ny):  # (the start on a shoulder - Wine Country's pin: the nearest tarmac across, within 20)
                        sh = next((v for v in sorted([k2 * 0.5 for k2 in range(-40, 41)], key=abs)
                                   if tarmac(nx + ax_ * v, ny + ay_ * v)), 0.0)
                        nx, ny = nx + ax_ * sh, ny + ay_ * sh
                    e_r = e_l = 0.0
                    while e_r < 30 and tarmac(nx + ax_ * (e_r + 0.25), ny + ay_ * (e_r + 0.25)):
                        e_r += 0.25
                    while e_l < 30 and tarmac(nx - ax_ * (e_l + 0.25), ny - ay_ * (e_l + 0.25)):
                        e_l += 0.25
                    if e_r + e_l > 2:
                        nx, ny = nx + ax_ * (e_r - e_l) / 2, ny + ay_ * (e_r - e_l) / 2
                    k, step = 1, 0.0
                    tx, ty = math.cos(nh), math.sin(nh)
                    fl = struct.unpack_from('<H', inst, 0xE)[0]
                    for j in range(k):
                        off = (j - (k - 1) / 2) * step
                        px, py = nx + ax_ * off, ny + ay_ * off
                        pz = gnd.ground_at(px, py)
                        pz = pz if pz is not None else oz
                        # (the lead's F9 2026-12-12: Wine Country's strip "angled", one side off the ground - it was rolled to
                        # the road's cross slope only, and its start is on a hill) the strip laid on the ground's own plane
                        # under it: heights 4 across and 1.5 along each way, the strip's up turned onto that plane's normal
                        zl = gnd.ground_at(px - 4 * ax_, py - 4 * ay_, pz, 3.0)
                        zr = gnd.ground_at(px + 4 * ax_, py + 4 * ay_, pz, 3.0)
                        zb = gnd.ground_at(px - 1.5 * tx, py - 1.5 * ty, pz, 3.0)
                        zf = gnd.ground_at(px + 1.5 * tx, py + 1.5 * ty, pz, 3.0)
                        rws = base_rows
                        if None not in (zl, zr, zb, zf):
                            va = (8.0 * ax_, 8.0 * ay_, zr - zl)
                            vt = (3.0 * tx, 3.0 * ty, zf - zb)
                            n = (vt[1] * va[2] - vt[2] * va[1], vt[2] * va[0] - vt[0] * va[2], vt[0] * va[1] - vt[1] * va[0])
                            ln = math.sqrt(sum(c * c for c in n))
                            n = [c / ln for c in n]
                            if n[2] < 0:
                                n = [-c for c in n]
                            kx, ky = -n[1], n[0]  # (the turn's axis: up x normal)
                            sn = math.hypot(kx, ky)
                            if sn > 1e-6:
                                kx, ky, cn = kx / sn, ky / sn, n[2]
                                def rot(v):
                                    c3 = (ky * v[2], -kx * v[2], kx * v[1] - ky * v[0])
                                    dt = kx * v[0] + ky * v[1]
                                    return [v[c] * cn + c3[c] * sn + (kx, ky, 0.0)[c] * dt * (1 - cn) for c in range(3)]
                                rws = [rot(r) for r in base_rows]
                            pz = (zl + zr + zb + zf) / 4 if abs((zl + zr + zb + zf) / 4 - pz) < 0.5 else pz
                            # how flush: the plane's height at the strip's four corners against the ground there
                            gaps = []
                            for ua, ut in ((-long_ / 2, -1.5), (long_ / 2, -1.5), (-long_ / 2, 1.5), (long_ / 2, 1.5)):
                                qx, qy = px + ax_ * ua + tx * ut, py + ay_ * ua + ty * ut
                                qz = pz - (n[0] * (qx - px) + n[1] * (qy - py)) / n[2]
                                gz = gnd.ground_at(qx, qy, qz, 3.0)
                                if gz is not None:
                                    gaps.append(qz - gz)
                            say(f'start line {nm}: laid on the ground\'s plane (tilt {math.degrees(math.acos(max(-1.0, min(1.0, n[2])))):.1f} degrees); '
                                f'its corners against the ground: {", ".join(f"{g:+.2f}" for g in gaps)}')
                        piece = bytearray(inst)
                        half = long_ / 2 + 1
                        st.set_inst(piece, (px, py, pz + 0.05), rws, ((px - half, py - half, pz - 2), (px + half, py + half, pz + 2)))
                        struct.pack_into('<H', piece, 0xE, (fl & ~0xC) | (4 if fwd else 8))
                        insts.append(piece)
                    say(f'start line {nm}: one strip at ({nx:.0f}, {ny:.0f}), centred on the tarmac ({e_l + e_r:.1f} wide), across the road '
                        f'(heading {math.degrees(nh):.0f} degrees)')
                    continue
                insts.append(inst)
            say(f'barrier pieces on the lap taken out: {gone}')
            kids = []
            for c2, o2, s2 in s99['kids']:
                if c2 == 0x34101:
                    kids.append((c2, s99['header'], True))
                elif c2 == 0x34102:
                    kids.append((c2, b''.join(s99['infos']), False))
                elif c2 == 0x34103:
                    kids.append((c2, b''.join(bytes(i) for i in insts), True))
                elif c2 == 0x34104:
                    kids.append((c2, st.scenery_tree(insts), False))
                else:
                    kids.append((c2, db[o2:o2 + s2], False))
            out.pad_to(o % 16)
            out.chunk(0x80034100, st.kids_blob(kids, o % 16))
        else:
            out.raw(db, cid, o, s)
    bun = bytes(out.b)
    if rev_guides or R.get('reverse_lines'):
        b = bytearray(bun)
        # (the cut, chained and turned routes' reversed lines back at their places: they lie mirrored along a route)
        if R.get('reverse_lines') == 'base':  # (Parkland Curve, driven and checked before restore() was there)
            reverse_line.realign(b, db, say)
        else:
            files = [tm.unpacked(n) for n in [base] + [m for m in R.get('ai_files', []) if m != base]]
            reverse_line.restore(b, files, say, bends=R.get('wide_bends', False))
            if R.get('forward_lines'):  # (and the forward race's on the routes turned round)
                reverse_line.restore(b, files, say, fwd=True, bends=R.get('wide_bends', False))
        reverse_line.apply(b, rev_guides, say)
        bun = bytes(b)
    back = tm.read_route(bun)
    assert len([p for p in back['points'] if p['path'] == 0]) == len(lap) + 1
    say(f'check: {len(st.top(bun))} top-level chunks, {len(back["markers"])} markers')
    os.makedirs(a.out, exist_ok=True)
    open(os.path.join(a.out, f'TRACKB{num}.BUN'), 'wb').write(bun)
    hdr = open(os.path.join(tm.DISC, 'TRACKS', f'TRACKB{base}.LZC'), 'rb').read(8)
    if a.stored:
        body, method = bun, 1
    else:
        say('compressing ...')
        body, method = st.lz_compress(bun), struct.unpack_from('<H', hdr, 6)[0]
    comp = hdr[:6] + struct.pack('<HII', method, len(bun), len(body) + 16) + body
    if nfs_formats.lzc_decompress(comp) != bun:
        sys.exit('the compressed file does not unpack to the file: stop')
    open(os.path.join(a.out, f'TRACKB{num}.LZC'), 'wb').write(comp)
    if BEACOP_OWN:
        json.dump(BEACOP_OWN, open(os.path.join(a.out, f'TRACK{num}_BEACOP.json'), 'w'), indent=1)
    say(f'wrote {a.out}/TRACKB{num}.LZC ({len(comp) / 1e6:.1f} MB); map {mapcal["left"]:.2f} {mapcal["top"]:.2f} '
        f'{mapcal["width"]:.2f}, length {miles:.2f} (for the kNew row)')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('recipe')
    ap.add_argument('--out', default=os.path.join(ROOT, 'track_editor', 'stitched'))
    ap.add_argument('--stored', action='store_true')
    ap.add_argument('--time-of-day', type=int, default=None, help='build only the recipe\'s k-th times_of_day copy (the script calls itself with it)')
    a = ap.parse_args()
    R = json.load(open(a.recipe))
    # (the lead 2026-12-12: "add the corresponding weather that the locations have") the recipe's "times_of_day": the same
    # lap built again on EA's other time of day of the location (its copies are units 4-6: 14 = 11 overcast, 36 = 33 at
    # dawn, 65 = 62 at sunset - each its own route files, lights and textures), under its own number, its TrackInfo's
    # SameAsTrackNumber the layout's (the track select lists it under the layout as a time-of-day choice, as 71 under 70).
    # {"number": 74, "routes": {"11": 14, "12": 15, "13": 16}}: every route number of the recipe through that map; the
    # editor's files (line / race) and the frozen collision are the layout's. Each copy in a process of its own.
    if a.time_of_day is None:
        build(R, a)
        for k, tod in enumerate(R.get('times_of_day', [])):
            import subprocess
            say(f'--- time of day copy {tod["number"]} ---')
            if subprocess.call([sys.executable, os.path.abspath(__file__), a.recipe, '--out', a.out, '--time-of-day', str(k)] + (['--stored'] if a.stored else [])):
                sys.exit(f'the time of day copy {tod["number"]} failed')
        return
    tod = R['times_of_day'][a.time_of_day]
    m = {int(k): v for k, v in tod['routes'].items()}
    V = dict(R)
    for key in ('base', 'donor'):
        V[key] = m[R[key]]
    for key in ('ground_donors', 'ai_files', 'ai_line_files', 'map_donors'):
        if key in R:
            V[key] = [m[n] for n in R[key]]
    V.update(number=tod['number'], editor_number=R['number'], same_as=R['number'])
    V.pop('times_of_day')
    build(V, a)


if __name__ == '__main__':
    main()

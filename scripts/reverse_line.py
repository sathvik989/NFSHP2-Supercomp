#!/usr/bin/env python3
"""A LINE guide for the REVERSED race alone (the lead 2026-12-17: "new line guide on parkland curve II for AI"; TRACK_BUILDER.md 14).

    reverse_line.py <track file number> [--guides <N>] [--base <route> | --bases <route,route..>] [--source <old .LZC>] [--write]

Every TrackRoutePoint carries 21 driving lines (offset across the road +0x30, speed +0x5A): 0..9 are the forward race's (two a car
class), 10..19 the reversed race's. TrackRoute::ReverseRoute turns the points' order (SwapPointData: their
first 0x30 bytes ONLY) and ReversePoint swaps the two sets in each record, neither negated: so lines 10..19 are measured the
reversed way (positive = the reversed race's right) and lie MIRRORED along the route - the reversed race's line at point j is in
record n - 1 - j. A route whose points were cut or added to has every one of them at the wrong place: realign() puts the base
file's back by place (Parkland Curve's r2 lost 15 points at its start: the AI took each bend's line 15 points off).
An open guide laid AGAINST the lap beside a closed guide (the whole lap, the centre line both ways) is then written into lines
10..19 for the racing points it passes and nothing else: the points, their widths, links and distances, lines 0..9 and 20 and
the traffic routes stay as they are.

A curve through his points (Catmull-Rom), kept KEEP_OFF from every wall; BLEND units past each end eased into the lines as they
were; the ten lines keep a quarter of their own spread (at most SPREAD) round his line, so the cars do not all aim at one thread.
Reads track_editor/line<N>.txt, never writes it. Run on a built file (--write: the .LZC, and the .BUN beside it when there);
stitch_drawn.py does the same at the end of a build."""
import math
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import stitch_routes as sr  # noqa: E402
import stitch_track as st  # noqa: E402

BEND_FLOOR = 33.0  # (m/s; the AI drives 0.91 .. 0.98 of it)
KEEP_OFF, SPREAD, BLEND, REACH, EVEN = 3.0, 0.75, 45.0, 20.0, 3  # (units; passes)


def read_guides(num):
    path, out = os.path.join(ROOT, 'track_editor', f'line{num}.txt'), []
    for ln in (open(path) if os.path.exists(path) else ()):
        q = ln.split()
        if len(q) >= 2 and q[0] == 'line':
            v = [float(x) for x in q[2:2 + 3 * int(q[1])]]
            out.append([tuple(v[k:k + 3]) for k in range(0, len(v), 3)])
    return out


def is_closed(g):
    return len(g) > 10 and math.dist(g[0][:2], g[-1][:2]) < 25 and sum(math.dist(a[:2], b[:2]) for a, b in zip(g, g[1:])) > 500


def against(guides, lap=None):
    """the open guides laid against a closed one's way round (none: against the lap's, the drawn line - the lead's Palm City Street
    2026-12-18, open guides only, one laid the other way over the same stretch): the reversed race's"""
    loop = next((g for g in guides if is_closed(g)), None) or (list(lap) if lap and len(lap) > 2 else None)
    if not loop:
        return []
    n, out = len(loop), []
    for g in guides:
        if is_closed(g):
            continue
        i0, i1 = (min(range(n), key=lambda i: math.dist(loop[i][:2], e[:2])) for e in (g[0], g[-1]))
        if (i1 - i0) % n > n // 2:
            out.append(g)
    return out


def curve(g, steps=12):
    P = [tuple(2 * a - b for a, b in zip(g[0], g[1]))] + list(g) + [tuple(2 * a - b for a, b in zip(g[-1], g[-2]))]
    out = []
    for k in range(1, len(P) - 2):
        p0, p1, p2, p3 = P[k - 1:k + 3]
        for j in range(steps):
            t = j / steps
            out.append(tuple(0.5 * (2 * p1[c] + (p2[c] - p0[c]) * t + (2 * p0[c] - 5 * p1[c] + 4 * p2[c] - p3[c]) * t * t
                                    + (3 * p1[c] - p0[c] - 3 * p2[c] + p3[c]) * t * t * t) for c in range(3)))
    return out + [g[-1]]


def rev_frame(q):
    """the point as ReversePoint makes it: its far end, the way round turned; (x, y, z, the reversed right-hand normal)"""
    x, y, z, dx, dy, L = struct.unpack_from('<6f', q, 0)
    slope = struct.unpack_from('<f', q, 0x24)[0]
    return x + dx * L, y + dy * L, z + slope * L, -dy, dx


def seg_dist(x, y, a, b):
    vx, vy = b[0] - a[0], b[1] - a[1]
    t = max(0.0, min(1.0, ((x - a[0]) * vx + (y - a[1]) * vy) / ((vx * vx + vy * vy) or 1e-9)))
    return math.hypot(x - a[0] - vx * t, y - a[1] - vy * t)


def walls_near(d, g, z_reach=6.0):
    xs, ys = [p[0] for p in g], [p[1] for p in g]
    out = []
    for p in st.read_tree(d)[0]:
        if st.is_wall(p):
            a, b = st.wall_seg(p)
            if max(a[0], b[0]) > min(xs) - 60 and min(a[0], b[0]) < max(xs) + 60 and max(a[1], b[1]) > min(ys) - 60 and min(a[1], b[1]) < max(ys) + 60:
                z = [v[2] for v in st.poly_verts(p)]
                out.append((a, b, min(z), max(z)))
    return [w for w in out if any(w[2] - z_reach < q[2] < w[3] + z_reach for q in g)]


def clearance(x, y, z, walls):
    return min((seg_dist(x, y, a, b) for a, b, lo, hi in walls if lo - 3 < z < hi + 6), default=99.0)


def route_points(d):
    """(route, point, file offset, the offset of the record with its reversed lines) of every racing point"""
    out = []
    for cid, o, s in st.top(d):
        if cid == 0x34121:
            p = o
            while p < o + s:
                num = struct.unpack_from('<h', d, p + 0xA)[0]
                kind, n = struct.unpack_from('<ii', d, p + 0xC)
                if kind == 0:
                    out += [(num, i, p + sr.HDR + i * sr.PT, p + sr.HDR + (n - 1 - i) * sr.PT) for i in range(n)]
                p += sr.HDR + n * sr.PT
    return out


def get_lines(d, m):
    return list(struct.unpack_from('<10h', d, m + 0x44)) + list(d[m + 0x64:m + 0x6E])


def put_lines(d, m, v):
    struct.pack_into('<10h', d, m + 0x44, *(int(round(q)) for q in v[:10]))
    d[m + 0x64:m + 0x6E] = bytes(int(round(q)) for q in v[10:])


def realign(d, base, say=print):
    """lines 10..19 (offsets and speeds) of every racing route whose points are not the base file's: the base's at the same
    place; at made points between the nearest two known (past the end: towards the route it runs into)"""
    have, size, by = {}, {}, {}
    for num, i, o, m in route_points(base):
        have[(num, bytes(base[o:o + 8]))] = get_lines(base, m)
        size[num] = size.get(num, 0) + 1
    for q in route_points(d):
        by.setdefault(q[0], []).append(q)
    found = {num: [have.get((num, bytes(d[o:o + 8]))) for _, _, o, _ in qs] for num, qs in by.items()}
    changed = [num for num, f in found.items() if not all(f) or len(f) != size.get(num)]
    starts = {num: struct.unpack_from('<2f', d, qs[0][2]) for num, qs in by.items()}
    for num in changed:
        f, qs = found[num], by[num]
        known = [(i, v) for i, v in enumerate(f) if v]
        if not known:
            say(f'[reverse line] r{num}: none of its points in the base file: left as it is')
            continue
        end = struct.unpack_from('<2f', d, qs[-1][2])
        gap, nxt = min(((math.dist(end, s), n2) for n2, s in starts.items() if n2 != num), default=(99.0, None))
        if f[-1] is None and gap < 20 and found[nxt][0]:
            known.append((len(f), found[nxt][0]))
        for i, (_, _, _, m) in enumerate(qs):
            lo = max((k for k in known if k[0] <= i), default=known[0], key=lambda k: k[0])
            hi = min((k for k in known if k[0] >= i), default=known[-1], key=lambda k: k[0])
            t = (i - lo[0]) / (hi[0] - lo[0]) if hi[0] > lo[0] else 0.0
            put_lines(d, m, [p * (1 - t) + q * t for p, q in zip(lo[1], hi[1])])
        say(f"[reverse line] r{num}: {len(qs)} points ({size.get(num, 0)} in the base file): the base's reversed lines back at their "
            f'places, {sum(1 for v in f if not v)} made between')
    return changed


def widest(d, P, F, off, spd, made, loop):
    """the ten lines through each tight bend of ours on the curve of least bend between the walls: solved over the bend's
    made points and 8 beyond each end (their ends as they were), each line's own distance from the others eased out to 0;
    returns the points of the bends (to hold their speed)"""
    n, walls, tight = len(P), None, set()
    runs, k = [], 0
    made = sorted(made)
    while k < len(made):
        j = k
        while j + 1 < len(made) and made[j + 1] == made[j] + 1:
            j += 1
        runs.append((made[k], made[j]))
        k = j + 1
    for a, b in runs:
        a, b = max(0, a - 8), min(n - 1, b + 8)
        W = list(range(a, b + 1))
        turn = max(abs((math.atan2(F[k][3], -F[k][4]) - math.atan2(F[k - 1][3], -F[k - 1][4]) + math.pi) % (2 * math.pi) - math.pi)
                   for k in W[1:])
        if turn < math.radians(25):
            continue
        walls = walls_near(d, [F[k][:3] for k in W])
        lo, hi = [], []
        for k in W:
            x, y, z, nx, ny = F[k]
            lw, rw = struct.unpack_from('<2f', d, P[k][2] + 0x18)
            dx, dy = struct.unpack_from('<2f', d, P[k][2] + 0xC)
            if nx * dy - ny * dx < 0:  # (the reversed race's right is our left)
                lw, rw = rw, lw
            side = []
            for s, w in ((-1, lw), (1, rw)):
                v = 0.0
                while v < w - 1.5 and clearance(x + nx * s * (v + 0.25), y + ny * s * (v + 0.25), z, walls) > KEEP_OFF:
                    v += 0.25
                side.append(s * v)
            lo.append(side[0])
            hi.append(side[1])
        m = len(W)
        mean = [sum(off[k]) / 10 for k in W]
        o = list(mean)
        pos = lambda q: (F[W[q]][0] + F[W[q]][3] * o[q], F[W[q]][1] + F[W[q]][4] * o[q])

        def bend():
            e = 0.0
            for q in range(1, m - 1):
                p0, p1, p2 = pos(q - 1), pos(q), pos(q + 1)
                l0, l1 = math.dist(p0, p1) or 0.1, math.dist(p1, p2) or 0.1
                e += sum(((p2[c] - p1[c]) / l1 - (p1[c] - p0[c]) / l0) ** 2 for c in (0, 1)) / (l0 + l1)
            return e
        best, step = bend(), 2.0
        while step > 0.04:
            better = False
            for q in range(2, m - 2):
                for s in (step, -step):
                    was = o[q]
                    o[q] = max(min(lo[q], mean[q]), min(max(hi[q], mean[q]), was + s)) if not lo[q] <= was + s <= hi[q] else was + s
                    e = bend()
                    if e < best - 1e-9:
                        best, better = e, True
                        break
                    o[q] = was
            if not better:
                step /= 2
        for q, k in enumerate(W):
            w = max(0.0, 1 - q / 6, 1 - (m - 1 - q) / 6)
            off[k] = [o[q] + (v - mean[q]) * w for v in off[k]]
            p0, p1, p2 = pos(max(0, q - 1)), pos(q), pos(min(m - 1, q + 1))
            if 0 < q < m - 1 and min(spd[k]) < 60:
                h = abs((math.atan2(p2[1] - p1[1], p2[0] - p1[0]) - math.atan2(p1[1] - p0[1], p1[0] - p0[0]) + math.pi) % (2 * math.pi) - math.pi)
                if h > math.radians(8):
                    tight.add(k)
    return tight


def restore(d, bases, say=print, fwd=False, bends=False):
    """lines 10..19 (offsets and speeds) of every racing route that is not whole as the game has it, from the game's own files
    (bases: unpacked, the preferred first): each point's source found by place, direction and height.
    - a point of a game route driven its own way: the game's reversed line there (its record n - 1 - i, lines 10..19);
    - of a route turned round (stitch_routes.reverse_route): the reversed race drives it the game's forward way: the source
      point's own lines 0..9;
    - a point we made (a LINE guide, a stitch): no original. Up to 8 in a row straight from the line before to the one after;
      longer, eased to the road's middle over 6 points at each end (his guide is the centre line).
    Speeds: the game's; a run's first and last 6 points (more while the speed still climbs: 23's r14 ends where the game's
    reversed race starts, at 8 m/s) no slower than the straight line between their neighbours: here that is the middle of the road; at made points and run ends the corner's limit,
    then the braking into and the speeding up out of it, the way the reversed race drives Returns the changed route numbers.
    fwd: the forward race's lines 0..9 instead (2026-12-18), which lie at their points. Wrong only where a route was turned round
    (reverse_route swaps the two sets without mirroring): there the game's reversed line of the source (its record n - 1 - i,
    lines 10..19). Points driven their own way keep what the builder
    gave them; made ones are eased again from the corrected lines beside them, with the builder's speeds.
    bends: in a tight bend of ours (a made point asked under 35) the ten lines take the widest curve the walls allow, at BEND_FLOOR
    or more: an AI car at 25 m/s or less whose way reaches the road's edge within a second is GetUnstuck's (AI_SYSTEM.md) - it brakes
    and takes a point far ahead for its own. Canyon Circuit's hairpin at (805, -885): 10 of 15 cars, with the lines on its middle."""
    edge = (lambda q: (*struct.unpack_from('<3f', q, 0), struct.unpack_from('<f', q, 0x10)[0], -struct.unpack_from('<f', q, 0xC)[0])) if fwd else rev_frame
    src, whole, cells = [], {}, {}
    for f, base in enumerate(bases):
        rp = route_points(base)
        for num, i, o, m in rp:
            x, y, z, dx, dy = struct.unpack_from('<5f', base, o)
            fx, fy, fz, _, _ = rev_frame(base[o:o + sr.PT])
            whole.setdefault((f, num), []).append(bytes(base[o:o + 0x28]))
            for turned, q in ((False, (x, y, z, dx, dy)), (True, (fx, fy, fz, -dx, -dy))):
                cells.setdefault((int(q[0] // 8), int(q[1] // 8)), []).append((f, num, turned, i, q, o, m))
        src.append(base)
    routes, signs = sr.read(d, st.top)
    by = {}
    for q in route_points(d):
        by.setdefault(q[0], []).append(q)

    def is_whole(num):  # (heights / slopes may be set on our ground: places and directions decide)
        w = whole.get((0, num))
        return w and len(w) == len(by[num]) and all(w[i][:8] == bytes(d[o:o + 8]) for _, i, o, _ in by[num])
    changed = [n for n in sorted(by) if not is_whole(n)]
    nxt = {}
    for n in changed:
        s = routes[n].sign(len(routes[n].pts) - 1)
        if s != sr.NONE:
            f = sr.sign_fields(signs[s])
            if f['kind'] == 2 and not f['back'] and f['point'] == 0 and f['route'] in changed:
                nxt[n] = f['route']
    heads = [n for n in changed if n not in nxt.values()]
    chains, seen = [], set()
    for h in heads + changed:
        c = []
        while h is not None and h not in seen:
            seen.add(h)
            c.append(h)
            h = nxt.get(h)
        if c:
            chains.append((c, nxt.get(c[-1]) == c[0] and len(c) > 1))
    lat, dec, acc = sr.line_limits(sr.read(bases[0], st.top)[0])
    for chain, loop in chains:
        P = [q for n in chain for q in by[n]]  # (in the lap's direction)
        F = [edge(d[q[2]:q[2] + sr.PT]) for q in P]
        n, pick, cur = len(P), [], None
        for k, (num, i, o, m) in enumerate(P):
            x, y, z, dx, dy = struct.unpack_from('<5f', d, o)
            c = [it for a_ in (-1, 0, 1) for b_ in (-1, 0, 1) for it in cells.get((int(x // 8) + a_, int(y // 8) + b_), ())
                 if math.dist(it[4][:2], (x, y)) < 2.5 and it[4][3] * dx + it[4][4] * dy > 0.94 and abs(it[4][2] - z) < 6]
            best = min(c, default=None, key=lambda it: (round(math.dist(it[4][:2], (x, y)), 1) + (0.0 if cur and it[:3] == cur[:3] else 1.0) + 0.2 * it[0]))
            pick.append(best)
            cur = best or cur
        k = 0
        while k < n:  # (a few points of a route that only crosses or touches the lap there: not a run)
            j = k
            while j < n and (pick[j] and pick[j][:3]) == (pick[k] and pick[k][:3]):
                j += 1
            if j - k < 5 and n > 12:
                pick[k:j] = [None] * (j - k)
            k = j
        off, spd, kept = [None] * n, [None] * n, {}
        for k, it in enumerate(pick):
            if not it:
                continue
            f, num, turned, i, q, o, m = it
            B = src[f]
            own = list(struct.unpack_from('<10h', B, o + 0x30)) + list(B[o + 0x5A:o + 0x64])
            if fwd and not turned:
                continue
            v = get_lines(B, m) if fwd or not turned else own
            # (where the source's line is, seen from our point: the builder sets some points to the road's middle)
            x, y, z, nx, ny = F[k]
            px, py = struct.unpack_from('<2f', d, P[k][2])
            side = (q[0] - px) * nx + (q[1] - py) * ny
            off[k] = [w / 256 + side for w in v[:10]]
            spd[k] = [float(w) for w in v[10:]]
        known = [k for k in range(n) if off[k]]
        if fwd and known:
            for k in set(range(n)) - set(known):
                o = P[k][2]
                spd[k] = [float(w) for w in d[o + 0x5A:o + 0x64]]
                if pick[k]:
                    off[k] = [w / 256 for w in struct.unpack_from('<10h', d, o + 0x30)]
                else:  # (ours: eased again from the corrected lines beside it, its speeds kept)
                    kept[k] = spd[k]
        if not known:
            if fwd:
                continue
            say(f'[reverse line] r{chain}: not from the game\'s files: left as they are')
            continue
        # the runs: where the source changes (or a made stretch stands between), and a loop's closing
        made = [k for k in range(n) if off[k] is None]
        ends = set()
        for k in range(n if loop else n - 1):
            j = (k + 1) % n
            if (pick[k] and pick[k][:3]) != (pick[j] and pick[j][:3]):
                for at0, way in ((k, -1), (j, 1)):
                    v, last = 0, -1.0  # (6 points, on while the line's speed still climbs: a race starts there in the game)
                    while v < 45 and pick[at0]:
                        e = at0 + way * v
                        if not loop and not 0 <= e < n or not pick[e % n] or pick[e % n][:3] != pick[at0][:3]:
                            break
                        mean = sum(spd[e % n]) / 10
                        if v >= 6 and mean < last * 1.01 + 0.2:
                            break
                        ends.add(e % n)
                        last, v = max(mean, last), v + 1
        ends -= set(made)
        if fwd:  # (only the turned runs' ends: the others are as the builder eased them)
            ends &= set(known)
        k = 0
        rot = known[0] if loop else 0
        order = [(rot + v) % n for v in range(n)]
        while k < n:
            if off[order[k]] is not None:
                k += 1
                continue
            j = k
            while j < n and off[order[j]] is None:
                j += 1
            a_, b_ = (order[k - 1] if k or loop else None), (order[j % n] if j < n or loop else None)
            a_, b_ = a_ if a_ is not None else b_, b_ if b_ is not None else a_
            L = j - k
            fa, fb = (off[a_], spd[a_]), (off[b_], spd[b_])
            for m in range(L):
                t = (m + 1) / (L + 1)
                wa, wb = (1 - t, t) if L <= 8 else (max(0.0, 1 - (m + 1) / 7), max(0.0, 1 - (L - m) / 7))
                off[order[k + m]] = [p * wa + q * wb for p, q in zip(fa[0], fb[0])]
                spd[order[k + m]] = [max(p, q) if L > 8 else p * (1 - t) + q * t for p, q in zip(fa[1], fb[1])]
            k = j
        for k, v in kept.items():
            spd[k] = v
        # run ends: the step sideways from one route's line to the next led across; speeds never die away in mid road
        k = 0
        while k < n:
            e = order[k]
            if e not in ends:
                k += 1
                continue
            j = k
            while j + 1 < n and order[j + 1] in ends:
                j += 1
            if (k or loop) and (j + 1 < n or loop):
                a_, b_ = order[k - 1], order[(j + 1) % n]
                steps = [abs(off[order[v + 1]][c] - off[order[v]][c]) for v in range(k, j) for c in range(10)]
                for v in range(k, j + 1):
                    t = (v - k + 1) / (j - k + 2)
                    for c in range(10):
                        if max(steps, default=0) > 1.5:
                            off[order[v]][c] = off[a_][c] * (1 - t) + off[b_][c] * t
                        if spd[order[v]][c]:
                            spd[order[v]][c] = max(spd[order[v]][c], spd[a_][c] * (1 - t) + spd[b_][c] * t)
            k = j + 1
        tight = set()
        if bends:
            tight = widest(d, P, F, off, spd, made, loop)
        check = ends if fwd else set(made) | ends  # (forward: the builder's own speeds stand at ours)
        lowered = 0
        for c in range(10):
            path = [(F[k][0] + F[k][3] * off[k][c], F[k][1] + F[k][4] * off[k][c]) for k in range(n)]
            v = [spd[k][c] for k in range(n)]
            if not any(v):
                continue
            at = (lambda k: k % n) if loop else (lambda k: max(0, min(n - 1, k)))
            for k in check:
                pa, pb, pc = path[at(k - 2)], path[k], path[at(k + 2)]
                h0, h1 = (pb[0] - pa[0], pb[1] - pa[1]), (pc[0] - pb[0], pc[1] - pb[1])
                kap = 2 * abs(math.atan2(h0[0] * h1[1] - h0[1] * h1[0], h0[0] * h1[0] + h0[1] * h1[1])) / ((math.hypot(*h0) + math.hypot(*h1)) or 1.0)
                lim = min(lat[c], 40.0 * lat[c] / lat[0]) if kap > 1 / 25 else lat[c]
                if kap > 1e-4 and v[k]:
                    v[k] = min(v[k], math.sqrt(lim / kap))
            hard = set(made)
            way = list(range(n)) if fwd else list(range(n - 1, -1, -1))  # (the race's order)
            for _ in range(2 if loop else 1):
                gentle = [False] * n
                for w in range(n - 1, -1, -1):  # braking: from each point back along the way it came
                    k = way[w]
                    if w == n - 1 and not loop:
                        continue
                    j = way[(w + 1) % n]
                    if v[k] and v[j]:
                        g = gentle[j] or j in hard
                        cap = math.sqrt(v[j] ** 2 + 2 * (min(dec[c], 10.0) if g else dec[c]) * (math.dist(path[k], path[j]) or 0.1))
                        if cap < v[k]:
                            v[k], gentle[k] = cap, g
                for w in range(n if loop else n - 1):
                    k, j = way[w], way[(w + 1) % n]
                    if v[k] and v[j]:
                        v[j] = min(v[j], math.sqrt(v[k] ** 2 + 2 * acc[c] * (math.dist(path[k], path[j]) or 0.1)))
            for k in tight:  # (never down to where the AI gives up; the same for every car class)
                v[k] = max(v[k], BEND_FLOOR)
            for k in range(n):
                nv = max(1.0, v[k]) if spd[k][c] else 0.0
                lowered += nv < spd[k][c] - 1
                spd[k][c] = nv
        for k, (num, i, o, m) in enumerate(P):
            if fwd:
                struct.pack_into('<10h', d, o + 0x30, *(int(round(w * 256)) for w in off[k]))
                d[o + 0x5A:o + 0x64] = bytes(int(min(255.0, w)) for w in spd[k])
                continue
            lw, rw = struct.unpack_from('<2f', d, o + 0x18)  # (the reversed race's right is our left)
            if off[k] and k in made:
                off[k] = [max(-max(0.0, rw - 1.5), min(max(0.0, lw - 1.5), w)) for w in off[k]]
            put_lines(d, m, [w * 256 for w in off[k]] + [min(255.0, int(w)) for w in spd[k]])
        runs = []
        for it in pick:
            key = f'{it[0]}:r{it[1]}{"~" if it[2] else ""}' if it else 'ours'
            if not runs or runs[-1][0] != key:
                runs.append([key, 0])
            runs[-1][1] += 1
        say(f'[{"forward" if fwd else "reverse"} line] {"+".join(f"r{q}" for q in chain)}: {", ".join(f"{a_} x{b_}" for a_, b_ in runs)} (file:route, ~ turned round); '
            f'{lowered} speeds lowered for our corners')
    return changed


def apply(d, guides, say=print, keep_off=KEEP_OFF):
    """the reversed race's driving lines of the built track file d (bytearray) put on the guides; -> per point (route, i, old, new)"""
    done = []
    for g in guides:
        walls, c = walls_near(d, g), curve(g)
        along = [0.0]
        for a, b in zip(c, c[1:]):
            along.append(along[-1] + math.dist(a[:2], b[:2]))
        hits, rest = [], []
        for num, i, o, m in route_points(d):
            x, y, z, nx, ny = rev_frame(d[o:o + sr.PT])
            fx, fy = -ny, nx  # (the reversed race's way)
            best = None
            for k, (a, b) in enumerate(zip(c, c[1:])):  # where the line across the road here meets the curve
                sa, sb = ((q[0] - x) * fx + (q[1] - y) * fy for q in (a, b))
                if sa <= 0 <= sb and sb > sa:
                    t = -sa / (sb - sa)
                    q = [a[v] + (b[v] - a[v]) * t for v in range(3)]
                    off = (q[0] - x) * nx + (q[1] - y) * ny
                    if abs(off) < REACH and abs(q[2] - z) < 5 and (best is None or abs(off) < abs(best[0])):
                        best = (off, along[k] + (along[k + 1] - along[k]) * t)
            if best:
                hits.append((num, i, m, x, y, z, nx, ny, *best))
            else:
                rest.append((num, i, m, x, y, z, nx, ny, fx, fy))
        if not hits:
            say('[reverse line] no racing point along the guide: left out')
            continue
        ends = (min(hits, key=lambda h: h[9]), max(hits, key=lambda h: h[9]))
        todo = [(h, h[8], 1.0) for h in hits]
        for h in rest:  # (just before its start / past its end, on the same road: eased)
            for e, way in ((ends[0], -1), (ends[1], 1)):
                ahead = (h[3] - e[3]) * h[8] + (h[4] - e[4]) * h[9]
                gap = math.hypot(h[3] - e[3], h[4] - e[4])
                if gap < BLEND and ahead * way > 0 and abs(h[5] - e[5]) < 5 and h[9] * e[6] - h[8] * e[7] > 0.5:
                    t = 1 - gap / BLEND
                    todo.append((h, e[8], t * t * (3 - 2 * t)))
                    break
        # off the walls: towards the road's middle until there is room; then evened out along the way (a nudged point beside
        # an untouched one is a kink), never nearer a wall than that
        hits.sort(key=lambda h: h[9])

        def room(h, v):
            while clearance(h[3] + h[6] * v, h[4] + h[7] * v, h[5], walls) < keep_off + SPREAD and abs(v) > 0.2:
                v -= math.copysign(0.1, v)
            return v
        wants = [room(h, h[8]) for h in hits]
        for _ in range(EVEN):
            wants = [wants[0]] + [(wants[k - 1] + 2 * wants[k] + wants[k + 1]) / 4 for k in range(1, len(wants) - 1)] + [wants[-1]]
        wants = [room(h, v) for h, v in zip(hits, wants)]
        moved = max(abs(v - h[8]) for h, v in zip(hits, wants))
        place = {h[:2]: v for h, v in zip(hits, wants)}
        for h, want, w in todo:
            num, i, m, x, y, z, nx, ny = h[:8]
            want = place.get((num, i), want)
            old = [v / 256 for v in struct.unpack_from('<10h', d, m + 0x44)]
            mean = sum(old) / 10
            new = [v * (1 - w) + (want + max(-SPREAD, min(SPREAD, (v - mean) * 0.25))) * w for v in old]
            struct.pack_into('<10h', d, m + 0x44, *(int(round(v * 256)) for v in new))
            done.append((num, i, old, new, w))
        say(f'[reverse line] guide of {len(g)} points: the reversed race\'s lines of {len(hits)} racing points on it, {len(todo) - len(hits)} eased at its '
            f'ends; kept {keep_off:.0f} off the walls (moved by up to {moved:.1f})')
    return done


def main():
    import argparse
    import nfs_formats
    import track_maps
    ap = argparse.ArgumentParser()
    ap.add_argument('track', type=int)
    ap.add_argument('--guides', type=int, default=None, help='whose line<N>.txt (a time-of-day copy: its layout\'s)')
    ap.add_argument('--base', type=int, default=None, help='the game\'s route file it was built on (68: 11, 74: 14)')
    ap.add_argument('--bases', help='restore() from these route files, the track\'s base first (67: 62,63  70: 23,21  73: 33,32,31)')
    ap.add_argument('--forward', action='store_true', help='with --bases: the forward race\'s lines too (70, 71, 73, 75)')
    ap.add_argument('--bends', action='store_true', help='with --bases: our tight bends on the widest curve (70, 71)')
    ap.add_argument('--write', action='store_true')
    ap.add_argument('--source', default=None, help='the .LZC to start from (a copy from before: the lines are set, not added)')
    a = ap.parse_args()
    out = os.path.join(ROOT, 'track_editor', 'stitched', f'TRACKB{a.track}.LZC')
    was = nfs_formats.lzc_decompress(open(a.source or out, 'rb').read())
    d = bytearray(was)
    gs = against(read_guides(a.guides or a.track))
    if a.bases:
        restore(d, [track_maps.unpacked(int(b)) for b in a.bases.split(',')], bends=a.bends)
        if a.forward:
            restore(d, [track_maps.unpacked(int(b)) for b in a.bases.split(',')], fwd=True, bends=a.bends)
    elif not gs:
        raise SystemExit('no open guide laid against a closed one')
    else:
        realign(d, track_maps.unpacked(a.base or {74: 14}.get(a.track, 11)))
    done = apply(d, gs)
    for num, i, old, new, w in done:
        print(f'  r{num}.{i}: {sum(old) / 10:6.1f} -> {sum(new) / 10:6.1f}  ({w:.2f})')
    allowed = set()
    for _, _, o, _ in route_points(d):
        allowed.update(range(o + 0x44, o + 0x58))
        allowed.update(range(o + 0x64, o + 0x6E))
        if a.forward:
            allowed.update(range(o + 0x30, o + 0x44))
            allowed.update(range(o + 0x5A, o + 0x64))
    assert all(k in allowed for k in range(len(d)) if d[k] != was[k]), 'something else changed'
    print(f'{sum(1 for k in allowed if d[k] != was[k])} bytes changed, all in lines {"0" if a.forward else "10"}..19 of racing points')
    if a.write:
        head = open(out, 'rb').read(8)
        body = st.lz_compress(bytes(d))
        comp = head + struct.pack('<II', len(d), len(body) + 16) + body
        if nfs_formats.lzc_decompress(comp) != bytes(d):
            raise SystemExit('the compressed file does not unpack to the file: stop')
        for path, blob in ((out, comp), (out[:-4] + '.BUN', bytes(d))):
            if path == out or os.path.exists(path):
                open(path + '.new', 'wb').write(blob)
                os.replace(path + '.new', path)
                print(f'wrote {path}')


if __name__ == '__main__':
    main()

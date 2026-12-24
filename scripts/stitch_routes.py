#!/usr/bin/env python3
"""H111 step 2 (the lead 2026-11-23: "the AI clearly don't know what to do after that section of the track ends"): the AI's
racing routes for a stitched track, made from the two routes' own (scripts/stitch_track.py calls build()).

The game's AI routes (decomp/game/TrackRoute.c, AIUtil.c, AICarController.c; the release's layouts):
- chunk 0x34121: TrackRoutes one after another, each 0x428 bytes of header + NumPoints x 0x70 (TrackRoutePoint): header
  +0xA RouteNumber, +0xC Type (0 racing, 1 traffic), +0x10 NumPoints, +0x28 DrivingLineInfo[21] (0x30 each, bit 0 valid),
  +0x418 / +0x420 BBoxMin / Max. Racing routes are numbered 0..49, traffic 50..69 (AIDriver / TrafficDriver::
  GetRouteNumbersToUse). A point: +0 Position, +8 Elevation, +0xC Direction, +0x14 Length (to the next), +0x18 / +0x1C
  Left / RightWidth, +0x20 BankSlope, +0x24 ForwardSlope, +0x28 DistanceAroundTrack (= its projection on the TrackPath's
  path 0: checked on 23 / 21, within 2 units), +0x2C SignNumber (0xFF none), RoadBlockNumber / RadarTrapNumber (63 none),
  +0x30 DrivingLineOffsets[21] (s16, / 256 = units to the right), +0x5A DrivingLineSpeeds[21] (u8, units / s), +0x6F
  RouteNumber. A car's line: CarClass x 2 + choice; lines 10.. are the other direction's (ReversePoint swaps them).
- chunk 0x34122: Signposts, 12 bytes in the release (8 in the beta): +0 NewRoute (s8), +1 Sign:3 Backwards:1 NoStakeout:1
  Hairpin:1 Cloaked:1, +2 NewPoint, +4 Distance (set at the race's start), +8 (0..2, kept). A point with a sign links to
  (NewRoute, NewPoint). Sign 2: always taken (a route's continuation; its Backwards twin at the next route's start points
  back), 3: stop (the track's start / end), 4: taken half the time, 5: never (its route DontTake), 0 / 1: by the driver's
  skill (TakeSignChance). Backwards or cloaked signs are never driven.
- InitTrackRoutes(forwards) at each race: a reverse race reverses every racing route (ReverseRoute: points in the other
  order, each moved to its segment's end, direction / slopes negated, widths swapped, lines 0-9 <-> 10-19) and every
  sign (NewPoint = n - 1 - p, Backwards toggled); then the routes' first / last distance and the signs' distances from
  the TrackPath, the signs sorted by distance.
- Every car's reset (Car::ResetMe -> ResetToRoutePoint) goes to its racing route point: the player's too.

The stitched track (a base route forward, then the donor's leg): the base's racing routes as they are; the donor's routes
the leg drives along, reversed here as the game reverses them when the leg runs the donor backwards; the leg's chain of
routes found by a shortest path through the donor's route graph that stays on the leg; the chain's links always taken
and every other link of its routes dropped (shortcuts closed by barriers, roads off the lap); the base's stop signs at its
end / start replaced by links into the chain and back. Distances along the new path. Traffic routes: the base's (traffic
on the leg: later).
"""
import heapq
import math
import struct

HDR, PT = 0x428, 0x70
NONE = 0xFF


def say(*a):
    print('[routes]', *a, flush=True)


class Route:
    def __init__(self, d, off):
        self.number = struct.unpack_from('<h', d, off + 0xA)[0]
        self.type, n = struct.unpack_from('<ii', d, off + 0xC)
        self.head = bytearray(d[off:off + HDR])
        self.pts = [bytearray(d[off + HDR + i * PT:off + HDR + (i + 1) * PT]) for i in range(n)]

    def pos(self, i):
        return struct.unpack_from('<ff', self.pts[i], 0)

    def sign(self, i):
        return self.pts[i][0x2C]

    def blob(self):
        h = bytearray(self.head)
        struct.pack_into('<h', h, 0xA, self.number)
        struct.pack_into('<ii', h, 0x10, len(self.pts), len(self.pts))
        xs = [self.pos(i)[0] for i in range(len(self.pts))]
        ys = [self.pos(i)[1] for i in range(len(self.pts))]
        struct.pack_into('<ffff', h, 0x418, min(xs), min(ys), max(xs), max(ys))
        for p in self.pts:
            p[0x6F] = self.number & 0xFF
        return bytes(h) + b''.join(bytes(p) for p in self.pts)


def read(d, top):
    routes, signs = {}, []
    for cid, o, s in top(d):
        if cid == 0x34121:
            p = o
            while p < o + s:
                r = Route(d, p)
                routes[r.number] = r
                p += HDR + len(r.pts) * PT
        elif cid == 0x34122:
            signs = [bytearray(d[o + k * 12:o + (k + 1) * 12]) for k in range(s // 12)]
    return routes, signs


def sign_fields(sg):
    w = struct.unpack_from('<I', sg, 0)[0]
    return dict(route=struct.unpack_from('<b', sg, 0)[0], kind=(w >> 8) & 7, back=(w >> 11) & 1, point=w >> 16)


def set_sign(sg, route, point, kind, back):
    w = struct.unpack_from('<I', sg, 0)[0]
    w = (w & 0x0000F000) | (route & 0xFF) | (kind & 7) << 8 | (back & 1) << 11 | (point & 0xFFFF) << 16
    struct.pack_into('<I', sg, 0, w)
    struct.pack_into('<f', sg, 4, 0.0)


def reverse_route(r):
    """TrackRoute::ReverseRoute as data (TrackRoute.c 0x1bf4f8 / TrackRoutePoint::ReversePoint)"""
    r.pts.reverse()
    for p in r.pts:
        x, y, z, dx, dy, L, lw, rw, bank, fwd = struct.unpack_from('<10f', p, 0)
        struct.pack_into('<10f', p, 0, x + dx * L, y + dy * L, z + fwd * L, -dx, -dy, L, rw, lw, -bank, -fwd)
        offs = list(struct.unpack_from('<21h', p, 0x30))
        spds = list(p[0x5A:0x5A + 21])
        for k in range(10):
            offs[k], offs[k + 10] = offs[k + 10], offs[k]
            spds[k], spds[k + 10] = spds[k + 10], spds[k]
        struct.pack_into('<21h', p, 0x30, *offs)
        p[0x5A:0x5A + 21] = bytes(spds)
    info = [r.head[0x28 + k * 0x30:0x28 + (k + 1) * 0x30] for k in range(21)]
    for k in range(10):
        info[k], info[k + 10] = info[k + 10], info[k]
    r.head[0x28:0x28 + 21 * 0x30] = b''.join(info)


def path_distance(path, dist, closed=True):
    """a point's DistanceAroundTrack: its projection on path 0 (points with their distances)"""
    n = len(path)

    def f(x, y):
        best = (1e18, 0.0)
        for i in range(n if closed else n - 1):
            a, b = path[i], path[(i + 1) % n]
            da, db = dist[i], dist[i + 1] if i + 1 < len(dist) else dist[-1]
            vx, vy = b[0] - a[0], b[1] - a[1]
            L2 = vx * vx + vy * vy or 1e-9
            t = max(0.0, min(1.0, ((x - a[0]) * vx + (y - a[1]) * vy) / L2))
            dd = math.hypot(x - a[0] - t * vx, y - a[1] - t * vy)
            if dd < best[0]:
                best = (dd, da + t * (db - da))
        return best[1]
    return f


def line_dist(x, y, line):
    best = 1e18
    for a, b in zip(line, line[1:]):
        vx, vy = b[0] - a[0], b[1] - a[1]
        L2 = vx * vx + vy * vy or 1e-9
        t = max(0.0, min(1.0, ((x - a[0]) * vx + (y - a[1]) * vy) / L2))
        best = min(best, math.hypot(x - a[0] - t * vx, y - a[1] - t * vy))
    return best


def chain(routes, signs, leg):
    """the donor's routes along the leg: a shortest path over (route, point) - along a route to its next point, or over a
    drivable sign (not backwards, kind 0 / 1 / 2 / 4) - each step costing its length + 8 x its distance from the leg;
    from the point nearest the leg's start to the one nearest its end. Returns [(route, first, last)] and the links used."""
    nodes = [(rn, i) for rn, r in routes.items() for i in range(len(r.pts))]
    off = {nd: line_dist(*routes[nd[0]].pos(nd[1]), leg) for nd in nodes}
    start = min(nodes, key=lambda nd: math.dist(routes[nd[0]].pos(nd[1]), leg[0]) + 4 * off[nd])
    end = min(nodes, key=lambda nd: math.dist(routes[nd[0]].pos(nd[1]), leg[-1]) + 4 * off[nd])

    def steps(nd):
        rn, i = nd
        r = routes[rn]
        if i + 1 < len(r.pts):
            yield (rn, i + 1), 'next'
        s = r.sign(i)
        if s != NONE:
            f = sign_fields(signs[s])
            if not f['back'] and f['kind'] in (0, 1, 2, 4) and f['route'] in routes:
                yield (f['route'], f['point']), 'sign'
    best = {start: 0.0}
    prev = {}
    q = [(0.0, start)]
    while q:
        c, nd = heapq.heappop(q)
        if nd == end:
            break
        if c > best.get(nd, 1e18):
            continue
        for nx, how in steps(nd):
            step = math.dist(routes[nd[0]].pos(nd[1]), routes[nx[0]].pos(nx[1])) + 8 * off[nx]
            if c + step < best.get(nx, 1e18):
                best[nx] = c + step
                prev[nx] = (nd, how)
                heapq.heappush(q, (c + step, nx))
    if end not in prev:
        raise SystemExit('[routes] no way along the leg through the donor\'s routes: stop')
    walk = [end]
    while walk[-1] != start:
        walk.append(prev[walk[-1]][0])
    walk.reverse()
    pieces, links = [], []
    for k, nd in enumerate(walk):
        if k and prev[nd][1] == 'sign':
            links.append((walk[k - 1], nd))
        if not pieces or pieces[-1][0] != nd[0] or (k and prev[nd][1] == 'sign'):
            pieces.append([nd[0], nd[1], nd[1]])
        else:
            pieces[-1][2] = nd[1]
    worst = max(off[nd] for nd in walk)
    return [tuple(p) for p in pieces], links, worst, start, end


def build(db, dd, top, R, lap, lap_dist, leg, tall_walls=(), segments=False):
    """the racing routes (0x34121) and signposts (0x34122) for the stitched file"""
    base_routes, base_signs = read(db, top)
    donor_routes, donor_signs = read(dd, top)
    racing = {n: r for n, r in donor_routes.items() if r.type == 0}

    # the leg runs the donor backwards? (its routes' directions against the leg's)
    votes = 0
    for r in racing.values():
        for i in range(0, len(r.pts), 4):
            x, y = r.pos(i)
            if line_dist(x, y, leg) < 10:
                dx, dy = struct.unpack_from('<ff', r.pts[i], 0xC)
                k = min(range(len(leg) - 1), key=lambda j: line_dist(x, y, leg[j:j + 2]))
                vx, vy = leg[k + 1][0] - leg[k][0], leg[k + 1][1] - leg[k][1]
                votes += 1 if dx * vx + dy * vy > 0 else -1
    backwards = votes < 0
    R['_leg_backwards'] = backwards  # (stitch_cops.py: the donor's directions flipped on the leg)
    if backwards:
        for r in racing.values():
            reverse_route(r)
        for sg in donor_signs:
            f = sign_fields(sg)
            if 0 <= f['route'] < 50 and f['route'] in racing:  # (Signpost::ReverseSigns: racing routes only)
                set_sign(sg, f['route'], len(racing[f['route']].pts) - 1 - f['point'], f['kind'], 1 - f['back'])
    say(f'the leg runs route {R["donor"]}\'s routes {"backwards: reversed as the game reverses them" if backwards else "forwards"} ({votes:+d})')

    # the donor's routes on the lap: most of them near the leg, none far off it, none through a closed shortcut
    reach, near = R.get('ai_reach', 150), R.get('ai_near', 0.15)
    pins = [(p['x'], p['y']) for p in R.get('block_shortcuts', [])]
    kept = []
    for rn, r in sorted(racing.items()):
        ds = [line_dist(*r.pos(i), leg) for i in range(len(r.pts))]
        pin = min((math.dist(r.pos(i), q) for i in range(len(r.pts)) for q in pins), default=1e9)
        if max(ds) <= reach and sum(v < 40 for v in ds) >= near * len(ds) and pin > 15:
            kept.append(rn)
    say(f'route {R["donor"]}\'s racing routes on the lap: {", ".join(f"r{n}" for n in kept)}')

    # (H114: racing routes up to 48 only - tTrackGraph::tTrackGraph, the cops' graph, takes routes 0..48 (i < 0x31); the
    # leg's branch numbered 49 was left out of it and the cops stopped chasing on the whole leg)
    free = [n for n in range(49) if n not in base_routes]
    if len(free) < len(kept):
        raise SystemExit('[routes] no room for the donor\'s routes: stop')
    renum = dict(zip(kept, free[-len(kept):]))
    # links: (route object, point) -> (route object, point, kind, back); the base's as they are
    links = {}
    for rn, r in base_routes.items():
        for i in range(len(r.pts)):
            if r.sign(i) != NONE:
                f = sign_fields(base_signs[r.sign(i)])
                links[(rn, i)] = [f['route'], f['point'], f['kind'], f['back'], bytes(base_signs[r.sign(i)][8:12])]
    for rn in kept:
        r = racing[rn]
        for i in range(len(r.pts)):
            if r.sign(i) != NONE:
                f = sign_fields(donor_signs[r.sign(i)])
                if f['route'] in renum:
                    links[(renum[rn], i)] = [renum[f['route']], f['point'], f['kind'], f['back'], bytes(donor_signs[r.sign(i)][8:12])]
    new_routes = {}
    for rn in kept:
        r = racing[rn]
        r.number = renum[rn]
        for p in r.pts:
            w = struct.unpack_from('<I', p, 0x2C)[0]
            w = (w & ~0xFF & ~(0x3F << 8) & ~(0x3F << 22)) | NONE | (63 << 8) | (63 << 22)  # (no roadblock / radar trap)
            struct.pack_into('<I', p, 0x2C, w)
        new_routes[r.number] = r
    allr = dict(base_routes)
    allr.update(new_routes)

    def forward_links(n):
        return sorted((i, l) for (rn, i), l in links.items() if rn == n and not l[3])

    # a kept route whose continuation went to a dropped route: its last drivable link to a kept one always taken
    for n in new_routes:
        fl = forward_links(n)
        r = allr[n]
        ends = [l for i, l in fl if l[2] == 2 and i >= len(r.pts) - 6]
        if not ends and fl:
            i, l = fl[-1]
            if l[2] != 2:
                say(f'r{n}: its way on is r{l[0]} (its continuation left the lap): always taken from point {i}')
                l[2] = 2
            # its points past that link: a road that only led into a dropped route (r44's tail: the south road beside
            # the island before pin 3 - a dead end now; two AI stuck there, the lead's run 2026-11-23): dropped
            if i + 1 < len(r.pts):
                say(f'r{n}: its {len(r.pts) - 1 - i} points past it dropped (they led only into a dropped route)')
                trim_back(allr, links, n, i)

    # the joins: the base's end (its stop) -> the nearest kept point; the nearest kept route end -> the base's start
    def stop(back):
        for (rn, i), l in links.items():
            if l[2] == 3 and l[3] == back and allr[rn].type == 0:
                return rn, i
        raise SystemExit('[routes] no stop sign in the base\'s routes: stop')
    end_rn, end_i = stop(0)
    start_rn, start_i = stop(1)
    del links[(end_rn, end_i)], links[(start_rn, start_i)]
    end_i = len(allr[end_rn].pts) - 1  # (the stop stood a few points before the base's last: its road goes on to the join)
    while (end_rn, end_i) in links:
        end_i -= 1
    cands = [(n, i) for n in new_routes for i in range(len(allr[n].pts)) if (n, i) not in links]
    if R.get('_hair'):  # the base's road driven on (stitch_track.py's trace): the base's end route extended along it
        end_i, fn, fi = drive_on(allr, links, end_rn, end_i, R['_hair'], cands, base_routes)
    at = allr[end_rn].pos(end_i)
    if not R.get('_hair'):
        fn, fi = min(cands, key=lambda c: math.dist(allr[c[0]].pos(c[1]), at))
    links[(end_rn, end_i)] = [fn, fi, 2, 0, b'\0' * 4]
    links[(fn, fi)] = [end_rn, end_i, 2, 1, b'\0' * 4]
    target = allr[start_rn].pos(0)
    ends = [n for n in new_routes if not any(l[2] == 2 and i >= len(allr[n].pts) - 6 for i, l in forward_links(n))]
    ln = min(ends, key=lambda n: math.dist(allr[n].pos(len(allr[n].pts) - 1), target))
    li = min((i for i in range(len(allr[ln].pts)) if (ln, i) not in links), key=lambda i: math.dist(allr[ln].pos(i), target))
    si = 0 if (start_rn, 0) not in links else start_i
    links[(ln, li)] = [start_rn, si, 2, 0, b'\0' * 4]
    links[(start_rn, si)] = [ln, li, 2, 1, b'\0' * 4]
    say(f'joins: r{end_rn}.{end_i} -> r{fn}.{fi} ({math.dist(at, allr[fn].pos(fi)):.0f} apart), '
        f'r{ln}.{li} -> r{start_rn}.{si} ({math.dist(allr[ln].pos(li), allr[start_rn].pos(si)):.0f} apart)')

    # dead ends: a kept route with no way on (the AI would stop there)
    dead = [n for n in new_routes if not any(l[2] == 2 for i, l in forward_links(n))]
    if dead:
        raise SystemExit(f'[routes] dead ends: {dead}: stop')

    if segments:  # (stitch_track.py: where the racers drive - every racing step reachable from the start, joins included)
        start = (start_rn, si)
        seen, todo, segs = {start}, [start], []
        while todo:
            n, i = todo.pop()
            nxt = []
            if i + 1 < len(allr[n].pts):
                nxt.append((n, i + 1))
            l = links.get((n, i))
            if l and not l[3] and l[2] in (0, 1, 2, 4) and l[0] in allr and allr[l[0]].type == 0:
                nxt.append((l[0], l[1]))
            for m in nxt:
                segs.append((allr[n].pos(i), allr[m[0]].pos(m[1])))
                if m not in seen:
                    seen.add(m)
                    todo.append(m)
        joins = [(allr[end_rn].pos(end_i), allr[fn].pos(fi)), (allr[ln].pos(li), allr[start_rn].pos(si))]
        # each forward driving line's own path (offsets right of the centre), every reached step
        line_segs = []
        for n, i in seen:
            r = allr[n]
            if i + 1 >= len(r.pts):
                continue
            (x0, y0), (x1, y1) = r.pos(i), r.pos(i + 1)
            d0, d1 = struct.unpack_from('<2f', r.pts[i], 0xC), struct.unpack_from('<2f', r.pts[i + 1], 0xC)
            for k in range(10):
                o0 = struct.unpack_from('<h', r.pts[i], 0x30 + 2 * k)[0] / 256
                o1 = struct.unpack_from('<h', r.pts[i + 1], 0x30 + 2 * k)[0] / 256
                line_segs.append(((x0 + d0[1] * o0, y0 - d0[0] * o0), (x1 + d1[1] * o1, y1 - d1[0] * o1)))
        R['_line_segs'] = line_segs
        lanes = []
        if R.get('traffic_on_leg', True):
            for t in add_traffic(dd, top, allr, links, (end_rn, len(allr[end_rn].pts) - 1), (start_rn, 0), leg, R, tall_walls) or ():
                # (x, y, z: stitch_track keeps the lanes clear of walls standing at their height)
                lanes += [(allr[t].pos(k) + (struct.unpack_from('<f', allr[t].pts[k], 8)[0],),
                           allr[t].pos(k + 1) + (struct.unpack_from('<f', allr[t].pts[k + 1], 8)[0],)) for k in range(len(allr[t].pts) - 1)]
        return segs, joins, lanes

    # traffic (H111, the night of 2026-11-23): the donor's traffic along the leg spliced in where the base's traffic U-turns
    if R.get('traffic_on_leg', True):
        add_traffic(dd, top, allr, links, (end_rn, len(allr[end_rn].pts) - 1), (start_rn, 0), leg, R, tall_walls)

    # the signposts again from the links (each target point carrying a sign itself: Signpost::SetDistances reads it)
    signs = []
    for (rn, i), l in sorted(links.items()):
        sg = bytearray(12)
        set_sign(sg, l[0], l[1], l[2], l[3])
        sg[8:12] = l[4]
        allr[rn].pts[i][0x2C] = len(signs)
        signs.append(sg)
    for n, r in allr.items():
        for i, p in enumerate(r.pts):
            if (n, i) not in links:
                p[0x2C] = NONE
    for (rn, i), l in links.items():
        if (l[0], l[1]) not in links:
            raise SystemExit(f'[routes] r{rn}.{i} -> r{l[0]}.{l[1]}: its target has no sign (SetDistances reads it): stop')

    # distances along the new path, every racing route
    proj = path_distance(lap, lap_dist, closed=False)
    for r in allr.values():
        if True:  # (racing and traffic: ReverseTrafficRoutePoint reads it too)
            for i, p in enumerate(r.pts):
                struct.pack_into('<f', p, 0x28, proj(*r.pos(i)))

    # checks: every sign points at a route and point that exist; no point links to a missing sign
    for r in allr.values():
        for i in range(len(r.pts)):
            s = r.sign(i)
            if s != NONE:
                f = sign_fields(signs[s])
                if f['route'] not in allr or f['point'] >= len(allr[f['route']].pts):
                    raise SystemExit(f'[routes] r{r.number}.{i}: sign {s} to r{f["route"]}.{f["point"]}: no such point: stop')
    if len(signs) >= NONE:
        raise SystemExit('[routes] too many signposts: stop')
    blob = b''.join(allr[n].blob() for n in sorted(allr, key=lambda n: (allr[n].type, n)))
    say(f'{sum(1 for r in allr.values() if r.type == 0)} racing routes ({len(new_routes)} from route {R["donor"]}: '
        f'{", ".join(f"r{a}->r{b}" for a, b in renum.items())}), {len(signs)} signposts')
    return blob, b''.join(bytes(s) for s in signs)


LANE = 5.8  # the traffic lane: 5.8 units right of the racing line (route 23's traffic routes, median 5.5 .. 6.2)


def graph_path(allr, links, frm, to, rev=False, kinds=(0, 1, 2, 4), cost_off=None):
    """the shortest way over route points (next point, or a drivable link; rev: against them) from node frm to node to"""
    def steps(nd):
        n, i = nd
        r = allr[n]
        if not rev:
            if i + 1 < len(r.pts):
                yield (n, i + 1)
            l = links.get(nd)
            if l and not l[3] and l[2] in kinds and l[0] in allr:
                yield (l[0], l[1])
        else:
            if i > 0:
                yield (n, i - 1)
            for src, l in back_of.get(nd, ()):
                yield src
    back_of = {}
    if rev:
        for src, l in links.items():
            if not l[3] and l[2] in kinds and l[0] in allr:
                back_of.setdefault((l[0], l[1]), []).append((src, l))
    best, prev, q = {frm: 0.0}, {}, [(0.0, frm)]
    while q:
        c, nd = heapq.heappop(q)
        if nd == to:
            break
        if c > best.get(nd, 1e18):
            continue
        for nx in steps(nd):
            if nx[0] not in allr or not 0 <= nx[1] < len(allr[nx[0]].pts):
                continue
            step = math.dist(allr[nd[0]].pos(nd[1]), allr[nx[0]].pos(nx[1])) + (cost_off(nx) if cost_off else 0)
            if c + step < best.get(nx, 1e18):
                best[nx], prev[nx] = c + step, nd
                heapq.heappush(q, (c + step, nx))
    if to != frm and to not in prev:
        return None
    walk = [to]
    while walk[-1] != frm:
        walk.append(prev[walk[-1]])
    return walk[::-1]


def lane_points(centre, z, template):
    """traffic points along a centre line, LANE to the right of the way it runs (as the game's traffic routes lie)"""
    pts = []
    n = len(centre)
    for k in range(n):
        a, b = centre[max(0, k - 1)], centre[min(n - 1, k + 1)]
        dx, dy = b[0] - a[0], b[1] - a[1]
        L = math.hypot(dx, dy) or 1.0
        dx, dy = dx / L, dy / L
        p = bytearray(template)
        struct.pack_into('<3f', p, 0, centre[k][0] + dy * LANE, centre[k][1] - dx * LANE, z[k])
        struct.pack_into('<2f', p, 0xC, dx, dy)
        pts.append(p)
    return pts


def fix_points(pts, number):
    """lengths and slopes from the points themselves; no signs, roadblocks, radar traps; the route's number"""
    for k, p in enumerate(pts):
        if k + 1 < len(pts):
            x0, y0, z0 = struct.unpack_from('<3f', p, 0)
            x1, y1, z1 = struct.unpack_from('<3f', pts[k + 1], 0)
            L = math.hypot(x1 - x0, y1 - y0)
            struct.pack_into('<f', p, 0x14, L)
            if L > 0:
                struct.pack_into('<2f', p, 0xC, (x1 - x0) / L, (y1 - y0) / L)
                struct.pack_into('<f', p, 0x24, (z1 - z0) / L)
        w = struct.unpack_from('<I', p, 0x2C)[0]
        w = (w & ~0xFF & ~(0x3F << 8) & ~(0x3F << 22)) | NONE | (63 << 8) | (63 << 22)
        struct.pack_into('<I', p, 0x2C, w)
        p[0x6F] = number & 0xFF


def add_traffic(dd, top, allr, links, junction, start, leg, R, tall_walls=()):
    """the base's two traffic U-turns (a link from one direction's routes, 50..59, to the other's, 60..69: at the base's
    end and past its start) replaced by two new routes over the leg: the end's arriving route -> connector -> the donor's
    traffic along the leg -> connector -> the start's departing route of the same direction, and the same the other way"""
    donor, _ = read(dd, top)
    dsigns = read(dd, top)[1]
    dt = {n: r for n, r in donor.items() if r.type == 1}
    dlinks = {}
    for n, r in dt.items():
        for i in range(len(r.pts)):
            if r.sign(i) != NONE:
                f = sign_fields(dsigns[r.sign(i)])
                if f['route'] in dt:
                    dlinks[(n, i)] = [f['route'], f['point'], f['kind'], f['back'], b'\0' * 4]
    uturns = [(src, l) for src, l in links.items() if allr[src[0]].type == 1 and not l[3] and l[0] in allr
              and allr[l[0]].type == 1 and src[0] // 10 != l[0] // 10]
    jpos, spos = allr[junction[0]].pos(junction[1]), allr[start[0]].pos(start[1])
    at_end = [u for u in uturns if math.dist(allr[u[0][0]].pos(u[0][1]), jpos) < math.dist(allr[u[0][0]].pos(u[0][1]), spos)]
    at_start = [u for u in uturns if u not in at_end]
    if len(at_end) != 1 or len(at_start) != 1:
        say(f'traffic: the base\'s U-turns not found as two ({len(uturns)}): traffic left as it was')
        return
    (e_src, e_l), (s_src, s_l) = at_end[0], at_start[0]
    racing = {n: r for n, r in allr.items() if r.type == 0}
    rnodes = [(n, i) for n, r in racing.items() for i in range(len(r.pts))]

    def nearest(nodes, routes, pos):
        return min(nodes, key=lambda nd: math.dist(routes[nd[0]].pos(nd[1]), pos))
    off = {}

    def leg_cost(nd):
        if nd not in off:
            off[nd] = line_dist(*dt[nd[0]].pos(nd[1]), leg)
        return 8 * off[nd]
    dnodes = [(n, i) for n, r in dt.items() for i in range(len(r.pts))]
    made = []
    for name, src, dst, frm_pos, to_pos, group in (
            ('with the race', e_src, (s_l[0], s_l[1]), jpos, spos, e_src[0] // 10),
            ('against it', s_src, (e_l[0], e_l[1]), spos, jpos, s_src[0] // 10)):
        # the donor's traffic points that run this way along the leg (near it: their direction against the leg's; a
        # little farther, on the other road of a split: any), the way through them only
        want = 1 if name == 'with the race' else -1

        def fits(nd):
            x, y = dt[nd[0]].pos(nd[1])
            dist = line_dist(x, y, leg)
            if dist > 140:
                return False
            if dist > 45:
                return True
            k = min(range(len(leg) - 1), key=lambda j: line_dist(x, y, leg[j:j + 2]))
            dx, dy = struct.unpack_from('<ff', dt[nd[0]].pts[nd[1]], 0xC)
            return (dx * (leg[k + 1][0] - leg[k][0]) + dy * (leg[k + 1][1] - leg[k][1])) * want > 0
        ok = {nd for nd in dnodes if fits(nd)}
        near = [nd for nd in ok if line_dist(*dt[nd[0]].pos(nd[1]), leg) < 45]
        a, b = nearest(near, dt, frm_pos), nearest(near, dt, to_pos)
        walk = graph_path(dt, dlinks, a, b, cost_off=lambda nd: leg_cost(nd) if nd in ok else 1e7)
        if not walk:
            say(f'traffic {name}: no way through route {R["donor"]}\'s traffic: left as it was')
            continue
        # connectors over the racing routes: from the base's arriving point to the leg's first, its last to the departing
        rev = name != 'with the race'
        p_from, p_to = allr[src[0]].pos(src[1]), dt[walk[0][0]].pos(walk[0][1])
        c1 = graph_path(allr if False else racing, links, nearest(rnodes, racing, p_from), nearest(rnodes, racing, p_to), rev=rev)
        p_from2, p_to2 = dt[walk[-1][0]].pos(walk[-1][1]), allr[dst[0]].pos(dst[1])
        c2 = graph_path(racing, links, nearest(rnodes, racing, p_from2), nearest(rnodes, racing, p_to2), rev=rev)
        if c1 is None or c2 is None:
            say(f'traffic {name}: no racing line to join it on: left as it was')
            continue
        template = bytes(dt[walk[0][0]].pts[walk[0][1]])

        def lanes(c):
            centre = [racing[n].pos(i) for n, i in c]
            z = [struct.unpack_from('<f', racing[n].pts[i], 8)[0] for n, i in c]
            return lane_points(centre, z, template)[1:-1]
        pts = lanes(c1) + [bytearray(dt[n].pts[i]) for n, i in walk] + lanes(c2)
        number = next(k for k in range(group * 10, group * 10 + 10) if k not in allr)
        r = Route.__new__(Route)
        r.number, r.type = number, 1
        r.head = bytearray(dt[walk[0][0]].head)
        r.pts = pts
        moved = clear_of_walls(pts, racing, tall_walls)
        fix_points(pts, number)
        allr[number] = r
        del links[src]
        links.pop((dst[0], dst[1]), None)
        links[src] = [number, 0, 2, 0, b'\0' * 4]
        links[(number, 0)] = [src[0], src[1], 2, 1, b'\0' * 4]
        links[(number, len(pts) - 1)] = [dst[0], dst[1], 2, 0, b'\0' * 4]
        links[dst] = [number, len(pts) - 1, 2, 1, b'\0' * 4]
        made.append(number)
        legs = sorted({n for n, _ in walk})
        say(f'traffic {name}: route t{number}, {len(pts)} points ({moved} pulled toward the racing line, clear of walls): {len(lanes(c1))} joining from t{src[0]}.{src[1]}, '
            f'{len(walk)} of route {R["donor"]}\'s t{"/t".join(map(str, legs))}, {len(lanes(c2))} on to t{dst[0]}.{dst[1]}')
    return made


def crosses(a, b, c, d):
    def o(p, q, r):
        return (q[0] - p[0]) * (r[1] - p[1]) - (q[1] - p[1]) * (r[0] - p[0])
    return o(a, b, c) * o(a, b, d) < 0 and o(c, d, a) * o(c, d, b) < 0


def clear_of_walls(pts, racing, walls):
    """traffic points whose segment crosses an infinitely high wall moved a unit at a time toward the nearest racing point
    (the lane sits 5.8 off the racing line: at a junction's corners it met the edges); returns how many moved"""
    grid = {}
    for a, b in walls:
        for i in range(int(min(a[0], b[0]) // 32), int(max(a[0], b[0]) // 32) + 1):
            for j in range(int(min(a[1], b[1]) // 32), int(max(a[1], b[1]) // 32) + 1):
                grid.setdefault((i, j), []).append((a, b))
    rpts = [r.pos(i) for r in racing.values() for i in range(len(r.pts))]
    rgrid = {}
    for q in rpts:
        rgrid.setdefault((int(q[0] // 32), int(q[1] // 32)), []).append(q)

    def pos(k):
        return struct.unpack_from('<2f', pts[k], 0)

    def bad(k):
        if k + 1 >= len(pts):
            return False
        a, b = pos(k), pos(k + 1)
        for i in range(int(min(a[0], b[0]) // 32), int(max(a[0], b[0]) // 32) + 1):
            for j in range(int(min(a[1], b[1]) // 32), int(max(a[1], b[1]) // 32) + 1):
                for w in grid.get((i, j), ()):
                    if crosses(a, b, w[0], w[1]):
                        return True
        return False
    moved = set()
    for _round in range(8):
        hits = [k for k in range(len(pts) - 1) if bad(k)]
        if not hits:
            break
        for k in hits:
            for m in (k, k + 1):
                x, y = pos(m)
                near = [q for i in range(int(x // 32) - 1, int(x // 32) + 2) for j in range(int(y // 32) - 1, int(y // 32) + 2)
                        for q in rgrid.get((i, j), ())]
                if not near:
                    continue
                q = min(near, key=lambda q: math.dist(q, (x, y)))
                d = math.dist(q, (x, y))
                if d > 0.5:
                    struct.pack_into('<2f', pts[m], 0, x + (q[0] - x) / d, y + (q[1] - y) / d)
                    moved.add(m)
    left = sum(1 for k in range(len(pts) - 1) if bad(k))
    if left:
        say(f'  {left} traffic segments still cross a wall')
    return len(moved)


def line_limits(routes):
    """per driving line, from the base's own recorded lines: the cornering (speed^2 x curvature) and braking / speeding
    up ((v0^2 - v1^2) / 2 length) the game's lines use - their 90th percentiles"""
    lat, dec, acc = [[] for _ in range(21)], [[] for _ in range(21)], [[] for _ in range(21)]
    for r in routes.values():
        if r.type:
            continue
        for i in range(1, len(r.pts) - 1):
            h0 = struct.unpack_from('<2f', r.pts[i - 1], 0xC)
            h1 = struct.unpack_from('<2f', r.pts[i + 1], 0xC)
            L = struct.unpack_from('<f', r.pts[i - 1], 0x14)[0] + struct.unpack_from('<f', r.pts[i], 0x14)[0]
            Ls = struct.unpack_from('<f', r.pts[i], 0x14)[0]
            if L <= 0 or Ls <= 0:
                continue
            kap = abs(math.atan2(h0[0] * h1[1] - h0[1] * h1[0], h0[0] * h1[0] + h0[1] * h1[1])) / L
            for k in range(21):
                v, v2 = r.pts[i][0x5A + k], r.pts[i + 1][0x5A + k]
                if not v:
                    continue
                if kap > 0.01:
                    lat[k].append(v * v * kap)
                (dec if v2 < v else acc)[k].append(abs(v * v - v2 * v2) / (2 * Ls))

    def p90(a, default):
        a = sorted(x for x in a if x > 0)
        return a[9 * len(a) // 10] if a else default
    return [p90(lat[k], 40.0) for k in range(21)], [p90(dec[k], 10.0) for k in range(21)], [p90(acc[k], 5.0) for k in range(21)]


def drive_on(allr, links, end_rn, end_i, hair, cands, base_routes, spacing=12.0, ahead=25.0):
    """the base's end route extended along the traced road (hair: [(x, y, z, left, right)]) and on, a smooth curve, into
    the first kept point at least `ahead` past the trace's end running its way; that route's points before it (the
    bridge east of the lead's pin 2 barrier: nobody drives or is put back there) dropped. Speeds per line from the
    base's own cornering / braking (line_limits), the base's last points braking for it too; offsets eased from the
    end route's to 0 (the road's centre) and on to the target's. Returns the new end point and the target (route, 0)."""
    r = allr[end_rn]
    del r.pts[end_i + 1:]
    # the trace, a point every `spacing`
    pts3, acc_d = [hair[0]], 0.0
    for q0, q in zip(hair, hair[1:]):
        acc_d += math.dist(q0[:2], q[:2])
        if acc_d >= spacing:
            pts3.append(q)
            acc_d = 0.0
    ex, ey = hair[-1][0] - hair[-4][0], hair[-1][1] - hair[-4][1]
    L = math.hypot(ex, ey)
    ex, ey = ex / L, ey / L
    end = hair[-1]
    best = None
    for n, i in cands:
        q = allr[n].pos(i)
        dx, dy = struct.unpack_from('<2f', allr[n].pts[i], 0xC)
        along = (q[0] - end[0]) * ex + (q[1] - end[1]) * ey
        if along >= ahead and dx * ex + dy * ey > 0.5 and math.dist(q, end[:2]) < 3 * ahead:
            if best is None or math.dist(q, end[:2]) < best[0]:
                best = (math.dist(q, end[:2]), n, i)
    if best is None:
        raise SystemExit('[routes] the traced road meets no kept route ahead: stop')
    _, fn, fi = best
    tgt = allr[fn].pts[fi]
    # a cubic curve from the trace's end into the target, its heading at both ends
    P0, P3 = end[:2], allr[fn].pos(fi)
    tx, ty = struct.unpack_from('<2f', tgt, 0xC)
    D = math.dist(P0, P3)
    P1, P2 = (P0[0] + ex * D / 3, P0[1] + ey * D / 3), (P3[0] - tx * D / 3, P3[1] - ty * D / 3)
    z0, z3 = end[2], struct.unpack_from('<f', tgt, 8)[0]
    m = max(2, int(D // (spacing / 2)))
    curve = []
    for k in range(1, m):
        t = k / m
        u = 1 - t
        x = u ** 3 * P0[0] + 3 * u * u * t * P1[0] + 3 * u * t * t * P2[0] + t ** 3 * P3[0]
        y = u ** 3 * P0[1] + 3 * u * u * t * P1[1] + 3 * u * t * t * P2[1] + t ** 3 * P3[1]
        wl, wr = struct.unpack_from('<2f', tgt, 0x18)
        curve.append((x, y, z0 + (z3 - z0) * t, end[3] + (wl - end[3]) * t, end[4] + (wr - end[4]) * t))
    new = pts3[1:] + curve
    last = r.pts[-1]
    made = []
    for q in new:
        p = bytearray(last)
        struct.pack_into('<3f', p, 0, q[0], q[1], q[2])
        struct.pack_into('<2f', p, 0x18, q[3], q[4])
        struct.pack_into('<f', p, 0x20, 0.0)
        made.append(p)
    first_new = len(r.pts)
    keep = bytes(r.pts[-1][0x2C:0x30])
    r.pts.extend(made)
    fix_points(r.pts[first_new - 1:], r.number)  # (lengths, headings, slopes; no sign / roadblock / radar on the new points)
    r.pts[first_new - 1][0x2C:0x30] = keep  # (the base's last point keeps its own)
    lx, ly, lz = struct.unpack_from('<3f', r.pts[-1], 0)  # (the last runs on to the target)
    Lt = math.hypot(P3[0] - lx, P3[1] - ly)
    struct.pack_into('<2f', r.pts[-1], 0xC, (P3[0] - lx) / Lt, (P3[1] - ly) / Lt)
    struct.pack_into('<f', r.pts[-1], 0x14, Lt)
    struct.pack_into('<f', r.pts[-1], 0x24, (z3 - lz) / Lt)
    # offsets: the end route's eased to 0 over 4 points, 0 round the road, eased to the target's over the curve
    n_new = len(made)
    o_end = struct.unpack_from('<21h', last, 0x30)
    o_tgt = struct.unpack_from('<21h', tgt, 0x30)
    for j, p in enumerate(made):
        a = max(0.0, 1 - (j + 1) / 4)
        b = max(0.0, (j - len(pts3) + 2) / max(1, len(curve)))
        lim = max(0.0, min(struct.unpack_from('<2f', p, 0x18)) - 1.5) * 256
        offs = [o_end[k] * a + o_tgt[k] * b for k in range(21)]
        struct.pack_into('<21h', p, 0x30, *[int(max(-lim, min(lim, v))) for v in offs])
    # speeds: cornering limit per point, then braking back from the target's speed (into the base's own last points)
    lat, dec, accl = line_limits(base_routes)
    allp = r.pts
    for k in range(21):
        v = [p[0x5A + k] for p in allp]
        if not any(v):
            continue
        top = max(v[first_new - 6:first_new] or [0])
        for j in range(first_new, len(allp)):
            a = allp[max(0, j - 2)]
            c = allp[min(len(allp) - 1, j + 2)]
            h0, h1 = struct.unpack_from('<2f', a, 0xC), struct.unpack_from('<2f', c, 0xC)
            Ls = sum(struct.unpack_from('<f', allp[i], 0x14)[0] for i in range(max(0, j - 2), min(len(allp) - 1, j + 2)))
            kap = abs(math.atan2(h0[0] * h1[1] - h0[1] * h1[0], h0[0] * h1[0] + h0[1] * h1[1])) / max(Ls, 1.0)
            v[j] = min(top, math.sqrt(lat[k] / kap) if kap > 1e-4 else top)
        v.append(tgt[0x5A + k])
        for j in range(len(allp) - 1, first_new - 25, -1):  # braking
            Ls = struct.unpack_from('<f', allp[j], 0x14)[0]
            v[j] = min(v[j], math.sqrt(v[j + 1] ** 2 + 2 * dec[k] * Ls))
        for j in range(first_new, len(allp)):  # speeding up out of it
            Ls = struct.unpack_from('<f', allp[j - 1], 0x14)[0]
            v[j] = min(v[j], math.sqrt(v[j - 1] ** 2 + 2 * accl[k] * Ls))
        for j in range(max(0, first_new - 25), len(allp)):
            allp[j][0x5A + k] = max(1, min(255, int(round(v[j]))))
    # the target route's points before the target dropped (with their links and the links into them)
    if fi:
        trim_front(allr, links, fn, fi)
    say(f'r{end_rn} driven on along the road past its end: {len(pts3) - 1} points on the traced road + {len(curve)} on '
        f'to r{fn}.{fi} ({fi} points of r{fn} before it dropped); speeds round it {min(p[0x5A] for p in made)}..'
        f'{max(p[0x5A] for p in made)} (line 0)')
    return len(r.pts) - 1, fn, 0


def trim_front(allr, links, n, j):
    """route n's points before j dropped: links from them (and their twins) gone, links into them gone, the rest shifted"""
    r = allr[n]
    gone = [(src, l) for src, l in list(links.items()) if (src[0] == n and src[1] < j) or (l[0] == n and l[1] < j)]
    for src, l in gone:
        links.pop(src, None)
        tw = (l[0], l[1])
        if tw in links and links[tw][0] == src[0] and links[tw][1] == src[1]:
            links.pop(tw)
    moved = {}
    for src, l in list(links.items()):
        if src[0] == n:
            moved[(n, src[1] - j)] = links.pop(src)
    links.update(moved)
    for l in links.values():
        if l[0] == n:
            l[1] -= j
    del r.pts[:j]


def trim_back(allr, links, n, j):
    """route n's points after j dropped: links from them (with their twins) and links into them gone"""
    r = allr[n]
    gone = [(src, l) for src, l in list(links.items()) if (src[0] == n and src[1] > j) or (l[0] == n and l[1] > j)]
    for src, l in gone:
        links.pop(src, None)
        tw = (l[0], l[1])
        if tw in links and links[tw][0] == src[0] and links[tw][1] == src[1]:
            links.pop(tw)
    del r.pts[j + 1:]

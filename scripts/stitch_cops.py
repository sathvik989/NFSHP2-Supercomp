#!/usr/bin/env python3
"""H113 (the lead 2026-11-23: "traffic first, then cops"): the cops' chunk for a stitched track (stitch_track.py calls build()).

A track's cop data is one chunk 0x80034500 (tCopManager's chunk loader, copmgr.c; PURSUIT_SYSTEM.md section 1) holding three
sub-chunks, each a u32 count then its records:
- 0x34510 speed traps, RadarTrapInfo 0x20: char Name[16], bVector2 Centre +0x10, int BeACopSpawnSpot +0x18 (1: Be A Cop's
  player cop starts here in a forward race), int BeACopReverseSpawnSpot +0x1C (2 in the game's flags: a reverse race's).
- 0x34520 roadblocks, RoadblockInfo 0x1C: char Name[16], bVector2 Centre +0x10, bits at +0x18: Direction:2 (0 both ways,
  1 forward races only, 2 reverse only), SpikeSide:2, Difficulty:2, RoadClosureSpot:1.
- 0x34530 landmarks, Landmark 0x3C: int NumVerts, bVector2 VertsForArea[6] +4, int LandmarkType +0x34 (the cops' speech
  names the place: a location's own list), int IsUncloakTrigger +0x38.
All placed by world position: the game snaps each to its nearest racing route point at the race's start.

The stitched track: the base's entries as they are (its forward is the lap's forward); the donor's traps and roadblocks
lying on the lap (within 15 units of a racing point of the stitched track, or 12 of a traffic lane and 45 of a racing
point) where the base has no entry of its own within
10 units (Rocky Canyons carries Wild Water's for the road they share, at the same places), their direction flipped when the
leg runs the donor backwards (Direction 1 <-> 2, the Be A Cop flags forward <-> reverse); the donor's landmarks that
hold a racing point of the lap (the same location's speech list: checked by the caller); names made unique. Be A Cop
needs exactly one trap per direction: the base's forward start is kept; a direction with none takes the leg's
(Rocky Canyons has no reverse start: Wild Water's forward start, on the leg, becomes the lap's reverse start); a
direction with more than one keeps the first.
"""
import math
import struct

ON = 15.0
PLACE = {}  # roadblock index -> its route point's offset in the routes blob (fit_blocks; H115)
BASE_COUNTS = {'blocks': 0, 'traps': 0}  # (build() sets them: number_points leaves the base's entries alone)
START_AHEAD = 250.0  # (Be A Cop's start past the start line: EA's circuits 220..250)
MAX = 63  # (tCopManager's RealRoadBlockIndexFromDataIndex[64] / RealSpeedTrapIndexFromDataIndex[64]; and a route point
#  holds an entry's index in 6 bits, 63 = none: H114)


def say(*a):
    print('[cops]', *a, flush=True)


def read(d, top):
    """the cop chunk's three lists, or None: traps [name, x, y, fwd, rev], blocks [name, x, y, bits], landmarks [bytes]"""
    for cid, o, size in top(d):
        if cid != 0x80034500:
            continue
        out = {'traps': [], 'blocks': [], 'landmarks': [], 'offset': o}
        a = o
        while a + 8 <= o + size:
            sid, ss = struct.unpack_from('<Ii', d, a)
            p = a + 8
            n = struct.unpack_from('<I', d, p)[0] if ss >= 4 else 0
            for k in range(n):
                if sid == 0x34510:
                    q = p + 4 + k * 0x20
                    x, y, f, r = struct.unpack_from('<ffii', d, q + 16)
                    out['traps'].append([d[q:q + 16], x, y, f, r])
                elif sid == 0x34520:
                    q = p + 4 + k * 0x1C
                    x, y, bits = struct.unpack_from('<ffI', d, q + 16)
                    out['blocks'].append([d[q:q + 16], x, y, bits])
                elif sid == 0x34530:
                    out['landmarks'].append(bytes(d[p + 4 + k * 0x3C:p + 4 + (k + 1) * 0x3C]))
            a += 8 + ss
        return out
    return None


def name_of(raw):
    return raw.split(b'\0')[0].decode('latin1')


def blob(c):
    """the chunk's data (its three sub-chunks)"""
    t = struct.pack('<I', len(c['traps'])) + b''.join(raw[:16] + struct.pack('<ffii', x, y, f, r) for raw, x, y, f, r in c['traps'])
    b = struct.pack('<I', len(c['blocks'])) + b''.join(raw[:16] + struct.pack('<ffI', x, y, bits) for raw, x, y, bits in c['blocks'])
    m = struct.pack('<I', len(c['landmarks'])) + b''.join(c['landmarks'])
    return b''.join(struct.pack('<Ii', sid, len(data)) + data for sid, data in ((0x34510, t), (0x34520, b), (0x34530, m)))


def inside(poly, x, y):
    hit = False
    for i in range(len(poly)):
        (x0, y0), (x1, y1) = poly[i], poly[(i + 1) % len(poly)]
        if (y0 > y) != (y1 > y) and x < x0 + (y - y0) * (x1 - x0) / (y1 - y0):
            hit = not hit
    return hit


def build(db, dd, top, lap_points, lane_points, reversed_leg, ahead_of_start=None):
    """lap_points: every racing route point of the stitched track (x, y, distance around the track); lane_points: its
    traffic routes' points (x, y); ahead_of_start(x, y): (distance past the start line along the lap forward, the same
    reverse, distance off the lap line) - Be A Cop's starts are chosen by it (H115)"""
    cb, cd = read(db, top), read(dd, top)
    if cb is None:
        return None
    BASE_COUNTS.update(blocks=len(cb['blocks']), traps=len(cb['traps']))

    def grid_of(points):
        g = {}
        for p in points:
            g.setdefault((int(p[0] // 32), int(p[1] // 32)), []).append(p)
        return g
    lgrid, tgrid = grid_of(lap_points), grid_of(lane_points)

    def dat_at(x, y):  # (the nearest racing point's distance around the track)
        return min(lap_points, key=lambda q: (q[0] - x) ** 2 + (q[1] - y) ** 2)[2]

    def near(g, x, y, r):
        k = int(r // 32) + 1
        return any(math.dist(q[:2], (x, y)) < r for i in range(int(x // 32) - k, int(x // 32) + k + 1)
                   for j in range(int(y // 32) - k, int(y // 32) + k + 1) for q in g.get((i, j), ()))

    def on_lap(x, y):  # (a wide road's far carriageway - Wild Water's south road - has only the traffic lanes on it)
        return near(lgrid, x, y, ON) or (near(tgrid, x, y, 12.0) and near(lgrid, x, y, 45.0))

    def has(entries, x, y):  # (the base's own entry there: Rocky Canyons carries Wild Water's for the road they share)
        return any(math.dist((e[1], e[2]), (x, y)) < 10.0 for e in entries)
    out = {'traps': [list(t) for t in cb['traps']], 'blocks': [list(b) for b in cb['blocks']], 'landmarks': list(cb['landmarks'])}
    names = {name_of(t[0]) for t in out['traps']} | {name_of(b[0]) for b in out['blocks']}

    def unique(raw):
        n = name_of(raw)
        k = 0
        while n in names:
            k += 1
            n = (name_of(raw)[:13] + 'L%d' % k)[:15]
        names.add(n)
        return n.encode('latin1').ljust(16, b'\0')
    added_t = added_b = added_m = 0
    if cd:
        for raw, x, y, f, r in cd['traps']:
            if on_lap(x, y) and not has(cb['traps'], x, y):
                if reversed_leg:
                    f, r = (1 if r else 0), (1 if f else 0)
                out['traps'].append([unique(raw), x, y, f, r])
                added_t += 1
        for raw, x, y, bits in cd['blocks']:
            if on_lap(x, y) and not has(cb['blocks'], x, y):
                d = bits & 3
                if reversed_leg and d in (1, 2):
                    bits = (bits & ~3) | (3 - d)
                out['blocks'].append([unique(raw), x, y, bits])
                added_b += 1
        for m in cd['landmarks']:
            nv = struct.unpack_from('<i', m, 0)[0]
            vs = struct.unpack_from('<12f', m, 4)
            poly = [(vs[2 * i], vs[2 * i + 1]) for i in range(min(nv, 6))]
            if any(inside(poly, p[0], p[1]) for p in lap_points):
                out['landmarks'].append(m)
                added_m += 1
    # Be A Cop: one start per direction
    # at most 64 of each in the chunk: tCopManager::InitRoadBlockStructures writes RealRoadBlockIndexFromDataIndex[64] for
    # EVERY entry (whatever its direction), the traps' table is [64] too - the donor's spread evenly along the lap kept
    for key, base_n in (('traps', len(cb['traps'])),):  # (the roadblocks: fit_blocks chooses, H115)
        extra = out[key][base_n:]
        room = max(0, MAX - base_n)
        if len(extra) > room:
            extra.sort(key=lambda e: dat_at(e[1], e[2]))
            keep = [extra[round(k * (len(extra) - 1) / max(1, room - 1))] for k in range(room)] if room > 1 else extra[:room]
            say(f'{key}: {len(extra)} from the leg, room for {room} (the game\'s tables hold {MAX}): {room} kept, spread along the lap')
            out[key] = out[key][:base_n] + keep
            if key == 'traps':
                added_t = room
            else:
                added_b = room
    # Be A Cop's player cop starts a little past the race's start line, as EA's circuits have it (Wild Water: 220 units
    # ahead forward, 250 reverse; the lead, H115: the point-to-point tracks' starts were far from the lap's start line): the
    # trap nearest START_AHEAD past the line in each direction (150..600 ahead, within 15 of the lap line) takes the flag
    if ahead_of_start:
        for k, side in ((3, 0), (4, 1)):
            fits = []
            for t in out['traps']:
                a = ahead_of_start(t[1], t[2])
                if 150 <= a[side] <= 600 and a[2] <= 15:
                    fits.append((abs(a[side] - START_AHEAD), t))
            if fits:
                pick = min(fits, key=lambda f: f[0])[1]
                for t in out['traps']:
                    t[k] = 1 if t is pick else 0
            else:
                say(f'Be A Cop {"forward" if k == 3 else "reverse"}: no trap 150..600 past the start line - the old start kept '
                    '(place one in the editor\'s COPS tab)')
    for k, label in ((3, 'forward'), (4, 'reverse')):
        starts = [t for t in out['traps'] if t[k]]
        for t in starts[1:]:
            t[k] = 0
        if starts:
            say(f'Be A Cop {label} start: {name_of(starts[0][0])} ({starts[0][1]:.0f} {starts[0][2]:.0f})' +
                (f' ({len(starts) - 1} more cleared)' if len(starts) > 1 else ''))
        else:
            say(f'Be A Cop {label} start: NONE')
    say(f'traps {len(cb["traps"])} + {added_t} from the leg, roadblocks {len(cb["blocks"])} + {added_b}, landmarks '
        f'{len(cb["landmarks"])} + {added_m}' + (' (the leg runs the donor backwards: directions flipped)' if reversed_leg else ''))
    return blob(out)


def number_points(routes_blob, cops_blob, first=None):
    """H114: each trap / roadblock's index into the chunk written into its nearest racing route point (RoadBlockNumber
    bits 8..13 / RadarTrapNumber bits 22..27 of the word at +0x2C, 63 none), as the game's own files have it: the cops'
    track graph (tTrackGraph::AddEdge) lists them per edge from these, and tTrackGraph::FindRoadBlock / FindSpeedTrap -
    the roadblocks set up ahead of a chased car and the cops sent out from traps - search only those lists. Without them
    the leg had no roadblocks and no new cops. A point holds one of each: an entry whose nearest point is taken goes to
    the next nearest. The base's own entries keep the points its file gave them (EA put some on a branch route, not the
    nearest point): only the entries from `first` on ({'blocks': n, 'traps': n}: the base's counts) are numbered, on
    points with none. Returns the new routes blob."""
    first = first or BASE_COUNTS
    import stitch_routes
    d = bytearray(routes_blob)
    pts = []  # (x, y, offset of the point's word) of every racing point
    p = 0
    while p < len(d):
        number = struct.unpack_from('<h', d, p + 0xA)[0]
        rtype, n = struct.unpack_from('<ii', d, p + 0xC)
        for i in range(n):
            q = p + stitch_routes.HDR + i * stitch_routes.PT
            if rtype == 0:
                pts.append((*struct.unpack_from('<ff', d, q), q))
        p += stitch_routes.HDR + n * stitch_routes.PT
    c = read(struct.pack('<Ii', 0x80034500, len(cops_blob)) + cops_blob, lambda b: [(0x80034500, 8, len(cops_blob))])
    far = 0
    for key, shift in (('blocks', 8), ('traps', 22)):
        taken = {q for x, y, q in pts if (struct.unpack_from('<I', d, q + 0x2C)[0] >> shift) & 0x3F != 63}
        for k, e in enumerate(c[key][:63]):
            if k < first[key]:
                continue
            if key == 'blocks' and k in PLACE:
                q = PLACE[k]
                taken.add(q)
                w = struct.unpack_from('<I', d, q + 0x2C)[0]
                struct.pack_into('<I', d, q + 0x2C, (w & ~(0x3F << shift)) | k << shift)
                continue
            order = sorted(pts, key=lambda t: (t[0] - e[1]) ** 2 + (t[1] - e[2]) ** 2)
            for x, y, q in order[:8]:
                if q not in taken:
                    taken.add(q)
                    w = struct.unpack_from('<I', d, q + 0x2C)[0]
                    struct.pack_into('<I', d, q + 0x2C, (w & ~(0x3F << shift)) | k << shift)
                    far += math.dist((x, y), (e[1], e[2])) > 40
                    break
    say(f'route points numbered: roadblocks {first["blocks"]}..{min(63, len(c["blocks"])) - 1}, speed traps {first["traps"]}..'
        f'{min(63, len(c["traps"])) - 1} on their nearest free racing points ({far} over 40 units away; the base\'s as its file has them)')
    return bytes(d)


def fit_blocks(routes_blob, signs_blob, cops_blob, total):
    """H115 (the lead: Be A Cop's roadblock never came on the leg): the donor's roadblocks that fit in the chunk (63 less
    the base's), chosen so the game finds one from as much of the lap as it can. tTrackGraph::FindRoadBlock (the roadblock
    called for a chased car, Hot Pursuit and Be A Cop alike) walks at most 5 graph edges ahead of the car (edges run
    between signposts) and takes a roadblock 600..half a lap ahead of it whose direction fits the race; on the leg's short
    edges an evenly spread 18 left routes 41 / 42 / 46 with none. Each candidate sits on its nearest free racing point (as
    number_points numbers it); for every racing point the forward search is run as the game does it, the reverse one on
    the same graph walked backwards (an estimate: the game reverses the routes); then the candidates are picked greedily
    by the points they add. Returns the new cops blob."""
    import stitch_routes
    routes = {}
    p = 0
    while p < len(routes_blob):
        r = stitch_routes.Route(routes_blob, p)
        if r.type == 0 and r.number < 49:
            routes[r.number] = (r, p)
        p += stitch_routes.HDR + len(r.pts) * stitch_routes.PT
    signs = [signs_blob[k * 12:(k + 1) * 12] for k in range(len(signs_blob) // 12)]
    c = read(struct.pack('<Ii', 0x80034500, len(cops_blob)) + cops_blob, lambda b: [(0x80034500, 8, len(cops_blob))])
    base_n = BASE_COUNTS['blocks']
    room = MAX - base_n
    cands = c['blocks'][base_n:]
    if len(cands) <= room:
        return cops_blob

    def dat(n, i):
        return struct.unpack_from('<f', routes[n][0].pts[i], 0x28)[0]
    # where each roadblock lies: the base's points from the file, the candidates' nearest free ones
    at = {}  # (route, point) -> roadblock key ('b', index) / ('c', candidate)
    for n, (r, _) in routes.items():
        for i, q in enumerate(r.pts):
            b = (struct.unpack_from('<I', q, 0x2C)[0] >> 8) & 0x3F
            if b != 63 and b < base_n:
                at[(n, i)] = ('b', b)
    pts = [(n, i) for n in routes for i in range(len(routes[n][0].pts))]
    # a candidate may go on the nearest free point of each route within 25 units (a wide road's two carriageways are two
    # routes, and the search follows only one of them: EA's files put some of theirs on the branch route too); each such
    # placement is an option ('c', k, j)
    direction = {('b', k): b[3] & 3 for k, b in enumerate(c['blocks'][:base_n])}
    where = {v: k for k, v in at.items()}
    opts = {}  # candidate -> its options
    for k, e in enumerate(cands):
        near = sorted(((routes[n][0].pos(i)[0] - e[1]) ** 2 + (routes[n][0].pos(i)[1] - e[2]) ** 2, n, i) for n, i in pts)
        seen = set()
        for d2, n, i in near:
            if d2 > 25.0 ** 2 and seen:
                break
            if n in seen or (n, i) in at:
                continue
            seen.add(n)
            key = ('c', k, len(opts.setdefault(k, [])))
            opts[k].append(key)
            where[key] = (n, i)
            direction[key] = e[3] & 3
            if len(seen) == 3:
                break
    by_place = {}
    for key, place in where.items():
        by_place.setdefault(place, []).append(key)
    # the graph (tTrackGraph::tTrackGraph / AddEdge)
    verts, vlist = {}, []
    for n in sorted(routes):
        r = routes[n][0]
        for i in range(len(r.pts)):
            if r.sign(i) == 255 or r.sign(i) >= len(signs):
                continue
            fl = struct.unpack_from('<I', signs[r.sign(i)], 0)[0]
            if ((fl >> 11) & 1) == 0 or (fl & 0x700) == 0x300:
                verts[(n, i)] = len(vlist)
                vlist.append((n, i, fl))
    edges, fwd, into = [], {}, {}

    def add_edge(v, branch):
        n, i, fl = vlist[v]
        rn, pt = (fl & 0xFF, fl >> 16) if branch else (n, i)
        e = {'route': rn, 'first': pt, 'last': pt, 'to': -1, 'from': v}
        if rn in routes:
            r = routes[rn][0]
            q = pt
            while q < len(r.pts):
                e['last'] = q
                if q != pt and r.sign(q) != 255 and (rn, q) in verts:
                    e['to'] = verts[(rn, q)]
                    break
                q += 1
        edges.append(e)
        into.setdefault(e['to'], []).append(len(edges) - 1)
        return len(edges) - 1
    for v, (n, i, fl) in enumerate(vlist):
        kind = fl & 0x700
        if kind != 0x300 or (fl >> 11) & 1:
            fwd[v] = [add_edge(v, True)] if kind in (0x200, 0x300) else [add_edge(v, False), add_edge(v, True)]
    on_edge = [[key for q in range(e['first'], e['last'] + 1) for key in by_place.get((e['route'], q), ())] for e in edges]

    def edge_of(n, i):
        return next((k for k, e in enumerate(edges) if e['route'] == n and e['first'] <= i <= e['last']), None)

    def fits(n, i, ahead):  # the roadblocks the search could take from (n, i): ahead = forward race, else reverse
        car, out, e = dat(n, i), set(), edge_of(n, i)
        for _ in range(5):
            if e is None:
                break
            for key in on_edge[e]:
                if direction[key] not in ((0, 1) if ahead else (0, 2)):
                    continue
                rn, ri = where[key]
                d = (dat(rn, ri) - car) % total if ahead else (car - dat(rn, ri)) % total
                if 600 <= d < total / 2:
                    out.add(key)
            if ahead:
                to = edges[e]['to']
                e = fwd.get(to, [None])[0] if to != -1 else None
            else:
                back = into.get(edges[e]['from'], [])
                same = [k for k in back if edges[k]['route'] == edges[e]['route']]
                e = (same or back or [None])[0]
        return out
    needs = []  # per point and direction: the candidates that would serve it (points the base serves left out)
    for n, i in pts:
        for ahead in (True, False):
            f = fits(n, i, ahead)
            if not any(k[0] == 'b' for k in f):
                needs.append(f)
    chosen, used, taken = {}, set(), set()  # candidate -> option; the options picked; points taken
    for _ in range(room):
        gain = {key: sum(1 for s in needs if key in s and not (s & used)) for k, ks in opts.items() if k not in chosen
                for key in ks if where[key] not in taken}
        best = max(gain, key=lambda key: gain[key]) if gain else None
        if best is None or gain[best] == 0:
            break
        chosen[best[1]] = best
        used.add(best)
        taken.add(where[best])
    if len(chosen) < room:  # (the rest spread along the lap, as before, on their nearest points)
        rest = sorted((k for k in opts if k not in chosen and where[opts[k][0]] not in taken), key=lambda k: dat(*where[opts[k][0]]))
        step = len(rest) / max(1, room - len(chosen))
        for j in range(room - len(chosen)):
            if int(j * step) < len(rest):
                k = rest[int(j * step)]
                chosen[k] = opts[k][0]
                taken.add(where[opts[k][0]])
    served = sum(1 for s in needs if s & used)
    say(f'blocks: {len(cands)} from the leg, room for {room}: {len(chosen)} chosen by where the game\'s search finds them '
        f'(points / directions the base leaves without a roadblock: {len(needs)}, served now: {served})')
    keep = [k for k in range(len(cands)) if k in chosen]
    c['blocks'] = c['blocks'][:base_n] + [cands[k] for k in keep]
    PLACE.clear()  # (number_points puts these on the points chosen here)
    for j, k in enumerate(keep):
        n, i = where[chosen[k]]
        PLACE[base_n + j] = routes[n][1] + stitch_routes.HDR + i * stitch_routes.PT
    return blob(c)

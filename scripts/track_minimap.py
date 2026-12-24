#!/usr/bin/env python3
"""H111 (the lead 2026-11-22: "the minimap ... compare the look of the lines with the same parts of the other maps"): a
stitched track's in-race map, TRACK<n>_MAP, made from the game's own maps of the routes it is stitched from.

The game's map (TrackMap.c): the texture TRACK<n>_MAP (bStringHash; no texture = no map at all) laid on the world by the
track's TrackInfo row: +0x5C TrackMapCalibrationUpperLeft (x, y), +0x64 ...MapWidthMetres, +0x68 ...Rotation (0 on the
Desert routes): pixel = ((x - left) / width, (top - y) / width) * 256 (checked on routes 21 and 23 against their paths).
Every route's map is drawn the same way at any scale: 256x256 PSMT4 with one 16-colour palette, a white core ~3 px wide,
a hard black edge, a soft shadow.

1. The lap's centre line: the stitched route's path, each point pulled onto the bright core of the map of the route it
   runs on (the base's map on the base's part, the donor's on the donor's leg) - the maps follow the road more closely
   than the path's coarse points.
2. The frame: the lap's box with the base map's margin, square, rotation 0.
3. The look: on the base's own map, each pixel's palette index against its distance to the base's own centre line
   (found as in 1): the most common index per 1/4 pixel of distance. The new map takes, at each pixel, the index of its
   distance to the lap's line - the same line, pixel for pixel, as the game's maps.
4. TEX<n>TRACK.BIN: the base's TEX<base>TRACK.BIN with its map texture renamed TRACK<n>_MAP (name and hash) and these
   pixels (encoded back through the GS's PSMCT32 upload layout as the game stores them); the palette the base's own.

stitch_track.py calls build() and writes the numbers into the route's own TrackInfo (0x34200: the game's map reads that
row); native/new_tracks.cpp puts the same into the track table's row. Alone, for a preview of an already built track:
    track_minimap.py scripts/tracks/canyon_circuit.json --preview map.png
"""
import argparse
import json
import math
import os
import struct
import sys
from collections import Counter

sys.path.insert(0, os.path.dirname(__file__))
import nfs_textures as nt  # noqa: E402
import stitch_track as st  # noqa: E402
import track_maps as tm  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SIZE = 256


def say(*a):
    print('[minimap]', *a, flush=True)


def name_hash(text):
    h = 0xFFFFFFFF
    for ch in text.encode():
        h = (h * 33 + ch) & 0xFFFFFFFF
    return h


def calibration(route):
    d = open(os.path.join(tm.DISC, 'GLOBAL', 'GLOBALB.BUN'), 'rb').read()
    for cid, o, size in tm.chunks(d):
        if cid == 0x34201:
            r = d[o + (route - 1) * tm.ROW:o + route * tm.ROW]
            left, top, width = struct.unpack_from('<fff', r, 0x5C)
            rot, start_angle, finish_angle = struct.unpack_from('<HHH', r, 0x68)
            return dict(left=left, top=top, width=width, rotation=rot, start_angle=start_angle, finish_angle=finish_angle)
    sys.exit('no TrackInfo table')


class MapTex:
    """A route's TRACK<n>_MAP: its palette indices (row-major), palette, and where it sits in its TEX file."""

    def __init__(self, route):
        self.path = os.path.join(tm.DISC, 'TRACKS', f'TEX{route}TRACK.BIN')
        self.data = bytearray(open(self.path, 'rb').read())
        want = name_hash(f'TRACK{route}_MAP')
        for _depth, off, cid, size in nt.walk(bytes(self.data)):
            if cid != 0xB0300001:
                continue
            kids = [(o, c, s) for depth, o, c, s in nt.walk(bytes(self.data), off + 8, off + 8 + size, 1) if depth == 1]
            table, pix = kids[1], kids[2]
            start = (pix[0] + 8 + 127) & ~127
            for i in range(table[2] // 0xA4):
                e = table[0] + 8 + i * 0xA4
                t = nt.Texture(bytes(self.data), e, bytes(self.data[start:pix[0] + 8 + pix[2]]))
                if t.hash == want:
                    self.entry, self.t, self.pix_start = e, t, start
        assert self.t.psm == nt.PSMT4 and self.t.w == SIZE and self.t.h == SIZE and self.t.swizzled, 'not the map layout'
        img = self.t.pixels[self.t.img_at:self.t.img_at + self.t.img_size]
        self.idx = nt.unswizzle(img, SIZE, SIZE, nt.PSMT4, max(self.t.tbw, 2))
        self.pal = nt.palette(self.t.pixels[self.t.pal_at:self.t.pal_at + self.t.pal_size], 16, True)
        self.cal = calibration(route)

    def bright(self):
        """the white core's pixels (grey >= 189)"""
        return {(i % SIZE, i // SIZE) for i, v in enumerate(self.idx) if self.pal[v][0] >= 189 and self.pal[v][3] > 200}

    def to_px(self, p):
        c = self.cal
        return ((p[0] - c['left']) / c['width'] * SIZE, (c['top'] - p[1]) / c['width'] * SIZE)

    def to_world(self, q):
        c = self.cal
        return (c['left'] + q[0] / SIZE * c['width'], c['top'] - q[1] / SIZE * c['width'])


def densify(pts, step, closed):
    out = []
    seq = pts + [pts[0]] if closed else pts
    for a, b in zip(seq, seq[1:]):
        n = max(1, int(math.dist(a, b) / step))
        out += [(a[0] + (b[0] - a[0]) * k / n, a[1] + (b[1] - a[1]) * k / n) for k in range(n)]
    if not closed:
        out.append(pts[-1])
    return out


def snap(points, owner, maps, closed):
    """each world point pulled onto the bright core of its map: nearest core pixel within 8 px, then the core's middle
    (the mean of core pixels within 2.5 px), then smoothed with its neighbours; 6 rounds"""
    cores = {k: m.bright() for k, m in maps.items()}
    pts = list(points)
    for _round in range(6):
        moved = []
        for p, k in zip(pts, owner):
            m, core = maps[k], cores[k]
            q = m.to_px(p)
            cx, cy = int(q[0]), int(q[1])
            near = [(x + 0.5, y + 0.5) for x in range(cx - 8, cx + 9) for y in range(cy - 8, cy + 9) if (x, y) in core]
            if not near:
                moved.append(p)
                continue
            n = min(near, key=lambda c: math.dist(c, q))
            mid = [c for c in near if math.dist(c, n) <= 2.5]
            moved.append(m.to_world((sum(c[0] for c in mid) / len(mid), sum(c[1] for c in mid) / len(mid))))
        n = len(moved)
        pts = []
        for i in range(n):
            if not closed and (i == 0 or i == n - 1):
                pts.append(moved[i])
                continue
            a, b, c = moved[(i - 1) % n], moved[i], moved[(i + 1) % n]
            pts.append(((a[0] + 2 * b[0] + c[0]) / 4, (a[1] + 2 * b[1] + c[1]) / 4))
    return pts


def distance_field(line_px, closed, reach=9.0):
    """per pixel: the distance (pixels) from its centre to the polyline, up to reach"""
    D = [reach] * (SIZE * SIZE)
    seq = line_px + [line_px[0]] if closed else line_px
    for a, b in zip(seq, seq[1:]):
        x0, x1 = int(min(a[0], b[0]) - reach), int(max(a[0], b[0]) + reach) + 1
        y0, y1 = int(min(a[1], b[1]) - reach), int(max(a[1], b[1]) + reach) + 1
        dx, dy = b[0] - a[0], b[1] - a[1]
        L2 = dx * dx + dy * dy or 1e-9
        for y in range(max(0, y0), min(SIZE, y1)):
            for x in range(max(0, x0), min(SIZE, x1)):
                px, py = x + 0.5, y + 0.5
                t = max(0.0, min(1.0, ((px - a[0]) * dx + (py - a[1]) * dy) / L2))
                d = math.hypot(px - a[0] - t * dx, py - a[1] - t * dy)
                if d < D[y * SIZE + x]:
                    D[y * SIZE + x] = d
    return D


def profile(m, line_px, closed):
    """the base map's palette index by distance to its own centre line (1/4 pixel bins); the ends of a point-to-point
    line left out (their caps are not the line's side)"""
    D = distance_field(line_px, closed)
    ends = [line_px[0], line_px[-1]] if not closed else []
    bins = {}
    for i, d in enumerate(D):
        x, y = i % SIZE + 0.5, i // SIZE + 0.5
        if any(math.dist((x, y), e) < 10 for e in ends):
            continue
        bins.setdefault(int(d * 4), Counter())[m.idx[i]] += 1
    table = {}
    for b, c in sorted(bins.items()):
        table[b] = c.most_common(1)[0][0]
    return table, D


def encode_psmt4(idx, img_size, tbw):
    """palette indices -> the bytes as the game stores a swizzled PSMT4 image (the inverse of nfs_textures.unswizzle)"""
    w32, h32 = SIZE // 2, SIZE // 4
    bw32 = max(1, tbw // 2)
    mem = bytearray(max(nt.page_address(bw32, w32 - 1, h32 - 1, 64, 32) + 8192, 8192))
    for y in range(SIZE):
        for x in range(SIZE):
            n = nt.page_address(tbw, x, y, 128, 128) * 2 + nt.OFF4[y & 127][x & 127]
            v = idx[y * SIZE + x] & 15
            mem[n // 2] = (mem[n // 2] & 0x0F) | (v << 4) if n & 1 else (mem[n // 2] & 0xF0) | v
    out = bytearray(img_size)
    for y in range(h32):
        for x in range(w32):
            i = y * w32 + x
            if i * 4 + 4 > img_size:
                break
            a = nt.page_address(bw32, x, y, 64, 32) + nt.OFF32[y & 31][x & 63]
            out[i * 4:i * 4 + 4] = mem[a:a + 4]
    return bytes(out)


def build(R, lap, out_dir, preview=None, start=None):
    """the map for recipe R's lap (world points, a loop, no closing point); returns its calibration"""
    base, donor, num = R['base'], R['donor'], R['number']
    maps = {base: MapTex(base), donor: MapTex(donor)}
    bm = maps[base]

    # 1. the lines: the base's own (for the look) and the lap's
    _, base_pts = st.route_points(tm.unpacked(base))
    _, donor_pts = st.route_points(tm.unpacked(donor))
    base_line = snap(densify(base_pts, 6.0, False), [base] * 10**6, maps, False)
    dense = densify(lap, 6.0, True)
    owner = [base if st.poly_dist(p[0], p[1], base_pts)[0] <= st.poly_dist(p[0], p[1], donor_pts)[0] else donor for p in dense]
    if R.get('map_snap', True):
        lap_line = snap(dense, owner, maps, True)
    else:  # (the lead 2026-12-10, Parkland Curve "what the hell is even that minimap": its AI line is the base's own routes
        # stitched - drawn as it is; snapping pulled the stitches onto other maps' roads)
        lap_line, owner = list(dense), [base] * len(dense)
    off = [math.dist(p, q) for p, q in zip(dense, lap_line)]
    say(f'lap line: {len(lap_line)} points, moved onto the maps\' lines by {sum(off) / len(off):.1f} m on average '
        f'(at most {max(off):.1f}); {owner.count(donor)} on route {donor}\'s map')

    # 2. the frame: the lap's box, the base map's margin (its own line's box in its pixels), square
    bpx = [bm.to_px(p) for p in base_line]
    margin = min(min(q[0] for q in bpx), min(q[1] for q in bpx), SIZE - max(q[0] for q in bpx), SIZE - max(q[1] for q in bpx))
    margin = max(margin, 10.0)
    xs, ys = [p[0] for p in lap_line], [p[1] for p in lap_line]
    span = max(max(xs) - min(xs), max(ys) - min(ys))
    width = span * SIZE / (SIZE - 2 * margin)
    cx, cy = (min(xs) + max(xs)) / 2, (min(ys) + max(ys)) / 2
    cal = dict(left=cx - width / 2, top=cy + width / 2, width=width, rotation=0,
               start_angle=bm.cal['start_angle'], finish_angle=bm.cal['finish_angle'])
    say(f'frame: upper left ({cal["left"]:.1f}, {cal["top"]:.1f}), {width:.1f} m wide ({width / SIZE:.1f} m a pixel; '
        f'route {base}\'s {bm.cal["width"] / SIZE:.1f}, route {donor}\'s {maps[donor].cal["width"] / SIZE:.1f}), margin {margin:.1f} px')

    # 3. the look
    table, base_D = profile(bm, bpx, False)
    far = table[max(table)]
    to_px = lambda p: ((p[0] - cal['left']) / width * SIZE, (cal['top'] - p[1]) / width * SIZE)
    D = distance_field([to_px(p) for p in lap_line], True)
    idx = bytearray(table.get(int(d * 4), far) for d in D)
    redraw = bytearray(table.get(int(d * 4), far) if d < 9 else bm.idx[i] for i, d in enumerate(base_D))
    same = sum(1 for i, d in enumerate(base_D) if d < 6 and redraw[i] == bm.idx[i]) / max(1, sum(1 for d in base_D if d < 6))
    say(f'the look: {len(table)} distance steps from route {base}\'s map; redrawn on its own line, '
        f'{same * 100:.0f}% of its line\'s pixels the same index')

    if R.get('map_sheath'):
        mended, steps = mend_line(bm, idx, far)
        say(f'the line made whole (map_sheath): {mended} pixels raised to the stock cross-section ({steps} distance steps '
            f'from route {base}\'s map), none lowered')
    if start and R.get('map_sheath'):
        deg, d0 = mark_angle(idx, bm.pal, to_px(start))
        cal['start_angle'] = cal['finish_angle'] = int(round(deg / 360.0 * 65536.0)) & 0xFFFF
        say(f'the start line\'s mark: the map line runs at {deg:.1f} degrees at the start ({d0:.1f} pixels from the line) '
            f'-> TrackInfo +0x6A / +0x6C {cal["start_angle"]} (the base\'s {bm.cal["start_angle"]})')
    # 4. the texture pack
    t = bm.t
    data = bytearray(bm.data)
    img = encode_psmt4(idx, t.img_size, max(t.tbw, 2))
    data[bm.pix_start + t.img_at:bm.pix_start + t.img_at + t.img_size] = img
    name = f'TRACK{num}_MAP'.encode()
    data[bm.entry + 8:bm.entry + 0x20] = name + b'\0' * (0x18 - len(name))
    struct.pack_into('<I', data, bm.entry + 0x20, name_hash(f'TRACK{num}_MAP'))
    out = os.path.join(out_dir, f'TEX{num}TRACK.BIN')
    open(out, 'wb').write(data)
    back = None
    for _pack, texs in nt.packs(bytes(data)):
        for tx in texs:
            if tx.hash == name_hash(f'TRACK{num}_MAP'):
                back = nt.unswizzle(tx.pixels[tx.img_at:tx.img_at + tx.img_size], SIZE, SIZE, nt.PSMT4, max(tx.tbw, 2))
    if back != idx and back != bytes(idx):
        sys.exit('the texture does not decode back to the map: stop')
    json.dump(cal, open(os.path.join(out_dir, f'TRACK{num}_MAP.json'), 'w'), indent=1)
    say(f'wrote {out} (TRACK{num}_MAP, decodes back the same) and TRACK{num}_MAP.json')
    say(f'TrackInfo: +0x5C {cal["left"]:.2f}f, {cal["top"]:.2f}f  +0x64 {width:.2f}f  +0x68 rotation 0')

    if preview:
        from PIL import Image
        def png(ix, pal):
            im = Image.new('RGBA', (SIZE, SIZE), (40, 40, 44, 255))
            im.alpha_composite(Image.frombytes('RGBA', (SIZE, SIZE), b''.join(pal[v] for v in ix)))
            return im.convert('RGB').resize((SIZE * 2, SIZE * 2), Image.NEAREST)
        sheet = Image.new('RGB', (SIZE * 6 + 16, SIZE * 2), (0, 0, 0))
        for k, ix in enumerate((bm.idx, redraw, idx)):
            sheet.paste(png(ix, bm.pal), (k * (SIZE * 2 + 8), 0))
        sheet.save(preview)
        say(f'preview: {preview}')
    return cal


def build_loop(R, lap, out_dir, preview=None):
    """(the lead 2026-12-11, Palm City Street: "leave the rest of the map as is, just remove their AI lines, traffic lines
    etc, make a new minimap") a map of the lap alone, framed on it: the lap (world points, a loop) drawn in the base map's
    own look (palette index by distance to the line: the base's profile), each point pulled onto the base map's white core
    where that core runs within 2 px of it (the base's own race path), the rest as it is (new road), lightly smoothed;
    the frame the lap's box with the base map's margin, square, rotation 0. Returns the calibration."""
    base, num = R['base'], R['number']
    bm = MapTex(base)
    _, base_pts = st.route_points(tm.unpacked(base))
    base_line = snap(densify(base_pts, 6.0, False), [base] * 10**6, {base: bm}, False)
    bpx = [bm.to_px(p) for p in base_line]
    table, _ = profile(bm, bpx, False)
    far = table[max(table)]
    core = bm.bright()
    pts = densify(lap, 6.0, True)
    moved = []
    for p in pts:
        q = bm.to_px(p)
        near = [(x + 0.5, y + 0.5) for x in range(int(q[0]) - 2, int(q[0]) + 3) for y in range(int(q[1]) - 2, int(q[1]) + 3) if (x, y) in core]
        if near:
            c = min(near, key=lambda c: math.dist(c, q))
            mid = [n for n in near if math.dist(n, c) <= 2.5]
            moved.append(bm.to_world((sum(n[0] for n in mid) / len(mid), sum(n[1] for n in mid) / len(mid))))
        else:
            moved.append(p)
    n = len(moved)
    for _round in range(3):
        moved = [((moved[k - 1][0] + 2 * moved[k][0] + moved[(k + 1) % n][0]) / 4, (moved[k - 1][1] + 2 * moved[k][1] + moved[(k + 1) % n][1]) / 4) for k in range(n)]
    margin = max(10.0, min(min(q[0] for q in bpx), min(q[1] for q in bpx), SIZE - max(q[0] for q in bpx), SIZE - max(q[1] for q in bpx)))
    xs, ys = [p[0] for p in moved], [p[1] for p in moved]
    span = max(max(xs) - min(xs), max(ys) - min(ys))
    width = span * SIZE / (SIZE - 2 * margin)
    cx, cy = (min(xs) + max(xs)) / 2, (min(ys) + max(ys)) / 2
    cal = dict(left=cx - width / 2, top=cy + width / 2, width=width, rotation=0,
               start_angle=bm.cal['start_angle'], finish_angle=bm.cal['finish_angle'])
    to_px = lambda p: ((p[0] - cal['left']) / width * SIZE, (cal['top'] - p[1]) / width * SIZE)
    D = distance_field([to_px(p) for p in moved], True)
    idx = bytearray(table.get(int(d * 4), far) for d in D)
    say(f'the lap\'s own map in route {base}\'s look: frame ({cal["left"]:.1f}, {cal["top"]:.1f}), {width:.1f} wide '
        f'({width / SIZE:.1f} m a pixel; route {base}\'s {bm.cal["width"] / SIZE:.1f})')
    t = bm.t
    data = bytearray(bm.data)
    data[bm.pix_start + t.img_at:bm.pix_start + t.img_at + t.img_size] = encode_psmt4(idx, t.img_size, max(t.tbw, 2))
    name = f'TRACK{num}_MAP'.encode()
    data[bm.entry + 8:bm.entry + 0x20] = name + b'\0' * (0x18 - len(name))
    struct.pack_into('<I', data, bm.entry + 0x20, name_hash(f'TRACK{num}_MAP'))
    out = os.path.join(out_dir, f'TEX{num}TRACK.BIN')
    open(out, 'wb').write(data)
    json.dump(cal, open(os.path.join(out_dir, f'TRACK{num}_MAP.json'), 'w'), indent=1)
    say(f'wrote {out} (TRACK{num}_MAP) and TRACK{num}_MAP.json')
    say(f'TrackInfo: +0x5C {cal["left"]:.2f}f, {cal["top"]:.2f}f  +0x64 {width:.2f}f  +0x68 rotation 0')
    if preview:
        from PIL import Image
        def png(ix, pal):
            im = Image.new('RGBA', (SIZE, SIZE), (40, 40, 44, 255))
            im.alpha_composite(Image.frombytes('RGBA', (SIZE, SIZE), b''.join(pal[v] for v in ix)))
            return im.convert('RGB').resize((SIZE * 2, SIZE * 2), Image.NEAREST)
        sheet = Image.new('RGB', (SIZE * 4 + 8, SIZE * 2), (0, 0, 0))
        for k, ix in enumerate((bm.idx, idx)):
            sheet.paste(png(ix, bm.pal), (k * (SIZE * 2 + 8), 0))
        sheet.save(preview)
        say(f'preview: {preview}')
    return cal


def build_crop(R, lap, out_dir, preview=None, near=40.0, guide=(), mini=None):
    """(the lead 2026-12-11, Palm City Street: "the entire top left of the old map stays, the one with the multiple
    pathways") the base map's own lines in and round the lap (inside its loop, or within `near` units of it), framed on
    the lap and redrawn at that scale in the base map's look: the base's white core thinned to a 1-pixel skeleton, its
    neighbouring pixels joined as segments, each pixel of the new map indexed by its distance to them (the base's
    profile); the lap drawn too where the base map has no line (its new road). Returns the calibration."""
    base, num = R['base'], R['number']
    bm = MapTex(base)
    _, base_pts = st.route_points(tm.unpacked(base))
    base_line = snap(densify(base_pts, 6.0, False), [base] * 10**6, {base: bm}, False)
    bpx = [bm.to_px(p) for p in base_line]
    table, _ = profile(bm, bpx, False)
    far = table[max(table)]
    core = set(bm.bright())
    # (the lead 2026-12-11: "remake the minimap using the trackselect 3d map because that one has all the roads including
    # the complex city routes near the stadium") `mini`: the track select's 3D map's road triangles in world units
    # (track_mini3d.roads) - the lines come from them (drawn into a grid of MINI_RES units a cell, thinned the same way)
    # in place of the base map's own, with no collision asked of a road; the lap itself is drawn from its own line (the
    # model sits up to ~10 units off the world), the model's roads only away from it
    MINI_RES = 2.5
    if mini:
        near = max(near, 160.0)  # (the city's side roads lie up to ~100 units outside the lap; the roads that only lead
        # away are taken out below)
    fine = 1.0
    mini_origin = None
    if mini:
        lx, ly = [q[0] for q in lap], [q[1] for q in lap]
        box = (min(lx) - near - 60, min(ly) - near - 60, max(lx) + near + 60, max(ly) + near + 60)
        mini_origin = (box[0], box[1])
        fine = bm.cal['width'] / SIZE / MINI_RES  # (how many grid cells a base map pixel is across: the pixel counts below)
        core_m = set()
        for t3 in mini:
            if max(q[0] for q in t3) < box[0] or min(q[0] for q in t3) > box[2] or max(q[1] for q in t3) < box[1] or min(q[1] for q in t3) > box[3]:
                continue
            (ax, ay), (bx_, by_), (cx_, cy_) = [((q[0] - box[0]) / MINI_RES, (q[1] - box[1]) / MINI_RES) for q in t3]
            den = (by_ - cy_) * (ax - cx_) + (cx_ - bx_) * (ay - cy_)
            if abs(den) < 1e-9:
                continue
            for yy in range(int(min(ay, by_, cy_)), int(max(ay, by_, cy_)) + 1):
                for xx in range(int(min(ax, bx_, cx_)), int(max(ax, bx_, cx_)) + 1):
                    px_, py_ = xx + 0.5, yy + 0.5
                    l1 = ((by_ - cy_) * (px_ - cx_) + (cx_ - bx_) * (py_ - cy_)) / den
                    l2 = ((cy_ - ay) * (px_ - cx_) + (ax - cx_) * (py_ - cy_)) / den
                    if l1 >= -0.02 and l2 >= -0.02 and l1 + l2 <= 1.02:
                        core_m.add((xx, yy))
    # Zhang-Suen thinning
    img = set(core_m) if mini else set(core)
    def nb(x, y):
        return [(x, y - 1) in img, (x + 1, y - 1) in img, (x + 1, y) in img, (x + 1, y + 1) in img, (x, y + 1) in img,
                (x - 1, y + 1) in img, (x - 1, y) in img, (x - 1, y - 1) in img]
    changed = True
    while changed:
        changed = False
        for step in (0, 1):
            gone = []
            for (x, y) in img:
                P = nb(x, y)
                b = sum(P)
                if not 2 <= b <= 6:
                    continue
                a = sum(1 for k in range(8) if not P[k] and P[(k + 1) % 8])
                if a != 1:
                    continue
                if step == 0 and (P[0] and P[2] and P[4] or P[2] and P[4] and P[6]):
                    continue
                if step == 1 and (P[0] and P[2] and P[6] or P[0] and P[4] and P[6]):
                    continue
                gone.append((x, y))
            if gone:
                img.difference_update(gone)
                changed = True
    lapd = densify(lap, 4.0, True)
    lgrid = {}
    for q in lapd:
        lgrid.setdefault((int(q[0] // 32), int(q[1] // 32)), []).append(q)
    def inside(x, y):
        c, n = False, len(lap)
        for k in range(n):
            (x0, y0), (x1, y1) = lap[k], lap[(k + 1) % n]
            if (y0 > y) != (y1 > y) and x < x0 + (y - y0) * (x1 - x0) / (y1 - y0):
                c = not c
        return c
    # (the lead: "use the road that still has collision in the top left part as your clue") a map line is kept only over
    # the base's own road ground (its race's roads: collision there) - and in or round the lap
    bpolys_ = st.read_tree(tm.unpacked(base))[0]
    bgr_ = st.Grid(bpolys_)
    def collided(w):
        for i in (-1, 0, 1):
            for j in (-1, 0, 1):
                for pi_ in bgr_.cells.get((math.floor((w[0] - st.ORIGIN) / st.CELL) + i, math.floor((w[1] - st.ORIGIN) / st.CELL) + j), []):
                    pp = bgr_.polys[pi_]
                    if not st.is_wall(pp) and pp[2] in (1, 3, 12, 18, 19, 21, 27, 30, 31):
                        v = st.poly_verts(pp)
                        if any(math.dist(w, q[:2]) < 12 for q in v) or st.ground_z(pp, w[0], w[1]) is not None:
                            return True
        return False
    def keep(w):
        if not mini and not collided(w):
            return False
        if inside(*w):
            return True
        nc = max(2, int(near // 32) + 1)  # (2 cells: the reach for `near` up to 64, as built so far)
        return any(math.dist(w, q) <= near for i in range(-nc, nc + 1) for j in range(-nc, nc + 1) for q in lgrid.get((int(w[0] // 32) + i, int(w[1] // 32) + j), ()))
    # where his LINE guide sets the road: the old road beside it cleared, the lap drawn in full
    gpts = [g[:2] for g in guide]
    def by_guide(w, r=40.0):
        return any(math.dist(w, g) <= r for g in gpts)
    def on_lap(w, r=6.0):
        return any(math.dist(w, q) <= r for i in (-2, -1, 0, 1, 2) for j in (-2, -1, 0, 1, 2) for q in lgrid.get((int(w[0] // 32) + i, int(w[1] // 32) + j), ()))
    if mini:
        skel = {p: (mini_origin[0] + (p[0] + 0.5) * MINI_RES, mini_origin[1] + (p[1] + 0.5) * MINI_RES) for p in img}
        skel = {p: w for p, w in skel.items() if keep(w) and not on_lap(w, 14.0)}
    else:
        skel = {p: bm.to_world((p[0] + 0.5, p[1] + 0.5)) for p in img}
        skel = {p: w for p, w in skel.items() if keep(w) and not (by_guide(w) and not on_lap(w))}
    # pieces on their own under 20 pixels dropped (a fragment of a cut road, a little ring)
    left, comp_of = set(skel), {}
    while left:
        seed = left.pop()
        comp, todo = {seed}, [seed]
        while todo:
            c = todo.pop()
            for o in ((c[0] + dx, c[1] + dy) for dx in (-1, 0, 1) for dy in (-1, 0, 1) if dx or dy):
                if o in left:
                    left.discard(o)
                    comp.add(o)
                    todo.append(o)
        if len(comp) < 20 * fine:
            for c in comp:
                skel.pop(c, None)
    # the skeleton as paths (between junctions / ends), spurs under 6 pixels dropped, each path smoothed
    adj = {p: [o for o in ((p[0] + dx, p[1] + dy) for dx in (-1, 0, 1) for dy in (-1, 0, 1) if dx or dy) if o in skel] for p in skel}
    nodes = {p for p, a in adj.items() if len(a) != 2}
    seen_e, paths = set(), []
    for n0 in list(nodes) + [p for p in skel if p not in nodes]:
        for nx in adj[n0]:
            if (n0, nx) in seen_e:
                continue
            path, prev, cur = [n0], n0, nx
            seen_e.add((n0, nx)); seen_e.add((nx, n0))
            while True:
                path.append(cur)
                if cur in nodes or cur == n0:
                    break
                nxt = [o for o in adj[cur] if o != prev and (cur, o) not in seen_e]
                if not nxt:
                    break
                prev, cur = cur, nxt[0]
                seen_e.add((prev, cur)); seen_e.add((cur, prev))
            paths.append(path)
    if mini:
        # a road that only leads away (the rest of the base's route, cut off at `near`): a path with an end that neither
        # meets the lap nor another road still there is taken out, until none is left
        # (meets the lap: within 45 units - a road that merges alongside it ends 27-37 off, the model being ~10 off the
        # world and the lap's own 14 units cleared; the roads leading away end 130+ off)
        # (ends compared as junctions: the pixels of one junction - neighbours of each other, joined by 2-pixel paths
        # that would count as roads meeting - are one end)
        junc, left_n = {}, set(nodes)
        while left_n:
            seed = left_n.pop()
            todo = [seed]
            junc[seed] = seed
            while todo:
                c = todo.pop()
                for o in adj[c]:
                    if o in left_n:
                        left_n.discard(o)
                        junc[o] = seed
                        todo.append(o)
        end = lambda e: junc.get(e, e)
        inner = [pa for pa in paths if len(pa) >= 2 and len(pa) < 5 and end(pa[0]) == end(pa[-1])]  # (inside one junction)
        paths = [pa for pa in paths if len(pa) >= 2 and not (len(pa) < 5 and end(pa[0]) == end(pa[-1]))]
        while True:
            deg = {}
            for pa in paths:
                for e in (pa[0], pa[-1]):
                    deg[end(e)] = deg.get(end(e), 0) + 1
            loose = [pa for pa in paths if any(deg[end(e)] < 2 and not on_lap(skel[e], 45.0) for e in (pa[0], pa[-1]))]
            if not loose:
                break
            if os.environ.get('MINIMAP_DEBUG'):
                for pa in loose:
                    print('  loose', len(pa), [(round(skel[e][0]), round(skel[e][1]), deg[end(e)], round(min(math.dist(skel[e], q) for q in lapd), 1)) for e in (pa[0], pa[-1])])
            ids = {id(pa) for pa in loose}
            paths = [pa for pa in paths if id(pa) not in ids]
        used = {end(e) for pa in paths for e in (pa[0], pa[-1])}
        paths += [pa for pa in inner if end(pa[0]) in used]
    segs = []
    for path in paths:
        if len(path) < 6 * fine and (len(adj[path[0]]) == 1 or len(adj[path[-1]]) == 1) and not mini:
            continue  # (a spur)
        if mini and len(path) < 4 and (len(adj[path[0]]) == 1 or len(adj[path[-1]]) == 1):
            continue  # (a thinning whisker; a road's end where the lap's own line takes over is kept)
        if len(path) < 14 * fine and len(adj[path[0]]) <= 1 and len(adj[path[-1]]) <= 1 and not mini:
            continue  # (a short piece on its own: a fragment of a cut road)
        ws = [skel[p] for p in path]
        for _r in range(12 if mini else 4):
            ws = [ws[0]] + [((ws[k - 1][0] + 2 * ws[k][0] + ws[k + 1][0]) / 4, (ws[k - 1][1] + 2 * ws[k][1] + ws[k + 1][1]) / 4) for k in range(1, len(ws) - 1)] + [ws[-1]] if len(ws) > 2 else ws
        segs += list(zip(ws, ws[1:]))
    # the lap where the base map has no line under it (its new road), and all along his guide: drawn too
    def unmapped(p):
        q = bm.to_px(p)
        return not any((int(q[0]) + i, int(q[1]) + j) in core for i in range(-2, 3) for j in range(-2, 3))
    own = [bool(mini) or unmapped(p) or by_guide(p, 20.0) for p in lapd]
    for k in range(len(lapd)):
        if own[k] or own[(k + 1) % len(lapd)]:
            segs.append((lapd[k], lapd[(k + 1) % len(lapd)]))
    margin = max(10.0, min(min(q[0] for q in bpx), min(q[1] for q in bpx), SIZE - max(q[0] for q in bpx), SIZE - max(q[1] for q in bpx)))
    allw = [w for sg in segs for w in sg] + list(lap)
    xs, ys = [p[0] for p in allw], [p[1] for p in allw]
    span = max(max(xs) - min(xs), max(ys) - min(ys))
    width = span * SIZE / (SIZE - 2 * margin)
    cx, cy = (min(xs) + max(xs)) / 2, (min(ys) + max(ys)) / 2
    cal = dict(left=cx - width / 2, top=cy + width / 2, width=width, rotation=0,
               start_angle=bm.cal['start_angle'], finish_angle=bm.cal['finish_angle'])
    to_px = lambda p: ((p[0] - cal['left']) / width * SIZE, (cal['top'] - p[1]) / width * SIZE)
    D = [9.0] * (SIZE * SIZE)
    for a_, b_ in segs:
        for i, d in enumerate(distance_field([to_px(a_), to_px(b_)], False, 9.0)) if False else []:
            pass
    # (the segments' distance field: per segment, its box only)
    reach = 9.0
    for a_, b_ in segs:
        a, b = to_px(a_), to_px(b_)
        x0, x1 = int(min(a[0], b[0]) - reach), int(max(a[0], b[0]) + reach) + 1
        y0, y1 = int(min(a[1], b[1]) - reach), int(max(a[1], b[1]) + reach) + 1
        dx, dy = b[0] - a[0], b[1] - a[1]
        L2 = dx * dx + dy * dy or 1e-9
        for yy in range(max(0, y0), min(SIZE, y1)):
            for xx in range(max(0, x0), min(SIZE, x1)):
                px, py = xx + 0.5, yy + 0.5
                t = max(0.0, min(1.0, ((px - a[0]) * dx + (py - a[1]) * dy) / L2))
                d = math.hypot(px - a[0] - t * dx, py - a[1] - t * dy)
                if d < D[yy * SIZE + xx]:
                    D[yy * SIZE + xx] = d
    idx = bytearray(table.get(int(d * 4), far) for d in D)
    say(f'the base map round the lap (inside it or within {near:.0f} units): {len(skel)} line pixels of route {base}\'s map '
        f'redrawn, {sum(own)} lap points of new road; frame ({cal["left"]:.1f}, {cal["top"]:.1f}), {width:.1f} wide '
        f'({width / SIZE:.1f} m a pixel; route {base}\'s {bm.cal["width"] / SIZE:.1f})')
    t = bm.t
    data = bytearray(bm.data)
    data[bm.pix_start + t.img_at:bm.pix_start + t.img_at + t.img_size] = encode_psmt4(idx, t.img_size, max(t.tbw, 2))
    name = f'TRACK{num}_MAP'.encode()
    data[bm.entry + 8:bm.entry + 0x20] = name + b'\0' * (0x18 - len(name))
    struct.pack_into('<I', data, bm.entry + 0x20, name_hash(f'TRACK{num}_MAP'))
    out = os.path.join(out_dir, f'TEX{num}TRACK.BIN')
    open(out, 'wb').write(data)
    json.dump(cal, open(os.path.join(out_dir, f'TRACK{num}_MAP.json'), 'w'), indent=1)
    say(f'wrote {out} (TRACK{num}_MAP) and TRACK{num}_MAP.json')
    say(f'TrackInfo: +0x5C {cal["left"]:.2f}f, {cal["top"]:.2f}f  +0x64 {width:.2f}f  +0x68 rotation 0')
    if preview:
        from PIL import Image
        def png(ix, pal):
            im = Image.new('RGBA', (SIZE, SIZE), (40, 40, 44, 255))
            im.alpha_composite(Image.frombytes('RGBA', (SIZE, SIZE), b''.join(pal[v] for v in ix)))
            return im.convert('RGB').resize((SIZE * 2, SIZE * 2), Image.NEAREST)
        sheet = Image.new('RGB', (SIZE * 4 + 8, SIZE * 2), (0, 0, 0))
        for k, ix in enumerate((bm.idx, idx)):
            sheet.paste(png(ix, bm.pal), (k * (SIZE * 2 + 8), 0))
        sheet.save(preview)
        say(f'preview: {preview}')
    return cal


def thin(img):  # (Zhang-Suen thinning, as build_crop's: the lines' 1-pixel skeleton)
    img = set(img)
    def nb(x, y):
        return [(x, y - 1) in img, (x + 1, y - 1) in img, (x + 1, y) in img, (x + 1, y + 1) in img, (x, y + 1) in img,
                (x - 1, y + 1) in img, (x - 1, y) in img, (x - 1, y - 1) in img]
    changed = True
    while changed:
        changed = False
        for step in (0, 1):
            out = []
            for (x, y) in img:
                P = nb(x, y)
                if not 2 <= sum(P) <= 6 or sum(1 for k in range(8) if not P[k] and P[(k + 1) % 8]) != 1:
                    continue
                if step == 0 and (P[0] and P[2] and P[4] or P[2] and P[4] and P[6]):
                    continue
                if step == 1 and (P[0] and P[2] and P[6] or P[0] and P[4] and P[6]):
                    continue
                out.append((x, y))
            if out:
                img.difference_update(out)
                changed = True
    return img


def centre_segments(white):
    """a map's line as sub-pixel segments: its white core thinned to the 1-pixel skeleton, each skeleton pixel moved to the
    centre of the white pixels across it (within 3 pixels, weighted towards itself: the staircase gone, the line's true
    middle), a segment between every two touching skeleton pixels"""
    skel = thin(set(white))
    grid = {}
    for p in white:
        grid.setdefault((p[0] // 4, p[1] // 4), []).append(p)
    pos = {}
    for (x, y) in skel:
        sx = sy = sw = 0.0
        for i in (-1, 0, 1):
            for j in (-1, 0, 1):
                for (qx, qy) in grid.get((x // 4 + i, y // 4 + j), ()):
                    d = math.hypot(qx - x, qy - y)
                    if d <= 3.0:
                        w = 1.0 - d / 4.0
                        sx += qx * w
                        sy += qy * w
                        sw += w
        pos[(x, y)] = (sx / sw + 0.5, sy / sw + 0.5)
    segs = []
    for (x, y) in skel:
        for dx, dy in ((1, 0), (0, 1), (1, 1), (1, -1)):
            o = (x + dx, y + dy)
            if o in skel:
                segs.append((pos[(x, y)], pos[o]))
    return segs, pos


def segment_field(segs, reach=9.0):
    """every map pixel's distance to the nearest of the segments (reach: beyond it)"""
    D = [reach] * (SIZE * SIZE)
    for (a, b) in segs:
        vx, vy = b[0] - a[0], b[1] - a[1]
        L2 = vx * vx + vy * vy
        for yy in range(max(0, int(min(a[1], b[1]) - reach)), min(SIZE, int(max(a[1], b[1]) + reach) + 1)):
            for xx in range(max(0, int(min(a[0], b[0]) - reach)), min(SIZE, int(max(a[0], b[0]) + reach) + 1)):
                px, py = xx + 0.5 - a[0], yy + 0.5 - a[1]
                t = max(0.0, min(1.0, (px * vx + py * vy) / L2)) if L2 > 0 else 0.0
                d = math.hypot(px - t * vx, py - t * vy)
                if d < D[yy * SIZE + xx]:
                    D[yy * SIZE + xx] = d
    return D


def _strength(c):  # (a palette entry as one number: 0 clear .. 1 the black edge .. 2 the white line)
    return c[3] / 254.0 + c[0] / 255.0


def _white(pal, idx):
    return {(i % SIZE, i // SIZE) for i in range(SIZE * SIZE) if pal[idx[i]][0] >= 189 and pal[idx[i]][3] > 200}


def mend_line(bm, idx, far):
    """(the lead 2026-12-12: "the thickness of the line sometimes looks like it was eaten, or if a wire's rubber sheathing
    has rotten and flaked off ... do the same pipeline for all our maps"; then "do this for the map on other tracks as
    well") a finished map's line made whole: the stock map's own cross-section learned from the BASE map bm against its
    own centre line (index by distance, 1/4 pixel steps: white core, grey, the black sheath, its fade), then every pixel
    of idx (our map, bm's palette) that is LESS of a line than that cross-section gives at its distance from our map's
    centre line takes the cross-section's index. Nothing is ever taken away: a pixel that is already as much line stays.
    Returns (pixels raised, the cross-section's steps)"""
    base_field = segment_field(centre_segments(bm.bright())[0])
    bins = {}
    for i, d in enumerate(base_field):
        if d < 9.0:
            bins.setdefault(int(d * 4), Counter())[bm.idx[i]] += 1
    section = {b_: c_.most_common(1)[0][0] for b_, c_ in bins.items()}
    level = {}  # (an index's place in the cross-section: the nearest distance step it stands for)
    for b_ in sorted(section):
        level.setdefault(section[b_], b_)
    nearest = {v: min(level, key=lambda t: abs(_strength(bm.pal[t]) - _strength(bm.pal[v]))) for v in range(len(bm.pal))}
    place = lambda v: 10**6 if v == far else level[v] if v in level else level[nearest[v]]
    field = segment_field(centre_segments(_white(bm.pal, idx))[0])
    mended = 0
    for i, d in enumerate(field):
        if d < 9.0:
            want = section.get(int(d * 4), far)
            if place(want) < place(idx[i]):
                idx[i] = want
                mended += 1
    return mended, len(section)


def mark_angle(idx, pal, sp):
    """(the lead 2026-12-12: "the start line needs to be perpendicular to the map line at its placement point") the map's
    start / finish line mark is drawn at the race's start, turned by the track file's TrackInfo +0x6A
    TrackMapStartLineAngle (+0x6C the finish line's; the map reads the loaded file's row, not the track table's) - the
    base's value is its OWN start's. The stock tracks' value is the map line's direction there in the picture (x right, y
    down, 0..180 degrees as a 16-bit angle; measured on routes 11, 12, 21, 31, 32, 33: within 11 degrees, EA's to the
    nearest 5 - 15), so: the direction of OUR map's centre line at the start's pixel sp (its segments within 4 pixels,
    by their main axis). Returns (degrees, the start's distance to the line in pixels)"""
    segs, _ = centre_segments(_white(pal, idx))
    mid = lambda sg: ((sg[0][0] + sg[1][0]) / 2, (sg[0][1] + sg[1][1]) / 2)
    at = min(segs, key=lambda sg: math.dist(mid(sg), sp))
    near_ = [sg for sg in segs if math.dist(mid(sg), mid(at)) <= 4.0]
    cxx = sum((sg[1][0] - sg[0][0]) ** 2 for sg in near_)
    cyy = sum((sg[1][1] - sg[0][1]) ** 2 for sg in near_)
    cxy = sum((sg[1][0] - sg[0][0]) * (sg[1][1] - sg[0][1]) for sg in near_)
    return math.degrees(0.5 * math.atan2(2 * cxy, cxx - cyy)) % 180.0, math.dist(mid(at), sp)


def build_splice(R, lap, drop_lines, out_dir, preview=None, keep_lines=(), all_lines=(), start=None):
    """(the lead 2026-12-11, Parkland Curve: "edit the track map to use the old one, remove the south loop and splice in
    our new track, just like how we did with AI, traffic and cops") the base's OWN map and frame, its pixels kept as they
    are, except: where the base's line is nearer a dropped road (drop_lines: world polylines - the south loop) than the
    kept lap, its pixels cleared (the far index); where the lap leaves the base's line (over 10 units from the base's
    path: the spliced corner) the lap drawn in the map's own look (index by distance, the base's profile), joined to the
    kept line by the nearer of the two. lap: world points, a loop. Returns the base's calibration."""
    base, num = R['base'], R['number']
    bm = MapTex(base)
    cal = dict(bm.cal)
    _, base_pts = st.route_points(tm.unpacked(base))
    base_line = snap(densify(base_pts, 6.0, False), [base] * 10**6, {base: bm}, False)
    bpx = [bm.to_px(p) for p in base_line]
    table, base_D = profile(bm, bpx, False)
    far = table[max(table)]
    lapd = densify(lap, 4.0, True)
    # the base's line split: kept where the lap runs (within 25 units), dropped where a dropped road runs
    def near(p, pts, r):
        return any(math.dist(p, q) < r for q in pts)
    dropd = [q for line in drop_lines for q in densify(line, 6.0, False)]
    # the map's pixels by the roads they show: cleared only where a dropped road (the south loop) is nearer than every
    # kept one (the kept routes, the lap); the rest of the base's map as it is
    keepd = [q for line in keep_lines for q in densify(line, 6.0, False)] + lapd
    kept_px = [bm.to_px(q) for q in keepd]
    gone_px = [bm.to_px(q) for q in dropd]
    def field(px):  # (the polyline's pieces: consecutive points closer than 3 px)
        D = [9.0] * (SIZE * SIZE)
        run = []
        for q in px + [None]:
            if q is not None and run and math.dist(run[-1], q) < 3.0:
                run.append(q)
                continue
            if len(run) >= 2:
                for i, d in enumerate(distance_field(run, False)):
                    if d < D[i]:
                        D[i] = d
            run = [q] if q is not None else []
        return D
    D_kept, D_gone = field(kept_px), field(gone_px)
    # the corner: runs of the lap over 20 units from the base's line (at least 6 points), each with 4 points more each
    # side so it meets the kept line
    alld = [q for line in all_lines for q in densify(line, 6.0, False)] or base_line  # (every road the base's routes drive)
    agrid = {}
    for q in alld:
        agrid.setdefault((int(q[0] // 32), int(q[1] // 32)), []).append(q)
    def far_from_all(p):
        return all(math.dist(p, q) > 20.0 for i in (-1, 0, 1) for j in (-1, 0, 1) for q in agrid.get((int(p[0] // 32) + i, int(p[1] // 32) + j), ()))
    core = bm.bright()  # (the map's own white core: the lap is drawn wherever the map has no line under it)
    def unmapped(p):
        q = bm.to_px(p)
        return not any((int(q[0]) + i, int(q[1]) + j) in core for i in range(-2, 3) for j in range(-2, 3))
    off = [far_from_all(p) or unmapped(p) for p in lapd]
    n = len(lapd)
    pick = set()
    k = 0
    while k < n:
        if off[k]:
            j = k
            while j < n and off[j]:
                j += 1
            if j - k >= 6:
                ext = 30 if R.get('map_cut_no_ai') else 15  # (67: 120 units, a longer run-in onto the base's line)
                pick.update(m % n for m in range(k - ext, j + ext))  # (60 units more each side: over the kept line, no seam)
            k = j
        else:
            k += 1
    # (Wine Country 2026-12-11: its lap leaves the base's map in several stretches; smoothed as ONE list each stretch's
    # end was drawn towards the next one's start - a stray stub beside the ramp loop) the picked samples in their runs
    # round the lap (a run over the lap's start joined), each smoothed on its own
    # (the lead 2026-12-11, Wine Country: "you can use the game's default maps in the wine country area, theres 3 stock
    # maps with minimap textures that you can neatly splice together instead of generating one") `map_donors`: the other
    # routes' own maps. Their scales differ (33: 3005 units across, 32: 1760, 31: 2065), so their pixels cannot be laid
    # in as they are (the line would be 0.59 / 0.69 as thick): each donor map's line (its white core thinned to a
    # 1-pixel skeleton) is taken into the base map's frame, and the lap's new stretches are drawn ALONG it, in the base
    # map's look
    donor_sk, donor_on = {}, [0, 0]
    for dn in R.get('map_donors', ()):
        dm = MapTex(dn)
        for q in thin(dm.bright()):
            b_ = bm.to_px(dm.to_world((q[0] + 0.5, q[1] + 0.5)))
            donor_sk.setdefault((int(b_[0]) // 8, int(b_[1]) // 8), []).append(b_)
    order = sorted(pick)
    cruns = []
    for m in order:
        if cruns and m == cruns[-1][-1] + 1:
            cruns[-1].append(m)
        else:
            cruns.append([m])
    if len(cruns) > 1 and cruns[0][0] == 0 and cruns[-1][-1] == n - 1:
        cruns[0] = cruns.pop() + cruns[0]
    corner = []
    for crun in ([order] if len(cruns) <= 1 else cruns):
        c1 = [bm.to_px(lapd[m]) for m in crun]
        if donor_sk:
            # each point onto the nearest stock map's own line there (within 5 pixels; none: the lap's own point - the
            # turns no stock map has), its first / last 12 points eased from the lap's so the ends still meet the base
            def onto_donor(c):
                best = min((q for i in (-1, 0, 1) for j in (-1, 0, 1) for q in donor_sk.get((int(c[0]) // 8 + i, int(c[1]) // 8 + j), ())),
                           key=lambda q: math.dist(q, c), default=None)
                return best if best is not None and math.dist(best, c) < 5.0 else c
            n1 = len(c1)
            for k in range(n1):
                w_ = min(1.0, min(k, n1 - 1 - k) / 12.0)
                t_ = onto_donor(c1[k])
                donor_on[0] += t_ is not c1[k]
                donor_on[1] += 1
                c1[k] = (c1[k][0] + (t_[0] - c1[k][0]) * w_, c1[k][1] + (t_[1] - c1[k][1]) * w_)
        # (the lead: "smooth out our curve a bit") the corner's pixel line smoothed: 20 rounds of a 7-point mean, its two
        # ends held where they meet the kept line
        for _round in range(20):
            c1 = [c1[k] if k < 3 or k >= len(c1) - 3 else
                  (sum(c[0] for c in c1[k - 3:k + 4]) / 7, sum(c[1] for c in c1[k - 3:k + 4]) / 7) for k in range(len(c1))]
        corner += c1
    skel0 = thin(bm.bright()) if R.get('map_cut_no_ai') else set()
    inner = []
    if skel0 and corner:
        # (the lead 2026-12-11: "make the thickness uniform, the edges look a bit rough, near the new road") the new road's
        # line met the base's a pixel or two to the side (the map against the world): each run's last 15 points are led
        # onto the base's skeleton (all the way at the very end, less and less inward), then smoothed again
        sg = {}
        for q in skel0:
            sg.setdefault((q[0] // 8, q[1] // 8), []).append((q[0] + 0.5, q[1] + 0.5))
        def onto(c):
            best = min((q for i in (-1, 0, 1) for j in (-1, 0, 1) for q in sg.get((int(c[0]) // 8 + i, int(c[1]) // 8 + j), ())),
                       key=lambda q: math.dist(q, c), default=None)
            return best if best is not None and math.dist(best, c) < 5.0 else c
        runs, run = [], []
        for q in corner:
            if run and math.dist(run[-1], q) >= 3.0:
                runs.append(run)
                run = []
            run.append(q)
        if run:
            runs.append(run)
        corner, inner = [], []
        for run in runs:
            n_ = len(run)
            # (the lead: "just a bit more near the stadium side of the new road": the 15-point run-in left a slight bend
            # and a thicker stretch where both lines showed) the last 8 points lie ON the base's line, the next 22 ease
            # off it (smoothstep); only those 8 are left to the base's own pixels
            def ease(k):
                e = min(k, n_ - 1 - k)
                if e < 8:
                    return 1.0
                t_ = min(1.0, (e - 8) / 22.0)
                return 1.0 - t_ * t_ * (3 - 2 * t_)
            run = [(lambda w, c, t: (c[0] + (t[0] - c[0]) * w, c[1] + (t[1] - c[1]) * w))(ease(k), run[k], onto(run[k])) for k in range(n_)]
            for _round in range(24):
                run = [run[k] if k < 1 or k >= n_ - 1 else
                       (sum(c[0] for c in run[max(0, k - 2):k + 3]) / len(run[max(0, k - 2):k + 3]), sum(c[1] for c in run[max(0, k - 2):k + 3]) / len(run[max(0, k - 2):k + 3]))
                       for k in range(n_)]
            corner += run
            inner += run[8:-8]
    if donor_sk:
        say(f'the new stretches along the stock maps\' own lines (routes {" ".join(str(d) for d in R["map_donors"])}): {donor_on[0]} of {donor_on[1]} points on one')
    D_corner = field(corner) if corner else [9.0] * (SIZE * SIZE)
    # (the new road away from its two ends: only there does it replace the base's lines - at the ends it lies on the
    # base's own line, which stays, so there is no notch where the two meet)
    D_inner = field(inner) if skel0 and corner and inner else D_corner
    idx = bytearray(bm.idx)
    erased = drawn = 0
    # (the lead 2026-12-11, Palm City Street: "can we reuse the old one, just add in the new road") `map_add_only`: every
    # pixel of the base's map stays; the lap's own stretch is only added over it (an index's rank: the nearest distance
    # of the base's profile that gives it)
    add_only = bool(R.get('map_add_only'))
    # (the lead 2026-12-11: "yes i wanted the stock maps actual pixels, but stitched according to our track layout")
    # `map_donor_pixels`: the new stretches are the donor maps' own pixels laid into the base map's frame (a donor's map
    # is at its own scale - 32: 1760 units across, 31: 2065, the base 3005 - so its line comes out 0.59 / 0.69 as wide)
    def strength(c):  # (a palette entry as one number: 0 clear .. 1 the black edge .. 2 the white line)
        return c[3] / 254.0 + c[0] / 255.0
    donor_maps = [MapTex(dn) for dn in R.get('map_donors', ())] if R.get('map_donor_pixels') else []
    for dm_ in donor_maps:
        dm_.s = [strength(dm_.pal[v]) for v in dm_.idx]

    def donor_sample(dm_, w_):
        q = dm_.to_px(w_)
        fx, fy = q[0] - 0.5, q[1] - 0.5
        x0, y0 = math.floor(fx), math.floor(fy)
        if x0 < 0 or y0 < 0 or x0 + 1 >= SIZE or y0 + 1 >= SIZE:
            return 0.0
        ax, ay = fx - x0, fy - y0
        g_ = lambda x, y: dm_.s[y * SIZE + x]
        return (g_(x0, y0) * (1 - ax) + g_(x0 + 1, y0) * ax) * (1 - ay) + (g_(x0, y0 + 1) * (1 - ax) + g_(x0 + 1, y0 + 1) * ax) * ay
    donor_px = donor_sample if donor_maps else None
    rank = {}
    for dk in sorted(table):
        rank.setdefault(table[dk], dk)
    # (2026-12-12, the third cause of the specks: a dropped road's pixel beside a kept road was REDRAWN from its distance
    # to the kept routes' points - the map's own line lies a pixel or two off them, so dark pixels came up beside it and
    # white ones in its edge) a cleared pixel only ever goes towards the background: the base's own pixel stays when it
    # is already as far from a line, by the look's own order (table: distance -> index), as the kept road would draw it
    order = {v: min(rank, key=lambda t: abs(strength(bm.pal[t]) - strength(bm.pal[v]))) for v in range(len(bm.pal))}
    lineness = lambda v: 10**6 if v == far else rank[v] if v in rank else rank[order[v]]

    # (`map_clear_only`: the same rule for the maps without donor pixels - the lead 2026-12-12: "do parkland curve and palm
    # city street as well")
    clear_only = R.get('map_donor_pixels') or R.get('map_clear_only')

    def cleared(i):
        new = table.get(int(D_kept[i] * 4), far) if D_kept[i] < 9.0 else far
        return idx[i] if lineness(idx[i]) >= lineness(new) else new
    for i in range(SIZE * SIZE):
        if D_corner[i] < 9.0:
            if add_only:  # (the base's pixel kept unless the new road's is nearer its line: nothing of the old map lost)
                new = table.get(int(D_corner[i] * 4), far)
                if rank.get(new, 10**6) < rank.get(idx[i], 10**6):
                    idx[i] = new
                    drawn += 1
                continue
            if donor_px is not None:
                # the stock maps' own pixels: this pixel's place in each donor map, its strength there (bilinear over the
                # donor's 4 pixels), the strongest of the donors' and the base's kept line here; the base palette's entry
                # nearest that strength
                # (the lead 2026-12-12: "why does the minimap still have specs?" - two causes, both here: a donor's road
                # that runs on past the join (its own route's) was sampled out to the base line's half width, 4.5 pixels,
                # a white tick off our line - a donor is read only within ITS line's half width now (4.5 x its scale);
                # and every base pixel within 9 of the new road was redrawn from its distance to the kept routes' points,
                # single dark pixels beside the base's line - the base's own pixel stays now (a dropped road's cleared as
                # everywhere else), the donor's laid over it only where it is the stronger)
                sd = 0.0
                w_ = None
                for dm_ in donor_maps:
                    if D_corner[i] < 4.5 * dm_.cal['width'] / bm.cal['width'] + 0.5:
                        w_ = w_ or bm.to_world((i % SIZE + 0.5, i // SIZE + 0.5))
                        sd = max(sd, donor_px(dm_, w_))
                own = idx[i]
                if D_gone[i] < 9.0 and D_gone[i] < D_kept[i]:
                    own = cleared(i)
                if sd > strength(bm.pal[own]) + 0.02:
                    own = min(range(len(bm.pal)), key=lambda v: abs(strength(bm.pal[v]) - sd))
                idx[i] = own
                drawn += 1
                continue
            d = min(D_corner[i], D_kept[i])
            idx[i] = table.get(int(d * 4), far)
            drawn += 1
        elif D_gone[i] < 9.0 and D_gone[i] < D_kept[i]:
            idx[i] = cleared(i) if clear_only else (table.get(int(D_kept[i] * 4), far) if D_kept[i] < 9.0 else far)
            erased += 1
    # (the lead 2026-12-11, Palm City Street: "wherever there is no AI line, cut it, dont make a new map for the rest of
    # the road, just cut part of the map. Do maintain the thickness and neatness at the junctions of the new road")
    # `map_cut_no_ai`: the map's lines thinned to their 1-pixel skeleton; a skeleton pixel is KEPT when a racing route of
    # the built track (keep_lines) or the lap passes within 3 pixels, else GONE (runs under 8 pixels take their
    # neighbours' side); the new road's own line is kept. Every map pixel nearer a gone skeleton pixel than a kept one
    # is cleared - or, within the kept line's own width, set by its distance to the kept skeleton (the line's edge
    # closed where a cut road left it). Nothing else is touched.
    if R.get('map_cut_no_ai'):
        img = set(skel0)
        ai_px = {}
        for q in kept_px + corner:
            ai_px.setdefault((int(q[0]) // 4, int(q[1]) // 4), []).append(q)
        def has_ai(p, r=3.0):
            c = (p[0] + 0.5, p[1] + 0.5)
            return any(math.dist(c, q) <= r for i in (-1, 0, 1) for j in (-1, 0, 1) for q in ai_px.get((p[0] // 4 + i, p[1] // 4 + j), ()))
        # (beside the new road the base's old road runs 2-3 pixels off with no AI line of its own: within 4.5 pixels of the
        # new line a base pixel is kept only when it lies on it (1 pixel), so the old road goes whole and the new line
        # stands alone at its full width)
        # (the lead: "make the thickness uniform, the edges look a bit rough, near the new road") ... and now not even
        # then: the new road is drawn from its own smoothed line alone (D_corner: exact distances to its segments), no base
        # pixel mixed into it
        side = {p: (False if D_inner[p[1] * SIZE + p[0]] < 4.5 else has_ai(p)) for p in img}
        for want in (False, True):  # (short runs of one side inside the other: the map's line a pixel or two off the routes)
            left = {p for p in side if side[p] == want}
            while left:
                seed = left.pop()
                comp, todo = [seed], [seed]
                while todo:
                    c = todo.pop()
                    for o in ((c[0] + dx, c[1] + dy) for dx in (-1, 0, 1) for dy in (-1, 0, 1) if dx or dy):
                        if o in left:
                            left.discard(o)
                            comp.append(o)
                            todo.append(o)
                if len(comp) < 8:
                    for c in comp:
                        side[c] = not want
        def spread(src):
            D = [9.0] * (SIZE * SIZE)
            for (x, y) in src:
                for yy in range(max(0, int(y) - 9), min(SIZE, int(y) + 11)):
                    for xx in range(max(0, int(x) - 9), min(SIZE, int(x) + 11)):
                        d = math.hypot(xx - x, yy - y)
                        if d < D[yy * SIZE + xx]:
                            D[yy * SIZE + xx] = d
            return D
        Dk = spread([p for p in side if side[p]])
        Dg = spread([p for p in side if not side[p]])
        cut = 0
        for i in range(SIZE * SIZE):
            if Dg[i] < 9.0 and Dg[i] < Dk[i] and idx[i] != far:
                dn = min(Dk[i], D_corner[i])
                new = table.get(int(dn * 4), far) if dn < 9.0 else far
                idx[i] = new if not clear_only or lineness(idx[i]) < lineness(new) else idx[i]
                cut += 1
        say(f'roads with no AI line cut from the map: {sum(1 for p in side if not side[p])} of {len(side)} skeleton pixels, {cut} map pixels changed')
    if R.get('map_specks'):
        # (Wine Country 2026-12-11: clearing the dropped roads left a few bright pixels beside the kept line) the map's
        # line pixels (every index but the far one) in their connected groups: a group under 60 pixels is a leftover
        seen, specks = set(), 0
        for i0 in range(SIZE * SIZE):
            if idx[i0] == far or i0 in seen:
                continue
            grp, todo = [i0], [i0]
            seen.add(i0)
            while todo:
                i = todo.pop()
                x, y = i % SIZE, i // SIZE
                for dx_, dy_ in ((1, 0), (-1, 0), (0, 1), (0, -1), (1, 1), (1, -1), (-1, 1), (-1, -1)):
                    xx, yy = x + dx_, y + dy_
                    j = yy * SIZE + xx
                    if 0 <= xx < SIZE and 0 <= yy < SIZE and j not in seen and idx[j] != far:
                        seen.add(j)
                        grp.append(j)
                        todo.append(j)
            if len(grp) < 60:
                for j in grp:
                    idx[j] = far
                specks += len(grp)
        # (the lead, driving it: "the old minimap with specs" - the white dots were still there: they touch the kept
        # line's dark edge, so their group was the whole map's) the WHITE pixels (the palette's grey >= 189) in their own
        # groups: a white group under 30 pixels is no road - it takes the darkest index beside it, or the far one
        white = {v for v in range(len(bm.pal)) if bm.pal[v][0] >= 189 and bm.pal[v][3] > 200}
        seen = set()
        for i0 in range(SIZE * SIZE):
            if idx[i0] not in white or i0 in seen:
                continue
            grp, todo = [i0], [i0]
            seen.add(i0)
            while todo:
                i = todo.pop()
                x, y = i % SIZE, i // SIZE
                for dx_, dy_ in ((1, 0), (-1, 0), (0, 1), (0, -1), (1, 1), (1, -1), (-1, 1), (-1, -1)):
                    xx, yy = x + dx_, y + dy_
                    j = yy * SIZE + xx
                    if 0 <= xx < SIZE and 0 <= yy < SIZE and j not in seen and idx[j] in white:
                        seen.add(j)
                        grp.append(j)
                        todo.append(j)
            if len(grp) < 30:
                gs_ = set(grp)
                around = [idx[(i // SIZE + dy_) * SIZE + i % SIZE + dx_] for i in grp for dx_ in (-1, 0, 1) for dy_ in (-1, 0, 1)
                          if 0 <= i % SIZE + dx_ < SIZE and 0 <= i // SIZE + dy_ < SIZE and (i // SIZE + dy_) * SIZE + i % SIZE + dx_ not in gs_]
                fill = max(around, key=lambda v: rank.get(v, 10**6)) if around else far
                for j in grp:
                    idx[j] = fill
                specks += len(grp)
        say(f'leftover specks cleared: {specks} pixels')
    if R.get('map_sheath'):
        mended, steps = mend_line(bm, idx, far)
        say(f'the line made whole (map_sheath): {mended} pixels raised to the stock cross-section ({steps} distance steps '
            f'from route {base}\'s map), none lowered')
    if start:
        deg, d0 = mark_angle(idx, bm.pal, bm.to_px(start[0]))
        cal['start_angle'] = cal['finish_angle'] = int(round(deg / 360.0 * 65536.0)) & 0xFFFF
        say(f'the start line\'s mark: the map line runs at {deg:.1f} degrees at the start ({d0:.1f} pixels from the line) '
            f'-> TrackInfo +0x6A / +0x6C {cal["start_angle"]} (the base\'s {bm.cal["start_angle"]})')
    say(f'the base\'s own map (route {base}): {erased} pixels of the dropped roads cleared, {drawn} of the spliced corner drawn '
        f'in its look; its frame kept: upper left ({cal["left"]:.1f}, {cal["top"]:.1f}), {cal["width"]:.1f} wide')
    t = bm.t
    data = bytearray(bm.data)
    data[bm.pix_start + t.img_at:bm.pix_start + t.img_at + t.img_size] = encode_psmt4(idx, t.img_size, max(t.tbw, 2))
    name = f'TRACK{num}_MAP'.encode()
    data[bm.entry + 8:bm.entry + 0x20] = name + b'\0' * (0x18 - len(name))
    struct.pack_into('<I', data, bm.entry + 0x20, name_hash(f'TRACK{num}_MAP'))
    out = os.path.join(out_dir, f'TEX{num}TRACK.BIN')
    open(out, 'wb').write(data)
    back = None
    for _pack, texs in nt.packs(bytes(data)):
        for tx in texs:
            if tx.hash == name_hash(f'TRACK{num}_MAP'):
                back = nt.unswizzle(tx.pixels[tx.img_at:tx.img_at + tx.img_size], SIZE, SIZE, nt.PSMT4, max(tx.tbw, 2))
    if back != bytes(idx) and back != idx:
        sys.exit('the texture does not decode back to the map: stop')
    json.dump(cal, open(os.path.join(out_dir, f'TRACK{num}_MAP.json'), 'w'), indent=1)
    say(f'wrote {out} (TRACK{num}_MAP) and TRACK{num}_MAP.json')
    say(f'TrackInfo: +0x5C {cal["left"]:.2f}f, {cal["top"]:.2f}f  +0x64 {cal["width"]:.2f}f  +0x68 rotation {cal["rotation"]}  +0x6A start line angle {cal["start_angle"]}')
    if preview:
        from PIL import Image
        def png(ix, pal):
            im = Image.new('RGBA', (SIZE, SIZE), (40, 40, 44, 255))
            im.alpha_composite(Image.frombytes('RGBA', (SIZE, SIZE), b''.join(pal[v] for v in ix)))
            return im.convert('RGB').resize((SIZE * 2, SIZE * 2), Image.NEAREST)
        sheet = Image.new('RGB', (SIZE * 4 + 8, SIZE * 2), (0, 0, 0))
        for k, ix in enumerate((bm.idx, idx)):
            sheet.paste(png(ix, bm.pal), (k * (SIZE * 2 + 8), 0))
        sheet.save(preview)
        say(f'preview: {preview}')
    return cal


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('recipe')
    ap.add_argument('--out', default=os.path.join(ROOT, 'track_editor', 'stitched'))
    ap.add_argument('--preview', help='a PNG: the base map, its redraw by our method, the new map')
    a = ap.parse_args()
    R = json.load(open(a.recipe))
    lap = st.route_points(open(os.path.join(a.out, f'TRACKB{R["number"]}.BUN'), 'rb').read())[1]
    build(R, lap[:-1] if math.dist(lap[0], lap[-1]) < 1 else lap, a.out, a.preview)


if __name__ == '__main__':
    main()

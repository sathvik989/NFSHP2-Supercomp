#!/usr/bin/env python3
"""Sharp panel lines and panel grooves for NFS's car paint textures (the lead 2026-11-26, on the 911 Turbo's door gap: "upscale
these textures and make them look like a nice line? Also ... bumpmapping to these lines to make them look like individual
panels?", "apply it to all cars"). Modern mode's look; the PS2's textures stay as they are for Original.

A car's skin (<CAR>_SKIN<n>, 512 x 320) draws its panel gaps as 1-2 texel dark lines on the paint. From one skin:
  lines   - the black top-hat of its brightness (closing minus the picture, 5 x 5): thin dark features, nothing wider; kept
            only where the closed picture is the paint (within PAINT_TOL of the skin's commonest colour), so the dash / seat /
            badge pieces packed into the same texture are left alone
  sharp   - SCALE x the size: the paint without the lines (the closing, smooth, upscaled bicubic) with each line drawn
            again: traced to its centre (Zhang-Suen thinning, followed pixel to pixel; short spurs dropped), the stairs it was
            drawn with smoothed into a curve, drawn at one even width LINE_W (anti-aliased), at its own median darkness.
            Only line-like pieces (MIN_EXTENT long; thinned length <= 3.6 x their box; <= 6 junctions): lettering, mesh
            grilles and logos stay as they were. Everything off the paint: the original upscaled (Lanczos)
  normal  - a tangent-space normal map (RGB = n * 0.5 + 0.5) of a groove under each line: the height -blur(line), its slope
  groove  - the line coverage itself (L): where the gap is (no paint reflection there)
Pure Pillow (no numpy here).

  panel_lines.py <in.png> <outdir> [--scale 4]     write sharp.png / normal.png / groove.png / lines.png
"""
import os
import sys

from PIL import Image, ImageChops, ImageFilter, ImageMath

SCALE = 4
PAINT_TOL = 40      # max channel difference from the paint colour for the closed picture to count as paint
MIN_DEPTH = 10      # (the first version's fixed step; now REL_DEPTH)
LINE_SHADE = 0.35   # a line's colour: this share of the paint under it
REL_DEPTH = 0.18    # a line is darker than the paint round it by this share of the paint's brightness
GROOVE_DEPTH = 1.6  # the normal map's slope strength
LINE_W = 0.7       # the redrawn line's width, in texels of the original
SMOOTH = 3         # the centre line's smoothing: a moving average over 2 * SMOOTH + 1 points, twice


def closing(im, k=5):
    return im.filter(ImageFilter.MaxFilter(k)).filter(ImageFilter.MinFilter(k))


def paint_colour(rgb):
    """the commonest colour (quantised to 8 levels a channel): the paint"""
    small = rgb.resize((128, 80), Image.NEAREST)
    counts = {}
    for p in small.getdata():
        q = tuple(c >> 3 for c in p)
        counts[q] = counts.get(q, 0) + 1
    q = max(counts, key=counts.get)
    return tuple((c << 3) + 4 for c in q)


MIN_EXTENT = 14  # a panel line's least length (texels, its box's longer side): shorter marks (lettering, the dash
                 # pieces' print) are not panel lines and stay as they were


def long_only(lines):
    """the lines whose connected piece (8-neighbours) reaches MIN_EXTENT texels; the rest cleared"""
    w, h = lines.size
    px = lines.load()
    seen = bytearray(w * h)
    keep = Image.new('L', (w, h), 0)
    kp = keep.load()
    for y0 in range(h):
        for x0 in range(w):
            if seen[y0 * w + x0] or not px[x0, y0]:
                continue
            stack, piece = [(x0, y0)], []
            seen[y0 * w + x0] = 1
            while stack:
                x, y = stack.pop()
                piece.append((x, y))
                for dy in (-1, 0, 1):
                    for dx in (-1, 0, 1):
                        nx, ny = x + dx, y + dy
                        if 0 <= nx < w and 0 <= ny < h and not seen[ny * w + nx] and px[nx, ny]:
                            seen[ny * w + nx] = 1
                            stack.append((nx, ny))
            xs, ys = [p[0] for p in piece], [p[1] for p in piece]
            extent = max(max(xs) - min(xs), max(ys) - min(ys)) + 1
            if extent < MIN_EXTENT:
                continue
            # a panel line is line-like: its centre about as long as its box (a curve, an L, a T; a circle pi times), with
            # few junctions; lettering, mesh grilles and logos are dense and branch everywhere (left as they were)
            t = thin(piece)
            ring = ((0, -1), (1, -1), (1, 0), (1, 1), (0, 1), (-1, 1), (-1, 0), (-1, -1))
            def crossings(x, y):  # the branches leaving a pixel (0 -> 1 steps round it): 3 or more is a junction
                p = [(x + dx, y + dy) in t for dx, dy in ring]
                return sum(1 for i in range(8) if not p[i] and p[(i + 1) % 8])
            junctions = sum(1 for (x, y) in t if crossings(x, y) >= 3)
            if len(t) <= 3.6 * extent and junctions <= 6:
                for x, y in piece:
                    kp[x, y] = px[x, y]
    return keep


def thin(mask):
    """Zhang-Suen thinning of a set of (x, y) pixels to one-pixel-wide centre lines"""
    on = set(mask)
    nb = lambda x, y: [(x, y - 1) in on, (x + 1, y - 1) in on, (x + 1, y) in on, (x + 1, y + 1) in on,
                       (x, y + 1) in on, (x - 1, y + 1) in on, (x - 1, y) in on, (x - 1, y - 1) in on]
    changed = True
    while changed:
        changed = False
        for step in (0, 1):
            drop = []
            for x, y in on:
                p = nb(x, y)
                b = sum(p)
                a = sum(1 for i in range(8) if not p[i] and p[(i + 1) % 8])
                if 2 <= b <= 6 and a == 1:
                    if step == 0 and not (p[0] and p[2] and p[4]) and not (p[2] and p[4] and p[6]):
                        drop.append((x, y))
                    if step == 1 and not (p[0] and p[2] and p[6]) and not (p[0] and p[4] and p[6]):
                        drop.append((x, y))
            if drop:
                changed = True
                on.difference_update(drop)
    return on


def trace(lines):
    """the lines' centres as paths of pixels: between ends / junctions, closed loops whole"""
    w, h = lines.size
    px = lines.load()
    on = thin([(x, y) for y in range(h) for x in range(w) if px[x, y]])
    # m-adjacency: a diagonal neighbour counts only when no on-pixel joins the two orthogonally - on a staircase every step
    # pixel had 3 neighbours (a "junction"), so each diagonal came out as a ladder of tiny paths and loops (the lead 2026-11-26:
    # "the body panel is not evenly cut")
    def nbrs(q):
        x, y = q
        out = []
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                if not (dx or dy) or (x + dx, y + dy) not in on:
                    continue
                if dx and dy and ((x + dx, y) in on or (x, y + dy) in on):
                    continue
                out.append((x + dx, y + dy))
        return out
    deg = {q: len(nbrs(q)) for q in on}
    used, paths = set(), []
    def walk(a, b):
        path = [a, b]
        while deg[path[-1]] == 2:
            nxt = [n for n in nbrs(path[-1]) if n != path[-2] and n not in path[-3:]]
            if not nxt or nxt[0] == path[0]:
                break
            path.append(nxt[0])
        return path
    for q in on:
        if deg[q] != 2:
            for n in nbrs(q):
                key = frozenset((q, n))
                if key in used:
                    continue
                path = walk(q, n)
                for i in range(len(path) - 1):
                    used.add(frozenset((path[i], path[i + 1])))
                paths.append(path)
    # spurs: a short piece from a junction to a free end (the thinning's whiskers at a line's corners and ends)
    paths = [p for p in paths if not (len(p) < 4 and {deg[p[0]], deg[p[-1]]} & {1} and max(deg[p[0]], deg[p[-1]]) >= 3)]
    seen = {q for p in paths for q in p}
    for q in on:  # loops (no ends): the oval fuel lid
        if q in seen or deg[q] != 2:
            continue
        path = walk(q, nbrs(q)[0])
        seen.update(path)
        paths.append(path + [path[0]])
    return paths


FIT_TOL = 1.3  # texels: the fitted line may leave the traced staircase by this much (a 1-texel step is not a shape)


def simplify(pts, tol=FIT_TOL):
    """Douglas-Peucker: the fewest points whose polyline stays within tol of the path - a staircase becomes its straight run"""
    if len(pts) < 3:
        return list(pts)
    (ax, ay), (bx, by) = pts[0], pts[-1]
    dx, dy = bx - ax, by - ay
    L = (dx * dx + dy * dy) ** 0.5
    best, bi = -1.0, 0
    for i in range(1, len(pts) - 1):
        px, py = pts[i]
        d = abs(dy * (px - ax) - dx * (py - ay)) / L if L > 1e-9 else ((px - ax) ** 2 + (py - ay) ** 2) ** 0.5
        if d > best:
            best, bi = d, i
    if best <= tol:
        return [pts[0], pts[-1]]
    return simplify(pts[:bi + 1], tol)[:-1] + simplify(pts[bi:], tol)


CORNER_DEG = 35   # the line turns this much within CORNER_K texels: a corner of the panel, kept sharp (the lead 2026-11-26: "the
CORNER_K = 4      # door is rounded on the bottom right"); gentler bends are curves, fitted smooth ("cut straight", not facets)


def chaikin(pts, rounds=3):
    """corner cutting on an open polyline (its ends held): the simplified points become a smooth curve"""
    for _ in range(rounds):
        if len(pts) < 3:
            return pts
        out = [pts[0]]
        for i in range(len(pts) - 1):
            (ax, ay), (bx, by) = pts[i], pts[i + 1]
            if i > 0:
                out.append((0.75 * ax + 0.25 * bx, 0.75 * ay + 0.25 * by))
            if i < len(pts) - 2:
                out.append((0.25 * ax + 0.75 * bx, 0.25 * ay + 0.75 * by))
        out.append(pts[-1])
        pts = out
    return pts


def corners(pts, closed):
    """the indices where the traced line turns by CORNER_DEG within CORNER_K points either side (the sharpest of each run)"""
    import math
    n, k = len(pts), CORNER_K
    turn = [0.0] * n
    for i in range(n):
        if closed:
            a, c = pts[(i - k) % (n - 1)], pts[(i + k) % (n - 1)]
        else:
            if i < k or i > n - 1 - k:
                continue
            a, c = pts[i - k], pts[i + k]
        b = pts[i]
        ux, uy, vx, vy = b[0] - a[0], b[1] - a[1], c[0] - b[0], c[1] - b[1]
        lu, lv = math.hypot(ux, uy), math.hypot(vx, vy)
        if lu > 1e-9 and lv > 1e-9:
            turn[i] = math.degrees(math.acos(max(-1.0, min(1.0, (ux * vx + uy * vy) / (lu * lv)))))
    out, i = [], 0
    while i < n:
        if turn[i] > CORNER_DEG:
            j = i
            while j + 1 < n and turn[j + 1] > CORNER_DEG:
                j += 1
            out.append(max(range(i, j + 1), key=lambda q: turn[q]))
            i = j + 1
        else:
            i += 1
    return out


def fit(path):
    """a traced path -> the line it was drawn for: split at its corners (kept sharp), each piece simplified within FIT_TOL
    (a 1-texel staircase is straight) and rounded into a smooth curve (was: a moving average, which kept every 1-texel
    wobble at 4x - "cut with scissors")"""
    pts = [(float(x), float(y)) for x, y in path]
    closed = len(pts) > 3 and pts[0] == pts[-1]
    cut = corners(pts, closed)
    if closed and not cut:  # (a loop with no corner: split at the farthest point so both halves simplify)
        cut = [max(range(len(pts)), key=lambda i: (pts[i][0] - pts[0][0]) ** 2 + (pts[i][1] - pts[0][1]) ** 2)]
    bounds = sorted(set([0] + cut + [len(pts) - 1]))
    out = []
    for a, b in zip(bounds, bounds[1:]):
        piece = chaikin(simplify(pts[a:b + 1]))
        out += piece if not out else piece[1:]
    return out


def smooth(path):
    """a moving average of the points (twice), the ends held: the stairs become the curve they were drawn for"""
    pts = [(float(x), float(y)) for x, y in path]
    closed = len(pts) > 3 and pts[0] == pts[-1]
    for _ in range(2):
        out = []
        n = len(pts)
        for i in range(n):
            if not closed and (i == 0 or i == n - 1):
                out.append(pts[i])
                continue
            k = min(SMOOTH, i, n - 1 - i) if not closed else SMOOTH
            idx = [(i + j) % (n - 1) if closed else i + j for j in range(-k, k + 1)]
            out.append((sum(pts[j][0] for j in idx) / len(idx), sum(pts[j][1] for j in idx) / len(idx)))
        pts = out
    return pts


def smoothstep_lut(lo, hi):
    return [0 if v <= lo else 255 if v >= hi else round(255 * ((v - lo) / (hi - lo)) ** 2 * (3 - 2 * (v - lo) / (hi - lo))) for v in range(256)]


def detect(skin):
    """one skin's own (paint mask, line texels before the shape test), at its size"""
    rgb = skin.convert('RGB')
    w, h = rgb.size
    lum = rgb.convert('L')
    top = ImageChops.subtract(closing(lum), lum)
    # the paint mask: the closed picture near the paint colour
    closed_rgb = Image.merge('RGB', [closing(c) for c in rgb.split()])
    pc = paint_colour(closed_rgb)
    diff = ImageChops.difference(closed_rgb, Image.new('RGB', (w, h), pc))
    ev0 = ImageMath.unsafe_eval if hasattr(ImageMath, 'unsafe_eval') else ImageMath.eval
    near = ev0('convert(max(max(r, g), b), "L")', r=diff.getchannel(0), g=diff.getchannel(1), b=diff.getchannel(2))
    paint = near.point(lambda v: 255 if v <= PAINT_TOL else 0).filter(ImageFilter.MinFilter(3))
    # a line: darker than the paint round it by REL_DEPTH of the paint's brightness (not a fixed step: on the dark paints the
    # gaps are a few levels deep - the 911's paint 7 lost its door line at a fixed 10)
    rel = ev0('convert(min(float(a) * 255 / (float(b) + 6), 255), "L")', a=top, b=closing(lum))
    keep = rel.point(lambda v: 255 if v >= REL_DEPTH * 255 else 0)
    return paint, ImageChops.multiply(top.point(lambda v: 0 if v < 3 else 255), keep)


MAPS = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'export', 'panel_maps')  # (made from the disc: not in git)


FILL_MAX = 32      # texels: a dark filled shape up to this size is a fill (handle, badge plate); longer is a gap
MIN_LEN = 6       # texels: a map line shorter than this is dropped
FILL_ZONE = 4     # texels round a dark fill that count as its own (its outline, its shading)
FILL_SHARE = 0.5  # a map line with this share of its points in a fill's zone is the fill's edge, not a panel


def fill_zone(skin, pc):
    """the dark FILLED shapes on the paint (a door handle, a badge's plate): darker than the paint by REL_DEPTH and at least
    3 texels thick (a panel gap is 1-2: an opening by 3 drops it), grown by FILL_ZONE (the lead 2026-11-26: the Corvette's
    handle came out as a thin outline - "keep handles")"""
    pl = 0.299 * pc[0] + 0.587 * pc[1] + 0.114 * pc[2]
    dark = skin.convert('L').point(lambda v: 255 if v < pl * (1 - REL_DEPTH) else 0)
    thick = dark.filter(ImageFilter.MinFilter(3)).filter(ImageFilter.MaxFilter(3))
    # only SMALL blobs are fills (the Corvette's handle with its outline: 25 texels): a long dark band is a wide panel gap (the Carrera GT's are 3
    # texels: 41 of its 59 lines were dropped as "fills")
    w, h = thick.size
    tp = thick.load()
    seen = bytearray(w * h)
    for y0 in range(h):
        for x0 in range(w):
            if seen[y0 * w + x0] or not tp[x0, y0]:
                continue
            stack, piece = [(x0, y0)], []
            seen[y0 * w + x0] = 1
            while stack:
                x, y = stack.pop()
                piece.append((x, y))
                for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1), (1, 1), (-1, -1), (1, -1), (-1, 1)):
                    nx, ny = x + dx, y + dy
                    if 0 <= nx < w and 0 <= ny < h and not seen[ny * w + nx] and tp[nx, ny]:
                        seen[ny * w + nx] = 1
                        stack.append((nx, ny))
            xs, ys = [q[0] for q in piece], [q[1] for q in piece]
            if max(max(xs) - min(xs), max(ys) - min(ys)) + 1 > FILL_MAX:
                for q in piece:
                    tp[q] = 0
    return thick.filter(ImageFilter.MaxFilter(2 * FILL_ZONE + 1))


def filled(path, zone):
    zp = zone.load()
    w, h = zone.size
    pts = []  # (along the line every half texel: a fitted line has few points)
    for (ax, ay), (bx, by) in zip(path, path[1:]):
        n = max(1, int(2 * ((bx - ax) ** 2 + (by - ay) ** 2) ** 0.5))
        pts += [(ax + (bx - ax) * i / n, ay + (by - ay) * i / n) for i in range(n)]
    pts = pts or list(path)
    inside = sum(1 for x, y in pts if zp[min(w - 1, max(0, round(x))), min(h - 1, max(0, round(y)))])
    return inside >= FILL_SHARE * len(pts)


def car_map(skins, key=None):
    """A car's panel map (the lead 2026-11-26: "make a map of each car so that the paint texture has boundaries for any color
    possible"): where its paint is and its panel lines as smoothed centre curves, from ONE reference paint - the lightest of
    the plain ones (paint area within 85 % of the largest; a livery's stripes cut it). Not every paint: a dark paint matched
    the dashboard pieces packed in the same texture (the 911's paint 7), and combining paints brought in the liveries'
    graphics. Every paint - and any colour - is then drawn from this map. key: cached in export/panel_maps/<key>.json."""
    if key:
        f = os.path.join(MAPS, key + '.json')
        if os.path.exists(f):
            import json
            d = json.load(open(f))
            return {'size': d['size'], 'paths': d['paths'], 'paint': Image.open(os.path.join(MAPS, key + '_paint.png')).convert('L')}
    found = []
    for sk in skins:
        paint, raw = detect(sk)
        area = sum(1 for v in paint.getdata() if v)
        found.append((area, paint_colour(sk.convert('RGB')), paint, raw, sk))
    biggest = max(f[0] for f in found)
    plain = [f for f in found if f[0] >= 0.85 * biggest]
    ref = max(plain, key=lambda f: sum(f[1]) if sum(f[1]) < 600 else 0)  # (the lightest, but not white: lines show on it)
    paint = ref[2]
    lines = long_only(ImageChops.multiply(ref[3], paint))
    paths = [[(round(x, 3), round(y, 3)) for x, y in fit(p)] for p in trace(lines)]
    zone = ImageChops.multiply(fill_zone(ref[4], ref[1]), ref[2].filter(ImageFilter.MaxFilter(2 * FILL_ZONE + 1)))
    paths = [p for p in paths if not filled(p, zone)]
    # crumbs: a piece under MIN_LEN texels long is no panel line (the Corvette's handle kept a 2-texel one, and the repaint round
    # it wiped the handle's end - the lead: "the doorhandle is off")
    seg = lambda p: sum(((p[i + 1][0] - p[i][0]) ** 2 + (p[i + 1][1] - p[i][1]) ** 2) ** 0.5 for i in range(len(p) - 1))
    paths = [p for p in paths if seg(p) >= MIN_LEN]
    m = {'size': list(paint.size), 'paths': [p for p in paths if len(p) >= 2], 'paint': paint}
    if key:
        import json
        os.makedirs(MAPS, exist_ok=True)
        json.dump({'size': m['size'], 'paths': m['paths']}, open(os.path.join(MAPS, key + '.json'), 'w'))
        paint.save(os.path.join(MAPS, key + '_paint.png'))
    return m


def make(skin, scale=SCALE, cmap=None):
    """skin: RGBA -> (sharp RGBA, normal RGB, groove L, the map's lines L at the original size); cmap: car_map() of its car
    (none: the skin's own)"""
    rgb, alpha = skin.convert('RGB'), skin.getchannel('A')
    w, h = rgb.size
    W, H = w * scale, h * scale
    closed_rgb = Image.merge('RGB', [closing(c) for c in rgb.split()])
    if cmap is None:
        cmap = car_map([skin])
    paint = cmap['paint']
    # the map's lines drawn at one even width LINE_W, anti-aliased (drawn at twice the size, then halved): no blobs where the
    # old line was thicker or darker (the lead 2026-11-26: "looks like a blobed line, too thick")
    from PIL import ImageDraw
    ss = scale * 2
    cov_big = Image.new('L', (w * ss, h * ss), 0)
    small = Image.new('L', (w, h), 0)
    dc, dsm = ImageDraw.Draw(cov_big), ImageDraw.Draw(small)
    width = max(1, round(LINE_W * ss))
    for path in cmap['paths']:
        pts = [((x + 0.5) * ss, (y + 0.5) * ss) for x, y in path]
        dc.line(pts, fill=255, width=width, joint='curve')
        for x, y in (pts[0], pts[-1]):  # (round ends)
            dc.ellipse((x - width / 2, y - width / 2, x + width / 2, y + width / 2), fill=255)
        dsm.line([(x + 0.5, y + 0.5) for x, y in path], fill=255)
    cover = cov_big.resize((W, H), Image.LANCZOS)
    # the map is the index of what is redrawn: only the old line's own texels (the map's lines, 2 texels round them, in the
    # paint) take the closed paint + the new line; everything else - lettering, badges, handles, the dash - is the disc's
    # texel upscaled as it is (before: every paint texel came from the closed picture, which wiped the Corvette's lettering)
    erase = ImageChops.multiply(small.filter(ImageFilter.MaxFilter(5)), paint)
    # each line a shade of the paint under it (LINE_SHADE of it), so it shows on any colour - the dark paints' gaps were a
    # few levels deep in the disc's own skins ("In other colors the lines are just gone?")
    base_up = closed_rgb.resize((W, H), Image.BICUBIC)
    shade = cover.point(lambda v: round(255 - v * (1 - LINE_SHADE)))
    lined = ImageChops.multiply(base_up, Image.merge('RGB', [shade] * 3))
    lines = small
    orig_up = rgb.resize((W, H), Image.LANCZOS)
    erase_up = erase.filter(ImageFilter.GaussianBlur(0.6)).resize((W, H), Image.BILINEAR)
    sharp = Image.composite(lined, orig_up, erase_up)
    sharp.putalpha(alpha.resize((W, H), Image.BICUBIC))
    ev = ImageMath.unsafe_eval if hasattr(ImageMath, "unsafe_eval") else ImageMath.eval
    # the groove: height = -blur(cover); its slope as a tangent-space normal (x right, y down the texture)
    height = cover.filter(ImageFilter.GaussianBlur(scale * 0.35))
    k = GROOVE_DEPTH / 8.0
    gx = height.filter(ImageFilter.Kernel((3, 3), [-1, 0, 1, -2, 0, 2, -1, 0, 1], scale=1 / k / 255 * 8, offset=128))
    gy = height.filter(ImageFilter.Kernel((3, 3), [-1, -2, -1, 0, 0, 0, 1, 2, 1], scale=1 / k / 255 * 8, offset=128))
    # PIL's Kernel leaves the image's 1-pixel rim unfiltered (the height copied: 0 = a full slope), a groove round every
    # texture edge - on a mirrored skin the car's centre line (the lead 2026-11-26: "that black line down the middle" of
    # the 911's bonnet). The rim takes its inner neighbour's slope
    for g in (gx, gy):
        w, h = g.size
        g.paste(g.crop((1, 0, 2, h)), (0, 0))
        g.paste(g.crop((w - 2, 0, w - 1, h)), (w - 1, 0))
        g.paste(g.crop((0, 1, w, 2)), (0, 0))
        g.paste(g.crop((0, h - 2, w, h - 1)), (0, h - 1))
    # n = normalize(dh/dx, dh/dy, 1) (a dip: the walls face into the gap); z from x / y
    nz = ev('convert(255 * ((1 + ((float(x) - 128) / 127.0) ** 2 + ((float(y) - 128) / 127.0) ** 2) ** -0.5 * 0.5 + 0.5), "L")', x=gx, y=gy)
    normal = Image.merge('RGB', [gx, gy, nz])
    return sharp, normal, cover, lines


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    scale = int(sys.argv[sys.argv.index('--scale') + 1]) if '--scale' in sys.argv else SCALE
    src, out = args[0], args[1]
    os.makedirs(out, exist_ok=True)
    sharp, normal, groove, lines = make(Image.open(src).convert('RGBA'), scale)
    sharp.save(os.path.join(out, 'sharp.png'))
    normal.save(os.path.join(out, 'normal.png'))
    groove.save(os.path.join(out, 'groove.png'))
    lines.save(os.path.join(out, 'lines.png'))
    print(f'{out}: {sharp.size[0]} x {sharp.size[1]}')


if __name__ == '__main__':
    main()

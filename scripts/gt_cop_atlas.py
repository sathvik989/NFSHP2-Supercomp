#!/usr/bin/env python3
"""A paintable skin for a Gran Turismo 4 car (the lead 2026-12-12: "try and see how we can add one of the GT4 cars, starting
with the jaguar XJ220" - to the police livery editor). A GT4 road car has no skin: ~45 small textures, the two sides sharing
one side-view picture, the top in others. This makes one: the body's glossy shell (the triangles GT4 draws again in its
reflection pass - the paint) laid out in five flat views (left, right, top, front, rear), each triangle in the view its
normal faces, and GT4's own textures drawn into it. build(): the car for the car viewer's livery editor (scripts/
livery_editor.py GT) - its parts in the page's axes with the shell on the new skin, and a body in NFS's axes for the roof
bar's / bumper's placing (cop_skin.BODIES). The game's side (a police car type on this body) is not made yet.
    python3 scripts/gt_cop_atlas.py jagu0004 [out.png]"""
import io
import math
import os
import sys

from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gt_viewer  # noqa: E402

SIZE = 2048


# a GT4 body's black ground: the stock skin x this (the lead 2026-12-13: x 0.11, the other cars' black, was "too black,
# revert to the previous skin")
GROUND = 30

EXPORTS = os.environ.get('NFS_EXPORTS_DIR') or os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), 'other_game_sources/exports')


def shadow(im, full=250):
    """a baked shadow's texture: dark all over (no colour above 80) and nowhere opaque (`full`: the alpha of an opaque
    texel - 250 of 255 in a dump's picture, 126 of 128 in a body file)"""
    r, g, b, a = im.convert('RGBA').split()
    # (something to see: the tail lamps' overlays are all clear in the dump)
    return 0 < a.getextrema()[1] < full and a.getextrema()[0] == 0 and max(c.getextrema()[1] for c in (r, g, b)) <= 80


def shown(part):
    """the parts of the car by day, its tail lamps off: branch 0 (always), and the day twins of GT4's day / night groups (bit 0;
    the XJ220's bonnet with its lamp covers shut), not the lit tail lamps (bit 3)"""
    b = part['branch']
    return b == 0 or (b & 1 and not b & 8)


def tris_of(part):
    P, U = part['pos'], part['uv']
    for i in range(0, len(P) // 9):
        yield [tuple(P[i * 9 + k * 3:i * 9 + k * 3 + 3]) for k in range(3)], [tuple(U[i * 6 + k * 2:i * 6 + k * 2 + 2]) for k in range(3)]


def key(p):
    return tuple(round(c, 3) for c in p)


def unfold(todo, place, free, lo, hi, depth=None, size=None):
    """every triangle its own place on the skin (the lead 2026-12-13: one question mark drawn on the XJ220's door showed in
    three places - in a flat side view the door's skin, the intake's walls behind it and the sill lie over each other):
    per view the triangles from the outside in; one that falls on texels another already has goes a layer down. Each
    layer of a view is a chart of its own (the same flat view, moved; smaller when the room asks), packed into `free`
    (x0, y0, x1, y1: the strip under the five views). Twins (GT4's dump has both windings; the day group's copies) share
    their triangle's place. -> todo with each triangle's three places"""
    from PIL import ImageChops
    G = 2  # (the test's picture: half the skin's size)
    depth = depth or {'left': lambda c: c[0], 'right': lambda c: -c[0], 'top': lambda c: -c[1], 'front': lambda c: c[2], 'rear': lambda c: -c[2]}
    size = size or (SIZE, SIZE)
    first, layers = {}, {}
    for view in ('left', 'right', 'top', 'front', 'rear'):
        mine = [e for e in todo if e[0] == view]
        mine.sort(key=lambda e: depth[view]([sum(v[k] for v in e[1]) / 3 for k in range(3)]))
        rest, layer = mine, 0
        while rest:
            occ = Image.new('L', (size[0] // G, size[1] // G), 0)
            nxt = []
            for e in rest:
                k = frozenset(key(v) for v in e[1])
                if k in first:
                    continue
                scr = [place(view, v) for v in e[1]]
                x0, y0 = int(min(q[0] for q in scr) / G), int(min(q[1] for q in scr) / G)
                x1, y1 = int(max(q[0] for q in scr) / G) + 1, int(max(q[1] for q in scr) / G) + 1
                m = Image.new('L', (x1 - x0, y1 - y0), 0)
                ImageDraw.Draw(m).polygon([(q[0] / G - x0, q[1] / G - y0) for q in scr], fill=255)
                area = m.histogram()[255]
                over = ImageChops.multiply(m, occ.crop((x0, y0, x1, y1))).histogram()[255] if area else 0
                if area >= 6 and over > 0.3 * area and layer < 6:
                    nxt.append(e)
                    continue
                occ.paste(255, (x0, y0), m)
                first[k] = (view, layer, scr)
                layers.setdefault((view, layer), []).append(scr)
            rest, layer = nxt, layer + 1
    # the lower layers: each connected piece a chart, their boxes packed on shelves in the free places (the strip under the
    # five views, the column right of them), all at one size that fits
    tri_of = {id(scr): k for k, (_v, _l, scr) in first.items()}
    charts = {}
    for (view, layer), scrs in layers.items():
        if not layer:
            continue
        parent = {}

        def find(a):
            while parent.setdefault(a, a) != a:
                parent[a] = parent[parent[a]]
                a = parent[a]
            return a
        for scr in scrs:
            vs = sorted(tri_of[id(scr)])
            for v in vs[1:]:
                parent[find(v)] = find(vs[0])
        for scr in scrs:
            charts.setdefault((view, layer, find(sorted(tri_of[id(scr)])[0])), []).append(scr)
    box = {k: (min(q[0] for s in v for q in s), min(q[1] for s in v for q in s), max(q[0] for s in v for q in s), max(q[1] for s in v for q in s))
           for k, v in charts.items()}
    move, scale = {}, 0
    for scale in (1.0, 0.85, 0.7, 0.6, 0.5, 0.42, 0.35, 0.3, 0.25, 0.2, 0.15):
        move, ok, places = {}, True, list(free)
        x, y, row = places[0][0], places[0][1], 0
        for k in sorted(box, key=lambda k: -(box[k][3] - box[k][1])):
            w, h = (box[k][2] - box[k][0]) * scale + 6, (box[k][3] - box[k][1]) * scale + 6
            while True:
                r = places[0]
                if x + w > r[2]:
                    x, y, row = r[0], y + row, 0
                if x + w <= r[2] and y + h <= r[3]:
                    break
                if len(places) == 1:
                    ok = False
                    break
                places.pop(0)
                x, y, row = places[0][0], places[0][1], 0
            if not ok:
                break
            move[k] = (x - box[k][0] * scale, y - box[k][1] * scale, scale)
            x, row = x + w, max(row, h)
        if ok:
            break
    where = {id(scr): k for k, v in charts.items() for scr in v}
    print(f'[gt cop atlas] {len(first)} triangles of their own, {sum(len(v) for v in charts.values())} of them in {len(charts)} charts under the first layer (size x {scale})')
    out = []
    for e in todo:
        view, layer, scr = first[frozenset(key(v) for v in e[1])]
        if layer:
            dx, dy, sc = move[where[id(scr)]]
            scr = [(q[0] * sc + dx, q[1] * sc + dy) for q in scr]
        out.append(e + (scr,))
    return out


def atlas(code, full=False):
    data, textures = gt_viewer.game_car(code)
    parts = [p for p in data['parts'] if shown(p)]
    # the shell: what the reflection pass (3) draws again
    shell = {frozenset(key(v) for v in t) for p in parts if p['pass'] == 3 for t, _uv in tris_of(p)}
    pts = [v for p in parts for t, _ in tris_of(p) for v in t]
    lo = [min(v[k] for v in pts) for k in range(3)]
    hi = [max(v[k] for v in pts) for k in range(3)]
    W, H, L = hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]  # GT4: x across, y up, z along
    # texels a metre (0.86 of what fills the picture: a strip under the five views is kept for the layers below)
    K = 0.86 * min((SIZE - 16) / L, (SIZE - 40) / (2 * H + W + H))
    pad = 8
    # the views' places: left side, right side, top (rows), then front and rear side by side
    rows = {'left': (pad, pad), 'right': (pad, pad * 2 + H * K), 'top': (pad, pad * 3 + 2 * H * K),
            'front': (pad, pad * 4 + 2 * H * K + W * K), 'rear': (pad * 2 + W * K, pad * 4 + 2 * H * K + W * K)}

    def place(view, v):
        x, y, z = v
        ox, oy = rows[view]
        # (GT4's showroom models: the nose at -z, the car's left at -x. Each view as seen from outside, the right way up:
        # the left side with the nose to the left, the right side with it to the right, the top with the nose to the left)
        if view == 'left':
            return ox + (z - lo[2]) * K, oy + (hi[1] - y) * K
        if view == 'right':
            return ox + (hi[2] - z) * K, oy + (hi[1] - y) * K
        if view == 'top':
            return ox + (z - lo[2]) * K, oy + (hi[0] - x) * K
        if view == 'front':
            return ox + (hi[0] - x) * K, oy + (hi[1] - y) * K
        return ox + (x - lo[0]) * K, oy + (hi[1] - y) * K

    out = Image.new('RGBA', (SIZE, SIZE), (40, 40, 60, 255))  # (alpha: GT4's reflectivity, kept for the game's body file)
    wire = Image.new('RGBA', (SIZE, SIZE), (0, 0, 0, 0))
    wd = ImageDraw.Draw(wire)
    ims = [(t if isinstance(t, Image.Image) else Image.open(io.BytesIO(t))).convert('RGBA') for t in textures]
    count = {}
    todo = []
    # (the lead 2026-12-13: "make the xj220 the same black as the rest of it, it looks like grey" - 212 triangles of body
    # colour, the roof's rails and the pillars, have no reflection layer: paint too is every triangle on a texture the
    # shell's triangles use, here GT4's flat paint texture 0)
    paint_tex = {p['tex'] for p in parts if p['pass'] == 0 for t, _uv in tris_of(p) if frozenset(key(v) for v in t) in shell}
    for p in parts:
        if p['pass'] != 0:
            continue
        for t, uv in tris_of(p):
            if frozenset(key(v) for v in t) not in shell and p['tex'] not in paint_tex:
                continue
            (ax, ay, az), (bx, by, bz), (cx, cy, cz) = t
            n = ((by - ay) * (cz - az) - (bz - az) * (cy - ay), (bz - az) * (cx - ax) - (bx - ax) * (cz - az), (bx - ax) * (cy - ay) - (by - ay) * (cx - ax))
            ln = math.sqrt(sum(c * c for c in n)) or 1
            n = [c / ln for c in n]
            # (GTPS2ModelTool's triangles come in both windings: the side by where the triangle is, not which way it winds)
            mid = [sum(v[k] for v in t) / 3 for k in range(3)]
            a = [abs(c) for c in n]
            if a[1] >= max(a[0], a[2]) * 0.9:
                view = 'top'
            elif a[0] >= a[2]:
                view = 'left' if mid[0] < (lo[0] + hi[0]) / 2 else 'right'
            else:
                view = 'front' if mid[2] < (lo[2] + hi[2]) / 2 else 'rear'
            count[view] = count.get(view, 0) + 1
            todo.append((view, t, uv, p['tex'], p))
    flat = []  # (shell triangles GT4 draws untextured - the XJ220's bonnet: the paint's colour, the skin's commonest, after the rest)
    todo = unfold(todo, place, [(pad * 2 + L * K, pad, SIZE - pad, pad * 4 + (3 * H + W) * K), (pad, pad * 5 + (3 * H + W) * K, SIZE - pad, SIZE - pad)], lo, hi)
    for view, t, uv, ti, _p, scr in todo:
        if ti < 0:
            flat.append(scr)
            continue
        im = ims[ti]
        src = [(u * im.width, v * im.height) for u, v in uv]
        x0, y0 = int(min(q[0] for q in scr)) - 1, int(min(q[1] for q in scr)) - 1
        x1, y1 = int(max(q[0] for q in scr)) + 2, int(max(q[1] for q in scr)) + 2
        (ax, ay), (bx, by), (cx, cy) = [(q[0] - x0, q[1] - y0) for q in scr]
        det = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay)
        if abs(det) < 1e-6 or x1 - x0 < 2 or y1 - y0 < 2:
            continue
        co = []
        for k in (0, 1):
            u0, u1, u2 = src[0][k], src[1][k], src[2][k]
            a_ = ((u1 - u0) * (cy - ay) - (u2 - u0) * (by - ay)) / det
            b_ = ((u2 - u0) * (bx - ax) - (u1 - u0) * (cx - ax)) / det
            co += [a_, b_, u0 - a_ * ax - b_ * ay]
        # (the texture tiled 3 x 3 round itself: coordinates past its edges)
        tile = Image.new('RGBA', (im.width * 3, im.height * 3))
        for i in range(3):
            for j in range(3):
                tile.paste(im, (i * im.width, j * im.height))
        co[2] += im.width
        co[5] += im.height
        piece = tile.transform((x1 - x0, y1 - y0), Image.AFFINE, co, Image.BILINEAR)
        mask = Image.new('L', piece.size, 0)
        ImageDraw.Draw(mask).polygon([(ax, ay), (bx, by), (cx, cy)], fill=255, outline=255)
        out.paste(piece, (x0, y0), mask)
        wd.polygon(scr, outline=(0, 255, 255, 90))
    _lay[code] = dict(todo=todo, place=place, lo=lo, hi=hi, alpha=out.getchannel('A'), K=K)
    out = out.convert('RGB')
    if flat:
        from collections import Counter
        seen = Counter(c for c in out.resize((256, 256), Image.NEAREST).get_flattened_data() if c != (40, 40, 60) and max(c) > 40)
        paint = seen.most_common(1)[0][0] if seen else (90, 90, 90)
        d = ImageDraw.Draw(out)
        for scr in flat:
            d.polygon(scr, fill=paint, outline=paint)
            wd.polygon(scr, outline=(0, 255, 255, 90))
    print(f'[gt cop atlas] {code}: {len(shell)} shell triangles, {len(todo)} of pass 0 laid out ({len(flat)} untextured) {count}, {K:.0f} texels a metre '
          f'(the car {L:.2f} x {W:.2f} x {H:.2f} m)')
    if full:
        return out, wire, data, textures, todo, shell
    return out, wire


_scale = {}


def file_scale(code):
    """the game's body file against GT4's dump (scripts/gt4_import.py writes the body at the car's real length: the XJ220
    x 0.9403)"""
    if code not in _scale:
        import struct
        d = open(os.path.join(EXPORTS, code, code + '_body3.gt3m'), 'rb').read()
        ntex, nparts = struct.unpack_from('<2I', d, 8)
        at, zs = 16, []
        for _ in range(ntex):
            w, h = struct.unpack_from('<2H', d, at)
            at += 4 + (w & 0x7FFF) * (h & 0x7FFF) * 4
        for _ in range(nparts):
            nv, ni = struct.unpack_from('<2I', d, at + 8)
            zs += [struct.unpack_from('<f', d, at + 80 + i * 36 + 8)[0] for i in range(nv)]
            at += 80 + nv * 36 + ni * 2
        data, _t = gt_viewer.game_car(code)
        vz = [z for p in data['parts'] for z in p['pos'][2::3]]
        _scale[code] = (max(zs) - min(zs)) / (max(vz) - min(vz))
    return _scale[code]


_built = {}
_lay = {}  # per code: the atlas's triangles and places (cop_body)


def build(code, name):
    """the car for the livery editor: (the viewer's data as gt_viewer.nfs_car gives it, its textures, the skin 2048 square,
    a body in NFS's axes: x forward, y left, z up)"""
    if code in _built:
        return _built[code]
    skin, _wire, data, textures, todo, shell = atlas(code, full=True)
    # (GT4's nose at -z -> the page's +x; a turn, not a mirror. At the car's REAL size, as the game's body file has it -
    # file_scale: the roof bar is placed in metres of the car the game draws)
    sc = file_scale(code)
    turn = lambda v: (-v[2], v[1], v[0])  # noqa: E731
    page = lambda v: (-v[2] * sc, v[1] * sc, v[0] * sc)  # noqa: E731
    ims = [(t if isinstance(t, Image.Image) else Image.open(io.BytesIO(t))).convert('RGBA') for t in textures]
    # the windows' surround: GT4 paints it into the glass textures in the body's colour (the XJ220's side windows, texture
    # 31: alpha 255 the frame, 219 the glass; the lead 2026-12-13: "the same black as the rest of it") - on the police car
    # as dark as the black ground (x 0.11); the paint's colour: the shell triangles' median
    rgb = skin.convert('RGB')
    mids = [rgb.getpixel((min(SIZE - 1, max(0, int(sum(q[0] for q in scr) / 3))), min(SIZE - 1, max(0, int(sum(q[1] for q in scr) / 3)))))
            for _view, _t, _uv, _ti, _p, scr in todo]
    paint = tuple(sorted(c[k] for c in mids)[len(mids) // 2] for k in range(3)) if mids else None  # (the shell triangles' median)
    for ti in sorted({p['tex'] for p in data['parts'] if shown(p) and p['pass'] == 1 and p['tex'] >= 0}):
        im = ims[ti]
        if paint is None or im.getextrema()[3][0] >= 250:
            continue
        px, n = im.load(), 0
        for y in range(im.height):
            for x in range(im.width):
                c = px[x, y]
                if c[3] >= 250 and max(abs(c[k] - paint[k]) for k in range(3)) <= 40:
                    px[x, y] = (c[0] * GROUND // 100, c[1] * GROUND // 100, c[2] * GROUND // 100, c[3])
                    n += 1
        if n:
            print(f'[gt cop atlas] {name}: texture {ti}, {n} texels of the windows\' surround in the paint\'s colour {paint} made black')
    tex_names = [f'{name}_SKIN1'] + [f'{name} texture {i}' for i in range(len(ims))]
    out_tex = [skin.resize((SIZE // 4, SIZE // 4), Image.LANCZOS).convert('RGBA')] + ims
    moved = {(id(p), frozenset(key(v) for v in t)) for _view, t, _uv, _ti, p, _scr in todo}

    def part(nm, ps, tex, glossy):
        alpha = tex >= 0 and out_tex[tex].getextrema()[3][0] < 250 and not glossy
        return {'name': nm, 'pass': 1 if alpha else 0, 'branch': 0, 'state': 1 if alpha else 0, 'tex': tex,
                'mat': [1, 1, 1, 1e-6 if glossy or not alpha else 1, 1, 1, 1, 0.0, 0.15, 0.15, 0.15, 24, 0, 0, 0, 0.0],
                'pos': [], 'nrm': [], 'uv': [], 'solid': name, 'texname': tex_names[tex] if tex >= 0 else None, 'hide': False, 'nfs': 1, 'refl': 1 if glossy else 0}

    shell_part = part(f'{name} body (the paintable skin)', 0, 0, True)
    for view, t, _uv, _ti, _p, scr in todo:
        n = None
        for v, (x, y) in zip(t, scr):
            shell_part['pos'] += page(v)
            shell_part['uv'] += (x / SIZE, y / SIZE)
        (ax, ay, az), (bx, by, bz), (cx, cy, cz) = [page(v) for v in t]
        n = ((by - ay) * (cz - az) - (bz - az) * (cy - ay), (bz - az) * (cx - ax) - (bx - ax) * (cz - az), (bx - ax) * (cy - ay) - (by - ay) * (cx - ax))
        ln = math.sqrt(sum(c * c for c in n)) or 1
        mid = [(ax + bx + cx) / 3, (ay + by + cy) / 3 - 0.5, (az + bz + cz) / 3]
        sign = 1 if sum(n[k] * mid[k] for k in range(3)) >= 0 else -1  # (outward: away from the car's middle)
        shell_part['nrm'] += [c / ln * sign for c in n] * 3
    parts, body = [shell_part], {'strips': []}
    for p in data['parts']:
        if not shown(p):
            continue
        if p['pass'] in (0, 1):  # (the body for the roof / front lines: the glass too)
            pos = [(-p['pos'][i + 2] * sc, -p['pos'][i] * sc, p['pos'][i + 1] * sc) for i in range(0, len(p['pos']), 3)]
            body['strips'].append({'pos': pos, 'tris': [(i, i + 1, i + 2) for i in range(0, len(pos), 3)], 'texture': None})
        if p['pass'] not in (0, 1):
            continue
        # (the lead 2026-12-13: "a part under the mirror that doesnt want to paint" - GT4's baked shadow of the mirror, a dark
        # blended patch over the door, texture 34: 32 x 32, colours up to 67, alpha 0 .. 199) a blended part whose texture
        # is only a dark, never opaque blob is left out of the police car: it would darken the paint under it
        if p['pass'] == 1 and p['tex'] >= 0 and shadow(ims[p['tex']]):
            continue
        q = part(p['name'], p['pass'], p['tex'] + 1 if p['tex'] >= 0 else -1, False)
        if p['pass'] == 1:
            q['pass'], q['state'] = 1, 1
        P, N, U = p['pos'], p.get('nrm') or [], p['uv']
        for i in range(len(P) // 9):
            t = [tuple(P[i * 9 + k * 3:i * 9 + k * 3 + 3]) for k in range(3)]
            if (id(p), frozenset(key(v) for v in t)) in moved:
                continue
            for k in range(3):
                q['pos'] += page(t[k])
                n = N[i * 9 + k * 3:i * 9 + k * 3 + 3] if len(N) >= i * 9 + k * 3 + 3 else [0, 1, 0]
                q['nrm'] += turn(n)
                q['uv'] += U[i * 6 + k * 2:i * 6 + k * 2 + 2]
        if q['pos']:
            parts.append(q)
    out = {'parts': parts, 'wrap': [[True, True]] * len(out_tex), 'nfs': True, 'skins': [1], 'tex_names': tex_names,
           'tex_sizes': [[SIZE // 4, SIZE // 4]] + [list(im.size) for im in ims], 'cop': name, 'noturn': True}
    data['textures'] = ims
    _built[code] = (out, out_tex, skin, body, data)
    return _built[code]


if __name__ == '__main__':
    code = sys.argv[1] if len(sys.argv) > 1 else 'jagu0004'
    path = sys.argv[2] if len(sys.argv) > 2 else code + '_atlas.png'
    im, wire = atlas(code)
    im.save(path)
    both = im.convert('RGBA')
    both.alpha_composite(wire)
    both.convert('RGB').save(path.replace('.png', '_wire.png'))


# ---- an NFS car's skin laid out again (the lead 2026-12-13: "same with the f50 and 360 spider, i only drew on the doors,
# paint ended up somewhere else": EA's skins are flat paint, so its door's texels also paint the bumpers and the car's ends -
# over 200 triangles on the F50). The new skin, 4 x the game's (2048 x 1280): the stock skin as it is in the top left corner
# at its own size (the cabin, the lamps' surrounds, every triangle that is not paint: their coordinates / 4), the painted
# shell in five flat views round it, unfolded as the GT4 cars'. The game lays the police body out the same way from
# <CAR>_COP_UV.bin (native/cop_skins.cpp relaid).
NFS_W, NFS_H = 2048, 1280
VIEWS = ('left', 'right', 'top', 'front', 'rear')
_nfs = {}


def nfs_view(t, midx):
    """the flat view a triangle belongs to (NFS's axes: x forward, y left, z up) - native/cop_skins.cpp view_of is the same"""
    (ax, ay, az), (bx, by, bz), (cx, cy, cz) = t
    n = (abs((by - ay) * (cz - az) - (bz - az) * (cy - ay)), abs((bz - az) * (cx - ax) - (bx - ax) * (cz - az)), abs((bx - ax) * (cy - ay) - (by - ay) * (cx - ax)))
    if n[2] >= 0.9 * max(n[0], n[1]):
        return 'top'
    if n[1] >= n[0]:
        return 'left' if ay + by + cy > 0 else 'right'
    return 'front' if (ax + bx + cx) / 3 > midx else 'rear'


def nfs_layout(car):
    """-> dict: K, lo, hi, rows (each view's corner), mask (the stock skin's paint texels, an L picture), tris {triangle key:
    {vertex key: (x, y) on the new skin}} for the body's painted triangles, place(view, v)"""
    if car in _nfs:
        return _nfs[car]
    import cop_skin
    from PIL import ImageFilter
    tx = cop_skin.textures()
    r = cop_skin.RECIPES[car]
    stock = cop_skin.picture(tx, car + '_SKIN1')
    cols = set(map(tuple, r['paint'])) | set(map(tuple, r['lines']))
    mask = Image.new('L', stock.size, 0)
    mp, sp = mask.load(), stock.load()
    for y in range(stock.height):
        for x in range(stock.width):
            if sp[x, y] in cols:
                mp[x, y] = 255
    mask = mask.filter(ImageFilter.MaxFilter(3))  # (badges and line ends inside the paint count as paint)
    mp = mask.load()
    b = cop_skin.body(car)
    h = tx[car + '_SKIN1'].hash
    shell = []
    for st in b['strips']:
        if st['texture'] != h:
            continue
        for tri in st['tris']:
            uv = [st['uv'][i] for i in tri]
            cu, cv = sum(u for u, _ in uv) / 3 * stock.width, sum(v for _, v in uv) / 3 * stock.height
            if 0 <= cu < stock.width and 0 <= cv < stock.height and mp[int(cu), int(cv)]:
                shell.append(([tuple(st['pos'][i]) for i in tri], uv))
    pts = [v for t, _ in shell for v in t]
    lo = [min(v[k] for v in pts) for k in range(3)]
    hi = [max(v[k] for v in pts) for k in range(3)]
    L, W, H = hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]
    pad, cw, ch = 8, stock.width + 8, stock.height + 10
    K = min((NFS_W - cw - 2 * pad) / L, (ch - 2 * pad) / H, (NFS_H - ch - 3 * pad) / (W + H), (NFS_W - 4 * pad) / (L + W))
    rows = {'right': (cw + pad, pad / 2), 'left': (pad, ch), 'top': (pad, ch + H * K + pad),
            'front': (L * K + 3 * pad, ch), 'rear': (L * K + 3 * pad, ch + H * K + pad)}

    def place(view, v):
        x, y, z = v
        ox, oy = rows[view]
        if view == 'left':   # (each as seen from outside: the nose to the left on the left side and the top)
            return ox + (hi[0] - x) * K, oy + (hi[2] - z) * K
        if view == 'right':
            return ox + (x - lo[0]) * K, oy + (hi[2] - z) * K
        if view == 'top':
            return ox + (hi[0] - x) * K, oy + (y - lo[1]) * K
        if view == 'front':
            return ox + (y - lo[1]) * K, oy + (hi[2] - z) * K
        return ox + (hi[1] - y) * K, oy + (hi[2] - z) * K

    midx = (lo[0] + hi[0]) / 2
    todo = [(nfs_view(t, midx), t, uv) for t, uv in shell]
    free = [(L * K + 3 * pad, ch + 2 * (H * K + pad), NFS_W - pad, NFS_H - pad), (cw + 2 * pad + L * K, pad, NFS_W - pad, ch - pad),
            (pad, ch + H * K + W * K + 2 * pad, L * K + pad, NFS_H - pad), (L * K + 4 * pad + W * K, ch, NFS_W - pad, ch + 2 * (H * K + pad))]
    depth = {'left': lambda c: -c[1], 'right': lambda c: c[1], 'top': lambda c: -c[2], 'front': lambda c: -c[0], 'rear': lambda c: c[0]}
    todo = unfold(todo, place, free, lo, hi, depth, (NFS_W, NFS_H))
    tris = {}
    for view, t, uv, scr in todo:
        tris.setdefault(frozenset(key(v) for v in t), ({key(v): q for v, q in zip(t, scr)}, view, t, uv, scr))
    print(f'[skin layout] {car}: {len(tris)} painted triangles of {car}_A laid out again, {K:.0f} texels a metre (the stock skin holds {len(shell)} such)')
    _nfs[car] = dict(K=K, lo=lo, hi=hi, rows=rows, mask=mask, tris=tris, place=place, midx=midx, stock=stock)
    return _nfs[car]


def nfs_bake(car, old_big, views=None):
    """a picture of the OLD layout (4 x the stock skin: a ground, a paint layer) drawn into the new one: itself at the stock
    size in the corner, each painted triangle's piece of it at the triangle's new place (`views`: only those views', no
    corner - a paint layer's doors)"""
    lay = nfs_layout(car)
    mode = old_big.mode
    out = Image.new(mode, (NFS_W, NFS_H), (9, 9, 9) if mode == 'RGB' else (0, 0, 0, 0))
    if not views:
        out.paste(old_big.resize(lay['stock'].size, Image.LANCZOS), (0, 0))
    for _vk, view, t, uv, scr in lay['tris'].values():
        if views and view not in views:
            continue
        src = [(u * old_big.width, v * old_big.height) for u, v in uv]
        x0, y0 = int(min(q[0] for q in scr)) - 1, int(min(q[1] for q in scr)) - 1
        x1, y1 = int(max(q[0] for q in scr)) + 2, int(max(q[1] for q in scr)) + 2
        (ax, ay), (bx, by), (cx, cy) = [(q[0] - x0, q[1] - y0) for q in scr]
        det = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay)
        if abs(det) < 1e-6:
            continue
        co = []
        for k in (0, 1):
            u0, u1, u2 = src[0][k], src[1][k], src[2][k]
            a_ = ((u1 - u0) * (cy - ay) - (u2 - u0) * (by - ay)) / det
            b_ = ((u2 - u0) * (bx - ax) - (u1 - u0) * (cx - ax)) / det
            co += [a_, b_, u0 - a_ * ax - b_ * ay]
        piece = old_big.transform((x1 - x0, y1 - y0), Image.AFFINE, co, Image.BILINEAR)
        m = Image.new('L', piece.size, 0)
        ImageDraw.Draw(m).polygon([(ax, ay), (bx, by), (cx, cy)], fill=255, outline=255)
        out.paste(piece, (x0, y0), m)
    return out


def nfs_uv(car, pos, uv):
    """a skin triangle's new coordinates (0..1 of the new skin) - pos: its corners in NFS's axes, uv: its stock ones:
    its own place when it is one of the body's laid-out triangles, else by the flat view it faces when its stock texels
    are paint (the lower detail bodies, the mirrors), else the stock skin's copy in the corner"""
    lay = nfs_layout(car)
    hit = lay['tris'].get(frozenset(key(v) for v in pos))
    if hit:
        return [(hit[0][key(v)][0] / NFS_W, hit[0][key(v)][1] / NFS_H) for v in pos]
    st = lay['stock']
    cu, cv = sum(u for u, _ in uv) / 3 * st.width, sum(v for _, v in uv) / 3 * st.height
    if 0 <= cu < st.width and 0 <= cv < st.height and lay['mask'].getpixel((int(cu), int(cv))):
        view = nfs_view(pos, lay['midx'])
        return [(q[0] / NFS_W, q[1] / NFS_H) for q in (lay['place'](view, v) for v in pos)]
    return [(u * st.width / NFS_W, v * st.height / NFS_H) for u, v in uv]


def nfs_move(car, x, y, rot=0.0):
    """a decal placed on the OLD layout (x, y: texels of the 4 x stock skin, rot: degrees) -> its places on the new one, one a
    side (EA's two sides share the door's texels, the right one mirrored): [(x, y, size factor, rot)]"""
    import math
    lay = nfs_layout(car)
    out = []
    for want in ('left', 'right'):
        best = None
        for _vk, view, _t, uv, scr in lay['tris'].values():
            if view != want:
                continue
            (ax, ay), (bx, by), (cx, cy) = [(u * NFS_W, v * NFS_H) for u, v in uv]
            det = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay)
            if abs(det) < 1e-6:
                continue
            l1 = ((x - ax) * (cy - ay) - (cx - ax) * (y - ay)) / det
            l2 = ((bx - ax) * (y - ay) - (x - ax) * (by - ay)) / det
            if l1 < -0.01 or l2 < -0.01 or l1 + l2 > 1.01:
                continue
            ndet = (scr[1][0] - scr[0][0]) * (scr[2][1] - scr[0][1]) - (scr[2][0] - scr[0][0]) * (scr[1][1] - scr[0][1])
            if best is None or abs(ndet) > abs(best[0]):
                best = (ndet, det, l1, l2, (ax, ay, bx, by, cx, cy), scr)
        if not best:
            continue
        ndet, det, l1, l2, (ax, ay, bx, by, cx, cy), scr = best
        nx = scr[0][0] + l1 * (scr[1][0] - scr[0][0]) + l2 * (scr[2][0] - scr[0][0])
        ny = scr[0][1] + l1 * (scr[1][1] - scr[0][1]) + l2 * (scr[2][1] - scr[0][1])
        # the decal's own x direction through the triangle's old -> new map (a mirrored map: the other way, as the game
        # turned the text on the right side)
        ex, ey = math.cos(math.radians(rot)), math.sin(math.radians(rot))
        m1 = (ex * (cy - ay) - (cx - ax) * ey) / det
        m2 = ((bx - ax) * ey - ex * (by - ay)) / det
        dx = m1 * (scr[1][0] - scr[0][0]) + m2 * (scr[2][0] - scr[0][0])
        dy = m1 * (scr[1][1] - scr[0][1]) + m2 * (scr[2][1] - scr[0][1])
        if ndet * det < 0:
            dx, dy = -dx, -dy
        out.append((nx, ny, math.sqrt(abs(ndet / det)), math.degrees(math.atan2(dy, dx))))
    return out


def nfs_uv_file(car, path):
    """<CAR>_COP_UV.bin for native/cop_skins.cpp: 'COPU', u32 2, u32 the new skin's width, height, f32 K, lo[3], hi[3], 5 x (f32 x, y) the views' corners
    (left, right, top, front, rear), u32 mask width, height, the mask's bytes (1: paint), u32 triangles, each 9 f32 (its
    corners) + 6 f32 (their places on the new skin, texels of 2048 x 1280)"""
    import struct
    lay = nfs_layout(car)
    m = lay['mask']
    with open(path, 'wb') as f:
        f.write(b'COPU' + struct.pack('<3I7f', 2, NFS_W, NFS_H, lay['K'], *lay['lo'], *lay['hi']))
        for v in VIEWS:
            f.write(struct.pack('<2f', *lay['rows'][v]))
        f.write(struct.pack('<2I', m.width, m.height) + bytes(1 if c else 0 for c in m.tobytes()))
        f.write(struct.pack('<I', len(lay['tris'])))
        for _vk, _view, t, _uv, scr in lay['tris'].values():
            f.write(struct.pack('<15f', *[c for v in t for c in v], *[c for q in scr for c in q]))


# ---- a GT4 body's police body file for the game (native/gt3_body.cpp loads it for the police type in place of the car's
# <code>_body3.gt3m): the same file (scripts/gt4_to_gtcar.py's format, version 3) with one more texture - the painted skin,
# its alpha GT4's reflectivity as the atlas laid it out - and every paint triangle of pass 0 moved onto it, in a part of its
# own right after the part it came from (same pass, branch, state, material rows: the draw order stays GT4's). A paint
# triangle: one the atlas placed (by its corners), else - the night group's twins, lamp covers up - one the reflection
# pass draws or one on a paint texture, placed by the flat view it faces. The windows' surround made black as in build().
# The paints' trailer (PNT1) is left out: a police car has one paint.
def gt_view(t, lo, hi):
    (ax, ay, az), (bx, by, bz), (cx, cy, cz) = t
    n = (abs((by - ay) * (cz - az) - (bz - az) * (cy - ay)), abs((bz - az) * (cx - ax) - (bx - ax) * (cz - az)), abs((bx - ax) * (cy - ay) - (by - ay) * (cx - ax)))
    mid = [sum(v[k] for v in t) / 3 for k in range(3)]
    if n[1] >= max(n[0], n[2]) * 0.9:
        return 'top'
    if n[0] >= n[2]:
        return 'left' if mid[0] < (lo[0] + hi[0]) / 2 else 'right'
    return 'front' if mid[2] < (lo[2] + hi[2]) / 2 else 'rear'


def cop_body(code, name, big, path, extra=None):
    """big: the painted skin (SIZE square, RGB). extra: more parts [(picture RGBA, pass, state, [(x, y, z, nx, ny, nz, u, v)
    a corner, three a triangle])] in the file's axes (the roof bar). -> a line for the log"""
    import struct
    from PIL import ImageChops
    build(code, name)
    lay = _lay[code]
    d = open(os.path.join(EXPORTS, code, code + '_body3.gt3m'), 'rb').read()
    if d[:4] != b'GT3M' or struct.unpack_from('<I', d, 4)[0] != 3:
        raise ValueError(code + '_body3.gt3m: not a version 3 body file')
    ntex, nparts = struct.unpack_from('<2I', d, 8)
    at, texs, parts = 16, [], []
    for _ in range(ntex):
        w, h = struct.unpack_from('<2H', d, at)
        n = (w & 0x7FFF) * (h & 0x7FFF) * 4
        texs.append([w, h, d[at + 4:at + 4 + n]])
        at += 4 + n
    for _ in range(nparts):
        tex, ps, br, st, nv, ni = struct.unpack_from('<iBBHII', d, at)
        rows = d[at + 16:at + 80]
        vb = d[at + 80:at + 80 + nv * 36]
        idx = struct.unpack_from(f'<{ni}H', d, at + 80 + nv * 36)
        at += 80 + nv * 36 + ni * 2
        parts.append((tex, ps, br, st, rows, vb, idx))
    # (scripts/gt4_import.py writes the body at the car's real length - the XJ220 x 0.9403 of GT4's model: the file's
    # corners back at the dump's size, where the atlas has them)
    sc = file_scale(code)
    pos = lambda vb, i: tuple(c / sc for c in struct.unpack_from('<3f', vb, i * 36))  # noqa: E731
    tri_of = lambda vb, idx, k: [pos(vb, idx[k + j]) for j in range(3)]  # noqa: E731
    places = {frozenset(key(v) for v in t): {key(v): q for v, q in zip(t, scr)} for _view, t, _uv, _ti, _p, scr in lay['todo']}
    shell = {frozenset(key(v) for v in tri_of(vb, idx, k)) for _tex, ps, _br, _st, _rows, vb, idx in parts if ps == 3 for k in range(0, len(idx) - 2, 3)}
    paint_tex = {tex for tex, ps, _br, _st, _rows, vb, idx in parts if ps == 0
                 for k in range(0, len(idx) - 2, 3) if frozenset(key(v) for v in tri_of(vb, idx, k)) in places}
    skin_tex = len(texs)
    out, own, by_view = [], 0, 0
    # (the same textures as build() leaves out, by the dump's pictures: the file's are processed - its lamp overlays are
    # all clear and would pass for shadows)
    dump_tex = _built[code][4]['textures']
    gone = {ti for ti in range(min(len(texs), len(dump_tex))) if shadow(dump_tex[ti])}
    for tex, ps, br, st, rows, vb, idx in parts:
        if ps == 1 and tex in gone:  # (a baked shadow over the paint: build())
            continue
        if ps != 0:
            out.append((tex, ps, br, st, rows, vb, idx))
            continue
        keep, verts, moved = [], bytearray(), []
        for k in range(0, len(idx) - 2, 3):
            t = tri_of(vb, idx, k)
            tk = frozenset(key(v) for v in t)
            hit = places.get(tk)
            if hit is None and (tk in shell or tex in paint_tex):
                view = gt_view(t, lay['lo'], lay['hi'])
                hit = {key(v): lay['place'](view, v) for v in t}
                by_view += 1
            elif hit is not None:
                own += 1
            if hit is None:
                keep += idx[k:k + 3]
                continue
            for j in range(3):
                i = idx[k + j]
                x, y = hit[key(t[j])]
                moved.append(len(verts) // 36)
                verts += vb[i * 36:i * 36 + 24] + struct.pack('<2f', x / SIZE, y / SIZE) + vb[i * 36 + 32:i * 36 + 36]
        if keep:
            out.append((tex, ps, br, st, rows, vb, tuple(keep)))
        for a in range(0, len(moved), 65535 // 3 * 3):  # (u16 indices: a part of at most 21845 triangles)
            n = min(len(moved) - a, 65535 // 3 * 3)
            out.append((skin_tex, ps, br, st, rows, bytes(verts[a * 36:(a + n) * 36]), tuple(range(n))))
    # the windows' surround (build()): full alpha (0x80) and the paint's colour -> black
    rgb = big.convert('RGB')
    stock = _built[code][2].convert('RGB')
    mids = [stock.getpixel((min(SIZE - 1, max(0, int(sum(q[0] for q in scr) / 3))), min(SIZE - 1, max(0, int(sum(q[1] for q in scr) / 3)))))
            for _view, _t, _uv, _ti, _p, scr in lay['todo']]
    paint = tuple(sorted(c[k] for c in mids)[len(mids) // 2] for k in range(3))
    dark = 0
    for ti in sorted({tex for tex, ps, *_ in parts if ps == 1 and tex >= 0}):
        w, h = texs[ti][0] & 0x7FFF, texs[ti][1] & 0x7FFF
        im = Image.frombytes('RGBA', (w, h), texs[ti][2])
        r, g, b, a = im.split()
        if a.getextrema()[0] >= 126:
            continue
        m = a.point(lambda v: 255 if v >= 126 else 0)
        for ch, pc in zip((r, g, b), paint):
            m = ImageChops.multiply(m, ch.point(lambda v, pc=pc: 255 if abs(v - pc) <= 40 else 0))
        if not m.getbbox():
            continue
        black = Image.merge('RGBA', (*[ch.point(lambda v: v * GROUND // 100) for ch in (r, g, b)], a))
        im.paste(black, (0, 0), m)
        texs[ti][2] = im.tobytes()
        dark += 1
    alpha = lay['alpha'].point(lambda v: (v * 128 + 127) // 255)
    texs.append([SIZE | 0x8000, SIZE | 0x8000, Image.merge('RGBA', (*rgb.split(), alpha)).tobytes()])
    for im, ps, st, corners in extra or []:
        im = im.convert('RGBA')
        r, g, b, a = im.split()
        texs.append([im.width | 0x8000, im.height | 0x8000, Image.merge('RGBA', (r, g, b, a.point(lambda v: (v * 128 + 127) // 255))).tobytes()])
        rows = struct.pack('<16f', 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 24, 0, 0, 0, 0.8)
        for a0 in range(0, len(corners), 65535 // 3 * 3):
            cs = corners[a0:a0 + 65535 // 3 * 3]
            out.append((len(texs) - 1, ps, 0, st, rows, b''.join(struct.pack('<8f4B', *c, 255, 255, 255, 255) for c in cs), tuple(range(len(cs)))))
    with open(path, 'wb') as f:
        f.write(b'GT3M' + struct.pack('<3I', 3, len(texs), len(out)))
        for w, h, px in texs:
            f.write(struct.pack('<2H', w, h) + px)
        for tex, ps, br, st, rows, vb, idx in out:
            f.write(struct.pack('<iBBHII', tex, ps, br, st, len(vb) // 36, len(idx)) + rows + vb + struct.pack(f'<{len(idx)}H', *idx))
    return (f'{os.path.basename(path)} (the body x {sc:.4f}): {own} paint triangles at their own place, {by_view} by the view they face, on the skin (texture {skin_tex}); '
            f'{len(out)} parts (GT4\'s {nparts}), {dark} window textures\' surround made black')


def bar_parts(path):
    """the roof bar's file (<CAR>_COP_BAR.bin, scripts/cop_skin.py bar: NFS's axes, on the body at its real size) as parts
    for cop_body: the lenses (picture 0, GLOBALB's COPLIGHTS) blended - pass 1, alpha test; the bulbs, the band, the push
    bar and the plate (picture 1) pass 0. Both windings. NFS (x forward, y left, z up) -> the file's (x, y, z) = (-y, z, -x)"""
    import struct
    d = open(path, 'rb').read()
    if d[:4] != b'COPB':
        return []
    _ver, npic, nstrip, _nmark = struct.unpack_from('<4I', d, 4)
    at, pics, tris = 20, [], {}
    for _ in range(npic):
        w, h = struct.unpack_from('<2I', d, at)
        pics.append(Image.frombytes('RGBA', (w, h), d[at + 8:at + 8 + w * h * 4]))
        at += 8 + w * h * 4
    for _ in range(nstrip):
        pic, _flags, _light, nv, ni = struct.unpack_from('<5I', d, at)
        vs = [struct.unpack_from('<5f4B3bB', d, at + 20 + i * 28) for i in range(nv)]
        idx = struct.unpack_from(f'<{ni}H', d, at + 20 + nv * 28)
        at += 20 + nv * 28 + ni * 2
        out = tris.setdefault(pic, [])
        for k in range(0, ni - 2, 3):
            cs = []
            for i in idx[k:k + 3]:
                x, y, z, u, v, _r, _g, _b, _a, nx, ny, nz, _0 = vs[i]
                ln = math.sqrt(nx * nx + ny * ny + nz * nz) or 1
                cs.append((-y, z, -x, -ny / ln, nz / ln, -nx / ln, u, v))
            out += cs + cs[::-1]
    return [(pics[pic], 1 if pic == 0 else 0, 1 if pic == 0 else 0, cs) for pic, cs in sorted(tris.items()) if pic < len(pics)]


# ---- decals as a layer of their own (the lead 2026-12-13: "create a new decal file that is saved seperately that applies on
# the cop car (gt4) when rendered ... that way we dont have to do texture region fixes"): a decal is a place ON THE CAR - a
# point, the way the surface faces there, a size and a turn - not texels of the skin, so the skin's seams do not cut it.
# It is drawn as the body's own triangles under it once more, in the decal's picture (the game: parts of pass 1 in the body
# file; the editor: the same triangles, scripts/gt_viewer/index.html lvDecalBuild - the same numbers there).
DECAL_DEPTH, DECAL_FACING, DECAL_LIFT = 0.15, 0.4, 0.002


def decal_facing(tris, p, n, radius):
    """the way a decal looks at the car: the surface's mean facing under it - the skin triangles whose middle is within
    `radius` of the decal's point and that face within 60 degrees of the clicked one, each by its area. (The lead,
    2026-12-13: "the decals show stretching" - a decal was laid along the ONE triangle under the click, the star's 18
    degrees off the door's side, so the rest of the door carried it slanted.) The page: lvFacing, the same numbers"""
    ln = math.sqrt(sum(c * c for c in n)) or 1
    n = [c / ln for c in n]
    acc = [0.0, 0.0, 0.0]
    for t in tris:
        c = [(t[0][k] + t[1][k] + t[2][k]) / 3 - p[k] for k in range(3)]
        if c[0] * c[0] + c[1] * c[1] + c[2] * c[2] > radius * radius:
            continue
        e1, e2 = [t[1][k] - t[0][k] for k in range(3)], [t[2][k] - t[0][k] for k in range(3)]
        g = [e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]]  # (length: twice the area)
        lg = math.sqrt(sum(c * c for c in g))
        if lg < 1e-12:
            continue
        dot = sum(g[k] * n[k] for k in range(3)) / lg
        if abs(dot) < 0.5:
            continue
        sign = 1 if dot > 0 else -1
        for k in range(3):
            acc[k] += g[k] * sign
    la = math.sqrt(sum(c * c for c in acc))
    return [c / la for c in acc] if la > 1e-9 else n


def decal_frame(n, rot):
    """the decal's right and up on the car (n: out of the surface; up: the car's up, on a face looking up the car's nose,
    +x of the page), turned `rot` degrees clockwise as seen from outside"""
    ln = math.sqrt(sum(c * c for c in n)) or 1
    n = [c / ln for c in n]
    up = (1.0, 0.0, 0.0) if abs(n[1]) > 0.9 else (0.0, 1.0, 0.0)
    r = [up[1] * n[2] - up[2] * n[1], up[2] * n[0] - up[0] * n[2], up[0] * n[1] - up[1] * n[0]]
    lr = math.sqrt(sum(c * c for c in r)) or 1
    r = [c / lr for c in r]
    u = [n[1] * r[2] - n[2] * r[1], n[2] * r[0] - n[0] * r[2], n[0] * r[1] - n[1] * r[0]]
    a = math.radians(rot)
    return n, [r[k] * math.cos(a) - u[k] * math.sin(a) for k in range(3)], [r[k] * math.sin(a) + u[k] * math.cos(a) for k in range(3)]


def decal_parts(code, name, decals, picture, per_metre):
    """decals: [{id, p, n (the page's axes, metres of the real car), scale, rot}]; picture(id) -> its RGBA picture;
    per_metre: a decal's texels a metre at scale 1. -> parts for cop_body's `extra` (the file's axes: the page's (x, y, z)
    is the file's (z, y, -x))"""
    build(code, name)
    sc = file_scale(code)
    tris = {}
    for _view, t, _uv, _ti, _p, _scr in _lay[code]['todo']:
        tris.setdefault(frozenset(key(v) for v in t), [(-v[2] * sc, v[1] * sc, v[0] * sc) for v in t])  # (the page's axes)
    out = {}
    for d in decals:
        if 'p' not in d or 'n' not in d:
            continue
        im = picture(d['id'])
        if im is None:
            continue
        w, h = im.width * d['scale'] / per_metre, im.height * d['scale'] / per_metre
        p = d['p']
        n, r, u = decal_frame(decal_facing(tris.values(), p, d['n'], 0.5 * math.hypot(w, h)), d.get('rot', 0))
        cs = out.setdefault(d['id'], (im, []))[1]
        for t in tris.values():
            e1, e2 = [t[1][k] - t[0][k] for k in range(3)], [t[2][k] - t[0][k] for k in range(3)]
            g = [e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]]
            lg = math.sqrt(sum(c * c for c in g))
            if lg < 1e-12 or abs(sum(g[k] * n[k] for k in range(3))) / lg < DECAL_FACING:
                continue
            rel = [[v[k] - p[k] for k in range(3)] for v in t]
            ab = [(sum(q[k] * r[k] for k in range(3)), sum(q[k] * u[k] for k in range(3))) for q in rel]
            if abs(sum(sum(q[k] * n[k] for k in range(3)) for q in rel) / 3) > DECAL_DEPTH:
                continue
            if max(a for a, _ in ab) < -w / 2 or min(a for a, _ in ab) > w / 2 or max(b for _, b in ab) < -h / 2 or min(b for _, b in ab) > h / 2:
                continue
            tri = []
            for v, (a, b) in zip(t, ab):
                q = [v[k] + n[k] * DECAL_LIFT for k in range(3)]
                tri.append((q[2], q[1], -q[0], n[2], n[1], -n[0], a / w + 0.5, 0.5 - b / h))
            cs += tri + tri[::-1]
    return [(im, 1, 1, cs) for im, cs in out.values() if cs]


def skin_point(code, name, x, y):
    """a place of the skin (texels of the SIZE-square picture) -> (the point on the car, the way the surface faces there) in
    the page's axes at the real size, or None: a decal placed on the skin before decals were a layer of their own"""
    build(code, name)
    sc = file_scale(code)
    lay = _lay[code]
    mid = [(lay['lo'][k] + lay['hi'][k]) / 2 for k in range(3)]
    for _view, t, _uv, _ti, _p, scr in lay['todo']:
        (ax, ay), (bx, by), (cx, cy) = scr
        det = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay)
        if abs(det) < 1e-9:
            continue
        l1 = ((x - ax) * (cy - ay) - (cx - ax) * (y - ay)) / det
        l2 = ((bx - ax) * (y - ay) - (x - ax) * (by - ay)) / det
        if l1 < 0 or l2 < 0 or l1 + l2 > 1:
            continue
        v = [t[0][k] + l1 * (t[1][k] - t[0][k]) + l2 * (t[2][k] - t[0][k]) for k in range(3)]
        e1, e2 = [t[1][k] - t[0][k] for k in range(3)], [t[2][k] - t[0][k] for k in range(3)]
        g = [e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]]
        lg = math.sqrt(sum(c * c for c in g)) or 1
        g = [c / lg for c in g]
        if sum(g[k] * (v[k] - (mid[k] if k != 1 else lay['lo'][1] + 0.3)) for k in range(3)) < 0:  # (outward: away from the car's middle)
            g = [-c for c in g]
        return [-v[2] * sc, v[1] * sc, v[0] * sc], [-g[2], g[1], g[0]]
    return None

#!/usr/bin/env python3
"""The car viewer's police livery editor (the lead 2026-12-12: "use the workbench's car viewer, implement the same functions
you have been doing. Give me a paint brush, different sizes. A text and logo placer (with size option) to place those cop
decals. A police lights picker (i think there are different models), sizer and placer along the top of the car. I will do
those manually. Make the seperate 911cop and vipercop in the list of cars we have").

The server half (scripts/gt_viewer.py serves it; the page half is in scripts/gt_viewer/index.html, "livery"):
  the police cars in the car list (code nfs_cop_<CAR>: the car's own model, its skin the editor's picture),
  /livery/<CAR>/base_<kind>.png   the ground to paint on, 4 x the game's skin: black (the car all black, panel lines sharp),
                                  made (scripts/cop_skin.py's police skin), stock (the car's own paint)
  /livery/decals.json, /livery/decal/<id>.png   EA's police decals (cut out of its four police skins, their ground clear)
  /livery/bars.json, /livery/bartex/<n>.png     the roof light bars (every car of the disc that has one), the car's roof line
  /livery/<CAR>/state.json, paint.png           what the lead saved last
  POST /livery/save                             the finished skin + the paint layer + the decals / bar:
        export/cop_skins/<CAR>_COP_SKIN1.rgba (what the game loads: native/cop_skins.cpp), _SKIN1B.rgba, _COP_SKIN1.png,
        _COP_SKIN1_big.png, _COP_BAR.bin (cop_skin.bar with the bar's model / place / size), _COP_CUTS.txt (the text decals'
        boxes: the game turns them on the car's right side), _livery.json + _livery_paint.png (the editor's own state)
Made from the disc and the lead's strokes: export/ is not in git."""
import array
import base64
import io
import json
import math
import os
import struct
import sys

from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


def assets(*parts):
    """the release disc's files: NFS_ASSETS (the release's setup: the files it took off the player's disc), else
    <ROOT>/assets/release (read when called: the setup's police step sets ROOT)"""
    return os.path.join(os.environ.get('NFS_ASSETS') or os.path.join(ROOT, 'assets', 'release'), *parts)
sys.path.insert(0, HERE)
import cop_skin  # noqa: E402

OUT = os.path.join(ROOT, 'export', 'cop_skins')
S = cop_skin.BIG
# our police cars: model car -> (car type, name)
COPS = {'DIABLO': (131, 'Lamborghini Diablo'), '911TURBO': (132, 'Porsche 911 Turbo'), 'VIPERGTS': (133, 'Dodge Viper GTS'),
        'F50': (134, 'Ferrari F50'), 'SPIDER': (135, 'Ferrari 360 Spider')}
# EA's decals: id -> (skin, box on it, name, text (turned on the right side), its ground: 'w' the door's white, 'k' black)
DECALS = {
    'lambo_star': ('LAMBOCOP_SKIN1', cop_skin.STAR, 'Star (Murcielago)', False, 'w'),
    'lambo_police': ('LAMBOCOP_SKIN1', cop_skin.POLICE, 'POLICE (Murcielago)', True, 'w'),
    'lambo_911': ('LAMBOCOP_SKIN1', cop_skin.DIAL911, '9-1-1 phone badge (Murcielago)', True, 'k'),
    'vette_shield': ('CORVETTECOP_SKIN1', (222, 109, 250, 141), 'Shield (Corvette)', False, 'w'),
    'vette_police': ('CORVETTECOP_SKIN1', (187, 143, 281, 159), 'POLICE (Corvette)', True, 'w'),
    'vette_911': ('CORVETTECOP_SKIN1', (35, 96, 75, 116), '911 big (Corvette)', True, 'k'),
    'mustang_police': ('MUSTANGCOP_SKIN1', (188, 132, 288, 162), 'POLICE slanted (Mustang)', True, 'w'),
    'mustang_shield': ('MUSTANGCOP_SKIN1', (290, 130, 322, 164), 'Shield (Mustang)', False, 'w'),
    'mustang_911': ('MUSTANGCOP_SKIN1', (34, 113, 68, 138), '9-1-1 phone badge (Mustang)', True, 'k'),
    'bmw_star': ('BMWM5COP_SKIN1', (212, 108, 254, 146), 'Star (BMW M5)', False, 'w'),
    'bmw_police': ('BMWM5COP_SKIN1', (196, 149, 284, 165), 'POLICE (BMW M5)', True, 'w'),
    'bmw_911': ('BMWM5COP_SKIN1', (46, 62, 94, 88), '9-1-1 phone badge big (BMW M5)', True, 'k'),
}
# Gran Turismo 4 bodies as police cars (the lead 2026-12-12: "one of the GT4 cars, starting with the jaguar XJ220"): no NFS
# skin - scripts/gt_cop_atlas.py makes one (512 x 512 at the game's size, both sides apart: nothing to turn on the right)
GT = {'XJ220': dict(code='jagu0004', name='Jaguar XJ220 (GT4 body; the editor only so far)')}


def gt(car):
    import gt_cop_atlas
    return gt_cop_atlas.build(GT[car]['code'], car)


for _car in GT:
    cop_skin.BODIES[_car] = (lambda c: lambda: gt(c)[3])(_car)


# the cars whose ground is a skin of their own (cop_skin: the 360 Spider's black SPIDER_SKIN5): the page cannot draw it, so their
# skin is always put together by recompose at a save
OWN_GROUND = {'SPIDER'}

# the layout of a re-laid skin (gt_cop_atlas.nfs_layout): a page opened on an older one may not save over it
LAYOUT = 2


def relaid(car):
    return bool(cop_skin.RECIPES.get(car, {}).get('relaid'))


def relaid_car(car, data, textures):
    """the viewer's NFS car with its skin laid out again (gt_cop_atlas.nfs_layout): every triangle on the skin gets its new
    coordinates"""
    import gt_cop_atlas
    for p in data['parts']:
        if p.get('texname') != car + '_SKIN1':
            continue
        P, U = p['pos'], p['uv']
        for i in range(len(P) // 9):
            pos = [(P[i * 9 + k * 3], -P[i * 9 + k * 3 + 2], P[i * 9 + k * 3 + 1]) for k in range(3)]  # (the page's -> NFS's axes)
            uv = [(U[i * 6 + k * 2], U[i * 6 + k * 2 + 1]) for k in range(3)]
            new = gt_cop_atlas.nfs_uv(car, pos, uv)
            for k in range(3):
                U[i * 6 + k * 2], U[i * 6 + k * 2 + 1] = new[k]
    data['noturn'] = True
    data['layout'] = LAYOUT
    # (a decal's first size: EA's POLICE about 0.85 m long - the decals are 4 x the stock skin's texels)
    data['decal_size'] = max(20, min(300, round(100 * 0.85 * gt_cop_atlas.nfs_layout(car)['K'] / 480)))
    return data, textures


def gt_body(car):
    """a GT4 body's police body file for the game (native/gt3_body.cpp read_body): the saved skin on the shell, the roof
    bar's parts - written whenever the skin or the bar is"""
    import gt_cop_atlas
    big = Image.open(os.path.join(OUT, car + '_COP_SKIN1_big.png')).convert('RGB')
    bar = os.path.join(OUT, car + '_COP_BAR.bin')
    extra = gt_cop_atlas.bar_parts(bar) if os.path.exists(bar) else []
    # (the decals: a layer of their own, <CAR>_COP_DECALS.json - places on the car, drawn over the body)
    f = os.path.join(OUT, car + '_COP_DECALS.json')
    if os.path.exists(f):
        def picture(i):
            if i not in DECALS:
                return None
            im = Image.open(io.BytesIO(decal(i))).convert('RGBA')
            edge = Image.new('RGBA', im.size, (0, 0, 0, 0))  # (a clear rim: the picture's edge is held past its sides)
            edge.paste(im.crop((1, 1, im.width - 1, im.height - 1)), (1, 1))
            return edge
        extra += gt_cop_atlas.decal_parts(GT[car]['code'], car, json.load(open(f)), picture, decal_k(car))
    return gt_cop_atlas.cop_body(GT[car]['code'], car, big, os.path.join(OUT, car + '_COP_BODY3.gt3m'), extra or None)


def decal_k(car):
    """a decal's texels a metre of the car at size 100 % (the skin's own: what a decal measured when it was drawn on it)"""
    import gt_cop_atlas
    gt(car)
    return gt_cop_atlas._lay[GT[car]['code']]['K'] / gt_cop_atlas.file_scale(GT[car]['code'])


def mirror(car):
    """where each place of the skin has its twin on the car's other side (the lead 2026-12-13: "the other door doesnt get
    painted automatically" - a re-laid skin has a side each): 'MIRR', u16 width, height (cells of 2 texels of the page's
    canvas), then per cell u16 x, y of the twin's texel (0xFFFF: none). Each skin triangle's twin is the triangle with the
    same corners across the car's middle; a cell inside a triangle maps through the pair."""
    key = ('mirror', car)
    if key in _c:
        return _c[key]
    import gt_viewer
    data, _tex = gt_viewer.nfs_car('nfs_cop_' + car)
    gw, gh = skin_size(car)
    W, H, C = gw * S, gh * S, 2
    w, h = W // C, H // C
    out = array.array('H', [0xFFFF]) * (w * h * 2)
    k3 = lambda v: (round(v[0], 3), round(v[1], 3), round(v[2], 3))  # noqa: E731
    tris = []
    for p in data['parts']:
        if p.get('texname') != car + '_SKIN1':
            continue
        P, U = p['pos'], p['uv']
        for i in range(len(P) // 9):
            tris.append(([k3(P[i * 9 + j * 3:i * 9 + j * 3 + 3]) for j in range(3)], [(U[i * 6 + j * 2] * w, U[i * 6 + j * 2 + 1] * h) for j in range(3)]))
    # each corner's twin: the nearest place of the skin's surface to the corner mirrored across the car's middle (a GT4
    # body's two sides are not the same triangles: 429 of the XJ220's 1482 have an exact twin), found in a grid of 8 cm
    zs = [v[2] for pos, _uv in tris for v in pos]
    mid = (min(zs) + max(zs)) / 2
    G = 0.08
    grid = {}
    for n, (pos, _uv) in enumerate(tris):
        lo = [int(math.floor(min(v[k] for v in pos) / G)) for k in range(3)]
        hi = [int(math.floor(max(v[k] for v in pos) / G)) for k in range(3)]
        for a in range(lo[0], hi[0] + 1):
            for b in range(lo[1], hi[1] + 1):
                for c in range(lo[2], hi[2] + 1):
                    grid.setdefault((a, b, c), []).append(n)

    def nearest(p):
        best = None
        cell = [int(math.floor(p[k] / G)) for k in range(3)]
        seen = set()
        for a in (-1, 0, 1):
            for b in (-1, 0, 1):
                for c in (-1, 0, 1):
                    for n in grid.get((cell[0] + a, cell[1] + b, cell[2] + c), ()):
                        if n in seen:
                            continue
                        seen.add(n)
                        A, B, C = tris[n][0]
                        ab, ac, ap = [B[k] - A[k] for k in range(3)], [C[k] - A[k] for k in range(3)], [p[k] - A[k] for k in range(3)]
                        d00, d01, d11 = sum(x * x for x in ab), sum(x * y for x, y in zip(ab, ac)), sum(x * x for x in ac)
                        d20, d21 = sum(x * y for x, y in zip(ap, ab)), sum(x * y for x, y in zip(ap, ac))
                        den = d00 * d11 - d01 * d01
                        if den < 1e-14:
                            continue
                        v, w_ = (d11 * d20 - d01 * d21) / den, (d00 * d21 - d01 * d20) / den
                        # (clamped into the triangle: near enough for a brush)
                        v, w_ = max(0.0, v), max(0.0, w_)
                        if v + w_ > 1:
                            v, w_ = v / (v + w_), w_ / (v + w_)
                        q = [A[k] + ab[k] * v + ac[k] * w_ for k in range(3)]
                        dist = sum((q[k] - p[k]) ** 2 for k in range(3))
                        if best is None or dist < best[0]:
                            uv = tris[n][1]
                            best = (dist, (uv[0][0] + (uv[1][0] - uv[0][0]) * v + (uv[2][0] - uv[0][0]) * w_, uv[0][1] + (uv[1][1] - uv[0][1]) * v + (uv[2][1] - uv[0][1]) * w_))
        return best[1] if best and best[0] < 0.05 ** 2 else None

    size = lambda t: max(math.hypot(t[a][0] - t[b][0], t[a][1] - t[b][1]) for a, b in ((0, 1), (1, 2), (2, 0)))  # noqa: E731

    def twin(pos, uv, depth):
        """a triangle's cells -> its twin's; one whose twin is not one piece (the other side's charts split it) in quarters"""
        # (asked a little inside the triangle - a corner lies on the seams of the charts round it - and carried out again)
        c = [sum(v[k] for v in pos) / 3 for k in range(3)]
        to = [nearest((c[0] + 0.7 * (x - c[0]), c[1] + 0.7 * (y - c[1]), 2 * mid - (c[2] + 0.7 * (z - c[2])))) for x, y, z in pos]
        ok = None not in to
        if ok:
            cq = (sum(q[0] for q in to) / 3, sum(q[1] for q in to) / 3)
            to = [(cq[0] + (q[0] - cq[0]) / 0.7, cq[1] + (q[1] - cq[1]) / 0.7) for q in to]
            ok = size(to) <= 3 * size(uv) + 4  # (the three twins in one chart: the mapped triangle about this one's size)
        if not ok:
            if depth >= 3 or size(uv) < 3:
                return 0
            m = [tuple((pos[a][k] + pos[b][k]) / 2 for k in range(3)) for a, b in ((0, 1), (1, 2), (2, 0))]
            mu = [((uv[a][0] + uv[b][0]) / 2, (uv[a][1] + uv[b][1]) / 2) for a, b in ((0, 1), (1, 2), (2, 0))]
            return sum(twin(pp, uu, depth + 1) for pp, uu in (((pos[0], m[0], m[2]), (uv[0], mu[0], mu[2])), ((m[0], pos[1], m[1]), (mu[0], uv[1], mu[1])),
                                                               ((m[2], m[1], pos[2]), (mu[2], mu[1], uv[2])), ((m[0], m[1], m[2]), (mu[0], mu[1], mu[2])))) and 1
        (ax, ay), (bx, by_), (cx, cy) = uv
        det = (bx - ax) * (cy - ay) - (cx - ax) * (by_ - ay)
        if abs(det) < 1e-9:
            return 0
        for yy in range(max(0, int(min(ay, by_, cy))), min(h - 1, int(max(ay, by_, cy)) + 1) + 1):
            for xx in range(max(0, int(min(ax, bx, cx))), min(w - 1, int(max(ax, bx, cx)) + 1) + 1):
                px, py = xx + 0.5, yy + 0.5
                l1 = ((px - ax) * (cy - ay) - (cx - ax) * (py - ay)) / det
                l2 = ((bx - ax) * (py - ay) - (px - ax) * (by_ - ay)) / det
                if l1 < -0.02 or l2 < -0.02 or l1 + l2 > 1.02:
                    continue
                mx = to[0][0] + l1 * (to[1][0] - to[0][0]) + l2 * (to[2][0] - to[0][0])
                my = to[0][1] + l1 * (to[1][1] - to[0][1]) + l2 * (to[2][1] - to[0][1])
                o = (yy * w + xx) * 2
                out[o], out[o + 1] = min(W - 1, max(0, int(mx * C))), min(H - 1, max(0, int(my * C)))
        return 1

    made = sum(twin(pos, uv, 0) for pos, uv in tris)
    print(f'[livery] {car}: the other side of {made} of {len(tris)} skin triangles ({w} x {h} cells)')
    _c[key] = b'MIRR' + struct.pack('<2H', w, h) + out.tobytes()
    return _c[key]


def skin_size(car):
    if car in GT:
        return gt(car)[2].width // S, gt(car)[2].height // S
    t = tx()[car + '_SKIN1']
    return t.w, t.h


def gt_car(car):
    start(car)
    data, textures = gt(car)[:2]
    data['decal_size'] = 55
    data['decal3d'], data['decal_k'] = True, decal_k(car)
    return data, textures


BAR_CARS = ['LAMBOCOP', 'CORVETTECOP', 'BMWM5COP', 'MUSTANGCOP', 'CROWNVIC']
_c = {}


def tx():
    if 'tx' not in _c:
        _c['tx'] = cop_skin.textures()
    return _c['tx']


def png(im):
    b = io.BytesIO()
    im.save(b, 'PNG')
    return b.getvalue()


def write_skin(car, big):
    """the skin's files as the game loads them (native/cop_skins.cpp made): the big picture, the game-size one, the small B"""
    gw, gh = skin_size(car)
    big.save(os.path.join(OUT, car + '_COP_SKIN1_big.png'))
    small = big.resize((gw, gh), Image.LANCZOS)
    small.save(os.path.join(OUT, car + '_COP_SKIN1.png'))
    tiny = small.resize((gw // 4, gh // 4), Image.LANCZOS)
    tiny.save(os.path.join(OUT, car + '_COP_SKIN1B.png'))
    for end, im in (('', big), ('B', tiny)):
        with open(os.path.join(OUT, f'{car}_COP_SKIN1{end}.rgba'), 'wb') as f:
            f.write(b'COPS' + struct.pack('<II', im.width, im.height) + im.convert('RGBA').tobytes())


def start(car):
    """a police car nobody made a skin for yet (painted by hand: the F50, the 360 Spider): all black, the default roof bar"""
    if os.path.exists(os.path.join(OUT, car + '_COP_SKIN1.rgba')):
        if car in GT and not os.path.exists(os.path.join(OUT, car + '_COP_BODY3.gt3m')):
            print('[livery]', gt_body(car))
        return
    os.makedirs(OUT, exist_ok=True)
    write_skin(car, Image.open(io.BytesIO(base(car, 'black'))).convert('RGB'))
    cop_skin.bar(car, tx(), os.path.join(OUT, car + '_COP_BAR.bin'))
    if car in GT:
        print('[livery]', gt_body(car))
    if relaid(car):
        import gt_cop_atlas
        gt_cop_atlas.nfs_uv_file(car, os.path.join(OUT, car + '_COP_UV.bin'))
    if car not in GT:
        cop_skin.logo(car, os.path.join(OUT, car + '_COP_LOGO.rgba'))


def cars():
    for car in COPS:
        if car + '_SKIN1' in tx():
            start(car)
    return [{'code': f'nfs_cop_{car}', 'name': f'NFS POLICE {name} (car {t}) - livery editor', 'nfs': True, 'cop': car}
            for car, (t, name) in COPS.items() if car + '_SKIN1' in tx()] + [
        {'code': f'nfs_cop_{car}', 'name': f'NFS POLICE {g["name"]} - livery editor', 'nfs': True, 'cop': car}
        for car, g in GT.items() if os.path.isdir(os.path.join(os.environ.get('NFS_EXPORTS_DIR') or os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), 'other_game_sources/exports'), 'gt4', g['code']))]


def base(car, kind):
    key = ('base', car, kind)
    if key not in _c:
        made = os.path.join(OUT, car + '_COP_SKIN1_big.png')
        if car in GT:  # (the made skin as GT4 paints it, or darkened to a black car: its lines and shading kept)
            im = gt(car)[2].convert('RGB')
            import gt_cop_atlas
            _c[key] = png(im if kind == 'stock' else im.point(lambda v: v * gt_cop_atlas.GROUND // 100))
            return _c[key]
        if kind == 'made' and os.path.exists(made) and not cop_skin.RECIPES.get(car, {}).get('manual'):  # (a hand-painted car has no made skin: its file is the saved livery itself)
            im = Image.open(made).convert('RGB')
        elif kind == 'stock':
            im = cop_skin.picture(tx(), car + '_SKIN1')
            im = im.resize((im.width * S, im.height * S), Image.BICUBIC)
        else:
            im = cop_skin.black_big(car, tx())
        if relaid(car):
            import gt_cop_atlas
            im = gt_cop_atlas.nfs_bake(car, im.convert('RGB'))
        _c[key] = png(im)
    return _c[key]


def decal(i):
    """the decal S times its size, its ground clear: what joins the box's edge in the ground's colour"""
    key = ('decal', i)
    if key not in _c:
        skin, box, _name, _text, ground = DECALS[i]
        im = cop_skin.picture(tx(), skin).crop(box).convert('RGBA')
        g = im.convert('L')
        px = g.load()
        edge = sorted([px[x, y] for x in range(im.width) for y in (0, im.height - 1)] + [px[x, y] for y in range(im.height) for x in (0, im.width - 1)])
        tone = edge[len(edge) // 2]  # (the ground's own tone: the box's edge - EA's "whites" differ, 90 .. 165)
        near = lambda v: abs(v - tone) <= 24  # noqa: E731
        seen = [[False] * im.width for _ in range(im.height)]
        todo = [(x, y) for x in range(im.width) for y in (0, im.height - 1)] + [(x, y) for y in range(im.height) for x in (0, im.width - 1)]
        while todo:
            x, y = todo.pop()
            if not (0 <= x < im.width and 0 <= y < im.height) or seen[y][x] or not near(px[x, y]):
                continue
            seen[y][x] = True
            todo += [(x + 1, y), (x - 1, y), (x, y + 1), (x, y - 1)]
        a = Image.new('L', im.size, 255)
        ap = a.load()
        for y in range(im.height):
            for x in range(im.width):
                if seen[y][x]:
                    ap[x, y] = 0
        im.putalpha(a)
        # (enlarged with its alpha premultiplied: no ground-coloured fringe)
        pre = Image.merge('RGBA', [Image.composite(c, Image.new('L', im.size, 0), a) for c in im.split()[:3]] + [a])
        big = pre.resize((im.width * S, im.height * S), Image.LANCZOS)
        out = Image.new('RGBA', big.size)
        bp, op = big.load(), out.load()
        for y in range(big.height):
            for x in range(big.width):
                pr, pg, pb, pa = bp[x, y]
                op[x, y] = (min(255, pr * 255 // pa), min(255, pg * 255 // pa), min(255, pb * 255 // pa), pa) if pa else (0, 0, 0, 0)
        _c[key] = png(out)
    return _c[key]


def decals():
    return [{'id': i, 'name': name, 'text': text, 'w': (box[2] - box[0]) * S, 'h': (box[3] - box[1]) * S}
            for i, (_skin, box, name, text, _g) in DECALS.items() if _skin in tx()]


def bars(car):
    """every bar model (its lens triangles and the bulbs / band above the roof on its own skin), about its foot's middle,
    in the page's axes (x forward, y up, z = -the game's y), and the car's roof line (x -> top z within the bar's width)"""
    import nfs_formats
    import nfs_textures
    key = ('bars', car)
    if key in _c:
        return _c[key]
    g = nfs_formats.load(assets('GLOBAL', 'GLOBALB.BUN'))
    lens = next(x for _n, ts in nfs_textures.packs(g) for x in ts if x.name == 'COPLIGHTS')
    texs = [Image.frombytes('RGBA', (lens.w, lens.h), lens.rgba())]
    models = []
    for src in BAR_CARS:
        if src + '_SKIN1' not in tx() or not os.path.exists(assets('CARS', src, 'GEOMETRY.BIN')):
            continue
        cop = cop_skin.solid(src, src + '_A')
        lt = [(st, t) for st in cop['strips'] if st['texture'] == lens.hash for t in st['tris']]
        if not lt:
            continue
        x0 = min(st['pos'][i][0] for st, t in lt for i in t)
        x1 = max(st['pos'][i][0] for st, t in lt for i in t)
        foot = min(st['pos'][i][2] for st, t in lt for i in t)
        mid = (x0 + x1) / 2
        skin = tx()[src + '_SKIN1']
        texs.append(Image.frombytes('RGBA', (skin.w, skin.h), skin.rgba()))
        parts = []
        for ti, (t, pick) in ((0, (lens, lambda z: True)), (len(texs) - 1, (skin, lambda z: z > foot + 0.02))):
            pos, uv = [], []
            for st in cop['strips']:
                if st['texture'] != t.hash:
                    continue
                for tr in st['tris']:
                    if not pick(min(st['pos'][i][2] for i in tr)):
                        continue
                    for i in tr:
                        x, y, z = st['pos'][i]
                        pos += (round(x - mid, 4), round(z - foot, 4), round(-y, 4))
                        uv += (round(st['uv'][i][0], 5), round(st['uv'][i][1], 5))
            parts.append({'tex': ti, 'pos': pos, 'uv': uv})
        models.append({'id': src, 'name': src.replace('COP', ' police').title(), 'mid': round(mid, 4), 'length': round(x1 - x0, 4), 'parts': parts})
    b = cop_skin.body(car)
    pts = [p for st in b['strips'] for p in st['pos'] if abs(p[1]) < 0.45]
    lo, hi = min(p[0] for p in pts), max(p[0] for p in pts)
    n = int((hi - lo) / 0.02) + 1
    roof = [0.0] * n
    for x, _y, z in pts:
        k = min(n - 1, int((x - lo) / 0.02))
        roof[k] = max(roof[k], z)
    for k in range(1, n):  # (a slot no vertex falls in: its neighbour's)
        if roof[k] == 0.0:
            roof[k] = roof[k - 1]
    _c[key] = ({'models': models, 'roof': {'x0': round(lo, 4), 'step': 0.02, 'z': [round(v, 4) for v in roof]},
                'default': {'source': 'LAMBOCOP', 'x': round(next((m['mid'] for m in models if m['id'] == 'LAMBOCOP'), 0.0)
                                                             + cop_skin.RECIPES.get(car, {}).get('bar_forward', 0.0), 4), 'scale': 1.0, 'lift': 0.0}},
               [png(t) for t in texs])
    return _c[key]


def bumper(car):
    """the front bumper's police parts for the page (its axes: x forward, y up, z = -the game's y): the push bar about its
    back's foot middle (shaded by its faces), the plate's size, the car's front by height, where each starts"""
    pos, col = [], []
    for box in cop_skin.push_boxes():
        for tri, n in cop_skin.box_tris(box):
            shade = 0.012 + 0.012 * n[2] + 0.006 * n[0]  # (linear light: near black, the top a little lighter)
            for x, y, z in tri:
                pos += (round(x, 4), round(z, 4), round(-y, 4))
                col += (shade, shade, shade * 1.08)
    pb = cop_skin.PLATE_BOX
    return {'push': {'pos': pos, 'col': col, 'height': cop_skin.PUSH_H},
            'plate': {'w': cop_skin.PLATE_W, 'h': cop_skin.PLATE_W * (pb[3] - pb[1]) / (pb[2] - pb[0])},
            'front': {'step': cop_skin.FRONT_STEP, 'x': [round(v, 4) for v in cop_skin.front_profile(cop_skin.body(car))]},
            'default': cop_skin.bumper_defaults(car)}


def plate():
    if 'plate' not in _c:
        im = cop_skin.picture(tx(), 'LAMBOCOP_SKIN1').crop(cop_skin.PLATE_BOX)
        _c['plate'] = png(im.resize((im.width * 4, im.height * 4), Image.LANCZOS))
    return _c['plate']


def recompose(car):
    """the saved livery put together again on today's ground (the ground changed under it: the 360 Spider's own black skin):
    the ground of its state, the paint layer, the decals as the page draws them; the skin's files rewritten"""
    st = state(car) or {}
    kind = st.get('base', 'black')
    im = Image.open(io.BytesIO(base(car, kind if kind in ('black', 'made', 'stock') else 'black'))).convert('RGBA')
    paint = os.path.join(OUT, car + '_livery_paint.png')
    if os.path.exists(paint):
        im.alpha_composite(Image.open(paint).convert('RGBA'))
    for d in st.get('decals', []):
        if d.get('id') not in DECALS or car in GT:  # (a GT body's decals: a layer of their own, not on the skin)
            continue
        dec = Image.open(io.BytesIO(decal(d['id'])))
        dec = dec.resize((max(1, round(dec.width * d['scale'])), max(1, round(dec.height * d['scale']))), Image.LANCZOS)
        if d.get('rot'):
            dec = dec.rotate(-d['rot'], expand=True, resample=Image.BICUBIC)  # (the page turns clockwise)
        im.alpha_composite(dec, (round(d['x'] - dec.width / 2), round(d['y'] - dec.height / 2)))
    write_skin(car, im.convert('RGB'))
    return im


def state(car):
    f = os.path.join(OUT, car + '_livery.json')
    st = json.load(open(f)) if os.path.exists(f) else None
    if st and car in GT:  # (decals placed on the skin before they were a layer of their own: their place on the car)
        import gt_cop_atlas
        for d in st.get('decals', []):
            if 'p' not in d:
                hit = gt_cop_atlas.skin_point(GT[car]['code'], car, d['x'], d['y'])
                if hit:
                    d['p'], d['n'] = hit
    return st


def save(body):
    car = str(body.get('car', ''))
    if car not in COPS and car not in GT:
        raise ValueError('not one of our police cars: ' + car)
    os.makedirs(OUT, exist_ok=True)

    def picture(key):
        d = body.get(key, '')
        if not d.startswith('data:image/png;base64,'):
            return None
        return Image.open(io.BytesIO(base64.b64decode(d.split(',', 1)[1])))

    if relaid(car) and (body.get('state') or {}).get('layout') != LAYOUT:
        raise ValueError('this page still has the old skin layout of the ' + car + ': reload the Car viewer tab (your saved livery is already moved to the new one), then paint and save')
    big = picture('skin')
    gw, gh = skin_size(car)
    if big is None or big.size != (gw * S, gh * S):
        raise ValueError(f'the skin picture must be {gw * S} x {gh * S}')
    big = big.convert('RGB')
    write_skin(car, big)
    paint = picture('paint')
    if paint is not None:
        paint.save(os.path.join(OUT, car + '_livery_paint.png'))
    st = body.get('state') or {}
    json.dump(st, open(os.path.join(OUT, car + '_livery.json'), 'w'), indent=1)
    # the text decals' boxes on the game's skin (a texel wider): turned on the right side (cop_skins.cpp cut)
    cuts = []
    for d in st.get('decals', []):
        if d.get('id') in DECALS and car not in GT and not relaid(car):  # (every decal, the stars too: the lead 2026-12-12 "flip the decals on the other side")
            cuts.append((d['box'][0] / S - 1, d['box'][1] / S - 1, d['box'][2] / S + 1, d['box'][3] / S + 1))
    with open(os.path.join(OUT, car + '_COP_CUTS.txt'), 'w') as f:
        f.write('# u0 v0 u1 v1 on the %d x %d skin: the decals (scripts/livery_editor.py)\n' % (gw, gh))
        f.writelines('%.2f %.2f %.2f %.2f\n' % c for c in cuts)
    if relaid(car):
        import gt_cop_atlas
        gt_cop_atlas.nfs_uv_file(car, os.path.join(OUT, car + '_COP_UV.bin'))
    bar = st.get('bar') or {}
    opts = {k: bar[k] for k in ('source', 'x', 'scale', 'lift') if k in bar}
    opts.update({k: st[k] for k in ('push', 'plate') if isinstance(st.get(k), dict)})
    cop_skin.bar(car, tx(), os.path.join(OUT, car + '_COP_BAR.bin'), opts)
    if car in GT:
        json.dump([{k: d[k] for k in ('id', 'p', 'n', 'scale', 'rot') if k in d} for d in st.get('decals', []) if 'p' in d],
                  open(os.path.join(OUT, car + '_COP_DECALS.json'), 'w'), indent=1)
        print('[livery]', gt_body(car))
    for k in [k for k in _c if k[:2] == ('base', car)]:
        del _c[k]
    # (2026-12-25, the lead: the 360 Spider's cop skin black in the game - "the second time"): the page cannot draw a car whose
    # ground is its own skin (the 360: SPIDER_SKIN5) and sent an all-black picture (the save of 2026-12-22 22:27). Such a car's skin is
    # always put together here from what was just saved (recompose: the ground, the paint layer, the decals), and so is any car
    # whose picture came in all black
    if car in OWN_GROUND or max(hi for _lo, hi in big.getextrema()) == 0:
        recompose(car)
        print('[livery] %s: the skin put together from the saved livery (its own ground / the page\'s picture was all black)' % car)
    return f'saved: {car}_COP_SKIN1.rgba ({big.width} x {big.height}), the roof bar ({opts.get("source", "LAMBOCOP")}), {len(cuts)} text boxes - the game shows it at its next start'

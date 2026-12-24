#!/usr/bin/env python3
"""A police skin for a car that has none (the lead 2026-12-12: "make one for any car. Lets start with the diablo"), in the
style of EA's own (LAMBOCOP_SKIN1: the ones with POLICE on the door; the SKIN2s without it are regional and not used):
the car's own skin with its paint turned black, the door white, and the star and POLICE taken from the Lamborghini cop's
skin onto the door.

How EA's cop skins are built (release CARS/TEXTURES.BIN): <CAR>_SKIN1 512 x 320, 16 colours (PSMT4) + <CAR>_SKIN1B
128 x 80; black (9, 9, 9), the door "white" (165, 165, 165), panel lines (0, 0, 0). Both sides of a car share one side
strip of the skin (the right side mirrored), so EA's cop MODELS cut a rectangle round POLICE on the right side and turn
its texture coordinates (LAMBOCOP: 17 triangles run the other way); a car without that cut shows POLICE mirrored on its
right side.

    cop_skin.py DIABLO          -> export/cop_skins/DIABLO_COP_SKIN1.png / _SKIN1B.png + a preview of both sides
The recipes (RECIPES): the paint's colours in the car's skin 1, the door's outline on the skin (its panel lines), where
the star and POLICE go. Made from the disc: never in git."""
import math
import os
import struct
import sys

from PIL import Image, ImageChops, ImageDraw, ImageFilter

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


def assets(*parts):
    """the release disc's files: NFS_ASSETS (the release's setup: the files it took off the player's disc), else
    <ROOT>/assets/release (read when called: the setup's police step sets ROOT)"""
    return os.path.join(os.environ.get('NFS_ASSETS') or os.path.join(ROOT, 'assets', 'release'), *parts)
sys.path.insert(0, HERE)
import nfs_formats  # noqa: E402
import nfs_models  # noqa: E402
import nfs_textures  # noqa: E402

BLACK, WHITE, LINE = (9, 9, 9), (165, 165, 165), (0, 0, 0)
# the Lamborghini cop's decals on its skin: (left, top, right, bottom)
STAR, POLICE, DIAL911 = (205, 118, 241, 150), (172, 152, 292, 170), (87, 157, 138, 193)

# EA's police styles (the lead 2026-12-12, for the Porsche 911 Turbo and the Dodge Viper: "Corvette style for both"): whose
# skin the decals come from, its white, the decals' boxes on it, whether the roof is white too
STYLES = {
    'LAMBOCOP': dict(white=(165, 165, 165), star=STAR, police=POLICE, dial911=DIAL911, roof=False),
    'CORVETTECOP': dict(white=(131, 131, 131), star=(222, 109, 250, 141), police=(187, 143, 281, 159), dial911=(35, 96, 75, 116), roof=True),
}

RECIPES = {
    'DIABLO': dict(
        paint=[(118, 91, 20)], lines=[(88, 67, 16), (62, 50, 18)],
        # the door: its front line, the sill line, its rear line (the skin's panel lines), closed along the belt line
        # (the lead 2026-12-12, from EA's film of a Diablo cop: "the white decal extends all the way down, with the logos a
        # little lower. the police text sits at that curvature that the car has" - the white runs past the sill line to the
        # body's lower edge, POLICE on the band under the crease, in front of the side intake)
        # the white: the DOOR, filled from `seed` out to the door's own panel lines on the skin (the lead: not the front fender,
        # no spill past the door's rear cut line) inside `door` (a loose outline: only its top edge, the window line, is an
        # edge of the white), and the band under the door (`band`: between the door's two ends, down to the body's lower edge)
        door=[(119, 131), (118, 134), (127, 141), (135, 149), (144, 158), (148, 166), (150, 177), (151, 185), (226, 178.5),
              (288, 178), (288.6, 170), (289.6, 163), (292, 151), (294, 142), (294, 134), (291, 126), (288, 122)], seed=(220, 150),
        # (the lead's marks 2026-12-12) the band's front end carries the door's front cut line on down and back (a black
        # margin to the wheel arch, whose lip the door's lower corner touches), its rear end under the door's rear cut line
        band=[(153, 170), (153, 183), (160, 206), (289, 206), (289, 177), (287, 170)],
        bar_forward=0.42,  # the roof bar moved this far forward of its place on the Lamborghini cop (the lead: it sat at the rear of the roof)
        star=(203, 146, 0.70), police=(170, 183, 0.755),  # POLICE centred under the star (the lead: "inline", 111 % of 0.68)
        dial911=(456, 121, 0.62)),  # on the rear fender BEHIND the rear wheel (the lead: "dont miss it", "shift it further back")  # (left, top, scale of the Lamborghini's)
    # Corvette style (first versions 2026-12-12): the door white inside its own panel lines (no `seed`: `door` is the exact
    # outline, open at the top where the side's mapping ends), the roof white (found from the model: STYLES roof), the shield
    # above POLICE on the door, the big 911 on the rear fender
    '911TURBO': dict(
        style='CORVETTECOP', paint=[(98, 98, 106)], lines=[(65, 65, 74), (74, 74, 82)],
        door=[(190, 100), (189, 110), (180, 117), (173, 124), (171, 135), (172, 150), (174, 165), (177, 180), (298, 180), (305, 177),
              (310, 170), (318, 158), (325, 145), (329, 133), (328, 122), (323, 112), (320, 108), (320, 100)],
        # (the lead's marks 2026-12-12: the roof's white back to where the rear window starts; the 911 a bit further back)
        roof_drop=0.16, star=(236, 116, 0.9), police=(203, 147, 1.0), dial911=(420, 108, 0.8)),  # (the lead's box 2026-12-12: higher and further back, a little smaller)
    'VIPERGTS': dict(
        style='CORVETTECOP', paint=[(74, 0, 8), (49, 0, 8), (90, 90, 90)], lines=[],  # (90: the GTS's two stripes)
        door=[(257, 99), (257, 118), (240, 123), (225, 131), (214, 138), (212, 141), (212, 168), (323, 168), (330, 150), (340, 125),
              (349, 99)],
        star=(268, 112, 0.8), police=(224, 140, 1.0), dial911=(406, 106, 0.7)),  # (the lead's box 2026-12-12: higher, smaller, its front end further forward; 106: rows above are off the body's mapping, the text's top was cut)
    # (the lead 2026-12-12: "now add the ferrari f50 and the 360 spider to do their livery") painted by hand in the car
    # viewer's livery editor: only the colours of the body's paint and panel lines on the stock skin (-> the all-black ground)
    # (relaid: their skin laid out again so that no two panels share texels - scripts/gt_cop_atlas.py nfs_layout)
    'F50': dict(style='LAMBOCOP', manual=True, relaid=True, paint=[(118, 88, 10)], lines=[(87, 64, 8), (112, 80, 8), (56, 42, 6)]),
    # (the lead: "change the base skin to its actual black skin, the one currently has all artifacts like the door seperation
    # lines being spotty": the 360 Spider's own black paint, SPIDER_SKIN5, is the ground)
    'SPIDER': dict(style='CORVETTECOP', manual=True, relaid=True, black_skin=5, paint=[(70, 70, 88)], lines=[(55, 55, 68)]),
}


def textures():
    d = nfs_formats.load(assets('CARS', 'TEXTURES.BIN'))
    return {x.name: x for _n, ts in nfs_textures.packs(d) for x in ts}


def picture(tx, name):
    x = tx[name]
    return Image.frombytes('RGBA', (x.w, x.h), x.rgba()).convert('RGB')


def along_map(car, tx, size):
    """skin texel -> where along the car (model x) the body's left side puts it (the side strip's triangles)"""
    h = tx[car + '_SKIN1'].hash
    out = {}
    for st in body(car)['strips']:
        if st['texture'] != h:
            continue
        for t in st['tris']:
            if sum(st['pos'][i][1] for i in t) <= 0 or abs(sum(st['nrm'][i][1] for i in t)) / 3 / 127 <= 0.25:
                continue
            (ax, ay), (bx, by), (cx, cy) = [(st['uv'][i][0] * size[0], st['uv'][i][1] * size[1]) for i in t]
            xs = [st['pos'][i][0] for i in t]
            det = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay)
            if abs(det) < 1e-9:
                continue
            for y in range(max(0, int(min(ay, by, cy)) - 1), min(size[1], int(max(ay, by, cy)) + 2)):
                for x in range(max(0, int(min(ax, bx, cx)) - 1), min(size[0], int(max(ax, bx, cx)) + 2)):
                    px, py = x + 0.5, y + 0.5
                    u = ((px - ax) * (cy - ay) - (cx - ax) * (py - ay)) / det
                    v = ((bx - ax) * (py - ay) - (px - ax) * (by - ay)) / det
                    if u >= -0.02 and v >= -0.02 and u + v <= 1.02:
                        out[(x, y)] = xs[0] + u * (xs[1] - xs[0]) + v * (xs[2] - xs[0])
    return out


def black_big(car, tx):
    """the car all black at the big size, its panel lines sharp: the livery editor's ground (scripts/livery_editor.py)"""
    r = RECIPES[car]
    if r.get('black_skin'):  # (the car's own black paint, enlarged)
        own = picture(tx, f"{car}_SKIN{r['black_skin']}")
        return own.resize((own.width * BIG, own.height * BIG), Image.BICUBIC)
    skin = picture(tx, car + '_SKIN1')
    px = skin.load()
    for y in range(skin.height):
        for x in range(skin.width):
            if px[x, y] in r['paint']:
                px[x, y] = BLACK
            elif px[x, y] in r['lines']:
                px[x, y] = LINE
    return big_skin(skin, Image.new('L', skin.size, 0), None, r, STYLES[r.get('style', 'LAMBOCOP')], decals=False)


def roof_mask(car, tx, size, S=1, drop=0.10):
    """the skin texels of the car's roof panel (x S): the body's upward triangles near its top"""
    h = tx[car + '_SKIN1'].hash
    b = body(car)
    top = max(p[2] for st in b['strips'] if st['texture'] == h for p in st['pos'])
    out = Image.new('L', (size[0] * S, size[1] * S), 0)
    d = ImageDraw.Draw(out)
    for st in b['strips']:
        if st['texture'] != h:
            continue
        for t in st['tris']:
            if sum(st['nrm'][i][2] for i in t) / 3 / 127 > 0.6 and min(st['pos'][i][2] for i in t) > top - drop:
                d.polygon([(st['uv'][i][0] * out.width, st['uv'][i][1] * out.height) for i in t], fill=255, outline=255)
    # (texels between the roof's triangles that no triangle uses - the 911's skin has such a gap - closed)
    return out.filter(ImageFilter.MaxFilter(13)).filter(ImageFilter.MinFilter(13))


def make(car, tx):
    global WHITE
    r = RECIPES[car]
    style = STYLES[r.get('style', 'LAMBOCOP')]
    WHITE = style['white']
    skin, cop = picture(tx, car + '_SKIN1'), picture(tx, r.get('style', 'LAMBOCOP') + '_SKIN1')
    px = skin.load()
    for y in range(skin.height):
        for x in range(skin.width):
            if px[x, y] in r['paint']:
                px[x, y] = BLACK
            elif px[x, y] in r['lines']:
                px[x, y] = LINE
    base = skin.copy()  # (black paint and panel lines only: the big picture's ground)
    loose = Image.new('L', skin.size, 0)
    ImageDraw.Draw(loose).polygon(r['door'], fill=255)
    lm = loose.load()
    fill = Image.new('L', skin.size, 0)  # 0: may be filled, 128: a wall (a panel line, outside the loose outline)
    fm = fill.load()
    for y in range(skin.height):
        for x in range(skin.width):
            if not lm[x, y] or px[x, y] == LINE:
                fm[x, y] = 128
    for a, b in r.get('walls', []):
        ImageDraw.Draw(fill).line([a, b], fill=128)
    if 'seed' in r:
        ImageDraw.floodfill(fill, r['seed'], 255)  # (4-connected: a one-texel line stops it)
        door = fill.point(lambda v: 255 if v == 255 else 0)
    else:
        door = loose.copy()
    band = Image.new('L', skin.size, 0)
    if 'band' in r:
        ImageDraw.Draw(band).polygon(r['band'], fill=255)
    if 'band_ends' in r:
        along = along_map(car, tx, skin.size)
        ends = sorted(along[(x, y)] for x, y in r['band_ends'])
        bm = band.load()
        for y in range(skin.height):
            for x in range(skin.width):
                if bm[x, y] and not (ends[0] <= along.get((x, y), 1e9) <= ends[1]):
                    bm[x, y] = 0
    door = ImageChops.lighter(door, band)
    # only on the body's outer side: what faces sideways (the side intake's inside, the sill's underside stay black)
    side = Image.new('L', skin.size, 0)
    ds = ImageDraw.Draw(side)
    h = tx[car + '_SKIN1'].hash
    for st in body(car)['strips']:
        if st['texture'] != h:
            continue
        for t in st['tris']:
            if abs(sum(st['nrm'][i][1] for i in t)) / 3 / 127 > 0.25:  # (the crease under the door leans well over)
                ds.polygon([(st['uv'][i][0] * skin.width, st['uv'][i][1] * skin.height) for i in t], fill=255, outline=255)
    door = ImageChops.multiply(door, side)
    # not where the car's two ends use the same texels (the lead's R1s 2026-12-12: white streaks on the ledge above the
    # Diablo's taillights - its rear end's triangles, strips 75 / 88 of DIABLO_A, take the rows under the door's band)
    ends = Image.new('L', skin.size, 0)
    de = ImageDraw.Draw(ends)
    reach = r.get('white_reach', 1.5)  # (m from the middle: the white stays between the wheels)
    for st in body(car)['strips']:
        if st['texture'] != h:
            continue
        for t in st['tris']:
            if abs(sum(st['pos'][i][0] for i in t) / 3) > reach:
                de.polygon([(st['uv'][i][0] * skin.width, st['uv'][i][1] * skin.height) for i in t], fill=255, outline=255)
    if style['roof']:
        door = ImageChops.lighter(door, roof_mask(car, tx, skin.size, drop=r.get('roof_drop', 0.10)))
    door = ImageChops.subtract(door, ends)
    dm = door.load()
    big = big_skin(base, door, cop, r, style)
    for y in range(skin.height):
        for x in range(skin.width):
            if dm[x, y] and px[x, y] == BLACK:
                px[x, y] = WHITE
            elif dm[x, y] and px[x, y] == LINE:
                px[x, y] = (120, 120, 120)  # (a panel line on the white: grey, as EA's doors have them; black read as a crack)
    for box, (left, top, k) in ((style['star'], r['star']), (style['police'], r['police']), (style['dial911'], r['dial911'])):
        d = cop.crop(box)
        d = d.resize((round(d.width * k), round(d.height * k)), Image.LANCZOS)
        skin.paste(d, (left, top))
    # the game's skins are 16 colours
    # 12 colours for the car, 4 kept for the decals (the star's gold is too few texels to win a place by itself)
    keep = [BLACK, WHITE, (132, 116, 49), (101, 92, 69)]
    cuts = []
    base = skin.quantize(12, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE).getpalette()[:36]
    pal = Image.new('P', (1, 1))
    pal.putpalette((base + [c for k in keep for c in k]) * 16)
    return skin.quantize(palette=pal, dither=Image.Dither.NONE).convert('RGB'), big


BIG = 4  # the big picture: this many texels a texel of the game's skin


def big_skin(base, door, cop, r, style, S=BIG, decals=True):
    """The police skin at S times the game's size (the lead 2026-12-12: "the white decal has blocky edges, low quality"): the
    black car enlarged smoothly, the white laid on through the door's mask enlarged and smoothed (its stair steps become
    straight slanted edges, anti-aliased), the panel lines drawn again over it (grey on the white), EA's star, POLICE and
    911 enlarged smoothly. Full colour (the renderer takes it as it is: native/cop_skins.cpp made)."""
    size = (base.width * S, base.height * S)
    bp, dm = base.load(), door.load()
    line = Image.new('L', base.size, 0)
    lp = line.load()
    closed = door.copy()
    cp = closed.load()
    for y in range(1, base.height - 1):
        for x in range(1, base.width - 1):
            if bp[x, y] == LINE:
                lp[x, y] = 255
                # (a panel line inside the white: no hole in the mask - the line is drawn over the white below)
                if (dm[x - 1, y] and dm[x + 1, y]) or (dm[x, y - 1] and dm[x, y + 1]):
                    cp[x, y] = 255
    ground = base.copy()
    gp = ground.load()
    for y in range(base.height):
        for x in range(base.width):
            if lp[x, y]:
                gp[x, y] = BLACK  # (the lines come back sharp below)
    out = ground.resize(size, Image.BICUBIC)
    m = closed.resize(size, Image.BICUBIC).filter(ImageFilter.GaussianBlur(S * 2.2))
    m = m.point(lambda v: max(0, min(255, round((v - 128) * 6 + 128))))
    out = Image.composite(Image.new('RGB', size, WHITE), out, m)
    lines = line.resize(size, Image.BICUBIC)
    ink = Image.composite(Image.new('RGB', size, (120, 120, 120)), Image.new('RGB', size, LINE), m)
    out = Image.composite(ink, out, lines)
    for box, (left, top, k) in ((style['star'], r['star']), (style['police'], r['police']), (style['dial911'], r['dial911'])) if decals else ():
        d = cop.crop(box)
        w, h = round(d.width * k), round(d.height * k)
        out.paste(d.resize((w * S, h * S), Image.LANCZOS), (left * S, top * S))
    return out


# (a car that is not an NFS model - a Gran Turismo 4 body, scripts/gt_cop_atlas.py: its body in NFS's axes, by name)
BODIES = {}


def body(car):
    if car in BODIES:
        return BODIES[car]()
    d = nfs_formats.load(assets('CARS', car, 'GEOMETRY.BIN'))
    for s in nfs_models.solids(d):
        try:
            x = nfs_models.decode_solid(d, s)
        except Exception:
            continue
        if x['name'] == car + '_A':
            return x


COP_LIGHTS = (0x1E4150B4, 0xE662C161, 0xB4348DBA)  # the roof lights' position markers: red, blue, white


def solid(car, name):
    d = nfs_formats.load(assets('CARS', car, 'GEOMETRY.BIN'))
    for s in nfs_models.solids(d):
        try:
            x = nfs_models.decode_solid(d, s)
        except Exception:
            continue
        if x['name'] == name:
            return x


def roof_top(x, x0, x1):
    """the roof's height over x0 .. x1 - as the livery editor's page has it (livery_editor.bars' profile, lvRoof): the body's
    points within 0.45 m of the middle in 2 cm slots, a slot no point falls in takes its neighbour's (the lead's XJ220 save
    2026-12-13 failed here: a 0.71 x bar over the glass roof, no point of the body between its ends)"""
    pts = [p for st in x['strips'] for p in st['pos'] if abs(p[1]) < 0.45]
    lo, hi = min(p[0] for p in pts), max(p[0] for p in pts)
    n = int((hi - lo) / 0.02) + 1
    roof = [0.0] * n
    for px, _y, z in pts:
        k = min(n - 1, int((px - lo) / 0.02))
        roof[k] = max(roof[k], z)
    for k in range(1, n):
        if roof[k] == 0.0:
            roof[k] = roof[k - 1]
    k0, k1 = max(0, int(math.floor((x0 - lo) / 0.02))), min(n - 1, int(math.ceil((x1 - lo) / 0.02)))
    return max(roof[k0:k1 + 1] or [roof[min(n - 1, max(0, k0))]])


# ---- the front bumper's police parts (the lead 2026-12-12: "could you add the police bumper, placement options just like the
# light bar"; no police car of the disc has a push bumper - its only police thing on a bumper is the Murcielago cop's POLICE
# plate, the door's word on the skin - so, the lead: "Both"): a push bar of our own (boxes) and that POLICE plate, each set
# against the car's front at a height, a distance forward and a size. They ride in the roof bar's file as more strips on its
# second picture (the source cop's skin: the rows under its 320 are free - the plate and a dark patch go there).
PLATE_BOX = (170, 149, 293, 173)  # POLICE and the white round it on LAMBOCOP_SKIN1
PLATE_W = 0.50  # m at size 1 (its height by the picture's shape)
PUSH_H = 0.42  # the push bar's height at size 1
FRONT_STEP = 0.02


def push_boxes():
    """the push bar at size 1, about its back's foot middle: boxes (x0, x1, y0, y1, z0, z1), x forward, z up"""
    b = []
    for side in (-1, 1):
        b.append((0.0, 0.05, side * 0.30 - 0.025, side * 0.30 + 0.025, 0.0, PUSH_H))  # the uprights
        b.append((0.0, 0.035, side * 0.30 - 0.02, side * 0.30 + 0.02, 0.10, 0.34))  # (their rubber strips' place, flush)
    b.append((0.01, 0.05, -0.43, 0.43, 0.33, 0.38))  # the top rail
    b.append((0.01, 0.05, -0.30, 0.30, 0.12, 0.17))  # the lower rail
    return b


def box_tris(box):
    """a box's 12 triangles as (three corners, the face's normal)"""
    x0, x1, y0, y1, z0, z1 = box
    c = lambda i, j, k: ((x0, x1)[i], (y0, y1)[j], (z0, z1)[k])  # noqa: E731
    faces = (((1, 0, 0), (1, 1, 0), (1, 1, 1), (1, 0, 1), (1, 0, 0)), ((0, 0, 0), (0, 0, 1), (0, 1, 1), (0, 1, 0), (-1, 0, 0)),
             ((0, 1, 0), (0, 1, 1), (1, 1, 1), (1, 1, 0), (0, 1, 0)), ((0, 0, 0), (1, 0, 0), (1, 0, 1), (0, 0, 1), (0, -1, 0)),
             ((0, 0, 1), (1, 0, 1), (1, 1, 1), (0, 1, 1), (0, 0, 1)), ((0, 0, 0), (0, 1, 0), (1, 1, 0), (1, 0, 0), (0, 0, -1)))
    out = []
    for a, b, d, e, n in faces:
        out += [((c(*a), c(*b), c(*d)), n), ((c(*a), c(*d), c(*e)), n)]
    return out


def front_profile(b, half=0.3):
    """the car's front by height: the furthest x of the body's skin within `half` of the middle, per FRONT_STEP of z
    (points across every triangle, not only its corners; a height nothing reaches takes the one under it)"""
    pts = []
    for st in b['strips']:
        for t in st['tris']:
            a, c, d = (st['pos'][i] for i in t)
            if max(a[0], c[0], d[0]) <= 0:
                continue
            for i in range(9):
                for j in range(9 - i):
                    u, v = i / 8, j / 8
                    pts.append(tuple(a[k] * (1 - u - v) + c[k] * u + d[k] * v for k in range(3)))
    pts = [p for p in pts if abs(p[1]) < half]
    n = int(max(p[2] for p in pts) / FRONT_STEP) + 1
    prof = [0.0] * n
    for x, _y, z in pts:
        k = min(n - 1, max(0, int(z / FRONT_STEP)))
        prof[k] = max(prof[k], x)
    for k in range(1, n):
        if prof[k] == 0.0:
            prof[k] = prof[k - 1]
    return prof


def front_x(prof, z0, z1):
    """the front between two heights (a step more each way): the page's lvFront is the same"""
    k0, k1 = max(0, int(z0 / FRONT_STEP) - 1), min(len(prof) - 1, int(z1 / FRONT_STEP) + 1)
    return max(prof[k0:k1 + 1] or [max(prof)])


def bumper_defaults(car):
    prof = front_profile(body(car))
    nose = max(range(len(prof)), key=lambda k: prof[k]) * FRONT_STEP  # the height of the car's foremost point
    return {'push': {'on': False, 'x': 0.0, 'z': round(max(0.10, nose - 0.2), 3), 'scale': 1.0},
            'plate': {'on': False, 'x': 0.004, 'z': round(max(0.15, nose), 3), 'scale': 1.0}}


def bumper_tris(car, opts):
    """the placed parts: [(kind, [(corner, normal, uv in the part's own picture 0..1 or None) x 3, ...])]"""
    prof = front_profile(body(car))
    dflt = bumper_defaults(car)
    out = []
    push = dict(dflt['push'], **(opts.get('push') or {}))
    if push.get('on'):
        k, z0 = float(push['scale']), float(push['z'])
        x0 = front_x(prof, z0, z0 + PUSH_H * k) + float(push['x'])
        out.append(('push', [[((x0 + x * k, y * k, z0 + z * k), n, None) for x, y, z in tri] for box in push_boxes() for tri, n in box_tris(box)]))
    plate = dict(dflt['plate'], **(opts.get('plate') or {}))
    if plate.get('on'):
        k, zc = float(plate['scale']), float(plate['z'])
        w = PLATE_W * k / 2
        h = w * (PLATE_BOX[3] - PLATE_BOX[1]) / (PLATE_BOX[2] - PLATE_BOX[0])
        x = front_x(prof, zc - h, zc + h) + float(plate['x'])
        # (seen from the front the car's left, +y, is on the right: the word runs from -y to +y)
        q = [((x, -w, zc + h), (0, 0)), ((x, w, zc + h), (1, 0)), ((x, w, zc - h), (1, 1)), ((x, -w, zc - h), (0, 1))]
        out.append(('plate', [[(q[i][0], (1, 0, 0), q[i][1]) for i in t] for t in ((0, 1, 2), (0, 2, 3))]))
    return out


def bar(car, tx, path, opts=None):
    """A police car's roof bar for `car` (the lead 2026-12-12: "The Lamborghini cop's roof bar, moved onto the Diablo's roof
    (lights flash from it)"; then, from the car viewer's livery editor: "A police lights picker (i think there are different
    models), sizer and placer along the top of the car"): the bar's triangles out of <source>_A (its lens strips, texture
    COPLIGHTS in GLOBALB, and what stands above the roof on the cop's skin: the bulbs and the band between the lenses), set
    on the car's roof at `x` (its middle, model x; default: where the source has it + the recipe's bar_forward), `scale`
    times its size about its foot's middle, `lift` above the roof under it, with its two pictures and the six light markers
    (chunk 0x34013 of the source's GEOMETRY.BIN, moved the same). For native/cop_skins.cpp:
      "COPB", u32 2, u32 pictures, u32 strips, u32 markers
      picture: u32 width, u32 height (as the GS holds it: powers of two), RGBA8 rows
      strip:   u32 picture, u32 eStripEntry.Flags, u32 its light material's name hash (0: the default), u32 vertices,
               u32 indices; vertex: f32 x y z s t, u8 r g b a, i8 nx ny nz, u8 0; u16 indices
      marker:  u32 NameHash, f32 x y z, u32 Param"""
    opts = opts or {}
    source = opts.get('source', 'LAMBOCOP')
    cop = solid(source, source + '_A')
    g = nfs_formats.load(assets('GLOBAL', 'GLOBALB.BUN'))
    lens = next(x for _n, ts in nfs_textures.packs(g) for x in ts if x.name == 'COPLIGHTS')
    skin = tx[source + '_SKIN1']
    lens_tris = [(st, t) for st in cop['strips'] if st['texture'] == lens.hash for t in st['tris']]
    x0 = min(st['pos'][i][0] for st, t in lens_tris for i in t)
    x1 = max(st['pos'][i][0] for st, t in lens_tris for i in t)
    base = min(st['pos'][i][2] for st, t in lens_tris for i in t)  # the bar's foot: the cop's roof
    mid = (x0 + x1) / 2
    k = float(opts.get('scale', 1.0))
    where = float(opts['x']) if 'x' in opts else mid + RECIPES.get(car, {}).get('bar_forward', 0.0)
    half = (x1 - x0) / 2 * k
    foot = roof_top(body(car), where - half, where + half) + float(opts.get('lift', 0.0))
    drop = foot - base

    def place(x, y, z):
        return (x - mid) * k + where, y * k, (z - base) * k + foot
    strips = []
    for pic, (t, pick) in enumerate(((lens, lambda z: True), (skin, lambda z: z > base + 0.02))):
        for st in cop['strips']:
            if st['texture'] != t.hash:
                continue
            tris = [tr for tr in st['tris'] if pick(min(st['pos'][i][2] for i in tr))]
            if not tris:
                continue
            used = sorted({i for tr in tris for i in tr})
            at = {i: n for n, i in enumerate(used)}
            # (the game's meshes hold s / t in the picture as the GS has it, padded to powers of two: 320 rows in 512)
            ku, kv = t.w / (1 << (t.w - 1).bit_length()), t.h / (1 << (t.h - 1).bit_length())
            verts = b''
            for i in used:
                (x, y, z), (u, v), c, n = st['pos'][i], st['uv'][i], st['col'][i], st['nrm'][i]
                verts += struct.pack('<5f4B3bB', *place(x, y, z), u * ku, v * kv, (c & 31) * 8, (c >> 5 & 31) * 8, (c >> 10 & 31) * 8,
                                     0x80 if c & 0x8000 else 0, n[0], n[1], n[2], 0)
            strips.append(struct.pack('<5I', pic, st['flags'], st['light'], len(used), len(tris) * 3) + verts + b''.join(struct.pack('<3H', *[at[i] for i in tr]) for tr in tris))
    # the bumper's parts on the skin picture's free rows: the plate (twice its size) and a dark patch
    sw, sh = 1 << (skin.w - 1).bit_length(), 1 << (skin.h - 1).bit_length()
    extra = bumper_tris(car, opts) if sh - skin.h >= 64 and 'LAMBOCOP_SKIN1' in tx else []
    pw, ph = (PLATE_BOX[2] - PLATE_BOX[0]) * 2, (PLATE_BOX[3] - PLATE_BOX[1]) * 2
    py, dark = skin.h + 8, (pw + 24, skin.h + 16)  # the plate's top row; the dark patch's middle
    like = next(st for st in cop['strips'] if st['texture'] == skin.hash)  # (drawn as the skin's own strips)
    for kind, tris in extra:
        verts = b''
        for tri in tris + [t[::-1] for t in tris]:  # (both windings: seen from either side)
            for (x, y, z), n, uv in tri:
                u, v = ((uv[0] * (pw - 2) + 1) / sw, (py + 1 + uv[1] * (ph - 2)) / sh) if uv else (dark[0] / sw, dark[1] / sh)
                verts += struct.pack('<5f4B3bB', x, y, z, u, v, 128, 128, 128, 0x80, n[0] * 127, n[1] * 127, n[2] * 127, 0)
        nv = len(tris) * 6
        strips.append(struct.pack('<5I', 1, like['flags'], like['light'], nv, nv) + verts + struct.pack(f'<{nv}H', *range(nv)))
    pictures = b''
    for t in (lens, skin):
        w, h = 1 << (t.w - 1).bit_length(), 1 << (t.h - 1).bit_length()
        im = Image.new('RGBA', (w, h), (0, 0, 0, 255))
        im.paste(Image.frombytes('RGBA', (t.w, t.h), t.rgba()), (0, 0))
        if t is skin and extra:
            im.paste(picture(tx, 'LAMBOCOP_SKIN1').crop(PLATE_BOX).resize((pw, ph), Image.LANCZOS).convert('RGBA'), (0, py))
            im.paste((20, 20, 22, 255), (dark[0] - 12, dark[1] - 8, dark[0] + 12, dark[1] + 8))
        pictures += struct.pack('<II', w, h) + im.tobytes()
    d = nfs_formats.load(assets('CARS', source, 'GEOMETRY.BIN'))
    markers = []
    at = 0
    while True:  # (the records: NameHash, the car's name hash, x, y, z, Param, two more words)
        at = min([i for i in (d.find(struct.pack('<I', hsh), at) for hsh in COP_LIGHTS) if i >= 0] or [-1])
        if at < 0:
            break
        if at % 4 == 0:
            name, _car, x, y, z, param = struct.unpack_from('<II3fI', d, at)
            if abs(x) < 3 and abs(y) < 2 and base < z < base + 0.4:
                markers.append(struct.pack('<I3fI', name, *place(x, y, z), param))
        at += 4
    with open(path, 'wb') as f:
        f.write(b'COPB' + struct.pack('<4I', 2, 2, len(strips), len(markers)) + pictures + b''.join(strips) + b''.join(markers))
    print(f'[cop skin] {car}: the roof bar {path}: {len(strips)} strips, {len(markers)} light markers, {source}, x {where - half:.2f} .. {where + half:.2f}, size x {k:g}, lowered {-drop:.3f}' + ''.join(f', the {kind} ({len(t)} triangles)' for kind, t in extra))


def preview(car, skin, tx, path, K=300):
    """both sides as flat side views (no lighting): the skin on the body's side-facing triangles"""
    h = tx[car + '_SKIN1'].hash
    out = Image.new('RGB', (int(5 * K), int(1.4 * K) * 2), (70, 80, 90))
    S = 4
    big = skin.resize((skin.width * S, skin.height * S), Image.NEAREST)
    for row, side in enumerate((1, -1)):
        tris = []
        for st in body(car)['strips']:
            if st['texture'] != h:
                continue
            for t in st['tris']:
                q = [(st['pos'][i], st['uv'][i], st['nrm'][i]) for i in t]
                if sum(v[0][1] for v in q) * side > 0 and sum(v[2][1] for v in q) * side > 0:
                    tris.append(q)
        tris.sort(key=lambda q: sum(v[0][1] for v in q) * side)  # the outermost last
        for q in tris:
            # screen: the left side seen from the left (nose to the left), the right side from the right (nose right)
            scr = [((2.5 - v[0][0] * side) * K, (1.3 - v[0][2]) * K + row * int(1.4 * K)) for v in q]
            src = [(v[1][0] * big.width, v[1][1] * big.height) for v in q]
            x0, y0 = int(min(p[0] for p in scr)) - 1, int(min(p[1] for p in scr)) - 1
            x1, y1 = int(max(p[0] for p in scr)) + 2, int(max(p[1] for p in scr)) + 2
            if x1 - x0 < 2 or y1 - y0 < 2:
                continue
            # the affine map screen -> skin through the three corners
            (ax, ay), (bx, by), (cx, cy) = [(p[0] - x0, p[1] - y0) for p in scr]
            det = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay)
            if abs(det) < 1e-6:
                continue
            co = []
            for k in (0, 1):
                u0, u1, u2 = src[0][k], src[1][k], src[2][k]
                a = ((u1 - u0) * (cy - ay) - (u2 - u0) * (by - ay)) / det
                b = ((u2 - u0) * (bx - ax) - (u1 - u0) * (cx - ax)) / det
                co += [a, b, u0 - a * ax - b * ay]
            piece = big.transform((x1 - x0, y1 - y0), Image.AFFINE, co, Image.BILINEAR)
            mask = Image.new('L', piece.size, 0)
            ImageDraw.Draw(mask).polygon([(ax, ay), (bx, by), (cx, cy)], fill=255, outline=255)
            out.paste(piece, (x0, y0), mask)
    out.save(path)


def logo(car, path):
    """The car select's name logo for the police car (the lead 2026-12-12: "Use the stock diablo logos, but add the cop
    treatment that is visible on the top left of the screen"): CARLOGO_<car> (FRONTB.BUN) with what EA's police logos add - the
    gold line and the star, the texels where CARLOGO_LAMBOCOP differs from CARLOGO_MURCIELAGO. scripts/png_to_rgba.py's format."""
    g = nfs_formats.load(assets('FRONTEND', 'FRONTB.BUN'))
    t = {x.name: x for _n, ts in nfs_textures.packs(g) for x in ts if x.name.startswith('CARLOGO_')}
    im = lambda n: Image.frombytes('RGBA', (t[n].w, t[n].h), t[n].rgba())
    own, cop, plain = im('CARLOGO_' + car), im('CARLOGO_LAMBOCOP'), im('CARLOGO_MURCIELAGO')
    a, b, o = cop.load(), plain.load(), own.load()
    # (the lead's R1 2026-12-22: "the top label for the car still has the murcelago behind it ... extend that gold line until the
    # name (how the game does it) and remove the reminder of the murcelago text") only the star and the line are taken, never
    # the texels over MURCIELAGO's name (EA's two pictures differ there by a little - the "IAGO" left after short names): the
    # star = the police logo's columns right of the line's end; the line = its rows, each row's texel taken mid-line and drawn
    # from 10 texels past the car's own name (EA's gap) to the star
    differs = lambda x, y: max(abs(p - q) for p, q in zip(a[x, y], b[x, y])) > 24
    plain_end = max(x for x in range(plain.width) for y in range(plain.height) if b[x, y][3] > 40)
    cols = [x for x in range(plain_end + 1, cop.width) if any(differs(x, y) for y in range(cop.height))]
    line_rows = [y for y in range(cop.height) if sum(differs(x, y) for x in cols) > 0.5 * len(cols)]
    line_y = set(range(min(line_rows) - 1, max(line_rows) + 2))  # (its soft edges)
    star_x0 = next(x for x in cols if any(differs(x, y) for y in range(cop.height) if y not in line_y))
    line_x1 = max(x for x in cols if x < star_x0 and any(differs(x, y) for y in line_y))
    mid = (plain_end + line_x1) // 2
    name_end = max(x for x in range(own.width) for y in range(own.height) if o[x, y][3] > 40)
    for y in range(own.height):
        for x in range(star_x0, own.width):
            o[x, y] = a[x, y]
        if y in line_y:
            for x in range(name_end + 10, line_x1 + 1):
                o[x, y] = a[mid, y]
    with open(path, 'wb') as f:
        f.write(b'RGBA' + struct.pack('<HH', own.width, own.height) + own.tobytes())
    own.save(path[:-5] + '.png')
    print(f'[cop skin] {car}: its police name logo {path} ({own.width} x {own.height}, the name ends at x {name_end})')


def main():
    car = sys.argv[1] if len(sys.argv) > 1 else 'DIABLO'
    tx = textures()
    out = os.path.join(ROOT, 'export', 'cop_skins')
    os.makedirs(out, exist_ok=True)
    if os.path.exists(os.path.join(out, car + '_livery.json')) and '--force' not in sys.argv:
        print(f'[cop skin] {car}: it has a hand-made livery (the car viewer, {out}/{car}_livery.json): not remade (--force does)')
        return
    if RECIPES[car].get('manual'):
        print(f'[cop skin] {car}: its livery is painted by hand (the car viewer); the logo only')
        logo(car, os.path.join(out, car + '_COP_LOGO.rgba'))
        return
    skin, big = make(car, tx)
    big.save(os.path.join(out, car + '_COP_SKIN1_big.png'))
    skin.save(os.path.join(out, car + '_COP_SKIN1.png'))
    skin.resize((skin.width // 4, skin.height // 4), Image.LANCZOS).quantize(16, dither=Image.Dither.NONE).convert('RGB') \
        .save(os.path.join(out, car + '_COP_SKIN1B.png'))
    for end, im in (('', big), ('B', Image.open(os.path.join(out, car + '_COP_SKIN1B.png')))):  # for the game (native/cop_skins.cpp)
        with open(os.path.join(out, f'{car}_COP_SKIN1{end}.rgba'), 'wb') as f:
            f.write(b'COPS' + struct.pack('<II', im.width, im.height) + im.convert('RGBA').tobytes())
    preview(car, skin, tx, os.path.join(out, car + '_COP_preview.png'))
    bar(car, tx, os.path.join(out, car + '_COP_BAR.bin'))
    logo(car, os.path.join(out, car + '_COP_LOGO.rgba'))
    print(f'[cop skin] {car}: {out}/{car}_COP_SKIN1.png, _SKIN1B.png, _COP_preview.png')


if __name__ == '__main__':
    main()

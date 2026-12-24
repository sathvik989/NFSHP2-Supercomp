#!/usr/bin/env python3
"""An OBJ model (+ its MTL's map_Kd PNGs) into the .gt3m file native/gt3_body.cpp loads (version 1), positions as the OBJ
has them. Made for Gran Turismo 4's rims (the lead, 2026-11-10: the BBS rim bbs_002w for car 67, on NFS's tyre): GT4's
wheel/menu/<id> (MDLS) dumped by GTPS2ModelTool (`dump -i <id>`: <id>_dump/model0.obj, the highest detail). Game data:
the output stays in the exports folder, never in git.

usage: obj_to_gt3m.py <model.obj> <out.gt3m> [--yaml model_set.yaml] [--double] [--colour C]

GT4 car bodies (2026-11-11, the W12 Nardo, GT_CAR_PIPELINE.md section 14): --yaml reads GTPS2ModelTool's model_set.yaml (model0's
shapes = the OBJ's "o shapeN"): a shape writing only alpha (ColorMask(0xFF000000)) or adding by destination alpha
(BlendFunction(0, 2, 1, 1, 0): GT4's own reflection layers) is left out; a blended shape that does not write depth
(DisableDepthMask) is glass (mode 2); the rest as below. --double: every triangle also reversed (GT4's strips come out in
both windings). --glass-alpha A: the glass shapes keep their own colours, A (0..255) their alpha. --colour C: the vertex colour (default 0.5, the rims'; 1.0 for a body). --glass-tint R,G,B,A: the glass
shapes' textures filled with that colour and alpha (0..255; GT4's glass texture is a sky picture it maps by reflection: drawn
as it is the W12's windows were solid teal; NFS's glass draws add their own reflection): e.g. 28,30,34,140.

Each OBJ material is a primitive: its texture, mode 1 (cut out) when the texture has any alpha under 255, else 0. No
vertex colours in an OBJ: 0.5 is written (the game draws wheel rims at x 2: 1.0). Normals: the OBJ's, or the face's.
UVs: OBJ's v is up from the bottom; the file's t is down from the top (1 - v).
"""
import io
import math
import os
import struct
import sys

from PIL import Image


def bleed(im):
    """every fully transparent texel takes the colour of the nearest visible one (a breadth-first fill outward from them,
    wrapping like UVs do; 2026-11-11: GT4's body textures keep black in their transparent texels, filtered into the panel
    edges: a black line along the W12's arches and roof, the lead); the visible texels are not changed"""
    from collections import deque
    w, h = im.size
    px = list(im.getdata())
    if all(p[3] > 0 for p in px) or not any(p[3] > 0 for p in px):
        return im
    done = [p[3] > 0 for p in px]
    q = deque(i for i in range(w * h) if done[i])
    while q:
        i = q.popleft()
        x, y = i % w, i // w
        r, g, b, _ = px[i]
        for j in (y * w + (x + 1) % w, y * w + (x - 1) % w, ((y + 1) % h) * w + x, ((y - 1) % h) * w + x):
            if not done[j]:
                done[j] = True
                px[j] = (r, g, b, 0)
                q.append(j)
    out = Image.new('RGBA', (w, h))
    out.putdata(px)
    return out


def dedither(im, mask, levels=20):
    """(M-101, the lead's R1s 2026-11-18 16:03: the E 55's trunk lid and doors "very dotted"; the lead: "only for big body
    panels, lets not break stuff") GT4's body textures are 16 colours (PSMT4), their shading dithered between neighbouring
    shades - a checkerboard GT4's 640 x 448 averaged into smooth paint and our magnification shows texel by texel. Only
    the paint texels (mask: GT4's paint mask, the texels that change with the car's colour, gt4_import.paint_textures) are
    touched: each becomes the mean of its 3 x 3 paint neighbours within `levels` of it (the dither pairs merge; panel lines
    and shut lines, a bigger step, stay; 20: the dark shades' steps are wider - 12 left the Ford's bonnet vents dithered,
    28 began to fade the E 55's shut lines), its reflectivity (alpha) the same way, GT's full 0x80 (255) neither changed nor
    mixed in. Trim, badges, lamps, vents and glass (not paint) are left as GT4 has them. (The old import's rule)"""
    w, h = im.size
    px = list(im.getdata())
    mk = mask.tobytes()
    lum = [(p[0] * 3 + p[1] * 6 + p[2]) // 10 for p in px]
    out = list(px)
    for y in range(h):
        for x in range(w):
            k = y * w + x
            p = px[k]
            if not mk[k] or p[3] == 0:
                continue
            r = g = b = n = a = na = 0
            for yy in (y - 1, y, y + 1):
                if not 0 <= yy < h:
                    continue
                for xx in (x - 1, x, x + 1):
                    q = yy * w + xx
                    if not 0 <= xx < w or not mk[q] or px[q][3] == 0:
                        continue
                    if abs(lum[q] - lum[k]) <= levels:
                        r += px[q][0]
                        g += px[q][1]
                        b += px[q][2]
                        n += 1
                    if p[3] < 255 and px[q][3] < 255 and abs(px[q][3] - p[3]) <= levels:
                        a += px[q][3]
                        na += 1
            out[k] = ((r + n // 2) // n, (g + n // 2) // n, (b + n // 2) // n, (a + na // 2) // na if na else p[3])
    res = Image.new('RGBA', (w, h))
    res.putdata(out)
    return res


def scale2x(m, repeat=(False, False)):
    """Scale2x / EPX on a mask ('L', any values): each texel P becomes 2 x 2; a corner takes the value of the two
    neighbours meeting there (up / left, up / right, ...) where they agree and the other two do not, else P. The
    neighbours past an edge wrap (repeat) or are the edge texel (clamp)"""
    w, h = m.size
    px = list(m.getdata())

    def at(x, y):
        x = x % w if repeat[0] else min(max(x, 0), w - 1)
        y = y % h if repeat[1] else min(max(y, 0), h - 1)
        return px[y * w + x]
    out = [0] * (4 * w * h)
    for y in range(h):
        for x in range(w):
            p = px[y * w + x]
            a, b, c, d = at(x, y - 1), at(x + 1, y), at(x - 1, y), at(x, y + 1)
            o = (2 * y) * 2 * w + 2 * x
            out[o] = a if c == a and c != d and a != b else p
            out[o + 1] = b if a == b and a != c and b != d else p
            out[o + 2 * w] = c if d == c and d != b and c != a else p
            out[o + 2 * w + 1] = d if b == d and b != a and d != c else p
    r = Image.new('L', (2 * w, 2 * h))
    r.putdata(out)
    return r


def upscale(im, repeat=(False, False), most=4, side=1024):
    """(M-101, the lead: "the side mirror black line, same as the font issue"; "think in terms of pipeline") GT's car
    textures are drawn for 640 x 448: 51 of the E 55's 63 are 64 x 64 or smaller and 38 are cut-outs (alpha-0 texels), so
    at our resolution every cut-out edge (mirrors, badges, grilles, lamp surrounds) shows its texels as stair steps, as the
    track editor's font did. Every texture goes up by up to `most` (no side past `side`) here, once, for every car:
      coverage (alpha > 0, what GT's GREATER 0 test keeps) is filtered and cut at half: the outline the texels draw, with
        smooth edges instead of steps;
      reflectivity (the visible texels' alpha) and colour are filtered (bicubic) from the bled picture, so no invisible
        texel's value reaches a visible one;
      the edges wrap where GT4 repeats the texture and hold where it clamps.
    The input is bled already (bleed); the output keeps alpha 0 = not drawn and alpha >= 1 = drawn with its reflectivity"""
    from PIL import ImageChops
    w, h = im.size
    k = most
    while k > 1 and max(w, h) * k > side:
        k //= 2
    if k <= 1:
        return im
    p = 2  # texels of margin, so the filters see across the edge as the GS does (wrapped or held)

    def pad(x):
        out = Image.new(x.mode, (w + 2 * p, h + 2 * p))
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                out.paste(x, (p + dx * w, p + dy * h))
        if not repeat[0]:  # clamp in s: the edge columns held
            for i in range(p):
                out.paste(x.crop((0, 0, 1, h)), (i, p))
                out.paste(x.crop((w - 1, 0, w, h)), (p + w + i, p))
        if not repeat[1]:
            for i in range(p):
                out.paste(out.crop((0, p, w + 2 * p, p + 1)), (0, i))
                out.paste(out.crop((0, p + h - 1, w + 2 * p, p + h)), (0, p + h + i))
        return out

    def up(x, f):
        return pad(x).resize(((w + 2 * p) * k, (h + 2 * p) * k), f).crop((p * k, p * k, (p + w) * k, (p + h) * k))

    r, g, b, a = im.split()
    # the outline: GT4's cut-outs draw curves and slants as runs of texels (the E 55's mirror shell: 2 - 6 texel stairs).
    # The coverage goes up by Scale2x (EPX) per doubling, the pixel-art scaler: a texel's corner takes its neighbours'
    # value where two of them agree across it, so stairs become slants and a 1-texel line stays whole (a blur before the
    # cut broke the E 55's badge crossbar into dashes); its edges wrap or hold as the texture does
    cover = a.point(lambda v: 1 if v > 0 else 0)
    n = 1
    while n < k:
        cover = scale2x(cover, repeat)
        n *= 2
    cover = cover.point(lambda v: 255 if v else 0)
    refl = bleed(Image.merge('RGBA', (a, a, a, a))).getchannel('R')
    refl = up(refl, Image.BICUBIC).point(lambda v: max(v, 1))
    rgb = up(Image.merge('RGB', (r, g, b)), Image.BICUBIC)
    return Image.merge('RGBA', (*rgb.split(), ImageChops.multiply(refl, cover)))


def _solid(im):
    r, g, b, a = im.split()
    return Image.merge('RGBA', (r, g, b, a.point(lambda v: 255 if v > 0 else 0)))


def shape_rules(path):
    """model0's shapes from a model_set.yaml: name -> 'skip' / 'glass' / None"""
    import re
    rules, cur, cmds = {}, None, {}
    text = open(path).read().split('  model1:')[0]
    for line in text.splitlines():
        m = re.match(r'\s+(shape\S+):\s*$', line)
        if m:
            cur = m.group(1)
            cmds[cur] = []
            continue
        m = re.match(r'\s+- (.*)', line)
        if m and cur:
            cmds[cur].append(m.group(1).replace(' ', ''))
    # (2026-11-11, the M3 GTR had no lamps or glass) GS FBMSK: ColorMask's set bits are the ones NOT written:
    # ColorMask(0x00FFFFFF) writes alpha only (a mask for GT4's reflection: invisible), ColorMask(0xFF000000) writes the colour
    # and keeps the alpha. The colour shapes that write depth are the windows (each has an alpha-only twin over the same
    # triangles: the W12's 21 / 22, the M3's 6 / 10); the ones that do not (DisableDepthMask) are lamps and decals over the
    # body. BlendFunction(0, 2, 1, 1, 0): GT4's own reflection, added by the destination alpha: left out too.
    # The colour shapes without depth writes (ColorMask(0xFF000000) + DisableDepthMask) are GT4's lit-lamp overlays (the M3
    # GTR's shape12: solid yellow headlights over the hood stripes, a white bar along the rear quarter, the tail lamp drawn
    # below the body's, a stray "38": the lead's R1s 2026-11-11 00:58): left out too; the lamp lenses are in the glass shape.
    for name, c in cmds.items():
        # (H108: the rims' second reflection layer is BlendFunction(0,2,1,1,128): every (0,2,1,1,*) is GT4's reflection)
        if 'ColorMask(0x00FFFFFF)' in c or any(x.startswith('BlendFunction(0,2,1,1,') for x in c):
            rules[name] = 'skip'
        elif 'ColorMask(0xFF000000)' in c:
            rules[name] = 'skip' if 'DisableDepthMask' in c else 'glass'
        elif not any(x.startswith('AlphaFunction(') for x in c) or 'DisableAlphaTest' in c:
            # no alpha test: GT4 draws every texel, alpha 0 too (its alpha is the reflection mask): opaque (the M3 GTR's main
            # body shape: its side exit exhaust was cut to three quarters at alpha 0, the lead 2026-11-11)
            rules[name] = 'opaque'
        else:
            rules[name] = 'tested'  # GT4's alpha test: alpha 0 a hole (cut out), the rest solid
    return rules


def wrap_modes(path):
    """(H108) the textures model_set.yaml marks SCE_GS_REPEAT in s / t: {png name: (repeat s, repeat t)}; a texture it does
    not mark is clamped (GT4 sets REPEAT only where a texture tiles: the M3 GTR's roof / panels came out striped, every
    texture repeated)"""
    import re
    out, cur = {}, None
    for line in open(path):
        m = re.match(r'\s+(\S+\.png):\s*$', line)
        if m:
            cur = m.group(1)
            out[cur] = [False, False]
        elif cur and 'WrapModeS: SCE_GS_REPEAT' in line:
            out[cur][0] = True
        elif cur and 'WrapModeT: SCE_GS_REPEAT' in line:
            out[cur][1] = True
    return out


def main():
    args = sys.argv[1:]
    rules, double, colour = {}, False, 0.5
    wraps = None
    paint_masks = None  # (M-100) --paint-masks dir: per paint texture, its recoloured texels (white) - a lamp lens's surround
    if '--paint-masks' in args:
        k = args.index('--paint-masks')
        paint_masks = args[k + 1] if os.path.isdir(args[k + 1]) else None
        del args[k:k + 2]
    paint_set = None  # (M-100) --paint-textures a.png,b.png: GT4's paint textures (its colour patch, gt4_import.paint_textures)
    if '--paint-textures' in args:
        k = args.index('--paint-textures')
        paint_set = set(x for x in args[k + 1].split(',') if x) or None
        del args[k:k + 2]
    if '--yaml' in args:
        k = args.index('--yaml')
        rules = shape_rules(args[k + 1])
        wraps = wrap_modes(args[k + 1])
        del args[k:k + 2]
    if '--double' in args:
        args.remove('--double')
        double = True
    if '--shapes' in args:
        # (2026-11-11, the lead: "a fresh redo of the import") each shape's kind given explicitly, from the shape sheet
        # (scripts/gt4_shape_sheet.py): name=skip|glass|opaque|tested|decal, comma separated; over the yaml's guesses
        k = args.index('--shapes')
        for item in args[k + 1].split(','):
            name, kind = item.split('=')
            rules[name.strip()] = kind.strip()
        del args[k:k + 2]
    roles = {}  # (M-100) --roles shape=role,...: a shape's parts given a role (4 lit brake lamp, 5 unlit brake lamp: gt3_body.cpp)
    if '--roles' in args:
        k = args.index('--roles')
        for item in args[k + 1].split(','):
            name, r = item.split('=')
            roles[name.strip()] = int(r)
        del args[k:k + 2]
    decal_offset = 0.003  # m: decals pushed out along their normals (GT4 lays them on the body without depth writes)
    glass_alpha = None
    if '--glass-alpha' in args:
        k = args.index('--glass-alpha')
        glass_alpha = int(args[k + 1])
        del args[k:k + 2]
    reflect = float(args[args.index('--reflect') + 1]) if '--reflect' in args else 0.35  # (H108) a GT4 paint's reflection scale
    glass_tint = None
    window_y = None
    if '--window-y' in args:
        k = args.index('--window-y')
        window_y = float(args[k + 1])
        del args[k:k + 2]
    if '--glass-tint' in args:
        k = args.index('--glass-tint')
        glass_tint = tuple(int(x) for x in args[k + 1].split(','))
        del args[k:k + 2]
    if '--colour' in args:
        k = args.index('--colour')
        colour = float(args[k + 1])
        del args[k:k + 2]
    src, dst = args[0], args[1]
    base = os.path.dirname(src)
    vs, vts, vns = [], [], []
    textures, tex_of, originals = [], {}, []
    prims = {}  # material -> (vertex list, index list)
    order = []
    cur = None
    shape = None
    mtl_maps = {}
    pos_vn = {}  # a position -> a vertex normal some face gives it (GT4's glass colour layer has none: its twin shape does)
    for line in open(src, errors='ignore'):
        p = line.split()
        if not p:
            continue
        if p[0] == 'mtllib':
            m = None
            for ml in open(os.path.join(base, p[1]), errors='ignore'):
                q = ml.split()
                if q and q[0] == 'newmtl':
                    m = q[1]
                elif q and q[0] == 'map_Kd' and m:
                    mtl_maps[m] = os.path.join(base, q[1])
        elif p[0] == 'v':
            vs.append(tuple(map(float, p[1:4])))
        elif p[0] == 'vt':
            vts.append(tuple(map(float, p[1:3])))
        elif p[0] == 'vn':
            vns.append(tuple(map(float, p[1:4])))
        elif p[0] == 'o':
            shape = p[1]
        elif p[0] == 'usemtl':
            # (a material per shape kind: glass apart; a shape the yaml gives no commands: no alpha test, opaque)
            cur = (p[1], rules.get(shape, 'opaque' if rules else None))
            if shape in roles:  # (its own primitive: the role is per part)
                cur = cur + (roles[shape],)
            if rules.get(shape) == 'skip':
                cur = None
                continue
            if cur not in prims:
                prims[cur] = ([], [], {})
                order.append(cur)
        elif p[0] == 'f':
            if rules and rules.get(shape) == 'skip':
                continue
            if cur is None:
                cur = '_'
                prims[cur] = ([], [], {})
                order.append(cur)
            verts, idx, seen = prims[cur]
            corners = []
            for c in p[1:]:
                t = c.split('/')
                vi = int(t[0]) - 1
                ti = int(t[1]) - 1 if len(t) > 1 and t[1] else -1
                ni = int(t[2]) - 1 if len(t) > 2 and t[2] else -1
                key = (vi, ti, ni)
                if ni >= 0:
                    pos_vn.setdefault(tuple(round(c, 4) for c in vs[vi]), ni)
                if key not in seen:
                    seen[key] = len(verts)
                    verts.append(key)
                corners.append(seen[key])
            for k in range(1, len(corners) - 1):
                idx += [corners[0], corners[k], corners[k + 1]]
    out = io.BytesIO()
    body = io.BytesIO()
    solid_done = set()
    paint_done = set()
    extra_prims = 0  # (lens parts written twice)
    # a head lamp's glass, see-through (of 255; NFS's glass draw tints and reflects on top: 100 hid the lamp units)
    LENS_GLASS_ALPHA = int(os.environ.get('GT_LENS_GLASS_ALPHA', '90'))
    _body_lum = []

    def body_paint_lum():
        """the median brightness of the body's paint texels (the paint masks of the textures used by paint parts)"""
        if not _body_lum:
            vals = []
            if paint_masks and paint_set:
                for path_ in set(mtl_maps.values()):
                    if not path_ or os.path.basename(path_) not in paint_set:
                        continue
                    mp = os.path.join(paint_masks, os.path.basename(path_))
                    if not os.path.exists(path_) or not os.path.exists(mp):
                        continue
                    im_, mk_ = Image.open(path_).convert('L'), Image.open(mp).convert('L')
                    if im_.size == mk_.size:
                        vals += [v for v, k_ in zip(im_.tobytes(), mk_.tobytes()) if k_]
            _body_lum.append(sorted(vals)[len(vals) // 2] if vals else 0)
        return _body_lum[0]
    red_of = {}  # (M-100) a texture's share of strong red texels
    # a red car: over half the texels of its paint textures (GT4's list, else the filled body's) strong red
    red_n = red_all = 0
    for path_ in set(mtl_maps.get(m_[0]) for m_ in order if isinstance(m_, tuple) and mtl_maps.get(m_[0])):
        if not os.path.exists(path_) or (os.path.basename(path_) not in paint_set if paint_set else
                                         not any(isinstance(q, tuple) and q[1] == 'filled' and mtl_maps.get(q[0]) == path_ for q in order)):
            continue
        px_ = [q for q in Image.open(path_).convert('RGBA').getdata() if q[3] > 0]
        red_all += len(px_)
        red_n += sum(1 for q in px_ if q[0] > 110 and q[0] > 2 * q[1] and q[0] > 2 * q[2])
    red_car = red_all > 0 and red_n / red_all > 0.5
    for m in order:
        lamp_role = 0  # (M-100) 3: a head lamp lens
        lens = False  # (a head lamp lens: written as its surround + its glass, below)
        verts, idx, _ = prims[m]
        if not idx:
            continue
        tex, mode = -1, 0
        path = mtl_maps.get(m[0] if isinstance(m, tuple) else m)
        if path and os.path.exists(path):
            if path not in tex_of:
                im = bleed(Image.open(path).convert('RGBA'))
                tex_of[path] = len(textures)
                textures.append(im)
                originals.append(im.copy())  # (H108: the paint's mask from the texture as GT4 has it, whatever another part did)
            tex = tex_of[path]
            if min(textures[tex].getchannel('A').getextrema()) < 255:
                mode = 1
        paint = isinstance(m, tuple) and m[1] in ('filled', 'paint_tested')
        # (M-100, the lead's R1s 2026-11-18: body panels left unpainted - the Ford's yellow trim, the Audi's sides, the Cizeta's
        # engine cover) with GT4's own list (the textures its colour patch recolours) a part is paint by its texture, whatever
        # shape it is in; the filled shape's other textures (logos, grille, lamp surrounds) are not
        if paint_set is not None and isinstance(m, tuple) and m[1] not in ('glass', 'decal', 'skip'):
            paint = bool(path) and os.path.basename(path) in paint_set
        # (M-100) a lamp reflector (role 7, gt4_import.chrome_shapes): its alpha the reflection mask like the paint's, at full
        # strength (GT4 adds its environment picture by it unscaled)
        chrome = isinstance(m, tuple) and len(m) > 2 and m[2] == 7
        if chrome and tex >= 0 and tex not in paint_done:
            paint_done.add(tex)
            solid_done.add(tex)
            r_, g_, b_, a_ = originals[tex].copy().split()
            # (M-101: GT4's own alpha at the same scale as every part's - the full strength made the Opel's nose a mirror
            # under the native path)
            textures[tex] = Image.merge('RGBA', (r_, g_, b_, a_.point(lambda v: 0 if v == 0 else min(255, 133 + int(min(v, 253) * reflect * 122 / 253 + 0.5)))))
        if paint and tex >= 0 and tex not in paint_done:
            # (the lead's R1 18:34: the 190's rear panel still a mirror - its texture shared with a part converted first as
            # plain cut-out, alpha 0 / full, and the paint step skipped it) the paint's encoding always, from the original
            paint_done.add(tex)
            textures[tex] = originals[tex].copy()
            # (H108, the lead's R1 18:25: the 190 E a mirror in the race) the paint keeps GT4's reflection mask in its alpha
            # (gt3_body.cpp scales NFS's reflection by it), in the upper half so a cut-out part's alpha test (under a quarter
            # of the PS2's 1.0 cut) keeps every paint texel: alpha 0 a hole (filled: black, no reflection), else
            # 133 + mask x 122 / 253 (gpu_renderer.cpp fs_env decodes it: the lead's R1 18:34, a floor of 140 made the 190's
            # rear panel, GT4's 10-60 %, a mirror)
            solid_done.add(tex)
            r_, g_, b_, a_ = textures[tex].split()
            # (the lead's R1 18:34, "looks like a mirror": GT4 adds its own dim reflection picture, texture 0 ~15 % bright, by the
            # mask - the 190's rear panel at 80-100 %; NFS's is the bright sky) the mask times --reflect (default 0.35)
            enc = a_.point(lambda v: 0 if v == 0 else min(255, 133 + int(min(v, 253) * reflect * 122 / 253 + 0.5)))
            # (the lead's R1s 2026-11-18, the E 55: "the body does not have reflections, only that headlight part"; "the paint
            # looks like it has low texture dots") with GT4's colour mask (paint_masks: its body-coloured texels) the body
            # reflects evenly - every body texel at the level the lead approved on the 190 E's panels (GT4's mask ~90 %, x
            # --reflect), not GT4's per-texture mask (the E 55's side texture ~14 %, its lamp surround ~100 %); the other texels
            # (trim, rubber, badges) by GT4's mask as above. And GT4's 16-colour dither smoothed on the body texels: each the mean
            # of its 3 x 3 body neighbours within 12 levels of it (edges, lines and badges kept)
            mpath_ = os.path.join(paint_masks, os.path.basename(mtl_maps.get(m[0]) or '')) if paint_masks else None
            if mpath_ and os.path.exists(mpath_):
                mk_ = Image.open(mpath_).convert('L')
                if mk_.size == a_.size:
                    # (M-101, the lead: "texture blending to simulate darker areas ... implement it better") GT4's own
                    # per-texel reflectivity kept (its alpha: low in the Ford's bonnet vents); the even level (an E 55
                    # workaround for the borrowed NFS material, flattening GT4's mask: chrome vents) dropped - the native
                    # path weighs it GT's way. GT_EVEN_REFLECT=1: the even level, to compare
                    if os.environ.get('GT_EVEN_REFLECT') == '1':
                        even = a_.point(lambda v: 0 if v == 0 else min(255, 133 + int(230 * reflect * 122 / 253 + 0.5)))
                        enc = Image.composite(even, enc, mk_)
                    w_, h_ = a_.size
                    mb, rgb = mk_.tobytes(), [bytearray(ch.tobytes()) for ch in (r_, g_, b_)]
                    lum = [(rgb[0][k] * 3 + rgb[1][k] * 6 + rgb[2][k]) // 10 for k in range(w_ * h_)]
                    out_ = [bytearray(c_) for c_ in rgb]
                    for y_ in range(h_):
                        for x_ in range(w_):
                            k = y_ * w_ + x_
                            if not mb[k]:
                                continue
                            acc, n_ = [0, 0, 0], 0
                            for dy in (-1, 0, 1):
                                yy = y_ + dy
                                if not 0 <= yy < h_:
                                    continue
                                for dx in (-1, 0, 1):
                                    xx = x_ + dx
                                    q = yy * w_ + xx
                                    if 0 <= xx < w_ and mb[q] and abs(lum[q] - lum[k]) <= 12:
                                        for c_ in range(3):
                                            acc[c_] += rgb[c_][q]
                                        n_ += 1
                            for c_ in range(3):
                                out_[c_][k] = (acc[c_] + n_ // 2) // n_
                    r_, g_, b_ = (Image.frombytes('L', a_.size, bytes(o_)) for o_ in out_)
            if m[1] == 'filled':
                hole = a_.point(lambda v: 255 if v == 0 else 0)
                black = Image.new('L', textures[tex].size, 0)
                r_, g_, b_ = (Image.composite(black, ch, hole) for ch in (r_, g_, b_))
                mode = 0
            textures[tex] = Image.merge('RGBA', (r_, g_, b_, enc))
        if paint and m[1] == 'filled':
            mode = 0
        if rules and not (isinstance(m, tuple) and m[1] == 'glass') and tex >= 0 and mode == 1:
            # (GT4, --yaml) a body texture's alpha is GT4's reflection mask (its own reflection layers, left out, add by
            # it), not coverage: cut out at the renderer's alpha test, its low-alpha seams were holes, a black line along the
            # W12's arches and roof (the lead, 2026-11-11). Any alpha is solid; only alpha 0 stays a hole. Once per texture
            if tex not in solid_done:
                solid_done.add(tex)
                textures[tex] = _solid(textures[tex])
        if isinstance(m, tuple) and m[1] == 'filled':
            # (2026-11-11, the road M3 GTR: its body's alpha-0 texels are the openings round the tail lamps, the exhaust and the
            # rear window; cut, the game showed the car's far side through them: its lamps and panels drawn "lower", the lead)
            # opaque, those texels black: dark openings, as GT4's own render shows them
            mode = 0
            if tex >= 0 and tex not in solid_done:
                solid_done.add(tex)
                r_, g_, b_, a_ = textures[tex].split()
                black = Image.new('L', textures[tex].size, 0)
                hole = a_.point(lambda v: 255 if v == 0 else 0)
                r_, g_, b_ = (Image.composite(black, ch, hole) for ch in (r_, g_, b_))
                textures[tex] = Image.merge('RGBA', (r_, g_, b_, Image.new('L', textures[tex].size, 255)))
        if isinstance(m, tuple) and m[1] == 'decal':
            mode = 1 if mode == 1 else 0
            if tex >= 0 and tex not in solid_done:
                solid_done.add(tex)
                textures[tex] = _solid(textures[tex])
        if isinstance(m, tuple) and m[1] == 'opaque':
            # (no alpha test in GT4: every texel drawn. The alpha-tested shapes DO cut alpha 0: drawn opaque, the M3 GTR's
            # wheels got flat textured discs over them and its tail a mess of pieces, the lead's R1s 2026-11-11 01:05)
            mode = 0
        if isinstance(m, tuple) and m[1] == 'glass':
            mode = 2
            # (H108, the lead's R1s 2026-11-17: "the blending is still wrong": the M3's windscreen / rear window a white smear)
            # GT4's window texture is the sky picture it maps by reflection: windows (the material's corners on average above
            # --window-y, 0.75 m) get a dark see-through tint and NFS's glass draw adds its own reflection; the lamp lenses
            # (lower) keep their own colours as below
            # (H108, the lead's R1s 17:11: "side glass is one whole blob") GT4's window textures carry their frames, pillars and
            # seals at alpha 255 and the glass at less (the 190's: 219): the frames stay solid in their own colours, the glass
            # texels see-through (glass_alpha); only a light window texture (the windscreen's sky picture) is darkened
            window = window_y is not None and verts and sum(vs[v[0]][1] for v in verts) / len(verts) > window_y
            if glass_tint and tex >= 0:
                textures[tex] = Image.new('RGBA', textures[tex].size, glass_tint)
            elif window and tex >= 0 and tex not in solid_done:
                solid_done.add(tex)
                im = textures[tex]
                r, g, b, a = im.split()
                if sum(im.convert("L").resize((1, 1)).getpixel((0, 0)) for _ in [0]) > 50:  # the sky picture (and any light pane: the lead, the Saleen's rear glass at 87 a white sheet): dark glass
                    r, g, b = (Image.new('L', im.size, v) for v in (28, 30, 34))
                ga = glass_alpha or 140
                # (the lead's R1s 17:23: the 190's rear window striped like a blind, half its texels at 255 drawn solid) one even
                # see-through for the whole pane, as GT4's own render: the frames and pillars are the window surrounds' (their
                # own shape, cut out at alpha 0 since gt4_import.split_backed), not the glass texture's 255 texels
                textures[tex] = Image.merge('RGBA', (r, g, b, a.point(lambda v, ga=ga: ga if v > 0 else 0)))
            elif glass_alpha is not None and tex >= 0 and tex not in solid_done:
                # GT4's own glass colours (its tint, lamp lenses), see-through by a fixed amount (their alpha is GT4's
                # reflection mask, mostly near opaque)
                solid_done.add(tex)
                r, g, b, a = textures[tex].split()
                # (the lead, 2026-11-11, the M3 GTR's yellow headlight covers hid the lamp insides) light-coloured glass (lamp
                # covers) clearer: alpha 110; dark glass (windows) the given alpha
                # (the lead 2026-11-17: "the cars don't have lamp textures") a lamp lens (glass under the window line, GT4's lod
                # bodies) keeps GT4's own alpha: GT4 draws it near opaque and its texture IS the lamp (reflector, bulbs); made
                # 43 - 55 % see-through it showed the dark inside, the lamps black blobs. Only without --window-y (the rims' and
                # the old menu models' glass) the fixed amount as before
                if window_y is not None:
                    textures[tex] = _solid(textures[tex])  # (a lamp lens: below)
                else:
                    lum = sum(textures[tex].convert('L').resize((1, 1)).getpixel((0, 0)) for _ in [0])
                    ga = 110 if lum > 90 else glass_alpha
                    textures[tex] = Image.merge('RGBA', (r, g, b, a.point(lambda v, ga=ga: ga if v > 0 else 0)))
        if isinstance(m, tuple) and m[1] == 'glass' and window_y is not None and not window and tex >= 0:
            # (the lead: "lens detail") a lamp lens is not glass at all: drawn in a model car's glass slot NFS tinted it like a
            # window, dark. A solid textured part, cut out where GT4's alpha is 0 (its texture carries the lamp's look) - every
            # part with it, a texture shared or not. (M-100) In the front half it is a head lamp (role 3: gt3_body puts the
            # car's headlight flares there; GT4's nose is at -z)
            mode = 1
            if verts and sum(vs[v[0]][2] for v in verts) / len(verts) < 0:
                lamp_role = 3
                lens = True
        # face normals for corners without one
        fn = [None] * len(verts)
        for k in range(0, len(idx), 3):
            a, b, c = (vs[verts[idx[k + q]][0]] for q in range(3))
            u = [b[i] - a[i] for i in range(3)]
            w = [c[i] - a[i] for i in range(3)]
            n = (u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0])
            ln = math.sqrt(sum(x * x for x in n)) or 1
            for q in range(3):
                fn[idx[k + q]] = tuple(x / ln for x in n)
        # vertices without a normal of their own (2026-11-11: the W12's glass, faceted reflections, the lead): the normal the
        # same position has elsewhere in the model, else the faces' normals there averaged, each turned away from the model's
        # middle (mixed windings), so curved glass stays smooth
        mid = [(min(v[i] for v in vs) + max(v[i] for v in vs)) / 2 for i in range(3)] if vs else [0, 0, 0]
        # (H108, the lead: "the pop up headlights are missing" - the ZR-1's closed lids black) away from the model's centre LINE
        # along its longest axis, not its middle point: near the nose a flat panel tilted a little back pointed "in" from the
        # point and was lit from behind (GT4's lod bodies have no normals of their own: every one is made here)
        ext = [(max(v[i] for v in vs) - min(v[i] for v in vs)) if vs else 1 for i in range(3)]
        long_axis = max(range(3), key=lambda i: ext[i])
        reach = max(0.0, ext[long_axis] / 2 - sorted(ext)[1] / 2)

        def centre_of(p):
            c = list(mid)
            c[long_axis] = min(mid[long_axis] + reach, max(mid[long_axis] - reach, p[long_axis]))
            return c
        groups = {}
        for n_, (vi, ti, ni) in enumerate(verts):
            if ni < 0:
                groups.setdefault(tuple(round(c, 4) for c in vs[vi]), []).append(n_)
        sm = [None] * len(verts)
        for key, members in groups.items():
            if key in pos_vn:
                n = vns[pos_vn[key]]
            else:
                acc = [0.0, 0.0, 0.0]
                for n_ in members:
                    f = fn[n_] or (0, 1, 0)
                    cl = centre_of(key)
                    away = [key[i] - cl[i] for i in range(3)]
                    sgn = 1 if sum(f[i] * away[i] for i in range(3)) >= 0 else -1
                    for i in range(3):
                        acc[i] += sgn * f[i]
                ln = math.sqrt(sum(x * x for x in acc)) or 1
                n = tuple(x / ln for x in acc)
            for n_ in members:
                sm[n_] = n
        # (H108, the lead: "the pop up headlights are missing") GT4's dark inner skin (a near-black part spanning the car: the
        # ZR-1's 144 faces from bumper to bumper, just inside the body) faces inward and is seen only through the windows / from
        # below: drawn from both sides it showed from outside over what sits lower than it - the closed pop-up lamp lids.
        # Its triangles turned to face the car's centre line and drawn one-sided
        pdouble = double
        if (rules and tex >= 0 and not (isinstance(m, tuple) and m[1] in ('glass', 'filled', 'paint_tested', 'decal')) and len(idx) >= 60 and
                textures[tex].convert('L').resize((1, 1)).getpixel((0, 0)) < 8):
            span = [vs[verts[i][0]][long_axis] for i in idx]
            if max(span) - min(span) > 0.7 * ext[long_axis]:
                pdouble = False
                for k in range(0, len(idx), 3):
                    pa, pb, pc = (vs[verts[idx[k + q]][0]] for q in range(3))
                    u = [pb[i] - pa[i] for i in range(3)]
                    w = [pc[i] - pa[i] for i in range(3)]
                    n = (u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0])
                    cen = [(pa[i] + pb[i] + pc[i]) / 3 for i in range(3)]
                    cl = centre_of(cen)
                    if sum(n[i] * (cen[i] - cl[i]) for i in range(3)) > 0:  # facing out: turned to face in
                        idx[k + 1], idx[k + 2] = idx[k + 2], idx[k + 1]
                print(f'  {m[0] if isinstance(m, tuple) else m}: the inner skin, one-sided facing in ({len(idx) // 3} triangles)')
        if len(verts) > 65535:
            sys.exit('a material with more than 65535 vertices')
        nv = len(verts)
        if pdouble:
            idx = idx + [x for k in range(0, len(idx), 3) for x in (idx[k], idx[k + 2], idx[k + 1])]
        if pdouble and 2 * nv > 65535:
            sys.exit('a material with more than 32767 vertices (--double)')
        # (H108) the role byte (gt3_body.cpp Prim::role, as gt3_model_convert.py writes it): 1 paint for the painted body (kind
        # filled, and paint_tested: its cut-out wheel panels), else 0; a GT4 body with roles gets NFS's reflection pass on its
        # paint only (logos / grille cut-outs reflected as squares, the dark paint none)
        role = 1 if paint else 2 if not pdouble and double else lamp_role  # (2: an inner skin, one-sided)
        if isinstance(m, tuple) and len(m) > 2:
            role = m[2]  # (M-100: a lamp's role from --roles)
        elif rules and tex >= 0 and verts and not (isinstance(m, tuple) and m[1] in ('glass', 'decal')) and not (paint and red_car):
            # (a red car's paint never: the Cizeta's rear deck had lit up braking; other cars' lamp art shares paint textures)
            # (M-100) a tail lamp: a part in the rear third (GT4's tail at +z) whose texture is mostly strong red (of its drawn
            # texels) - most GT4 cars' tail lamps are body parts with the lamp art, not lit twins (role 6: gt3_body puts the
            # brake / reverse flares there)
            zc = sum(vs[v[0]][2] for v in verts) / len(verts)
            zmax = max(v[2] for v in vs)
            if zc > zmax / 3:
                key = ('red', tex)
                if key not in red_of:
                    px = [q for q in originals[tex].getdata() if q[3] > 0]
                    red_of[key] = sum(1 for q in px if q[0] > 110 and q[0] > 2 * q[1] and q[0] > 2 * q[2]) / max(1, len(px))
                if red_of[key] >= 0.25:
                    role = 6
        # (M-100, the lead 2026-11-18: "cut out the grey headlamps in the textures and draw the glass in the shape the car expects
        # in the NFS way") a head lamp lens written twice: its surround - the texels GT4's colour patch recolours (paint_masks),
        # solid, as paint - and its glass - the other texels, see-through, a glass part (mode 2: NFS's glass draw) over the lamp
        # unit behind it. Without a mask (no colour patch) all of it glass
        writes = [(tex, mode, role)]
        if lens and tex >= 0:
            path_ = mtl_maps.get(m[0])
            mask_ = os.path.join(paint_masks, os.path.basename(path_)) if paint_masks and path_ else None
            r_, g_, b_, a_ = originals[tex].split()
            writes = []
            if mask_ and os.path.exists(mask_):
                mk = Image.open(mask_).convert('L')
                if mk.size == originals[tex].size:
                    keep = Image.composite(a_, Image.new('L', a_.size, 0), mk)  # (the surround's own alpha: GT4's mask)
                    if keep.getextrema()[1] > 0:
                        # (the lead's R1s: "a greyish tint around the headlights, like eyeliner") GT4 keeps a lens texture's
                        # surround much lighter than the body's own paint texels (the E 55's 137 against 60-80): scaled so its
                        # median brightness is the body paint's (body_paint_lum: every paint mask's texels but the lenses')
                        lum_ = [v for v, k_ in zip(originals[tex].convert('L').tobytes(), keep.tobytes()) if k_]
                        ref_ = body_paint_lum()
                        if lum_ and ref_:
                            f_ = ref_ / max(8, sorted(lum_)[len(lum_) // 2])
                            r_, g_, b_ = (ch.point(lambda v, f_=f_: min(255, int(v * f_ + 0.5))) for ch in (r_, g_, b_))
                        textures.append(Image.merge('RGBA', (r_, g_, b_, keep.point(
                            lambda v: 0 if v == 0 else min(255, 133 + int(min(v, 253) * reflect * 122 / 253 + 0.5))))))
                        originals.append(textures[-1].copy())  # (originals stays parallel to textures)
                        writes.append((len(textures) - 1, 1, 8))  # (role 8: a lamp's surround, paint - gt3_body)
                    glass_a = Image.composite(Image.new('L', a_.size, 0), a_.point(lambda v: LENS_GLASS_ALPHA if v > 0 else 0), mk)
                else:
                    glass_a = a_.point(lambda v: LENS_GLASS_ALPHA if v > 0 else 0)
            else:
                glass_a = a_.point(lambda v: LENS_GLASS_ALPHA if v > 0 else 0)
            # (the lead's GT4 R1s: the lenses smoked grey, the lamp unit faint behind) the glass neutral grey at half its brightness
            gl_ = originals[tex].convert('L').point(lambda v: v // 2)
            textures.append(Image.merge('RGBA', (gl_, gl_, gl_, glass_a)))
            originals.append(textures[-1].copy())
            writes.append((len(textures) - 1, 2, 3))
            extra_prims += len(writes) - 1
        idx0 = idx
        for tex, mode, role in writes:
          idx = idx0
          body.write(struct.pack('<iBB2xII', tex, mode, role, 2 * nv if pdouble else nv, len(idx)))
          for n_, (vi, ti, ni) in enumerate(verts):
            x, y, z = vs[vi]
            nx, ny, nz = vns[ni] if 0 <= ni < len(vns) else (sm[n_] or fn[n_] or (0, 1, 0))
            if isinstance(m, tuple) and m[1] == 'decal':
                x, y, z = x + nx * decal_offset, y + ny * decal_offset, z + nz * decal_offset
            u, v = vts[ti] if 0 <= ti < len(vts) else (0, 0)
            c8 = max(0, min(255, round(colour * 255)))
            body.write(struct.pack('<8f4B', x, y, z, nx, ny, nz, u, 1.0 - v, c8, c8, c8, 255))
          if pdouble:  # the reversed triangles' vertices: the same; a face normal turned round, the OBJ's own kept
              # (the OBJ's vertex normals point outside whichever way a triangle winds: turned round, the copies of GT4's
              # inward-wound triangles were lit from inside, a black line along the W12's arches, the lead 2026-11-11)
              for n_, (vi, ti, ni) in enumerate(verts):
                  x, y, z = vs[vi]
                  if 0 <= ni < len(vns):
                      nx, ny, nz = (-a for a in vns[ni])
                  elif sm[n_]:
                      nx, ny, nz = (-a for a in sm[n_])
                  else:
                      nx, ny, nz = fn[n_] or (0, 1, 0)
                  if isinstance(m, tuple) and m[1] == 'decal':  # (the same push as the front copy: the outward normal is -n here)
                      x, y, z = x - nx * decal_offset, y - ny * decal_offset, z - nz * decal_offset
                  u, v = vts[ti] if 0 <= ti < len(vts) else (0, 0)
                  c8 = max(0, min(255, round(colour * 255)))
                  body.write(struct.pack('<8f4B', x, y, z, -nx, -ny, -nz, u, 1.0 - v, c8, c8, c8, 255))
              idx = idx[:len(idx) // 2] + [x + nv for x in idx[len(idx) // 2:]]
          body.write(struct.pack('<%dH' % len(idx), *idx))
    count = sum(1 for m in order if prims[m][1]) + extra_prims
    out.write(b'GT3M' + struct.pack('<III', 1, len(textures), count))
    path_of = {i: p for p, i in tex_of.items()}
    for i, im in enumerate(textures):
        w, h = im.size
        px = bytearray(im.tobytes())
        for k in range(3, len(px), 4):
            px[k] = (px[k] * 128 + 127) // 255  # the PS2's alpha scale (0x80 = 1.0), as gt3_model_convert.py
        # (H108) bit 15 of the width / height: clamped in s / t (gt3_body.cpp reads it), from the yaml's wrap modes
        cs = ct = False
        if wraps is not None and i in path_of:
            rs, rt = wraps.get(os.path.basename(path_of[i]), (False, False))
            cs, ct = not rs, not rt
        out.write(struct.pack('<HH', w | (0x8000 if cs else 0), h | (0x8000 if ct else 0)) + bytes(px))
    out.write(body.getvalue())
    open(dst, 'wb').write(out.getvalue())
    tris = sum(len(prims[m][1]) // 3 for m in order)
    print(f'{dst}: {count} primitives, {tris} triangles, {len(textures)} textures')


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""A Ford Street Racing car (fsr_model.py) into the add-on car files native/gt3_body.cpp loads, as the GT4 cars have them (H160: the GT90, 2026-12-16).

  fsr_to_gtcar.py <unpacked model> <code> [--scale 0.969]

Writes exports/<code>/: <code>_body3.gt3m (version 3: gt4_to_gtcar.py's header, its paints after it), <code>_wheel_front / _rear.gt3m (stand-ins), lamps.txt,
paints.txt, and exports/gt4/<code>w.gt3m (its own rim). Game data: never in git.

The body file's frame is GT4's (nose at -z, y up, metres): FSR's turned half round. What FSR draws, in our passes:
  solid meshes                        pass 0; its textures are opaque, so the alpha carries our reflectivity (REFLECT, only where FSR reflects)
  meshes with flag bit 4              drawn again as pass 3, FSR's own reflection (its demo race: the road and the sky in the paint)
  blended meshes                      pass 1, the alpha of their header (115 / 128: the windows)
  BRAKE_LIGHTS_OFF / _ON              branch 4 / 8 (not braking / braking), HEADLIGHTS_OFF / _ON branch 1 / 2 (day / night)
The plates are the GT90's Ford ovals (no number plates: the lead, "it is a one off car"): kept, their own alpha.
Left out: the helmet, the damaged bumpers and boot (the lead: only the lamps), the broken lamps and REVERSE_LIGHTS_ON (listed: no state for them yet)."""
import argparse
import os
import struct
import subprocess
import sys
import zlib

import numpy as np
from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import fsr_model
import fsr_rim  # noqa: E402
import obj_to_gt3m  # noqa: E402

EXPORTS = os.environ.get('NFS_EXPORTS_DIR') or os.path.join(os.path.dirname(os.path.dirname(HERE)), 'other_game_sources', 'exports')
REFLECT = {'body': 0.35, 'trim': 0.25}
SKIN, PAINTS = 1, range(2, 14)  # the meshes name texture 1 (a blank), the game puts the chosen skin there
NAMES = ['Black', 'Silver', 'Beige', 'Blue', 'Red, White Stripes', 'Yellow, Black Stripes', 'Black, White Stripes', 'White, Blue Stripes', 'Beige, Black Stripes',
         'Blue, White Stripes', 'Red', 'Yellow']
ORDER = [1, 0, 2, 3, 10, 11, 4, 5, 6, 7, 8, 9]  # silver first (the lead), the plain ones, the striped ones
LEFT_OUT = ('HELMET', 'BOOT_DAM', 'FBUMPER_DAM', 'RBUMPER_DAM', 'REVERSE_LIGHTS_ON')
BRANCH = {'BRAKE_LIGHTS_OFF': 4, 'BRAKE_LIGHTS_ON': 8, 'HEADLIGHTS_OFF': 1, 'HEADLIGHTS_ON': 2, 'HEADLIGHTS_DAM': 64, 'BRAKE_LIGHTS_DAM': 128}  # (+ 16 the left lamp, 32 the right one: each breaks by itself)


def median_filter(a, n):
    r = n // 2
    return np.median(np.lib.stride_tricks.sliding_window_view(np.pad(a, r, mode='edge'), (n, n)).reshape(*a.shape, -1), -1)


def gaussian_filter(a, sigma):
    r = int(sigma * 3 + 0.5)
    k = np.exp(-0.5 * (np.arange(-r, r + 1) / sigma) ** 2)
    k /= k.sum()
    for ax in (0, 1):
        pad = np.pad(a, [(r, r) if i == ax else (0, 0) for i in (0, 1)], mode='edge')
        a = np.lib.stride_tricks.sliding_window_view(pad, 2 * r + 1, ax) @ k
    return a


def cleaned(m):
    """the paints without the shadows painted into them (the lead 2026-12-16: "The skin has small shadows or noise baked in which needs cleanup"): the plain red
    one tells the paint from the rest and how dark each texel of it was made (the lower sides a third of the colour: our light darkened them again). Its broad
    shading is lifted to a fifth of what it was, its fine lines (gaps, edges) stay, a few levels of noise go, and so do three marks: the broken gold badges at the
    sills' ends, the white blob on the door. The same factors for every paint. -> texture -> picture"""
    red = m.picture(m.textures[PAINTS[ORDER[4]]])[..., :3].astype(float)
    full = np.median(red[155:165, 330:420].reshape(-1, 3), 0)
    k = red[..., 0] / full[0]
    paint = (red[..., 0] > 18) & (np.abs(red[..., 1] - red[..., 0] * full[1] / full[0]) < 5 + red[..., 0] * 0.06) & (np.abs(red[..., 2] - red[..., 1]) < 10)
    marks = np.zeros_like(paint)
    for x0, y0, x1, y1 in ((490, 5, 510, 26), (391, 236, 410, 254), (163, 193, 178, 204)):
        marks[y0:y1, x0:x1] = True
    paint &= ~marks
    lines = median_filter(k, 7)  # (a line is thinner than half of this)
    w = (paint & (np.abs(k - lines) < 0.08)).astype(float)
    broad = gaussian_filter(lines * w, 2.5) / np.maximum(gaussian_filter(w, 2.5), 1e-3)
    broad = np.where(gaussian_filter(w, 2.5) > 0.02, broad, k)
    s = np.clip((broad - 0.10) / 0.16, 0, 1)
    s = s * s * (3 - 2 * s)  # (what is nearly black stays: the intakes' depths, the arches)
    flat = broad + (np.minimum(1 - (1 - broad) * 0.2, 1) - broad) * s
    fine = np.where(paint, k / np.maximum(broad, 0.05), 1)
    fine = 1 + np.sign(fine - 1) * np.maximum(np.abs(fine - 1) - 0.05, 0)
    factor = np.where(paint, flat * np.clip(fine, 0, 1.15) / np.maximum(k, 0.05), 1)
    out = {}
    for key in ORDER:
        p = m.picture(m.textures[PAINTS[key]]).copy()
        c = p[..., :3].astype(float) * factor[..., None]
        for x0, y0, x1, y1 in ((490, 5, 510, 26), (391, 236, 410, 254), (163, 193, 178, 204)):  # each mark: its surroundings' colour carried in, row by row
            box = c[y0:y1, x0:x1]
            box[:] = np.median(c[y0:y1, x0 - 4:x0], 1)[:, None]  # (the paint to its left: the sill's goes on to the picture's edge)
        c[231:255, 389:412] = np.median(c[8:18, 320:470].reshape(-1, 3), 0)  # (the sill's last piece, a patch of its own: the sill's colour)
        p[..., :3] = np.clip(np.round(c), 0, 255).astype('u1')
        out[PAINTS[key]] = p
    return out


def grown(rgba):
    return obj_to_gt3m.upscale(Image.fromarray(rgba, 'RGBA'), (True, True), 2)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('model')
    ap.add_argument('code')
    ap.add_argument('--scale', type=float, default=0.969)
    ap.add_argument('--void-dents', action='store_true')
    a = ap.parse_args()
    m = fsr_model.Model(open(a.model, 'rb').read())
    tree, parts, S = m.tree(), fsr_model.parts(m), a.scale
    turn = np.array([S, S, -S])  # (FSR's axes are left-handed - x right, y up, z forward: a mirror into ours, the winding turned with it; a plain turn had the Ford badges backwards)
    out = os.path.join(EXPORTS, a.code)
    os.makedirs(out, exist_ok=True)

    clean = cleaned(m)
    textures, index = [], {}

    def texture(t, alpha):
        if (t, alpha) not in index:
            index[t, alpha] = len(textures)
            p = (clean[PAINTS[ORDER[0]]] if t == SKIN else m.picture(m.textures[t])).copy()
            if alpha is None:
                p[..., 3] = np.minimum(255, p[..., 3].astype(int) * 2)
            else:
                p[..., 3] = alpha
            textures.append((t, alpha, grown(p)))
        return index[t, alpha]

    prims = []
    for name, obj, at in parts:
        if name in LEFT_OUT or name.startswith(('WHEEL_', 'HUB_')):
            continue
        merged = {}
        for q, p, n, uv, t in fsr_model.corners(m, obj, at):
            if len(t):
                shiny = bool(q['flags'] >> 4 & 1)
                merged.setdefault((q['tex'], q['blended'], shiny), []).append((p * turn, n * [1, 1, -1], uv, t[:, [0, 2, 1]]))
        for (tex, blended, shiny), lists in sorted(merged.items(), key=lambda kv: kv[0][1]):
            base, P, N, U, T = 0, [], [], [], []
            for p, n, uv, t in lists:
                P.append(p), N.append(n), U.append(uv), T.append(t + base)
                base += len(p)
            geo = [np.concatenate(x) for x in (P, N, U, T)]
            alpha = 115 * 255 // 128 if blended else round(255 * (REFLECT['body' if tex == SKIN else 'trim'] if shiny else 0.004))
            if name.endswith('_PLATE'):
                alpha = None
            br = BRANCH.get(name, 0)
            for side in ((16, 32) if name in BRANCH else (0,)):
                P, N, U, T = geo
                if side:  # (the file's left is -x)
                    T = T[(P[T][..., 0].mean(1) < 0) == (side == 16)]
                    if not len(T):
                        continue
                    used, T = np.unique(T, return_inverse=True)
                    P, N, U, T = P[used], N[used], U[used], T.reshape(-1, 3)
                part = (P, N, U, T)
                prims.append((texture(tex, alpha), 1 if blended else 0, br | side, 8 if not blended else 2, part, name))
                if shiny:
                    prims.append((-1, 3, br | side, 2, part, name))
    prims.sort(key=lambda x: {0: 0, 1: 2, 3: 1}[x[1]])

    def packed(im):
        px = np.array(im).copy()
        px[..., 3] = (px[..., 3].astype(int) * 128 + 127) // 255
        return px.tobytes()
    # the lead's dents (<code>_DAMAGE.bin) are per vertex of this file: a body with another count would void them
    count, mine = sum(len(g[0]) for _, _, _, _, g, _ in prims), f'{out}/{a.code}_DAMAGE.bin'
    if os.path.exists(mine) and struct.unpack_from('<I', open(mine, 'rb').read(12), 8)[0] != count and not a.void_dents:
        sys.exit(f'{mine} belongs to a body of another vertex count than this one ({count}): ask the lead, then --void-dents')
    with open(f'{out}/{a.code}_body3.gt3m', 'wb') as f:
        f.write(b'GT3M' + struct.pack('<III', 3, len(textures), len(prims)))
        for _, _, im in textures:
            f.write(struct.pack('<HH', *im.size) + packed(im))
        for tex, ps, br, st, (P, N, U, T), name in prims:
            f.write(struct.pack('<iBBHII', tex, ps, br, st, len(P), T.size))
            f.write(struct.pack('<16f', 1, 1, 1, 1, 1, 1, 1, 1, 0.35, 0.35, 0.35, 24, 0, 0, 0, 0.8))
            v = np.zeros(len(P), np.dtype([('f', '<f4', 8), ('c', 'u1', 4)]))
            length = np.linalg.norm(N, axis=1, keepdims=True)
            v['f'] = np.concatenate([P, np.where(length > 0.01, N / np.maximum(length, 0.01), [0, 1, 0]), U], 1)
            v['c'] = 255
            f.write(v.tobytes() + T.astype('<u2').tobytes())
        f.write(b'PNT1' + struct.pack('<II', len(ORDER), 0))
        for k in ORDER[1:]:
            entries = [(i, al) for i, (t, al, _) in enumerate(textures) if t == SKIN]
            f.write(struct.pack('<I', len(entries)))
            for i, al in entries:
                p = clean[PAINTS[k]].copy()
                p[..., 3] = al
                im = grown(p)
                blob = zlib.compress(packed(im), 6)
                f.write(struct.pack('<IHHI', i, *im.size, len(blob)) + blob)
    with open(f'{out}/paints.txt', 'w') as f:
        for i, k in enumerate(ORDER):
            # the door's flat panel, a little up (the paint's own texture is dark: the light and the reflection come on top)
            c = np.minimum(255, np.median(clean[PAINTS[k]][155:165, 330:420, :3].reshape(-1, 3), 0) * 1.25).astype(int)
            f.write(f'{i} {c[0]:02x}{c[1]:02x}{c[2]:02x} {NAMES[k]}\n')

    with open(f'{out}/lamps.txt', 'w') as f:
        f.write('eyes 0 0 0\n')
        for v, rest in tree['lamps']:
            p, kind = np.array(v[:3]) * turn, rest[1]
            for k in {2: ['head'], 1: ['tail', 'brake'], 0: []}[kind]:
                f.write('%s %.5f %.5f %.5f\n' % (k, *p))
        strip = next(np.concatenate([p[np.unique(t)] for q, p, n, uv, t in fsr_model.corners(m, o, at)]) for n_, o, at in parts if n_ == 'BRAKE_LIGHTS_ON')
        top = strip[strip[:, 1] > 1.0] * turn
        if len(top):
            f.write('brake %.5f %.5f %.5f\n' % (0, top[:, 1].mean(), top[:, 2].max()))
    # the car select's name: the game has no logo of its own for the car: its Ford oval and the name in white, as the GT cars' logos (252 x 90)
    oval = m.picture(next(t for t in m.textures if t['name'] == 'GT90_PLATE001')).copy()
    h, w = oval.shape[:2]
    oval[..., 3] = 255
    oval = Image.fromarray(oval, 'RGBA').crop((round(w * 0.036), round(h * 0.046), round(w * 0.729), round(h * 0.603))).resize((304, 192), Image.LANCZOS)
    mask = Image.new('L', oval.size)
    ImageDraw.Draw(mask).ellipse((3, 3, 300, 188), fill=255)
    oval.putalpha(mask)
    font = ImageFont.truetype(os.environ.get('FSR_LOGO_FONT') or '/usr/share/fonts/opentype/urw-base35/NimbusSans-BoldItalic.otf', 180,
                              layout_engine=0)  # (the setup: its own copy; Pillow's basic layout: the same logo on every machine)
    word = Image.new('L', (700, 240))
    ImageDraw.Draw(word).text((20, 10), 'GT90', 255, font)
    word = word.crop(word.getbbox()).resize((164, 46), Image.LANCZOS)
    logo, shade = Image.new('RGBA', (252, 90), (255, 255, 255, 0)), Image.new('L', (252, 90))
    shade.paste(word, (86, 25))
    logo.paste((0, 0, 0, 190), (0, 0, 252, 90), shade)
    logo.paste((255, 255, 255, 255), (84, 22), word)
    oval = oval.resize((76, 48), Image.LANCZOS)
    logo.alpha_composite(oval, (2, 21))
    with open(f'{out}/name_logo.rgba', 'wb') as f:
        f.write(b'RGBA' + struct.pack('<HH', *logo.size) + logo.tobytes())
    # the rim built anew (fsr_rim.py); the tyre's size off FSR's (NFS's own tyre is drawn)
    tyre = next(o for n, o, _ in parts if n == 'WHEEL_FRONT_RIGHT')
    box = np.concatenate([p[np.unique(t)] for q, p, n, uv, t in fsr_model.corners(m, tyre) if len(t)]) * S
    r, w, mid = np.hypot(box[:, 1], box[:, 2]).max(), np.ptp(box[:, 0]), (box[:, 0].min() + box[:, 0].max()) / 2
    os.makedirs(f'{out}/rim', exist_ok=True)
    rp, rn, ru, rt, sheet = fsr_rim.build(m.picture(next(t for t in m.textures if t['name'] == 'GT90_WHEEL001')))
    sheet.save(f'{out}/rim/wheel.png')
    with open(f'{out}/rim/model0.mtl', 'w') as f:
        f.write('newmtl wheel\nmap_Kd wheel.png\n')
    with open(f'{out}/rim/model0.obj', 'w') as f:
        f.write('mtllib model0.mtl\nusemtl wheel\n')
        for v, nn, c in zip(rp * S, rn, ru):
            f.write('v %f %f %f\nvn %f %f %f\nvt %f %f\n' % (*v, *nn, c[0], 1 - c[1]))
        for x in rt + 1:
            f.write('f ' + ' '.join(f'{i}/{i}/{i}' for i in x) + '\n')
    print(f'rim: {len(rt)} triangles')
    subprocess.run([sys.executable, '-W', 'ignore', f'{HERE}/obj_to_gt3m.py', f'{out}/rim/model0.obj', f'{EXPORTS}/gt4/{a.code}w.gt3m'], check=True)
    for side, n in (('front', 'WHEEL_FRONT_RIGHT'), ('rear', 'WHEEL_BACK_RIGHT')):
        p = np.array(next(at for q, _, at in parts if q == n)) * S
        subprocess.run([sys.executable, f'{HERE}/gt_wheel_stub.py', f'{out}/{a.code}_wheel_{side}.gt3m', *(f'{v:.4f}' for v in (p[0] + mid, r, -p[2], r, w))], check=True)
    P = np.concatenate([g[0] for _, _, _, _, g, _ in prims])
    print(f'{len(prims)} parts, {sum(len(p[4][3]) for p in prims)} triangles, {len(textures)} textures, {len(ORDER)} paints; length {np.ptp(P[:, 2]):.3f} width {np.ptp(P[:, 0]):.3f} '
          f'top {P[:, 1].max():.3f}; tyre radius {r:.3f} width {w:.3f}')


if __name__ == '__main__':
    main()

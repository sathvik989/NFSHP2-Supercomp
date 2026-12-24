#!/usr/bin/env python3
"""(the lead 2026-12-13: "lights dont sit on the headlight, they sit either back or front ... you can estimate the position
per car by looking at the headlight texture, it changes when the lights are on and off ... mostly the textures will be
alphaed into hemispherical / hemiellipsoid shape, you could take the eye of that hemisphere as the position ... accounting
for multiple lights") Each GT4 head lamp's place from the car's own lights-ON art instead of GT4's lamp table alone.

GT4 draws a car's lit headlights as parts of their own in the night branch of its model (gt4_to_gtcar.py branch bit 1
without bit 0), textured with the lit reflector: one round, alpha-cut texture a lamp (the V8 Vantage: a 32 x 32 disc on
six quads), a lens with an alpha outline (the ZR-1), or one opaque texture of the whole unit (the SL 55). For every head
lamp of the table (which says HOW MANY lamps and roughly where), the "eye": the brightness-weighted middle of the lit
texels round it - the texels of the front night-branch parts on its side, inside the alpha cut where the texture has one,
within half the distance to the side's nearest other head lamp (4 to 12 cm) across / up of it, re-centred four times
(a mean shift). The eye lies ON the lit surface, so it carries the lamp's depth along the car too. Where the lit
texels round a lamp are no lamp-shaped part (spread more than 8 cm along the car: whole lit body panels - the XJ220, the
Holden, pop-up pods) or there are none, the table's point stays.

    gt4_lamp_eyes.py [code ...]   (default: every GT4 export with a pass-list body and a lamps.txt)
        -> exports/<code>/lamps.txt: an "eyes 0 0 0" line, its head lines moved to the eyes - the table's main head lamps
           (a side's within 8 cm of its highest's height) as "head", the lower ones (fog, bumper) as "headlow" (the game
           gives those no glint); the table's own file kept as lamps.txt.table (written once); and a report: each move
    gt4_lamp_eyes.py --dry [code ...]   the report only

The frame: GT4's (+y up, the nose at -z), scaled as the body export (gt4_lamps.py scale_of) - lamps.txt's.
"""
import math
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gt4_import as g4  # noqa: E402
import gt4_lamps  # noqa: E402
import gt4_plate_parts as pp  # noqa: E402
import gt4_to_gtcar as gc  # noqa: E402
from PIL import Image  # noqa: E402

GRID = 20  # samples along a triangle's edge


def lit_samples(code, k):
    """(x, y, z, weight) of the lit texels: the front night-branch parts' triangles sampled, each sample its texel's
    brightness (0 outside the alpha cut) times its share of the triangle's area"""
    dump = next(pp.dump_of(code))
    order, cmds = gc.shape_commands(os.path.join(dump, 'model_set.yaml'))
    mats, cur = {}, None
    for line in open(os.path.join(dump, 'model0.lod0.mtl')):
        p = line.split()
        if p and p[0] == 'newmtl':
            cur = p[1]
            mats[cur] = None
        elif p and cur and p[0] == 'map_Kd':
            mats[cur] = os.path.join(dump, ' '.join(p[1:]))
    V, VT, faces, shape, mat = [], [], {}, None, None
    for line in open(os.path.join(dump, 'model0.lod0.obj'), errors='ignore'):
        p = line.split()
        if not p:
            continue
        if p[0] == 'v':
            V.append(tuple(k * float(x) for x in p[1:4]))
        elif p[0] == 'vt':
            VT.append((float(p[1]), float(p[2])))
        elif p[0] == 'o':
            shape = p[1]
            faces.setdefault(shape, [])
        elif p[0] == 'usemtl':
            mat = p[1]
        elif p[0] == 'f' and shape and '/' in p[1] and p[1].split('/')[1]:
            c = [(int(x.split('/')[0]) - 1, int(x.split('/')[1]) - 1) for x in p[1:]]
            for j in range(1, len(c) - 1):
                faces[shape].append((mat, (c[0], c[j], c[j + 1])))
    wing = gc.wing_branch(order, faces)
    texels, out = {}, []
    for name in order:
        ps, br = gc.pass_of(cmds[name]), gc.branch_of(name, wing)
        if ps not in (0, 1) or br is None or not (br & 2) or (br & 1) or not faces.get(name):
            continue
        for m_, tri in faces[name]:
            path = mats.get(m_)
            if not path or not os.path.exists(path):
                continue
            P = [V[i] for i, _ in tri]
            if sum(p[2] for p in P) > 0:  # (the tail's)
                continue
            if path not in texels:
                im = Image.open(path).convert('RGBA')
                a = im.getchannel('A').getextrema()
                texels[path] = (im.size, im.load(), a[0] < 128 <= a[1])
            (w, h), px, cut = texels[path]
            T = [VT[j] for _, j in tri]
            e1 = [P[1][c] - P[0][c] for c in range(3)]
            e2 = [P[2][c] - P[0][c] for c in range(3)]
            area = 0.5 * math.sqrt((e1[1] * e2[2] - e1[2] * e2[1]) ** 2 + (e1[2] * e2[0] - e1[0] * e2[2]) ** 2 + (e1[0] * e2[1] - e1[1] * e2[0]) ** 2)
            if area <= 0:
                continue
            share = area / (GRID * (GRID + 1) / 2)
            for i in range(GRID):
                for j in range(GRID - i):
                    u, v = (i + 1 / 3) / GRID, (j + 1 / 3) / GRID
                    s = T[0][0] + u * (T[1][0] - T[0][0]) + v * (T[2][0] - T[0][0])
                    t = T[0][1] + u * (T[1][1] - T[0][1]) + v * (T[2][1] - T[0][1])
                    r, g, b, al = px[int((s % 1.0) * w) % w, int(((1.0 - t) % 1.0) * h) % h]
                    if cut and al < 128:
                        continue
                    lum = max(r, g, b) / 255.0
                    if lum < 0.25:
                        continue
                    out.append((P[0][0] + u * e1[0] + v * e2[0], P[0][1] + u * e1[1] + v * e2[1], P[0][2] + u * e1[2] + v * e2[2], lum * lum * share))
    return out


def eyes(code, k, heads):
    """each head lamp (x, y, z) -> its eye, or itself when no lit texel is near"""
    S = lit_samples(code, k)
    out = []
    for p in heads:
        near = [math.hypot(q[0] - p[0], q[1] - p[1]) for q in heads if q is not p and (q[0] >= 0) == (p[0] >= 0)]
        R = min(0.12, max(0.04, 0.5 * min(near))) if near else 0.12
        # (its own texels: those nearer to it than to any other head lamp of the table - two lamps never share an eye;
        # the Cizeta's pop-up twins and the Saleen's pair ran together without)
        side = [s for s in S if (s[0] >= 0) == (p[0] >= 0) and
                all(math.hypot(s[0] - p[0], s[1] - p[1]) <= math.hypot(s[0] - q[0], s[1] - q[1]) for q in heads if q is not p)]
        c, moved = list(p), False
        for _ in range(4):
            n = [s for s in side if math.hypot(s[0] - c[0], s[1] - c[1]) < R]
            wsum = sum(s[3] for s in n)
            if wsum <= 0:
                break
            c = [sum(s[a] * s[3] for s in n) / wsum for a in range(3)]
            moved = True
        if moved and math.hypot(c[0] - p[0], c[1] - p[1]) > 1.25 * R:  # (wandered off to another lamp: the table's)
            c, moved = list(p), False
        if moved:
            # (the XJ220, the Holden, the ZR-1's pods, the NSX's and the RX-7's pop-ups: the night branch lights whole body
            # panels there, not a lamp-shaped part - the lit texels round the lamp spread 8 - 14 cm along the car, a lamp's
            # art 0 - 7) no eye: the table's point
            n = [s for s in side if math.hypot(s[0] - c[0], s[1] - c[1]) < R]
            wsum = sum(s[3] for s in n)
            if wsum <= 0 or math.sqrt(sum(s[3] * (s[2] - c[2]) ** 2 for s in n) / wsum) > 0.08:
                c, moved = list(p), False
        out.append((c, moved, R))
    return out


def main():
    args = sys.argv[1:]
    dry = '--dry' in args
    codes = [a for a in args if not a.startswith('--')] or sorted(
        c for c in os.listdir(g4.EXPORTS) if os.path.exists(os.path.join(g4.EXPORTS, c, f'{c}_body3.gt3m')) and os.path.exists(os.path.join(g4.EXPORTS, c, 'lamps.txt')))
    for code in codes:
        d = os.path.join(g4.EXPORTS, code)
        keep = os.path.join(d, 'lamps.txt.table')
        # (lamps.txt without an "eyes" line is the table itself - new, or written again by gt4_lamps.py: the one to read)
        fresh = not open(os.path.join(d, 'lamps.txt')).read().startswith('eyes')
        src = os.path.join(d, 'lamps.txt') if fresh or not os.path.exists(keep) else keep
        lines = [l.split() for l in open(src) if l.split()]
        heads = [tuple(float(x) for x in l[1:4]) for l in lines if l[0] == 'head']
        try:
            res = eyes(code, gt4_lamps.scale_of(code), heads)
        except Exception as e:  # noqa: BLE001
            print(f'{code}: {e}')
            continue
        print(f'{code}: ' + '; '.join(
            (f'({p[0]:+.2f} {p[1]:.2f}) across {100 * (c[0] - p[0]):+.1f} up {100 * (c[1] - p[1]):+.1f} forward {100 * (p[2] - c[2]):+.1f} cm' if mv
             else f'({p[0]:+.2f} {p[1]:.2f}) no eye (no lit texel within {100 * R:.0f} cm, or lit panels, not a lamp): the table') for p, (c, mv, R) in zip(heads, res)))
        if dry:
            continue
        if fresh:
            os.replace(os.path.join(d, 'lamps.txt'), keep)
        it = iter(res)
        # the MAIN head lamps by GT4's table (gt3_body.cpp's rule before the eyes: a side's head lamps within 8 cm of its
        # highest's height) stay "head"; the lower ones (fog, bumper) "headlow": no glint. "eyes": the file is this tool's
        top = {sd: max((p[1] for p in heads if (p[0] >= 0) == sd), default=0) for sd in (False, True)}
        with open(os.path.join(d, 'lamps.txt'), 'w') as f:
            f.write('eyes 0 0 0\n')
            for l in lines:
                if l[0] == 'head':
                    c = next(it)[0]
                    p = tuple(float(x) for x in l[1:4])
                    f.write(f'{"head" if top[p[0] >= 0] - p[1] < 0.08 else "headlow"} {c[0]:.5f} {c[1]:.5f} {c[2]:.5f}\n')
                else:
                    f.write(' '.join(l) + '\n')


if __name__ == '__main__':
    main()

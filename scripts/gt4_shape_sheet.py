#!/usr/bin/env python3
"""Every shape of a GT4 car model drawn on its own, textured, from the side and the back, in one labelled sheet
(GT_CAR_PIPELINE.md section 14: the 2026-11-11 redo, the lead: "a fresh redo of the import"). Each tile: the shape, its
materials, its model_set.yaml GS commands, its triangles and its texture alpha; drawn alone (a plain z-buffer, the texture
sampled per pixel, alpha shown over a checker so holes show). Pick per shape what it is (body / glass / lamp / leave out)
and give that to obj_to_gt3m.py --shapes.

usage: gt4_shape_sheet.py <dump dir (model0.obj, .mtl, model_set.yaml)> <out.png>
"""
import math
import os
import re
import sys

from PIL import Image, ImageDraw


def load(d):
    mtl, m = {}, None
    for line in open(os.path.join(d, 'model0.mtl')):
        p = line.split()
        if p and p[0] == 'newmtl':
            m = p[1]
        elif p and p[0] == 'map_Kd' and m:
            mtl[m] = Image.open(os.path.join(d, p[1])).convert('RGBA')
    vs, vts, shapes, shape, mat = [], [], {}, None, None
    for line in open(os.path.join(d, 'model0.obj')):
        p = line.split()
        if not p:
            continue
        if p[0] == 'v':
            vs.append(tuple(map(float, p[1:4])))
        elif p[0] == 'vt':
            vts.append(tuple(map(float, p[1:3])))
        elif p[0] == 'o':
            shape = p[1]
            shapes.setdefault(shape, [])
        elif p[0] == 'usemtl':
            mat = p[1]
        elif p[0] == 'f':
            c = [x.split('/') for x in p[1:]]
            vi = [int(x[0]) - 1 for x in c]
            ti = [int(x[1]) - 1 if len(x) > 1 and x[1] else -1 for x in c]
            for k in range(1, len(vi) - 1):
                shapes[shape].append((mat, (vi[0], vi[k], vi[k + 1]), (ti[0], ti[k], ti[k + 1])))
    cmds, cur = {}, None
    for line in open(os.path.join(d, 'model_set.yaml')).read().split('  model1:')[0].splitlines():
        mm = re.match(r'\s+(shape\S+):\s*$', line)
        if mm:
            cur = mm.group(1)
            cmds[cur] = []
            continue
        mm = re.match(r'\s+- (.*)', line)
        if mm and cur:
            cmds[cur].append(mm.group(1).replace(' ', ''))
    return mtl, vs, vts, shapes, cmds


def raster(tris, mtl, vs, vts, view, W, H, box):
    """tris drawn in one view: 'side' (from +x: z across, y up) or 'back' (from +z: x across, y up); z-buffered"""
    img = Image.new('RGBA', (W, H), (0, 0, 0, 0))
    px = img.load()
    zb = [[-1e9] * W for _ in range(H)]
    (lo, hi) = box
    if view == 'side':
        ax, ay, ad, flip = 2, 1, 0, 1
    else:
        ax, ay, ad, flip = 0, 1, 2, -1
    span = max(hi[ax] - lo[ax], hi[ay] - lo[ay] * 1.0, 1e-6)
    sc = min((W - 8) / (hi[ax] - lo[ax] + 1e-6), (H - 8) / (hi[ay] - lo[ay] + 1e-6))
    def proj(v):
        return (4 + (v[ax] - lo[ax]) * sc if flip > 0 else W - 4 - (v[ax] - lo[ax]) * sc, H - 4 - (v[ay] - lo[ay]) * sc, v[ad] * flip)
    for mat, vi, ti in tris:
        tex = mtl.get(mat)
        tw, th = tex.size if tex else (1, 1)
        tp = tex.load() if tex else None
        P = [proj(vs[i]) for i in vi]
        T = [vts[t] if 0 <= t < len(vts) else (0, 0) for t in ti]
        x0, x1 = max(0, int(min(p[0] for p in P))), min(W - 1, int(max(p[0] for p in P)) + 1)
        y0, y1 = max(0, int(min(p[1] for p in P))), min(H - 1, int(max(p[1] for p in P)) + 1)
        (ax_, ay_, az_), (bx, by, bz), (cx, cy, cz) = P
        den = (by - cy) * (ax_ - cx) + (cx - bx) * (ay_ - cy)
        if abs(den) < 1e-9:
            continue
        for y in range(y0, y1 + 1):
            for x in range(x0, x1 + 1):
                w0 = ((by - cy) * (x - cx) + (cx - bx) * (y - cy)) / den
                w1 = ((cy - ay_) * (x - cx) + (ax_ - cx) * (y - cy)) / den
                w2 = 1 - w0 - w1
                if w0 < 0 or w1 < 0 or w2 < 0:
                    continue
                z = w0 * az_ + w1 * bz + w2 * cz
                if z <= zb[y][x]:
                    continue
                zb[y][x] = z
                if tp:
                    u = w0 * T[0][0] + w1 * T[1][0] + w2 * T[2][0]
                    v = w0 * T[0][1] + w1 * T[1][1] + w2 * T[2][1]
                    px[x, y] = tp[int(u % 1.0 * tw) % tw, int((1 - v % 1.0) * th) % th]
                else:
                    px[x, y] = (200, 0, 200, 255)
    return img


def checker(W, H):
    im = Image.new('RGBA', (W, H), (60, 60, 70, 255))
    d = ImageDraw.Draw(im)
    for y in range(0, H, 8):
        for x in range(0, W, 8):
            if (x // 8 + y // 8) % 2:
                d.rectangle([x, y, x + 7, y + 7], fill=(90, 90, 100, 255))
    return im


def main():
    d, out = sys.argv[1], sys.argv[2]
    mtl, vs, vts, shapes, cmds = load(d)
    used = [vs[i] for tris in shapes.values() for _, vi, _ in tris for i in vi]
    box = ([min(v[k] for v in used) for k in range(3)], [max(v[k] for v in used) for k in range(3)])
    SW, SH, BW = 420, 140, 140
    rows = []
    for name, tris in shapes.items():
        mats = sorted({m for m, _, _ in tris})
        side = raster(tris, mtl, vs, vts, 'side', SW, SH, box)
        back = raster(tris, mtl, vs, vts, 'back', BW, SH, box)
        tile = Image.new('RGBA', (SW + BW + 8, SH + 46), (25, 25, 30, 255))
        bg = checker(SW, SH)
        bg.alpha_composite(side)
        tile.paste(bg, (0, 46))
        bg = checker(BW, SH)
        bg.alpha_composite(back)
        tile.paste(bg, (SW + 8, 46))
        dr = ImageDraw.Draw(tile)
        dr.text((4, 2), f'{name}: {len(tris)} triangles, {len(mats)} materials ({", ".join(m.split("_")[-1] for m in mats)[:60]})', fill=(255, 255, 255))
        c = ', '.join(x for x in cmds.get(name, ['(no commands)']) if not x.startswith('FogColor'))
        dr.text((4, 16), c[:90], fill=(255, 220, 120))
        dr.text((4, 30), c[90:180], fill=(255, 220, 120))
        rows.append(tile)
    cols = 2
    tw, th = rows[0].size
    sheet = Image.new('RGBA', (tw * cols + 8, (th + 8) * ((len(rows) + cols - 1) // cols)), (10, 10, 12, 255))
    for i, t in enumerate(rows):
        sheet.paste(t, ((i % cols) * (tw + 8), (i // cols) * (th + 8)))
    sheet.convert('RGB').save(out)
    print(f'{out}: {len(rows)} shapes')


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""H111 (the lead 2026-11-23: "all desert lettering"): a new track's name logo for the track select, LOGOTRACK<n> and
LOGOTRACK<n>R (reverse, "... II"), built from the letters of the game's own logos and added to the front end's textures.

The track select shows FigureOutTrackNameImageHash's texture: bStringHash("LOGOTRACK%2d") (+ "R" reversed, + "_FR" in
French), found in FRONTEND\\FRONTB.LZC's texture pack "FRONTEND" (365 textures). Every logo there: 16-colour PSMT4, linear
(not swizzled), white letters with a hard black outline.

1. The letters: the recipe's "logo" lists, per line, pieces cut from the game's logos - [texture, [letter indices]]
   (letters numbered by line, then left to right) - or "i" (the Desert face has no lowercase i in any logo: drawn with the
   face's own stroke, 5.5 px, slant 0.23, as measured on its n). Only each letter's own white core is taken (no
   neighbour's outline comes with it).
2. The outline: drawn again for the whole logo by one rule fitted to the Desert logos (alpha of a pixel near the core =
   max over core pixels of clamp(2.6 - distance + (whiteness - 0.5)); mean alpha error 11 / 254); redrawing Rocky
   Canyons' own logo from its cores by this rule: within 5 / 254 on average.
3. Colours: each pixel the nearest of the model logo's 16 palette entries; the new textures share that palette.
4. FRONTB: the pack's table gets the new entries (copies of the model logo's, renamed, their pixels appended to the
   pack's data); everything after the pack moves by a multiple of 4096 (its chunks' alignments kept). Written to
   track_editor/stitched/FRONTB.BUN and .LZC (compressed as the disc's), served by native/new_tracks.cpp's OpenCDFile hook
   in Modern mode (NFS_TRACK_LOGOS=1 only: that copy crashed the lead's Single Race, 2026-11-23).
5. (H116) LOGOTRACK<n>.rgba / <n>R.rgba: the logos as raw pictures, drawn by the port over the game's logo object (the
   default way; --no-file writes only these).

    track_logo.py scripts/tracks/canyon_circuit.json [--preview logo.png] [--no-file]
"""
import argparse
import json
import math
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(__file__))
import nfs_formats  # noqa: E402
import nfs_textures as nt  # noqa: E402
import stitch_track as st  # noqa: E402
import track_maps as tm  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FRONTB = os.path.join(tm.DISC, 'FRONTEND', 'FRONTB.BUN')
OUTLINE_REACH, OUTLINE_WHITE = 2.6, 1.0


def say(*a):
    print('[logo]', *a, flush=True)


def name_hash(text):
    h = 0xFFFFFFFF
    for ch in text.encode():
        h = (h * 33 + ch) & 0xFFFFFFFF
    return h


class Pack:
    """the front end's texture pack: its chunks' offsets in FRONTB and its textures"""

    def __init__(self, d):
        self.d = d
        for depth, off, cid, size in nt.walk(d):
            if depth == 0 and cid == 0xB0300001 and d[off + 16:off + 24].startswith(b'FRONTEND'):
                self.off, self.size = off, size
                break
        kids = [(o, c, s) for depth, o, c, s in nt.walk(d, self.off + 8, self.off + 8 + self.size, 1) if depth == 1]
        self.header, self.table, self.data = kids
        self.pix = (self.data[0] + 8 + 127) & ~127
        pixels = d[self.pix:self.data[0] + 8 + self.data[2]]
        self.texs = [nt.Texture(d, self.table[0] + 8 + i * 0xA4, pixels) for i in range(self.table[2] // 0xA4)]
        self.by_name = {t.name: (i, t) for i, t in enumerate(self.texs)}

    def rgba(self, name):
        from PIL import Image
        t = self.by_name[name][1]
        return Image.frombytes('RGBA', (t.w, t.h), t.rgba())


def letters(img):
    """the white cores of a logo's letters (flood fill of grey > 150, then the grey edge pixels touching it), by line, left
    to right; each a dict (x, y) -> whiteness"""
    px = img.load()
    w, h = img.size
    seen, out = set(), []
    for y in range(h):
        for x in range(w):
            if px[x, y][3] > 100 and px[x, y][0] > 150 and (x, y) not in seen:
                stack, pts = [(x, y)], {}
                seen.add((x, y))
                while stack:
                    a, b = stack.pop()
                    pts[a, b] = px[a, b][0] / 255
                    for dx in (-1, 0, 1):
                        for dy in (-1, 0, 1):
                            q = (a + dx, b + dy)
                            if 0 <= q[0] < w and 0 <= q[1] < h and q not in seen and px[q][3] > 100 and px[q][0] > 150:
                                seen.add(q)
                                stack.append(q)
                if len(pts) <= 15:
                    continue
                for (a, b) in list(pts):
                    for dx in (-1, 0, 1):
                        for dy in (-1, 0, 1):
                            q = (a + dx, b + dy)
                            if 0 <= q[0] < w and 0 <= q[1] < h and q not in pts and px[q][3] > 100 and 0 < px[q][0] <= 150:
                                pts[q] = px[q][0] / 255
                out.append(pts)
    out.sort(key=lambda p: (min(q[1] for q in p) > h // 2 - 4, min(q[0] for q in p)))
    return out


def piece(pack, cache, tex, idxs, opts=None):
    """letters idxs of logo tex as one piece, its bottom on the baseline; opts (M-WC, 2026-12-10): "rot180" turned half a
    turn (Greece's lettering has no W: its M turned is one - the serifs on top, the slant kept), "trim_bottom": rows cut off
    its bottom (the turned M's feet), "ref": the letter of the same
    logo whose bottom is the baseline (a descender - y, p - hangs below it instead of standing on it)"""
    opts = opts or {}
    if tex not in cache:
        cache[tex] = letters(pack.rgba(tex))
    core = {}
    for i in idxs:
        core.update(cache[tex][i])
    if opts.get('rot180'):
        core = {(-x, -y): v for (x, y), v in core.items()}
    if opts.get('trim_bottom'):  # (the lead: the turned M's serif feet off the W's points) its bottom rows cut away
        low = max(q[1] for q in core) - opts['trim_bottom']
        core = {q: v for q, v in core.items() if q[1] <= low}
    xs, ys = [q[0] for q in core], [q[1] for q in core]
    base = max(ys)
    if 'ref' in opts:
        base = max(q[1] for q in cache[tex][opts['ref']])
    return dict(core={(x - min(xs), y - base): v for (x, y), v in core.items()}, w=max(xs) - min(xs))


def lowercase_i(slant=0.23, w=5.5, xh=32, dot=6, gap=8):
    def inside(x, y):
        if not (-xh < y <= 0 or -xh - gap - dot < y <= -xh - gap):
            return False
        x0 = slant * -y
        return x0 <= x < x0 + w
    core = {}
    for y in range(-xh - gap - dot - 2, 2):
        for x in range(-2, int(w + slant * (xh + gap + dot)) + 3):
            c = sum(inside(x + (i + .5) / 4, y + (j + .5) / 4) for i in range(4) for j in range(4)) / 16
            if c > 0:
                core[x, y] = c
    xs = [x for (x, y), c in core.items() if c > 0.5 and y > -xh]
    return dict(core={(x - min(xs), y): c for (x, y), c in core.items()}, w=max(xs) - min(xs))


def render(placed, W, H):
    from PIL import Image
    core = {}
    for g, x0, base in placed:
        for (x, y), v in g['core'].items():
            p = (x + x0, y + base)
            core[p] = max(core.get(p, 0), v)
    im = Image.new('RGBA', (W, H), (0, 0, 0, 0))
    px = im.load()
    for y in range(H):
        for x in range(W):
            if (x, y) in core:
                v = int(round(core[x, y] * 255))
                px[x, y] = (v, v, v, 254)
                continue
            best = 0
            for dy in range(-3, 4):
                for dx in range(-3, 4):
                    c = core.get((x + dx, y + dy))
                    if c is not None:
                        best = max(best, min(1, max(0, OUTLINE_REACH - math.hypot(dx, dy) + OUTLINE_WHITE * (c - 0.5))))
            if best > 0:
                px[x, y] = (0, 0, 0, int(round(best * 254)))
    return im


def compose(pack, spec, reverse):
    """spec: {"model": texture, "lines": [[x, baseline, [pieces]], ...], "spacing": px, "reverse": [texture, [idx]]}"""
    cache, placed = {}, []
    t = pack.by_name[spec['model']][1]
    end = 0
    for x, base, pieces in spec['lines']:
        for k, p in enumerate(pieces):
            g = lowercase_i() if p == 'i' else piece(pack, cache, p[0], p[1], p[2] if len(p) > 2 else None)
            if k:
                x += spec['spacing']
            placed.append((g, x, base))
            x += g['w']
        end = x
    if reverse:
        tex, idxs = spec['reverse']
        g = piece(pack, cache, tex, idxs)
        placed.append((g, end + spec['reverse_gap'], spec['lines'][-1][1]))
        if end + spec['reverse_gap'] + g['w'] + 6 > t.w:
            sys.exit('the reversed logo does not fit')
    return render(placed, t.w, t.h)


def check_rule(pack, model):
    ref = pack.rgba(model)
    again = render([(dict(core=c, w=0), 0, 0) for c in letters(ref)], *ref.size)
    a, b = ref.tobytes()[3::4], again.tobytes()[3::4]
    n = sum(1 for v in a if v)
    return sum(abs(x - y) for x, y in zip(a, b) if x or y) / max(1, n)


def to_indices(img, pal):
    pal = [tuple(p) for p in pal]
    out = bytearray()
    for r, g, b, a in img.getdata():
        out.append(min(range(16), key=lambda i: (pal[i][0] - r) ** 2 + (pal[i][1] - g) ** 2 + (pal[i][2] - b) ** 2 + (pal[i][3] - a) ** 2))
    return out


def add_textures(d, pack, model, new):
    """FRONTB with new textures (name -> palette indices, the model's size and palette) in the pack"""
    mi, mt = pack.by_name[model]
    entry = d[pack.table[0] + 8 + mi * 0xA4:pack.table[0] + 8 + (mi + 1) * 0xA4]
    old_pixels = d[pack.pix:pack.data[0] + 8 + pack.data[2]]
    pixels = bytearray(old_pixels)
    pixels += b'\0' * (-len(pixels) % 128)
    table = bytearray(d[pack.table[0] + 8:pack.table[0] + 8 + pack.table[2]])
    for name, idx in new.items():
        e = bytearray(entry)
        e[8:0x20] = name.encode() + b'\0' * (0x18 - len(name))
        struct.pack_into('<I', e, 0x20, name_hash(name))
        struct.pack_into('<i', e, 0x30, len(pixels))  # ImagePlacement (its palette: the model's PalettePlacement)
        img = bytes((idx[i] & 15) | (idx[i + 1] & 15) << 4 for i in range(0, len(idx), 2))
        assert len(img) == mt.img_size and not mt.swizzled
        pixels += img + b'\0' * (-len(img) % 128)
        table += e
    # the pack again: header as it was, the table, the data (its pixels 128-aligned in the file as the game finds them)
    hdr = d[pack.header[0]:pack.header[0] + 8 + pack.header[2]]
    out = bytearray(hdr)
    out += struct.pack('<II', 0x30300003, len(table)) + table
    data_at = pack.off + 8 + len(out)
    pad = ((data_at + 8 + 127) & ~127) - (data_at + 8)
    payload = b'\0' * pad + pixels
    grow = (8 + len(out) + 8 + len(payload)) - (8 + pack.size)
    payload += b'\0' * (-grow % 4096)
    out += struct.pack('<II', 0x30300004, len(payload)) + payload
    blob = struct.pack('<II', 0xB0300001, len(out)) + out
    return d[:pack.off] + blob + d[pack.off + 8 + pack.size:]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('recipe')
    ap.add_argument('--out', default=os.path.join(ROOT, 'track_editor', 'stitched'))
    ap.add_argument('--preview')
    ap.add_argument('--no-file', action='store_true', help='the pictures only')
    a = ap.parse_args()
    R = json.load(open(a.recipe))
    spec, num = R['logo'], R['number']
    d = nfs_formats.load(FRONTB)
    pack = Pack(d)
    say(f'outline rule on {spec["model"]}: redrawn from its letters within {check_rule(pack, spec["model"]):.1f} / 254 on average')
    pal = nt.palette(pack.by_name[spec['model']][1].pixels[pack.by_name[spec['model']][1].pal_at:][:64], 16, True)
    imgs = {f'LOGOTRACK{num}': compose(pack, spec, False), f'LOGOTRACK{num}R': compose(pack, spec, True)}
    idx = {k: to_indices(v, pal) for k, v in imgs.items()}
    if a.preview:
        from PIL import Image
        t = pack.by_name[spec['model']][1]
        sheet = Image.new('RGBA', (t.w * 3 + 20, t.h), (60, 60, 70, 255))
        sheet.alpha_composite(pack.rgba(spec['model']), (0, 0))
        for k, (name, ix) in enumerate(idx.items()):
            sheet.alpha_composite(Image.frombytes('RGBA', (t.w, t.h), b''.join(pal[v] for v in ix)), ((k + 1) * (t.w + 10), 0))
        sheet.resize((sheet.width * 2, sheet.height * 2), Image.NEAREST).save(a.preview)
        say(f'preview: {a.preview}')
    # (H116) each logo also as the raw picture the port draws over the logo object (hud_layout::set_texture_picture,
    # native/new_tracks.cpp; scripts/png_to_rgba.py's format): its palette colours, the texture's size
    os.makedirs(a.out, exist_ok=True)
    t = pack.by_name[spec['model']][1]
    # (the lead's F9 2026-12-12: Wine Country's name "has padding and is not aligned to the left") the port draws the picture
    # in the box of the BASE track's logo (new_tracks.cpp: the object keeps LOGOTRACK<base>'s TextureInfo); a picture of
    # another size is fitted into that box - 73's 288 wide (its model, 31's) in 33's 384: off the left edge. The picture is
    # written on a canvas of the base logo's size, its letters at the same left / top
    bt = pack.by_name.get(f'LOGOTRACK{R.get("base")}', (None, t))[1]
    ow, oh = (bt.w, bt.h) if (bt.w, bt.h) != (t.w, t.h) else (t.w, t.h)
    for name, ix in idx.items():
        px = b''.join(pal[v] for v in ix)
        if (ow, oh) != (t.w, t.h):
            from PIL import Image
            canvas = Image.new('RGBA', (ow, oh), (0, 0, 0, 0))
            canvas.paste(Image.frombytes('RGBA', (t.w, t.h), px), (0, 0))
            px = canvas.tobytes()
        open(os.path.join(a.out, name + '.rgba'), 'wb').write(b'RGBA' + struct.pack('<HH', ow, oh) + px)
    say(f'wrote {", ".join(n + ".rgba" for n in idx)} ({ow} x {oh}{"" if (ow, oh) == (t.w, t.h) else f": the base logo\'s size, the model\'s is {t.w} x {t.h}"}) in {a.out}')
    if a.no_file:
        return
    nd = add_textures(d, pack, spec['model'], idx)
    back = Pack(nd)
    for name, ix in idx.items():
        t = back.by_name[name][1]
        if nt.linear_indices(t.pixels[t.img_at:t.img_at + t.img_size], t.w, t.h, t.psm) != ix:
            sys.exit(f'{name} does not decode back: stop')
    others = [n for n in pack.by_name if back.rgba(n).tobytes() != pack.rgba(n).tobytes()] if False else []
    os.makedirs(a.out, exist_ok=True)
    open(os.path.join(a.out, 'FRONTB.BUN'), 'wb').write(nd)
    hdr = open(os.path.join(tm.DISC, 'FRONTEND', 'FRONTB.LZC'), 'rb').read(8)
    say('compressing ...')
    body = st.lz_compress(nd)
    comp = hdr[:6] + struct.pack('<HII', struct.unpack_from('<H', hdr, 6)[0], len(nd), len(body) + 16) + body
    if nfs_formats.lzc_decompress(comp) != nd:
        sys.exit('the compressed file does not unpack to the file: stop')
    open(os.path.join(a.out, 'FRONTB.LZC'), 'wb').write(comp)
    say(f'wrote {a.out}/FRONTB.LZC ({len(comp) / 1e6:.1f} MB) and .BUN: {", ".join(idx)} added ({len(back.texs)} textures), '
        f'decode back the same')


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""The colour bake's material map (H157 step 1, COLOR_BAKE_SPEC.md section 2): what each texture of a route does with light.

  material_map.py <route> [--sheet out.png]   -> bakes/route<N>.materials.json (game data: not in git)

A texture's class comes from its name (RULES, the first that fits), its albedo from the mean colour of its brighter half (EA painted shade into
some textures: the darker half is shade) in linear light, scaled to the class's real reflectance. Hand exceptions: the same keys
in bakes/route<N>.materials.table.json, by texture name. Left out: EA's shadow overlays, the tyre marks, the sky. The sheet: each
texture beside its flat albedo, the largest surfaces first."""
import argparse
import json
import os
import re
import struct
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import nfs_models as nm  # noqa: E402
import nfs_textures as nt  # noqa: E402
import track_maps as tm  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(HERE))
BAKES = os.path.join(ROOT, 'bakes')
REFLECTANCE = dict(road=0.12, concrete=0.35, sand=0.40, rock=0.30, grass=0.20, foliage=0.15, wall=0.35, water=0.06, snow=0.80, metal=0.40, glass=0.08,
                   dirt=0.18, wood=0.20, roof=0.25, lava=0.05, lavarock=0.08, sign=0.35, default=0.25)
SKIP = r'SHAD|SHD_|TIREMARK|^SKY|_MASK$|^HORIZON\d|^ROCKYS\d'  # (the last two: Alpine's far mountains are pictures round the track, they would shade it)
# (the first rule that fits; words of the disc's own names, checked on the sheet)
RULES = [
    # (Alpine's names, 2026-12-16: a road under leaves is a road; GRSLT grass, ROKBIRM a rocky bank)
    ('road', r'^RD_(MID|SHLDR|BRIDGE|PUDDLE)'),
    ('grass', r'^GRSLT'),
    ('rock', r'^RO?K?BIRM'),
    ('dirt', r'^DRT|^RIVERBED|^RIVER_BOTTOM|^RD_GRAVEL|^FOREST_FLR'),
    ('foliage', r'EVERGREEN'),
    ('wood', r'^CABIN_(LOG|TRIM|SIGN)|^MINE_(STAIRS|BARREL|CART|SIGN)|^LOG1|^FIRE_LOG|^BARN'),
    ('metal', r'^HELI(COPTER|_ROTOR)|^MINE_TRACKS|^MAILBOX|^SILO|_CABLE$'),
    ('lava', r'LAVA(?!ROCK|ROAD)|D_LAVA'),
    ('lavarock', r'LAVAROCK|LAVAROAD'),
    ('sand', r'SAND2OCEAN'),
    ('water', r'WATER|SEA1|OCEAN$'),
    ('sand', r'SAND|BEACH(?!ROAD)'),
    ('foliage', r'PALMFROND|LEAF|LEAVES|TREELINE|RAINFOREST|CANOPY|JUNGLEGROUND|HEDGE|SHRUB|BUSH|FERN|IVY|DRACAENA|XQUAD|BRANCH|VINE|FOLIAGE|PLNT|BANANA(?!TRUNK)|TREETOP|GREENLEAFY'),
    ('grass', r'GRASS|INFIELD'),
    ('rock', r'ROCK|CLIFF|STONE(?!WALL)|COBBLE|GROUND001'),
    ('wood', r'WOOD|BARK|TRUNK|BEAM|STICK|TIKI|THATCH|STRAW|BAMBOO|HUT'),
    ('dirt', r'DIRT|JUNGLEROAD|BEACHROAD|MUD|SHOULDER0|GROUND0'),
    ('glass', r'SKYWIN|GLASS'),  # (the WINDOWS textures are whole fronts, mostly wall)
    ('metal', r'RAIL|METAL|WIRE|FENCE|CHAINLINK|TANK|^POLE$|GRILL|CORRM|POLEBRIDGE'),
    ('roof', r'ROOF|SHINGLE'),
    ('road', r'^ROAD|ROAD\d|ASPHALT|TUNNELROAD|ROADS|PARKL|ROUTE|LAVAROAD|GRIDROAD|GRND|SHLD|DIVIDER'),
    ('concrete', r'CONC|SIDEWALK|CURB|OVERPASS|CEMENT|TUNNEL|_CON\d|FLOOR|WALKWAY|STEP'),
    ('wall', r'WALL|BUILD|WINDOW|WIN0|BRICK|RESIDENCE|COMPLEX|HOUSE|SIDE\d|TOWER|DOOR|APART|ARCH|PAINT|STAD_|KT_|LI_|COH_|ST_'),
]
EMIT = r'LAMP|NEON|LIGHT(?!P)|LITE'
# names that say something else than the picture shows (seen on the sheets)
NAMED = {'ROCKCLIFF03': 'grass', 'LI_B3_HEDGE001': 'wall'}
LAVA_GLOW = 1.5  # (a guess to be judged by eye: the light its brightest texels give, in the bake's units)


# a name no rule knows: by the group of the models that wear it (the disc's own model names: XT_ trees, XB_ buildings ...)
GROUPS = dict(XT='foliage', XB='wall', LI='wall', KT='wall', COH='wall', ST='wall', STAD='wall', XH='wood', XW='metal', XWU='metal', RD='road', DIRTRD='dirt',
              RDDRT='dirt', TNR='concrete', XS='sign', XSU='sign', XF='sign')


def classify(name, group=''):
    if name in NAMED:
        return NAMED[name]
    for cls, pattern in RULES:
        if re.search(pattern, name):
            return cls
    return 'sign' if name.startswith(('SIGN', 'STOPSIGN')) else GROUPS.get(group, 'default')


def surface(route):  # texture hash -> its area on the models, each model once
    d, area, groups = tm.unpacked(route), {}, {}
    seen = set()
    for s in nm.solids(d):
        if nm.SOLID_HDR not in s:
            continue
        h = struct.unpack_from('<I', d, nm.aligned(s[nm.SOLID_HDR][0]) + 8)[0]
        if h in seen:
            continue
        seen.add(h)
        try:
            m = nm.decode_solid(d, s)
        except Exception:  # (a model the decoder does not take)
            continue
        for st in m['strips']:
            if st['texture'] is None or not st['tris']:
                continue
            p, t = np.array(st['pos'], float), np.array(st['tris'])
            a = np.linalg.norm(np.cross(p[t[:, 1]] - p[t[:, 0]], p[t[:, 2]] - p[t[:, 0]]), axis=1).sum() / 2
            area[st['texture']] = area.get(st['texture'], 0.0) + float(a)
            g = groups.setdefault(st['texture'], {})
            g[m['name'].split('_')[0]] = g.get(m['name'].split('_')[0], 0.0) + float(a)
    return area, {h: max(g, key=g.get) for h, g in groups.items()}


def alpha_use(entry, alpha):
    """What the game does with a texture's alpha, from its TextureInfo (GlossMapInAlpha +0x74, AlphaBits +0x76 = the GS ALPHA register):
    gloss (shine, not holes), blend (0x44: mixed over what is behind), add (0x48: light added), cutout, opaque"""
    if entry[0x74]:
        return 'gloss'
    if entry[0x76] == 0x48:
        return 'add'
    if entry[0x76] == 0x44:
        return 'blend'
    return 'cutout' if (alpha < 32).mean() > 0.02 else 'opaque'


def load_textures(route):
    out = {}
    for kind in ('TRACK', 'LOCATION'):
        path = os.path.join(tm.DISC, 'TRACKS', f'TEX{route}{kind}.BIN')
        if os.path.exists(path):
            d = open(path, 'rb').read()
            for _depth, off, cid, size in nt.walk(d):
                if cid != 0xB0300001:
                    continue
                _header, table, data = [(o, c, s) for depth, o, c, s in nt.walk(d, off + 8, off + 8 + size, 1) if depth == 1][:3]
                pixels = d[((data[0] + 8 + 127) & ~127):data[0] + 8 + data[2]]
                for at in range(table[0] + 8, table[0] + 8 + table[2] // 0xA4 * 0xA4, 0xA4):
                    t = nt.Texture(d, at, pixels)
                    t.entry = d[at:at + 0xA4]
                    out[t.hash] = t
    return out


def linear(c):
    return np.where(c <= 0.04045, c / 12.92, ((c + 0.055) / 1.055) ** 2.4)


def albedo(rgba, cls, use):  # the texels that show, each by how much it shows
    w = np.ones(len(rgba)) if use in ('gloss', 'opaque') else (rgba[:, 3] > 32).astype(float) if use == 'cutout' else rgba[:, 3] / 255.0
    if w.sum() <= 0:
        return None
    c = linear(rgba[:, :3] / 255.0)
    y = c @ (0.2126, 0.7152, 0.0722)
    order = np.argsort(y)
    half = order[np.cumsum(w[order]) >= w.sum() / 2]
    bright = (c[half] * w[half, None]).sum(axis=0) / max(w[half].sum(), 1e-6)
    out = bright * REFLECTANCE[cls] / max(float(bright @ (0.2126, 0.7152, 0.0722)), 1e-4)
    return [round(float(v), 4) for v in np.clip(out, 0.0, 0.95)]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('route', type=int)
    ap.add_argument('--sheet')
    a = ap.parse_args()
    os.makedirs(BAKES, exist_ok=True)
    table = os.path.join(BAKES, f'route{a.route}.materials.table.json')
    hand = {e['name']: e for e in json.load(open(table))} if os.path.exists(table) else {}
    (area, groups), tex = surface(a.route), load_textures(a.route)
    entries, pictures, missing = [], {}, 0
    for h, size in sorted(area.items(), key=lambda x: -x[1]):
        t = tex.get(h)
        if t is None:
            missing += 1
            continue
        if re.search(SKIP, t.name):
            continue
        rgba = np.frombuffer(bytes(t.rgba()), np.uint8).reshape(-1, 4)
        cls = hand.get(t.name, {}).get('class') or classify(t.name, groups[h])
        use = alpha_use(t.entry, rgba[:, 3])
        shown = 1.0 if use in ('gloss', 'opaque') else float((rgba[:, 3] > 32).mean()) if use == 'cutout' else float(rgba[:, 3].mean() / 255)
        e = dict(hash=f'0x{h:08x}', name=t.name, group=groups[h], **{'class': cls}, albedo=albedo(rgba, cls, use), emission=None, lamp=bool(re.search(EMIT, t.name)),
                 alpha=use, coverage=round(shown, 3), gloss=round(float(rgba[:, 3].mean() / 255), 3) if use == 'gloss' else None, cutout=use == 'cutout', glass=cls == 'glass', water=cls == 'water', area=round(size, 1), source='auto')
        if cls == 'lava' and e['albedo']:
            m = max(e['albedo'])
            e['emission'] = [round(LAVA_GLOW * v / m, 4) for v in e['albedo']]
        if t.name in hand:
            e.update(hand[t.name], source='table')
        if e['albedo'] is None:
            continue
        entries.append(e)
        pictures[h] = (t, rgba)
    out = os.path.join(BAKES, f'route{a.route}.materials.json')
    json.dump(entries, open(out, 'w'), indent=0)
    total, by = sum(e['area'] for e in entries), {}
    for e in entries:
        by.setdefault(e['class'], []).append(e)
    print(f'{out}: {len(entries)} textures, {missing} not in the route\'s packs')
    for c, v in sorted(by.items(), key=lambda x: -sum(e['area'] for e in x[1])):
        print(f'  {c:9s} {len(v):4d} textures {100 * sum(e["area"] for e in v) / total:5.1f} % of the surface')
    print('  default:', ', '.join(e['name'] for e in by.get('default', [])))
    for u in ('gloss', 'blend', 'add'):
        print(f'  alpha is {u}:', ', '.join(e['name'] for e in entries if e['alpha'] == u))
    if a.sheet:
        from PIL import Image, ImageDraw
        cols, cw, ch = 10, 190, 112
        n = min(len(entries), 160)
        im = Image.new('RGB', (cols * cw, (n + cols - 1) // cols * ch), (24, 24, 24))
        dr = ImageDraw.Draw(im)
        for k, e in enumerate(entries[:n]):
            t, rgba = pictures[int(e['hash'], 16)]
            x, y = k % cols * cw, k // cols * ch
            q = rgba.reshape(t.h, t.w, 4).astype(float)
            a4 = np.ones((t.h, t.w, 1)) if e['alpha'] in ('gloss', 'opaque') else q[:, :, 3:] / 255
            check = np.where((np.add.outer(np.arange(t.h) * 8 // t.h, np.arange(t.w) * 8 // t.w) % 2)[:, :, None], 120.0, 90.0)
            im.paste(Image.fromarray((q[:, :, :3] * a4 + check * (1 - a4)).astype(np.uint8), 'RGB').resize((88, 80)), (x + 4, y + 2))
            v = np.array(e['albedo'])
            s = np.where(v <= 0.0031308, v * 12.92, 1.055 * v ** (1 / 2.4) - 0.055)
            dr.rectangle((x + 96, y + 2, x + 182, y + 81), fill=tuple(int(q) for q in np.clip(s * 255, 0, 255)))
            dr.text((x + 4, y + 83), e['name'][:28], fill=(230, 230, 230))
            dr.text((x + 4, y + 96), e['class'] + ('' if e['alpha'] == 'opaque' else f" {e['alpha']} {100 * (e['gloss'] if e['alpha'] == 'gloss' else e['coverage']):.0f}%"), fill=(255, 190, 70))
        im.save(a.sheet)


if __name__ == '__main__':
    main()

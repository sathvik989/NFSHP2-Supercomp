#!/usr/bin/env python3
"""The game's menu screens, read from the disc (the workbench's Menus page; WORKBENCH_PLAN.md "Menus").

The front end is EA's "Flailer" system. Its screens are data, chunk 0x80010200 in FRONTEND/FRONTB (LoaderFlailerChunk,
beta 0013F990, decomp/game/FlailerDB.c):
  0x10213      FlailerProjectChunk (0x14): NameHash, the screen list
  0x80010201   one per screen:
    0x10203    FlailerScreenChunk (0x28): +0x08 NameHash, +0x0C CallbackHash, +0x10 HelpMenuHash, +0x14 BackgroundHash,
               +0x18 ResX, +0x1A ResY (640 x 480), +0x1C NumObjects, +0x1E Visible
    0x10210    FlailerBitmapChunk (0x90): the object head below, +0x50 TextureHash, +0x58 GouradColors[4], +0x68 StateFlags,
               +0x70 UV[4] (bVector2)
    0x10212    FlailerTextChunk (0x64 + the string): the head, +0x50 FontHash, +0x54 MaxChars, +0x58 FormatOptions,
               +0x5C GouradColor, +0x60 LanguageID (0 = the string as stored), +0x64 String
  the object head (FlailerObjectChunk, 0x50): +0x08 NameHash, +0x0C GroupHash, +0x10 Name[24], +0x28 ObjectType
  (1 text, 2 bitmap), +0x29 Visible, +0x2A Z (higher = further back), +0x30 TopLeftX, +0x34 TopLeftY, +0x38 ScaleX,
  +0x3C ScaleY (bitmaps: of the texture's own size), +0x40 RotationAngle.
  Colours are the GS's: 0xAABBGGRR, 0x80 = 1.0 (up to 2.0 brightens), alpha 0x80 = opaque.
Textures: FRONTB's own pack (362) + GLOBAL/GLOBALB's (the white square, the title ...), nfs_textures.py decodes them.
Screen names: the screens are found by hash (FlailerScreenConfig's constructor / Populate gets a name string and the
hashes; the names are compiled out of the data), so they come from the decomp's calls; else the screen's title text.

    menu_screens.py list [--build release|beta]
    menu_screens.py dump <screen hash> [--build ...]"""
import argparse
import glob
import io
import os
import re
import struct
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import nfs_formats  # noqa: E402
import nfs_textures  # noqa: E402

BUILDS = ('release', 'beta')
_cache = {}


def asset(build, rel):
    return os.path.join(ROOT, 'assets', build, rel)


def code_names():
    """screen hash -> the name the game's code gives it (decomp: FlailerScreenConfig(&f, s_<Name>_<addr>, cb, hash ...))"""
    out = {}
    for f in glob.glob(os.path.join(ROOT, 'decomp', 'game', '*.c')):
        t = open(f, errors='replace').read()
        mod = os.path.basename(f)[:-2]
        for m in re.finditer(r'FlailerScreenConfig::(?:FlailerScreenConfig|Populate)\s*\(([^;]*?)\);', t, re.S):
            a = re.sub(r'\s+', ' ', m.group(1))
            name = re.search(r's_(\w+?)_00[0-9a-f]{6}', a)
            for h in re.findall(r'0x([0-9a-f]{6,8})\b', a):
                if name:
                    out.setdefault(int(h, 16), [])
                    n = name.group(1).replace('_', ' ')
                    if n not in out[int(h, 16)]:
                        out[int(h, 16)].append(n)
                out.setdefault(('module', int(h, 16)), mod)
    return out


_lang = {}


def language(build='release', name='ENGLISH'):
    """LanguageID -> text, from LANGUAGES/FE_<name>.BIN: chunk 0x39000 = LanguageDescription (0x64: +0x4C NumHashEntries,
    +0x50 NumIDEntries, +0x54 TextTableSize), then the English-hash table, the ID table (NumIDEntries x {Hash, Offset},
    sorted: LanguageManager::GetString 00218EF8 searches it), then the text. A text object's LanguageID is an ID here;
    the game draws that, not the object's stored String (FlailerScreenChunk::UpdateLanguageText)."""
    key = (build, name)
    if key not in _lang:
        d = open(asset(build, f'LANGUAGES/FE_{name}.BIN'), 'rb').read()
        p = 8
        nhash, nid, size = struct.unpack_from('<iii', d, p + 0x4C)
        ids = p + 0x64 + nhash * 8
        text = ids + nid * 8
        out = {}
        for i in range(nid):
            h, off = struct.unpack_from('<Ii', d, ids + i * 8)
            out[h] = d[text + off:d.index(b'\0', text + off)].decode('latin-1')
        _lang[key] = out
    return _lang[key]


def u32(d, o):
    return struct.unpack_from('<I', d, o)[0]


def colour(c):
    """GS 0xAABBGGRR -> [r, g, b, a] as multipliers (0x80 = 1.0)"""
    return [round((c & 0xFF) / 128, 3), round((c >> 8 & 0xFF) / 128, 3), round((c >> 16 & 0xFF) / 128, 3),
            round(min(1.0, (c >> 24 & 0xFF) / 128), 3)]


def read_object(d, p, cid, size, index):
    o = dict(index=index, kind='text' if cid == 0x10212 else 'bitmap', name_hash=f'{u32(d, p + 8):08X}',
             group=f'{u32(d, p + 0xC):08X}', name=d[p + 0x10:p + 0x28].split(b'\0')[0].decode('latin-1'),
             visible=d[p + 0x29], z=struct.unpack_from('b', d, p + 0x2A)[0])
    o['x'], o['y'], o['sx'], o['sy'] = [round(v, 3) for v in struct.unpack_from('<ffff', d, p + 0x30)]
    o['rot'] = struct.unpack_from('<i', d, p + 0x40)[0]
    if cid == 0x10212:
        font, maxc, fmt, col, lang = struct.unpack_from('<IiiII', d, p + 0x50)
        o.update(font=f'{font:08X}', max_chars=maxc, format=fmt, colour=colour(col), lang=lang,
                 text=d[p + 0x64:p + size].split(b'\0')[0].decode('latin-1'))
    else:
        o.update(texture=f'{u32(d, p + 0x50):08X}', colours=[colour(c) for c in struct.unpack_from('<4I', d, p + 0x58)],
                 flags=d[p + 0x68], uv=[round(v, 4) for v in struct.unpack_from('<8f', d, p + 0x70)])
    return o


def load(build='release'):
    if build in _cache:
        return _cache[build]
    d = nfs_formats.load(asset(build, 'FRONTEND/FRONTB.LZC'))
    names = code_names()
    textures = {}
    for f in (asset(build, 'FRONTEND/FRONTB.LZC'), asset(build, 'GLOBAL/GLOBALB.LZC')):
        g = d if f.endswith('FRONTB.LZC') else nfs_formats.load(f)
        for _pack, texs in nfs_textures.packs(g):
            for t in texs:
                textures.setdefault(t.hash, t)
    screens = []
    for _dep, off, cid, size in nfs_formats.walk(d):
        if cid != 0x80010201:
            continue
        sc, objs = None, []
        for _d2, o, c, s in nfs_formats.walk(d, off + 8, off + 8 + size):
            p = o + 8
            if c == 0x10203:
                sp = p  # (the screen chunk's payload: objects are named by their offset from it, the same in memory)
                h = u32(d, p + 8)
                rx, ry, n, vis = struct.unpack_from('<hhhh', d, p + 0x18)
                sc = dict(hash=f'{h:08X}', res=[rx, ry], declared=n, offset=off)
            elif c in (0x10210, 0x10212):
                objs.append(read_object(d, p, c, s, len(objs)))
                objs[-1]['off'] = p - sp
        if sc is None:
            continue
        h = int(sc['hash'], 16)
        title = next((o['text'] for o in sorted(objs, key=lambda o: o['y']) if o['kind'] == 'text' and o['text']
                      and 0 <= o['y'] < 40 and 'menu item' not in o['text'].lower()), '')
        sc['names'] = names.get(h, [])
        sc['module'] = names.get(('module', h), '')
        sc['title'] = title
        sc['name'] = ' / '.join(sc['names']) or (f'"{title}"' if title else sc['hash'])
        sc['objects'] = objs
        lang = language(build)
        for ob in objs:
            if ob['kind'] == 'text':  # (what the game draws: the language text of its LanguageID; the stored string if none)
                ob['stored_text'] = ob['text']
                ob['text'] = lang.get(ob['lang'], ob['text']) if ob['lang'] else ob['text']
            if ob['kind'] == 'bitmap':
                t = textures.get(int(ob['texture'], 16))
                ob['tex_size'] = [t.w, t.h] if t else None
                ob['tex_name'] = t.name if t else None
        screens.append(sc)
    _cache[build] = dict(screens=screens, textures=textures)
    return _cache[build]


def texture_png(build, h):
    """one texture as PNG bytes (cached beside the assets: game data, not in git)"""
    cdir = asset(build, '.menu_cache')
    path = os.path.join(cdir, f'{h:08X}.png')
    if os.path.exists(path):
        return open(path, 'rb').read()
    t = load(build)['textures'].get(h)
    if t is None:
        return None
    rgba = t.rgba()
    raw = b''.join(b'\0' + rgba[y * t.w * 4:(y + 1) * t.w * 4] for y in range(t.h))
    ch = lambda k, b: struct.pack('>I', len(b)) + k + b + struct.pack('>I', zlib.crc32(k + b))
    png = (b'\x89PNG\r\n\x1a\n' + ch(b'IHDR', struct.pack('>IIBBBBB', t.w, t.h, 8, 6, 0, 0, 0))
           + ch(b'IDAT', zlib.compress(raw, 6)) + ch(b'IEND', b''))
    os.makedirs(cdir, exist_ok=True)
    open(path, 'wb').write(png)
    return png


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('cmd', choices=['list', 'dump'])
    ap.add_argument('hash', nargs='?')
    ap.add_argument('--build', choices=BUILDS, default='release')
    a = ap.parse_args()
    m = load(a.build)
    for s in m['screens']:
        if a.cmd == 'list':
            print(f'{s["hash"]}  {len(s["objects"]):4d} objects  {s["module"]:16s} {s["name"]}')
        elif s['hash'].lower() == (a.hash or '').lower():
            for o in s['objects']:
                print(o)


if __name__ == '__main__':
    main()

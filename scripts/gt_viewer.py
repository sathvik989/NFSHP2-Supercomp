#!/usr/bin/env python3
"""A side-by-side 3D viewer for the GT cars (M-101, the lead 2026-11-18: "build the models in a 3d renderer, one how the
GT4 game builds it (as is from the game) and another how we import it").

    scripts/gt_viewer.py [port]        then open http://127.0.0.1:8765/ (localhost only; the game data never leaves it)

Three sources for a car (its GT4 model code, e.g. mbnz0012):
  game - GT4's model as dumped (GTPS2ModelTool with our patches: callbacks, normals): model0.lod0's shapes in the order its
         model commands draw them, each with the GS state those commands give (the pass rules of CAR_RENDERER_DESIGN.md
         section 4), GT4's normals and UVs, its textures padded to the size the GS addresses. Read here directly, not
         through our exporter: the reference.
  new  - <code>_body3.gt3m, the pass list the game loads with NFS_GT_NATIVE=1 (scripts/gt4_to_gtcar.py).
  old  - <code>_body.gt3m, the earlier import (obj_to_gt3m.py: kinds, roles, encoded alpha).
The page (scripts/gt_viewer/index.html) draws all three with the same GT pass replay in WebGL."""
import http.server
import io
import json
import math
import os
import re
import shutil
import struct
import sys
import urllib.parse

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
# (the release's setup runs the car scripts with its own folders: NFS_EXPORTS_DIR, NFS_ASSETS; here beside the repository)
EXPORTS = os.environ.get('NFS_EXPORTS_DIR') or os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), 'other_game_sources', 'exports')
PAGE = os.path.join(HERE, 'gt_viewer', 'index.html')
sys.path.insert(0, HERE)
import gt4_to_gtcar  # noqa: E402  (shape_commands, pass_of, branch_of, state_of: GT4's GS state per shape)

_cache = {}


def dump_dir(code):
    d = os.path.join(EXPORTS, 'gt4', code, f'lod_{code}_dump')
    return d if os.path.isdir(d) else None


def cars():
    out = []
    for code in sorted(os.listdir(os.path.join(EXPORTS, 'gt4'))):
        if dump_dir(code):
            name = code
            imp = os.path.join(EXPORTS, code, 'import.txt')
            if os.path.exists(imp):
                first = open(imp, errors='ignore').readline()
                m = re.match(r'#\s*(.+?):', first)
                if m:
                    name = m.group(1)
            out.append({'code': code, 'name': name})
    return out


def pow2_padded(im):
    pw, ph = 1 << (im.width - 1).bit_length(), 1 << (im.height - 1).bit_length()
    if (pw, ph) == im.size:
        return im
    p = Image.new('RGBA', (pw, ph), (0, 0, 0, 0))
    p.paste(im, (0, 0))
    return p


def png(im):
    b = io.BytesIO()
    im.save(b, 'PNG')
    return b.getvalue()


def game_car(code):
    """GT4's model as dumped, its shapes in draw order with their GS state: the reference"""
    d = dump_dir(code)
    order, cmds = gt4_to_gtcar.shape_commands(os.path.join(d, 'model_set.yaml'))
    mats, cur = {}, None
    for line in open(os.path.join(d, 'model0.lod0.mtl')):
        p = line.split()
        if not p:
            continue
        if p[0] == 'newmtl':
            cur = p[1]
            mats[cur] = {'tex': None, 'Ka': [1, 1, 1], 'Kd': [1, 1, 1], 'Ks': [0, 0, 0], 'Ke': [0, 0, 0]}
        elif cur and p[0] == 'map_Kd':
            mats[cur]['tex'] = ' '.join(p[1:])
        elif cur and p[0] in ('Ka', 'Kd', 'Ks', 'Ke'):
            mats[cur][p[0]] = [float(x) for x in p[1:4]]
    V, VT, VN, faces = [], [], [], {}
    shape = mat = None
    for line in open(os.path.join(d, 'model0.lod0.obj'), errors='ignore'):
        p = line.split()
        if not p:
            continue
        if p[0] == 'v':
            V.append(tuple(map(float, p[1:4])))
        elif p[0] == 'vt':
            VT.append(tuple(map(float, p[1:3])))
        elif p[0] == 'vn':
            n = tuple(map(float, p[1:4]))
            VN.append(n if all(math.isfinite(c) for c in n) and any(n) else None)  # (GT4's "vn nan nan nan": the RX-7 did not load)
        elif p[0] == 'o':
            shape = p[1]
            faces.setdefault(shape, [])
        elif p[0] == 'usemtl':
            mat = p[1]
        elif p[0] == 'f' and shape:
            c = [tuple(int(x) - 1 if x else -1 for x in (t.split('/') + ['', ''])[:3]) for t in p[1:]]
            for k in range(1, len(c) - 1):
                faces[shape].append((mat, (c[0], c[k], c[k + 1])))
    textures, tex_of, parts = [], {}, []
    wraps = gt4_to_gtcar.obj_to_gt3m.wrap_modes(os.path.join(d, 'model_set.yaml')) or {}
    wrap_of = []  # per texture: [repeat s, repeat t] (GT4's CLAMP / REGION_CLAMP: not repeated - the lead's M3 roof banding)
    wing = gt4_to_gtcar.wing_branch(order, faces)
    for name in order:
        c = cmds[name]
        ps, br = gt4_to_gtcar.pass_of(c), gt4_to_gtcar.branch_of(name, wing)
        if ps is None or br is None or name not in faces:
            continue
        st = gt4_to_gtcar.state_of(c)
        by = {}
        for m_, tri in faces[name]:
            by.setdefault(m_, []).append(tri)
        for m_, tris in by.items():
            md = mats.get(m_, {'tex': None, 'Ka': [1, 1, 1], 'Kd': [1, 1, 1], 'Ks': [0, 0, 0], 'Ke': [0, 0, 0]})
            tex = -1
            if ps != 3 and md['tex']:
                path = os.path.join(d, md['tex'])
                if os.path.exists(path):
                    if path not in tex_of:
                        tex_of[path] = len(textures)
                        textures.append(pow2_padded(Image.open(path).convert('RGBA')))
                        wrap_of.append(list(wraps.get(os.path.basename(path), (False, False))))
                    tex = tex_of[path]
            pos, nrm, uv = [], [], []
            for tri in tris:
                a_, b_, c_ = (V[c[0]] for c in tri)
                e1, e2 = [b_[k] - a_[k] for k in range(3)], [c_[k] - a_[k] for k in range(3)]
                fn = (e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0])
                fl = math.sqrt(sum(c * c for c in fn)) or 1.0
                for vi, ti, ni in tri:
                    pos += V[vi]
                    nn = VN[ni] if 0 <= ni < len(VN) else (0.0, 1.0, 0.0)
                    nrm += nn if nn is not None else tuple(c / fl for c in fn)
                    u, v = VT[ti] if 0 <= ti < len(VT) else (0.0, 0.0)
                    uv += (u, 1.0 - v)
            parts.append({'name': f'{name} {m_}', 'pass': ps, 'branch': br, 'state': st, 'tex': tex,
                          'mat': md['Ka'] + [0] + md['Kd'] + [1.0] + md['Ks'] + [24] + md['Ke'] + [0.8], 'pos': pos, 'nrm': nrm, 'uv': uv})
    return {'parts': parts, 'wrap': wrap_of}, textures


def gt3m_car(path, old):
    """a .gt3m: version 3 (the pass list) as it is; versions 1 / 2 (the old import) with their modes as passes"""
    d = open(path, 'rb').read()
    ver, ntex, nprim = struct.unpack_from('<III', d, 4)
    at, textures, wrap_of = 16, [], []
    for _ in range(ntex):
        ws, hs = struct.unpack_from('<HH', d, at)
        wrap_of.append([not (ws & 0x8000), not (hs & 0x8000)])  # (bit 15: clamped)
        w, h = ws & 0x7FFF, hs & 0x7FFF
        at += 4
        px = bytearray(d[at:at + w * h * 4])
        at += w * h * 4
        for k in range(3, len(px), 4):
            px[k] = min(255, px[k] * 255 // 128)
        textures.append(Image.frombytes('RGBA', (w, h), bytes(px)))
    parts = []
    vbase = 0  # (each vertex's index in the whole body, prims in order: the damage file's order)
    dmg, scw = damage_file(path) or (None, None)
    for i in range(nprim):
        tex, mode, role, state, nv, ni = struct.unpack_from('<iBBHII', d, at)
        at += 16
        mat = [1, 1, 1, 0, 1, 1, 1, 1.0, 0.25, 0.25, 0.25, 24, 0, 0, 0, 0.8]
        if ver == 3:
            mat = list(struct.unpack_from('<16f', d, at))
            at += 64
            ps, br, st = mode, role, state
        else:
            ps, br, st = (1 if mode == 2 else 0), 0, (1 if mode == 1 else 0)
        verts = [struct.unpack_from('<8f4B', d, at + 36 * k) for k in range(nv)]
        at += 36 * nv
        idx = struct.unpack_from('<%dH' % ni, d, at)
        at += 2 * ni
        base, vbase = vbase, vbase + nv
        if ver != 3 and mode == 3:
            continue
        pos, nrm, uv, vix = [], [], [], []
        for k in idx:
            x, y, z, nx, ny, nz, u, v = (c if math.isfinite(c) else 0.0 for c in verts[k][:8])  # (the R-Tune's body holds NaNs: JSON.parse failed, the car never showed)
            if not (nx or ny or nz):
                ny = 1.0
            pos += (x, y, z)
            nrm += (nx, ny, nz)
            uv += (u, v)
            vix.append(base + k)
        parts.append({'name': f'part {i} (mode {mode} role {role})' if old else f'part {i}', 'pass': ps, 'branch': br, 'state': st,
                      'tex': tex, 'mat': mat, 'pos': pos, 'nrm': nrm, 'uv': uv, 'old': old, 'vix': vix})
        if dmg is not None:
            parts[-1]['dmg'] = [dmg[k] if k < len(dmg) else 0 for k in vix]
        if scw is not None:
            parts[-1]['scw'] = [scw[k] if k < len(scw) else 0 for k in vix]
    for p_ in parts:
        p_['nverts'] = vbase
    paints = []
    if ver == 3 and d[at:at + 4] == b'PNT1':  # (the colours, as the game reads them: u32 paints, each u32 textures, each u32 its index, u16 w, h, u32 size, zlib RGBA)
        names, f = {}, os.path.join(os.path.dirname(path), 'paints.txt')
        if os.path.exists(f):
            for w in (l.split(None, 2) for l in open(f, encoding='utf-8', errors='replace')):
                if len(w) > 2 and w[0].isdigit():
                    names[int(w[0])] = w[2].strip()
        n, = struct.unpack_from('<I', d, at + 4)
        at += 8
        for p in range(n):
            m, = struct.unpack_from('<I', d, at)
            at += 4
            own = {}
            for _ in range(m):
                i, w, h, size = struct.unpack_from('<IHHI', d, at)
                own[i] = (w, h, d[at + 12:at + 12 + size])
                at += 12 + size
            paints.append((names.get(p, f'paint {p + 1}'), own))
    _paints[path] = paints
    return {'parts': parts, 'wrap': wrap_of, 'paints': [{'name': a, 'tex': sorted(own)} for a, own in paints]}, textures


_paints = {}  # a body file -> its colours: [(name, {texture: (w, h, zlib RGBA)})]


def paint_png(code, paint, index):
    """one of an imported car's textures in one of its colours (the lead 2026-12-17: "add a skin changer ... pick which looks better to edit in")"""
    import zlib
    car('new', code)
    w, h, blob = _paints[os.path.join(EXPORTS, code, f'{code}_body3.gt3m')][paint][1][index]
    im = Image.frombytes('RGBA', (w, h), zlib.decompress(blob))
    im.putalpha(im.getchannel('A').point(lambda a: min(255, a * 255 // 128)))
    return png(im)


# ---- NFS's own cars (the lead 2026-11-26: "integrating the native cars into the web editor as well? it would be easy for
# me to point out like that"): the release disc's CARS/<NAME>/GEOMETRY.BIN solids (scripts/nfs_models.py) with their
# textures (CARS/TEXTURES.BIN, GLOBAL/GLOBALB.BUN: scripts/nfs_textures.py), the texture coordinates exactly as the disc
# stores them (the game rescales them in RAM for the GS's padded space: eSolid::FixStripSTs, RENDERER_PLAN.md phase 4).
# Codes 'nfs_<NAME>'; the paint is ?skin=<n> (<CAR>_SKIN1 / SKIN1B swapped for SKIN<n> / SKIN<n>B, as the game does).
NFS_ASSETS = os.environ.get('NFS_ASSETS') or os.path.join(ROOT, 'assets', 'release')
NFS_LODS = re.compile(r'_(B|C|D)$|_WHEEL_BLUR|_TIRE_\w+_(B|C)$|_TIRE_\w+_A_?$')
_nfs_tex = {}
_nfs_slot = {}  # slot hash -> (texture name, slot suffix): the game's run-time slots (WINDOW_FRONT ...: one texture, its places)
_panel_common = {}  # (car, 'B' or '') -> panel_lines.car_map() of its paints (cached on disk: export/panel_maps)


def nfs_cars():
    base = os.path.join(NFS_ASSETS, 'CARS')
    if not os.path.isdir(base):
        return []
    return [{'code': f'nfs_{n}', 'name': f'NFS {n.title()}', 'nfs': True} for n in sorted(os.listdir(base))
            if os.path.exists(os.path.join(base, n, 'GEOMETRY.BIN'))]


def nfs_textures():
    """hash -> (name, RGBA Image); slot hashes (<NAME>_LEFT / _FRONT ...: the game's run-time slots) to their default"""
    if _nfs_tex:
        return _nfs_tex
    import nfs_textures as nt
    from nfs_formats import load
    from zzdata import bstring_hash
    for f in ('CARS/TEXTURES.BIN', 'GLOBAL/GLOBALB.BUN'):
        for _pack, texs in nt.packs(load(os.path.join(NFS_ASSETS, f))):
            for t in texs:
                if t.hash not in _nfs_tex:
                    _nfs_tex[t.hash] = (t.name, t)
    sides = ['_LEFT', '_RIGHT', '_FRONT', '_REAR', '_LEFT_FRONT', '_RIGHT_FRONT', '_LEFT_REAR', '_RIGHT_REAR', '_FRONT_LEFT',
             '_FRONT_RIGHT', '_REAR_LEFT', '_REAR_RIGHT']
    for h, (name, t) in list(_nfs_tex.items()):
        for s in sides:
            _nfs_tex.setdefault(bstring_hash(name + s), (name, t))
            _nfs_slot.setdefault(bstring_hash(name + s), (name, s[1:]))
    return _nfs_tex


def nfs_image(t):
    if not hasattr(t, '_img'):
        t._img = Image.frombytes('RGBA', (t.w, t.h), bytes(t.rgba(True)))
    return t._img


# the breakables (BreakableCarDamageInfoTable, beta 0x30B290; NATIVE_ADDON_CARS_PLAN.md): item -> (position hash, thresholds
# LIGHT / HEAVY / BROKEN). Windows: their position hash is their texture slot's; their textures WINDOW_DAMAGE0 / 1 / 2
BREAKABLES = [(0x05F63788, (.25, .5, .75)), (0xC52BF01B, (.25, .5, .75)), (0x725758BF, (.25, .5, .75)), (0x494ED280, (.25, .5, .75)),
              (0xA7E6EA53, (.25, .45, .6)), (0xA532FC46, (.25, .45, .6)), (0xD947F346, (.25, .45, .65)), (0x02B52399, (.25, .45, .65)),
              (0x7B220DDF, (.25, .5, .75)), (0x1B0763A0, (.25, .5, .75)), (0xE7E4EF49, (.25, .5, .75)), (0x4CDEBFCA, (.25, .5, .75)),
              (0x60F8B13C, (.25, .5, .75)), (0x0AB88F5D, (.25, .5, .75)), (0x68100815, (.7, .85, .95))]
LAMP_ITEM = {('HEADLIGHT', 'LEFT'): 4, ('HEADLIGHT', 'RIGHT'): 5, ('BRAKELIGHT', 'LEFT'): 6, ('BRAKELIGHT', 'RIGHT'): 7}


def markers(d):
    """the car's PositionMarkers (chunk 0x34013, 0x20 each from +8: NameHash +8, TypeHash +0xC, position +0x10): hash -> (x, y, z)"""
    from nfs_formats import walk
    out = {}
    for _dep, off, cid, size in walk(d):
        if cid == 0x34013:
            b = off + 8
            for i in range(8, size - 0x1F, 0x20):
                out.setdefault(struct.unpack_from('<I', d, b + i + 8)[0], struct.unpack_from('<3f', d, b + i + 16))
    return out


def nfs_car(code, skin=1, hd=0, lights=0, brk=''):
    """hd: the panel lines (scripts/panel_lines.py, Modern's look): 0 the disc's skins, 1 sharp (4x), 2 sharp + grooves;
    lights: 1 headlights on, 2 brake lamps on - the game's own lit textures (<CAR>_HEADLIGHT_ON / _BRAKELIGHT_ON), and where a
    car has none (traffic, some cops) its lamp texture brightened; lit lamps drawn unlit (they glow)"""
    import nfs_models as nm
    from nfs_formats import load
    name = code[4:]
    cop = name.startswith('cop_')  # (one of our police cars: the car's own model, its skin the livery editor's)
    if cop:
        name = name[4:]
    if cop:
        import livery_editor
        if name in livery_editor.GT:  # (a Gran Turismo 4 body on its made skin: scripts/gt_cop_atlas.py)
            return livery_editor.gt_car(name)
    d = load(os.path.join(NFS_ASSETS, 'CARS', name, 'GEOMETRY.BIN'))
    db, by_name = nfs_textures(), {}
    for h, (n, t) in nfs_textures().items():
        by_name.setdefault(n, t)
    textures, tex_of, tex_names, parts = [], {}, [], []
    dmg = damage_tables(d)
    marks = markers(d)
    level = [int(c) if c.isdigit() else 0 for c in (brk or '').ljust(15, '0')[:15]]
    slot_of = {}  # (the strips' texture hashes: the slot each one is)
    nfs_textures()
    item_at = {}  # item -> [sum x, y, z, n] of its parts' vertices (no marker: where its glass is)
    for s in nm.solids(d):
        if not {nm.SOLID_HDR, nm.STRIP_TABLE, nm.STRIP_DATA} <= s.keys():
            continue
        m = nm.decode_solid(d, s)
        if NFS_LODS.search(m['name']):
            continue
        keys = dmg.get(m['name'])
        base = 0
        for st in m['strips']:  # (each strip's first vertex in the solid's whole vertex order: the damage keys' order)
            st['base'] = base
            base += len(st['pos'])
        by = {}
        for st in m['strips']:
            by.setdefault(st['texture'], []).append(st)
        for h, strips in by.items():
            tname, t = db.get(h, (None, None))
            if t is not None:
                sm = re.match(r'^(.*_SKIN)\d+(B?)$', tname)
                if sm and skin != 1 and f'{sm.group(1)}{skin}{sm.group(2)}' in by_name:
                    tname = f'{sm.group(1)}{skin}{sm.group(2)}'
                    t = by_name[tname]
            glow = False
            slot = _nfs_slot.get(h)
            item = None
            if slot and t is not None:
                item = next((i for i, (ph, _f) in enumerate(BREAKABLES) if ph == h and i >= 8), None)  # (a window: its slot)
                for (kind, side), i in LAMP_ITEM.items():
                    if tname.endswith('_' + kind) and side in slot[1]:
                        item = i
            if item is not None and 8 <= item <= 13 and level[item]:  # (a cracked window: WINDOW_DAMAGE0 / 1 / 2)
                dn = f'WINDOW_DAMAGE{level[item] - 1}'
                if dn in by_name:
                    tname, t = dn, by_name[dn]
            if item is not None and item in (4, 5, 6, 7) and level[item] >= 3:  # (a broken lamp: <CAR>_<LAMP>_DAMAGED)
                lights |= 4 if item < 6 else 8
            for bit, kind in ((4, 'HEADLIGHT'), (8, 'BRAKELIGHT')):  # (broken lamps: the game's <CAR>_<LAMP>_DAMAGED, its name cut at 23)
                if t is not None and lights & bit and tname.endswith('_' + kind):
                    dn = next((n for n in by_name if n.startswith(tname + '_DAM')), None)
                    if dn:
                        tname, t = dn, by_name[dn]
            for bit, kind in ((1, 'HEADLIGHT'), (2, 'BRAKELIGHT')):
                if t is not None and lights & bit and tname.endswith('_' + kind):
                    glow = True
                    if tname + '_ON' in by_name:
                        tname, t = tname + '_ON', by_name[tname + '_ON']
                    else:
                        tname = tname + ' (lit)'
            tex = -1
            if t is not None:
                if tname not in tex_of:
                    tex_of[tname] = len(textures)
                    im = nfs_image(t)
                    if tname.endswith(' (lit)'):  # (no lit texture on the disc: the lamp brightened)
                        im = Image.merge('RGBA', [c.point(lambda v: min(255, int(v * 1.9 + 30))) for c in im.convert('RGB').split()] + [im.getchannel('A')])
                    textures.append(im)
                    tex_names.append(tname)
                tex = tex_of[tname]
            alpha = tex >= 0 and textures[tex].getextrema()[3][0] < 250
            glossy = bool(tname and re.search(r'_SKIN\d+B?$', tname))  # (a skin's alpha is its gloss: drawn opaque)
            pos, nrm, uv, tri_ids, dk = [], [], [], [], []
            acc = item_at.setdefault(item, [0.0, 0.0, 0.0, 0]) if item is not None and m['name'].endswith('_A') else None
            for si, st in enumerate(strips):
                for tri in st['tris']:
                    for i in tri:
                        if acc is not None:
                            for k3 in range(3):
                                acc[k3] += st['pos'][i][k3]
                            acc[3] += 1
                        if keys is not None:
                            k = st['base'] + i
                            dk.append(keys[k] if k < len(keys) else 0)
                        x, y, z = st['pos'][i]
                        pos += (x, z, -y)  # (the game's Z up -> the page's Y up)
                        nx, ny, nz = st['nrm'][i] if i < len(st['nrm']) else (0, 0, 127)
                        nrm += (nx / 127, nz / 127, -ny / 127)
                        uv += st['uv'][i] if i < len(st['uv']) else (0.0, 0.0)
            ps, state = (1, 1) if alpha and not glossy else (0, 0)
            mat = [1, 1, 1, 1e-6 if glossy or not alpha else 1, 1, 1, 1, 0.0, 0.15, 0.15, 0.15, 24, 0, 0, 0, 0.0]
            if glow:
                mat[12:15] = [1.0, 1.0, 1.0]  # (the NFS shading's emissive: lit lamps are not shaded)
            parts.append({'name': f'{m["name"]} {tname or ("%08X" % h if h is not None else "untextured")}', 'pass': ps, 'branch': 0,
                          'state': state, 'tex': tex, 'mat': mat, 'pos': pos, 'nrm': nrm, 'uv': uv, 'solid': m['name'],
                          'texname': tname, 'hide': bool(re.search(r'SCUFFS|_TIRE_|_BRAKE_', m['name']))})
            if item is not None:
                parts[-1]['item'] = item
            if keys is not None:  # (the game's dents: a BodyDamageKey per drawn vertex, NATIVE_ADDON_CARS_PLAN.md)
                parts[-1]['dmg'] = dk
                parts[-1]['scuff'] = m['name'].endswith('_SCUFFS')
    skins = sorted({int(x) for n in by_name for x in re.findall(rf'^{re.escape(name)}_SKIN(\d+)$', n)})
    sizes = [list(im.size) for im in textures]
    if hd:
        import panel_lines
        for i, n in enumerate(list(tex_names)):
            if not re.search(r'_SKIN\d+B?$', n):
                continue
            # the car's paints share one layout: the paint mask and the lines from all of them (panel_lines.shared)
            sm = re.match(r'^(.*_SKIN)\d+(B?)$', n)
            key = (name, sm.group(2))
            if key not in _panel_common:
                skins = [nfs_image(t) for nn, t in sorted(by_name.items()) if re.fullmatch(re.escape(sm.group(1)) + r'\d+' + sm.group(2), nn)]
                _panel_common[key] = panel_lines.car_map(skins, f'{name}{sm.group(2)}')
            sharp, normal, groove, _lines = panel_lines.make(textures[i], cmap=_panel_common[key])
            textures[i] = sharp
            if hd >= 2:  # the groove normal map (alpha: the gap itself), for the parts on this skin
                normal = normal.convert('RGBA')
                normal.putalpha(groove)
                textures.append(normal)
                tex_names.append(n + ' (groove normals)')
                sizes.append(list(sizes[i]))
                for p in parts:
                    if p['tex'] == i:
                        p['nmap'] = len(textures) - 1
    for p in parts:
        p['nfs'] = 1
        p['refl'] = 1 if p['texname'] and re.search(r'_SKIN\d+B?$', p['texname']) else 0
    out = {'parts': parts, 'wrap': [[True, True]] * len(textures), 'nfs': True, 'skins': skins, 'tex_names': tex_names,
           'tex_sizes': sizes, 'cop': name if cop else None, 'dmgbox': list(dmg['box']) if 'box' in dmg else None}
    # each breakable's place (the game's: its marker; a window or a lamp without one: the middle of its glass), game axes x, y
    out['breakables'] = []
    for i, (ph, f) in enumerate(BREAKABLES):
        at = marks.get(ph)
        if at is None and i in item_at and item_at[i][3]:
            a_ = item_at[i]
            at = (a_[0] / a_[3], a_[1] / a_[3], a_[2] / a_[3])
        if at is not None:
            out['breakables'].append({'item': i, 'at': [at[0], at[1]], 'f': list(f)})
    if cop:
        import livery_editor
        # (the lead 2026-12-16: the saved livery only showed in the Livery mode) the saved skin, as the game wears it, in every mode
        made = os.path.join(livery_editor.OUT, name + '_COP_SKIN1_big.png')
        if os.path.exists(made) and name + '_SKIN1' in tex_names:
            i = tex_names.index(name + '_SKIN1')
            textures[i] = Image.open(made).convert('RGBA')
            # (tex_sizes keeps the game's size: the Livery mode makes its canvas from it, x 4, and lays the saved paint layer on at that size - the
            # saved skin's own 4x size put the lead's paint in a quarter of the canvas, 2026-12-22: "it loaded for a second then gone")
        if livery_editor.relaid(name):  # (its skin laid out again: no two panels on the same texels)
            return livery_editor.relaid_car(name, out, textures)
    return out, textures  # (at their real size: the disc's coordinates are of it)


# ---- the game's body damage (NATIVE_ADDON_CARS_PLAN.md "The game's body damage"): chunk 0x00034030 per damageable solid
# (BodyDamageInfo 0x54 at the chunk's data +0: bTNode, Name[32] +8, NameHash, BBoxMin / BBoxMax / Center (x, y), NumVertices +0x44, NumKeys +0x48,
# pKeys, pVertexIndices; the keys right after it, data +0x54), run-length over the solid's vertices in its strips' order: bits 0-2 the repeat, 3-7 the sector, 8-13 the
# colour step, 14-19 / 20-25 / 26-31 the dent x / y / z (signed, x 0.02 m)
DAMAGE_INFO = 0x00034030


def damage_tables(d):
    """solid name -> one raw key (u32) per vertex; 'box' -> (minx, miny, maxx, maxy) of the first table"""
    from nfs_formats import walk
    out = {}
    for _dep, off, cid, size in walk(d):
        if cid != DAMAGE_INFO:
            continue
        b = off + 8
        name = d[b + 8:b + 40].split(b'\0')[0].decode('latin-1')
        mnx, mny, mxx, mxy = struct.unpack_from('<4f', d, b + 0x2C)
        nv, nk = struct.unpack_from('<ii', d, b + 0x44)
        keys = struct.unpack_from('<%dI' % nk, d, b + 0x54)  # (right after the info, as LoaderBodyDamage's pKeys = chunk + 0x5C: +0x5C here was 8 bytes late - every dent two vertices off, the lead's shards)
        per = []
        for k in keys:
            per += [k] * ((k & 7) + 1)
        out[name] = per[:nv]
        out.setdefault('box', (mnx, mny, mxx, mxy))
    return out


# our cars' dents (the lead 2026-12-16: "tools to add damage to others"; the deformation the HP2 way): exports/<code>/<code>_DAMAGE.bin
# beside the body file - b'NFSDMG01', u32 vertex count, then one u32 a body vertex (the .gt3m's prims in order, each prim's vertices
# in order) in the game's BodyDamageKey layout (bits 3-7 sector in the GAME car's frame: forward = the file's -z, left = -x;
# 8-13 colour step; 14-19 / 20-25 / 26-31 the dent's x / y / z in the BODY FILE's own axes, signed, x 0.02 m; repeat 0). Read by the
# game's add-on car path (H160): position = rest + dent x 0.02 x the visible damage of its sector. Then optionally b'SCUF' and one
# byte a vertex: the scuff layer's weight (EA's SKRATCHES texture over the paint there, shown where its sector's damage is over half).
def damage_file(body_path):
    f = re.sub(r'_body3?\.gt3m$', '_DAMAGE.bin', body_path)
    if not os.path.exists(f):
        return None
    d = open(f, 'rb').read()
    if d[:8] != b'NFSDMG01':
        return None
    n, = struct.unpack_from('<I', d, 8)
    keys = list(struct.unpack_from('<%dI' % n, d, 12))
    at = 12 + 4 * n
    scuff = list(d[at + 4:at + 4 + n]) if d[at:at + 4] == b'SCUF' and len(d) >= at + 4 + n else None
    return keys, scuff


def save_damage(body):
    code = re.sub(r'\W', '', str(body['code']))
    keys = [int(k) & 0xFFFFFFFF for k in body['keys']]
    out = os.path.join(EXPORTS, code, f'{code}_DAMAGE.bin')
    data = b'NFSDMG01' + struct.pack('<I', len(keys)) + struct.pack('<%dI' % len(keys), *keys)
    if body.get('scuff'):  # (then b'SCUF' and a byte a vertex: the scuff layer's weight there, 0 .. 255)
        sc = bytes(max(0, min(255, int(x))) for x in body['scuff'][:len(keys)])
        data += b'SCUF' + sc.ljust(len(keys), b'\0')
    open(out, 'wb').write(data)
    _cache.clear()
    return f'saved {len(keys)} vertices: exports/{code}/{code}_DAMAGE.bin'


# the Lights tab (the lead 2026-12-17: "edit the position of lights, the glint in particular ... which lights will be passive on during dawn / evening / night"):
# exports/<code>/<code>_LIGHTS.txt, read by the game while it runs (native/gt3_body.cpp poll_lights): "head|tail|brake|reverse x y z" a glint (tail: on by itself, brake: the pedal) (the body file's axes: right, up,
# back; metres) and "on head|tail d o e n w c" lit by themselves by day / overcast / evening / night / dawn (the game's TimeOfDay 0 .. 4) and in the car select
# (the lead 2026-12-17: "do this for every car even vanilla") a game car (nfs_<CAR>, our police cars nfs_cop_<CAR>): exports/vanilla_lights/<code>_LIGHTS.txt, the same axes
LIGHT_KINDS = ('head', 'semi', 'fog', 'tail', 'brake', 'reverse')


def lights_path(code):
    return os.path.join(EXPORTS, 'vanilla_lights' if code.startswith('nfs_') else code, f'{code}_LIGHTS.txt')


def game_lights(code):
    """a game car's own light sources: its PositionMarkers by the names CarRenderInfo::CreateCarLightFlares takes (x forward, y left, z up -> right, up, back)"""
    import nfs_models as nm
    from nfs_formats import load, walk
    kinds = {0x4AE7F96F: ('head',), 0xACEC665C: ('head',), 0x5F09C5E2: ('tail', 'brake'), 0x7EFCF06F: ('tail', 'brake'), 0x34970013: ('tail', 'brake'),
             0x944E5339: ('reverse',), 0xBEA9AEE6: ('reverse',)}
    name = re.sub(r'^nfs_(cop_)?', '', code)
    path = os.path.join(NFS_ASSETS, 'CARS', name, 'GEOMETRY.BIN')
    if not os.path.exists(path):
        return []
    d, out, pivot = load(path), [], (0.0, 0.0, 0.0)
    for s in nm.solids(d):  # (the lead: the F1's lights lay half a metre under it) the markers less the body's PivotMatrix.v3, as CarRenderInfo does (PivotPosition)
        if nm.SOLID_HDR in s:
            h = nm.aligned(s[nm.SOLID_HDR][0])
            if d[h + 0x10:h + 0x28].split(b'\0')[0].decode('latin-1') == name + '_A':
                pivot = struct.unpack_from('<3f', d, h + 0x90)
    for _dep, off, cid, size in walk(d):
        if cid == 0x34013:
            for i in range(8, size - 0x1F, 0x20):
                x, y, z = (v - o for v, o in zip(struct.unpack_from('<3f', d, off + 8 + i + 16), pivot))
                for kind in kinds.get(struct.unpack_from('<I', d, off + 8 + i + 8)[0], ()):
                    out.append({'kind': kind, 'p': [round(-y, 5), round(z, 5), round(-x, 5)]})
    return out


def lights_of(code):
    out = {'saved': None, 'table': []}
    if code.startswith('nfs_cop_'):
        import livery_editor
        if code[8:] in livery_editor.GT:  # (a Gran Turismo body: its lights are that car's)
            return dict(out, other=True)
    if code.startswith('nfs_'):
        out['table'] = game_lights(code)
    f = os.path.join(EXPORTS, code, 'lamps.txt')
    if os.path.exists(f):
        for w in (l.split() for l in open(f)):
            if len(w) == 4 and w[0] in ('head', 'tail', 'brake'):
                out['table'].append({'kind': w[0], 'p': [float(v) for v in w[1:]]})
    if code.startswith('nfs_cop_') and not os.path.exists(lights_path(code)):
        out['saved'] = lights_of('nfs_' + code[8:])['saved']  # (the same body: its road car's until it has its own, as the game does)
    if os.path.exists(lights_path(code)):
        got = {'lamps': [], 'on': {}, 'semi': 0.75}
        for w in (l.split() for l in open(lights_path(code))):
            if len(w) in (7, 8) and w[0] == 'on':
                got['on'][w[1]] = ([int(v) for v in w[2:]] + [1])[:6]
            elif w[:2] == ['level', 'semi'] and len(w) == 3:
                got['semi'] = float(w[2])
            elif len(w) == 4 and w[0] in LIGHT_KINDS:
                got['lamps'].append({'kind': w[0], 'p': [float(v) for v in w[1:]]})
        out['saved'] = got
    return out


def save_lights(body):
    code = re.sub(r'\W', '', str(body['code']))
    path = lights_path(code)
    if body.get('reset'):  # (the game's own again; his file kept beside it)
        if os.path.exists(path):
            os.replace(path, path + '.before_reset')
        return "back to the game's own lights (your last save kept as .before_reset)"
    lines = [f"on {k} {' '.join(str(int(bool(v))) for v in body['on'][k][:6])}" for k in ('head', 'tail', 'fog', 'semi') if k in body['on']]
    lines.append(f"level semi {min(1.0, max(0.0, float(body.get('semi', 0.75)))):.2f}")  # (of a headlight's brightness)
    for l in body['lamps']:
        if l['kind'] not in LIGHT_KINDS or len(l['p']) != 3 or not all(abs(float(v)) < 6 for v in l['p']):
            raise ValueError(f'a light out of place: {l}')
        lines.append(f"{l['kind']} " + ' '.join(f'{float(v):.4f}' for v in l['p']))
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path + '.new', 'w') as f:
        f.write('\n'.join(lines) + '\n')
        f.flush()
        os.fsync(f.fileno())  # (on the disk before it takes the old one's place: power cuts)
    if os.path.exists(path):  # (the save before this one)
        shutil.copyfile(path, path + '.before')
    os.replace(path + '.new', path)  # (whole at once: the game may be reading it)
    return f"saved {len(body['lamps'])} lights: {os.path.relpath(path, os.path.dirname(EXPORTS))}"


# the Plates tab (the lead 2026-12-22: "manual placement of plate is best just like headlights, make a tab for the workbench called plates"): a GT car's
# exports/<code>/plates.txt - "hide <texture>" (GT4's own plate parts, kept as they are) and "plate x y z nx ny nz halfwidth halfheight" (the centre, the outward
# facing, half its size; the body file's frame: x across, y up, the tail at +z - this viewer's), read by the game while it runs (native/gt3_body.cpp poll_plates)
def plates_path(code):
    return os.path.join(EXPORTS, code, 'plates.txt')


def plate_style(number):
    """the car's plate style in scripts/hp2_plates.py's PLATES ('eu' 520 x 110 mm, 'us' 305 x 152, 'jp' 330 x 165), any workspace's (the newest first)"""
    # (its own tree's first - the release's; on the desk then the other workspaces')
    for f in [os.path.join(ROOT, 'scripts', 'hp2_plates.py')] + [os.path.join(os.path.dirname(ROOT), w, 'scripts', 'hp2_plates.py')
                                                                   for w in ('Recomp-ghost', 'Recomp-helper', 'Recomp')]:
        if os.path.exists(f):
            m = re.search(r'\b%d: \(\'[^\']*\', \'(\w+)\'\)' % int(number), open(f).read())
            if m:
                return m.group(1)
    return 'eu'


def plates_of(code):
    if code.startswith('nfs_') or not os.path.isdir(os.path.join(EXPORTS, code)):
        return {'other': True}
    out = {'plates': [], 'hide': [], 'saved': os.path.exists(plates_path(code))}
    if out['saved']:
        for w in (l.split() for l in open(plates_path(code))):
            if len(w) == 2 and w[0] == 'hide':
                out['hide'].append(int(w[1]))
            elif len(w) == 9 and w[0] == 'plate':
                v = [float(x) for x in w[1:]]
                out['plates'].append({'c': v[0:3], 'n': v[3:6], 'hw': v[6], 'hh': v[7]})
    return out


def save_plates(body):
    code = re.sub(r'\W', '', str(body['code']))
    if code.startswith('nfs_') or not os.path.isdir(os.path.join(EXPORTS, code)):
        raise ValueError('not a Gran Turismo car of ours')
    path = plates_path(code)
    lines = [f'hide {h}' for h in plates_of(code).get('hide', [])]  # (GT4's own plate parts: as they were)
    for q in body['plates']:
        c, n, hw, hh = [float(x) for x in q['c']], [float(x) for x in q['n']], float(q['hw']), float(q['hh'])
        if len(c) != 3 or len(n) != 3 or not all(abs(x) < 6 for x in c) or not (0.02 < hw < 0.6 and 0.01 < hh < 0.4):
            raise ValueError(f'a plate out of place: {q}')
        ln = (n[0] ** 2 + n[1] ** 2 + n[2] ** 2) ** 0.5 or 1
        lines.append('plate ' + ' '.join(f'{x:.5f}' for x in c + [x / ln for x in n] + [hw, hh]))
    with open(path + '.new', 'w') as f:
        f.write('\n'.join(lines) + '\n')
        f.flush()
        os.fsync(f.fileno())
    if os.path.exists(path):  # (the save before this one)
        shutil.copyfile(path, path + '.before')
    os.replace(path + '.new', path)  # (whole at once: the game may be reading it)
    return f"saved {len(body['plates'])} plates: {os.path.relpath(path, os.path.dirname(EXPORTS))}"


# the Snow tab (the lead 2026-12-17: "I want to hand edit the snow", "Check the existing snow implementation on the cars, will be editing that"): the snow painted on a car's
# body, a grid of weights round it - b'NFSSNOW1', 3 u32 the cells along / across / up (128 56 40), 3 floats the first cell's place (forward, left, up; metres), 3 floats a
# cell's sides, then a byte a cell (along first). exports/<code>/<code>_SNOW.bin, a game car's exports/vanilla_snow/nfs_<CAR>_SNOW.bin; read by the game while it runs
# (native/car_snow.cpp). No file: the game's own coat on its own cars (gpu_renderer.cpp car_snow), none on ours
SNOW_GRID = (128, 56, 40)


def snow_code(code):
    """a police car of ours wears its road car's body: one snow for both; None: a Gran Turismo body, edited on that car"""
    if code.startswith('nfs_cop_'):
        import livery_editor
        return None if code[8:] in livery_editor.GT else 'nfs_' + code[8:]
    return code


def snow_path(code):
    return os.path.join(EXPORTS, 'vanilla_snow' if code.startswith('nfs_') else code, f'{code}_SNOW.bin')


def snow_of(code):
    import base64
    of = snow_code(code)
    if of is None:
        return {'other': True}
    n = SNOW_GRID[0] * SNOW_GRID[1] * SNOW_GRID[2]

    def read(path):
        d = open(path, 'rb').read() if os.path.exists(path) else b''
        if d[:8] != b'NFSSNOW1' or struct.unpack_from('<3I', d, 8) != SNOW_GRID or len(d) != 44 + n:
            return None
        return {'lo': struct.unpack_from('<3f', d, 20), 'cell': struct.unpack_from('<3f', d, 32), 'data': base64.b64encode(d[44:]).decode()}
    # (auto: the snow of a car he has not painted - the game's coat and his nose snow, scripts/car_snow_auto.py)
    return {'saved': read(snow_path(of)), 'auto': read(os.path.join(EXPORTS, 'auto_snow', of + '_SNOW.bin'))}


def save_snow(body):
    import base64
    code = snow_code(re.sub(r'\W', '', str(body['code'])))
    if not code:
        raise ValueError('edit the snow on that car itself')
    path = snow_path(code)
    if body.get('reset'):  # (the game's own again; his file kept beside it)
        if os.path.exists(path):
            os.replace(path, path + '.before_reset')
        return "back to the automatic snow (your last save kept as .before_reset)"
    data, lo, cell = base64.b64decode(body['data']), [float(v) for v in body['lo']], [float(v) for v in body['cell']]
    if len(data) != SNOW_GRID[0] * SNOW_GRID[1] * SNOW_GRID[2] or len(lo) != 3 or len(cell) != 3 or not all(0.001 < v < 1 for v in cell) or not all(abs(v) < 20 for v in lo):
        raise ValueError('not a snow grid')
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path + '.new', 'wb') as f:
        f.write(b'NFSSNOW1' + struct.pack('<3I6f', *SNOW_GRID, *lo, *cell) + data)
        f.flush()
        os.fsync(f.fileno())  # (power cuts)
    if os.path.exists(path):
        shutil.copyfile(path, path + '.before')
    os.replace(path + '.new', path)
    return f'saved: {os.path.relpath(path, os.path.dirname(EXPORTS))}'


def dent_donor(name):
    """a vanilla car's own dents to copy onto our cars (the lead 2026-12-16: damage the HP2 way, not a shrunk car): its LOD A
    body's vertices (game axes: x forward, y left, z up) with their BodyDamageKeys, and the box they span"""
    import nfs_models as nm
    from nfs_formats import load
    d = load(os.path.join(NFS_ASSETS, 'CARS', name, 'GEOMETRY.BIN'))
    T = damage_tables(d)
    scuff = None  # (its scuff layer: EA's SKRATCHES mesh over the body, shown past half damage)
    for s_ in nm.solids(d):
        if {nm.SOLID_HDR, nm.STRIP_TABLE, nm.STRIP_DATA} <= s_.keys():
            m = nm.decode_solid(d, s_)
            if m['name'] == name + '_SCUFFS':
                P, tris, base = [], [], 0
                for st in m['strips']:
                    P += st['pos']
                    tris += [base + i for tri in st['tris'] for i in tri]
                    base += len(st['pos'])
                scuff = {'pos': [round(c, 4) for p in P for c in p], 'tris': tris}
    for s_ in nm.solids(d):
        if not {nm.SOLID_HDR, nm.STRIP_TABLE, nm.STRIP_DATA} <= s_.keys():
            continue
        m = nm.decode_solid(d, s_)
        if m['name'] == name + '_A' and m['name'] in T:
            P, tris, base = [], [], 0
            for st in m['strips']:
                P += st['pos']
                tris += [base + i for tri in st['tris'] for i in tri]
                base += len(st['pos'])
            keys = T[m['name']][:len(P)]
            box = [min(p[k] for p in P) for k in range(3)] + [max(p[k] for p in P) for k in range(3)]
            # (the triangles too: the dents are a field over the surface, interpolated in a triangle - not one vertex each)
            return {'pos': [round(c, 4) for p in P for c in p], 'keys': keys, 'box': box, 'tris': tris, 'scuff': scuff}
    return None


def garage():
    """every car we have, for the redesigned viewer's garage: the game's own (vanilla, police, traffic), our GT imports by
    their car number (native/gt3_body.cpp + native/roster/gt3_body_rows.inc; a GT4 body swap: native/gt3_body.cpp
    kGt4Bodies), the police livery cars; classes from native/car_classes.hpp"""
    root = os.path.join(ROOT, 'native')
    # (and the other workspace's: a car the helper is adding - the GT90, car 139 - before it is merged; ours first)
    # (2026-12-22: and the master's own copy, Recomp-ghost - the Evo IV, car 140 - so the Plates tab has it before a merge)
    others = [os.path.join(os.path.dirname(ROOT), w, 'native') for w in ('Recomp-helper', 'Recomp', 'Recomp-ghost') if w != os.path.basename(ROOT)]
    roots = [root] + [o for o in others if os.path.isdir(o)]
    # (the release's setup: its made roster tables are in NFS_ROSTER_DIR, not native/roster)
    made = os.environ.get('NFS_ROSTER_DIR')
    at = lambda r, name: os.path.join(made, name[7:]) if made and name.startswith('roster' + os.sep) else os.path.join(r, name)
    read = lambda name: ''.join(open(at(r, name)).read() for r in (roots[:1] if made else roots) if os.path.exists(at(r, name)))
    cc = read('car_classes.hpp')
    by_name = dict(re.findall(r'\{"(\w+)", "(\w+)"\}', cc))
    by_num = {int(a): b for a, b in re.findall(r'\{(\d+), "(\w+)"\},', cc)}
    out = []
    police = {'BMWM5COP', 'CORVETTECOP', 'LAMBOCOP', 'MUSTANGCOP', 'CROWNVIC'}
    for c in nfs_cars():
        n = c['code'][4:]
        grp = by_name.get(n) or ('Police' if n in police else 'Traffic')
        out.append({'code': c['code'], 'name': n.replace('_', ' ').title(), 'group': grp, 'src': 'game', 'damage': True})
    body = read('gt3_body.cpp')
    rows = body + read(os.path.join('roster', 'gt3_body_rows.inc'))
    swap = {int(a): b for a, b in re.findall(r'\{(\d+), "(\w+)", [\d.]+f / [\d.]+f\}', body)}
    eng = read('gt3_engine.cpp') + read(os.path.join('roster', 'gt3_engine_rows.inc'))
    names = {int(a): b.strip() for a, b in re.findall(r'\{(\d+), "\w+"\},\s*//\s*([^(\n]+)', cc)}  # (car_classes.hpp's comments)
    names.update({int(a): b for a, b in re.findall(r'\{(\d+), "\w+", "\d+", "the ([^"]+)"', eng)})
    seen = set()
    for num, code in re.findall(r'\{(\d+), "[A-Z0-9_]+", "(\w+)", "\w*",', rows):
        name = names.get(int(num), code)
        num = int(num)
        if num in seen:
            continue
        seen.add(num)
        code = swap.get(num, code)
        d = os.path.join(EXPORTS, code)
        src = 'new' if os.path.exists(os.path.join(d, f'{code}_body3.gt3m')) else 'old' if os.path.exists(os.path.join(d, f'{code}_body.gt3m')) else None
        if not src:
            continue
        out.append({'code': code, 'name': name.strip(), 'number': num, 'group': by_num.get(num, 'Cut'), 'src': src,
                    'check': bool(dump_dir(code))})
    import livery_editor
    for c in livery_editor.cars():
        out.append({'code': c['code'], 'name': re.sub(r'^NFS POLICE | - livery editor$', '', c['name']), 'group': 'Police',
                    'src': 'game', 'livery': True, 'damage': not c['code'][8:] in livery_editor.GT})
    return out


def car(source, code, skin=1, hd=0, lights=0, brk=''):
    key = (source, code, skin, hd, lights, brk)
    if key not in _cache:
        if code.startswith('nfs_'):
            if source != 'game':
                return None
            _cache[key] = nfs_car(code, skin, hd, lights, brk)
        elif source == 'game':
            _cache[key] = game_car(code)
        else:
            path = os.path.join(EXPORTS, code, f'{code}_body3.gt3m' if source == 'new' else f'{code}_body.gt3m')
            if not os.path.exists(path):
                return None
            _cache[key] = gt3m_car(path, source == 'old')
    return _cache[key]


class Handler(http.server.BaseHTTPRequestHandler):
    def send(self, body, kind):
        self.send_response(200)
        self.send_header('Content-Type', kind)
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        path = urllib.parse.urlparse(self.path).path
        try:
            if path in ('/', '/index.html'):
                return self.send(open(PAGE, 'rb').read(), 'text/html')
            if path == '/old':  # (the viewer before the 2026-12-16 redesign, kept until the lead lets it go)
                return self.send(open(os.path.join(HERE, 'gt_viewer', 'old.html'), 'rb').read(), 'text/html')
            m = re.match(r'^/dmgdonor/(\w+)\.json$', path)
            if m:
                return self.send(json.dumps(dent_donor(m.group(1))).encode(), 'application/json')
            if path == '/skratches.png':  # (EA's scuff texture, every car's)
                return self.send(png(nfs_image(next(t for n, t in nfs_textures().values() if n == 'SKRATCHES'))), 'image/png')
            if path == '/garage':
                return self.send(json.dumps(garage()).encode(), 'application/json')
            if path == '/cars':
                import livery_editor
                return self.send(json.dumps(livery_editor.cars() + nfs_cars() + cars()).encode(), 'application/json')
            if path.startswith('/livery/'):  # (the police livery editor: scripts/livery_editor.py)
                import livery_editor as le
                m = re.match(r'^/livery/(\w+)/base_(black|made|stock)\.png$', path)
                if m:
                    return self.send(le.base(m.group(1), m.group(2)), 'image/png')
                if path == '/livery/decals.json':
                    return self.send(json.dumps(le.decals()).encode(), 'application/json')
                m = re.match(r'^/livery/decal/(\w+)\.png$', path)
                if m:
                    return self.send(le.decal(m.group(1)), 'image/png')
                m = re.match(r'^/livery/(\w+)/bars\.json$', path)
                if m:
                    return self.send(json.dumps(le.bars(m.group(1))[0]).encode(), 'application/json')
                m = re.match(r'^/livery/(\w+)/bartex/(\d+)\.png$', path)
                if m:
                    return self.send(le.bars(m.group(1))[1][int(m.group(2))], 'image/png')
                m = re.match(r'^/livery/(\w+)/bumper\.json$', path)
                if m:
                    return self.send(json.dumps(le.bumper(m.group(1))).encode(), 'application/json')
                if path == '/livery/plate.png':
                    return self.send(le.plate(), 'image/png')
                m = re.match(r'^/livery/(\w+)/mirror\.bin$', path)
                if m and (m.group(1) in le.COPS or m.group(1) in le.GT):
                    return self.send(le.mirror(m.group(1)), 'application/octet-stream')
                m = re.match(r'^/livery/(\w+)/state\.json$', path)
                if m:
                    return self.send(json.dumps(le.state(m.group(1))).encode(), 'application/json')
                m = re.match(r'^/livery/(\w+)/paint\.png$', path)
                if m and os.path.exists(os.path.join(le.OUT, m.group(1) + '_livery_paint.png')):
                    return self.send(open(os.path.join(le.OUT, m.group(1) + '_livery_paint.png'), 'rb').read(), 'image/png')
            qs = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
            skin, hd, lights = int((qs.get('skin') or ['1'])[0]), int((qs.get('hd') or ['0'])[0]), int((qs.get('lights') or ['0'])[0])
            brk = re.sub(r'[^0-3]', '', (qs.get('brk') or [''])[0])[:15]
            m = re.match(r'^/(game|new|old)/(\w+)\.json$', path)
            if m:
                c = car(m.group(1), m.group(2), skin, hd, lights, brk)
                if not c:
                    return self.send(b'{"parts": []}', 'application/json')
                data, textures = c
                return self.send(json.dumps(dict(data, textures=len(textures))).encode(), 'application/json')
            m = re.match(r'^/(game|new|old)/(\w+)/(\d+)\.png$', path)
            if m:
                c = car(m.group(1), m.group(2), skin, hd, lights, brk)
                return self.send(png(c[1][int(m.group(3))]), 'image/png')
            m = re.match(r'^/plates/(\d+)\.png$', path)  # (the car's own plate picture: exports/plates/<car number>.plt, scripts/hp2_plates.py)
            if m:
                import struct
                from PIL import Image
                p = os.path.join(EXPORTS, 'plates', m.group(1) + '.plt')
                if not os.path.exists(p):
                    self.send_response(404)
                    self.end_headers()
                    return
                d = open(p, 'rb').read()
                w, h = struct.unpack_from('<HH', d, 4)
                im = Image.frombytes('RGBA', (w, h), d[8:8 + w * h * 4])
                im.putalpha(Image.eval(im.getchannel('A'), lambda a: 255 if a else 0))  # (its alpha is reflectivity in the game: shown solid)
                im = Image.merge('RGBA', [Image.eval(c, lambda v: min(255, int(v * 1.6))) for c in im.split()[:3]] + [im.getchannel('A')])  # (as the game lights it: its 156 grey reads white)
                return self.send(png(im), 'image/png')
            m = re.match(r'^/plates/(\w+)\.json$', path)
            if m:
                out = plates_of(m.group(1))
                n = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query).get('n', [''])[0]
                if n.isdigit():
                    out['style'] = plate_style(n)
                return self.send(json.dumps(out).encode(), 'application/json')
            m = re.match(r'^/lights/(\w+)\.json$', path)
            if m:
                return self.send(json.dumps(lights_of(m.group(1))).encode(), 'application/json')
            m = re.match(r'^/paint/(\w+)/(\d+)/(\d+)\.png$', path)
            if m:
                return self.send(paint_png(m.group(1), int(m.group(2)), int(m.group(3))), 'image/png')
            m = re.match(r'^/snow/(\w+)\.json$', path)
            if m:
                return self.send(json.dumps(snow_of(m.group(1))).encode(), 'application/json')
            m = re.match(r'^/lamps/(\w+)\.json$', path)
            if m:  # GT4's own lamp table (scripts/gt4_lamps.py: exports/<code>/lamps.json), {} when the car has none
                f = os.path.join(EXPORTS, m.group(1), 'lamps.json')
                return self.send(open(f, 'rb').read() if os.path.exists(f) else b'{}', 'application/json')
            m = re.match(r'^/report/([\w.-]+)\.json$', path)
            if m:  # a saved report's state (the page reopens its exact view: ?report=<folder>)
                d = os.path.join(ROOT, 'screenshots', 'viewer_reports', m.group(1))
                r = json.load(open(os.path.join(d, 'report.json')))
                pic = os.path.join(d, 'picture.png')
                if os.path.exists(pic):
                    r['picture_size'] = list(Image.open(pic).size)
                return self.send(json.dumps(r).encode(), 'application/json')
            if path == '/reload':
                _cache.clear()
                _panel_common.clear()
                return self.send(b'ok', 'text/plain')
        except Exception as e:  # (shown in the page's log)
            self.send_response(500)
            self.end_headers()
            self.wfile.write(repr(e).encode())
            return
        self.send_response(404)
        self.end_headers()

    def do_POST(self):
        """a report from the page: its picture with the lead's red marks, his note, the view's state and the parts under the
        marks -> screenshots/viewer_reports/<time>/, and a line in coord/INBOX_master.md for the master"""
        if urllib.parse.urlparse(self.path).path == '/snow/save':  # (the Snow tab)
            try:
                return self.send(save_snow(json.loads(self.rfile.read(int(self.headers.get('Content-Length', 0))))).encode(), 'text/plain')
            except Exception as e:
                self.send_response(500)
                self.end_headers()
                self.wfile.write(repr(e).encode())
                return
        if urllib.parse.urlparse(self.path).path == '/plates/save':  # (the Plates tab)
            try:
                return self.send(save_plates(json.loads(self.rfile.read(int(self.headers.get('Content-Length', 0))))).encode(), 'text/plain')
            except Exception as e:
                self.send_response(500)
                self.end_headers()
                self.wfile.write(repr(e).encode())
                return
        if urllib.parse.urlparse(self.path).path == '/lights/save':  # (the Lights tab)
            try:
                return self.send(save_lights(json.loads(self.rfile.read(int(self.headers.get('Content-Length', 0))))).encode(), 'text/plain')
            except Exception as e:
                self.send_response(500)
                self.end_headers()
                self.wfile.write(repr(e).encode())
                return
        if urllib.parse.urlparse(self.path).path == '/damage/save':  # (our cars' dents: the damage tools)
            try:
                return self.send(save_damage(json.loads(self.rfile.read(int(self.headers.get('Content-Length', 0))))).encode(), 'text/plain')
            except Exception as e:
                self.send_response(500)
                self.end_headers()
                self.wfile.write(repr(e).encode())
                return
        if urllib.parse.urlparse(self.path).path == '/livery/save':  # (the police livery editor: scripts/livery_editor.py)
            try:
                import livery_editor
                body = json.loads(self.rfile.read(int(self.headers.get('Content-Length', 0))))
                return self.send(livery_editor.save(body).encode(), 'text/plain')
            except Exception as e:
                self.send_response(500)
                self.end_headers()
                self.wfile.write(repr(e).encode())
                return
        if urllib.parse.urlparse(self.path).path != '/report':
            self.send_response(404)
            self.end_headers()
            return
        import base64
        import datetime
        try:
            body = json.loads(self.rfile.read(int(self.headers.get('Content-Length', 0))))
            stamp = datetime.datetime.now().strftime('%Y-%m-%d_%H-%M-%S')
            car = re.sub(r'\W', '', str(body.get('state', {}).get('car', 'car')))
            out = os.path.join(ROOT, 'screenshots', 'viewer_reports', f'{stamp}_{car}')
            os.makedirs(out, exist_ok=True)
            img = body.get('image', '')
            if img.startswith('data:image/png;base64,'):
                open(os.path.join(out, 'picture.png'), 'wb').write(base64.b64decode(img.split(',', 1)[1]))
            note = str(body.get('note', ''))
            open(os.path.join(out, 'note.txt'), 'w').write(note + '\n')
            json.dump({'state': body.get('state'), 'pen': body.get('pen'), 'parts_under_marks': body.get('parts'),
                       'marks_3d': body.get('marks3d'), 'note': note},
                      open(os.path.join(out, 'report.json'), 'w'), indent=1)
            inbox = os.path.join(ROOT, 'coord', 'INBOX_master.md')
            first = note.strip().splitlines()[0][:160] if note.strip() else '(no note)'
            with open(inbox, 'a') as f:
                f.write(f'\n[{stamp.replace("_", " ")}, from the car viewer] report {os.path.relpath(out, ROOT)}: {first}\n')
            self.send(os.path.relpath(out, ROOT).encode(), 'text/plain')
        except Exception as e:
            self.send_response(500)
            self.end_headers()
            self.wfile.write(repr(e).encode())

    def log_message(self, *a):
        pass


if __name__ == '__main__':
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8765
    print(f'Car viewer (NFS + GT cars): http://127.0.0.1:{port}/  (Ctrl+C to stop)')
    # --lan: answers the local network too (the lead 2026-12-12: the livery editor on his iPad with the Apple Pencil); only
    # this car viewer - the Workbench, which can start programs, stays on this machine
    http.server.ThreadingHTTPServer(('0.0.0.0' if '--lan' in sys.argv else '127.0.0.1', port), Handler).serve_forever()

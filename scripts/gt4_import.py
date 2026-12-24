#!/usr/bin/env python3
"""H108 (the lead 2026-11-17: "fresh start", GT4_IMPORT_PLAN.md): one Gran Turismo 4 car for Hot Pursuit 2 in one command,
on the GT3 roster's rules (GT_CAR_PIPELINE.md section 15 / 15b: the body at its real size, real-size tyres per axle, the
physics track = the drawn one, its own GT4 rim at the BBS size, no driver, the 1.5 cm arch gap). Game data stays in exports/,
never in git.

usage: gt4_import.py <GT4 label> --class C1 --hp 380 --model-car MUSTANG --handling CORVETTE [--type N] [--name "..."] [--zero60 4.5]
                     [--gears "4.227,2.528,..."] [--top-mph 155] [--shapes "shapeN=kind,..."] [--colour 1.0] [--glass-alpha 140] [--reflect 0.35] [--rim-colour 0.5]
       gt4_import.py find <text>                  (GT4 labels whose name has <text>)

From GT4 (exports/gt4/extracted): its model code (CAR_VARIATION), CHASSIS (length / height / wheelbase / mass), the default
tyres (FRONTTIRE / REARTIRE -> TIRESIZE: width x 5 mm, aspect x 5 %, diameter / 10 in), ENGINE (sound bank, power, the
torque curve and its rpm points, the redline) and GEAR (ratios, final); the showroom body car/menu/<code>, the rim
wheel/menu/<code>, the logo piece/car_logo2/<label>.img, the engine / exhaust banks sound/engine|normal0/<soundNum>.

Writes exports/<code>/: <code>_body.gt3m (obj_to_gt3m.py with every shape's kind), <code>_wheel_front|rear.gt3m (stand-in
wheels: the real tyre size at +-half the wheelbase, their outer face 1 cm inside the body at the axle), name_logo.rgba,
raw/sound/engine|normal0/<n>, shapes.png (every shape alone, to check the kinds by eye), import.txt (the rows);
exports/gt4/<code>w.gt3m (the rim).

Shape kinds (the hand sheet's rules of 2026-11-11, now automatic; --shapes overrides any): from model_set.yaml's GS commands
(obj_to_gt3m.shape_rules: alpha-only masks and GT4's reflection layers skipped, colour-only depth-writing shapes glass,
no alpha test opaque, alpha test tested); a colour-only shape without depth writes is a DECAL when it alpha-blends
(BlendFunction(0,1,0,1,0): the road M3's headlight insides / tail lamps) and skipped otherwise (the race M3's lit-lamp
overlays); the largest tested shape (the body) FILLED (its alpha-0 openings black, as GT4 shows them: cut out, the car's far
side showed through); a shape with no yaml entry opaque. Checked against the road M3 GTR's hand list: the same.
Nose: GT4's showroom models have the nose at -z (the W12, both M3s); the fit takes them with nose +1.
"""
import math
import os
import re
import shutil
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gt3_import as g3  # noqa: E402  (the shared rules: Fred pairs, NFS tyres, half tracks, paths)
import gt4_specdb as sdb  # noqa: E402
import obj_to_gt3m  # noqa: E402

ROOT = g3.ROOT
ROSTER = os.environ.get('NFS_ROSTER_DIR') or os.path.join(ROOT, 'native/roster')  # (the setup's made tables: NFS_ROSTER_DIR)
EXPORTS, GT4X, SPECDB = g3.EXPORTS, g3.GT4X, g3.GT4_SPECDB
# GT4_CAR_VOLUME=<an extracted volume>: the car models (car/lod, car/menu) from there - Gran Turismo 4 Spec II's
# (exports/gt4_specii/extracted: its car/lod files differ from the retail game's; the race M3 GTR, 2026-12-13). The rest
# (SpecDB, rims, logos, the sound banks) stays the retail volume's; Spec II's sound comes by gt4_specii_sound.py --rows.
CARX = os.path.expanduser(os.environ.get('GT4_CAR_VOLUME', GT4X))
CLASSES = ['E', 'D2', 'D1', 'C2', 'C1', 'B', 'A']
GAME_CLASS = {'A': 0, 'B': 1, 'C1': 2, 'C2': 2, 'D1': 3, 'D2': 3, 'E': 4}  # CarClass 0 A .. 4 E (car_classes.hpp game_class - 1)


# (the lead 2026-12-22: "It says Road Car in its name texture ... Its heideous") GT4 name logos whose second line goes: only their first
# line is kept, centred in the same picture (the thinnest row between the lines, 1/3 .. 3/4 down, is the cut)
LOGO_FIRST_LINE = {'ja0003'}  # Jaguar XJ220: "Road Car"


def logo_first_line(path):
    import struct
    from PIL import Image
    d = open(path, 'rb').read()
    w, h = struct.unpack_from('<HH', d, 4)
    im = Image.frombytes('RGBA', (w, h), d[8:8 + w * h * 4])
    a = im.getchannel('A').load()
    ink = [sum(a[x, y] for x in range(w)) for y in range(h)]
    cut = min(range(h // 3, h * 3 // 4), key=lambda y: ink[y])
    top = next(y for y in range(cut) if ink[y] > 0)
    part = im.crop((0, top, w, cut))
    out = Image.new('RGBA', (w, h), (0, 0, 0, 0))
    out.paste(part, (0, (h - part.height) // 2))
    open(path, 'wb').write(b'RGBA' + struct.pack('<HH', w, h) + out.tobytes())


def table(name):
    return sdb.Idi(os.path.join(SPECDB, name + '.idi')), sdb.Dbt(os.path.join(SPECDB, name + '.dbt'))


def row_of(name, label):
    idi, dbt = table(name)
    ids = dict(idi.labels())
    if label not in ids:
        sys.exit(f'{label}: not in {name}')
    return dbt.row(dbt.index_of(ids[label]))


def model_code(label):
    r = g3.run([sys.executable, os.path.join(HERE, 'gt4_specdb.py'), SPECDB, 'model', label]).stdout
    m = re.search(r"-> \['(\w+)'", r)
    n = re.search(r"names \['([^']+)'", r)
    if not m:
        sys.exit(f'{label}: no model code')
    return m.group(1), (n.group(1).replace('`', "'") if n else label)


def chassis(label):
    length, height, wb, mass = struct.unpack_from('<4h', row_of('CHASSIS', f'ch_{label}_a'), 0)
    return dict(length=length, height=height, wb=wb, mass=mass)


def tyres(label):
    """(front, rear): (radius m, width m, 'W/A Rd')"""
    sizes = {rid: lab for lab, rid in table('TIRESIZE')[0].labels()}
    size_dbt = table('TIRESIZE')[1]
    out = []
    for tab, pre in (('FRONTTIRE', 'ft'), ('REARTIRE', 'rt')):
        key = struct.unpack_from('<i', row_of(tab, f'{pre}_{label}_a'), 0)[0]
        flat, _cat, diam, width = size_dbt.row(size_dbt.index_of(key))[:4]
        w_mm, aspect, d_in = width * 5, flat * 5, diam / 10
        out.append(((d_in * 25.4 / 2 + w_mm * aspect / 100) / 1000, w_mm / 1000, f'{w_mm}/{aspect} R{d_in:g} ({sizes.get(key)})'))
    return out


def engine(label):
    r = row_of('ENGINE', f'en_{label}_a')
    at = 24  # six string ids
    sound, ps, torque = struct.unpack_from('<Hhh', r, at)
    at += 6
    curve = struct.unpack_from('<24h', r, at)
    at += 48
    _cat, _dps, shiftlimit, revlimit, _q, _clutch, _tp = r[at:at + 7]
    at += 7
    rpms = r[at:at + 24]
    redline = r[at + 24]
    points = [(rpm * 100, kg / 100) for rpm, kg in zip(rpms, curve) if rpm]
    return dict(sound=sound, ps=ps, torque=torque / 100, points=points, redline=(redline or revlimit) * 100,
                revlimit=revlimit * 100, shiftlimit=shiftlimit * 100)


def gears(label):
    r = row_of('GEAR', f'ge_{label}_a')
    v = struct.unpack_from('<16h', r, 0)
    return [g / 1000 for g in v[:11] if g > 0], v[11] / 1000, v[14] / 1000  # forward, reverse, final (DF)


def curve_at(points, rpm):
    """kgfm at rpm on GT4's points (below the first / above the last: their end slopes)"""
    if rpm <= points[0][0]:
        (a, ka), (b, kb) = points[0], points[1]
    elif rpm >= points[-1][0]:
        (a, ka), (b, kb) = points[-2], points[-1]
    else:
        k = next(i for i in range(1, len(points)) if points[i][0] >= rpm)
        (a, ka), (b, kb) = points[k - 1], points[k]
    return max(0.0, ka + (kb - ka) * (rpm - a) / (b - a)) if b != a else ka


# ---- files
def dump(src, dst, callbacks=False):
    """callbacks: (M-100) the model tool also follows GT4's other model callbacks (GT_DUMP_CALLBACKS, our patch): a car's lamps
    sit in a time-of-day one (callback 7: branch 0 by day, 1 by night) on many cars - the Ford GT's / Saleen's / ZR-1's tail
    lamps were never dumped; their shapes are named "<shape>_cb<callback>_<branch>[_tail_lamp_on|off]" (shape_kinds)"""
    if not os.path.exists(dst):
        shutil.copy(src, dst)
    stamp = os.path.join(dst + '_dump', '.callbacks')
    if callbacks and os.path.isdir(dst + '_dump') and not os.path.exists(stamp):
        shutil.rmtree(dst + '_dump')  # (an older dump without the callbacks' shapes)
    if not os.path.isdir(dst + '_dump'):
        os.environ['GT_DUMP_CALLBACKS'] = '1' if callbacks else '0'
        r = g3.dotnet(g3.MODELTOOL, 'dump', '-i', dst)
        os.environ.pop('GT_DUMP_CALLBACKS', None)
        if callbacks and os.path.isdir(dst + '_dump'):
            open(stamp, 'w').close()
        if not os.path.isdir(dst + '_dump'):
            sys.exit(f'GTPS2ModelTool dump of {dst} failed: {r.stdout[-400:]} {r.stderr[-400:]}')
    return dst + '_dump'


def pad_texcoords(obj, out):
    """(H108) GTPS2ModelTool writes faces as v/vt with one number for both, but no texture coordinate for a vertex only
    untextured faces use (a material without a map): from such a vertex on, every reference points one further along (the
    lod body's 59: its whole texture mapping scrambled). Per shape: the coordinates handed out in order to the vertices a
    textured face uses, (0, 0) to the others, so vt k is v k again"""
    text = open(obj, errors='ignore').read()
    if text.count('\nv ') == text.count('\nvt '):  # (the model tool's UV fix, 2026-11-17: aligned already)
        # a face naming a vertex not yet given (the RUF 3400S's lod body: one, 3 past its shape's end) left out
        kept, nv, dropped = [], 0, 0
        for line in text.splitlines(keepends=True):
            if line.startswith('v '):
                nv += 1
            elif line.startswith('f ') and max(int(t.split('/')[0]) for t in line.split()[1:]) > nv:
                dropped += 1
                continue
            kept.append(line)
        if dropped:
            print(f'  {dropped} faces naming vertices past their shape left out')
        open(out, 'w').writelines(kept)
        return out
    maps, cur = set(), None
    for line in open(mtl_of(obj), errors='ignore'):
        q = line.split()
        if q and q[0] == 'newmtl':
            cur = q[1]
        elif q and q[0] == 'map_Kd' and cur:
            maps.add(cur)
    lines = open(obj, errors='ignore').readlines()
    shapes, start = [], None  # (first line, last line) of each "o" block
    for k, line in enumerate(lines):
        if line.startswith('o '):
            if start is not None:
                shapes.append((start, k))
            start = k
    if start is not None:
        shapes.append((start, len(lines)))
    out_lines = lines[:shapes[0][0]] if shapes else lines
    nv_before = 0
    for a, b in shapes:
        block = lines[a:b]
        vs = [l for l in block if l.startswith('v ')]
        vts = [l for l in block if l.startswith('vt ')]
        textured, mtl = set(), None
        for l in block:
            if l.startswith('usemtl '):
                mtl = l.split()[1]
            elif l.startswith('f ') and mtl in maps:
                textured |= {int(t.split('/')[0]) - 1 - nv_before for t in l.split()[1:]}
        if len(vts) < len(vs) and len(vts) == len(textured):
            it = iter(vts)
            fixed = [next(it) if k in textured else 'vt 0 0\n' for k in range(len(vs))]
        else:
            fixed = vts + ['vt 0 0\n'] * (len(vs) - len(vts))
        out_lines += [l for l in block if not l.startswith('vt ')][:1]  # the "o" line
        rest = [l for l in block[1:] if not l.startswith('vt ')]
        first_other = next((k for k, l in enumerate(rest) if not l.startswith('v ') and l.strip()), len(rest))
        out_lines += rest[:first_other] + fixed + rest[first_other:]
        nv_before += len(vs)
    open(out, 'w').writelines(out_lines)
    return out


def mtl_of(obj):
    """the material file an OBJ names (mtllib: the menu model's model0.mtl, the lod model's model0.lod0.mtl)"""
    for line in open(obj, errors='ignore'):
        if line.startswith('mtllib '):
            return os.path.join(os.path.dirname(obj), line.split(None, 1)[1].strip())
    return os.path.join(os.path.dirname(obj), 'model0.mtl')


def shape_kinds(yaml, obj):
    """every shape's kind (the rules in the docstring)"""
    import re as _re
    kinds = dict(obj_to_gt3m.shape_rules(yaml))
    text = open(yaml).read().split('  model1:')[0]
    cmds, cur = {}, None
    for line in text.splitlines():
        m = _re.match(r'\s+(shape\S+):\s*$', line)
        if m:
            cur = m.group(1)
            cmds[cur] = []
            continue
        m = _re.match(r'\s+- (.*)', line)
        if m and cur:
            cmds[cur].append(m.group(1).replace(' ', ''))
    for name, c in cmds.items():
        if 'ColorMask(0xFF000000)' in c and 'DisableDepthMask' in c and 'ColorMask(0x00FFFFFF)' not in c:
            kinds[name] = 'decal' if 'BlendFunction(0,1,0,1,0)' in c else 'skip'
    faces, shape = {}, None
    for line in open(obj, errors='ignore'):
        if line.startswith('o '):
            shape = line.split()[1]
            kinds.setdefault(shape, 'opaque')  # (no yaml entry: GT4 draws it plain)
        elif line.startswith('f ') and shape:
            faces[shape] = faces.get(shape, 0) + 1
    # (M-100, the lead 2026-11-17: the cars' lamps never light) GT4's lit-lamp twins "<shape>_tail_lamp_on" are kept now, as GT4
    # draws them (their GS commands' kind), with the role "lit brake lamp" (4); the "_tail_lamp_off" ones "unlit" (5): gt3_body.cpp
    # draws one or the other by NFS's own brake-light state of the car (main below: --roles)
    # (M-100) GT4's model callbacks (dump(callbacks=True)): the time-of-day one's day branch is the car as GT4 shows it by day
    # (its lamps unlit, their brake twins); the night branch (lit lamps, the same parts again) and every other callback (the
    # tyres' discs, an active wing's tween) are not drawn
    for s_ in kinds:
        m = _re.search(r'_cb(\d+)_(\d+)', s_)
        if m and (m.group(1), m.group(2)) != ('7', '0'):
            kinds[s_] = 'skip'
    tested = [s for s, k in kinds.items() if k == 'tested' and faces.get(s)]
    if tested:
        kinds[max(tested, key=lambda s: faces[s])] = 'filled'
    return kinds, faces


def paint_textures(src, dumped, work):
    """(M-100, the lead 2026-11-18: body panels not painted - the Ford's yellow trim, the Audi's sides) the textures GT4 recolours
    for a car's colours, from its paint patch <model>.pat (Pat0: u16 variations, u16 patches each at 0x10, a table of record
    offsets at 0x20; a record: u32 address from the model file's first MDLS, u32 length, the bytes - palette entries). Each of
    GT4's colours is written into a copy of the model, which is dumped: a texel whose colour differs between the colours is
    paint (paint_masks/<texture>: white), a texture with any such texel a paint texture. (A patch rewrites whole palettes:
    the lamp lenses' greys, the same in every colour, are in them - the first try, every patched byte flipped, marked them
    paint, the lead's R1s "the paint around the headlights doesn't match".) A car with one colour: every patched byte flipped
    (its textures only, no masks). Their names (lod.index.png); None without a .pat or patches"""
    pat = src + '.pat'
    out = os.path.join(dumped, 'paint_textures.txt')
    if os.path.exists(out):
        names = open(out).read().split()
        return set(names) if names != ['none'] else None
    names = None
    from PIL import Image
    if os.path.exists(pat):
        d = open(pat, 'rb').read()
        model = open(src, 'rb').read()
        base = model.find(b'MDLS')
        if d[:4] == b'Pat0' and base >= 0:
            nv, npat = struct.unpack_from('<HH', d, 0x10)
            variations = []
            for v in range(nv):
                ps = []
                for k in range(npat):
                    o = struct.unpack_from('<I', d, 0x20 + 4 * (v * npat + k))[0]
                    a, ln = struct.unpack_from('<II', d, o)
                    ps.append((base + a, d[o + 8:o + 8 + ln]))
                variations.append(ps)
            copies = []
            if nv >= 2:
                for ps in variations:
                    m = bytearray(model)
                    for at, data in ps:
                        m[at:at + len(data)] = data
                    copies.append(m)
            elif nv * npat:
                m = bytearray(model)
                for at, data in variations[0]:
                    for i in range(at, min(len(m), at + len(data))):
                        m[i] ^= 0x5A
                copies = [bytearray(model), m]
            if copies:
                os.makedirs(work, exist_ok=True)
                dirs = []
                for k, m in enumerate(copies):
                    copy = os.path.join(work, f'colour{k}')
                    open(copy, 'wb').write(m)
                    shutil.rmtree(copy + '_dump', ignore_errors=True)
                    g3.dotnet(g3.MODELTOOL, 'dump', '-i', copy)
                    dirs.append(os.path.join(copy + '_dump', 'Textures'))
                masks = os.path.join(dumped, 'paint_masks')
                shutil.rmtree(masks, ignore_errors=True)
                if nv >= 2:
                    os.makedirs(masks)
                names = set()
                for f in os.listdir(dirs[0]):
                    ims = [Image.open(os.path.join(dd, f)).convert('RGB') for dd in dirs if os.path.exists(os.path.join(dd, f))]
                    if len(ims) < 2 or any(im.size != ims[0].size for im in ims):
                        continue
                    pxs = [im.tobytes() for im in ims]
                    n = ims[0].size[0] * ims[0].size[1]
                    changed = bytearray(n)
                    for q in pxs[1:]:
                        if q == pxs[0]:
                            continue
                        for k in range(n):
                            if not changed[k] and sum(abs(pxs[0][3 * k + c] - q[3 * k + c]) for c in range(3)) > 12:
                                changed[k] = 255
                    if any(changed):
                        names.add(f)
                        if nv >= 2:
                            Image.frombytes('L', ims[0].size, bytes(changed)).save(os.path.join(masks, f))
                shutil.rmtree(work, ignore_errors=True)
    # (the lead's R1 2026-11-22: the M3's paint "noise-dots" the other cars had fixed) a car with one GT4 colour has no palette
    # to diff (the M3's / Zonda's "patches" are header bytes, the 190 E's none): every big texture (128 x 64 and up, the
    # de-dither's body panels) masked whole - measured on the E 55, the de-dither moves its non-paint texels 1.3 levels on
    # average (23 of 36505 by more than 12): its 20-level rule keeps trim, shut lines and badges
    masks = os.path.join(dumped, 'paint_masks')
    if not os.path.isdir(masks) or not os.listdir(masks):
        os.makedirs(masks, exist_ok=True)
        tex = os.path.join(dumped, 'Textures')
        for f in sorted(os.listdir(tex)) if os.path.isdir(tex) else []:
            im = Image.open(os.path.join(tex, f))
            if im.size[0] * im.size[1] >= 128 * 64:
                Image.new('L', im.size, 255).save(os.path.join(masks, f))
    open(out, 'w').write(' '.join(sorted(names)) if names else 'none')
    return names


def chrome_shapes(yaml):
    """(M-100, the lead's R1s 2026-11-18: "headlight reflectors missing") GT4's lamp reflectors are dark textures it makes
    chrome with a reflection layer drawn right after them (BlendFunction(0, 2, 1, 1, *): its environment picture added by the
    destination alpha the reflector wrote) - layers left out here. The lamp callback's (_cb7_0) shapes followed by such a
    twin: role 7, the env pass by their texture alpha at full strength (obj_to_gt3m, gt3_body)"""
    import re as _re
    text = open(yaml).read().split('  model1:')[0].split('.lod1:')[0]
    names, cmds, cur = [], {}, None
    for line in text.splitlines():
        m = _re.match(r'\s+(shape\S+):\s*$', line)
        if m:
            cur = m.group(1)
            names.append(cur)
            cmds[cur] = []
            continue
        m = _re.match(r'\s+- (.*)', line)
        if m and cur:
            cmds[cur].append(m.group(1).replace(' ', ''))
    out = set()
    for a, b in zip(names, names[1:]):
        if '_cb7_0' in a and not any(x.startswith('BlendFunction(0,2,1,1,') for x in cmds[a]) \
                and any(x.startswith('BlendFunction(0,2,1,1,') for x in cmds[b]) and 'ColorMask(0xFF000000)' not in cmds[a]:
            out.add(a)
    return out


def split_wheel_areas(obj, kinds, axles, out_obj):
    """(H108, the lead's R1s: "wheel wells are solid", the M3's front wheel behind a flat slab) GT4 closes a body's wheel
    openings with alpha-0 panels of the painted shape: the filled shape keeps them as black. Its faces inside a wheel's
    area (every corner within 1.05 tyre radii of an axle along the car and under 2.05 radii high) go to a shape of their own,
    "<shape>_wheels", cut out at alpha 0 (tested) like GT4's; written as a new OBJ"""
    filled = [s for s, k in kinds.items() if k == 'filled']
    V, lines, moved, shape, mtl = [], [], [], None, None
    for line in open(obj, errors='ignore'):
        p = line.split()
        if p and p[0] == 'v':
            V.append(tuple(map(float, p[1:4])))
        elif p and p[0] == 'o':
            shape = p[1]
        elif p and p[0] == 'usemtl':
            mtl = p[1]
        elif p and p[0] == 'f' and shape in filled:
            pts = [V[int(t.split('/')[0]) - 1] for t in p[1:]]
            if any(all(abs(q[2] - z) < 1.05 * r and q[1] < 2.05 * r for q in pts) for z, r in axles):
                moved.append((shape, mtl, line))
                continue
        lines.append(line)
    by = {}
    for shape, mtl, line in moved:
        by.setdefault((shape, mtl), []).append(line)
    for (shape, mtl), fl in by.items():
        lines.append(f'o {shape}_wheels\n')
        lines.append(f'usemtl {mtl}\n')
        lines += fl
        kinds[shape + '_wheels'] = 'paint_tested'  # (obj_to_gt3m: tested, role paint)
    open(out_obj, 'w').writelines(lines)
    return len(moved)


def close_popups(obj, kinds, out_obj):
    """(H108, the lead: "the pop up headlights are missing ... they just need to be down") GT4 draws a pop-up lamp car's closed
    lids with its lamp pods, turned shut at draw time; the dumped bonnet keeps a hole where each lid is. Each such hole is
    capped: the open rims of the painted body's faces in the front third of the car and its top 65 %, a closed loop of
    0.3 - 2 m, filled as a fan from its middle, the bonnet's own texture coordinates along the rim (GT4's lid art and paint
    there). Rewrites the OBJ; returns the loops capped"""
    import collections
    V, T, lines, faces, shape, mtl = [], [], [], [], None, None
    for line in open(obj, errors='ignore'):
        p = line.split()
        if p and p[0] == 'v':
            V.append(tuple(map(float, p[1:4])))
        elif p and p[0] == 'vt':
            T.append(tuple(map(float, p[1:3])))
        elif p and p[0] == 'o':
            shape = p[1]
        elif p and p[0] == 'usemtl':
            mtl = p[1]
        elif p and p[0] == 'f':
            faces.append((shape, mtl, [t.split('/') for t in p[1:]]))
        lines.append(line)
    # (the painted body's, or any drawn part's: the RX-7's lid rims are in a cut-out shape; only cars marked popup get here)
    paint = {s for s, k in kinds.items() if k in ('filled', 'paint_tested', 'tested')}
    zs = [v[2] for v in V]
    zmin, zmax = min(zs), max(zs)
    ys = [v[1] for v in V]
    ymid = min(ys) + 0.35 * (max(ys) - min(ys))  # (the top 65 %: the ZR-1's lid rims reach down to 0.50 m of 1.08)
    key = lambda i: tuple(round(c, 3) for c in V[i])  # (to a millimetre: the RX-7's rim points, two shapes' copies, differ in the 4th digit)
    edges = collections.Counter()
    owner = {}
    for s_, m_, refs in faces:
        if s_ not in paint:
            continue
        ids = [int(r[0]) - 1 for r in refs]
        for a, b in zip(ids, ids[1:] + ids[:1]):
            e = tuple(sorted((key(a), key(b))))  # (across the shapes: the RX-7's lid rims are half its lens surround's, half the body's)
            edges[e] += 1
            owner.setdefault(key(a), (s_, m_, a, int(refs[ids.index(a)][1]) - 1 if len(refs[0]) > 1 and refs[0][1] else -1))
            owner.setdefault(key(b), (s_, m_, b, int(refs[ids.index(b)][1]) - 1 if len(refs[0]) > 1 and refs[0][1] else -1))
    front = (lambda z: z < zmin + (zmax - zmin) / 4)  # (GT4's nose at -z; the front quarter: not the windscreen's base)
    xs = [v[0] for v in V]
    xin = 0.85 * max(abs(min(xs)), abs(max(xs)))  # (not out at the sides: the mirrors' mounts)
    rim = [e for e, n in edges.items() if n == 1 and all(front(q[2]) and q[1] > ymid and abs(q[0]) < xin for q in e)]
    nxt = collections.defaultdict(list)
    for a, b in rim:
        nxt[a].append(b)
        nxt[b].append(a)
    seen, loops = set(), []
    for start in list(nxt):
        if start in seen or len(nxt[start]) != 2:
            continue
        loop, prev, cur = [start], None, start
        seen.add(start)
        while True:
            nb = [q for q in nxt[cur] if q != prev]
            if not nb or len(nxt[cur]) != 2:
                loop = None
                break
            prev, cur = cur, nb[0]
            if cur == start:
                break
            if cur in seen:
                loop = None
                break
            seen.add(cur)
            loop.append(cur)
        if loop and len(loop) >= 4:
            per = sum(math.dist(loop[k], loop[(k + 1) % len(loop)]) for k in range(len(loop)))
            if 0.3 < per < 2.0:
                loops.append(loop)
    # (the lead: "doesn't it need like an outline") the lid's shut line: a ring 8 mm wide inside the rim in the darkest drawn
    # material (GT4's inner skin, black), the lid within it in the rim's own
    from PIL import Image
    base = os.path.dirname(obj)
    maps, cur = {}, None
    for line in open(mtl_of(obj), errors='ignore'):
        q = line.split()
        if q and q[0] == 'newmtl':
            cur = q[1]
        elif q and q[0] == 'map_Kd' and cur:
            maps[cur] = os.path.join(base, ' '.join(q[1:]))
    used = {(s_, m_) for s_, m_, _ in faces if kinds.get(s_) not in ('skip', 'glass', 'decal') and m_ in maps}
    dark = min(used, key=lambda sm: Image.open(maps[sm[1]]).convert('L').resize((1, 1)).getpixel((0, 0)), default=None)
    add, nv = [], len(V)
    for loop in loops:
        s_, m_, _, _ = owner[loop[0]]
        c = [sum(q[k] for q in loop) / len(loop) for k in range(3)]
        uvs = [T[owner[q][3]] if owner[q][3] >= 0 else (0, 0) for q in loop]
        cu = [sum(u[k] for u in uvs) / len(uvs) for k in range(2)]
        size = max(math.dist(q, c) for q in loop)
        inset = [[c[k] + (q[k] - c[k]) * max(0.0, 1 - 0.008 / size) for k in range(3)] for q in loop]
        iuv = [[cu[k] + (u[k] - cu[k]) * max(0.0, 1 - 0.008 / size) for k in range(2)] for u in uvs]
        first = nv + 1
        for p_, u_ in zip(inset, iuv):
            add.append(f'v {p_[0]} {p_[1]} {p_[2]}\nvt {u_[0]} {u_[1]}\n')
        add.append(f'v {c[0]} {c[1]} {c[2]}\nvt {cu[0]} {cu[1]}\n')
        mid = first + len(loop)
        nv += len(loop) + 1
        n = len(loop)
        if dark:
            add.append(f'o {dark[0]}\nusemtl {dark[1]}\n')
            for k in range(n):
                a, b = owner[loop[k]][2] + 1, owner[loop[(k + 1) % n]][2] + 1
                ia, ib = first + k, first + (k + 1) % n
                add.append(f'f {a}/{ia} {b}/{ib} {ib}/{ib}\nf {a}/{ia} {ib}/{ib} {ia}/{ia}\n')
        add.append(f'o {s_}\nusemtl {m_}\n')
        for k in range(n):
            ia, ib = first + k, first + (k + 1) % n
            add.append(f'f {mid}/{mid} {ia}/{ia} {ib}/{ib}\n')
        print(f'  a pop-up lid capped: {n} rim points round ({c[0]:.2f}, {c[1]:.2f}, {c[2]:.2f}), its shut line in {dark[1] if dark else "none"}')
    open(out_obj, 'w').writelines(lines + add)
    return len(loops)


def split_backed(obj, kinds, out_obj, reach=0.3):
    """(H108, the lead's R1s 2026-11-17 17:23: black jagged shapes on the windscreens / rear windows, black bars by the M3's
    tail lamps and round its headlights, the 190's rear badges on rectangles "like stickers") the filled shape (alpha 0 drawn
    black) and the shapes without GS commands (drawn opaque) carry GT4 parts whose alpha-0 texels are holes in GT4's own
    render (its showroom, our GT4 build: interior through the windows, paint round the lamps and badges): the window
    surrounds (black, alpha 0 where the glass is: drawn they fought with the glass), the lamps' and badges' rectangles. A
    material of those shapes whose alpha-0 texels have another surface within `reach` behind or in front of them (glass,
    paint, a lamp's insides: rays both ways along the face) goes to a shape of its own, "<shape>_cut", cut out at alpha 0
    (tested; paint_tested when it is paint: a many-levelled alpha, GT4's reflection mask); the rest stays as it was (an
    opening with nothing behind it showed the car's far side, why "filled" exists). Rewrites the OBJ in place"""
    import math
    from PIL import Image
    base = os.path.dirname(obj)
    maps, cur = {}, None
    for line in open(mtl_of(obj), errors='ignore'):
        p = line.split()
        if p and p[0] == 'newmtl':
            cur = p[1]
        elif p and p[0] == 'map_Kd' and cur:
            maps[cur] = os.path.join(base, ' '.join(p[1:]))
    V, T, faces, lines, shape, mtl = [], [], [], [], None, None
    for line in open(obj, errors='ignore'):
        p = line.split()
        if p and p[0] == 'v':
            V.append(tuple(map(float, p[1:4])))
        elif p and p[0] == 'vt':
            T.append(tuple(map(float, p[1:3])))
        elif p and p[0] == 'o':
            shape = p[1]
        elif p and p[0] == 'usemtl':
            mtl = p[1]
        elif p and p[0] == 'f':
            refs = [t.split('/') for t in p[1:]]
            faces.append((shape, mtl, [int(r[0]) - 1 for r in refs], [int(r[1]) - 1 if len(r) > 1 and r[1] else -1 for r in refs], len(lines)))
        lines.append(line)
    # every drawn face (not GT4's reflection layers / masks) in a grid of 0.1 m cells, as triangles - nor the dark inner skin
    # (obj_to_gt3m draws it one-sided, facing in: unseen from outside, it backs nothing - the M3's front cut open onto it)
    from PIL import Image as _Image
    ext_long = max((max(v[k] for v in V) - min(v[k] for v in V)) for k in range(3)) if V else 1
    skin = set()
    by_mat = {}
    for f in faces:
        by_mat.setdefault((f[0], f[1]), []).extend(f[2])
    for (shp, m), ids in by_mat.items():
        path = maps.get(m)
        if not path or not os.path.exists(path) or len(ids) < 180:
            continue
        span = max(max(V[i][k] for i in ids) - min(V[i][k] for i in ids) for k in range(3))
        if span > 0.7 * ext_long and _Image.open(path).convert('L').resize((1, 1)).getpixel((0, 0)) < 8:
            skin.add((shp, m))
    cell = 0.1
    grid = {}
    tris = []
    for f in faces:
        if kinds.get(f[0]) == 'skip' or (f[0], f[1]) in skin:
            continue
        for k in range(1, len(f[2]) - 1):
            tri = (V[f[2][0]], V[f[2][k]], V[f[2][k + 1]])
            tris.append((tri, (f[0], f[1])))
            lo = [min(q[i] for q in tri) for i in range(3)]
            hi = [max(q[i] for q in tri) for i in range(3)]
            for x in range(int(math.floor(lo[0] / cell)), int(math.floor(hi[0] / cell)) + 1):
                for y in range(int(math.floor(lo[1] / cell)), int(math.floor(hi[1] / cell)) + 1):
                    for z in range(int(math.floor(lo[2] / cell)), int(math.floor(hi[2] / cell)) + 1):
                        grid.setdefault((x, y, z), []).append(len(tris) - 1)

    def hit(o, d, own):
        seen = set()
        for step in range(int(reach / (cell / 2)) + 1):
            q = [o[i] + d[i] * step * cell / 2 for i in range(3)]
            for t in grid.get(tuple(int(math.floor(q[i] / cell)) for i in range(3)), ()):
                if t in seen or tris[t][1] == own:
                    continue
                seen.add(t)
                a, b, c = tris[t][0]
                e1 = [b[i] - a[i] for i in range(3)]
                e2 = [c[i] - a[i] for i in range(3)]
                h = [d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0]]
                det = sum(e1[i] * h[i] for i in range(3))
                if abs(det) < 1e-12:
                    continue
                s = [o[i] - a[i] for i in range(3)]
                u = sum(s[i] * h[i] for i in range(3)) / det
                if u < -0.01 or u > 1.01:
                    continue
                qv = [s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2], s[0] * e1[1] - s[1] * e1[0]]
                v = sum(d[i] * qv[i] for i in range(3)) / det
                if v < -0.01 or u + v > 1.02:
                    continue
                if -0.002 <= sum(e2[i] * qv[i] for i in range(3)) / det <= reach:
                    return True
        return False

    images = {}
    candidates = {}
    for f in faces:
        if kinds.get(f[0]) not in ('filled', 'opaque') or f[3][0] < 0:
            continue
        candidates.setdefault((f[0], f[1]), []).append(f)
    moved, moved_faces = {}, {}
    for (shp, m), fl in candidates.items():
        path = maps.get(m)
        if not path or not os.path.exists(path):
            continue
        if path not in images:
            images[path] = Image.open(path).convert('RGBA')
        im = images[path]
        hist = im.getchannel('A').histogram()
        if hist[0] == 0:
            continue
        backed = total = 0
        face_stats = {}  # (the lead: "the headlight inside the headlight glass") per face: alpha-0 samples, backed ones
        for f in fl:
            fb = ft = 0
            for k in range(1, len(f[2]) - 1):
                P = (V[f[2][0]], V[f[2][k]], V[f[2][k + 1]])
                UV = (T[f[3][0]], T[f[3][k]], T[f[3][k + 1]])
                e1 = [P[1][i] - P[0][i] for i in range(3)]
                e2 = [P[2][i] - P[0][i] for i in range(3)]
                n = [e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]]
                ln = math.sqrt(sum(x * x for x in n))
                if ln < 1e-9:
                    continue
                n = [x / ln for x in n]
                for a in range(1, 6):
                    for b in range(1, 6 - a):
                        wa, wb = a / 6, b / 6
                        uv = [UV[0][i] + (UV[1][i] - UV[0][i]) * wa + (UV[2][i] - UV[0][i]) * wb for i in range(2)]
                        x = min(im.width - 1, max(0, int((uv[0] % 1.0 if not 0 <= uv[0] <= 1 else uv[0]) * im.width)))
                        y = min(im.height - 1, max(0, int((1 - (uv[1] % 1.0 if not 0 <= uv[1] <= 1 else uv[1])) * im.height)))
                        if im.getpixel((x, y))[3] != 0:
                            continue
                        o = [P[0][i] + e1[i] * wa + e2[i] * wb for i in range(3)]
                        total += 1
                        ft += 1
                        if hit(o, n, (shp, m)) or hit(o, [-x for x in n], (shp, m)):
                            backed += 1
                            fb += 1
            face_stats[f[4]] = (fb, ft)
        if total and backed >= 0.7 * total:
            levels = sum(1 for v in range(1, 255) if hist[v] > sum(hist) // 100)
            moved[(shp, m)] = 'paint_tested' if kinds.get(shp) == 'filled' and levels >= 3 else 'tested'
            print(f'  {shp} {m} ({os.path.basename(path)}): {backed} of {total} alpha-0 samples backed: cut out ({moved[(shp, m)]})')
        elif total:
            # the material kept, but its faces whose alpha-0 texels all have something behind them (a lamp opening over its
            # lens, the Ford GT's round tail lamps) cut out on their own: a big body texture with an unbacked opening somewhere
            # (why it is kept) no longer blackens every lamp opening of it
            own = {line_no for line_no, (fb, ft) in face_stats.items() if ft and fb == ft}
            if own:
                levels = sum(1 for v in range(1, 255) if hist[v] > sum(hist) // 100)
                moved_faces[(shp, m)] = (own, 'paint_tested' if kinds.get(shp) == 'filled' and levels >= 3 else 'tested')
            print(f'  {shp} {m} ({os.path.basename(path)}): {backed} of {total} alpha-0 samples backed: kept {kinds.get(shp)}'
                  + (f', {len(own)} faces cut out on their own' if own else ''))
    out_lines = list(lines)
    extra = []
    for f in faces:
        if (f[0], f[1]) in moved or ((f[0], f[1]) in moved_faces and f[4] in moved_faces[(f[0], f[1])][0]):
            extra.append((f[0], f[1], lines[f[4]]))
            out_lines[f[4]] = ''
    for key, (_, kind) in moved_faces.items():
        moved.setdefault(key, kind)
    by = {}
    for shp, m, line in extra:
        by.setdefault((shp, m), []).append(line)
    for (shp, m), fl in by.items():
        out_lines.append(f'o {shp}_cut\n')
        out_lines.append(f'usemtl {m}\n')
        out_lines += fl
        # (one kind per shape: a paint_tested material makes the shape's other cut materials paint too; rare)
        kinds[shp + '_cut'] = 'paint_tested' if moved[(shp, m)] == 'paint_tested' or kinds.get(shp + '_cut') == 'paint_tested' else 'tested'
    open(out_obj, 'w').writelines(out_lines)
    return len(extra)


def arch_lip(obj, kinds, z, radius, x_in):
    """(H108, the lead: "the rims need the basic wheel arch to tyre clearance") the top of a wheel opening. GT4's body skin
    covers the opening (its texels there alpha 0, cut out by the alpha test), so the lip is read from the texture: the
    painted (filled) shape and its wheel panels cut by the axle's plane (z), sampled every 5 mm along each cut with its UVs;
    the lip = the highest transparent sample on the outer skin (outboard of x_in, above a quarter of the tyre's radius);
    None: no opening found"""
    from PIL import Image
    base = os.path.dirname(obj)
    mtl_tex, cur = {}, None
    for line in open(mtl_of(obj), errors='ignore'):
        p = line.split()
        if p and p[0] == 'newmtl':
            cur = p[1]
        elif p and p[0] == 'map_Kd' and cur:
            mtl_tex[cur] = os.path.join(base, p[1])
    alpha = {}
    def opaque(mtl, u, v):
        if mtl not in alpha:
            path = mtl_tex.get(mtl)
            alpha[mtl] = Image.open(path).getchannel('A') if path and os.path.exists(path) else None
        im = alpha[mtl]
        if im is None:
            return True
        w, h = im.size
        return im.getpixel((int(u * w) % w, int((1 - v) * h) % h)) > 0
    filled = {s for s, k in kinds.items() if k == 'filled'}
    V, T, best, shape, mtl = [], [], None, None, None
    for line in open(obj, errors='ignore'):
        p = line.split()
        if not p:
            continue
        if p[0] == 'v':
            V.append(tuple(map(float, p[1:4])))
        elif p[0] == 'vt':
            T.append(tuple(map(float, p[1:3])))
        elif p[0] == 'o':
            shape = p[1]
        elif p[0] == 'usemtl':
            mtl = p[1]
        elif p[0] == 'f' and (shape in filled or shape.removesuffix('_wheels') in filled):
            corners = [(V[int(t.split('/')[0]) - 1], T[int(t.split('/')[1]) - 1]) for t in p[1:] if '/' in t and t.split('/')[1]]
            cut = []
            for (a, ta), (b, tb) in zip(corners, corners[1:] + corners[:1]):
                if (a[2] - z) * (b[2] - z) > 0 or a[2] == b[2]:
                    continue
                f = (z - a[2]) / (b[2] - a[2])
                cut.append(tuple(a[k] + f * (b[k] - a[k]) for k in range(2)) + tuple(ta[k] + f * (tb[k] - ta[k]) for k in range(2)))
            if len(cut) < 2:
                continue
            (x0, y0, u0, v0), (x1, y1, u1, v1) = cut[0], cut[1]
            n = max(1, int(abs(y1 - y0) / 0.005))
            for k in range(n + 1):
                f = k / n
                x, y = x0 + f * (x1 - x0), y0 + f * (y1 - y0)
                if abs(x) > x_in and y > 0.25 * radius and not opaque(mtl, u0 + f * (u1 - u0), v0 + f * (v1 - v0)):
                    best = y if best is None else max(best, y)
    return best


def body_side(obj, kinds, z, radius):
    """the body's half width at an axle (|x| of its widest kept vertex within the tyre's radius along the car, between
    5 cm and twice the radius high): the stand-in tyre's outer face goes 1 cm inside it"""
    keep, best, shape = True, 0.0, None
    for line in open(obj, errors='ignore'):
        if line.startswith('o '):
            shape = line.split()[1]
            keep = kinds.get(shape) not in ('skip', 'glass', 'decal')
        elif keep and line.startswith('v '):
            x, y, zz = map(float, line.split()[1:4])
            if abs(zz - z) < radius and 0.05 < y < 2 * radius:
                best = max(best, abs(x))
    return best


def find(text):
    for lab, _rid in table('GENERIC_CAR')[0].labels():
        if text.lower() in lab.lower():
            print(lab)


def main():
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    if a[0] == 'find':
        return find(' '.join(a[1:]))

    def opt(name, default=None, cast=str):
        return cast(a[a.index(name) + 1]) if name in a else default
    label = a[0]
    cls, hp = opt('--class'), opt('--hp', None, float)
    model_car, handling_car = opt('--model-car'), opt('--handling')
    if cls not in CLASSES or hp is None or model_car not in g3.NFS or handling_car not in g3.NFS:
        sys.exit('give --class (E D2 D1 C2 C1 B A), --hp, --model-car and --handling (NFS car names: ' + ' '.join(g3.NFS) + ')')
    # (the next free type: new_cars.cpp's kNew and the roster's rows, native/roster/new_cars_rows.inc)
    taken = [int(t) for t in re.findall(r'^\s*\{(\d+), \d+, -?\d+, \d+, "', open(g3.NEW_CARS).read() +
                                        open(os.path.join(ROSTER, 'new_cars_rows.inc')).read(), re.M)]
    ntype = opt('--type', max(taken) + 1, int)
    code, name = model_code(label)
    name = opt('--name', name)
    ch, (front, rear), en, (fwd, rev, final) = chassis(label), tyres(label), engine(label), gears(label)
    if opt('--gears'):  # (a race car's GEAR row has no ratios, GT4 sets its box up itself: the race M3 GTR) "4.227,2.528,..."
        fwd = [float(x) for x in opt('--gears').split(',')]
    out = os.path.join(EXPORTS, code)
    os.makedirs(os.path.join(out, 'raw', 'sound', 'engine'), exist_ok=True)
    os.makedirs(os.path.join(out, 'raw', 'sound', 'normal0'), exist_ok=True)
    gdir = os.path.join(EXPORTS, 'gt4', code)
    os.makedirs(gdir, exist_ok=True)
    say = print
    say(f'== {ntype} {name}: GT4 {label} -> {code}')

    # body
    # (the lead's R1s 2026-11-17: the spoilers missing on every car) the body from car/lod's highest level (model0.lod0: GT4's own
    # car select draws it - the M3 GTR's wing is only there; car/menu's lighter model has none); --source menu: the old one
    src = opt('--source', 'lod')
    bd = dump(os.path.join(CARX, 'car/' + src, code), os.path.join(gdir, src + '_' + code), callbacks=True)
    obj = pad_texcoords(os.path.join(bd, 'model0.lod0.obj' if src == 'lod' else 'model0.obj'), os.path.join(bd, 'model0_padded.obj'))
    # (the lead 2026-11-18: GT4's bodies are ~5 % too big every way, wheel arches too - "fix their size") the body scaled to the
    # car's real length, GT4's own CHASSIS length (the padded OBJ: everything below, the stand-in wheels and the physics
    # tracks measured on it; the pass list file by GT_BODY_SCALE); --no-real-size: GT4's size
    body_k = 1.0
    if '--no-real-size' not in a:
        zs = [float(l.split()[3]) for l in open(obj, errors='ignore') if l.startswith('v ')]
        body_k = ch['length'] / 1000 / (max(zs) - min(zs))
        lines = []
        for l in open(obj, errors='ignore'):
            if l.startswith('v '):
                q = l.split()
                l = 'v ' + ' '.join(f'{float(x) * body_k:.6f}' for x in q[1:4]) + (' ' + ' '.join(q[4:]) if len(q) > 4 else '') + '\n'
            lines.append(l)
        open(obj, 'w').writelines(lines)
        say(f'body scaled x {body_k:.4f} to the real length {ch["length"]} mm (GT4\'s model {max(zs) - min(zs):.3f} m)')
    yaml = os.path.join(bd, 'model_set.yaml')
    paints = paint_textures(os.path.join(CARX, 'car/' + src, code), bd, os.path.join(gdir, 'pat_work'))
    say(f'paint textures (GT4\'s colour patch): {len(paints) if paints else "none (by the body shape)"}')
    kinds, faces = shape_kinds(yaml, obj)
    for item in (opt('--shapes', '') or '').split(','):
        if '=' in item:
            k, v = item.split('=')
            kinds[k.strip()] = v.strip()
    half_wb = ch['wb'] / 2000
    obj_h108 = os.path.join(bd, 'model0_h108.obj')
    nmoved = split_wheel_areas(obj, kinds, [(-half_wb, front[0]), (half_wb, rear[0])], obj_h108)
    say(f'wheel openings: {nmoved} faces of the filled body cut out at alpha 0')
    if '--popup' in a:  # (the lead: pop-up lamps shown down)
        say(f'pop-up lamp lids closed: {close_popups(obj_h108, kinds, obj_h108)}')
    ncut = split_backed(obj_h108, kinds, obj_h108)
    say(f'parts cut out where something lies behind their alpha-0 texels (window surrounds, lamps, badges): {ncut} faces')
    shapes = ','.join(f'{k}={v}' for k, v in kinds.items())
    r = g3.run([sys.executable, os.path.join(HERE, 'obj_to_gt3m.py'), obj_h108, os.path.join(out, code + '_body.gt3m'), '--yaml', yaml,
                '--double', '--colour', str(opt('--colour', 1.0, float)), '--glass-alpha', str(opt('--glass-alpha', 140, int)),
                '--window-y', str(opt('--window-y', 0.75, float)), '--reflect', str(opt('--reflect', 0.35, float)),
                '--paint-textures', ','.join(sorted(paints)) if paints else '', '--paint-masks', os.path.join(bd, 'paint_masks'),
                # (the tail-lamp callback inside the time-of-day one or around it: the RUF's are "shape29_tail_lamp_off_cb7_0")
                '--shapes', shapes, '--roles', ','.join([f'{k}={4 if "_tail_lamp_on" in k else 5}' for k in kinds
                                                         if '_tail_lamp_on' in k or '_tail_lamp_off' in k]
                                                        + [f'{k}=7' for k in sorted(chrome_shapes(yaml)) if '_tail_lamp_' not in k]) or 'none=0'])
    say('body:', (r.stdout.strip().splitlines() or [r.stderr.strip()])[-1])
    # (M-101 C1, CAR_RENDERER_DESIGN.md) the GT model's own pass list beside it, for the native car renderer
    # (NFS_GT_NATIVE=1 loads <code>_body3.gt3m): every shape in GT4's order with its GS state, materials and normals
    r3 = g3.run([sys.executable, os.path.join(HERE, 'gt4_to_gtcar.py'), bd, os.path.join(out, code + '_body3.gt3m')],
                env=dict(os.environ, GT_BODY_SCALE=f'{body_k:.6f}'))
    say('pass list:', (r3.stdout.strip().splitlines() or [r3.stderr.strip()])[-1][:200])
    # (the lead 2026-11-19: the old plates out, HP2's where they sat) GT4's own plate parts: exports/<code>/plates.txt
    r4 = g3.run([sys.executable, os.path.join(HERE, 'gt4_plate_parts.py'), code])
    say('plates:', (r4.stdout.strip().splitlines() or [r4.stderr.strip()])[-1][:200])
    g3.run([sys.executable, os.path.join(HERE, 'gt4_shape_sheet.py'), bd, os.path.join(out, 'shapes.png')])

    # stand-in wheels: the real tyres at -+ half the wheelbase (the nose at -z), outer face 1 cm inside the body
    stubs = []
    # (H108) the stand-in's height: its top ARCH_GAP under the arch lip (gt3_body.cpp puts its centre on the drawn tyre's:
    # the body then sits with that gap, the roster's standard); no lip found: on the ground (centre at its radius)
    arch_gap = opt('--arch-gap', 0.015, float)
    for axle, (radius, width, _desc), z in ((0, front, -half_wb), (1, rear, half_wb)):
        side = body_side(obj, kinds, z, radius)
        x = side - 0.01 - width / 2
        lip = arch_lip(obj_h108, kinds, z, radius, side - 0.06)  # (the outer skin: the wheel-well liners inside left out)
        y = lip - arch_gap - radius if lip is not None else radius
        say(f'{"front" if axle == 0 else "rear"} wheel: lip {lip if lip is None else round(lip, 3)}, tyre centre {y:.3f} (on the ground {radius:.3f})')
        stubs.append((x, width / 2, radius))
        g3.run([sys.executable, os.path.join(HERE, 'gt_wheel_stub.py'),
                os.path.join(out, f'{code}_wheel_{"front" if axle == 0 else "rear"}.gt3m'),
                f'{x:.3f}', f'{y:.3f}', f'{z:.3f}', f'{radius:.3f}', f'{width:.3f}'])
    # physics half tracks: the drawn NFS tyre's outer face at the GT4 tyre's (gt3_import.half_tracks' rule)
    ht = [cx + hw - nout - nhw * (r / nr) for (cx, hw, r), (nr, nhw, nout) in zip(stubs, g3.nfs_tyres(model_car))]

    # rim, logo, sound
    rim = ''
    # (the setup) --no-rim: the body only, the rim left out - the GT3 cars' GT4 bodies keep their GT3 car's rim (the SLK's
    # GT4 rim cannot be dumped: its import of 2026-11-19 went on without it)
    if '--no-rim' not in sys.argv and os.path.exists(os.path.join(GT4X, 'wheel/menu', code)):
        rd = dump(os.path.join(GT4X, 'wheel/menu', code), os.path.join(gdir, code + 'w'))
        rim_file = os.path.join(EXPORTS, 'gt4', code + 'w.gt3m')
        if os.path.exists(rim_file) and not os.path.exists(rim_file + '.before_h108'):
            shutil.copy(rim_file, rim_file + '.before_h108')
        # (H108, the lead: "rims are solid") with its yaml: GT4's reflection layers (BlendFunction(0,2,1,1,*): solid discs
        # drawn plain) left out, its textures' wrap modes kept
        r = g3.run([sys.executable, os.path.join(HERE, 'obj_to_gt3m.py'), os.path.join(rd, 'model0.obj'), rim_file,
                    '--yaml', os.path.join(rd, 'model_set.yaml'), '--colour', str(opt('--rim-colour', 0.5, float))])
        say('rim:', (r.stdout.strip().splitlines() or [r.stderr.strip()])[-1])
        rim = code + 'w'
    logo = False
    img = os.path.join(GT4X, 'piece/car_logo2', label + '.img')
    if os.path.exists(img):
        dst = os.path.join(gdir, 'car_logo2.img')
        shutil.copy(img, dst)
        g3.dotnet(g3.MODELTOOL, 'dump', '-i', dst)
        png = next((os.path.join(gdir, f) for f in sorted(os.listdir(gdir)) if f.startswith('car_logo2') and f.endswith('.png')), None)
        if png:
            g3.run([sys.executable, os.path.join(HERE, 'png_to_rgba.py'), png, os.path.join(out, 'name_logo.rgba')])
            logo = os.path.exists(os.path.join(out, 'name_logo.rgba'))
            if logo and code in LOGO_FIRST_LINE:
                logo_first_line(os.path.join(out, 'name_logo.rgba'))
    for kind in ('engine', 'normal0'):
        bank = f"{en['sound']:05d}"  # (GT4's bank files: five digits)
        src = os.path.join(GT4X, 'sound', kind, bank)
        if os.path.exists(src):
            shutil.copy(src, os.path.join(out, 'raw', 'sound', kind, bank))
        else:
            say(f'sound: no {kind}/{bank}')

    # the engine: GT4's curve at 1000 .. by 500, scaled to the sheet's power; GT4's gears and final
    redline = min(en['redline'] or 7000, 10000)
    end = min(max(p for p, _ in en['points']), 10000)
    npoints = min(19, max(15, (end - 1000) // 500 + 1))
    curve = [curve_at(en['points'], 1000 + 500 * k) for k in range(npoints)]
    ps = round(hp * 1.0139, 1)
    radius = g3.physics_radius(g3.NFS[model_car])
    vmax = redline / 60 * 2 * 3.14159265 * radius / (fwd[-1] * final) * 2.23694 if fwd and final else 0
    g6 = (fwd + [0.0] * 6)[:6]

    # the rows
    skins = g3.nfs_skins()
    used = set(g3.KNOWN_FRED)
    for src in (g3.NEW_CARS, os.path.join(ROSTER, 'new_cars_rows.inc')):
        used |= {(int(t), int(s)) for t, s in re.findall(r'(-?\d+), (-?\d+), \d,\s*\n\s*"[\d.]+", ', open(src).read())}
    model, handling = g3.NFS[model_car], g3.NFS[handling_car]
    pool = [p for p in g3.fred_pool(skins) if p not in used]
    fred = next((p for p in pool if p[0] in (model, model + 1)), pool[0] if pool else (-1, -1))
    ident = 'k' + re.sub(r'\W', '', name.split("'")[0].title())
    zero60, top = opt('--zero60', '0.0'), opt('--top-mph', round(vmax), int)
    L = [f'# {name}: GT4 {label} ({code}); class {cls}, {hp:g} hp (sheet) = {ps:g} PS (GT4 {en["ps"]} PS, {en["torque"]:g} kgfm)',
         f'#   CHASSIS {ch["length"]} x {ch["height"]} mm, wheelbase {ch["wb"]} mm, {ch["mass"]} kg; tyres front {front[2]} (r {front[0]:.3f}), '
         f'rear {rear[2]} (r {rear[0]:.3f})',
         f'#   stand-in wheels at x {stubs[0][0]:.3f} / {stubs[1][0]:.3f}, z -+{half_wb:.3f}; physics half tracks {ht[0]:.3f} / {ht[1]:.3f}',
         f'#   engine: sound bank {en["sound"]}, redline {redline}, curve {en["points"][0][0]}..{end} rpm; gears {fwd} final {final}: top gear '
         f'at the redline {vmax:.0f} mph on {model_car}\'s tyre',
         f'#   model car {model_car} ({model}), handling {handling_car} ({handling}); Fred {fred}; rim {rim or "NONE"}; logo {"yes" if logo else "NONE"}',
         f'#   shapes: {shapes}', '',
         f'// car {ntype}, the {name} (H108: GT4 {label} / {code}, class {cls})',
         f'constexpr EngineFigures {ident}Engine = {{900.0f, {float(redline):.1f}f, {float(redline + 500):.1f}f,',
         '    {' + ', '.join(f'{v:.2f}f' for v in curve) + '},',
         f'    {final:.3f}f, {{' + ', '.join(f'{x:.3f}f' for x in g6) + f'}}, {ps:.1f}f, 1.0f, {min(6, len(fwd))}, {npoints}}};', '',
         f'    {{{ntype}, {model}, {handling}, 1, "{model_car}", {model}, 1, nullptr, "THUMBNAIL_NONE_{ntype}", "tex:LOGO_NFS", '
         f'"the {name}", {handling}, false, "{name}", -1,',
         f'     {ch["mass"] / 1000:.3f}f, {ch["length"] / 1000:.3f}f, {2 * stubs[0][0] + front[1]:.3f}f, {ch["height"] / 1000:.3f}f, &{ident}Engine,',
         f'     nullptr, 0, 0, -1, {ht[0]:.3f}f, {ht[1]:.3f}f, nullptr, 0.0f,',
         f'     {chr(34) + code + "/name_logo.rgba" + chr(34) if logo else "nullptr"}, {fred[0]}, {fred[1]}, {GAME_CLASS[cls]},',
         f'     "{zero60}", {top}, {int(round(hp))}}},  // {label} (H108; one paint: GT4 colour 0)',
         f'    {{{ntype}, "{model_car}", "{code}", "{rim}", {ch["wb"] / 1000:.3f}f, -1.0f, -1.0f, 0.0f, 0.0f, 1.0f, false, +1, {model}, '
         f'nullptr, 0.0f, 0.0f, true, true, 0.015f}},  // g_cars[]: {name} (GT4: nose +1)',
         f'    {{{ntype}, "{code}", "{en["sound"]:05d}", "the {name}", "normal0"}},  // kSoundCars[] (GT4 banks)',
         f'    {{{ntype}, "{cls}"}},  // car_classes.hpp kAddedCars']
    text = '\n'.join(L)
    open(os.path.join(out, 'import.txt'), 'w').write(text + '\n')
    say(text)
    say(f'\n(written to {os.path.join(out, "import.txt")}; shapes to check: {os.path.join(out, "shapes.png")})')


if __name__ == '__main__':
    main()

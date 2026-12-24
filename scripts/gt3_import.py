#!/usr/bin/env python3
"""H90: one Gran Turismo 3 car's data for Hot Pursuit 2, in one command (GT_CAR_PIPELINE.md section 15): every export, the
GT4 rim and the name logo, and the code rows to paste (kNew[], its Paint table, its EngineFigures, g_cars[], kSoundCars[]),
filled from GT3's catalogue and the lead's roster (scripts/gt3_roster.tsv). Game data stays in exports/, never in git.

usage: gt3_import.py <GT3 label>                 (e.g. r34_gtr_v2_00; the roster row of that label gives class / power / donors)
       gt3_import.py <GT3 label> --type N        (the new car type; default: the next free one in native/new_cars.cpp)
       gt3_import.py <GT3 label> --rows-only     (no exports: only the rows, from what exports/<id>/ already has)
       gt3_import.py find <text>                 (GT3 labels / models whose name has <text>)

Writes exports/<model id>/: model/ (glTF), paints/p<N> (distinct paints only), <id>_body_paints.gt3m (or _body.gt3m with
one paint), <id>_wheel_front|rear.gt3m (placement), raw/sound/engine|<exhaust>/<sound id>, engine.wav (GT3's own sound
rendered for the lead to hear: never put in before he has), name_logo.png / .rgba (GT3's arcade logo), import.txt (the
rows); exports/gt4/<group>/<code>w (GT4's wheel/menu rim of the same car, dumped) and exports/gt4/<code>w.gt3m.

The roster's rules (the lead, 2026-11-15): model car = the best-fit wheelbase car; FR / MR / RR: the handling (and
drivetrain) car is the roster's handling donor; AWD: the AWD comparison car; FF (no FF in NFS): the closest AWD car.
Class: the roster's tier (A 0, B 1, C1 / C2 2, D1 / D2 3, E 4). Power: the roster's hp (x 1.0139 = PS), GT3's curve
scaled to it. Rims: GT4's. Everything printed is a proposal: check the paints' finishes and the Fred pair by eye.
"""
import csv
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
# (the setup) every input and output folder can come from the environment; the defaults are the development machine's
OGS = os.environ.get('GT_SOURCES') or os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), 'other_game_sources')
EXPORTS = os.environ.get('NFS_EXPORTS_DIR') or os.path.join(OGS, 'exports')
GT3TOOL = os.environ.get('GT3TOOL') or os.path.join(OGS, 'GT3-revisited/build/gt3tool')
ISO = os.environ.get('GT3_ISO') or os.path.join(OGS, 'Gran Turismo 3/Release/Gran Turismo 3 - A-Spec (USA) (v1.10).iso')
GT4X = os.environ.get('GT4_EXTRACTED') or os.path.join(EXPORTS, 'gt4/extracted')
GT4_SPECDB = os.path.join(GT4X, 'specdb/GT4_US2560')
MODELTOOL = os.environ.get('GTPS2MODELTOOL') or os.path.join(OGS, 'GTPS2ModelTool/GTPS2ModelTool/bin/Release/net10.0/GTPS2ModelTool.dll')
NFS_ASSETS = os.environ.get('NFS_ASSETS') or os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'assets/beta')
GLOBALB = os.path.join(NFS_ASSETS, 'GLOBAL/GLOBALB.BUN')
DOTNET_ROOT = os.environ.get('DOTNET_ROOT') or os.path.expanduser('~/.dotnet')
ROSTER = os.path.join(HERE, 'gt3_roster.tsv')
NEW_CARS = os.path.join(ROOT, 'native/new_cars.cpp')

# NFS car types (CarTypeInfoArray order; +1 = its NFS Edition) by the roster's donor names
NFS = {'CORVETTE': 0, 'VIPERGTS': 2, 'CLK_GTR': 5, 'MCLAREN': 7, 'MCLARENLM': 9, 'MUSTANG': 11, 'TS50': 13, 'HOLDEN': 15,
       'CARRERAGT': 17, 'BMWM5': 19, 'BMWZ8': 20, 'SPIDER': 21, 'F50': 23, 'BARCHETTA': 25, 'JAGUAR': 27, 'VANQUISH': 29,
       'VAUXHALL': 35, 'OPEL': 37, '911TURBO': 39, 'ELISE': 41, 'CL55AMG': 43, 'DIABLO': 45, 'MURCIELAGO': 47}
AWD = {'911TURBO': 2.350, 'DIABLO': 2.650, 'MURCIELAGO': 2.665}  # NFS's AWD cars and their wheelbases (the roster)
CLASS = {'A': 0, 'B': 1, 'C1': 2, 'C2': 2, 'D1': 3, 'D2': 3, 'E': 4}
TYRE_R = 0.345  # NFS's drawn tyre radius (m): the gearing check


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def dotnet(*args):
    env = dict(os.environ, DOTNET_ROOT=DOTNET_ROOT, TMPDIR=os.environ.get('DOTNET_TMP') or os.path.expanduser('~/.cache/dotnet-tmp'),
               DOTNET_CLI_TELEMETRY_OPTOUT='1')
    os.makedirs(env['TMPDIR'], exist_ok=True)
    return subprocess.run([os.path.join(DOTNET_ROOT, 'dotnet'), *args], capture_output=True, text=True, env=env)


def gt3(*args):
    return run([GT3TOOL, args[0], ISO, *args[1:]])


# ---- GT3's catalogue (gt3tool car)
def catalogue(label):
    out = gt3('car', label).stdout
    c = {'label': label}
    m = re.search(r'^(.*)  \[(\S+), model (\S+)\]', out, re.M)
    c['name'], c['model'] = m.group(1).strip(), m.group(3)
    m = re.search(r'Engine\s+(.*?), (\d+) PS @ (\S+) ?rpm, ([\d.]+) kgfm', out)  # (rpm '-' on some tuner cars)
    c['engine'], c['ps'], c['ps_rpm'], c['kgfm'] = m.group(1), int(m.group(2)), m.group(3), float(m.group(4))
    m = re.search(r'Body\s+(\d+) kg, (\d+) x (\d+) x (\d+) mm, wheelbase (\d+) mm, front (\d+)%, (\S+)', out)
    c['kg'], c['l'], c['w'], c['h'], c['wb'], c['front'], c['drive'] = (*map(int, m.groups()[:6]), m.group(7))
    m = re.search(r'Gearbox\s+(\d+) speed, final ([\d.]+): (.*)', out)
    c['final'], c['gears'] = float(m.group(2)), [float(x) for x in m.group(3).split()]
    m = re.search(r'Curve\s+(.*)', out)
    c['curve'] = {int(a): float(b) for a, b in (p.split(':') for p in m.group(1).split())}
    m = re.search(r'sound (\d+) variant (\d+)', out)
    c['sound'], c['variant'] = m.group(1), int(m.group(2))
    return c


def curve15(curve, top=8000):
    """kgfm at 1000 .. top by 500 (EngineFigures.curve_kgfm, H91: to 10000): GT3's points, below its first on its first slope"""
    rpms = sorted(curve)
    out = []
    for r in range(1000, top + 1, 500):
        if r in curve:
            out.append(curve[r])
        elif rpms[0] < r < rpms[-1]:  # between two of its points: on the line between them (the lead 2026-11-26: a curve
            # by 400 rpm (nm0006, ni0087) had only 2000 / 4000 / 6000 / 8000 taken, the rest put on its LAST slope: a
            # spike of 102 kgfm at 2500, the R-Tune shifting at 4465 rpm through all six gears)
            a = max(x for x in rpms if x < r)
            b = min(x for x in rpms if x > r)
            out.append(curve[a] + (curve[b] - curve[a]) * (r - a) / (b - a))
        elif r < rpms[0]:
            a, b = rpms[0], rpms[1]
            out.append(max(0.0, curve[a] + (curve[b] - curve[a]) * (r - a) / (b - a)))
        else:  # above its last: on its last slope
            a, b = rpms[-2], rpms[-1]
            out.append(max(0.0, curve[b] + (curve[b] - curve[a]) * (r - b) / (b - a)))
    return out


# ---- GT3's paints (carcolor.db / .sdb: GT_CAR_PIPELINE.md section 3)
def id_hash(label):
    v = sum(label.encode()) & 0xFFFF
    for ch in label.encode():
        v = ((((v << 7) | (v >> 57)) & (2 ** 64 - 1)) + ch) & (2 ** 64 - 1)
    return v


def paints_of(model):
    d = os.path.join(EXPORTS, 'gt3db/database')
    db, sdb = open(os.path.join(d, 'carcolor.db'), 'rb').read(), open(os.path.join(d, 'carcolor.sdb'), 'rb').read()

    def s(i):
        off = struct.unpack_from('<I', sdb, 16 + i * 4)[0]
        return sdb[off + 2:off + 2 + struct.unpack_from('<H', sdb, off)[0]].rstrip(b'\0').decode('latin1')
    n, idl, defs = struct.unpack_from('<III', db, 8)
    rec = {}
    for q in range(struct.unpack_from('<I', db, defs)[0]):
        i, a, _b, rgb = struct.unpack_from('<IIII', db, defs + 4 + 16 * q)
        rec[i] = (s(a), rgb & 0xFFFFFF)
    for k in range(n):
        h, cnt, off = struct.unpack_from('<QII', db, 0x18 + 16 * k)
        if h == id_hash(model):
            return [rec[struct.unpack_from('<I', db, idl + off + 4 * j)[0]] for j in range(cnt)]
    return []


# ---- NFS's skin table (GLOBALB chunk 0x34601: SkinInfo 0x40 a row)
def nfs_skins():
    d = open(GLOBALB, 'rb').read()
    i = d.find(struct.pack('<I', 0x34601))
    while i >= 0 and struct.unpack_from('<i', d, i + 4)[0] % 0x40:
        i = d.find(struct.pack('<I', 0x34601), i + 1)
    o, size = i + 8, struct.unpack_from('<i', d, i + 4)[0]
    rows = []
    for r in range(size // 0x40):
        t, sk = struct.unpack_from('<ii', d, o + r * 0x40)
        rows.append((t, sk, d[o + r * 0x40 + 8:o + r * 0x40 + 40].split(b'\0')[0].decode('latin1'),
                     struct.unpack_from('<I', d, o + r * 0x40 + 0x28)[0]))
    return rows


COLOUR_WORDS = ['white', 'black', 'silver', 'grey', 'gray', 'blue', 'red', 'yellow', 'green', 'orange', 'purple', 'gold',
                'bronze', 'brown']


def word_of(name):
    n = name.lower()
    return next((w for w in COLOUR_WORDS if w in n), '')


def finish_rows(model, paints, skins):
    """per GT3 paint: the model car's skin of its colour (textures loaded, never shown) and a shipped row of that colour
    (its finish), the model car's own first; pearl / metallic names preferred to a row of the same kind"""
    own = [r for r in skins if r[0] == model]
    out = []
    for name, _rgb in paints:
        w = word_of(name)
        mine = next((r for r in own if word_of(r[2]) == w), None) or (own[0] if own else (model, 1, '?', 0))
        pearl = 'pearl' in name.lower()
        pool = [r for r in skins if word_of(r[2]) == w and r[0] < 49]
        pick = mine
        if pearl:
            pick = next((r for r in pool if 'pearl' in r[2].lower()), mine)
        elif not word_of(mine[2]) == w and pool:
            pick = pool[0]
        out.append((mine[1], pick[0], pick[1], f'{mine[2]} / row {pick[0]}:{pick[1]} {pick[2]}'))
    return out


def fred_pairs(model, skins):
    """{type, skin} pairs a new car can be kept as: a skin the model car (or its NFS Edition) never offers, taken from the
    other one; minus the pairs new_cars.cpp already uses"""
    src = open(NEW_CARS).read()
    used = {(int(a), int(b)) for a, b in re.findall(r'^\s*\{\d+, (\d+), -?\d+, (\d+), "', src, re.M)}
    used |= {(int(a), int(b)) for a, b in re.findall(r'^\s*(\d+), (\d+)\},\s*// Fred', src, re.M)}
    # (the model car is a base car, the roster's; its NFS Edition the next type, but BMWM5 19 / BMWZ8 20 have none)
    pairs = []
    for t, other in (((model, model + 1), (model + 1, model)) if model not in (19, 20) else ()):
        offers = {r[1] for r in skins if r[0] == t}
        for s in sorted({r[1] for r in skins if r[0] == other} - offers):
            if (t, s) not in used:
                pairs.append((t, s))
    return pairs, used


def next_type():
    src = open(NEW_CARS).read()
    k = src.index('constexpr NewCar kNew[]')
    types = [int(t) for t in re.findall(r'^\s*\{(\d+), \d+, -?\d+, \d+, "', src[k:], re.M)]
    return max(types) + 1


def next_thumbnail():
    src = open(NEW_CARS).read()
    used = [int(n) for n in re.findall(r'"THUMBNAIL_CLOAK_(\d+)"', src)]
    return min(used) - 1


# ---- the roster (the lead's PDF, scripts/gt3_roster.tsv)
def roster_row(label):
    with open(ROSTER) as f:
        for row in csv.DictReader((ln for ln in f if not ln.startswith('#')), delimiter='\t'):
            if row['label'] == label:
                return row
    sys.exit(f'{label} is not in {ROSTER}')


def donors(row):
    drive, model = row['drive'], row['model_car']
    if drive in ('AWD', 'FF'):
        handling = row['awd_car'] or min(AWD, key=lambda k: abs(AWD[k] - float(row['wb_mm']) / 1000))
    else:
        handling = row['handling_car']
    return NFS[model], NFS[handling], handling


# ---- exports
def export_gt3(c, out):
    os.makedirs(out, exist_ok=True)
    m = c['model']
    if not os.path.exists(os.path.join(out, 'model', m + '.glb')):
        gt3('model', f'cars/day/{m}', os.path.join(out, 'model'), '--gltf')
    seen, distinct = {}, []
    for n in range(12):
        p = os.path.join(out, 'paints', f'p{n}')
        if not os.path.isdir(p):
            gt3('model', f'cars/day/{m}', p, f'--paint={n}')
        h = hashlib.md5(b''.join(open(os.path.join(p, f), 'rb').read() for f in sorted(os.listdir(p)) if f.endswith('.png'))).hexdigest()
        if h in seen:
            shutil.rmtree(p)  # the same as an earlier paint (out of range: paint 0's)
        else:
            seen[h] = n
            distinct.append(n)
    glb = os.path.join(out, 'model', m + '.glb')
    conv = [sys.executable, os.path.join(HERE, 'gt3_model_convert.py')]
    done = os.path.exists(os.path.join(out, f'{m}_body_paints.gt3m' if len(distinct) > 1 else f'{m}_body.gt3m'))
    if done and not os.environ.get('GT3_RECONVERT'):
        print('  (body already converted: GT3_RECONVERT=1 to make it again)')
    elif len(distinct) > 1:
        r = run(conv + [glb, os.path.join(out, f'{m}_body_paints.gt3m'), 'body', '--paints', os.path.join(out, 'paints'), '--smooth-cut'])
    else:
        r = run(conv + [glb, os.path.join(out, f'{m}_body.gt3m'), 'body', '--smooth-cut'])
    if not done or os.environ.get('GT3_RECONVERT'):
        print(r.stdout.strip().splitlines()[-1] if r.stdout.strip() else r.stderr.strip())
    for axle, node in (('front', 'fr'), ('rear', 'rr')):
        run(conv + [glb, os.path.join(out, f'{m}_wheel_{axle}.gt3m'), f'wheel_{node},wheel_{node}_tyre'])
    v = c['variant']
    exhaust = f'normal{v}' if v < 4 else f'turbo{v - 4}'
    for folder in ('engine', exhaust):
        gt3('extract', f'sound/{folder}/{c["sound"]}', os.path.join(out, 'raw'))
    if not os.path.exists(os.path.join(out, 'engine.wav')):
        gt3('engine-wav', c['sound'], str(v), os.path.join(out, 'engine.wav'), '2')
    # the name logo: GT3's arcade car select, element <label>
    pmb = gt3('menu-pmb', 'menu/US/arcade1.pmb').stdout
    m2 = re.search(r'elem "%s" .*\n\s+image (\d+)' % re.escape(c['label']), pmb)
    if m2:
        gt3('menu-image', 'menu/US/arcade1.pmb', m2.group(1), os.path.join(out, 'name_logo.png'))
        run([sys.executable, os.path.join(HERE, 'png_to_rgba.py'), os.path.join(out, 'name_logo.png'), os.path.join(out, 'name_logo.rgba')])
    return [n for n in distinct], exhaust, bool(m2)


# (H91, the lead 2026-11-16: "for each car missing its own rim, take the rim from the most similarly named model in GT4: same
# maker + model name, nearest year / variant") GT3 label -> the GT4 label whose rim it wears (GT3's own label not in GT4)
GT4_SIMILAR = {'rsx_detroitver_01': 'acura_rsx_s_04', 'altezza_rs200_98': 'altezza_lm_race_00', 'delsol_sir_95': 'delsol_sir_92',
               'roadster_rs_00': 'miata_rs_00', 'slk230_komp_00': 'slk230_komp_98', 'elise_190_00': 'elise_190_98',
               'impreza_wrx_00': 'impreza_wrx_sti_00', 'nismo_gtr_lm_00': 'nismo_gtr_lm_95', 's2000_typev_00': 's2000_typev_03',
               'z_s_2seat_tt_98': '_300zx_2seat_us_98', 'rx8_01': 'rx8_concept_01', 'gto_tt_99': '_3000gt_vr4_us_98',
               'celica_gt_four_95': 'celica_gt_four_98', 's4_00': 'a4_dtm_04', 'r34_gtr_rtune_00': 'r34_gtr_rtune_99',
               'nismo400r_00': 'nismo400r_96', 'ctr2_00': 'ctr2_96', 'xj220_gt_road_00': 'xj220_gt_road_92'}
# a GT4 rim GTPS2ModelTool cannot dump -> the same maker's nearest one (the SLK 230's mbnz0011: the CL600's mbnz0007)
RIM_BROKEN = {'mbnz0011': 'mbnz0007'}


def export_rim(label):
    """GT4's rim of the same car (its label in GT4's SpecDB -> its model code -> wheel/menu/<code>), else of GT4_SIMILAR's"""
    r = run([sys.executable, os.path.join(HERE, 'gt4_specdb.py'), GT4_SPECDB, 'model', label])
    m = re.search(r"-> \['(\w+)'", r.stdout)
    if not m and label in GT4_SIMILAR:
        r = run([sys.executable, os.path.join(HERE, 'gt4_specdb.py'), GT4_SPECDB, 'model', GT4_SIMILAR[label]])
        m = re.search(r"-> \['(\w+)'", r.stdout)
    if not m:
        return None, 'not in GT4 (pick a rim of its maker by hand)'
    code = RIM_BROKEN.get(m.group(1), m.group(1))
    src = os.path.join(GT4X, 'wheel/menu', code)
    if not os.path.exists(src):
        return code, f'GT4 {code} has no wheel/menu/{code}'
    group = os.path.join(EXPORTS, 'gt4', 'wheels_' + code[:4])
    os.makedirs(group, exist_ok=True)
    dst = os.path.join(group, code + 'w')
    # (2026-12-24: the setup imports the GT3 cars side by side) one import at a time makes a rim: a folder as the lock
    lock = dst + '.lock'
    import time
    while True:
        try:
            os.mkdir(lock)
            break
        except FileExistsError:
            time.sleep(0.2)
    try:
        if not os.path.exists(dst):
            shutil.copy(src, dst)
        if not os.path.isdir(dst + '_dump'):
            dotnet(MODELTOOL, 'dump', '-i', dst)
        out = os.path.join(EXPORTS, 'gt4', code + 'w.gt3m')
        r = run([sys.executable, os.path.join(HERE, 'obj_to_gt3m.py'), os.path.join(dst + '_dump', 'model0.obj'), out])
    finally:
        os.rmdir(lock)
    return code, (r.stdout.strip().splitlines() or [r.stderr.strip()])[-1]


# ---- the rows
def rows(c, row, ntype, distinct, exhaust, logo, rim_code):
    model, handling, hname = donors(row)
    skins = nfs_skins()
    gt3paints = paints_of(c['model'])
    paints = [gt3paints[n] if n < len(gt3paints) else (f'Paint {n}', 0x808080) for n in distinct]
    fin = finish_rows(model, paints, skins)
    pairs, used = fred_pairs(model, skins)
    hp = float(row['hp'])
    ps = round(hp * 1.0139, 1)
    cur = curve15(c['curve'])
    top = max(c['curve'])
    redline, maxrpm = float(top - 500), float(top)
    gears = (c['gears'] + [c['gears'][-1]] * 6)[:6] if len(c['gears']) < 6 else c['gears'][:6]
    top_gear = c['gears'][-1]
    vmax = redline / 60 * 2 * 3.14159265 * TYRE_R / (top_gear * c['final']) * 2.23694
    cls = CLASS[row['class']]
    ident = re.sub(r'\W', '', row['short'].title())
    nm = row['name']
    thumb = next_thumbnail()
    fred = pairs[0] if pairs else None
    L = []
    say = L.append
    say(f'# {nm}: GT3 {c["label"]} ({c["model"]}), {c["name"]}')
    say(f'#   GT3: {c["engine"]}, {c["ps"]} PS @ {c["ps_rpm"]}, {c["kg"]} kg, {c["l"]} x {c["w"]} x {c["h"]} mm, '
        f'wheelbase {c["wb"]} mm, {c["drive"]}, gears {c["gears"]} final {c["final"]}, sound {c["sound"]} variant {c["variant"]}')
    say(f'#   roster: class {row["class"]} -> CarClass {cls}, {row["drive"]}, {hp:g} hp -> {ps:g} PS, model car {row["model_car"]} ({model}), '
        f'handling + drivetrain {hname} ({handling})' + (' (FF: the closest AWD car)' if row['drive'] == 'FF' else ''))
    say(f'#   gearing: top gear at the {redline:.0f} redline = {vmax:.0f} mph on NFS\'s tyre (roster top speed {row["top_mph"]} mph)')
    say(f'#   distinct paints: {len(distinct)} (GT3 paint numbers {distinct}); exhaust bank {exhaust}; name logo {"yes" if logo else "NONE"}; '
        f'GT4 rim {rim_code}w' if rim_code else '#   GT4 rim: none found')
    say(f'#   Fred pairs free for model {model}: {pairs} (used: {sorted(used)})')
    say('')
    say(f'// car {ntype}, the {nm}: Gran Turismo 3\'s {c["model"]} ({c["name"]}: {c["engine"]}, its curve scaled to the roster\'s {hp:g} hp = {ps:g} PS;')
    say(f'// {len(c["gears"])} speeds GT3\'s)')
    say(f'constexpr EngineFigures k{ident}Engine = {{900.0f, {redline:.1f}f, {maxrpm:.1f}f,')
    say('    {' + ', '.join(f'{v:.1f}f' for v in cur) + '},')
    say(f'    {c["final"]:.3f}f, {{' + ', '.join(f'{g:.3f}f' for g in gears) + f'}}, {ps:g}f'
        + (', -1.0f}; // TorqueSplit: its handling car\'s (AWD)' if row['drive'] in ('AWD', 'FF') else '};'))
    say(f'// its {len(paints)} Gran Turismo 3 paints (carcolor.db), the model car\'s skin / a shipped row of each colour behind them')
    say(f'constexpr Paint k{ident}Paints[] = {{')
    for k, ((name, rgb), (mskin, ft, fs, why)) in enumerate(zip(paints, fin)):
        say(f'    {{{k + 1}, {k}, "{name}", 0x{rgb:06X}, {mskin}, {ft}, {fs}}},  // {why}')
    say('};')
    say('')
    say(f'    {{{ntype}, {model}, {handling}, {fred[1] if fred else "?"}, "{row["model_car"]}", {fred[0] if fred else "?"}, {fred[1] if fred else "?"}, nullptr, '
        f'"THUMBNAIL_CLOAK_{thumb}", "tex:LOGO_NFS", "the {nm}", {handling}, false, "{nm}", -1,')
    say(f'     {c["kg"] / 1000:.3f}f, {c["l"] / 1000:.3f}f, {c["w"] / 1000:.3f}f, {c["h"] / 1000:.3f}f, &k{ident}Engine,  // GT3\'s')
    say(f'     k{ident}Paints, sizeof k{ident}Paints / sizeof k{ident}Paints[0], 1,')
    say('     -1,  // its sound: GT3\'s banks (gt3_engine.cpp), once the lead has heard engine.wav')
    say('     0.0f, 0.0f, nullptr, 0.0f,  // track: the model car\'s until the lead tunes it')
    say(f'     "{c["model"]}/name_logo.rgba",' if logo else '     nullptr,')
    say(f'     {fred[0] if fred else -1}, {fred[1] if fred else -1}, {cls}}},  // Fred; CarClass (the roster\'s {row["class"]})')
    say('')
    say(f'    {{{ntype}, "{row["model_car"]}", "{c["model"]}", "{rim_code + "w" if rim_code else ""}", {c["wb"] / 1000:.3f}f, -1.0f, -1.0f, 0.0f, 0.0f, 1.0f, '
        f'false, -1, {model}, nullptr, 0.0f, 0.0f, true, true, 0.015f}},  // g_cars[] (GT3 body: nose -1; the lead\'s standard: '
        f'1.5 cm arch gap, the medium BBS rim size, no driver)')
    say(f'    {{{ntype}, "{c["model"]}", "{c["sound"]}", "the {nm}", "{exhaust}"}},  // kSoundCars[] (only after the lead approves engine.wav)')
    return '\n'.join(L)


def find(text):
    path = os.path.join(EXPORTS, 'gt3db', 'csv', 'cars.csv')
    if not os.path.exists(path):
        gt3('db', os.path.dirname(path), '_us')
    for r in csv.DictReader(open(path)):
        if text.lower() in (r['name'] + ' ' + r['label'] + ' ' + r['maker']).lower():
            print(f"{r['label']:28} {r['model']:8} {r['maker']:12} {r['name']:44} {r['power_ps']:>4} PS {r['weight_kg']:>5} kg wb {r['wheelbase_mm']} {r['drive']}")



# ---- tracks (H90, the lead 2026-11-15: the drawn tyres at the GT3 body's own, physics with them)
def glb_tyres(glb):
    """per axle (front, rear): the GT3 tyre's centre |x| (half track), its half width and radius (m; GT3's model is real size)"""
    import json
    d = open(glb, 'rb').read()
    jl = struct.unpack_from('<I', d, 12)[0]
    j = json.loads(d[20:20 + jl])
    base = 20 + jl + 8
    out = []
    for name in ('wheel_fr_tyre', 'wheel_rr_tyre'):
        node = next(n for n in j['nodes'] if n.get('name') == name)
        t = node.get('translation', [0, 0, 0])
        lo, hi = [1e9] * 3, [-1e9] * 3
        for p in j['meshes'][node['mesh']]['primitives']:
            a = j['accessors'][p['attributes']['POSITION']]
            for k in range(3):
                lo[k] = min(lo[k], a['min'][k] + t[k])
                hi[k] = max(hi[k], a['max'][k] + t[k])
        out.append((abs(lo[0] + hi[0]) / 2, (hi[0] - lo[0]) / 2, (hi[1] - lo[1]) / 2))
    return out


def nfs_tyres(model_car):
    """per axle: the NFS model car's tyre (TIRE_FRONT_A / TIRE_REAR_A, else the front): radius, half width, and how far its
    middle is outboard of the wheel point (outboard is -y in the tyre solid), as gt3_body.cpp make_wheels measures them"""
    sys.path.insert(0, HERE)
    from nfs_models import decode_solid, load, solids
    d = load(os.path.join(NFS_ASSETS, f'CARS/{model_car}/GEOMETRY.BIN'))
    found = {}
    for s in solids(d):
        so = decode_solid(d, s)
        for axle, part in ((0, '_TIRE_FRONT_A'), (1, '_TIRE_REAR_A')):
            if so['name'] == model_car + part:
                v = [q for st in so['strips'] for q in st['pos']]
                lo = [min(q[k] for q in v) for k in range(3)]
                hi = [max(q[k] for q in v) for k in range(3)]
                found[axle] = ((hi[2] - lo[2]) / 2, (hi[1] - lo[1]) / 2, -(lo[1] + hi[1]) / 2)
    return [found.get(0), found.get(1, found.get(0))]


def half_tracks(glb, model_car):
    """physics half tracks so the drawn NFS tyre (at the GT3 tyre's size, its middle nfs_out outboard of the wheel point)
    has its outer face at the GT3 tyre's"""
    out = []
    for (cx, hw, r), (nr, nhw, nout) in zip(glb_tyres(glb), nfs_tyres(model_car)):
        size = r / nr
        out.append(cx + hw - nout - nhw * size)
    return out


# ---- redlines and gearing (H91)
# real redlines (rpm, manufacturers' / period road tests); GT3's catalogue has none (its curves run 500 .. 2000 past them)
REDLINE = {'accord_euror_00': 8200, 'rsx_detroitver_01': 8100, 'altezza_rs200_98': 7800, 'delsol_sir_95': 8200,
           'roadster_rs_00': 7000, 'slk230_komp_00': 6200, 'trueno_gt_apex_shigeno_00': 10000, 'elise_190_00': 7800,
           'spoon_civic_00': 9000, 'lancer_evo7_gsr_01': 7000, 'supra_rz_97': 6800, 'impreza_wrx_00': 7900,
           'nismo_gtr_lm_00': 8000, 's15_specr_aero_99': 7200, 's2000_typev_00': 9000, 'legacy_b4_blitzen_00': 7000,
           'z_s_2seat_tt_98': 6800, 'rx8_01': 9000, 'gto_tt_99': 7000, 'celica_gt_four_95': 7000, 'clio_sport_v6_00': 7000,
           's4_00': 6800, 'tt_00': 6800, 'beetle_rsi_00': 6800, 'toms_chaser_00': 7000, 'camaro_ss_00': 6000,
           'cl600_00': 6000, 'esprit_sport350_00': 7000, 'rx7_rz_00': 8000, 'impreza_22b_98': 7900, 'nsx_s_zero_97': 8000,
           'lancer_evo6_tommi_gsr_00': 7000, 'r34_gtr_v2_00': 8000, 'tuscan_speed6_00': 7500, 'mines_evo6_00': 8000,
           'r34_gtr_rtune_00': 8000, 'nismo400r_00': 8000, 'mines_r34_00': 8000, 'ctr2_00': 6800, 'xj220_gt_road_00': 7200,
           'viper_gtsr_00': 6000}


def physics_radius(model_type):
    """the NFS model car's rear physics wheel radius (WheelInfo +0x120 + 0x40, +0x0C), m"""
    d = open(GLOBALB, 'rb').read()
    i = d.find(struct.pack('<I', 0x34600))
    while i >= 0 and struct.unpack_from('<i', d, i + 4)[0] < 0x560 * 40:
        i = d.find(struct.pack('<I', 0x34600), i + 1)
    size = struct.unpack_from('<i', d, i + 4)[0]
    base = i + 8 + size % 0x560 + model_type * 0x560
    return struct.unpack_from('<f', d, base + 0x120 + 0x40 + 0x0C)[0]


def geared(gears, final, redline, radius, top_mph):
    """(H91) GT3's ratios, unless top gear at the redline is far from the roster's top speed (GT3's road boxes are tall
    overdrives: the Camaro 284 mph, the Viper GTS-R 369 on NFS's tyre; NFS's drag does not stop them as a real car's does):
    then top gear set so it reaches 1.08 x the top speed at the redline, the gears between spaced as GT3's (geometric
    blend from 1st, which is kept); the final drive kept. Returns (gears, its top speed at the redline in mph, note)"""
    v = lambda g: redline / 60 * 2 * 3.14159265 * radius / (g * final) * 2.23694
    now = v(gears[-1])
    if 0.95 * top_mph <= now <= 1.15 * top_mph:
        return gears, now, 'GT3\'s'
    want = top_mph * 1.08
    top = redline / 60 * 2 * 3.14159265 * radius * 2.23694 / (want * final)
    first = gears[0]
    if top >= first:
        return gears, now, 'GT3\'s (cannot reach: first gear)'
    import math
    n = len(gears)
    # each gear's place between 1st and top on GT3's own log spacing, kept
    lf, lt0, lt1 = math.log(first), math.log(gears[-1]), math.log(top)
    out = [math.exp(lf + (math.log(g) - lf) * (lt1 - lf) / (lt0 - lf)) if n > 1 else top for g in gears]
    return out, v(out[-1]), f'top gear {gears[-1]:.3f} -> {out[-1]:.3f} (was {now:.0f} mph at the redline)'


# ---- the whole roster at once (H90, the lead 2026-11-15: "start the batch import")
KNOWN_FRED = {(21, 6), (19, 9), (20, 6), (39, 9), (17, 2), (18, 1), (48, 1), (1, 1), (47, 6)}  # cars 64..72's {type, skin}
DONE = {'r34_gtr_v2_00'}  # by hand (car 72)


def fred_pool(skins):
    """every {type, skin} a car can be kept as on the memory card: a skin its NFS Edition / base twin offers and it does not
    (Original then reads a valid car); the playable cars only (no cops 31..34, Crown Vic 4, BMWM5 19 / Z8 20: no twin)"""
    offers = {}
    for t, sk, _n, _p in skins:
        offers.setdefault(t, set()).add(sk)
    pool = []
    for base in [0, 2, 5, 7, 9, 11, 13, 15, 17, 21, 23, 25, 27, 29, 35, 37, 39, 41, 43, 45, 47]:
        for t, twin in ((base, base + 1), (base + 1, base)):
            for sk in sorted(offers.get(twin, set()) - offers.get(t, set())):
                pool.append((t, sk))
    return pool


def batch():
    """export every roster car not yet in, and write native/roster/*.inc (the code rows), types from the next free one"""
    skins = nfs_skins()
    used = set(KNOWN_FRED)
    pool = fred_pool(skins)
    ntype = next_type()
    thumbs = list(range(15, 7, -1))  # THUMBNAIL_CLOAK_15..8 (customize.cpp kMaxItems 8); then none (a blank place)
    defs, rows_new, rows_body, rows_sound, report = [], [], [], [], []
    with open(ROSTER) as f:
        roster = list(csv.DictReader((ln for ln in f if not ln.startswith('#')), delimiter='\t'))
    # (cars that came in after the first batch go last: every earlier car keeps its type, Fred pair and thumbnail)
    late = ['trueno_gt_apex_shigeno_00', 'mines_evo6_00']
    roster = [r for r in roster if r['label'] not in late] + [r for r in roster if r['label'] in late]
    for row in roster:
        label = row['label']
        if label in DONE:
            continue
        try:
            c = catalogue(label)
        except Exception as e:  # noqa: BLE001
            report.append(f'{label}: NOT IMPORTED (catalogue: {e})')
            continue
        out = os.path.join(EXPORTS, c['model'])
        print(f'== {ntype} {row["name"]} ({label}, {c["model"]})', flush=True)
        distinct, exhaust, logo = export_gt3(c, out)
        rim, said = export_rim(label)
        model, handling, hname = donors(row)
        gt3paints = paints_of(c['model'])
        paints = [gt3paints[n] if n < len(gt3paints) else (f'Paint {n + 1}', 0x808080) for n in distinct]
        fin = finish_rows(model, paints, skins)
        mine = [p for p in pool if p[0] in (model, model + 1) and p not in used]
        fred = (mine or [p for p in pool if p not in used])[0]
        used.add(fred)
        ident = 'k' + re.sub(r'\W', '', row['short'])
        hp, cls = float(row['hp']), CLASS[row['class']]
        ps = round(hp * 1.0139, 1)
        end = max(c['curve'])
        redline = min(REDLINE.get(label, end - 500), end, 10000)
        top = redline + 500  # (MaxRPM: the limiter)
        gears = [g for g in c['gears'] if g > 0]
        own_engine = len(gears) >= 4 and c['final'] > 0
        if own_engine:
            gears, vmax, gear_note = geared(gears, c['final'], redline, physics_radius(model), float(row['top_mph']))
        points = min(19, max(15, (min(end, 10000) - 1000) // 500 + 1))
        awd = row['drive'] in ('AWD', 'FF')
        lines = [f'// car {ntype}, the {row["name"]} (H90 roster, class {row["class"]}, {row["drive"]}): Gran Turismo 3\'s {c["model"]} '
                 f'({c["engine"]}, {c["ps"]} PS; the roster\'s {hp:g} hp = {ps:g} PS)']
        if own_engine:
            g6 = (gears + [0.0] * 6)[:6]
            lines.append(f'// redline {redline} (real), gearing: {gear_note}; top gear at the redline {vmax:.0f} mph (roster {row["top_mph"]})')
            lines.append(f'constexpr EngineFigures {ident}Engine = {{900.0f, {float(redline):.1f}f, {float(top):.1f}f,')
            lines.append('    {' + ', '.join(f'{v:.2f}f' for v in curve15(c['curve'], 1000 + 500 * (points - 1))) + '},')
            lines.append(f'    {c["final"]:.3f}f, {{' + ', '.join(f'{g:.3f}f' for g in g6) + f'}}, {ps:.1f}f, {"-1.0f" if awd else "1.0f"}, {min(6, len(gears))}, {points}}};')
        lines.append(f'constexpr Paint {ident}Paints[] = {{')
        for k, ((name, rgb), (mskin, ft, fs, _why)) in enumerate(zip(paints, fin)):
            lines.append(f'    {{{k + 1}, {k}, "{name}", 0x{rgb:06X}, {mskin}, {ft}, {fs}}},')
        lines.append('};')
        defs.append('\n'.join(lines))
        ht = half_tracks(os.path.join(out, 'model', c['model'] + '.glb'), row['model_car'])
        thumb = f'THUMBNAIL_CLOAK_{thumbs.pop(0)}' if thumbs else f'THUMBNAIL_NONE_{ntype}'
        first_skin = fin[0][0] if fin else 1
        store = (fred[0], fred[1]) if fred != (model, first_skin) else (-1, -1)
        rows_new.append(
            f'    {{{ntype}, {model}, {handling}, {first_skin}, "{row["model_car"]}", {model}, {first_skin}, nullptr, "{thumb}", "tex:LOGO_NFS", '
            f'"the {row["name"]}", {handling}, false, "{row["name"]}", -1,\n'
            f'     {c["kg"] / 1000:.3f}f, {c["l"] / 1000:.3f}f, {c["w"] / 1000:.3f}f, {c["h"] / 1000:.3f}f, {"&" + ident + "Engine" if own_engine else "nullptr"},\n'
            f'     {ident}Paints, sizeof {ident}Paints / sizeof {ident}Paints[0], 1, -1, {ht[0]:.3f}f, {ht[1]:.3f}f, nullptr, 0.0f,\n'
            f'     {(chr(34) + c["model"] + "/name_logo.rgba" + chr(34)) if logo else "nullptr"}, {fred[0]}, {fred[1]}, {cls},\n'
            f'     "{float(row["zero60"]):.1f}", {int(round(float(row["top_mph"])))}, {int(round(hp))}}},  // {label} (H93: the car select\'s 0-60 / mph / BHP, the roster\'s)')
        rows_body.append(f'    {{{ntype}, "{row["model_car"]}", "{c["model"]}", "{(rim + "w") if rim and "gt3m" in said else ""}", {c["wb"] / 1000:.3f}f, '
                         f'-1.0f, -1.0f, 0.0f, 0.0f, 1.0f, false, -1, {model}, nullptr, 0.0f, 0.0f, true, true, 0.015f}},  // {row["name"]}')
        rows_sound.append(f'    {{{ntype}, "{c["model"]}", "{c["sound"]}", "the {row["name"]}", "{exhaust}"}},')
        vmax = vmax if own_engine else 0
        report.append(f'{ntype} {row["name"]}: {c["model"]}, model {row["model_car"]}, handling {hname}, class {row["class"]}, '
                      f'{len(paints)} paints, Fred {fred}, {thumb}, rim {rim}w ({said.split(":")[0] if ":" in said else said}), '
                      f'logo {"yes" if logo else "none"}, {"own engine" if own_engine else "NO GT3 GEARS: the donor engine"} '
                      f'(redline {redline}, top gear at it {vmax:.0f} mph, roster {row["top_mph"]}; {gear_note if own_engine else ""}; curve to {end} rpm)')
        ntype += 1
    head = '// generated by scripts/gt3_import.py batch (H90): the lead\'s GT3 roster (scripts/gt3_roster.tsv); do not edit by hand\n'
    d = ROSTER
    os.makedirs(d, exist_ok=True)
    for name, parts, sep in (('new_cars_defs.inc', defs, '\n'), ('new_cars_rows.inc', rows_new, '\n'),
                             ('gt3_body_rows.inc', rows_body, '\n'), ('gt3_engine_rows.inc', rows_sound, '\n')):
        open(os.path.join(d, name), 'w').write(head + sep.join(parts) + '\n')
    open(os.path.join(EXPORTS, 'roster_import.txt'), 'w').write('\n'.join(report) + '\n')
    print('\n'.join(report))


def main():
    a = sys.argv[1:]
    if not a:
        sys.exit(__doc__)
    if a[0] == 'batch':
        return batch()
    if a[0] == 'find':
        return find(' '.join(a[1:]))
    label = a[0]
    ntype = int(a[a.index('--type') + 1]) if '--type' in a else next_type()
    row = roster_row(label)
    c = catalogue(label)
    out = os.path.join(EXPORTS, c['model'])
    if '--rows-only' in a:
        distinct = sorted(int(p[1:]) for p in os.listdir(os.path.join(out, 'paints')))
        v = c['variant']
        exhaust = f'normal{v}' if v < 4 else f'turbo{v - 4}'
        logo = os.path.exists(os.path.join(out, 'name_logo.rgba'))
        r = run([sys.executable, os.path.join(HERE, 'gt4_specdb.py'), GT4_SPECDB, 'model', label])
        m = re.search(r"-> \['(\w+)'", r.stdout)
        rim = m.group(1) if m else None
    else:
        distinct, exhaust, logo = export_gt3(c, out)
        rim, said = export_rim(label)
        print('rim:', rim, said)
    text = rows(c, row, ntype, distinct, exhaust, logo, rim)
    open(os.path.join(out, 'import.txt'), 'w').write(text + '\n')
    print(text)
    print(f'\n(written to {os.path.join(out, "import.txt")})')


if __name__ == '__main__':
    main()

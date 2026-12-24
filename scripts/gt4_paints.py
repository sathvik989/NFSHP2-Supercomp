#!/usr/bin/env python3
"""(step 2 of the lead's order, 2026-11-19) Gran Turismo 4's colours for each GT4 car: GT4 keeps one model and a paint patch
car/lod/<code>.pat (Pat0: u16 variations, u16 patches each at 0x10, record offsets from 0x20; a record: u32 address from the
model file's first MDLS, u32 length, the bytes - palette entries). Each colour (variation 1 ..) is written into a copy of the
model and dumped (GTPS2ModelTool, every callback as gt4_import does) into exports/gt4/<code>/colours/colour<v>_dump; the
pass-list body is exported again with those dumps (gt4_to_gtcar.py GT_PAINT_DIRS: a compressed paint section, the same
real-size scale as gt4_import gave it). GT4's names and swatch colours from SpecDB VARIATION (one row per colour of the model:
+4 its colour number, 1-based in the patch's order, +0xC its name, +0x24 RGBA): exports/<code>/paints.txt, one
"<paint> <rrggbb> <name>" a line - and native/roster/gt4_paints.inc, the car select's paint tables (new_cars.cpp Paint).

    gt4_paints.py [code ...]     (default: every GT4 car with a pass-list body and a lamp table)
    gt4_paints.py --tables       the car select's paint tables from every paints.txt: native/roster/gt4_paints.inc, and each
                                 GT4 car's row (new_cars_rows.inc / new_cars.cpp) pointed at its table
"""
import os
import re
import shutil
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
ROSTER = os.environ.get('NFS_ROSTER_DIR') or os.path.join(ROOT, 'native/roster')  # (the setup's made tables: NFS_ROSTER_DIR)
sys.path.insert(0, HERE)
import gt3_import as g3  # noqa: E402
import gt4_import as g4  # noqa: E402
import gt4_lamps  # noqa: E402
import gt4_specdb as sdb  # noqa: E402

SPEC = os.path.join(g4.GT4X, 'specdb', 'GT4_US2560')


def colours(label):
    """[(number 1.., name, (r, g, b))] of the car label's colours, in their numbers' order; a name the American table leaves
    blank (the Ford GT's, the RUF's) from the British, then the other languages', then "Colour <n>".
    """
    out = None
    for lang in ('american', 'british', 'german', 'french', 'italian', 'spanish'):
        try:
            got = colours_in(label, lang)
        except Exception:  # noqa: BLE001
            continue
        if out is None:
            out = got
        else:
            out = [(n, nm or g[1], rgb) for (n, nm, rgb), g in zip(out, got)]
        if all(nm for _, nm, _ in out):
            break
    return [(n, nm or f'Colour {n}', rgb) for n, nm, rgb in out or []]


def colours_in(label, lang):
    cv = sdb.Dbt(os.path.join(SPEC, f'CAR_VARIATION_{lang}.dbt'))
    var = sdb.Dbt(os.path.join(SPEC, f'VARIATION{lang}.dbt'))
    strs = sdb.Sdb(os.path.join(SPEC, f'{lang}_StrDB.sdb'))
    out = []
    for i in cv.rows_of(sdb.label_id(SPEC, f'CAR_VARIATION_{lang}', label)):
        key_row, _ = struct.unpack_from('<ii', cv.row(i))
        for k in var.rows_of(key_row):
            r = var.row(k)
            num = struct.unpack_from('<i', r, 4)[0]
            name = (strs.get(struct.unpack_from('<i', r, 0xC)[0]) or '').strip()
            rgb = tuple(r[0x24:0x27])
            out.append((num, name, rgb))
    return sorted(out)


def colour_dumps(code):
    """the texture dumps of GT4's colours 1 .. (the base dump is colour 0)"""
    src = os.path.join(g4.CARX, 'car/lod', code)
    pat = src + '.pat'
    if not os.path.exists(pat):
        return []
    d = open(pat, 'rb').read()
    model = open(src, 'rb').read()
    base = model.find(b'MDLS')
    if d[:4] != b'Pat0' or base < 0:
        return []
    nv, npat = struct.unpack_from('<HH', d, 0x10)
    work = os.path.join(g4.EXPORTS, 'gt4', code, 'colours')
    os.makedirs(work, exist_ok=True)
    dirs = []
    for v in range(1, nv):
        dst = os.path.join(work, f'colour{v}')
        if not os.path.isdir(dst + '_dump'):
            m = bytearray(model)
            for k in range(npat):
                o = struct.unpack_from('<I', d, 0x20 + 4 * (v * npat + k))[0]
                a, ln = struct.unpack_from('<II', d, o)
                m[base + a:base + a + ln] = d[o + 8:o + 8 + ln]
            open(dst, 'wb').write(m)
            g4.dump(dst, dst, callbacks=True)
        dirs.append(os.path.join(dst + '_dump', 'Textures'))
    return dirs


def tables():
    """native/roster/gt4_paints.inc (a Paint table per GT4 car: skin = paint + 1, the paint, GT4's name, GT4's colour in GS
    units 0xBBGGRR (0x80 = 1.0), the model car's skin 1 loaded, its finish from the model car's skin 1) and the rows' paints"""
    bodies = open(os.path.join(ROSTER, 'gt3_body_rows.inc')).read() + open(os.path.join(ROOT, 'native/gt3_body.cpp')).read()
    rows_inc = os.path.join(ROSTER, 'new_cars_rows.inc')
    new_cars = os.path.join(ROOT, 'native/new_cars.cpp')
    code_type = {code: int(t) for t, code in re.findall(r'^\s*\{(\d+), "[A-Z0-9_]+", "(\w+)", "', bodies, re.M)}
    code_type.pop('ty0110', None)
    # (and the GT3 cars wearing GT4's body: gt3_body.cpp kGt4Bodies, step 3)
    swapped = {int(t): c for t, c in re.findall(r'^\s*\{(\d+), "(\w+)", [\d.]+f / [\d.]+f\}', open(os.path.join(ROOT, 'native/gt3_body.cpp')).read(), re.M)}
    pairs = [(t, c) for c, t in code_type.items() if t not in swapped] + sorted(swapped.items())
    out = ['// (step 2, 2026-11-19) GT4\'s colours for the GT4 cars (scripts/gt4_paints.py --tables, from GT4\'s VARIATION rows): skin =',
           '// paint + 1, the body\'s paint (its file\'s paint section, gt4_to_gtcar.py), GT4\'s name and colour (GS units), the model',
           '// car\'s skin 1 loaded and its finish', '']
    done, single = [], []
    for t, code in sorted(pairs):
        f = os.path.join(g4.EXPORTS, code, 'paints.txt')
        if not os.path.exists(f):
            continue
        texts = [open(rows_inc).read(), open(new_cars).read()]
        m = None
        for tx in texts:
            m = m or re.search(r'^\s*\{%d, (\d+), ' % t, tx, re.M)
        if not m:
            continue
        model = int(m.group(1))
        lines = []
        for line in open(f):
            p, rgb, name = line.rstrip('\n').split(' ', 2)
            r, g, b = (int(rgb[k:k + 2], 16) for k in (0, 2, 4))
            gs = (b // 2) << 16 | (g // 2) << 8 | (r // 2)
            name = name.replace('`', "'").replace('"', '')
            lines.append(f'    {{{int(p) + 1}, {p}, "{name}", 0x{gs:06X}, 1, {model}, 1}},')
        if len(lines) < 2:
            if t in swapped:
                single.append(t)  # (a GT3 car wearing a one-colour GT4 body: its GT3 colours dropped)
            continue
        out += [f'constexpr Paint kGt4Paints{t}[] = {{  // {code}'] + lines + ['};']
        done.append(t)
    open(os.path.join(ROSTER, 'gt4_paints.inc'), 'w').write('\n'.join(out) + '\n')
    for path in (rows_inc, new_cars):
        s_ = open(path).read()
        for t in done:
            # (the row's paints: none yet, or the GT3 car's own list - replaced by GT4's)
            s_ = re.sub(r'(^\s*\{%d, \d+, [^\n]*\n(?:[^\n]*\n){1,2}?\s*)(?:nullptr, 0, 0|k\w+, sizeof k\w+ / sizeof k\w+\[0\], \d+), (-1|\d+),' % t,
                        lambda m_, t=t: f'{m_.group(1)}kGt4Paints{t}, sizeof kGt4Paints{t} / sizeof kGt4Paints{t}[0], 1, {m_.group(2)},', s_, flags=re.M)
        for t in single:
            s_ = re.sub(r'(^\s*\{%d, \d+, [^\n]*\n(?:[^\n]*\n){1,2}?\s*)k\w+, sizeof k\w+ / sizeof k\w+\[0\], \d+, (-1|\d+),' % t,
                        lambda m_: f'{m_.group(1)}nullptr, 0, 0, {m_.group(2)},', s_, flags=re.M)
        open(path, 'w').write(s_)
    print(f'paint tables for {len(done)} cars: {done}; one GT4 colour (GT3 colours dropped): {single}')


def main():
    if sys.argv[1:] == ['--tables']:
        return tables()
    if sys.argv[1:2] == ['--names']:  # paints.txt again from SpecDB (the bodies as they are)
        for code in sorted(c for c in os.listdir(g4.EXPORTS) if os.path.exists(os.path.join(g4.EXPORTS, c, 'paints.txt'))):
            label = re.search(r'GT4 (\S+) \(', open(os.path.join(g4.EXPORTS, code, 'import.txt')).read()).group(1)
            cols = colours(label)
            n = len(open(os.path.join(g4.EXPORTS, code, 'paints.txt')).read().splitlines())
            with open(os.path.join(g4.EXPORTS, code, 'paints.txt'), 'w') as f:
                for p in range(n):
                    num, name, rgb = cols[p] if p < len(cols) else (p + 1, f'Colour {p + 1}', (128, 128, 128))
                    f.write(f'{p} {rgb[0]:02x}{rgb[1]:02x}{rgb[2]:02x} {name}\n')
            print(code, [c[1] for c in cols[:n]])
        return None
    codes = sys.argv[1:] or sorted(c for c in os.listdir(g4.EXPORTS)
                                   if os.path.exists(os.path.join(g4.EXPORTS, c, f'{c}_body3.gt3m'))
                                   and os.path.exists(os.path.join(g4.EXPORTS, c, 'lamps.json')))
    for code in codes:
        imp = open(os.path.join(g4.EXPORTS, code, 'import.txt')).read()
        label = re.search(r'GT4 (\S+) \(', imp).group(1)
        cols = colours(label)
        dirs = colour_dumps(code)
        if len(dirs) + 1 != len(cols):
            print(f'{code}: {len(dirs) + 1} colours in the patch, {len(cols)} in VARIATION - names by order where they exist')
        bd = os.path.join(g4.EXPORTS, 'gt4', code, f'lod_{code}_dump')
        env = dict(os.environ, GT_BODY_SCALE=f'{gt4_lamps.scale_of(code):.6f}', GT_PAINT_DIRS=os.pathsep.join(dirs))
        r = subprocess.run([sys.executable, os.path.join(HERE, 'gt4_to_gtcar.py'), bd, os.path.join(g4.EXPORTS, code, f'{code}_body3.gt3m')],
                           env=env, capture_output=True, text=True)
        if r.returncode:
            print(f'{code}: export failed: {r.stderr[-400:]}')
            continue
        with open(os.path.join(g4.EXPORTS, code, 'paints.txt'), 'w') as f:
            for p in range(len(dirs) + 1):
                num, name, rgb = cols[p] if p < len(cols) else (p + 1, f'Colour {p + 1}', (128, 128, 128))
                f.write(f'{p} {rgb[0]:02x}{rgb[1]:02x}{rgb[2]:02x} {name}\n')
        # (2026-12-13: the Clio's and the Vantage's GT plates were back - their plates.txt named the body file's textures as
        # numbered BEFORE this export, 51 / 32 for 50 / 31 now) the plate parts listed again from the new body file
        subprocess.run([sys.executable, os.path.join(HERE, 'gt4_plate_parts.py'), code], capture_output=True, text=True)
        size = os.path.getsize(os.path.join(g4.EXPORTS, code, f'{code}_body3.gt3m')) / 1e6
        print(f'{code}: {len(dirs) + 1} paints ({", ".join(c[1] for c in cols[:len(dirs) + 1])}); body3 {size:.0f} MB')


if __name__ == '__main__':
    main()

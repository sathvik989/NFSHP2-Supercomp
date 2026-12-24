#!/usr/bin/env python3
"""H92 (the lead 2026-11-16: "add all known wheels", aftermarket: BBS, Enkei ...): GT4's aftermarket wheels for the Customize
screen's Select Rims, and every rim picture the lists show. Game data stays in exports/ (never git); the table the game is
built with is native/roster/wheels.inc.

    scripts/gt4_wheels.py            (all: wheels, pictures, the table; a wheel / picture already made is skipped)

Writes:
  exports/gt4/<id>.gt3m                    each aftermarket wheel (GT4 wheel/menu/<id>, GTPS2ModelTool dump, obj_to_gt3m.py:
                                           drawn by gt3_body.cpp's rim_body as "gt4:<id>")
  exports/gt4/wheel_mini/<id>.rgba         its picture (GT4 piece/wheel_mini/<id>.img; png_to_rgba.py's format)
  exports/gt4/wheel_mini/<code>w.rgba      the GT4 car rims the GT cars wear (gt3_body.cpp g_cars[].rim, roster rows)
  exports/gt4/wheel_mini/nfs_<NAME>.rgba   NFS cars' own rims: their <NAME>_TIRE texture (export/textures, the rim face)
  exports/gt4/wheel_logos/<maker>.rgba     the wheel makers' logos (GT4's wheel shop page)
  native/roster/wheels.inc                 {maker, id, name} per aftermarket wheel, makers in GT4's wheel shop order
Names: GT4 keeps no rim names (its wheel shop shows pictures; rtext.rt2 has only the makers): "<maker> <number>"; the BBS
LM (bbs_002w) keeps the name the lead knows it by.
"""
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import gt3_import as g  # noqa: E402

GT4X = g.GT4X
OUT = os.path.join(g.EXPORTS, 'gt4')
MINI = os.path.join(OUT, 'wheel_mini')
NFS_TEX = os.path.join(os.environ.get('NFS_TEXTURES') or os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'export/textures'), 'CARS/TEXTURES/CARTEXTURES')
# GT4's wheel makers (projects/gtmode/US/rtext.rt2 GTmodeProject::WheelMakerRoot, its order): file prefix -> name
MAKERS = [('bbs_', 'BBS'), ('brdg', 'Bridgestone'), ('dnlp', 'Dunlop'), ('enke', 'Enkei'), ('flkn', 'Falken'), ('oz', 'O.Z.'),
          ('rays', 'RAYS'), ('spln', 'Speedline'), ('ykhm', 'Yokohama')]
KNOWN_NAMES = {'bbs_002w': 'BBS LM'}


def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True)


def dump(path):
    return g.dotnet(g.MODELTOOL, 'dump', '-i', path)


def picture(img_name, out_rgba):
    """a piece/wheel_mini picture -> raw RGBA (skipped when made)"""
    if os.path.exists(out_rgba):
        return True
    src = os.path.join(GT4X, 'piece/wheel_mini', img_name + '.img')
    if not os.path.exists(src):
        return False
    work = os.path.join(MINI, 'img')
    os.makedirs(work, exist_ok=True)
    dst = os.path.join(work, img_name + '.img')
    shutil.copy(src, dst)
    png = os.path.join(work, img_name + '.png')
    if not os.path.exists(png):
        dump(dst)
    if not os.path.exists(png):
        return False
    run([sys.executable, os.path.join(HERE, 'png_to_rgba.py'), png, out_rgba])
    return os.path.exists(out_rgba)


def wheel(wid):
    """a wheel/menu model -> exports/gt4/<id>.gt3m (skipped when made)"""
    out = os.path.join(OUT, wid + '.gt3m')
    if os.path.exists(out):
        return True
    group = os.path.join(OUT, 'wheels_' + wid[:4].rstrip('_'))
    os.makedirs(group, exist_ok=True)
    dst = os.path.join(group, wid)
    if not os.path.exists(dst):
        shutil.copy(os.path.join(GT4X, 'wheel/menu', wid), dst)
    obj = os.path.join(dst + '_dump', 'model0.obj')
    if not os.path.exists(obj):
        dump(dst)
    if not os.path.exists(obj):
        return False
    run([sys.executable, os.path.join(HERE, 'obj_to_gt3m.py'), obj, out])
    return os.path.exists(out)


def maker_logos():
    """(H92) the wheel makers' logos from GT4's wheel shop page (projects/gtmode/US/WheelMakerRoot.gpb: a "gpb2" bundle,
    +0xC count, entries of 16 bytes {name offset, data offset, size, 0} from 0x10; the logos are Tex1 images
    image/gtmode/gtauto/logo/<maker>.png) -> exports/gt4/wheel_logos/<maker>.rgba (178 x ~58)"""
    import struct
    out = os.path.join(OUT, 'wheel_logos')
    os.makedirs(out, exist_ok=True)
    d = open(os.path.join(GT4X, 'projects/gtmode/US/WheelMakerRoot.gpb'), 'rb').read()
    for k in range(struct.unpack_from('<I', d, 0xC)[0]):
        a, b, size, _ = struct.unpack_from('<4I', d, 0x10 + 16 * k)
        name = d[a:d.index(b'\0', a)].decode()
        if '/logo/' not in name:
            continue
        stem = os.path.join(out, os.path.basename(name)[:-4])
        if os.path.exists(stem + '.rgba'):
            continue
        open(stem + '.img', 'wb').write(d[b:b + size])
        dump(stem + '.img')
        # cropped to its drawn pixels (alpha bounding box): drawn into the logo box by its height, padding shrank it (the lead)
        from PIL import Image
        im = Image.open(stem + '.png').convert('RGBA')
        box = im.getchannel('A').point(lambda v: 255 if v > 8 else 0).getbbox()
        if box:
            im.crop(box).save(stem + '_crop.png')
        run([sys.executable, os.path.join(HERE, 'png_to_rgba.py'), stem + ('_crop.png' if box else '.png'), stem + '.rgba'])


def main():
    os.makedirs(MINI, exist_ok=True)
    maker_logos()
    rows, failed = [], []
    names = sorted(os.listdir(os.path.join(GT4X, 'wheel/menu')))
    # (the release's setup, 2026-12-23) the wheels side by side - each its own files (GT4_WHEELS_JOBS, default one a core);
    # the results taken in the makers' order, as one after another gave them
    from concurrent.futures import ThreadPoolExecutor
    todo = [(maker, wid) for prefix, maker in MAKERS
            for wid in names if wid.startswith(prefix) and wid.endswith('w') and re.match(r'^[a-z_]+\d+w$', wid)]
    with ThreadPoolExecutor(max_workers=int(os.environ.get('GT4_WHEELS_JOBS') or os.cpu_count() or 2)) as pool:
        made = list(pool.map(lambda mw: (wheel(mw[1]), picture(mw[1], os.path.join(MINI, mw[1] + '.rgba'))), todo))
    for (maker, wid), (ok, pic) in zip(todo, made):
        if True:
            if not ok:
                failed.append(wid)
                continue
            num = re.search(r'(\d+)w$', wid).group(1).lstrip('0') or '0'
            rows.append((maker, wid, KNOWN_NAMES.get(wid, f'{maker} {int(num):02d}'), pic))
            print(f'{maker:12} {wid:10} {"picture" if pic else "NO PICTURE"}', flush=True)
    # the GT cars' own GT4 rims (their stock rim pictures): every "<code>w" rim the native tables name
    # (the setup) the tables from NFS_ROSTER_DIR (its filled tables) when given
    roster = os.environ.get('NFS_ROSTER_DIR') or os.path.join(ROOT, 'native/roster')
    srcs = [open(p).read() for p in (os.path.join(ROOT, 'native/gt3_body.cpp'), os.path.join(roster, 'gt3_body_rows.inc'),
                                       os.path.join(ROOT, 'native/customize.cpp'))]
    for code in sorted(set(re.findall(r'[":]([a-z_]{4}\d{4})w"', '\n'.join(srcs)))):
        if not picture(code, os.path.join(MINI, code + 'w.rgba')):
            failed.append(code + ' (picture)')
    # NFS cars' own rims
    for f in sorted(os.listdir(NFS_TEX)) if os.path.isdir(NFS_TEX) else []:
        if f.endswith('_TIRE.png'):
            out = os.path.join(MINI, 'nfs_' + f[:-len('_TIRE.png')] + '.rgba')
            if not os.path.exists(out):
                run([sys.executable, os.path.join(HERE, 'png_to_rgba.py'), os.path.join(NFS_TEX, f), out])
    head = ('// generated by scripts/gt4_wheels.py (H92): GT4\'s aftermarket wheels for Select Rims, {maker, id, name}, makers in\n'
            '// GT4\'s wheel shop order; the models / pictures are game data in exports/gt4 (never git). Do not edit by hand\n')
    open(os.path.join(roster, 'wheels.inc'), 'w').write(
        head + ''.join(f'    {{"{m}", "{w}", "{n}"}},\n' for m, w, n, _p in rows))
    print(f'{len(rows)} wheels ({sum(1 for r in rows if r[3])} with pictures); failed: {failed}')


if __name__ == '__main__':
    main()

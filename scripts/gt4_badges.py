#!/usr/bin/env python3
"""GT4's maker badges (piece/tuner_logo2/<maker>.img, ~87 x 73, the small chrome badges) into raw pictures for the car
select's carousel (M-91, the lead 2026-11-16: the new cars that had NFS's logo as their picture show their maker's badge;
native/new_cars.cpp picks <maker> from the car's full name, hud_label.cpp draws them). Game data: the output stays in
exports/, never in git.

usage: gt4_badges.py [maker ...]   (none: every badge; out: exports/gt4/badges/<maker>.rgba)
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gt3_import as g3  # noqa: E402  (the folders, from the environment)

SRC = os.path.join(g3.GT4X, 'piece/tuner_logo2')
OUT = os.path.join(g3.EXPORTS, 'gt4/badges')
MODELTOOL = g3.MODELTOOL


def dump(img, work):
    env = dict(os.environ, DOTNET_ROOT=g3.DOTNET_ROOT, TMPDIR=os.environ.get('DOTNET_TMP') or os.path.expanduser('~/.cache/dotnet-tmp'))
    dst = os.path.join(work, os.path.basename(img))
    shutil.copy(img, dst)
    subprocess.run([os.path.join(g3.DOTNET_ROOT, 'dotnet'), MODELTOOL, 'dump', '-i', dst], capture_output=True, env=env)
    png = dst[:-4] + '.png'
    return png if os.path.exists(png) else None


def main():
    makers = sys.argv[1:] or sorted(f[:-4] for f in os.listdir(SRC) if f.endswith('.img'))
    os.makedirs(OUT, exist_ok=True)
    with tempfile.TemporaryDirectory() as work:
        for m in makers:
            png = dump(os.path.join(SRC, m + '.img'), work)
            if not png:
                print(f'{m}: no picture')
                continue
            im = Image.open(png).convert('RGBA')
            box = im.getbbox()  # (cut to what is drawn: the badges sit in padded boxes)
            if box:
                im = im.crop(box)
            w, h = im.size
            open(os.path.join(OUT, m + '.rgba'), 'wb').write(b'RGBA' + struct.pack('<HH', w, h) + im.tobytes())
            print(f'{m}: {w}x{h}')


if __name__ == '__main__':
    main()

"""The car select's maker badges from the lead's crops (badge_crops.json, ours: a box in a GT4 logo picture per maker,
made in the workbench's badge page): exports/gt4/badges/<maker>.rgba, as the page's Capture writes it.

Each picture GT4's piece/<dir>/<name>.img is dumped to PNG with GTPS2ModelTool, the box cut with sub-pixel placement
(clear outside the picture) and scaled to 160 x 99 (the carousel tile, 1.61 wide to 1 high, bicubic), laid on its
background colour when it has one. Run in the car scripts' environment (cars.env: GT4_EXTRACTED, NFS_EXPORTS_DIR,
GTPS2MODELTOOL, DOTNET_ROOT; Pillow on PYTHONPATH):

  python3 -m portsetup.modern.badges <badge_crops.json>
"""
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ASPECT = 1.61
OUT_W = 160
DIRS = ('tuner_logo2', 'tuner_logo', 'tuneshop_logo', 'manu_logo', 'car_logo', 'car_logo2')


def picture(d, name, work):
    """The GT4 picture piece/<d>/<name>.img as an RGBA image (GTPS2ModelTool's PNG)."""
    from PIL import Image
    if d not in DIRS or '/' in name or '..' in name:
        raise ValueError('not a logo picture: %s/%s' % (d, name))
    dst = os.path.join(work, name + '.img')
    shutil.copy(os.path.join(os.environ['GT4_EXTRACTED'], 'piece', d, name + '.img'), dst)
    dotnet = os.path.join(os.environ['DOTNET_ROOT'], 'dotnet')
    subprocess.run([dotnet, os.environ['GTPS2MODELTOOL'], 'dump', '-i', dst], capture_output=True)
    return Image.open(dst[:-4] + '.png').convert('RGBA')


def badge(src, c):
    """The badge image of crop c (x y w h in the picture's pixels, bg '#rrggbb' or '')."""
    from PIL import Image
    x, y, w, h = (float(c[k]) for k in ('x', 'y', 'w', 'h'))
    out_h = max(1, round(OUT_W / ASPECT))
    big = Image.new('RGBA', (3 * src.width, 3 * src.height), (0, 0, 0, 0))
    big.paste(src, (src.width, src.height))
    piece = big.transform((OUT_W, out_h), Image.Transform.EXTENT,
                          (x + src.width, y + src.height, x + w + src.width, y + h + src.height), Image.Resampling.BICUBIC)
    if c.get('bg'):
        back = Image.new('RGBA', piece.size, c['bg'])
        back.alpha_composite(piece)
        piece = back
    return piece


def main(argv):
    if len(argv) != 1:
        print(__doc__)
        return 2
    with open(argv[0]) as f:
        crops = json.load(f)
    out = os.path.join(os.environ['NFS_EXPORTS_DIR'], 'gt4', 'badges')
    os.makedirs(out, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=os.environ.get('DOTNET_TMP')) as work:
        for maker, c in sorted(crops.items()):
            piece = badge(picture(c['dir'], c['name'], work), c)
            path = os.path.join(out, maker + '.rgba')
            with open(path + '.tmp', 'wb') as f:
                f.write(b'RGBA' + struct.pack('<HH', piece.width, piece.height) + piece.tobytes())
            os.replace(path + '.tmp', path)
            print('%s: %s/%s' % (maker, c['dir'], c['name']))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))

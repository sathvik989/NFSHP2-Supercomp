#!/usr/bin/env python3
"""Step 4 (the lead, 2026-11-18: "number plates we need to use HP2's"): HP2-style number plates for the GT cars.

HP2 draws a car's plates as its own models (<base>_LICENSE_PLATE_FRONT / _REAR, CarRenderInfo) with the texture
<base>_LICENSE_PLATE: 64 x 32, the car's short name in two styles - European (the blue band with the HP2 mark: ELISE, XKR,
VNQUISH) and American (the "Need4Speed" script on top: VIPER, Z06, MUSTANG, HSV GTS). A GT car rides on a donor's model,
so its plates would read the donor's name; this writes each GT car its own plate: the style's template (ELISE's / VIPER's)
with the text box cleared and the car's short name set in a tall condensed bold (Nimbus Sans Narrow Bold, squeezed into the
box as HP2's letters are), at 2x (128 x 64). gt3_body.cpp draws the donor's plate models with it, moved onto the GT body.

    scripts/hp2_plates.py [--sheet out.png]

Reads export/textures/GLOBAL/GLOBALB/GLOBAL/{ELISE,VIPERGTS}_LICENSE_PLATE.png (the game's: not in git); writes
<the exports folder>/plates/<type>.plt ("PLT1", u16 width, u16 height, RGBA rows, alpha 0..255).
"""
import os
import struct
import sys

from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TEX = os.path.join(os.environ.get('NFS_TEXTURES') or os.path.join(ROOT, 'export/textures'), 'GLOBAL/GLOBALB/GLOBAL')
OUT = os.path.join(os.environ.get('NFS_EXPORTS_DIR') or os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), 'other_game_sources/exports'), 'plates')
FONT = os.environ.get('HP2_PLATE_FONT') or '/usr/share/fonts/opentype/urw-base35/NimbusSansNarrow-Bold.otf'  # (the setup: its own copy)

# car type: (plate text, style) - HP2's way: the model's short name, at most 7 letters, vowels dropped when long
# (VNQUISH, MRCLAGO, SPDSTR); 'us' for the American cars (HP2's Viper / Corvette / Mustang / Crown Vic plates), 'jp' for the Japanese
# cars (drawn here: the lead 2026-12-22, "lets add a jdm plate from scratch"), 'eu' else
PLATES = {
    67: ('GT3', 'eu'), 71: ('M3 GTR', 'eu'), 78: ('SLK 230', 'eu'), 79: ('ELISE', 'eu'), 82: ('SUPRA', 'jp'),
    86: ('S2000', 'jp'), 92: ('CLIO V6', 'eu'), 99: ('ESPRIT', 'eu'), 101: ('22B', 'jp'), 102: ('NSX', 'jp'),
    104: ('TUSCAN', 'eu'), 105: ('R-TUNE', 'jp'), 106: ('400R', 'jp'), 108: ('CTR2', 'eu'), 109: ('XJ220', 'eu'),
    110: ('GTS-R', 'us'), 113: ('190E EV', 'eu'), 114: ('S7', 'us'), 115: ('FORD GT', 'us'), 116: ('V16T', 'eu'),
    117: ('C12', 'us'), 118: ('VANTAGE', 'eu'), 119: ('SL 55', 'eu'), 120: ('ZR-1', 'us'),
    123: ('RX-7', 'jp'), 124: ('E 55', 'eu'), 125: ('RS 6', 'eu'), 126: ('CARLTON', 'eu'),
    127: ('SPDSTR', 'eu'), 128: ('M COUPE', 'eu'), 129: ('HOMMELL', 'eu'), 137: ('M3 GTR', 'eu'), 138: ('BATHRST', 'jp'), 140: ('EVO4', 'jp'),
}
# the style: its template, the text box (x0, y0, x1, y1 inclusive, in the 64 x 32 texture) and a background texel
STYLES = {
    'eu': ('ELISE_LICENSE_PLATE.png', (11, 5, 61, 28), (30, 10)),
    'us': ('VIPERGTS_LICENSE_PLATE.png', (3, 10, 61, 30), (5, 20)),
}
K = 2  # output scale


JP_FONT = os.environ.get('HP2_JP_FONT') or '/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc'  # (the setup: its own copy)
JP_SERIF = os.environ.get('HP2_JP_SERIF') or '/usr/share/fonts/opentype/noto/NotoSerifCJK-Regular.ttc'  # (the setup: its own copy)
# (the release's setup, 2026-12-23) Pillow's basic text layout everywhere: the Mac's Pillow has no raqm (Linux's does), and
# the Japanese plates came out differently with it; basic gives the same plate on every machine
BASIC = 0  # (ImageFont.Layout.BASIC)
JP_GREEN = (10, 62, 40, 254)  # (alpha 254 as the game's plates)


def jdm(text):
    """a Japanese private car's plate, drawn (the lead's example: 群馬 55, お, the number big below): white, a dark green rounded
    border, two bolt holes, the district and its class number on top, the hiragana at the left, the text in the number's
    place - HP2's letters (condensed, as tall as the box). Drawn at 8x, then the plate's size (64 x 32 x K)"""
    W, H, S = 64 * K, 32 * K, 8  # (S: the drawing's units per texel of a 128 x 64 plate)
    w, h = 128 * S, 64 * S
    # (the lead: "match the white of the plate to the white of the game's plates") the ground: the game's plates' own white texel
    # (156, 156, 156, 254: the game's lighting brightens it), as the eu / us plates keep theirs
    name, _box, bg_at = STYLES['eu']
    ground = Image.open(os.path.join(TEX, name)).convert('RGBA').getpixel(bg_at)
    im = Image.new('RGBA', (w, h), ground)
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((1.2 * S, 1.2 * S, w - 1.2 * S - 1, h - 1.2 * S - 1), radius=3 * S, outline=JP_GREEN, width=int(2 * S))
    for x in (w * 0.185, w * 0.815):
        d.ellipse((x - 1.6 * S, 8 * S - 1.6 * S, x + 1.6 * S, 8 * S + 1.6 * S), outline=(110, 110, 110, 254), width=int(0.5 * S))
    f = ImageFont.truetype(JP_FONT, int(16 * S), index=0, layout_engine=BASIC)
    x = 27 * S
    for ch, gap in (('群', 0.6), ('馬', 1.6), ('5', 0.2), ('5', 0)):
        d.text((x, 0.5 * S), ch, font=f, fill=JP_GREEN)
        x += f.getlength(ch) + gap * S
    d.text((5 * S, 30 * S), 'お', font=ImageFont.truetype(JP_SERIF, int(16 * S), index=0, layout_engine=BASIC), fill=JP_GREEN)
    big = ImageFont.truetype(FONT, int(40 * S), layout_engine=BASIC)
    t = Image.new('L', (int(big.getlength(text)) + 40 * S, 60 * S), 0)
    ImageDraw.Draw(t).text((20 * S, 0), text, font=big, fill=255)
    t = t.crop(t.getbbox())
    bx0, bx1, by0, by1 = 24 * S, w - 5 * S, 25 * S, h - 6 * S
    bw, bh = bx1 - bx0, by1 - by0
    tw = min(bw, int(bh * 0.55 * max(1, len(text.replace(' ', '')))))
    t = t.resize((tw, bh), Image.LANCZOS)
    im.paste(Image.new('RGBA', t.size, JP_GREEN), (bx0 + (bw - tw) // 2, by0), t)
    return im.resize((W, H), Image.LANCZOS)


def plate(text, style):
    if style == 'jp':
        return jdm(text)
    name, (x0, y0, x1, y1), bg_at = STYLES[style]
    src = Image.open(os.path.join(TEX, name)).convert('RGBA')
    bg = src.getpixel(bg_at)
    im = src.resize((64 * K, 32 * K), Image.BILINEAR)
    d = ImageDraw.Draw(im)
    d.rectangle((x0 * K, y0 * K, (x1 + 1) * K - 1, (y1 + 1) * K - 1), fill=bg)
    # the text at 8x the output, cropped to its ink, squeezed into the box (HP2's letters: as tall as the box, condensed);
    # the box's inner margin 1 texel, the text no wider than it and no wider than 0.62 x its height per letter (short names
    # keep HP2's letter shapes instead of stretching across the plate)
    big = 8 * K
    font = ImageFont.truetype(FONT, 22 * big, layout_engine=BASIC)
    w = int(font.getlength(text)) + 4 * big
    t = Image.new('L', (w, 30 * big), 0)
    ImageDraw.Draw(t).text((2 * big, 0), text, font=font, fill=255)
    t = t.crop(t.getbbox())
    bw, bh = (x1 - x0 - 1) * K, (y1 - y0 - 1) * K
    letters = max(1, len(text.replace(' ', '')) + 0.5 * text.count(' '))
    tw = min(bw, int(bh * 0.30 * letters + 0.5))
    t = t.resize((tw, bh), Image.LANCZOS)
    ink = Image.new('RGBA', t.size, (12, 12, 12, 255))
    im.paste(ink, ((x0 + 1) * K + (bw - tw) // 2, (y0 + 1) * K), t)
    return im


def main():
    os.makedirs(OUT, exist_ok=True)
    made = []
    for typ, (text, style) in sorted(PLATES.items()):
        im = plate(text, style)
        with open(os.path.join(OUT, f'{typ}.plt'), 'wb') as f:
            f.write(b'PLT1' + struct.pack('<HH', *im.size) + im.tobytes())
        made.append((typ, text, im))
    print(f'{len(made)} plates in {OUT}')
    if '--sheet' in sys.argv:
        out = sys.argv[sys.argv.index('--sheet') + 1]
        S = 3
        sheet = Image.new('RGB', (6 * (64 * K * S // 2 + 6), ((len(made) + 5) // 6) * (32 * K * S // 2 + 18)), (40, 40, 40))
        dr = ImageDraw.Draw(sheet)
        for i, (typ, text, im) in enumerate(made):
            x, y = (i % 6) * (64 * K * S // 2 + 6), (i // 6) * (32 * K * S // 2 + 18)
            sheet.paste(im.convert('RGB').resize((64 * K * S // 2, 32 * K * S // 2), Image.NEAREST), (x, y + 14))
            dr.text((x, y), f'{typ} {text}', fill=(255, 255, 0))
        sheet.save(out)


if __name__ == '__main__':
    main()

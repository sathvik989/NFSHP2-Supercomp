#!/usr/bin/env python3
"""A title's tile picture (H147): plain letters of our own, so the three titles are told apart on the home screen.
   icon.py <TAG ('' | DAY | NIGHT)> <out icon0.png>"""
import sys
from PIL import Image, ImageDraw, ImageFont

tag, out = sys.argv[1], sys.argv[2]
ground = {'DAY': (40, 110, 190), 'NIGHT': (14, 14, 40)}.get(tag, (30, 30, 30))
ink = {'DAY': (255, 220, 60), 'NIGHT': (150, 170, 255)}.get(tag, (240, 240, 240))
im = Image.new('RGB', (512, 512), ground)
d = ImageDraw.Draw(im)
def font(size):
    for f in ('/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf', '/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf',
              '/usr/share/fonts/TTF/DejaVuSans-Bold.ttf'):
        try:
            return ImageFont.truetype(f, size)
        except OSError:
            pass
    return ImageFont.load_default()
def centred(text, y, size, colour):
    f = font(size)
    box = d.textbbox((0, 0), text, font=f)
    d.text(((512 - (box[2] - box[0])) / 2 - box[0], y), text, font=f, fill=colour)
centred('NFSHP2', 130 if tag else 200, 96, (240, 240, 240))
if tag:
    centred(tag, 270, 120, ink)
    centred('stress drive', 420, 36, (200, 200, 200))
im.save(out)

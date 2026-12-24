#!/usr/bin/env python3
"""A PNG into the raw picture native/hud_label.cpp draws over the front end (2026-11-10: the Zonda's Gran Turismo 3 name logo
as its car logo in the car select). Game data: the output stays in exports/, never in git.

usage: png_to_rgba.py <in.png> <out.rgba>

Format: "RGBA" u16 width, u16 height (little endian), then width x height x RGBA8 (alpha 0..255).
"""
import struct
import sys

from PIL import Image


def main():
    im = Image.open(sys.argv[1]).convert('RGBA')
    w, h = im.size
    open(sys.argv[2], 'wb').write(b'RGBA' + struct.pack('<HH', w, h) + im.tobytes())
    print(f'{sys.argv[2]}: {w}x{h}')


if __name__ == '__main__':
    main()

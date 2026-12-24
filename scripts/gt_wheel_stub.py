#!/usr/bin/env python3
"""A stand-in wheel (.gt3m, version 1): a plain tyre-sized cylinder where a car's right-hand wheel is, for a car whose model
has no wheels (Gran Turismo 4's car models: 2026-11-11, the W12 Nardo). gt3_body.cpp only reads its box (the wheel's middle
and radius) to place NFS's tyre with the GT4 rim; it is drawn only if no GT4 rim is found. Game data: exports/, never git.

usage: gt_wheel_stub.py <out.gt3m> <x> <y> <z> <radius> <width>
  GT3 axes: x right, y up, z back (the nose at -z), metres, the ground at y 0: the right-hand wheel, x > 0.
"""
import io
import math
import struct
import sys


def main():
    out = sys.argv[1]
    x, y, z, r, w = map(float, sys.argv[2:7])
    n = 24
    verts, idx = [], []
    for k in range(n):
        a = 2 * math.pi * k / n
        cy, cz = math.cos(a), math.sin(a)
        for side in (-0.5, 0.5):
            verts.append((x + side * w, y + r * cy, z + r * cz, 0.0, cy, cz))
    for k in range(n):
        a, b = 2 * k, 2 * ((k + 1) % n)
        idx += [a, b, a + 1, a + 1, b, b + 1]
    body = io.BytesIO()
    body.write(struct.pack('<iB3xII', -1, 0, len(verts), len(idx)))
    for vx, vy, vz, nx, ny, nz in verts:
        body.write(struct.pack('<8f4B', vx, vy, vz, nx, ny, nz, 0.0, 0.0, 40, 40, 40, 255))
    body.write(struct.pack('<%dH' % len(idx), *idx))
    open(out, 'wb').write(b'GT3M' + struct.pack('<III', 1, 0, 1) + body.getvalue())
    print(f'{out}: wheel at ({x}, {y}, {z}), radius {r}, width {w}')


if __name__ == '__main__':
    main()

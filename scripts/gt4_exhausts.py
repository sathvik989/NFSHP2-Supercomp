#!/usr/bin/env python3
"""(the lead, 2026-12-20: "some cars do not have the exhaust position placement in HP2") Gran Turismo 4's own exhaust ends for each GT4 car body, for
native/backfire.cpp: the car file's (car/lod/<code>, "CAR4") info block (+0x10) keeps at +0x38 their count and offset; 0x18 bytes each, position and
direction, in the lod model's frame (as the lamps: gt4_lamps.py; GT4-revisited docs/formats/model.md "The exhaust's flame").

    gt4_exhausts.py [code ...]     (default: every GT4 body) -> exports/<code>/exhaust.txt: "x y z dx dy dz" a pipe, at the body file's size
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gt4_import as g4  # noqa: E402
from gt4_lamps import scale_of  # noqa: E402


def ends(code):
    d = open(os.path.join(g4.CARX, 'car/lod', code), 'rb').read()
    if d[:4] != b'CAR4':
        raise ValueError('not a CAR4 file')
    info = struct.unpack_from('<I', d, 0x10)[0]
    n, at = struct.unpack_from('<2I', d, info + 0x38)
    return [struct.unpack_from('<6f', d, at + 0x18 * i) for i in range(min(n, 16))]


def main():
    for code in sys.argv[1:] or sorted(c for c in os.listdir(g4.EXPORTS) if os.path.exists(os.path.join(g4.EXPORTS, c, f'{c}_body3.gt3m'))):
        try:
            rows = ends(code)
            k = scale_of(code) if os.path.exists(os.path.join(g4.EXPORTS, code, 'import.txt')) else 1.0  # (the W12: exported at GT4's own size)
        except Exception as e:  # noqa: BLE001
            print(f'{code}: {e}')
            continue
        with open(os.path.join(g4.EXPORTS, code, 'exhaust.txt'), 'w') as f:
            for r in rows:
                f.write(' '.join(f'{v:.5f}' for v in [c * k for c in r[:3]] + list(r[3:])) + '\n')
        print(code, len(rows), ' '.join('(' + ' '.join(f'{v:.2f}' for v in r) + ')' for r in rows))


if __name__ == '__main__':
    main()

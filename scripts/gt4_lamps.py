#!/usr/bin/env python3
"""(the lead 2026-11-18: NFS's light sources at the GT cars' own lamps) Gran Turismo 4's own lamp table for each GT4 car, as
GT4 keeps it in the car's lod file (car/lod/<code>, "CAR4"): a section at 0x40 (u32 version, u32 3, four offsets, then five
lists of (count, offset): offsets from the file's start), each lamp list of 0x70-byte records - the lamp's 3 x 4 matrix
(its third row: the direction it shines), its position (+0x30), at +0x40 two floats, the flare's position (+0x48), its sizes
(+0x58, +0x5C) and two flags (+0x60). Lists (as GT3's GTCI: PDTools CarModel1 CarInfo FrontLights / NightBrakeLights /
NightBrakeLightFlares): 0 the headlights (the Cizeta's four pop-up lamps raised, the E 55's six with its fog lamps), 1 the tail
lamps (lit with the lights), 2 the brake lamps (the ZR-1's third brake light on the hatch among them); 3 and 4 other records.
Positions as GT4's lod model has them (+y up, the nose at -z, metres); the body exports are scaled to the car's real length
(gt4_import.py), so each lamp is written at that scale too.

    gt4_lamps.py [code ...]      (default: every GT4 export with a pass-list body) -> exports/<code>/lamps.json (the viewer)
                                 and lamps.txt (the game: one "<head|tail|brake> x y z" lamp position a line)
"""
import json
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gt4_import as g4  # noqa: E402

LISTS = ['head', 'tail', 'brake']


def lamps(code):
    d = open(os.path.join(g4.CARX, 'car/lod', code), 'rb').read()
    if d[:4] != b'CAR4':
        raise ValueError(f'{code}: not a CAR4 file')
    h = struct.unpack_from('<16I', d, 0x40)
    out = {}
    for li, name in enumerate(LISTS):
        n, off = h[6 + 2 * li], h[7 + 2 * li]
        rows = []
        for r in range(n if n < 64 else 0):
            a = off + r * 0x70
            m = struct.unpack_from('<12f', d, a)
            p = struct.unpack_from('<3f', d, a + 0x30)
            q = struct.unpack_from('<8f', d, a + 0x40)
            fl = struct.unpack_from('<2I', d, a + 0x60)
            rows.append({'pos': list(p), 'dir': list(m[8:11]), 'flare': list(q[2:5]), 'size': [q[6], q[7]], 'flags': list(fl)})
        out[name] = rows
    return out


def scale_of(code):
    """the body export's scale (gt4_import.py: CHASSIS length / the lod model's length)"""
    imp = open(os.path.join(g4.EXPORTS, code, 'import.txt')).read()
    length = int(re.search(r'CHASSIS (\d+) x', imp).group(1))
    obj = os.path.join(g4.EXPORTS, 'gt4', code, f'lod_{code}_dump', 'model0.lod0.obj')
    zs = [float(l.split()[3]) for l in open(obj, errors='ignore') if l.startswith('v ')]
    return length / 1000 / (max(zs) - min(zs))


def main():
    codes = sys.argv[1:] or sorted(c for c in os.listdir(g4.EXPORTS)
                                   if os.path.exists(os.path.join(g4.EXPORTS, c, f'{c}_body3.gt3m')))
    for code in codes:
        try:
            raw, k = lamps(code), scale_of(code)
        except Exception as e:  # noqa: BLE001
            print(f'{code}: {e}')
            continue
        data = {'code': code, 'scale': k, 'raw': raw,
                'lamps': {n: [dict(r, pos=[c * k for c in r['pos']], flare=[c * k for c in r['flare']]) for r in rows] for n, rows in raw.items()}}
        json.dump(data, open(os.path.join(g4.EXPORTS, code, 'lamps.json'), 'w'), indent=1)
        # the game's (gt3_body.cpp read_body): "<head|tail|brake> x y z", each lamp's flare point at the export's size
        with open(os.path.join(g4.EXPORTS, code, 'lamps.txt'), 'w') as f:
            for n in LISTS:
                for r in data['lamps'][n]:
                    # (the lead's R1 23:21, the Audi: GT4's flare point is up to 13 cm ahead of the glass, along the beam - NFS's
                    # flares sit at the lamp itself: its position)
                    f.write(f'{n} {r["pos"][0]:.5f} {r["pos"][1]:.5f} {r["pos"][2]:.5f}\n')
        print(f'{code}: scale {k:.4f}; ' + ', '.join(f'{len(raw[n])} {n}' for n in LISTS))


if __name__ == '__main__':
    main()

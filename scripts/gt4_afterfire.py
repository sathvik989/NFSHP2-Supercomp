#!/usr/bin/env python3
"""Gran Turismo 4's afterfire for Hot Pursuit 2 (the lead, 2026-12-20: "just implement the GT4 system"): the flame and its glow on the road
(race/after_fire.mdl) and the two sounds (backfire, backfire2: gt4_se.py) in one file for native/backfire.cpp.

  gt4_afterfire.py     -> exports/backfire/afterfire.bin      (game data: never in git)

The model set (GT4-revisited docs/formats/model.md "The exhaust's flame"): 12 shapes, 0..5 the flame's frames, 6..11 the glow's, each of packets with two
key shapes (VU addresses 0x00 / 0x20) blended over a frame; +z along the pipe, metres. The triangles and the pictures come from GTPS2ModelTool's dump of shape
0 and 6 (the same strips in every frame). File, little endian: "GT4FIRE1"; two times (flame, glow): u32 vertices, triangles, picture width, height; u16
triangles[][3]; 12 x vertices x (f x y z u v); rgba; then two sounds: u32 rate, samples; s16[]."""
import math
import os
import struct
import sys
import tempfile
import wave

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from PIL import Image  # noqa: E402

import gt4_import as g4  # noqa: E402
import gt4_se  # noqa: E402


def packets(d, shape):
    """a shape's packets: {VU address: [(floats)]}"""
    n = struct.unpack_from('<H', d, shape + 10)[0]
    for p in range(n):
        at, quads = struct.unpack_from('<IH', d, shape + 16 + 8 * p)
        at += shape
        end, out = at + quads * 16, {}
        while at < end:
            imm, num, cmd = struct.unpack_from('<HBB', d, at)
            at += 4
            if cmd & 0x60 == 0x60:
                width, size = (cmd >> 2 & 3) + 1, (4, 2, 1)[cmd & 3]
                if size == 4 and imm in (0xC000, 0xC020, 0xC040, 0xC060):
                    out[imm] = [struct.unpack_from(f'<{width}f', d, at + i * width * 4) for i in range(num)]
                at += (num * width * size + 3) & ~3
            elif cmd in (0x30, 0x31):
                at += 16
        yield out


# (the lead 2026-12-25: "please tell me they are statically done, not compiled at runtime") the sounds the game plays, made here once (at
# install) and written after the two raw ones: "MIX1", then the two played (GT4's, deeper with its top rolled off; its 30 % mix, deeper) and
# the two burbles (from the undeepened pair), each u32 rate, samples, f32[]. native/backfire.cpp reads them as they are (its mixes / burbles /
# deepen are the same steps, for a file without them)
def finished(raw):
    (ra, a), (rb, b) = raw
    step = rb / ra
    played = []
    for share in (0.0, 0.3):  # (the 45 % mix out 2026-12-25)
        o = list(a)
        if share > 0:
            o += [0.0] * max(0, int(len(b) / step) - len(o))
            for i in range(len(o)):
                at = i * step
                j = int(at)
                if j + 1 >= len(b):
                    break
                o[i] += share * math.exp(-i / ra / 0.18) * (b[j] + (b[j + 1] - b[j]) * (at - j))
        played.append(o)
    burbles = []  # short soft pops: eased in over 4 ms, the top rolled off at 1.4 kHz, gone in some 0.3 s, back to 0.95 of full
    for o in played:
        keep = math.exp(-2 * math.pi * 1400.0 / ra)
        low = low2 = 0.0
        pcm = []
        for i, v in enumerate(o):
            t = i / ra
            if t >= 0.45:
                break
            low = v + (low - v) * keep
            low2 = low + (low2 - low) * keep
            pcm.append(low2 * min(1.0, t / 0.004) * math.exp(-t / 0.09) * min(1.0, (0.45 - t) / 0.05))
        peak = max(abs(v) for v in pcm) or 1.0
        burbles.append([v * 0.95 / peak for v in pcm])
    deep = []  # 15 % lower; GT4's own (the first) with two poles at 2.5 kHz too; each back to its own peak
    for k, o in enumerate(played):
        peak = max(abs(v) for v in o)
        n = int(len(o) / 0.85)
        x = []
        for i in range(n):
            at = i * 0.85
            j = min(len(o) - 2, int(at))
            x.append(o[j] + (o[j + 1] - o[j]) * (at - j))
        if k == 0:
            keep = math.exp(-2 * math.pi * 2500.0 / ra)
            p1 = p2 = 0.0
            for i, v in enumerate(x):
                p1 = v + (p1 - v) * keep
                p2 = p1 + (p2 - p1) * keep
                x[i] = p2
        now = max(abs(v) for v in x) or 1.0
        deep.append([v * peak / now for v in x])
    blob = [b'MIX1']
    for pcm in deep + burbles:
        blob.append(struct.pack('<2I', ra, len(pcm)) + struct.pack('<%df' % len(pcm), *pcm))  # (f32 as the game holds them: the mix peaks over 1)
    return b''.join(blob)


def main():
    root = g4.GT4X
    src = os.path.join(root, 'race/after_fire.mdl')
    d = open(src, 'rb').read()
    shapes = struct.unpack_from('<12I', d, 0x150)
    out = [b'GT4FIRE1']
    with tempfile.TemporaryDirectory() as t:
        dump = g4.dump(src, os.path.join(t, 'fire'), callbacks=True)
        for model in (0, 1):
            faces, seen = [], 0
            for line in open(os.path.join(dump, f'model{model}.obj')):
                if line.startswith('# Shape'):
                    seen += 1
                elif seen == 1 and line.startswith('f '):
                    faces.append([int(x.split('/')[0]) - 1 for x in line.split()[1:4]])
            keys = []
            for k in range(6):
                ps = list(packets(d, shapes[6 * model + k]))
                for key, uv in ((0xC000, 0xC040), (0xC020, 0xC060)):
                    keys.append([p + q[:2] for pk in ps for p, q in zip(pk[key], pk[uv])])
            n = len(keys[0])
            assert all(len(k) == n for k in keys) and max(map(max, faces)) < n
            im = Image.open(os.path.join(dump, 'Textures', f'0.{model}.png')).convert('RGBA')
            # (the coordinates go over the GS texture, a power of two; the picture may be less: the flame's 96 rows of 128)
            whole = [1 << (s - 1).bit_length() for s in im.size]
            keys = [[(*v[:3], v[3] * whole[0] / im.size[0], v[4] * whole[1] / im.size[1]) for v in k] for k in keys]
            print(('flame', 'glow')[model], n, 'points', len(faces), 'triangles, picture', im.size,
                  'u', [round(f(v[3] for k in keys for v in k), 3) for f in (min, max)], 'v', [round(f(v[4] for k in keys for v in k), 3) for f in (min, max)],
                  'length by frame', [round(max(v[2] for v in k), 2) for k in keys], 'half width', [round(max(abs(v[0]) for v in k), 2) for k in keys])
            out.append(struct.pack('<4I', n, len(faces), *im.size))
            out += [struct.pack('<3H', *f) for f in faces]
            out += [struct.pack('<5f', *v) for k in keys for v in k]
            out.append(im.tobytes())
        sys.argv = ['gt4_se.py', 'all', t]
        gt4_se.main()
        raw = []
        for name in ('backfire', 'backfire2'):
            with wave.open(os.path.join(t, f'gt4race2_{name}.wav')) as f:
                assert f.getnchannels() == 1 and f.getsampwidth() == 2
                frames = f.readframes(f.getnframes())
                out.append(struct.pack('<2I', f.getframerate(), f.getnframes()) + frames)
                raw.append((f.getframerate(), [v / 32768.0 for v in struct.unpack('<%dh' % f.getnframes(), frames)]))
        out.append(finished(raw))
    to = os.path.join(g4.EXPORTS, 'backfire', 'afterfire.bin')
    os.makedirs(os.path.dirname(to), exist_ok=True)
    data = b''.join(out)
    open(to, 'wb').write(data)
    print(to, len(data), 'bytes')


if __name__ == '__main__':
    main()

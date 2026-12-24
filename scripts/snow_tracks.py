#!/usr/bin/env python3
"""Alpine's snow tracks (the lead, 2026-12-16: "snow versions of ... parklands area ... and alpine ... the same fog level will be set for all tracks").

  snow_tracks.py   -> track_editor/stitched/TRACKB81..83.LZC, TEX81..83TRACK.BIN (game data: not in git)

Alpine has no overcast copy as Parklands has (14 - 16, what the snow of 77 - 80 stands on). Made here from its sunny files (41 - 43): the fog of
Parklands' overcast (FOG<MAIN>: colour, start, intensity 0.65; the tunnels' and the mine's regions as they are), no sun (its layers of route 14's: none;
its place stays) and the overcast sky in the sky's four textures (the same sizes; Alpine's names and hashes stay)."""
import os
import re
import struct
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(1, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'bake'))
import material_map as mm  # noqa: E402
import nfs_models as nm  # noqa: E402
import nfs_textures as nt  # noqa: E402
import stitch_track as st  # noqa: E402
import track_maps as tm  # noqa: E402

OUT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'track_editor', 'stitched')
SNOW = {81: 41, 82: 42, 83: 43}
SKY = {'SKYBLUE': 'SKYDOME_OVERCAST', 'SKYBLUECAP': 'SKYDOMECAP_OVERCAST', 'SKYDOMEREFLECT': 'SKYDOMEREFLECT_OVERCAST',
       'SKYDOMEREFLECTCAP': 'SKYDOMEREFLECTCAP_OVERC'}


def walk(d, a=0, b=None):
    b = len(d) if b is None else b
    while a + 8 <= b:
        cid, size = struct.unpack_from('<II', d, a)
        yield cid, a + 8, size
        if cid & 0x80000000:
            yield from walk(d, a + 8, min(b, a + 8 + size))
        a += 8 + size


def fog_main(d):  # -> where the WeatherRegion FOG<MAIN> lies (0x80 bytes, debuginfo/types.h)
    for cid, o, size in walk(d):
        if cid == 0x34250:
            k = d.find(b'FOG<MAIN>', o, o + size)
            if k >= 0:
                return k - 0x10
    raise SystemExit('no FOG<MAIN>')


def sun(d):
    return next(o for cid, o, _ in walk(d) if cid == 0x34202) + 12  # (after the 0x11 filling: SunChunkInfoE)


def places(d):  # texture name -> (Texture, where its pack's pixels begin)
    out = {}
    for _depth, off, cid, size in nt.walk(d):
        if cid != 0xB0300001:
            continue
        _h, table, data = [(o, c, s) for depth, o, c, s in nt.walk(d, off + 8, off + 8 + size, 1) if depth == 1][:3]
        start = (data[0] + 8 + 127) & ~127
        for at in range(table[0] + 8, table[0] + 8 + table[2] // 0xA4 * 0xA4, 0xA4):
            t = nt.Texture(d, at, d[start:data[0] + 8 + data[2]])
            out[t.name] = (t, start)
    return out


def cool(d, base):
    """The sun EA painted into the points' colours: the lit ground's mean is 188 180 151 (Alpine's three) against 160 153 145 under Parklands' clouds. Each
    point is brought down by how lit it is (x 0.85 0.85 0.96 at the lit mean, nothing under 70). Not in the tunnels and the mine: their lamps' light"""
    names = {h: t.name for h, t in mm.load_textures(base).items()}
    done = 0
    for solid in nm.solids(bytes(d)):
        if nm.STRIP_TABLE not in solid or nm.TEX_TABLE not in solid:
            continue
        h = nm.aligned(solid[nm.SOLID_HDR][0])
        count = struct.unpack_from('<h', d, h + 0x34)[0]
        off, size = solid[nm.TEX_TABLE]
        hashes = [struct.unpack_from('<I', d, off + 8 + 8 * i)[0] for i in range(size // 8)]
        table, data = nm.aligned(solid[nm.STRIP_TABLE][0]), nm.aligned(solid[nm.STRIP_DATA][0])
        for i in range(count):
            tex = struct.unpack_from('<b', d, table + i * 64)[0]
            if re.search('TUNNEL|MINE|LANTERN|LIGHT|^SKY', names.get(hashes[tex], '') if 0 <= tex < len(hashes) else 'MINE'):
                continue
            ptr, qw = struct.unpack_from('<IH', d, table + i * 64 + 8)
            pos = data + ptr
            blocks = {addr: (n, raw) for _vn, _vl, n, addr, raw in nm.vif_unpacks(d, pos, pos + qw * 16)}
            if 52 not in blocks or len(blocks[52][1]) < 16:
                continue
            raw = bytes(blocks[52][1])
            at = bytes(d[pos:pos + qw * 16]).find(raw)
            if at < 0 or bytes(d[pos:pos + qw * 16]).find(raw, at + 1) >= 0:
                continue
            c = np.frombuffer(raw[:len(raw) // 2 * 2], '<u2')
            v = np.stack([c & 31, c >> 5 & 31, c >> 10 & 31], 1) * 8.0
            t = np.clip((v.mean(1) - 70) / 100, 0, 1)[:, None]
            v = np.clip(np.round(v * (1 - t * (1 - np.array([0.85, 0.85, 0.96]))) / 8), 0, 31).astype(np.uint16)
            new = (c & 0x8000) | v[:, 0] | v[:, 1] << 5 | v[:, 2] << 10
            d[pos + at:pos + at + len(c) * 2] = new.astype('<u2').tobytes()
            done += len(c)
    return done


def main():
    grey = tm.unpacked(14)
    textures = open(os.path.join(tm.DISC, 'TRACKS', 'TEX14TRACK.BIN'), 'rb').read()
    sky = places(textures)
    g = fog_main(grey)
    for number, base in SNOW.items():
        d = bytearray(tm.unpacked(base))
        f = fog_main(d)
        d[f + 0x54:f + 0x5C] = grey[g + 0x54:g + 0x5C]  # FogColour, FogStart
        d[f + 0x70:f + 0x74] = grey[g + 0x70:g + 0x74]  # Intensity
        cooled = cool(d, base)
        s, e = sun(d), sun(grey)
        d[s + 0x1C:s + 0xF4] = grey[e + 0x1C:e + 0xF4]  # the six SunLayers
        packed = st.lz_compress(bytes(d))
        head = bytearray(open(os.path.join(tm.DISC, 'TRACKS', f'TRACKB{base}.LZC'), 'rb').read(16))
        struct.pack_into('<II', head, 8, len(d), len(packed) + 16)
        packed = bytes(head) + packed
        assert tm.nfs_formats.lzc_decompress(packed) == bytes(d)
        open(os.path.join(OUT, f'TRACKB{number}.LZC'), 'wb').write(packed)
        t = bytearray(open(os.path.join(tm.DISC, 'TRACKS', f'TEX{base}TRACK.BIN'), 'rb').read())
        own = places(bytes(t))
        for name, other in SKY.items():
            (a, at), (b, bt) = own[name], sky[other]
            assert (a.w, a.h, a.psm, a.swizzled, a.tbw, a.img_size, a.pal_size) == (b.w, b.h, b.psm, b.swizzled, b.tbw, b.img_size, b.pal_size), name
            t[at + a.img_at:at + a.img_at + a.img_size] = textures[bt + b.img_at:bt + b.img_at + b.img_size]
            t[at + a.pal_at:at + a.pal_at + a.pal_size] = textures[bt + b.pal_at:bt + b.pal_at + b.pal_size]
        open(os.path.join(OUT, f'TEX{number}TRACK.BIN'), 'wb').write(t)
        print(f'{number} from {base}: {len(d)} -> {len(packed)} bytes, its sky and fog route 14\'s, {cooled} painted points cooled')


if __name__ == '__main__':
    main()

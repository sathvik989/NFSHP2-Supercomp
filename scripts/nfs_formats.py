#!/usr/bin/env python3
"""NFSHP2 data formats: COMP/.LZC decompression and bChunk listing.

COMP (.LZC), from LZDecompress in decomp/game/LZCompress.c:
    char[4] "COMP"; u16 ?; u16 method (1 = stored); u32 unpacked size; u32 packed size incl. header
    then 16-bit little-endian flag words, LSB first: 0 = literal byte,
    1 = back-reference b0 b1: distance = (b0 & 0xF0) << 4 | b1, length = (b0 & 0x0F) + 3.

bChunk (.BUN and most .BIN), from bChunk in debuginfo/types.h:
    u32 id; i32 size; payload. id & 0x80000000 = container of child chunks.
    Chunk type names come from the game's Loader* functions.

  nfs_formats.py lzc   in.LZC out.BUN
  nfs_formats.py tree  file.BUN [--depth N]
  nfs_formats.py stats DIR            (chunk-type histogram over a directory, unpacking .LZC)
"""
import argparse
import collections
import os
import struct
import sys

# id -> name of the Loader that handles it (see Loader* functions in decomp/)
CHUNK_NAMES = {
    0x00010203: 'Flailer', 0x00010213: 'Flailer', 0x80010200: 'Flailer', 0x80010201: 'Flailer',
    0x00015010: 'FontInfo', 0x00030200: 'FontInfo',
    # SolidList -> Solid children, fields per LoaderSolidList / eSolid
    0x80034000: 'SolidList', 0x00034001: 'SolidList.Header', 0x80034002: 'Solid',
    0x00034003: 'Solid.eSolid', 0x00034004: 'Solid.StripEntryTable', 0x00034005: 'Solid.StripEntryData',
    0x00034006: 'Solid.TextureTable', 0x00034007: 'Solid.AnimationTree', 0x00034011: 'Solid.LabelledFrames',
    0x00034012: 'Solid.RigidAnimation', 0x0003401D: 'Solid.LightMaterialTable',
    0x80034008: 'Animations', 0x00034013: 'PositionMarkers',
    0x80034015: 'LightList', 0x00034016: 'LightList', 0x00034017: 'LightList', 0x00034018: 'LightList',
    0x80034019: 'LightList', 0x0003401A: 'LightList', 0x0003401B: 'LightList', 0x0003401C: 'LightList',
    0x0003401E: 'LightList',
    0x80034020: 'CollisionVolumes', 0x00034026: 'Smokeables', 0x00034027: 'Smokeables',
    0x00034030: 'BodyDamage',
    0x80034100: 'Scenery', 0x00034101: 'Scenery', 0x00034102: 'Scenery', 0x00034103: 'Scenery',
    0x00034104: 'Scenery', 0x00034106: 'Scenery',
    0x00034121: 'TrackRoutes', 0x00034122: 'TrackRoutes',
    0x00034130: 'TopologyTree', 0x00034131: 'TopologyTree', 0x00034132: 'TopologyTree',
    0x00034133: 'TopologyTree',
    0x00034146: 'TrackGeometry', 0x80034147: 'TrackPath', 0x00034200: 'TrackGeometry',
    0x00034201: 'TrackGeometry', 0x00034202: 'Sun', 0x00034250: 'WeatherMan',
    0x00034300: 'CharacterInfo', 0x00034301: 'CharacterInfo',
    0x80034405: 'Camera', 0x80034410: 'Camera', 0x80034415: 'Camera', 0x80034420: 'Camera',
    0x80034425: 'Camera', 0x00034440: 'Camera', 0x00034450: 'Camera', 0x00034460: 'Camera',
    0x00034470: 'Camera', 0x00034480: 'Camera', 0x00034490: 'Camera', 0x00034492: 'Camera',
    0x80034500: 'Cops', 0x00034510: 'Cops', 0x00034520: 'Cops', 0x00034530: 'Cops',
    0x00034600: 'CarInfo', 0x00034601: 'CarInfo', 0x80034800: 'HeliSheet',
    0x80034A00: 'EventTree', 0x00034A01: 'EventTree', 0x00034A03: 'EventTree', 0x00034A05: 'EventTree',
    0x00034A06: 'EventTree', 0x00034B00: 'DifficultyInfo',
    0x80035000: 'AcidFX', 0x80035010: 'AcidFX', 0x00035020: 'AcidFX', 0x00035021: 'AcidFX',
    0x80036000: 'EventManager', 0x00036001: 'EventManager', 0x00036002: 'EventManager',
    0x00036003: 'EventManager', 0x00037010: 'NisInfo',
    0x80038000: 'SoundScape', 0x00038010: 'SoundScape', 0x00038020: 'SoundScape', 0x00038030: 'SoundScape',
    0x00039000: 'Language', 0x00039100: 'DemoModeReplay', 0x00039101: 'DemoModeReplay',
    0x00039102: 'DemoModeReplay',
    0xB0300001: 'TexturePack', 0xB0300100: 'TexturePack',  # children 0x3030000x: header/TextureInfo/pixels
}


def lzc_decompress(src):
    """Port of LZDecompress (decomp/game/LZCompress.c)."""
    if src[:4] != b'COMP':
        raise ValueError('not a COMP stream')
    method, unpacked, packed = struct.unpack_from('<HII', src, 6)
    if method == 1:
        return bytes(src[16:packed])
    out = bytearray()
    end, near_end = packed, packed - 0x20
    i, flags = 16, 1
    while i != end:
        if flags == 1:
            flags = src[i] | src[i + 1] << 8 | 0x10000
            i += 2
        for _ in range(1 if i > near_end else 16):
            if flags & 1:
                b0, b1 = src[i], src[i + 1]
                i += 2
                pos = len(out) - ((b0 & 0xF0) << 4 | b1)
                for k in range((b0 & 0x0F) + 3):  # byte-wise: copies may overlap
                    out.append(out[pos + k])
            else:
                out.append(src[i])
                i += 1
            flags >>= 1
    if len(out) != unpacked:
        print(f'warning: unpacked {len(out)} bytes, header says {unpacked}', file=sys.stderr)
    return bytes(out)


def load(path):
    data = open(path, 'rb').read()
    return lzc_decompress(data) if data[:4] == b'COMP' else data


def walk(data, start=0, end=None, depth=0):
    """Yield (depth, offset, id, size) for each chunk; stops quietly on data that isn't chunks."""
    end = len(data) if end is None else end
    off = start
    while off + 8 <= end:
        cid, size = struct.unpack_from('<Ii', data, off)
        if size < 0 or off + 8 + size > end:
            return
        yield depth, off, cid, size
        if cid & 0x80000000:
            yield from walk(data, off + 8, off + 8 + size, depth + 1)
        off += 8 + size


def name(cid):
    return CHUNK_NAMES.get(cid, '?')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('lzc')
    p.add_argument('src')
    p.add_argument('dst')
    p = sub.add_parser('tree')
    p.add_argument('file')
    p.add_argument('--depth', type=int, default=99)
    p = sub.add_parser('stats')
    p.add_argument('dir')
    args = ap.parse_args()

    if args.cmd == 'lzc':
        out = lzc_decompress(open(args.src, 'rb').read())
        open(args.dst, 'wb').write(out)
        print(f'{args.dst}: {len(out)} bytes')
    elif args.cmd == 'tree':
        data = load(args.file)
        covered = 0
        for depth, off, cid, size in walk(data):
            if depth == 0:
                covered += 8 + size
            if depth <= args.depth:
                print(f'{"  " * depth}{off:08X} {cid:08X} {size:9d} {name(cid)}')
        print(f'-- {covered}/{len(data)} bytes are top-level chunks')
    else:
        types, files, sizes = collections.Counter(), collections.Counter(), collections.Counter()
        for root, _dirs, fs in os.walk(args.dir):
            for f in fs:
                data = load(os.path.join(root, f))
                seen = set()
                for _depth, _off, cid, size in walk(data):
                    types[cid] += 1
                    sizes[cid] += size
                    seen.add(cid)
                for cid in seen:
                    files[cid] += 1
        for cid, n in types.most_common():
            print(f'{cid:08X} {name(cid):16s} {n:7d} chunks in {files[cid]:4d} files, {sizes[cid] / 2**20:8.1f} MiB')


if __name__ == '__main__':
    main()

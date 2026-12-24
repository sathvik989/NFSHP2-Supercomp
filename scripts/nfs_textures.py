#!/usr/bin/env python3
"""Decode NFSHP2 TexturePack chunks to PNG.

TexturePack (chunk 0xB0300001, see LoaderTexturePack in decomp/game/TextureE.c) holds three children: a header
(pack name, path), a TextureInfo table (0xA4 bytes each, layout in debuginfo/types.h) and the pixel data, which starts
at the next 128-byte boundary; ImagePlacement / PalettePlacement are offsets into it.

Formats seen: PSMT4 (16-colour), PSMT8 (256-colour), PSMCT32, palettes PSMCT32. When TextureImageInfo
.Is32BitSwizzelled is set the image is stored as the GS lays it out after uploading it as PSMCT32, so it is unswizzled
by writing it to a simulated GS page as PSMCT32 and reading it back as PSMT8/PSMT4, with the address tables of the
runtime's GS (tools/ps2-native-recomp/runtime/src/gs/gs.cpp, build_tables / read_pixel).

  nfs_textures.py list   FILE
  nfs_textures.py export FILE OUTDIR [--sheet SHEET.png]
"""
import argparse
import os
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(__file__))
from nfs_formats import load, walk  # noqa: E402

PSMCT32, PSMT8, PSMT4 = 0x00, 0x13, 0x14

# --- GS memory layout (port of runtime/src/gs/gs.cpp build_tables) -----------------------------------------------
K_BLOCK32 = [[0, 1, 4, 5, 16, 17, 20, 21], [2, 3, 6, 7, 18, 19, 22, 23], [8, 9, 12, 13, 24, 25, 28, 29],
             [10, 11, 14, 15, 26, 27, 30, 31]]
K_COLUMN32 = [[0, 1, 4, 5, 8, 9, 12, 13], [2, 3, 6, 7, 10, 11, 14, 15]]
K_BLOCK16 = [[0, 2, 8, 10], [1, 3, 9, 11], [4, 6, 12, 14], [5, 7, 13, 15], [16, 18, 24, 26], [17, 19, 25, 27],
             [20, 22, 28, 30], [21, 23, 29, 31]]
K_COLUMN_WORD = [[[0, 1, 4, 5, 8, 9, 12, 13], [2, 3, 6, 7, 10, 11, 14, 15]],
                 [[8, 9, 12, 13, 0, 1, 4, 5], [10, 11, 14, 15, 2, 3, 6, 7]]]

OFF32 = [[0] * 64 for _ in range(32)]
OFF8 = [[0] * 128 for _ in range(64)]
OFF4 = [[0] * 128 for _ in range(128)]
for y in range(32):
    for x in range(64):
        OFF32[y][x] = K_BLOCK32[y // 8][x // 8] * 256 + ((y & 7) // 2) * 64 + K_COLUMN32[y & 1][x & 7] * 4
for y in range(64):
    for x in range(128):
        block = K_BLOCK32[(y // 16) & 3][(x // 16) & 7]
        wx, wy = x % 16, y % 16
        column, wy = wy // 4, wy % 4
        table = ((wy & 2) >> 1) ^ ((y // 4) & 1)
        byte = ((wx & 8) >> 2) + ((wy & 2) >> 1)
        OFF8[y][x] = block * 256 + column * 64 + K_COLUMN_WORD[table][wy & 1][wx & 7] * 4 + byte
for y in range(128):
    for x in range(128):
        block = K_BLOCK16[(y // 16) & 7][(x // 32) & 3]
        wx, wy = x % 32, y % 16
        column, wy = wy // 4, wy % 4
        nibble = ((wx & 0x18) + ((wy & 2) << 1)) // 4
        table = ((wy & 2) >> 1) ^ (column & 1)
        OFF4[y][x] = (column * 64 + block * 256 + K_COLUMN_WORD[table][wy & 1][wx & 7] * 4) * 2 + nibble


def page_address(bw, x, y, pw, ph):
    per_row = max(1, bw * 64 // pw)
    return ((x // pw) + (y // ph) * per_row) * 8192


def unswizzle(data, w, h, psm, tbw):
    """Indices of a PSMT8/PSMT4 image stored as uploaded through PSMCT32."""
    if psm == PSMT8:
        w32, h32 = max(w // 2, 1), max(h // 2, 1)
    else:
        w32, h32 = max(w // 2, 1), max(h // 4, 1)
    bw32 = max(1, tbw // 2)
    mem = bytearray(max(page_address(bw32, w32 - 1, h32 - 1, 64, 32) + 8192, 8192))
    words = len(data) // 4
    for y in range(h32):
        for x in range(w32):
            i = y * w32 + x
            if i >= words:
                break
            a = page_address(bw32, x, y, 64, 32) + OFF32[y & 31][x & 63]
            mem[a:a + 4] = data[i * 4:i * 4 + 4]
    out = bytearray(w * h)
    for y in range(h):
        for x in range(w):
            if psm == PSMT8:
                a = page_address(tbw, x, y, 128, 64) + OFF8[y & 63][x & 127]
                out[y * w + x] = mem[a] if a < len(mem) else 0
            else:
                n = page_address(tbw, x, y, 128, 128) * 2 + OFF4[y & 127][x & 127]
                b = mem[n // 2] if n // 2 < len(mem) else 0
                out[y * w + x] = (b >> 4) if n & 1 else (b & 15)
    return out


def linear_indices(data, w, h, psm):
    if psm == PSMT8:
        return bytearray(data[:w * h])
    out = bytearray(w * h)
    for i in range(w * h):
        b = data[i // 2] if i // 2 < len(data) else 0
        out[i] = (b >> 4) if i & 1 else (b & 15)
    return out


def rgba32(word_bytes):
    r, g, b, a = word_bytes
    return bytes((r, g, b, min(255, a * 2)))  # GS alpha: 0x80 = opaque


def palette(data, count, csm1):
    """count entries for a full CLUT; a shorter stored palette (32 colours for some PSMT8) is padded transparent."""
    stored = len(data) // 4
    entries = [rgba32(data[i * 4:i * 4 + 4]) if i < stored else b'\0\0\0\0' for i in range(count)]
    if count >= 32 and csm1:  # CSM1: entries 8-15 and 16-23 of every 32 are swapped
        entries = [entries[(i & ~0x18) | ((i & 0x08) << 1) | ((i & 0x10) >> 1)] for i in range(count)]
    return entries


class Texture:
    def __init__(self, d, e, pixels):
        self.name = d[e + 8:e + 0x20].split(b'\0')[0].decode('latin-1')
        self.hash, self.w, self.h, self.bpp, _order, self.npal = struct.unpack_from('<IhhbbH', d, e + 0x20)
        self.img_at, self.pal_at, self.img_size, self.pal_size = struct.unpack_from('<iiii', d, e + 0x30)
        self.psm, self.cpsm = d[e + 0x4A], d[e + 0x4B]
        self.tbw, self.swizzled = d[e + 0x54], d[e + 0x55]
        self.mips = d[e + 0x6E]
        self.pixels = pixels

    def rgba(self, csm1=True):
        img = self.pixels[self.img_at:self.img_at + self.img_size]
        if self.psm == PSMCT32:
            return b''.join(rgba32(img[i * 4:i * 4 + 4]) for i in range(self.w * self.h))
        if self.swizzled:
            idx = unswizzle(img, self.w, self.h, self.psm, max(self.tbw, 2 if self.psm == PSMT8 else 2))
        else:
            idx = linear_indices(img, self.w, self.h, self.psm)
        pal = palette(self.pixels[self.pal_at:self.pal_at + self.pal_size], 256 if self.psm == PSMT8 else 16, csm1)
        return b''.join(pal[i] for i in idx)


def packs(d):
    for _depth, off, cid, size in walk(d):
        if cid != 0xB0300001:
            continue
        kids = [(o, c, s) for depth, o, c, s in walk(d, off + 8, off + 8 + size, 1) if depth == 1]
        header, table, data = kids[0], kids[1], kids[2]
        name = d[header[0] + 8:header[0] + 8 + 32].split(b'\0')[0].decode('latin-1')
        start = (data[0] + 8 + 127) & ~127
        pixels = d[start:data[0] + 8 + data[2]]
        texs = [Texture(d, table[0] + 8 + i * 0xA4, pixels) for i in range(table[2] // 0xA4)]
        yield name, texs


def write_png(path, w, h, rgba):
    raw = b''.join(b'\0' + rgba[y * w * 4:(y + 1) * w * 4] for y in range(h))
    chunk = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    with open(path, 'wb') as fh:
        fh.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0))
                 + chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))


def sheet(textures, path, cols=8, cell=128):
    rows = (len(textures) + cols - 1) // cols
    W, H = cols * cell, rows * cell
    out = bytearray(W * H * 4)
    for k, (t, rgba) in enumerate(textures):
        ox, oy = (k % cols) * cell, (k // cols) * cell
        for y in range(cell):
            sy = y * t.h // cell
            for x in range(cell):
                sx = x * t.w // cell
                p = (sy * t.w + sx) * 4
                q = ((oy + y) * W + ox + x) * 4
                checker = 200 if ((x // 8 + y // 8) & 1) else 160
                r, g, b, a = rgba[p:p + 4]
                out[q:q + 4] = bytes(((r * a + checker * (255 - a)) // 255, (g * a + checker * (255 - a)) // 255,
                                      (b * a + checker * (255 - a)) // 255, 255))
    write_png(path, W, H, bytes(out))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('cmd', choices=['list', 'export'])
    ap.add_argument('file')
    ap.add_argument('outdir', nargs='?')
    ap.add_argument('--sheet')
    ap.add_argument('--only', help='comma-separated name substrings')
    ap.add_argument('--no-csm1', action='store_true', help='do not unswap 256-colour palettes')
    args = ap.parse_args()
    d = load(args.file)
    picked = []
    for pack, texs in packs(d):
        for t in texs:
            if args.only and not any(s in t.name for s in args.only.split(',')):
                continue
            if args.cmd == 'list':
                print(f'{pack:16s} {t.name:24s} {t.hash:08X} {t.w:4d}x{t.h:<4d} psm {t.psm:#04x} pal {t.npal:3d} '
                      f'tbw {t.tbw} swz {t.swizzled} mips {t.mips}')
                continue
            rgba = t.rgba(not args.no_csm1)
            if args.outdir:
                os.makedirs(os.path.join(args.outdir, pack), exist_ok=True)
                write_png(os.path.join(args.outdir, pack, f'{t.name}.png'), t.w, t.h, rgba)
            picked.append((t, rgba))
    if args.sheet and picked:
        sheet(picked, args.sheet)
    if args.cmd == 'export':
        print(f'{len(picked)} textures decoded')


if __name__ == '__main__':
    main()

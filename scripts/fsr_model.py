#!/usr/bin/env python3
"""Ford Street Racing's (SLES_536.39) model files, 3DDATA/*.ps2 unpacked (u32 size + zlib): textures, part tree, meshes (H160, 2026-12-16).

  fsr_model.py <unpacked file> [--textures <dir>]   what is in it; every texture as a PNG

The format, from the game's own loader (0x134880; names 0x13A540, textures 0x2A13F8, mesh headers 0x137B50; the streams' order 0x134A00):
  u32 size of the name block; name lists; then from its end, at 128:
  u32 n256, n16, n256b palettes; 12 bytes each (skipped); at 16: the palettes (1024 / 64 / 1024 bytes, alpha 0x80 = 1)
  u32 textures, u32 skipped; each u32 flags (bit 0: no picture), u32, u32 name length, name; at 16: 64 bytes (+0 palette, +4 the texture whose picture it shares,
  +52 1 = 32 bit / 2 = 16 / 3 = 8 / 4 = 4, +53 mip levels past the first, +56 bits 15-18 log2 width, 19-22 log2 height, 27 shares), 16 a mip
  the pictures of those that do not share, every level at 128
  at 16: u32 objects; at 16: 80 bytes each (+48 u16 solid meshes, +64 u16 blended ones); their mesh headers; at 16: the vertex streams per mesh, each at 16"""
import argparse
import os
import struct

import numpy as np

import nfs_textures


UV = 2048.0


def up(o, n):
    return (o + n - 1) & ~(n - 1)


def unswizzle8(b, w, h):
    """an 8 bit picture uploaded as 32 bit pixels (PSMCT32 blocks holding PSMT8 ones): back to rows"""
    y, x = np.mgrid[0:h, 0:w]
    block = (y & ~0xF) * w + (x & ~0xF) * 2
    swap = (((y + 2) >> 2) & 1) * 4
    row = (((y & ~3) >> 1) + (y & 1)) & 7
    return b[block + row * w * 2 + ((x + swap) & 7) * 4 + (((y >> 1) & 1) + ((x >> 2) & 2))].reshape(-1)


def unswizzle4(b, w, h):
    """a 4 bit picture uploaded as 16 bit pixels (PSMCT16 blocks holding PSMT4 ones)"""
    nt, words, wide = nfs_textures, np.frombuffer(b, np.uint16), w // 2
    column = [[0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27], [4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31]]
    mem = np.zeros(max(4096, 2 * len(words)) + 4096, np.uint16)
    for i, v in enumerate(words):
        x, y = i % wide, i // wide
        block = nt.page_address(max(1, wide // 64), x, y, 64, 64) + nt.K_BLOCK16[(y & 63) // 8][(x & 63) // 16] * 256
        mem[block // 2 + ((y & 7) // 2) * 32 + column[y & 1][x & 15]] = v
    mem = mem.view(np.uint8)
    at = np.array([[nt.page_address(max(1, w // 64), x, y, 128, 128) * 2 + nt.OFF4[y & 127][x & 127] for x in range(w)] for y in range(h)])
    return (mem[at // 2] >> (at % 2 * 4) & 15).reshape(-1)


class Model:
    def __init__(self, d):
        self.d = d
        u32 = lambda o: struct.unpack_from('<I', d, o)[0]  # noqa: E731
        o = up(u32(0), 16)
        o = up(o, 128)
        n = struct.unpack_from('<3I', d, o)
        o = up(o + 12 + 12 * sum(n), 16)
        self.palettes = []
        for count, size in zip(n, (1024, 64, 1024)):
            for _ in range(count):
                self.palettes.append(np.frombuffer(d, np.uint8, size, o).reshape(-1, 4))
                o += size
        self.textures = []
        count, o = u32(o), o + 8  # (a word the loader skips)
        for _ in range(count):
            flags, second, length = struct.unpack_from('<3I', d, o)
            t = dict(flags=flags, second=second, name=d[o + 12:o + 12 + length].split(b'\0')[0].decode())
            o += 12 + length
            if not flags & 1:
                o = up(o, 16)
                h = d[o:o + 64]
                bits = struct.unpack_from('<Q', h, 56)[0]
                t.update(palette=u32(o), like=u32(o + 4), type=h[52], mips=h[53], w=1 << (bits >> 15 & 15), h=1 << (bits >> 19 & 15), shares=bits >> 27 & 1, bits=bits)
                o += 64 + 16 * h[53]
            self.textures.append(t)
        for t in self.textures:
            if t['flags'] & 1 or t['shares']:
                continue
            w, h = t['w'], t['h']
            for m in range(t['mips'] + 1):
                o = up(o, 128)
                if m == 0:
                    t['at'] = o
                o += {1: w * h * 4, 2: w * h * 2, 3: w * h, 4: w * h // 2}[t['type']]
                w, h = w >> 1, h >> 1
        for t in self.textures:
            if not t['flags'] & 1 and t['shares']:
                t['at'] = self.textures[t['like']]['at']
        self.after_textures = o = up(o, 16)
        count = u32(o)
        o = up(o + 4, 16)
        self.objects = []
        for i in range(count):
            self.objects.append(dict(raw=d[o:o + 80], solid=struct.unpack_from('<H', d, o + 48)[0], blended=struct.unpack_from('<H', d, o + 64)[0], meshes=[]))
            o += 80
        for ob in self.objects:
            for k in range(ob['solid'] + ob['blended']):
                f, nv, tex = struct.unpack_from('<IHH', d, o)
                size = 12 + (20 if f >> 11 & 1 else 0) + (4 if f >> 8 & 1 else 0) + (4 if tex == 0xFFFF or f & 6 else 0)
                size += 4 * sum(f >> b & 1 for b in (3, 4, 6, 7, 12, 15)) + (4 if f >> 16 & 1 else 0)
                ob['meshes'].append(dict(flags=f, n=nv, tex=tex, header=d[o:o + size], blended=k >= ob['solid']))
                o += size
        o = up(o, 16)
        for ob in self.objects:
            for m in ob['meshes']:
                f, n = m['flags'], m['n']
                m['at'] = o

                def take(name, dtype, per):
                    nonlocal o
                    m[name] = np.frombuffer(d, dtype, n * per, o).reshape(n, per)
                    o = up(o + m[name].nbytes, 16)
                take('pos', '<i2', 3)
                if f >> 11 & 1:
                    o = up(o + 4 * n, 16)
                    o = up(o + 16 * n, 16)
                if f >> 13 & 1:
                    take('s13', np.uint8, 4)
                if f >> 14 & 1:
                    take('s14', np.uint8, 4)
                if m['tex'] != 0xFFFF:
                    take('uv', '<i2', 2)
                for b in ((6, 7) if m['blended'] else (7, 6)):
                    if f >> b & 1:
                        take(f's{b}', np.uint8, 4)
                if f >> 15 & 1:
                    for k in range(3):
                        take(f's15_{k}', np.uint8, 4)
        self.tree_at = o

    # the part tree (0x134E54 on): lamps 23 words each (position, direction, two angles, colour ..., kind), exhausts, LOD distances, then a node tree
    # per LOD (0x136AB8): id (names[id - 2]), flags, position, rotation, its (node, object) pairs, its children
    def tree(self):
        d = self.d
        names = [d[x:].split(b'\0')[0].decode() for x in struct.unpack_from(f'<{struct.unpack_from("<I", d, 16)[0]}I', d, 20)]
        o = self.tree_at
        u = lambda n=1: struct.unpack_from(f'<{n}I', d, o)  # noqa: E731
        version, _ = u(2)
        o += 8 + 4 * (17 if version >= 18 else 15) + 16 + 4
        n, o = u()[0], o + 4
        lamps = []
        for _ in range(n):
            lamps.append((struct.unpack_from('<14f', d, o), struct.unpack_from('<9I', d, o + 56)))
            o += 92
        if any(u(4)):
            raise ValueError('a list this car does not have')
        o += 16
        flags, o = u()[0], o + 4
        exhausts = []
        if flags & ~5:
            raise ValueError('a list this car does not have')
        if flags & 4:
            n, o = u()[0], o + 4
            for _ in range(n):
                exhausts.append(struct.unpack_from('<6f', d, o))
                o += 28
        n, o = u()[0], o + 4
        distances = struct.unpack_from(f'<{n}f', d, o)
        o += 4 * n + 8
        n, o = u()[0], o + 4
        o += 4 * n + 12
        n, o = u()[0], o + 4
        o += 8 * n
        n, o = u()[0], o + 4

        def node():
            nonlocal o
            i, f = u(2)
            at = struct.unpack_from('<6f', d, o + 8)
            count = struct.unpack_from('<I', d, o + 32)[0]
            pairs = [struct.unpack_from('<2I', d, o + 36 + 8 * k) for k in range(count)]
            o += 36 + 8 * count
            kids, o = u()[0], o + 4
            return dict(id=i, flags=f, name=names[i - 2] if 2 <= i < 2 + len(names) else '', pos=at[:3], rot=at[3:], pairs=pairs, kids=[node() for _ in range(kids)])
        return dict(names=names, lamps=lamps, exhausts=exhausts, distances=distances, lods=[node() for _ in range(n)])

    def picture(self, t, palette=None):
        n = t['w'] * t['h']
        if t['type'] == 1:
            return np.frombuffer(self.d, np.uint8, n * 4, t['at']).reshape(t['h'], t['w'], 4)
        if t['type'] == 4:
            b = self.d[t['at']:t['at'] + n // 2]
            flat = np.stack([np.frombuffer(b, np.uint8) & 15, np.frombuffer(b, np.uint8) >> 4], 1).reshape(-1)
            i = unswizzle4(b, t['w'], t['h']) if t['w'] >= 128 else flat
        else:
            i = np.frombuffer(self.d, np.uint8, n, t['at'])
            if t['w'] >= 128 and t['h'] >= 64:
                i = unswizzle8(i, t['w'], t['h'])
        p = self.palettes[t['palette'] if palette is None else palette]
        return p[i].reshape(t['h'], t['w'], 4)


def parts(model, lod=0):
    """[(name, object, position)] of a LOD: a node's id is its object; the names list gives each name once, so the four wheels share STATIC / MOVING"""
    t = model.tree()
    names = iter([n for n in t['names'] if n not in ('WHEEL_STATIC', 'WHEEL_MOVING')])
    out = []

    def walk(n, at, parent):
        at = tuple(a + b for a, b in zip(at, n['pos']))
        if parent is None:
            name = 'BODY'
        elif parent.startswith('WHEEL_') and lod == 0:
            name = parent + ('_MOVING' if out[-1][0].endswith('_STATIC') else '_STATIC')
        else:
            name = next(names) if lod == 0 else ''
        out.append((name, n['id'], at))
        for k in n['kids']:
            walk(k, at, name)
    walk(t['lods'][lod], (0, 0, 0), None)
    return out


def corners(model, obj, at=(0, 0, 0)):
    """an object's meshes as (mesh, positions in metres, normals, uv, triangles): strips, a vertex whose fourth normal byte is set draws none"""
    box = np.array(struct.unpack('<3f', model.objects[obj]['raw'][:12]))
    big = np.maximum(np.abs(box), np.abs(struct.unpack_from('<3f', model.objects[obj]['raw'], 16)))
    for m in model.objects[obj]['meshes']:
        p = m['pos'] / 16384 * big + at
        n = m['s13'][:, :3].astype(np.int8) / 127
        tri = [(k - 2, k - 1, k) if k % 2 == 0 else (k - 1, k - 2, k) for k in range(2, m['n']) if not m['s13'][k, 3]]
        yield m, p, n, m['uv'] / UV, np.array(tri, int).reshape(-1, 3)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('file')
    ap.add_argument('--textures')
    a = ap.parse_args()
    m = Model(open(a.file, 'rb').read())
    for i, t in enumerate(m.textures):
        print(i, t['name'], {k: (hex(v) if k in ('flags', 'second', 'bits', 'at') else v) for k, v in t.items() if k != 'name'})
    print('palettes', len(m.palettes), 'after the textures', hex(m.after_textures), 'objects', len(m.objects), 'tree', hex(m.tree_at), 'size', hex(len(m.d)))
    for i, ob in enumerate(m.objects):
        print('object', i, ob['solid'], ob['blended'], [round(x, 3) for x in struct.unpack('<12f', ob['raw'][:48])])
        for q in ob['meshes']:
            p = q['pos']
            print('    ', hex(q['flags']), q['n'], 'tex', q['tex'], 'blended' if q['blended'] else '', sorted(k for k in q if k[0] == 's' or k == 'uv'), q['header'][8:].hex(' ', 4), p.min(0) if len(p) else '', p.max(0) if len(p) else '')
    if a.textures:
        from PIL import Image
        os.makedirs(a.textures, exist_ok=True)
        for i, t in enumerate(m.textures):
            if 'at' in t:
                Image.fromarray(m.picture(t), 'RGBA').save(f'{a.textures}/{i:02d}_{t["name"]}.png')


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""A Gran Turismo 3 car's body (gt3tool model ... --gltf) into the small file native/gt3_body.cpp loads
(GT_CAR_PIPELINE.md, step 4). The output is game data: it stays in the exports folder, never in git.

usage: gt3_model_convert.py <car.glb> <out.gt3m> [node names, comma separated, default "body"] [--paints DIR]

Wheels (H79 step 0c: gt3_body.cpp draws them in place of NFS's tyres): one right-hand wheel per axle, its rim and tyre,
  gt3_model_convert.py <car.glb> <id>_wheel_front.gt3m wheel_fr,wheel_fr_tyre
  gt3_model_convert.py <car.glb> <id>_wheel_rear.gt3m wheel_rr,wheel_rr_tyre
(the wheel_*_band nodes, a blended half ring over the tyre's top that does not turn with it, are left out)

--paints DIR: gt3tool's per-paint exports (DIR/p0, p1, ... from `gt3tool model ... --paint=N`, OBJ + PNG): the textures that
differ from paint 0 are added per paint (version 2), so the game can draw the body in any of the car's paints (a paint is
only a CLUT choice: the geometry is the same). The glTF's images are named "set0_<N>[_cut]": <N> is <id>_tex<N>.png.

Format (little endian):
  "GT3M" u32 version 1, u32 textures, u32 primitives
  texture: u16 width, u16 height, width x height x RGBA8 (alpha in the PS2's 0..0x80); (H90) bit 15 of width / height:
           clamped in s / t (the glTF sampler's CLAMP_TO_EDGE: GT3 clamps most of its textures; files without the bits
           repeat, as before)
  primitive: s32 texture (-1 none), u8 mode (0 opaque, 1 cut out, 2 blended, 3 additive: H101, GT3's specular overlays,
             material names "*_add"), u8 role (H101: 0 mat, 1 paint, 2 glass, 3 lamp, 4 brake: the material name's prefix,
             gt3tool's role_of; older files 0), u8 x2 pad, u32 vertices, u32 indices,
             vertices x (f32 x, y, z, f32 nx, ny, nz, f32 u, v, u8 r, g, b, a), indices x u16
  (version 2) u32 paints, then per paint: u32 replaced, replaced x (u32 texture, u16 width, u16 height, RGBA8 as above)
Positions as the glTF has them (+Y up, the nose towards -Z, metres; the node's own transform applied).
"""
import io
import json
import struct
import sys

from PIL import Image

COMP = {5120: ('b', 1), 5121: ('B', 1), 5122: ('h', 2), 5123: ('H', 2), 5125: ('I', 4), 5126: ('f', 4)}
NCOMP = {'SCALAR': 1, 'VEC2': 2, 'VEC3': 3, 'VEC4': 4}


def ps2_rgba(im):
    px = bytearray(im.convert('RGBA').tobytes())
    for k in range(3, len(px), 4):
        px[k] = (px[k] * 128 + 127) // 255  # the PS2's alpha scale (0x80 = 1.0)
    return bytes(px)


def smoothed(im):
    """(H90, --smooth-cut, 2x: the R34's window-frame corners showed GT3's stair-stepped alpha as a jagged black patch on the
    C-pillar) a cut-out texture 4x larger, its alpha edge smoothed (bilinear, blurred by ~3/4 of an old texel, then cut at
    half): straight edges where GT3's were stairs; the colours bilinear. UVs are 0..1: unchanged"""
    from PIL import ImageFilter
    w, h = im.size
    if max(w, h) > 256:
        return im
    # (2x since the batch: 4x made body files up to 125 MB, a 1 s freeze picking the car)
    big = im.convert('RGBA').resize((w * 2, h * 2), Image.BILINEAR)
    a = big.getchannel('A').filter(ImageFilter.GaussianBlur(1.5)).point(lambda v: 255 if v >= 128 else 0)
    big.putalpha(a)
    return big


def node_primitives(j, names):
    """(primitive, the node's translation) for each named node's mesh, in the order named."""
    for name in names:
        node = next((n for n in j['nodes'] if n.get('name') == name), None)
        if node is None or 'mesh' not in node:
            sys.exit(f'no mesh node "{name}"')
        if any(k in node for k in ('matrix', 'rotation', 'scale')):
            sys.exit(f'the node "{name}" has a rotation / scale / matrix: not handled')
        t = node.get('translation', [0, 0, 0])
        for p in j['meshes'][node['mesh']]['primitives']:
            yield p, t


def main():
    args = sys.argv[1:]
    paints_dir = None
    smooth = '--smooth-cut' in args
    if smooth:
        args.remove('--smooth-cut')
    if '--paints' in args:
        k = args.index('--paints')
        paints_dir = args[k + 1]
        del args[k:k + 2]
    src, dst = args[0], args[1]
    want = args[2] if len(args) > 2 else 'body'
    d = open(src, 'rb').read()
    jlen = struct.unpack_from('<I', d, 12)[0]
    j = json.loads(d[20:20 + jlen])
    bin_at = 20 + jlen + 8
    views = j['bufferViews']

    def view(i):
        v = views[i]
        return d[bin_at + v.get('byteOffset', 0): bin_at + v.get('byteOffset', 0) + v['byteLength']]

    def accessor(i):
        a = j['accessors'][i]
        fmt, size = COMP[a['componentType']]
        n = NCOMP[a['type']]
        v = views[a['bufferView']]
        stride = v.get('byteStride', size * n)
        base = bin_at + v.get('byteOffset', 0) + a.get('byteOffset', 0)
        out = []
        for k in range(a['count']):
            vals = struct.unpack_from('<' + fmt * n, d, base + k * stride)
            if a.get('normalized'):
                top = {'B': 255, 'H': 65535, 'b': 127, 'h': 32767}[fmt]
                vals = tuple(x / top for x in vals)
            out.append(vals)
        return out

    # textures used by the nodes' primitives, in first-use order: (image, clamp s, clamp t), the same image twice when two
    # samplers use it
    tex_of_material, images = {}, []
    cut = set()  # the textures cut-out primitives use (--smooth-cut)
    image_index = {}
    prims = []
    for p, (tx, ty, tz) in node_primitives(j, want.split(',')):
        m = j['materials'][p['material']] if 'material' in p else {}
        mode = {'OPAQUE': 0, 'MASK': 1, 'BLEND': 2}[m.get('alphaMode', 'OPAQUE')]
        if '_add' in m.get('name', ''):
            mode = 3  # (H101) added over the body in GT3 (lit by specular only): gt3_body.cpp leaves these out
        role = {'mat': 0, 'paint': 1, 'glass': 2, 'lamp': 3, 'brake': 4}.get(m.get('name', 'mat').split('_')[0], 0)
        tex = -1
        bct = m.get('pbrMetallicRoughness', {}).get('baseColorTexture')
        if bct is not None:
            t = j['textures'][bct['index']]
            sampler = j.get('samplers', [{}])[t['sampler']] if 'sampler' in t else {}
            img = (t['source'], sampler.get('wrapS', 10497) == 33071, sampler.get('wrapT', 10497) == 33071)
            # (H90, the R34's rear "SKYLINE" lettering) a blended primitive whose texture is mostly see-through (letters,
            # badges: a third or more of its texels alpha 0) is a decal: cut out on the body, not a glass pane (glass is
            # drawn in NFS's glass strips with their reflection: the lettering looked reflected)
            if mode == 2:
                a = Image.open(io.BytesIO(view(j['images'][t['source']]['bufferView']))).convert('RGBA').getchannel('A').histogram()
                if a[0] * 3 >= sum(a):
                    mode = 1
            if img not in image_index:
                image_index[img] = len(images)
                images.append(img)
            tex = image_index[img]
            if mode == 1:
                cut.add(tex)
        pos = accessor(p['attributes']['POSITION'])
        nrm = accessor(p['attributes']['NORMAL']) if 'NORMAL' in p['attributes'] else [(0, 1, 0)] * len(pos)
        uv = accessor(p['attributes']['TEXCOORD_0']) if 'TEXCOORD_0' in p['attributes'] else [(0, 0)] * len(pos)
        col = accessor(p['attributes']['COLOR_0']) if 'COLOR_0' in p['attributes'] else [(1, 1, 1, 1)] * len(pos)
        idx = [i[0] for i in accessor(p['indices'])] if 'indices' in p else list(range(len(pos)))
        if len(pos) > 65535:
            sys.exit('a primitive with more than 65535 vertices')
        prims.append((tex, mode, [(x + tx, y + ty, z + tz) for x, y, z in pos], nrm, uv, col, idx, role))

    out = io.BytesIO()
    out.write(b'GT3M' + struct.pack('<III', 2 if paints_dir else 1, len(images), len(prims)))
    for img, cs, ct in images:
        im = Image.open(io.BytesIO(view(j['images'][img]['bufferView']))).convert('RGBA')
        if smooth and images.index((img, cs, ct)) in cut:
            im = smoothed(im)
        w, h = im.size
        out.write(struct.pack('<HH', w | (0x8000 if cs else 0), h | (0x8000 if ct else 0)) + ps2_rgba(im))
    tris = 0
    for tex, mode, pos, nrm, uv, col, idx, role in prims:
        out.write(struct.pack('<iBB2xII', tex, mode, role, len(pos), len(idx)))
        for (x, y, z), (nx, ny, nz), (u, v), c in zip(pos, nrm, uv, col):
            c = list(c) + [1] * (4 - len(c))
            out.write(struct.pack('<8f4B', x, y, z, nx, ny, nz, u, v, *[max(0, min(255, round(k * 255))) for k in c[:4]]))
        out.write(struct.pack('<%dH' % len(idx), *idx))
        tris += len(idx) // 3
    if paints_dir:  # per paint, the textures that differ from paint 0's
        import glob
        import os
        import re
        car = os.path.splitext(os.path.basename(src))[0]
        paints = sorted((int(m.group(1)), d) for d in glob.glob(os.path.join(paints_dir, 'p*')) if (m := re.match(r'p(\d+)$', os.path.basename(d))))
        out.write(struct.pack('<I', len(paints)))
        replaced_total = 0
        for number, folder in paints:
            replaced = []
            for k, (img, _cs, _ct) in enumerate(images):
                n = re.match(r'set\d+_(\d+)', j['images'][img].get('name', ''))
                if not n:
                    continue
                path0, path = os.path.join(paints_dir, 'p0', f'{car}_tex{n.group(1)}.png'), os.path.join(folder, f'{car}_tex{n.group(1)}.png')
                if not os.path.exists(path) or (os.path.exists(path0) and open(path, 'rb').read() == open(path0, 'rb').read()):
                    continue
                im = Image.open(path).convert('RGBA')
                if smooth and k in cut:
                    im = smoothed(im)
                replaced.append((k, im.size, ps2_rgba(im)))
            out.write(struct.pack('<I', len(replaced)))
            for k, (w, h), px in replaced:
                out.write(struct.pack('<IHH', k, w, h) + px)
            replaced_total += len(replaced)
        print(f'  {len(paints)} paints, {replaced_total} textures replaced in all')
    open(dst, 'wb').write(out.getvalue())
    print(f'{dst}: {len(prims)} primitives, {tris} triangles, {len(images)} textures ({len(out.getvalue())} bytes)')


if __name__ == '__main__':
    main()

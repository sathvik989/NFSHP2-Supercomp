#!/usr/bin/env python3
"""M-101 step C1 (CAR_RENDERER_DESIGN.md section 4/5): a GT4 car body as GT4 draws it - its pass list - for the native car
renderer (gt3_body.cpp, NFS_GT_NATIVE=1). No guessing: every shape GT4's model commands draw for model0.lod0, in their
order, each with the GS state its commands give it, its material rows, its own normals and its callback branch.

    gt4_to_gtcar.py <dump dir> <out .gt3m>

Input: GTPS2ModelTool's dump made with our patches (GT_DUMP_CALLBACKS=1: the callbacks' shapes named
"<shape>_cb<n>_<branch>[_tail_lamp_on|off]"; GT4's normals read). Output: a .gt3m version 3:

    'GT3M' u32 3, u32 textures, u32 parts
    textures: u16 width | clamp s << 15, u16 height | clamp t << 15, RGBA (alpha in PS2 units, 0x80 = 1: GT4's own -
              coverage and reflectivity, unencoded)
    parts:    i32 texture (-1: GT4's external slot, the reflection picture), u8 pass, u8 branch, u16 state, u32 vertices,
              u32 indices, f32 x 16 material rows, vertices (36 bytes: x y z, normal, u v, rgba), u16 indices

pass:   0 base (colour and reflectivity: the texel's alpha into the frame alpha), 1 colour only (ColorMask 0xFF000000:
        glass, decals, lenses - the reflectivity under it stays), 2 alpha only (ColorMask 0x00FFFFFF: a reflectivity
        mask), 3 reflection layer (BlendFunction(0, 2, 1, 1): the reflection picture x frame alpha, added)
branch: bit 0 day (time-of-day callback 7, branch 0), bit 1 night (its branch 1), bit 2 tail lamps off, bit 3 on; 0 always
state:  bit 0 alpha test (GREATER 0; DisableAlphaTest sets bit 3), bit 1 no depth writes (DisableDepthMask), bit 2 destination alpha
        test (EnableDestinationAlphaTest), bit 3 no alpha test (DisableAlphaTest), bit 5 the alpha test's reference is 0x20
        (GT4's default: shapes naming no AlphaFunction) - see state_of
material rows: ambient rgb, reflectivity factor (the tail lamps 0.4) | diffuse rgb, reflection weight C0 | specular rgb, shininess | emission rgb, weight C1
        (GT4's Ka / Kd / Ks / Ke; C0 / C1 GT3's paint row 1 / 0.8 until GT4's own are read)
Shapes left out: the other callbacks (11-18: the tyres' discs, 47: an active wing's tween), depth-only shapes."""
import math
import os
import re
import struct
import sys

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
UPSCALE = int(os.environ.get('GT_UPSCALE', '4'))
TAIL_REFLECT = max(0.001, float(os.environ.get('GT_TAIL_REFLECT', '0.1')))  # (0 is "an older file: 1" to the shader)
sys.path.insert(0, HERE)
import obj_to_gt3m  # noqa: E402  (wrap_modes: the yaml's REPEAT textures)


def shape_commands(yaml):
    """model0.lod0's shapes in draw order, each with its commands (spaces removed)"""
    text = open(yaml).read().split('model0.lod1:')[0]
    order, cmds, cur = [], {}, None
    for line in text.splitlines():
        m = re.match(r'\s+(shape\S+):\s*$', line)
        if m:
            cur = m.group(1)
            order.append(cur)
            cmds[cur] = []
            continue
        m = re.match(r'\s+- (.*)', line)
        if m and cur:
            cmds[cur].append(m.group(1).replace(' ', ''))
    return order, cmds


def pass_of(c):
    if any(x.startswith('BlendFunction(0,2,1,1,') for x in c):
        return 3
    if 'ColorMask(0x00FFFFFF)' in c:
        return 2
    if 'ColorMask(0xFFFFFFFF)' in c:
        return None  # depth only
    if 'ColorMask(0xFF000000)' in c:
        return 1
    return 0


def wing_branch(order, faces):
    """callback 47's branch the car draws (branch_of): '0' - the car's own wing where its model has one. Branch 1 is never
    drawn: GT4's struts for an optional aftermarket wing (the lead's R1s 2026-11-22: the E 55, SLK, Berlinette showed bare
    supports with no blade)"""
    return '0'


def branch_of(name, wing='0'):
    m = re.search(r'_cb(\d+)_(\d+)', name)
    b = 0
    if m and m.group(1) == '47':
        # (the lead 2026-11-22: "no spoilers / wings for the cars anymore") GT4's callback 47 is the rear wing: branch 0 the
        # wing (the M3 GTR's, the Supra's, the 22B's ...), branch 1 the struts of an optional aftermarket wing (never
        # drawn). Dropped with every other callback since 71eb22b (2026-11-18)
        if m.group(2) != wing:
            return None
        m = None
    if m:
        if m.group(1) != '7':
            return None
        b |= 1 if m.group(2) == '0' else 2
    if '_tail_lamp_off' in name:
        b |= 4
    if '_tail_lamp_on' in name:
        b |= 8
    return b


def state_of(c):
    """the GS state a shape's commands give it - checked against GT4's own registers (gt4_reg_check.py, the GT4 recomp's
    draw trace of the E 55): each shape's command list is its whole state, set from GT4's defaults (a destination alpha
    test enabled by one shape is off again for the next)
      alpha test: GT4's default is GREATER 0x20 (the shapes naming no AlphaFunction: TEST aref 0x20); AlphaFunction(GREATER,
        0) lowers it to 0 (most shapes), GEQUAL 0 passes everything, DisableAlphaTest turns it off
      DisableDepthMask: no depth writes
      destination alpha test: only EnableDestinationAlphaTest turns it on (DestinationAlphaFunc alone picks the function:
        GT4 draws those shapes with TEST.DATE 0)"""
    s = 1
    if any(x.startswith('AlphaFunction(GEQUAL,0)') for x in c):
        s = 0  # (always passes)
    elif not any(x.startswith('AlphaFunction(') for x in c):
        s |= 32  # GT4's default reference 0x20
    if 'DisableDepthMask' in c:
        s |= 2
    if 'EnableDestinationAlphaTest' in c:
        s |= 4
    if 'DisableAlphaTest' in c:
        s |= 8
    return s


# (the lead 2026-11-18: "the rest of the GT4 models are they also bigger? If they are then fix their size") GT4's car/lod bodies
# are ~5 % bigger every way than the real car (19 imports: 1.5-5.3 % over GT4's own CHASSIS length; the Supra x 1.048 against
# GT3's real-size body, its wheel arches too): gt4_import.py passes GT_BODY_SCALE = CHASSIS length / the body's length
BODY_SCALE = float(os.environ.get('GT_BODY_SCALE', '1'))


def main():
    dump, out = sys.argv[1], sys.argv[2]
    obj, yaml, mtl = (os.path.join(dump, f) for f in ('model0.lod0.obj', 'model_set.yaml', 'model0.lod0.mtl'))
    order, cmds = shape_commands(yaml)
    wraps = obj_to_gt3m.wrap_modes(yaml)
    # materials: texture and rows
    mats, cur = {}, None
    for line in open(mtl):
        p = line.split()
        if not p:
            continue
        if p[0] == 'newmtl':
            cur = p[1]
            mats[cur] = {'tex': None, 'Ka': [1, 1, 1], 'Kd': [1, 1, 1], 'Ks': [0, 0, 0], 'Ke': [0, 0, 0]}
        elif cur and p[0] == 'map_Kd':
            mats[cur]['tex'] = os.path.join(dump, ' '.join(p[1:]))
        elif cur and p[0] in ('Ka', 'Kd', 'Ks', 'Ke'):
            mats[cur][p[0]] = [float(x) for x in p[1:4]]
    # the OBJ: per shape, per material, its faces (corners: position, uv, normal indices)
    V, VT, VN, VC = [], [], [], []
    faces = {}  # shape -> [(material, [(v, t, n) x 3])]
    shape = mat = None
    for line in open(obj, errors='ignore'):
        p = line.split()
        if not p:
            continue
        if p[0] == 'v':
            V.append(tuple(BODY_SCALE * float(x) for x in p[1:4]))
            # (2026-12-13, the lead: the RX-7s' "white wheel wells") the dump gives an UNTEXTURED shape's vertices their colour
            # ("v x y z r g b a": the RX-7s' arch liners, floor and cabin shell, all 0 0 0 1 - black); a textured vertex has none
            VC.append(tuple(max(0, min(255, int(float(x) * 255 + 0.5))) for x in p[4:7]) if len(p) >= 7 else None)
        elif p[0] == 'vt':
            VT.append(tuple(map(float, p[1:3])))
        elif p[0] == 'vn':
            n = tuple(map(float, p[1:4]))
            # (the RX-7: GT4's dump has "vn nan nan nan" for zero-length normals - 8 in mazd0007, a NaN in the file): None, the
            # face's own normal used instead below
            VN.append(n if all(math.isfinite(c) for c in n) and any(n) else None)
        elif p[0] == 'o':
            shape = p[1]
            faces.setdefault(shape, [])
        elif p[0] == 'usemtl':
            mat = p[1]
        elif p[0] == 'f' and shape:
            corners = []
            for x in p[1:]:
                t = x.split('/')
                corners.append((int(t[0]) - 1, int(t[1]) - 1 if len(t) > 1 and t[1] else -1, int(t[2]) - 1 if len(t) > 2 and t[2] else -1))
            for k in range(1, len(corners) - 1):
                faces[shape].append((mat, [corners[0], corners[k], corners[k + 1]]))
    textures, tex_of = [], {}
    fills = {}  # (H119) exports/<code>/fills.txt, next to the body file written: texture -> [(x0, y0, x1, y1, row)]
    covers = []  # (H119) ... and its cover lines (below)
    cuts = {}  # (2026-12-13) ... and its cut lines: texture -> [alpha]
    fpath = os.path.join(os.path.dirname(os.path.abspath(out)), 'fills.txt')
    if os.path.exists(fpath):
        for line in open(fpath):
            q = line.split()
            if len(q) == 8 and q[0] == 'fill' and q[6] == 'from':
                fills.setdefault(q[1], []).append(tuple(int(v) for v in q[2:6]) + (int(q[7]),))
            # cover <shape> like <base shape> <x0 y0 z0 x1 y1 z1> with <texture file> <u> <v>: the shape's triangles whose middle
            # is in the box (the body file's frame: GT4's, scaled) drawn as a base part of the texture at one texel (u, v: the
            # image's, 0 at the top) in the base shape's state - GT4's body has a hole there (its own long plate went in it, a
            # shape we leave out), only its "fill the empty frame" reflection shell over it: black round HP2's narrower plate
            # cut <texture file> <alpha>: the texels of exactly that alpha (the PNG's, 0..255) made invisible. The RX-7s' tail
            # lamps (the lead 2026-12-13: "the rear lights are blacked out"): GT4 blends a smoked lens, black at alpha 179
            # (70 %), over the lamps behind it; a base part is drawn solid here, so the lamps were under solid black. Cut, the
            # lens patch shows the lamps as their texture has them; its reflection pass (another texture) still shines over them
            elif len(q) == 3 and q[0] == 'cut':
                cuts.setdefault(q[1], []).append(int(q[2]))
            elif len(q) == 14 and q[0] == 'cover' and q[2] == 'like' and q[10] == 'with':
                covers.append((q[1], q[3], [float(v) for v in q[4:10]], q[11], float(q[12]), float(q[13])))
        print(f'  fills ({fpath}): {sum(len(v) for v in fills.values())}, covers {len(covers)}')

    def process(path, src=None):
        """a texture as the game gets it (src: the same texture in another of GT4's colours - its paint mask and wrap are the
        texture's own)"""
        im = Image.open(src or path).convert('RGBA')
        # (H119, the car tester: the lead's "paint the recess body colour", the RUF 3400S) exports/<code>/fills.txt: per texture,
        # rectangles of texels that take another row's texels (GT4 draws its own long plate over a dark plate recess through
        # a callback shape we leave out; HP2's narrower plate left the recess showing black round it). Each line:
        #     fill <texture file> <x0> <y0> <x1> <y1> from <row>      (GT4's texels, x1 / y1 past the end; the same x)
        # applied to every paint's copy (src) as to colour 0's
        for f_ in fills.get(os.path.basename(path), []):
            x0, y0, x1, y1, row = f_
            for y in range(max(0, y0), min(im.height, y1)):
                for x in range(max(0, x0), min(im.width, x1)):
                    im.putpixel((x, y), im.getpixel((x, min(im.height - 1, row))))
        if cuts.get(os.path.basename(path)):
            al = set(cuts[os.path.basename(path)])
            im.putdata([(r, g, b, 0) if a in al else (r, g, b, a) for r, g, b, a in im.getdata()])
        # (the lead's R1s: the E 55's trunk and doors "very dotted"; "only for big body panels") GT4's dithered body
        # shading smoothed on its paint texels (paint_masks: the texels GT4 recolours), big textures only - the rest
        # as GT4 has it (obj_to_gt3m.dedither)
        mpath = os.path.join(dump, 'paint_masks', os.path.basename(path))
        if os.environ.get('GT_DEDITHER', '1') != '0' and im.width * im.height >= 128 * 64 and os.path.exists(mpath):
            mk = Image.open(mpath).convert('L')
            if mk.size == im.size:
                im = obj_to_gt3m.dedither(im, mk)
        # (the lead's R1: "the A pillar, B pillar ... stretched backwards to the trunk") the GS addresses a texture as
        # 2^TW x 2^TH texels: GT4's 384 x 128 window textures sit in 512 x 128 and their UVs run 0..0.75 of that.
        # Padded to the power of two (as in GS memory), GT4's UVs are kept as they are
        pw, ph = 1 << (im.width - 1).bit_length(), 1 << (im.height - 1).bit_length()
        if (pw, ph) != im.size:
            padded = Image.new('RGBA', (pw, ph), (0, 0, 0, 0))
            padded.paste(im, (0, 0))
            im = padded
        # GT4 keeps black in a texture's invisible (alpha 0) texels: filtered at our resolution, every cut-out edge (the
        # mirrors, the window frames) grew a dark stair-step fringe (the lead's viewer report, "a batch issue"). Each
        # invisible texel takes the nearest visible colour; no visible texel changes (obj_to_gt3m.bleed)
        im = obj_to_gt3m.bleed(im)
        # (the lead: the mirrors' stair steps, "same as the font issue"; "think in terms of pipeline") GT4's textures
        # are sized for 640 x 448: each goes up by UPSCALE (4 by default, GT_UPSCALE=1: as GT4 has it) with smooth
        # cut-out edges, its own wrap kept (obj_to_gt3m.upscale). UVs are unchanged (the same picture, more texels)
        rep = wraps.get(os.path.basename(path), (False, False)) if wraps is not None else (True, True)
        im = obj_to_gt3m.upscale(im, rep, UPSCALE)
        return im

    def texture(path):
        if not path or not os.path.exists(path):
            return -1
        if path not in tex_of:
            tex_of[path] = len(textures)
            textures.append((path, process(path)))
        return tex_of[path]

    # (the lead 2026-11-18: the tail lamps to match NFS's own cars - the CL55's barely reflect: measured on the E 55's lamps
    # from the lead's R1 state, factor 1 / 0.4 / 0.15 / 0.05 -> mean red 108,42,43 / 98,34,37 / 93,31,34 / 92,29,32, the
    # reflection gone below 0.15; the CL55's 58,8,14 - the rest is GT4's lighter lamp art; TAIL_REFLECT 0.1) a tail lamp part: GT4's tail
    # lamp callback shapes (on / off), and the lamp lenses under them - most GT4 cars draw those in an ordinary body shape
    # (the E 55's 0.18 in shape19): a part in the rear third (GT4's tail at +z) whose texture is mostly red (a quarter of its
    # drawn texels red-dominant, dark reds too), not a paint texture, and at least half of it inside the boxes of GT4's own
    # tail lamp shapes (one per side, 3 cm round): red trim, interiors and red bodies elsewhere left alone
    zmax = max(v[2] for v in V) if V else 0.0
    lamp = [V[vi] for nm in faces if '_tail_lamp_' in nm for m_, tri in faces[nm] for vi, ti, ni in tri]
    boxes = []
    for side in (-1, 1):
        q = [v for v in lamp if v[0] * side > 0]
        if q:
            boxes.append([min(v[i] for v in q) - 0.03 for i in range(3)] + [max(v[i] for v in q) + 0.03 for i in range(3)])
    red_of = {}

    def tail_texture(path):
        if not path or not os.path.exists(path):
            return False
        if path not in red_of:
            im = Image.open(path).convert('RGBA')
            px = [q for q in im.getdata() if q[3] > 0]
            red = sum(1 for q in px if q[0] > 50 and q[0] > 2 * q[1] and q[0] > 2 * q[2]) / max(1, len(px))
            mp = os.path.join(dump, 'paint_masks', os.path.basename(path))
            paint = 0.0
            if os.path.exists(mp):
                mk = Image.open(mp).convert('L')
                if mk.size == im.size:
                    paint = sum(1 for v, q in zip(mk.getdata(), im.getdata()) if v and q[3] > 0) / max(1, len(px))
            red_of[path] = red >= 0.25 and paint < 0.5
        return red_of[path]

    def in_lamps(vs):
        return boxes and sum(1 for x, y, z in vs if any(b[0] <= x <= b[3] and b[1] <= y <= b[4] and b[2] <= z <= b[5]
                                                         for b in boxes)) >= 0.5 * len(vs)
    tails = []
    parts = []
    skipped = []
    wing = wing_branch(order, faces)
    for name in order:
        c = cmds[name]
        ps, br = pass_of(c), branch_of(name, wing)
        if ps is None or br is None or name not in faces:
            skipped.append(name)
            continue
        st = state_of(c)
        by_mat = {}
        for m_, tri in faces[name]:
            by_mat.setdefault(m_, []).append(tri)
        for m_, tris in by_mat.items():
            md = mats.get(m_, {'tex': None, 'Ka': [1, 1, 1], 'Kd': [1, 1, 1], 'Ks': [0, 0, 0], 'Ke': [0, 0, 0]})
            tex = -1 if ps == 3 else texture(md['tex'])
            verts, idx, at = [], [], {}
            for tri in tris:
                for corner in tri:
                    if corner not in at:
                        at[corner] = len(verts)
                        verts.append(corner)
                    idx.append(at[corner])
            if len(verts) > 65535:
                sys.exit(f'{name} {m_}: too many vertices')
            # row 0's w: the part's reflectivity factor (the tail lamps: TAIL_REFLECT; 1 elsewhere)
            zc = sum(V[c_[0]][2] for c_ in verts) / max(1, len(verts))
            tail = ps in (0, 2) and (br & 12 or zc > zmax / 3 and tail_texture(md['tex']) and in_lamps([V[c_[0]] for c_ in verts]))
            if os.environ.get('GT_TAIL_DEBUG') and zc > zmax / 3 and md['tex']:
                tail_texture(md['tex'])
                vs_ = [V[c_[0]] for c_ in verts]
                inside = sum(1 for x, y, z in vs_ if any(b[0] <= x <= b[3] and b[1] <= y <= b[4] and b[2] <= z <= b[5] for b in boxes))
                print(f'  [tail?] {name} {os.path.basename(md["tex"])} pass {ps} branch {br}: red tex {red_of.get(md["tex"])}, '
                      f'{inside}/{len(vs_)} in the lamp boxes ({len(boxes)}){" -> TAIL" if tail else ""}')
            if tail:
                tails.append(f'{name}:{os.path.basename(md["tex"] or "-")}')
            ka, kd = md['Ka'], md['Kd']
            if md['tex'] is None and ps == 0:
                # (2026-12-13, "white wheel wells") an untextured part is its vertices' colour (the RX-7s' liners, floor and cabin
                # shell: black); the game draws such a part with a white texel under its material, so the material carries it
                cs = [VC[c_[0]] for c_ in verts if c_[0] < len(VC) and VC[c_[0]]]
                if cs:
                    k = [sum(c_[q] for c_ in cs) / (255.0 * len(cs)) for q in range(3)]
                    ka, kd = [a * b for a, b in zip(ka, k)], [a * b for a, b in zip(kd, k)]
            rows = ka + [TAIL_REFLECT if tail else 1.0] + kd + [1.0] + md['Ks'] + [24.0] + md['Ke'] + [0.8]
            parts.append((tex, ps, br, st, verts, idx, rows, name, m_))
    for shape_, like, box, tname, cu, cv in covers:
        path = next((md['tex'] for md in mats.values() if md['tex'] and os.path.basename(md['tex']) == tname), None)
        if shape_ not in faces or like not in cmds or not path:
            print(f'  cover {shape_} like {like} with {tname}: not found')
            continue
        VT.append((cu, 1.0 - cv))
        uv = len(VT) - 1
        verts, idx, at = [], [], {}
        for m_, tri in faces[shape_]:
            mid = [sum(V[c_[0]][k] for c_ in tri) / 3 for k in range(3)]
            if not all(box[k] <= mid[k] <= box[k + 3] for k in range(3)):
                continue
            for c_ in tri:
                key = (c_[0], uv, c_[2])
                if key not in at:
                    at[key] = len(verts)
                    verts.append(key)
                idx.append(at[key])
        md = next(md for md in mats.values() if md['tex'] == path)
        rows = md['Ka'] + [1.0] + md['Kd'] + [1.0] + md['Ks'] + [24.0] + md['Ke'] + [0.8]
        parts.append((texture(path), 0, 0, state_of(cmds[like]), verts, idx, rows, shape_ + '_cover', 'cover'))
        print(f'  cover {shape_} like {like}: {len(idx) // 3} triangles in {tname} at ({cu}, {cv})')
    if os.environ.get('GT_PART_LIST'):  # (H119) each part: its index in the file, GT4's shape, material, texture file
        for i_, p_ in enumerate(parts):
            print(f'  part {i_}: {p_[7]} {p_[8]} pass {p_[1]} branch {p_[2]} texture {p_[0]} '
                  f'{os.path.basename(textures[p_[0]][0]) if p_[0] >= 0 else "-"} ({len(p_[4])} vertices)')
    with open(out, 'wb') as f:
        f.write(b'GT3M' + struct.pack('<III', 3, len(textures), len(parts)))
        for path, im in textures:
            w, h = im.size
            rs, rt = wraps.get(os.path.basename(path), (False, False)) if wraps is not None else (True, True)
            px = bytearray(im.tobytes())
            for k in range(3, len(px), 4):
                px[k] = (px[k] * 128 + 127) // 255
            f.write(struct.pack('<HH', w | (0 if rs else 0x8000), h | (0 if rt else 0x8000)) + bytes(px))
        for tex, ps, br, st, verts, idx, rows, name, m_ in parts:
            f.write(struct.pack('<iBBHII', tex, ps, br, st, len(verts), len(idx)))
            f.write(struct.pack('<16f', *rows))
            face_n = [[0.0, 0.0, 0.0] for _ in verts]  # (for a vertex whose normal GT4 gives as NaN: its triangles' normals)
            for t in range(0, len(idx) - 2, 3):
                a_, b_, c_ = (V[verts[idx[t + k]][0]] for k in range(3))
                e1 = [b_[k] - a_[k] for k in range(3)]
                e2 = [c_[k] - a_[k] for k in range(3)]
                fn = (e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0])
                for k in range(3):
                    for q in range(3):
                        face_n[idx[t + k]][q] += fn[q]
            for j, (vi, ti, ni) in enumerate(verts):
                x, y, z = V[vi]
                nn = VN[ni] if 0 <= ni < len(VN) else (0.0, 1.0, 0.0)
                if nn is None:
                    fl = math.sqrt(sum(c * c for c in face_n[j])) or 1.0
                    nn = tuple(c / fl for c in face_n[j]) if any(face_n[j]) else (0.0, 1.0, 0.0)
                nx, ny, nz = nn
                u, v = VT[ti] if 0 <= ti < len(VT) else (0.0, 0.0)
                f.write(struct.pack('<8f4B', x, y, z, nx, ny, nz, u, 1.0 - v, *((VC[vi] if tex < 0 and vi < len(VC) and VC[vi] else (255, 255, 255)) + (255,))))
            f.write(struct.pack('<%dH' % len(idx), *idx))
        # (step 2 of the lead's order, 2026-11-19: GT4's colours) GT_PAINT_DIRS: GT4's other colours' texture dumps (gt4_paints.py:
        # the model with each colour's paint patch written in, dumped), in GT4's colour order. Paint 0 is the textures above;
        # each other paint lists the textures that differ in that colour, processed as above, zlib-compressed (the game
        # unpacks a paint when a car first wears it): "PNT1", u32 paints, per paint u32 count, then (u32 texture, u16 width,
        # u16 height, u32 compressed size, RGBA8 with the PS2's 0..0x80 alpha, compressed)
        dirs = [x for x in os.environ.get('GT_PAINT_DIRS', '').split(os.pathsep) if x]
        if dirs:
            import zlib
            f.write(b'PNT1' + struct.pack('<I', 1 + len(dirs)) + struct.pack('<I', 0))
            for dd in dirs:
                entries = []
                for ti, (path, im) in enumerate(textures):
                    alt = os.path.join(dd, os.path.basename(path))
                    if not os.path.exists(alt):
                        continue
                    if Image.open(alt).convert('RGBA').tobytes() == Image.open(path).convert('RGBA').tobytes():
                        continue
                    pim = process(path, alt)
                    px = bytearray(pim.tobytes())
                    for k in range(3, len(px), 4):
                        px[k] = (px[k] * 128 + 127) // 255
                    entries.append((ti, pim.size, zlib.compress(bytes(px), 6)))
                f.write(struct.pack('<I', len(entries)))
                for ti, (w, h), blob in entries:
                    f.write(struct.pack('<IHHI', ti, w, h, len(blob)) + blob)
            print(f'  paints: {1 + len(dirs)} ({sum(1 for _ in dirs)} beyond GT4\'s colour 0)')
    counts = [0, 0, 0, 0]
    for p_ in parts:
        counts[p_[1]] += 1
    print(f'{out}: {len(parts)} parts (base {counts[0]}, colour only {counts[1]}, alpha only {counts[2]}, reflection {counts[3]}), '
          f'{sum(len(p_[5]) for p_ in parts) // 3} triangles, {len(textures)} textures; left out: {" ".join(skipped)}')
    print(f'  tail lamps (reflectivity x {TAIL_REFLECT}): {" ".join(tails) or "none"}')


if __name__ == '__main__':
    main()

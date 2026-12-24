#!/usr/bin/env python3
"""(the lead 2026-11-19: "remove the old numberplates that some cars had", "place the new plates where the old plates sit")
GT4's own number plates on its car bodies, for the game's HP2 plates (gt3_body.cpp plate_part). GT4 keeps a car's plate art
in a texture set of its own (the dump's Textures/5.*: "RX-7", "Clio v6", "SL 55 AMG" ... - every GT4 car but the Viper
GTS-R); the parts drawn with it are the plates. Written per car, beside its pass-list body (<code>_body3.gt3m):

    exports/<code>/plates.txt:   hide <texture index>                 (in the .gt3m's texture list: its parts not drawn)
                                 plate <x y z> <nx ny nz> <half w> <half h>   (each plate: its centre, its outward facing
                                 (area-weighted), half its width across the car and its height; in the body file's frame:
                                 GT4's, +y up, the tail at +z, scaled as the body - the frame lamps.txt uses)

    gt4_plate_parts.py [code ...]   (default: every GT4 export with a pass-list body)
    gt4_plate_parts.py --gt3 <code> <texture>   a GT3 body (<code>_body_paints.gt3m, else _body.gt3m: the file the game
                                                loads) whose plate is that texture (the 911 GT3, po0001: 22, its "GT3" plates)

The texture indices are the .gt3m's: gt4_to_gtcar.py's order (each part's texture numbered when first drawn), walked the
same way here without processing a texel; checked against the file's own texture and part counts.
"""
import math
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gt4_import as g4  # noqa: E402
import gt4_lamps  # noqa: E402
import gt4_to_gtcar as gc  # noqa: E402


def dump_of(code):
    for d in (f'lod_{code}_dump', f'menu_{code}_dump'):
        p = os.path.join(g4.EXPORTS, 'gt4', code, d)
        if os.path.exists(os.path.join(p, 'model0.lod0.obj')):
            yield p


def plates(code, dump, k):
    order, cmds = gc.shape_commands(os.path.join(dump, 'model_set.yaml'))
    mats, cur = {}, None
    for line in open(os.path.join(dump, 'model0.lod0.mtl')):
        p = line.split()
        if p and p[0] == 'newmtl':
            cur = p[1]
            mats[cur] = None
        elif p and cur and p[0] == 'map_Kd':
            mats[cur] = os.path.join(dump, ' '.join(p[1:]))
    V, faces, shape, mat = [], {}, None, None
    for line in open(os.path.join(dump, 'model0.lod0.obj'), errors='ignore'):
        p = line.split()
        if not p:
            continue
        if p[0] == 'v':
            V.append(tuple(k * float(x) for x in p[1:4]))
        elif p[0] == 'o':
            shape = p[1]
            faces.setdefault(shape, [])
        elif p[0] == 'usemtl':
            mat = p[1]
        elif p[0] == 'f' and shape:
            c = [int(x.split('/')[0]) - 1 for x in p[1:]]
            for j in range(1, len(c) - 1):
                faces[shape].append((mat, (c[0], c[j], c[j + 1])))
    # gt4_to_gtcar.py's walk: its texture numbering and its parts
    tex_of, nparts, hide, tris = {}, 0, set(), []
    wing = gc.wing_branch(order, faces)
    for name in order:
        c = cmds[name]
        ps, br = gc.pass_of(c), gc.branch_of(name, wing)
        if ps is None or br is None or name not in faces:
            continue
        by_mat = {}
        for m_, tri in faces[name]:
            by_mat.setdefault(m_, []).append(tri)
        for m_, ts in by_mat.items():
            path = mats.get(m_)
            tex = -1
            if ps != 3 and path and os.path.exists(path):
                tex = tex_of.setdefault(path, len(tex_of))
            nparts += 1
            if tex >= 0 and os.path.basename(path).startswith('5.'):
                hide.add(tex)
                tris += ts
    return tex_of, nparts, hide, [[V[i] for i in t] for t in tris]


def groups(tris):
    """the plate triangles by end of the car (front -z, rear +z): centre, area-weighted outward normal, half sizes"""
    out = []
    for side in (1, -1):
        ts = [t for t in tris if sum(v[2] for v in t) * side > 0]
        if not ts:
            continue
        lo = [min(v[i] for t in ts for v in t) for i in range(3)]
        hi = [max(v[i] for t in ts for v in t) for i in range(3)]
        n = [0.0, 0.0, 0.0]
        for a, b, c in ts:
            e1 = [b[i] - a[i] for i in range(3)]
            e2 = [c[i] - a[i] for i in range(3)]
            fn = (e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0])
            sg = 1 if fn[2] * side >= 0 else -1  # (either winding: outward along the car)
            for i in range(3):
                n[i] += sg * fn[i]
        ln = math.sqrt(sum(x * x for x in n)) or 1.0
        out.append(([(lo[i] + hi[i]) / 2 for i in range(3)], [x / ln for x in n], (hi[0] - lo[0]) / 2, (hi[1] - lo[1]) / 2))
    return out


def gt3(code, tex):
    """a GT3 body file's parts drawn with texture tex: its plates (the file's own frame, as the game reads it)"""
    import struct as st
    d = os.path.join(g4.EXPORTS, code)
    path = next(os.path.join(d, f) for f in (f'{code}_body_paints.gt3m', f'{code}_body.gt3m') if os.path.exists(os.path.join(d, f)))
    b = open(path, 'rb').read()
    _, ver, nt, np_ = st.unpack_from('<4sIII', b, 0)
    at = 16
    for _i in range(nt):
        w, h = st.unpack_from('<HH', b, at)
        at += 4 + (w & 0x7FFF) * (h & 0x7FFF) * 4
    tris = []
    for _i in range(np_):
        t, _m, _r, _s, nv, ni = st.unpack_from('<iBBHII', b, at)
        at += 16 + (64 if ver == 3 else 0)
        vs = [st.unpack_from('<3f', b, at + 36 * k) for k in range(nv)]
        at += 36 * nv
        idx = st.unpack_from('<%dH' % ni, b, at)
        at += 2 * ni
        if t == tex:
            tris += [[vs[idx[k + j]] for j in range(3)] for k in range(0, ni - 2, 3)]
    gs = groups(tris)
    with open(os.path.join(d, 'plates.txt'), 'w') as f:
        f.write(f'hide {tex}\n')
        for c, n, hw, hh in gs:
            f.write('plate ' + ' '.join(f'{x:.5f}' for x in c + n) + f' {hw:.5f} {hh:.5f}\n')
    print(f'{code} ({os.path.basename(path)}): texture {tex}, {len(tris)} triangles, ' + ', '.join(
        f'plate at ({c[0]:+.3f}, {c[1]:.3f}, {c[2]:+.3f}) facing ({n[0]:+.2f}, {n[1]:+.2f}, {n[2]:+.2f}) {2 * hw:.2f} x {2 * hh:.2f}' for c, n, hw, hh in gs))


def main():
    if sys.argv[1:2] == ['--gt3']:
        return gt3(sys.argv[2], int(sys.argv[3]))
    codes = sys.argv[1:] or sorted(c for c in os.listdir(g4.EXPORTS)
                                   if os.path.exists(os.path.join(g4.EXPORTS, c, f'{c}_body3.gt3m')))
    for code in codes:
        body = os.path.join(g4.EXPORTS, code, f'{code}_body3.gt3m')
        with open(body, 'rb') as f:
            magic, ver, ntex, nparts = struct.unpack('<4sIII', f.read(16))
        try:
            k = gt4_lamps.scale_of(code)
        except Exception as e:  # noqa: BLE001
            print(f'{code}: {e}')
            continue
        done = False
        for dump in dump_of(code):
            tex_of, np_, hide, tris = plates(code, dump, k)
            if (len(tex_of), np_) != (ntex, nparts):
                continue
            gs = groups(tris)
            with open(os.path.join(g4.EXPORTS, code, 'plates.txt'), 'w') as f:
                for t in sorted(hide):
                    f.write(f'hide {t}\n')
                for c, n, hw, hh in gs:
                    f.write('plate ' + ' '.join(f'{x:.5f}' for x in c + n) + f' {hw:.5f} {hh:.5f}\n')
            print(f'{code}: textures {sorted(hide)}, ' + ', '.join(
                f'{"rear" if c[2] > 0 else "front"} plate at ({c[0]:+.3f}, {c[1]:.3f}, {c[2]:+.3f}) facing ({n[0]:+.2f}, {n[1]:+.2f}, {n[2]:+.2f}) '
                f'{2 * hw:.2f} x {2 * hh:.2f}' for c, n, hw, hh in gs) + f' ({os.path.basename(dump)})')
            done = True
            break
        if not done:
            print(f'{code}: no dump matching {body} ({ntex} textures, {nparts} parts)')


if __name__ == '__main__':
    main()

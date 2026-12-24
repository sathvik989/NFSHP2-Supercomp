"""Modern mode: the added cars' damage, lights and snow, split into the part that is ours (shipped) and the part that is
EA's or another game's (made here from the user's discs).

Damage (exports/<code>/<code>_DAMAGE.bin, read by the game's added-car path): b'NFSDMG01', u32 vertex count, a u32
BodyDamageKey per body vertex (bits 3-7 sector, 8-13 colour step, 14-19 / 20-25 / 26-31 the dent's x / y / z in the
body file's axes, signed, x 0.02 m), then b'SCUF' and a byte a vertex (the scuff layer's weight). Made in the car
viewer: "Copy dents from <vanilla car>" lays EA's authored dents of that car onto the body (interpolated over its
triangles, both cars in one box) and its scuff mesh; then the brush. Shipped: the donor's name and only the vertices
whose key or scuff differs from that copy (<code>_DAMAGE.diff); made here: the copy, from the user's disc and the added
car's body, with the diff laid on it. copy_dents() is the viewer page's copy (its copyDents, auBuild and Save dents),
number for number.

  <code>_DAMAGE.diff: b'NFSDMGD1', u32 vertex count, u8 has-scuff, u8 donor name length, the name (ASCII), u32 packed
  size, then zlib of: u32 key changes, (u32 vertex, u32 key) each, u32 scuff changes, (u32 vertex, u8 weight) each.

Lights (<code>_LIGHTS.txt, vanilla_lights/nfs_<CAR>_LIGHTS.txt): text, "on <kind> d o e n w c", "level semi v" and
"<kind> x y z" glints. A glint line he never moved holds a source lamp's place (an EA marker of the car's GEOMETRY.BIN,
or a line of the added car's lamps.txt from GT4): such a line ships as "<kind> @<n>" (the source's n-th lamp), rebuilt
here with the same formatting. Everything else (the on / off table, his moved glints) is his and ships as it is.

Snow: car_snow_auto.py lays the nose snow he painted on the GT90 onto every car. Its input car_snow_nose.npz holds his
painted grid ('his' = the viewer's automatic coat on the GT90's body + his strokes) and that coat alone ('auto'): only
the strokes are his. Shipped: car_snow_strokes.npz = the grid's place and cell ('head') and the strokes ('stroke', the
field the script derives from his - auto, computed exactly as it does), nothing of the coat.

Needs NumPy (as the source scripts). Standard library otherwise.

  python3 -m portsetup.modern.cardata split-damage <body3.gt3m> <DAMAGE.bin> <assets folder> <source tree> <out.diff>
  python3 -m portsetup.modern.cardata make-damage  <body3.gt3m> <DAMAGE.diff> <assets folder> <source tree> <out.bin>
"""
import importlib
import json
import os
import struct
import sys
import zlib

from .. import core
from ..core import Step, StepError
from . import errors

DAMAGE_INFO = 0x00034030
CELL = 0.12                      # the page's search grid
# the vanilla cars that can give dents (the car viewer's donor list: every car of the disc with a damage table)
DONORS = ('4DR_SEDAN', '4DR_SEDAN02', '911TURBO', 'AMBULANCE', 'BARCHETTA', 'BMWM5', 'BMWM5COP', 'BMWZ8', 'BUS',
          'CARRERAGT', 'CHALLENGE', 'CL55AMG', 'CLK_GTR', 'CORVETTE', 'CORVETTECOP', 'COUPE', 'CROWNVIC', 'DIABLO', 'ELISE',
          'F50', 'FIRETRUCK', 'HATCHBACK', 'HATCHBACK02', 'HOLDEN', 'JAGUAR', 'LAMBOCOP', 'MCLAREN', 'MCLARENLM', 'MINIVAN',
          'MURCIELAGO', 'MUSTANG', 'MUSTANGCOP', 'OPEL', 'PANELVAN', 'PARCELVAN', 'PICKUP', 'SPIDER', 'SUV', 'TAXI', 'TAXI02',
          'TS50', 'VANQUISH', 'VAUXHALL', 'VIPERGTS')


def np_():
    try:
        import numpy
        return numpy
    except ImportError:
        raise errors.fail('M703', 'NumPy is needed for the added cars\' damage and snow')


def scripts(source):
    """The source tree's disc readers (nfs_formats, nfs_models), without writing bytecode into it."""
    sys.dont_write_bytecode = True
    folder = os.path.join(source, 'scripts')
    if folder not in sys.path:
        sys.path.insert(0, folder)
    return importlib.import_module('nfs_formats'), importlib.import_module('nfs_models')


# ---- the body file and the donor, as the car viewer reads them
def body_file(exports, code):
    """An added car's body: <code>_body3.gt3m, else the older import's <code>_body.gt3m (as the viewer pairs the damage
    file with either), else None"""
    for end in ('_body3.gt3m', '_body.gt3m'):
        p = os.path.join(exports, code, code + end)
        if os.path.exists(p):
            return p
    return None


def body_vertices(path):
    """-> (positions float32 (n, 3), used (n,) bool): every vertex of the .gt3m (prims in order), and whether a triangle
    uses it (the page's AU.have)"""
    np = np_()
    d = open(path, 'rb').read()
    ver, ntex, nprim = struct.unpack_from('<III', d, 4)
    at = 16
    for _ in range(ntex):
        ws, hs = struct.unpack_from('<HH', d, at)
        at += 4 + (ws & 0x7FFF) * (hs & 0x7FFF) * 4
    pos, used = [], []
    for _ in range(nprim):
        _tex, mode, _role, _state, nv, ni = struct.unpack_from('<iBBHII', d, at)
        at += 16 + (64 if ver == 3 else 0)
        v = np.frombuffer(d, '<f4', nv * 9, at).reshape(nv, 9)[:, :3].copy()
        at += 36 * nv
        idx = np.frombuffer(d, '<u2', ni, at)
        at += 2 * ni
        u = np.zeros(nv, bool)
        if ver == 3 or mode != 3:
            u[idx] = True
        v[~np.isfinite(v)] = 0.0
        pos.append(v)
        used.append(u)
    return np.concatenate(pos), np.concatenate(used)


def damage_tables(nfs_formats, d):
    """solid name -> one raw key per vertex (the car viewer's damage_tables)"""
    out = {}
    for _dep, off, cid, _size in nfs_formats.walk(d):
        if cid != DAMAGE_INFO:
            continue
        b = off + 8
        name = d[b + 8:b + 40].split(b'\0')[0].decode('latin-1')
        nv, nk = struct.unpack_from('<ii', d, b + 0x44)
        keys = struct.unpack_from('<%dI' % nk, d, b + 0x54)
        per = []
        for k in keys:
            per += [k] * ((k & 7) + 1)
        out[name] = per[:nv]
    return out


def dent_donor(source, assets, name):
    """A vanilla car's dents (the car viewer's dent_donor): its LOD A body's vertices (game axes, rounded to 4 places as the
    page receives them), their keys, their box (not rounded), the triangles, the scuff mesh"""
    nfs_formats, nm = scripts(source)
    d = nfs_formats.load(os.path.join(assets, 'CARS', name, 'GEOMETRY.BIN'))
    tables = damage_tables(nfs_formats, d)
    solids = []
    for s in nm.solids(d):
        if {nm.SOLID_HDR, nm.STRIP_TABLE, nm.STRIP_DATA} <= s.keys():
            solids.append(nm.decode_solid(d, s))

    def mesh(m):
        P, tris, base = [], [], 0
        for st in m['strips']:
            P += st['pos']
            tris += [base + i for tri in st['tris'] for i in tri]
            base += len(st['pos'])
        return P, tris
    scuff = None
    for m in solids:
        if m['name'] == name + '_SCUFFS':
            P, tris = mesh(m)
            scuff = {'pos': [round(c, 4) for p in P for c in p], 'tris': tris}
    for m in solids:
        if m['name'] == name + '_A' and m['name'] in tables:
            P, tris = mesh(m)
            box = [min(p[k] for p in P) for k in range(3)] + [max(p[k] for p in P) for k in range(3)]
            return {'pos': [round(c, 4) for p in P for c in p], 'keys': tables[m['name']][:len(P)], 'box': box,
                    'tris': tris, 'scuff': scuff}
    return None


# ---- the page's copy (gt_viewer/index.html copyDents + auBuild + Save dents), on a body loaded without a damage file
def js_round(np, x):
    return np.floor(x + 0.5)


def sector_g(np, gx, gy, box):
    u = (gx - box[0]) / (box[2] - box[0])
    v = (gy - box[1]) / (box[3] - box[1])
    cu = np.minimum(7, np.maximum(0, np.trunc(u * 8))).astype(int)
    cv = np.minimum(7, np.maximum(0, np.trunc(v * 8))).astype(int)
    right = 1 - v < u
    return np.where(v < u, np.where(right, 8 - cv, 16 - cu), np.where(right, cv + 16, cu + 24))


def closest(np, q, A, B, C):
    """Ericson's closest point of triangles A B C (m, 3) to points q (k, 3): -> (distance^2 (k, m), weights (k, m, 3))"""
    q = q[:, None, :]
    ab, ac = (B - A)[None], (C - A)[None]
    ap, bp, cp = q - A[None], q - B[None], q - C[None]
    dot = lambda u, w: (u * w).sum(-1)  # noqa: E731
    d1, d2, d3, d4, d5, d6 = dot(ab, ap), dot(ac, ap), dot(ab, bp), dot(ac, bp), dot(ab, cp), dot(ac, cp)
    vc, vb, va = d1 * d4 - d3 * d2, d5 * d2 - d1 * d6, d3 * d6 - d5 * d4
    shape = d1.shape
    w = np.empty(shape + (3,))
    done = np.zeros(shape, bool)
    with np.errstate(divide='ignore', invalid='ignore'):
        def put(mask, w0, w1, w2):
            m = mask & ~done
            w[..., 0] = np.where(m, w0, w[..., 0])
            w[..., 1] = np.where(m, w1, w[..., 1])
            w[..., 2] = np.where(m, w2, w[..., 2])
            done[...] = done | m
        one, zero = np.ones(shape), np.zeros(shape)
        put((d1 <= 0) & (d2 <= 0), one, zero, zero)
        put((d3 >= 0) & (d4 <= d3), zero, one, zero)
        v = d1 / (d1 - d3)
        put((vc <= 0) & (d1 >= 0) & (d3 <= 0), 1 - v, v, zero)
        put((d6 >= 0) & (d5 <= d6), zero, zero, one)
        v = d2 / (d2 - d6)
        put((vb <= 0) & (d2 >= 0) & (d6 <= 0), 1 - v, zero, v)
        v = (d4 - d3) / ((d4 - d3) + (d5 - d6))
        put((va <= 0) & (d4 - d3 >= 0) & (d5 - d6 >= 0), zero, 1 - v, v)
        den = 1 / (va + vb + vc)
        v, ww = vb * den, vc * den
        put(np.ones(shape, bool), 1 - v - ww, v, ww)
        p = w[..., 0:1] * A[None] + w[..., 1:2] * B[None] + w[..., 2:3] * C[None]
        e = q - p
        dist = (e * e).sum(-1)
    dist = np.where(np.isfinite(w).all(-1), dist, np.inf)
    return dist, w


def copy_dents(P32, have, D, chunk=192, only=None):
    """-> (keys uint32 (n,), scuff uint8 (n,)): what Save dents writes right after "Copy dents from <donor>" on a body
    with no damage file yet"""
    np = np_()
    n = len(P32)
    P = P32.astype(np.float64)
    # auBuild: welded places (1 cm), the sectors by the game frame's box
    keyw = js_round(np, P32.astype(np.float64) * 100).astype(np.int64)
    W = np.full(n, -1, np.int64)
    first = {}
    for v in np.nonzero(have)[0]:
        k = (keyw[v, 0], keyw[v, 1], keyw[v, 2])
        W[v] = first.setdefault(k, v)
    hv = have
    P = np.where(hv[:, None], P, 0.0)        # (the page fills only the vertices a triangle uses: the rest stay at 0, sector too)
    gx, gy = -P[:, 2], -P[:, 0]
    box = [gx[hv].min(), gy[hv].min(), gx[hv].max(), gy[hv].max()]
    S = sector_g(np, gx, gy, box)
    S[hv] = S[W[hv]]
    X = np.zeros(n, np.float32)
    Y = np.zeros(n, np.float32)
    Z = np.zeros(n, np.float32)
    Dc = np.zeros(n, np.float32)
    SC = np.zeros(n, np.float32)
    # copyDents
    db = np.array(D['box'], np.float64)
    g = np.stack([-P[:, 2], -P[:, 0], P[:, 1]], 1)
    gb = np.concatenate([g[hv].min(0), g[hv].max(0)])
    span = db[3:] - db[:3]
    sc = (gb[3:] - gb[:3]) / np.where(span != 0, span, 1)
    DP = np.array(D['pos'], np.float64).reshape(-1, 3)
    TR = np.array(D['tris'], np.int64).reshape(-1, 3)
    e1, e2 = DP[TR[:, 1]] - DP[TR[:, 0]], DP[TR[:, 2]] - DP[TR[:, 0]]
    TR = TR[np.sqrt((np.cross(e1, e2) ** 2).sum(1)) >= 1e-9]
    A, B, C = DP[TR[:, 0]], DP[TR[:, 1]], DP[TR[:, 2]]
    tlo = np.floor(np.minimum(np.minimum(A, B), C) / CELL)
    thi = np.floor(np.maximum(np.maximum(A, B), C) / CELL)
    keys = np.array(D['keys'], np.int64) & 0xFFFFFFFF
    s6 = lambda x: np.where(x & 32, x - 64, x)  # noqa: E731
    dk = np.stack([s6(keys >> 14 & 63), s6(keys >> 20 & 63), s6(keys >> 26 & 63), s6(keys >> 8 & 63), keys >> 3 & 31], 1)
    leads = np.nonzero(hv & (W == np.arange(n)))[0]
    if only is not None:                     # (a donor search: only these places' leads)
        leads = np.unique(W[np.nonzero(only & hv)[0]])
    q_all = db[:3] + (g[leads] - gb[:3]) / sc
    for a in range(0, len(leads), chunk):
        q = q_all[a:a + chunk]
        cq = np.floor(q / CELL)
        seen = ((tlo[None] <= cq[:, None] + 4) & (thi[None] >= cq[:, None] - 4)).all(-1)
        dist, w = closest(np, q, A, B, C)
        dist = np.where(seen, dist, np.inf)
        t = np.argmin(dist, 1)
        ok = np.isfinite(dist[np.arange(len(q)), t])
        wt = w[np.arange(len(q)), t]
        K = dk[TR[t]]                                    # (k, 3 corners, 5 fields)
        mix = lambda c: wt[:, 0] * K[:, 0, c] + wt[:, 1] * K[:, 1, c] + wt[:, 2] * K[:, 2, c]  # noqa: E731
        Xg, Yg, Zg = mix(0) * 0.02 * sc[0], mix(1) * 0.02 * sc[1], mix(2) * 0.02 * sc[2]
        cl = lambda x: np.maximum(-0.62, np.minimum(0.62, x))  # noqa: E731
        vs = leads[a:a + chunk][ok]
        X[vs] = cl(-Yg)[ok]
        Y[vs] = cl(Zg)[ok]
        Z[vs] = cl(-Xg)[ok]
        Dc[vs] = js_round(np, mix(3))[ok]
        S[vs] = K[np.arange(len(q)), np.argmax(wt, 1), 4][ok]
    if D.get('scuff'):
        SP = np.array(D['scuff']['pos'], np.float64).reshape(-1, 3)
        ST = np.array(D['scuff']['tris'], np.int64).reshape(-1, 3)
        sA, sB, sC = SP[ST[:, 0]], SP[ST[:, 1]], SP[ST[:, 2]]
        nrm = np.cross(sB - sA, sC - sA)
        nl = np.sqrt((nrm ** 2).sum(1))
        nl = np.where(nl != 0, nl, 1)
        mx = np.maximum(np.maximum(sA, sB), sC) + 0.08
        mn = np.minimum(np.minimum(sA, sB), sC) - 0.08
        for a in range(0, len(leads), chunk * 4):
            q = q_all[a:a + chunk * 4]
            pd = np.abs(((q[:, None] - sA[None]) * nrm[None]).sum(-1)) / nl[None]
            inside = ((q[:, None] >= mn[None]) & (q[:, None] <= mx[None])).all(-1)
            bd = np.where(inside, pd, 1e9).min(1) if len(ST) else np.full(len(q), 1e9)
            SC[leads[a:a + chunk * 4]] = np.where(bd <= 0.06, 1, np.where(bd >= 0.15, 0, (0.15 - bd) / 0.09))
    # the copies of a welded place take its first copy's (auWeld and the sector loop)
    cp = np.nonzero(hv & (W != np.arange(n)))[0]
    for arr in (X, Y, Z, Dc, SC):
        arr[cp] = arr[W[cp]]
    S[cp] = S[W[cp]]
    # Save dents
    q6 = lambda x: (np.maximum(-31, np.minimum(31, js_round(np, x))).astype(np.int64)) & 63  # noqa: E731
    k = (q6(Z.astype(np.float64) / 0.02) << 26 | q6(Y.astype(np.float64) / 0.02) << 20 |
         q6(X.astype(np.float64) / 0.02) << 14 | q6(Dc.astype(np.float64)) << 8 | (S.astype(np.int64) & 31) << 3)
    scuff = js_round(np, SC.astype(np.float64) * 255).astype(np.int64)
    return (k & 0xFFFFFFFF).astype(np.uint32), np.clip(scuff, 0, 255).astype(np.uint8)


def read_damage(path):
    np = np_()
    d = open(path, 'rb').read()
    if d[:8] != b'NFSDMG01':
        raise ValueError('not a damage file')
    n, = struct.unpack_from('<I', d, 8)
    keys = np.frombuffer(d, '<u4', n, 12).copy()
    at = 12 + 4 * n
    scuff = np.frombuffer(d, 'u1', n, at + 4).copy() if d[at:at + 4] == b'SCUF' else None
    return keys, scuff


def write_damage(path, keys, scuff):
    data = b'NFSDMG01' + struct.pack('<I', len(keys)) + keys.astype('<u4').tobytes()
    if scuff is not None:
        data += b'SCUF' + scuff.astype('u1').tobytes()
    with open(path + '.tmp', 'wb') as f:
        f.write(data)
    os.replace(path + '.tmp', path)


def damage_diff(donor, copied, mine):
    """his part: the donor and the vertices where his file differs from the copy"""
    np = np_()
    ck, cs = copied
    mk, ms = mine
    kd = np.nonzero(ck != mk)[0]
    body = struct.pack('<I', len(kd)) + b''.join(struct.pack('<II', int(i), int(mk[i])) for i in kd)
    if ms is not None:
        sd = np.nonzero(cs != ms)[0]
        body += struct.pack('<I', len(sd)) + b''.join(struct.pack('<IB', int(i), int(ms[i])) for i in sd)
    else:
        body += struct.pack('<I', 0)
    packed = zlib.compress(body, 9)
    name = donor.encode('ascii')
    return (b'NFSDMGD1' + struct.pack('<IBB', len(mk), 1 if ms is not None else 0, len(name)) + name +
            struct.pack('<I', len(packed)) + packed)


def read_diff(data):
    np = np_()
    if data[:8] != b'NFSDMGD1':
        raise ValueError('not a damage difference')
    n, has_scuff, ln = struct.unpack_from('<IBB', data, 8)
    donor = data[14:14 + ln].decode('ascii')
    size, = struct.unpack_from('<I', data, 14 + ln)
    body = zlib.decompress(data[18 + ln:18 + ln + size])
    nk, = struct.unpack_from('<I', body, 0)
    kc = np.frombuffer(body, '<u4', nk * 2, 4).reshape(-1, 2) if nk else np.zeros((0, 2), np.uint32)
    at = 4 + 8 * nk
    ns, = struct.unpack_from('<I', body, at)
    raw = body[at + 4:at + 4 + 5 * ns]
    sc = [struct.unpack_from('<IB', raw, 5 * i) for i in range(ns)]
    return {'n': n, 'scuff': bool(has_scuff), 'donor': donor, 'keys': kc, 'scuffs': sc}


def apply_diff(diff, copied):
    keys, scuff = copied[0].copy(), copied[1].copy()
    if len(keys) != diff['n']:
        raise errors.fail('M704', 'the added car\'s body has %d vertices, its damage was made for %d' % (len(keys), diff['n']))
    for i, k in diff['keys']:
        keys[i] = k
    for i, s in diff['scuffs']:
        scuff[i] = s
    return keys, (scuff if diff['scuff'] else None)


def find_donor(P, have, mine, source, assets, donors=DONORS, sample=1500):
    """The donor whose copy matches his file best, tried on a sample of the body's places -> [(share, donor)] best first"""
    np = np_()
    n = len(P)
    rng = np.random.default_rng(1)
    pick = np.zeros(n, bool)
    pick[rng.choice(np.nonzero(have)[0], min(sample, int(have.sum())), replace=False)] = True
    out = []
    for name in donors:
        D = dent_donor(source, assets, name)
        if not D:
            continue
        k, _s = copy_dents(P, have, D, only=pick)
        out.append((float((k[pick] == mine[0][pick]).mean()), name))
    return sorted(out, reverse=True)


# ---- lights
def lamp_line(kind, p):
    return kind + ' ' + ' '.join('%.4f' % float(v) for v in p)


def game_lamps(source, assets, car):
    """A game car's own light places (the car viewer's game_lights): its position markers less the body's pivot, in the
    lights file's axes (right, up, back)"""
    nfs_formats, nm = scripts(source)
    kinds = {0x4AE7F96F: ('head',), 0xACEC665C: ('head',), 0x5F09C5E2: ('tail', 'brake'), 0x7EFCF06F: ('tail', 'brake'),
             0x34970013: ('tail', 'brake'), 0x944E5339: ('reverse',), 0xBEA9AEE6: ('reverse',)}
    path = os.path.join(assets, 'CARS', car, 'GEOMETRY.BIN')
    if not os.path.exists(path):
        return []
    d, out, pivot = nfs_formats.load(path), [], (0.0, 0.0, 0.0)
    for s in nm.solids(d):
        if nm.SOLID_HDR in s:
            h = nm.aligned(s[nm.SOLID_HDR][0])
            if d[h + 0x10:h + 0x28].split(b'\0')[0].decode('latin-1') == car + '_A':
                pivot = struct.unpack_from('<3f', d, h + 0x90)
    for _dep, off, cid, size in nfs_formats.walk(d):
        if cid == 0x34013:
            for i in range(8, size - 0x1F, 0x20):
                x, y, z = (v - o for v, o in zip(struct.unpack_from('<3f', d, off + 8 + i + 16), pivot))
                for kind in kinds.get(struct.unpack_from('<I', d, off + 8 + i + 8)[0], ()):
                    out.append((kind, [round(-y, 5), round(z, 5), round(-x, 5)]))
    return out


def file_lamps(path):
    """An added car's lamp table (lamps.txt, made from GT4's lamp table by the cars step): head / tail / brake places"""
    out = []
    if os.path.exists(path):
        for w in (line.split() for line in open(path)):
            if len(w) == 4 and w[0] in ('head', 'tail', 'brake'):
                out.append((w[0], [float(v) for v in w[1:]]))
    return out


def split_lights(text, table):
    """his lights file -> its recipe: a glint line equal to a source lamp's (as the page writes it) becomes '<kind> @<n>'"""
    places = [lamp_line('', p)[1:] for _k, p in table]
    out = []
    for line in text.split('\n'):
        w = line.split(' ', 1)
        if len(w) == 2 and w[0] not in ('on', 'level') and w[1] in places:
            out.append('%s @%d' % (w[0], places.index(w[1])))
        else:
            out.append(line)
    return '\n'.join(out)


def make_lights(recipe, table):
    out = []
    for line in recipe.split('\n'):
        w = line.split(' ')
        if len(w) == 2 and w[1].startswith('@'):
            i = int(w[1][1:])
            if i >= len(table):
                raise errors.fail('M704', 'a light refers to lamp %d of a table of %d' % (i, len(table)))
            line = lamp_line(w[0], table[i][1])
        out.append(line)
    return '\n'.join(out)


# ---- snow
def snow_strokes(npz_path):
    """car_snow_nose.npz -> (head, stroke): his strokes alone, computed as car_snow_auto.py does (float32)"""
    np = np_()
    z = np.load(npz_path)
    his, auto = (z[k].reshape(40, 56, 128).astype(np.float32) for k in ('his', 'auto'))
    d = his - auto
    stroke = his * np.clip(d / 30, 0, 1)
    for j in range(56):
        for i in range(128):
            nz = np.nonzero(d[:, j, i] > 30)[0]
            if len(nz):
                b = nz[0]
                stroke[:b, j, i] = np.where(auto[:b, j, i] > 60, np.maximum(stroke[:b, j, i], stroke[b:b + 4, j, i].max()),
                                            stroke[:b, j, i])
    return z['head'], stroke


def write_strokes(path, head, stroke):
    np = np_()
    np.savez_compressed(path, head=head, stroke=stroke)


# ---- the car viewer's automatic coat (its Snow tab, snAuto / snGame / snBox), for a painted snow file rebuilt here:
# the coat laid on the added car's own body, then his painted cells (<code>_SNOW.diff) over it
SNOW_GRID = (128, 56, 40)
SNOW_BACK = {'po0001', 'pg0003', 'nm0007', 'vw0025', 'ma0093', 'mn0004', 'ty0139', 'mn0005'}  # (files facing the other way)


def body_parts(path):
    """-> [(pass, triangles float64 (m, 3, 3) in the file's axes, index order)] of a .gt3m as the viewer gets them
    (gt3m_car: a non-finite number reads 0; versions 1 / 2: mode 3 left out, pass 1 for mode 2)"""
    np = np_()
    d = open(path, 'rb').read()
    ver, ntex, nprim = struct.unpack_from('<III', d, 4)
    at = 16
    for _ in range(ntex):
        ws, hs = struct.unpack_from('<HH', d, at)
        at += 4 + (ws & 0x7FFF) * (hs & 0x7FFF) * 4
    out = []
    for _ in range(nprim):
        _tex, mode, _role, _state, nv, ni = struct.unpack_from('<iBBHII', d, at)
        at += 16 + (64 if ver == 3 else 0)
        v = np.frombuffer(d, '<f4', nv * 9, at).reshape(nv, 9)[:, :3].astype(np.float64)
        at += 36 * nv
        idx = np.frombuffer(d, '<u2', ni, at).astype(np.int64)
        at += 2 * ni
        if ver != 3 and mode == 3:
            continue
        v[~np.isfinite(v)] = 0.0
        out.append((mode if ver == 3 else (1 if mode == 2 else 0), v[idx[:len(idx) // 3 * 3]].reshape(-1, 3, 3)))
    return out


def js_hypot(*xs):
    """V8's Math.hypot: scaled by the largest, squares summed with Kahan's compensation"""
    import math
    xs = [abs(float(x)) for x in xs]
    mx = max(xs)
    if mx == 0:
        return 0.0
    total = comp = 0.0
    for x in xs:
        n = x / mx
        summand = n * n - comp
        pre = total + summand
        comp = (pre - total) - summand
        total = pre
    return math.sqrt(total) * mx


def _f32(x):
    return struct.unpack('<f', struct.pack('<f', x))[0]


def page_coat(path, code=''):
    """-> (lo, cell, grid uint8 (40, 56, 128)): the Snow tab's automatic coat of a body (snAuto), number for number:
    the box of the body (canonical forward, left, up = -z, -x, y), each pass-0 face sampled, the shader's weight
    (snGame) per sample summed by area into float32 cells in the page's order, spread four rounds, x 255 rounded"""
    np = np_()
    parts = body_parts(path)
    canon = lambda t: np.stack([-t[..., 2], -t[..., 0], t[..., 1]], -1)  # noqa: E731
    allp = np.concatenate([canon(t).reshape(-1, 3) for _p, t in parts])
    lo, hi = allp.min(0), allp.max(0)
    N = np.array(SNOW_GRID)
    slo = lo - 0.04
    cell = (hi + 0.04 - slo) / (N - 1)
    size = hi - lo
    step = cell.min() * 0.6
    back = code in SNOW_BACK

    def fract(x):
        return x - np.floor(x)

    def hsh(x, y):
        return fract(np.sin(x * 127.1 + y * 311.7) * 43758.5453)

    def sstep(a, b, x):
        t = np.clip((x - a) / (b - a), 0, 1)
        return t * t * (3 - 2 * t)

    def noise(x, y):
        i, j = np.floor(x), np.floor(y)
        f, g = x - i, y - j
        w, h = f * f * (3 - 2 * f), g * g * (3 - 2 * g)
        return (hsh(i, j) * (1 - w) + hsh(i + 1, j) * w) * (1 - h) + (hsh(i, j + 1) * (1 - w) + hsh(i + 1, j + 1) * w) * h

    def game(x, y, z, up):
        y = np.abs(y)
        patch = (noise(x * 2.3, y * 2.3) + noise(y * 2.3 + 7.1, z * 2.3 + 3.3) + noise(x * 2.3 + 1.7, z * 2.3 + 9.2)) / 3
        h, along = (z - lo[2]) / size[2], (x - lo[0]) / size[0]
        across = np.minimum(1, y / max(0.5 * size[1], 0.1))
        tail = 0.364 - 0.07 * across * across + 0.013 * np.sin(across * 9) + 0.008 * np.sin(across * 23 + 1.3)
        s = sstep(0.03, 0.34, along)
        line = tail * (1 - s) + 0.12 * s + (patch - 0.5) * 0.035
        t = np.clip(h / np.maximum(line, 0.05), 0, 1)
        rear = 1 - along
        return np.maximum((1 - sstep(line - 0.035, line + 0.035, h)) * 0.94 * (1 - 0.6 * t),
                          sstep(0.70, 0.93, up) * sstep(0.38, 0.62, patch + 0.18 * rear) * (0.20 + 0.22 * rear))

    cells, kws, ws = [], [], []
    for ps, tris in parts:
        if ps != 0:
            continue
        T = canon(tris)
        for A, B, C in T:
            e, f = B - A, C - A
            nx, ny, nz = e[1] * f[2] - e[2] * f[1], e[2] * f[0] - e[0] * f[2], e[0] * f[1] - e[1] * f[0]
            ln = js_hypot(nx, ny, nz)
            if not ln > 1e-9:
                continue
            up = abs(nz) / ln
            m = int(min(200, max(1, np.ceil(max(js_hypot(*e), js_hypot(*f), js_hypot(*(e - f))) / step))))
            w = ln / (m * m)
            ii, jj = np.meshgrid(np.arange(m), np.arange(m), indexing='ij')
            keep = (ii + jj) < m
            u, v = (ii[keep] + 1 / 3) / m, (jj[keep] + 1 / 3) / m            # (i outer, j inner: the page's order)
            q = A + e * u[:, None] + f * v[:, None]
            k = game(lo[0] + hi[0] - q[:, 0] if back else q[:, 0], q[:, 1], q[:, 2], up)
            g = np.clip(np.floor((q - slo) / cell + 0.5), 0, N - 1).astype(np.int64)
            cells.append(g[:, 0] + N[0] * (g[:, 1] + N[1] * g[:, 2]))
            kws.append(k * w)
            ws.append(np.full(len(k), w))
    n = int(N.prod())
    sm, wt = [0.0] * n, [0.0] * n
    for c_, kw_, w_ in zip(cells, kws, ws):                 # (Float32Array sums: rounded after every add)
        for c, kw, w in zip(c_.tolist(), kw_.tolist(), w_.tolist()):
            sm[c] = _f32(sm[c] + kw)
            wt[c] = _f32(wt[c] + w)
    sm = np.array(sm, np.float64)
    wt = np.array(wt, np.float64)
    have = wt > 0
    sm[have] = (sm[have] / wt[have]).astype(np.float32)
    sm = sm.astype(np.float32).reshape(N[2], N[1], N[0])
    have = have.reshape(N[2], N[1], N[0])
    for _ in range(4):
        a = np.pad(np.where(have, sm.astype(np.float64), 0.0), 1)
        b = np.pad(have.astype(np.float64), 1)
        A = np.zeros(sm.shape)
        B = np.zeros(sm.shape)
        for dk in (-1, 0, 1):
            for dj in (-1, 0, 1):
                for di in (-1, 0, 1):
                    A += a[1 + dk:1 + dk + N[2], 1 + dj:1 + dj + N[1], 1 + di:1 + di + N[0]]
                    B += b[1 + dk:1 + dk + N[2], 1 + dj:1 + dj + N[1], 1 + di:1 + di + N[0]]
        new = ~have & (B > 0)
        sm = np.where(new, (A / np.maximum(B, 1)).astype(np.float32), sm)
        have = have | new
    grid = np.floor(np.clip(sm.astype(np.float64), 0, 1) * 255 + 0.5).astype(np.uint8)
    return slo, cell, grid


def snow_file(lo, cell, grid):
    """b'NFSSNOW1', 3 u32 cells, 3 f32 the first cell's place, 3 f32 a cell's sides, a byte a cell (along first)"""
    return b'NFSSNOW1' + struct.pack('<3I6f', *SNOW_GRID, *lo, *cell) + grid.astype('u1').tobytes()


def snow_diff(coat, mine):
    """his painted cells over the coat: b'NFSSNWD1', u32 cells, then zlib of u32 changes, (u32 cell, u8 value) each"""
    np = np_()
    a, b = np.frombuffer(coat, 'u1', offset=44), np.frombuffer(mine, 'u1', offset=44)
    if coat[:44] != mine[:44]:
        raise errors.fail('M704', 'the snow grid\'s place or size differs from the coat\'s')
    idx = np.nonzero(a != b)[0]
    body = struct.pack('<I', len(idx)) + b''.join(struct.pack('<IB', int(i), int(b[i])) for i in idx)
    return b'NFSSNWD1' + struct.pack('<I', len(a)) + zlib.compress(body, 9)


def apply_snow_diff(coat, diff):
    if diff[:8] != b'NFSSNWD1':
        raise ValueError('not a snow difference')
    n, = struct.unpack_from('<I', diff, 8)
    if len(coat) != 44 + n:
        raise errors.fail('M704', 'the snow grid has %d cells, his snow was painted on %d' % (len(coat) - 44, n))
    body = zlib.decompress(diff[12:])
    k, = struct.unpack_from('<I', body, 0)
    out = bytearray(coat)
    for j in range(k):
        i, v = struct.unpack_from('<IB', body, 4 + 5 * j)
        out[44 + i] = v
    return bytes(out)


# ---- the step: rebuild every shipped recipe into the exports folder
class CarData(Step):
    """The added cars' damage, lights and snow recipes made into files (needs the added cars' bodies: the cars step)."""
    name = 'Make the added cars\' damage and lights (Modern mode)'

    def run(self, cfg, log, progress, cancelled):
        if core.in_scripts_python(self, cfg, log, progress, cancelled):   # (numpy: the scripts' Python, 2026-12-25)
            return
        from . import cars, layout
        cars.use_tools_python(cfg)
        exports = layout.exports(cfg)
        shipped = layout.shipped(cfg, 'cardata')
        assets = layout.work(cfg, 'nfs_assets')
        d = cfg.disc('main')
        if not d:
            raise StepError('D101')
        need = sorted({'CARS\\%s\\GEOMETRY.BIN' % c for c in DONORS})
        from .nfsdisc import Archive
        arc = Archive(d.path)
        for path in need:
            if not os.path.exists(os.path.join(assets, *path.split('\\'))):
                arc.extract(path, assets)
        jobs = sorted(os.listdir(shipped)) if os.path.isdir(shipped) else []
        for i, name in enumerate(jobs):
            if cancelled():
                raise StepError('S000')
            src = os.path.join(shipped, name)
            if name.endswith('_DAMAGE.diff'):
                code = name[:-len('_DAMAGE.diff')]
                body = body_file(exports, code)
                if not body:
                    log('damage: %s skipped (the added car is not made)' % code)
                    continue
                diff = read_diff(open(src, 'rb').read())
                P, have = body_vertices(body)
                copied = copy_dents(P, have, dent_donor(cfg.source, assets, diff['donor']))
                write_damage(os.path.join(exports, code, code + '_DAMAGE.bin'), *apply_diff(diff, copied))
                log('damage: %s from %s, %d of his changes' % (code, diff['donor'], len(diff['keys'])))
            elif name.endswith('_LIGHTS.recipe'):
                code = name[:-len('_LIGHTS.recipe')]
                if code.startswith('nfs_'):
                    table, folder = game_lamps(cfg.source, assets, code[4:]), os.path.join(exports, 'vanilla_lights')
                else:
                    table, folder = file_lamps(os.path.join(exports, code, 'lamps.txt')), os.path.join(exports, code)
                    if not os.path.isdir(folder):
                        log('lights: %s skipped (the added car is not made)' % code)
                        continue
                os.makedirs(folder, exist_ok=True)
                with open(os.path.join(folder, code + '_LIGHTS.txt'), 'w') as f:
                    f.write(make_lights(open(src).read(), table))
            elif name.endswith('_SNOW.diff'):                  # his painted snow: the viewer's coat + his cells
                code = name[:-len('_SNOW.diff')]
                body = body_file(exports, code)
                if not body:
                    log('snow: %s skipped (the added car is not made)' % code)
                    continue
                coat = snow_file(*page_coat(body, code))
                data = apply_snow_diff(coat, open(src, 'rb').read())
                dest = os.path.join(exports, code, code + '_SNOW.bin')
                with open(dest + '.tmp', 'wb') as f:
                    f.write(data)
                os.replace(dest + '.tmp', dest)
                log('snow: %s, his painted snow over the automatic coat' % code)
            progress((i + 1) / max(1, len(jobs)))
        with open(os.path.join(exports, '.cardata_done'), 'w') as f:
            f.write(self.stamp(cfg))

    def stamp(self, cfg):
        """What the damage / lights / snow are made from: the shipped recipes and the made cars (their steps' stamps)."""
        import hashlib
        from . import layout
        h = hashlib.sha256(b'cardata 1')
        shipped = layout.shipped(cfg, 'cardata')
        for name in sorted(os.listdir(shipped)) if os.path.isdir(shipped) else []:
            with open(os.path.join(shipped, name), 'rb') as f:
                h.update(name.encode() + b'\0' + f.read())
        for mark in ('.cars_done', '.hand_done', '.edits_done'):
            try:
                with open(os.path.join(layout.exports(cfg), mark), 'rb') as f:
                    h.update(mark.encode() + f.read())
            except OSError:
                pass
        return h.hexdigest()

    def done(self, cfg):
        # (2026-12-23: it ran again on every resume, ~40 s) made once for these recipes and cars
        from . import layout
        try:
            with open(os.path.join(layout.exports(cfg), '.cardata_done')) as f:
                return f.read().strip() == self.stamp(cfg)
        except OSError:
            return False


def main(argv):
    if len(argv) == 6 and argv[0] in ('split-damage', 'make-damage'):
        body, path, assets, source, out = argv[1:]
        P, have = body_vertices(body)
        if argv[0] == 'split-damage':
            mine = read_damage(path)
            best = find_donor(P, have, mine, source, assets)
            donor = best[0][1]
            copied = copy_dents(P, have, dent_donor(source, assets, donor))
            data = damage_diff(donor, copied, mine)
            open(out, 'wb').write(data)
            print(json.dumps({'donor': donor, 'top': best[:3], 'vertices': len(P), 'diff_bytes': len(data),
                              'keys_changed': int((copied[0] != mine[0]).sum()),
                              'scuff_changed': int((copied[1] != mine[1]).sum()) if mine[1] is not None else 0}))
        else:
            diff = read_diff(open(path, 'rb').read())
            copied = copy_dents(P, have, dent_donor(source, assets, diff['donor']))
            write_damage(out, *apply_diff(diff, copied))
        return
    sys.exit(__doc__)


if __name__ == '__main__':
    main(sys.argv[1:])

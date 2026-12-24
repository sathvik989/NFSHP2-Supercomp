#!/usr/bin/env python3
# The automatic snow of every car (the lead 2026-12-17: "even my strokes are supposed to be automatic"): the shader's own coat (gpu_renderer.cpp car_snow) and over it the nose
# snow he painted on the GT90 (scripts/data/car_snow_nose.npz), laid on each car's own surface -> exports/auto_snow/<code>_SNOW.bin. The game (native/car_snow.cpp) and the car viewer's
# Snow tab take a car's own painted file first, this one else. Again after a new car: scripts/car_snow_auto.py [codes ..] (under ulimit -v 3500000; some 10 s a car)
import sys, os, struct, base64
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import numpy as np, gt_viewer as g
HERE = os.path.dirname(os.path.abspath(__file__)); N = (128, 56, 40)
OUT = os.path.join(g.EXPORTS, 'auto_snow'); only = [a for a in sys.argv[1:] if a[0] != '-']
BACK = {'po0001', 'pg0003', 'nm0007', 'vw0025', 'ma0093', 'mn0004', 'ty0139', 'mn0005'}
def qdot(q, src):
    # q @ src.T one column at a time, in a fixed order (the release's setup, 2026-12-23: a matrix product goes through the
    # machine's BLAS, whose rounding differs between computers; this gives the same snow on every one)
    out = np.zeros((len(q), len(src)), np.float32)
    for k in range(q.shape[1]): out += q[:, k:k + 1] * src[None, :, k]
    return out
def fract(x): return x - np.floor(x)
def hash2(x, y): return fract(np.sin(x * 127.1 + y * 311.7) * 43758.5453)
def noise(x, y):
    i, j = np.floor(x), np.floor(y); f, h = x - i, y - j; f, h = f * f * (3 - 2 * f), h * h * (3 - 2 * h)
    return (hash2(i, j) * (1 - f) + hash2(i + 1, j) * f) * (1 - h) + (hash2(i, j + 1) * (1 - f) + hash2(i + 1, j + 1) * f) * h
def step(a, b, x): t = np.clip((x - a) / (b - a), 0, 1); return t * t * (3 - 2 * t)
def coat(p, up, lo, size, back):
    """the shader's own coat (gpu_renderer.cpp car_snow) at places of the body, 0 .. 1"""
    x, y, z = p[:, 0].astype(float), np.abs(p[:, 1]).astype(float), p[:, 2].astype(float)
    if back: x = 2 * lo[0] + size[0] - x
    patch = (noise(x * 2.3, y * 2.3) + noise(y * 2.3 + 7.1, z * 2.3 + 3.3) + noise(x * 2.3 + 1.7, z * 2.3 + 9.2)) / 3
    h, along, across = (z - lo[2]) / size[2], (x - lo[0]) / size[0], np.minimum(1, y / max(0.5 * size[1], 0.1)); s = step(0.03, 0.34, along)
    line = (0.364 - 0.07 * across ** 2 + 0.013 * np.sin(across * 9) + 0.008 * np.sin(across * 23 + 1.3)) * (1 - s) + 0.12 * s + (patch - 0.5) * 0.035
    k = (1 - step(line - 0.035, line + 0.035, h)) * 0.94 * (1 - 0.6 * np.clip(h / np.maximum(line, 0.05), 0, 1)); rear = 1 - along
    return np.maximum(k, step(0.70, 0.93, up) * step(0.38, 0.62, patch + 0.18 * rear) * (0.20 + 0.22 * rear))
def to_grid(p, v, w, base, cell, rounds=4):
    """samples on the surface into the grid, spread a few cells off it"""
    at = np.clip(np.round((p - base) / cell), 0, np.array(N) - 1).astype(int); k = at[:, 0] + 128 * (at[:, 1] + 56 * at[:, 2]); W = np.bincount(k, w, 128 * 56 * 40)
    S = np.where(W > 0, np.bincount(k, v * w, 128 * 56 * 40) / np.maximum(W, 1e-12), 0).reshape(40, 56, 128); W = (W > 0).reshape(40, 56, 128)
    for _ in range(rounds):
        a, b = np.pad(S * W, 1), np.pad(W.astype(float), 1)
        for ax in range(3): a = a + np.roll(a, 1, ax) + np.roll(a, -1, ax); b = b + np.roll(b, 1, ax) + np.roll(b, -1, ax)
        a, b = a[1:-1, 1:-1, 1:-1], b[1:-1, 1:-1, 1:-1]; new = ~W & (b > 0.5); S = np.where(new, a / np.maximum(b, 1), S); W = W | new
    return S
def surface(data, nfs, step, back=False, whole=False):
    """(box lo, hi, points, normals) of what wears the coat; forward, left, up"""
    P, lo, hi = [], np.full(3, 1e9), np.full(3, -1e9)
    for p in data['parts']:
        body = (p.get('solid') or '').endswith('_A') if nfs else True
        if p.get('hide') or not body or not p['pos']: continue
        v = np.asarray(p['pos'], np.float32).reshape(-1, 3); v = np.stack([v[:, 0], -v[:, 2], v[:, 1]], 1) if nfs else np.stack([-v[:, 2], -v[:, 0], v[:, 1]], 1)
        lo, hi = np.minimum(lo, v.min(0)), np.maximum(hi, v.max(0))
        if (p.get('refl') if nfs else p['pass'] == 0 if whole else p['pass'] <= 2): P.append(v.reshape(-1, 3, 3))
    T = np.concatenate(P); e, f = T[:, 1] - T[:, 0], T[:, 2] - T[:, 0]; n = np.cross(e, f); l = np.linalg.norm(n, axis=1); ok = l > 1e-8; T, e, f, n, l = T[ok], e[ok], f[ok], n[ok], l[ok]
    n = n / l[:, None]; area = l; front = T[:, :, 0].max(1) > lo[0] + 0.55 * (hi[0] - lo[0]) if not back else T[:, :, 0].min(1) < lo[0] + 0.45 * (hi[0] - lo[0]); front = front | whole; T, e, f, n, area = T[front], e[front], f[front], n[front], area[front]
    m = np.clip(np.ceil(np.maximum(np.linalg.norm(e, axis=1), np.linalg.norm(f, axis=1)) / step), 1, 120).astype(int); pts, nr, ws = [], [], []
    for k in np.unique(m):
        s = m == k; i, j = np.meshgrid(np.arange(k), np.arange(k)); w = (i + j) < k; u, v = (i[w] + 1 / 3) / k, (j[w] + 1 / 3) / k
        q = T[s][:, 0, None] + e[s][:, None] * u[None, :, None] + f[s][:, None] * v[None, :, None]; pts.append(q.reshape(-1, 3)); nr.append(np.repeat(n[s], len(u), 0)); ws.append(np.repeat(area[s] / k ** 2, len(u)))
    return (lo, hi, np.concatenate(pts), np.concatenate(nr)) + ((np.concatenate(ws),) if whole else ())
def thin(p, n, cell, *more):  # one sample a small cube and way it faces
    k = np.concatenate([np.floor(p / cell), np.round(n * 1.5)], 1).astype(np.int32); _, i = np.unique(k, axis=0, return_index=True); return (p[i], n[i]) + tuple(x[i] for x in more)
z = np.load(os.path.join(HERE, 'data', 'car_snow_nose.npz')); L, C = z['head'][:3], z['head'][3:]; his, auto = (z[k].reshape(40, 56, 128).astype(np.float32) for k in ('his', 'auto'))
d = his - auto; stroke = his * np.clip(d / 30, 0, 1)
for j in range(56):  # (under a stroke, where the automatic coat was already as thick: his brush there cannot be told from it - the stroke carried on down)
    for i in range(128):
        z = np.nonzero(d[:, j, i] > 30)[0]
        if len(z): b = z[0]; stroke[:b, j, i] = np.where(auto[:b, j, i] > 60, np.maximum(stroke[:b, j, i], stroke[b:b + 4, j, i].max()), stroke[:b, j, i])
glo, ghi, sp, sn = surface(g.car('new', 'gt90')[0], False, 0.03); size = ghi - glo
def look(S, at):  # the grid straight between its cells
    q = np.clip((at - L) / C, 0, np.array(N) - 1.001); c = q.astype(int); f = q - c; r = 0
    for o in range(8):
        b = np.array([o & 1, o >> 1 & 1, o >> 2]); w = np.prod(np.where(b, f, 1 - f), 1); i = c + b; r = r + w * S[i[:, 2], i[:, 1], i[:, 0]]
    return r
sp, sn = thin(sp, sn, 0.04); val = look(stroke, sp); src = np.concatenate([(sp - glo) / size * np.array([4.4, 1.9, 1.15]), np.abs(sn) * 0.25], 1).astype(np.float32); s2 = (src ** 2).sum(1)
print('strokes: cells', int((stroke > 20).sum()), 'surface samples', len(src), 'snowy', int((val > 20).sum()), flush=True)
done, skipped, seen = [], [], set(); os.makedirs(OUT, exist_ok=True)
for c in g.garage():
    code = c['code']; of = g.snow_code(code)
    if of is None or (of.startswith('nfs_') and of != code) or (only and code not in only): continue
    if of in seen: continue
    seen.add(of)
    nfs = code.startswith('nfs_')
    try:
        got = g.car('game' if nfs else c.get('src', 'new'), code)
        if not got or not got[0]['parts']: skipped.append(code + ' (no body)'); continue
        back = code in BACK; lo, hi, p, n = surface(got[0], nfs, 0.02, back); _, _, ap, an, aw = surface(got[0], nfs, 0.6 * float(((hi - lo + 0.08) / (np.array(N) - 1)).min()), back, True)
    except Exception as e: skipped.append(f'{code} ({e!r})'); continue
    finally: g._cache.clear(); g._paints.clear()
    base = lo - 0.04; cell = (hi + 0.04 - base) / (np.array(N) - 1); p, n = thin(p, n, float(cell.min()) * 0.9)
    rel = (p - lo) / (hi - lo)
    if code in BACK: rel[:, :2] = 1 - rel[:, :2]  # (its file faces the other way: the strokes turned round with it)
    t = np.concatenate([rel * np.array([4.4, 1.9, 1.15]), np.abs(n) * 0.25], 1).astype(np.float32); v = np.zeros(len(t))
    for a in range(0, len(t), 2000):
        q = t[a:a + 2000]; D = (q ** 2).sum(1)[:, None] + s2[None] - 2 * qdot(q, src); i = np.argpartition(D, 6, 1)[:, :6]; w = 1 / (np.take_along_axis(D, i, 1).clip(0) + 4e-4); v[a:a + 2000] = (val[i] * w).sum(1) / w.sum(1)
    S = to_grid(p, v, np.ones(len(p)), base, cell); S[S < 6] = 0; A = to_grid(ap, coat(ap, np.abs(an[:, 2]), lo, hi - lo, back), aw, base, cell) * 255
    if code == 'gt90': print('against the viewer: the coat differs by', round(float(np.abs(np.round(A) - auto).mean()), 2), 'of 255 a cell; more than 20 in', int((np.abs(A - auto) > 20).sum()), 'cells')
    out = np.round(np.clip(np.maximum(S, A), 0, 255)).astype(np.uint8); f = os.path.join(OUT, of + '_SNOW.bin')
    with open(f + '.new', 'wb') as o: o.write(b'NFSSNOW1' + struct.pack('<3I6f', *N, *base, *cell) + out.tobytes())
    os.replace(f + '.new', f); done.append(f'{of}:{int((out > 20).sum())}')
print(len(done), 'cars', ' '.join(done)); print('skipped', skipped)

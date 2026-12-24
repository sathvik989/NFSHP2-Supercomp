"""The added cars' edits: what the development build's car files have that the setup's own import of them does not.

Our cars were made over five weeks by the car scripts of each day, then edited (plates, exhausts, the 400R's exhaust trim,
the W12's hand body ...); today's scripts make each car as they work now. The edits carry the difference, per file, so the
setup's import of the player's discs ends in the development build's files byte for byte (the lead 2026-12-23: "copy our
edits we made into a file, then tell the installer to use these bits of data and do these sets of operations on it"):

  <c>_body*.gt3m   by part: vertex colours, part headers / material rows, index lists and vertex counts are ours;
                   positions and texture pictures stay the disc's (a texture or vertex change is kept as a packed
                   difference against the setup's own file, never the picture itself)
  *.txt, *.json    our own settings (plates, exhausts, fills): the whole file
  anything else    a packed difference against the setup's own file
  a file only the setup makes and we do not: removed

Every edit names the SHA-256 of the file it was made against; applied to any other file it stops (M727) rather than write
a wrong car.

  python -m portsetup.modern.car_edits make <setup's exports> <our exports> <out folder>
  python -m portsetup.modern.car_edits apply <setup's exports> <edits folder>
"""
import hashlib
import json
import os
import struct
import sys
import zlib

MANIFEST = 'edits.json'
# the files the game reads from a car's folder (the comparison of 2026-12-23: everything else in it is the scripts' work)
SKIP = ('.before', '.table', '.png', 'import.txt', '.log', '_DAMAGE', '_LIGHTS', '_SNOW')
TEXT = ('.txt', '.json')


def sha(data):
    return hashlib.sha256(data).hexdigest()


def pack(data):
    return zlib.compress(data, 9).hex()


def unpack(text):
    return zlib.decompress(bytes.fromhex(text))


def xor(a, b):
    n = max(len(a), len(b))
    a, b = a.ljust(n, b'\0'), b.ljust(n, b'\0')
    return (int.from_bytes(a, 'little') ^ int.from_bytes(b, 'little')).to_bytes(n, 'little')


def parse(b):
    """A .gt3m's (version, [(texture offset, size)], [(part offset, header size, vertices, indices)], end of parts)."""
    ver, ntex, count = struct.unpack_from('<III', b, 4)
    o, tex = 16, []
    for _ in range(ntex):
        w, h = struct.unpack_from('<HH', b, o)
        n = 4 + (w & 0x7FFF) * (h & 0x7FFF) * 4
        tex.append((o, n))
        o += n
    hdr = 80 if ver == 3 else 16
    parts = []
    for _ in range(count):
        nv, ni = struct.unpack_from('<II', b, o + 8)
        parts.append((o, hdr, nv, ni))
        o += hdr + 36 * nv + 2 * ni
    return ver, tex, parts, o


def strip_colour(v):
    return b''.join(v[i:i + 32] for i in range(0, len(v), 36))


def make_gt3m(A, B):
    """The edit turning the setup's body A into ours, B; None when the two do not share their textures and parts."""
    pa, pb = parse(A), parse(B)
    if len(pa[1]) != len(pb[1]) or len(pa[2]) != len(pb[2]):
        return None
    rec = {'kind': 'gt3m', 'head': B[:16].hex(), 'tex': [], 'parts': [], 'tail': None}
    for (oa, na), (ob, nb) in zip(pa[1], pb[1]):
        d = xor(A[oa:oa + na], B[ob:ob + nb])
        rec['tex'].append(None if not any(d) else [nb, pack(d)])
    for (oa, ha, nva, nia), (ob, hb, nvb, nib) in zip(pa[2], pb[2]):
        e = {}
        if A[oa:oa + ha] != B[ob:ob + hb]:
            e['h'] = B[ob:ob + hb].hex()
        va, vb = A[oa + ha:oa + ha + 36 * nva], B[ob + hb:ob + hb + 36 * nvb]
        if nva == nvb:
            if va != vb:
                e['c'] = pack(b''.join(vb[i + 32:i + 36] for i in range(0, len(vb), 36)))
                rest = xor(strip_colour(va), strip_colour(vb))
                if any(rest):
                    e['vx'] = pack(rest)
        else:
            e['nv'] = nvb
            e['vd'] = pack(xor(va, vb))
        ia = A[oa + ha + 36 * nva:oa + ha + 36 * nva + 2 * nia]
        ib = B[ob + hb + 36 * nvb:ob + hb + 36 * nvb + 2 * nib]
        if ia != ib:
            e['i'] = pack(ib)
        rec['parts'].append(e)
    if A[pa[3]:] != B[pb[3]:]:
        rec['tail'] = [len(B) - pb[3], pack(xor(A[pa[3]:], B[pb[3]:]))]
    return rec


def apply_gt3m(A, r):
    pa = parse(A)
    o = [bytes.fromhex(r['head'])]
    for (oa, na), t in zip(pa[1], r['tex']):
        o.append(A[oa:oa + na] if t is None else xor(A[oa:oa + na], unpack(t[1]))[:t[0]])
    for (oa, ha, nva, nia), e in zip(pa[2], r['parts']):
        h = bytes.fromhex(e['h']) if 'h' in e else A[oa:oa + ha]
        va = A[oa + ha:oa + ha + 36 * nva]
        ia = A[oa + ha + 36 * nva:oa + ha + 36 * nva + 2 * nia]
        if 'nv' in e:
            nv = e['nv']
            vb = xor(va, unpack(e['vd']))[:36 * nv]
        else:
            nv, vb = nva, va
            if 'c' in e:
                cols = unpack(e['c'])
                body = strip_colour(va)
                if 'vx' in e:
                    body = xor(body, unpack(e['vx']))
                vb = b''.join(body[k * 32:k * 32 + 32] + cols[k * 4:k * 4 + 4] for k in range(nv))
        ib = unpack(e['i']) if 'i' in e else ia
        o += [h[:8] + struct.pack('<II', nv, len(ib) // 2) + h[16:], vb, ib]
    tail = A[pa[3]:]
    if r['tail']:
        tail = xor(tail, unpack(r['tail'][1]))[:r['tail'][0]]
    o.append(tail)
    return b''.join(o)


def game_files(exports, folders=None):
    """{relative path: full path} of the car files the game reads: each car folder's own files, its engine banks
    (raw/sound/), plates/, and the GT4 rims (gt4/<code>w.gt3m). folders: only these car folders."""
    out = {}
    for c in sorted(os.listdir(exports)):
        d = os.path.join(exports, c)
        if not os.path.isdir(d) or c == 'work' or c.startswith('gt4_') or (folders is not None and c not in folders):
            continue
        for n in os.listdir(d):
            p = os.path.join(d, n)
            if os.path.isfile(p) and not any(s in n for s in SKIP) and not n.startswith('.'):
                if c != 'gt4' or n.endswith('w.gt3m'):
                    out[c + '/' + n] = p
        if c == 'gt4':                  # (the Customize screen's rim pictures: gt4/wheel_mini/<id>.rgba)
            for n in sorted(os.listdir(os.path.join(d, 'wheel_mini'))) if os.path.isdir(os.path.join(d, 'wheel_mini')) else []:
                if n.endswith('.rgba'):
                    out['gt4/wheel_mini/' + n] = os.path.join(d, 'wheel_mini', n)
        for sd, _dirs, files in os.walk(os.path.join(d, 'raw', 'sound')):
            for n in files:
                p = os.path.join(sd, n)
                out[os.path.relpath(p, exports).replace(os.sep, '/')] = p
    return out


def make(setup_exports, our_exports, out_dir, cut=()):
    """Write out_dir/edits.json (+ out_dir/files/: our settings files whole). Our files the setup does not make (a cut car's,
    test saves) are left out; reported."""
    theirs = game_files(setup_exports)
    ours = game_files(our_exports, {r.split('/')[0] for r in theirs})
    return make_files(theirs, ours, out_dir, cut)


def folder_files(folder, suffixes=None):
    """{relative path: full path} of every file under folder (suffixes: only names ending so)."""
    out = {}
    for d, _dirs, files in os.walk(folder):
        for n in files:
            if not n.startswith('.') and (suffixes is None or n.endswith(suffixes)):
                p = os.path.join(d, n)
                out[os.path.relpath(p, folder).replace(os.sep, '/')] = p
    return out


def make_folder(setup_folder, our_folder, out_dir, suffixes=None):
    """The edits of one folder of made files (the automatic snow, the police skins): every file the setup made there."""
    theirs = folder_files(setup_folder, suffixes)
    ours = {r: p for r, p in folder_files(our_folder, suffixes).items() if r in theirs}
    return make_files(theirs, ours, out_dir)


def make_files(theirs, ours, out_dir, cut=()):
    os.makedirs(os.path.join(out_dir, 'files'), exist_ok=True)
    man, kept, skipped = {}, 0, []
    for rel in sorted(set(theirs) | set(ours)):
        if rel.split('/')[0] in cut:
            continue
        a = open(theirs[rel], 'rb').read() if rel in theirs else None
        b = open(ours[rel], 'rb').read() if rel in ours else None
        if a == b:
            continue
        if b is None:
            man[rel] = {'kind': 'remove', 'base': sha(a)}
        elif rel.endswith(TEXT):
            name = rel.replace('/', '__')
            with open(os.path.join(out_dir, 'files', name), 'wb') as f:
                f.write(b)
            man[rel] = {'kind': 'file', 'file': name, 'base': sha(a) if a is not None else None}
        elif a is None:
            skipped.append(rel)
            continue
        else:
            r = make_gt3m(a, b) if rel.endswith('.gt3m') else None
            if r is None:
                r = {'kind': 'xor', 'size': len(b), 'd': pack(xor(a, b))}
            r['base'] = sha(a)
            man[rel] = r
        e = man[rel]
        got = apply_one(a, e, os.path.join(out_dir, 'files'))
        if got != b:
            raise SystemExit('car_edits: %s does not come back byte for byte' % rel)
        e['sha'] = sha(b) if b is not None else None
        kept += 1
    with open(os.path.join(out_dir, MANIFEST), 'w') as f:
        json.dump(man, f, separators=(',', ':'), sort_keys=True)
    return kept, skipped


def apply_one(a, e, files_dir):
    k = e['kind']
    if k == 'file':
        with open(os.path.join(files_dir, e['file']), 'rb') as f:
            return f.read()
    if k == 'remove':
        return None
    if k == 'gt3m':
        return apply_gt3m(a, e)
    return xor(a, unpack(e['d']))[:e['size']]


def apply(exports, edits_dir, log=print):
    """Apply edits_dir's edits to the setup's exports; returns how many files changed. Raises ValueError naming a file the
    edits were not made for."""
    with open(os.path.join(edits_dir, MANIFEST)) as f:
        man = json.load(f)
    n = 0
    for rel, e in sorted(man.items()):
        path = os.path.join(exports, *rel.split('/'))
        a = open(path, 'rb').read() if os.path.exists(path) else None
        if (a is None and e['kind'] == 'remove') or (a is not None and sha(a) == e.get('sha')):
            continue                      # (already applied: a run resumed)
        if (sha(a) if a is not None else None) != e['base']:
            raise ValueError('%s is not the file its edits were made for' % rel)
        b = apply_one(a, e, os.path.join(edits_dir, 'files'))
        if b is None:
            os.remove(path)
        else:
            os.makedirs(os.path.dirname(path), exist_ok=True)
            tmp = path + '.edit'
            with open(tmp, 'wb') as f:
                f.write(b)
            os.replace(tmp, path)
        n += 1
    log('car edits: %d files' % n)
    return n


if __name__ == '__main__':
    a = sys.argv[1:]
    if a[:1] == ['make-folder'] and len(a) >= 4:
        kept, skipped = make_folder(a[1], a[2], a[3], tuple(a[4].split(',')) if len(a) > 4 else None)
        print('edits: %d files; ours only (left out): %s' % (kept, ' '.join(skipped) or 'none'))
    elif a[:1] == ['make'] and len(a) >= 4:
        kept, skipped = make(a[1], a[2], a[3], cut=tuple(a[4].split(',')) if len(a) > 4 else ())
        print('car edits: %d files; ours only (left out): %s' % (kept, ' '.join(skipped) or 'none'))
    elif a[:1] == ['apply'] and len(a) == 3:
        apply(a[1], a[2])
    else:
        sys.exit(__doc__)

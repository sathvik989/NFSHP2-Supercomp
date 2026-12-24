"""The hand-tuned collision of a new track, kept as the lead's changes only (a difference) and made again at setup.

The track builder (scripts/stitch_drawn.py, recipe key `collision_frozen`) takes a track's collision polygons from a
frozen file: the list of 32-byte polygon records of its chunk 0x34132, in their order (read by stitch_track.read_tree;
nothing else of that file is read). The polygons themselves are the game's (the location's route files on the disc) or
the builder's own (a build of the same recipe without the frozen file: the "fresh" build). What the lead chose by hand
is WHICH polygons and in what order. So the difference is a list of runs:

    ["d<route>", first, count]   polygons first .. first + count - 1 of route <route>'s file on the user's disc
    ["fresh", first, count]      ... of the fresh build's polygons
    ["new", "<64 hex digits>"]   a polygon found in neither (his own geometry; none in the tracks so far)

with the number of polygons and the SHA-256 of the whole list, so a different disc or builder is found at once. No
polygon of the game is in the difference: a polygon of a disc file or of the fresh build is never written as "new"
(make() matches every record against them first and checks it again before writing).

    python3 -m portsetup.modern.tracks_collision make <frozen .LZC> <out .json> <route file|d<n>=file|fresh=file> ...
    python3 -m portsetup.modern.tracks_collision check <difference .json> <the same sources>

Standard library only.
"""
import hashlib
import json
import os
import struct
import sys

POLY = 0x20
FORMAT = 1


# ---- the game's files

def lzc_decompress(src):
    """A COMP stream (the game's LZ, or stored: method 1) -> bytes. The port of the game's LZDecompress."""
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
                n = (b0 & 0x0F) + 3
                if pos + n <= len(out):
                    out += out[pos:pos + n]
                else:                       # an overlapping copy: byte by byte
                    for k in range(n):
                        out.append(out[pos + k])
            else:
                out.append(src[i])
                i += 1
            flags >>= 1
    if len(out) != unpacked:
        raise ValueError('unpacked %d bytes, the header says %d' % (len(out), unpacked))
    return bytes(out)


def load(path):
    with open(path, 'rb') as f:
        data = f.read()
    return lzc_decompress(data) if data[:4] == b'COMP' else data


def chunks(d, a=0, b=None):
    """(id, data offset, size) of every chunk, into the containers (id bit 31)."""
    b = len(d) if b is None else b
    while a + 8 <= b:
        cid, size = struct.unpack_from('<Ii', d, a)
        if size < 0 or a + 8 + size > b:
            return
        yield cid, a + 8, size
        if cid & 0x80000000:
            yield from chunks(d, a + 8, a + 8 + size)
        a += 8 + size


def polygons(d):
    """The collision polygon records (chunk 0x34132) of an unpacked track file, in order."""
    for cid, o, s in chunks(d):
        if cid == 0x34132:
            return [bytes(d[o + k * POLY:o + (k + 1) * POLY]) for k in range(s // POLY)]
    raise ValueError('no collision polygons (chunk 0x34132) in the file')


def frozen_file(polys):
    """A file the builder reads as a frozen collision: stored (COMP method 1), the four topology chunks, only the
    polygon list filled (the builder reads nothing else of it)."""
    body = b''.join(polys)
    d = (struct.pack('<Ii', 0x34130, 0) + struct.pack('<Ii', 0x34131, 0) + struct.pack('<Ii', 0x34132, len(body)) +
         body + struct.pack('<Ii', 0x34133, 0))
    return b'COMP' + struct.pack('<HHII', 0, 1, len(d), len(d) + 16) + d


def digest(polys):
    return hashlib.sha256(b''.join(polys)).hexdigest()


# ---- the difference

def make(frozen, sources):
    """frozen: the list of polygon records; sources: [(name, records)] in the order they are preferred.
    Returns the difference (a dict, see the module's text)."""
    where = {}
    for name, recs in sources:
        for i, p in enumerate(recs):
            where.setdefault(p, []).append((name, i))
    runs = []
    for p in frozen:
        hits = where.get(p)
        if not hits:
            runs.append(['new', p.hex()])
            continue
        if runs and runs[-1][0] != 'new':
            name, first, count = runs[-1]
            if (name, first + count) in hits:   # it carries on the run before
                runs[-1][2] += 1
                continue
        runs.append([hits[0][0], hits[0][1], 1])
    own = set(where)
    for r in runs:                               # never a polygon of the game or of the builder written out
        if r[0] == 'new' and bytes.fromhex(r[1]) in own:
            raise AssertionError('a source polygon would be written out')
    return {'format': FORMAT, 'polygons': len(frozen), 'sha256': digest(frozen),
            'sources': sorted({r[0] for r in runs if r[0] != 'new'}), 'runs': runs}


def apply(diff, sources):
    """The polygon list again from a difference and the sources {name: records}. Raises ValueError when a source is
    missing or the result is not the lead's (another disc, another builder)."""
    if diff.get('format') != FORMAT:
        raise ValueError('an unknown difference format')
    out = []
    for r in diff['runs']:
        if r[0] == 'new':
            out.append(bytes.fromhex(r[1]))
            continue
        recs = sources.get(r[0])
        if recs is None:
            raise ValueError('the source %s is missing' % r[0])
        if r[1] + r[2] > len(recs):
            raise ValueError('the source %s is shorter than the difference needs' % r[0])
        out.extend(recs[r[1]:r[1] + r[2]])
    if len(out) != diff['polygons'] or digest(out) != diff['sha256']:
        raise ValueError('the collision made does not match the stored one')
    return out


def needs_fresh(diff):
    return 'fresh' in diff.get('sources', ())


def disc_routes(diff):
    """The route numbers whose disc files the difference reads."""
    return sorted(int(s[1:]) for s in diff.get('sources', ()) if s.startswith('d'))


def summary(diff):
    new = sum(1 for r in diff['runs'] if r[0] == 'new')
    return '%d polygons in %d runs from %s, %d of his own' % (diff['polygons'], len(diff['runs']),
                                                              ', '.join(diff['sources']) or 'nothing', new)


# ---- the command line (the development side: make a difference from a frozen file)

def _sources(args):
    out = []
    for a in args:
        if '=' in a:
            name, path = a.split('=', 1)
        else:
            base = os.path.basename(a).upper()
            digits = ''.join(c for c in base.split('.')[0] if c.isdigit())
            name, path = 'd' + digits, a
        out.append((name, polygons(load(path))))
    return out


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) >= 3 and argv[0] == 'make':
        frozen = polygons(load(argv[1]))
        diff = make(frozen, _sources(argv[3:]))
        apply(diff, dict(_sources(argv[3:])))
        with open(argv[2] + '.tmp', 'w') as f:
            json.dump(diff, f, separators=(',', ':'))
            f.write('\n')
        os.replace(argv[2] + '.tmp', argv[2])
        print(summary(diff))
        return 0
    if len(argv) >= 2 and argv[0] == 'check':
        with open(argv[1]) as f:
            diff = json.load(f)
        apply(diff, dict(_sources(argv[2:])))
        print('same: ' + summary(diff))
        return 0
    print(__doc__)
    return 2


if __name__ == '__main__':
    sys.exit(main())

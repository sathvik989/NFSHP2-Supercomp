#!/usr/bin/env python3
"""The list of the game's files for the console's copy (H151): make_manifest.py <the stick's nfshp2/data>

Writes manifest.txt there: "<size> <crc32> <path>" a file, "end <files>" last. ps5/game/nfshp2_log.c copies by it what is new
or changed. The sums are of the stick's own bytes; a file whose size and time did not change since the last list keeps its
sum (.manifest_cache.json, beside it). launch.ini is not listed (the payload always takes the stick's).
"""
import json, os, sys, zlib

root = os.path.abspath(sys.argv[1])
if not os.path.isdir(root):
    sys.exit(f'make_manifest: no folder {root}')
SKIP = {'manifest.txt', '.manifest_cache.json', 'launch.ini', 'manifest.txt.new'}
cache_file = os.path.join(root, '.manifest_cache.json')
try:
    cache = json.load(open(cache_file))
except (OSError, ValueError):
    cache = {}
rows, kept, summed = [], {}, 0
for folder, dirs, files in os.walk(root):
    dirs.sort()
    for name in sorted(files):
        full = os.path.join(folder, name)
        rel = os.path.relpath(full, root)
        if rel in SKIP:
            continue
        st = os.stat(full)
        key = [st.st_size, int(st.st_mtime)]
        old = cache.get(rel)
        if old and old[:2] == key:
            crc = old[2]
        else:
            crc = 0
            with open(full, 'rb') as f:
                while piece := f.read(8 << 20):
                    crc = zlib.crc32(piece, crc)
            summed += 1
        kept[rel] = key + [crc]
        rows.append((st.st_size, crc, rel))
with open(os.path.join(root, 'manifest.txt.new'), 'w') as f:
    f.write('# NFSHP2: the game\'s files for the console (ps5/game/make_manifest.py): size crc32 path\n')
    for size, crc, rel in rows:
        f.write(f'{size} {crc:08x} {rel}\n')
    f.write(f'end {len(rows)}\n')
    f.flush(), os.fsync(f.fileno())
os.replace(os.path.join(root, 'manifest.txt.new'), os.path.join(root, 'manifest.txt'))
json.dump(kept, open(cache_file, 'w'))
print(f'==> {root}/manifest.txt: {len(rows)} files, {sum(r[0] for r in rows) / 2**30:.2f} GB ({summed} summed now)')

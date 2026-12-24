"""The game disc's file archive (NFSHP2/ZDIR.BIN + NFSHP2/ZZDATA.BIN) read straight out of the user's disc image.

ZDIR.BIN is an array of 12-byte records: u32 the name's hash, u32 the first sector (2048 bytes) in ZZDATA.BIN, u32 the
size. The hash: h = 0xFFFFFFFF; h = h * 33 + byte over the path as the game spells it (back slashes, upper case).
Only the names the track builders read are asked for; nothing of the disc is in this file. Standard library only.
"""
import os
import struct

from ..discs import SECTOR, read_iso

ZDIR = 'NFSHP2/ZDIR.BIN'
ZZDATA = 'NFSHP2/ZZDATA.BIN'


def name_hash(path):
    h = 0xFFFFFFFF
    for c in path.encode('latin-1'):
        h = (h * 33 + c) & 0xFFFFFFFF
    return h


class Archive:
    """The archive of one disc image: has(name), read(name)."""

    def __init__(self, iso_path):
        iso = read_iso(iso_path)
        if iso is None:
            raise OSError('not an ISO 9660 image')
        zdir, zz = iso.find(ZDIR), iso.find(ZZDATA)
        if zdir is None or zz is None:
            raise FileNotFoundError(ZDIR if zdir is None else ZZDATA)
        self.path = iso_path
        table = iso.read(zdir)
        self.base = iso.files()[zz][0] * SECTOR
        self.entries = {}
        for i in range(0, len(table) - 11, 12):
            h, sector, size = struct.unpack_from('<III', table, i)
            self.entries.setdefault(h, (sector, size))     # a hash twice: the first copy (as the game's lookup)

    def has(self, name):
        return name_hash(name) in self.entries

    def read(self, name):
        hit = self.entries.get(name_hash(name))
        if hit is None:
            raise FileNotFoundError(name)
        with open(self.path, 'rb') as f:
            f.seek(self.base + hit[0] * SECTOR)
            data = f.read(hit[1])
        if len(data) != hit[1]:
            raise OSError('%s: the image ends inside the file' % name)
        return data

    def extract(self, names, folder):
        """Writes each name under folder (back slashes as folders); returns the bytes written. A file already there
        with the right size is kept."""
        total = 0
        for name in names:
            dest = os.path.join(folder, *name.split('\\'))
            sector, size = self.entries[name_hash(name)]
            if os.path.isfile(dest) and os.path.getsize(dest) == size:
                continue
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            with open(dest + '.tmp', 'wb') as f:
                f.write(self.read(name))
            os.replace(dest + '.tmp', dest)
            total += size
        return total

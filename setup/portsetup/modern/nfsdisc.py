"""Reads single files out of the main disc's archive (NFSHP2/ZDIR.BIN + NFSHP2/ZZDATA.BIN) by their path.

ZDIR.BIN is an array of 12-byte records: u32 the path's hash, u32 the first 2048-byte sector in ZZDATA.BIN, u32 the
size. The hash is the game's string hash: h = 0xFFFFFFFF, then h = h * 33 + byte for each byte of the path as the game
spells it (backslashes, upper case: CARS\\TEXTURES.BIN). No names are stored here: a path is asked for by name.
Standard library only.

  python3 -m portsetup.modern.nfsdisc <image> <path> <out file>
"""
import os
import struct
import sys

from ..discs import SECTOR, read_iso


def path_hash(path):
    h = 0xFFFFFFFF
    for c in path.replace('/', '\\').upper().encode('latin-1'):
        h = (h * 33 + c) & 0xFFFFFFFF
    return h


class Archive:
    """The archive of one disc image: read(path) -> bytes (KeyError when the disc has no such file)."""

    def __init__(self, image):
        iso = read_iso(image)
        if iso is None:
            raise OSError('not a disc image: ' + os.path.basename(image))
        files = iso.files()
        zz = iso.find('NFSHP2/ZZDATA.BIN')
        if zz is None or iso.find('NFSHP2/ZDIR.BIN') is None:
            raise OSError('the disc image has no NFSHP2/ZZDATA.BIN')
        self.image = image
        self.base = files[zz][0] * SECTOR
        zdir = iso.read('NFSHP2/ZDIR.BIN')
        self.entries = {}
        for i in range(0, len(zdir) - 11, 12):
            h, sector, size = struct.unpack_from('<III', zdir, i)
            self.entries.setdefault(h, (sector, size))    # (a hash given twice: the first copy, as the game finds it)

    def has(self, path):
        return path_hash(path) in self.entries

    def read(self, path):
        sector, size = self.entries[path_hash(path)]
        with open(self.image, 'rb') as f:
            f.seek(self.base + sector * SECTOR)
            return f.read(size)

    def extract(self, path, folder):
        """Writes the file under folder/<path with slashes>; returns where."""
        dest = os.path.join(folder, *path.replace('\\', '/').split('/'))
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        data = self.read(path)
        with open(dest + '.tmp', 'wb') as f:
            f.write(data)
        os.replace(dest + '.tmp', dest)
        return dest


if __name__ == '__main__':
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    with open(sys.argv[3], 'wb') as out:
        out.write(Archive(sys.argv[1]).read(sys.argv[2]))

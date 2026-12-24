"""Reads the file volumes (GT4.VOL, GT4L1.VOL) of the user's disc images of the cars_1 / mod_patched kind.

A Python port of GT4 Revisited's volume reader (MIT, github.com/matt-pulsipher/GT4-revisited, commit 0b6a3bd:
src/gt4r/disc/archive_index.cpp and the ISO 9660 layers of its engine, GT3 Revisited, MIT); checked to give the same
file list and the same bytes as its C++ code on both discs. Standard library only.

The layout (its docs/FORMATS.md "Volumes"):

  A volume is a file in the image's root folder (on either layer of a dual-layer image). Its index starts on a
  0x800-byte page within the first 64 MB:
    0x00 u32 magic 0xACB990AD, u16 1, u16 3
    0x08 u32 index size, 0x0C u32 pages the index takes (file data starts after them)
    0x10 u16 page size (0x800), u16 packed page count
    0x40 u32 page ends[count + 1], each XOR 0x14AC327A x (its position + 1)
  A page is a raw DEFLATE stream of one page size, every byte then XOR 0x55:
    0x00 s16 kind (0 entries; else a search page), 0x02 s16 items (two per entry)
    from the page's end backwards, per entry: u16 key offset, u16 key size, u16 value offset, u16 value size
    key: u32 parent folder id (big endian), the name
    value: u8 0 folder: u32 id | 1 file: u32 page, u32 time, u32 size | 2 packed: u32 page, u32 time, u32 stored, u32 size
  A packed file is C5 EE F7 FF, s32 minus its size, a raw DEFLATE stream.

  python3 -m portsetup.modern.gt4vol list <image>                     every file: volume, path, size, stored, packed
  python3 -m portsetup.modern.gt4vol extract <image> <folder> [prefix ...]
"""
import os
import struct
import sys
import zlib
from dataclasses import dataclass

SECTOR = 2048
MAGIC = 0xACB990AD
PACKED_MAGIC = 0xFFF7EEC5
PAGE = 0x800
PAGE_KEY = 0x14AC327A
BYTE_KEY = 0x55
SEARCH_BYTES = 64 << 20
MAX_DEPTH = 64
XOR55 = bytes(b ^ BYTE_KEY for b in range(256))


class FormatError(Exception):
    pass


@dataclass
class VolFile:
    volume: str
    path: str          # '/' separated, as stored
    offset: int        # of its stored bytes, from the image's start
    size: int          # unpacked
    stored: int        # on the disc
    packed: bool
    modified: int


def _u16(b, o):
    return struct.unpack_from('<H', b, o)[0]


def _u32(b, o):
    return struct.unpack_from('<I', b, o)[0]


def _pread(f, offset, n):
    f.seek(offset)
    data = f.read(n)
    if len(data) != n:
        raise FormatError('the image ends early (at byte %d)' % offset)
    return data


def _has_pvd(f, sector):
    f.seek(sector * SECTOR)
    d = f.read(6)
    return len(d) == 6 and d[0] == 1 and d[1:6] == b'CD001'


def _root_files(f, base):
    """The files in the root folder of the ISO 9660 layer that starts at sector base: [(name, offset, size)], and
    the layer's size in bytes."""
    pvd = _pread(f, (base + 16) * SECTOR, SECTOR)
    if pvd[0] != 1 or pvd[1:6] != b'CD001':
        raise FormatError('no ISO 9660 volume descriptor')
    volume_bytes = _u32(pvd, 80) * _u16(pvd, 128)
    lba, size = _u32(pvd, 158), _u32(pvd, 166)
    d = _pread(f, (base + lba) * SECTOR, size)
    out, i = [], 0
    while i < len(d):
        n = d[i]
        if n == 0:                          # records never cross sectors: skip the padding
            i = (i // SECTOR + 1) * SECTOR
            continue
        if i + n > len(d) or n < 34:
            break
        name_len = d[i + 32]
        if 33 + name_len > n:
            break
        name = d[i + 33:i + 33 + name_len]
        if not (name_len == 1 and name[0] in (0, 1)) and not d[i + 25] & 2:
            out.append((name.decode('ascii', 'replace').split(';')[0], (base + _u32(d, i + 2)) * SECTOR, _u32(d, i + 10)))
        i += n
    return out, volume_bytes


def volumes(image):
    """The .VOL files of an image, both layers: [(name, offset, length)] in the C++ reader's order."""
    with open(image, 'rb') as f:
        size = os.fstat(f.fileno()).st_size
        files, volume_bytes = _root_files(f, 0)
        layers = [files]
        end = volume_bytes // SECTOR
        for pvd in (end, end + 16, end - 16):
            if end > 32 and _has_pvd(f, pvd):
                layers.append(_root_files(f, pvd - 16)[0])
                break
        out = []
        for layer in layers:
            for name, offset, length in layer:
                if not name.lower().endswith('.vol') or length < 0x14:
                    continue
                length = min(length, max(0, size - offset))
                f.seek(offset)
                head = f.read(4)
                if len(head) == 4 and _u32(head, 0) == MAGIC:
                    out.append((name, offset, length))
        return out


def _inflate_exact(data, size):
    """The first size bytes of a raw DEFLATE stream (the game's streams do not always end with the end marker)."""
    d = zlib.decompressobj(-15)
    try:
        out = d.decompress(data, size)
    except zlib.error as e:
        raise FormatError('a damaged DEFLATE stream (%s)' % e)
    if len(out) < size:
        raise FormatError('a DEFLATE stream gives fewer bytes than its size')
    return out


def _find_index(f, base, length):
    end = min(length, SEARCH_BYTES)
    block = 1 << 20
    at = PAGE
    while at + 8 <= end:
        n = min(block, end - at)
        buf = _pread(f, base + at, n)
        for o in range(0, n - 7, PAGE):
            if _u32(buf, o) == MAGIC and _u16(buf, o + 4) == 1 and _u16(buf, o + 6) == 3:
                return at + o
        at += block
    return None


def read_index(f, name, base, length):
    """The files of the volume at base (length bytes) in the open image f, in the index's order."""
    at = _find_index(f, base, length)
    if at is None:
        raise FormatError('%s: no file index' % name)
    hdr = _pread(f, base + at, 0x40)
    size, index_pages = _u32(hdr, 8), _u32(hdr, 12)
    page_size, count = _u16(hdr, 16), _u16(hdr, 18)
    if page_size != PAGE or size < 0x44 + count * 4 or at + size > length or index_pages * PAGE < size:
        raise FormatError('%s: bad file index header' % name)
    data_offset = at + index_pages * PAGE
    index = _pread(f, base + at, size)
    items, folders = [], {}
    prev_end = _u32(index, 0x40) ^ PAGE_KEY
    for i in range(count):
        page_end = _u32(index, 0x44 + i * 4) ^ ((PAGE_KEY * (i + 2)) & 0xFFFFFFFF)
        if page_end < prev_end or page_end > size:
            raise FormatError('%s: bad index page table' % name)
        page = _inflate_exact(index[prev_end:page_end], PAGE).translate(XOR55)
        prev_end = page_end
        if _u16(page, 0) != 0:              # a search page
            continue
        entries = _u16(page, 2) // 2
        if 0x0C + entries * 8 > len(page):
            raise FormatError('%s: bad index page' % name)
        for k in range(entries):
            row = len(page) - 8 * (k + 1)
            key, key_size, value = _u16(page, row), _u16(page, row + 2), _u16(page, row + 4)
            if key_size < 4 or key + key_size > len(page) or value >= len(page):
                raise FormatError('%s: bad index entry' % name)
            parent = struct.unpack_from('>I', page, key)[0]
            item = page[key + 4:key + key_size].decode('latin-1')
            kind = page[value]
            if kind == 0:
                folders[_u32(page, value + 1)] = (parent, item)
                continue
            if kind > 2:
                raise FormatError('%s: unknown index entry kind' % name)
            fpage, ftime, stored = _u32(page, value + 1), _u32(page, value + 5), _u32(page, value + 9)
            items.append((parent, item, kind, fpage, ftime, stored, _u32(page, value + 13) if kind == 2 else stored))
    paths = {}

    def path_of(fid):
        if fid not in paths:
            chain, f_ = [], fid
            while len(chain) < MAX_DEPTH:
                folder = folders.get(f_)
                if folder is None or folder[1] in ('.', ''):
                    break
                chain.append(folder[1])
                f_ = folder[0]
            paths[fid] = ''.join(n + '/' for n in reversed(chain))
        return paths[fid]

    out = []
    for parent, item, kind, fpage, ftime, stored, fsize in items:
        offset = data_offset + fpage * PAGE
        path = path_of(parent) + item
        if offset + stored > length:
            raise FormatError('%s: file out of range: %s' % (name, path))
        out.append(VolFile(name, path, base + offset, fsize, stored, kind == 2, ftime))
    return out


def list_files(image):
    """Every file of every volume of the image (a path in two volumes: the first volume's kept)."""
    out, seen = [], set()
    with open(image, 'rb') as f:
        for name, base, length in volumes(image):
            for vf in read_index(f, name, base, length):
                if vf.path not in seen:
                    seen.add(vf.path)
                    out.append(vf)
    return out


def unpack(stored, size):
    if len(stored) < 8 or _u32(stored, 0) != PACKED_MAGIC:
        raise FormatError('not a packed file')
    if (-_u32(stored, 4)) & 0xFFFFFFFF != size & 0xFFFFFFFF:
        raise FormatError('packed file size mismatch')
    return _inflate_exact(stored[8:], size)


def read_file(f, vf):
    """A file's contents from the open image f."""
    stored = _pread(f, vf.offset, vf.stored)
    return unpack(stored, vf.size) if vf.packed else stored


def wanted(path, prefixes):
    return not prefixes or any(path == p or path.startswith(p.rstrip('/') + '/') for p in prefixes)


def extract(image, dest, prefixes=(), log=lambda s: None, progress=lambda f: None, cancelled=lambda: False):
    """Writes the image's files under the prefixes (all when empty) into dest/<path>. A file already there with the
    right size is kept (a second run is quick; a damaged half-written file is caught by its size: files are written
    to <name>.part first). Returns the number of files."""
    files = [vf for vf in list_files(image) if wanted(vf.path, prefixes)]
    total = sum(vf.size for vf in files) or 1
    done = 0
    base = os.path.realpath(dest)
    with open(image, 'rb') as f:
        for n, vf in enumerate(files):
            if cancelled():
                raise KeyboardInterrupt
            target = os.path.realpath(os.path.join(dest, vf.path))
            if not target.startswith(base + os.sep):
                raise FormatError('a path outside the folder: %s' % vf.path)
            if not (os.path.isfile(target) and os.path.getsize(target) == vf.size):
                os.makedirs(os.path.dirname(target), exist_ok=True)
                with open(target + '.part', 'wb') as out:
                    out.write(read_file(f, vf))
                os.replace(target + '.part', target)
            done += vf.size
            if n % 200 == 0:
                progress(done / total)
    progress(1.0)
    log('%d files' % len(files))
    return len(files)


def main(argv):
    if len(argv) >= 2 and argv[0] == 'list':
        for vf in list_files(argv[1]):
            print('%s\t%s\t%d\t%d\t%d' % (vf.volume, vf.path, vf.size, vf.stored, int(vf.packed)))
        return 0
    if len(argv) >= 3 and argv[0] == 'extract':
        print(extract(argv[1], argv[2], argv[3:]), 'files')
        return 0
    print(__doc__)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))

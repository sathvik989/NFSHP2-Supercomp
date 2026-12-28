"""Finding the user's discs: a small ISO 9660 reader and the table of discs the build knows.

A disc is recognised by its boot program (SYSTEM.CNF's BOOT2 line) and that program's SHA-1, so how it was ripped
does not matter. Only the boot program is hashed, never the whole image. Standard library only.

A PS2 CD is dumped as a .cue and a .bin of raw sectors (2352 bytes: 12 of sync, the address and mode, then the 2048 we
want, then checks): open_image() reads such a file as if it were the .iso, so nothing is converted.
"""
import hashlib
import io
import os
import re

from . import regions
from .core import Disc

SECTOR = 2048

# key, title, boot program, its SHA-1, what it is used for
KNOWN = [
    ('main', 'Disc SLUS-20362', 'SLUS_203.62',
     '6397d4425d55056678ed5a405cc81542f7d4d2ee', 'the game (required)'),
    ('cars_1', 'Disc SCUS-97328 (v2.00)', 'SCUS_973.28',
     '1df6f08c348e55f66c3a38e1774a9a989ce7d6ba', 'Modern mode: bodies, paints and rims of the added cars'),
    ('mod_base', 'Disc SCUS-97436 (Online Beta)', 'SCUS_974.36',
     '3cdac5f208d453672c5c1027f683abdabc78056f', 'Modern mode: the base of the sound mod'),
    ('mod_patched', 'Disc SCUS-97436 (patched with the mod, v1.10)', 'SCUS_974.36',
     'faaecb2e6fd17eebb7d3185a7f21fd63ac45e082', 'Modern mode: engine sounds and one race car'),
    ('cars_2', 'Disc PBPX-95503 (v1.10)', 'PBPX_955.03',
     '9c4a6ab479296c4ba5300c9f41c1f3549cece497', 'Modern mode: one added car and the engines of 18'),
    ('cars_3', 'Disc SLES-53639', 'SLES_536.39',
     '8b727dbaefe204380ca727d2db99cc44bfe122cb', 'Modern mode: one added car'),
]
BY_SHA1 = {row[3]: row for row in KNOWN}
# (the lead, 2026-12-28: "they just need NFS HP2 disc, be whatever version") the game's disc of every region is the main one (regions.py)
for _r in regions.REGIONS:
    BY_SHA1.setdefault(_r.sha1, ('main', _r.title, _r.boot, _r.sha1, KNOWN[0][4]))
# (the lead, 2026-12-29) the US disc of the same game: the seven files taken from it (cars.FSR_CAR, FSR_BANKS) are byte for byte the EU disc's
_US3 = 'a944a453826ab5cf84b6da56205ccf903a5f15fb'
BY_SHA1[_US3] = ('cars_3', 'Disc SLUS-21290', 'SLUS_212.90', _US3, KNOWN[-1][4])
REQUIRED = ('main',)

# Which of our discs a boot program's ID belongs to (for a disc that is not the version needed).
HINTS = []
NAMES = {'main': 'Disc SLUS-20362', 'cars_1': 'Disc SCUS-97328', 'mod_base': 'Disc SCUS-97436',
         'mod_patched': 'Disc SCUS-97436', 'cars_2': 'Disc PBPX-95503', 'cars_3': 'Disc SLES-53639'}

FORMATS = 'the setup reads .iso, and .bin with its .cue'
NOT_READ = ('.chd', '.cso', '.zso', '.mdf', '.nrg', '.img', '.zip', '.7z', '.rar', '.gz')
RAW_KEYS = ('cars_3',)          # the discs read only by our own code: these may stay a .bin (the others are opened by other
                                # programs, the game among them, and must be an .iso; they are DVDs, never dumped as .bin)
SYNC = b'\x00' + b'\xff' * 10 + b'\x00'


def raw_layout(path):
    """(bytes a sector, where its 2048 bytes start) for a .bin of raw CD sectors, or None: any other file."""
    with open(path, 'rb') as f:
        head = f.read(16)
        if len(head) < 16 or head[:12] != SYNC:
            return None
        for stride in (2352, 2448):             # (2448: with the 96 bytes of subchannel after each)
            f.seek(16 * stride)                 # (the volume descriptor's: every disc has it)
            at16 = f.read(16)
            if at16[:12] == SYNC and at16[15] in (1, 2):
                return stride, 16 if at16[15] == 1 else 24      # (mode 2: 8 bytes of subheader more)
    return None


class RawImage(io.RawIOBase):
    """A raw CD image read as its 2048-byte sectors, one after another."""

    def __init__(self, path, stride, start):
        super().__init__()
        self._f = open(path, 'rb')
        self._stride, self._start = stride, start
        self._size = os.path.getsize(path) // stride * SECTOR
        self._at = 0

    def readable(self):
        return True

    def seekable(self):
        return True

    def seek(self, to, whence=os.SEEK_SET):
        self._at = max(0, to + (0 if whence == os.SEEK_SET else self._at if whence == os.SEEK_CUR else self._size))
        return self._at

    def tell(self):
        return self._at

    def readinto(self, out):
        n = min(len(out), self._size - self._at, 1024 * SECTOR)
        if n <= 0:
            return 0
        first, skip = divmod(self._at, SECTOR)
        count = (skip + n + SECTOR - 1) // SECTOR
        self._f.seek(first * self._stride)
        raw = self._f.read(count * self._stride)
        data = b''.join(raw[i * self._stride + self._start:i * self._stride + self._start + SECTOR] for i in range(count))
        data = data[skip:skip + n]
        out[:len(data)] = data
        self._at += len(data)
        return len(data)

    def close(self):
        self._f.close()
        super().close()


def open_image(path):
    """The disc image opened for reading, its sectors 2048 bytes each whatever the file holds."""
    layout = raw_layout(path)
    return io.BufferedReader(RawImage(path, *layout), 64 * SECTOR) if layout else open(path, 'rb')


class Iso:
    """An open ISO 9660 image: files() lists path -> (extent, size), read(path) gives a file's bytes."""

    def __init__(self, path, volume, root):
        self.path = path
        self.volume = volume
        self._root = root
        self._files = None

    def _sector(self, f, lba, count=1):
        f.seek(lba * SECTOR)        # Python ints: fine past 4 GB
        return f.read(count * SECTOR)

    def files(self):
        if self._files is None:
            self._files = {}
            seen = set()
            with open_image(self.path) as f:
                todo = [('', self._root[0], self._root[1])]
                while todo:
                    prefix, lba, size = todo.pop()
                    if lba in seen or size > 64 * 1024 * 1024:
                        continue
                    seen.add(lba)
                    data = self._sector(f, lba, (size + SECTOR - 1) // SECTOR)
                    i = 0
                    while i < len(data):
                        n = data[i]
                        if n == 0:          # the rest of this sector is empty: records never cross sectors
                            i = (i // SECTOR + 1) * SECTOR
                            continue
                        rec = data[i:i + n]
                        i += n
                        if len(rec) < 34:
                            break
                        extent = int.from_bytes(rec[2:6], 'little')
                        length = int.from_bytes(rec[10:14], 'little')
                        flags = rec[25]
                        name = rec[33:33 + rec[32]]
                        if name in (b'\x00', b'\x01'):
                            continue
                        name = name.decode('ascii', 'replace').split(';')[0]
                        if name.endswith('.') and '.' not in name[:-1]:
                            name = name[:-1]
                        full = prefix + name
                        if flags & 2:
                            todo.append((full + '/', extent, length))
                        else:
                            self._files[full] = (extent, length)
        return self._files

    def find(self, path):
        """The stored name of a file, matched without case (ISO names are upper case)."""
        files = self.files()
        if path in files:
            return path
        low = path.lower()
        for name in files:
            if name.lower() == low:
                return name
        return None

    def read(self, path):
        name = self.find(path)
        if name is None:
            raise FileNotFoundError(path)
        extent, size = self.files()[name]
        with open_image(self.path) as f:
            f.seek(extent * SECTOR)
            return f.read(size)


def read_iso(path):
    """An Iso for an ISO 9660 image, or None when the file has no ISO 9660 volume descriptor."""
    try:
        with open_image(path) as f:
            f.seek(16 * SECTOR)
            pvd = f.read(SECTOR)
    except OSError:
        return None
    if len(pvd) < SECTOR or pvd[0] != 1 or pvd[1:6] != b'CD001':
        return None
    volume = pvd[40:72].decode('ascii', 'replace').strip()
    root = pvd[156:190]
    return Iso(path, volume, (int.from_bytes(root[2:6], 'little'), int.from_bytes(root[10:14], 'little')))


def _boot_path(cnf):
    """'SLUS_203.62' from SYSTEM.CNF's text (BOOT2 = cdrom0:\\SLUS_203.62;1), or None."""
    m = re.search(r'BOOT2?\s*=\s*cdrom0?:\\*([^\r\n;]+)', cnf, re.I)
    return m.group(1).strip().replace('\\', '/') if m else None


def _unknown(path, message, boot='', sha1=''):
    return Disc('unknown', os.path.basename(path), path, boot, sha1, False, message, '')


def _hint(boot, volume):
    """The key of one of our games that this disc looks like, or None."""
    for row in list(KNOWN) + list(BY_SHA1.values()):
        if boot.upper() == row[2]:
            return row[0]
    up = volume.upper().replace(' ', '_')
    for words, key in HINTS:
        if any(w in up for w in words):
            return key
    return None


def identify(path):
    """A Disc for a PS2 disc image (known or not), or None when the file is not a disc image at all."""
    iso = read_iso(path)
    if iso is None:
        return None
    try:
        name = iso.find('SYSTEM.CNF')
        if name is None:
            return _unknown(path, 'a disc image, but not a PS2 game (no SYSTEM.CNF)')
        boot = _boot_path(iso.read(name).decode('ascii', 'replace'))
        if not boot or iso.find(boot) is None:
            return _unknown(path, "a PS2 disc, but its boot program was not found")
        sha1 = hashlib.sha1(iso.read(boot)).hexdigest()
    except (OSError, ValueError) as e:
        return _unknown(path, 'could not be read: %s' % e)
    bootname = os.path.basename(boot)
    row = BY_SHA1.get(sha1)
    region = regions.find(sha1, bootname) if row and row[0] == 'main' else None
    if region:                                  # (two regions share a program: told apart by its name on the disc)
        row = (row[0], region.title) + row[2:]
    if row and row[0] not in RAW_KEYS and not path.lower().endswith('.iso'):
        how = 'convert it to .iso' if raw_layout(path) else 'rename it to end in .iso'
        return Disc('unknown', row[1], path, bootname, sha1, False, '%s, but it must be an .iso: please %s' % (row[1], how), '')
    if row:
        return Disc(row[0], row[1], path, bootname, sha1, True, 'OK', row[4])
    key = _hint(bootname, iso.volume)
    if key:
        want = [r for r in KNOWN if r[0] == key][0]
        if key == 'main':
            region = [r for r in regions.REGIONS if r.boot == bootname.upper()]
            title = region[0].title.split(' (')[0] if region else want[1]
            return Disc('unknown', title, path, bootname, sha1, False, '%s, but its program is not one the setup knows (a version not seen '
                        'yet, or a changed or damaged image): %s is needed as it was sold' % (title, regions.ANY), '')
        if bootname.upper() == want[2]:
            msg = '%s, but a different version (%s): %s is needed' % (NAMES[key], bootname, want[1])
        else:
            msg = '%s, but not the version needed (%s): %s (%s) is needed' % (NAMES[key], bootname, want[1], want[2])
        return Disc('unknown', NAMES[key], path, bootname, sha1, False, msg, '')
    return _unknown(path, 'a PS2 disc (%s) the setup does not use' % bootname, bootname, sha1)


def _candidates(folder):
    out = []
    try:
        entries = sorted(os.scandir(folder), key=lambda e: e.name.lower())
    except OSError:
        return out
    for e in entries:
        try:
            if e.is_dir():                  # one folder deep (symlinks followed)
                try:
                    out += sorted((s.path for s in os.scandir(e.path) if s.is_file()), key=str.lower)
                except OSError:
                    pass
            elif e.is_file():
                out.append(e.path)
        except OSError:
            continue
    return out


def cue_files(path):
    """The full paths of the files a .cue names, in its order (its first one holds the data track)."""
    with open(path, 'rb') as f:
        text = f.read(256 * 1024).decode('utf-8-sig', 'replace')
    names = [a or b for a, b in re.findall(r'^\s*FILE\s+(?:"([^"\r\n]+)"|(\S+))', text, re.I | re.M)]
    return [os.path.join(os.path.dirname(path), re.split(r'[\\/]', n)[-1]) for n in names]


def _image(path):
    try:
        d = identify(path)
    except Exception as e:      # a damaged image must not stop the scan
        d = _unknown(path, 'could not be read: %s' % e)
    return d or _unknown(path, 'not a disc image (no ISO 9660 volume): %s' % FORMATS)


def scan(folder):
    """Every disc image in the folder (and one folder deep). Never raises."""
    discs = []
    paths = _candidates(folder)
    have = {p.lower() for p in paths}
    tracks = set()                              # the files of a .cue after its first: a CD's music, nothing for us
    for p in paths:
        if not p.lower().endswith('.cue'):
            continue
        try:
            named = cue_files(p)
        except OSError:
            named = []
        tracks.update(n.lower() for n in named[1:])
        first = named[0] if named else os.path.splitext(p)[0] + '.bin'
        if first.lower() not in have and os.path.splitext(p)[0].lower() + '.bin' not in have:
            discs.append(_unknown(p, 'its .bin is missing: put %s next to it' % os.path.basename(first)))
    for p in paths:
        ext = os.path.splitext(p)[1].lower()
        if ext in NOT_READ:
            discs.append(_unknown(p, 'this format is not read: %s' % FORMATS))
        elif ext == '.iso' or ext == '.bin' and p.lower() not in tracks:
            discs.append(_image(p))
    return discs


def scan_with_installed(folder, root):
    """scan(folder), and when it has no main disc (the game's, any region), the installed game's own image (<root>/<the game>/disc/):
    an update or a re-install still runs after the ISO folder's copy was deleted (the lead, 2026-12-23)."""
    discs = scan(folder)
    if not any(d.known and d.key == 'main' for d in discs):
        from .build import GAME_FOLDER
        installed = os.path.join(root, GAME_FOLDER, 'disc')
        if os.path.isdir(installed):
            discs += [d for d in scan(installed) if d.known and d.key == 'main']
    return discs


def summary(discs):
    """Plain lines for the GUI: what was found, what each adds, what is missing."""
    lines = []
    have = {d.key for d in discs if d.known}
    for d in discs:
        if d.known:
            lines.append('%s: found - %s (%s)' % (d.title, d.used_for, os.path.basename(d.path)))
        else:
            lines.append('%s: %s' % (os.path.basename(d.path), d.message))
    for key, title, _boot, _sha1, used in KNOWN:
        if key in have:
            continue
        if key == 'mod_base' and 'mod_patched' in have or key == 'mod_patched' and 'mod_base' in have:
            continue                    # either image of SCUS-97436 does (the beta with the mod's patch)
        if key == 'main':
            title += ' (or the same game from another region: SLES-50731, SLPM-67527, SLPM-65181)'
        if key == 'cars_3':
            title += ' (or SLUS-21290)'
        lines.append('%s: %s - not found' % (title, 'required' if key in REQUIRED else 'needed for Modern, ' + used))
    return lines


def find_mod_patch(mods_folder):
    """The the mod .xdelta in the Mods folder, or None. Chosen by name and size only for now."""
    best = None
    try:
        for e in os.scandir(mods_folder):
            if not e.name.lower().endswith('.xdelta') or not e.is_file():
                continue
            size = e.stat().st_size
            score = (('spec' in e.name.lower()) * 2 + (size > 100 * 1024 * 1024), size)
            if best is None or score > best[0]:
                best = (score, e.path)
    except OSError:
        return None
    return best[1] if best else None


def mod_status(cfg):
    """(state, plain message) for the mod: 'patched', 'can_patch', 'need_beta', 'need_patch' or 'missing'.
    Version 1 only reports; the patch is applied by Modern mode later."""
    if cfg.disc('mod_patched'):
        return 'patched', 'The mod: the patched image is present.'
    beta = cfg.disc('mod_base')
    patch = find_mod_patch(cfg.folder('Mods'))
    if beta and patch:
        return 'can_patch', 'The mod: the Online Beta and the patch are present (applied by Modern mode).'
    if beta:
        return 'need_patch', "The mod: the Online Beta is present; put the mod's .xdelta in Mods/."
    if patch:
        return 'need_beta', 'The mod: the patch is present; disc SCUS-97436 (Online Beta) is needed in ISO/.'
    return 'missing', 'The mod: not found (optional, Modern mode).'

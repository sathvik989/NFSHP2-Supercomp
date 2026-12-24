"""Finding the user's discs: a small ISO 9660 reader and the table of discs the build knows.

A disc is recognised by its boot program (SYSTEM.CNF's BOOT2 line) and that program's SHA-1, so how it was ripped
does not matter. Only the boot program is hashed, never the whole image. Standard library only.
"""
import hashlib
import os
import re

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
REQUIRED = ('main',)

# Which of our discs a boot program's ID belongs to (for a disc that is not the version needed).
HINTS = []
NAMES = {'main': 'Disc SLUS-20362', 'cars_1': 'Disc SCUS-97328', 'mod_base': 'Disc SCUS-97436',
         'mod_patched': 'Disc SCUS-97436', 'cars_2': 'Disc PBPX-95503', 'cars_3': 'Disc SLES-53639'}

NOT_READ = ('.bin', '.cue', '.chd')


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
            with open(self.path, 'rb') as f:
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
        with open(self.path, 'rb') as f:
            f.seek(extent * SECTOR)
            return f.read(size)


def read_iso(path):
    """An Iso for an ISO 9660 image, or None when the file has no ISO 9660 volume descriptor."""
    try:
        with open(path, 'rb') as f:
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
    for row in KNOWN:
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
    if row:
        return Disc(row[0], row[1], path, bootname, sha1, True, 'OK', row[4])
    key = _hint(bootname, iso.volume)
    if key:
        want = [r for r in KNOWN if r[0] == key][0]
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


def scan(folder):
    """Every disc image in the folder (and one folder deep). Never raises."""
    discs = []
    for p in _candidates(folder):
        ext = os.path.splitext(p)[1].lower()
        if ext in NOT_READ:
            discs.append(_unknown(p, 'this format is not read yet: please convert it to .iso'))
        elif ext == '.iso':
            try:
                d = identify(p)
            except Exception as e:      # a damaged image must not stop the scan
                d = _unknown(p, 'could not be read: %s' % e)
            discs.append(d or _unknown(p, 'not a disc image (no ISO 9660 volume)'))
    return discs


def scan_with_installed(folder, root):
    """scan(folder), and when it has no main disc (SLUS-20362), the installed game's own image (<root>/<the game>/disc/):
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

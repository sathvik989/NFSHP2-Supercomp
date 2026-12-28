"""Tests for portsetup.discs: tiny ISO 9660 images made here, plus an optional read-only check of real discs.

Real discs: set PORT_SETUP_TEST_DISCS to a ':'-separated list of images (skipped when unset).
"""
import hashlib
import os
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from portsetup import discs              # noqa: E402
from portsetup.core import Config        # noqa: E402

S = 2048


def _record(name, extent, size, is_dir):
    n = len(name)
    length = 33 + n + (n % 2 == 0)
    r = bytearray(length)
    r[0] = length
    r[2:10] = extent.to_bytes(4, 'little') + extent.to_bytes(4, 'big')
    r[10:18] = size.to_bytes(4, 'little') + size.to_bytes(4, 'big')
    r[25] = 2 if is_dir else 0
    r[32] = n
    r[33:33 + n] = name
    return bytes(r)


def make_iso(path, files, volume='TEST', subdir=None):
    """A minimal ISO 9660 image: files {name: bytes} in the root, and optionally subdir (name, {name: bytes})."""
    root_lba, sub_lba, data_lba = 18, 19, 20
    blobs, entries, sub_entries = [], [], []
    lba = data_lba

    def place(name, data, into):
        nonlocal lba
        into.append(_record(name.encode() + b';1', lba, len(data), False))
        blobs.append((lba, data))
        lba += max(1, (len(data) + S - 1) // S)

    for name, data in files.items():
        place(name, data, entries)
    if subdir:
        for name, data in subdir[1].items():
            place(name, data, sub_entries)
    dot = lambda lb, b: _record(b, lb, S, True)
    root = dot(root_lba, b'\x00') + dot(root_lba, b'\x01') + b''.join(entries)
    if subdir:
        root += _record(subdir[0].encode(), sub_lba, S, True)
    sub = dot(sub_lba, b'\x00') + dot(root_lba, b'\x01') + b''.join(sub_entries)
    pvd = bytearray(S)
    pvd[0:7] = b'\x01CD001\x01'
    pvd[40:72] = volume.encode().ljust(32)
    pvd[128:130] = S.to_bytes(2, 'little')
    pvd[156:156 + 34] = _record(b'\x00', root_lba, S, True)
    term = bytearray(S)
    term[0:7] = b'\xffCD001\x01'
    with open(path, 'wb') as f:
        f.write(bytes(16 * S) + pvd + term + root.ljust(S, b'\x00') + sub.ljust(S, b'\x00'))
        for at, data in blobs:
            f.seek(at * S)
            f.write(data)
        f.seek(lba * S)
        f.write(bytes(S))


def ps2_iso(path, boot, program, volume='TEST'):
    cnf = ('BOOT2 = cdrom0:\\%s;1\r\nVER = 1.00\r\nVMODE = NTSC\r\n' % boot).encode()
    make_iso(path, {'SYSTEM.CNF': cnf, boot: program}, volume)


class Synthetic(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = self.tmp.name
        self.program = b'fake boot program'
        self.sha = hashlib.sha1(self.program).hexdigest()
        discs.BY_SHA1[self.sha] = ('main', 'Disc SLUS-20362', 'SLUS_203.62', self.sha,
                                   'the game (required)')

    def tearDown(self):
        del discs.BY_SHA1[self.sha]
        self.tmp.cleanup()

    def p(self, *names):
        return os.path.join(self.dir, *names)

    def test_reader(self):
        make_iso(self.p('a.iso'), {'A.TXT': b'hello', 'BIG.BIN': b'x' * 5000}, subdir=('DIR', {'B.DAT': b'b'}))
        iso = discs.read_iso(self.p('a.iso'))
        self.assertEqual(set(iso.files()), {'A.TXT', 'BIG.BIN', 'DIR/B.DAT'})
        self.assertEqual(iso.read('a.txt'), b'hello')
        self.assertEqual(iso.read('BIG.BIN'), b'x' * 5000)
        self.assertEqual(iso.read('DIR/B.DAT'), b'b')
        self.assertEqual(iso.volume, 'TEST')

    def test_known(self):
        ps2_iso(self.p('game.iso'), 'SLUS_203.62', self.program)
        d = discs.identify(self.p('game.iso'))
        self.assertTrue(d.known)
        self.assertEqual((d.key, d.boot, d.sha1, d.message), ('main', 'SLUS_203.62', self.sha, 'OK'))

    def test_other_region(self):
        # no names of games in the setup: a disc that is not one of ours is only named by its ID
        ps2_iso(self.p('eu.iso'), 'SLES_999.99', b'other', volume='SOMEDISC')
        d = discs.identify(self.p('eu.iso'))
        self.assertFalse(d.known)
        self.assertEqual(d.key, 'unknown')
        self.assertIn('SLES_999.99', d.message)

    def test_same_boot_other_hash(self):
        ps2_iso(self.p('v.iso'), 'SCUS_973.28', b'v1.00')
        d = discs.identify(self.p('v.iso'))
        self.assertFalse(d.known)
        self.assertIn('different version', d.message)

    def test_unknown_ps2(self):
        ps2_iso(self.p('x.iso'), 'SLUS_111.11', b'some other game', volume='SOMETHING')
        d = discs.identify(self.p('x.iso'))
        self.assertEqual((d.key, d.known, d.boot), ('unknown', False, 'SLUS_111.11'))

    def test_not_ps2_and_not_disc(self):
        make_iso(self.p('data.iso'), {'README.TXT': b'hi'})
        self.assertEqual(discs.identify(self.p('data.iso')).key, 'unknown')
        with open(self.p('junk.iso'), 'wb') as f:
            f.write(b'not a disc' * 100)
        self.assertIsNone(discs.identify(self.p('junk.iso')))
        self.assertIsNone(discs.identify(self.p('missing.iso')))

    def test_scan(self):
        os.makedirs(self.p('sub folder'))
        ps2_iso(self.p('sub folder', 'My Game (USA) [!] ü.ISO'), 'SLUS_203.62', self.program)
        with open(self.p('track.bin'), 'wb') as f:
            f.write(b'\0' * 10)
        with open(self.p('broken.iso'), 'wb') as f:
            f.write(b'')
        with open(self.p('notes.txt'), 'w') as f:
            f.write('ignored')
        found = discs.scan(self.dir)
        names = {os.path.basename(d.path): d for d in found}
        self.assertEqual(set(names), {'My Game (USA) [!] ü.ISO', 'track.bin', 'broken.iso'})
        self.assertTrue(names['My Game (USA) [!] ü.ISO'].known)
        self.assertIn('the setup reads .iso, and .bin with its .cue', names['track.bin'].message)
        self.assertEqual(names['broken.iso'].key, 'unknown')
        self.assertEqual(discs.scan(self.p('no such folder')), [])

    def raw(self, iso, name, mode=2, stride=2352, cue=None):
        with open(self.p(iso), 'rb') as f, open(self.p(name), 'wb') as out:
            for n, data in enumerate(iter(lambda: f.read(S), b'')):
                head = discs.SYNC + bytes(((n + 150) // 4500, (n + 150) // 75 % 60, (n + 150) % 75, mode)) + bytes(8 if mode == 2 else 0)
                out.write((head + data.ljust(S, b'\0')).ljust(stride, b'\xee'))
        if cue:
            with open(self.p(cue), 'w') as f:
                f.write('FILE "%s" BINARY\n  TRACK 01 MODE%d/2352\n    INDEX 01 00:00:00\n' % (name, mode))

    def car_disc(self, name='cd.iso'):
        sha = hashlib.sha1(b'car disc').hexdigest()
        discs.BY_SHA1[sha] = ('cars_3', 'Disc SLES-53639', 'SLES_536.39', sha, 'one added car')
        self.addCleanup(discs.BY_SHA1.pop, sha)
        ps2_iso(self.p(name), 'SLES_536.39', b'car disc')

    def test_raw_reader(self):
        make_iso(self.p('a.iso'), {'A.TXT': b'hello', 'BIG.BIN': bytes(range(256)) * 40}, subdir=('DIR', {'B.DAT': b'b'}))
        plain = discs.read_iso(self.p('a.iso'))
        with open(self.p('a.iso'), 'rb') as f:
            whole = f.read()
        for mode, stride in ((1, 2352), (2, 2352), (2, 2448)):
            self.raw('a.iso', 'a.bin', mode, stride)
            iso = discs.read_iso(self.p('a.bin'))
            self.assertEqual(iso.files(), plain.files())
            for n in plain.files():
                self.assertEqual(iso.read(n), plain.read(n))
            with discs.open_image(self.p('a.bin')) as f:
                self.assertEqual(f.read(), whole)
                for at, n in ((0, 1), (2047, 2), (2048, 2048), (5000, 9000), (len(whole) - 3, 10)):
                    f.seek(at)
                    self.assertEqual(f.read(n), whole[at:at + n])

    def test_bin_cue(self):
        self.car_disc()
        self.raw('cd.iso', 'My Disc (En,Fr).bin', cue='My Disc (En,Fr).cue')
        os.remove(self.p('cd.iso'))
        found = discs.scan(self.dir)            # one disc, not two rows
        self.assertEqual([(os.path.basename(d.path), d.known, d.key) for d in found], [('My Disc (En,Fr).bin', True, 'cars_3')])
        os.rename(self.p('My Disc (En,Fr).bin'), self.p('renamed.bin'))
        found = {os.path.basename(d.path): d for d in discs.scan(self.dir)}
        self.assertTrue(found['renamed.bin'].known)         # the .bin is read without its .cue
        self.assertIn('put My Disc (En,Fr).bin next to it', found['My Disc (En,Fr).cue'].message)

    def test_cue_forms(self):
        """(issue 14) Redump's names and the forms a .cue comes in: CRLF, a BOM, MODE1 / MODE2, the folder given with / at its end."""
        n = 'Ford Street Racing (Europe) (En,Fr,De,Es,It)'
        self.car_disc()
        os.makedirs(self.p('my discs'))
        self.raw('cd.iso', os.path.join('my discs', n + '.bin'))
        cue = os.path.join(self.p('my discs'), n + '.cue')
        for kind in ('MODE2/2352', 'MODE1/2352'):
            for start in (b'', b'\xef\xbb\xbf'):
                for named in (n + '.bin', n.upper() + '.BIN', 'D:\\dumps\\' + n + '.bin'):
                    with open(cue, 'wb') as f:
                        f.write(start + ('FILE "%s" BINARY\r\n  TRACK 01 %s\r\n    INDEX 01 00:00:00\r\n' % (named, kind)).encode())
                    self.assertEqual([os.path.basename(x) for x in discs.cue_files(cue)], [named.split('\\')[-1]])
                    for folder in (self.p('my discs'), self.p('my discs').replace(os.sep, '/') + '/', self.p('.')):
                        found = [os.path.basename(d.path) for d in discs.scan(folder) if not d.path.endswith('.iso')]
                        self.assertEqual(found, [n + '.bin'])       # (no line for the .cue: its .bin is there)

    def test_us_car_disc(self):
        row = discs.BY_SHA1['a944a453826ab5cf84b6da56205ccf903a5f15fb']
        self.assertEqual(row[:3], ('cars_3', 'Disc SLUS-21290', 'SLUS_212.90'))
        self.assertEqual(discs.KNOWN[-1][0], 'cars_3')
        ps2_iso(self.p('us.iso'), 'SLUS_212.90', b'another version')
        self.assertIn('SLES_536.39', discs.identify(self.p('us.iso')).message)

    def test_cue_with_music(self):
        self.car_disc()
        self.raw('cd.iso', 'd (Track 1).bin')
        os.remove(self.p('cd.iso'))
        with open(self.p('d (Track 2).bin'), 'wb') as f:
            f.write(bytes(5000))
        with open(self.p('d.cue'), 'w') as f:
            f.write('FILE "d (Track 1).bin" BINARY\n TRACK 01 MODE2/2352\nFILE "d (Track 2).bin" BINARY\n TRACK 02 AUDIO\n')
        self.assertEqual([(os.path.basename(d.path), d.known) for d in discs.scan(self.dir)], [('d (Track 1).bin', True)])

    def test_main_disc_must_be_iso(self):       # the game itself opens it
        ps2_iso(self.p('g.iso'), 'SLUS_203.62', self.program)
        self.raw('g.iso', 'raw.bin')
        os.rename(self.p('g.iso'), self.p('plain.bin'))
        found = {os.path.basename(d.path): d for d in discs.scan(self.dir)}
        self.assertFalse(found['raw.bin'].known or found['plain.bin'].known)
        self.assertIn('convert it to .iso', found['raw.bin'].message)
        self.assertIn('rename it to end in .iso', found['plain.bin'].message)

    def test_formats_not_read(self):
        for n in ('a.chd', 'b.zip'):
            open(self.p(n), 'wb').close()
        for d in discs.scan(self.dir):
            self.assertEqual(d.message, 'this format is not read: the setup reads .iso, and .bin with its .cue')

    def test_summary(self):
        self.assertTrue(discs.summary([])[0].startswith('Disc SLUS-20362 (or the same game from another region'))
        self.assertTrue(discs.summary([])[0].endswith('required - not found'))
        ps2_iso(self.p('game.iso'), 'SLUS_203.62', self.program)
        lines = discs.summary(discs.scan(self.dir))
        self.assertTrue(any(l.startswith('Disc SLUS-20362: found') for l in lines))
        self.assertFalse(any('required - not found' in l for l in lines))

    def test_mod(self):
        os.makedirs(self.p('Mods'))
        cfg = Config(root=self.dir, source=self.dir)
        self.assertEqual(discs.mod_status(cfg)[0], 'missing')
        with open(self.p('Mods', 'mod v1.10.xdelta'), 'wb') as f:
            f.write(b'x')
        self.assertTrue(discs.find_mod_patch(self.p('Mods')).endswith('.xdelta'))
        self.assertEqual(discs.mod_status(cfg)[0], 'need_beta')
        cfg.discs = [discs.Disc('mod_base', '', '', '', '', True, 'OK', '')]
        self.assertEqual(discs.mod_status(cfg)[0], 'can_patch')
        cfg.discs.append(discs.Disc('mod_patched', '', '', '', '', True, 'OK', ''))
        self.assertEqual(discs.mod_status(cfg)[0], 'patched')


REAL = [p for p in os.environ.get('PORT_SETUP_TEST_DISCS', '').split(':') if p]


@unittest.skipUnless(REAL, 'PORT_SETUP_TEST_DISCS not set')
class Real(unittest.TestCase):
    def test_real_discs(self):
        for path in REAL:
            t = time.time()
            d = discs.identify(path)
            took = time.time() - t
            print('\n  %-16s known=%s %.2f s  %s' % (d and d.key, d and d.known, took, os.path.basename(path)))
            self.assertIsNotNone(d, path)
            self.assertTrue(d.known, '%s: %s' % (path, d.message))
            self.assertLess(took, 5.0)


if __name__ == '__main__':
    unittest.main()

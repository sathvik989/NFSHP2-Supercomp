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
        self.assertEqual(names['track.bin'].message, 'this format is not read yet: please convert it to .iso')
        self.assertEqual(names['broken.iso'].key, 'unknown')
        self.assertEqual(discs.scan(self.p('no such folder')), [])

    def test_summary(self):
        self.assertIn('Disc SLUS-20362: required - not found', discs.summary([]))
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

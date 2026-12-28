"""Tests for portsetup.regions: the game's disc of every region. Real programs, read only: PORT_SETUP_TEST_PROGRAMS, a folder
with SLUS_203.62, SLPM_675.27 and SLPM_651.81 (skipped when unset)."""
import hashlib
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from portsetup import asia_moves, discs, regions     # noqa: E402
from test_discs import ps2_iso                       # noqa: E402


class Table(unittest.TestCase):
    def test_find(self):
        self.assertEqual(regions.find(regions.US_SHA1, 'SLUS_203.62').name, 'US')
        self.assertEqual(regions.find(regions.US_SHA1, 'sles_507.31').name, 'Europe v1.00')
        self.assertIsNone(regions.find('0' * 40, 'SLUS_203.62'))
        for r in regions.REGIONS:
            self.assertEqual(discs.BY_SHA1[r.sha1][0], 'main')

    def test_moves(self):
        lists = asia_moves.lists()
        self.assertEqual([(by, code) for by, code, _ in lists], [(8, True), (16, True), (8, False), (16, False)])
        self.assertEqual(sum(len(p) for _, _, p in lists), 11941)
        for _, code, places in lists:
            self.assertEqual(places, sorted(set(places)))
            self.assertTrue(all((0x100000 <= a < 0x2AA9A0) == code for a in places))

    def test_not_one(self):
        with self.assertRaises(ValueError):
            regions.us_layout(b'x' * 100)
        with self.assertRaises(ValueError):
            regions.us_layout(bytes(regions.SIZE))
        self.assertEqual(regions.program_in_us_layout(regions.REGIONS[0], b'as it is'), b'as it is')

    def test_unknown_version(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, 'x.iso')
            ps2_iso(p, 'SLES_507.31', b'another version')
            found = discs.identify(p)
            self.assertFalse(found.known)
            self.assertIn('SLES-50731, but its program is not one the setup knows', found.message)


@unittest.skipUnless(os.environ.get('PORT_SETUP_TEST_PROGRAMS'), 'no programs')
class Real(unittest.TestCase):
    def test_programs(self):
        def read(n):
            with open(os.path.join(os.environ['PORT_SETUP_TEST_PROGRAMS'], n), 'rb') as f:
                return f.read()
        us, korea, asia = (read(n) for n in ('SLUS_203.62', 'SLPM_675.27', 'SLPM_651.81'))
        for p in (korea, asia):
            r = regions.find(hashlib.sha1(p).hexdigest(), 'x')
            got = regions.program_in_us_layout(r, p)
            other = [i for i in range(len(us)) if us[i] != got[i]]
            # only the function that makes the save's name (0x0012DEE0, 524 bytes) is another
            self.assertTrue(0x2EEE0 <= other[0] and other[-1] < 0x2F0EC)
        with self.assertRaises(ValueError):
            regions.us_layout(us)


if __name__ == '__main__':
    unittest.main()

"""Tests for portsetup.modern.tracks (the new tracks), tracks_collision (the collision differences) and tracks_archive
(the disc's file archive): small files made here; nothing of the game.

Real disc (optional, read only): PORT_SETUP_TEST_DISCS = images (':'-separated); the main disc's archive must hold every
file the track builders read.
"""
import json
import os
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from portsetup import core, discs                      # noqa: E402
from portsetup.modern import errors, tracks, tracks_archive as ta, tracks_collision as tc   # noqa: E402
from test_discs import make_iso                         # noqa: E402


def poly(k):
    return struct.pack('<8f', *[float(k + i) for i in range(8)])


def tearDownModule():
    errors.unregister()             # (codes a failing step added: core's own table as it was for other tests)


class Collision(unittest.TestCase):
    def test_round_trip(self):
        a = [poly(i) for i in range(10)]
        b = [poly(100 + i) for i in range(5)]
        frozen = a[2:6] + b[1:3] + [poly(999)] + a[7:8] + a[2:3]
        diff = tc.make(frozen, [('d11', a), ('fresh', b)])
        self.assertEqual(diff['polygons'], len(frozen))
        self.assertEqual(diff['runs'][0], ['d11', 2, 4])
        self.assertEqual(diff['runs'][1], ['fresh', 1, 2])
        self.assertEqual(diff['runs'][2], ['new', poly(999).hex()])
        self.assertEqual(tc.apply(diff, {'d11': a, 'fresh': b}), frozen)
        self.assertTrue(tc.needs_fresh(diff))
        self.assertEqual(tc.disc_routes(diff), [11])

    def test_no_source_polygon_written(self):
        a = [poly(i) for i in range(4)]
        diff = tc.make(a[::-1], [('d11', a)])
        self.assertFalse([r for r in diff['runs'] if r[0] == 'new'])
        text = json.dumps(diff)
        for p in a:
            self.assertNotIn(p.hex(), text)

    def test_mismatch(self):
        a = [poly(i) for i in range(4)]
        diff = tc.make(a, [('d11', a)])
        other = list(a)
        other[1] = poly(50)
        with self.assertRaises(ValueError):
            tc.apply(diff, {'d11': other})
        with self.assertRaises(ValueError):
            tc.apply(diff, {})

    def test_frozen_file(self):
        a = [poly(i) for i in range(6)]
        data = tc.frozen_file(a)
        self.assertEqual(data[:4], b'COMP')
        self.assertEqual(tc.polygons(tc.lzc_decompress(data)), a)

    def test_lz(self):
        # a literal block then a back copy (3 bytes from 1 back: an overlapping copy)
        src = b'COMP' + struct.pack('<HHII', 0, 0, 4, 16 + 3 + 2)
        stream = src + bytes([0x02, 0x00]) + b'A' + bytes([0x00, 0x01])
        self.assertEqual(tc.lzc_decompress(stream), b'AAAA')


class Archive(unittest.TestCase):
    def test_read(self):
        with tempfile.TemporaryDirectory() as d:
            one, two = b'route file', b'x' * 3000
            zz = one.ljust(2048, b'\0') + two
            zdir = (struct.pack('<III', ta.name_hash('TRACKS\\TRACKB11.LZC'), 0, len(one)) +
                    struct.pack('<III', ta.name_hash('GLOBAL\\GLOBALB.BUN'), 1, len(two)))
            make_iso(os.path.join(d, 'a.iso'), {}, subdir=('NFSHP2', {'ZDIR.BIN': zdir, 'ZZDATA.BIN': zz}))
            arc = ta.Archive(os.path.join(d, 'a.iso'))
            self.assertTrue(arc.has('TRACKS\\TRACKB11.LZC'))
            self.assertFalse(arc.has('TRACKS\\TRACKB12.LZC'))
            self.assertEqual(arc.read('GLOBAL\\GLOBALB.BUN'), two)
            arc.extract(['TRACKS\\TRACKB11.LZC'], os.path.join(d, 'out'))
            with open(os.path.join(d, 'out', 'TRACKS', 'TRACKB11.LZC'), 'rb') as f:
                self.assertEqual(f.read(), one)

    def test_hash(self):
        self.assertEqual(ta.name_hash(''), 0xFFFFFFFF)
        self.assertEqual(ta.name_hash('A'), (0xFFFFFFFF * 33 + 65) & 0xFFFFFFFF)


class Chain(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        src = os.path.join(self.tmp.name, 'src')
        os.makedirs(os.path.join(src, 'scripts', 'tracks'))
        os.makedirs(os.path.join(src, 'data', 'track_editor', 'collision'))
        for name, r in (('b_drawn.json', {'number': 73, 'plan': 'x', 'logo': {'model': 'L'}, 'collision_frozen': 'track_editor/stitched/frozen/TRACKB73_collision.LZC'}),
                        ('a_leg.json', {'number': 70, 'base': 23, 'logo': {'model': 'L'}}),
                        ('c_lot.json', {'number': 72, 'plan': 'x'})):
            with open(os.path.join(src, 'scripts', 'tracks', name), 'w') as f:
                json.dump(r, f)
        for n in ('mini70.json', 'mini73.json', 'mini72.json', 'track_notes.json'):
            open(os.path.join(src, 'data', 'track_editor', n), 'w').close()
        self.cfg = core.Config(root=os.path.join(self.tmp.name, 'root'), source=src, mode='modern')

    def tearDown(self):
        self.tmp.cleanup()

    def test_order_and_cut(self):
        runs = [args for _label, args in tracks.builder_runs(self.cfg)]
        self.assertEqual(runs[0], ['stitch_track.py', os.path.join('scripts', 'tracks', 'a_leg.json')])
        self.assertEqual(runs[1], ['stitch_drawn.py', os.path.join('scripts', 'tracks', 'b_drawn.json')])
        self.assertEqual(runs[-2:], [['track_mini_model.py', '--edit', '70'], ['track_mini_model.py', '--edit', '73']])
        self.assertFalse([a for a in runs if any('c_lot' in x or x == '72' for x in a)])
        logos = [a for a in runs if a[0] == 'track_logo.py']
        self.assertTrue(logos[-1][1].endswith('b_drawn.json'))     # the last logo run's FRONTB is kept

    def test_cut_names(self):
        for n in ('TRACKB72.LZC', 'TEX72TRACK.BIN', 'TEX72LOCATION.BIN', 'LOGOTRACK72R.rgba', 'TRACK72_MINI.bin'):
            self.assertTrue(tracks.cut_name(n), n)
        for n in ('TRACKB73.LZC', 'TEX67TRACK.BIN', 'TRACK720.bin', 'SNOW_ROADS.bin'):
            self.assertFalse(tracks.cut_name(n), n)

    def test_disc_files(self):
        names = tracks.disc_files()
        self.assertIn('TRACKS\\TRACKB62.LZC', names)
        self.assertIn('GLOBAL\\GLOBALB.BUN', names)
        self.assertFalse([n for n in names if '54' in n or '72' in n])

    def test_missing_difference(self):
        with self.assertRaises(core.StepError) as e:
            tracks.TrackTools().run(self.cfg, lambda s: None, lambda f: None, lambda: False)
        self.assertEqual(e.exception.code, 'M712')

    def test_codes_known(self):
        for c in ('M711', 'M712', 'M713', 'M714', 'M715'):
            self.assertIn(c, errors.CODES)                              # (in core's table only once a step fails)


@unittest.skipUnless(os.environ.get('PORT_SETUP_TEST_DISCS'), 'PORT_SETUP_TEST_DISCS not set')
class RealDisc(unittest.TestCase):
    def test_archive_has_the_builders_files(self):
        for path in os.environ['PORT_SETUP_TEST_DISCS'].split(':'):
            d = discs.identify(path)
            if d and d.key == 'main':
                arc = ta.Archive(path)
                self.assertEqual([n for n in tracks.disc_files() if not arc.has(n)], [])


if __name__ == '__main__':
    unittest.main()

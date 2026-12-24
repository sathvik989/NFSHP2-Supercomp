"""Tests for Modern mode's data parts (portsetup.modern: nfsdisc, cardata, layout, police). No game data: tiny images
and numbers made here. The NumPy parts are skipped when NumPy is missing."""
import os
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True

from portsetup.core import Config, StepError     # noqa: E402
from portsetup.modern import cardata, errors, layout, nfsdisc, police  # noqa: E402
from test_discs import make_iso                  # noqa: E402

try:
    import numpy as np
except ImportError:
    np = None


def tearDownModule():
    errors.unregister()             # (the M7xx codes a failing step adds: core's own table as it was for other tests)


class NfsDisc(unittest.TestCase):
    def test_hash(self):
        # h = 0xFFFFFFFF; h = h * 33 + byte
        h = 0xFFFFFFFF
        for c in b'CARS\\X.BIN':
            h = (h * 33 + c) & 0xFFFFFFFF
        self.assertEqual(nfsdisc.path_hash('cars/x.bin'), h)

    def test_archive(self):
        files = {'CARS\\A.BIN': b'first' * 500, 'GLOBAL\\B.BUN': b'second'}
        zz, zdir, sector = b'', b'', 0
        for name, data in files.items():
            zdir += struct.pack('<III', nfsdisc.path_hash(name), sector, len(data))
            pad = (len(data) + 2047) // 2048 * 2048
            zz += data.ljust(pad, b'\0')
            sector += pad // 2048
        with tempfile.TemporaryDirectory() as d:
            iso = os.path.join(d, 'x.iso')
            make_iso(iso, {}, subdir=('NFSHP2', {'ZDIR.BIN': zdir, 'ZZDATA.BIN': zz}))
            arc = nfsdisc.Archive(iso)
            self.assertEqual(arc.read('cars/a.bin'), files['CARS\\A.BIN'])
            self.assertTrue(arc.has('GLOBAL\\B.BUN'))
            self.assertFalse(arc.has('NOPE'))
            out = arc.extract('GLOBAL\\B.BUN', os.path.join(d, 'out'))
            self.assertEqual(open(out, 'rb').read(), b'second')
            self.assertTrue(out.endswith(os.path.join('GLOBAL', 'B.BUN')))


class Lights(unittest.TestCase):
    TABLE = [('head', [0.63694, 0.51251, -2.10391]), ('tail', [-0.55171, 0.72068, 2.32118])]

    def test_split_and_make(self):
        text = '\n'.join(['on head 0 0 1 1 1 1', 'level semi 0.75', 'head 0.6369 0.5125 -2.1039',
                          'brake -0.5517 0.7207 2.3212', 'tail 0.1000 0.2000 0.3000', ''])
        recipe = cardata.split_lights(text, self.TABLE)
        self.assertIn('head @0', recipe)
        self.assertIn('brake @1', recipe)             # (a brake glint on the tail lamp's place)
        self.assertIn('tail 0.1000 0.2000 0.3000', recipe)
        self.assertNotIn('0.6369', recipe)
        self.assertEqual(cardata.make_lights(recipe, self.TABLE), text)

    def test_bad_reference(self):
        with self.assertRaises(StepError) as e:
            cardata.make_lights('head @5', self.TABLE)
        self.assertEqual(e.exception.code, 'M704')


@unittest.skipIf(np is None, 'NumPy missing')
class Damage(unittest.TestCase):
    def test_js_round(self):
        self.assertEqual(list(cardata.js_round(np, np.array([0.5, 1.5, -0.5, -2.5, 2.4]))), [1, 2, 0, -2, 2])

    def test_sector(self):
        box = [-2.0, -1.0, 2.0, 1.0]
        s = cardata.sector_g(np, np.array([1.9, -1.9, 0.0, 0.0]), np.array([0.0, 0.0, 0.9, -0.9]), box)
        self.assertEqual(len(set(s.tolist())), 4)          # front, rear, left, right: four different sectors
        self.assertTrue(all(0 <= v < 32 for v in s))

    def test_diff_round_trip(self):
        keys = np.arange(100, dtype=np.uint32) * 977
        scuff = np.zeros(100, np.uint8)
        mine_k, mine_s = keys.copy(), scuff.copy()
        mine_k[[3, 50]] = [7, 8]
        mine_s[9] = 200
        data = cardata.damage_diff('CORVETTE', (keys, scuff), (mine_k, mine_s))
        diff = cardata.read_diff(data)
        self.assertEqual(diff['donor'], 'CORVETTE')
        self.assertEqual(len(diff['keys']), 2)
        k, s = cardata.apply_diff(diff, (keys, scuff))
        self.assertTrue((k == mine_k).all() and (s == mine_s).all())
        with self.assertRaises(StepError):
            cardata.apply_diff(diff, (keys[:50], scuff[:50]))

    def test_damage_file(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, 'x_DAMAGE.bin')
            k = np.array([1, 2, 3], np.uint32)
            s = np.array([0, 128, 255], np.uint8)
            cardata.write_damage(p, k, s)
            k2, s2 = cardata.read_damage(p)
            self.assertTrue((k2 == k).all() and (s2 == s).all())
            self.assertEqual(open(p, 'rb').read()[:8], b'NFSDMG01')

    def test_copy_on_itself(self):
        # a donor copied onto a body of the same shape: each place takes the dent of the same place
        pos = [(-1.0, -0.5, 0.0), (1.0, -0.5, 0.0), (1.0, 0.5, 0.0), (-1.0, 0.5, 0.0), (0.0, 0.0, 0.5)]
        tris = [0, 1, 4, 1, 2, 4, 2, 3, 4, 3, 0, 4]
        dent = lambda x, y, z: ((z & 63) << 26) | ((y & 63) << 20) | ((x & 63) << 14) | (2 << 8) | (5 << 3)  # noqa: E731
        keys = [dent(1, 2, 3)] * 4 + [dent(0, 0, 4)]
        D = {'pos': [c for p in pos for c in p], 'keys': keys, 'tris': tris,
             'box': [min(p[k] for p in pos) for k in range(3)] + [max(p[k] for p in pos) for k in range(3)], 'scuff': None}
        # the body file's axes: forward = -z, left = -x, up = y
        P = np.array([(-y, z, -x) for x, y, z in pos], np.float32)
        k, s = cardata.copy_dents(P, np.ones(len(P), bool), D)
        self.assertEqual(len(k), 5)
        self.assertTrue(((k >> 8 & 63) == 2).all())       # the colour step carried over
        self.assertTrue(((k >> 3 & 31) == 5).all())       # the zone of the nearest corner
        self.assertTrue((s == 0).all())


def tiny_body(path):
    """a version-3 .gt3m: no textures, one pass-0 part (a box's top and one side) and one pass-1 part"""
    pts = [(-0.8, 0.6, 2.0), (0.8, 0.6, 2.0), (0.8, 0.6, -2.0), (-0.8, 0.6, -2.0), (-0.8, 0.0, 2.0), (-0.8, 0.0, -2.0)]
    def prim(ps, idx):
        head = struct.pack('<iBBHII', -1, ps, 0, 0, len(pts), len(idx)) + struct.pack('<16f', *([0.0] * 16))
        verts = b''.join(struct.pack('<8f4B', x, y, z, 0, 1, 0, 0, 0, 255, 255, 255, 255) for x, y, z in pts)
        return head + verts + struct.pack('<%dH' % len(idx), *idx)
    data = b'GT3M' + struct.pack('<3I', 3, 0, 2) + prim(0, [0, 1, 2, 0, 2, 3, 0, 3, 5, 0, 5, 4]) + prim(1, [0, 1, 2])
    open(path, 'wb').write(data)


@unittest.skipIf(np is None, 'NumPy missing')
class Snow(unittest.TestCase):
    def test_hypot(self):
        import math
        for v in ((3.0, 4.0, 0.0), (1e-3, 2.5, -7.25), (0.1, 0.2, 0.3)):
            self.assertAlmostEqual(cardata.js_hypot(*v), math.hypot(*v), 15)
        self.assertEqual(cardata.js_hypot(0, 0, 0), 0.0)

    def test_coat_and_diff(self):
        with tempfile.TemporaryDirectory() as d:
            body = os.path.join(d, 'x_body3.gt3m')
            tiny_body(body)
            lo, cell, grid = cardata.page_coat(body, 'x')
            self.assertEqual(grid.shape, (40, 56, 128))
            self.assertTrue(grid.max() > 0)                            # the top wears snow
            coat = cardata.snow_file(lo, cell, grid)
            self.assertEqual(len(coat), 44 + 128 * 56 * 40)
            self.assertEqual(coat, cardata.snow_file(*cardata.page_coat(body, 'x')))   # the same bytes every run
            mine = bytearray(coat)
            mine[44 + 5], mine[44 + 1000] = 200, 0
            diff = cardata.snow_diff(coat, bytes(mine))
            self.assertEqual(cardata.apply_snow_diff(coat, diff), bytes(mine))
            with self.assertRaises(StepError):
                cardata.apply_snow_diff(coat[:-1], diff)

    @unittest.skipUnless(os.environ.get('PORT_SETUP_TEST_GT90'), 'set PORT_SETUP_TEST_GT90=<body3.gt3m>:<SNOW.diff>:<SNOW.bin>')
    def test_gt90_real(self):
        body, diff, want = os.environ['PORT_SETUP_TEST_GT90'].split(':')
        coat = cardata.snow_file(*cardata.page_coat(body, 'gt90'))
        self.assertEqual(cardata.apply_snow_diff(coat, open(diff, 'rb').read()), open(want, 'rb').read())


class Layout(unittest.TestCase):
    def cfg(self, root, source):
        return Config(root=root, source=source)

    def test_ship_list(self):
        kinds = {p: k for p, k, _w in layout.SHIP}
        self.assertEqual(kinds['tuning/base_values.json'], 'never')
        self.assertEqual(kinds['tuning/tweak_values.json'], 'never')
        self.assertEqual(kinds['tuning/sim_corvette.txt'], 'strip')
        self.assertEqual(kinds['event_editor/championship.txt'], 'ship')

    def test_strip(self):
        self.assertEqual(layout.strip_comments('# head\na.b = 1   # the game\'s 2\n\nc = 3\n'), 'a.b = 1\nc = 3\n')

    def test_env(self):
        lines = layout.launcher_lines(None)
        self.assertTrue(any('NFS_DATA_DIR' in l for l in lines))
        self.assertTrue(any('NFS_EXPORTS_DIR' in l for l in lines))
        self.assertTrue(any('NFS_MODE' in l and 'modern' in l for l in lines))

    def test_stage_and_copy(self):
        with tempfile.TemporaryDirectory() as d:
            dev, source, root = (os.path.join(d, n) for n in ('dev', 'src', 'root'))
            for rel, text in (('tuning/extreme_plus.txt', '# note\nx.y = 1 # the game\'s 0.5\n'),
                              ('tuning/base_values.json', '{"secret": 1}'), ('tuning/studio/46_4.txt', 'a 1\n'),
                              ('event_editor/championship.txt', 'event 33 class E\n'), ('rt_tune/current.txt', 'key 1')):
                os.makedirs(os.path.dirname(os.path.join(dev, rel)), exist_ok=True)
                open(os.path.join(dev, rel), 'w').write(text)
            got = dict(layout.stage(dev, os.path.join(source, 'data', 'modern'), log=lambda *_: None))
            self.assertNotIn('tuning/base_values.json', got)
            self.assertNotIn('rt_tune/current.txt', got)
            self.assertEqual(got['tuning/extreme_plus.txt'], 'strip')
            cfg = self.cfg(root, source)
            lines = []
            step = layout.ModernData()
            step.run(cfg, lines.append, lambda f: None, lambda: False)
            ex = os.path.join(layout.data(cfg), 'tuning', 'extreme_plus.txt')
            self.assertEqual(open(ex).read(), 'x.y = 1\n')
            self.assertTrue(os.path.isdir(layout.exports(cfg)))
            # the user's own change survives the next run
            open(ex, 'w').write('x.y = 2\n')
            step.run(cfg, lines.append, lambda f: None, lambda: False)
            self.assertEqual(open(ex).read(), 'x.y = 2\n')
            self.assertIn('1 of yours kept', lines[-1])

    def test_missing(self):
        with tempfile.TemporaryDirectory() as d:
            with self.assertRaises(StepError) as e:
                layout.ModernData().run(self.cfg(d, d), print, lambda f: None, lambda: False)
            self.assertEqual(e.exception.code, 'M701')


class Police(unittest.TestCase):
    def test_lists(self):
        self.assertIn('CARS\\TEXTURES.BIN', police.DISC_FILES)
        self.assertTrue(set(police.LEGACY_ROOF) <= set(police.CARS))
        for end in police.SHIPPED:                         # only the saves ship, never a made skin
            self.assertNotIn('SKIN1', end)

    def test_legacy_roof(self):
        body = {'strips': [{'pos': [(0.0, 0.0, 1.2), (0.5, 0.1, 1.3), (0.5, 0.6, 1.9), (2.0, 0.0, 1.0)]}]}
        self.assertEqual(police.legacy_roof_top(body, -0.1, 0.6), 1.3)


if __name__ == '__main__':
    unittest.main()

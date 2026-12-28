"""Tests for portsetup.modern (the added cars): the GT4 volume reader on a tiny volume made here, the patch applier,
the table templates, the step list. Nothing outside temporary folders is written; no disc or tool is needed.

Real discs (read only): PORT_SETUP_TEST_GT4 = a disc image of the cars_1 or mod_patched kind, and optionally
PORT_SETUP_TEST_GT4_LIST = the C++ reader's list of it (volume, path, size, stored, packed per line).
"""
import os
import struct
import sys
import tempfile
import unittest
import zlib

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from portsetup.core import Config, Disc            # noqa: E402
from portsetup.modern import cars, errors, gt4vol, patchfile, rows   # noqa: E402
from test_discs import make_iso                    # noqa: E402

PAGE = 0x800


def deflate_raw(data):
    c = zlib.compressobj(9, zlib.DEFLATED, -15)
    return c.compress(data) + c.flush()


def entries_page(items):
    """One index page of kind 0: items [(key bytes, value bytes)], the slots at its end (last slot = first item)."""
    page = bytearray(PAGE)
    struct.pack_into('<hhii', page, 0, 0, 2 * len(items), -1, -1)
    at = 0x0C
    for k, (key, value) in enumerate(items):
        row = PAGE - 8 * (k + 1)
        page[at:at + len(key)] = key
        page[at + len(key):at + len(key) + len(value)] = value
        struct.pack_into('<HHHH', page, row, at, len(key), at + len(key), len(value))
        at += len(key) + len(value)
    return bytes(page)


def make_volume(files):
    """A GT4 volume: files [(folder, name, data, packed)] under folder ids 2.. (1 is the root '.')."""
    folders = {'': 1}
    items = [(struct.pack('>I', 0) + b'.', b'\x00' + struct.pack('<I', 1))]
    for folder, _, _, _ in files:
        if folder and folder not in folders:
            folders[folder] = len(folders) + 1
            items.append((struct.pack('>I', 1) + folder.encode(), b'\x00' + struct.pack('<I', folders[folder])))
    data, page_no = b'', 0
    for folder, name, body, packed in files:
        stored = (struct.pack('<Ii', gt4vol.PACKED_MAGIC, -len(body)) + deflate_raw(body)) if packed else body
        key = struct.pack('>I', folders[folder]) + name.encode()
        if packed:
            value = b'\x02' + struct.pack('<IIII', page_no, 0, len(stored), len(body))
        else:
            value = b'\x01' + struct.pack('<III', page_no, 0, len(stored))
        items.append((key, value))
        data += stored.ljust((len(stored) + PAGE - 1) // PAGE * PAGE, b'\x00')
        page_no += (len(stored) + PAGE - 1) // PAGE
    page = deflate_raw(bytes(b ^ 0x55 for b in entries_page(items)))
    ends = [0x48, 0x48 + len(page)]
    size = 0x48 + len(page)
    index_pages = (size + PAGE - 1) // PAGE
    hdr = bytearray(0x48)
    struct.pack_into('<IHHIIHH', hdr, 0, gt4vol.MAGIC, 1, 3, size, index_pages, PAGE, 1)
    for i, e in enumerate(ends):
        struct.pack_into('<I', hdr, 0x40 + 4 * i, e ^ ((gt4vol.PAGE_KEY * (i + 1)) & 0xFFFFFFFF))
    index = (bytes(hdr) + page).ljust(index_pages * PAGE, b'\x00')
    front = struct.pack('<IHH', gt4vol.MAGIC, 2, 2).ljust(PAGE, b'\x00')     # the unused front table's page
    return front + index + data


def tearDownModule():
    errors.unregister()             # (codes a failing step added: core's own table as it was for other tests)


class Gt4Volume(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.files = [('', 'readme', b'plain bytes', False), ('car', 'menu.bin', bytes(range(256)) * 40, True),
                      ('car', 'small', b'x', False)]
        self.iso = os.path.join(self.tmp.name, 'disc.iso')
        make_iso(self.iso, {'SYSTEM.CNF': b'BOOT2 = cdrom0:\\SCUS_973.28;1\n', 'GT4.VOL': make_volume(self.files)})

    def tearDown(self):
        self.tmp.cleanup()

    def test_list(self):
        got = [(f.volume, f.path, f.size, f.packed) for f in gt4vol.list_files(self.iso)]
        self.assertEqual(got, [('GT4.VOL', 'readme', 11, False), ('GT4.VOL', 'car/menu.bin', 10240, True),
                               ('GT4.VOL', 'car/small', 1, False)])

    def test_extract_and_filter(self):
        out = os.path.join(self.tmp.name, 'out')
        self.assertEqual(gt4vol.extract(self.iso, out, ['car']), 2)
        with open(os.path.join(out, 'car', 'menu.bin'), 'rb') as f:
            self.assertEqual(f.read(), bytes(range(256)) * 40)
        self.assertFalse(os.path.exists(os.path.join(out, 'readme')))
        self.assertEqual(gt4vol.extract(self.iso, out, ['car']), 2)       # a second run keeps the files

    def test_bad_packed(self):
        with self.assertRaises(gt4vol.FormatError):
            gt4vol.unpack(b'\x00' * 16, 4)

    @unittest.skipUnless(os.environ.get('PORT_SETUP_TEST_GT4'), 'no real disc given')
    def test_real_disc_list(self):
        files = gt4vol.list_files(os.environ['PORT_SETUP_TEST_GT4'])
        self.assertGreater(len(files), 1000)
        ref = os.environ.get('PORT_SETUP_TEST_GT4_LIST')
        if ref:
            with open(ref) as f:
                want = f.read().splitlines()
            self.assertEqual(['%s\t%s\t%d\t%d\t%d' % (v.volume, v.path, v.size, v.stored, v.packed) for v in files], want)


class Patch(unittest.TestCase):
    def test_apply(self):
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, 'src'))
            with open(os.path.join(d, 'src', 'a.c'), 'w') as f:
                f.write('one\ntwo\nthree\nfour\n')
            diff = ('--- a/src/a.c\n+++ b/src/a.c\n@@ -1,4 +1,4 @@\n one\n-two\n+TWO\n three\n four\n')
            patchfile.apply(diff, d)
            with open(os.path.join(d, 'src', 'a.c')) as f:
                self.assertEqual(f.read(), 'one\nTWO\nthree\nfour\n')
            with self.assertRaises(patchfile.PatchError):
                patchfile.apply(diff, d)                    # the old lines are gone now


class Templates(unittest.TestCase):
    TABLE = ('// generated\n'
             '// car 70, the Example (GT4 ex_01 / exam0001)\n'
             'constexpr EngineFigures kExampleEngine = {900.0f, 7000.0f, 7500.0f,\n'
             '    {21.50f, 23.25f}, 3.540f, {3.100f, 2.000f}, 420.0f, 1.0f, 2, 2};\n'
             'constexpr Paint kExamplePaints[] = {\n'
             '    {1, 0, "Deep Red", 0x10107F, 1, 2, 1},\n'
             '};\n'
             '    {70, "exam0001", "00123", "the Example", "normal0"},\n')
    VALUES = {70: {'curve2000:.2f': '21.50', 'curve2500:.2f': '23.25', 'final:.3f': '3.540', 'gear0:.3f': '3.100',
                   'paint1': 'Deep Red', 'gs1': '0x10107F', 'code': 'exam0001', 'sound': '00123'}}

    def test_round_trip(self):
        tpl, left = rows.make_template(self.TABLE, self.VALUES)
        self.assertNotIn('Deep Red', tpl)
        self.assertNotIn('21.50', tpl)
        self.assertIn('@@70:paint1@@', tpl)
        self.assertEqual(rows.fill(tpl, self.VALUES), self.TABLE)
        self.assertIn('2.000f', left[70])                  # a number the discs did not explain is reported
        self.assertIn((70, 'sound'), rows.tokens(tpl))

    def test_missing_value(self):
        tpl, _ = rows.make_template(self.TABLE, self.VALUES)
        with self.assertRaises(KeyError):
            rows.fill(tpl, {70: {}})

    def test_number_texts(self):
        t = rows.number_texts('wb', 2630, (1, 1000))
        self.assertEqual(t['wb:d'], '2630')
        self.assertEqual(t['wb/1000:.3f'], '2.630')


class Steps(unittest.TestCase):
    def cfg(self, *keys):
        c = Config(root=tempfile.gettempdir(), source='/nonexistent')
        c.discs = [Disc(k, k, '/x/%s.iso' % k, 'B', 's', True, 'OK', '') for k in keys]
        return c

    def test_items_pinned(self):
        for it in cars.ITEMS:
            self.assertTrue(it.size > 0 and len(it.sha256) == 64, it.key)
            self.assertTrue(it.url.startswith('https://'), it.key)

    def test_error_codes(self):
        self.assertTrue(all(k.startswith('M72') and len(k) == 4 for k in cars.ERRORS))
        self.assertTrue(set(cars.ERRORS) <= set(errors.CODES))         # (in core's table only once a step fails)
        self.assertEqual(errors.fail('M721').code, 'M721')
        errors.unregister()

    def test_steps_by_disc(self):
        names = lambda c: [type(s).__name__ for s in cars.build_steps(c)]
        self.assertEqual(names(self.cfg('cars_2')), ['BuildGt3tool', 'PythonLibs', 'Tables', 'ImportCars'])
        every = names(self.cfg('cars_1', 'cars_2', 'cars_3', 'mod_patched'))
        self.assertEqual(every[-3:], ['ImportCars', 'HandCars', 'CarEdits'])  # (the edits only with every car disc)
        full = names(self.cfg('cars_1', 'cars_2', 'mod_base'))
        self.assertEqual(full[0], 'BuildXdelta')
        self.assertIn('PatchSpecII', full)
        self.assertNotIn('BuildXdelta', names(self.cfg('cars_1', 'mod_patched')))      # a patched image needs no xdelta

    def test_car_discs_required(self):
        """(the lead 2026-12-24: Modern needs the car discs) the missing ones named; the first step stops at once."""
        from portsetup.core import StepError
        self.assertEqual(len(cars.missing_discs(self.cfg('main'))), 4)
        self.assertEqual(cars.missing_discs(self.cfg('main', 'cars_1', 'cars_2', 'cars_3', 'mod_patched')), [])
        gone = cars.missing_discs(self.cfg('main', 'cars_1', 'cars_2', 'mod_patched'))
        self.assertEqual(gone, ['disc SLES-53639 (or SLUS-21290)'])
        self.assertIn("the mod's .xdelta", ' '.join(cars.missing_discs(self.cfg('main', 'cars_1', 'cars_2', 'cars_3',
                                                                                  'mod_base'))))
        with self.assertRaises(StepError) as e:
            cars.CheckCarDiscs().run(self.cfg('main'), lambda *_: None, lambda *_: None, lambda: False)
        self.assertEqual(e.exception.code, 'D104')
        self.assertIn('disc PBPX-95503', str(e.exception))

    def test_env_paths(self):
        c = self.cfg('cars_2')
        e = cars.env(c)
        self.assertEqual(e['GT3_ISO'], '/x/cars_2.iso')
        self.assertTrue(e['NFS_EXPORTS_DIR'].endswith(os.path.join('Output', 'data', 'exports')))


if __name__ == '__main__':
    unittest.main()

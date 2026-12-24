import os
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from portsetup import build, uptodate  # noqa: E402


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w') as f:
        f.write(text)


class Closure(unittest.TestCase):
    def test_imports_and_named_scripts(self):
        """A builder's inputs are the scripts it runs and imports; a car script it never touches is not one of them."""
        with tempfile.TemporaryDirectory() as d:
            write(os.path.join(d, 'stitch.py'), 'import os\nimport nfs_formats\nfrom bake.scene import x\nrun("snow.py")\n')
            write(os.path.join(d, 'nfs_formats.py'), 'import struct\n')
            write(os.path.join(d, 'bake', 'scene.py'), 'import numpy\n')
            write(os.path.join(d, 'snow.py'), '')
            write(os.path.join(d, 'gt3_import.py'), 'import nfs_formats\n')
            got = [os.path.relpath(p, d) for p in uptodate.script_closure([d, os.path.join(d, 'bake')], ['stitch.py'])]
            self.assertEqual(sorted(got), sorted(['stitch.py', 'nfs_formats.py', os.path.join('bake', 'scene.py'), 'snow.py']))

    def test_stamp(self):
        with tempfile.TemporaryDirectory() as d:
            a = os.path.join(d, 'a.py')
            write(a, 'x')
            now = uptodate.inputs(files=[a], texts={'disc': '1'}, base=d)
            stamp = os.path.join(d, 'st', 'done.json')
            self.assertFalse(uptodate.ok(stamp, now))
            uptodate.write(stamp, now)
            self.assertTrue(uptodate.ok(stamp, uptodate.inputs(files=[a], texts={'disc': '1'}, base=d)))
            time.sleep(0.01)
            write(a, 'y')
            later = uptodate.inputs(files=[a], texts={'disc': '1'}, base=d)
            self.assertFalse(uptodate.ok(stamp, later))
            self.assertEqual(uptodate.changed(stamp, later), ['a.py'])


class InstallData(unittest.TestCase):
    def test_only_changes(self):
        """(2026-12-24) the game's data: what changed is copied again, the rest left, what is gone removed."""
        with tempfile.TemporaryDirectory() as d:
            src, dst = os.path.join(d, 'src'), os.path.join(d, 'dst')
            write(os.path.join(src, 'track_editor', 'a.json'), 'a')
            write(os.path.join(src, 'b.txt'), 'b')
            build.install_data(src, dst)
            first = os.stat(os.path.join(dst, 'b.txt'))
            write(os.path.join(src, 'track_editor', 'a.json'), 'a2')
            os.remove(os.path.join(src, 'b.txt'))
            write(os.path.join(src, 'c.txt'), 'c')
            build.install_data(src, dst)
            with open(os.path.join(dst, 'track_editor', 'a.json')) as f:
                self.assertEqual(f.read(), 'a2')
            self.assertFalse(os.path.exists(os.path.join(dst, 'b.txt')))
            self.assertTrue(os.path.exists(os.path.join(dst, 'c.txt')))
            self.assertTrue(first.st_size > 0)
            before = os.stat(os.path.join(dst, 'c.txt')).st_mtime_ns
            build.install_data(src, dst)                     # nothing changed: nothing touched
            self.assertEqual(os.stat(os.path.join(dst, 'c.txt')).st_mtime_ns, before)


if __name__ == '__main__':
    unittest.main()

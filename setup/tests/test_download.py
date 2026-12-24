"""The downloader: checking, resuming, unpacking safely. Uses file:// addresses only (no network)."""
import hashlib
import io
import os
import sys
import tarfile
import tempfile
import unittest
import zipfile

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from portsetup import core, download as d  # noqa: E402


def item(path, top='', key='thing'):
    with open(path, 'rb') as f:
        data = f.read()
    return d.Item(key, 'Thing', '1', 'MIT', 'a test', 'file://' + path, len(data), hashlib.sha256(data).hexdigest(), top)


class Downloader(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.t = self.tmp.name
        self.log = []

    def tearDown(self):
        self.tmp.cleanup()

    def p(self, *a):
        return os.path.join(self.t, *a)

    def make_tar(self, name, files, top='pkg-1'):
        with tarfile.open(self.p(name), 'w:gz') as tf:
            for n, data in files.items():
                info = tarfile.TarInfo(top + '/' + n if top else n)
                info.size = len(data)
                tf.addfile(info, io.BytesIO(data))
        return self.p(name)

    def fetch(self, it, folder='dl'):
        return d.fetch(it, self.p(folder), self.log.append, lambda f: None, lambda: False)

    def test_download_and_check(self):
        src = self.make_tar('a.tar.gz', {'bin/tool': b'hello'})
        path = self.fetch(item(src))
        self.assertTrue(os.path.exists(path))
        self.fetch(item(src))
        self.assertIn('a.tar.gz: already downloaded', self.log)

    def test_wrong_checksum_refused(self):
        src = self.make_tar('b.tar.gz', {'x': b'1'})
        it = item(src)
        it.sha256 = '0' * 64
        with self.assertRaises(core.StepError):
            self.fetch(it)
        self.assertFalse(os.path.exists(self.p('dl', 'b.tar.gz')))
        self.assertFalse(os.path.exists(self.p('dl', 'b.tar.gz.part')))

    def test_bad_file_in_folder_replaced(self):
        src = self.make_tar('c.tar.gz', {'x': b'1'})
        os.makedirs(self.p('dl'))
        with open(self.p('dl', 'c.tar.gz'), 'wb') as f:
            f.write(b'broken')
        self.fetch(item(src))
        self.assertEqual(open(self.p('dl', 'c.tar.gz'), 'rb').read(), open(src, 'rb').read())

    def test_unpack_drops_top_folder(self):
        src = self.make_tar('e.tar.gz', {'bin/tool': b'hi', 'README': b'r'})
        it = item(src, top='pkg-1')
        d.unpack(it, src, self.p('out'))
        self.assertEqual(open(self.p('out', 'bin', 'tool'), 'rb').read(), b'hi')

    def test_unpack_refuses_escape(self):
        src = self.make_tar('f.tar.gz', {'../../evil': b'x'}, top='')
        with self.assertRaises(core.StepError):
            d.unpack(item(src), src, self.p('out'))
        self.assertFalse(os.path.exists(self.p('evil')))

    def test_unpack_zip_and_single_file(self):
        z = self.p('g.zip')
        with zipfile.ZipFile(z, 'w') as zf:
            zf.writestr('include/a.h', 'int a;')
        d.unpack(item(z), z, self.p('zout'))
        self.assertTrue(os.path.exists(self.p('zout', 'include', 'a.h')))
        exe = self.p('tool-init')
        with open(exe, 'wb') as f:
            f.write(b'\x7fELF...')
        d.unpack(item(exe), exe, self.p('sout'))
        self.assertTrue(os.access(self.p('sout', 'tool-init'), os.X_OK))

    def test_step_done_after_unpack(self):
        src = self.make_tar('h.tar.gz', {'x': b'1'})
        it = item(src, top='pkg-1')
        cfg = core.Config(root=self.p('root'), source=self.t)
        step = d.Download(it)
        self.assertFalse(step.done(cfg))
        step.run(cfg, self.log.append, lambda f: None, lambda: False)
        self.assertTrue(step.done(cfg))

    def test_manifest_pinned(self):
        for it in d.LINUX:
            if it.key == 'llvm':
                continue                      # pinned with the compiler step
            self.assertTrue(d.pinned(it), it.key)
            self.assertEqual(len(it.sha256), 64)
            self.assertTrue(it.url.startswith('https://'))


if __name__ == '__main__':
    unittest.main()

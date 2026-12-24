"""The sysroot: reading .deb files, unpacking them safely, the linker-script and symlink fixes, the flags it gives.

Every package here is a tiny synthetic .deb made in a temporary folder; nothing is downloaded.
"""
import hashlib
import io
import os
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from portsetup import core, download, sysroot as sr, toolchain as tc  # noqa: E402

LIBC_SO = ('/* GNU ld script\n   Use the shared library, but some functions are only in\n'
           '   the static library, so try that secondarily.  */\nOUTPUT_FORMAT(elf64-x86-64)\n'
           'GROUP ( /lib/x86_64-linux-gnu/libc.so.6 /usr/lib/x86_64-linux-gnu/libc_nonshared.a '
           ' AS_NEEDED ( /lib64/ld-linux-x86-64.so.2 ) )\n')


def ar(members):
    """An `ar` archive from [(name, bytes)]."""
    out = io.BytesIO()
    out.write(b'!<arch>\n')
    for name, body in members:
        out.write(('%-16s%-12d%-6d%-6d%-8s%-10d`\n' % (name, 0, 0, 0, '100644', len(body))).encode())
        out.write(body)
        if len(body) & 1:
            out.write(b'\n')
    return out.getvalue()


def tar(entries, mode='w:xz'):
    """A tar archive from [(name, text)] files and [(name, '->target')] symlinks; names ending '/' are folders."""
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode=mode) as tf:
        for name, body in entries:
            info = tarfile.TarInfo(name)
            if name.endswith('/'):
                info.type = tarfile.DIRTYPE
                tf.addfile(info)
            elif body.startswith('->'):
                info.type = tarfile.SYMTYPE
                info.linkname = body[2:]
                tf.addfile(info)
            else:
                data = body.encode()
                info.size = len(data)
                tf.addfile(info, io.BytesIO(data))
    return out.getvalue()


def deb(entries, data_name='data.tar.xz', mode='w:xz'):
    return ar([('debian-binary', b'2.0\n'), ('control.tar.xz', tar([('./control', 'Package: x\n')])),
               (data_name, tar(entries, mode))])


# what a minimal sysroot needs (sysroot.NEEDED), as package entries
FULL = [('./', ''), ('./usr/include/stdio.h', '/* stdio */'), ('./usr/include/linux/version.h', ''),
        ('./usr/include/x86_64-linux-gnu/bits/types.h', ''), ('./usr/lib/x86_64-linux-gnu/crt1.o', 'o'),
        ('./usr/lib/x86_64-linux-gnu/Scrt1.o', 'o'), ('./usr/lib/x86_64-linux-gnu/crti.o', 'o'),
        ('./usr/lib/x86_64-linux-gnu/crtn.o', 'o'), ('./usr/lib/x86_64-linux-gnu/libc.so', LIBC_SO),
        ('./usr/lib/x86_64-linux-gnu/libc_nonshared.a', '!<arch>\n'),
        ('./lib/x86_64-linux-gnu/libc.so.6', '\x7fELF'), ('./lib/x86_64-linux-gnu/libm.so.6', '\x7fELF'),
        ('./lib/x86_64-linux-gnu/ld-linux-x86-64.so.2', '\x7fELF'),
        ('./lib64/ld-linux-x86-64.so.2', '->/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2'),
        ('./usr/lib/x86_64-linux-gnu/libanl.so', '->/lib/x86_64-linux-gnu/libanl.so.1'),
        ('./usr/lib/x86_64-linux-gnu/gconv/UTF-16.so', 'skip'), ('./usr/share/locale/x.mo', 'skip'),
        ('./usr/share/doc/libc6/copyright', 'LGPL'), ('./usr/share/doc/libc6/changelog.gz', 'skip')]


class Sysroot(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = self.tmp.name
        self.cfg = core.Config(root=self.dir, source=self.dir)

    def tearDown(self):
        self.tmp.cleanup()

    def write(self, name, data):
        p = os.path.join(self.dir, name)
        with open(p, 'wb') as f:
            f.write(data)
        return p

    def unpack(self, entries, **kw):
        dest = os.path.join(self.dir, 'out')
        os.makedirs(dest, exist_ok=True)
        with sr.data_tar(self.write('p.deb', deb(entries, **kw))) as tf:
            sr.extract(tf, dest)
        return dest

    def test_ar_members(self):
        m = sr.ar_members(ar([('a', b'1'), ('data.tar.xz/', b'22'), ('c', b'333')]))
        self.assertEqual(m, [('a', b'1'), ('data.tar.xz', b'22'), ('c', b'333')])

    def test_ar_refuses_other_files(self):
        for bad in (b'PK\3\4 not an ar', ar([('a', b'12345')])[:-2]):
            with self.assertRaises(core.StepError) as c:
                sr.ar_members(bad)
            self.assertEqual(c.exception.code, 'N302')

    def test_data_tar_kinds(self):
        for name, mode in (('data.tar.xz', 'w:xz'), ('data.tar.gz', 'w:gz'), ('data.tar', 'w')):
            dest = self.unpack([('./usr/include/a.h', 'x')], data_name=name, mode=mode)
            self.assertTrue(os.path.isfile(os.path.join(dest, 'usr/include/a.h')))

    def test_zstd_refused(self):
        with self.assertRaises(core.StepError) as c:
            sr.data_tar(self.write('z.deb', ar([('debian-binary', b'2.0\n'), ('data.tar.zst', b'x')])))
        self.assertEqual(c.exception.code, 'N302')

    def test_unpack_keeps_only_wanted(self):
        dest = self.unpack(FULL)
        self.assertEqual(sr.missing(dest), [])
        self.assertFalse(os.path.exists(os.path.join(dest, 'usr/lib/x86_64-linux-gnu/gconv')))
        self.assertFalse(os.path.exists(os.path.join(dest, 'usr/share/locale')))
        self.assertFalse(os.path.exists(os.path.join(dest, 'usr/share/doc/libc6/changelog.gz')))
        self.assertTrue(os.path.isfile(os.path.join(dest, 'usr/share/doc/libc6/copyright')))

    def test_absolute_symlinks_made_relative(self):
        dest = self.unpack(FULL)
        self.assertEqual(os.readlink(os.path.join(dest, 'lib64/ld-linux-x86-64.so.2')),
                         '../lib/x86_64-linux-gnu/ld-linux-x86-64.so.2')
        self.assertEqual(os.readlink(os.path.join(dest, 'usr/lib/x86_64-linux-gnu/libanl.so')),
                         '../../../lib/x86_64-linux-gnu/libanl.so.1')
        self.assertTrue(os.path.isfile(os.path.join(dest, 'lib64/ld-linux-x86-64.so.2')))

    def test_unsafe_paths_refused(self):
        for entries in ([('./usr/lib/../../../evil', 'x')], [('/usr/include/abs.h', 'x')],
                        [('./usr/lib/x', '->../../../../outside')]):
            with self.assertRaises(core.StepError) as c:
                self.unpack(entries)
            self.assertEqual(c.exception.code, 'N303', entries)
        self.assertFalse(os.path.exists(os.path.join(self.dir, 'evil')))

    def test_write_through_link_refused(self):
        """A folder link that points outside cannot be written through (made by hand: the unpacker never makes one)."""
        dest = os.path.join(self.dir, 'out')
        os.makedirs(os.path.join(dest, 'usr'))
        os.symlink(self.dir, os.path.join(dest, 'usr', 'lib'))
        with self.assertRaises(core.StepError) as c:
            self.unpack([('./usr/lib/escape.o', 'x')])
        self.assertEqual(c.exception.code, 'N303')

    def test_linker_script_fix(self):
        fixed = sr.fix_script(LIBC_SO)
        self.assertIn('GROUP ( =/lib/x86_64-linux-gnu/libc.so.6 =/usr/lib/x86_64-linux-gnu/libc_nonshared.a', fixed)
        self.assertIn('AS_NEEDED ( =/lib64/ld-linux-x86-64.so.2 )', fixed)
        self.assertTrue(fixed.startswith('/* GNU ld script'))          # the comment is left alone
        self.assertEqual(sr.fix_script(fixed), fixed)                 # a second fix changes nothing
        self.assertEqual(sr.fix_script('INPUT(/a/b.so)\n'), 'INPUT(=/a/b.so)\n')

    def test_fix_scripts_only_touches_scripts(self):
        dest = self.unpack(FULL + [('./usr/lib/x86_64-linux-gnu/libm.a', 'GROUP ( /usr/lib/x86_64-linux-gnu/libm-2.36.a )\n')])
        self.assertEqual(sr.fix_scripts(dest), ['usr/lib/x86_64-linux-gnu/libc.so', 'usr/lib/x86_64-linux-gnu/libm.a'])
        with open(os.path.join(dest, 'usr/lib/x86_64-linux-gnu/libc.so')) as f:
            self.assertIn('=/lib/x86_64-linux-gnu/libc.so.6', f.read())
        self.assertEqual(sr.fix_scripts(dest), [])

    def test_step(self):
        """The step with packages already in Tools/downloads: unpacks, fixes, is done; a changed stamp is not done."""
        pkgs = [deb(FULL[:10]), deb(FULL[10:])]
        os.makedirs(download.downloads(self.dir))
        items = []
        for i, data in enumerate(pkgs):
            items.append(download.Item('sysroot/p%d' % i, 'p', '1', 'x', 'x', 'https://example.invalid/p%d.deb' % i,
                                       len(data), hashlib.sha256(data).hexdigest()))
            with open(os.path.join(download.downloads(self.dir), 'p%d.deb' % i), 'wb') as f:
                f.write(data)
        step = sr.Sysroot()
        with mock.patch.object(sr, 'ITEMS', items):
            self.assertFalse(step.done(self.cfg))
            step.run(self.cfg, lambda s: None, lambda f: None, lambda: False)
            self.assertTrue(step.done(self.cfg))
            self.assertTrue(tc.has_sysroot(self.cfg))
        self.assertFalse(step.done(self.cfg))                         # other packages: made again

    def test_step_incomplete(self):
        data = deb(FULL[:3])
        os.makedirs(download.downloads(self.dir))
        with open(os.path.join(download.downloads(self.dir), 'p.deb'), 'wb') as f:
            f.write(data)
        it = download.Item('sysroot/p', 'p', '1', 'x', 'x', 'https://example.invalid/p.deb',
                           len(data), hashlib.sha256(data).hexdigest())
        with mock.patch.object(sr, 'ITEMS', [it]):
            with self.assertRaises(core.StepError) as c:
                sr.Sysroot().run(self.cfg, lambda s: None, lambda f: None, lambda: False)
        self.assertEqual(c.exception.code, 'T205')

    def test_items_pinned(self):
        for it in sr.ITEMS:
            self.assertTrue(download.pinned(it), it.key)
            self.assertTrue(it.url.startswith('https://snapshot.debian.org/archive/'), it.url)
            self.assertTrue(it.file.endswith('_amd64.deb'))


class Flags(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.cfg = core.Config(root=self.tmp.name, source=self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def test_no_sysroot(self):
        self.assertFalse(tc.has_sysroot(self.cfg))

    def test_sysroot_in_config_and_cmake(self):
        for p in ('usr/include/stdio.h', 'usr/lib/x86_64-linux-gnu/crt1.o', 'usr/lib/x86_64-linux-gnu/libc.so'):
            p = os.path.join(tc.sysroot(self.cfg), p)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            open(p, 'w').close()
        self.assertTrue(tc.has_sysroot(self.cfg))
        self.assertIn('--sysroot=<CFGDIR>/../../sysroot\n', tc.config_text(self.cfg, False))
        self.assertIn('-DCMAKE_SYSROOT=' + tc.sysroot(self.cfg), tc.cmake_args(self.cfg))


if __name__ == '__main__':
    unittest.main()

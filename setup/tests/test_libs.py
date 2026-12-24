"""Tests of libs.py that need no download and no compiler: the pinned list, the header copies, the generated
headers, SDL's options, the stamps and the error codes."""
import os
import re
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from portsetup import core, download, libs, toolchain as tc  # noqa: E402


def write(path, text=''):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w') as f:
        f.write(text)


class Lists(unittest.TestCase):
    def test_headers_pinned(self):
        for it in libs.HEADERS:
            self.assertTrue(download.pinned(it), it.key)
            self.assertRegex(it.sha256, r'^[0-9a-f]{64}$')
            self.assertTrue(it.key.startswith('desktop/'))
            self.assertTrue(it.url.startswith('https://'))

    def test_unique_files_and_keys(self):
        every = download.items('linux') + libs.HEADERS
        self.assertEqual(len({it.file for it in every}), len(every))
        self.assertEqual(len({it.key for it in every}), len(every))

    def test_copies_name_downloads(self):
        names = {it.key.split('/', 1)[1] for it in libs.HEADERS}
        for name, _, _ in libs.COPY:
            self.assertIn(name, names)

    def test_licenses_permissive_or_lgpl(self):
        for it in libs.HEADERS:
            self.assertTrue(it.license.startswith(('MIT', 'LGPL')), it.key)

    def test_item_lookup(self):
        self.assertEqual(libs.item('sdl2').key, 'sdl2')
        self.assertEqual(libs.item('desktop/wayland').version, '1.26.0')
        with self.assertRaises(KeyError):
            libs.item('nothing')


class Files(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.t = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def test_copy_headers_folder_and_file(self):
        write(os.path.join(self.t, 'src', 'X11', 'a.h'), 'a')
        write(os.path.join(self.t, 'src', 'X11', 'ext', 'b.h'), 'b')
        write(os.path.join(self.t, 'src', 'X11', 'c.h.in'), 'c')
        write(os.path.join(self.t, 'one.h'), 'one')
        out = os.path.join(self.t, 'inc')
        libs.copy_headers(os.path.join(self.t, 'src'), out)
        libs.copy_headers(os.path.join(self.t, 'one.h'), out)
        self.assertTrue(os.path.isfile(os.path.join(out, 'X11', 'a.h')))
        self.assertTrue(os.path.isfile(os.path.join(out, 'X11', 'ext', 'b.h')))
        self.assertFalse(os.path.exists(os.path.join(out, 'X11', 'c.h.in')))
        self.assertTrue(os.path.isfile(os.path.join(out, 'one.h')))

    def test_copy_headers_missing(self):
        with self.assertRaises(core.StepError) as e:
            libs.copy_headers(os.path.join(self.t, 'none'), self.t)
        self.assertEqual(e.exception.code, 'T204')

    def test_fill_and_embed(self):
        self.assertEqual(libs.fill('v @A@.@B@ @', {'A': 1, 'B': '2'}), 'v 1.2 @')
        p = os.path.join(self.t, 'd')
        with open(p, 'wb') as f:
            f.write(b'<!\n')
        self.assertEqual(libs.embed(p, 'x'), 'static const char x[] = {\n\t0x3c, 0x21, 0x0a, \n};\n')

    def test_generated_headers(self):
        root = self.t
        src = os.path.join(root, 'Tools', 'desktop')
        write(os.path.join(src, 'wayland', 'src', 'wayland-version.h.in'),
              '#define WAYLAND_VERSION_MAJOR @WAYLAND_VERSION_MAJOR@\n#define WAYLAND_VERSION "@WAYLAND_VERSION@"\n')
        write(os.path.join(src, 'pulseaudio', 'meson.build'), 'pa_api_version = 12\npa_protocol_version = 35\n')
        write(os.path.join(src, 'pulseaudio', 'src', 'pulse', 'version.h.in'),
              '#define V ("@PA_MAJOR@.@PA_MINOR@.0")\n#define PA_API_VERSION @PA_API_VERSION@\n'
              '#define PA_PROTOCOL_VERSION @PA_PROTOCOL_VERSION@\n')
        inc = os.path.join(root, 'inc')
        libs.generated_headers(root, inc)
        with open(os.path.join(inc, 'wayland-version.h')) as f:
            text = f.read()
        self.assertIn('MAJOR 1\n', text)
        self.assertIn('"1.26.0"', text)
        with open(os.path.join(inc, 'pulse', 'version.h')) as f:
            text = f.read()
        self.assertIn('("17.0.0")', text)
        self.assertIn('PA_API_VERSION 12', text)
        self.assertIn('PA_PROTOCOL_VERSION 35', text)
        self.assertTrue(os.path.isfile(os.path.join(inc, 'X11', 'XlibConf.h')))
        with open(os.path.join(inc, 'xcb', 'xcb.h')) as f:
            self.assertIn('xcb_connection_t', f.read())

    def test_generated_headers_bad_meson(self):
        root = self.t
        src = os.path.join(root, 'Tools', 'desktop')
        write(os.path.join(src, 'wayland', 'src', 'wayland-version.h.in'), '')
        write(os.path.join(src, 'pulseaudio', 'meson.build'), 'nothing\n')
        with self.assertRaises(core.StepError) as e:
            libs.generated_headers(root, os.path.join(root, 'inc'))
        self.assertEqual(e.exception.code, 'T204')

    def test_stamps(self):
        self.assertFalse(libs.stamped(self.t, 'zlib', 'x'))
        libs.write_stamp(self.t, 'zlib', 'x')
        self.assertTrue(libs.stamped(self.t, 'zlib', 'x'))
        self.assertFalse(libs.stamped(self.t, 'zlib', 'y'))
        self.assertFalse(libs.stamped(self.t, 'zlib', 'x', ['lib/libz.a']))
        write(os.path.join(libs.prefix(self.t), 'lib', 'libz.a'))
        self.assertTrue(libs.stamped(self.t, 'zlib', 'x', ['lib/libz.a']))


class Steps(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.cfg = core.Config(root=self.tmp.name, source='')

    def tearDown(self):
        self.tmp.cleanup()

    def test_nothing_done_in_an_empty_folder(self):
        for step in libs.steps(self.cfg):
            self.assertFalse(step.done(self.cfg), step.name)

    def test_order(self):
        names = [s.name for s in libs.steps(self.cfg)]
        self.assertEqual(names[-5:], ['Prepare the desktop header files', 'Build zlib', 'Build SDL2', 'Build GNU make',
                                      'Build jemalloc'])
        self.assertEqual(len(names), len(libs.HEADERS) + 5)

    def test_missing_sources(self):
        for step in (libs.BuildZlib(), libs.BuildSdl2(), libs.BuildMake(), libs.BuildJemalloc(), libs.DesktopHeaders()):
            with self.assertRaises(core.StepError) as e:
                step.run(self.cfg, lambda s: None, lambda f: None, lambda: False)
            self.assertEqual(e.exception.code, 'T201', step.name)

    def test_no_make(self):
        root = self.cfg.root
        os.makedirs(libs.source(root, 'jemalloc'))
        for p in (libs.cmake(root), libs.ninja(root), tc.clang(self.cfg)):
            write(p)
            os.chmod(p, 0o755)
        with self.assertRaises(core.StepError) as e:       # the compiler's configuration files are not written
            libs.BuildJemalloc().run(self.cfg, lambda s: None, lambda f: None, lambda: False)
        self.assertIn('compiler', str(e.exception))
        for path, text in tc.config_files(self.cfg).items():
            write(path, text)
        with mock.patch('shutil.which', return_value='/usr/bin/make'):   # the system's make is never used
            with self.assertRaises(core.StepError) as e:
                libs.BuildJemalloc().run(self.cfg, lambda s: None, lambda f: None, lambda: False)
        self.assertEqual(e.exception.code, 'T201')
        self.assertIn('make', str(e.exception))

    def test_configure_env_names_programs(self):
        e = libs.configure_env(self.cfg)
        self.assertEqual((e['CC'], e['CXX'], e['AR']), ('clang', 'clang++', 'llvm-ar'))
        self.assertEqual(e['PATH'].split(os.pathsep)[:2], [os.path.dirname(tc.rust_lld(self.cfg)), tc.llvm(self.cfg, 'bin')])
        self.assertIn(os.path.dirname(tc.make(self.cfg)), e['PATH'].split(os.pathsep))

    def test_sdl_args(self):
        args = libs.sdl_args('/r')
        joined = ' '.join(args)
        for want in ('-DSDL_STATIC=ON', '-DSDL_SHARED=OFF', '-DSDL_X11_SHARED=ON', '-DSDL_WAYLAND_SHARED=ON',
                     '-DSDL_PULSEAUDIO_SHARED=ON', '-DSDL_ALSA_SHARED=ON'):
            self.assertIn(want, args)
        self.assertIn('-DX11_LIB=' + os.path.join('/r', 'Tools', 'desktop', 'lib', 'libX11.so.6'), args)
        self.assertIn('-DCMAKE_MODULE_PATH=' + os.path.join('/r', 'Tools', 'desktop', 'cmake'), args)
        self.assertNotIn('/usr/', joined)

    def test_find_pkg_config_text(self):
        text = libs.FIND_PKG_CONFIG % {'inc': '/i', 'lib': '/l', 'modules': ' '.join(libs.PKG_MODULES)}
        self.assertIn('macro(pkg_check_modules', text)
        self.assertIn('set(_setup_pkg_modules wayland-client', text)
        self.assertNotIn('%', text)

    def test_error_codes_known(self):
        path = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'portsetup', 'libs.py')
        with open(path) as f:
            codes = set(re.findall(r"StepError\('(\w+)'", f.read()))
        self.assertTrue(codes)
        self.assertTrue(codes <= set(core.ERRORS), codes - set(core.ERRORS))


if __name__ == '__main__':
    unittest.main()

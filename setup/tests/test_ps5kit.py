"""The PS5 package from every installer (ps5kit.py, 2026-12-24)."""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from portsetup import build, core, ps5kit  # noqa: E402


def cfg(target, ps5):
    c = core.Config(root='/r', source='/s', target=target)
    c.ps5 = ps5
    return c


class Steps(unittest.TestCase):
    def test_off_by_default(self):
        self.assertFalse(core.Config(root='/r', source='/s').ps5)
        for t in ('linux', 'macos', 'windows'):
            self.assertEqual(ps5kit.build_steps(cfg(t, False)), [])
            self.assertEqual(ps5kit.download_steps(cfg(t, False)), [])

    def test_after_the_pc_game(self):
        names = [type(s).__name__ for s in build.build_steps(cfg('linux', True))]
        self.assertEqual(names[-6:], ['InstallGame', 'UnpackKit', 'BuildSigningTool', 'CompileTitle', 'LinkTitle', 'MakePackage'])
        names = [type(s).__name__ for s in build.build_steps(cfg('windows', True))]
        self.assertEqual(names[-5:], ['UnpackKit', 'BuildSigningTool', 'CompileTitle', 'LinkTitle', 'MakePackage'])
        c = cfg('windows', True)
        c.mode = 'original'             # (no Modern steps: the fast AES's modules unpacked for the package alone)
        from unittest import mock
        from portsetup.modern import cars
        with mock.patch.object(cars, 'wheels', lambda cfg=None: ['a wheel']):
            self.assertEqual([type(s).__name__ for s in ps5kit.build_steps(c)][0], 'PythonLibs')
        with mock.patch.object(cars, 'wheels', lambda cfg=None: []):     # (a Python without them: the pure cipher)
            self.assertEqual([type(s).__name__ for s in ps5kit.build_steps(c)][0], 'UnpackKit')
        c.mode = 'modern'
        self.assertNotIn('PythonLibs', [type(s).__name__ for s in ps5kit.build_steps(c)])

    def test_package_only(self):
        # (2026-12-24, the lead: the Target page's "PS5 (package only)" - the shared steps and the kit's, no PC game)
        for t in ('linux', 'macos', 'windows'):
            c = cfg(t, False)
            c.mac_arch = 'arm64'
            core.choose(c, 'ps5')
            c.target = t
            names = [type(s).__name__ for s in build.build_steps(c)]
            for gone in ('BuildRuntime', 'BuildGame', 'Launcher', 'InstallGame'):
                self.assertNotIn(gone, names, t)
            for kept in ('ExtractGame', 'BuildTools', 'Translate', 'ModernData', 'PS5GameFiles'):
                self.assertIn(kept, names, t)
            self.assertEqual(names[-6:], ['PS5GameFiles', 'UnpackKit', 'BuildSigningTool', 'CompileTitle', 'LinkTitle',
                                          'MakePackage'], t)
            self.assertEqual(names.count('MakePackage'), 1, t)
            self.assertLess(names.index('ModernData'), names.index('CompileTitle'), t)
            if t == 'windows':
                self.assertIn('UsePython', names)
        c = cfg('windows', True)
        c.ps5_only = True                      # (both asked for: one package)
        self.assertEqual([type(s).__name__ for s in build.build_steps(c)].count('MakePackage'), 1)

    def test_package_only_files(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            c = core.Config(root=d, source=d, target='linux')
            c.ps5_only = True
            os.makedirs(os.path.join(d, 'Output', 'game', 'disc'))
            open(os.path.join(d, 'Output', 'game', 'disc', 'SLUS_203.62'), 'w').close()
            os.makedirs(os.path.join(d, 'Output', 'data', 'tuning'))
            open(os.path.join(d, 'Output', 'data', 'tuning', 'a.txt'), 'w').close()
            iso = os.path.join(d, 'hp2.iso')
            with open(iso, 'wb') as f:
                f.write(b'disc')
            c.discs = [core.Disc('main', 'hp2', iso, 'SLUS_203.62', '', True, '', '')]
            build.PS5GameFiles().run(c, lambda line: None, lambda f: None, lambda: False)
            g = build.ps5_game_files(c)
            self.assertTrue(g.startswith(os.path.join(d, 'Output')))
            for f in ('disc/SLUS_203.62', 'disc/hp2.iso', 'data/tuning/a.txt', 'MP3/README.txt'):
                self.assertTrue(os.path.isfile(os.path.join(g, f)), f)
            self.assertFalse(os.path.exists(build.game_folder(c)))   # (no PC game folder made)
            self.assertFalse(any(os.path.exists(os.path.join(g, p)) for p in build.PROGRAMS.values()))

    def test_llvm_per_system(self):
        self.assertEqual(ps5kit.download_steps(cfg('linux', True)), [])     # (the setup's own Tools/llvm, 21.1.8)
        w = ps5kit.download_steps(cfg('windows', True))
        self.assertEqual(len(w), 1)
        self.assertTrue(w[0].it.url.endswith('clang+llvm-21.1.8-x86_64-pc-windows-msvc.tar.xz'))
        self.assertEqual(ps5kit.llvm_dir(cfg('windows', True)), os.path.join('/r', 'Tools', 'ps5_llvm'))
        self.assertEqual(ps5kit.llvm_dir(cfg('linux', True)), os.path.join('/r', 'Tools', 'llvm'))
        names = [type(s).__name__ for s in build.download_steps(cfg('windows', True))]
        self.assertEqual(names[-1], 'ToolsReady')   # (the LLVM download before the ready mark)

    def test_llvm_part(self):
        import io
        import tarfile
        import tempfile
        from portsetup import download
        with tempfile.TemporaryDirectory() as d:
            arc = os.path.join(d, 'l.tar')
            with tarfile.open(arc, 'w') as t:
                for n in ('top/bin/clang-21', 'top/bin/clang-tidy', 'top/lib/clang/21/include/stddef.h', 'top/lib/libLLVM.a'):
                    i = tarfile.TarInfo(n)
                    i.size = 1
                    t.addfile(i, io.BytesIO(b'x'))
                i = tarfile.TarInfo('top/bin/clang')
                i.type, i.linkname = tarfile.SYMTYPE, 'clang-21'
                t.addfile(i)
            it = download.Item('k', 't', '1', 'l', 'p', 'https://x/l.tar', 1, 'ab', 'top', ps5kit.KEEP_MAC)
            download.unpack(it, arc, os.path.join(d, 'o'))
            got = sorted(os.path.relpath(os.path.join(r, f), os.path.join(d, 'o')) for r, _, fs in os.walk(os.path.join(d, 'o')) for f in fs)
            self.assertEqual(got, ['bin/clang', 'bin/clang-21', 'lib/clang/21/include/stddef.h'])
            self.assertNotEqual(it.mark, 'ab')      # (a whole unpack made before is done again, as the part)
        self.assertEqual(ps5kit.LLVM['windows'].keep, ps5kit.KEEP_WIN)

    def test_package_shown(self):
        import tempfile
        from portsetup import gui
        with tempfile.TemporaryDirectory() as d:
            c = core.Config(root=d, source='/s')
            self.assertIsNone(gui.ps5_package(c))
            c.ps5 = True
            self.assertIsNone(gui.ps5_package(c))       # (asked for, not made)
            open(os.path.join(d, ps5kit.PKG_NAME), 'wb').close()
            self.assertEqual(gui.ps5_package(c), os.path.join(d, ps5kit.PKG_NAME))

    def test_title_inputs_from_a_batch_file(self):
        import tempfile
        from unittest import mock
        with tempfile.TemporaryDirectory() as d:
            c = core.Config(root=d, source='/s', target='windows')
            os.makedirs(os.path.join(d, 'Output', 'ps5', 'build', 'CMakeFiles'))
            with open(os.path.join(d, 'Output', 'ps5', 'build', 'CMakeFiles', 'eboot.elf-1.bat'), 'w') as f:
                f.write('@echo off\ncd /D Z:\\b || (set FAIL_LINE=2& goto :ABORT)\n'
                        'bash Z:/s/ps5/game/link.sh Z:/b Z:/b/a.o "Z:/b c/b.o" Z:/b/libx.a || (set FAIL_LINE=3& goto :ABORT)\n'
                        'goto :EOF\n')
            done = mock.Mock(stdout='CMakeFiles\\eboot.elf-1.bat 01a350cc568a5a12\n')
            with mock.patch.object(ps5kit.subprocess, 'run', lambda *a, **k: done), \
                    mock.patch.object(ps5kit, 'cmake_and_ninja', lambda cfg: ('cmake', 'ninja')):
                self.assertEqual(ps5kit.title_inputs(c), ['Z:/b/a.o', 'Z:/b c/b.o', 'Z:/b/libx.a'])

    def test_saved(self):
        import json
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            c = core.Config(root=d, source='/s')
            c.ps5 = True
            core.save_state(d, c)
            self.assertTrue(json.load(open(os.path.join(d, 'setup.json')))['ps5'])


if __name__ == '__main__':
    unittest.main()

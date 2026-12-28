"""Tests of build.py that need no build: the steps, done(), ninja's progress lines, the lock, the start script."""
import os
import sys
import tempfile
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from portsetup import regions, build, core, download, libs  # noqa: E402
from portsetup.core import Config, Disc, StepError  # noqa: E402


def touch(path, when=None):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'a'):
        pass
    if when is not None:
        os.utime(path, (when, when))


class FakeIso:
    """Stands in for discs.read_iso(): a few files by name."""
    def __init__(self, files):
        self._data = files

    def files(self):
        return {name: (i, len(data)) for i, (name, data) in enumerate(self._data.items())}

    def read(self, name):
        return self._data[name]


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        t = self.tmp.name
        self.iso = os.path.join(t, 'root', 'ISO', 'game.iso')
        touch(self.iso)
        disc = Disc('main', 'Disc SLUS-20362', self.iso, 'SLUS_203.62', '0', True, 'OK', 'the game')
        self.cfg = Config(root=os.path.join(t, 'root'), source=os.path.join(t, 'src'), discs=[disc])

    def tearDown(self):
        self.tmp.cleanup()


class TestHelpers(Base):
    def test_steps_in_order(self):
        self.cfg.mode = 'original'      # (the base steps; Modern's are checked with the cars' tests)
        names = [type(s).__name__ for s in build.build_steps(self.cfg)]
        self.assertEqual(names, ['UsePython', 'UnpackTools', 'CheckTools', 'ExtractGame', 'BuildTools', 'Translate',
                                 'BuildRuntime', 'BuildGame', 'Launcher', 'InstallGame'])
        dl = build.download_steps(self.cfg)
        kinds = [type(s).__name__ for s in dl]
        n = len(download.items('linux')) + len(libs.HEADERS)
        self.assertEqual(kinds[:n], ['Download'] * n)
        self.assertEqual([s.it for s in dl[:n]], download.items('linux') + libs.HEADERS)
        self.assertEqual(kinds[n:], ['Sysroot', 'InstallRust', 'ClangConfig', 'DesktopHeaders', 'BuildMake',
                                     'BuildZlib', 'BuildSdl2', 'BuildJemalloc', 'VulkanLinkLibrary', 'ToolsReady'])
        all_steps = build.steps(self.cfg)
        self.assertEqual([type(s).__name__ for s in all_steps], kinds + names)
        for s in all_steps:
            self.assertTrue(s.name and s.name != 'step')

    def test_cmake_args_from_tools(self):
        b = os.path.join(self.cfg.output, 'build', 'game')
        args = build.game_cmake_args(self.cfg, b, '-mavx2 -ffp-contract=off')
        tools = os.path.join(self.cfg.root, 'Tools')
        self.assertEqual(args[0], os.path.join(tools, 'cmake', 'bin', 'cmake'))
        for a in ('-DCMAKE_PREFIX_PATH=%s;%s' % (os.path.join(tools, 'prefix'), os.path.join(tools, 'vulkan_headers')),
                  '-DPS2_WGPU_DIR=' + os.path.join(tools, 'wgpu_headers'), '-DPS2_SDL2_STATIC=ON',
                  '-DPS2_JEMALLOC_SYSTEM=OFF', '-DZLIB_USE_STATIC_LIBS=ON', '-DPS2_COMMIT=' + core.VERSION,
                  '-DPS2_CARGO_TARGET_DIR=' + os.path.join(self.cfg.output, 'cargo-target'),
                  '-DCMAKE_CXX_FLAGS=-mavx2 -ffp-contract=off', '-DCMAKE_SYSROOT=' + os.path.join(tools, 'sysroot'),
                  '-DCMAKE_CXX_COMPILER=' + os.path.join(tools, 'llvm', 'bin', 'clang++'), '-DPS2_GPU_API=vulkan'):
            self.assertIn(a, args)
        self.assertIn(b, args)

    def test_check_tools(self):
        old = build.vulkan_loader, build.vulkan_drivers
        try:
            build.vulkan_loader, build.vulkan_drivers = (lambda: None), (lambda: ['/x/icd.json'])
            with self.assertRaises(StepError) as e:
                build.CheckTools().run(self.cfg, lambda s: None, lambda f: None, lambda: False)
            self.assertEqual(e.exception.code, 'T207')
            build.vulkan_loader, build.vulkan_drivers = (lambda: '/x/libvulkan.so.1'), (lambda: [])
            with self.assertRaises(StepError) as e:
                build.CheckTools().run(self.cfg, lambda s: None, lambda f: None, lambda: False)
            self.assertEqual(e.exception.code, 'T208')
            build.vulkan_drivers = lambda: ['/x/icd.json']
            build.CheckTools().run(self.cfg, lambda s: None, lambda f: None, lambda: False)
        finally:
            build.vulkan_loader, build.vulkan_drivers = old
        for code in ('T207', 'T208'):
            self.assertIn(code, core.ERRORS)

    def test_vulkan_functions(self):
        inc = os.path.join(self.tmp.name, 'inc')
        os.makedirs(os.path.join(inc, 'vulkan'))
        with open(os.path.join(inc, 'vulkan', 'vulkan_core.h'), 'w') as f:
            f.write('VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(\n'
                    'VKAPI_ATTR void VKAPI_CALL vkDestroyInstance(\ntypedef void (VKAPI_PTR *PFN_vkX)(void);\n')
        with open(os.path.join(inc, 'vulkan', 'vulkan_xlib.h'), 'w') as f:
            f.write('VKAPI_ATTR VkResult VKAPI_CALL vkCreateXlibSurfaceKHR(\n')
        self.assertEqual(build.vulkan_functions(inc), ['vkCreateInstance', 'vkCreateXlibSurfaceKHR', 'vkDestroyInstance'])
        self.assertTrue(build.vulkan_link_library(self.cfg).endswith(os.path.join('Tools', 'vulkan_link', 'libvulkan.so')))
        self.assertIn('-DVulkan_LIBRARY=' + build.vulkan_link_library(self.cfg), build.game_cmake_args(self.cfg, 'b'))

    def test_tools_ready(self):
        step = build.ToolsReady()
        self.assertFalse(step.done(self.cfg))
        os.makedirs(os.path.join(self.cfg.root, 'Tools'))
        step.run(self.cfg, lambda s: None, lambda f: None, lambda: False)
        self.assertTrue(step.done(self.cfg))
        with open(os.path.join(self.cfg.root, 'Tools', 'ready.txt'), 'w') as f:
            f.write('demo\n')                                # the demo's marker is not the real one
        self.assertFalse(step.done(self.cfg))

    def test_ninja_progress(self):
        self.assertAlmostEqual(build.ninja_progress('[12/345] Building CXX object x.o'), 12 / 345)
        self.assertEqual(build.ninja_progress('[345/345] Linking CXX executable ps2run'), 1.0)
        self.assertIsNone(build.ninja_progress('ninja: no work to do.'))
        self.assertIsNone(build.ninja_progress('[0/0] nothing'))
        self.assertIsNone(build.ninja_progress('  [1/2] not at the start'))

    def test_lock(self):
        self.assertEqual(build.locked(['ninja', '-C', 'b'], {}), ['ninja', '-C', 'b'])
        self.assertEqual(build.locked(['ninja'], {'PORT_SETUP_LOCK': '/x/build.lock'}),
                         ['flock', '/x/build.lock', 'nice', '-n', '19', 'ninja'])

    def test_jobs(self):
        for asked in (1, 4, 16, 0):     # (2026-12-23: no fixed cap of 4 - as many as the cores and the memory allow)
            self.cfg.jobs = asked
            j = build.jobs(self.cfg)
            self.assertGreaterEqual(j, 1)
            self.assertLessEqual(j, asked or os.cpu_count() or 1)   # (2026-12-24: 0 = every thread)
            self.assertLessEqual(j, os.cpu_count() or 1)

    def test_fresh(self):
        t = self.tmp.name
        src, out = os.path.join(t, 'in.txt'), os.path.join(t, 'out.bin')
        self.assertFalse(build.fresh([out], [src]))          # no output yet
        touch(src, 1000)
        touch(out, 2000)
        self.assertTrue(build.fresh([out], [src]))
        touch(src, 3000)                                      # an input changed
        self.assertFalse(build.fresh([out], [src]))
        touch(os.path.join(t, 'dir', 'a.cpp'), 1500)          # folders: their newest file counts
        touch(os.path.join(t, 'dir', 'target', 'skip.o'), 9000)   # build folders are skipped
        self.assertTrue(build.fresh([out], [os.path.join(t, 'dir')]))

    def test_fingerprint(self):
        d = os.path.join(self.tmp.name, 'gen')
        for name, text in (('unit_0000.cpp', 'a'), ('iop/x.cpp', 'b')):
            os.makedirs(os.path.dirname(os.path.join(d, name)), exist_ok=True)
            with open(os.path.join(d, name), 'w') as f:
                f.write(text)
        first = build.fingerprint(d)
        self.assertEqual(len(first), 64)
        self.assertEqual(first, build.fingerprint(d))
        with open(os.path.join(d, 'iop/x.cpp'), 'w') as f:
            f.write('c')
        self.assertNotEqual(first, build.fingerprint(d))

    def test_find_file(self):
        files = {'SYSTEM.CNF': 0, 'SLUS_203.62': 1, 'GAME/IRX253/PADMAN.IRX': 2}
        self.assertEqual(build.find_file(files, 'slus_203.62'), 'SLUS_203.62')
        self.assertEqual(build.find_file(files, 'GAME/IRX253/padman.irx'), 'GAME/IRX253/PADMAN.IRX')
        self.assertEqual(build.find_file({'/SYSTEM.CNF;1': 0}, 'SYSTEM.CNF'), '/SYSTEM.CNF;1')
        self.assertIsNone(build.find_file(files, 'NOPE'))

    def test_run_with_env(self):
        lines = []
        build.run([sys.executable, '-c', 'import os; print(os.environ["SETUP_TEST"])'], lines.append, lambda f: None,
                  lambda: False, lock=False, env=dict(os.environ, SETUP_TEST='from env'))
        self.assertIn('from env', lines)


class TestSteps(Base):
    def test_extract(self):
        iso = FakeIso({'SYSTEM.CNF': b'BOOT2 = cdrom0:\\SLUS_203.62;1\n', 'SLUS_203.62': b'\x7fELF...'})
        fake = type(sys)('portsetup.discs')
        fake.read_iso = lambda path: iso
        old = sys.modules.get('portsetup.discs')
        sys.modules['portsetup.discs'] = fake
        try:
            step = build.ExtractGame()
            os.utime(self.iso, (1000, 1000))
            self.assertFalse(step.done(self.cfg))
            step.run(self.cfg, lambda s: None, lambda f: None, lambda: False)
        finally:
            if old is not None:
                sys.modules['portsetup.discs'] = old
            else:
                del sys.modules['portsetup.discs']
        with open(build.elf(self.cfg), 'rb') as f:
            self.assertEqual(f.read(), b'\x7fELF...')
        self.assertTrue(os.path.exists(os.path.join(self.cfg.output, 'game', 'entries.txt')))
        self.assertTrue(step.done(self.cfg))
        self.assertEqual(os.path.basename(build.elf(self.cfg)), 'SLUS_203.62')
        d = self.cfg.discs[0]                   # another region's disc: taken again, whatever its date
        self.cfg.discs = [Disc('main', 'x', self.iso, 'SLES_507.31', regions.US_SHA1, True, 'OK', 'the game')]
        self.assertFalse(step.done(self.cfg))
        self.cfg.discs = [d]
        self.assertTrue(step.done(self.cfg))

    def test_extract_needs_the_disc(self):
        self.cfg.discs = []
        with self.assertRaises(StepError):
            build.ExtractGame().run(self.cfg, lambda s: None, lambda f: None, lambda: False)

    def test_translate_done(self):
        step = build.Translate()
        for p in step.inputs(self.cfg):
            touch(p, 1000)
        fp = os.path.join(self.cfg.output, 'generated', 'fingerprint.txt')
        self.assertFalse(step.done(self.cfg))
        touch(fp, 2000)
        self.assertTrue(step.done(self.cfg))
        touch(build.lists(self.cfg)[1], 3000)                 # the hook list changed: translate again
        self.assertFalse(step.done(self.cfg))

    def test_game_done(self):
        step = build.BuildGame()
        touch(os.path.join(self.cfg.source, 'native', 'a.cpp'), 1000)
        touch(os.path.join(self.cfg.output, 'generated', 'fingerprint.txt'), 1000)
        touch(build.BuildRuntime().lib(self.cfg), 1000)
        self.assertFalse(step.done(self.cfg))
        touch(step.exe(self.cfg), 2000)
        self.assertTrue(step.done(self.cfg))
        touch(build.BuildRuntime().lib(self.cfg), 3000)       # a new runtime: link again
        self.assertFalse(step.done(self.cfg))

    def test_launcher(self):
        build.Launcher().run(self.cfg, lambda s: None, lambda f: None, lambda: False)
        p = os.path.join(self.cfg.output, 'play.sh')
        self.assertTrue(os.access(p, os.X_OK))
        text = open(p).read()
        self.assertIn('--disc "$ROOT/ISO/game.iso"', text)
        self.assertIn('--window --widescreen --memcard "$ROOT/Saves/memcard.ps2"', text)
        self.assertIn('"$OUT/game/disc/SLUS_203.62"', text)
        for word in ('NFS_MODE', 'NFS_RT', 'NFS_NATIVE_REPLACE'):
            self.assertNotIn(word, text)
        self.assertFalse(build.Launcher().done(self.cfg))

    def test_run_failure_and_cancel(self):
        lines = []
        with self.assertRaises(StepError) as e:
            build.run([sys.executable, '-c', 'import sys; print("[1/2] a"); print("boom"); sys.exit(3)'],
                      lines.append, lambda f: lines.append(f), lambda: False, lock=False, what='The test')
        self.assertIn('exit code 3', str(e.exception))
        self.assertIn('boom', str(e.exception))
        self.assertIn(0.5, lines)
        t = time.time()
        with self.assertRaises(StepError):
            build.run([sys.executable, '-u', '-c', 'import time\nwhile True: print("x"); time.sleep(0.05)'],
                      lambda s: None, lambda f: None, lambda: time.time() - t > 0.3, lock=False)
        self.assertLess(time.time() - t, 5)


if __name__ == '__main__':
    unittest.main()

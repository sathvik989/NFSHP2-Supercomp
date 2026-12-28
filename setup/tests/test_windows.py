"""The Windows target's pure parts (windows.py, download.WINDOWS, procs): no download, no build, nothing written outside a
temporary folder."""
import os
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from portsetup import build, core, deps, download, procs, windows  # noqa: E402


def cfg(root):
    return core.Config(root=root, source='/src', target='windows')


class Downloads(unittest.TestCase):
    def test_pinned_and_named(self):
        items = download.items('windows')
        self.assertTrue(items)
        for it in items:
            self.assertTrue(download.pinned(it), it.key)
            self.assertTrue(it.url.startswith('https://'), it.key)
        keys = [it.key for it in items]
        self.assertEqual(len(keys), len(set(keys)))
        # the folders the source tree's cmake/windows.cmake expects under PS2_WIN_TOOLS
        self.assertIn('llvm-mingw', keys)
        self.assertIn('sdl2', keys)
        self.assertTrue(any(it.url.endswith('.exe') for it in items))   # rustup-init.exe

    def test_lists_by_target(self):
        self.assertEqual(deps.downloads('windows'), download.items('windows'))
        self.assertGreater(len(deps.downloads('linux')), len(download.items('linux')))   # (+ the C library, headers)
        self.assertNotEqual(deps.ready_text('windows'), deps.ready_text('linux'))
        self.assertTrue(download.items('macos', arch='arm64'))   # (2026-12-23: the Mac target, test_macos.py)


class Paths(unittest.TestCase):
    def test_tools(self):
        c = cfg('/r')
        self.assertTrue(windows.clang(c).endswith(os.path.join('bin', 'x86_64-w64-mingw32-clang.exe')))
        self.assertTrue(windows.cargo(c).endswith('cargo.exe'))
        self.assertIn(os.path.join('cmake', 'windows.cmake'), windows.toolchain_file(c))

    def test_env(self):
        c = cfg('/r')
        e = windows.env(c, base={'PATH': 'C:\\Windows', 'RUSTFLAGS': 'x', 'CC': 'gcc'})
        self.assertNotIn('RUSTFLAGS', e)
        self.assertEqual(e['CC'], windows.clang(c))
        self.assertTrue(e['PATH'].startswith(windows.mingw(c, 'bin')))
        self.assertTrue(e['PATH'].endswith('C:\\Windows'))
        self.assertEqual(e['CARGO_TARGET_X86_64_PC_WINDOWS_GNULLVM_LINKER'], windows.clang(c))
        self.assertTrue(e['RUSTUP_HOME'].startswith('/r'))

    def test_cmake(self):
        c = cfg('/r')
        a = windows.game_cmake_args(c, '/src/tools/ps2-native-recomp', '/r/Output/build/game')
        self.assertIn('-DCMAKE_TOOLCHAIN_FILE=' + windows.toolchain_file(c), a)
        self.assertIn('-DPS2_WIN_TOOLS=' + windows.tools(c), a)
        self.assertIn('-DPS2_GPU_API=vulkan', a)


class VulkanLibrary(unittest.TestCase):
    def test_def(self):
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, 'vulkan'))
            with open(os.path.join(d, 'vulkan', 'vulkan_core.h'), 'w') as f:
                f.write('VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(\n'
                        'VKAPI_ATTR void VKAPI_CALL vkDestroyInstance(\n'
                        'typedef void (VKAPI_PTR *PFN_vkFoo)(void);\n')
            fs = windows.vulkan_functions(d)
        self.assertEqual(fs, ['vkCreateInstance', 'vkDestroyInstance'])
        text = windows.vulkan_def(fs + ['vkCreateInstance'])
        self.assertTrue(text.startswith('LIBRARY vulkan-1.dll\nEXPORTS\n'))
        self.assertEqual(text.count('vkCreateInstance'), 1)


class Steps(unittest.TestCase):
    def test_download_steps(self):
        steps = build.download_steps(cfg('/r'))
        names = [type(s).__name__ for s in steps]
        self.assertEqual(names[-1], 'ToolsReady')
        self.assertIn('InstallRust', names)
        self.assertIn('BuildPrefix', names)
        self.assertNotIn('Sysroot', names)          # (Linux's C library: not on Windows)

    def test_launcher(self):
        t = windows.launcher_text('SLUS_203.62', '"ISO\\disc.iso"')
        self.assertIn('ps2run.exe', t)
        self.assertIn('SLUS_203.62', t)
        self.assertTrue(t.startswith('@echo off'))


class Processes(unittest.TestCase):
    def test_start_and_stop(self):
        p = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'], **procs.group())
        procs.stop(p)
        self.assertIsNotNone(p.poll())

    def test_players_env(self):
        """(2026-12-28, a Steam Deck) the packaged Linux setup's own libraries are not passed to the programs it starts."""
        own = '/tmp/.mount_x/usr/bin/_internal'
        e = {'PATH': '/usr/bin', 'LD_LIBRARY_PATH': own, 'TCL_LIBRARY': own + '/_tcl_data', 'TK_LIBRARY': own + '/_tk_data',
             '_PYI_ARCHIVE_FILE': 'x'}
        self.assertEqual(procs.players_env(e, own), {'PATH': '/usr/bin'})
        e.update(LD_LIBRARY_PATH=own + ':/opt/a:/opt/b', LD_LIBRARY_PATH_ORIG='/opt/a:/opt/b', TCL_LIBRARY='/opt/tcl')
        self.assertEqual(procs.players_env(e, own), {'PATH': '/usr/bin', 'LD_LIBRARY_PATH': '/opt/a:/opt/b', 'TCL_LIBRARY': '/opt/tcl'})


class LineEnds(unittest.TestCase):
    def test_sitecustomize(self):
        """(2026-12-24) the Windows Python's start-up file: text written in text mode gets "\\n" line ends."""
        import builtins, io
        saved = builtins.open, io.open
        try:
            exec(windows.SITECUSTOMIZE, {})
            with tempfile.TemporaryDirectory() as d:
                p = os.path.join(d, 'a.txt')
                with open(p, 'w', newline='\r\n') as f:      # an explicit newline is kept
                    f.write('x\n')
                with open(p, 'rb') as f:
                    self.assertEqual(f.read(), b'x\r\n')
                with open(p, 'w') as f:
                    f.write('x\ny\n')
                with open(p, 'rb') as f:
                    self.assertEqual(f.read(), b'x\ny\n')
        finally:
            builtins.open, io.open = saved


if __name__ == '__main__':
    unittest.main()


class BuildSteps(unittest.TestCase):
    """(2026-12-23) the Windows Build page: the .exe translators, the runtime and the game in one build, Play.bat."""

    def test_order_and_kinds(self):
        c = cfg('/r')
        c.mode = 'original'      # (the base steps)
        names = [type(s).__name__ for s in build.build_steps(c)]
        self.assertEqual(names, ['UsePython', 'UnpackTools', 'ExtractGame', 'BuildTools', 'Translate', 'BuildGame', 'Launcher',
                                 'InstallGame'])
        self.assertIs(type(build.build_steps(c)[3]), windows.BuildTools)
        self.assertNotIn('CheckTools', names)      # (the Linux check: libvulkan.so.1, the ICD files)

    def test_translators(self):
        c = cfg('/r')
        self.assertTrue(build.translator(c, 'eerecomp').endswith(os.path.join('build', 'tools', 'eerecomp.exe')))
        self.assertEqual(windows.BuildTools().outputs(c)[0], build.translator(c, 'eerecomp'))
        self.assertTrue(windows.BuildGame().exe(c).endswith(os.path.join('build', 'game', 'ps2run.exe')))
        linux = core.Config(root='/r', source='/src', target='linux')
        self.assertFalse(build.translator(linux, 'eerecomp').endswith('.exe'))

    def test_env_by_target(self):
        self.assertEqual(build.build_env(cfg('/r'))['CC'], windows.clang(cfg('/r')))

    def test_host_cmake(self):
        c = cfg('/r')
        a = windows.host_cmake_args(c, windows.recomp_dir(c), '/r/Output/build/tools')
        self.assertNotIn('-DCMAKE_TOOLCHAIN_FILE=' + windows.toolchain_file(c), a)   # (a program for this PC)
        self.assertIn('-DCMAKE_CXX_COMPILER=' + windows.clangxx(c), a)

    def test_launcher(self):
        t = windows.launcher_text('SLUS_203.62', '"$ROOT/ISO/Need for Speed.iso"')
        self.assertIn('"%ROOT%\\ISO\\Need for Speed.iso"', t)
        self.assertIn('%OUT%build\\game\\ps2run.exe', t)
        self.assertIn('%OUT%game\\disc\\SLUS_203.62', t)
        self.assertNotIn('$ROOT', t)
        t = windows.launcher_text('SLUS_203.62', '"D:/Games/hp2.iso"')
        self.assertIn('"D:\\Games\\hp2.iso"', t)


class PackagedPython(unittest.TestCase):
    """core.PY / core.run_python: the source tree's scripts run by the packaged setup itself."""

    def test_script_module_code(self):
        with tempfile.TemporaryDirectory() as d:
            script = os.path.join(d, 's.py')
            with open(script, 'w') as f:
                f.write('import sys\nopen(sys.argv[1], "w").write(" ".join(sys.argv[2:]))\nsys.exit(3)\n')
            out = os.path.join(d, 'o.txt')
            argv = list(sys.argv)
            try:
                self.assertEqual(core.run_python(['-B', script, out, 'a', 'b']), 3)
                with open(out) as f:
                    self.assertEqual(f.read(), 'a b')
                self.assertEqual(core.run_python(['-c', 'import sys; open(sys.argv[1], "w").write("c")', out]), 0)
                with open(out) as f:
                    self.assertEqual(f.read(), 'c')
            finally:
                sys.argv = argv

    def test_not_frozen_here(self):
        self.assertFalse(core.FROZEN)
        self.assertEqual(core.PY, [sys.executable])

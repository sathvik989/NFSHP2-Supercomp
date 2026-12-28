"""The Mac target's pure parts (macos.py, download.macos_items): no download, no build, nothing run."""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from portsetup import build, core, deps, download, macos  # noqa: E402


def cfg(root, arch='arm64'):
    c = core.Config(root=root, source='/src', target='macos')
    c.mac_arch = arch
    return c


class Downloads(unittest.TestCase):
    def test_pinned_by_chip(self):
        for arch in ('arm64', 'x86_64'):
            items = download.macos_items(arch)
            keys = [it.key for it in items]
            self.assertEqual(len(keys), len(set(keys)))
            for k in ('zig', 'cmake', 'ninja', 'moltenvk', 'sdl2', 'rustup', 'vulkan_headers', 'zlib', 'wgpu_headers'):
                self.assertIn(k, keys)
            for it in items:
                self.assertTrue(it.url.startswith('https://'), it.key)
                self.assertTrue(download.pinned(it), it.key)
        self.assertIn('simde', [it.key for it in download.macos_items('arm64')])
        self.assertNotIn('simde', [it.key for it in download.macos_items('x86_64')])
        zig = {it.key: it for it in download.macos_items('x86_64')}['zig']
        self.assertIn('x86_64-macos', zig.url)

    def test_deps(self):
        self.assertEqual(deps.downloads('macos'), download.items('macos'))


class Build(unittest.TestCase):
    def test_paths_and_env(self):
        c = cfg('/r')
        self.assertTrue(macos.cmake_exe(c).endswith(os.path.join('CMake.app', 'Contents', 'bin', 'cmake')))
        self.assertEqual(macos.lib_dir(c), os.path.join('/r', 'Tools', 'prefix', 'lib-arm64'))
        self.assertEqual(macos.lib_dir(cfg('/r', 'x86_64')), os.path.join('/r', 'Tools', 'prefix', 'lib'))
        self.assertTrue(macos.target_cc(c, cxx=True).endswith('mac-arm-cxx.sh'))
        e = macos.env(c, base={'PATH': '/usr/bin', 'SDKROOT': 'x', 'CC': 'cc'})
        self.assertEqual(e['PS2_MAC_COMPILER'], 'zig')
        self.assertEqual(e['PS2_MAC_TOOLS'], os.path.join('/r', 'Tools'))
        self.assertNotIn('SDKROOT', e)
        self.assertEqual(e['CC'], macos.host(c, 'host-cc'))
        self.assertEqual(e['CARGO_TARGET_AARCH64_APPLE_DARWIN_LINKER'], macos.host(c, 'host-cc'))
        self.assertTrue(e['PATH'].endswith('/usr/bin'))

    def test_cmake(self):
        a = macos.game_cmake_args(cfg('/r'), '/r/Output/build/game')
        self.assertIn('-DPS2_MAC_ARM=ON', a)
        self.assertIn('-DPS2_MAC_TOOLS=' + os.path.join('/r', 'Tools'), a)
        self.assertNotIn('-DPS2_MAC_ARM=ON', macos.game_cmake_args(cfg('/r', 'x86_64'), '/r/Output/build/game'))

    def test_steps(self):
        c = cfg('/r')
        c.mode = 'original'      # (the base steps)
        self.assertEqual([type(s).__name__ for s in build.build_steps(c)],
                         ['UsePython', 'UnpackTools', 'ExtractGame', 'BuildTools', 'Translate', 'BuildGame', 'Launcher',
                          'InstallGame'])
        self.assertIs(type(build.build_steps(c)[3]), macos.BuildTools)
        self.assertEqual(build.build_env(c)['PS2_MAC_COMPILER'], 'zig')
        self.assertFalse(build.translator(c, 'eerecomp').endswith('.exe'))
        names = [type(s).__name__ for s in build.download_steps(c)]
        self.assertEqual(names[-4:], ['HostCompilers', 'InstallRust', 'BuildPrefix', 'ToolsReady'])

    def test_launcher(self):
        t = macos.launcher_text('SLUS_203.62', '"$ROOT/ISO/hp2.iso"')
        self.assertTrue(t.startswith('#!/bin/sh'))
        self.assertIn('"$OUT/build/game/ps2run" "$OUT/game/disc/SLUS_203.62" --disc "$ROOT/ISO/hp2.iso"', t)

    def test_can_build(self):
        ok, why = core.can_build('macos')
        self.assertEqual(ok, core.this_system() == 'macos')

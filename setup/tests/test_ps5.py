"""The PS5 target's pure parts (ps5.py): no git, no build, nothing written."""
import os
import re
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from portsetup import build, core, ps5  # noqa: E402


def cfg():
    return core.Config(root='/r', source='/src', target='ps5')


class Pins(unittest.TestCase):
    def test_sources(self):
        folders = [s[0] for s in ps5.SOURCES]
        self.assertEqual(len(folders), len(set(folders)))
        for folder, url, commit, license_ in ps5.SOURCES:
            self.assertRegex(commit, r'^[0-9a-f]{40}$', folder)
            self.assertTrue(url.startswith('https://github.com/') and url.endswith('.git'), folder)
            self.assertTrue(license_, folder)
        # the folders the source tree's ps5/game scripts read under NFS_PS5_DEV
        for need in ('PS5_Vulkan', 'nfs_probe', 'ps5-pkgkit'):
            self.assertIn(need, folders)


class Host(unittest.TestCase):
    def test_missing(self):
        have = {'git', 'python3', 'clang'}
        gone = ps5.missing_host(which=lambda p: p in have, python_has=lambda m: m != 'mako')
        self.assertIn('meson', gone)
        self.assertNotIn('git', gone)
        self.assertIn('python3 module mako', gone)
        self.assertEqual(ps5.missing_host(which=lambda p: True, python_has=lambda m: True), [])

    def test_clang(self):
        self.assertEqual(ps5.clang_major('Ubuntu clang version 21.1.8 (1)\nTarget: x86_64'), 21)
        self.assertEqual(ps5.clang_major('gcc (GCC) 13'), 0)


class Environment(unittest.TestCase):
    def test_env(self):
        e = ps5.env(cfg(), base={'PATH': '/usr/bin', 'RUSTUP_TOOLCHAIN': 'stable'})
        self.assertEqual(e['NFS_PS5_DEV'], ps5.dev(cfg()))
        self.assertEqual(e['NFS_PS5_LEVEL'], 'stored')
        self.assertNotIn('RUSTUP_TOOLCHAIN', e)
        self.assertTrue(e['NFS_PS5_GENERATED'].startswith('/r'))
        self.assertTrue(e['PATH'].endswith('/usr/bin'))


class Steps(unittest.TestCase):
    def test_old_target_gone(self):
        # (2026-12-24) the PS5 target is the kit's steps now (test_ps5kit.PackageOnly): this module's steps are no longer listed
        c = core.Config(root='/r', source='/src', target='linux', mode='original', ps5_only=True)
        names = [type(s).__name__ for s in build.build_steps(c)]
        self.assertNotIn('BuildTitle', names)
        self.assertEqual(names[-1], 'MakePackage')

    def test_codes(self):
        e = ps5.fail('P603', 'x')
        self.assertEqual(e.code, 'P603')
        self.assertIn('P605', core.ERRORS)


if __name__ == '__main__':
    unittest.main()

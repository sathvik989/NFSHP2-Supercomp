"""The toolchain: the build environment points only at Tools, the compiler's configuration files, the Rust install
staying inside Tools.

The real install (test_real_install) runs only when PORT_SETUP_TOOLS_ROOT names a setup folder whose Tools already
holds rustup-init (it downloads Rust into that folder's Tools/rust); the others never leave a temporary folder.
"""
import os
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from portsetup import core, toolchain as tc  # noqa: E402


def touch(path, mode=0o644):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w') as f:
        f.write('')
    os.chmod(path, mode)


class Toolchain(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.cfg = core.Config(root=self.tmp.name, source=self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def test_env_puts_tools_first(self):
        e = tc.env(self.cfg, {'PATH': '/usr/bin:/bin', 'RUSTUP_TOOLCHAIN': 'stable', 'CXXFLAGS': '-O0', 'HOME': '/h'})
        path = e['PATH'].split(os.pathsep)
        n = len(tc.bin_dirs(self.cfg))
        self.assertEqual(path[:n], tc.bin_dirs(self.cfg))
        self.assertEqual(path[n:], ['/usr/bin', '/bin'])
        self.assertTrue(all(p.startswith(self.tmp.name) for p in path[:n]))
        self.assertEqual(e['CC'], os.path.join(self.tmp.name, 'Tools', 'llvm', 'bin', 'clang'))
        self.assertEqual(e['CXX'], os.path.join(self.tmp.name, 'Tools', 'llvm', 'bin', 'clang++'))
        self.assertEqual(e['RUSTUP_HOME'], os.path.join(self.tmp.name, 'Tools', 'rust', 'rustup'))
        self.assertEqual(e['CARGO_HOME'], os.path.join(self.tmp.name, 'Tools', 'rust', 'cargo'))
        self.assertEqual(e['CARGO_TARGET_DIR'], os.path.join(self.tmp.name, 'Output', 'cargo-target'))
        self.assertEqual(e['LIBCLANG_PATH'], os.path.join(self.tmp.name, 'Tools', 'llvm', 'lib'))
        self.assertIn('--sysroot=', e['BINDGEN_EXTRA_CLANG_ARGS'])
        self.assertNotIn('RUSTUP_TOOLCHAIN', e)
        self.assertNotIn('CXXFLAGS', e)
        self.assertEqual(e['HOME'], '/h')

    def test_env_links_rust_with_tools_clang(self):
        e = tc.env(self.cfg, {'PATH': '/usr/bin', 'AR': 'ar', 'MAKEFLAGS': '-j99'})
        self.assertEqual(e['CARGO_TARGET_X86_64_UNKNOWN_LINUX_GNU_LINKER'], tc.clang(self.cfg))
        self.assertNotIn('AR', e)
        self.assertNotIn('MAKEFLAGS', e)
        self.assertIn(os.path.dirname(tc.make(self.cfg)), e['PATH'].split(os.pathsep))

    def test_config_text(self):
        c, cxx = tc.config_text(self.cfg, False), tc.config_text(self.cfg, True)
        for line in ('--sysroot=<CFGDIR>/../../sysroot', '--rtlib=compiler-rt', '--unwindlib=libunwind',
                     '-static-libgcc', '-L<CFGDIR>/../lib-setup',
                     '--ld-path=<CFGDIR>/../../rust/rustup/toolchains/%s-%s/lib/rustlib/%s/bin/gcc-ld/ld.lld'
                     % (tc.RUST_VERSION, tc.TRIPLE, tc.TRIPLE)):
            self.assertIn(line, c.split('\n'))
            self.assertIn(line, cxx.split('\n'))
        for line in ('-stdlib=libc++', '-static-libstdc++', '$-l:libc++abi.a'):
            self.assertNotIn(line, c.split('\n'))
            self.assertIn(line, cxx.split('\n'))
        self.assertNotIn(self.tmp.name, c + cxx)          # no absolute path: the folder may move or hold spaces

    def test_configured(self):
        self.assertFalse(tc.configured(self.cfg))
        self.assertFalse(tc.ClangConfig().done(self.cfg))
        for path, text in tc.config_files(self.cfg).items():
            touch(path)
            with open(path, 'w') as f:
                f.write(text)
        self.assertTrue(tc.ClangConfig().done(self.cfg))
        with open(tc.llvm(self.cfg, 'bin', 'clang.cfg'), 'a') as f:
            f.write('-O0\n')
        self.assertFalse(tc.configured(self.cfg))

    def test_config_needs_the_tools(self):
        with self.assertRaises(core.StepError) as c:
            tc.ClangConfig().run(self.cfg, lambda s: None, lambda f: None, lambda: False)
        self.assertEqual(c.exception.code, 'T201')
        touch(tc.clang(self.cfg), 0o755)
        with self.assertRaises(core.StepError) as c:
            tc.ClangConfig().run(self.cfg, lambda s: None, lambda f: None, lambda: False)
        self.assertEqual(c.exception.code, 'T205')

    def test_cmake_args_stay_in_tools(self):
        args = tc.cmake_args(self.cfg)
        self.assertIn('-DCMAKE_C_COMPILER=' + tc.clang(self.cfg), args)
        self.assertIn('-DCMAKE_FIND_ROOT_PATH=' + tc.tools(self.cfg), args)
        self.assertIn('-DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY', args)
        self.assertFalse(any('FLAGS' in a for a in args))

    def test_run_in_folder_with_progress(self):
        seen = []
        tc.run(['sh', '-c', 'pwd; echo "[1/4] a"; echo "[4/4] b"'], dict(os.environ), seen.append, lambda: False,
               'A test', cwd=self.tmp.name, progress=seen.append)
        self.assertEqual(os.path.realpath(seen[1]), os.path.realpath(self.tmp.name))
        self.assertIn(0.25, seen)
        self.assertIn(1.0, seen)

    @unittest.skipUnless(os.environ.get('PORT_SETUP_TOOLS_ROOT'), 'set PORT_SETUP_TOOLS_ROOT for the real compiler')
    def test_real_config(self):
        """Writes the configuration files into a real Tools and builds, links and runs the C and C++ checks."""
        cfg = core.Config(root=os.environ['PORT_SETUP_TOOLS_ROOT'], source=self.tmp.name)
        tc.ClangConfig().run(cfg, print, lambda f: None, lambda: False)
        self.assertTrue(tc.ClangConfig().done(cfg))

    def test_rust_needs_rustup(self):
        step = tc.InstallRust()
        self.assertFalse(step.done(self.cfg))
        with self.assertRaises(core.StepError) as c:
            step.run(self.cfg, lambda s: None, lambda f: None, lambda: False)
        self.assertEqual(c.exception.code, 'T201')

    def test_rust_done_from_cargo_version(self):
        touch(tc.cargo(self.cfg), 0o755)
        with open(tc.cargo(self.cfg), 'w') as f:
            f.write('#!/bin/sh\necho "cargo %s (abc 2026-01-01)"\n' % tc.RUST_VERSION)
        self.assertTrue(tc.InstallRust().done(self.cfg))
        with open(tc.cargo(self.cfg), 'w') as f:
            f.write('#!/bin/sh\necho "cargo 1.0.0 (abc 2020-01-01)"\n')
        self.assertFalse(tc.InstallRust().done(self.cfg))

    def test_failing_command_is_b402(self):
        with self.assertRaises(core.StepError) as c:
            tc.run(['sh', '-c', 'echo bad; exit 3'], dict(os.environ), lambda s: None, lambda: False, 'A test')
        self.assertEqual(c.exception.code, 'B402')
        self.assertIn('bad', str(c.exception))

    @unittest.skipUnless(os.environ.get('PORT_SETUP_TOOLS_ROOT'), 'set PORT_SETUP_TOOLS_ROOT for the real install')
    def test_real_install(self):
        """Installs Rust with an empty HOME; HOME must still be empty afterwards."""
        cfg = core.Config(root=os.environ['PORT_SETUP_TOOLS_ROOT'], source=self.tmp.name)
        home = os.path.join(self.tmp.name, 'home')
        os.makedirs(home)
        old = os.environ.get('HOME')
        os.environ['HOME'] = home
        try:
            step = tc.InstallRust()
            if not step.done(cfg):
                step.run(cfg, print, lambda f: None, lambda: False)
            self.assertTrue(step.done(cfg))
        finally:
            os.environ['HOME'] = old
        self.assertEqual(os.listdir(home), [])
        r = subprocess.run(['rustc', '--version'], capture_output=True, text=True, env=tc.env(cfg))
        self.assertIn(tc.RUST_VERSION, r.stdout)


if __name__ == '__main__':
    unittest.main()

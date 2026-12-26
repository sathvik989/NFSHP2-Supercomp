"""The build tools from <root>/Tools only: the compiler's configuration files, the environment every build command
gets, and the Rust install into Tools.

Nothing from the user's system is used for the compiler or Rust. Tools' clang reads a configuration file beside it
(Tools/llvm/bin/clang.cfg, clang++.cfg; ClangConfig writes them), so every call of it - by CMake, a configure script,
make, Rust's cc crate or rustc's linking - gets the same settings without any flags: the C library's files in
Tools/sysroot (sysroot.py: Debian 12's glibc 2.36), Rust's lld as the linker, LLVM's runtime library and unwinder
(linked statically), and for C++ LLVM's libc++ (linked statically, so the game needs neither libc++ nor the GCC
libraries at run time, only the system's C library). The paths in the files are relative to the files' own folder
(<CFGDIR>), so they hold for any setup folder, spaces in its path included.

PATH starts with Tools' folders (the system's PATH comes after, for basic programs like sh and sed), CC / CXX are
Tools' clang, Rust lives in Tools/rust (RUSTUP_HOME, CARGO_HOME) and builds into Output/cargo-target.
Standard library only.
"""
import os
import re
import shlex
import signal
import subprocess

from . import core
from . import procs
import tempfile
from collections import deque

from .core import Step, StepError

RUST_VERSION = '1.99.1'
TRIPLE = 'x86_64-unknown-linux-gnu'
# variables that could point a build at the system's tools instead of ours
CLEARED = ('RUSTUP_TOOLCHAIN', 'RUSTC', 'RUSTDOC', 'CARGO', 'RUSTC_WRAPPER', 'CARGO_BUILD_TARGET_DIR', 'RUSTFLAGS',
           'LLVM_CONFIG_PATH', 'CLANG_PATH',
           'CPATH', 'C_INCLUDE_PATH', 'CPLUS_INCLUDE_PATH', 'LIBRARY_PATH', 'CFLAGS', 'CXXFLAGS', 'CPPFLAGS', 'LDFLAGS',
           'AR', 'NM', 'RANLIB', 'LD', 'MAKEFLAGS', 'MFLAGS', 'PKG_CONFIG_PATH', 'PKG_CONFIG_LIBDIR')


# ---- paths

def tools(cfg, *parts):
    return os.path.join(cfg.root, 'Tools', *parts)


def llvm(cfg, *parts):
    return tools(cfg, 'llvm', *parts)


def clang(cfg):
    return llvm(cfg, 'bin', 'clang')


def clangxx(cfg):
    return llvm(cfg, 'bin', 'clang++')


def rust_home(cfg):
    return tools(cfg, 'rust', 'rustup')


def cargo_home(cfg):
    return tools(cfg, 'rust', 'cargo')


def cargo(cfg):
    return os.path.join(cargo_home(cfg), 'bin', 'cargo')


def rustup_init(cfg):
    return tools(cfg, 'rustup', 'rustup-init')


def make(cfg):
    """GNU make built from source into Tools/make (libs.BuildMake)."""
    return tools(cfg, 'make', 'bin', 'make')


def bin_dirs(cfg):
    """Tools' program folders, in the order they come first on PATH."""
    return [llvm(cfg, 'bin'), tools(cfg, 'cmake', 'bin'), tools(cfg, 'ninja'), tools(cfg, 'make', 'bin'),
            os.path.join(cargo_home(cfg), 'bin')]


def sysroot(cfg):
    return tools(cfg, 'sysroot')


def has_sysroot(cfg):
    """True when Tools/sysroot holds the C library's headers and start files."""
    return all(os.path.exists(os.path.join(sysroot(cfg), p)) for p in (
        'usr/include/stdio.h', 'usr/lib/x86_64-linux-gnu/crt1.o', 'usr/lib/x86_64-linux-gnu/libc.so'))


def rust_lld(cfg):
    """The linker that comes with Rust in Tools (lld, needing only the system's basic libraries; LLVM's own ld.lld
    needs libxml2.so.2, which newer systems no longer have)."""
    return os.path.join(rust_home(cfg), 'toolchains', '%s-%s' % (RUST_VERSION, TRIPLE), 'lib', 'rustlib', TRIPLE,
                        'bin', 'gcc-ld', 'ld.lld')


# ---- the compiler's configuration files

def config_files(cfg):
    """{path: text} of the files ClangConfig writes."""
    return {llvm(cfg, 'bin', 'clang.cfg'): config_text(cfg, False),
            llvm(cfg, 'bin', 'clang++.cfg'): config_text(cfg, True),
            llvm(cfg, 'lib-setup', 'libgcc_s.so'): GCC_S}


# rustc links its programs with -lgcc_s (the GCC unwinder, not in the sysroot): LLVM's libunwind answers instead
GCC_S = '/* Written by the setup: -lgcc_s links LLVM\'s libunwind (static) instead of the GCC unwinder. */\n' \
        'INPUT(-l:libunwind.a)\n'


def config_text(cfg, cxx):
    """The configuration file for clang (cxx False) or clang++ (True). Its paths are relative to its own folder
    (<CFGDIR>, which clang fills in after splitting the lines, so spaces in it need no quoting). Lines starting with
    '$' are used only when linking."""
    def rel(path):
        return '<CFGDIR>/' + os.path.relpath(path, llvm(cfg, 'bin')).replace(os.sep, '/')
    lines = ['# Written by the setup: every call of this clang uses only the files in Tools.',
             '--sysroot=' + rel(sysroot(cfg)),
             '--ld-path=' + rel(rust_lld(cfg)),
             '--rtlib=compiler-rt',
             '--unwindlib=libunwind',
             '-static-libgcc',                  # the unwinder linked statically (-l:libunwind.a)
             '-L' + rel(llvm(cfg, 'lib-setup'))]
    if cxx:
        lines += ['-stdlib=libc++', '-static-libstdc++', '$-l:libc++abi.a']
    return '\n'.join(lines) + '\n'


def configured(cfg):
    """True when the configuration files hold what config_files() says."""
    for path, text in config_files(cfg).items():
        try:
            with open(path) as f:
                if f.read() != text:
                    return False
        except OSError:
            return False
    return True


CHECK_C = '#include <stdio.h>\nint main(void) { puts("c ok"); return 0; }\n'
CHECK_CXX = ('#include <iostream>\n#include <string>\n'
             'int main() { try { throw std::string("c++ ok"); } catch (const std::string &s) { std::cout << s << "\\n"; } }\n')


class ClangConfig(Step):
    """Writes the compiler's configuration files (after the LLVM download, the C library files and Rust), then builds
    and runs a small C and C++ program with them."""
    name = 'Set up the compiler'

    def done(self, cfg):
        return configured(cfg)

    def run(self, cfg, log, progress, cancelled):
        if not os.access(clang(cfg), os.X_OK):
            raise StepError('T201', 'The compiler (LLVM) is not in Tools: download it first.')
        if not has_sysroot(cfg):
            raise StepError('T205', 'The C library files are not in Tools/sysroot: run the setup again.')
        if not os.access(rust_lld(cfg), os.X_OK):
            raise StepError('T201', 'Rust\'s linker is not in Tools: install Rust first.')
        for path, text in config_files(cfg).items():
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path + '.tmp', 'w') as f:
                f.write(text)
            os.replace(path + '.tmp', path)
            log('written: ' + os.path.relpath(path, tools(cfg)))
        progress(0.3)
        os.makedirs(tools(cfg, 'build'), exist_ok=True)
        with tempfile.TemporaryDirectory(dir=tools(cfg, 'build')) as tmp:
            for compiler, name, text in ((clang(cfg), 'check.c', CHECK_C), (clangxx(cfg), 'check.cpp', CHECK_CXX)):
                src, exe = os.path.join(tmp, name), os.path.join(tmp, name + '.out')
                with open(src, 'w') as f:
                    f.write(text)
                try:
                    run([compiler, '-O1', src, '-o', exe], env(cfg), log, cancelled, 'The compiler check (%s)' % name)
                    run([exe], env(cfg), log, cancelled, 'The compiler check (%s)' % name)
                except StepError as e:
                    if e.code == 'S000':
                        raise
                    raise StepError('T206', str(e))
        progress(1.0)


# ---- the environment

def env(cfg, base=None):
    """The environment for every build command: Tools first on PATH, Tools' clang (with its configuration files),
    rustc linking with it, Rust inside Tools."""
    e = dict(os.environ if base is None else base)
    for k in CLEARED:
        e.pop(k, None)
    e['PATH'] = os.pathsep.join(bin_dirs(cfg) + [p for p in e.get('PATH', '').split(os.pathsep) if p])
    e['CC'] = clang(cfg)
    e['CXX'] = clangxx(cfg)
    e['CARGO_TARGET_%s_LINKER' % TRIPLE.upper().replace('-', '_')] = clang(cfg)
    e['RUSTUP_HOME'] = rust_home(cfg)
    e['CARGO_HOME'] = cargo_home(cfg)
    e['CARGO_TARGET_DIR'] = os.path.join(cfg.output, 'cargo-target')
    # bindgen (a Rust crate the game's build uses) loads Tools' libclang, which reads no configuration file: the
    # C library's headers are given to it here
    e['LIBCLANG_PATH'] = llvm(cfg, 'lib')
    e['BINDGEN_EXTRA_CLANG_ARGS'] = '--sysroot=' + shlex.quote(sysroot(cfg))
    return e


def cmake_args(cfg):
    """CMake options for a build with Tools only: the compilers (their configuration files do the rest), LLVM's
    archiver, Ninja, and CMake's searches kept inside Tools (CMAKE_SYSROOT and CMAKE_FIND_ROOT_PATH: a library,
    header or package is looked for only in Tools/sysroot and Tools, never in the system's /usr)."""
    return ['-DCMAKE_C_COMPILER=' + clang(cfg), '-DCMAKE_CXX_COMPILER=' + clangxx(cfg),
            '-DCMAKE_AR=' + llvm(cfg, 'bin', 'llvm-ar'), '-DCMAKE_RANLIB=' + llvm(cfg, 'bin', 'llvm-ranlib'),
            '-DCMAKE_MAKE_PROGRAM=' + tools(cfg, 'ninja', 'ninja'),
            '-DCMAKE_SYSROOT=' + sysroot(cfg), '-DCMAKE_FIND_ROOT_PATH=' + tools(cfg),
            '-DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY', '-DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY',
            '-DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY', '-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER']


# ---- running a command

def run(cmd, environ, log, cancelled, what, cwd=None, progress=None):
    """Runs cmd with environ (in cwd), its output line by line to log(); stops it when cancelled(). With progress,
    Ninja's '[n/m]' lines are passed on as progress(n / m). Returns the exit code."""
    core.forget_moved_source(cmd, log)
    log('$ ' + ' '.join(cmd))
    try:
        p = subprocess.Popen(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                             errors='replace', env=core.child_env(environ), **procs.group())
    except OSError as e:
        raise StepError('B401', '%s could not be started: %s' % (what, e))
    tail = deque(maxlen=20)
    try:
        for line in p.stdout:
            line = line.rstrip('\n').split('\r')[-1]
            tail.append(line)
            log(line)
            m = progress and re.match(r'\[(\d+)/(\d+)\]', line)
            if m:
                progress(int(m.group(1)) / max(1, int(m.group(2))))
            if cancelled():
                raise StepError('S000')
        code = p.wait()
    finally:
        if p.poll() is None:
            procs.stop(p)
        p.stdout.close()
    if code != 0:
        raise StepError('B402', '%s failed (exit code %d). The last lines:\n%s' % (what, code, '\n'.join(tail)))
    return code


def cargo_version(cfg):
    """The version cargo in Tools reports ('1.99.1'), or None."""
    if not os.access(cargo(cfg), os.X_OK):
        return None
    try:
        r = subprocess.run([cargo(cfg), '--version'], capture_output=True, text=True, timeout=60, env=env(cfg))
    except (OSError, subprocess.TimeoutExpired):
        return None
    m = re.match(r'cargo (\d+\.\d+\.\d+)', r.stdout)
    return m.group(1) if r.returncode == 0 and m else None


class InstallRust(Step):
    """Installs Rust (minimal) into Tools/rust with the downloaded rustup-init; nothing goes to the home folder."""
    name = 'Install Rust %s' % RUST_VERSION

    def done(self, cfg):
        return cargo_version(cfg) == RUST_VERSION

    def run(self, cfg, log, progress, cancelled):
        if not os.access(rustup_init(cfg), os.X_OK):
            raise StepError('T201', 'The Rust installer (rustup) is not in Tools: download it first.')
        progress(0.05)
        run([rustup_init(cfg), '-y', '--no-modify-path', '--profile', 'minimal',
             '--default-toolchain', RUST_VERSION], env(cfg), log, cancelled, 'The Rust installer')
        if cargo_version(cfg) != RUST_VERSION:
            raise StepError('T203', 'Rust was installed but cargo %s does not report version %s.'
                            % (cargo(cfg), RUST_VERSION))
        progress(1.0)

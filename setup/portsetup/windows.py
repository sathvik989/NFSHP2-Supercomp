"""The Windows target (2026-12-23, the lead: three installers, Windows first): the game built on Windows with the
Windows-hosted llvm-mingw, as the development's Windows build is made (its cmake/windows.cmake: that toolchain file names
the system, so CMake treats the build as a cross build on Windows too and the source tree's Windows branches apply).

Tools, as the toolchain file expects them (PS2_WIN_TOOLS = Tools):
    Tools/llvm-mingw/        the compiler (download.WINDOWS 'llvm-mingw')
    Tools/sdl2/x86_64-w64-mingw32/   SDL's own mingw package (download.WINDOWS 'sdl2')
    Tools/prefix/            zlib (built here) and the Vulkan import library (made here)
    Tools/rust/              Rust, inside Tools as on Linux
Standard library only. Nothing here has run on Windows yet: the Windows support of the source tree is still on the
helper's branch (PLAN.md "The three installers").
"""
import os
import re

from . import core, download
from .core import Step, StepError

TRIPLE = 'x86_64-w64-mingw32'
RUST_TARGET = 'x86_64-pc-windows-gnullvm'   # (the source tree's CMakeLists: the crates' Windows target)
EXE = '.exe'


# ---- paths

def tools(cfg, *parts):
    return os.path.join(cfg.root, 'Tools', *parts)


def mingw(cfg, *parts):
    return tools(cfg, 'llvm-mingw', *parts)


def tool(cfg, name):
    """One of llvm-mingw's programs: x86_64-w64-mingw32-clang.exe and so on."""
    return mingw(cfg, 'bin', '%s-%s%s' % (TRIPLE, name, EXE))


def clang(cfg):
    return tool(cfg, 'clang')


def clangxx(cfg):
    return tool(cfg, 'clang++')


def prefix(cfg, *parts):
    return tools(cfg, 'prefix', *parts)


def cmake_exe(cfg):
    return tools(cfg, 'cmake', 'bin', 'cmake' + EXE)


def ninja_exe(cfg):
    return tools(cfg, 'ninja', 'ninja' + EXE)


def rust_home(cfg):
    return tools(cfg, 'rust', 'rustup')


def cargo_home(cfg):
    return tools(cfg, 'rust', 'cargo')


def cargo(cfg):
    return os.path.join(cargo_home(cfg), 'bin', 'cargo' + EXE)


def rustup_init(cfg):
    return tools(cfg, 'rustup', 'rustup-init' + EXE)


def toolchain_file(cfg):
    """The source tree's own toolchain file (cmake/windows.cmake)."""
    return os.path.join(cfg.source, 'tools', 'ps2-native-recomp', 'cmake', 'windows.cmake')


# ---- the environment and CMake's options

CLEARED = ('RUSTUP_TOOLCHAIN', 'RUSTC', 'CARGO', 'RUSTC_WRAPPER', 'CARGO_BUILD_TARGET_DIR', 'RUSTFLAGS', 'LIBCLANG_PATH',
           'CPATH', 'C_INCLUDE_PATH', 'CPLUS_INCLUDE_PATH', 'LIBRARY_PATH', 'CFLAGS', 'CXXFLAGS', 'LDFLAGS', 'CC', 'CXX')


def env(cfg, base=None):
    """Every Windows build command's environment: Tools' programs first on PATH, Rust inside Tools, cargo linking the
    crates with llvm-mingw, bindgen reading Windows' headers from llvm-mingw."""
    e = dict(os.environ if base is None else base)
    for k in CLEARED:
        e.pop(k, None)
    bins = [mingw(cfg, 'bin'), tools(cfg, 'cmake', 'bin'), tools(cfg, 'ninja'), os.path.join(cargo_home(cfg), 'bin')]
    e['PATH'] = os.pathsep.join(bins + [p for p in e.get('PATH', '').split(os.pathsep) if p])
    e['CC'], e['CXX'] = clang(cfg), clangxx(cfg)
    e['RUSTUP_HOME'], e['CARGO_HOME'] = rust_home(cfg), cargo_home(cfg)
    e['CARGO_TARGET_DIR'] = os.path.join(cfg.output, 'cargo-target')
    e['CARGO_TARGET_%s_LINKER' % RUST_TARGET.upper().replace('-', '_')] = clang(cfg)
    e['LIBCLANG_PATH'] = mingw(cfg, 'bin')      # (libclang.dll: bindgen)
    e['BINDGEN_EXTRA_CLANG_ARGS'] = '--target=%s --sysroot=%s' % (TRIPLE, mingw(cfg, TRIPLE))
    return e


def game_cmake_args(cfg, source_dir, build_dir, flags=''):
    """CMake's command for the game on Windows: the source tree's toolchain file with Tools as PS2_WIN_TOOLS."""
    return [cmake_exe(cfg), '-S', source_dir, '-B', build_dir, '-G', 'Ninja',
            '-DCMAKE_TOOLCHAIN_FILE=' + toolchain_file(cfg), '-DPS2_WIN_TOOLS=' + tools(cfg),
            '-DCMAKE_MAKE_PROGRAM=' + ninja_exe(cfg), '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_CXX_FLAGS=' + flags,
            '-DPS2_WGPU_DIR=' + tools(cfg, 'wgpu_headers'), '-DPS2_GPU_API=vulkan', '-DPS2_COMMIT=' + core.VERSION,
            '-DPS2_CARGO_TARGET_DIR=' + os.path.join(cfg.output, 'cargo-target'),
            # (the first Proton run, 2026-12-23: "Could NOT find ZLIB") the toolchain file roots the searches in prefix/, but a
            # Windows target's default prefixes do not include that folder itself: zlib (release patch 0002) found here
            '-DCMAKE_PREFIX_PATH=' + prefix(cfg), '-DZLIB_ROOT=' + prefix(cfg), '-DZLIB_USE_STATIC_LIBS=ON',
            # (the same run's link: no SDL2 found, so no window.cpp) SDL's own mingw package, named directly
            '-DSDL2_DIR=' + tools(cfg, 'sdl2', TRIPLE, 'lib', 'cmake', 'SDL2')]


def host_cmake_args(cfg, source_dir, build_dir):
    """CMake's command for the translator (eerecomp), a program for this Windows PC itself: llvm-mingw, no toolchain file."""
    return [cmake_exe(cfg), '-S', source_dir, '-B', build_dir, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
            '-DCMAKE_C_COMPILER=' + clang(cfg), '-DCMAKE_CXX_COMPILER=' + clangxx(cfg),
            '-DCMAKE_MAKE_PROGRAM=' + ninja_exe(cfg)]


# ---- the Vulkan import library (the game links vulkan-1.dll, which the graphics driver installs)

def vulkan_def(functions):
    """vulkan-1.def for llvm-dlltool: the loader's exported functions (the core functions of the headers)."""
    return 'LIBRARY vulkan-1.dll\nEXPORTS\n' + ''.join('    %s\n' % f for f in sorted(set(functions)))


def vulkan_functions(include):
    """The vk* functions vulkan_core.h and vulkan_win32.h declare (VKAPI_ATTR ... VKAPI_CALL vkName): (the first Proton run's link,
    2026-12-23: vkCreateWin32SurfaceKHR is the Windows header's)"""
    found = []
    for name in ('vulkan_core.h', 'vulkan_win32.h'):
        p = os.path.join(include, 'vulkan', name)
        if os.path.isfile(p):
            with open(p, errors='replace') as f:
                found += re.findall(r'VKAPI_ATTR\s+\w+\s+VKAPI_CALL\s+(vk\w+)\s*\(', f.read())
    return found


# ---- the steps

def _run(cfg, cmd, log, progress, cancelled, what, cwd=None):
    from . import toolchain
    toolchain.run(cmd, env(cfg), log, cancelled, what, cwd=cwd, progress=progress)


class InstallRust(Step):
    """Rust (minimal) into Tools/rust with the downloaded rustup-init.exe, the crates' Windows target added."""
    name = 'Install Rust (Windows)'

    def done(self, cfg):
        # (the first Proton run, 2026-12-23: rustup's Windows default host is the MSVC one - build scripts then need Microsoft's
        # link.exe) the host must be the llvm-mingw one
        try:
            with open(os.path.join(rust_home(cfg), 'settings.toml')) as f:
                host_ok = RUST_TARGET in f.read()
        except OSError:
            host_ok = False
        return host_ok and os.path.isfile(cargo(cfg)) and os.path.isdir(os.path.join(rust_home(cfg), 'toolchains'))

    def run(self, cfg, log, progress, cancelled):
        from . import toolchain
        if not os.path.isfile(rustup_init(cfg)):
            raise StepError('T201', 'The Rust installer (rustup-init.exe) is not in Tools: download it first.')
        _run(cfg, [rustup_init(cfg), '-y', '--no-modify-path', '--profile', 'minimal', '--default-host', RUST_TARGET,
                   '--default-toolchain', toolchain.RUST_VERSION, '--target', RUST_TARGET], log, progress, cancelled,
             'The Rust installer')
        progress(1.0)


class BuildPrefix(Step):
    """Tools/prefix: zlib built with llvm-mingw, and vulkan-1's import library made by llvm-dlltool."""
    name = 'Build the Windows libraries (zlib, the Vulkan import library)'

    def done(self, cfg):
        try:
            with open(prefix(cfg, 'lib', 'vulkan-1.def')) as f:
                win32 = 'vkCreateWin32SurfaceKHR' in f.read()
        except OSError:
            win32 = False
        return (win32 and os.path.isfile(prefix(cfg, 'lib', 'libz.a')) and os.path.isfile(prefix(cfg, 'lib', 'libvulkan-1.dll.a')) and
                os.path.isfile(prefix(cfg, 'include', 'vulkan', 'vulkan_core.h')))

    def run(self, cfg, log, progress, cancelled):
        lib = prefix(cfg, 'lib')
        os.makedirs(lib, exist_ok=True)
        os.makedirs(prefix(cfg, 'include'), exist_ok=True)
        # the Vulkan headers where the toolchain file looks for them (Vulkan_INCLUDE_DIR = prefix/include)
        import shutil
        for d in ('vulkan', 'vk_video'):
            src = tools(cfg, 'vulkan_headers', 'include', d)
            if os.path.isdir(src):
                shutil.copytree(src, prefix(cfg, 'include', d), dirs_exist_ok=True)
        # the Vulkan import library
        d = prefix(cfg, 'lib', 'vulkan-1.def')
        with open(d, 'w') as f:
            f.write(vulkan_def(vulkan_functions(tools(cfg, 'vulkan_headers', 'include'))))
        _run(cfg, [mingw(cfg, 'bin', 'llvm-dlltool' + EXE), '-m', 'i386:x86-64', '-d', d, '-l',
                   prefix(cfg, 'lib', 'libvulkan-1.dll.a')], log, progress, cancelled, 'llvm-dlltool')
        progress(0.2)
        # zlib, static
        b = os.path.join(cfg.output, 'build', 'zlib-win')
        _run(cfg, [cmake_exe(cfg), '-S', tools(cfg, 'zlib'), '-B', b, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
                   '-DCMAKE_C_COMPILER=' + clang(cfg), '-DCMAKE_MAKE_PROGRAM=' + ninja_exe(cfg),
                   '-DCMAKE_INSTALL_PREFIX=' + prefix(cfg), '-DZLIB_BUILD_EXAMPLES=OFF'], log, progress, cancelled,
             'zlib (configure)')
        _run(cfg, [ninja_exe(cfg), '-C', b, 'install'], log, progress, cancelled, 'zlib (build)')
        if not os.path.isfile(prefix(cfg, 'lib', 'libz.a')):
            for n in ('libzlibstatic.a', 'libzs.a'):      # (zlib's static archive's names differ by version)
                if os.path.isfile(prefix(cfg, 'lib', n)):
                    import shutil
                    shutil.copy2(prefix(cfg, 'lib', n), prefix(cfg, 'lib', 'libz.a'))
        progress(1.0)


def recomp_dir(cfg):
    return os.path.join(cfg.source, 'tools', 'ps2-native-recomp')


def out(cfg, *parts):
    return os.path.join(cfg.output, *parts)


def ninja(cfg, build_dir, targets, log, progress, cancelled, what):
    from . import build
    _run(cfg, [ninja_exe(cfg), '-C', build_dir, '-j', str(build.jobs(cfg))] + list(targets), log, progress, cancelled, what)


def game_flags(cfg):
    """As build.game_flags, asked of llvm-mingw's clang: AVX2 when this PC has it, always -ffp-contract=off."""
    import subprocess
    try:
        r = subprocess.run([clangxx(cfg), '-march=native', '-dM', '-E', '-x', 'c++', '-'], input='', capture_output=True,
                           text=True, timeout=60, env=env(cfg))
    except (OSError, subprocess.TimeoutExpired) as e:
        raise StepError('T206', 'The compiler could not be asked about this processor: %s' % e)
    avx2 = r.returncode == 0 and '#define __AVX2__ 1' in r.stdout and os.environ.get('NFSHP2_NO_AVX2') != '1'  # (as build.game_flags)
    return '-mavx2 -ffp-contract=off' if avx2 else '-ffp-contract=off'


class BuildTools(Step):
    """The translators (eerecomp.exe, ioprecomp.exe) for this PC, built with llvm-mingw. (2026-12-23: built so from Linux
    and run under Proton, eerecomp.exe's 106 units were byte for byte the Linux one's.)"""
    name = 'Build the translator'

    def outputs(self, cfg):
        return [out(cfg, 'build', 'tools', 'eerecomp' + EXE), out(cfg, 'build', 'tools', 'ioprecomp' + EXE)]

    def run(self, cfg, log, progress, cancelled):
        b = out(cfg, 'build', 'tools')
        os.makedirs(b, exist_ok=True)
        _run(cfg, host_cmake_args(cfg, recomp_dir(cfg), b), log, progress, cancelled, 'Configuring the translator')
        ninja(cfg, b, ['eerecomp', 'ioprecomp'], log, progress, cancelled, 'Building the translator')

    def done(self, cfg):
        from . import build
        r = recomp_dir(cfg)
        return build.fresh(self.outputs(cfg), [os.path.join(r, 'recomp'), os.path.join(r, 'runtime', 'include'),
                                               os.path.join(r, 'CMakeLists.txt')])


class BuildGame(Step):
    """The runtime and the game in one CMake build (the source tree's Windows build: PS2_RUNTIME_LIB empty), the toolchain
    file with Tools; SDL2.dll and libwinpthread-1.dll land beside ps2run.exe."""
    name = 'Build the game'

    def exe(self, cfg):
        return out(cfg, 'build', 'game', 'ps2run' + EXE)

    def run(self, cfg, log, progress, cancelled):
        from . import build
        b = out(cfg, 'build', 'game')
        os.makedirs(b, exist_ok=True)
        for m in (os.path.join(recomp_dir(cfg), 'runtime', 'src', 'vk', 'shaderc', 'Cargo.toml'),
                  os.path.join(build.native(cfg), 'rust_assets', 'Cargo.toml')):
            if os.path.exists(m):
                _run(cfg, [cargo(cfg), 'fetch', '--locked', '--manifest-path', m], log, progress, cancelled, 'Fetching the Rust crates')
        _run(cfg, game_cmake_args(cfg, recomp_dir(cfg), b, game_flags(cfg) + build.game_tables_flag(cfg)) +
             ['-DPS2_GENERATED=' + build.generated(cfg), '-DPS2_NATIVE_DIR=' + build.native(cfg)], log, progress, cancelled,
             'Configuring the game')
        ninja(cfg, b, ['ps2run'], log, progress, cancelled, 'Building the game')
        for dll in ('SDL2.dll', 'libwinpthread-1.dll'):
            if not os.path.isfile(os.path.join(b, dll)):
                raise StepError('B403', '%s is not beside the game after the build.' % dll)

    def done(self, cfg):
        from . import build
        r = recomp_dir(cfg)
        return build.fresh([self.exe(cfg)], [out(cfg, 'generated', 'fingerprint.txt'), build.native(cfg),
                                             os.path.join(r, 'runtime'), os.path.join(r, 'host'), os.path.join(r, 'CMakeLists.txt'),
                                             os.path.join(r, 'cmake')])


LAUNCHER = r"""@echo off
rem Starts NFS Hot Pursuit 2 (written by the setup; made again at every setup run). Anything after Play.bat is passed on.
set "OUT=%~dp0"
set "ROOT=%~dp0.."
if not exist "%OUT%run" mkdir "%OUT%run"
if not exist "%ROOT%\Saves" mkdir "%ROOT%\Saves"
cd /d "%OUT%run"
start "" "%OUT%build\game\ps2run.exe" "%OUT%game\disc\{boot}" --disc {disc} --window --widescreen --memcard "%ROOT%\Saves\memcard.ps2" %*
"""


def launcher_text(boot, disc):
    """disc: build.disc_arg's text, its "$ROOT" made %ROOT%"""
    return LAUNCHER.format(boot=boot, disc=disc.replace('"$ROOT/', '"%ROOT%\\').replace('/', '\\'))


def download_steps(cfg):
    """The Windows Downloads page: the downloads, Rust, the libraries; build.ToolsReady last (build.py adds it)."""
    return download.steps(cfg) + [InstallRust(), BuildPrefix()]


# the Windows Python's start-up file (UsePython): its text files written with "\n" line ends
SITECUSTOMIZE = '''# (written by the setup, windows.UsePython - 2026-12-24) text files written with "\\n" line ends, as on Linux and macOS: the
# scripts' text outputs (lamps, paints, plates, track maps ...) then have the same bytes on every system.
import builtins
import io

_open = io.open


def _lf_open(file, mode='r', buffering=-1, encoding=None, errors=None, newline=None, closefd=True, opener=None):
    if newline is None and 'b' not in mode and any(c in mode for c in 'wax+'):
        newline = '\\n'
    return _open(file, mode, buffering, encoding, errors, newline, closefd, opener)


builtins.open = _lf_open
io.open = _lf_open
'''


class UsePython(Step):
    """(2026-12-24, the lead: "real Python") every script from here on runs in python.org's Python (Tools/python_win, a
    download), not in Setup.exe's packaged one, with the setup's own source (source/setup: -m portsetup...) on its path. The
    embeddable package's ._pth file (it would make Python ignore PYTHONPATH and the script's own folder) is set aside once.
    Runs every time (a switch inside this program), first of the Build page."""
    name = "Use the setup's Python"

    def done(self, cfg):
        return False

    def run(self, cfg, log, progress, cancelled):
        d = tools(cfg, 'python_win')
        exe = os.path.join(d, 'python.exe')
        if not os.path.isfile(exe):
            raise StepError('T201', "Python for the setup's scripts is missing. Download it again on the Downloads page.")
        for f in os.listdir(d):
            if f.endswith('._pth'):
                os.replace(os.path.join(d, f), os.path.join(d, f + '.off'))
        # (2026-12-24, the laptop's install against the Mac's: 158 text files differed only in their "\r\n" line ends)
        with open(os.path.join(d, 'sitecustomize.py'), 'w', newline='\n') as f:
            f.write(SITECUSTOMIZE)
        exec(SITECUSTOMIZE, {})                 # (and this program's own files: the tables, the stamps)
        core.use_python(exe, os.path.join(cfg.source, 'setup'), minor=12)   # (python.org's 3.12.10)
        log("the setup's scripts run in " + exe)
        progress(1.0)


def build_steps(cfg):
    """The Windows Build page: the disc's files, the translator, the translation (build.Translate with the .exe tools and
    this module's environment), the game, Play.bat."""
    from . import build
    from . import prebuilt
    return [UsePython(), prebuilt.UnpackTools(), build.ExtractGame(), BuildTools(), build.Translate()] + build.modern_steps(cfg) + [BuildGame(), build.Launcher(), build.InstallGame()]

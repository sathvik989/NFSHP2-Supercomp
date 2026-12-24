"""The Mac target (2026-12-23, the lead: the Mac installer): the game built on the Mac itself with zig as compiler and linker
(its own clang, the Mac's headers and libc++, its Mac linker: no Xcode), as the development's Mac build is made from Linux
(the source tree's cmake/macos.cmake with mac-cc.sh / mac-cxx.sh in their zig mode, PS2_MAC_COMPILER=zig). Apple's chips
build natively (PS2_MAC_ARM, SIMDe for Intel's vector names), Intel Macs as x86_64.

Tools, as the toolchain file expects them (PS2_MAC_TOOLS = Tools):
    Tools/zig/                      zig (download.macos_items 'zig')
    Tools/prefix/include/           the Vulkan headers, SDL2's headers (prefix/include/SDL2), zlib's
    Tools/prefix/lib[-arm64]/       libMoltenVK.dylib (both chips in one file), zlib (built here, the Mac's chip)
    Tools/sdl2/SDL2/SDL2.framework  SDL's own framework, taken from its disk image
    Tools/simde/simde/              SIMDe's headers (Apple's chips)
    Tools/bin/host-cc, host-c++     zig cc / c++ for programs of this Mac itself (the translator, Rust's build scripts)
    Tools/rust/                     Rust, inside Tools as everywhere
Checked: 2026-12-23 the whole game built for Apple's chips from Linux with zig alone (mac-cc.sh's zig mode). Not run on a Mac yet.
"""
import os
import shutil
import subprocess

from . import core, download
from .core import Step, StepError


def tools(cfg, *parts):
    return os.path.join(cfg.root, 'Tools', *parts)


def arch(cfg):
    return getattr(cfg, 'mac_arch', None) or download.mac_arch()


def arm(cfg):
    return arch(cfg) == 'arm64'


def rust_target(cfg):
    return 'aarch64-apple-darwin' if arm(cfg) else 'x86_64-apple-darwin'


def zig(cfg):
    return tools(cfg, 'zig', 'zig')


def prefix(cfg, *parts):
    return tools(cfg, 'prefix', *parts)


def lib_dir(cfg):
    """prefix/lib-arm64 for Apple's chips (cmake/macos.cmake's PS2_MAC_LIB), prefix/lib for Intel."""
    return prefix(cfg, 'lib-arm64' if arm(cfg) else 'lib')


def cmake_exe(cfg):
    return tools(cfg, 'cmake', 'CMake.app', 'Contents', 'bin', 'cmake')


def ninja_exe(cfg):
    return tools(cfg, 'ninja', 'ninja')


def rust_home(cfg):
    return tools(cfg, 'rust', 'rustup')


def cargo_home(cfg):
    return tools(cfg, 'rust', 'cargo')


def cargo(cfg):
    return os.path.join(cargo_home(cfg), 'bin', 'cargo')


def recomp_dir(cfg):
    return os.path.join(cfg.source, 'tools', 'ps2-native-recomp')


def wrapper(cfg, name):
    """The source tree's compiler wrappers (cmake/mac-cc.sh, mac-arm-cxx.sh, ...)."""
    return os.path.join(recomp_dir(cfg), 'cmake', name)


def target_cc(cfg, cxx=False):
    return wrapper(cfg, 'mac-%s%s.sh' % ('arm-' if arm(cfg) else '', 'cxx' if cxx else 'cc'))


def host(cfg, name):
    return tools(cfg, 'bin', name)


def out(cfg, *parts):
    return os.path.join(cfg.output, *parts)


# ---- the environment and CMake's options

CLEARED = ('RUSTUP_TOOLCHAIN', 'RUSTC', 'CARGO', 'RUSTC_WRAPPER', 'CARGO_BUILD_TARGET_DIR', 'RUSTFLAGS', 'LIBCLANG_PATH',
           'CPATH', 'C_INCLUDE_PATH', 'CPLUS_INCLUDE_PATH', 'LIBRARY_PATH', 'CFLAGS', 'CXXFLAGS', 'LDFLAGS', 'CC', 'CXX',
           'SDKROOT', 'MACOSX_DEPLOYMENT_TARGET', 'DEVELOPER_DIR')


def env(cfg, base=None):
    """Every Mac build command's environment: Tools' programs first, zig for every compile and link (PS2_MAC_COMPILER), Rust
    inside Tools, Rust's build scripts linked by zig (no Xcode's cc)."""
    e = dict(os.environ if base is None else base)
    for k in CLEARED:
        e.pop(k, None)
    bins = [tools(cfg, 'bin'), tools(cfg, 'zig'), os.path.dirname(cmake_exe(cfg)), tools(cfg, 'ninja'),
            os.path.join(cargo_home(cfg), 'bin')]
    e['PATH'] = os.pathsep.join(bins + [p for p in e.get('PATH', '').split(os.pathsep) if p])
    e['PS2_MAC_TOOLS'], e['PS2_MAC_COMPILER'] = tools(cfg), 'zig'
    e['CC'], e['CXX'] = host(cfg, 'host-cc'), host(cfg, 'host-c++')
    e['AR'] = wrapper(cfg, 'mac-ar.sh')
    e['RUSTUP_HOME'], e['CARGO_HOME'] = rust_home(cfg), cargo_home(cfg)
    e['CARGO_TARGET_DIR'] = out(cfg, 'cargo-target')
    for t in ('aarch64-apple-darwin', 'x86_64-apple-darwin'):
        e['CARGO_TARGET_%s_LINKER' % t.upper().replace('-', '_')] = host(cfg, 'host-cc')
    return e


def game_cmake_args(cfg, build_dir, flags='-ffp-contract=off'):
    """The game with the source tree's cmake/macos.cmake, Tools as PS2_MAC_TOOLS."""
    a = [cmake_exe(cfg), '-S', recomp_dir(cfg), '-B', build_dir, '-G', 'Ninja',
         '-DCMAKE_TOOLCHAIN_FILE=' + os.path.join(recomp_dir(cfg), 'cmake', 'macos.cmake'), '-DPS2_MAC_TOOLS=' + tools(cfg),
         '-DCMAKE_MAKE_PROGRAM=' + ninja_exe(cfg), '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_CXX_FLAGS=' + flags,
         '-DPS2_WGPU_DIR=' + tools(cfg, 'wgpu_headers'), '-DPS2_GPU_API=vulkan', '-DPS2_FPMODE=OFF',
         '-DPS2_COMMIT=' + core.VERSION, '-DPS2_CARGO_TARGET_DIR=' + out(cfg, 'cargo-target'),
         '-DCMAKE_PREFIX_PATH=' + prefix(cfg), '-DZLIB_ROOT=' + prefix(cfg), '-DZLIB_USE_STATIC_LIBS=ON',
         # (the first Mac run, 2026-12-23: Apple's chips have zlib in prefix/lib-arm64, which FindZLIB does not look in)
         '-DZLIB_LIBRARY=' + os.path.join(lib_dir(cfg), 'libz.a'), '-DZLIB_INCLUDE_DIR=' + prefix(cfg, 'include')]
    if arm(cfg):
        a += ['-DPS2_MAC_ARM=ON', '-DPS2_SIMDE_DIR=' + tools(cfg, 'simde_inc')]   # (holds simde/: the code includes <simde/x86/...>)
    return a


def host_cmake_args(cfg, source_dir, build_dir):
    """The translator, a program for this Mac: zig through Tools/bin/host-cc / host-c++, zig's ar."""
    return [cmake_exe(cfg), '-S', source_dir, '-B', build_dir, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
            '-DCMAKE_C_COMPILER=' + host(cfg, 'host-cc'), '-DCMAKE_CXX_COMPILER=' + host(cfg, 'host-c++'),
            '-DCMAKE_AR=' + wrapper(cfg, 'mac-ar.sh'), '-DCMAKE_RANLIB=' + wrapper(cfg, 'mac-ranlib.sh'),
            '-DCMAKE_MAKE_PROGRAM=' + ninja_exe(cfg)]


HOST_WRAPPER = '''#!/bin/sh
# zig for programs of this Mac itself (written by the setup)
exec "{zig}" {cmd} -Wno-error=date-time "$@"
'''


def _run(cfg, cmd, log, progress, cancelled, what, cwd=None):
    from . import toolchain
    toolchain.run(cmd, env(cfg), log, cancelled, what, cwd=cwd, progress=progress)


# ---- the steps

class HostCompilers(Step):
    """Tools/bin/host-cc, host-c++: zig cc / c++ for this Mac's own programs."""
    name = 'Set up the compiler (zig)'

    def done(self, cfg):
        return all(os.path.isfile(host(cfg, n)) for n in ('host-cc', 'host-c++'))

    def run(self, cfg, log, progress, cancelled):
        os.makedirs(tools(cfg, 'bin'), exist_ok=True)
        for name, cmd in (('host-cc', 'cc'), ('host-c++', 'c++')):
            p = host(cfg, name)
            with open(p, 'w') as f:
                f.write(HOST_WRAPPER.format(zig=zig(cfg), cmd=cmd))
            os.chmod(p, 0o755)
        progress(1.0)


class InstallRust(Step):
    """Rust (minimal) into Tools/rust with the downloaded rustup-init, this Mac's host and the crates' target."""
    name = 'Install Rust (macOS)'

    def done(self, cfg):
        try:
            with open(os.path.join(rust_home(cfg), 'settings.toml')) as f:
                host_ok = rust_target(cfg) in f.read()
        except OSError:
            host_ok = False
        return host_ok and os.path.isfile(cargo(cfg))

    def run(self, cfg, log, progress, cancelled):
        from . import toolchain
        init = tools(cfg, 'rustup', 'rustup-init')
        if not os.path.isfile(init):
            raise StepError('T201', 'The Rust installer (rustup-init) is not in Tools: download it first.')
        os.chmod(init, 0o755)
        _run(cfg, [init, '-y', '--no-modify-path', '--profile', 'minimal', '--default-host', rust_target(cfg),
                   '--default-toolchain', toolchain.RUST_VERSION, '--target', rust_target(cfg)], log, progress, cancelled,
             'The Rust installer')
        progress(1.0)


def find(root, name):
    for d, _dirs, files in os.walk(root):
        if name in files or name in _dirs:
            return os.path.join(d, name)
    return None


class BuildPrefix(Step):
    """Tools/prefix and Tools/sdl2 as cmake/macos.cmake reads them: the Vulkan headers, MoltenVK, SDL2's framework (from its
    disk image, with macOS's own hdiutil) and its headers, zlib built with zig for this Mac's chip."""
    name = 'Build the Mac libraries (zlib, MoltenVK, SDL2)'

    def done(self, cfg):
        return all(os.path.exists(p) for p in (
            os.path.join(lib_dir(cfg), 'libz.a'), prefix(cfg, 'lib', 'libMoltenVK.dylib'),
            prefix(cfg, 'include', 'vulkan', 'vulkan_core.h'), prefix(cfg, 'include', 'SDL2', 'SDL.h'),
            tools(cfg, 'sdl2', 'SDL2', 'SDL2.framework')))

    def run(self, cfg, log, progress, cancelled):
        os.makedirs(prefix(cfg, 'include'), exist_ok=True)
        os.makedirs(prefix(cfg, 'lib'), exist_ok=True)
        os.makedirs(lib_dir(cfg), exist_ok=True)
        for d in ('vulkan', 'vk_video'):
            src = tools(cfg, 'vulkan_headers', 'include', d)
            if os.path.isdir(src):
                shutil.copytree(src, prefix(cfg, 'include', d), dirs_exist_ok=True)
        mvk = find(tools(cfg, 'moltenvk'), 'libMoltenVK.dylib')
        if not mvk:
            raise StepError('M801', 'MoltenVK\'s download has no libMoltenVK.dylib.')
        shutil.copy2(mvk, prefix(cfg, 'lib', 'libMoltenVK.dylib'))
        progress(0.2)
        # SDL2's framework out of its disk image
        dmg = find(tools(cfg, 'sdl2'), 'SDL2-2.32.10.dmg')
        if not os.path.isdir(tools(cfg, 'sdl2', 'SDL2', 'SDL2.framework')):
            if not dmg:
                raise StepError('M802', 'SDL2\'s disk image is not in Tools/sdl2.')
            mnt = tools(cfg, 'sdl2', 'mnt')
            os.makedirs(mnt, exist_ok=True)
            _run(cfg, ['hdiutil', 'attach', '-nobrowse', '-readonly', '-mountpoint', mnt, dmg], log, progress, cancelled, 'hdiutil')
            try:
                fw = find(mnt, 'SDL2.framework')
                if not fw:
                    raise StepError('M802', 'SDL2\'s disk image has no SDL2.framework.')
                shutil.copytree(fw, tools(cfg, 'sdl2', 'SDL2', 'SDL2.framework'), symlinks=True)
            finally:
                subprocess.run(['hdiutil', 'detach', mnt], capture_output=True)
        if arm(cfg):  # SIMDe's headers as the code includes them (<simde/...>): Tools/simde_inc/simde
            dest = tools(cfg, 'simde_inc', 'simde')
            if not os.path.isdir(dest):
                shutil.copytree(tools(cfg, 'simde'), dest)
        headers = tools(cfg, 'sdl2', 'SDL2', 'SDL2.framework', 'Headers')
        shutil.copytree(headers, prefix(cfg, 'include', 'SDL2'), dirs_exist_ok=True)
        progress(0.5)
        # zlib, static, for this Mac's chip (the source tree's wrappers in zig mode)
        b = out(cfg, 'build', 'zlib-mac')
        # (--fresh: a configure that failed once - the .dmg test's first start - left a cache without the release flags: zig then
        # built zlib as debug, with UBSan calls no later link has)
        _run(cfg, [cmake_exe(cfg), '--fresh', '-S', tools(cfg, 'zlib'), '-B', b, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
                   '-DCMAKE_C_COMPILER=' + target_cc(cfg), '-DCMAKE_AR=' + wrapper(cfg, 'mac-ar.sh'),
                   '-DCMAKE_RANLIB=' + wrapper(cfg, 'mac-ranlib.sh'), '-DCMAKE_MAKE_PROGRAM=' + ninja_exe(cfg),
                   '-DCMAKE_SYSTEM_NAME=Darwin', '-DCMAKE_INSTALL_PREFIX=' + out(cfg, 'build', 'zlib-mac-install'),
                   '-DZLIB_BUILD_EXAMPLES=OFF'], log, progress, cancelled, 'zlib (configure)')
        _run(cfg, [ninja_exe(cfg), '-C', b, 'install'], log, progress, cancelled, 'zlib (build)')
        inst = out(cfg, 'build', 'zlib-mac-install')
        for n in ('libz.a', 'libzlibstatic.a', 'libzs.a'):
            if os.path.isfile(os.path.join(inst, 'lib', n)):
                shutil.copy2(os.path.join(inst, 'lib', n), os.path.join(lib_dir(cfg), 'libz.a'))
                break
        for h in ('zlib.h', 'zconf.h'):
            shutil.copy2(os.path.join(inst, 'include', h), prefix(cfg, 'include', h))
        progress(1.0)


class BuildTools(Step):
    """The translators (eerecomp, ioprecomp) for this Mac, built with zig."""
    name = 'Build the translator'

    def outputs(self, cfg):
        return [out(cfg, 'build', 'tools', 'eerecomp'), out(cfg, 'build', 'tools', 'ioprecomp')]

    def run(self, cfg, log, progress, cancelled):
        from . import build
        b = out(cfg, 'build', 'tools')
        os.makedirs(b, exist_ok=True)
        _run(cfg, host_cmake_args(cfg, recomp_dir(cfg), b), log, progress, cancelled, 'Configuring the translator')
        _run(cfg, [ninja_exe(cfg), '-C', b, '-j', str(build.jobs(cfg)), 'eerecomp', 'ioprecomp'], log, progress, cancelled,
             'Building the translator')

    def done(self, cfg):
        from . import build
        r = recomp_dir(cfg)
        return build.fresh(self.outputs(cfg), [os.path.join(r, 'recomp'), os.path.join(r, 'runtime', 'include'),
                                               os.path.join(r, 'CMakeLists.txt')])


class BuildGame(Step):
    """The runtime and the game in one CMake build with cmake/macos.cmake; MoltenVK and SDL2's framework put beside ps2run
    (its run-time search path: @executable_path, @executable_path/../lib)."""
    name = 'Build the game'

    def exe(self, cfg):
        return out(cfg, 'build', 'game', 'ps2run')

    def run(self, cfg, log, progress, cancelled):
        from . import build
        b = out(cfg, 'build', 'game')
        os.makedirs(b, exist_ok=True)
        for m in (os.path.join(recomp_dir(cfg), 'runtime', 'src', 'vk', 'shaderc', 'Cargo.toml'),
                  os.path.join(build.native(cfg), 'rust_assets', 'Cargo.toml')):
            if os.path.exists(m):
                _run(cfg, [cargo(cfg), 'fetch', '--locked', '--manifest-path', m], log, progress, cancelled, 'Fetching the Rust crates')
        _run(cfg, game_cmake_args(cfg, b, '-ffp-contract=off' + build.game_tables_flag(cfg)) + ['-DPS2_GENERATED=' + build.generated(cfg), '-DPS2_NATIVE_DIR=' + build.native(cfg)],
             log, progress, cancelled, 'Configuring the game')
        _run(cfg, [ninja_exe(cfg), '-C', b, '-j', str(build.jobs(cfg)), 'ps2run'], log, progress, cancelled, 'Building the game')
        shutil.copy2(prefix(cfg, 'lib', 'libMoltenVK.dylib'), os.path.join(b, 'libMoltenVK.dylib'))
        fw = os.path.join(b, 'SDL2.framework')
        if os.path.isdir(fw):
            shutil.rmtree(fw)
        shutil.copytree(tools(cfg, 'sdl2', 'SDL2', 'SDL2.framework'), fw, symlinks=True)

    def done(self, cfg):
        from . import build
        r = recomp_dir(cfg)
        return build.fresh([self.exe(cfg)], [out(cfg, 'generated', 'fingerprint.txt'), build.native(cfg),
                                             os.path.join(r, 'runtime'), os.path.join(r, 'host'), os.path.join(r, 'CMakeLists.txt'),
                                             os.path.join(r, 'cmake')])


LAUNCHER = '''#!/bin/sh
# Starts NFS Hot Pursuit 2 (written by the setup; made again at every setup run). Double-click it in Finder (the first time:
# right-click > Open). Anything after Play.command is passed on to the game.
OUT="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(dirname "$OUT")"
mkdir -p "$OUT/run" "$ROOT/Saves"
cd "$OUT/run" || exit 1
exec "$OUT/build/game/ps2run" "$OUT/game/disc/{boot}" --disc {disc} \\
    --window --widescreen --memcard "$ROOT/Saves/memcard.ps2" "$@"
'''


def launcher_text(boot, disc):
    return LAUNCHER.format(boot=boot, disc=disc)


def download_steps(cfg):
    """The Mac's Downloads page: the downloads, the zig wrappers, Rust, the libraries; build.ToolsReady last (build.py)."""
    return download.steps(cfg) + [HostCompilers(), InstallRust(), BuildPrefix()]


def build_steps(cfg):
    """The Mac's Build page: the disc's files, the translator, the translation, the game, Play.command."""
    from . import build
    from . import prebuilt
    return [build.UsePython(), prebuilt.UnpackTools(), build.ExtractGame(), BuildTools(), build.Translate()] + build.modern_steps(cfg) + [BuildGame(), build.Launcher(), build.InstallGame()]

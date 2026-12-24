"""The PS5 package from any of the three installers (2026-12-24, the lead: "We will offer PS5 pkg maker in all OSes", option A -
the PS5 tools built once and handed out as the PS5 kit). After the PC game is installed, with "Also make the PS5 package"; or
alone, the Target page's "PS5 (package only)" (the PC game not built: build.ps5_shared_steps):

    Unpack the PS5 kit               Tools/ps5kit from the kit archive (source/ps5/game/kit.json: its size and SHA-256)
    Download LLVM 21.1.8             the Mac's and Windows' (Linux: the setup's own Tools/llvm, the same version)
    Build the PS5 signing tool       ps5-native-tool from the kit's source, with this system's compiler and zlib
    Compile the PS5 game             the PC build's translation and the cars' tables, ps5/game/ps5_kit.cmake, the kit's Rust
    Link and sign the PS5 game       ps5/game/link.py (no bash)
    Make the PS5 package             ps5/game/stage_installed.py (the installed game folder) + the kit's ps5-pkgkit
                                     -> <folder>/Need For Speed Hot Pursuit 2 (PS5).pkg

The same title on every system: one LLVM version (21.1.8) and one kit. The console runs the package's installed game folder
(/app0/disc, /app0/data; host/ps5.cpp) and writes only to /data/nfshp2. Standard library only.
"""
import glob
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile

from . import core, download
from .core import Step, StepError
from .download import Item

PKG_NAME = 'Need For Speed Hot Pursuit 2 (PS5).pkg'
GH = 'https://github.com/llvm/llvm-project/releases/download/llvmorg-21.1.8/'
# the official LLVM 21.1.8 (GitHub's digests): the PS5 title's compiler and linker where the setup has no LLVM 21 of its own.
# Only the tools ps5_kit.cmake and link.py call and clang's own headers are unpacked (2026-12-24: the whole archive is 8.1 GB
# on the Mac, 3.9 GB on Windows; these 0.3 GB; every one of them runs on the system's libraries alone)
KEEP_MAC = ('bin/clang', 'bin/clang++', 'bin/clang-21', 'bin/ld.lld', 'bin/lld', 'bin/llvm-ar', 'bin/llvm-ranlib',
            'bin/llvm-objcopy', 'bin/llvm-nm', 'lib/clang/21/include/')     # (clang++ -> clang -> clang-21, ld.lld -> lld, ...)
KEEP_WIN = ('bin/clang.exe', 'bin/clang++.exe', 'bin/ld.lld.exe', 'bin/llvm-ar.exe', 'bin/llvm-ranlib.exe',
            'bin/llvm-objcopy.exe', 'bin/llvm-nm.exe', 'lib/clang/21/include/')
LLVM = {
    'macos-arm64': Item('ps5_llvm', 'LLVM (for the PS5 package)', '21.1.8', 'Apache-2.0 with LLVM exceptions',
                        "compiles and links the PS5 title", GH + 'LLVM-21.1.8-macOS-ARM64.tar.xz', 1503047352,
                        'b95bdd32a33a81ee4d40363aaeb26728a26783fcef26a4d80f65457433ea4669', 'LLVM-21.1.8-macOS-ARM64', KEEP_MAC),
    'windows': Item('ps5_llvm', 'LLVM (for the PS5 package)', '21.1.8', 'Apache-2.0 with LLVM exceptions',
                    "compiles and links the PS5 title", GH + 'clang+llvm-21.1.8-x86_64-pc-windows-msvc.tar.xz', 942572476,
                    '749d22f565fcd5718dbed06512572d0e5353b502c03fe1f7f17ee8b8aca21a47', 'clang+llvm-21.1.8-x86_64-pc-windows-msvc',
                    KEEP_WIN),
}
EXE = '.exe' if sys.platform == 'win32' else ''


def wanted(cfg):
    return bool(getattr(cfg, 'ps5', False) or getattr(cfg, 'ps5_only', False)) and cfg.target in ('linux', 'macos', 'windows')


def tools(cfg, *parts):
    return os.path.join(cfg.root, 'Tools', *parts)


def kit(cfg, *parts):
    return tools(cfg, 'ps5kit', *parts)


def out(cfg, *parts):
    return os.path.join(cfg.output, 'ps5', *parts)


def system(cfg):
    from .modern import cars
    return cars.system(cfg)


def llvm_dir(cfg):
    if cfg.target == 'linux':
        return tools(cfg, 'llvm')
    return tools(cfg, 'ps5_llvm')


def kit_meta(cfg):
    with open(os.path.join(cfg.source, 'ps5', 'game', 'kit.json')) as f:
        return json.load(f)


def kit_archive(cfg):
    """The kit archive: beside the source tree (source/ps5kit/<file>, or the folder above it), else downloaded from its url."""
    meta = kit_meta(cfg)
    for d in (os.path.join(cfg.source, 'ps5kit'), os.path.dirname(os.path.abspath(cfg.source)), cfg.root, download.downloads(cfg.root)):
        p = os.path.join(d, meta['file'])
        if os.path.isfile(p):
            return p
    return None


def sha256_of(path, cancelled=lambda: False):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            if cancelled():
                raise StepError('B403', 'Stopped.')
            h.update(block)
    return h.hexdigest()


def script_env(cfg):
    """The scripts' environment: the setup's own Python modules (numpy / Pillow / cryptography: Tools/python)."""
    e = dict(os.environ)
    e['PYTHONPATH'] = os.pathsep.join([tools(cfg, 'python')] + [p for p in [e.get('PYTHONPATH')] if p])
    e['PYTHONDONTWRITEBYTECODE'] = '1'
    return core.child_env(e)


def crc_library(cfg):
    return kit(cfg, 'bin', 'crc32c_fast' + ('.dll' if sys.platform == 'win32' else '.dylib' if sys.platform == 'darwin' else '.so'))


def run(cfg, cmd, log, cancelled, what, cwd=None, environ=None, progress=None):
    from . import toolchain as tc
    tc.run([str(c) for c in cmd], environ or script_env(cfg), log, cancelled, what, cwd=cwd, progress=progress)


class UnpackKit(Step):
    name = 'Unpack the PS5 kit'

    def done(self, cfg):
        try:
            with open(kit(cfg, '.done')) as f:
                return f.read().strip() == kit_meta(cfg)['sha256']
        except OSError:
            return False

    def run(self, cfg, log, progress, cancelled):
        meta = kit_meta(cfg)
        path = kit_archive(cfg)
        if path is None:
            if not meta.get('url'):
                raise StepError('P610', 'The PS5 kit (%s) is not here: put it beside the setup (source/ps5kit/).' % meta['file'])
            it = Item('ps5kit_file', 'The PS5 kit', meta['file'], 'GPL-3.0 / MIT (see SOURCES.txt inside)',
                      'the PS5 tools', meta['url'], meta['size'], meta['sha256'])
            path = download.fetch(it, download.downloads(cfg.root), log, lambda f: progress(f * 0.5), cancelled)
        log('checking %s (%.0f MB)' % (os.path.basename(path), os.path.getsize(path) / 1e6))
        if os.path.getsize(path) != meta['size'] or sha256_of(path, cancelled) != meta['sha256']:
            raise StepError('P611', 'The PS5 kit %s is not the one this setup was made for (its size or SHA-256 differ).' % path)
        progress(0.5)
        dest = kit(cfg)
        if os.path.isdir(dest):
            os.replace(dest, dest + '.old-' + str(os.getpid()))   # (moved aside, never deleted)
        os.makedirs(dest)
        base = os.path.realpath(dest)
        with tarfile.open(path) as t:
            for m in t.getmembers():
                target = os.path.realpath(os.path.join(dest, m.name))
                if not target.startswith(base + os.sep) or m.issym() or m.islnk():
                    raise StepError('N303', 'A file in the PS5 kit points outside its folder: ' + m.name)
            t.extractall(dest)
        with open(kit(cfg, '.done'), 'w') as f:
            f.write(meta['sha256'] + '\n')
        log('the PS5 kit is in ' + dest)
        progress(1.0)


class BuildSigningTool(Step):
    """ps5-native-tool (the kit's PS5_Vulkan/tooling/native: four C++ files and zlib), with this system's own compiler."""
    name = 'Build the PS5 signing tool'

    def exe(self, cfg):
        return kit(cfg, 'bin', 'ps5-native-tool' + EXE)

    def done(self, cfg):
        return os.path.isfile(self.exe(cfg)) and os.path.isfile(crc_library(cfg))

    def run(self, cfg, log, progress, cancelled):
        n = kit(cfg, 'PS5_Vulkan', 'tooling', 'native')
        files = [os.path.join(n, f) for f in ('native_app_builder.cpp', 'self_container.cpp', 'elf_object.cpp', 'sce_module_writer.cpp')]
        os.makedirs(kit(cfg, 'bin'), exist_ok=True)
        if cfg.target == 'windows':
            from . import windows
            cmd = [windows.clangxx(cfg), '-std=c++20', '-O2', '-static', '-I', windows.prefix(cfg, 'include'), *files,
                   windows.prefix(cfg, 'lib', 'libzlibstatic.a'), '-o', self.exe(cfg)]
            environ = windows.env(cfg)
        elif cfg.target == 'macos':
            from . import macos
            cmd = [macos.host(cfg, 'host-c++'), '-std=c++20', '-O2', '-I', macos.prefix(cfg, 'include'), *files,
                   os.path.join(macos.lib_dir(cfg), 'libz.a'), '-o', self.exe(cfg)]
            environ = macos.env(cfg)
        else:
            from . import libs, toolchain as tc
            cmd = [tc.clangxx(cfg), '-std=c++20', '-O2', '-I', os.path.join(libs.prefix(cfg.root), 'include'), *files,
                   os.path.join(libs.prefix(cfg.root), 'lib', 'libz.a'), '-o', self.exe(cfg)]
            environ = tc.env(cfg)
        run(cfg, cmd, log, cancelled, 'the PS5 signing tool', environ=environ)
        progress(0.9)
        # the package maker's CRC-32C (its PlayGo table; Python's own loop: a megabyte a second), built here as it would
        # build it itself with cc, which Windows has not, nor a Mac without the developer tools
        src = kit(cfg, 'ps5-pkgkit', 'src', 'ps5_pkgkit', 'format', 'crc32c_fast.c')
        extra = ['-static'] if cfg.target == 'windows' else (['-fPIC'] if cfg.target == 'linux' else [])
        run(cfg, [cmd[0], '-O2', '-shared', *extra, '-x', 'c', src, '-o', crc_library(cfg)], log, cancelled,
            "the PS5 package maker's CRC-32C", environ=environ)
        progress(1.0)


def cmake_and_ninja(cfg):
    if cfg.target == 'windows':
        from . import windows
        return windows.cmake_exe(cfg), windows.ninja_exe(cfg)
    if cfg.target == 'macos':
        from . import macos
        return macos.cmake_exe(cfg), macos.ninja_exe(cfg)
    from . import libs
    return libs.cmake(cfg.root), libs.ninja(cfg.root)


class CompileTitle(Step):
    """The PS5 game: the PC build's translation (Output/generated) and the added cars' tables, the source tree's native/ and
    runtime, compiled by LLVM 21.1.8 with ps5/game/ps5_kit.cmake; the Rust crates from the kit (no cargo)."""
    name = 'Compile the PS5 game'

    def done(self, cfg):
        return False   # (ninja does only what changed)

    def run(self, cfg, log, progress, cancelled):
        from . import build
        cmake, ninja = cmake_and_ninja(cfg)
        recomp = os.path.join(cfg.source, 'tools', 'ps2-native-recomp')
        b = out(cfg, 'build')
        sdk = kit(cfg, 'nfs_probe', '.deps', 'native', 'ps5-payload-sdk')
        flags = '-mavx2 -ffp-contract=off -fno-omit-frame-pointer -DNFS_RELEASE_BUILD=1' + build.game_tables_flag(cfg)
        args = [cmake, '-S', recomp, '-B', b, '-G', 'Ninja', '-DCMAKE_MAKE_PROGRAM=' + ninja,
                '-DCMAKE_TOOLCHAIN_FILE=' + os.path.join(cfg.source, 'ps5', 'game', 'ps5_kit.cmake'),
                '-DPS5_SDK=' + sdk, '-DPS5_LLVM=' + llvm_dir(cfg), '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_CXX_FLAGS=' + flags,
                '-DPS2_PLATFORM=ps5', '-DPS2_GPU_API=vulkan', '-DPS2_GAME=nfshp2release', '-DPS2_GENERATED=' + build.generated(cfg),
                '-DPS2_NATIVE_DIR=' + os.path.join(cfg.source, 'native'), '-DPS2_COMMIT=' + core.VERSION,
                '-DPS2_PS5_VULKAN_INCLUDE=' + kit(cfg, 'nfs_probe', 'external'),
                '-DPS2_PS5_VOLK_DIR=' + kit(cfg, 'nfs_probe', 'ps5', 'third_party', 'volk'),
                '-DPS2_PS5_ZLIB_INCLUDE=' + kit(cfg, 'PS5_Vulkan', '.deps', 'native', 'zlib', 'root', 'usr', 'include'),
                '-DPS2_PS5_PLATFORM_DIR=' + kit(cfg, 'nfs_probe', 'ps5', 'src'),
                '-DPS2_RUST_TARGET_JSON=' + os.path.join(cfg.source, 'ps5', 'game', 'rust', 'x86_64-sie-ps5-std.json'),
                '-DPS2_RUST_PREBUILT=' + kit(cfg, 'rust'), '-DPS2_PS5_LINK=' + os.path.join(cfg.source, 'ps5', 'game', 'link.sh'),
                '-DPS2_WGPU_DIR=' + tools(cfg, 'wgpu_headers'), '-DCMAKE_DISABLE_FIND_PACKAGE_Git=TRUE']
        run(cfg, args, log, cancelled, 'CMake (the PS5 game)', environ=os.environ.copy())
        progress(0.05)
        run(cfg, [ninja, '-C', b, '-j', str(build.jobs(cfg)), 'ps2run', 'ps2game', 'ps2runtime'], log, cancelled,
            'the PS5 game', environ=os.environ.copy(), progress=lambda f: progress(0.05 + 0.95 * f))


def title_inputs(cfg):
    """The title's inputs in CMake's order (the `title` rule's command: link.sh <build folder> <inputs...>)."""
    import shlex
    _, ninja = cmake_and_ninja(cfg)
    import re
    r = subprocess.run([ninja, '-C', out(cfg, 'build'), '-t', 'commands', 'title'], capture_output=True, text=True)
    lines = r.stdout.splitlines()
    # (Windows: CMake writes a long command into a batch file, the rule runs CMakeFiles\eboot.elf-<hash>.bat; its third line
    # is the command, ended by "|| (set FAIL_LINE=3& goto :ABORT)", 2026-12-24)
    for bat in [m.group(1) for x in lines for m in [re.search(r'(\S+\.bat)\b', x)] if m]:
        try:
            with open(os.path.join(out(cfg, 'build'), bat.replace('\\', os.sep))) as f:
                lines += [x.split(' || (set FAIL_LINE', 1)[0] for x in f.read().splitlines()]
        except OSError:
            pass
    line = [x for x in lines if 'link.sh' in x]
    if not line:
        raise StepError('P612', 'The PS5 build has no title rule (CMake did not configure the PS5 platform).')
    words = [w.strip('"') for w in shlex.split(line[-1].split('&&', 1)[-1], posix=(os.name != 'nt'))]
    at = next(i for i, w in enumerate(words) if w.endswith('link.sh'))
    return words[at + 2:]


def lld_option(cfg):
    """Linux: Rust's lld (the official LLVM's ld.lld needs libxml2.so.2, which newer systems no longer have: the PC build's
    toolchain.rust_lld for the same reason; LLD 23, as llvm-mingw's that linked the Windows test title, 2026-12-24)."""
    if cfg.target != 'linux':
        return []
    from . import toolchain as tc
    return ['--lld', tc.rust_lld(cfg)]


class LinkTitle(Step):
    name = 'Link and sign the PS5 game'

    def done(self, cfg):
        return False

    def run(self, cfg, log, progress, cancelled):
        work = out(cfg, 'title_build')
        if os.path.isdir(work):
            os.replace(work, work + '.old-' + str(os.getpid()))
        run(cfg, [*core.PY, os.path.join(cfg.source, 'ps5', 'game', 'link.py'), work, *title_inputs(cfg), '--kit', kit(cfg),
                  '--llvm', llvm_dir(cfg), '--tool', kit(cfg, 'bin', 'ps5-native-tool' + EXE),
                  '--builtins', kit(cfg, 'extra', 'clang_rt', 'libclang_rt.builtins-x86_64.a'), *lld_option(cfg)],
            log, cancelled, 'link.py')
        progress(1.0)


class MakePackage(Step):
    name = 'Make the PS5 package'

    def done(self, cfg):
        return False

    def run(self, cfg, log, progress, cancelled):
        from . import build
        title = glob.glob(os.path.join(out(cfg, 'title_build'), 'dist', '*'))
        if not title:
            raise StepError('P613', 'The PS5 game was not linked (no dist/ folder).')
        staged = out(cfg, 'package')
        if os.path.isdir(staged):
            os.replace(staged, staged + '.old-' + str(os.getpid()))
        # the installed game folder, or with the PS5 package only the same files gathered in Output (build.PS5GameFiles)
        game = build.ps5_game_files(cfg) if getattr(cfg, 'ps5_only', False) else os.path.join(cfg.root, build.GAME_FOLDER)
        run(cfg, [*core.PY, os.path.join(cfg.source, 'ps5', 'game', 'stage_installed.py'), title[0],
                  game, staged, '--icon', os.path.join(cfg.source, 'resources', 'icon')],
            log, cancelled, 'staging the PS5 package')
        progress(0.2)
        pkg = os.path.join(cfg.root, PKG_NAME)
        tool = kit(cfg, 'ps5-pkgkit', 'ps5pkgkit.py')
        environ = dict(script_env(cfg), PKGKIT_CRC32C=crc_library(cfg))
        run(cfg, [*core.PY, tool, 'build', staged, '-o', pkg, '--level', 'stored'], log, cancelled, 'ps5-pkgkit build',
            environ=environ)
        progress(0.9)
        run(cfg, [*core.PY, tool, 'verify', pkg], log, cancelled, 'ps5-pkgkit verify', environ=environ)
        log('The PS5 package: ' + pkg)
        progress(1.0)


def download_steps(cfg):
    if not wanted(cfg):
        return []
    it = LLVM.get(system(cfg)) if cfg.target != 'linux' else None
    return [download.Download(it)] if it else []


def build_steps(cfg):
    if not wanted(cfg):
        return []
    from . import build
    from .modern import cars
    # the package maker's fast AES (cryptography, in the setup's own Python modules): the Modern steps unpack them with
    # numpy / Pillow; an Original build has none of those steps (without them: the pure-Python cipher, an hour or more)
    extra = [cars.PythonLibs()] if (cfg.mode != 'modern' or cfg.target not in build.MODERN_TARGETS) and cars.wheels(cfg=cfg) else []
    return extra + [UnpackKit(), BuildSigningTool(), CompileTitle(), LinkTitle(), MakePackage()]

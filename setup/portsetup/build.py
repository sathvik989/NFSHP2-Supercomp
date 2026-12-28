"""The game's base steps for Linux (Modern mode's steps, modern_steps(), come between them): the build tools from <root>/Tools (downloads, the C library files, Rust, the
compiler's configuration, the libraries), then the game: check the system, take the boot program from the disc, build
the translator, translate the game's code, build the runtime and the game, write the start script.

Every configure and build runs with Tools' environment (toolchain.env) and CMake options (toolchain.cmake_args plus
the release's own options, game_cmake_args); nothing comes from the system but its C library at run time, the Vulkan
loader (libvulkan.so.1, linked against) and Python. download_steps(cfg) is what the Downloads page runs,
build_steps(cfg) the Build page; steps(cfg) is both. Standard library only.
"""
import glob
import hashlib
import os
import time
import re
import shutil
import signal
import subprocess

from . import procs
import sys
from collections import deque

from . import core, download, libs, regions, sysroot, toolchain as tc
from .core import Step, StepError

GAME = 'nfshp2release'          # the generated folder's name is also the game's name in the build (PS2_GAME)
NINJA_LINE = re.compile(r'^\[(\d+)/(\d+)\]')
SKIP_DIRS = {'target', '__pycache__', '.git', 'build', 'generated', 'games', 'third_party'}
# where the Vulkan loader and the drivers' descriptions are found on Linux
LIB_DIRS = ('/usr/lib/x86_64-linux-gnu', '/usr/lib64', '/usr/lib', '/lib/x86_64-linux-gnu', '/lib64', '/usr/local/lib')
ICD_DIRS = ('/usr/share/vulkan/icd.d', '/etc/vulkan/icd.d', '/usr/local/share/vulkan/icd.d',
            '/usr/local/etc/vulkan/icd.d')


# ---- paths

def recomp(cfg):
    return os.path.join(cfg.source, 'tools', 'ps2-native-recomp')


def native(cfg):
    return os.path.join(cfg.source, 'native')


def out(cfg, *parts):
    return os.path.join(cfg.output, *parts)


def generated(cfg):
    return out(cfg, 'generated', GAME)


def lists(cfg):
    """The four lists the translator reads (never without --remaps)."""
    return [os.path.join(native(cfg), '%s_%s.txt' % (k, GAME)) for k in ('entries', 'hooks', 'toggles', 'remaps')]


def boot_name(cfg):
    """The game program's name in Output and in the installed game: the US one for every region's disc (regions.py)."""
    return regions.BOOT


def disc_identity(cfg):
    """Which disc the game program was taken from: its region and the program's SHA-1."""
    d = cfg.disc('main')
    r = regions.find(d.sha1, d.boot) if d else None
    return '%s %s' % (r.name if r else d.boot, d.sha1) if d else ''


def elf(cfg):
    return out(cfg, 'game', 'disc', boot_name(cfg))


# ---- small helpers

def mtime(path):
    try:
        return os.path.getmtime(path)
    except OSError:
        return None


def newest(paths):
    """The newest modification time of these files and of every file below these folders (build folders skipped)."""
    best = 0.0
    for p in paths:
        if os.path.isdir(p):
            for d, dirs, files in os.walk(p):
                dirs[:] = [x for x in dirs if x not in SKIP_DIRS]
                for f in files:
                    best = max(best, mtime(os.path.join(d, f)) or 0.0)
        else:
            best = max(best, mtime(p) or 0.0)
    return best


def fresh(outputs, inputs):
    """True when every output exists and none is older than the newest input."""
    times = [mtime(o) for o in outputs]
    if not times or None in times:
        return False
    return min(times) >= newest(inputs)


def ninja_progress(line):
    """The fraction from a ninja status line ("[12/345] ..."), or None."""
    m = NINJA_LINE.match(line)
    if not m or int(m.group(2)) == 0:
        return None
    return int(m.group(1)) / int(m.group(2))


def locked(cmd, env=None):
    """The command under this machine's shared build lock (flock + nice) when PORT_SETUP_LOCK names one; else as it is."""
    lock = (env if env is not None else os.environ).get('PORT_SETUP_LOCK')
    return ['flock', lock, 'nice', '-n', '19'] + list(cmd) if lock else list(cmd)


def available_memory():
    """The memory free now in bytes (Linux: MemAvailable; Windows: GlobalMemoryStatusEx; the Mac: half its memory), or 0."""
    try:
        if sys.platform == 'win32':
            import ctypes

            class Status(ctypes.Structure):
                _fields_ = [('length', ctypes.c_ulong), ('load', ctypes.c_ulong), ('total', ctypes.c_ulonglong),
                            ('avail', ctypes.c_ulonglong), ('pagefile', ctypes.c_ulonglong), ('pagefree', ctypes.c_ulonglong),
                            ('virtual', ctypes.c_ulonglong), ('virtualfree', ctypes.c_ulonglong), ('ext', ctypes.c_ulonglong)]
            st = Status(ctypes.sizeof(Status))
            return st.avail if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(st)) else 0
        if sys.platform == 'darwin':
            return int(subprocess.run(['sysctl', '-n', 'hw.memsize'], capture_output=True, text=True).stdout) // 2
        with open('/proc/meminfo') as f:
            for line in f:
                if line.startswith('MemAvailable:'):
                    return int(line.split()[1]) * 1024
    except (OSError, ValueError, AttributeError):
        pass
    return 0


UNIT_MEMORY = 0.6 * (1 << 30)   # (2026-12-24: the largest translated unit, iop/stream.cpp, peaks at 569 MB in clang 21)


def jobs(cfg):
    """Compiles at once: the jobs asked for (default every thread), as many as the free memory holds at ~0.6 GB a unit.
    (2026-12-24, the lead's laptop: a fixed 4 and no memory reading on Windows / the Mac made its game build 17 minutes.)"""
    threads = os.cpu_count() or 1
    mem = available_memory()
    by_memory = max(1, int(mem // UNIT_MEMORY)) if mem else threads
    return max(1, min(cfg.jobs or threads, threads, by_memory))


def run(cmd, log, progress, cancelled, cwd=None, lock=True, parse=ninja_progress, what=None, env=None):
    """Runs a command (with env, default this process's environment), its output line by line to log(); progress
    from parse(line); stops it when cancelled()."""
    core.forget_moved_source(cmd, log)
    full = locked(cmd, env) if lock else list(cmd)
    log('$ ' + ' '.join(_quote(c) for c in cmd))
    tail = deque(maxlen=20)
    try:
        p = subprocess.Popen(full, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                             errors='replace', bufsize=1, env=core.child_env(env), **procs.group())
    except OSError as e:
        raise StepError('B401', '%s could not be started: %s' % (what or cmd[0], e))
    try:
        for line in p.stdout:
            line = line.rstrip('\n')
            tail.append(line)
            log(line)
            f = parse(line) if parse else None
            if f is not None:
                progress(f)
            if cancelled():
                _stop(p)
                raise StepError('S000')
        code = p.wait()
    finally:
        if p.poll() is None:
            _stop(p)
        p.stdout.close()
    if cancelled():
        raise StepError('S000')
    if code != 0:
        raise StepError('B402', '%s failed (exit code %d). The last lines:\n%s' % (what or cmd[0], code, '\n'.join(tail)))


def _stop(p):
    procs.stop(p)


def _quote(s):
    return s if re.fullmatch(r'[\w@%+=:,./-]+', s) else "'" + s.replace("'", "'\\''") + "'"


def translator(cfg, name):
    """Output/build/tools/<name> (.exe on the Windows target)."""
    return out(cfg, 'build', 'tools', name + ('.exe' if cfg.target == 'windows' else ''))  # (the Mac: no extension)


def build_env(cfg):
    """The build commands' environment: Tools' (toolchain.env), or the Windows target's (windows.env)."""
    if cfg.target == 'windows':
        from . import windows
        return windows.env(cfg)
    if cfg.target == 'macos':
        from . import macos
        return macos.env(cfg)
    return tc.env(cfg)


def tool_run(cfg, cmd, log, progress, cancelled, what, cwd=None, parse=ninja_progress):
    """A build command with Tools' environment."""
    run(cmd, log, progress, cancelled, cwd=cwd, parse=parse, what=what, env=tc.env(cfg))


# ---- what the user's system must have

def vulkan_loader():
    """The path of the system's Vulkan loader (libvulkan.so.1), or None."""
    for d in LIB_DIRS:
        p = os.path.join(d, 'libvulkan.so.1')
        if os.path.exists(p):
            return p
    return None


def vulkan_drivers():
    """The Vulkan drivers' description files (*.json) the loader reads."""
    dirs = list(ICD_DIRS)
    for base in os.environ.get('XDG_DATA_DIRS', '').split(os.pathsep):
        if base:
            dirs.append(os.path.join(base, 'vulkan', 'icd.d'))
    found = []
    for d in dirs:
        found += sorted(glob.glob(os.path.join(d, '*.json')))
    return found


class CheckTools(Step):
    """What the build needs from the user's system (everything else comes from Tools): the Vulkan loader and a
    graphics driver with Vulkan."""
    name = 'Check the system'

    def run(self, cfg, log, progress, cancelled):
        loader = vulkan_loader()
        log('%-28s %s' % ('Vulkan (libvulkan.so.1)', loader or 'MISSING'))
        if not loader:
            raise StepError('T207', 'libvulkan.so.1 was not found. Install your graphics card\'s driver with Vulkan '
                                    'support (on most systems the package is called vulkan-loader or libvulkan1), then '
                                    'start the setup again.')
        drivers = vulkan_drivers()
        log('%-28s %s' % ('Vulkan drivers', ', '.join(os.path.basename(d) for d in drivers) or 'NONE'))
        if not drivers:
            raise StepError('T208', 'No Vulkan driver is installed (no file in %s). Install or update your graphics '
                                    'card\'s driver with Vulkan support, then start the setup again.' % ICD_DIRS[0])
        progress(1.0)

    def done(self, cfg):
        return False


# ---- Vulkan's link library

def vulkan_link_library(cfg):
    return os.path.join(download.tools(cfg.root), 'vulkan_link', 'libvulkan.so')


def vulkan_functions(include):
    """The names of the functions Vulkan's C headers (include/vulkan/*.h) declare, sorted."""
    names = set()
    for path in glob.glob(os.path.join(include, 'vulkan', '*.h')):
        with open(path, encoding='utf-8', errors='replace') as f:
            names.update(re.findall(r'VKAPI_CALL\s+(vk\w+)\s*\(', f.read()))
    return sorted(names)


class VulkanLinkLibrary(Step):
    """A library to link the game against in place of the system's Vulkan loader: every Vulkan function as an empty
    stand-in, under the loader's run-time name (libvulkan.so.1), built with Tools' compiler from the Vulkan headers.
    The game then loads the system's libvulkan.so.1 when it starts; linking against the system's own file would tie
    the game to the system's C library version instead of Tools' (glibc 2.36)."""
    name = 'Make the Vulkan link library'

    def done(self, cfg):
        return libs.stamped(cfg.root, 'vulkan_link', libs.stamp_text(libs.item('vulkan_headers'))) and \
            os.path.exists(vulkan_link_library(cfg))

    def run(self, cfg, log, progress, cancelled):
        libs.need_compiler(cfg)
        include = os.path.join(download.tools(cfg.root), 'vulkan_headers', 'include')
        names = vulkan_functions(include)
        if not names:
            raise StepError('T202', 'The Vulkan headers in Tools declare no functions: download them again.')
        folder = os.path.dirname(vulkan_link_library(cfg))
        os.makedirs(folder, exist_ok=True)
        src = os.path.join(folder, 'vulkan_link.c')
        with open(src, 'w') as f:
            f.write('/* Written by the setup: only for linking; the system\'s libvulkan.so.1 is loaded at run time. */\n')
            f.writelines('void %s(void) {}\n' % n for n in names)
        tool_run(cfg, [tc.clang(cfg), '-shared', '-fPIC', '-O1', '-Wl,-soname,libvulkan.so.1', src, '-o',
                       vulkan_link_library(cfg)], log, progress, cancelled, 'The Vulkan link library', parse=None)
        log('%d Vulkan functions' % len(names))
        libs.write_stamp(cfg.root, 'vulkan_link', libs.stamp_text(libs.item('vulkan_headers')))
        progress(1.0)


# ---- the compile options

def game_flags(cfg):
    """The game's and the runtime's compile flags, as our builds: AVX2 when this PC has it, always with
    -ffp-contract=off (no fused multiply-add: the vector units' results stay the PS2's)."""
    try:
        r = subprocess.run([tc.clangxx(cfg), '-march=native', '-dM', '-E', '-x', 'c++', '-'], input='',
                           capture_output=True, text=True, timeout=60, env=tc.env(cfg))
    except (OSError, subprocess.TimeoutExpired) as e:
        raise StepError('T206', 'The compiler could not be asked about this processor: %s' % e)
    # (2026-12-27) NFSHP2_NO_AVX2=1: built as on a PC without AVX2 (the tests' way to that path - GitHub issue 1 - and a way out if
    # this PC's answer is wrong)
    if r.returncode == 0 and '#define __AVX2__ 1' in r.stdout and os.environ.get('NFSHP2_NO_AVX2') != '1':
        return '-mavx2 -ffp-contract=off' + profile_flag(cfg)
    return '-ffp-contract=off' + profile_flag(cfg)   # (2026-12-23: was '' - without AVX2 the build lost -ffp-contract=off)


def profile(cfg):
    """The release's speed profile (data/pgo/merged.profdata: our pgo_build.sh's, made with clang 21.1.8 - Tools' on Linux)."""
    return os.path.join(cfg.source, 'data', 'pgo', 'merged.profdata')


def profile_flag(cfg):
    """' -fprofile-use=...' when the release has its speed profile (the game thread ~17 % faster; no result changes: our
    gameplay and memory checks are run on the profiled build)."""
    if not os.path.isfile(profile(cfg)):
        return ''
    return (' -fprofile-use="%s" -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date -Wno-backend-plugin'
            % profile(cfg))


def game_cmake_args(cfg, build_dir, flags=''):
    """CMake's command for the source tree with Tools only: Tools' compiler and searches (toolchain.cmake_args), the
    libraries from Tools/prefix, the headers of Vulkan, webgpu.h and the desktop from Tools, SDL2 / zlib / jemalloc
    static, cargo building into Output, the version instead of git, Vulkan's link library (VulkanLinkLibrary)."""
    def t(*parts):
        return os.path.join(download.tools(cfg.root), *parts)
    return ([libs.cmake(cfg.root), '-S', recomp(cfg), '-B', build_dir, '-G', 'Ninja'] + tc.cmake_args(cfg) +
            ['-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_CXX_FLAGS=' + flags,
             '-DCMAKE_PREFIX_PATH=%s;%s' % (t('prefix'), t('vulkan_headers')),
             '-DPS2_WGPU_DIR=' + t('wgpu_headers'), '-DPS2_GPU_API=vulkan',
             '-DPS2_SDL2_STATIC=ON', '-DPS2_JEMALLOC_SYSTEM=OFF', '-DZLIB_USE_STATIC_LIBS=ON',
             '-DPS2_COMMIT=' + core.VERSION, '-DPS2_CARGO_TARGET_DIR=' + out(cfg, 'cargo-target'),
             '-DVulkan_INCLUDE_DIR=' + t('vulkan_headers', 'include'),
             # SDL's SDL_syswm.h includes the desktop's headers (X11, Wayland): Tools/desktop/include (libs.py)
             '-DCMAKE_C_STANDARD_INCLUDE_DIRECTORIES=' + libs.desktop(cfg.root, 'include'),
             '-DCMAKE_CXX_STANDARD_INCLUDE_DIRECTORIES=' + libs.desktop(cfg.root, 'include'),
             '-DVulkan_LIBRARY=' + vulkan_link_library(cfg),
             '-DCMAKE_SKIP_RPATH=ON'])           # no run-time search path into Tools (the link library's folder)


def ninja_build(cfg, build_dir, targets, log, progress, cancelled, what):
    tool_run(cfg, [libs.ninja(cfg.root), '-C', build_dir, '-j', str(jobs(cfg))] + list(targets), log, progress,
             cancelled, what)


class ExtractGame(Step):
    name = 'Take the game program from the disc'

    def run(self, cfg, log, progress, cancelled):
        d = cfg.disc('main')
        if not d:
            raise StepError('D101')
        from .discs import read_iso
        iso = read_iso(d.path)
        if iso is None:
            raise StepError('D102', '%s could not be read as a disc image.' % d.path)
        files = iso.files()
        dest = os.path.dirname(elf(cfg))
        os.makedirs(dest, exist_ok=True)
        region = regions.find(d.sha1, d.boot)
        for name, on_disc in (('SYSTEM.CNF', 'SYSTEM.CNF'), (boot_name(cfg), d.boot or boot_name(cfg))):
            key = find_file(files, on_disc)
            if key is None:
                raise StepError('D103', 'The disc has no %s: is it the right image?' % on_disc)
            data = iso.read(key)
            if name == boot_name(cfg) and region and region.name != 'US':
                try:
                    data = regions.program_in_us_layout(region, data)
                except ValueError as e:
                    raise StepError('D103', 'The program of %s: %s.' % (region.title, e))
                log('%s: its program is used as %s (one game for every region)' % (region.title, name))
            old = os.path.join(dest, name)
            if name == boot_name(cfg) and os.path.exists(old):      # (the same bytes keep their date: nothing translated again)
                with open(old, 'rb') as f:
                    if f.read() == data:
                        log('%s: the same as before' % name)
                        continue
            with open(os.path.join(dest, name) + '.tmp', 'wb') as f:
                f.write(data)
            os.replace(os.path.join(dest, name) + '.tmp', os.path.join(dest, name))
            log('%s: %d bytes' % (name, len(data)))
        for f in os.listdir(dest):              # (a program an earlier setup left under its own region's name)
            if re.fullmatch(r'[A-Z]{4}_\d{3}\.\d{2}', f) and f != boot_name(cfg):
                os.remove(os.path.join(dest, f))
        with open(self.stamp(cfg), 'w') as f:
            f.write(disc_identity(cfg) + '\n')
        # the game folder as the port tool makes it (the run finds its folder by this file)
        open(out(cfg, 'game', 'entries.txt'), 'a').close()
        progress(1.0)

    def done(self, cfg):
        if not cfg.disc('main') or not all(os.path.isfile(f) for f in
                                           (elf(cfg), os.path.join(os.path.dirname(elf(cfg)), 'SYSTEM.CNF'))):
            return False
        try:                                    # (which disc, not its date: another region's image can be the older file)
            with open(self.stamp(cfg)) as f:
                return f.read().strip() == disc_identity(cfg)
        except OSError:
            return False

    def stamp(self, cfg):
        return out(cfg, 'game', 'taken_from.txt')


def find_file(files, name):
    """The key of a file in the image's list by its name (any case, with or without a leading / or ;1)."""
    want = name.strip('/').upper()
    for key in files:
        if key.strip('/').split(';')[0].upper() == want:
            return key
    return None


class BuildTools(Step):
    name = 'Build the translator'

    def outputs(self, cfg):
        return [out(cfg, 'build', 'tools', 'eerecomp'), out(cfg, 'build', 'tools', 'ioprecomp')]

    def run(self, cfg, log, progress, cancelled):
        b = out(cfg, 'build', 'tools')
        os.makedirs(b, exist_ok=True)
        tool_run(cfg, game_cmake_args(cfg, b), log, progress, cancelled, 'Configuring the translator')
        ninja_build(cfg, b, ['eerecomp', 'ioprecomp'], log, progress, cancelled, 'Building the translator')

    def done(self, cfg):
        r = recomp(cfg)
        return fresh(self.outputs(cfg), [os.path.join(r, 'recomp'), os.path.join(r, 'runtime', 'include'),
                                         os.path.join(r, 'CMakeLists.txt')])


def fingerprint(folder):
    """SHA-256 over the sorted relative file names and their contents."""
    h = hashlib.sha256()
    names = []
    for d, dirs, files in os.walk(folder):
        for f in files:
            names.append(os.path.relpath(os.path.join(d, f), folder).replace(os.sep, '/'))
    for n in sorted(names):
        h.update(n.encode() + b'\0')
        with open(os.path.join(folder, n), 'rb') as f:
            for chunk in iter(lambda: f.read(1 << 20), b''):
                h.update(chunk)
        h.update(b'\0')
    return h.hexdigest()


class Translate(Step):
    name = "Translate the game's code"

    def inputs(self, cfg):
        s = os.path.join(cfg.source, 'scripts')
        return lists(cfg) + [elf(cfg), translator(cfg, 'eerecomp'), translator(cfg, 'ioprecomp'),
                             os.path.join(s, 'fast_regions.py'), os.path.join(s, 'iop_recomp.py')]

    def run(self, cfg, log, progress, cancelled):
        # (2026-12-27, the lead: "Aint no one wants to rebuild the same thing just to have the same output" - a newer setup ran the
        # translator again and its files, the same bytes, all got new dates: the whole game compiled again) translated into a staging
        # folder, then only the files whose bytes changed replace the old ones (core.sync_tree)
        final = generated(cfg)
        staging = out(cfg, 'generated.new')  # (the folder keeps its game's name: fast_regions.py takes the game from it)
        gen = os.path.join(staging, os.path.basename(os.path.normpath(final)))
        fp = out(cfg, 'generated', 'fingerprint.txt')
        if os.path.exists(fp):
            os.remove(fp)
        if os.path.isdir(staging):
            shutil.rmtree(staging)
        os.makedirs(gen, exist_ok=True)
        e, h, t, r = lists(cfg)
        run([translator(cfg, 'eerecomp'), elf(cfg), '--entries', e, '--hooks', h, '--toggles', t, '--remaps', r,
             '--out', gen], log, progress, cancelled, parse=None, what='The translator', env=build_env(cfg))
        progress(0.6)
        py = core.PY
        scripts = os.path.join(cfg.source, 'scripts')
        run([*py, os.path.join(scripts, 'fast_regions.py'), gen], log, progress, cancelled, lock=False, parse=None,
            what='The fast regions')
        progress(0.7)
        # the sound and pad modules (IRX) from the disc, translated as well (into generated/<game>/iop/); run here with
        # paths relative to that folder, so the files (their first line names the IRX) are the same in every user's folder
        iop_modules(cfg, gen, log, progress, cancelled)
        progress(0.9)
        changed = core.sync_tree(gen, final)
        shutil.rmtree(staging)
        gen = final
        log('The translated code: %d files new or changed (only those compile)' % changed)
        digest = fingerprint(gen)
        with open(fp, 'w') as f:
            f.write(digest + '\n')
        log('fingerprint: ' + digest)

    def done(self, cfg):
        return fresh([out(cfg, 'generated', 'fingerprint.txt')], self.inputs(cfg))


def iop_modules(cfg, gen, log, progress, cancelled):
    """What scripts/iop_recomp.py does (its module list and load addresses are taken from it)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location('iop_recomp', os.path.join(cfg.source, 'scripts', 'iop_recomp.py'))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    from .discs import read_iso
    iso = read_iso(cfg.disc('main').path)
    if iso is None:
        raise StepError('D102')
    iop = os.path.join(gen, 'iop')
    os.makedirs(os.path.join(iop, 'irx'), exist_ok=True)
    exe = translator(cfg, 'ioprecomp')
    for name, address in mod.MODULES.items():
        key = find_file(iso.files(), '%s/%s.IRX' % (mod.IRX_DIR, name))
        if key is None:
            raise StepError('D103', 'The disc has no %s.IRX: is it the right image?' % name)
        with open(os.path.join(iop, 'irx', name + '.IRX'), 'wb') as f:
            f.write(iso.read(key))
        run([exe, 'irx/%s.IRX' % name, name, hex(address), name.lower() + '.cpp'], log, progress, cancelled,
            cwd=iop, lock=False, parse=None, what='The module translator')


def cargo_fetch(cfg, log, progress, cancelled, manifests):
    """The Rust crates the build compiles offline, fetched first (a no-op when they are already here)."""
    for m in manifests:
        if os.path.exists(m):
            tool_run(cfg, [tc.cargo(cfg), 'fetch', '--locked', '--manifest-path', m], log, progress, cancelled,
                     'Fetching the Rust crates', parse=None)


class BuildRuntime(Step):
    name = 'Build the runtime'

    def lib(self, cfg):
        return out(cfg, 'build', 'runtime', 'libps2runtime.a')

    def run(self, cfg, log, progress, cancelled):
        b = out(cfg, 'build', 'runtime')
        os.makedirs(b, exist_ok=True)
        cargo_fetch(cfg, log, progress, cancelled,
                    [os.path.join(recomp(cfg), 'runtime', 'src', 'vk', 'shaderc', 'Cargo.toml')])
        tool_run(cfg, game_cmake_args(cfg, b, game_flags(cfg)), log, progress, cancelled, 'Configuring the runtime')
        ninja_build(cfg, b, ['ps2runtime'], log, progress, cancelled, 'Building the runtime')

    def done(self, cfg):
        r = recomp(cfg)
        return fresh([self.lib(cfg)], [os.path.join(r, 'runtime'), os.path.join(r, 'CMakeLists.txt'),
                                       os.path.join(r, 'cmake')])


class BuildGame(Step):
    name = 'Build the game'

    def exe(self, cfg):
        return out(cfg, 'build', 'game', 'ps2run')

    def run(self, cfg, log, progress, cancelled):
        b = out(cfg, 'build', 'game')
        os.makedirs(b, exist_ok=True)
        cargo_fetch(cfg, log, progress, cancelled, [os.path.join(native(cfg), 'rust_assets', 'Cargo.toml')])
        tool_run(cfg, game_cmake_args(cfg, b, game_flags(cfg) + game_tables_flag(cfg)) +
                 ['-DPS2_GENERATED=' + generated(cfg), '-DPS2_NATIVE_DIR=' + native(cfg),
                  '-DPS2_RUNTIME_LIB=' + BuildRuntime().lib(cfg)], log, progress, cancelled, 'Configuring the game')
        ninja_build(cfg, b, ['ps2run'], log, progress, cancelled, 'Building the game')

    def done(self, cfg):
        r = recomp(cfg)
        return fresh([self.exe(cfg)], [out(cfg, 'generated', 'fingerprint.txt'), BuildRuntime().lib(cfg),
                                       native(cfg), os.path.join(r, 'host'), os.path.join(r, 'CMakeLists.txt')])


LAUNCHER = '''#!/bin/sh
# Starts the game in Original mode with your own disc. Made by the setup; it is made again
# at every setup run. Anything after play.sh is passed on to the game.
OUT="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(dirname "$OUT")"
# the game keeps keys.ini, window.ini, logs/, states/ (recordings) and screenshots/ in the folder it runs in,
# its settings.ini beside the memory card
mkdir -p "$OUT/run" "$ROOT/Saves"
cd "$OUT/run" || exit 1
export PS2_DISPLAY_SCALE="${{PS2_DISPLAY_SCALE:-3}}"
export PS2_OUTPUT="${{PS2_OUTPUT:-3840x2160}}"
exec "$OUT/build/game/ps2run" "$OUT/game/disc/{boot}" --disc {disc} \\
    --window --widescreen --memcard "$ROOT/Saves/memcard.ps2" "$@"
'''


def disc_arg(cfg):
    """The disc for the start script: under "$ROOT" when it lies in the user's folder (the folder can be moved)."""
    p = os.path.abspath(cfg.disc('main').path)
    rel = os.path.relpath(p, os.path.abspath(cfg.root))
    if not rel.startswith('..'):
        return '"$ROOT/%s"' % rel.replace('"', '\\"')
    return '"%s"' % p.replace('"', '\\"')


class Launcher(Step):
    name = 'Write the start script'

    def run(self, cfg, log, progress, cancelled):
        win, mac = cfg.target == 'windows', cfg.target == 'macos'
        p = out(cfg, 'Play.bat' if win else 'Play.command' if mac else 'play.sh')
        try:
            os.makedirs(cfg.output, exist_ok=True)
            with open(p + '.tmp', 'w') as f:
                if win:
                    from . import windows
                    f.write(windows.launcher_text(boot_name(cfg), disc_arg(cfg)))
                elif mac:
                    from . import macos
                    f.write(macos.launcher_text(boot_name(cfg), disc_arg(cfg)))
                else:
                    f.write(LAUNCHER.format(boot=boot_name(cfg), disc=disc_arg(cfg)))
            if not win:
                os.chmod(p + '.tmp', 0o755)
            os.replace(p + '.tmp', p)
        except OSError as e:
            raise StepError('L501', str(e))
        log('Start the game with: ' + p)
        progress(1.0)

    def done(self, cfg):
        return False


GAME_FOLDER = 'Need For Speed Hot Pursuit 2'   # (the lead, 2026-12-23: the installed game, like any PC game)

GAME_NAME = GAME_FOLDER
# (the lead 2026-12-24: "we need proper game launch file, So a file named Need For Speed Hot Pursuit 2 .exe or .app or etc. No more
# bash or .sh") the game folder starts from the program itself, named as the game: started with no game program on its command line
# it finds disc/, data/ and Saves/ beside it and runs in that folder (host/installed.hpp); the release's defaults are Modern and the
# native renderer (native/release_env.cpp). Windows: the .exe (its icon in it, CMakeLists.txt); the Mac: an app bundle (no Terminal
# window), the folder holding it the game folder; Linux: the program and its .desktop launcher.
PROGRAMS = {'linux': GAME_NAME, 'macos': GAME_NAME + '.app', 'windows': GAME_NAME + '.exe'}
# what earlier installs put in the game folder to start it: removed at an install (the program replaces them)
OLD_START_FILES = ('play.sh', 'Play.command', 'Play.bat', GAME_NAME + '.lnk', 'ps2run', 'ps2run.exe')
MAC_PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleExecutable</key>
	<string>{exe}</string>
	<key>CFBundleName</key>
	<string>Need For Speed Hot Pursuit 2</string>
	<key>CFBundleIdentifier</key>
	<string>org.ps2port.nfshp2</string>
	<key>CFBundleIconFile</key>
	<string>nfshp2</string>
	<key>CFBundlePackageType</key>
	<string>APPL</string>
	<key>CFBundleShortVersionString</key>
	<string>{version}</string>
	<key>CFBundleVersion</key>
	<string>{version}</string>
	<key>LSMinimumSystemVersion</key>
	<string>13.0</string>
	<key>LSApplicationCategoryType</key>
	<string>public.app-category.racing-games</string>
	<key>NSLocalNetworkUsageDescription</key>
	<string>LAN Play: races with the other machines on your network.</string>
</dict>
</plist>
"""
MP3_README = """Put your own songs here (.mp3). In a race, press down on the D-pad for the next song; hold it to switch between the
game's music and these. They play in name order.
"""


def game_folder(cfg):
    return os.path.join(cfg.root, GAME_FOLDER)


def same_file(src, dst):
    """True when dst is src itself (one file, or a hard link of it) or has its size and modification time (a copy2 of it)."""
    try:
        if os.path.samefile(src, dst):
            return True
        a, b = os.stat(src), os.stat(dst)
        return a.st_size == b.st_size and int(a.st_mtime) == int(b.st_mtime)
    except OSError:
        return False


def link_or_copy(src, dst):
    """A hard link when both are on one drive (no second copy of a large file), else a copy."""
    if os.path.exists(dst):
        os.remove(dst)
    try:
        os.link(src, dst)
    except OSError:
        shutil.copy2(src, dst)


# (2026-12-23, the lead: no intermediates in the game folder) what the game reads of data/exports/ (native/*.cpp): each car's
# folder (its files and raw/sound/), plates/, auto_snow/, vanilla_lights/; of gt4/ its rims (gt4/<id>.gt3m) and the
# pictures (wheel_logos/, wheel_mini/*.rgba, badges/); of gt4_specii/ the mod's sound banks (extracted/carsound/). The car
# tools' work (model dumps, OBJ / glTF, extracted volumes, GT3's database) stays in Output. Anything else is kept.
WORK_SUFFIXES = ('.obj', '.mtl', '.yaml', '.glb', '.callbacks', '.png', '.img')
WORK_DIRS = ('model', 'paints', 'pat_work', 'badge_sources', 'img')


def installed_export(rel):
    """True when data/exports/<rel> belongs in the installed game."""
    parts = rel.replace(os.sep, '/').split('/')
    name = parts[-1]
    if any(p.startswith('.') for p in parts) or name == 'import.txt' or '.before' in name or name.endswith(WORK_SUFFIXES):
        return False
    if any(p.endswith('_dump') or p in WORK_DIRS or p.startswith('paints_') for p in parts[:-1]):
        return False
    top = parts[0]
    if top == 'gt3db':
        return False
    if top == 'gt4':
        return len(parts) == 2 and name.endswith('.gt3m') or parts[1] in ('wheel_logos', 'wheel_mini', 'badges')
    if top == 'gt4_specii':
        return parts[1:3] == ['extracted', 'carsound']
    return True


def install_data(src, dst):
    """Output/data into the game folder: linked where one drive holds both (no second copy), the exports filtered. Only what
    changed is linked or copied again, and what is no longer made is removed (2026-12-24: every install copied all ~9,700
    files again, 29 s on the laptop)."""
    keep = set()
    for base, dirs, files in os.walk(src):
        rel_dir = os.path.relpath(base, src)
        for f in files:
            rel = os.path.normpath(os.path.join(rel_dir, f))
            if rel.split(os.sep)[0] == 'exports' and not installed_export(os.path.relpath(rel, 'exports')):
                continue
            keep.add(rel)
            target = os.path.join(dst, rel)
            if not same_copy(os.path.join(base, f), target):
                os.makedirs(os.path.dirname(target), exist_ok=True)
                link_or_copy(os.path.join(base, f), target)
    for base, dirs, files in os.walk(dst, topdown=False):
        for f in files:
            if os.path.normpath(os.path.relpath(os.path.join(base, f), dst)) not in keep:
                os.remove(os.path.join(base, f))
        if base != dst and not os.listdir(base):
            os.rmdir(base)


def same_copy(src, dst):
    """dst is src's link, or a copy of the same size and time (copy2 keeps the time)."""
    try:
        a, b = os.stat(src), os.stat(dst)
    except OSError:
        return False
    return (a.st_ino == b.st_ino and a.st_dev == b.st_dev and a.st_ino != 0) or \
        (a.st_size == b.st_size and abs(a.st_mtime - b.st_mtime) < 0.01)


def program(cfg, g=None):
    """What the player starts in the installed folder: the .exe, the .app or the Linux program."""
    return os.path.join(g or game_folder(cfg), PROGRAMS.get(cfg.target, PROGRAMS['linux']))


def install_files(cfg, g, log, progress, copy_image=True):
    """The game's files into folder g: disc/ (the disc's few unpacked files and its image), data/ (Modern mode's), Saves/, MP3/.
    copy_image False: the image hard-linked where the drive allows (the PS5 package's files, Output/ps5/game_files)."""
    disc = os.path.join(g, 'disc')
    os.makedirs(disc, exist_ok=True)
    shutil.copytree(out(cfg, 'game', 'disc'), disc, dirs_exist_ok=True)   # (the disc's few unpacked files)
    iso = cfg.disc('main').path
    target = os.path.join(disc, os.path.basename(iso))
    # (the lead 2026-12-23) the image already installed stays: it is the same file (an update, or the ISO folder's copy
    # deleted after the install - the setup then reads the installed one), or the same size and time as the source
    for old in os.listdir(disc):
        if old.lower().endswith('.iso') and os.path.join(disc, old) != target:
            os.remove(os.path.join(disc, old))        # (an image of another name: replaced)
    if not same_file(iso, target):
        # (the lead 2026-12-24: "let it copy the first time") a copy, not a hard link: the game folder its own; copy2 keeps
        # the time, so the next install sees the same file and skips it
        log('the disc image into %s (%.1f GB)' % (g, os.path.getsize(iso) / 1e9))
        if os.path.exists(target):
            os.remove(target)
        if copy_image:
            shutil.copy2(iso, target)
        else:
            link_or_copy(iso, target)
    progress(0.6)
    data = os.path.join(g, 'data')
    if os.path.isdir(out(cfg, 'data')):
        install_data(out(cfg, 'data'), data)
    progress(0.9)
    os.makedirs(os.path.join(g, 'Saves'), exist_ok=True)
    os.makedirs(os.path.join(g, 'MP3'), exist_ok=True)
    readme = os.path.join(g, 'MP3', 'README.txt')
    if not os.path.exists(readme):
        with open(readme, 'w') as f:
            f.write(MP3_README)


def remove_path(p):
    if os.path.islink(p) or os.path.isfile(p):
        os.remove(p)
    elif os.path.isdir(p):
        shutil.rmtree(p)


def install_program(cfg, g, log):
    """The program into the game folder under the game's name, with its libraries (Windows' DLLs; the Mac's in the app bundle,
    found through its search path @executable_path); earlier installs' start files and program removed."""
    game = out(cfg, 'build', 'game')
    exe = 'ps2run.exe' if cfg.target == 'windows' else 'ps2run'
    if not os.path.isfile(os.path.join(game, exe)):
        raise StepError('B404', 'The game was not built: %s is missing.' % os.path.join(game, exe))
    for old in OLD_START_FILES:
        if os.path.lexists(os.path.join(g, old)):
            remove_path(os.path.join(g, old))
    libraries = [f for f in os.listdir(game) if f.endswith(('.dll', '.dylib')) or
                 (f.endswith('.framework') and os.path.isdir(os.path.join(game, f)))]
    if cfg.target == 'macos':
        app = program(cfg, g)
        where = os.path.join(app, 'Contents', 'MacOS')
        os.makedirs(where, exist_ok=True)
        os.makedirs(os.path.join(app, 'Contents', 'Resources'), exist_ok=True)
        for f in libraries:                      # (an earlier install's, beside the game folder's start file)
            if os.path.lexists(os.path.join(g, f)):
                remove_path(os.path.join(g, f))
        with open(os.path.join(app, 'Contents', 'Info.plist'), 'w') as f:
            f.write(MAC_PLIST.format(exe=GAME_NAME, version=core.VERSION))
        icns = os.path.join(cfg.source, 'resources', 'icon', 'nfshp2.icns')
        if os.path.isfile(icns):
            shutil.copy2(icns, os.path.join(app, 'Contents', 'Resources', 'nfshp2.icns'))
        target = os.path.join(where, GAME_NAME)
    else:
        where = g
        target = program(cfg, g)
    if not same_copy(os.path.join(game, exe), target):
        shutil.copy2(os.path.join(game, exe), target)
    for f in libraries:
        p, d = os.path.join(game, f), os.path.join(where, f)
        if os.path.isdir(p):
            if os.path.isdir(d):
                shutil.rmtree(d)
            shutil.copytree(p, d, symlinks=True)
        elif not same_copy(p, d):
            shutil.copy2(p, d)
    if cfg.target == 'macos':
        try:                                     # (the bundle sealed with the ad-hoc signature its program already has)
            # (--identifier: the bundle's own, not the program's file name "ps2run" - macOS's permissions go by it; the Local Network one for
            # LAN Play, 2026-12-26: without NSLocalNetworkUsageDescription every race packet to another machine was "No route to host")
            # (2026-12-27, the lead's M1 update test: "resource fork, Finder information, or similar detritus not allowed" - a Desktop that
            # iCloud keeps puts Finder / file-provider tags on the files; codesign refuses them, and without the identifier LAN Play's
            # permission is gone) the tags cleared first
            subprocess.run(['xattr', '-cr', program(cfg, g)], timeout=120, capture_output=True)
            subprocess.run(['codesign', '--force', '--deep', '--sign', '-', '--identifier', 'org.ps2port.nfshp2', program(cfg, g)], check=True, timeout=120,
                           capture_output=True)
        except (OSError, subprocess.SubprocessError) as e:
            log('the app bundle: not signed (%s); it runs without' % e)
    return program(cfg, g)


class InstallGame(Step):
    """The installed game: <folder>/Need For Speed Hot Pursuit 2 with the program named as the game (and its libraries), disc/
    (the disc's files and image), data/ (Modern mode's: the added cars, tracks, police skins, events, tunings), Saves/ and MP3/.
    The program, started with no arguments, runs in that folder (host/installed.hpp): its data root is data/ (native/paths.cpp),
    its MP3 folder MP3/, its saves and settings beside Saves/memcard.ps2. Build files stay in Output (removable)."""
    name = 'Install the game'

    def run(self, cfg, log, progress, cancelled):
        g = game_folder(cfg)
        os.makedirs(g, exist_ok=True)
        start = install_program(cfg, g, log)
        progress(0.2)
        install_files(cfg, g, log, progress)
        game_icon(cfg, g, log)
        button_icons(cfg, g, log)
        log('The game is installed in: ' + g)
        log('Start it with: ' + start)
        progress(1.0)

    def done(self, cfg):
        return False


def ps5_game_files(cfg):
    """The game's files the PS5 package is made from when no PC game is installed (the PS5 package only)."""
    return out(cfg, 'ps5', 'game_files')


class PS5GameFiles(Step):
    """(the PS5 package only, the lead 2026-12-24) the installed folder's disc/, data/ and MP3/ without the PC program, in Output
    (the image hard-linked where the drive allows): ps5kit.MakePackage stages the package from it."""
    name = 'Gather the game files for the PS5'

    def run(self, cfg, log, progress, cancelled):
        g = ps5_game_files(cfg)
        os.makedirs(g, exist_ok=True)
        install_files(cfg, g, log, progress, copy_image=False)
        button_icons(cfg, g, log)  # (2026-12-25: the button icons and the S / M / L letters, as the PC install)
        progress(1.0)

    def done(self, cfg):
        return False


def game_icon(cfg, g, log):
    """(the lead 2026-12-24) the game's icon: the source tree's resources/icon into the game's data/ (the shortcuts' icon); the .exe
    and the app bundle carry it themselves; Linux: the game folder's desktop launcher on the program. A launcher that cannot be made
    is said and the install goes on (the program runs without it)."""
    icons = os.path.join(cfg.source, 'resources', 'icon')
    if not os.path.isdir(icons):
        return
    own = {'windows': 'nfshp2.ico', 'macos': 'nfshp2.icns'}.get(cfg.target, 'nfshp2_512.png')
    icon = os.path.join(g, 'data', own)           # (the lead 2026-12-24: tidy - the icon file in data, not beside the game)
    os.makedirs(os.path.dirname(icon), exist_ok=True)
    shutil.copy2(os.path.join(icons, own), icon)
    if os.path.exists(os.path.join(g, own)):      # an earlier install's, beside the game (the installer's own file)
        os.remove(os.path.join(g, own))
    if cfg.target not in ('windows', 'macos'):
        try:
            write_desktop_file(os.path.join(g, GAME_NAME + '.desktop'), program(cfg, g), g, icon)
        except OSError as e:
            log('the game folder\'s desktop launcher: not made (%s); the program runs without it' % e)


def button_icons(cfg, g, log):
    """(the lead 2026-12-25: "ship the button pictures as files") the pads' and the keyboard's button icons (Kenney, CC0) and their
    pictures made ahead (resources/button_icons/made: ours alone) into the game's data/button_icons; the finished pictures
    (made/cache: the game's own glyphs are in them) are made by the game at its first start, not shipped."""
    src = os.path.join(cfg.source, 'resources', 'button_icons')
    if not os.path.isdir(src):
        log('the button icons: not in the source (%s); the game shows its own button pictures' % src)
        return
    dst = os.path.join(g, 'data', 'button_icons')
    shutil.copytree(src, dst, dirs_exist_ok=True, ignore=shutil.ignore_patterns('cache', '*.part'))
    # (2026-12-25) the Select Rims S / M / L letters (ours: scripts/size_swatches.py) where customize.cpp reads them
    ui = os.path.join(cfg.source, 'resources', 'ui')
    if os.path.isdir(ui):
        os.makedirs(os.path.join(g, 'data', 'exports', 'ui'), exist_ok=True)
        for f in os.listdir(ui):
            if f.endswith('.rgba'):
                shutil.copy2(os.path.join(ui, f), os.path.join(g, 'data', 'exports', 'ui', f))


def desktop_entry(target, folder, icon):
    return ('[Desktop Entry]\nType=Application\nName=%s\nExec="%s"\nPath=%s\nIcon=%s\nTerminal=false\nCategories=Game;\n'
            % (GAME_NAME, ''.join('\\' + c if c in '"`$\\' else c for c in target).replace('%', '%%'), folder, icon))


def write_desktop_file(path, target, folder, icon):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w') as f:
        f.write(desktop_entry(target, folder, icon))
    os.chmod(path, 0o755)


def linux_desktop_dir():
    """The desktop folder (xdg-user-dir DESKTOP: a translated name too), else ~/Desktop."""
    try:
        r = subprocess.run(['xdg-user-dir', 'DESKTOP'], capture_output=True, text=True, timeout=10)
        d = r.stdout.strip()
        if r.returncode == 0 and d and os.path.abspath(d) != os.path.expanduser('~'):
            return d
    except (OSError, subprocess.SubprocessError):
        pass
    return os.path.expanduser('~/Desktop')


def windows_desktop():
    """The user's Desktop folder (SHGetKnownFolderPath: a OneDrive Desktop too), else %USERPROFILE%\\Desktop."""
    try:
        import ctypes
        import uuid
        from ctypes import wintypes
        guid = uuid.UUID('{B4BFCC3A-DB2C-424C-B029-7FE99A87C641}')   # FOLDERID_Desktop
        buf = ctypes.c_wchar_p()
        if ctypes.windll.shell32.SHGetKnownFolderPath(ctypes.c_char_p(guid.bytes_le), 0, None, ctypes.byref(buf)) == 0:
            path = buf.value
            ctypes.windll.ole32.CoTaskMemFree(buf)
            if path:
                return path
    except (ImportError, AttributeError, OSError, ValueError):
        pass
    return os.path.join(os.environ.get('USERPROFILE') or os.path.expanduser('~'), 'Desktop')


def shell_link(target, folder, icon):
    """A Windows shortcut (.lnk, [MS-SHLLINK]) to a local file: the header, its LinkInfo (the volume and the path, ANSI and
    UTF-16), the working folder and the icon; no item ID list (Windows resolves the path)."""
    import struct

    def utf16(text):
        return text.encode('utf-16-le')

    def string(text):
        return struct.pack('<H', len(utf16(text)) // 2) + utf16(text)

    flags = 0x02 | 0x10 | 0x40 | 0x80            # HasLinkInfo, HasWorkingDir, HasIconLocation, IsUnicode
    header = struct.pack('<I16sIIQQQIiIHHII', 0x4C, bytes.fromhex('0114020000000000c000000000000046'), flags, 0x20,
                         0, 0, 0, 0, 0, 1, 0, 0, 0, 0)
    volume = struct.pack('<IIII', 17, 3, 0, 16) + b'\0'           # a fixed drive, no label
    ansi = target.encode('mbcs' if sys.platform == 'win32' else 'latin-1', 'replace') + b'\0'
    head = 0x24
    volume_at = head
    path_at = volume_at + len(volume)
    suffix_at = path_at + len(ansi)
    wide_at = suffix_at + 1
    wide = utf16(target) + b'\0\0'
    wide_suffix_at = wide_at + len(wide)
    size = wide_suffix_at + 2
    info = struct.pack('<IIIIIIIII', size, head, 1, volume_at, path_at, 0, suffix_at, wide_at, wide_suffix_at) + \
        volume + ansi + b'\0' + wide + b'\0\0'
    assert len(info) == size
    return header + info + string(folder) + string(icon) + b'\0\0\0\0'


def desktop_shortcut(cfg, home=None):
    """(the lead 2026-12-24: the Done page's "Create a desktop shortcut", ticked by default) a shortcut to the installed program:
    Windows a .lnk on the Desktop with the game's icon (data/nfshp2.ico); the Mac the .app's alias (a symbolic link, which Finder
    shows and opens as one) on the Desktop; Linux a .desktop launcher on the desktop and in ~/.local/share/applications (the
    applications menu). home: the home folder (tests). Returns the shortcuts made; raises OSError when none could be."""
    g = game_folder(cfg)
    start = program(cfg, g)
    if not os.path.exists(start):
        raise OSError('the game is not installed (%s is missing)' % start)
    if cfg.target == 'windows':
        icon = os.path.join(g, 'data', 'nfshp2.ico')
        ps = ("$d=[Environment]::GetFolderPath('Desktop'); $p=Join-Path $d '%s.lnk'; "
              "$s=(New-Object -ComObject WScript.Shell).CreateShortcut($p); $s.TargetPath='%s'; $s.WorkingDirectory='%s'; "
              "$s.IconLocation='%s,0'; $s.Save(); Write-Output $p") % tuple(x.replace("'", "''") for x in (GAME_NAME, start, g, icon))
        try:
            r = subprocess.run(['powershell', '-NoProfile', '-NonInteractive', '-Command', ps], check=True, timeout=60,
                               capture_output=True, text=True, creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
            made = [line.strip() for line in r.stdout.splitlines() if line.strip().lower().endswith('.lnk')]
        except (OSError, subprocess.SubprocessError):
            made = []
        if made and os.path.isfile(made[-1]):
            return made[-1:]
        # (2026-12-24, under Wine: its powershell.exe is a stub that makes nothing) the .lnk written here instead
        link = os.path.join(os.path.join(home, 'Desktop') if home else windows_desktop(), GAME_NAME + '.lnk')
        os.makedirs(os.path.dirname(link), exist_ok=True)
        with open(link, 'wb') as f:
            f.write(shell_link(start, g, icon))
        return [link]
    if cfg.target == 'macos':
        link = os.path.join(home or os.path.expanduser('~'), 'Desktop', GAME_NAME)
        os.makedirs(os.path.dirname(link), exist_ok=True)
        if os.path.islink(link) or os.path.isfile(link):
            os.remove(link)
        elif os.path.exists(link):
            raise OSError('%s is in the way (a folder)' % link)
        os.symlink(start, link)
        return [link]
    icon = os.path.join(g, 'data', 'nfshp2_512.png')
    desk = os.path.join(home, 'Desktop') if home else linux_desktop_dir()
    apps = os.path.join(home or os.path.expanduser('~'), '.local', 'share', 'applications')
    made = []
    for d, name in ((desk, GAME_NAME + '.desktop'), (apps, 'nfshp2-port.desktop')):
        p = os.path.join(d, name)
        write_desktop_file(p, start, g, icon)
        made.append(p)
    try:                                          # (GNOME's desktop: a launcher there starts only once it is trusted)
        subprocess.run(['gio', 'set', made[0], 'metadata::trusted', 'true'], capture_output=True, timeout=10)
    except (OSError, subprocess.SubprocessError):
        pass
    return made


class ToolsReady(Step):
    """Writes Tools/ready.txt (what the Downloads page checks) after the tools and libraries are ready."""
    name = 'Mark the build tools ready'

    def run(self, cfg, log, progress, cancelled):
        from . import deps
        deps.mark_ready(cfg.root, cfg.target)
        progress(1.0)

    def done(self, cfg):
        from . import deps
        return deps.ready(cfg.root, target=cfg.target)


def download_steps(cfg):
    """The Downloads page's steps, then the PS5 package's (LLVM 21.1.8 on the Mac and Windows) when it is asked for."""
    from . import ps5kit
    pc = pc_download_steps(cfg)
    extra = ps5kit.download_steps(cfg)
    return pc[:-1] + extra + pc[-1:] if pc and type(pc[-1]).__name__ == 'ToolsReady' else pc + extra


def pc_download_steps(cfg):
    """What the Downloads page runs: the downloads, the C library files, Rust, the compiler's configuration, the
    libraries built from source. (2026-12-23) Windows: its own (windows.py)."""
    if cfg.target == 'windows':
        from . import windows
        return windows.download_steps(cfg) + modern_download_steps(cfg) + [ToolsReady()]
    if cfg.target == 'macos':
        from . import macos
        return macos.download_steps(cfg) + modern_download_steps(cfg) + [ToolsReady()]
    return linux_download_steps(cfg) + modern_download_steps(cfg) + [ToolsReady()]


def linux_download_steps(cfg):
    return (download.steps(cfg) + [download.Download(it) for it in libs.HEADERS] +
            [sysroot.Sysroot(), tc.InstallRust(), tc.ClangConfig(), libs.DesktopHeaders(), libs.BuildMake(),
             libs.BuildZlib(), libs.BuildSdl2(), libs.BuildJemalloc(), VulkanLinkLibrary()])


# (2026-12-23) the targets whose Modern tools are set up (.NET, numpy / Pillow, gt3tool, xdelta built for that system):
# elsewhere the setup builds the base game and installs it, and says the added cars and tracks come in a later setup
MODERN_TARGETS = ('linux', 'macos', 'windows')   # (the Mac's car tools: zig builds, its .NET SDK and wheels, 2026-12-23; Windows: llvm-mingw, its .NET SDK and wheels, 2026-12-24)


def modern_steps(cfg):
    """(2026-12-23, the lead: the installer gives the build we set - our added cars, tracks, police skins, events, tunings)
    Modern mode's data from the player's discs and our shipped recipes, between the translation and the game's compile (the
    cars' tables go into the compile: game_tables_flag)."""
    if cfg.mode != 'modern' or cfg.target not in MODERN_TARGETS:
        return []
    from .modern import cars, cardata, layout, police, tracks
    return cars.build_steps(cfg) + [cardata.CarData(), police.PoliceSkins(), cars.police_edits(), cars.AutoSnow(), cars.Afterfire(), cars.Exhausts(), cars.TestMapBakes()] + tracks.steps(cfg) + [layout.ModernData()]


def modern_download_steps(cfg):
    if cfg.mode != 'modern' or cfg.target not in MODERN_TARGETS:
        return []
    from .modern import cars
    return cars.download_steps(cfg)


def game_tables_flag(cfg):
    """' -I<Output/tables>' when the cars' tables were made (roster/*.inc, the cars step): the game's #include "roster/..."
    finds them there (the source tree has none), and __has_include turns the added cars on."""
    t = out(cfg, 'tables')
    flags = ' -I"%s"' % t if os.path.isdir(os.path.join(t, 'roster')) else ''
    # the player's game is the release (native/release_build.hpp: the ALPHA-0.1 cuts, the development switches ignored);
    # PORT_SETUP_DEV_BUILD=1 builds the development flavour of the same source (our checks: they run on its switches)
    if os.environ.get('PORT_SETUP_DEV_BUILD') != '1':
        flags += ' -DNFS_RELEASE_BUILD=1'
    return flags


class UsePython(Step):
    """(2026-12-25, the lead: "ship a real Python") Linux and the Mac as Windows (windows.UsePython): every script from here
    on runs in python-build-standalone's CPython 3.12.10 (Tools/python_pbs, a download), not in this program - packaged, an
    imitation of Python that each script calling Python its own way broke (the .dmg / AppImage tests) - with the setup's own
    source (source/setup: -m portsetup...) on its path. Runs every time (a switch inside this program), first of the Build page."""
    name = "Use the setup's Python"

    def done(self, cfg):
        return False

    def run(self, cfg, log, progress, cancelled):
        exe = os.path.join(download.tools(cfg.root), 'python_pbs', 'bin', 'python3')
        if not os.path.isfile(exe):
            raise StepError('T201', "Python for the setup's scripts is missing. Download it again on the Downloads page.")
        core.use_python(exe, os.path.join(cfg.source, 'setup'), minor=12)
        log("the setup's scripts run in " + exe)
        progress(1.0)


def build_steps(cfg):
    """What the Build page runs, then the PS5 package's steps when it is asked for (ps5kit.py, every PC target). The PS5 package
    only (the Target page's PS5 choice, the lead 2026-12-24: "only building the PS5 pkg and not the Linux or windows or mac game,
    saves time"): this system's shared steps - its Python, the disc's files, the translator, the translation, the Modern data -
    without the PC game's build and install, then the game's files gathered for the package (PS5GameFiles) and the kit's steps."""
    from . import ps5kit
    first = []
    if cfg.mode == 'modern' and cfg.target in MODERN_TARGETS:
        from .modern import cars
        first = [cars.CheckCarDiscs()]          # (the lead 2026-12-24: Modern needs the car discs)
    if getattr(cfg, 'ps5_only', False):
        return first + ps5_shared_steps(cfg) + ps5kit.build_steps(cfg)
    return first + pc_build_steps(cfg) + ps5kit.build_steps(cfg)


PC_GAME_STEPS = ('BuildRuntime', 'BuildGame', 'Launcher', 'InstallGame')   # (what the PS5 package only leaves out)


def ps5_shared_steps(cfg):
    return [s for s in pc_build_steps(cfg) if type(s).__name__ not in PC_GAME_STEPS] + [PS5GameFiles()]


def pc_build_steps(cfg):
    """What the Build page runs. (2026-12-23) Windows: its own (windows.py: the .exe translators, the runtime and game in one
    build); the Mac's (macos.py)."""
    if cfg.target == 'windows':
        from . import windows
        return windows.build_steps(cfg)
    if cfg.target == 'macos':
        from . import macos
        return macos.build_steps(cfg)
    from . import prebuilt
    return [UsePython(), prebuilt.UnpackTools(), CheckTools(), ExtractGame(), BuildTools(), Translate()] + modern_steps(cfg) + [BuildRuntime(), BuildGame(), Launcher(), InstallGame()]


def steps(cfg):
    return download_steps(cfg) + build_steps(cfg)

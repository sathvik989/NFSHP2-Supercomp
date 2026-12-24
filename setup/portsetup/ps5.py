"""The PS5 target (2026-12-23, the lead: "do the PS5 one"; the toolchain "built from source"): the game as a PS5 package,
made by the Linux setup with the development's own PS5 build (the source tree's ps5/game: build.sh, link.sh,
stage_data.py), after the PS5 toolchain is fetched at its pins and built here, as the title template's
ps5/tools/bootstrap.sh does it on the development machine (~/ps5dev there; Tools/ps5 here):

    Tools/ps5/PS5_Vulkan          tools/setup-native-dependencies.sh   its payload SDK, at its pin
                                  make                                  the native tool and the clean-room libc.prx
                                  tools/build-radv.sh release           the RADV release archive (~3.5 min here)
    Tools/ps5/PS5_Mesa            (RADV's source: PS5_Vulkan builds it)
    Tools/ps5/PS5_PayloadSDK      (the payload SDK fork: PS5_Vulkan builds against it)
    Tools/ps5/nfs_probe           the title template (PS5_VulkanTemplate): git submodule external/glm, ps5/tools/setup-sdk.sh
    Tools/ps5/ps5-pkgkit          the package tool, with the source tree's ps5/game/pkgkit_big.patch
    Rust nightly-2026-12-14 (rust-src) in Tools' Rust

Every project is GPL-3 or MIT (PLAN.md "The three installers and the PS5 target"): fetched by the player's own git at a
pinned commit (git checks the content by its commit hash), built on his machine; we hand nothing out. Unlike the PC
targets, the toolchain's own scripts use the system's programs (HOST: git, clang 18+, meson, mako, glslang ...): the
setup checks them and names what is missing; it never installs anything.

Then build.sh fullpkg with NFS_PS5_DEV = Tools/ps5: compile, link, sign, stage the data inside, Output/ps5/NFSHP2.pkg.
Measured on the development machine (2026-12-14 logs): the toolchain ~9 minutes; the title as the PC game's build.
Not run end to end in a clean folder yet. Release changes needed before it can (the export): build.sh's build folder in
the source tree (read-only in the setup) -> Output; stage_data.py's workspace layout -> the setup's data layout.
Standard library only.
"""
import os
import re
import shutil
import subprocess

from . import core
from .core import Step

GH = 'https://github.com/'
# (folder under Tools/ps5, repository, the commit the development machine builds with - 2026-12-23)
SOURCES = [
    ('PS5_Vulkan', GH + 'mihawk-99/PS5_Vulkan.git', '7f492b4c6f67a4e8c8c67a4272cfeef22abea9cc', 'GPL-3.0'),
    ('PS5_Mesa', GH + 'mihawk-99/PS5_Mesa.git', '75238ae4db3249803df3deeba47340f6de27962e', 'MIT and others (Mesa)'),
    ('PS5_PayloadSDK', GH + 'mihawk-99/PS5_PayloadSDK.git', '88d6e41ec7ee7e76d871ff14cd78b5cc4c8e5989', 'GPL-3.0'),
    ('nfs_probe', GH + 'mihawk-99/PS5_VulkanTemplate.git', '91179df760df1e6c6f2d4d172bc435319d79ff3c', 'MIT'),
    ('ps5-pkgkit', GH + 'BlackBearRevived/ps5-pkgkit.git', '5a51abb66306962893ef8a05d97aab9172ff1cd4', 'GPL-3.0'),
]
RUST_NIGHTLY = 'nightly-2026-12-14'
TITLE_ID = 'PPSA20363'
# the system's programs the toolchain's own scripts run (the template's bootstrap.sh checks the same)
HOST = ('git', 'cmake', 'clang', 'python3', 'glslangValidator', 'rsync', 'curl', 'zstd', 'make', 'ninja', 'meson')
HOST_PYTHON = ('numpy', 'PIL', 'mako')
CLANG_MIN = 18

CODES = {
    'P601': ('A program the PS5 toolchain needs is missing',
             'Install the programs the log names with your system\'s packages, then start again.'),
    'P602': ('A PS5 toolchain project could not be fetched',
             'Check the internet connection and start again; a half-fetched project is fetched again.'),
    'P603': ('The PS5 toolchain could not be built', 'The last lines in the log show why. Please share the log file.'),
    'P604': ('The PS5 title could not be built', 'The last lines in the log show why. Please share the log file.'),
    'P605': ('The PS5 package could not be made', 'Check the free disk space (the package holds the game\'s data), then start again.'),
}


def fail(code, text=''):
    """-> the StepError for a PS5 code (registered in core.ERRORS when first used, as modern/errors.py does)"""
    for k, row in CODES.items():
        core.ERRORS.setdefault(k, row)
    return core.StepError(code, text)


# ---- paths

def dev(cfg, *parts):
    """NFS_PS5_DEV for the source tree's ps5/game scripts: the toolchain's folder."""
    return os.path.join(cfg.root, 'Tools', 'ps5', *parts)


def game_dir(cfg, *parts):
    return os.path.join(cfg.source, 'ps5', 'game', *parts)


def package(cfg):
    return os.path.join(cfg.output, 'ps5', 'NFSHP2.pkg')


def radv_archive(cfg):
    return dev(cfg, 'PS5_Vulkan', '.deps', 'native', 'radv-release', 'lib', 'libvulkan_radeon.ps5.a')


def payload_sdk(cfg):
    return dev(cfg, 'nfs_probe', '.deps', 'native', 'ps5-payload-sdk')


# ---- the host

def clang_major(text):
    """'clang version 21.1.8 ...' -> 21 (0: not clang)"""
    m = re.search(r'clang version (\d+)\.', text or '')
    return int(m.group(1)) if m else 0


def missing_host(which=shutil.which, python_has=None):
    """The programs and Python modules the toolchain needs that this system lacks (names, for the log)."""
    gone = [p for p in HOST if not which(p)]
    if python_has is None:
        def python_has(module):
            return subprocess.run(['python3', '-c', 'import ' + module], capture_output=True).returncode == 0
    gone += ['python3 module ' + m for m in HOST_PYTHON if which('python3') and not python_has(m)]
    return gone


def env(cfg, base=None):
    """The toolchain's and build.sh's environment: its folders, the PC build's generated code and Modern data, Rust in Tools."""
    from . import toolchain
    e = dict(os.environ if base is None else base)
    e['NFS_PS5_DEV'] = dev(cfg)
    e['PS5_VULKAN_DIR'], e['PS5_MESA_FORK'] = dev(cfg, 'PS5_Vulkan'), dev(cfg, 'PS5_Mesa')
    e['PS5_PAYLOAD_SDK_FORK'] = dev(cfg, 'PS5_PayloadSDK')
    e['NFS_PS5_GENERATED'] = os.path.join(cfg.output, 'generated', 'nfshp2release')
    e['NFS_PS5_EXPORTS'] = os.path.join(cfg.output, 'data', 'exports')
    e['NFS_PS5_LEVEL'] = 'stored'                     # (Kraken is hours: the release's own switch only)
    e['RUSTUP_HOME'], e['CARGO_HOME'] = toolchain.rust_home(cfg), toolchain.cargo_home(cfg)
    e['PATH'] = os.pathsep.join([os.path.join(toolchain.cargo_home(cfg), 'bin'), e.get('PATH', '')])
    e.pop('RUSTUP_TOOLCHAIN', None)
    return e


def _run(cfg, cmd, log, progress, cancelled, what, code, cwd=None):
    from . import toolchain
    try:
        toolchain.run(cmd, env(cfg), log, cancelled, what, cwd=cwd, progress=progress)
    except core.StepError as e:
        if e.code == 'S000':
            raise
        raise fail(code, str(e))


# ---- the steps

class CheckHost(Step):
    name = 'Check the programs the PS5 toolchain needs'

    def done(self, cfg):
        return False

    def run(self, cfg, log, progress, cancelled):
        gone = missing_host()
        if gone:
            raise fail('P601', 'Missing: ' + ', '.join(gone) + '.')
        r = subprocess.run(['clang', '--version'], capture_output=True, text=True)
        if clang_major(r.stdout) < CLANG_MIN:
            raise fail('P601', 'clang %d or newer is needed (found: %s).' % (CLANG_MIN, (r.stdout or '?').splitlines()[0]))
        log('PS5 toolchain: every program it needs is here.')
        progress(1.0)


def fetched(folder, commit):
    """True when folder is a git checkout at commit."""
    try:
        r = subprocess.run(['git', '-C', folder, 'rev-parse', 'HEAD'], capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired):
        return False
    return r.returncode == 0 and r.stdout.strip() == commit


class Fetch(Step):
    """One project at its pinned commit (only that commit, without its history)."""

    def __init__(self, folder, url, commit, license_):
        self.folder, self.url, self.commit, self.license = folder, url, commit, license_
        self.name = 'Fetch %s (%s)' % (folder, commit[:7])

    def done(self, cfg):
        return fetched(dev(cfg, self.folder), self.commit)

    def run(self, cfg, log, progress, cancelled):
        d = dev(cfg, self.folder)
        if os.path.isdir(d) and not fetched(d, self.commit):
            shutil.rmtree(d)                    # (a half-fetched or older checkout of ours: fetched again)
        os.makedirs(d, exist_ok=True)
        for cmd in (['git', 'init', '-q', d], ['git', '-C', d, 'remote', 'add', 'origin', self.url],
                    ['git', '-C', d, 'fetch', '-q', '--depth', '1', 'origin', self.commit],
                    ['git', '-C', d, 'checkout', '-q', 'FETCH_HEAD']):
            _run(cfg, cmd, log, None, cancelled, 'git', 'P602')
        if not fetched(d, self.commit):
            raise fail('P602', '%s is not at %s after the fetch.' % (self.folder, self.commit))
        progress(1.0)


class BuildToolchain(Step):
    """What the template's bootstrap.sh builds: PS5_Vulkan's payload SDK, native tool, libc.prx and the RADV release
    archive; the template's glm and SDK pin; the package tool with our patch."""
    name = 'Build the PS5 toolchain (RADV, the payload SDK, the package tool)'

    def done(self, cfg):
        return (os.path.isfile(radv_archive(cfg)) and os.path.isfile(os.path.join(payload_sdk(cfg), 'toolchain', 'prospero.cmake'))
                and os.path.isfile(dev(cfg, 'ps5-pkgkit', '.patched')))

    def run(self, cfg, log, progress, cancelled):
        v = dev(cfg, 'PS5_Vulkan')
        _run(cfg, ['bash', 'tools/setup-native-dependencies.sh'], log, None, cancelled, 'PS5_Vulkan: its payload SDK', 'P603', cwd=v)
        progress(0.1)
        _run(cfg, ['make'], log, None, cancelled, 'PS5_Vulkan: the native tool and libc.prx', 'P603', cwd=v)
        progress(0.2)
        _run(cfg, ['bash', 'tools/build-radv.sh', 'release'], log, None, cancelled, 'PS5_Vulkan: RADV', 'P603', cwd=v)
        progress(0.8)
        t = dev(cfg, 'nfs_probe')
        _run(cfg, ['git', 'submodule', 'update', '--init', '--depth', '1', 'external/glm'], log, None, cancelled, 'the template: glm',
             'P603', cwd=t)
        _run(cfg, ['bash', 'ps5/tools/setup-sdk.sh'], log, None, cancelled, 'the template: its SDK pin', 'P603', cwd=t)
        progress(0.9)
        k = dev(cfg, 'ps5-pkgkit')
        if not os.path.isfile(os.path.join(k, '.patched')):
            _run(cfg, ['git', 'apply', game_dir(cfg, 'pkgkit_big.patch')], log, None, cancelled, 'the package tool: our patch', 'P603',
                 cwd=k)
            with open(os.path.join(k, '.patched'), 'w') as f:
                f.write('pkgkit_big.patch\n')
        progress(1.0)


class InstallNightly(Step):
    """The Rust toolchain the console's crates build with (build-std: rust-src), in Tools' Rust."""
    name = 'Install Rust %s (PS5)' % RUST_NIGHTLY

    def done(self, cfg):
        from . import toolchain
        return os.path.isdir(os.path.join(toolchain.rust_home(cfg), 'toolchains', RUST_NIGHTLY + '-x86_64-unknown-linux-gnu'))

    def run(self, cfg, log, progress, cancelled):
        from . import toolchain
        rustup = os.path.join(toolchain.cargo_home(cfg), 'bin', 'rustup')
        _run(cfg, [rustup, 'toolchain', 'install', RUST_NIGHTLY, '--profile', 'minimal', '--component', 'rust-src'], log, None,
             cancelled, 'rustup', 'P603')
        progress(1.0)


class BuildTitle(Step):
    """The source tree's ps5/game/build.sh fullpkg: the title (compile, link, sign) with the game's data inside, then the
    package, copied to Output/ps5/NFSHP2.pkg."""
    name = 'Build the PS5 title and its package'

    def done(self, cfg):
        return False

    def run(self, cfg, log, progress, cancelled):
        _run(cfg, ['bash', game_dir(cfg, 'build.sh'), 'fullpkg'], log, progress, cancelled, 'The PS5 build', 'P604',
             cwd=cfg.source)
        made = dev(cfg, 'out', 'NFSHP2_full.pkg')
        if not os.path.isfile(made):
            raise fail('P605', 'build.sh made no package (%s).' % made)
        os.makedirs(os.path.dirname(package(cfg)), exist_ok=True)
        try:
            os.replace(made, package(cfg))
        except OSError as e:
            raise fail('P605', str(e))
        log('The PS5 package: ' + package(cfg))
        progress(1.0)


def download_steps(cfg):
    """The PS5 target's Downloads page: the host check, the projects at their pins, the toolchain, Rust nightly."""
    return [CheckHost()] + [Fetch(*s) for s in SOURCES] + [BuildToolchain(), InstallNightly()]


def build_steps(cfg):
    """After the PC build's translation (the generated code the title is compiled from) and Modern's data: the title."""
    return [BuildTitle()]

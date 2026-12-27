"""Downloads the build tools into <root>/Tools: fixed versions from their official pages, each checked by size and SHA-256.

A download goes to Tools/downloads/<file>.part and resumes from there; a finished file is kept, so a second run
downloads nothing. Files put into Tools/downloads by hand are used the same way (checked the same way). Each item is
unpacked into Tools/<key>/ (its archive's top folder dropped); Tools/<key>/.done holds the SHA-256 it was made from.

Pinning (for the project, not the user): `python3 -m portsetup.download --pin [key ...]` downloads the items into a
cache and prints their sizes and SHA-256s for the table below.
"""
import hashlib
import os
import shutil
import sys
import tarfile
import time
import urllib.error
import urllib.request
import zipfile
from dataclasses import dataclass

from . import core

CHUNK = 1 << 20
AGENT = 'port-setup/' + core.VERSION


@dataclass
class Item:
    key: str
    title: str
    version: str
    license: str
    purpose: str
    url: str
    size: int          # bytes
    sha256: str
    top: str = ''      # the archive's top folder, dropped when unpacking ('' = none)
    keep: tuple = ()   # only these (below top: a name, or a folder ending in /) are unpacked; () = all

    @property
    def mark(self):
        """What Tools/<key>/.done holds: the SHA-256, and the kept part's names when only part is unpacked."""
        return self.sha256 + ((' ' + hashlib.sha256('\n'.join(self.keep).encode()).hexdigest()[:16]) if self.keep else '')

    @property
    def file(self):
        return self.url.rsplit('/', 1)[1]


GH = 'https://github.com/'
LINUX = [
    Item('ninja', 'Ninja', '1.13.2', 'Apache-2.0', 'runs the build',
         GH + 'ninja-build/ninja/releases/download/v1.13.2/ninja-linux.zip',
         134040, '5749cbc4e668273514150a80e387a957f933c6ed3f5f11e03fb30955e2bbead6'),
    Item('cmake', 'CMake', '4.2.3', 'BSD-3-Clause', 'prepares the build',
         GH + 'Kitware/CMake/releases/download/v4.2.3/cmake-4.2.3-linux-x86_64.tar.gz',
         58186808, '5bb505d5e0cca0480a330f7f27ccf52c2b8b5214c5bba97df08899f5ef650c23',
         'cmake-4.2.3-linux-x86_64'),
    Item('vulkan_headers', 'Vulkan headers', '1.4.341', 'Apache-2.0', 'the graphics interface (header files)',
         GH + 'KhronosGroup/Vulkan-Headers/archive/refs/tags/v1.4.341.tar.gz',
         3058464, '8876aad926b2e72bdefddc34885472d5332e2d20aa3ed57313466f0bc982cf3f', 'Vulkan-Headers-1.4.341'),
    Item('wgpu_headers', 'webgpu.h', '29.0.1.1', 'MIT / Apache-2.0', 'the renderer\'s interface (header files)',
         GH + 'gfx-rs/wgpu-native/releases/download/v29.0.1.1/wgpu-linux-x86_64-release.zip',
         15962605, '95a4d90c071005a98d03eab348beaa6b07e16eb00d1dcdb9f8348f75eb97ec5a'),
    Item('sdl2', 'SDL2', '2.32.10', 'zlib', 'window and game pads (built from source)',
         GH + 'libsdl-org/SDL/releases/download/release-2.32.10/SDL2-2.32.10.tar.gz',
         7630262, '5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165', 'SDL2-2.32.10'),
    Item('zlib', 'zlib', '1.3.1', 'zlib', 'compression (built from source)',
         GH + 'madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz',
         1512791, '9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23', 'zlib-1.3.1'),
    Item('jemalloc', 'jemalloc', '5.3.0', 'BSD-2-Clause', 'memory allocator (built from source)',
         GH + 'jemalloc/jemalloc/releases/download/5.3.0/jemalloc-5.3.0.tar.bz2',
         736023, '2db82d1e7119df3e71b7640219b6dfe84789bc0537983c3b7ac4f7189aecfeaa', 'jemalloc-5.3.0'),
    Item('make', 'GNU make', '4.4.1', 'GPL-3.0-or-later (a build tool only, not part of the game)',
         'builds jemalloc (built from source with Tools\' compiler)',
         'https://ftp.gnu.org/gnu/make/make-4.4.1.tar.gz',
         2348200, 'dd16fb1d67bfab79a72f5e8390735c49e3e8e70b4945a15ab1f81ddb78658fb3', 'make-4.4.1'),
    Item('rustup', 'Rust installer (rustup)', '1.99.1', 'MIT / Apache-2.0', 'installs Rust 1.99.1 into Tools',
         'https://static.rust-lang.org/rustup/dist/x86_64-unknown-linux-gnu/rustup-init',
         21372136, 'dd881cd289f588cae10e098b675fe77e2dc66cba7246a2ef2381f33a0f363c13'),
    Item('llvm', 'LLVM / Clang', '21.1.8', 'Apache-2.0 with LLVM exception', 'the C++ compiler',
         GH + 'llvm/llvm-project/releases/download/llvmorg-21.1.8/LLVM-21.1.8-Linux-X64.tar.xz',
         2019005384, 'b3b7f2801d15d50736acea3c73982994d025b01c2f035b91ae3b49d1b575732b',
         'LLVM-21.1.8-Linux-X64'),
    # (2026-12-25, the lead: "ship a real Python") the scripts' Python on Linux: python-build-standalone's CPython 3.12.10 - the
    # version Windows (python.org's) and the Mac's pins use - not the packaged setup imitating Python (the .dmg / AppImage
    # tests: -c's folder, -W, sys.executable ...). SHA-256 from the release's SHA256SUMS; build.UsePython switches to it
    Item('python_pbs', 'Python', '3.12.10', 'PSF-2.0', "runs the setup's scripts",
         'https://github.com/astral-sh/python-build-standalone/releases/download/20250409/cpython-3.12.10%2B20250409-x86_64-unknown-linux-gnu-install_only.tar.gz',
         66393557, 'e9cf6f7da499a4400ba30ae1da8f7ef25ce97827bd8c1084717aa05438035186', 'python'),
]


# (2026-12-23) the Windows setup's tools: the Windows-hosted compiler (llvm-mingw: the helper's Windows build uses it), SDL2's
# own ready-built mingw package, the rest as Linux's. Sizes and SHA-256s from GitHub's / rust-lang's published digests.
WINDOWS = [
    # (2026-12-24, the lead: "real Python") the scripts' Python on Windows: python.org's embeddable package (MD5 python.org's,
    # checked; SHA-256 measured) - Setup.exe's packaged Python was missing modules, ignored PYTHONHASHSEED, showed errors as
    # message boxes and could not be started as `python` by the scripts (sys.executable); windows.UsePython switches to it
    Item('python_win', 'Python (Windows)', '3.12.10', 'PSF-2.0', "runs the setup's scripts",
         'https://www.python.org/ftp/python/3.12.10/python-3.12.10-embed-amd64.zip',
         11133606, '4acbed6dd1c744b0376e3b1cf57ce906f9dc9e95e68824584c8099a63025a3c3'),
    Item('ninja', 'Ninja', '1.13.2', 'Apache-2.0', 'runs the build',
         GH + 'ninja-build/ninja/releases/download/v1.13.2/ninja-win.zip',
         291570, '07fc8261b42b20e71d1720b39068c2e14ffcee6396b76fb7a795fb460b78dc65'),
    Item('cmake', 'CMake', '4.2.3', 'BSD-3-Clause', 'prepares the build',
         GH + 'Kitware/CMake/releases/download/v4.2.3/cmake-4.2.3-windows-x86_64.zip',
         50391842, 'eb4ebf5155dbb05436d675706b2a08189430df58904257ae5e91bcba4c86933c', 'cmake-4.2.3-windows-x86_64'),
    LINUX[2],  # the Vulkan headers (the same files)
    Item('wgpu_headers', 'webgpu.h', '29.0.1.1', 'MIT / Apache-2.0', 'the renderer\'s interface (header files)',
         GH + 'gfx-rs/wgpu-native/releases/download/v29.0.1.1/wgpu-windows-x86_64-gnu-release.zip',
         15532029, 'd471e3614733c1d4ddd61bfd19868356477d0d37bf531bf8c6cb64a7f579bd2a'),
    Item('sdl2', 'SDL2', '2.32.10', 'zlib', 'window and game pads (SDL\'s own mingw package)',
         GH + 'libsdl-org/SDL/releases/download/release-2.32.10/SDL2-devel-2.32.10-mingw.tar.gz',
         13892870, '83a5d74012311edc3c0d40ea6faecbe57ad692aa033fa5dc273cc937e3938ff2', 'SDL2-2.32.10'),
    LINUX[5],  # zlib (source; built with the compiler below)
    Item('rustup', 'Rust installer (rustup)', '1.99.1', 'MIT / Apache-2.0', 'installs Rust 1.99.1 into Tools',
         'https://static.rust-lang.org/rustup/dist/x86_64-pc-windows-gnu/rustup-init.exe',
         14888894, '3363f8d4543cb7fc4fccd01acfd3cab48d17d6c2243e4fd8e8cc82db71ad5def'),
    Item('llvm-mingw', 'LLVM / Clang (llvm-mingw)', '20261215', 'Apache-2.0 with LLVM exception; mingw-w64: ZPL / public domain',
         'the C++ compiler and the Windows libraries',
         GH + 'mstorsjo/llvm-mingw/releases/download/20261215/llvm-mingw-20261215-ucrt-x86_64.zip',
         190743735, '3a8a99a53ba23f48e8f9c41214e3170a97aeb1b0b7d9dd2eb4e2c514669a2797', 'llvm-mingw-20261215-ucrt-x86_64'),
]


# (2026-12-23, the lead: the Mac installer) the Mac: zig is the compiler, the linker and the Mac's headers / libc++ (no Xcode), as
# the development's Mac build (cmake/macos.cmake, mac-cc.sh: PS2_MAC_COMPILER=zig); MoltenVK for Vulkan; SDL2's own framework.
# Pinned 2026-12-23 from the publishers' own lists (ziglang.org's index.json, GitHub's release digests, static.rust-lang.org's
# .sha256), nothing downloaded. By the Mac's chip: Apple's (arm64, native, SIMDe for Intel's vector names) or Intel's.
def macos_items(arch):
    arm = arch == 'arm64'
    zig_arch, rust_arch = ('aarch64', 'aarch64-apple-darwin') if arm else ('x86_64', 'x86_64-apple-darwin')
    zig = {'aarch64': (54001240, '75f1bc7a1e9852f17ec9a0c1895f767c4ec56d46bc8a834920eece1d0359dd8d'),
           'x86_64': (59496824, '9af07b20319fbd0c92ee46ad23e81d6a782b1aaea2cfb8dcbff35f1d2c7ddbb7')}[zig_arch]
    rustup = {'aarch64-apple-darwin': (11461264, '217d1f3386b158fa54c14e234bf59b060abfb955d511e2603e94ace0467796f8'),
              'x86_64-apple-darwin': (13103936, 'f97e49b1b02ec47930267463c8f1167971e1cef8b664ef98eabb891cdd420d40')}[rust_arch]
    out = [
        Item('ninja', 'Ninja', '1.13.2', 'Apache-2.0', 'runs the build',
             GH + 'ninja-build/ninja/releases/download/v1.13.2/ninja-mac.zip',
             314051, 'c99048673aa765960a99cf10c6ddb9f1fad506099ff0a0e137ad8960a88f321b'),
        Item('cmake', 'CMake', '4.2.3', 'BSD-3-Clause', 'prepares the build',
             GH + 'Kitware/CMake/releases/download/v4.2.3/cmake-4.2.3-macos-universal.tar.gz',
             84254384, 'c2302d3e9c48daabee5ea7c4db4b2b93b989bcc89dae8b760880e00120641b5b', 'cmake-4.2.3-macos-universal'),
        LINUX[2],  # the Vulkan headers (the same files)
        Item('wgpu_headers', 'webgpu.h', '29.0.1.1', 'MIT / Apache-2.0', 'the renderer\'s interface (header files)',
             GH + 'gfx-rs/wgpu-native/releases/download/v29.0.1.1/wgpu-macos-aarch64-release.zip',
             13733288, 'a5797a37b1adf720bcd5dcffb291edbbd5b7b14be0a3874c28e6393a655a7a3e'),
        Item('sdl2', 'SDL2', '2.32.10', 'zlib', 'window and game pads (SDL\'s own framework, from its disk image)',
             GH + 'libsdl-org/SDL/releases/download/release-2.32.10/SDL2-2.32.10.dmg',
             2041846, '4a7ac31640d70214e848f994be8a12849c0f97918a7e6c2e27a40036166d1a7f'),
        Item('moltenvk', 'MoltenVK', '1.4.2', 'Apache-2.0', 'Vulkan on the Mac\'s Metal',
             GH + 'KhronosGroup/MoltenVK/releases/download/v1.4.2/MoltenVK-macos.tar',
             59563008, 'f95765a6229cb7b915990a2890ce12ebe36a730b021545d3d52ae69ce4c4024e'),
        LINUX[5],  # zlib (source; built with zig)
        Item('rustup', 'Rust installer (rustup)', '1.99.1', 'MIT / Apache-2.0', 'installs Rust 1.99.1 into Tools',
             'https://static.rust-lang.org/rustup/dist/%s/rustup-init' % rust_arch, *rustup),
        Item('zig', 'Zig', '0.17.1', 'MIT (its Mac headers: APSL / MIT; libc++: Apache-2.0 with LLVM exception)',
             'the compiler, the linker and the Mac\'s headers (no Xcode needed)',
             'https://ziglang.org/download/0.17.1/zig-%s-macos-0.17.1.tar.xz' % zig_arch, *zig, 'zig-%s-macos-0.17.1' % zig_arch),
    ]
    # (2026-12-25) the scripts' Python, as Linux's (build.UsePython): python-build-standalone's CPython 3.12.10 for this chip
    out.append(Item('python_pbs', 'Python', '3.12.10', 'PSF-2.0', "runs the setup's scripts",
                    'https://github.com/astral-sh/python-build-standalone/releases/download/20250409/cpython-3.12.10%%2B20250409-%s-install_only.tar.gz' % ('aarch64-apple-darwin' if arm else 'x86_64-apple-darwin'),
                    *((15662494, '2d6477ecd10191675b7e7979e4b9e811fef36833ef3a7f3aa445eec305ce59a2') if arm else
                      (15880018, 'd0d51fa22c0e99b58de1b1b4baeca467d6fd0a1424c7509ea280c0796306c481')), 'python'))
    if arm:  # (Intel's vector names on Apple's chips; its archive has no published digest: pinned 2026-12-23 from one measured
        #  download, its headers the same as the development's Mac build's)
        out.append(Item('simde', 'SIMDe', '0.8.4', 'MIT', 'Intel\'s vector instructions on Apple\'s chips (headers)',
                        GH + 'simd-everywhere/simde-no-tests/archive/a5b986ac9099437fce4a300c41d72b6fd63cec0d.tar.gz',
                        818498, 'd7a57893fc30045603709d5d0c8b25a152ec25c2d7adc365e76984680a9d95da',
                        'simde-no-tests-a5b986ac9099437fce4a300c41d72b6fd63cec0d'))
    return out


def mac_arch():
    """'arm64' on Apple's chips (also when this program runs under Rosetta: the hardware says so), else 'x86_64'."""
    import platform, subprocess
    try:
        r = subprocess.run(['sysctl', '-n', 'hw.optional.arm64'], capture_output=True, text=True, timeout=5)
        if r.stdout.strip() == '1':
            return 'arm64'
    except (OSError, subprocess.SubprocessError):
        pass
    return 'arm64' if platform.machine() == 'arm64' else 'x86_64'


def items(target='linux', arch=None):
    if target == 'macos':
        return macos_items(arch or mac_arch())
    return {'linux': LINUX, 'windows': WINDOWS}.get(target, [])


def pinned(it):
    return bool(it.sha256) and it.size > 0


def tools(root):
    return os.path.join(root, 'Tools')


def downloads(root):
    return os.path.join(tools(root), 'downloads')


def unpacked(root, it):
    """True when Tools/<key> was made from exactly this file."""
    try:
        with open(os.path.join(tools(root), it.key, '.done')) as f:
            return f.read().strip() == it.mark
    except OSError:
        return False


def sha256_of(path, cancelled=lambda: False):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while True:
            if cancelled():
                raise core.StepError('S000')
            b = f.read(CHUNK)
            if not b:
                return h.hexdigest()
            h.update(b)


# (2026-12-27, GitHub issue 3: "CERTIFICATE_VERIFY_FAILED ... certificate has expired" on a Windows 11 PC - the first downloads went
# through, GitHub's archive host did not) the system's certificate list is tried first; when its check fails, the setup's own list
# (cacert.pem beside this file: Mozilla's roots as curl ships them, https://curl.se/ca/cacert.pem, 2026-12-27); when that fails too
# (antivirus that re-signs web traffic with a certificate of its own, an old or broken store), a download with a SHA-256 of its own
# is fetched without the certificate check - its bytes are checked against that SHA-256 all the same, so a changed file is refused.
_TLS = {'mode': 'system'}  # 'system' -> 'bundle' -> 'unchecked' (pinned downloads only); kept for the rest of the run


def _bundle_context():
    import ssl
    here = os.path.dirname(os.path.abspath(__file__))
    for p in (os.path.join(here, 'cacert.pem'), os.path.join(getattr(sys, '_MEIPASS', here), 'portsetup', 'cacert.pem')):
        if os.path.isfile(p):
            return ssl.create_default_context(cafile=p)
    return None


def _cert_failure(e):
    import ssl
    r = getattr(e, 'reason', e)
    return isinstance(r, ssl.SSLCertVerificationError) or 'CERTIFICATE_VERIFY_FAILED' in str(e)


def open_url(req, timeout, log=None, pinned=False):
    """urlopen with the fallbacks above. pinned: the caller checks the bytes against a SHA-256 (only then 'unchecked')."""
    import ssl
    while True:
        mode = _TLS['mode']
        if mode == 'system':
            ctx = None
        elif mode == 'bundle':
            ctx = _bundle_context()
        else:
            ctx = ssl.create_default_context()
            ctx.check_hostname = False
            ctx.verify_mode = ssl.CERT_NONE
        try:
            return urllib.request.urlopen(req, timeout=timeout, context=ctx)
        except (urllib.error.URLError, OSError) as e:
            if not _cert_failure(e):
                raise
            if mode == 'system' and _bundle_context() is not None:
                _TLS['mode'] = 'bundle'
                if log:
                    log('The system\'s certificate check failed (%s); using the setup\'s own certificate list' % getattr(e, 'reason', e))
                continue
            if mode in ('system', 'bundle') and pinned:
                _TLS['mode'] = 'unchecked'
                if log:
                    log('The certificate check failed again (%s): this download goes without it; its SHA-256 is still checked'
                        % getattr(e, 'reason', e))
                continue
            raise


def fetch(it, folder, log, progress, cancelled, check=True):
    """Downloads it.url into folder (resuming a .part); checks size and SHA-256 when check. Returns the file's path."""
    os.makedirs(folder, exist_ok=True)
    path = os.path.join(folder, it.file)
    if os.path.exists(path):
        if not check or (os.path.getsize(path) == it.size and sha256_of(path, cancelled) == it.sha256):
            log('%s: already downloaded' % it.file)
            progress(1.0)
            return path
        log('%s: the file there does not match; downloading it again' % it.file)
        os.remove(path)
    part = path + '.part'
    have = os.path.getsize(part) if os.path.exists(part) else 0
    for attempt in range(4):
        req = urllib.request.Request(it.url, headers={'User-Agent': AGENT})
        if have:
            req.add_header('Range', 'bytes=%d-' % have)
        try:
            with open_url(req, 60, log, pinned=check and bool(it.sha256)) as r:
                if have and r.status != 206:      # the server ignored the range: start again
                    have = 0
                total = have + int(r.headers.get('Content-Length') or 0) or it.size or 0
                log('%s: downloading%s' % (it.file, ' (resuming at %d MB)' % (have >> 20) if have else ''))
                with open(part, 'ab' if have else 'wb') as f:
                    while True:
                        if cancelled():
                            raise core.StepError('S000', 'Stopped. The download resumes next time.')
                        b = r.read(CHUNK)
                        if not b:
                            break
                        f.write(b)
                        have += len(b)
                        if total:
                            progress(min(have / total, 1.0) * 0.95)
            break
        except (urllib.error.URLError, OSError) as e:
            if isinstance(e, core.StepError):
                raise
            if attempt == 3:
                raise core.StepError('N301', 'Could not download %s:\n%s\nCheck the internet connection and start again; '
                                     'it resumes where it stopped. Or download it by hand into %s' % (it.url, e, folder))
            log('%s: %s; trying again' % (it.file, e))
            time.sleep(2 + 3 * attempt)
            have = os.path.getsize(part) if os.path.exists(part) else 0
    if check:
        size, digest = os.path.getsize(part), sha256_of(part, cancelled)
        if size != it.size or digest != it.sha256:
            os.remove(part)
            raise core.StepError('N302', '%s did not download correctly (size %d, expected %d). It was deleted; start again.'
                                 % (it.file, size, it.size))
    os.replace(part, path)
    progress(1.0)
    return path


def _safe_target(base, name):
    p = os.path.realpath(os.path.join(base, name))
    if p != base and not p.startswith(base + os.sep):
        raise core.StepError('N303', 'A file in the download points outside its folder: ' + name)
    return p


def unpack(it, path, dest, report=None):
    """Unpacks the archive at path into dest (made fresh), dropping it.top; a single file is copied and made runnable. report(f): the
    share done, 0 - 1 (2026-12-27, GitHub issue 2: LLVM's 11 GB unpack took long enough on a Steam Deck to look stuck)"""
    report = report or (lambda f: None)
    if os.path.isdir(dest):
        shutil.rmtree(dest)
    os.makedirs(dest)
    base = os.path.realpath(dest)
    strip = (it.top + '/') if it.top else ''

    def target(name):
        name = name.replace('\\', '/')
        if strip:
            if not name.startswith(strip):
                return None
            name = name[len(strip):]
        if it.keep and not any(name == k or (k.endswith('/') and name.startswith(k)) for k in it.keep):
            return None
        return _safe_target(base, name) if name.strip('/') else None

    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as z:
            infos = z.infolist()
            for i, info in enumerate(infos):
                report(i / max(1, len(infos)))
                t = target(info.filename)
                if t is None:
                    continue
                if info.is_dir():
                    os.makedirs(t, exist_ok=True)
                    continue
                os.makedirs(os.path.dirname(t), exist_ok=True)
                with z.open(info) as src, open(t, 'wb') as out:
                    shutil.copyfileobj(src, out)
                mode = (info.external_attr >> 16) & 0o777
                if mode:
                    os.chmod(t, mode)
    elif tarfile.is_tarfile(path):
        size = max(1, os.path.getsize(path))
        with open(path, 'rb') as raw, tarfile.open(fileobj=raw) as tf:
            for m in tf:
                report(raw.tell() / size)   # (the packed bytes read so far)
                t = target(m.name)
                if t is None:
                    continue
                if m.isdir():
                    os.makedirs(t, exist_ok=True)
                elif m.issym() or m.islnk():
                    link = m.linkname if m.issym() else None
                    os.makedirs(os.path.dirname(t), exist_ok=True)
                    if link is not None:
                        _safe_target(base, os.path.join(os.path.dirname(os.path.relpath(t, base)), link))
                        if os.path.lexists(t):
                            os.remove(t)
                        os.symlink(link, t)
                    else:
                        src = target(m.linkname)
                        if src and os.path.exists(src):
                            shutil.copy2(src, t)
                elif m.isfile():
                    os.makedirs(os.path.dirname(t), exist_ok=True)
                    with tf.extractfile(m) as src, open(t, 'wb') as out:
                        shutil.copyfileobj(src, out)
                    os.chmod(t, m.mode & 0o777 or 0o644)
    else:                                   # a single program (rustup-init)
        t = os.path.join(dest, it.file)
        shutil.copy2(path, t)
        os.chmod(t, 0o755)


class Download(core.Step):
    """Downloads and unpacks one item into Tools."""

    def __init__(self, it):
        self.it = it
        self.name = 'Download %s %s' % (it.title, it.version)

    def done(self, cfg):
        return pinned(self.it) and unpacked(cfg.root, self.it)

    def run(self, cfg, log, progress, cancelled):
        it = self.it
        if not pinned(it):
            raise core.StepError('N304', '%s has no checked size and SHA-256 in this version of the setup.' % it.title)
        path = fetch(it, downloads(cfg.root), log, lambda f: progress(f * 0.8), cancelled)
        log('%s: unpacking' % it.file)
        dest = os.path.join(tools(cfg.root), it.key)
        shown = [0]

        def report(f):
            progress(0.8 + f * 0.2)
            if f * 10 >= shown[0] + 1 and os.path.getsize(path) > 200 * 2 ** 20:   # a big one (LLVM): a line every 10 %
                shown[0] = int(f * 10)
                log('%s: unpacking, %d %%' % (it.file, shown[0] * 10))
            if cancelled():
                raise core.StepError('S000')
        unpack(it, path, dest, report)
        with open(os.path.join(dest, '.done'), 'w') as f:
            f.write(it.mark + '\n')
        progress(1.0)


def steps(cfg):
    return [Download(it) for it in items(cfg.target)]


def pin(keys, cache):
    """Downloads the items (unchecked) and prints their size and SHA-256."""
    for it in LINUX:
        if keys and it.key not in keys:
            continue
        p = fetch(it, cache, lambda s: print('  ' + s), lambda f: None, lambda: False, check=False)
        print('%-16s size=%d sha256=%s' % (it.key, os.path.getsize(p), sha256_of(p)))


if __name__ == '__main__':
    args = sys.argv[1:]
    if args and args[0] == '--pin':
        cache = os.environ.get('PORT_SETUP_PIN_CACHE', os.path.join(os.getcwd(), 'pin-cache'))
        pin(args[1:], cache)
    else:
        print(__doc__)

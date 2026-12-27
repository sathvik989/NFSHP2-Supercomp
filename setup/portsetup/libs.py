"""Builds zlib, SDL2 and jemalloc from their downloaded sources into <root>/Tools/prefix (include/, lib/,
lib/cmake/SDL2/), so the game's CMake finds them with CMAKE_PREFIX_PATH=<root>/Tools/prefix. Nothing is installed
on the system and no development packages are needed. Every compile uses only Tools: Tools' clang with its
configuration files (toolchain.ClangConfig), CMake / Ninja from Tools, and GNU make built from source into Tools/make
(BuildMake) for jemalloc. Folder paths may hold spaces: CMake quotes them, and the configure builds run with relative
paths and programs found on Tools' PATH.

SDL2 needs the desktop's header files (X11, Wayland, xkbcommon, libdecor, PulseAudio, ALSA, libudev) to build its
backends; it loads the libraries themselves at run time (SDL_*_SHARED), so headers are enough. They come from their
official tarballs (HEADERS below, unpacked by the downloader into Tools/desktop/<name>) and are gathered into
Tools/desktop/include. What a desktop's -dev packages would add besides headers is made here:

- wayland-scanner (a program that turns Wayland's protocol files into C): built from the wayland tarball with expat;
- pkg-config's answers: Tools/desktop/cmake/FindPkgConfig.cmake answers SDL's pkg_check_modules() for those headers;
- the library names SDL loads (libX11.so.6, ...): SDL reads them from the files it finds, so Tools/desktop/lib holds
  one placeholder per library under its run-time name and its link name (libX11.so.6, libX11.so: a linker script
  with only a comment, which links to nothing).
"""
import os
import re
import shutil

from . import build, core, download, toolchain as tc
from .download import Item

STAMP = '3'           # raise when the way a library is built changes: the libraries are built again

XO = 'https://www.x.org/releases/individual/'
FD = 'https://gitlab.freedesktop.org/'
GH = 'https://github.com/'


def _x(name, version, size, sha, kind='lib'):
    return Item('desktop/' + name, name + ' headers', version, 'MIT', 'X11 header files for SDL2',
                XO + '%s/%s-%s.tar.xz' % (kind, name, version), size, sha, '%s-%s' % (name, version))


HEADERS = [
    _x('xorgproto', '2026.1', 771720, 'f9bfe4a9ed8c8ab9d2a3b0d49797f046052dadd06b7a8b45dbffaffb137e8290', 'proto'),
    _x('libX11', '1.8.14', 1897544, 'bbc78c46217174655c2b32b138ad119f3ac15f50808b4d0b3a2677a4b1afc950'),
    _x('libXext', '1.3.7', 347068, '6c643c7035cdacf67afd68f25d01b90ef889d546c9fcd7c0adf7c2cf91e3a32d'),
    _x('libXcursor', '1.2.3', 292764, 'fde9402dd4cfe79da71e2d96bb980afc5e6ff4f8a7d74c159e1966afb2b2c2c0'),
    _x('libXi', '1.8.4', 422212, 'ddd6057b89a91903bc2f884d55c8467440906945e482c36547260dff28661afc'),
    _x('libXfixes', '6.0.2', 270896, '39f115d72d9c5f8111e4684164d3d68cc1fd21f9b27ff2401b08fddfc0f409ba'),
    _x('libXrandr', '1.5.5', 288912, '72b922c2e765434e9e9f0960148070bd4504b288263e2868a4ccce1b7cf2767a'),
    _x('libXrender', '0.9.13', 316404, '3fe88c609df6782e1e7af2e4de36b2563d70cd70ff7dcb1cda561ad64912bb64'),
    _x('libXScrnSaver', '1.2.5', 271488, '5057365f847253e0e275871441e10ff7846c8322a5d88e1e187d326de1cd8d00'),
    Item('desktop/wayland', 'Wayland', '1.26.0', 'MIT', 'Wayland header files and wayland-scanner for SDL2',
         FD + 'wayland/wayland/-/releases/1.26.0/downloads/wayland-1.26.0.tar.xz',
         612384, '64176eaa46e4969903e286f8e5ef8331affc17fdf03ac9b58381d2b23162b7a3', 'wayland-1.26.0'),
    Item('desktop/xkbcommon', 'xkbcommon headers', '1.13.3', 'MIT', 'keyboard header files for SDL2 (Wayland)',
         GH + 'xkbcommon/libxkbcommon/archive/refs/tags/xkbcommon-1.13.3.tar.gz',
         1257016, 'b50339154ec5351fe985cfa874cd3367e1e656b2688a1f23f3ed856fbb94d6f2', 'libxkbcommon-xkbcommon-1.13.3'),
    Item('desktop/libdecor', 'libdecor headers', '0.2.5', 'MIT', 'window frames on Wayland (header file for SDL2)',
         FD + 'libdecor/libdecor/-/releases/0.2.5/downloads/libdecor-0.2.5.tar.xz',
         45380, '7fd50f780a4fee90a03f7b2c09055033e488654cbaff4a0c4bbae616bac9cd1c', 'libdecor-0.2.5'),
    Item('desktop/expat', 'expat', '2.11.0', 'MIT', 'XML reader for wayland-scanner (built for the build only)',
         GH + 'libexpat/libexpat/releases/download/R_2_11_0/expat-2.11.0.tar.xz',
         559812, '61e7614b602201c28a189dafee78f5bceaee192bbde46a930752ff09cf5542fa', 'expat-2.11.0'),
    Item('desktop/pulseaudio', 'PulseAudio headers', '17.0', 'LGPL-2.1 (header files only)', 'sound header files for SDL2',
         'https://www.freedesktop.org/software/pulseaudio/releases/pulseaudio-17.0.tar.xz',
         1566556, '053794d6671a3e397d849e478a80b82a63cb9d8ca296bd35b73317bb5ceb87b5', 'pulseaudio-17.0'),
    Item('desktop/alsa', 'ALSA headers', '1.2.16.1', 'LGPL-2.1 (header files only)', 'sound header files for SDL2',
         'https://www.alsa-project.org/files/pub/lib/alsa-lib-1.2.16.1.tar.bz2',
         1130309, 'f740db7f488255944ffd4428416ee3390a96742856916433df468c281436480e', 'alsa-lib-1.2.16.1'),
    Item('desktop/udev', 'libudev.h', '263', 'LGPL-2.1 (header file only)', 'game pad detection (header file for SDL2)',
         'https://raw.githubusercontent.com/systemd/systemd/v263/src/libudev/libudev.h',
         9790, '49dd83f491fffc3553f9d9fd9127d324f56682858a19e7c1b9604f5fe0d225ea'),
]

# Where each download's header files go in Tools/desktop/include: (download name, path in it, path in include).
# A folder brings every .h file under it.
COPY = [(n, 'include', '') for n in ('xorgproto', 'libX11', 'libXext', 'libXcursor', 'libXi', 'libXfixes',
                                      'libXrandr', 'libXrender', 'libXScrnSaver')] + [
    ('wayland', 'src/wayland-client.h', ''), ('wayland', 'src/wayland-client-core.h', ''),
    ('wayland', 'src/wayland-util.h', ''), ('wayland', 'egl/wayland-egl.h', ''),
    ('wayland', 'egl/wayland-egl-core.h', ''), ('wayland', 'cursor/wayland-cursor.h', ''),
    ('xkbcommon', 'include', ''), ('libdecor', 'src/libdecor.h', ''),
    ('pulseaudio', 'src/pulse', 'pulse'), ('alsa', 'include', 'alsa'), ('udev', 'libudev.h', ''),
]

# The libraries SDL loads at run time: SDL's CMake variable and the library's run-time name.
SONAMES = [('X11_LIB', 'libX11.so.6'), ('XEXT_LIB', 'libXext.so.6'), ('XCURSOR_LIB', 'libXcursor.so.1'),
           ('XI_LIB', 'libXi.so.6'), ('XFIXES_LIB', 'libXfixes.so.3'), ('XRANDR_LIB', 'libXrandr.so.2'),
           ('XRENDER_LIB', 'libXrender.so.1'), ('XSS_LIB', 'libXss.so.1'),
           ('WAYLAND_CLIENT_LIB', 'libwayland-client.so.0'), ('WAYLAND_EGL_LIB', 'libwayland-egl.so.1'),
           ('WAYLAND_CURSOR_LIB', 'libwayland-cursor.so.0'), ('XKBCOMMON_LIB', 'libxkbcommon.so.0'),
           ('DECOR_0_LIB', 'libdecor-0.so.0'), ('PULSE_LIB', 'libpulse.so.0'), ('ASOUND_LIB', 'libasound.so.2'),
           ('ALSA_LIBRARY', 'libasound.so.2'), ('UDEV_LIB', 'libudev.so.1')]

# pkg-config modules SDL asks for that the headers above answer
PKG_MODULES = ['wayland-client', 'wayland-egl', 'wayland-cursor', 'egl', 'xkbcommon', 'libdecor-0', 'libpulse']

FIND_PKG_CONFIG = '''# Written by the setup: pkg-config's answers for the header files in %(inc)s (no pkg-config program needed).
set(PKG_CONFIG_FOUND TRUE)
set(PKG_CONFIG_VERSION_STRING "0.29.2")
macro(pkg_check_modules _prefix)
  set(${_prefix}_FOUND TRUE)
  foreach(_m ${ARGN})
    string(REGEX REPLACE "[<>=].*" "" _m "${_m}")
    string(STRIP "${_m}" _m)
    if(NOT _m MATCHES "^(REQUIRED|QUIET|IMPORTED_TARGET|GLOBAL|NO_CMAKE_PATH|NO_CMAKE_ENVIRONMENT_PATH)$"
       AND NOT _m IN_LIST _setup_pkg_modules)
      set(${_prefix}_FOUND FALSE)
    endif()
  endforeach()
  if(${_prefix}_FOUND)
    set(${_prefix}_INCLUDE_DIRS "%(inc)s")
    set(${_prefix}_CFLAGS "")
    set(${_prefix}_LIBRARY_DIRS "%(lib)s")
    set(${_prefix}_LIBRARIES "")
    set(${_prefix}_LINK_LIBRARIES "")
    set(${_prefix}_LDFLAGS "")
  endif()
endmacro()
macro(pkg_search_module _prefix)
  set(${_prefix}_FOUND FALSE)
endmacro()
set(_setup_pkg_modules %(modules)s)
'''

PLACEHOLDER = '/* placeholder written by the setup: SDL loads this library at run time */\n'


def tools(root):
    return download.tools(root)


def prefix(root):
    return os.path.join(tools(root), 'prefix')


def desktop(root, *parts):
    return os.path.join(tools(root), 'desktop', *parts)


def source(root, key):
    return os.path.join(tools(root), key)


def cmake(root):
    return os.path.join(tools(root), 'cmake', 'bin', 'cmake')


def ninja(root):
    return os.path.join(tools(root), 'ninja', 'ninja')


def run(cfg, cmd, log, cancelled, what, cwd=None, progress=None):
    """Runs a build command with Tools' environment (toolchain.env)."""
    tc.run(cmd, tc.env(cfg), log, cancelled, what, cwd, progress)


def need_compiler(cfg):
    """Raises T201 when Tools' clang or its configuration files are not ready."""
    if not os.access(tc.clang(cfg), os.X_OK) or not tc.configured(cfg):
        raise core.StepError('T201', 'The compiler in Tools is not set up: download the tools and run the setup again.')


def stamp_file(root, name):
    return os.path.join(prefix(root), 'stamps', name)


def stamp_text(*items):
    return STAMP + ' ' + ' '.join(it.sha256 for it in items)


def stamped(root, name, text, outputs=()):
    """True when the stamp holds text and every output exists."""
    try:
        with open(stamp_file(root, name)) as f:
            if f.read().strip() != text:
                return False
    except OSError:
        return False
    return all(os.path.exists(os.path.join(prefix(root), o)) for o in outputs)


def write_stamp(root, name, text):
    os.makedirs(os.path.dirname(stamp_file(root, name)), exist_ok=True)
    with open(stamp_file(root, name), 'w') as f:
        f.write(text + '\n')


def item(key):
    for it in download.items('linux') + HEADERS:
        if it.key == key:
            return it
    raise KeyError(key)


def need_sources(root, *keys):
    """Raises T201 when a source folder the downloader makes is missing."""
    missing = [k for k in keys if not os.path.isdir(source(root, k))]
    if missing:
        raise core.StepError('T201', 'These downloads are missing: %s. Download them again on the Downloads page.'
                             % ', '.join(missing))
    for p in (cmake(root), ninja(root)):
        if not os.access(p, os.X_OK):
            raise core.StepError('T201', '%s is missing. Download it again on the Downloads page.' % os.path.basename(p))


def copy_headers(src, dst):
    """Copies src (a .h file, or every .h file under a folder) into the folder dst."""
    if os.path.isfile(src):
        os.makedirs(dst, exist_ok=True)
        shutil.copy2(src, os.path.join(dst, os.path.basename(src)))
        return
    if not os.path.isdir(src):
        raise core.StepError('T204', 'The download has no %s.' % src)
    for folder, _, files in os.walk(src):
        for name in files:
            if name.endswith('.h'):
                out = os.path.join(dst, os.path.relpath(folder, src))
                os.makedirs(out, exist_ok=True)
                shutil.copy2(os.path.join(folder, name), os.path.join(out, name))


def fill(template, values):
    """@NAME@ in template replaced from values."""
    return re.sub(r'@(\w+)@', lambda m: str(values[m.group(1)]), template)


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w') as f:
        f.write(text)


def read(path):
    with open(path) as f:
        return f.read()


def embed(path, ident):
    """A file as a C array (what wayland's embed.py makes)."""
    with open(path, 'rb') as f:
        data = f.read()
    return 'static const char %s[] = {\n\t%s\n};\n' % (ident, ''.join('0x%02x, ' % b for b in data))


def generated_headers(root, inc):
    """The header files the libraries' own builds would generate, and xcb/xcb.h with the three types SDL's Vulkan
    header needs from it (libxcb's own xcb.h needs a header generated by Python from xcb-proto)."""
    write(os.path.join(inc, 'xcb', 'xcb.h'),
          '#ifndef __XCB_H__\n#define __XCB_H__\n#include <stdint.h>\n'
          'typedef struct xcb_connection_t xcb_connection_t;\ntypedef uint32_t xcb_window_t;\n'
          'typedef uint32_t xcb_visualid_t;\n#endif\n')
    write(os.path.join(inc, 'X11', 'XlibConf.h'),
          '#ifndef _XLIBCONF_H_\n#define _XLIBCONF_H_\n#define XTHREADS 1\n#define XUSE_MTSAFE_API 1\n#endif\n')
    major, minor, micro = item('desktop/wayland').version.split('.')
    write(os.path.join(inc, 'wayland-version.h'),
          fill(read(source(root, 'desktop/wayland/src/wayland-version.h.in')),
               {'WAYLAND_VERSION': '%s.%s.%s' % (major, minor, micro), 'WAYLAND_VERSION_MAJOR': major,
                'WAYLAND_VERSION_MINOR': minor, 'WAYLAND_VERSION_MICRO': micro}))
    meson = read(source(root, 'desktop/pulseaudio/meson.build'))
    pa = {'PA_MAJOR': item('desktop/pulseaudio').version.split('.')[0], 'PA_MINOR': '0'}
    for name in ('pa_api_version', 'pa_protocol_version'):
        m = re.search(r'^%s\s*=\s*(\d+)' % name, meson, re.M)
        if not m:
            raise core.StepError('T204', 'The PulseAudio download has no %s.' % name)
        pa[name.upper()] = m.group(1)
    write(os.path.join(inc, 'pulse', 'version.h'), fill(read(source(root, 'desktop/pulseaudio/src/pulse/version.h.in')), pa))


class DesktopHeaders(core.Step):
    """Gathers the desktop's header files into Tools/desktop, builds wayland-scanner, writes the pkg-config answers
    and the placeholders for the libraries SDL loads at run time."""
    name = 'Prepare the desktop header files'

    def done(self, cfg):
        return (stamped(cfg.root, 'desktop', stamp_text(*HEADERS))
                and os.access(desktop(cfg.root, 'bin', 'wayland-scanner'), os.X_OK))

    def run(self, cfg, log, progress, cancelled):
        root = cfg.root
        need_sources(root, *[it.key for it in HEADERS])
        need_compiler(cfg)
        inc, lib, gen = desktop(root, 'include'), desktop(root, 'lib'), desktop(root, 'gen')
        for d in (inc, lib, gen):
            if os.path.isdir(d):
                shutil.rmtree(d)
        for name, path, to in COPY:
            copy_headers(source(root, 'desktop/' + name + '/' + path), os.path.join(inc, to))
        generated_headers(root, inc)
        progress(0.1)

        # wayland-scanner: expat (static), then the scanner itself
        exp = desktop(root, 'expat')
        bdir = desktop(root, 'build', 'expat')
        run(cfg, [cmake(root), '-S', source(root, 'desktop/expat'), '-B', bdir, '-G', 'Ninja'] + tc.cmake_args(cfg) +
            ['-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_INSTALL_PREFIX=' + exp, '-DCMAKE_INSTALL_LIBDIR=lib',
             '-DEXPAT_SHARED_LIBS=OFF', '-DEXPAT_BUILD_TOOLS=OFF', '-DEXPAT_BUILD_EXAMPLES=OFF',
             '-DEXPAT_BUILD_TESTS=OFF', '-DEXPAT_BUILD_DOCS=OFF', '-DEXPAT_BUILD_PKGCONFIG=OFF',
             # (2026-12-27, LINUX_OLD_GLIBC_PLAN.md) wayland-scanner runs on the player's PC: arc4random_buf is glibc 2.36 (the
             # sysroot's), Ubuntu 22.04 has 2.35 ("GLIBC_2.36 not found"); expat takes getrandom (2.25) instead
             '-DHAVE_ARC4RANDOM_BUF=0', '-DHAVE_ARC4RANDOM=0'],
            log, cancelled, 'CMake (expat)')
        run(cfg, [cmake(root), '--build', bdir, '--target', 'install', '-j', str(build.jobs(cfg))],
            log, cancelled, 'expat', progress=lambda f: progress(0.1 + 0.4 * f))
        wl = source(root, 'desktop/wayland')
        write(os.path.join(gen, 'config.h'), '#define HAVE_STRNDUP 1\n')
        write(os.path.join(gen, 'wayland.dtd.h'), embed(os.path.join(wl, 'protocol', 'wayland.dtd'), 'wayland_dtd'))
        scanner = desktop(root, 'bin', 'wayland-scanner')
        os.makedirs(os.path.dirname(scanner), exist_ok=True)
        run(cfg, [tc.clang(cfg), '-O2', '-w', '-include', os.path.join(gen, 'config.h'), '-I', gen, '-I', inc,
                   '-I', os.path.join(wl, 'src'), '-I', os.path.join(exp, 'include'),
                   os.path.join(wl, 'src', 'scanner.c'), os.path.join(wl, 'src', 'wayland-util.c'),
                   os.path.join(exp, 'lib', 'libexpat.a'), '-o', scanner],
            log, cancelled, 'wayland-scanner')
        run(cfg, [scanner, 'client-header', os.path.join(wl, 'protocol', 'wayland.xml'),
                  os.path.join(inc, 'wayland-client-protocol.h')], log, cancelled, 'wayland-scanner')
        progress(0.9)

        os.makedirs(lib, exist_ok=True)
        for _, soname in SONAMES:              # the run-time name, and the name -lX11 asks for in SDL's checks
            for name in (soname, soname.split('.so')[0] + '.so'):
                write(os.path.join(lib, name), PLACEHOLDER)
        write(desktop(root, 'cmake', 'FindPkgConfig.cmake'),
              FIND_PKG_CONFIG % {'inc': inc, 'lib': lib, 'modules': ' '.join(PKG_MODULES)})
        write_stamp(root, 'desktop', stamp_text(*HEADERS))
        progress(1.0)


def build_dir(root, name):
    return os.path.join(tools(root), 'build', name)


def cmake_build(cfg, name, src, args, log, progress, cancelled, environ=None):
    """Configures src with CMake (Ninja, Release, installing into Tools/prefix), builds and installs it."""
    root = cfg.root
    e = environ or tc.env(cfg)
    need_compiler(cfg)
    bdir = build_dir(root, name)
    if os.path.isdir(bdir):
        shutil.rmtree(bdir)
    tc.run([cmake(root), '-S', src, '-B', bdir, '-G', 'Ninja'] + tc.cmake_args(cfg) +
           ['-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_INSTALL_PREFIX=' + prefix(root), '-DCMAKE_INSTALL_LIBDIR=lib',
            '-DCMAKE_POSITION_INDEPENDENT_CODE=ON'] + list(args), e, log, cancelled, 'CMake (%s)' % name)
    progress(0.2)
    tc.run([cmake(root), '--build', bdir, '--target', 'install', '-j', str(build.jobs(cfg))],
           e, log, cancelled, name, progress=lambda f: progress(0.2 + 0.8 * f))


class BuildZlib(core.Step):
    """zlib as a static library: Tools/prefix/include/zlib.h, lib/libz.a."""
    name = 'Build zlib'
    outputs = ('include/zlib.h', 'lib/libz.a')

    def done(self, cfg):
        return stamped(cfg.root, 'zlib', stamp_text(item('zlib')), self.outputs)

    def run(self, cfg, log, progress, cancelled):
        need_sources(cfg.root, 'zlib')
        cmake_build(cfg, 'zlib', source(cfg.root, 'zlib'), ['-DZLIB_BUILD_EXAMPLES=OFF'], log, progress, cancelled)
        lib = os.path.join(prefix(cfg.root), 'lib')
        for name in os.listdir(lib):           # zlib's CMake always makes the shared library too: static only
            if name.startswith('libz.so'):
                os.remove(os.path.join(lib, name))
        write_stamp(cfg.root, 'zlib', stamp_text(item('zlib')))


def sdl_args(root):
    """SDL2's CMake options: a static library, X11 / Wayland / PulseAudio / ALSA loaded at run time, the desktop's
    header files and answers from Tools/desktop, nothing from the system's development packages.
    SDL pastes X_INCLUDEDIR into its compile flags unquoted, so it gets the header folder relative to the build
    folder (no spaces); the compiles and SDL's checks find the headers through C_INCLUDE_PATH (sdl_env), CMake's
    searches through CMAKE_INCLUDE_PATH."""
    inc, lib = desktop(root, 'include'), desktop(root, 'lib')
    args = ['-DSDL_SHARED=OFF', '-DSDL_STATIC=ON', '-DSDL_STATIC_PIC=ON', '-DSDL_TEST=OFF', '-DSDL_TESTS=OFF',
            '-DSDL_X11=ON', '-DSDL_X11_SHARED=ON', '-DSDL_WAYLAND=ON', '-DSDL_WAYLAND_SHARED=ON',
            '-DSDL_WAYLAND_LIBDECOR=ON', '-DSDL_WAYLAND_LIBDECOR_SHARED=ON',
            '-DSDL_PULSEAUDIO=ON', '-DSDL_PULSEAUDIO_SHARED=ON', '-DSDL_ALSA=ON', '-DSDL_ALSA_SHARED=ON',
            '-DSDL_LIBUDEV=ON', '-DSDL_PIPEWIRE=OFF', '-DSDL_JACK=OFF', '-DSDL_ESD=OFF', '-DSDL_ARTS=OFF',
            '-DSDL_NAS=OFF', '-DSDL_SNDIO=OFF', '-DSDL_OSS=OFF', '-DSDL_KMSDRM=OFF', '-DSDL_LIBSAMPLERATE=OFF',
            '-DSDL_DBUS=OFF', '-DSDL_IBUS=OFF', '-DSDL_RPATH=OFF',
            '-DCMAKE_MODULE_PATH=' + desktop(root, 'cmake'), '-DCMAKE_INCLUDE_PATH=' + inc,
            '-DWAYLAND_SCANNER=' + desktop(root, 'bin', 'wayland-scanner'),
            '-DX_INCLUDEDIR:STRING=' + os.path.relpath(inc, build_dir(root, 'sdl2')), '-DALSA_INCLUDE_DIR=' + inc,
            # checks that link a program calling Xlib, which the placeholders cannot answer (any Xlib since 2010 has them)
            '-DHAVE_XGENERICEVENT=1', '-DSDL_VIDEO_DRIVER_X11_HAS_XKBKEYCODETOKEYSYM=1']
    return args + ['-D%s=%s' % (var, os.path.join(lib, soname)) for var, soname in SONAMES]


def sdl_env(cfg):
    """Tools' environment with the desktop's header folder on the compiler's search path."""
    e = tc.env(cfg)
    e['C_INCLUDE_PATH'] = desktop(cfg.root, 'include')
    return e


class BuildSdl2(core.Step):
    """SDL2 as a static library with its CMake package: Tools/prefix/lib/libSDL2.a, lib/cmake/SDL2/."""
    name = 'Build SDL2'
    outputs = ('include/SDL2/SDL.h', 'lib/libSDL2.a', 'lib/cmake/SDL2/SDL2Config.cmake')

    def done(self, cfg):
        return stamped(cfg.root, 'sdl2', stamp_text(item('sdl2'), *HEADERS), self.outputs)

    def run(self, cfg, log, progress, cancelled):
        need_sources(cfg.root, 'sdl2')
        if not os.access(desktop(cfg.root, 'bin', 'wayland-scanner'), os.X_OK):
            raise core.StepError('T204', 'The desktop header files are not ready: run the setup again.')
        cmake_build(cfg, 'sdl2', source(cfg.root, 'sdl2'), sdl_args(cfg.root), log, progress, cancelled,
                    sdl_env(cfg))
        write_stamp(cfg.root, 'sdl2', stamp_text(item('sdl2'), *HEADERS))


def configure_env(cfg):
    """Tools' environment for a configure script: the programs by name, found on Tools' PATH (a configure script
    splits $CC at spaces, so a full path with a space in it would break it), Rust's lld as ld."""
    e = tc.env(cfg)
    e['PATH'] = os.path.dirname(tc.rust_lld(cfg)) + os.pathsep + e['PATH']     # ld.lld for configure's "checking for ld"
    e.update(CC='clang', CXX='clang++', LD='ld.lld', AR='llvm-ar', NM='llvm-nm', RANLIB='llvm-ranlib')
    return e


class BuildMake(core.Step):
    """GNU make from its source in Tools/make with its own build.sh (no make needed), with Tools' clang:
    Tools/make/bin/make. Only jemalloc's build uses it."""
    name = 'Build GNU make'

    def done(self, cfg):
        return stamped(cfg.root, 'make', stamp_text(item('make'))) and os.access(tc.make(cfg), os.X_OK)

    def run(self, cfg, log, progress, cancelled):
        need_sources(cfg.root, 'make')
        need_compiler(cfg)
        src, e = source(cfg.root, 'make'), configure_env(cfg)
        for cmd, what in ((['sh', './configure', '--disable-nls', '--without-guile', '--disable-dependency-tracking'],
                           'make configure'), (['sh', './build.sh'], 'make build.sh')):
            tc.run(cmd, e, log, cancelled, what, cwd=src)
            progress(0.5)
        os.makedirs(os.path.dirname(tc.make(cfg)), exist_ok=True)
        shutil.copy2(os.path.join(src, 'make'), tc.make(cfg))
        write_stamp(cfg.root, 'make', stamp_text(item('make')))
        progress(1.0)


class BuildJemalloc(core.Step):
    """jemalloc as a static library (position independent, no C++ part): Tools/prefix/lib/libjemalloc.a.
    Its build is configure + make (Tools/make), run with relative paths (make cannot handle spaces in paths); the
    library and its header are then copied into Tools/prefix."""
    name = 'Build jemalloc'
    outputs = ('include/jemalloc/jemalloc.h', 'lib/libjemalloc.a')

    def done(self, cfg):
        return stamped(cfg.root, 'jemalloc', stamp_text(item('jemalloc')), self.outputs)

    def run(self, cfg, log, progress, cancelled):
        root = cfg.root
        need_sources(root, 'jemalloc')
        need_compiler(cfg)
        if not os.access(tc.make(cfg), os.X_OK):
            raise core.StepError('T201', 'make is not in Tools: it is needed to build jemalloc. Run the setup again.')
        bdir = os.path.join(tools(root), 'build', 'jemalloc')
        if os.path.isdir(bdir):
            shutil.rmtree(bdir)
        os.makedirs(bdir)
        e = configure_env(cfg)
        configure = os.path.relpath(os.path.join(source(root, 'jemalloc'), 'configure'), bdir)
        tc.run(['sh', configure, '--disable-cxx', '--disable-doc', '--disable-shared', 'EXTRA_CFLAGS=-fPIC'],
               e, log, cancelled, 'jemalloc configure', cwd=bdir)
        progress(0.3)
        tc.run(['make', '-j', str(build.jobs(cfg)), 'build_lib_static'], e, log, cancelled, 'make (jemalloc)', cwd=bdir)
        progress(0.9)
        for name in ('include/jemalloc/jemalloc.h', 'lib/libjemalloc.a', 'lib/libjemalloc_pic.a'):
            if os.path.exists(os.path.join(bdir, name)):
                os.makedirs(os.path.dirname(os.path.join(prefix(root), name)), exist_ok=True)
                shutil.copy2(os.path.join(bdir, name), os.path.join(prefix(root), name))
        write_stamp(root, 'jemalloc', stamp_text(item('jemalloc')))


def steps(cfg):
    """Downloads of the header sources, then the libraries (after toolchain.ClangConfig)."""
    return [download.Download(it) for it in HEADERS] + [DesktopHeaders(), BuildZlib(), BuildSdl2(), BuildMake(), BuildJemalloc()]

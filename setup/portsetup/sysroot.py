"""The C library's development files from Debian 12 (glibc 2.36) in <root>/Tools/sysroot, so the compiler never uses
the system's: clang gets --sysroot=Tools/sysroot (toolchain.py), CMake gets CMAKE_SYSROOT.

glibc 2.36 is old on purpose: a program linked against it runs on every Linux with glibc 2.36 or newer. The packages
come from snapshot.debian.org (its addresses never change), each checked by size and SHA-256 (the same values as in
Debian's package list at that snapshot). What is unpacked from each .deb (an `ar` archive holding data.tar.xz):
the header files, the libraries and start files, the copyright files. Then:

- absolute symlinks (libanl.so -> /lib/x86_64-linux-gnu/libanl.so.1) become relative ones inside the sysroot;
- the linker scripts (libc.so, libm.so, libm.a) name absolute paths: each gets a leading '=', which tells the
  linker the path is inside the sysroot (it never falls back to the system's file of the same name).

Standard library only.
"""
import io
import os
import re
import shutil
import tarfile

from . import core, download
from .download import Item

STAMP = '1'           # raise when the way the sysroot is made changes: it is made again
ARCH = 'x86_64-linux-gnu'
SNAPSHOT = 'https://snapshot.debian.org/archive/debian-security/20261208T184340Z/pool/updates/main/'
GLIBC = '2.36-9+deb12u15'

ITEMS = [
    Item('sysroot/libc6', 'GNU C library', GLIBC, 'LGPL-2.1-or-later',
         'the C library the game is linked against (Debian 12)',
         SNAPSHOT + 'g/glibc/libc6_%s_amd64.deb' % GLIBC,
         2756844, '292f3899f35d62b04d97a519d099ed474bcf8208b4c2a367a80ed577810c2064'),
    Item('sysroot/libc6-dev', 'GNU C library development files', GLIBC,
         'LGPL-2.1-or-later (start files: with the linking exception)',
         'C header files and start files (Debian 12)',
         SNAPSHOT + 'g/glibc/libc6-dev_%s_amd64.deb' % GLIBC,
         1903596, '0101ea7f485cbdb2e3ef5053052489746be5982212258113a0fbf5aff3732c61'),
    Item('sysroot/linux-libc-dev', 'Linux kernel header files', '6.1.194-1', 'GPL-2.0 WITH Linux-syscall-note',
         'the kernel header files the C library\'s headers include (Debian 12)',
         SNAPSHOT + 'l/linux/linux-libc-dev_6.1.194-1_amd64.deb',
         2551340, '74a9d4063a3f3a6d1851b0d7fb894b5612a5ec2f10cae48a7733ba9ab2e2dfe1'),
]

# what a finished sysroot must hold (paths inside it)
NEEDED = ['usr/include/stdio.h', 'usr/include/linux/version.h', 'usr/include/%s/bits/types.h' % ARCH,
          'usr/lib/%s/crt1.o' % ARCH, 'usr/lib/%s/Scrt1.o' % ARCH, 'usr/lib/%s/crti.o' % ARCH,
          'usr/lib/%s/crtn.o' % ARCH, 'usr/lib/%s/libc.so' % ARCH, 'usr/lib/%s/libc_nonshared.a' % ARCH,
          'lib/%s/libc.so.6' % ARCH, 'lib/%s/libm.so.6' % ARCH, 'lib64/ld-linux-x86-64.so.2']


def folder(root):
    return os.path.join(download.tools(root), 'sysroot')


def stamp_text():
    return STAMP + ' ' + ' '.join(it.sha256 for it in ITEMS)


def wanted(name):
    """True for the paths of a package that go into the sysroot (name: 'usr/include/stdio.h')."""
    if name.startswith(('usr/lib/%s/gconv/' % ARCH, 'usr/lib/%s/audit/' % ARCH)):
        return False                       # loaded by programs at run time only
    if name.startswith('usr/share/doc/'):
        return name.endswith('/copyright')
    return name.startswith(('usr/include/', 'usr/lib/', 'lib/', 'lib64/'))


# ---- the .deb

def ar_members(data):
    """The members of an `ar` archive (bytes) as [(name, bytes)]."""
    if not data.startswith(b'!<arch>\n'):
        raise core.StepError('N302', 'A package is not a .deb file.')
    out, pos = [], 8
    while pos + 60 <= len(data):
        head = data[pos:pos + 60]
        if head[58:60] != b'`\n':
            raise core.StepError('N302', 'A package is damaged (a bad member header).')
        name = head[0:16].decode('ascii', 'replace').strip().rstrip('/')
        size = int(head[48:58].decode('ascii').strip() or 0)
        start = pos + 60
        if start + size > len(data):
            raise core.StepError('N302', 'A package is damaged (cut short).')
        out.append((name, data[start:start + size]))
        pos = start + size + (size & 1)    # members start on even offsets
    return out


def data_tar(path):
    """The package's data.tar.* as an open tarfile (xz, gzip, bzip2 or none)."""
    with open(path, 'rb') as f:
        members = ar_members(f.read())
    for name, body in members:
        if name.startswith('data.tar'):
            if name.endswith('.zst'):
                raise core.StepError('N302', '%s holds a zstd archive, which this setup cannot read.'
                                     % os.path.basename(path))
            return tarfile.open(fileobj=io.BytesIO(body), mode='r:*')
    raise core.StepError('N302', '%s has no data.tar.' % os.path.basename(path))


def clean(name):
    """A member's path without './'; refuses absolute paths and '..' (N303)."""
    name = name.replace('\\', '/')
    while name.startswith('./'):
        name = name[2:]
    parts = [p for p in name.split('/') if p not in ('', '.')]
    if name.startswith('/') or '..' in parts:
        raise core.StepError('N303', 'A file in a package points outside its folder: ' + name)
    return '/'.join(parts)


def relative_link(name, link):
    """The symlink target for name inside the sysroot: an absolute target becomes relative to name's folder.
    Refuses a target that leaves the sysroot (N303)."""
    here = os.path.dirname(name)
    if link.startswith('/'):
        link = os.path.relpath(link, '/' + here)
    joined = os.path.normpath(os.path.join(here, link))
    if joined == '..' or joined.startswith('../') or os.path.isabs(joined):
        raise core.StepError('N303', 'A link in a package points outside its folder: %s -> %s' % (name, link))
    return link


def extract(tf, dest):
    """Unpacks the wanted members of the tarfile into dest (which exists)."""
    base = os.path.realpath(dest)
    for m in tf:
        name = clean(m.name)
        if not name or not wanted(name):
            continue
        t = download._safe_target(base, name)
        if m.isdir():
            os.makedirs(t, exist_ok=True)
            continue
        os.makedirs(os.path.dirname(t), exist_ok=True)
        if os.path.lexists(t):
            os.remove(t)
        if m.issym():
            os.symlink(relative_link(name, m.linkname), t)
        elif m.islnk():
            src = download._safe_target(base, clean(m.linkname))
            if os.path.exists(src):
                shutil.copy2(src, t)
        elif m.isfile():
            with tf.extractfile(m) as src, open(t, 'wb') as out:
                shutil.copyfileobj(src, out)
            os.chmod(t, m.mode & 0o777 or 0o644)


# ---- the linker scripts

def is_script(path):
    """True for a small text file (a linker script like libc.so), not an ELF file or an archive."""
    if os.path.islink(path) or not os.path.isfile(path) or os.path.getsize(path) > 8192:
        return False
    with open(path, 'rb') as f:
        head = f.read()
    return b'\0' not in head and not head.startswith((b'\x7fELF', b'!<arch>')) and \
        re.search(rb'^\s*(GROUP|INPUT)\s*\(', head, re.M) is not None


def fix_script(text):
    """Puts '=' (inside the sysroot) before every absolute path in the GROUP / INPUT lines."""
    lines = []
    for line in text.split('\n'):
        if re.match(r'\s*(GROUP|INPUT)\s*\(', line):
            line = re.sub(r'(?<=[\s(])/(?=\w)', '=/', line)
        lines.append(line)
    return '\n'.join(lines)


def fix_scripts(dest):
    """Fixes every linker script in the sysroot's library folders; returns their paths inside the sysroot."""
    fixed = []
    for sub in ('usr/lib/' + ARCH, 'lib/' + ARCH, 'usr/lib', 'lib'):
        d = os.path.join(dest, sub)
        if not os.path.isdir(d):
            continue
        for n in sorted(os.listdir(d)):
            p = os.path.join(d, n)
            if is_script(p):
                with open(p) as f:
                    text = f.read()
                new = fix_script(text)
                if new != text:
                    with open(p, 'w') as f:
                        f.write(new)
                    fixed.append(sub + '/' + n)
    return fixed


def missing(dest):
    """The NEEDED files that are not in the sysroot (a link must lead to a file)."""
    return [n for n in NEEDED if not os.path.exists(os.path.join(dest, n))]


class Sysroot(core.Step):
    """Downloads the Debian packages and makes Tools/sysroot from them."""
    name = 'Prepare the C library files (glibc %s)' % GLIBC.split('-')[0]

    def done(self, cfg):
        dest = folder(cfg.root)
        try:
            with open(os.path.join(dest, '.done')) as f:
                if f.read().strip() != stamp_text():
                    return False
        except OSError:
            return False
        return not missing(dest)

    def run(self, cfg, log, progress, cancelled):
        paths = []
        for i, it in enumerate(ITEMS):
            paths.append(download.fetch(it, download.downloads(cfg.root), log,
                                        lambda f, i=i: progress((i + f) / len(ITEMS) * 0.7), cancelled))
        dest = folder(cfg.root)
        if os.path.isdir(dest):
            shutil.rmtree(dest)
        os.makedirs(dest)
        for it, path in zip(ITEMS, paths):
            if cancelled():
                raise core.StepError('S000')
            log('%s: unpacking' % it.file)
            with data_tar(path) as tf:
                extract(tf, dest)
        for name in fix_scripts(dest):
            log('linker script made sysroot-relative: ' + name)
        lost = missing(dest)
        if lost:
            raise core.StepError('T205', 'The C library files are incomplete (missing: %s). Download them again.'
                                 % ', '.join(lost))
        with open(os.path.join(dest, '.done'), 'w') as f:
            f.write(stamp_text() + '\n')
        progress(1.0)


def steps(cfg):
    return [Sysroot()]

"""Ready-built tools (docs/PREBUILT_PLAN.md stage 1, the lead 2026-12-25: "tools are open source right? so we just compile
whatever the hell we need ... and keep our other build plan intact, so that is models, executables etc"; "the main gain of
shipping tools is that we avoid these build time errors for different versions of compilers etc").

A tools kit is the finished files of the tool-building steps - the translator (eerecomp, ioprecomp), gt3tool, GTPS2ModelTool,
xdelta3 where it was built - at the very places those steps put them, with the stamps their done() reads. Unpacked at the
start of the Build page, those steps find their work done and are skipped; the downloads only they need (the tools' sources)
are left out. Nothing made from a disc is in a kit: the tools are built only from the public source and the pinned downloads
(make_kit refuses any other path). Without a kit for this system everything is built from source, as before.

The kits sit in the source tree's kits/ (inside the installer: the .dmg's app, the AppImage, Setup.exe's folder), named
tools-<system>.tar.xz, their SHA-256 and size in kits/kits.json (checked before unpacking).

    python3 -m portsetup.prebuilt make <setup folder> <system> <kits folder>   (system: linux, macos-arm64, macos-x86_64, windows)
"""
import fnmatch
import hashlib
import json
import os
import sys
import tarfile
import time

from .core import Step, StepError

# What a kit holds, below the setup folder (globs); the first group is required, the rest taken when there
EXE_SUFFIX = {'windows': '.exe'}
REQUIRED = ('Output/build/tools/eerecomp{x}', 'Output/build/tools/ioprecomp{x}',
            'Tools/build/gt3tool/gt3tool{x}', 'Tools/prefix/stamps/gt3tool',
            'Tools/build/gtps2modeltool/*', 'Tools/prefix/stamps/gtps2modeltool')
OPTIONAL = ('Tools/prefix/bin/xdelta3{x}', 'Tools/prefix/stamps/xdelta3')
# The downloads a kit makes unneeded (only the tools' sources: the .NET SDK still runs GTPS2ModelTool)
REPLACES = ('gt3r_src', 'libchdr_src', 'sdl3_src', 'gtps2modeltool_src', 'pdtools_src')
REPLACES_XDELTA = ('xdelta3_src',)
TRANSLATOR = ('Output/build/tools/eerecomp{x}', 'Output/build/tools/ioprecomp{x}')


def system(cfg):
    from .modern import cars
    return cars.system(cfg)


def kits_dir(cfg):
    return os.path.join(cfg.source, 'kits')


def entry(cfg):
    """This system's kit as kits.json lists it ({'file', 'sha256', 'size', 'files': [...]}), or None."""
    try:
        with open(os.path.join(kits_dir(cfg), 'kits.json')) as f:
            listed = json.load(f).get(system(cfg))
    except (OSError, ValueError):
        return None
    if not listed or not os.path.isfile(os.path.join(kits_dir(cfg), listed['file'])):
        return None
    return listed


def replaced_downloads(cfg):
    """The download keys this system's kit makes unneeded (none without a kit)."""
    e = entry(cfg)
    if not e:
        return ()
    has_xdelta = any(n.startswith('Tools/prefix/bin/xdelta3') for n in e.get('files', ()))
    return REPLACES + (REPLACES_XDELTA if has_xdelta else ())


def sha256_of(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


class UnpackTools(Step):
    """The ready-built tools for this system (kits/tools-<system>.tar.xz) unpacked into the setup folder, checked first; the
    translator's files get this moment's time (its step compares them with the source's). Once per kit: a marker holds the
    kit's SHA-256 (2026-12-25, the lead's resumed .dmg run: unpacked at every start, the translator's new time made the
    translation run again and 164 of the game's files compile again). Without a kit: nothing (built from source)."""
    name = 'Unpack the ready-built tools'

    def marker(self, cfg):
        return os.path.join(cfg.root, 'Tools', 'prefix', 'stamps', 'tools-kit')

    def done(self, cfg):
        e = entry(cfg)
        if e is None:
            return True
        try:
            with open(self.marker(cfg)) as f:
                same = f.read().strip() == e['sha256']
        except OSError:
            return False
        return same and all(os.path.exists(os.path.join(cfg.root, n)) for n in e.get('files', ()))

    def run(self, cfg, log, progress, cancelled):
        e = entry(cfg)
        path = os.path.join(kits_dir(cfg), e['file'])
        if os.path.getsize(path) != e['size'] or sha256_of(path) != e['sha256']:
            raise StepError('N302', 'The ready-built tools (%s) are damaged: download the setup again.' % e['file'])
        root = os.path.realpath(cfg.root)
        with tarfile.open(path) as t:
            members = t.getmembers()
            for m in members:   # (only plain files and folders, only below the setup folder)
                target = os.path.realpath(os.path.join(root, m.name))
                if not (m.isfile() or m.isdir()) or not target.startswith(root + os.sep):
                    raise StepError('N303', 'A file in %s points outside its folder: %s' % (e['file'], m.name))
            t.extractall(root)
        now = time.time()
        x = EXE_SUFFIX.get(system(cfg), '')
        for rel in TRANSLATOR:
            p = os.path.join(root, rel.format(x=x))
            if os.path.exists(p):
                os.utime(p, (now, now))
        os.makedirs(os.path.dirname(self.marker(cfg)), exist_ok=True)
        with open(self.marker(cfg), 'w') as f:
            f.write(e['sha256'] + '\n')
        log('the ready-built tools unpacked: %d files (%s)' % (sum(1 for m in members if m.isfile()), e['file']))
        progress(1.0)


def make_kit(setup_root, sys_name, out_dir):
    """The kit from a finished install's setup folder (made from the public source on this system): its tar.xz in
    out_dir and its line in out_dir/kits.json."""
    x = EXE_SUFFIX.get(sys_name, '')
    root = os.path.abspath(setup_root)
    names = []
    for group, needed in ((REQUIRED, True), (OPTIONAL, False)):
        for pattern in group:
            pat = pattern.format(x=x)
            folder = os.path.join(root, os.path.dirname(pat))
            found = sorted(os.path.join(os.path.dirname(pat), f) for f in (os.listdir(folder) if os.path.isdir(folder) else ())
                           if fnmatch.fnmatch(f, os.path.basename(pat)) and os.path.isfile(os.path.join(folder, f)))
            if needed and not found:
                raise SystemExit('missing in %s: %s' % (root, pat))
            names += found
    os.makedirs(out_dir, exist_ok=True)
    name = 'tools-%s.tar.xz' % sys_name
    path = os.path.join(out_dir, name)
    with tarfile.open(path, 'w:xz', preset=9) as t:
        for n in names:
            ti = t.gettarinfo(os.path.join(root, n), arcname=n)
            ti.uid = ti.gid = 0
            ti.uname = ti.gname = ''
            with open(os.path.join(root, n), 'rb') as f:
                t.addfile(ti, f)
    listing = os.path.join(out_dir, 'kits.json')
    try:
        with open(listing) as f:
            kits = json.load(f)
    except (OSError, ValueError):
        kits = {}
    kits[sys_name] = {'file': name, 'size': os.path.getsize(path), 'sha256': sha256_of(path), 'files': names,
                      'made': time.strftime('%Y-%m-%d %H:%M')}
    with open(listing, 'w') as f:
        json.dump(kits, f, indent=1, sort_keys=True)
        f.write('\n')
    print('%s: %d files, %.1f MB' % (path, len(names), os.path.getsize(path) / 1e6))


if __name__ == '__main__':
    if len(sys.argv) == 5 and sys.argv[1] == 'make':
        make_kit(sys.argv[2], sys.argv[3], sys.argv[4])
    else:
        print(__doc__)

"""The setup's shared parts: the configuration, the user's folders, the steps and the thread that runs them.

Everything else (discs.py, build.py, gui.py) uses only what is here. Standard library only.
"""
import json
import os
import platform
import shutil
import sys
import threading
import time
import traceback

# (2026-12-27, the lead's Intel Mac: every download "SSL: CERTIFICATE_VERIFY_FAILED") the Mac app's own Python looks for its trusted
# certificates where the build Mac's python.org Python keeps them - on any other Mac they are not there. macOS's own list instead.
if sys.platform == 'darwin' and not os.environ.get('SSL_CERT_FILE') and os.path.isfile('/etc/ssl/cert.pem'):
    os.environ['SSL_CERT_FILE'] = '/etc/ssl/cert.pem'
from . import procs  # noqa: F401  (on Windows: every program the setup starts without a window of its own)
from dataclasses import asdict, dataclass, field

VERSION = 'ALPHA-v0.1.5.1'
PROJECT_NAME = 'NFSHP2 Supercomp'   # (the lead, 2026-12-26; the GitHub repository's name) never the game's full name
DEFAULT_FOLDER = 'PortSetup'
FOLDERS = ('ISO', 'Mods', 'Output')


# Error codes: one per kind of failure, so a shared log says at once what went wrong. The letter is the area:
# S the setup itself, D discs, T tools, N downloads, B the build, L the launcher. Never reuse or renumber a code.
ERRORS = {
    'S000': ('Stopped', 'The setup was stopped. Start it again; finished steps are skipped.'),
    'P610': ('The PS5 kit is missing', 'This download has no PS5 kit for building the PS5 package on this system: untick the PS5 package, or build it on Linux.'),
    'P611': ('The PS5 kit is damaged', 'It does not match this setup version: download the setup again.'),
    'S001': ('Unexpected error', 'Something unexpected went wrong. Please share the log file.'),
    'S004': ('Not enough free disk space', 'Free up space on that drive, or choose a setup folder on a drive with more room, and start again: '
             'finished steps are kept.'),
    'D101': ('The required disc is missing', 'Put the disc image (.iso) of the game (SLUS-20362, SLES-50731, SLPM-67527 or SLPM-65181) into the ISO folder.'),
    'D102': ('A disc image could not be read', 'Make the disc image again (an .iso, or a CD\'s .bin with its .cue) and replace the file.'),
    'D103': ('The disc image is incomplete', 'A file the game needs is missing from the image: make the image again.'),
    'D104': ('Car discs are missing', 'Modern mode needs every car disc: put the listed disc images (.iso, or a CD\'s .bin with its .cue) into the ISO folder.'),
    'T201': ('Build tools are missing', 'The listed tools are needed; the Downloads page fetches them.'),
    'T202': ('Graphics header files are missing', 'Download them again on the Downloads page.'),
    'T203': ('Rust could not be installed', 'Download the tools again; if it fails again, please share the log.'),
    'T204': ('Desktop header files are missing', 'Download the tools again on the Downloads page.'),
    'T205': ('The C library files are missing or damaged', 'Download the tools again on the Downloads page.'),
    'T206': ('The compiler does not work', 'Download the tools again; if it fails again, please share the log.'),
    'T207': ('Vulkan is not installed', 'Install your graphics card\'s driver with Vulkan support (it brings libvulkan.so.1).'),
    'T208': ('No Vulkan graphics driver was found', 'Install or update your graphics card\'s driver with Vulkan support.'),
    'N301': ('A download failed', 'Check the internet connection and start again; downloads resume where they stopped.'),
    'N302': ('A download was damaged', 'The file did not match its checksum and was deleted: start again.'),
    'N303': ('A download is unsafe', 'An archive held a path outside its folder and was refused. Please share the log.'),
    'N304': ('A download is not checked', 'This setup version has no checksum for it. Please share the log.'),
    'B401': ('A build program could not start', 'A tool is missing or damaged: download the tools again.'),
    'B402': ('A build step failed', 'The last lines in the log show why. Please share the log file.'),
    'L501': ('The launcher could not be written', 'Check that the Output folder can be written to.'),
}


class StepError(Exception):
    """A step failed: StepError(code, text). The text is shown to the user as it is (plain words, what to do)."""

    def __init__(self, code, text=''):
        if code not in ERRORS:                 # an old-style call StepError(text): the unexpected kind
            code, text = 'S001', code
        super().__init__(text)
        self.code = code


def error_line(code, text=''):
    """'Error D101: The required disc is missing. <text or what to do>'"""
    title, todo = ERRORS.get(code, ERRORS['S001'])
    if code == 'S000':                         # the user's own Stop: not an error
        return 'Stopped (S000). %s' % (text or todo)
    return 'Error %s: %s. %s' % (code, title, text or todo)


@dataclass
class Disc:
    key: str
    title: str
    path: str
    boot: str
    sha1: str
    known: bool
    message: str
    used_for: str


# (2026-12-23) Python for the source tree's scripts. Run from the source, this Python; packaged (PyInstaller: Setup.exe, the
# AppImage, the .app) the setup itself with --python first, which port_setup.py runs as Python would (run_python below)
FROZEN = bool(getattr(sys, 'frozen', False))
PY = [sys.executable, '--python'] if FROZEN else [sys.executable or 'python3']
PY_PATH = []   # folders every script's Python also searches (windows.UsePython: the setup's own source, for -m portsetup...)
PY_MINOR = None   # (2026-12-25) the scripts' Python's 3.x once use_python switched to it (cars.wheels: their numpy / Pillow)


def in_scripts_python(step, cfg, log, progress, cancelled):
    """(2026-12-25, the AppImage test: "NumPy is needed for the added cars' damage" - the setup's own Python is not the
    scripts' and cannot load their numpy / Pillow) a step whose code needs them runs in the scripts' Python, as a child
    (portsetup.stepproc: this step and these settings), its lines passed on. True when it ran there; False when this
    process is that Python already (no switch made, or this is the child): the step then runs here."""
    import json
    import subprocess
    from dataclasses import asdict
    if PY_MINOR is None or os.environ.get('PORTSETUP_CHILD') == '1':
        return False
    from . import procs as procs_m
    env = child_env()
    env['PORTSETUP_CHILD'] = '1'
    log('(in the scripts\' Python: %s)' % step.name)
    p = subprocess.Popen([*PY, '-m', 'portsetup.stepproc'], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, errors='replace', env=env, **procs_m.group())
    p.stdin.write(json.dumps({'module': type(step).__module__, 'cls': type(step).__name__, 'cfg': asdict(cfg)}))
    p.stdin.close()
    failed, tail = None, []
    try:
        for line in p.stdout:
            line = line.rstrip('\n')
            if line.startswith('@@progress '):
                progress(float(line.split()[1]))
            elif line.startswith('@@error '):
                failed = json.loads(line[8:])
            else:
                log(line)
                tail = (tail + [line])[-20:]
            if cancelled():
                raise StepError('S000')
        code = p.wait()
    finally:
        if p.poll() is None:
            procs_m.stop(p)
        p.stdout.close()
    if failed:
        raise StepError(*failed)
    if code != 0:
        raise StepError('B402', '%s failed (exit code %d). The last lines:\n%s' % (step.name, code, '\n'.join(tail)))
    return True


def use_python(exe, *path, minor=12):
    """(2026-12-24) scripts run by this Python from now on (windows.UsePython: python.org's, in Tools), the folders added to
    their PYTHONPATH (child_env)."""
    global PY_MINOR
    PY[:] = [exe]
    PY_PATH[:] = [p for p in path if p]
    PY_MINOR = minor


def child_env(environ=None):
    """A program's environment with PY_PATH on PYTHONPATH (what every script launch is given)."""
    e = dict(os.environ if environ is None else environ)
    if PY_PATH:
        e['PYTHONPATH'] = os.pathsep.join([q for q in [e.get('PYTHONPATH')] if q] + [p for p in PY_PATH if p not in (e.get('PYTHONPATH') or '')])
    return e


def _plain_newlines():
    """(2026-12-24, Windows) text files written with '\n' as on Linux and the Mac: Python on Windows writes '\r\n', and the
    files the car, table and track scripts make are checked byte for byte (the edits' SHA-256s, M727). In this process -
    the setup and every script it runs through PY - an open() for writing in text mode without a newline= gets newline='\n'."""
    import builtins
    import io
    real = io.open

    def open_(file, mode='r', buffering=-1, encoding=None, errors=None, newline=None, closefd=True, opener=None):
        if newline is None and 'b' not in mode and any(c in mode for c in 'wax+'):
            newline = '\n'
        return real(file, mode, buffering, encoding, errors, newline, closefd, opener)
    builtins.open = io.open = open_


if sys.platform == 'win32':
    _plain_newlines()


def run_python(argv):
    """python [-B] [-I] (script | -m module | -c code) args..., inside this process; PYTHONPATH's folders first on sys.path (a
    packaged program does not read it). Returns the exit code."""
    import runpy
    # Python's own options come before the script / -m / -c only (later ones are the script's arguments): the flags dropped,
    # -W / -X with their value (2026-12-25, the lead's .dmg test: fsr_to_gtcar.py starts obj_to_gt3m.py as
    # sys.executable -W ignore ...)
    args = list(argv)
    while args and args[0] not in ('-m', '-c') and args[0].startswith('-'):
        if args[0] in ('-W', '-X'):
            args = args[2:]
        elif args[0][:2] in ('-W', '-X') or args[0] in ('-B', '-I', '-u', '-O', '-OO', '-E', '-s', '-S', '-q', '-b', '-bb', '-d', '-v'):
            args = args[1:]
        else:
            break
    for d in reversed([d for d in os.environ.get('PYTHONPATH', '').split(os.pathsep) if d]):
        if d not in sys.path:
            sys.path.insert(0, d)
    sys.dont_write_bytecode = True
    if args[:1] in (['-m'], ['-c']) and os.getcwd() not in sys.path:
        # (2026-12-25, the lead's .dmg test: "No module named 'gt4_lamps'" at car 70's lamp table) Python puts the current folder
        # first for -c and -m (a script: its own folder, below); the steps run them in scripts/ and import its modules
        sys.path.insert(0, os.getcwd())
    try:
        if args[:1] == ['-m']:
            sys.argv = [args[1]] + args[2:]
            runpy.run_module(args[1], run_name='__main__', alter_sys=True)
        elif args[:1] == ['-c']:
            sys.argv = ['-c'] + args[2:]
            exec(compile(args[1], '<string>', 'exec'), {'__name__': '__main__'})
        else:
            sys.argv = list(args)
            sys.path.insert(0, os.path.dirname(os.path.abspath(args[0])))
            runpy.run_path(args[0], run_name='__main__')
    except SystemExit as e:
        if isinstance(e.code, int) or e.code is None:
            return e.code or 0
        print(e.code, file=sys.stderr)   # (sys.exit('message'): Python prints it; it was dropped here - 2026-12-24, the laptop)
        sys.stderr.flush()
        return 1
    except BaseException:  # (2026-12-24, the laptop: a script's error became the packaged program's "Unhandled exception"
        import traceback   # message box, which waits for a click - the install hung) the error printed, an exit code
        traceback.print_exc()
        sys.stderr.flush()
        return 1
    return 0


@dataclass
class Config:
    root: str
    source: str
    target: str = 'linux'
    mode: str = 'modern'   # (ALPHA-0.1: Original mode is not in the release - the lead, 2026-12-23)
    jobs: int = field(default_factory=lambda: os.cpu_count() or 4)   # (2026-12-24: every thread, memory permitting; was 4)
    discs: list = field(default_factory=list)
    iso_dir: str = ''   # (2026-12-23) the disc images' folder when not <root>/ISO: any folder, a network share too
    ps5: bool = False   # (2026-12-24) also make the PS5 package after the PC game (ps5kit.py)
    # (2026-12-24, the lead) the Target page's "PS5 (package only)": the PS5 package without the PC game (build.ps5_shared_steps).
    # target stays this system (its tools build the translation and the package)
    ps5_only: bool = False

    def folder(self, name):
        return os.path.join(self.root, name)

    def iso_folder(self):
        """Where the disc images are read from: the chosen folder (e.g. \\\\NAS\\games, /Volumes/NAS), else <root>/ISO."""
        return self.iso_dir or self.folder('ISO')

    @property
    def output(self):
        return self.folder('Output')

    def disc(self, key):
        """The first recognised disc of this kind, or None."""
        for d in self.discs:
            if d.key == key and d.known:
                return d
        return None


def this_system():
    """'linux', 'windows' or 'macos'."""
    s = platform.system().lower()
    return {'darwin': 'macos'}.get(s, 'windows' if s.startswith('win') else s)


def can_build(target):
    """(yes, why not) for a target on this computer."""
    here = this_system()
    if target == 'linux':
        return (here == 'linux', '' if here == 'linux' else 'The Linux game can only be built on Linux.')
    # (2026-12-23, the lead: three installers - Linux, Windows, macOS - each builds its own system's game; the PS5 package is
    # made by each of them, 2026-12-24)
    if target == 'windows':
        return (here == 'windows', '' if here == 'windows' else 'The Windows game is built by the Windows setup.')
    if target == 'macos':
        return (here == 'macos', '' if here == 'macos' else 'The Mac game is built by the Mac setup.')
    if target == 'ps5':   # (2026-12-24, the lead: the PS5 package on every system - the kit's steps, ps5kit.py)
        return (here in ('linux', 'windows', 'macos'), '' if here in ('linux', 'windows', 'macos') else 'Unknown system.')
    return (False, 'Unknown target.')


def choice(cfg):
    """The Target page's choice for a config: 'ps5' for the PS5 package only, else the PC target."""
    return 'ps5' if cfg.ps5_only else cfg.target


def choose(cfg, key):
    """Sets the Target page's choice: 'ps5' is the PS5 package only, built with this system's tools (its "Also make the PS5
    package" box off: one package either way); else that PC target."""
    if key == 'ps5':
        cfg.target, cfg.ps5_only, cfg.ps5 = this_system(), True, False
    else:
        cfg.target, cfg.ps5_only = key, False


def forget_moved_source(cmd, log):
    """(2026-12-26, GitHub issue 2: the new Windows installer unpacked in another place - "it said about different path used")
    A CMake build folder remembers the source folder it was made from and refuses another ("does not match the source used to
    generate cache"). On Windows the setup builds from its own folder, so a newer installer unpacked elsewhere met that. Before a
    configure (-S src -B build) whose build folder was made from another source, its CMakeCache.txt and CMakeFiles are moved
    aside (never deleted) and the folder is configured anew from here."""
    if '-S' not in cmd or '-B' not in cmd:
        return
    try:
        src, bdir = cmd[cmd.index('-S') + 1], cmd[cmd.index('-B') + 1]
        with open(os.path.join(bdir, 'CMakeCache.txt'), encoding='utf-8', errors='replace') as f:
            home = next((l.split('=', 1)[1].strip() for l in f if l.startswith('CMAKE_HOME_DIRECTORY:')), '')
    except (OSError, ValueError, IndexError):
        return
    same = lambda a, b: os.path.normcase(os.path.realpath(a)) == os.path.normcase(os.path.realpath(b))
    if not home or same(home, src):
        return
    tag = '.moved-%d' % int(time.time())
    for name in ('CMakeCache.txt', 'CMakeFiles'):
        p = os.path.join(bdir, name)
        if os.path.exists(p):
            os.replace(p, p + tag)
    log('The build folder %s was made from another place (the setup was moved): set up again from here'
        % os.path.basename(os.path.normpath(bdir)))


# (2026-12-27, GitHub issue 2: a Steam Deck with 15.8 GB free stopped at "LLVM ... unpacking" - the compiler alone unpacks to 11 GB)
# what a whole install takes in the setup folder, measured on the clean-room installs (2026-12-27): Windows ~15 GB, Linux 26 GB (LLVM
# 11 GB of it), the Mac 26 GB and 39 GB with the PS5 package; with some room for the work in between
INSTALL_GB = {'windows': 20, 'linux': 30, 'macos': 30}
PS5_GB = 13


def folder_gb(path):
    total = 0
    for d, _, files in os.walk(path):
        for f in files:
            try:
                total += os.lstat(os.path.join(d, f)).st_size
            except OSError:
                pass
    return total / 2 ** 30


def check_free_space(cfg, steps, say):
    """Before any step: the room still needed (the whole install's size less what the setup folder already holds - a resumed or
    updated install needs little) against the drive's free space; S004 with both numbers when it does not fit."""
    if not any(not s.done(cfg) for s in steps):
        return
    total = INSTALL_GB.get(cfg.target, 30) + (PS5_GB if getattr(cfg, 'ps5', False) else 0)
    have = sum(folder_gb(os.path.join(cfg.root, n)) for n in ('Tools', 'Output', 'Need For Speed Hot Pursuit 2') if os.path.isdir(os.path.join(cfg.root, n)))
    need = max(2.0, total - have)
    try:
        free = shutil.disk_usage(cfg.root).free / 2 ** 30
    except OSError:
        return
    if free < need:
        raise StepError('S004', 'This install needs about %.0f GB more free space in %s; that drive has %.1f GB free.' % (need, cfg.root, free))


def clamp_future_times(cfg, say):
    """(2026-12-26, GitHub issue 2 and a YouTube comment: "Building the translator failed", ninja's "manifest 'build.ninja' still
    dirty after 100 tries, perhaps system time is not set") A zip keeps its files' times as the maker's local time with no time
    zone: the installers are made in India (UTC+5:30), so west of it, for hours after a release, the source's files are dated in
    the future. CMake's build files are then always older than their inputs and ninja remakes them for ever. Every file of the
    source tree, the tools and the build folders dated after now is set to now (only those: a build stays as up to date as it was)."""
    now = time.time()
    count = 0
    for top in (cfg.source, os.path.join(cfg.root, 'Tools'), os.path.join(cfg.output, 'build')):
        if not top or not os.path.isdir(top):
            continue
        for folder, dirs, files in os.walk(top):
            for name in files + dirs:
                path = os.path.join(folder, name)
                try:
                    st = os.lstat(path)
                    if st.st_mtime > now + 2 and not os.path.islink(path):
                        os.utime(path, (now, now))
                        count += 1
                except OSError:
                    pass
    if count:
        say('Files dated in the future (another time zone) set to now: %d' % count)


def default_source():
    """Our source tree: the folder above setup/; packaged, the 'source' folder beside the setup's program (until the setup
    downloads the release's source archive itself: PLAN.md "Wiring still to do")."""
    if FROZEN:
        here = os.path.dirname(os.path.abspath(sys.executable))
        # the Mac app: inside its own bundle (Contents/Resources/source). Beside the app cannot work there: a downloaded .dmg's
        # app runs from a random copy of itself (App Translocation, the quarantine mark), away from whatever sat beside it
        # (2026-12-24, the lead's .dmg test: B402 at the first build step, no source)
        inside = os.path.join(os.path.dirname(here), 'Resources', 'source')
        if sys.platform == 'darwin' and os.path.isdir(inside):
            return inside
        return os.path.join(here, 'source')
    return os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def sync_tree(src, dest):
    """dest made the same as src, touching only what differs: a file whose bytes are the same keeps its date (so a build depending on it
    stays up to date), a changed or new one is copied, one src no longer has is removed. Returns how many were copied."""
    os.makedirs(dest, exist_ok=True)
    changed = 0
    keep = set()
    for d, dirs, files in os.walk(src):
        rel = os.path.relpath(d, src)
        os.makedirs(os.path.join(dest, rel), exist_ok=True)
        for f in files:
            a, b = os.path.join(d, f), os.path.join(dest, rel, f)
            keep.add(os.path.normcase(os.path.normpath(b)))
            if os.path.isfile(b) and not os.path.islink(a) and os.path.getsize(a) == os.path.getsize(b):
                with open(a, 'rb') as x, open(b, 'rb') as y:
                    if x.read() == y.read():
                        continue
            if os.path.lexists(b):
                os.remove(b)
            shutil.copy2(a, b, follow_symlinks=False)
            changed += 1
    for d, dirs, files in os.walk(dest):
        for f in files:
            p = os.path.join(d, f)
            if os.path.normcase(os.path.normpath(p)) not in keep:
                os.remove(p)
    return changed


def built_from(cfg):
    """(an existing install) the source folder its game build was set up from and the version that built it, from the build's
    CMakeCache.txt (CMAKE_HOME_DIRECTORY = <source>/tools/ps2-native-recomp, PS2_COMMIT = the setup's VERSION); (None, None) without."""
    home = version = None
    try:
        with open(os.path.join(cfg.output, 'build', 'game', 'CMakeCache.txt'), encoding='utf-8', errors='replace') as f:
            for line in f:
                if line.startswith('CMAKE_HOME_DIRECTORY:'):
                    home = line.split('=', 1)[1].strip()
                elif line.startswith('PS2_COMMIT:'):
                    version = line.split('=', 1)[1].strip()
    except OSError:
        return None, None
    root = os.path.dirname(os.path.dirname(os.path.normpath(home))) if home else None
    return root, version


def restore_unchanged_dates(src, since, say=None):
    """(a newer setup unpacked over the folder the game was built from: every file rewritten with the new zip's date, the old dates
    gone) every file NOT changed since the version that built the game (changed_since.json, made from the repository when the setup
    is released) set to an old date again, so only the changed ones compile. False when that version is not in the list."""
    try:
        with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'changed_since.json'), encoding='utf-8') as f:
            lists = json.load(f)
    except (OSError, ValueError):
        return False
    changed = lists.get(since)
    if changed is None:
        return False
    changed = {os.path.normcase(os.path.normpath(p)) for p in changed}
    old = 946684800  # 2000-01-01: older than anything built
    n = 0
    for d, dirs, files in os.walk(src):
        for f in files:
            p = os.path.join(d, f)
            rel = os.path.normcase(os.path.normpath(os.path.relpath(p, src)))
            if rel not in changed:
                try:
                    os.utime(p, (old, old))
                    n += 1
                except OSError:
                    pass
    if say:
        say('The setup was unpacked over its old folder: %d unchanged files keep the build (%d changed since %s compile)'
            % (n, len(changed), since))
    return True


def settle_source(cfg, say=None):
    """The source the game is built from, kept in one place so a newer setup rebuilds only what changed (the lead, 2026-12-27: "Aint
    no one wants to rebuild the same thing just to have the same output"). The Mac app and the Linux AppImage run from a path that
    changes at every start (App Translocation; a read-only /tmp/.mount_* with $APPIMAGE set) and CMake remembers its paths (2026-12-24,
    the lead's .dmg test); a Windows zip unpacks every file anew with the new release's dates (west of India in the future - all of them
    set to now by clamp_future_times). So the source is copied to Output/source, only the files whose bytes changed (sync_tree).
    An install already built from elsewhere (Windows up to ALPHA-v0.1.2 built from the unpacked setup's own folder) keeps building
    there - a new path would compile everything once: the setup's files are synced into that folder, or, when this setup IS that folder
    (unpacked over the old one), the unchanged files get their old dates back (restore_unchanged_dates)."""
    if not (FROZEN and (sys.platform in ('darwin', 'win32') or os.environ.get('APPIMAGE'))) or not os.path.isdir(cfg.source):
        return
    dest = os.path.join(cfg.output, 'source')
    root, version = built_from(cfg) if sys.platform == 'win32' else (None, None)
    if root and os.path.normcase(os.path.abspath(root)) != os.path.normcase(os.path.abspath(dest)):
        if os.path.normcase(os.path.abspath(root)) == os.path.normcase(os.path.abspath(cfg.source)):
            mark = os.path.join(cfg.output, 'source.restored')
            want = '%s from %s' % (VERSION, version)
            try:
                have = open(mark).read().strip()
            except OSError:
                have = ''
            if have != want:
                if restore_unchanged_dates(cfg.source, version, say):
                    with open(mark, 'w') as f:
                        f.write(want + '\n')
            return  # built here; cfg.source stays
        if os.path.isdir(os.path.join(root, 'tools', 'ps2-native-recomp')):
            dest = root  # the folder the build knows: synced, its unchanged files keep their dates (deleted: Output/source, built anew)
    if os.path.normcase(os.path.abspath(cfg.source)) == os.path.normcase(os.path.abspath(dest)):
        return

    def stamp(folder):
        return '%s %s' % (VERSION, sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(folder) for f in fs))
    mark = os.path.join(cfg.output, 'source.stamp')
    want = stamp(cfg.source) + ' -> ' + os.path.abspath(dest)
    try:
        have = open(mark).read().strip()
    except OSError:
        have = ''
    if have != want or not os.path.isdir(dest):
        changed = sync_tree(cfg.source, dest)
        if say:
            say('The setup\'s files copied to %s: %d new or changed (only those compile)'
                % ('Output/source' if dest == os.path.join(cfg.output, 'source') else 'the folder the game was built from', changed))
        with open(mark, 'w') as f:
            f.write(want + '\n')
    cfg.source = dest


def make_folders(root):
    """Makes the user's folders; returns the ones that were new."""
    made = []
    for name in FOLDERS:
        p = os.path.join(root, name)
        if not os.path.isdir(p):
            os.makedirs(p, exist_ok=True)
            made.append(name)
    return made


def load_state(root):
    try:
        with open(os.path.join(root, 'setup.json')) as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def save_state(root, cfg, extra=None):
    state = {'version': VERSION, 'target': cfg.target, 'mode': cfg.mode, 'iso_dir': cfg.iso_dir, 'ps5': bool(cfg.ps5),
             'ps5_only': bool(cfg.ps5_only), 'discs': [asdict(d) for d in cfg.discs], 'time': time.strftime('%Y-%m-%d %H:%M:%S')}
    state.update(extra or {})
    p = os.path.join(root, 'setup.json')
    with open(p + '.tmp', 'w') as f:
        json.dump(state, f, indent=1)
    os.replace(p + '.tmp', p)


class Step:
    """One thing the setup does. Subclasses set name and write run(); done() lets a finished step be skipped."""
    name = 'step'

    def run(self, cfg, log, progress, cancelled):
        raise NotImplementedError

    def done(self, cfg):
        return False


def run_steps(cfg, steps, log, progress, on_finish):
    """Runs the steps one after another in a thread.

    log(text): a line for the user (also written to the run's log file, Logs/setup-<date>-<time>.log).
    progress(step_index, step_count, step_name, fraction): fraction 0..1 within the step.
    on_finish(ok, message): called once at the end, from the thread.
    Returns (thread, cancel): cancel() asks the running step to stop at its next check.
    """
    stop = threading.Event()
    logfile, logname = open_log(cfg)

    def say(text):
        line = anonymize(text.rstrip('\n'), cfg.root)
        logfile.write(time.strftime('%H:%M:%S ') + line + '\n')
        logfile.flush()
        log(line)

    def work():
        ok, message = False, ''
        try:
            check_free_space(cfg, steps, say)
            settle_source(cfg, say)
            clamp_future_times(cfg, say)
            for line in log_header(cfg, steps):
                say(line)
            for i, step in enumerate(steps):
                if stop.is_set():
                    raise StepError('S000')
                progress(i, len(steps), step.name, 0.0)
                if step.done(cfg):
                    say('%s: already done' % step.name)
                    progress(i, len(steps), step.name, 1.0)
                    continue
                say('== ' + step.name)
                t = time.time()
                step.run(cfg, say, lambda f, i=i, n=step.name: progress(i, len(steps), n, max(0.0, min(1.0, f))),
                         stop.is_set)
                say('%s: done (%.0f s)' % (step.name, time.time() - t))
                progress(i, len(steps), step.name, 1.0)
            ok, message = True, 'Finished.'
        except StepError as e:
            message = error_line(e.code, str(e))
            say(message)
        except Exception:
            say(traceback.format_exc())
            message = error_line('S001')
        finally:
            say('Result: ' + (message or 'finished') + '  (log: Logs/%s)' % logname)
            logfile.close()
        on_finish(ok, message)

    th = threading.Thread(target=work, daemon=True)
    th.start()
    return th, stop.set


def python_ok():
    return sys.version_info >= (3, 10)


LAST_FOLDER = os.path.join(os.path.dirname(os.path.abspath(sys.executable)) if FROZEN else
                           os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'last_folder.txt')


def last_root(default):
    """The folder chosen last time (kept beside the setup, since setup.json lives inside the folder itself)."""
    try:
        with open(LAST_FOLDER) as f:
            p = f.read().strip()
        return p if p and os.path.isdir(p) else default
    except OSError:
        return default


def remember_root(root):
    try:
        with open(LAST_FOLDER, 'w') as f:
            f.write(root + '\n')
    except OSError:
        pass


def logs_folder(root):
    return os.path.join(root, 'Logs')


def open_log(cfg):
    """A new log file for this run: Logs/setup-<date>-<time>.log."""
    folder = logs_folder(cfg.root)
    os.makedirs(folder, exist_ok=True)
    name = time.strftime('setup-%Y%m%d-%H%M%S.log')
    return open(os.path.join(folder, name), 'a', encoding='utf-8'), name


def latest_log(root):
    """The newest log file, or None."""
    try:
        names = sorted(n for n in os.listdir(logs_folder(root)) if n.startswith('setup-') and n.endswith('.log'))
    except OSError:
        return None
    return os.path.join(logs_folder(root), names[-1]) if names else None


def anonymize(text, root):
    """Takes the user's folders and name out of a log line, so the log can be shared."""
    home = os.path.expanduser('~')
    for path, label in ((os.path.abspath(root), '<setup folder>'), (home, '~')):
        if path and path != os.sep:
            text = text.replace(path, label)
    try:
        import getpass
        user = getpass.getuser()
        if len(user) > 2:
            text = text.replace(user, '<user>')
    except Exception:
        pass
    return text


def log_header(cfg, steps):
    """What helps to read a shared log: the setup, the system (no names, no addresses), the choices, the discs."""
    lines = ['%s setup %s' % (PROJECT_NAME, VERSION),
             'System: %s %s, %s, Python %s' % (platform.system(), platform.release(), platform.machine(),
                                                platform.python_version())]
    try:
        with open('/etc/os-release') as f:
            pretty = [l.split('=', 1)[1].strip().strip('"') for l in f if l.startswith('PRETTY_NAME=')]
        if pretty:
            lines.append('Distribution: ' + pretty[0])
    except OSError:
        pass
    lines.append('Processors: %d' % (os.cpu_count() or 0))
    try:
        mem = os.sysconf('SC_PAGE_SIZE') * os.sysconf('SC_PHYS_PAGES')
        lines.append('Memory: %.1f GB' % (mem / 2 ** 30))
    except (ValueError, OSError, AttributeError):
        pass
    try:
        free = shutil.disk_usage(cfg.root).free
        lines.append('Free disk in the setup folder: %.1f GB' % (free / 2 ** 30))
    except OSError:
        pass
    lines.append('Target %s%s, mode %s, jobs %d' % (cfg.target, ' (the PS5 package only)' if cfg.ps5_only else '', cfg.mode, cfg.jobs))
    for d in cfg.discs:
        lines.append('Disc: %s %s, %s%s' % (d.boot, 'recognised' if d.known else 'not recognised', d.title,
                                            '' if d.known else ' (%s)' % d.message))
    lines.append('Steps: ' + ', '.join(s.name for s in steps))
    return lines

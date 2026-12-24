"""Modern mode: the new tracks, made on the user's machine from their own disc, the shipped recipes and the lead's files.

What the game reads (NFS_DATA_DIR holds track_editor/): track_editor/stitched/ - each new track's route file
TRACKB<n>.LZC and in-race map TEX<n>TRACK.BIN, the name logos LOGOTRACK<n>[R].rgba, the track select's maps
TRACK<n>_MINI.bin, the snow icon TOD_SNOW.rgba, SNOW_ROADS.bin, FRONTB.LZC / .BUN (only with NFS_TRACK_LOGOS=1) - and
the editor's files in track_editor/ (edits / barriers / race / line / traffic / cops<n>.txt).

Shipped (the lead's own work, <source>/data/track_editor/): those editor files, track_notes.json (his drawn laps),
mini<n>.json (his track-select map layers), stitched/TOD_SNOW.rgba (drawn by us) and collision/TRACKB<n>_collision.json
(his hand-tuned collision as a difference, tracks_collision.py). The recipes are <source>/scripts/tracks/*.json and the
builders the development scripts (<source>/scripts/*.py, scripts/bake/*.py; they need numpy and Pillow).

The steps: the builders' files and Python modules checked; the location files taken from the disc's archive; the frozen
collisions made again from their differences; the builders run in a fixed order in a work folder that mirrors the
development tree (Output/work/tracks: scripts/, track_editor/ with disc/); the results copied to Output/data/track_editor.
Track 72 (The Lot) is cut: no recipe, file or listing of it is made or copied. Every run gives the same bytes.

The error codes M711 - M715 are added to errors.py's table here (to be moved into core.py and docs/ERRORS.md).
"""
import glob
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys

from .. import core
from ..core import Step, StepError
from . import errors
from . import tracks_collision as tc

errors.add({
    'M711': ('Python modules for the track builder are missing',
             'The new tracks need the Python modules numpy and Pillow. Please share the log.'),
    'M712': ('The track builder is incomplete',
             'A file of the track builder is missing from the setup. Download the setup again.'),
    'M713': ('A track could not be built', 'The last lines in the log show why. Please share the log file.'),
    'M714': ('A track\'s collision does not match',
             'The collision made from your disc differs from the stored one: is the disc image complete? '
             'Please share the log file.'),
    'M715': ('The new tracks could not be written', 'Check that the Output folder can be written to.'),
})

CUT = {72}                       # The Lot: from the development alpha, not on the retail disc (cut 2026-12-18)
LOCATIONS = (1, 2, 3, 4, 6)      # Parkland, Desert, Greece, Alpine, Tropics: each has route files <loc>1 .. <loc>6
GLOBAL_FILES = ('GLOBAL\\GLOBALB.BUN', 'FRONTEND\\FRONTB.BUN', 'FRONTEND\\FRONTB.LZC')
EDITOR_KINDS = ('edits', 'barriers', 'race', 'line', 'traffic', 'cops')
NOT_INSTALLED = ('frozen',)      # work-only folders under stitched/
STAMP = 'tracks_made.json'


# ---- places

def source_scripts(cfg):
    return os.path.join(cfg.source, 'scripts')


def shipped(cfg):
    """The lead's files shipped with the release."""
    return os.path.join(cfg.source, 'data', 'track_editor')


def shipped_stitched(cfg):
    p = os.path.join(shipped(cfg), 'stitched')
    return p if os.path.isdir(p) else shipped(cfg)


def work(cfg, *parts):
    return os.path.join(cfg.output, 'work', 'tracks', *parts)


def target(cfg, *parts):
    return os.path.join(cfg.output, 'data', 'track_editor', *parts)


def disc_files():
    """The archive names the builders read: every route file, in-race map and location pack of the five locations,
    the track table and the front end."""
    names = []
    for loc in LOCATIONS:
        for unit in range(1, 7):
            n = loc * 10 + unit
            names += ['TRACKS\\TRACKB%d.LZC' % n, 'TRACKS\\TEX%dTRACK.BIN' % n, 'TRACKS\\TEX%dLOCATION.BIN' % n]
    return names + list(GLOBAL_FILES)


def recipes(cfg):
    """[(path, recipe)] of the shipped recipes in name order, the cut tracks left out."""
    out = []
    for p in sorted(glob.glob(os.path.join(source_scripts(cfg), 'tracks', '*.json'))):
        with open(p) as f:
            r = json.load(f)
        if r.get('number') in CUT:
            continue
        out.append((p, r))
    return out


def builder_of(recipe):
    """A drawn lap (the lead's line on the track map page: "plan") is stitch_drawn.py's; base + donor leg stitch_track.py's."""
    return 'stitch_drawn.py' if recipe.get('plan') else 'stitch_track.py'


def mini_edits(cfg):
    """The track numbers with the lead's track-select map layers (mini<n>.json)."""
    nums = []
    for p in glob.glob(os.path.join(shipped(cfg), 'mini*.json')):
        digits = os.path.basename(p)[4:-5]
        if digits.isdigit() and int(digits) not in CUT:
            nums.append(int(digits))
    return sorted(nums)


def collision_diff(cfg, recipe):
    """The difference for a recipe's collision_frozen file (TRACKB<n>_collision.LZC -> collision/TRACKB<n>_collision.json)."""
    name = os.path.basename(recipe['collision_frozen'])
    return os.path.join(shipped(cfg), 'collision', os.path.splitext(name)[0] + '.json')


def builder_runs(cfg):
    """Every builder run in its order: (label, [script, args...]). The order matters only for FRONTB (the last logo
    run's file) and is fixed by the recipes' names."""
    runs = []
    for path, r in recipes(cfg):
        rel = os.path.join('scripts', 'tracks', os.path.basename(path))
        runs.append(('track %d %s' % (r['number'], r.get('name', '')), [builder_of(r), rel]))
    for script, label in (('snow_tracks.py', 'the snow tracks'), ('snow_roads.py', 'the snow roads')):
        if os.path.isfile(os.path.join(source_scripts(cfg), script)):
            runs.append((label, [script]))
    for path, r in recipes(cfg):
        if r.get('logo'):
            runs.append(('the name logo of %d' % r['number'],
                         ['track_logo.py', os.path.join('scripts', 'tracks', os.path.basename(path))]))
    for n in mini_edits(cfg):
        runs.append(('the track select map of %d' % n, ['track_mini_model.py', '--edit', str(n)]))
    return runs


# ---- running a builder

def builder_env(cfg=None):
    """The builders' environment: the setup's own numpy / Pillow (Tools/python, cars.PythonLibs) on PYTHONPATH - nothing
    else of the caller's (the first Mac run, 2026-12-23: Linux had found the system's numpy)."""
    env = dict(os.environ)
    env['PYTHONDONTWRITEBYTECODE'] = '1'
    env['PYTHONHASHSEED'] = '0'
    env.pop('PYTHONPATH', None)
    if cfg is not None and os.path.isdir(os.path.join(cfg.root, 'Tools', 'python')):
        env['PYTHONPATH'] = os.path.join(cfg.root, 'Tools', 'python')
    return env


def run_builder(cfg, args, log, cancelled, cwd=None):
    """Runs scripts/<args[0]> of the work folder with the setup's Python; its lines go to the log. Returns its output."""
    cmd = [*core.PY, '-B', os.path.join(work(cfg, 'scripts'), args[0])] + list(args[1:])
    lines = []
    try:
        p = subprocess.Popen(cmd, cwd=cwd or work(cfg), env=builder_env(cfg), stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True, errors='replace')
    except OSError as e:
        raise errors.fail('M713', 'Could not start %s: %s' % (args[0], e))
    try:
        for line in p.stdout:
            lines.append(line.rstrip('\n'))
            log('  ' + lines[-1])
            if cancelled():
                p.terminate()
                p.wait()
                raise StepError('S000')
    finally:
        p.stdout.close()
    if p.wait() != 0:
        raise errors.fail('M713', '%s stopped (exit %d): %s' % (' '.join(args), p.returncode, ' / '.join(lines[-3:])))
    return lines


def file_sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def inputs_fingerprint(cfg):
    """What the made files depend on, file by file ({name: sha256}, uptodate.py): the disc (its boot program's SHA-1), the
    scripts the builders run and import (2026-12-24: not every script - a car script's change rebuilt the tracks), the
    recipes, the lead's files."""
    from .. import uptodate
    src = source_scripts(cfg)
    entries = sorted({run[1][0] for run in builder_runs(cfg)} | {'stitch_drawn.py', 'stitch_track.py'})
    d = cfg.disc('main')
    return uptodate.inputs(files=uptodate.script_closure([src, os.path.join(src, 'bake')], entries) +
                           sorted(glob.glob(os.path.join(src, 'tracks', '*.json'))),
                           folders=[shipped(cfg)], texts={'disc': d.sha1 if d else ''}, base=cfg.source)


def copy_file(src, dest):
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    shutil.copyfile(src, dest + '.tmp')
    os.replace(dest + '.tmp', dest)


# ---- the steps

class TrackTools(Step):
    """The builders, recipes and the lead's files are there; the setup's Python has numpy and Pillow."""
    name = 'Check the track builder'

    def run(self, cfg, log, progress, cancelled):
        need = ['stitch_drawn.py', 'stitch_track.py', 'track_maps.py', 'track_logo.py', 'track_mini_model.py']
        missing = [n for n in need if not os.path.isfile(os.path.join(source_scripts(cfg), n))]
        if not recipes(cfg):
            missing.append('scripts/tracks/*.json')
        if not os.path.isfile(os.path.join(shipped(cfg), 'track_notes.json')):
            missing.append('data/track_editor/track_notes.json')
        for path, r in recipes(cfg):
            if r.get('collision_frozen') and not os.path.isfile(collision_diff(cfg, r)):
                missing.append(os.path.relpath(collision_diff(cfg, r), cfg.source))
        if missing:
            raise errors.fail('M712', 'Missing: ' + ', '.join(missing))
        r = subprocess.run([*core.PY, '-c', 'import numpy, PIL; print(numpy.__version__, PIL.__version__)'],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=core.child_env(builder_env(cfg)))
        if r.returncode != 0:
            raise errors.fail('M711', r.stdout.strip().splitlines()[-1] if r.stdout.strip() else '')
        log('numpy %s, Pillow %s' % tuple(r.stdout.split()[:2]))
        log('%d recipes, %d builder runs' % (len(recipes(cfg)), len(builder_runs(cfg))))
        progress(1.0)


class TrackDiscFiles(Step):
    """The location files from the disc's archive into the work folder (track_editor/disc/, as the builders expect)."""
    name = 'Take the track files from the disc'

    def done(self, cfg):
        return installed(cfg)

    def run(self, cfg, log, progress, cancelled):
        from .tracks_archive import Archive
        d = cfg.disc('main')
        if not d:
            raise StepError('D101')
        try:
            arc = Archive(d.path)
        except FileNotFoundError as e:
            raise StepError('D103', 'The disc has no %s: is it the right image?' % e)
        except (OSError, ValueError) as e:
            raise StepError('D102', str(e))
        names = disc_files()
        missing = [n for n in names if not arc.has(n)]
        if missing:
            raise StepError('D103', 'The disc\'s archive has no %s.' % ', '.join(missing[:3]))
        folder = work(cfg, 'track_editor', 'disc')
        total = 0
        for i, n in enumerate(names):
            if cancelled():
                raise StepError('S000')
            try:
                total += arc.extract([n], folder)
            except OSError as e:
                raise StepError('D102', str(e))
            progress((i + 1) / len(names))
        log('%d files, %.0f MB written' % (len(names), total / 1e6))


class TrackStage(Step):
    """The work folder: the builders and recipes copied from the source, the lead's files, the frozen collisions made
    again from their differences (with a build of the recipe without them first, when a difference needs one)."""
    name = 'Prepare the track builder'

    def done(self, cfg):
        return installed(cfg)

    def run(self, cfg, log, progress, cancelled):
        src = source_scripts(cfg)
        for sub in ('', 'bake', 'tracks'):
            for p in glob.glob(os.path.join(src, sub, '*.json' if sub == 'tracks' else '*.py')):
                if sub == 'tracks':
                    with open(p) as f:
                        if json.load(f).get('number') in CUT:
                            continue
                copy_file(p, work(cfg, 'scripts', sub, os.path.basename(p)))
        for base, _dirs, files in os.walk(shipped(cfg)):
            rel = os.path.relpath(base, shipped(cfg))
            if rel.split(os.sep)[0] == 'collision':
                continue
            for n in files:
                copy_file(os.path.join(base, n), work(cfg, 'track_editor', rel, n))
        for sub in ('stitched', 'stitched/frozen', 'maps', 'preview'):   # (the builders write their pictures / caches)
            os.makedirs(work(cfg, 'track_editor', sub), exist_ok=True)
        todo = [(p, r) for p, r in recipes(cfg) if r.get('collision_frozen')]
        for k, (path, r) in enumerate(todo):
            with open(collision_diff(cfg, r)) as f:
                diff = json.load(f)
            sources = {}
            for n in tc.disc_routes(diff):
                sources['d%d' % n] = tc.polygons(tc.load(work(cfg, 'track_editor', 'disc', 'TRACKS', 'TRACKB%d.LZC' % n)))
            if tc.needs_fresh(diff):
                sources['fresh'] = self.fresh(cfg, path, r, log, cancelled)
            try:
                polys = tc.apply(diff, sources)
            except ValueError as e:
                raise errors.fail('M714', 'Track %d: %s' % (r['number'], e))
            dest = os.path.join(work(cfg), r['collision_frozen'])
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            with open(dest + '.tmp', 'wb') as f:
                f.write(tc.frozen_file(polys))
            os.replace(dest + '.tmp', dest)
            log('track %d: the collision made (%s)' % (r['number'], tc.summary(diff)))
            progress((k + 1) / max(1, len(todo)))
        progress(1.0)

    def fresh(self, cfg, path, recipe, log, cancelled):
        """The polygons of the recipe built without its frozen collision (and without its time-of-day copies)."""
        r = {k: v for k, v in recipe.items() if k not in ('collision_frozen', 'times_of_day')}
        folder = work(cfg, 'fresh')
        os.makedirs(folder, exist_ok=True)
        rp = os.path.join(folder, os.path.basename(path))
        with open(rp, 'w') as f:
            json.dump(r, f)
        log('track %d: built once without the frozen collision (what the stored difference refers to)' % r['number'])
        run_builder(cfg, [builder_of(r), rp, '--out', folder, '--stored'], log, cancelled)
        return tc.polygons(tc.load(os.path.join(folder, 'TRACKB%d.BUN' % r['number'])))


class TrackBuild(Step):
    """The builders in their order: the route files and maps, the snow tracks, the name logos, the track select's maps."""
    name = 'Build the new tracks'

    def done(self, cfg):
        return installed(cfg)

    def run(self, cfg, log, progress, cancelled):
        st = work(cfg, 'track_editor', 'stitched')
        for n in os.listdir(st):                 # an earlier run's results: made again (the frozen collisions stay)
            if os.path.isfile(os.path.join(st, n)) and n not in os.listdir(shipped_stitched(cfg)):
                os.remove(os.path.join(st, n))
        runs = builder_runs(cfg)
        # the tracks themselves side by side (each writes its own track's files; ~30 s each), then the rest in order: the
        # snow tracks / roads read the tracks, the logos' last run writes FRONTB
        tracks = [r for r in runs if r[1][0] in ('stitch_drawn.py', 'stitch_track.py')]
        rest = [r for r in runs if r not in tracks]
        done = [0]

        def one(run):
            lines = []
            run_builder(cfg, run[1], lines.append, cancelled)
            return run[0], lines
        from concurrent.futures import ThreadPoolExecutor
        from . import cars
        with ThreadPoolExecutor(max_workers=max(1, min(len(tracks), cars.import_workers(cfg, 1.5)))) as pool:
            for label, lines in pool.map(one, tracks):      # (in the recipes' order in the log)
                log('-- ' + label)
                for line in lines:
                    log(line)
                done[0] += 1
                progress(done[0] / len(runs))
        for label, args in rest:
            log('-- ' + label)
            run_builder(cfg, args, log, cancelled)
            done[0] += 1
            progress(done[0] / len(runs))


def made_files(cfg):
    """{relative path under track_editor/: work path} of what is installed: the builders' results in stitched/ (not the
    work-only frozen collisions, not the cut track's) and the lead's editor files."""
    out = {}
    st = work(cfg, 'track_editor', 'stitched')
    for base, dirs, files in os.walk(st):
        dirs[:] = sorted(d for d in dirs if d not in NOT_INSTALLED)
        for n in files:
            if cut_name(n):
                continue
            rel = os.path.relpath(os.path.join(base, n), work(cfg, 'track_editor'))
            out[rel] = os.path.join(base, n)
    for n in os.listdir(shipped(cfg)):
        p = os.path.join(shipped(cfg), n)
        if os.path.isfile(p):
            out[n] = p
    return out


def cut_name(name):
    """A file of a cut track (its number in the name: TRACKB72.LZC, TEX72TRACK.BIN, LOGOTRACK72R.rgba ...)."""
    return any(re.search(r'(?<!\d)%d(?!\d)' % c, name) for c in CUT)


def installed(cfg):
    """The installed tracks are up to date (the work steps are skipped then)."""
    return TrackInstall().done(cfg)


class TrackInstall(Step):
    """The results copied to Output/data/track_editor (the game's NFS_DATA_DIR holds track_editor/), with a list of
    their SHA-256s (tracks_made.json) so a finished run is skipped next time."""
    name = 'Install the new tracks'

    def run(self, cfg, log, progress, cancelled):
        files = made_files(cfg)
        sums = {}
        try:
            for i, (rel, src) in enumerate(sorted(files.items())):
                copy_file(src, target(cfg, rel))
                sums[rel] = file_sha256(target(cfg, rel))
                progress((i + 1) / len(files))
            stamp = {'inputs': inputs_fingerprint(cfg), 'files': sums}
            with open(target(cfg, STAMP) + '.tmp', 'w') as f:
                json.dump(stamp, f, indent=1, sort_keys=True)
            os.replace(target(cfg, STAMP) + '.tmp', target(cfg, STAMP))
        except OSError as e:
            raise errors.fail('M715', str(e))
        log('%d files in Output/data/track_editor' % len(sums))

    def done(self, cfg):
        try:
            with open(target(cfg, STAMP)) as f:
                stamp = json.load(f)
        except (OSError, ValueError):
            return False
        if stamp.get('inputs') != inputs_fingerprint(cfg):
            return False
        return all(os.path.isfile(target(cfg, rel)) for rel in stamp.get('files', {}))


def steps(cfg):
    """The chain for build_steps (Modern mode only, after ExtractGame)."""
    return [TrackTools(), TrackDiscFiles(), TrackStage(), TrackBuild(), TrackInstall()]


# ---- a run from the command line (the setup's own steps without the window): tracks.py --root R --source S --disc ISO

def main(argv=None):
    import argparse
    from .. import discs
    ap = argparse.ArgumentParser(description='Make the new tracks (Modern mode) into <root>/Output/data/track_editor.')
    ap.add_argument('--root', required=True)
    ap.add_argument('--source', required=True, help='the source tree (scripts/, data/track_editor/)')
    ap.add_argument('--disc', required=True, help='the disc image of SLUS-20362')
    a = ap.parse_args(argv)
    d = discs.identify(a.disc)
    if d is None or d.key != 'main':
        print('not the required disc: %s' % (d.message if d else 'not a disc image'))
        return 1
    cfg = core.Config(root=os.path.abspath(a.root), source=os.path.abspath(a.source), mode='modern', discs=[d])
    os.makedirs(cfg.output, exist_ok=True)
    import threading
    finished = threading.Event()
    result = {}

    def on_finish(ok, message):
        result.update(ok=ok, message=message)
        finished.set()
    core.run_steps(cfg, steps(cfg), print, lambda *x: None, on_finish)
    finished.wait()
    return 0 if result.get('ok') else 1


if __name__ == '__main__':
    sys.exit(main())

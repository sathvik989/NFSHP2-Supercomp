"""Modern mode's data on the user's machine: where every file goes, what ships, and the step that copies it into place.

    <root>/Output/data/                  NFS_DATA_DIR (native/paths.cpp data()): the game reads
        tuning/                          handling files, the lighting studio, the bake looks' settings, fits, poses
        event_editor/championship.txt    the Championship's changed and new events
        export/cop_skins/                the police skins (police.py)
        track_editor/                    the tracks' files (the tracks step)
        exports/                         NFS_EXPORTS_DIR (paths.cpp exports()): the added cars (the cars step), their
                                         damage / lights (cardata.py), auto_snow/, vanilla_lights/
    <root>/Output/run/rt_tune/           the RT page's profiles: the game looks in its working folder (NFS_RT_TUNE_DIR)
    <root>/Output/work/<step>/           a Modern step's intermediates (the disc's files it reads): removable

What ships comes from the source tree's data/modern/ (made by the export from the development data, see SHIP):
    data/modern/tuning/...  data/modern/event_editor/...  data/modern/cop_skins/...  data/modern/cardata/...
Standard library only.
"""
import os
import shutil

from ..core import Step, StepError
from . import errors


def data(cfg):
    return os.path.join(cfg.output, 'data')


def exports(cfg):
    return os.path.join(data(cfg), 'exports')


def cop_skins(cfg):
    return os.path.join(data(cfg), 'export', 'cop_skins')


def work(cfg, name):
    return os.path.join(cfg.output, 'work', name)


def shipped(cfg, name=''):
    return os.path.join(cfg.source, 'data', 'modern', name)


# The development data's files, by where they ship (or why not). Paths relative to the development data folder
# (tuning/, event_editor/, rt_tune/). 'ship' = ours, copied into the release's data/modern/ by the export (comments
# stripped where they quote the game's own numbers: 'strip'); 'never' = the game's numbers or the game's own output;
# 'leave' = ours but not for the release (history, tests of the development build, a cut feature).
SHIP = [
    # handling (Modern mode's tuning panel, NFS_TUNING): multipliers and his own set values
    ('tuning/extreme_plus.txt', 'strip', 'his handling set (the live file of the tuning panel)'),
    ('tuning/sim_corvette.txt', 'strip', 'his simulator set; its comments quote ~15 of the game\'s own constants'),
    ('tuning/handling_debug.txt', 'strip', 'a handling set (multipliers)'),
    ('tuning/set1_handling_debug.txt', 'strip', 'a handling set (multipliers)'),
    ('tuning/set2_handling_debug.txt', 'strip', 'a handling set (multipliers)'),
    ('tuning/sets/mustang_1.txt', 'strip', 'a handling set (multipliers)'),
    # looks, read by the game while it runs
    ('tuning/studio/46_4.txt', 'ship', 'the lighting studio: his settings for track 46 at night'),
    ('tuning/studio/66_2.txt', 'ship', 'the lighting studio: track 66 at sunset'),
    ('tuning/studio/reflections.txt', 'ship', 'the lighting studio: the cars\' reflections for every track (the lead 2026-12-25: "as a whole")'),
    ('tuning/studio/views_46.txt', 'ship', 'the studio\'s saved camera spots'),
    ('tuning/studio/views_66.txt', 'ship', 'the studio\'s saved camera spots'),
    ('tuning/studio/knobs.json', 'ship', 'the studio\'s knob list (names, ranges, help)'),
    ('tuning/track_shadows.txt', 'ship', 'the painted shadows on cars: three numbers'),
    ('tuning/bake/*.txt', 'ship', 'the bake looks\' settings per route (EA material names as keys); the bakes themselves are not made yet'),
    ('tuning/texture_pack_skip.txt', 'ship', 'name patterns the texture pack leaves alone (the pack is not made yet)'),
    ('tuning/car_angles.txt', 'ship', 'the photo mode\'s poses (NFS_CAR_POSES)'),
    ('tuning/car_angles.json', 'ship', 'what the poses are'),
    # the added cars (the cars step reads these): his numbers
    ('tuning/gt_fit.txt', 'ship', 'the added cars\' fit numbers'),
    ('tuning/badge_crops.json', 'ship', 'the badge boxes cut from GT4\'s logo sheets'),
    ('tuning/gt4_fills/*.txt', 'ship', 'hand fills of one GT4 car\'s textures (a recipe)'),
    # events
    ('event_editor/championship.txt', 'ship', 'events 1-32: only his changes; 33 on: his new events'),
    ('event_editor/hotpursuit.txt', 'ship', '(2026-12-23) the Hot Pursuit tree: his changes and new events'),
    # (2026-12-23) read by the game too: the speakers' zones (Speakers tab), the test maps' looks
    ('tuning/speakers/speaker_rules.json', 'ship', 'his speaker profiles (surround.rs: data/tuning/speakers/speaker_rules.json)'),
    ('tuning/speakers/*.png', 'ship', 'the Speakers tab\'s pictures of his layout (his drawings)'),
    ('tuning/test_maps/*/*.txt', 'ship', 'the test maps\' looks (test_maps.cpp: data/tuning/test_maps/<n>_<track>/)'),
    ('event_editor/saved/*', 'leave', 'dated copies of the events files (history)'),
    ('tuning/gt_fit.txt.before_*', 'leave', 'a dated copy (history)'),
    # never
    ('tuning/base_values.json', 'never', 'the game\'s own handling constants, written by the game (modern_mode.cpp)'),
    ('tuning/tweak_values.json', 'never', 'the game\'s own values beside his, written by the game'),
    ('rt_tune/current.txt', 'never', 'written by the game: the track being driven'),
    # leave out
    ('tuning/tweak_watch.txt', 'leave', 'a development list of memory addresses to watch'),
    ('tuning/studio/picked.txt', 'leave', 'the studio\'s last picked object (a development aid)'),
    ('tuning/race_*.txt', 'leave', 'quick-start races for testing (two are for the cut track 72)'),
    ('tuning/handling_saves/*', 'leave', 'dated copies of the handling file (history)'),
]


def _read(path):
    with open(path, 'rb') as f:
        return f.read()


def strip_comments(text):
    """A tuning file without its comments: '#' to the end of a line goes, lines left empty go (the game reads
    'key = value' lines and skips comments, so it reads the same settings)."""
    out = []
    for line in text.split('\n'):
        line = line.split('#', 1)[0].rstrip()
        if line:
            out.append(line)
    return '\n'.join(out) + '\n'


def env(cfg):
    """The launcher's environment for Modern mode (play-modern.sh): the two folders, relative to the start script's own
    folder (the user's folder can be moved)."""
    return [('NFS_MODE', 'modern'),
            ('NFS_DATA_DIR', '$OUT/data/'),
            ('NFS_EXPORTS_DIR', '$OUT/data/exports/'),
            ('NFS_RT_TUNE_DIR', '$OUT/data/rt_tune')]


def launcher_lines(cfg):
    """The lines build.LAUNCHER needs before its exec for Modern mode (proposed: a second start script)."""
    return ['export %s="${%s:-%s}"' % (k, k, v) for k, v in env(cfg)]


class ModernData(Step):
    """Copies the shipped Modern-mode data (tuning/, event_editor/) into <root>/Output/data. A file the user changed
    since the last copy is kept (the game's pages and panels write these files); setup.json-free: a file's copy is
    remembered beside it as <name>.shipped."""
    name = 'Put the Modern-mode settings in place'
    FOLDERS = ('tuning', 'event_editor')

    def run(self, cfg, log, progress, cancelled):
        src = shipped(cfg)
        if not os.path.isdir(src):
            raise errors.fail('M701', 'the setup has no data/modern folder')
        copied = kept = 0
        for folder in self.FOLDERS:
            base = os.path.join(src, folder)
            for dirpath, _dirs, files in os.walk(base):
                for name in sorted(files):
                    if cancelled():
                        raise StepError('S000')
                    rel = os.path.relpath(os.path.join(dirpath, name), src)
                    dest = os.path.join(data(cfg), rel)
                    mark = dest + '.shipped'
                    try:
                        os.makedirs(os.path.dirname(dest), exist_ok=True)
                        new = _read(os.path.join(dirpath, name))
                        if os.path.exists(dest) and os.path.exists(mark) and _read(dest) != _read(mark):
                            kept += 1                     # the user changed it: theirs stays
                            continue
                        for p in (dest, mark):
                            with open(p + '.tmp', 'wb') as f:
                                f.write(new)
                            os.replace(p + '.tmp', p)
                        copied += 1
                    except OSError as e:
                        raise errors.fail('M705', str(e))
        for p in (exports(cfg), cop_skins(cfg), os.path.join(data(cfg), 'rt_tune'), os.path.join(data(cfg), 'track_editor')):
            os.makedirs(p, exist_ok=True)
        log('Modern-mode settings: %d copied, %d of yours kept' % (copied, kept))
        progress(1.0)

    def done(self, cfg):
        return False


def stage(dev_data, out, log=print):
    """For the export (and the check here): the SHIP list's 'ship' / 'strip' files from the development data folder into
    out (the release's data/modern/). -> [(path, kind)]"""
    import fnmatch
    done = []
    for root, _d, files in os.walk(dev_data):
        for name in files:
            rel = os.path.relpath(os.path.join(root, name), dev_data).replace(os.sep, '/')
            kind = next((k for pat, k, _why in SHIP if fnmatch.fnmatch(rel, pat)), None)
            if kind not in ('ship', 'strip'):
                continue
            dest = os.path.join(out, rel)
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            if kind == 'strip':
                with open(os.path.join(root, name)) as f:
                    text = strip_comments(f.read())
                with open(dest, 'w') as f:
                    f.write(text)
            else:
                shutil.copyfile(os.path.join(root, name), dest)
            done.append((rel, kind))
    log('staged %d files' % len(done))
    return sorted(done)

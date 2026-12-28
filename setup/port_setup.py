#!/usr/bin/env python3
"""The setup: turns your own disc image into the PC game.

    python3 port_setup.py [--cli] [--root FOLDER]

The window by default; --cli (or no Tkinter on this computer) does the same in text.
"""
import argparse
import os
import sys
import threading

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from portsetup import core  # noqa: E402

TK_HELP = """The setup's window needs Tkinter, which this Python does not have. To install it:
  Debian / Ubuntu:  sudo apt install python3-tk
  Fedora:           sudo dnf install python3-tkinter
  Arch:             sudo pacman -S tk
  Windows / macOS:  the installer from python.org includes it.
Going on in text mode."""


YES = False   # --yes: every question answered yes (test runs)


def ask(question):
    if YES:
        print(question + ' [y/N] y (--yes)')
        return True
    try:
        return input(question + ' [y/N] ').strip().lower() in ('y', 'yes')
    except EOFError:
        return False


def ask_yes(question):
    """A question answered yes when only Enter is pressed (a box ticked by default)."""
    if YES:
        print(question + ' [Y/n] y (--yes)')
        return True
    try:
        return input(question + ' [Y/n] ').strip().lower() not in ('n', 'no')
    except EOFError:
        return True


def cli(root, source=None, iso_dir=None, ps5=False, ps5_only=False):
    from portsetup import gui, regions
    print('%s - Setup %s (text mode)' % (core.PROJECT_NAME, core.VERSION))
    print('This turns your own PS2 disc images into the PC game; nothing of the game is downloaded.')
    from portsetup import update
    new = update.newest()
    if new:
        print('A newer installer is out: %s (this is %s). Download: %s' % (new['name'], core.VERSION, new['download']))
    print('Folder: ' + root)
    made = core.make_folders(root)
    if made:
        print('Made the folders: ' + ', '.join(made))
    iso = iso_dir or os.path.join(root, 'ISO')   # (--iso: any folder, a network share too)
    discs_m = gui.load_module('discs')
    build_m = gui.load_module('build')
    if discs_m is None:
        print('Reading discs is not available yet.')
        return 1

    state = core.load_state(root)
    cfg = core.Config(root=root, source=source or core.default_source(), mode='modern', iso_dir=iso_dir or '',  # (ALPHA-0.1: Modern only)
                      jobs=state.get('jobs', gui.default_jobs()), ps5=bool(ps5 or state.get('ps5')))
    core.choose(cfg, 'ps5' if ps5_only else gui.target_from_state(state))   # (the PS5 package only: --ps5-only, or as last time)
    while True:
        cfg.discs = discs_m.scan_with_installed(iso, root)
        for line in discs_m.summary(cfg.discs):
            print('  ' + line)
        if gui.has_main_disc(cfg.discs):
            from portsetup.modern import cars as cars_m
            gone = cars_m.missing_discs(cfg) if cfg.mode == 'modern' else []
            if not gone:
                break
            print('Modern mode also needs: %s. Put them into %s' % ('; '.join(gone), iso))   # (the lead 2026-12-24)
        else:
            print('The game\'s disc image (%s) is needed. Put it (.iso) into %s' % (regions.ANY, iso))
        if YES:   # (2026-12-25, the Windows run: --yes answered "Check again?" yes for ever - nothing changes on its own: stop)
            print('Stopping: --yes cannot wait for the discs. Put them in and start again.')
            return 1
        if not ask('Check again?'):
            return 1
    if not cfg.target:
        print('No target can be built on this computer yet.')
        return 1
    core.save_state(root, cfg, {'jobs': cfg.jobs, 'built': False})
    if build_m is None:
        print('Building is not available yet.')
        return 1
    from portsetup import deps
    if not deps.ready(root):
        print('The build needs these downloads, into %s (they can be removed after the build):'
              % deps.tools_dir(root))
        for name, version, size, lic, _ in deps.items():
            print('  %-34s %-18s %8s  %s' % (name, version, size, lic))
        print('  %.1f GB in all. %s' % (deps.total_mb() / 1024, deps.LATER))
    what = 'the PS5 package only (with this %s\'s tools' % cfg.target if cfg.ps5_only else 'the game (target %s' % cfg.target
    if not ask('%s %s, Modern, %d jobs%s)?'
               % ('Build' if deps.ready(root) else 'Download them and build', what, cfg.jobs,
                  ', and the PS5 package' if cfg.ps5 else '')):
        return 0

    finished = threading.Event()
    result = {}

    def progress(i, n, name, f):
        sys.stdout.write('\r[%d/%d] %s %3d %%   ' % (i + 1, n, name, 100 * f))
        sys.stdout.flush()

    def log(line):
        sys.stdout.write('\r' + line + '\n')

    def done(ok, message):
        result.update(ok=ok, message=message)
        finished.set()

    _, cancel = core.run_steps(cfg, build_m.steps(cfg), log, progress, done)
    try:
        while not finished.wait(0.2):
            pass
    except KeyboardInterrupt:
        print('\nStopping at the next safe point...')
        cancel()
        finished.wait()
    print('\n' + result.get('message', ''))
    log = core.latest_log(root)
    if log and not result.get('ok'):
        print('If you ask for help, share this log file: ' + log)
    core.save_state(root, cfg, {'jobs': cfg.jobs, 'built': result.get('ok', False),
                                'result': result.get('message', '')})
    if result.get('ok'):
        pkg = gui.ps5_package(cfg)
        if cfg.ps5_only:   # (the PS5 package only: the package alone)
            print('The PS5 package: ' + (pkg or '(not found; run the setup again)'))
            return 0 if pkg else 1
        # (item 7, the lead 2026-12-24) the game's folder, and the desktop shortcut (yes unless answered no)
        print('The game is in: ' + gui.game_folder(cfg.output))
        print('Play with: ' + (gui.play_command(cfg.output) or '(the game was not installed)'))
        if gui.play_command(cfg.output) and ask_yes('Create a desktop shortcut?'):
            try:
                for p in build_m.desktop_shortcut(cfg):
                    print('The shortcut: ' + p)
            except OSError as e:
                print('The desktop shortcut could not be made: %s' % e)
        print('Do not share the game folder or the Output folder: they hold your game.')
        if pkg:
            print('The PS5 package: ' + pkg)
    return 0 if result.get('ok') else 1


def main():
    ap = argparse.ArgumentParser(description=core.PROJECT_NAME + ' setup')
    ap.add_argument('--cli', action='store_true', help='text mode, no window')
    ap.add_argument('--ps5', action='store_true', help='also make the PS5 package after the game (needs the PS5 kit)')
    ap.add_argument('--ps5-only', action='store_true', help='only the PS5 package, no PC game (needs the PS5 kit)')
    ap.add_argument('--iso', help='the folder with the disc images (default: <folder>/ISO; a network share is fine)')
    ap.add_argument('--source', help='the source tree to build (test runs; default: the release\'s own)')
    ap.add_argument('--yes', action='store_true', help='text mode, every question answered yes (test runs)')
    ap.add_argument('--demo', action='store_true', help='the window with simulated downloads and build (nothing is downloaded or built)')
    ap.add_argument('--root', default=core.last_root(os.path.join(HERE, core.DEFAULT_FOLDER)), help='the folder for ISO/, Mods/, Output/')
    a = ap.parse_args()
    if not core.python_ok():
        print('The setup needs Python 3.10 or newer.')
        return 1
    root = os.path.abspath(os.path.expanduser(a.root))
    global YES
    YES = a.yes
    if a.yes:
        a.cli = True
    if a.cli and (sys.stdout is None or sys.stderr is None):   # (packaged as a window program: no console) the text into a file
        os.makedirs(root, exist_ok=True)
        f = open(os.path.join(root, 'setup_text.txt'), 'a', buffering=1, encoding='utf-8', errors='replace')
        sys.stdout = sys.stderr = f
    if not a.cli:
        try:
            import tkinter  # noqa: F401
        except ImportError:
            print(TK_HELP)
            a.cli = True
    if a.cli:
        return cli(root, os.path.abspath(a.source) if a.source else None, a.iso, a.ps5, a.ps5_only)
    try:
        from portsetup import gui
        gui.main(root, demo=a.demo)
    except Exception as e:  # no display, for example
        if type(e).__name__ != 'TclError':
            raise
        print('The window could not open (%s). Going on in text mode.' % e)
        return cli(root)
    return 0


if __name__ == '__main__':
    if sys.argv[1:2] == ['--python']:     # (packaged: the source tree's scripts run through the setup itself, core.PY)
        sys.exit(core.run_python(sys.argv[2:]))
    # (2026-12-24, the laptop: gt4_import starts gt4_specdb.py with sys.executable - packaged that is THIS program, which then
    # ran the setup instead of the script: "no model code") called as Python is, it is Python: a .py file, or -m / -c / -u /
    # -B / -I / -W ... first (2026-12-25: -W, fsr_to_gtcar.py)
    if core.FROZEN and len(sys.argv) > 1 and (sys.argv[1].lower().endswith('.py') or sys.argv[1] in ('-m', '-c', '-u', '-B', '-I', '-W', '-X', '-O', '-OO', '-E', '-s', '-S')):
        sys.exit(core.run_python(sys.argv[1:]))
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print('\nStopped.')
        sys.exit(1)
    except Exception:  # (2026-12-24: packaged, an unhandled error is a message box that waits for a click: printed instead)
        import traceback
        traceback.print_exc()
        sys.exit(1)

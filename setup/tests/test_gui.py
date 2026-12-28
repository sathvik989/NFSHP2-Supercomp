"""Tests for the setup's window: the screen logic without a display, then the real window when one is there.

The window test opens the window for a few seconds (it closes itself) and runs two fake steps that sleep and
log; it never builds or starts the game. Set PORT_SETUP_NO_WINDOW=1 to skip it.
"""
import json
import os
import sys
import tempfile
import time
import unittest
from collections import namedtuple
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from portsetup import core, gui  # noqa: E402

# the tests must not change the folder remembered for the real setup
core.LAST_FOLDER = os.path.join(tempfile.mkdtemp(), 'last_folder.txt')


def disc(key='main', known=True):
    return core.Disc(key=key, title='Disc ' + key, path='/x/%s.iso' % key, boot='SLUS_000.00', sha1='0' * 40,
                     known=known, message='OK' if known else 'not this version', used_for='the game (required)')


class FakeStep(core.Step):
    def __init__(self, name):
        self.name = name

    def run(self, cfg, log, progress, cancelled):
        for i in range(5):
            if cancelled():
                raise core.StepError('S000')
            log('%s: part %d' % (self.name, i))
            progress((i + 1) / 5)
            time.sleep(0.05)


class Logic(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = os.path.join(self.tmp.name, 'PortSetup')

    def tearDown(self):
        self.tmp.cleanup()

    def test_first_screen(self):
        self.assertEqual(gui.first_screen({}, self.root), 'welcome')
        core.make_folders(self.root)
        self.assertEqual(gui.first_screen({}, self.root), 'discs')
        state = {'discs': [vars(disc())]}
        self.assertEqual(gui.first_screen(state, self.root), 'options')
        self.assertEqual(gui.first_screen(dict(state, built=True), self.root), 'done')
        self.assertEqual(gui.first_screen({'discs': [vars(disc(known=False))]}, self.root), 'discs')

    def test_state_round_trip(self):
        core.make_folders(self.root)
        cfg = core.Config(root=self.root, source='.', discs=[disc()])
        core.save_state(self.root, cfg, {'built': False})
        self.assertEqual(gui.first_screen(core.load_state(self.root), self.root), 'options')

    def test_refresh_discs(self):
        """(issue 14) an update shows what is in the ISO folder now, not the list the setup before it saved."""
        core.make_folders(self.root)
        old = core.Disc('unknown', 'x.bin', os.path.join(self.root, 'ISO', 'x.bin'), '', '', False, 'this format is not read yet', '')
        cfg = core.Config(root=self.root, source='.', discs=[old])
        with mock.patch('portsetup.discs.scan_with_installed', lambda folder, root: [disc()]):
            gui.refresh_discs(cfg)
            self.assertTrue(cfg.discs[0].known)
            cfg.discs, cfg.iso_dir = [old], os.path.join(self.root, 'a share that is off')
            gui.refresh_discs(cfg)
            self.assertEqual(cfg.discs, [old])          # (not readable now: kept)
            cfg.discs, cfg.iso_dir = [], ''
            gui.refresh_discs(cfg)
            self.assertEqual(cfg.discs, [])             # (nothing checked yet: the player presses Check)

    def test_can_next(self):
        self.assertFalse(gui.can_next('welcome', self.root, [])[0])
        core.make_folders(self.root)
        self.assertTrue(gui.can_next('welcome', self.root, [])[0])
        self.assertFalse(gui.can_next('discs', self.root, [disc('cars_1')])[0])
        self.assertFalse(gui.can_next('discs', self.root, [disc(known=False)])[0])
        self.assertTrue(gui.can_next('discs', self.root, [disc()])[0])
        ok, why = gui.can_next('discs', self.root, [disc()], missing=['disc SLES-53639'])
        self.assertFalse(ok)
        self.assertIn('disc SLES-53639', why)
        self.assertTrue(gui.can_next('options', self.root, [], target='linux')[0])
        self.assertFalse(gui.can_next('options', self.root, [], target='')[0])
        self.assertFalse(gui.can_next('build', self.root, [], building=True, built=False)[0])
        self.assertTrue(gui.can_next('build', self.root, [], built=True)[0])

    def test_targets(self):
        rows = gui.target_list()
        self.assertEqual([r[0] for r in rows], ['linux', 'windows', 'macos', 'ps5'])   # (2026-12-24: the PS5 package only too)
        for k, _, ok, why in rows:
            self.assertEqual((ok, why), core.can_build(k))
            if not ok:
                self.assertTrue(why)
        here = core.this_system()
        self.assertEqual(gui.first_allowed_target(here), here)
        self.assertEqual(gui.first_allowed_target('ps5'), 'ps5')   # (on every system: the kit's steps)
        self.assertTrue(core.can_build('ps5')[0])
        self.assertEqual(gui.target_from_state({'target': 'ps5'}), 'ps5')   # (an older setup's PS5 target: the package only)
        self.assertEqual(gui.target_from_state({'target': here, 'ps5_only': True}), 'ps5')
        self.assertEqual(gui.target_from_state({'target': here}), here)

    def test_choose_ps5(self):
        here = core.this_system()
        c = core.Config(root=self.root, source='/src', target=here, ps5=True)
        core.choose(c, 'ps5')
        self.assertEqual((c.target, c.ps5_only, c.ps5), (here, True, False))   # (this system's tools; the box off)
        self.assertEqual(core.choice(c), 'ps5')
        core.make_folders(self.root)
        core.save_state(self.root, c)
        self.assertTrue(core.load_state(self.root)['ps5_only'])
        core.choose(c, here)
        self.assertEqual((c.target, c.ps5_only, core.choice(c)), (here, False, here))

    def test_jobs(self):
        self.assertEqual(gui.default_jobs(16), 4)
        self.assertEqual(gui.default_jobs(2), 2)

    def test_disc_rows(self):
        rows = gui.disc_rows([])
        self.assertEqual(rows[0][1], 'not found')
        rows = gui.disc_rows([disc(), disc('cars_1'), disc('unknown', known=False)])
        self.assertEqual(len(rows), 3)
        self.assertEqual(rows[0][1], 'found')
        self.assertEqual(rows[1][2], 'Modern mode (needed)')
        self.assertEqual(rows[2][2], 'not used')

    def test_download_list(self):
        from portsetup import deps, download, libs, sysroot
        rows = deps.items()
        self.assertEqual(len(rows), len(download.items('linux')) + len(sysroot.ITEMS) + len(libs.HEADERS))
        self.assertIn('LLVM / Clang', [r[0] for r in rows])
        self.assertTrue(all(len(r) == 5 and r[2].endswith(('MB', 'KB')) and r[3] for r in rows))
        self.assertGreater(deps.total_mb(), 2000)
        self.assertEqual(deps.size_text(9790), '10 KB')
        self.assertEqual(deps.size_text(2019005384), '1925 MB')
        self.assertFalse(deps.ready(self.root))
        os.makedirs(deps.tools_dir(self.root))
        deps.mark_ready(self.root)
        self.assertTrue(deps.ready(self.root))
        self.assertFalse(deps.ready(self.root, demo=True))
        deps.remove_tools(self.root)
        self.assertFalse(os.path.exists(deps.tools_dir(self.root)))

    def test_play_command(self):
        core.make_folders(self.root)
        out = os.path.join(self.root, 'Output')
        self.assertIsNone(gui.play_command(out))
        open(os.path.join(out, 'play.sh'), 'w').close()           # (the Output folder's start script: not the game)
        self.assertIsNone(gui.play_command(out))
        g = gui.game_folder(out)
        os.makedirs(g)
        self.assertEqual(g, os.path.join(self.root, 'Need For Speed Hot Pursuit 2'))
        open(os.path.join(g, 'play.sh'), 'w').close()             # (an older install's start file: not the game)
        self.assertIsNone(gui.play_command(out))
        open(os.path.join(g, 'Need For Speed Hot Pursuit 2.exe'), 'w').close()
        self.assertEqual(gui.play_command(out, 'windows'), os.path.join(g, 'Need For Speed Hot Pursuit 2.exe'))
        open(os.path.join(g, 'Need For Speed Hot Pursuit 2'), 'w').close()
        self.assertEqual(gui.play_command(out, 'linux'), os.path.join(g, 'Need For Speed Hot Pursuit 2'))
        os.makedirs(os.path.join(g, 'Need For Speed Hot Pursuit 2.app'))
        self.assertEqual(gui.play_command(out, 'macos'), os.path.join(g, 'Need For Speed Hot Pursuit 2.app'))


def have_display():
    if os.environ.get('PORT_SETUP_NO_WINDOW'):
        return False
    try:
        import tkinter
    except ImportError:
        return False
    if sys.platform.startswith('linux') and not (os.environ.get('DISPLAY') or os.environ.get('WAYLAND_DISPLAY')):
        return False
    try:
        tkinter.Tk().destroy()
        return True
    except tkinter.TclError:
        return False


@unittest.skipUnless(have_display(), 'no display')
class Window(unittest.TestCase):
    def setUp(self):                # (a pretend drive with room: the tests' temporary folder is often a small one)
        room = mock.patch.object(core.shutil, 'disk_usage', lambda path: namedtuple('usage', 'total used free')(2 ** 40, 0, 2 ** 39))
        room.start()
        self.addCleanup(room.stop)

    def test_all_screens(self):
        import tkinter
        with tempfile.TemporaryDirectory() as tmp:
            root = os.path.join(tmp, 'PortSetup')
            app = gui.App(tkinter, root, source=tmp,
                          steps_factory=lambda cfg: [FakeStep('First fake step'), FakeStep('Second fake step')],
                          auto_close_ms=20000, demo=True)
            pump = lambda: app.win.update()
            pump()
            self.assertEqual(app.screen, 'welcome')
            self.assertEqual(str(app.next_b['state']), 'disabled')
            app.make()
            app.next()
            self.assertEqual(app.screen, 'discs')
            app.scan()                        # the real reader if it is there, on an empty ISO folder
            self.assertEqual(str(app.next_b['state']), 'disabled')
            app.cfg.discs = [disc()]
            app.fill_table()
            app.update_buttons()
            self.assertEqual(str(app.next_b['state']), 'disabled')   # Modern: the car discs too (2026-12-24)
            self.assertIn('Modern mode also needs', app.why['text'])
            app.missing_car_discs = lambda: ()                        # (as with every car disc there)
            app.update_buttons()
            app.win.event_generate('<Return>')
            pump()
            if app.screen == 'discs':         # the key did not reach the window (no focus): the button then
                app.next()
            self.assertEqual(app.screen, 'options')
            self.assertFalse(app.cfg.ps5)
            app.target_v.set('ps5')           # (2026-12-24) the PS5 package only: the box off and greyed out
            app.ps5_v.set(True)
            app.set_options()
            self.assertTrue(app.cfg.ps5_only)
            self.assertFalse(app.cfg.ps5)
            self.assertFalse(app.ps5_v.get())
            self.assertIn('disabled', str(app.ps5_box['state']))
            self.assertEqual(app.cfg.target, core.this_system())
            app.target_v.set(core.this_system())
            app.set_options()
            self.assertFalse(app.cfg.ps5_only)
            self.assertNotIn('disabled', str(app.ps5_box['state']))
            app.ps5_v.set(True)               # the PS5 package box
            app.set_options()
            self.assertTrue(app.cfg.ps5)
            app.next()
            self.assertEqual(app.screen, 'downloads')
            self.assertEqual(str(app.next_b['state']), 'disabled')
            app.download()                    # the demo download: waits only, writes Tools/ready.txt
            t = time.time()
            while app.building and time.time() - t < 20:
                pump()
                time.sleep(0.02)
            pump()
            self.assertTrue(app.deps.ready(root, True))
            self.assertFalse(app.deps.ready(root))         # the demo's marker is not the real one
            app.next()
            self.assertEqual(app.screen, 'build')
            if not app.cfg.target:
                self.skipTest('no target on this system')
            app.start()
            t = time.time()
            while app.building and time.time() - t < 10:
                pump()
                time.sleep(0.02)
            pump()
            self.assertTrue(app.built, app.step_l['text'])
            self.assertIn('Second fake step: part 4', app.log_t.get('1.0', 'end'))
            app.next()
            self.assertEqual(app.screen, 'done')
            buttons = [w.cget('text') for row in app.body.winfo_children() for w in [row] + row.winfo_children()
                       if w.winfo_class() in ('TButton', 'TCheckbutton')]
            self.assertIn('Open the game folder', buttons)           # (item 7: the game's folder, not Output)
            self.assertNotIn('Open the Output folder', buttons)
            self.assertIn('Create a desktop shortcut', buttons)
            self.assertTrue(app.shortcut_v.get())                    # (ticked by default)
            app.play()                        # no game installed in the fake Output: only a message
            self.assertIn('not installed', app.play_l['text'])
            self.assertTrue(core.load_state(root).get('built'))
            self.assertTrue(core.load_state(root).get('ps5'))
            app.win.destroy()

            from portsetup import ps5kit
            open(os.path.join(root, ps5kit.PKG_NAME), 'wb').close()      # (as MakePackage leaves it)
            app = gui.App(tkinter, root, source=tmp, auto_close_ms=20000, demo=True)   # opens where it left off
            app.win.update()
            self.assertEqual(app.screen, 'done')
            self.assertTrue(app.cfg.ps5)
            texts = [w.cget('text') for w in app.body.winfo_children() if w.winfo_class() == 'TLabelframe']
            self.assertIn('PS5', texts)
            app.win.destroy()

            state = core.load_state(root)    # the PS5 package only: the finish page names the package alone
            state['ps5_only'] = True
            with open(os.path.join(root, 'setup.json'), 'w') as f:
                json.dump(state, f)
            app = gui.App(tkinter, root, source=tmp, auto_close_ms=20000, demo=True)
            app.win.update()
            self.assertEqual(app.screen, 'done')
            self.assertTrue(app.cfg.ps5_only)
            buttons = [w.cget('text') for w in app.body.winfo_children() if w.winfo_class() in ('TButton', 'TCheckbutton')]
            self.assertIn('Show the PS5 package', buttons)
            self.assertNotIn('Play', buttons)
            self.assertNotIn('Create a desktop shortcut', buttons)
            app.win.destroy()

    def test_stop(self):
        import tkinter
        with tempfile.TemporaryDirectory() as tmp:
            root = os.path.join(tmp, 'PortSetup')
            core.make_folders(root)
            app = gui.App(tkinter, root, source=tmp, steps_factory=lambda cfg: [FakeStep('Slow')] * 20,
                          auto_close_ms=20000)
            app.show('build')
            if not app.cfg.target:
                app.win.destroy()
                self.skipTest('no target on this system')
            app.start()
            app.win.update()
            time.sleep(0.1)
            app.stop()
            t = time.time()
            while app.building and time.time() - t < 10:
                app.win.update()
                time.sleep(0.02)
            self.assertFalse(app.built)
            self.assertTrue(app.step_l['text'].startswith('Stopped (S000)'), app.step_l['text'])
            app.win.destroy()


if __name__ == '__main__':
    unittest.main()

"""(2026-12-23) Modern mode's steps on every Build page and the installed game folder (build.InstallGame)."""
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from portsetup import build, core  # noqa: E402


class ModernOnTheBuildPage(unittest.TestCase):
    def test_between_translation_and_game(self):
        for target in build.MODERN_TARGETS:
            c = core.Config(root='/r', source='/src', target=target, mode='modern')
            c.mac_arch = 'arm64'
            names = [type(s).__name__ for s in build.build_steps(c)]
            self.assertLess(names.index('Translate'), names.index('Tables'), target)
            self.assertLess(names.index('ModernData'), names.index('BuildGame'), target)
            for n in ('CarData', 'PoliceSkins', 'TrackBuild', 'ModernData'):
                self.assertIn(n, names, target)
            self.assertEqual(names[-1], 'InstallGame', target)

    def test_original_has_none(self):
        c = core.Config(root='/r', source='/src', target='linux', mode='original')
        self.assertNotIn('Tables', [type(s).__name__ for s in build.build_steps(c)])

    def test_release_flag(self):
        c = core.Config(root='/r', source='/src', target='linux')
        old = os.environ.pop('PORT_SETUP_DEV_BUILD', None)
        try:
            self.assertIn('-DNFS_RELEASE_BUILD=1', build.game_tables_flag(c))
            os.environ['PORT_SETUP_DEV_BUILD'] = '1'
            self.assertNotIn('NFS_RELEASE_BUILD', build.game_tables_flag(c))
        finally:
            os.environ.pop('PORT_SETUP_DEV_BUILD', None)
            if old is not None:
                os.environ['PORT_SETUP_DEV_BUILD'] = old


def fake_install(d, target):
    """A built game in Output (the program, a library) and the disc, as InstallGame finds them."""
    c = core.Config(root=d, source=d, target=target)
    game = os.path.join(d, 'Output', 'build', 'game')
    os.makedirs(game)
    exe = 'ps2run.exe' if target == 'windows' else 'ps2run'
    with open(os.path.join(game, exe), 'w') as f:
        f.write('program')
    open(os.path.join(game, 'SDL2.dll' if target == 'windows' else 'libMoltenVK.dylib'), 'w').close()
    os.makedirs(os.path.join(d, 'Output', 'game', 'disc'))
    open(os.path.join(d, 'Output', 'game', 'disc', 'SLUS_203.62'), 'w').close()
    iso = os.path.join(d, 'hp2.iso')
    with open(iso, 'wb') as f:
        f.write(b'disc')
    c.discs = [core.Disc('main', 'hp2', iso, 'SLUS_203.62', '', True, '', '')]
    os.makedirs(os.path.join(d, 'resources', 'icon'))
    for n in ('nfshp2.ico', 'nfshp2.icns', 'nfshp2_512.png'):
        open(os.path.join(d, 'resources', 'icon', n), 'w').close()
    return c


class Program(unittest.TestCase):
    """(item 3, the lead 2026-12-24) the game folder starts from the program named as the game, no start scripts."""

    def install(self, d, target):
        from unittest import mock
        c = fake_install(d, target)
        g = build.game_folder(c)
        os.makedirs(g)
        for old in ('play.sh', 'Play.bat', 'Play.command', 'ps2run', build.GAME_NAME + '.lnk'):   # (an earlier install's)
            open(os.path.join(g, old), 'w').close()
        with mock.patch.object(build.subprocess, 'run', lambda *a, **k: None):   # (no codesign / powershell here)
            build.InstallGame().run(c, lambda line: None, lambda f: None, lambda: False)
        return c, g

    def test_each_target(self):
        import tempfile
        for target, name in (('linux', 'Need For Speed Hot Pursuit 2'), ('windows', 'Need For Speed Hot Pursuit 2.exe'),
                             ('macos', 'Need For Speed Hot Pursuit 2.app')):
            with tempfile.TemporaryDirectory() as d:
                c, g = self.install(d, target)
                self.assertEqual(build.program(c), os.path.join(g, name), target)
                left = set(os.listdir(g))
                for old in build.OLD_START_FILES:
                    self.assertNotIn(old, left, target)
                self.assertTrue({'disc', 'data', 'Saves', 'MP3', name} <= left, (target, left))
                self.assertTrue(os.path.isfile(os.path.join(g, 'disc', 'hp2.iso')))
                if target == 'macos':
                    app = os.path.join(g, name, 'Contents')
                    with open(os.path.join(app, 'MacOS', build.GAME_NAME)) as f:
                        self.assertEqual(f.read(), 'program')
                    self.assertTrue(os.path.isfile(os.path.join(app, 'MacOS', 'libMoltenVK.dylib')))   # (@executable_path)
                    self.assertTrue(os.path.isfile(os.path.join(app, 'Resources', 'nfshp2.icns')))
                    with open(os.path.join(app, 'Info.plist')) as f:
                        plist = f.read()
                    self.assertIn('<string>%s</string>' % build.GAME_NAME, plist)
                    self.assertIn('<key>CFBundleName</key>\n\t<string>Need For Speed Hot Pursuit 2</string>', plist)
                    self.assertNotIn('libMoltenVK.dylib', left)
                else:
                    with open(os.path.join(g, name)) as f:
                        self.assertEqual(f.read(), 'program')
                if target == 'windows':
                    self.assertIn('SDL2.dll', left)
                if target == 'linux':
                    with open(os.path.join(g, build.GAME_NAME + '.desktop')) as f:
                        entry = f.read()
                    self.assertIn('Exec="%s"' % os.path.join(g, name), entry)
                    self.assertIn(os.path.join(g, 'data', 'nfshp2_512.png'), entry)
        self.assertEqual(build.GAME_FOLDER, 'Need For Speed Hot Pursuit 2')

    def test_desktop_shortcut_linux(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            c, g = self.install(d, 'linux')
            home = os.path.join(d, 'home')
            made = build.desktop_shortcut(c, home=home)
            self.assertEqual(made, [os.path.join(home, 'Desktop', build.GAME_NAME + '.desktop'),
                                    os.path.join(home, '.local', 'share', 'applications', 'nfshp2-port.desktop')])
            for p in made:
                with open(p) as f:
                    self.assertIn('Exec="%s"' % build.program(c), f.read())
                self.assertTrue(os.access(p, os.X_OK))

    def test_desktop_shortcut_mac(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            c, g = self.install(d, 'macos')
            home = os.path.join(d, 'home')
            made = build.desktop_shortcut(c, home=home)
            self.assertEqual(os.readlink(made[0]), build.program(c))
            self.assertEqual(build.desktop_shortcut(c, home=home), made)   # (made again: replaced)

    def test_desktop_shortcut_windows(self):
        import tempfile
        from unittest import mock
        with tempfile.TemporaryDirectory() as d:
            c, g = self.install(d, 'windows')
            seen = {}

            def run(cmd, **k):
                seen['cmd'] = cmd
                return mock.Mock(stdout='C:\\Users\\p\\Desktop\\%s.lnk\n' % build.GAME_NAME)
            with mock.patch.object(build.subprocess, 'run', run):
                made = build.desktop_shortcut(c)
            self.assertTrue(made[0].endswith(build.GAME_NAME + '.lnk'))
            ps = seen['cmd'][-1]
            self.assertIn("GetFolderPath('Desktop')", ps)
            self.assertIn(build.program(c).replace("'", "''"), ps)
            self.assertIn(os.path.join(g, 'data', 'nfshp2.ico'), ps)
            with mock.patch.object(build.subprocess, 'run', lambda *a, **k: mock.Mock(stdout='')):   # (Wine: a stub)
                made = build.desktop_shortcut(c, home=os.path.join(d, 'home'))
            self.assertEqual(made, [os.path.join(d, 'home', 'Desktop', build.GAME_NAME + '.lnk')])
            with open(made[0], 'rb') as f:
                lnk = f.read()
            self.assertEqual(lnk[:4], b'\x4c\0\0\0')
            self.assertEqual(lnk[4:20], bytes.fromhex('0114020000000000c000000000000046'))
            self.assertIn(build.program(c).encode('utf-16-le'), lnk)
            self.assertIn(os.path.join(g, 'data', 'nfshp2.ico').encode('utf-16-le'), lnk)
            self.assertTrue(lnk.endswith(b'\0\0\0\0'))

    def test_no_shortcut_before_install(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            c = fake_install(d, 'linux')
            with self.assertRaises(OSError):
                build.desktop_shortcut(c, home=os.path.join(d, 'home'))


class IsoFolder(unittest.TestCase):
    def test_default_and_chosen(self):
        c = core.Config(root='/r', source='/src')
        self.assertEqual(c.iso_folder(), os.path.join('/r', 'ISO'))
        c.iso_dir = '//NAS/games/ISOs'
        self.assertEqual(c.iso_folder(), '//NAS/games/ISOs')

    def test_kept_in_the_state(self):
        with tempfile.TemporaryDirectory() as d:
            c = core.Config(root=d, source='/src', iso_dir='/Volumes/NAS/ISOs')
            core.save_state(d, c)
            self.assertEqual(core.load_state(d).get('iso_dir'), '/Volumes/NAS/ISOs')

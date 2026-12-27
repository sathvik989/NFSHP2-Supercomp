# PyInstaller's recipe for the setup (the lead 2026-12-23: one installer per system, no Python needed by the player).
#   pyinstaller --noconfirm --distpath <out> --workpath <work> Setup.spec       (run on the system it is for; Windows: under Wine)
# One folder (Setup/Setup.exe + _internal/): the source tree goes beside it as source/ (core.default_source) until the setup
# downloads the release's source archive. Every portsetup module is taken (gui.load_module imports some by name), with the
# data files the Modern builders read.
import os
from PyInstaller.utils.hooks import collect_submodules

HERE = os.path.abspath(SPECPATH)
datas = []
for d, _, files in os.walk(os.path.join(HERE, 'portsetup')):
    for f in files:
        if f.endswith(('.tsv', '.json', '.in', '.pem')):  # (.pem: cacert.pem, download.py's own certificate list)
            rel = os.path.relpath(d, HERE)
            datas.append((os.path.join(d, f), rel))

# (2026-12-24, the laptop: Pillow stopped on "No module named '__future__'") the car and track scripts run inside this
# program's Python (core.run_python): it carries Python's WHOLE standard library, not only what the setup itself imports.
# What a system does not have (posix-only modules on Windows ...) PyInstaller notes and leaves out.
import sys as _sys
STDLIB = sorted(m for m in _sys.stdlib_module_names
                if m not in ('antigravity', 'this', 'idlelib', 'turtledemo', 'test', 'lib2to3', 'ensurepip', 'pydoc_data'))
a = Analysis([os.path.join(HERE, 'port_setup.py')], pathex=[HERE], datas=datas,
             hiddenimports=collect_submodules('portsetup') + STDLIB, excludes=['numpy', 'PIL'])
pyz = PYZ(a.pure)
# (2026-12-24) Python's string hashing fixed: a packaged Python ignores PYTHONHASHSEED, and the car scripts it runs in-process
# made the Corvette ZR-1's body in a per-run order without one seed (the clean-room run, 2026-12-23)
# (2026-12-26) on a Mac for both kinds of chip (universal2: python.org's Python is both): an arm64-only app is refused on an Intel
# Mac ("bad CPU type", the lead's Intel Mac test)
import sys as _sys
exe = EXE(pyz, a.scripts, [('hash_seed=0', None, 'OPTION')], exclude_binaries=True, name='Setup', console=False,
          target_arch='universal2' if _sys.platform == 'darwin' else None)
coll = COLLECT(exe, a.binaries, a.datas, name='Setup')
# (2026-12-23) on a Mac: the folder as an app (Setup.app); make_mac_dmg.sh puts it in a disk image
import sys
if sys.platform == 'darwin':
    app = BUNDLE(coll, name='NFSHP2 Setup.app', bundle_identifier=None,
                 info_plist={'CFBundleShortVersionString': '0.1', 'NSHighResolutionCapable': True})

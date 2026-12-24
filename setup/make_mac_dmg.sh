#!/bin/sh
# The Mac installer (2026-12-23): run on a Mac, in this folder (setup/). Needs Python 3.12 from python.org (its Tkinter) with
# PyInstaller 6.17.0 (python3 -m pip install pyinstaller==6.17.0). Makes dist/NFSHP2 Setup.app and dist/NFSHP2-Setup.dmg
# (the app with its "source" folder inside, until the setup downloads the release's source itself: SOURCE=<exported tree>).
set -e
cd "$(dirname "$0")"
python3 -m PyInstaller --noconfirm --distpath dist --workpath build Setup.spec
STAGE="$(mktemp -d)"
cp -R "dist/NFSHP2 Setup.app" "$STAGE/"
# the source INSIDE the app (portsetup/core.py default_source: beside it is lost to App Translocation on a downloaded .dmg)
if [ -n "$SOURCE" ]; then rsync -a --exclude dist --exclude build --exclude __pycache__ "$SOURCE/" "$STAGE/NFSHP2 Setup.app/Contents/Resources/source/"; fi
# signed again (ad hoc, as PyInstaller did): files added inside a signed app break its seal - a downloaded copy is then "damaged"
codesign --force --deep --sign - "$STAGE/NFSHP2 Setup.app"
codesign --verify --deep --strict "$STAGE/NFSHP2 Setup.app" && echo "the app's signature: valid"
ln -s /Applications "$STAGE/Applications"
hdiutil create -volname "NFSHP2 Setup" -srcfolder "$STAGE" -ov -format UDZO "dist/NFSHP2-Setup.dmg"
echo "made dist/NFSHP2-Setup.dmg"

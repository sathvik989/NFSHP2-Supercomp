#!/bin/sh
# The Mac installer (2026-12-23): run on a Mac, in this folder (setup/). Needs Python 3.12 from python.org (its Tkinter) with
# PyInstaller 6.17.0 (python3 -m pip install pyinstaller==6.17.0). Makes dist/NFSHP2 Setup.app and dist/NFSHP2-Setup.dmg
# (the app and a "source" folder beside it until the setup downloads the release's source itself: SOURCE=<exported tree>).
set -e
cd "$(dirname "$0")"
python3 -m PyInstaller --noconfirm --distpath dist --workpath build Setup.spec
STAGE="$(mktemp -d)"
cp -R "dist/NFSHP2 Setup.app" "$STAGE/"
if [ -n "$SOURCE" ]; then cp -R "$SOURCE" "$STAGE/source"; fi
ln -s /Applications "$STAGE/Applications"
hdiutil create -volname "NFSHP2 Setup" -srcfolder "$STAGE" -ov -format UDZO "dist/NFSHP2-Setup.dmg"
echo "made dist/NFSHP2-Setup.dmg"

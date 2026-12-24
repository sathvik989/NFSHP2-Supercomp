#!/bin/sh
# The Windows installer (2026-12-25), made on Linux: PyInstaller 6.17.0 in Python 3.12.10 for Windows, inside a Wine prefix of its
# own (WINE_PREFIX, default ~/winport/setup_build/pfx: C:\Py312), run by GE-Proton's Wine (WINE, default GE-Proton11-11's).
# Makes dist/NFSHP2-Setup-Windows/ (Setup.exe, _internal, and the source tree beside it as source/: core.default_source) and
# dist/NFSHP2-Setup-Windows.zip. SOURCE=<exported tree> (the GitHub repository's files).
set -e
cd "$(dirname "$0")"
[ -n "$SOURCE" ] || { echo "SOURCE=<the exported tree> is needed"; exit 1; }
WINE="${WINE:-$HOME/.local/share/Steam/compatibilitytools.d/GE-Proton11-11-x86_64/files/bin/wine}"
export WINEPREFIX="${WINE_PREFIX:-$HOME/winport/setup_build/pfx}" WINEDEBUG=-all
HERE="$(pwd)"
"$WINE" 'C:\Py312\python.exe' -m PyInstaller --noconfirm --distpath "Z:$HERE/dist" --workpath "Z:$HERE/build" "Z:$HERE/Setup.spec"
OUT=dist/NFSHP2-Setup-Windows
mkdir -p "$OUT"
cp -R dist/Setup/. "$OUT/"
rsync -a --exclude dist --exclude build --exclude __pycache__ "$SOURCE/" "$OUT/source/"
(cd dist && zip -qr -FS -X NFSHP2-Setup-Windows.zip NFSHP2-Setup-Windows)   # (-FS: the zip made to match the folder)
echo "made dist/NFSHP2-Setup-Windows.zip"

#!/bin/sh
# The Linux installer (2026-12-25): run on Linux, in this folder (setup/). Needs PyInstaller 6.17.0 (PYTHONPATH may point at a
# folder holding it) and appimagetool (APPIMAGETOOL=<its path>). Makes dist/NFSHP2-Setup-x86_64.AppImage: the setup program
# (PyInstaller's one folder) with the source tree inside it, beside the program as source/ (core.default_source; at a run's
# start core.settle_source copies it into the setup folder's Output/source: an AppImage runs from a read-only mount at a new
# path at every start). SOURCE=<exported tree>.
set -e
cd "$(dirname "$0")"
[ -n "$SOURCE" ] || { echo "SOURCE=<the exported tree> is needed"; exit 1; }
TOOL="${APPIMAGETOOL:-appimagetool}"
# (2026-12-27, LINUX_OLD_GLIBC_PLAN.md) PYTHON=<a python-build-standalone 3.12>: PyInstaller copies the Python's libraries in, so a
# new system's Python (Ubuntu 26.04's 3.14: glibc 2.38 - 2.42) made an installer that quit on Ubuntu 22.04 / 24.04. The standalone
# one needs glibc 2.17, like Windows' and the Mac's installers it is a 3.12. MAX_GLIBC: the newest glibc any file may need
PY="${PYTHON:-python3}"
MAX_GLIBC="${MAX_GLIBC:-2.35}"
"$PY" -m PyInstaller --noconfirm --distpath dist --workpath build Setup.spec
# every program and library in the installer against MAX_GLIBC (the game itself is built for 2.35: Ubuntu 22.04 is the floor)
TOO_NEW=$(find dist/Setup -type f | while read -r f; do
    head -c 4 "$f" 2>/dev/null | grep -q "ELF" || continue
    v=$(objdump -T "$f" 2>/dev/null | grep -o 'GLIBC_2\.[0-9]*' | sed 's/GLIBC_//' | sort -t. -k2 -n -u | tail -1)
    if [ -n "$v" ] && [ "${v#2.}" -gt "${MAX_GLIBC#2.}" ]; then echo "  $f needs glibc $v"; fi
done; true)
if [ -n "$TOO_NEW" ]; then
    echo "These need a newer glibc than $MAX_GLIBC (the installer would not start on older Linux); build with PYTHON=<python-build-standalone 3.12>:"
    echo "$TOO_NEW"
    exit 1
fi
APPDIR="$(mktemp -d)/NFSHP2-Setup.AppDir"
mkdir -p "$APPDIR/usr/bin"
cp -R dist/Setup/. "$APPDIR/usr/bin/"
rsync -a --exclude dist --exclude build --exclude __pycache__ "$SOURCE/" "$APPDIR/usr/bin/source/"
cat > "$APPDIR/AppRun" <<'EOF'
#!/bin/sh
HERE="$(dirname "$(readlink -f "$0")")"
exec "$HERE/usr/bin/Setup" "$@"
EOF
chmod +x "$APPDIR/AppRun"
cp "$SOURCE/resources/icon/nfshp2_512.png" "$APPDIR/nfshp2-setup.png"
cat > "$APPDIR/nfshp2-setup.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=NFSHP2 Setup
Comment=Builds the PC port from your discs
Exec=Setup
Icon=nfshp2-setup
Categories=Game;
Terminal=false
EOF
ARCH=x86_64 "$TOOL" --no-appstream "$APPDIR" dist/NFSHP2-Setup-x86_64.AppImage
echo "made dist/NFSHP2-Setup-x86_64.AppImage"

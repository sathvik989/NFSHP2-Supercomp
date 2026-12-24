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
python3 -m PyInstaller --noconfirm --distpath dist --workpath build Setup.spec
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

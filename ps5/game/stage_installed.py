#!/usr/bin/env python3
"""The release's all-in-one PS5 package, staged from an INSTALLED game folder (2026-12-24, PS5_CHECKLIST P2): the title's own
files (link.py's dist/<title id>: eboot.bin, sce_module/, sce_sys/) plus the installed game's disc/, data/ and MP3/ - the folder
any of the three PC installers makes - into one title folder for ps5-pkgkit. The console runs from it as the PC's Play.bat does
(host/ps5.cpp: /app0/disc + /app0/data = the data root). Hard links where the drive allows (no second copy), else copies.
The PC program, its libraries, Play.* and Saves/ stay out.

    stage_installed.py <dist/<title id>> <installed game folder> <out title folder> [--icon <resources/icon>]
"""
import argparse
import os
import shutil
import sys

TAKEN = ('disc', 'data', 'MP3')


def place(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    if os.path.exists(dst):
        os.remove(dst)
    try:
        os.link(src, dst)
    except OSError:
        shutil.copy2(src, dst)


def tree(src, dst):
    n = size = 0
    for d, _, files in os.walk(src, followlinks=True):
        for f in files:
            s = os.path.join(d, f)
            place(s, os.path.join(dst, os.path.relpath(s, src)))
            n += 1
            size += os.path.getsize(s)
    return n, size


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('title')
    ap.add_argument('game')
    ap.add_argument('out')
    ap.add_argument('--icon', default='')
    a = ap.parse_args()
    if not os.path.isfile(os.path.join(a.title, 'eboot.bin')):
        sys.exit('stage_installed.py: no eboot.bin in ' + a.title)
    if not os.path.isdir(os.path.join(a.game, 'disc')) or not os.path.isdir(os.path.join(a.game, 'data')):
        sys.exit('stage_installed.py: %s is not an installed game folder (disc/ and data/)' % a.game)
    if os.path.exists(a.out):
        sys.exit('stage_installed.py: %s exists - give a new folder' % a.out)
    total = tree(a.title, a.out)
    if a.icon:
        for name, to in (('ps5_icon0.png', 'icon0.png'), ('ps5_pic0.png', 'pic0.png')):
            if os.path.isfile(os.path.join(a.icon, name)):
                place(os.path.join(a.icon, name), os.path.join(a.out, 'sce_sys', to))
    for part in TAKEN:
        if os.path.isdir(os.path.join(a.game, part)):
            n, size = tree(os.path.join(a.game, part), os.path.join(a.out, part))
            print('%-5s %6d files %8.1f MB' % (part, n, size / 1e6))
            total = (total[0] + n, total[1] + size)
    print('staged %d files, %.1f MB: %s' % (total[0], total[1] / 1e6, a.out))


if __name__ == '__main__':
    main()

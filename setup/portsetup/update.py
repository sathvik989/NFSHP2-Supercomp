"""Is a newer installer out? (the lead, 2026-12-26: "a simple update check before the first page? I dont want users to click so
many times to download")

One request to GitHub's public list of the project's releases (nothing about the computer or the player is sent: a plain request
with the setup's name and version as its agent). The newest published release whose version (vX.Y.Z in its tag or title) is
above ours is offered, with the download address of this system's installer, so one click starts the download. No answer within
a few seconds, no network, or anything unexpected: no offer, the setup carries on as if nothing was asked.

    NFSHP2_UPDATE_URL   another address for the release list (tests: a file:// JSON)
    NFSHP2_NO_UPDATE=1  no check at all
"""
import json
import os
import re
import sys
import urllib.request

from . import core

RELEASES = 'https://api.github.com/repos/sathvik989/NFSHP2-Supercomp/releases?per_page=10'
ASSET = {'win32': 'NFSHP2-Setup-Windows.zip', 'darwin': 'NFSHP2-Setup-macOS.dmg'}  # (else: Linux)
LINUX_ASSET = 'NFSHP2-Setup-x86_64.AppImage'


def version_of(text):
    """(0, 1, 2) from 'ALPHA-v0.1.2' / 'v0.1.2'; None without a vX.Y."""
    m = re.search(r'v(\d+(?:\.\d+)+)', text or '')
    return tuple(int(x) for x in m.group(1).split('.')) if m else None


def newest(timeout=4.0):
    """The newer release as {'name', 'version', 'download', 'page'}, or None."""
    if os.environ.get('NFSHP2_NO_UPDATE') == '1':
        return None
    ours = version_of(core.VERSION)
    if not ours:
        return None
    try:
        req = urllib.request.Request(os.environ.get('NFSHP2_UPDATE_URL') or RELEASES,
                                     headers={'User-Agent': 'port-setup/' + core.VERSION, 'Accept': 'application/vnd.github+json'})
        from .download import open_url  # (the setup's own certificate list when the system's fails; never unchecked: not pinned)
        with open_url(req, timeout) as r:
            releases = json.loads(r.read().decode('utf-8'))
        best = None
        for rel in releases:
            if rel.get('draft'):
                continue
            v = version_of(rel.get('tag_name')) or version_of(rel.get('name'))
            if v and v > ours and (best is None or v > best[0]):
                best = (v, rel)
        if not best:
            return None
        v, rel = best
        want = ASSET.get(sys.platform, LINUX_ASSET)
        download = next((a.get('browser_download_url') for a in rel.get('assets', []) if a.get('name') == want), None)
        return {'name': rel.get('name') or rel.get('tag_name'), 'version': '.'.join(map(str, v)),
                'download': download or rel.get('html_url'), 'page': rel.get('html_url')}
    except Exception:  # (no network, GitHub's limit, a changed answer: never in the way)
        return None

"""Writes setup/portsetup/changed_since.json: for each earlier release's version label, the source files changed since it (run before
building the installers, after the last code commit). core.restore_unchanged_dates uses it when a newer setup is unpacked over the
folder an install was built from (Windows up to ALPHA-v0.1.2): every file not in the list gets its old date back, so only these compile.
A label covers every release that reported it: the ALPHA-v0.1 and v0.1.1 setups both said "ALPHA-v0.1" (the first public commit on)."""
import json
import os
import subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
SINCE = {'ALPHA-v0.1.5': '8c50e8c', 'ALPHA-v0.1.4': 'v0.1.4', 'ALPHA-v0.1.3': 'v0.1.3', 'ALPHA-v0.1.2': 'v0.1.2', 'ALPHA-v0.1.1': 'v0.1.1', 'ALPHA-v0.1': '60c9e37'}


def changed(rev):
    out = subprocess.run(['git', '-C', HERE, 'diff', '--name-only', rev, 'HEAD'], check=True, capture_output=True, text=True).stdout
    return sorted(p for p in out.splitlines() if p)


lists = {label: changed(rev) for label, rev in SINCE.items()}
with open(os.path.join(HERE, 'portsetup', 'changed_since.json'), 'w') as f:
    json.dump(lists, f, indent=0)
print({k: len(v) for k, v in lists.items()})

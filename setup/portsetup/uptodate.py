"""Is a step's work up to date? Each step records the files it was made from, with their SHA-256s, and redoes its work only
when one of THOSE changed (the lead 2026-12-24: "whenever we make these small changes the installer doesnt know what to
build, it builds things that are not required, on all platforms"). Before: the tracks and the cars each took every script
of scripts/ as their input, so a change to a car script rebuilt the tracks (8.5 min on the laptop) and the other way round.

inputs(...) -> {name: sha256}; scripts' imports followed (script_closure) so a builder's inputs are the scripts it runs and
the scripts those import, nothing else. Stamp files: JSON {"inputs": {...}, "outputs": [...]}. Standard library only.
"""
import hashlib
import json
import os
import re

_IMPORT = re.compile(r'^[ \t]*(?:from[ \t]+([\w.]+)[ \t]+import|import[ \t]+([\w., \t]+))', re.M)
_RUNS = re.compile(r'''['"]([\w./-]+\.py)['"]''')   # a script started by name ('snow_roads.py', os.path.join(HERE, 'x.py'))
_CACHE = {}


def file_sha256(path):
    """A file's SHA-256 (kept per path, size and time for this run: the same input is read once)."""
    st = os.stat(path)
    key = (os.path.abspath(path), st.st_size, st.st_mtime_ns)
    if key not in _CACHE:
        h = hashlib.sha256()
        with open(path, 'rb') as f:
            for b in iter(lambda: f.read(1 << 20), b''):
                h.update(b)
        _CACHE[key] = h.hexdigest()
    return _CACHE[key]


def script_closure(folders, entries):
    """The scripts entries run: each entry (a file name in one of folders, or a path) and every module of folders it imports,
    and theirs. A name found in no folder is not ours (numpy, os ...): left out."""
    def find(name):
        if os.path.isabs(name) and os.path.isfile(name):
            return name
        for d in folders:
            p = os.path.join(d, name)
            if os.path.isfile(p):
                return p
        return None
    seen, todo = {}, [e for e in entries]
    while todo:
        p = find(todo.pop())
        if not p or p in seen:
            continue
        seen[p] = True
        try:
            with open(p, encoding='utf-8', errors='replace') as f:
                text = f.read()
        except OSError:
            continue
        here = os.path.dirname(p)
        for a, b in _IMPORT.findall(text):
            for mod in ([a] if a else [m.strip().split(' as ')[0] for m in b.split(',')]):
                if mod:
                    todo.append(mod.split('.')[0] + '.py')
                    todo.append(os.path.join(here, mod.replace('.', os.sep) + '.py'))   # (bake.colours -> bake/colours.py)
        for run in _RUNS.findall(text):
            todo.append(os.path.basename(run))
            todo.append(os.path.join(here, run))
    return sorted(seen)


def inputs(files=(), folders=(), texts=None, base=None):
    """{name: sha256} for files and every file under folders (names relative to base when given), plus texts: {name: value}
    for inputs that are not files (a disc's SHA-1, a setting)."""
    out = {}

    def name(p):
        return os.path.relpath(p, base).replace(os.sep, '/') if base else p.replace(os.sep, '/')
    for p in files:
        if os.path.isfile(p):
            out[name(p)] = file_sha256(p)
        else:
            out[name(p)] = 'missing'
    for d in folders:
        for root, dirs, fs in os.walk(d):
            dirs[:] = sorted(x for x in dirs if x != '__pycache__')
            for f in sorted(fs):
                p = os.path.join(root, f)
                out[name(p)] = file_sha256(p)
    for k, v in (texts or {}).items():
        out['=' + k] = str(v)
    return out


def ok(stamp, now, outputs=()):
    """The stamp file says these inputs, and every output is there."""
    try:
        with open(stamp) as f:
            s = json.load(f)
    except (OSError, ValueError):
        return False
    return s.get('inputs') == now and all(os.path.exists(p) for p in list(outputs) + s.get('outputs', []))


def write(stamp, now, outputs=()):
    os.makedirs(os.path.dirname(stamp), exist_ok=True)
    with open(stamp + '.tmp', 'w', newline='\n') as f:
        json.dump({'inputs': now, 'outputs': list(outputs)}, f, indent=1, sort_keys=True)
    os.replace(stamp + '.tmp', stamp)


def changed(stamp, now):
    """The inputs that differ from the stamp's (for the log: why a step runs again)."""
    try:
        with open(stamp) as f:
            was = json.load(f).get('inputs', {})
    except (OSError, ValueError):
        return ['(no record of an earlier run)']
    return sorted(k for k in set(was) | set(now) if was.get(k) != now.get(k))

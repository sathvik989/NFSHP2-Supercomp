"""Applies a unified diff (git diff's form) to a source folder: no patch or git program needed. Standard library only.

Only what our patches use: changed text files, every hunk's context matched exactly (at the stated line or, failing
that, the nearest place the old lines are found). A hunk that matches nowhere is an error; nothing is written then.
"""
import os
import re

HUNK = re.compile(r'^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@')


class PatchError(Exception):
    pass


NEW = set()     # paths the last parse() found as new files ("--- /dev/null")


def parse(text):
    """[(path, [(old_start, old_lines, new_lines)])] from a unified diff."""
    NEW.clear()
    files, cur, hunk = [], None, None
    lines = text.splitlines(keepends=True)
    i = 0
    while i < len(lines):
        line = lines[i]
        if line.startswith('--- '):
            nxt = lines[i + 1] if i + 1 < len(lines) else ''
            if not nxt.startswith('+++ '):
                raise PatchError('a "---" line without "+++"')
            path = nxt[4:].strip().split('\t')[0]
            if path.startswith('b/'):
                path = path[2:]
            cur = (path, [])
            if line[4:].strip().split('\t')[0] == '/dev/null':      # a new file
                NEW.add(path)
            files.append(cur)
            hunk = None
            i += 2
            continue
        m = HUNK.match(line)
        if m and cur is not None:
            hunk = (int(m.group(1)), [], [])
            cur[1].append(hunk)
        elif hunk is not None and line[:1] in (' ', '-', '+'):
            body = line[1:]
            if line[0] in (' ', '-'):
                hunk[1].append(body)
            if line[0] in (' ', '+'):
                hunk[2].append(body)
        elif hunk is not None and line.startswith('\\'):
            for part in (hunk[1], hunk[2]):        # "\ No newline at end of file"
                if part and part[-1].endswith('\n'):
                    part[-1] = part[-1][:-1]
        i += 1
    return files


def _find(lines, old, start):
    n = len(old)
    if lines[start:start + n] == old:
        return start
    for d in range(1, len(lines) + 1):
        for at in (start - d, start + d):
            if 0 <= at <= len(lines) - n and lines[at:at + n] == old:
                return at
        if start - d < 0 and start + d > len(lines) - n:
            break
    return None


def apply(patch_text, folder):
    """Applies the diff to the files under folder. Raises PatchError (nothing written) when a hunk does not match."""
    out = {}
    for path, hunks in parse(patch_text):
        target = os.path.join(folder, path)
        if path in NEW and not os.path.exists(target):
            lines = []
        else:
            with open(target, encoding='utf-8', newline='') as f:
                lines = f.read().splitlines(keepends=True)
        shift = 0
        for start, old, new in hunks:
            at = 0 if not lines and not old else _find(lines, old, max(0, start - 1 + shift))
            if at is None:
                raise PatchError('%s: a change does not fit (near line %d)' % (path, start))
            lines[at:at + len(old)] = new
            shift += len(new) - len(old)
        out[target] = ''.join(lines)
    for target, text in out.items():
        os.makedirs(os.path.dirname(target), exist_ok=True)
        with open(target, 'w', encoding='utf-8', newline='') as f:
            f.write(text)
    return sorted(out)


def apply_file(patch_path, folder):
    with open(patch_path, encoding='utf-8') as f:
        return apply(f.read(), folder)

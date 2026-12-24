"""One step run in the scripts' Python (core.in_scripts_python): reads {'module', 'cls', 'cfg'} as JSON on stdin, runs that
step with those settings, its log lines on stdout ("@@progress f" for its progress, "@@error [code, text]" for a StepError)."""
import importlib
import json
import sys

from . import core


def main():
    d = json.load(sys.stdin)
    c = dict(d['cfg'])
    discs = [core.Disc(**x) for x in c.pop('discs', [])]
    cfg = core.Config(**c)
    cfg.discs = discs
    step = getattr(importlib.import_module(d['module']), d['cls'])()
    try:
        step.run(cfg, lambda text: print(text, flush=True), lambda f: print('@@progress %f' % f, flush=True), lambda: False)
    except core.StepError as e:
        print('@@error ' + json.dumps([e.code, str(e)]), flush=True)
        sys.exit(3)


if __name__ == '__main__':
    main()

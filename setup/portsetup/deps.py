"""What the setup downloads before it builds, as the Downloads page lists it: the build tools (download.LINUX), the C
library files (sysroot.ITEMS) and the desktop's header files (libs.HEADERS); each from its own official page into
<root>/Tools, only after the user agrees, checked by its SHA-256. The tools can be removed again after the build;
the game runs without them. build.download_steps(cfg) downloads and prepares them.

Tools/ready.txt is written last (build.ToolsReady); it names every download's SHA-256, so a setup version with other
downloads asks for them again. The demo (--demo) only pretends to download and build.
"""
import os
import shutil
import time

from . import core, download, libs, sysroot, toolchain

# fetched while the setup runs, not listed with a size: Rust itself (by its installer) and the Rust crates (by cargo)
LATER = 'Rust %s itself and the Rust crates the build needs are fetched by Rust\'s installer and by cargo.' \
        % toolchain.RUST_VERSION


def downloads(target='linux'):
    """Every download of the Downloads page (download.Item) for a target: Linux's tools with the C library files and the
    desktop's headers; (2026-12-23) Windows' tools alone (llvm-mingw brings its C library; SDL2 comes ready-built)."""
    if target == 'windows':
        return download.items('windows')
    if target == 'macos':
        return download.items('macos')
    return download.items('linux') + sysroot.ITEMS + libs.HEADERS


def size_text(n):
    if n >= 1 << 20:
        return '%d MB' % round(n / (1 << 20))
    return '%d KB' % max(1, round(n / 1024))


def items(target='linux'):
    """(name, version, size text, license, what it is for) per download."""
    return [(it.title, it.version, size_text(it.size), it.license, it.purpose) for it in downloads(target)]


def total_bytes(target='linux'):
    return sum(it.size for it in downloads(target))


def total_mb(target='linux'):
    return total_bytes(target) / (1 << 20)


def tools_dir(root):
    return download.tools(root)


def ready_file(root):
    return os.path.join(tools_dir(root), 'ready.txt')


def ready_text(target='linux'):
    """What Tools/ready.txt holds when this setup version's tools are ready."""
    return ' '.join(['target-' + target, 'rust-' + toolchain.RUST_VERSION, 'libs-' + libs.STAMP, 'sysroot-' + sysroot.STAMP] +
                    [it.sha256 for it in downloads(target)])


def mark_ready(root, target='linux'):
    with open(ready_file(root) + '.tmp', 'w') as f:
        f.write(ready_text(target) + '\n')
    os.replace(ready_file(root) + '.tmp', ready_file(root))


def ready(root, demo=False, target='linux'):
    """True when the tools are downloaded and prepared (in the demo: when the demo download ran)."""
    try:
        with open(ready_file(root)) as f:
            text = f.read().strip()
    except OSError:
        return False
    return text == ('demo' if demo else ready_text(target))


def tools_mb(root):
    """The size of the Tools folder in MB (0 when it is not there)."""
    n = 0
    for base, _, files in os.walk(tools_dir(root)):
        for f in files:
            try:
                n += os.lstat(os.path.join(base, f)).st_size
            except OSError:
                pass
    return n // (1024 * 1024)


def remove_tools(root):
    """Deletes <root>/Tools and nothing else."""
    p = tools_dir(root)
    if os.path.basename(p) == 'Tools' and os.path.isdir(p):
        shutil.rmtree(p)


class DemoDownload(core.Step):
    """Pretends to download one item (a short wait with progress); writes nothing but the marker at the end."""

    def __init__(self, item, last=False):
        self.item, self.last = item, last
        self.name = 'Download %s %s' % (item[0], item[1])

    def run(self, cfg, log, progress, cancelled):
        log('%s (%s, %s): demo, nothing is downloaded' % (self.name, self.item[2], self.item[3]))
        for k in range(4):
            if cancelled():
                raise core.StepError('S000')
            time.sleep(0.05)
            progress((k + 1) / 4)
        if self.last:
            os.makedirs(tools_dir(cfg.root), exist_ok=True)
            with open(ready_file(cfg.root), 'w') as f:
                f.write('demo\n')


def demo_download_steps(cfg):
    rows = items()
    return [DemoDownload(r, i == len(rows) - 1) for i, r in enumerate(rows)]


class DemoBuild(core.Step):
    def __init__(self, name, seconds):
        self.name, self.seconds = name, seconds

    def run(self, cfg, log, progress, cancelled):
        log('%s: demo, nothing is built' % self.name)
        n = max(1, int(self.seconds / 0.1))
        for k in range(n):
            if cancelled():
                raise core.StepError('S000')
            time.sleep(0.1)
            progress((k + 1) / n)


def demo_build_steps(cfg):
    return [DemoBuild(n, s) for n, s in (('Check the system', 0.5), ("Copy the game's program from your disc", 0.5),
                                         ('Build the translator', 1.5), ("Translate the game's code", 1.5),
                                         ('Build the runtime', 2), ('Build the game', 3), ('Write the launcher', 0.3))]

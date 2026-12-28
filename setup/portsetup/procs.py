"""Starting and stopping the build's programs on Linux, macOS and Windows alike (2026-12-23: the Windows setup).

group(): Popen's options that start a program in a group of its own (stop() then ends it and whatever it started);
stop(p): asks it to end, then ends it. Standard library only."""
import os
import signal
import subprocess
import sys

WINDOWS = os.name == 'nt'

# (2026-12-24, the laptop: a console window opened for every program the setup ran - Setup.exe is a window program, so each
# console program it starts gets a console of its own) every program on Windows starts with no window; what it starts
# shares that hidden console. A start that asks for a console or none (DETACHED_PROCESS, CREATE_NEW_CONSOLE: the game's
# start file) is left as it asks.
if WINDOWS:
    _NO_WINDOW = 0x08000000                     # CREATE_NO_WINDOW
    _OWN = 0x00000008 | 0x00000010              # DETACHED_PROCESS, CREATE_NEW_CONSOLE
    _popen_init = subprocess.Popen.__init__

    def _hidden_init(self, *args, **kw):
        flags = kw.get('creationflags', 0) or 0
        if not flags & _OWN:
            kw['creationflags'] = flags | _NO_WINDOW
        _popen_init(self, *args, **kw)

    if not getattr(subprocess.Popen, '_no_window', False):
        subprocess.Popen.__init__ = _hidden_init
        subprocess.Popen._no_window = True

# (2026-12-28, a Steam Deck: "/bin/sh: undefined symbol: rl_trim_arg_from_keyseq", B402) the packaged setup on Linux runs with
# LD_LIBRARY_PATH on its own _internal/ (PyInstaller's starter) and passed it on to every program: where /bin/sh is bash
# (SteamOS, Arch, Fedora) it loaded our older libreadline. Every program is started with the player's own environment; only the
# setup started again as Python (core.PY before the scripts' Python is there) keeps it: it needs those libraries itself.


def players_env(env, own):
    """env without what the packaged program (its libraries in the folder `own`) set for itself."""
    own = os.path.abspath(own)

    def ours(p):
        return bool(p) and (os.path.abspath(p) + os.sep).startswith(own + os.sep)
    e = {k: v for k, v in env.items() if not k.startswith('_PYI_') and k != 'LD_LIBRARY_PATH_ORIG'}
    if 'LD_LIBRARY_PATH' in e:
        left = [p for p in e['LD_LIBRARY_PATH'].split(os.pathsep) if p and not ours(p)]
        if left:
            e['LD_LIBRARY_PATH'] = os.pathsep.join(left)
        else:
            del e['LD_LIBRARY_PATH']
    for k in ('TCL_LIBRARY', 'TK_LIBRARY'):
        if ours(e.get(k)):
            del e[k]
    return e


def _is_setup(args):
    first = args if isinstance(args, (str, bytes, os.PathLike)) else (list(args) or [''])[0]
    return os.fsdecode(first) == sys.executable


if sys.platform.startswith('linux') and getattr(sys, 'frozen', False) and not getattr(subprocess.Popen, '_players_env', False):
    _linux_popen_init = subprocess.Popen.__init__

    def _clean_init(self, args, *rest, **kw):
        if not _is_setup(args):
            env = kw.get('env')
            kw['env'] = players_env(os.environ if env is None else env, sys._MEIPASS)
        _linux_popen_init(self, args, *rest, **kw)
    subprocess.Popen.__init__ = _clean_init
    subprocess.Popen._players_env = True


def group():
    if WINDOWS:
        return {'creationflags': subprocess.CREATE_NEW_PROCESS_GROUP}
    return {'start_new_session': True}


def stop(p):
    """Ends p and its children: on Windows taskkill /T (the tree), elsewhere the process group."""
    try:
        if WINDOWS:
            subprocess.run(['taskkill', '/F', '/T', '/PID', str(p.pid)], capture_output=True, timeout=30)
        else:
            os.killpg(p.pid, signal.SIGTERM)
        p.wait(timeout=10)
    except (OSError, subprocess.TimeoutExpired):
        try:
            if WINDOWS:
                p.kill()
            else:
                os.killpg(p.pid, signal.SIGKILL)
        except OSError:
            pass

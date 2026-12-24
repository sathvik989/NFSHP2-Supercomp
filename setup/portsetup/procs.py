"""Starting and stopping the build's programs on Linux, macOS and Windows alike (2026-12-23: the Windows setup).

group(): Popen's options that start a program in a group of its own (stop() then ends it and whatever it started);
stop(p): asks it to end, then ends it. Standard library only."""
import os
import signal
import subprocess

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

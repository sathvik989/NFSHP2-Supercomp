"""The setup's window (Tkinter, ttk only): one window, five screens with Back / Next.

The screen logic (which screen to start on, when Next is allowed, the target list, the disc table) is plain
functions at the top, so it can be tested without a display. The App class below only draws it.
The build runs in core.run_steps' thread; the thread only puts messages into a queue, and the window reads
the queue with after(), so widgets are only touched from the window's own thread.
"""
import os
import queue
import subprocess
import sys
import threading

from . import core, regions, update

SCREENS = ('welcome', 'discs', 'options', 'downloads', 'build', 'done')
TITLES = {'welcome': 'Welcome', 'discs': 'Your discs', 'options': 'Options', 'downloads': 'Downloads', 'build': 'Build',
          'done': 'Done'}
SUBTITLES = {'welcome': 'Choose where the setup keeps your discs and the game it builds.',
             'discs': 'The setup recognises each disc by its contents, whatever the file is called.',
             'options': 'How and for which system the game is built.',
             'downloads': 'The build tools and the game code, fetched from their own pages.',
             'build': 'The game is translated and built on this computer.',
             'done': 'The game is ready to play.'}
TEXT_CHARS = 66    # the body's text wraps at about this many characters (sizes follow the font, so any DPI)
# (2026-12-24, the lead: "make PS5 an entry in the Target page" - the PS5 package only, the PC game not built; on every system)
TARGETS = (('linux', 'Linux'), ('windows', 'Windows'), ('macos', 'macOS'), ('ps5', 'PS5 (package only)'))
MAIN_DISC = 'main'
MAIN_TITLE = 'Disc SLUS-20362 (or another region\'s)'
LOG_LINES = 2000


# ---- the logic (no widgets) ----

def load_module(name):
    """discs / build, imported only when needed; None while that part is not written yet."""
    try:
        return __import__('portsetup.' + name, fromlist=[name])
    except ImportError:
        return None


def folders_made(root):
    return all(os.path.isdir(os.path.join(root, n)) for n in core.FOLDERS)


def discs_from_state(state):
    out = []
    for d in state.get('discs', []):
        try:
            out.append(core.Disc(**d))
        except TypeError:
            pass
    return out


def refresh_discs(cfg):
    """(2026-12-29, issue 14: v0.1.4's "not recognised" for a .bin / .cue shown again by v0.1.5, which reads them) the saved list
    is what an earlier setup saw: the ISO folder is read again. Kept as it is when nothing was ever checked, or the folder is
    not there now (a network share)."""
    m = load_module('discs')
    if m is None or not cfg.discs or not os.path.isdir(cfg.iso_folder()):
        return
    try:
        cfg.discs = m.scan_with_installed(cfg.iso_folder(), cfg.root)
    except Exception:           # (the disc screen's Check says what is wrong)
        pass


def has_main_disc(discs):
    return any(d.key == MAIN_DISC and d.known for d in discs)


def first_screen(state, root):
    """The screen to open on, from setup.json: where the user left off."""
    if not folders_made(root):
        return 'welcome'
    if state.get('built') and os.path.isdir(os.path.join(root, 'Output')):
        return 'done'
    if has_main_disc(discs_from_state(state)):
        return 'options'
    return 'discs'


def can_next(screen, root, discs, building=False, built=False, target='linux', downloaded=False, missing=()):
    """(allowed, why not). missing: the car discs Modern still needs (cars.missing_discs)."""
    if screen == 'welcome':
        return (folders_made(root), 'Create the folders first.')
    if screen == 'discs':
        if not has_main_disc(discs):
            return (False, 'The game\'s disc image (%s) is needed.' % regions.ANY)
        return (not missing, 'Modern mode also needs: %s.' % '; '.join(missing))
    if screen == 'options':
        return (bool(target), 'No target can be built on this computer yet.')
    if screen == 'downloads':
        return (downloaded and not building, 'Download the tools and the game code first.')
    if screen == 'build':
        return (built and not building, 'Start the build and let it finish.')
    return (False, '')


def target_list():
    """[(key, label, allowed, why not)] for the Target choice."""
    return [(k, label) + tuple(core.can_build(k)) for k, label in TARGETS]


def target_from_state(state):
    """The Target page's choice from setup.json: the PS5 package only ('ps5_only', or an older setup's 'ps5' target), else its PC
    target, else this system's."""
    if state.get('ps5_only') or state.get('target') == 'ps5':
        return first_allowed_target('ps5')
    return first_allowed_target(state.get('target', core.this_system()))


def first_allowed_target(wanted):
    rows = target_list()
    for k, _, ok, _ in rows:
        if k == wanted and ok:
            return k
    for k, _, ok, _ in rows:
        if ok:
            return k
    return ''


def cpu_count():
    return max(1, os.cpu_count() or 1)


def default_jobs(cpus=None):
    return min(4, cpus or cpu_count())


def disc_rows(discs):
    """[(disc, found, what it adds, message)] for the disc table; the main disc is always listed."""
    rows = []
    if not has_main_disc(discs):
        rows.append((MAIN_TITLE, 'not found', 'the game (required)',
                     'Put its disc image (.iso) into the ISO folder, then press Check.'))
    for d in discs:
        name = d.title or os.path.basename(d.path)
        if d.key == MAIN_DISC:
            adds = d.used_for or 'the game (required)'
        elif d.key == 'unknown' or not d.known:
            adds = 'not used'
        else:
            adds = 'Modern mode (needed)'
        rows.append((name, 'found' if d.known else 'not recognised', adds, d.message))
    return rows


def open_folder(path):
    """Opens a folder in the system's file manager."""
    if sys.platform.startswith('win'):
        os.startfile(path)
    elif sys.platform == 'darwin':
        subprocess.Popen(['open', path])
    else:
        subprocess.Popen(['xdg-open', path], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def game_folder(output):
    """The installed game folder beside the Output folder."""
    from .build import GAME_FOLDER
    return os.path.join(os.path.dirname(os.path.abspath(output)), GAME_FOLDER)


def play_command(output, system=None):
    """The installed game's program (item 3, the lead 2026-12-24: <folder>/Need For Speed Hot Pursuit 2[.exe / .app]), this
    system's first, or None if it is not installed yet."""
    from .build import PROGRAMS
    own = system or core.this_system()
    game = game_folder(output)
    for key in [own] + [k for k in ('windows', 'macos', 'linux') if k != own]:
        p = os.path.join(game, PROGRAMS[key])
        if os.path.isfile(p) or (p.endswith('.app') and os.path.isdir(p)):
            return p
    return None


def start_detached(path):
    cwd = os.path.dirname(path)
    if path.endswith('.app'):
        subprocess.Popen(['open', path])
    elif sys.platform.startswith('win'):
        subprocess.Popen([path], cwd=cwd, creationflags=0x00000008)   # DETACHED_PROCESS
    else:
        subprocess.Popen(['sh', path] if path.endswith('.sh') else [path], cwd=cwd, start_new_session=True,
                         stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


# ---- the window ----

def ps5_package(cfg):
    """The PS5 package this build made (ps5kit.MakePackage), or None."""
    if not (getattr(cfg, 'ps5', False) or getattr(cfg, 'ps5_only', False)):
        return None
    from .ps5kit import PKG_NAME
    path = os.path.join(cfg.root, PKG_NAME)
    return path if os.path.isfile(path) else None


class App:
    def __init__(self, tk, root, source=None, steps_factory=None, auto_close_ms=0, demo=False):
        """tk: the tkinter module; root: the user's folder; steps_factory(cfg) -> [Step] (tests pass fake steps)."""
        self.tk = tk
        from tkinter import ttk, font, filedialog, messagebox
        self.ttk, self.filedialog, self.messagebox = ttk, filedialog, messagebox
        from . import deps
        self.deps, self.demo = deps, demo
        self.steps_factory = steps_factory or (deps.demo_build_steps if demo else None)
        self.job = ''
        self.q = queue.Queue()
        self.building = False
        self.cancel = None
        self.log_count = 0

        state = core.load_state(root)
        self.cfg = core.Config(root=root, source=source or core.default_source(), mode='modern', jobs=state.get('jobs', default_jobs()),
                               discs=discs_from_state(state), iso_dir=state.get('iso_dir', ''), ps5=bool(state.get('ps5')))
        core.choose(self.cfg, target_from_state(state))
        if not demo:
            refresh_discs(self.cfg)
            state = dict(state, discs=[vars(d) for d in self.cfg.discs])
        self.shortcut_made = False
        self.built = bool(state.get('built'))

        self.win = tk.Tk()
        self.win.title('%s - Setup %s%s' % (core.PROJECT_NAME, core.VERSION, ' (demo)' if demo else ''))
        for name in ('TkDefaultFont', 'TkTextFont', 'TkHeadingFont', 'TkMenuFont'):
            try:
                font.nametofont(name).configure(size=12)
            except tk.TclError:
                pass
        self.big = font.Font(size=16, weight='bold')
        self.normal = font.nametofont('TkDefaultFont')
        self.wrap = self.normal.measure('0') * TEXT_CHARS
        self.bold = font.Font(size=12, weight='bold')
        st = ttk.Style(self.win)
        line = font.nametofont('TkDefaultFont').metrics('linespace')
        st.configure('Treeview', rowheight=line + 10)
        st.configure('TButton', padding=(12, 4))

        # the classic setup layout: the steps down a side panel, a title strip, the page, the buttons at the bottom
        bar = ttk.Frame(self.win, padding=(12, 10))
        bar.pack(side='bottom', fill='x')
        ttk.Separator(self.win, orient='horizontal').pack(side='bottom', fill='x')
        self.why = ttk.Label(bar, foreground='#a33')
        self.why.pack(side='left')
        ttk.Button(bar, text='Cancel', width=10, command=self.close).pack(side='right')
        self.next_b = ttk.Button(bar, text='Next >', width=10, command=self.next)
        self.next_b.pack(side='right', padx=(0, 12))
        self.back_b = ttk.Button(bar, text='< Back', width=10, command=self.back)
        self.back_b.pack(side='right', padx=(0, 4))

        side = tk.Frame(self.win, bg='#1f3a68', padx=10)   # as wide as its text needs
        side.pack(side='left', fill='y')
        tk.Label(side, text='\n'.join(core.PROJECT_NAME.split(' (')[0].split(' ', 1)), bg='#1f3a68', fg='white', justify='left',
                 font=font.Font(size=17, weight='bold')).pack(anchor='w', padx=16, pady=(20, 0))
        tk.Label(side, text='PC port setup\n' + core.VERSION, bg='#1f3a68', fg='#b8c8e8', justify='left').pack(
            anchor='w', padx=16, pady=(4, 24))
        self.step_labels = {}
        for i, s in enumerate(SCREENS):
            lab = tk.Label(side, text='%d. %s' % (i + 1, TITLES[s]), bg='#1f3a68', fg='#b8c8e8', anchor='w',
                           font=self.bold)   # bold for all, so the width does not change with the current step
            lab.pack(fill='x', padx=16, pady=4)
            self.step_labels[s] = lab

        top = tk.Frame(self.win, bg='white')
        top.pack(side='top', fill='x')
        self.head = tk.Label(top, font=self.big, bg='white', anchor='w')
        self.head.pack(fill='x', padx=24, pady=(16, 0))
        self.sub = tk.Label(top, bg='white', fg='#444', anchor='w', justify='left', wraplength=self.wrap)
        self.sub.pack(fill='x', padx=24, pady=(4, 16))
        ttk.Separator(self.win, orient='horizontal').pack(side='top', fill='x')
        self.body = ttk.Frame(self.win, padding=(24, 18))
        self.body.pack(fill='both', expand=True)
        self.fitted = (0, 0)
        self.win.bind('<Return>', lambda e: self.next())
        self.win.protocol('WM_DELETE_WINDOW', self.close)

        # every page laid out once (hidden), so the window opens at the size the largest one needs and keeps it
        self.win.withdraw()
        for s in SCREENS:
            self.show(s)
        first = first_screen(state, root)
        self.show('discs' if first == 'options' and not demo and self.missing_car_discs(first) else first)
        self.win.deiconify()
        self.win.after(100, self.poll)
        if not demo:  # (update.py) a newer installer offered as the window opens: asked in the background, never in the way
            self.update_found = []
            threading.Thread(target=lambda: self.update_found.append(update.newest()), daemon=True).start()
            self.win.after(300, self.offer_update)
        if auto_close_ms:
            self.win.after(auto_close_ms, self.close)

    def offer_update(self, waited=0):
        """(update.py) a newer release: one click downloads this system's installer (the browser), and this setup closes."""
        if not self.update_found:
            if waited < 6000:
                self.win.after(300, lambda: self.offer_update(waited + 300))
            return
        new = self.update_found[0]
        if not new or self.building:
            return
        if self.messagebox.askyesno('A newer installer is out',
                                    '%s is out (this is %s).\n\nDownload the new installer now? It downloads in your browser; then start '
                                    'it and choose the same folder: the finished steps are skipped.' % (new['name'], core.VERSION)):
            import webbrowser
            webbrowser.open(new['download'])
            self.messagebox.showinfo('Downloading', 'The new installer is downloading in your browser.\n\nThis setup closes now; '
                                     'start the new one when the download is done.')
            self.win.destroy()

    # -- moving between screens --

    def show(self, screen):
        self.screen = screen
        for w in self.body.winfo_children():
            w.destroy()
        self.head.configure(text=TITLES[screen])
        self.sub.configure(text=SUBTITLES[screen])
        for s, lab in self.step_labels.items():
            lab.configure(fg='white' if s == screen else '#8fa3c8', text=('> ' if s == screen else '   ') + '%d. %s' % (
                SCREENS.index(s) + 1, TITLES[s]))
        getattr(self, 'screen_' + screen)()
        self.update_buttons()
        self.fit()

    def fit(self):
        """Grows the window to what the page needs (never shrinks it while the setup runs)."""
        self.win.update_idletasks()
        w = max(self.win.winfo_reqwidth(), self.fitted[0])
        h = max(self.win.winfo_reqheight(), self.fitted[1])
        if (w, h) != self.fitted:
            self.fitted = (w, h)
            self.win.minsize(w, h)
            self.win.geometry('%dx%d' % (max(w, self.win.winfo_width()), max(h, self.win.winfo_height())))

    def update_buttons(self):
        ok, why = can_next(self.screen, self.cfg.root, self.cfg.discs, self.building, self.built, self.cfg.target,
                         self.deps.ready(self.cfg.root, self.demo, self.cfg.target), self.missing_car_discs())
        last = self.screen == 'done'
        self.next_b.configure(text='Finish' if last else 'Next >', state='normal' if ok or last else 'disabled')
        self.back_b.configure(state='disabled' if self.screen == 'welcome' or self.building else 'normal')
        self.why.configure(text='' if ok or last else why)

    def next(self):
        if self.screen == 'done':
            return self.close()
        ok, _ = can_next(self.screen, self.cfg.root, self.cfg.discs, self.building, self.built, self.cfg.target,
                         self.deps.ready(self.cfg.root, self.demo, self.cfg.target), self.missing_car_discs())
        if ok:
            self.show(SCREENS[SCREENS.index(self.screen) + 1])
            self.save()

    def missing_car_discs(self, screen=None):
        """The car discs Modern still needs (the lead 2026-12-24: Modern needs them); only asked on the disc screen."""
        if (not screen and self.screen != 'discs') or self.cfg.mode != 'modern' or not has_main_disc(self.cfg.discs):
            return ()
        try:
            from .modern import cars
            return cars.missing_discs(self.cfg)
        except Exception:
            return ()

    def back(self):
        if self.screen != 'welcome' and not self.building:
            self.show(SCREENS[SCREENS.index(self.screen) - 1])

    def save(self, **extra):
        if os.path.isdir(self.cfg.root):
            try:
                core.save_state(self.cfg.root, self.cfg, dict({'jobs': self.cfg.jobs, 'built': self.built}, **extra))
            except OSError:
                pass

    def close(self):
        if self.building:
            if not self.messagebox.askyesno('Stop the build?', 'The build is running. Stop it and close?'):
                return
            self.cancel()
        if self.screen == 'done':
            self.make_shortcut()
        self.win.destroy()

    def text(self, s, side='top', **kw):
        lab = self.ttk.Label(self.body, text=s, wraplength=self.wrap, justify='left', **kw)
        lab.pack(anchor='w', pady=(0, 10), side=side)
        return lab

    # -- 1. welcome --

    def screen_welcome(self):
        ttk = self.ttk
        self.text('This setup turns your own PS2 disc images into the PC game.')
        self.text('Nothing of the game is downloaded: everything comes from your discs.')
        self.text('Pick a folder for it, create the folders, then put your disc images into ISO.')
        row = ttk.Frame(self.body)
        row.pack(fill='x', pady=12)
        ttk.Label(row, text='Folder:').pack(side='left')
        self.root_l = ttk.Label(row, text=self.cfg.root, relief='sunken', padding=4, width=36)
        self.root_l.pack(side='left', fill='x', expand=True, padx=8)
        ttk.Button(row, text='Change...', command=self.change_root).pack(side='left')
        row2 = ttk.Frame(self.body)
        row2.pack(fill='x', pady=4)
        ttk.Button(row2, text='Create the folders', command=self.make).pack(side='left')
        self.open_b = ttk.Button(row2, text='Open the ISO folder',
                                 command=lambda: open_folder(self.cfg.folder('ISO')))
        self.open_b.pack(side='left', padx=8)
        self.mods_b = ttk.Button(row2, text='Open the Mods folder',
                                 command=lambda: open_folder(self.cfg.folder('Mods')))
        self.mods_b.pack(side='left')
        self.made_l = self.text('')
        self.refresh_welcome()

    def refresh_welcome(self):
        made = folders_made(self.cfg.root)
        self.open_b.configure(state='normal' if made else 'disabled')
        self.mods_b.configure(state='normal' if made else 'disabled')
        self.made_l.configure(text='The folders ISO, Mods and Output are ready.' if made else '')

    def change_root(self):
        p = self.filedialog.askdirectory(initialdir=os.path.dirname(self.cfg.root) or '.', mustexist=False)
        if p:
            self.cfg.root = os.path.abspath(p)
            core.remember_root(self.cfg.root)
            state = core.load_state(self.cfg.root)
            self.cfg.discs = discs_from_state(state)
            self.cfg.iso_dir = state.get('iso_dir', '')
            refresh_discs(self.cfg)
            self.built = bool(state.get('built'))
            self.root_l.configure(text=self.cfg.root)
            self.refresh_welcome()
            self.update_buttons()

    def make(self):
        try:
            core.make_folders(self.cfg.root)
            core.remember_root(self.cfg.root)
        except OSError as e:
            self.messagebox.showerror('Could not create the folders', str(e))
            return
        self.save()
        self.refresh_welcome()
        self.update_buttons()

    # -- 2. discs --

    def screen_discs(self):
        ttk = self.ttk
        self.text('Put your disc images (.iso, or a CD\'s .bin with its .cue) into the ISO folder, then press Check.')
        cols = ('disc', 'found', 'adds')
        self.disc_note = self.text('', side='bottom')  # (issue #1: the note and the buttons kept on the page, the table shortened)
        row = ttk.Frame(self.body)
        row.pack(fill='x', pady=4, side='bottom')
        frame = ttk.Frame(self.body)
        frame.pack(fill='both', expand=True, pady=6)
        self.table = ttk.Treeview(frame, columns=cols, show='headings', height=7, selectmode='browse')
        for c, title, w, s in zip(cols, ('Disc', 'Found', 'What it adds'), (250, 90, 270), (False, False, True)):
            self.table.heading(c, text=title, anchor='w')
            self.table.column(c, width=w, minwidth=60, anchor='w', stretch=s)
        self.table.bind('<<TreeviewSelect>>', self.show_message)
        sb = ttk.Scrollbar(frame, orient='vertical', command=self.table.yview)
        self.table.configure(yscrollcommand=sb.set)
        self.table.pack(side='left', fill='both', expand=True)
        sb.pack(side='right', fill='y')
        ttk.Button(row, text='Check', command=self.scan).pack(side='left')
        ttk.Button(row, text='Open the ISO folder', command=lambda: open_folder(self.cfg.iso_folder())).pack(
            side='left', padx=8)
        ttk.Button(row, text='Choose the ISO folder...', command=self.choose_iso).pack(side='left', padx=(0, 8))
        ttk.Button(row, text='Open the Mods folder', command=lambda: open_folder(self.cfg.folder('Mods'))).pack(
            side='left')
        self.fill_table()

    def fill_table(self):
        self.table.delete(*self.table.get_children())
        self.messages = {}
        for r in disc_rows(self.cfg.discs):
            self.messages[self.table.insert('', 'end', values=r[:3])] = r[3]

    def show_message(self, _event=None):
        sel = self.table.selection()
        if sel and self.messages.get(sel[0]):
            self.disc_note.configure(text=self.messages[sel[0]])

    def choose_iso(self):
        """(2026-12-23) the disc images from any folder - a network share too (they are only read while building; the
        installed game keeps its own copy of the game's disc)"""
        p = self.filedialog.askdirectory(initialdir=self.cfg.iso_folder(), mustexist=True,
                                         title='The folder with your disc images (a network drive is fine)')
        if p:
            self.cfg.iso_dir = p
            self.save()
            self.scan()

    def scan(self):
        m = load_module('discs')
        if m is None:
            self.disc_note.configure(text='Reading discs is not available yet.')
            return
        self.win.configure(cursor='watch')
        self.win.update_idletasks()
        try:
            self.cfg.discs = m.scan_with_installed(self.cfg.iso_folder(), self.cfg.root)
            self.disc_note.configure(text='\n'.join(m.summary(self.cfg.discs)))
        except Exception as e:
            self.disc_note.configure(text='Could not read the ISO folder: %s' % e)
        finally:
            self.win.configure(cursor='')
        self.fill_table()
        self.save()
        self.update_buttons()

    # -- 3. options --

    def screen_options(self):
        ttk, tk = self.ttk, self.tk
        # (ALPHA-0.1, the lead 2026-12-23: Original mode is not in this release - no choice of mode; the game is Modern)
        box = ttk.LabelFrame(self.body, text='The game', padding=8)
        box.pack(fill='x', pady=6)
        ttk.Label(box, text='Modern: the game with its added cars, tracks, police cars and events').pack(anchor='w')
        box = ttk.LabelFrame(self.body, text='Target', padding=8)
        box.pack(fill='x', pady=6)
        self.target_v = tk.StringVar(value=core.choice(self.cfg))
        for k, label, ok, why in target_list():
            line = ttk.Frame(box)
            line.pack(fill='x', anchor='w')
            ttk.Radiobutton(line, text=label, value=k, variable=self.target_v, width=10,
                            state='normal' if ok else 'disabled', command=self.set_options).pack(side='left')
            if not ok:
                ttk.Label(line, text='(later version)' if 'later' in why or 'not ready' in why else '(%s)' % why,
                          foreground='#777').pack(side='left')
        # (2026-12-24, the lead: the PS5 package maker on every system) the installed game also as one PS5 package
        box = ttk.LabelFrame(self.body, text='PS5', padding=8)
        box.pack(fill='x', pady=6)
        self.ps5_v = tk.BooleanVar(value=bool(self.cfg.ps5))
        # (greyed out and off while the PS5 target is chosen: the lead, "to prevent double PS5 pkg")
        self.ps5_box = ttk.Checkbutton(box, text='Also make the PS5 package (the whole game in one .pkg, for a PS5 that installs '
                                                 'packages)', variable=self.ps5_v, command=self.set_options)
        self.ps5_box.pack(anchor='w')
        ttk.Label(box, text=self.ps5_note(), foreground='#777', wraplength=560, justify='left').pack(anchor='w')
        row = ttk.Frame(self.body)
        row.pack(fill='x', pady=8)
        ttk.Label(row, text='Compile jobs:').pack(side='left')
        self.jobs_v = tk.IntVar(value=max(1, min(int(self.cfg.jobs), cpu_count())))
        ttk.Spinbox(row, from_=1, to=cpu_count(), textvariable=self.jobs_v, width=5,
                    command=self.set_options).pack(side='left', padx=8)
        ttk.Label(row, text='of %d' % cpu_count(), foreground='#777').pack(side='left')
        self.text('More jobs build faster but use more memory.', foreground='#777')
        self.set_options()

    def ps5_note(self):
        extra = {'macos': ' and LLVM (1.5 GB)', 'windows': ' and LLVM (0.9 GB)'}.get(self.cfg.target, '')
        return ('Made after the PC game, from the same installed files: needs the PS5 kit beside the setup%s; about 6 GB more '
                'disk while it is made. The package appears next to the game folder.' % extra)

    def set_options(self):
        self.cfg.mode = 'modern'  # (ALPHA-0.1: Modern only - Original is shelved; the installer gives the lead's build)
        key = self.target_v.get()
        if hasattr(self, 'ps5_v'):
            if key == 'ps5':
                self.ps5_v.set(False)
            self.cfg.ps5 = bool(self.ps5_v.get())
            if hasattr(self, 'ps5_box') and self.ps5_box.winfo_exists():
                self.ps5_box.configure(state='disabled' if key == 'ps5' else 'normal')
        if key:
            core.choose(self.cfg, key)
        try:
            self.cfg.jobs = max(1, min(int(self.jobs_v.get()), cpu_count()))
        except (ValueError, self.tk.TclError):
            pass
        self.update_buttons()

    # -- 4. downloads --

    def screen_downloads(self):
        ttk = self.ttk
        self.text('To build the game the setup needs these. It downloads them into its own Tools folder and does not '
                  'change your system. The tools can be removed after the build.')
        cols = ('name', 'version', 'size', 'license', 'for')
        rows = self.deps.items(self.cfg.target)
        # (2026-12-26, GitHub issue #1: Windows 11 at 4K with its display scaling - the window as tall as the screen and the Download button
        # below its bottom edge, out of reach) the buttons, the status, the bar and the note packed at the bottom first: a short window
        # shortens the table, never them
        row = ttk.Frame(self.body)
        row.pack(fill='x', side='bottom')
        self.start_b = ttk.Button(row, text='Download', command=self.download)
        self.start_b.pack(side='left')
        self.stop_b = ttk.Button(row, text='Stop', command=self.stop, state='disabled')
        self.stop_b.pack(side='left', padx=8)
        self.step_l = self.text('Downloaded.' if self.deps.ready(self.cfg.root, self.demo, self.cfg.target) else 'Not downloaded yet.',
                                side='bottom')
        self.bar = ttk.Progressbar(self.body, maximum=1000)
        self.bar.pack(fill='x', pady=(6, 4), side='bottom')
        self.text('%d downloads, %.1f GB in all, into %s. %s' % (len(rows), self.deps.total_mb(self.cfg.target) / 1024,
                                                                 self.deps.tools_dir(self.cfg.root), self.deps.LATER),
                  side='bottom', foreground='#555')
        frame = ttk.Frame(self.body)
        frame.pack(fill='both', expand=True, pady=4)
        table = ttk.Treeview(frame, columns=cols, show='headings', height=min(len(rows), 10), selectmode='none')
        for c, title, w, s in zip(cols, ('Name', 'Version', 'Size', 'License', 'What it is for'),
                                  (190, 90, 90, 210, 280), (False, False, False, False, True)):
            table.heading(c, text=title, anchor='w')
            table.column(c, width=w, minwidth=50, anchor='w', stretch=s)
        for row_ in rows:
            table.insert('', 'end', values=row_)
        sb = ttk.Scrollbar(frame, orient='vertical', command=table.yview)
        table.configure(yscrollcommand=sb.set)
        table.pack(side='left', fill='both', expand=True)
        sb.pack(side='right', fill='y')
        ttk.Button(row, text='Open the log folder', command=self.open_logs).pack(side='right')
        if self.deps.ready(self.cfg.root, self.demo, self.cfg.target):
            self.bar['value'] = 1000

    def download(self):
        if not self.building:
            if self.demo:
                steps = self.deps.demo_download_steps(self.cfg)
            else:
                m = load_module('build')
                if m is None:
                    self.step_l.configure(text='Downloading is not available yet.')
                    return
                steps = m.download_steps(self.cfg)
            self.run_job('download', steps)

    def run_job(self, job, steps):
        self.job = job
        self.building = True
        if job == 'build':
            self.built = False
        self.start_b.configure(state='disabled')
        self.stop_b.configure(state='normal')
        self.update_buttons()
        q = self.q
        _, self.cancel = core.run_steps(
            self.cfg, steps, lambda line: q.put(('log', line)),
            lambda i, n, name, f: q.put(('progress', i, n, name, f)),
            lambda ok, msg: q.put(('finish', ok, msg)))

    # -- 5. build --

    def screen_build(self):
        ttk, tk = self.ttk, self.tk
        if hasattr(self, 'jobs_v'):
            self.set_options()
        what = ('the PS5 package only (with this %s\'s tools)' % self.cfg.target) if self.cfg.ps5_only else \
            'Target %s' % self.cfg.target
        self.text('%s, %s mode, %d compile jobs%s. The build takes a while; it can be stopped and started '
                  'again later (finished steps are skipped).' % (what[0].upper() + what[1:], self.cfg.mode, self.cfg.jobs,
                                                                ', and the PS5 package' if self.cfg.ps5 else ''))
        # (2026-12-26, GitHub issue #1, as the Downloads page) the buttons packed at the bottom first: a short window shortens the log, never them
        row = ttk.Frame(self.body)
        row.pack(fill='x', pady=4, side='bottom')
        self.bar = ttk.Progressbar(self.body, maximum=1000)
        self.bar.pack(fill='x', pady=6)
        self.step_l = self.text('Not started.')
        frame = ttk.Frame(self.body)
        frame.pack(fill='both', expand=True, pady=4)
        self.log_t = tk.Text(frame, height=12, width=60, wrap='none', state='disabled', font=('TkFixedFont', 10))
        sb = ttk.Scrollbar(frame, orient='vertical', command=self.log_t.yview)
        self.log_t.configure(yscrollcommand=sb.set)
        self.log_t.pack(side='left', fill='both', expand=True)
        sb.pack(side='right', fill='y')
        self.start_b = ttk.Button(row, text='Start', command=self.start)
        self.start_b.pack(side='left')
        self.stop_b = ttk.Button(row, text='Stop', command=self.stop, state='disabled')
        self.stop_b.pack(side='left', padx=8)
        ttk.Button(row, text='Open the log folder', command=self.open_logs).pack(side='right')
        if not self.cfg.target:
            self.start_b.configure(state='disabled')
            self.step_l.configure(text='No target can be built on this computer yet.')

    def start(self):
        if self.building:
            return
        if self.steps_factory:
            steps = self.steps_factory(self.cfg)
        else:
            m = load_module('build')
            if m is None:
                self.step_l.configure(text='Building is not available yet.')
                return
            refresh_discs(self.cfg)     # (discs put in after the Check)
            try:
                steps = m.build_steps(self.cfg)
            except Exception as e:
                self.step_l.configure(text='Could not prepare the build: %s' % e)
                return
        self.run_job('build', steps)

    def open_logs(self):
        folder = core.logs_folder(self.cfg.root)
        os.makedirs(folder, exist_ok=True)
        open_folder(folder)

    def stop(self):
        if self.building and self.cancel:
            self.cancel()
            self.stop_b.configure(state='disabled')
            self.step_l.configure(text='Stopping at the next safe point...')

    def add_log(self, line):
        t = self.log_t
        t.configure(state='normal')
        t.insert('end', line + '\n')
        self.log_count += 1
        if self.log_count > LOG_LINES:
            t.delete('1.0', '%d.0' % (self.log_count - LOG_LINES + 1))
            self.log_count = LOG_LINES
        t.see('end')
        t.configure(state='disabled')

    def poll(self):
        """Reads the build thread's messages (the only place the build touches the window)."""
        try:
            while True:
                msg = self.q.get_nowait()
                on_build = self.screen in ('build', 'downloads')
                if msg[0] == 'log' and self.screen == 'build':
                    self.add_log(msg[1])
                elif msg[0] == 'progress' and on_build:
                    _, i, n, name, f = msg
                    self.bar['value'] = 1000 * (i + f) / max(1, n)
                    self.step_l.configure(text='Step %d of %d: %s (%d %%)' % (i + 1, n, name, 100 * f))
                elif msg[0] == 'finish':
                    _, ok, text = msg
                    self.building = False
                    if self.job == 'build':
                        self.built = ok
                    self.save(result=text)
                    if on_build:
                        log = core.latest_log(self.cfg.root)
                        if not ok and log and '(S000)' not in text:
                            text += '\nIf you ask for help, share this log file: Logs/' + os.path.basename(log)
                        self.step_l.configure(text=text, foreground='' if ok else '#a33')
                        again = 'Start again' if self.job == 'build' else 'Download again'
                        self.start_b.configure(state='normal', text=self.start_b.cget('text') if ok else again)
                        self.stop_b.configure(state='disabled')
                        if ok:
                            self.bar['value'] = 1000
                    self.update_buttons()
        except queue.Empty:
            pass
        try:
            self.win.after(100, self.poll)
        except self.tk.TclError:
            pass

    # -- 6. done --

    def screen_done(self):
        ttk, tk = self.ttk, self.tk
        pkg = ps5_package(self.cfg)
        if self.cfg.ps5_only:   # (the PS5 package only: the finish screen names the package alone)
            self.sub.configure(text='The PS5 package is ready.')
            self.text('The PS5 package is made.' if pkg else 'The PS5 package was not found; run the build again.')
            if pkg:
                self.text(pkg)
                ttk.Button(self.body, text='Show the PS5 package', command=lambda: open_folder(os.path.dirname(pkg))).pack(
                    anchor='w', pady=(0, 10))
        else:
            self.text('The game is built and installed in: ' + game_folder(self.cfg.output))
            row = ttk.Frame(self.body)
            row.pack(fill='x', pady=10)
            ttk.Button(row, text='Play', command=self.play).pack(side='left')
            # (the lead 2026-12-24: the installed game's folder, not the build's Output folder)
            ttk.Button(row, text='Open the game folder', command=lambda: open_folder(game_folder(self.cfg.output))).pack(
                side='left', padx=8)
            # (the lead 2026-12-24: a box, ticked by default; made at Finish or Play)
            self.shortcut_v = tk.BooleanVar(value=True)
            ttk.Checkbutton(self.body, text='Create a desktop shortcut', variable=self.shortcut_v).pack(anchor='w')
            self.play_l = self.text('')
            self.text('Do not share the game folder or the Output folder: they hold your game.', font=self.bold)
            if pkg:
                box = ttk.LabelFrame(self.body, text='PS5', padding=10)
                box.pack(fill='x', pady=(10, 0))
                ttk.Label(box, text='The PS5 package: ' + pkg, wraplength=self.wrap, justify='left').pack(anchor='w')
                ttk.Button(box, text='Show the PS5 package', command=lambda: open_folder(os.path.dirname(pkg))).pack(
                    anchor='w', pady=(8, 0))
        box = ttk.LabelFrame(self.body, text='Build tools', padding=10)
        box.pack(fill='x', pady=(10, 0))
        self.tools_l = ttk.Label(box, wraplength=self.wrap, justify='left')
        self.tools_l.pack(anchor='w')
        self.remove_b = ttk.Button(box, text='Remove the build tools', command=self.remove_tools)
        self.remove_b.pack(anchor='w', pady=(8, 0))
        self.refresh_tools()

    def make_shortcut(self):
        """The desktop shortcut when its box is ticked, once (build.desktop_shortcut); a failure is said, nothing else stops."""
        if self.shortcut_made or self.cfg.ps5_only or not getattr(self, 'shortcut_v', None) or not self.shortcut_v.get():
            return
        if self.demo or self.steps_factory:
            self.shortcut_made = True
            return
        self.shortcut_made = True
        try:
            from . import build
            build.desktop_shortcut(self.cfg)
        except OSError as e:
            self.messagebox.showwarning('Desktop shortcut', 'The desktop shortcut could not be made: %s' % e)

    def refresh_tools(self):
        if os.path.isdir(self.deps.tools_dir(self.cfg.root)):
            self.tools_l.configure(text='The game runs without them; they are only needed to build it again. '
                                        'Removing them frees %d MB.' % self.deps.tools_mb(self.cfg.root))
            self.remove_b.configure(state='normal')
        else:
            self.tools_l.configure(text='Removed. The setup downloads them again if you build again.')
            self.remove_b.configure(state='disabled')

    def remove_tools(self):
        if self.messagebox.askyesno('Remove the build tools?', 'Delete the Tools folder? The game keeps working.'):
            try:
                self.deps.remove_tools(self.cfg.root)
            except OSError as e:
                self.messagebox.showerror('Could not remove them', str(e))
            self.refresh_tools()

    def play(self):
        self.make_shortcut()
        p = play_command(self.cfg.output)
        if not p:
            self.play_l.configure(text='The game is not installed; run the build again.')
            return
        try:
            start_detached(p)
            self.play_l.configure(text='Starting the game...')
        except OSError as e:
            self.play_l.configure(text='Could not start the game: %s' % e)

    def run(self):
        self.win.mainloop()


def main(root, source=None, demo=False):
    import tkinter
    App(tkinter, root, source, demo=demo).run()

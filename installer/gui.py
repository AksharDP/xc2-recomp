"""The installer window: python -m installer.gui

A front end over the CLI (docs/installer.md): it collects the game files, the keys file path, the game language and the
install folder, runs `python -m installer ...` as a subprocess and shows its JSON events. Once the base game and the
keys are chosen it runs `python -m installer.probe` on them, and the language list holds only the languages those game
files have text for (the two releases differ). Decisions live in guilogic.py; this file only draws. The window text is in installer/text/<lang>.json under "ui.*" and "launcher.*" ids.

When it opens, a release's window asks GitHub for a newer setup (installer/selfupdate.py) and shows a banner over the
form when there is one: Download and update fetches the new setup, starts it on the install folder and closes this one.

    --selftest [--shots DIR]   build every screen in all UI languages and close by itself (PNG per screen with --shots)
    --lang zh-Hans|zh-Hant|en  window language (default: the OS display language)
    --update-install DIR       fill in DIR as the install folder and, when it holds an installation, update it at once
                               (an older setup starts the new one this way)
    --no-update-check          do not ask GitHub for a newer setup ("check_updates": false in launcher.json does the same)
    --mod-code ...             no window: tools/mod_code.py with the release's compiler and headers (the Linux AppImage,
                               which the game starts to build its mods' code: steps.py mod_command)
"""
import argparse
import json
import os
import subprocess
import sys
import tkinter as tk
import traceback
import webbrowser
from pathlib import Path
from tkinter import filedialog, messagebox, ttk

try:
    from PIL import ImageGrab   # only the screenshots of --selftest --shots need it; the release has no PIL
except ImportError:
    ImageGrab = None

from . import ini
from . import layout as layouts
from . import preferences
from . import selfupdate
from .guilogic import (DONE, FAILED, PENDING, RUNNING, SKIPPED, UI_LANGUAGES, Catalog, Form, LanguageProbe, Model,
                       Process, amount, available_sources, default_game_language, describe_event, parse_line, probe_inputs,
                       system_ui_language)

POLL_MS = 100
PROBE_DELAY_MS = 500   # after the last edit of a game file or keys path, so typing a path does not start a probe per key
GLYPH = {PENDING: '\u25cb', RUNNING: '\u25b6', DONE: '\u2714', SKIPPED: '\u2013', FAILED: '\u2716'}
COLOR = {PENDING: '#808080', RUNNING: '#1a5fb4', DONE: '#26a269', SKIPPED: '#808080', FAILED: '#c01c28'}
UI_LABELS = {'zh-Hans': '简中', 'zh-Hant': '繁中', 'en': 'EN'}
PAD = 14
UPDATE_POLL_MS = 500       # how often the window looks whether the update check has its answer
UPDATE_LAUNCH_MS = 2500    # the new setup must still run (or have ended well) this long after its start
AUTO_START_MS = 300        # --update-install: start once the window is drawn
UPDATE_BG = '#e8f0fe'


def fix_tcl_paths():
    """The embeddable Python keeps Tcl/Tk next to python.exe (python/tcl); point Tcl at it when it is not found."""
    tcl = Path(sys.executable).resolve().parent / 'tcl'
    if tcl.is_dir() and 'TCL_LIBRARY' not in os.environ:
        for lib, var in (('tcl9.0', 'TCL_LIBRARY'), ('tk9.0', 'TK_LIBRARY')):
            if (tcl / lib).is_dir():
                os.environ[var] = str(tcl / lib)


class App:
    def __init__(self, root, layout, run_args=None, remember=True, ui_lang=None, update_check=False,
                 update_install=None):
        """Build the setup window and restore saved paths unless this is a self-test. update_check: ask GitHub for a
        newer setup (a release only, and only while launcher.json allows it). update_install: an install folder to
        fill in and, when it holds an installation, update at once."""
        self.root, self.layout = root, layout
        # the release runs under pythonw, which has no console: an error in a button's callback would vanish silently
        root.report_callback_exception = self.callback_error
        lang = ui_lang or system_ui_language()
        self.all_cats = {c: Catalog(c) for c in UI_LANGUAGES}
        self.cat = Catalog(lang)
        self.model = Model()
        self.process = None
        self.closing = False
        self.run_args = run_args or {}   # extra CLI options for tests: temp, verify
        self.log_entries = []            # events and raw lines of the run, rendered by render_log
        self.bound = []                  # (widget, option, id, params) retranslated on a language switch
        self.form_problems = []          # current form validation error ids, retranslated on switch
        self.preferences_path = preferences.config_path() if remember else None
        original = preferences.load(self.preferences_path) if remember else preferences.defaults()
        saved = available_sources(original)
        # An unplugged drive should only affect the prefill. A write to a field supersedes its saved path.
        self.omitted = {k: original[k] for k in ('base', 'update', 'keys', 'dlc') if saved[k] != original[k]}
        self.preference_save_after = None
        self.check_updates = saved['check_updates']
        self.update_check = None         # the selfupdate.Check running, or None
        self.update_release = None       # the newer release the check found (selfupdate.Release), or None
        self.update_job = None           # the selfupdate.Install running, or None
        self.update_error = None         # why the last update attempt failed (selfupdate.UpdateError), or None
        self.update_launched = None      # (process, setup) of the new setup while this window waits to close
        self.vars = {
            'base': tk.StringVar(value=saved['base']),
            'update': tk.StringVar(value=saved['update']),
            'dlc': tk.StringVar(value='; '.join(saved['dlc'])),
            'keys': tk.StringVar(value=saved['keys']),
            'dest': tk.StringVar(value=saved['dest']),
        }
        self.vars['lang'] = tk.StringVar()
        self.lang_code = default_game_language(self.cat.lang)
        self.languages = None            # the languages of the chosen game files (LanguageProbe); None while unknown
        self.probe = None                # the LanguageProbe running, or None
        self.probe_for = None            # the inputs the shown languages are of (guilogic.probe_inputs)
        self.probe_for_dest = None       # after a failed read: the install folder whose recorded languages show
        self.probe_after = None
        self.probe_poll_after = None
        root.bind('<Destroy>', self.stop_probe_timers, add='+')
        self.probe_status = ('ui.langs_hint', {})   # the line under the language box: (text id, params)
        self.probe_done_status = self.probe_status   # that line for probe_for, put back when its files are chosen again
        self.screen = None
        self.fitted = None               # the (width, height) fit last gave the window

        root.title(self.cat('ui.title'))
        icon = layout.runtime / 'xc2.ico'
        png = layout.runtime / 'xc2.png'   # Tk loads no .ico off Windows; the Linux release converts it
        if os.name == 'nt' and icon.is_file():
            root.iconbitmap(default=str(icon))
        elif png.is_file():
            self.icon = tk.PhotoImage(file=str(png))
            root.iconphoto(True, self.icon)
        root.protocol('WM_DELETE_WINDOW', self.on_close)
        self.ui_font = 'Segoe UI' if os.name == 'nt' else 'DejaVu Sans'
        style = ttk.Style(root)
        style.configure('Title.TLabel', font=(self.ui_font, 15, 'bold'))
        style.configure('Notice.TLabel', background='#fff3cd', foreground='#664d03', padding=8)
        style.configure('Err.TLabel', foreground='#c01c28')
        style.configure('Version.TLabel', foreground='#808080')
        style.configure('Update.TFrame', background=UPDATE_BG)
        style.configure('Update.TLabel', background=UPDATE_BG, foreground='#0b3d91')

        top = ttk.Frame(root, padding=(PAD, PAD, PAD, 0))
        top.pack(fill='x')
        self.title = self.label(top, 'ui.title', style='Title.TLabel')
        self.title.pack(side='left')
        version = ttk.Label(top, style='Version.TLabel')
        self.bind_text(version, 'text', 'ui.version', version=layout.release)
        version.pack(side='left', padx=(10, 0), pady=(6, 0))
        sw = ttk.Frame(top)
        sw.pack(side='right')
        self.ui_var = tk.StringVar(value=self.cat.lang)
        for code in UI_LANGUAGES:
            ttk.Radiobutton(sw, text=UI_LABELS[code], value=code, variable=self.ui_var, style='Toolbutton',
                            command=self.switch_language).pack(side='left', padx=1)
        self.body = ttk.Frame(root, padding=PAD)
        self.body.pack(fill='both', expand=True)
        self.frames = {'form': self.build_form(), 'run': self.build_run(), 'finish': self.build_finish()}
        self.vars['lang'].set(self.lang_label(self.lang_code))
        if remember:
            for name in ('base', 'update', 'dlc', 'keys', 'dest'):
                self.vars[name].trace_add('write', lambda *_, field=name: self.queue_preferences_save(field))
        self.vars['dest'].trace_add('write', lambda *_: self.refresh_form())
        for name in ('base', 'update', 'keys', 'dest'):   # dest: an install folder's recorded languages
            self.vars[name].trace_add('write', self.queue_probe)
        self.refresh_form()
        self.show('form')
        self.queue_probe()
        if update_install:
            self.vars['dest'].set(os.path.normpath(update_install))
            if self.form().update_mode():
                root.after(AUTO_START_MS, self.start)
        if update_check and self.check_updates and not layout.dev and selfupdate.platform():
            self.update_check = selfupdate.Check(selfupdate.repo_of(layout.root), layout.release)
            root.after(UPDATE_POLL_MS, self.poll_update_check)

    # ---- text -----------------------------------------------------------------------------------------------------

    def bind_text(self, widget, option, id, **params):
        self.bound.append((widget, option, id, params))
        widget.configure(**{option: self.cat(id, **params)})

    def label(self, parent, id, **kw):
        w = ttk.Label(parent, **kw)
        self.bind_text(w, 'text', id)
        return w

    def button(self, parent, id, command, **kw):
        w = ttk.Button(parent, command=command, **kw)
        self.bind_text(w, 'text', id)
        return w

    def retext(self):
        self.root.title(self.cat('ui.title'))
        for widget, option, id, params in self.bound:
            widget.configure(**{option: self.cat(id, **params)})
        self.fill_languages()
        self.refresh_form()
        self.form_error.configure(text=' '.join(self.cat(p) for p in self.form_problems))
        self.refresh_update()
        self.refresh_run()
        self.refresh_finish()
        self.render_log()

    def switch_language(self):
        code = self.selected_lang()
        self.cat.set_language(self.ui_var.get())
        self.lang_code = code
        self.retext()
        self.vars['lang'].set(self.lang_label(self.lang_code))
        self.fit()

    def lang_label(self, code):
        return self.cat('ui.lang_keep') if not code else self.cat('lang.' + code)

    def offered(self):
        """Game-file languages when known, plus an update-only choice to preserve the current configuration."""
        languages = list(self.languages) if self.languages else list(ini.LANGUAGES)
        return [''] + languages if self.form().update_mode() else languages

    def fill_languages(self):
        code = self.selected_lang()
        offered = self.offered()
        if '' in offered and not self.lang_touched:
            code = ''   # Preserve the current ini, including Automatic and mod-provided languages.
        elif code not in offered:
            code = '' if '' in offered else ini.default_language(offered)
            self.lang_touched = False
        self.lang_box.configure(values=[self.lang_label(c) for c in offered])
        self.vars['lang'].set(self.lang_label(code))
        self.lang_code = code
        self.langs_label.configure(text=self.status_text(self.probe_status))

    def status_text(self, status):
        """The line under the language box in the active language. A failed read keeps its check id and parameters
        rather than its text, so a language change translates the reason again (fill_languages runs on every change)."""
        status_id, params = status
        if status_id == 'ui.langs_failed':
            params = {'reason': self.cat(params['check'], **params['check_params'])}
        return self.cat(status_id, **params)

    def selected_lang(self):
        """The game language code behind the combobox text (kept when it is not one of the labels)."""
        shown = self.vars['lang'].get()
        for code in ('', *ini.LANGUAGES):
            for cat in self.all_cats.values():
                if shown == cat('ui.lang_keep' if not code else 'lang.' + code):
                    return code
        return self.lang_code

    # ---- screens --------------------------------------------------------------------------------------------------

    def show(self, name):
        for f in self.frames.values():
            f.pack_forget()
        self.frames[name].pack(fill='both', expand=True)
        self.screen = name
        self.fit()

    def fit(self):
        """Size the window to its largest screen (an unpacked frame still reports the size its children ask for), so
        a screen or language switch neither cuts text nor moves the buttons. The window only grows: opening the log
        makes it taller, and a size the user dragged it to stays. Every text change that can add lines calls it again,
        or pack takes the missing height from the button bars."""
        self.root.update_idletasks()
        sizes = [(f.winfo_reqwidth(), f.winfo_reqheight()) for f in self.frames.values()]
        chrome = self.root.winfo_reqheight() - self.body.winfo_reqheight()   # the title row above the body
        w = max(self.root.winfo_reqwidth(), max(s[0] for s in sizes) + 2 * PAD)
        h = chrome + max(s[1] for s in sizes) + 2 * PAD
        if (w, h) == self.fitted:   # refresh_run calls it on every poll: leave the window alone while nothing grew
            return
        self.fitted = (w, h)
        self.root.minsize(w, h)
        self.root.geometry(f'{max(w, self.root.winfo_width())}x{max(h, self.root.winfo_height())}')

    def notice(self, parent):
        w = ttk.Label(parent, style='Notice.TLabel', wraplength=620, justify='left')
        self.bind_text(w, 'text', 'ui.notice')
        return w

    def build_form(self):
        f = ttk.Frame(self.body)
        bar = ttk.Frame(f)   # packed first so pack shrinks the text above it, never the buttons
        bar.pack(side='bottom', fill='x', pady=(12, 0))
        self.start_button = self.button(bar, 'ui.start', self.start)
        self.start_button.pack(side='right')
        self.form_intro = self.label(f, 'ui.intro', wraplength=620, justify='left')
        self.form_intro.pack(anchor='w', pady=(0, 8))
        self.build_update_banner(f)   # packed over the intro once the check found a newer release
        self.notice(f).pack(fill='x', pady=(0, 10))
        grid = ttk.Frame(f)
        grid.pack(fill='x')
        grid.columnconfigure(1, weight=1)
        rows = (('base', 'ui.base', 'ui.pick_game'), ('update', 'ui.update', 'ui.pick_update'),
                ('dlc', 'ui.dlc', 'ui.pick_dlc'), ('keys', 'ui.keys', 'ui.pick_keys'))
        self.form_rows = {}
        for i, (name, label_id, pick_id) in enumerate(rows):
            lab = self.label(grid, label_id)
            lab.grid(row=i, column=0, sticky='w', pady=4, padx=(0, 10))
            if name == 'dlc':   # several paths joined by '; ': typed, added with the picker, emptied with Clear
                cell = ttk.Frame(grid)
                cell.columnconfigure(0, weight=1)
                ttk.Entry(cell, textvariable=self.vars[name]).grid(row=0, column=0, sticky='ew')
                self.button(cell, 'ui.clear', self.clear_dlc).grid(row=0, column=1, padx=(8, 0))
                cell.grid(row=i, column=1, sticky='ew', pady=4)
            else:
                ttk.Entry(grid, textvariable=self.vars[name]).grid(row=i, column=1, sticky='ew', pady=4)
            b = self.button(grid, 'ui.browse', lambda n=name, p=pick_id: self.pick_file(n, p))
            b.grid(row=i, column=2, padx=(8, 0))
            self.form_rows[name] = lab
        i = len(rows)
        self.label(grid, 'ui.game_language').grid(row=i, column=0, sticky='w', pady=4)
        self.lang_box = ttk.Combobox(grid, textvariable=self.vars['lang'], state='readonly', width=30)
        self.lang_box.grid(row=i, column=1, sticky='w', pady=4)
        self.lang_touched = False
        self.lang_box.bind('<<ComboboxSelected>>', lambda _e: setattr(self, 'lang_touched', True))
        self.langs_label = ttk.Label(grid, foreground='#606060', wraplength=480, justify='left')
        self.langs_label.grid(row=i + 1, column=1, columnspan=2, sticky='w', pady=(0, 4))
        self.fill_languages()
        self.label(grid, 'ui.dest').grid(row=i + 2, column=0, sticky='w', pady=4)
        ttk.Entry(grid, textvariable=self.vars['dest']).grid(row=i + 2, column=1, sticky='ew', pady=4)
        self.button(grid, 'ui.browse', self.pick_dest).grid(row=i + 2, column=2, padx=(8, 0))
        self.update_hint = ttk.Label(f, wraplength=620, justify='left')
        self.update_hint.pack(anchor='w', pady=(8, 0))
        self.form_error = ttk.Label(f, style='Err.TLabel', wraplength=620, justify='left')
        self.form_error.pack(anchor='w', pady=(8, 0))
        self.label(f, 'ui.keys_private', wraplength=620, justify='left').pack(anchor='w', pady=(8, 0))
        return f

    def build_update_banner(self, f):
        self.update_box = ttk.Frame(f, style='Update.TFrame', padding=8)
        self.update_text = ttk.Label(self.update_box, style='Update.TLabel', wraplength=600, justify='left')
        self.update_text.pack(anchor='w', fill='x')
        self.update_bar = ttk.Progressbar(self.update_box, mode='determinate', maximum=1000)
        self.update_row = ttk.Frame(self.update_box, style='Update.TFrame')
        self.update_row.pack(anchor='w', pady=(6, 0))
        self.update_go = self.button(self.update_row, 'ui.update_download', self.start_update)
        self.update_notes = self.button(self.update_row, 'ui.update_notes', self.open_release_page)
        self.update_stop = self.button(self.update_row, 'ui.cancel', self.cancel_update)

    def build_run(self):
        f = ttk.Frame(self.body)
        bar = ttk.Frame(f)
        bar.pack(side='bottom', fill='x', pady=(8, 0))
        self.cancel_button = self.button(bar, 'ui.cancel', self.cancel)
        self.cancel_button.pack(side='right')
        self.log_toggle = self.button(bar, 'ui.show_log', self.toggle_log)
        self.log_toggle.pack(side='left')
        self.run_header = ttk.Label(f, font=(self.ui_font, 11, 'bold'))
        self.run_header.pack(anchor='w')
        self.step_rows = {}
        self.steps_box = ttk.Frame(f)
        self.steps_box.pack(fill='x', pady=(8, 8))
        self.phase_label = ttk.Label(f, wraplength=620, justify='left')
        self.phase_label.pack(anchor='w')
        self.bar = ttk.Progressbar(f, mode='determinate', maximum=1000)
        self.bar.pack(fill='x', pady=(4, 6))
        self.space_label = ttk.Label(f, wraplength=620, justify='left')
        self.space_label.pack(anchor='w')
        self.warn_label = ttk.Label(f, wraplength=620, justify='left', foreground='#9a6700')
        self.warn_label.pack(anchor='w')
        self.log_frame = ttk.Frame(f)
        self.log = tk.Text(self.log_frame, height=10, wrap='word', state='disabled', font=('Consolas' if os.name == 'nt' else 'DejaVu Sans Mono', 9))
        scroll = ttk.Scrollbar(self.log_frame, command=self.log.yview)
        self.log.configure(yscrollcommand=scroll.set)
        scroll.pack(side='right', fill='y')
        self.log.pack(side='left', fill='both', expand=True)
        self.log_open = False
        return f

    def build_finish(self):
        f = ttk.Frame(self.body)
        bar = ttk.Frame(f)
        bar.pack(side='bottom', fill='x', pady=(12, 0))
        self.button(bar, 'ui.close', self.on_close).pack(side='right')
        self.open_button = self.button(bar, 'ui.open_folder', self.open_folder)
        self.open_button.pack(side='right', padx=(0, 8))
        self.back_button = self.button(bar, 'ui.back', lambda: self.show('form'))
        self.back_button.pack(side='left')
        self.finish_title = ttk.Label(f, style='Title.TLabel', wraplength=620, justify='left')
        self.finish_title.pack(anchor='w')
        self.finish_text = ttk.Label(f, wraplength=620, justify='left')
        self.finish_text.pack(anchor='w', pady=(8, 8))
        self.finish_steps = ttk.Frame(f)
        self.finish_steps.pack(fill='x', pady=(0, 8))
        self.finish_notice = self.notice(f)
        self.finish_notice.pack(fill='x', pady=(8, 0))
        return f

    # ---- form -----------------------------------------------------------------------------------------------------

    def form(self):
        return Form(base=self.vars['base'].get(), update=self.vars['update'].get(), dlc=tuple(self.dlc_paths()),
                    keys=self.vars['keys'].get(), lang=self.selected_lang(), dest=self.vars['dest'].get(),
                    languages=tuple(self.languages or ()))

    # ---- the languages of the game files ---------------------------------------------------------------------------

    def stop_probe_timers(self, event):
        if event.widget is self.root:
            self.cancel_probe_start()
            self.cancel_probe_poll()

    def cancel_probe_start(self):
        if self.probe_after is not None:
            self.root.after_cancel(self.probe_after)
            self.probe_after = None

    def cancel_probe_poll(self):
        if self.probe_poll_after is not None:
            self.root.after_cancel(self.probe_poll_after)
            self.probe_poll_after = None

    def queue_probe(self, *_):
        self.cancel_probe_start()
        self.probe_after = self.root.after(PROBE_DELAY_MS, self.start_probe)

    def start_probe(self):
        """Read the languages of the chosen game files, unless they are the ones already shown or being read."""
        self.cancel_probe_start()
        inputs = self.current_inputs()
        if inputs is None:
            self.cancel_probe_poll()
            self.probe, self.probe_for = None, None
            self.set_languages(self.recorded_languages(), ('ui.langs_hint', {}))
            self.probe_done_status = self.probe_status
            return
        dest = self.vars['dest'].get()
        if inputs == self.probe_for and self.probe_for_dest in (None, dest):
            # The other read may already have finished and been discarded during the debounce.
            self.cancel_probe_poll()
            self.probe = None
            self.probe_status = self.probe_done_status
            self.fill_languages()
            return
        if self.probe and self.probe.inputs == inputs:
            return
        self.probe = LanguageProbe(self.layout.python, inputs, cwd=self.layout.root)
        self.probe_status = ('ui.langs_checking', {})
        self.fill_languages()
        # An outstanding poll reads self.probe, so it will follow the replacement.
        if self.probe_poll_after is None:
            self.probe_poll_after = self.root.after(POLL_MS, self.poll_probe)

    def poll_probe(self):
        self.cancel_probe_poll()
        probe = self.probe
        if probe is None:
            return
        if not probe.done():
            self.probe_poll_after = self.root.after(POLL_MS, self.poll_probe)
            return
        self.probe = None
        if probe.inputs != self.current_inputs():   # the fields changed while it ran; their own read is queued
            return
        self.probe_for, self.probe_for_dest = probe.inputs, None
        e = probe.result
        if e['type'] == 'languages' and e.get('languages'):
            self.set_languages(e['languages'], ('ui.langs_found', {'release': e.get('release', ''),
                                                                   'known': ', '.join(e['languages'])}))
        else:   # the list shown is the install folder's, so another folder reads again
            self.probe_for_dest = self.vars['dest'].get()
            self.set_languages(self.recorded_languages(), ('ui.langs_failed', {
                'check': e.get('id', 'check.languages_unreadable'), 'check_params': e.get('params') or {}}))
        self.probe_done_status = self.probe_status

    def current_inputs(self):
        return probe_inputs(self.vars['base'].get(), self.vars['update'].get(), self.vars['keys'].get())

    def recorded_languages(self):
        """The languages an install folder recorded (xc2-install.json), shown before the game files are chosen."""
        state = self.form().installed_state()
        return (state or {}).get('languages') or None

    def set_languages(self, languages, status):
        """Offer languages (None: every one) and show status under the list; a choice they lack gives way to their
        default, or Keep current on an update (fill_languages)."""
        choices = list(languages or ini.LANGUAGES)
        if self.form().update_mode():
            choices.append('')
        self.lang_touched = self.lang_touched and self.selected_lang() in choices
        self.languages = list(languages) if languages else None
        self.probe_status = status
        self.fill_languages()
        self.fit()

    def queue_preferences_save(self, field):
        """Debounce writes so editing a path does not sync the file on every keystroke."""
        if self.preference_save_after is not None:
            self.root.after_cancel(self.preference_save_after)
        self.omitted.pop(field, None)
        self.preference_save_after = self.root.after(400, self.flush_preferences)

    def save_preferences(self):
        """Save the current paths immediately and cancel any pending debounce timer."""
        if self.preferences_path is None:
            return
        if self.preference_save_after is not None:
            self.root.after_cancel(self.preference_save_after)
            self.preference_save_after = None
        self.write_preferences()

    def flush_preferences(self):
        """Write the latest paths after the edit debounce interval expires."""
        self.preference_save_after = None
        self.write_preferences()

    def write_preferences(self):
        """Persist form paths without ever reading or storing key-file contents."""
        if self.preferences_path is None:
            return
        preferences.save({
            'base': self.vars['base'].get(),
            'update': self.vars['update'].get(),
            'dlc': self.dlc_paths(),
            'keys': self.vars['keys'].get(),
            'dest': self.vars['dest'].get(),
            'check_updates': self.check_updates,
            **self.omitted,
        }, self.preferences_path)

    def refresh_form(self):
        form = self.form()
        state = form.installed_state()
        if state is not None:
            self.update_hint.configure(text=self.cat('ui.update_mode'))
        else:
            self.update_hint.configure(text='')
        self.fill_languages()
        self.fit()

    def pick_file(self, name, pick_id):
        types = [(self.cat('ui.type_game'), '*.nup *.nsp *.xci'), (self.cat('ui.type_all'), '*.*')]
        if name == 'update':   # a second .nup holds the update of a .nup of the base game alone
            types = [(self.cat('ui.type_update'), '*.nup *.nsp'), (self.cat('ui.type_all'), '*.*')]
        if name == 'dlc':
            types = [(self.cat('ui.type_nsp'), '*.nsp'), (self.cat('ui.type_all'), '*.*')]
        if name == 'keys':
            types = [(self.cat('ui.type_keys'), '*.keys'), (self.cat('ui.type_all'), '*.*')]
        if name == 'dlc':   # the add-on packs are separate NSPs: each pick adds to the list, so they can come in batches
            paths = filedialog.askopenfilenames(title=self.cat(pick_id), filetypes=types)
            # the result is a tuple, or on some Tk builds one Tcl list string
            picked = [os.path.normpath(p) for p in (self.root.tk.splitlist(paths) if paths else ())]
            have = self.dlc_paths()
            self.set_dlc(have + [p for p in picked if p not in have])
            return
        path = filedialog.askopenfilename(title=self.cat(pick_id), filetypes=types)
        if path:
            self.vars[name].set(os.path.normpath(path))

    def callback_error(self, kind, error, tb):
        traceback.print_exception(kind, error, tb)
        label = getattr(self, 'form_error', None)
        if label is not None:
            label.configure(text=f'{kind.__name__}: {error}')

    def dlc_paths(self):
        """The add-on paths in the field: split at ';', each stripped of spaces and quotes."""
        return [p for p in (s.strip().strip('"').strip() for s in self.vars['dlc'].get().split(';')) if p]

    def set_dlc(self, paths):
        self.vars['dlc'].set('; '.join(paths))

    def clear_dlc(self):
        self.set_dlc([])

    def pick_dest(self):
        path = filedialog.askdirectory(title=self.cat('ui.pick_dest'), mustexist=False)
        if path:
            self.vars['dest'].set(os.path.normpath(path))

    # ---- run ------------------------------------------------------------------------------------------------------

    def start(self):
        """Save form paths, validate the inputs and start the installer process."""
        if self.updating() or self.process:
            return
        self.save_preferences()
        form = self.form()
        problems = form.problems()
        self.form_problems = problems
        if problems:
            self.form_error.configure(text=' '.join(self.cat(p) for p in problems))
            self.fit()
            return
        self.form_error.configure(text='')
        command = form.command(self.layout.python, root=self.layout.root if self.layout.dev else None,
                               temp=self.run_args.get('temp'), verify=self.run_args.get('verify', False))
        self.begin(command, self.layout.root)

    def begin(self, command, cwd):
        self.model = Model()
        self.model.dest = self.vars['dest'].get().strip()
        self.clear_log()
        self.build_step_rows(self.model.steps)
        self.cancel_button.configure(state='normal')
        self.bound = [b for b in self.bound if b[0] is not self.cancel_button]
        self.bind_text(self.cancel_button, 'text', 'ui.cancel')
        self.show('run')
        self.refresh_run()
        self.process = Process(command, cwd=cwd, helper_python=self.layout.python)
        self.root.after(POLL_MS, self.poll)

    def build_step_rows(self, steps):
        for w in self.steps_box.winfo_children():
            w.destroy()
        self.step_rows = {}
        for s in steps:
            row = ttk.Frame(self.steps_box)
            row.pack(fill='x', pady=1)
            glyph = ttk.Label(row, width=3)
            glyph.pack(side='left')
            name = ttk.Label(row)
            name.pack(side='left')
            self.step_rows[s] = (glyph, name)

    def poll(self):
        if self.process is None:
            return
        try:
            while True:
                line = self.process.lines.get_nowait()
                if line is not None:
                    self.feed(line)
        except Exception:
            pass
        code = self.process.poll()
        self.refresh_run()
        if code is None:
            self.root.after(POLL_MS, self.poll)
            return
        self.model.finish(code)
        self.process = None
        self.refresh_run()
        self.refresh_finish()
        self.show('finish')
        if self.closing:
            self.root.destroy()

    def feed(self, line):
        """One stdout line of the CLI: an event updates the model and the log, anything else goes to the log as is."""
        event = parse_line(line)
        if event is None:
            if line.strip():
                self.log_entries.append(line.rstrip())
                self.append_log(line.rstrip())
            return
        before = list(self.model.steps)
        self.model.apply(event)
        if self.model.steps != before:
            self.build_step_rows(self.model.steps)
        self.log_entries.append(event)
        self.append_log(describe_event(self.cat, event))

    def refresh_run(self):
        m = self.model
        for s, (glyph, name) in self.step_rows.items():
            state = m.states.get(s, PENDING)
            glyph.configure(text=GLYPH[state], foreground=COLOR[state])
            name.configure(text=self.cat('step.' + s) + (f'  ({self.cat("ui.state_" + state)})'
                                                          if state in (SKIPPED, FAILED) else ''),
                           font=(self.ui_font, 10, 'bold') if state == RUNNING else (self.ui_font, 10))
        mode = m.mode or 'install'
        self.run_header.configure(text=self.cat('ui.running_' + mode if mode in ('install', 'resume', 'update')
                                                else 'ui.running_install'))
        if m.current and m.phase:
            text = self.cat(f'phase.{m.current}.{m.phase}')
            if m.total:
                text += '  ' + amount(self.cat, m.done, m.total, m.unit)
        elif m.current:
            text = self.cat('step.' + m.current)
        else:
            text = ''
        self.phase_label.configure(text=text)
        frac = m.fraction()
        if frac is None:
            if str(self.bar.cget('mode')) != 'indeterminate':
                self.bar.configure(mode='indeterminate')
                self.bar.start(15)
        else:
            if str(self.bar.cget('mode')) == 'indeterminate':
                self.bar.stop()
                self.bar.configure(mode='determinate')
            self.bar.configure(value=frac * 1000)
        self.space_label.configure(text=m.need_text(self.cat))
        self.warn_label.configure(text='\n'.join(self.cat(i, **p) for i, p in m.warnings))
        self.fit()   # new step rows and warnings make the screen taller

    def toggle_log(self):
        self.log_open = not self.log_open
        if self.log_open:
            self.log_frame.pack(fill='both', expand=True, pady=(8, 0))
        else:
            self.log_frame.pack_forget()
        self.bound = [b for b in self.bound if b[0] is not self.log_toggle]
        self.bind_text(self.log_toggle, 'text', 'ui.hide_log' if self.log_open else 'ui.show_log')
        self.fit()

    def clear_log(self):
        self.log_entries = []
        self.render_log()

    def render_log(self):
        """The whole log from the kept events in the current language (raw CLI lines stay as they are)."""
        self.log.configure(state='normal')
        self.log.delete('1.0', 'end')
        for entry in self.log_entries:
            text = entry if isinstance(entry, str) else describe_event(self.cat, entry)
            if text:
                self.log.insert('end', text + '\n')
        self.log.see('end')
        self.log.configure(state='disabled')

    def append_log(self, text):
        if text:
            self.log.configure(state='normal')
            self.log.insert('end', text + '\n')
            self.log.see('end')
            self.log.configure(state='disabled')

    def cancel(self):
        if self.process:
            self.cancel_button.configure(state='disabled')
            self.bound = [b for b in self.bound if b[0] is not self.cancel_button]
            self.bind_text(self.cancel_button, 'text', 'ui.cancelling')
            self.process.cancel()

    def on_close(self):
        """Save form paths before closing or confirming cancellation of a running setup. A download of a new setup
        is cancelled and given a moment to remove its partial files."""
        self.save_preferences()
        job = self.update_job
        if job is not None and not job.done():
            job.cancel()
            job.thread.join(3)
        if self.process:
            if not messagebox.askyesno(self.cat('ui.title'), self.cat('ui.confirm_cancel')):
                return
            self.closing = True
            self.cancel()
            return
        self.root.destroy()

    # ---- finish ---------------------------------------------------------------------------------------------------

    def refresh_finish(self):
        m = self.model
        result = m.result or 'ok'
        self.finish_title.configure(text=self.cat('ui.result_' + result))
        if result == 'ok':
            text = self.cat('ui.done_text', dest=m.dest)
        elif result == 'cancelled':
            text = self.cat('ui.cancelled_text')
        else:
            err = m.error or ('ui.process_died', {'code': m.exit_code}, None)
            text = self.cat(err[0], **err[1])
            if m.log_path:
                text += '\n\n' + self.cat('ui.log_file', path=m.log_path)
        self.finish_text.configure(text=text)
        for w in self.finish_steps.winfo_children():
            w.destroy()
        for s in m.steps:
            state = m.states.get(s, PENDING)
            ttk.Label(self.finish_steps, text=f'{GLYPH[state]}  {self.cat("step." + s)}',
                      foreground=COLOR[state]).pack(anchor='w')
        if result == 'ok':
            self.open_button.state(['!disabled'])
        else:
            self.open_button.state(['disabled' if not Path(m.dest or '.').is_dir() else '!disabled'])

    def open_folder(self):
        dest = self.model.dest
        if dest and Path(dest).is_dir():
            if os.name == 'nt':
                os.startfile(dest)
            else:
                subprocess.Popen(['xdg-open', dest], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                 start_new_session=True)

    # ---- a newer setup ---------------------------------------------------------------------------------------------

    def updating(self):
        """True while a new setup is downloaded, unpacked or started: the form's Start waits."""
        return (self.update_job is not None and not self.update_job.done()) or self.update_launched is not None

    def poll_update_check(self):
        check = self.update_check
        if check is None:
            return
        if not check.done():
            self.root.after(UPDATE_POLL_MS, self.poll_update_check)
            return
        self.update_check = None
        if check.result is not None:
            self.update_release = check.result
            self.refresh_update()

    def update_installable(self):
        """True when Download and update can work here: the release has this platform's file with its SHA-256, and
        this setup is a release that can put another beside it (selfupdate.can_install)."""
        r = self.update_release
        return r is not None and r.installable and selfupdate.can_install(self.layout.root)

    def refresh_update(self):
        """The banner over the form: hidden until the check found a newer release, then the offer, the progress of
        the download, or why it failed (kept as its id, so a language switch translates it again)."""
        r = self.update_release
        if r is None:
            if self.update_box.winfo_manager():
                self.update_box.pack_forget()
            return
        job, busy = self.update_job, self.updating()
        if job is not None and not job.done() and job.phase in ('download', 'unpack'):
            text = self.cat('ui.update_downloading' if job.phase == 'download' else 'ui.update_unpacking',
                            done=megabytes(job.done_bytes), total=megabytes(job.total))
            fraction = job.done_bytes / job.total if job.total else 0
        elif busy:
            text, fraction = self.cat('ui.update_starting'), 1
        else:
            text = self.cat('ui.update_available', version=r.version, current=self.layout.release.split('+')[0])
            if self.update_installable():
                text += '\n' + self.cat('ui.update_how', size=megabytes(r.size))
            else:
                text += '\n' + self.cat('ui.update_manual')
            if self.update_error is not None:
                reason = self.cat(self.update_error.id, **self.update_error.params)
                text += '\n\n' + self.cat('ui.update_failed', reason=reason)
            fraction = None
        self.update_text.configure(text=text)
        if fraction is None:
            self.update_bar.pack_forget()
        else:
            self.update_bar.configure(value=fraction * 1000)
            if not self.update_bar.winfo_manager():
                self.update_bar.pack(fill='x', pady=(6, 0), before=self.update_row)
        for b in (self.update_go, self.update_notes, self.update_stop):
            b.pack_forget()
        if not busy and self.update_installable():
            self.update_go.pack(side='left', padx=(0, 8))
        self.update_notes.pack(side='left', padx=(0, 8))
        if job is not None and not job.done():
            self.update_stop.pack(side='left')
            self.update_stop.state(['disabled' if job.cancel_event.is_set() else '!disabled'])
        self.start_button.state(['disabled' if busy else '!disabled'])
        if not self.update_box.winfo_manager():
            self.update_box.pack(fill='x', pady=(0, 10), before=self.form_intro)
        self.fit()

    def start_update(self):
        """Download and update: fetch the new setup in a thread; poll_update starts it once it is in place."""
        if not self.update_installable() or self.updating() or self.process:
            return
        self.save_preferences()
        self.update_error = None
        self.update_job = selfupdate.Install(self.update_release, selfupdate.places(self.layout.root),
                                             opener=selfupdate.opener_for(self.layout.release))
        self.refresh_update()
        self.root.after(POLL_MS, self.poll_update)

    def cancel_update(self):
        if self.update_job is not None:
            self.update_job.cancel()
            self.refresh_update()

    def poll_update(self):
        job = self.update_job
        if job is None:
            return
        if not job.done():
            self.refresh_update()
            self.root.after(POLL_MS, self.poll_update)
            return
        self.update_job = None
        if job.error is not None:   # a cancel shows the offer again; a failure says why under it
            self.update_error = None if isinstance(job.error, selfupdate.Cancelled) else job.error
            self.refresh_update()
            return
        self.launch_update(job.result)

    def launch_update(self, setup):
        """Start the new setup, on the install folder when that holds an installation (it updates it at once), else
        with the remembered fields only; watch_launch closes this window once it runs."""
        self.save_preferences()
        dest = self.vars['dest'].get().strip() if self.form().update_mode() else ''
        try:
            self.update_launched = (selfupdate.launch(setup, dest), setup)
        except OSError as e:
            self.update_error = selfupdate.UpdateError('ui.update_err_start', path=str(setup), detail=str(e))
            self.refresh_update()
            return
        self.refresh_update()
        self.root.after(UPDATE_LAUNCH_MS, self.watch_launch)

    def watch_launch(self):
        """The new setup still runs, or ended well: close. It ended with an error at once: say so and stay open."""
        proc, setup = self.update_launched
        code = proc.poll()
        if code in (None, 0):
            self.root.destroy()
            return
        self.update_launched = None
        self.update_error = selfupdate.UpdateError('ui.update_err_start', path=str(setup), detail=f'exit code {code}')
        self.refresh_update()

    def open_release_page(self):
        if self.update_release is not None:
            webbrowser.open(self.update_release.page)


def megabytes(n):
    """Bytes as whole decimal megabytes, the unit of the update banner."""
    return f'{(n or 0) / 1e6:.0f}'


# ---- self test ---------------------------------------------------------------------------------------------------

SAMPLE_START = {'type': 'start', 'release': 'selftest', 'mode': 'install', 'dest': 'Z:/selftest/XC2', 'log': 'D:\\log.txt',
                'steps': ['check', 'extract', 'lift', 'compile', 'prepare', 'cleanup']}
SAMPLE_RUN = [
    SAMPLE_START,
    {'type': 'plan', 'run': ['check', 'extract'], 'skip': {}},
    {'type': 'step', 'step': 'check', 'state': 'started'},
    {'type': 'progress', 'step': 'check', 'phase': 'inputs'},
    {'type': 'space', 'dest': 'Z:/selftest/XC2', 'need': 36_400_000_000, 'free': 210_000_000_000, 'temp': 'C:\\t',
     'temp_need': 0, 'temp_free': 0, 'same_disk': True},
    {'type': 'warning', 'id': 'warn.lang_fonts_unchecked', 'params': {'lang': 'zh-TW'}},
    {'type': 'step', 'step': 'check', 'state': 'done', 'seconds': 12.0},
    {'type': 'step', 'step': 'extract', 'state': 'started'},
    {'type': 'progress', 'step': 'extract', 'phase': 'copy', 'done': 6_000_000_000, 'total': 16_000_000_000,
     'unit': 'bytes'},
]


SAMPLE_OK = [SAMPLE_START, {'type': 'plan', 'run': ['check', 'extract'], 'skip': {'lift': 'current', 'compile': 'current',
                                                                       'prepare': 'current', 'cleanup': 'not_needed'}},
             {'type': 'step', 'step': 'check', 'state': 'started'},
             {'type': 'step', 'step': 'check', 'state': 'done', 'seconds': 1.0},
             {'type': 'step', 'step': 'extract', 'state': 'started'},
             {'type': 'step', 'step': 'extract', 'state': 'done', 'seconds': 1.0},
             {'type': 'step', 'step': 'lift', 'state': 'skipped', 'reason': 'current'},
             {'type': 'step', 'step': 'compile', 'state': 'skipped', 'reason': 'current'},
             {'type': 'step', 'step': 'prepare', 'state': 'skipped', 'reason': 'current'},
             {'type': 'step', 'step': 'cleanup', 'state': 'done', 'seconds': 0.1},
             {'type': 'end', 'result': 'ok', 'seconds': 3}]


def grab(root, path):
    if ImageGrab is None:
        raise SystemExit('--shots needs Pillow')
    root.attributes('-topmost', True)
    root.update()
    x, y, w, h = root.winfo_rootx(), root.winfo_rooty(), root.winfo_width(), root.winfo_height()
    ImageGrab.grab(bbox=(x, y, x + w, y + h), all_screens=True).save(path)


def selftest(layout, shots=None):
    """Every screen in every UI language; the window closes itself. Returns 0 when nothing raised."""
    fix_tcl_paths()
    root = tk.Tk()
    root.geometry('+60+40')
    app = App(root, layout, remember=False, ui_lang='en')
    steps, mixed, banners = [], [], []
    newer = selfupdate.Release('9.9.9', 'https://github.com/selftest/selftest/releases/tag/v9.9.9',
                               'XC2-Setup-9.9.9-windows.zip', 'https://github.com/selftest/selftest/releases/download/'
                               'v9.9.9/XC2-Setup-9.9.9-windows.zip', 182_647_072, '0' * 64)

    def shot(name):
        root.update()
        if shots:
            Path(shots).mkdir(parents=True, exist_ok=True)
            grab(root, Path(shots) / f'{name}.png')

    def run_all():
        for lang in UI_LANGUAGES:
            app.ui_var.set(lang)
            app.switch_language()
            tag = lang
            app.vars['dest'].set('Z:/selftest/XC2')
            app.vars['base'].set('Z:/selftest/xc2.nsp')
            app.vars['update'].set('Z:/selftest/xc2-3.0.1.nsp')
            app.set_dlc([f'Z:/selftest/xc2-dlc{i}.nsp' for i in (1, 2, 3)])
            app.vars['keys'].set('Z:/selftest/prod.keys')
            app.show('form')
            app.start()   # missing files: shows the problems
            steps.append(app.form_error.cget('text'))
            shot(f'form-{tag}')
            app.update_release = newer   # the banner a newer release brings, then with a failed attempt under it
            app.refresh_update()
            shot(f'form-update-{tag}')
            app.update_error = selfupdate.UpdateError('ui.update_err_damaged')
            app.refresh_update()
            banners.append('9.9.9' in app.update_text.cget('text') and bool(app.update_box.winfo_manager()))
            shot(f'form-update-failed-{tag}')
            app.update_release = app.update_error = None
            app.refresh_update()
            banners.append(not app.update_box.winfo_manager())
            app.model = Model()
            app.clear_log()
            app.build_step_rows(app.model.steps)
            app.show('run')
            for e in SAMPLE_RUN:
                app.feed(json.dumps(e))
            app.log_open = False
            app.toggle_log()
            app.refresh_run()
            shot(f'run-{tag}')
            if lang == 'en':   # the log follows the window language: no English line may remain after the switch
                app.ui_var.set('zh-Hans')
                app.switch_language()
                text = app.log.get('1.0', 'end')
                mixed.append('Checking' in text or 'Extracting' in text or '提取游戏文件' not in text)
                app.ui_var.set('en')
                app.switch_language()
            app.model = Model()
            for e in SAMPLE_OK:
                app.model.apply(e)
            app.model.dest = 'Z:/selftest/XC2'
            app.model.finish(0)
            app.refresh_finish()
            app.show('finish')
            shot(f'finish-ok-{tag}')
            app.model = Model()
            for e in SAMPLE_RUN[:3] + [{'type': 'error', 'id': 'check.disk_space', 'step': 'check',
                                        'params': {'path': 'Z:/selftest/XC2', 'need_gb': 36.4, 'free_gb': 20.1}},
                                       {'type': 'end', 'result': 'failed', 'seconds': 3}]:
                app.model.apply(e)
            app.model.finish(1)
            app.refresh_finish()
            shot(f'finish-failed-{tag}')
            app.model = Model()
            app.model.finish(3)
            app.refresh_finish()
            shot(f'finish-cancelled-{tag}')
            app.toggle_log()
        root.destroy()

    root.after(200, run_all)
    root.after(60000, root.destroy)   # never leaves a window open
    root.mainloop()
    return 0 if (len(steps) == len(UI_LANGUAGES) and all(steps) and mixed == [False]
                 and len(banners) == 2 * len(UI_LANGUAGES) and all(banners)) else 1


def mod_code(argv):
    layout = layouts.find()
    return subprocess.run([str(layout.python), str(layout.tools / 'mod_code.py'), '--runtime', str(layout.runtime),
                           '--clang', str(layout.clang), *(['--sysroot', str(layout.sysroot)] if layout.sysroot else []),
                           *argv]).returncode


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if argv[:1] == ['--mod-code']:
        return mod_code(argv[1:])
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--selftest', action='store_true')
    ap.add_argument('--shots', type=Path)
    ap.add_argument('--lang', choices=UI_LANGUAGES)
    ap.add_argument('--root', type=Path)
    ap.add_argument('--update-install', metavar='DIR')
    ap.add_argument('--no-update-check', action='store_true')
    # an older setup starts this one with the options it knew; one this setup no longer knows must not keep it shut
    args, _unknown = ap.parse_known_args(argv)
    layout = layouts.find(args.root)
    if args.selftest:
        return selftest(layout, args.shots)
    fix_tcl_paths()
    root = tk.Tk()
    App(root, layout, ui_lang=args.lang or system_ui_language(), update_check=not args.no_update_check,
        update_install=args.update_install)
    root.mainloop()
    return 0


if __name__ == '__main__':
    sys.exit(main())

"""The installer window without Tk: text catalogs, the form, the event model and the CLI subprocess.

gui.py draws; everything it decides lives here so tests/installer_gui_test.py runs it headless.

    Catalog      text of an id in the window language (installer/text/<lang>.json), English when that lacks it
    Form         what the player entered; command() and problems() build and check the CLI call
    LanguageProbe  runs `python -m installer.probe` on the chosen game files in a thread: the languages they have
    Model        folds the CLI's JSON events (events.py) into step states, progress, space, errors and the result
    Process      runs `python -m installer ...`, cancels it with Ctrl+Break and feeds lines to a queue
"""
import ctypes
import json
import os
import queue
import signal
import subprocess
import sys
import threading
import time
from dataclasses import dataclass
from pathlib import Path

from . import ini
from . import state as statefile
from .events import render

TEXT = Path(__file__).resolve().parent / 'text'
UI_LANGUAGES = ('zh-Hans', 'zh-Hant', 'en')   # the window's languages: a catalog installer/text/<lang>.json each
STEP_ORDER = ('check', 'kit', 'extract', 'lift', 'compile', 'prepare', 'cleanup')
# message parameter -> catalog id prefix of the names that replace its raw values
PARAM_NAMES = {'lang': 'lang.', 'known': 'lang.', 'step': 'step.', 'input': 'param.input.',
               'release': 'param.region.', 'base': 'param.region.', 'update': 'param.region.',
               'dlc': 'param.region.', 'game': 'param.region.', 'region': 'param.region.'}
LANG_ZH = 0x04   # primary language id of Chinese in a Windows LANGID
SUBLANG_ZH_TRADITIONAL = (0x01, 0x03, 0x05)   # Traditional (TW), Hong Kong, Macau


def load_texts(lang):
    path = TEXT / f'{lang}.json'
    return json.loads(path.read_text(encoding='utf-8')) if path.is_file() else {}


def is_nup(path):
    """True for a .nup package (tools/xc2_nup.py MAGIC): it needs no keys and may hold the update."""
    try:
        with open(path, 'rb') as f:
            return f.read(4) == b'NUP\x01'
    except OSError:
        return False


class Catalog:
    """Window text: ids from text/<lang>.json, then text/en.json, then the id itself."""

    def __init__(self, lang='en'):
        self.english = load_texts('en')
        self.set_language(lang)

    def set_language(self, lang):
        self.lang = lang if lang in UI_LANGUAGES else 'en'
        self.texts = load_texts(self.lang)

    def has(self, id):
        return id in self.texts or id in self.english

    def __call__(self, id, **params):
        text = self.texts.get(id) or self.english.get(id)
        if text is None:
            return id
        return render({id: text}, id, {k: self.param(k, v) for k, v in params.items()})

    def param(self, name, value):
        """A message parameter as the player should read it: language codes, step ids and input names become the
        catalog's names (the ones the pickers and the step list show); the rest stays as it is."""
        prefix = PARAM_NAMES.get(name)
        if prefix:
            if isinstance(value, (list, tuple)):
                return ', '.join(self.param(name, v) for v in value)
            ident = prefix + str(value)
            if self.has(ident):
                return self(ident)
            if name == 'known':
                return ', '.join(self(prefix + c) if self.has(prefix + c) else c for c in str(value).split(', '))
        return flat(value)


def flat(value):
    return ', '.join(str(v) for v in value) if isinstance(value, (list, tuple)) else value


def ui_language_for_locale(loc):
    """'zh-Hans', 'zh-Hant' or 'en' from a POSIX/BCP-47 locale string."""
    loc = (loc or '').strip().lower().replace('-', '_')
    parts = loc.split('.')[0].split('@')[0].split('_')
    if parts[0] != 'zh':
        return 'en'
    script, region = '', ''
    for part in parts[1:]:
        if len(part) == 1:   # extensions and private use do not change the locale's script or region
            break
        if len(part) == 4 and not script:
            script = part
        elif len(part) == 2 and not region:
            region = part
    if script in ('hans', 'hant'):
        return 'zh-Hans' if script == 'hans' else 'zh-Hant'
    return 'zh-Hant' if region in ('tw', 'hk', 'mo') else 'zh-Hans'


def system_ui_language():
    """'zh-Hans', 'zh-Hant' or 'en' from the OS display language (Windows; elsewhere LC_ALL, LC_MESSAGES or LANG)."""
    if os.name != 'nt':
        return ui_language_for_locale(os.environ.get('LC_ALL') or os.environ.get('LC_MESSAGES') or os.environ.get('LANG') or '')
    try:
        langid = ctypes.windll.kernel32.GetUserDefaultUILanguage()
    except (AttributeError, OSError):
        return 'en'
    if (langid & 0x3ff) != LANG_ZH:
        return 'en'
    return 'zh-Hant' if ((langid >> 10) & 0x3f) in SUBLANG_ZH_TRADITIONAL else 'zh-Hans'


def default_game_language(ui_lang='en'):
    """Default game language before the game files are read; the probe then keeps it if offered or falls back to
    ini.default_language."""
    if ui_lang == 'zh-Hans':
        return 'zh-CN'
    if ui_lang == 'zh-Hant':
        return 'zh-TW'
    return 'en-US'


def gib(n):
    """Bytes as decimal gigabytes with one digit, the unit the check.disk_space message uses."""
    return f'{n / 1e9:.1f}'


def amount(cat, done, total, unit):
    """'6.0 / 16.0 GB', '120 / 4000 files'..., the progress of a phase whose size is known."""
    if unit == 'bytes':
        return cat('ui.amount_bytes', done=gib(done or 0), total=gib(total))
    id = f'ui.amount_{unit}'
    return cat(id if cat.has(id) else 'ui.amount_other', done=done or 0, total=total, unit=unit or '')


# ---- the form ----------------------------------------------------------------------------------------------------

def available_sources(saved):
    """Restore only usable source sets. Users can remove the dumps after installation."""
    saved = saved.copy()
    for field in ('base', 'update', 'keys'):
        saved[field] = saved[field].strip()
    if not saved['keys'] or not Path(saved['keys']).is_file():
        saved['keys'] = ''
        saved['dlc'] = []
    else:
        saved['dlc'] = [p for p in saved['dlc'] if Path(p).is_file()]
    if any(saved[k] and not Path(saved[k]).is_file() for k in ('base', 'update')) or (
            saved['base'] and not is_nup(saved['base']) and not saved['keys']):
        saved['base'] = saved['update'] = ''
    return saved


@dataclass
class Form:
    base: str = ''
    update: str = ''
    dlc: tuple = ()        # optional: the add-on content NSPs, any number
    keys: str = ''
    lang: str = ''
    dest: str = ''
    languages: tuple = ()  # the languages the chosen game files have (LanguageProbe); empty while unknown

    def installed_state(self):
        """The recorded state of the install folder (xc2-install.json), or None. Never raises."""
        if not self.dest.strip():
            return None
        try:
            return statefile.load(Path(self.dest.strip()))
        except statefile.StateError:
            return None

    def update_mode(self):
        return self.installed_state() is not None

    def problems(self):
        """Ids of the entries that are missing or wrong, in screen order. A folder with xc2-install.json needs only
        itself; the CLI asks for the game files when it must extract again."""
        found = []
        update = self.update_mode()
        if not self.dest.strip():
            found.append('ui.need_dest')
        nup = is_nup(self.base.strip()) if self.base.strip() else False
        if not update:
            # a .nup needs no keys, and its update may be inside it (the CLI says so when it is not)
            for name in ('base',) if nup else ('base', 'update', 'keys'):
                value = getattr(self, name).strip()
                if not value:
                    found.append(f'ui.need_{name}')
                elif not Path(value).is_file():
                    found.append(f'ui.missing_{name}')
            if self.lang not in ini.LANGUAGES:
                found.append('ui.need_lang')
            elif self.languages and self.lang not in self.languages:
                found.append('ui.lang_not_in_game')
        else:
            for name in ('base', 'update', 'keys'):
                value = getattr(self, name).strip()
                if value and not Path(value).is_file():
                    found.append(f'ui.missing_{name}')
            if self.dlc_paths() and not self.keys.strip():   # add-ons are encrypted: adding them needs the keys
                found.append('ui.need_keys')
        if not update and nup:   # a chosen update or keys file must still exist; add-on NSPs need the keys
            for name in ('update', 'keys'):
                value = getattr(self, name).strip()
                if value and not Path(value).is_file():
                    found.append(f'ui.missing_{name}')
            if self.dlc_paths() and not self.keys.strip():
                found.append('ui.need_keys')
        if any(not Path(p).is_file() for p in self.dlc_paths()):
            found.append('ui.missing_dlc')
        return found

    def dlc_paths(self):
        return [p.strip() for p in self.dlc if p.strip()]

    def command(self, python, root=None, temp=None, verify=False):
        cmd = [str(python), '-m', 'installer']
        for flag, value in (('--base', self.base), ('--update', self.update), ('--keys', self.keys),
                            ('--lang', self.lang), ('--dest', self.dest)):
            if value.strip():
                cmd += [flag, value.strip()]
        if self.dlc_paths():
            cmd += ['--dlc', *self.dlc_paths()]
        if root:
            cmd += ['--root', str(root)]
        if temp:
            cmd += ['--temp', str(temp)]
        if verify:
            cmd.append('--verify')
        return cmd


# ---- the languages of the game files -----------------------------------------------------------------------------

def probe_inputs(base, update, keys):
    """(base, update or None, keys) the probe reads, or None while the base game or the keys are not chosen files. An
    update that is not a file yet is left out: the base's languages show until it is. A .nup needs no keys (None)."""
    base, update, keys = base.strip(), update.strip(), keys.strip()
    if base and Path(base).is_file() and is_nup(base):
        return base, (update if update and Path(update).is_file() else None), None
    if not base or not keys or not Path(base).is_file() or not Path(keys).is_file():
        return None
    return base, (update if update and Path(update).is_file() else None), keys


def probe_command(python, inputs):
    base, update, keys = inputs
    cmd = [str(python), '-m', 'installer.probe', '--base', base] + (['--keys', keys] if keys else [])
    return cmd + ['--update', update] if update else cmd


def parse_probe(output):
    """The probe's event (installer/probe.py): its last JSON line, or None when it printed none."""
    for line in reversed(output.splitlines()):
        event = parse_line(line)
        if event and event['type'] in ('languages', 'error'):
            return event
    return None


class LanguageProbe:
    """One probe run in a thread. done() is True once result holds its event (an error event when it failed)."""

    def __init__(self, python, inputs, cwd=None, timeout=300):
        self.inputs, self.result = inputs, None
        self.command, self.cwd, self.timeout = probe_command(python, inputs), cwd, timeout
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def run(self):
        flags = CREATE_NO_WINDOW if os.name == 'nt' else 0
        env = dict(os.environ, PYTHONIOENCODING='utf-8', PYTHONUTF8='1')
        try:
            r = subprocess.run(self.command, cwd=self.cwd, env=env, stdin=subprocess.DEVNULL, capture_output=True,
                               timeout=self.timeout, creationflags=flags)
            out = r.stdout.decode('utf-8', errors='replace')
            event = parse_probe(out)
            if event is None:
                tail = (out + r.stderr.decode('utf-8', errors='replace')).strip()[-300:]
                event = {'type': 'error', 'id': 'check.languages_unreadable', 'params': {'detail': tail}}
        except (OSError, subprocess.SubprocessError) as e:
            event = {'type': 'error', 'id': 'check.languages_unreadable', 'params': {'detail': str(e)}}
        self.result = event

    def done(self):
        return self.result is not None


# ---- events -> state ---------------------------------------------------------------------------------------------

PENDING, RUNNING, DONE, SKIPPED, FAILED = 'pending', 'running', 'done', 'skipped', 'failed'


def parse_line(line):
    """The event dict of a stdout line, or None when it is not a JSON event (a traceback line, noise)."""
    line = line.strip()
    if not line.startswith('{'):
        return None
    try:
        event = json.loads(line)
    except ValueError:
        return None
    return event if isinstance(event, dict) and isinstance(event.get('type'), str) else None


class Model:
    """What the window shows, folded from events. apply() takes one event; nothing else mutates it."""

    def __init__(self):
        self.steps = list(STEP_ORDER)
        self.states = {s: PENDING for s in self.steps}
        self.mode = ''
        self.release = ''
        self.log_path = ''
        self.dest = ''
        self.current = None          # step id running
        self.phase = None
        self.done = self.total = None
        self.unit = None
        self.space = None            # the space event
        self.warnings = []           # (id, params)
        self.error = None            # (id, params, step)
        self.result = None           # ok | failed | cancelled once the end event arrived
        self.seconds = None
        self.exit_code = None

    def apply(self, e):
        kind = e['type']
        if kind == 'start':
            self.__init__()   # a new run: nothing of an earlier one stays
            self.steps = list(e.get('steps') or STEP_ORDER)
            self.states = {s: PENDING for s in self.steps}
            self.mode, self.release = e.get('mode', ''), e.get('release', '')
            self.log_path, self.dest = e.get('log', ''), e.get('dest', '')
        elif kind == 'plan':
            for s, reason in (e.get('skip') or {}).items():
                if s in self.states and self.states[s] == PENDING:
                    self.states[s] = SKIPPED
        elif kind == 'step':
            s, state = e.get('step'), e.get('state')
            if s not in self.states:
                self.states[s] = PENDING
                self.steps.append(s)
            if state == 'started':
                self.states[s], self.current = RUNNING, s
                self.phase = self.done = self.total = self.unit = None
            elif state == 'done':
                self.states[s] = DONE
                self.current = None if self.current == s else self.current
            elif state == 'skipped':
                self.states[s] = SKIPPED
        elif kind == 'progress':
            if e.get('step') in self.states and self.states[e['step']] == PENDING:
                self.states[e['step']] = RUNNING
            self.current = e.get('step', self.current)
            self.phase = e.get('phase')
            self.done, self.total, self.unit = e.get('done'), e.get('total'), e.get('unit')
        elif kind == 'space':
            self.space = e
        elif kind == 'warning':
            self.warnings.append((e.get('id', ''), e.get('params') or {}))
        elif kind == 'error':
            self.error = (e.get('id', ''), e.get('params') or {}, e.get('step'))
            if e.get('step') in self.states:
                self.states[e['step']] = FAILED
        elif kind == 'end':
            self.result = e.get('result')
            self.seconds = e.get('seconds')
            self.current = None

    def fraction(self):
        """0..1 of the current phase, or None when its size is unknown."""
        if self.total:
            return max(0.0, min(1.0, (self.done or 0) / self.total))
        return None

    def finish(self, exit_code):
        """The process ended. A missing end event (the process died) counts as failed, or cancelled on exit code 3."""
        self.exit_code = exit_code
        if self.result is None:
            self.result = 'cancelled' if exit_code == 3 else 'failed'
        if self.result == 'failed' and self.error is None:
            self.error = ('ui.process_died', {'code': exit_code}, self.current)
        for s, state in self.states.items():
            if state == RUNNING:
                self.states[s] = FAILED if self.result == 'failed' else PENDING

    def need_text(self, cat):
        """The space line, or '' before the check step reported."""
        sp = self.space
        if not sp:
            return ''
        key = 'ui.space_one' if sp.get('same_disk') or not sp.get('temp_need') else 'ui.space_two'
        return cat(key, path=sp.get('dest', ''), need=gib(sp.get('need', 0)), free=gib(sp.get('free', 0)),
                   temp=sp.get('temp', ''), temp_need=gib(sp.get('temp_need', 0)),
                   temp_free=gib(sp.get('temp_free', 0)))


def describe_event(cat, e):
    """One log line for an event, in the window language."""
    kind = e['type']
    if kind == 'step':
        text = f'{cat("step." + e["step"])}: {cat("ui.state_" + e["state"])}'
        if 'seconds' in e:
            text += f' ({cat("ui.seconds", n=format(e["seconds"], ".1f"))})'
        elif e.get('reason'):
            text += f' ({e["reason"]})'
        return text
    if kind == 'progress':
        text = cat(f'phase.{e["step"]}.{e["phase"]}')
        if e.get('total'):
            text += '  ' + amount(cat, e.get('done'), e['total'], e.get('unit'))
        return text
    if kind in ('warning', 'error'):
        return f'{cat("ui.log_" + kind)}: {cat(e["id"], **(e.get("params") or {}))}'
    if kind == 'space':
        return cat('ui.log_space', need=gib(e.get('need', 0)), free=gib(e.get('free', 0)))
    if kind == 'end':
        return f'{cat("ui.log_end")}: {cat("ui.result_" + str(e.get("result")))}'
    return ''


# ---- the CLI subprocess ------------------------------------------------------------------------------------------

CREATE_NEW_PROCESS_GROUP = 0x200
CREATE_NO_WINDOW = 0x08000000

_BREAK = """
import ctypes, sys, time
k = ctypes.windll.kernel32
pid = int(sys.argv[1])
k.FreeConsole()
if k.AttachConsole(pid):
    k.SetConsoleCtrlHandler(None, True)
    k.GenerateConsoleCtrlEvent(1, pid)
    time.sleep(1)
    k.FreeConsole()
else:
    sys.exit(1)
"""


def send_break(proc, python=None):
    """Ctrl+Break to the process group of proc (started with CREATE_NEW_PROCESS_GROUP). The window itself may have no
    console (pythonw), so a short helper process attaches to the child's console and sends it. Elsewhere SIGTERM to
    proc's session (Process starts it in one of its own), which installer/cli.py handles as Ctrl+Break."""
    if os.name != 'nt':
        try:
            os.killpg(proc.pid, signal.SIGTERM)
            return True
        except OSError:
            return False
    helper = [str(python or sys.executable), '-c', _BREAK, str(proc.pid)]
    flags = CREATE_NO_WINDOW if os.name == 'nt' else 0
    r = subprocess.run(helper, creationflags=flags, capture_output=True)
    return r.returncode == 0


class Process:
    """`python -m installer ...` with its stdout lines going to self.lines (a queue).

    poll() returns the exit code once the process ended and its output is drained, else None."""

    def __init__(self, command, cwd=None, helper_python=None, creationflags=None):
        self.command = command
        self.helper_python = helper_python
        self.lines = queue.Queue()
        env = dict(os.environ, PYTHONIOENCODING='utf-8', PYTHONUTF8='1', PYTHONUNBUFFERED='1')
        if os.name == 'nt':
            flags = (CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW) if creationflags is None else creationflags
            group = {'creationflags': flags}
        else:
            group = {'start_new_session': True}
        self.proc = subprocess.Popen(command, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT, **group)
        self.cancelled_at = None
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def read(self):
        for raw in iter(self.proc.stdout.readline, b''):
            self.lines.put(raw.decode('utf-8', errors='replace'))
        self.proc.stdout.close()

    def cancel(self):
        if self.cancelled_at is None and self.proc.poll() is None:
            self.cancelled_at = time.monotonic()
            send_break(self.proc, self.helper_python)

    def poll(self):
        code = self.proc.poll()
        if code is not None and not self.reader.is_alive() and self.lines.empty():
            return code
        return None

    def kill(self):
        if self.proc.poll() is None:
            self.proc.kill()

"""Progress events: one JSON object per line on stdout for the window and tests, the same in English to a log file.

Every event has "type" and "t" (seconds since the start). Types:

    start     release, mode (install, resume, update), dest, log, steps (the step ids in order)
    step      step, state: started | done (seconds) | skipped (reason: current, not_needed)
    progress  step, phase, and done/total/unit (bytes, chunks, objects, shaders) when the amount is known
    space     dest, need, free (bytes on the install disk; with the temp folder on the same disk need includes it),
              temp, temp_need, temp_free, same_disk
    warning   id, params
    error     id, params, step (absent outside a step)
    end       result: ok | failed | cancelled, seconds

Text is never the payload: ids name a step ("step.<id>"), a phase ("phase.<step>.<phase>") or a message ("<id>"),
and installer/text/en.json holds their English text with {param} placeholders. The log renders events with it.
"""
import json
import os
import sys
import threading
import time
from pathlib import Path

CATALOG = Path(__file__).resolve().parent / 'text' / 'en.json'
PROGRESS_EVERY = 0.5   # seconds between two progress events of one phase


def load_catalog(path=CATALOG):
    return json.loads(path.read_text(encoding='utf-8'))


GAME_EXE = 'xc2.exe' if os.name == 'nt' else 'xc2'   # {game_exe} in the catalogs


def render(catalog, id, params=None):
    """The English text of id, or the id itself when the catalog lacks it."""
    text = catalog.get(id, id)
    try:
        return text.format(**{'game_exe': GAME_EXE, **(params or {})})
    except (KeyError, IndexError, ValueError):
        return f'{text} {params}'


class Reporter:
    def __init__(self, out=None, log_path=None):
        self.out = out or sys.stdout
        self.t0 = time.monotonic()
        self.catalog = load_catalog()
        self.lock = threading.Lock()
        self.log_file = None
        self.last_progress = {}
        if log_path:
            Path(log_path).parent.mkdir(parents=True, exist_ok=True)
            self.log_file = open(log_path, 'a', encoding='utf-8', buffering=1)
        self.log_path = log_path

    def elapsed(self):
        return time.monotonic() - self.t0

    def log(self, text):
        """A line for the log file only."""
        if self.log_file:
            with self.lock:
                self.log_file.write(f'[{self.elapsed():8.1f}] {text}\n')

    def emit(self, type, **fields):
        event = {'type': type, 't': round(self.elapsed(), 2), **fields}
        with self.lock:
            self.write(event)
        self.log(self.describe(event))
        return event

    def write(self, event):
        """The event on stdout as a JSON line. LauncherReporter changes only this."""
        self.out.write(json.dumps(event, ensure_ascii=False) + '\n')
        self.out.flush()

    def describe(self, e):
        c = self.catalog
        kind = e['type']
        if kind == 'step':
            name = render(c, 'step.' + e['step'])
            extra = f' ({e["seconds"]:.1f} s)' if 'seconds' in e else f' ({e["reason"]})' if 'reason' in e else ''
            return f'{name}: {e["state"]}{extra}'
        if kind == 'progress':
            text = render(c, f'phase.{e["step"]}.{e["phase"]}')
            if e.get('total'):
                text += f' {e["done"]}/{e["total"]} {e.get("unit", "")}'.rstrip()
            return text
        if kind in ('warning', 'error'):
            return f'{kind}: {render(c, e["id"], e.get("params"))} [{e["id"]}]'
        return json.dumps(e, ensure_ascii=False)

    def step(self, step, state, **fields):
        return self.emit('step', step=step, state=state, **fields)

    def progress(self, step, phase, done=None, total=None, unit=None, force=False):
        """A progress event, at most one per PROGRESS_EVERY per phase unless it is the first or the last."""
        now = time.monotonic()
        key = (step, phase)
        last = self.last_progress.get(key)
        final = total is not None and done is not None and done >= total
        if last is not None and not final and not force and now - last < PROGRESS_EVERY:
            return None
        self.last_progress[key] = now
        fields = {'step': step, 'phase': phase}
        if done is not None:
            fields['done'] = done
        if total is not None:
            fields['total'] = total
        if unit:
            fields['unit'] = unit
        return self.emit('progress', **fields)

    def warning(self, id, **params):
        return self.emit('warning', id=id, params=params)

    def error(self, id, params, step=None):
        fields = {'id': id, 'params': params}
        if step:
            fields['step'] = step
        return self.emit('error', **fields)

    def close(self):
        if self.log_file:
            self.log_file.close()
            self.log_file = None


class LauncherReporter(Reporter):
    """Prints `progress <0 to 1> <text>` lines instead of JSON events, the format RecompLauncher's prepare step reads
    (--progress-lines). The fraction counts finished steps plus the share of the running one, so a long step moves the
    bar slowly. Errors go to stderr. A wrong-input line identifies a field the user can correct."""

    def __init__(self, out=None, log_path=None, err=None, inputs=None):
        super().__init__(out=out, log_path=log_path)
        self.inputs = inputs or {}
        self.err = err or sys.stderr
        self.steps = []
        self.index = 0

    def fraction(self, inside=0.0):
        if not self.steps:
            return 0.0
        return min(1.0, (self.index + inside) / len(self.steps))

    def line(self, fraction, text):
        self.out.write(f'progress {fraction:.3f} {text}\n')
        self.out.flush()

    def wrong_input(self, id_, params):
        if not id_.startswith('check.'):
            return None
        # The file that failed to decrypt can be perfectly good.
        if id_.startswith('check.keys_') or id_ == 'check.dlc_keys_needed':
            return 'keys'
        if id_ in ('check.input_missing', 'check.input_damaged', 'check.file_unreadable',
                   'check.base_wrong_version', 'check.update_wrong_version',
                   'check.nup_no_npdm', 'check.dlc_not_game', 'check.dlc_other_region') and params.get('path'):
            # A .nup can contain several inputs. A single path may also be selected twice.
            path = Path(params['path'])
            matches = [name for name, value in self.inputs.items() if value == path]
            return matches[0] if len(matches) == 1 else None
        if id_.startswith('check.base_') or id_ == 'check.nup_no_base':
            return 'base'
        if id_.startswith('check.update_'):
            return 'update' if self.inputs.get('update') else None
        if id_ in ('check.not_game_file', 'check.ticket_personalized', 'check.ticket_missing', 'check.file_unreadable'):
            name = params.get('input')
            return name if name in ('base', 'update', 'keys') else None
        return None

    def write(self, event):
        kind = event['type']
        if kind == 'start':
            self.steps = event['steps']
        elif kind == 'step':
            self.write_step(event)
        elif kind == 'progress':
            self.write_progress(event)
        elif kind == 'error':
            params = event.get('params') or {}
            text = ' '.join(render(self.catalog, event['id'], params).splitlines())
            self.err.write(text + '\n')
            self.err.flush()
            field = self.wrong_input(event['id'], params)
            if field:
                self.out.write(f'wrong-input {field} {text}\n')
                self.out.flush()

    def write_step(self, event):
        name = render(self.catalog, 'step.' + event['step'])
        self.index = self.steps.index(event['step'])
        finished = event['state'] != 'started'
        self.line(self.fraction(1.0 if finished else 0.0), name)

    def write_progress(self, event):
        text = render(self.catalog, f'phase.{event["step"]}.{event["phase"]}')
        total = event.get('total')
        inside = event.get('done', 0) / total if total else 0.0
        self.line(self.fraction(min(inside, 1.0)), text)

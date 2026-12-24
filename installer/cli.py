"""Command line: python -m installer --base FILE --update FILE --keys FILE [--dlc FILE ...] --lang CODE --dest DIR
                                     [--root DIR] [--temp DIR] [--verify] [--progress-lines]

A first install needs every option but --lang (with a .nup as --base: no --keys, and --update only when the .nup
has no update), which defaults to en-US, or Japanese when the game files have no
English (the Japanese release). The language must be one the game files have text for: the Americas and Europe release
has English, French, German, Italian, Spanish and Korean, the Japanese one Japanese and Chinese (python -m
installer.probe lists them). On a folder with xc2-install.json (resume after a cancel or failure, or update with a
newer release) only --dest is needed: without --lang the existing configuration's language is kept, using the
recorded one only if the configuration is missing. Game files are needed only when extraction has to run again.
Prints JSON events on stdout (events.py). Exit code: 0 done, 1 failed,
2 bad command line, 3 cancelled (Ctrl+C or Ctrl+Break).
"""
import argparse
import signal
import sys
import time
from pathlib import Path

from . import layout as layouts
from . import state as statefile
from .events import LauncherReporter, Reporter
from .runner import Context, run_steps
from .steps import adopt_old_temp, all_steps

EXIT = {'ok': 0, 'failed': 1, 'cancelled': 3}


class Parser(argparse.ArgumentParser):
    def error(self, message):
        Reporter().error('cli.usage', {'detail': message})
        sys.exit(2)


def cancel(signum, frame):
    raise KeyboardInterrupt


def main(argv=None):
    ap = Parser(prog='python -m installer', description=__doc__.splitlines()[0])
    ap.add_argument('--base', type=Path, help='base game: a .nup (no keys; it may hold the update and add-on '
                                              'content), or an XCI or NSP')
    ap.add_argument('--update', type=Path, help='3.0.1 update: an NSP, or a second .nup when the base game .nup '
                                                'has none')
    # Older manifests repeat --dlc. Named slots preserve gaps when optional launcher inputs are omitted.
    ap.add_argument('--dlc', type=Path, nargs='*', action='extend', help='add-on content NSPs (optional)')
    slots = ('dlc1', 'dlc2', 'dlc3', 'dlc4', 'dlc5', 'dlc6', 'torna')
    for slot in slots:
        ap.add_argument('--' + slot, type=Path, help=argparse.SUPPRESS)
    ap.add_argument('--keys', type=Path, help='prod.keys (only for XCI and NSP files)')
    ap.add_argument('--lang', help='game language, a Switch language code (en-US, en-GB, ja, de, fr, ...)')
    ap.add_argument('--dest', type=Path, required=True, help='install folder')
    ap.add_argument('--root', type=Path, help='release folder or repository (default: the folder above installer/)')
    ap.add_argument('--temp', type=Path, help='temp folder (default: build-cache/work in the install folder on Windows, '
                                              '.setup-temp in it on Linux, build/install-temp in a repository)')
    ap.add_argument('--verify', action='store_true', help='hash every kept file, also those this release made (an update otherwise keeps the RomFS by its '
                              'recorded size and time)')
    ap.add_argument('--progress-lines', action='store_true', help='print "progress <0 to 1> <text>" lines instead of JSON '
                                                                  'events (RecompLauncher)')
    args = ap.parse_args(argv)
    addons = {slot: getattr(args, slot) for slot in slots if getattr(args, slot) is not None}
    if addons:
        args.dlc = (args.dlc or []) + list(addons.values())

    # The window cancels with Ctrl+Break to the installer's process group (CREATE_NEW_PROCESS_GROUP), which also reaches
    # the tools it runs; Python's default for it ends the process without recording anything.
    for name in ('SIGBREAK', 'SIGTERM'):
        if hasattr(signal, name):
            signal.signal(getattr(signal, name), cancel)
    layout = layouts.find(args.root)
    dest = args.dest.resolve()
    try:
        lock = statefile.lock_destination(dest)
    except statefile.StateError as e:
        rep = LauncherReporter() if args.progress_lines else Reporter()
        rep.error(e.id, {'path': str(e.path)})
        rep.emit('end', result='failed', seconds=0)
        rep.close()
        return 1
    with lock:
        return install(args, addons, layout, dest)


def install(args, addons, layout, dest):
    temp = layouts.temp_for(layout, dest, args.temp)
    adopted = adopt_old_temp(layout, dest, temp)
    log = temp / 'logs' / time.strftime('install-%Y%m%d-%H%M%S.log')
    if args.progress_lines:
        inputs = dict(base=args.base, update=args.update, keys=args.keys, **addons)
        rep = LauncherReporter(log_path=log, inputs=inputs)
    else:
        rep = Reporter(log_path=log)
    if adopted:
        rep.log(adopted)
    t0 = time.monotonic()
    try:
        state = statefile.load(dest)
    except statefile.StateError as e:
        rep.error(e.id, {'path': str(e.path)})
        rep.emit('end', result='failed', seconds=0)
        rep.close()
        return 1
    # Without --lang a first install gets the default of the game's languages
    # (en-US, or Japanese on the Japanese release: installer/steps.py Check.language). Updates keep the existing
    # xc2.ini language; the recorded choice is the fallback when that file is missing.
    ctx = Context(layout, dest, temp, rep, args, state=state, verify=args.verify)
    steps = all_steps()
    rep.emit('start', release=layout.release, mode=ctx.mode, dev=layout.dev, dest=str(dest), log=str(log),
             steps=[s.id for s in steps])
    result = run_steps(steps, ctx)
    rep.emit('end', result=result, seconds=round(time.monotonic() - t0, 1))
    rep.close()
    return EXIT[result]

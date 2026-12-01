"""Sends commands to a running game's debug console (runtime/dbgcon.c) and prints what they answer.

The game runs with XC2_DEBUG_CONSOLE=<folder>; this writes <folder>/cmd.txt, waits until the game has run and deleted
it, and prints the part of <folder>/out.txt the commands added. Commands are listed in runtime/dbgcon.c and
docs/building.md ("Debug console").

    python tools/debug_console.py build/con "near 200"
    python tools/debug_console.py build/con "tpto 405 10" "hold 3000 LSTICK 0 32767"
"""
import argparse
import os
import sys
import time
from pathlib import Path


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('folder', type=Path, help='the folder XC2_DEBUG_CONSOLE names')
    ap.add_argument('commands', nargs='+', help='one command per argument')
    ap.add_argument('--timeout', type=float, default=60, help='seconds to wait for the game (default 60)')
    args = ap.parse_args()

    cmd, out = args.folder / 'cmd.txt', args.folder / 'out.txt'
    if cmd.exists():
        print(f'{cmd} is still waiting: is the game running with XC2_DEBUG_CONSOLE={args.folder}?', file=sys.stderr)
        return 1
    start = out.stat().st_size if out.exists() else 0
    tmp = cmd.with_suffix('.tmp')
    tmp.write_text('\n'.join(args.commands) + '\n', encoding='ascii')
    os.replace(tmp, cmd)   # the game never sees half a file
    deadline = time.monotonic() + args.timeout
    while cmd.exists():   # the game deletes it after writing every answer
        if time.monotonic() > deadline:
            cmd.unlink(missing_ok=True)
            print('timeout: the game did not take the commands', file=sys.stderr)
            return 1
        time.sleep(0.1)
    with open(out, 'rb') as f:
        f.seek(start)
        sys.stdout.write(f.read().decode('utf-8', 'replace'))
    return 0


if __name__ == '__main__':
    sys.exit(main())

"""Which game languages the chosen .nup game files have: python -m installer.probe --base FILE [--update FILE]

The window runs this when the base .nup is chosen, so its language list holds only the languages that release has text
for (the Americas and Europe: English, French, German, Italian, Spanish and, from update 3.0.1, Korean; Japan: Japanese
and Chinese). It opens the unencrypted .nup packages (tools/xc2_nup.py) and reads bf2.arh (tools/xc2_languages.py).
Prints one JSON line:
    {"type": "languages", "region": "us", "release": "Americas and Europe", "languages": ["en-US", ...]}
    {"type": "error", "id": "check.not_game_file", "params": {...}}
The update is optional: without it the list is the base game's alone. Encrypted Switch containers (NSP/XCI) and
prod.keys decryption are not supported. Exit code 0, or 1 after an error line.
"""
import argparse
import json
import sys
from pathlib import Path

from .runner import InstallError
from .steps import nup_languages, nup_region, open_nups, xc2_nup


def probe(base, update):
    """The languages event of the .nup game files; raises InstallError with the check step's message ids."""
    if not Path(base).is_file():
        raise InstallError('check.input_missing', input='base', path=str(base))
    if update is not None and not Path(update).is_file():
        raise InstallError('check.input_missing', input='update', path=str(update))
    if not xc2_nup.is_nup(base):
        raise InstallError('check.not_game_file', input='base')
    if update is not None and not xc2_nup.is_nup(update):
        raise InstallError('check.not_game_file', input='update')
    nups = open_nups([('base', Path(base))] + ([('update', Path(update))] if update is not None else []))
    region = nup_region(nups, need_update=False)
    return {'type': 'languages', 'region': region.key, 'release': region.name, 'languages': nup_languages(nups)}


def main(argv=None):
    ap = argparse.ArgumentParser(prog='python -m installer.probe', description=__doc__.splitlines()[0])
    ap.add_argument('--base', type=Path, required=True)
    ap.add_argument('--update', type=Path)
    args = ap.parse_args(argv)
    try:
        event = probe(args.base, args.update)
    except InstallError as e:
        print(json.dumps({'type': 'error', 'id': e.id, 'params': {k: str(v) for k, v in e.params.items()}}))
        return 1
    except (OSError, ValueError) as e:
        print(json.dumps({'type': 'error', 'id': 'check.languages_unreadable', 'params': {'detail': str(e)}}))
        return 1
    print(json.dumps(event))
    return 0


if __name__ == '__main__':
    sys.exit(main())

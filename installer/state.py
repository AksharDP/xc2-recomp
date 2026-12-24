"""xc2-install.json in the install folder: what built it and which steps finished.

    {"format": 1, "release": "...", "lang": "en-US", "version": "3.0.1", "region": "us" (tools/xc2_titles.py; absent
     in a folder from before releases were told apart, which holds the American and European one),
     "languages": ["en-US", ...] (the game languages of the installed RomFS, tools/xc2_languages.py; absent in a
     folder from before they were read),
     "inputs": {"base": {"name", "size", "sha256"}, "update": {...}},
     "steps": {"<step>": {"key": "<input fingerprint>", "release": "...", "finished": "<UTC time>", "seconds": 12.3,
                          ...the step's own fields}}}

A step's key fingerprints everything its output depends on (runner.py), so a step whose recorded key equals the
current one and whose output still checks out is not run again. The file is replaced atomically after each step.
No key value or keys file content is ever stored.
"""
import json
import os
from pathlib import Path

LOCK_NAME = '.xc2-install.lock'
NAME = 'xc2-install.json'
LEGACY = 'xcx-install.json'   # the name before the rename to XC2; load renames it when NAME is absent
FORMAT = 1


class StateError(Exception):
    def __init__(self, id, path):
        super().__init__(id)
        self.id, self.path = id, path


def lock_destination(dest):
    """Return an open lock held through the last state save, independent of the chosen temp folder."""
    if dest.exists() and not dest.is_dir():
        raise StateError('check.dest_not_folder', dest)
    try:
        dest.mkdir(parents=True, exist_ok=True)
        # Never unlink the file. Another installer could still have its inode open.
        lock = (dest / LOCK_NAME).open('a+b')
    except OSError as e:
        raise StateError('check.dest_unreachable', dest) from e
    try:
        if os.name == 'nt':
            import msvcrt
            lock.seek(0)
            msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError as e:
        lock.close()
        raise StateError('check.dest_locked', dest) from e
    return lock


def empty(release):
    return {'format': FORMAT, 'release': release, 'inputs': {}, 'steps': {}}


def load(dest):
    """The state of dest, or None when the folder has none. StateError for an unreadable or newer file."""
    path = Path(dest) / NAME
    legacy = Path(dest) / LEGACY
    if legacy.is_file() and not path.exists():   # made before the rename to XC2: renamed before it is read
        try:
            os.replace(legacy, path)
        except OSError:
            raise StateError('state.unreadable', legacy) from None
    if not path.is_file():
        return None
    try:
        data = json.loads(path.read_text(encoding='utf-8'))
    except (OSError, ValueError):
        raise StateError('state.unreadable', path) from None
    if not isinstance(data, dict) or not isinstance(data.get('steps'), dict):
        raise StateError('state.unreadable', path)
    if data.get('format', 0) > FORMAT:
        raise StateError('state.newer_format', path)
    return data


def save(dest, data):
    path = Path(dest) / NAME
    tmp = path.with_name(NAME + '.tmp')
    with open(tmp, 'w', encoding='utf-8', newline='\n') as f:
        json.dump(data, f, indent=1, ensure_ascii=False)
        f.write('\n')
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)

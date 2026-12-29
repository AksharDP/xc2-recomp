"""Helpers for verifying extracted XC2 ExeFS and RomFS outputs against tools/data/expected-xc2-*.json.

Decryption of encrypted Switch containers (NSP/XCI) and hactool extraction have been removed. Only unencrypted .nup
packages (tools/xc2_nup.py) or pre-extracted outputs are handled.
"""
import hashlib
import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
import xc2_titles  # noqa: E402

DATA = ROOT / 'tools' / 'data'
EXEFS_CODE = ('main', 'sdk', 'subsdk0', 'rtld')
DAMAGE_TEXT = re.compile(r'hash mismatch|hash-table mismatch|FS header hash|IVFC level \d+ block \d+ failed|Truncated|'
                         r'out of bounds|Section bounds')


def require(condition, message):
    if not condition:
        raise ValueError(message)


class DamagedFile(ValueError):
    """A game file whose data fails its hash checks or ends early. path: that file; detail: the check that failed."""

    def __init__(self, path, detail):
        self.path, self.detail = Path(path), detail
        super().__init__(f'{self.path} is damaged or incomplete ({detail}). Copy that file again from its source '
                         f'(or dump it again) and retry.')


def say(message):
    print(message, flush=True)


def shown(path):
    """path relative to the repository when it is below it (log lines), else as given."""
    return path.relative_to(ROOT) if path.is_relative_to(ROOT) else path


def sha256(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def load_expected(region=xc2_titles.DEFAULT):
    """{display version: expected hashes} of one release (tools/xc2_titles.py)."""
    versions = {}
    for path in sorted(DATA.glob('expected-xc2-*.json')):
        data = json.loads(path.read_text())
        if path.name == region.expected_name(data['display_version']):
            versions[data['display_version']] = data
    return versions


def version_dir(expected, region=xc2_titles.DEFAULT):
    return 'v0' + region.suffix if expected['version'] == 0 else region.version_tag(expected['display_version'])


# The embeddable Python (a ._pth file) does not put a script's directory on sys.path, so a tool importing siblings
# needs its directory and tools/ on sys.path before running.
RUN_SCRIPT = ('import os, runpy, sys; p = sys.argv[1]; sys.path.insert(0, os.path.dirname(p)); '
              f'sys.path.insert(0, {str(Path(__file__).resolve().parent)!r}); sys.argv = sys.argv[1:]; '
              'runpy.run_path(p, run_name="__main__")')


def exefs_problems(exefs, expected):
    """Code modules must match byte for byte. main.npdm differs between dumps that a repacking tool re-signed."""
    problems = []
    for name in EXEFS_CODE:
        path = exefs / name
        if not path.is_file() or sha256(path) != expected['exefs_sha256'][name]:
            problems.append(name)
    return problems


def identify_update(exefs, versions):
    digest = sha256(exefs / 'main')
    for expected in versions.values():
        if expected['version'] and expected['exefs_sha256']['main'] == digest:
            return expected
    raise ValueError(f'Update main {digest[:16]}... matches no supported version ({", ".join(versions)})')


def report_npdm(exefs, expected):
    if sha256(exefs / 'main.npdm') != expected['exefs_sha256']['main.npdm']:
        say(f'  main.npdm differs from the reference {expected["display_version"]} dump; only the code modules are used')


def romfs_verified(romfs, expected):
    index = romfs / 'index.json'
    if not index.is_file() or not (romfs / 'romfs.bin').is_file():
        return False
    report = json.loads(index.read_text())
    if report.get('source') == 'nup':
        # written from a .nup (tools/xc2_nup.py write_romfs): its own layout, identified by the files it holds
        digest = expected['romfs'].get('files_sha256')
        return bool(digest) and report.get('files_sha256') == digest
    return report.get('romfs_sha256') == expected['romfs']['sha256'] and report.get('romfs_size') == expected['romfs']['size']


def check_romfs(romfs, expected):
    report = json.loads((romfs / 'index.json').read_text())
    require(report['romfs_size'] == expected['romfs']['size'] and report['romfs_sha256'] == expected['romfs']['sha256'],
            f'RomFS does not match {expected["display_version"]}: size {report["romfs_size"]}, '
            f'sha256 {report["romfs_sha256"][:16]}...')
    say(f'  RomFS {expected["display_version"]}: {report["romfs_size"]:,} bytes, {len(report["files"]):,} files, hash matches')


MERGE_SLACK = 1 << 30


def merge_need(romfs_size):
    """Free bytes needed where the unpacked RomFS image goes."""
    return romfs_size + MERGE_SLACK

"""Extract an unencrypted .nup package for a developer build and verify ExeFS and RomFS outputs against
tools/data/expected-xc2-*.json.

    python tools/extract.py [GAME.nup [UPDATE.nup]] [--out DIR]

Without a package it takes input.base and input.updates of config.local.toml, and without --out it writes to extracted/
in that file's work.dir (build/extracted when it names none). It writes <out>/v0/exefs (the base game,
v0jp for the Japanese release) and <out>/<ver>/exefs and romfs (the newest update, its files laid over the base game's),
the folders the lifter and tools/build_game.py read. An output already there that verifies is kept; one that does not
is refused, not replaced. The installer (installer/steps.py) uses the checks here and extracts by itself.

Decryption of encrypted Switch containers (NSP/XCI) and hactool extraction have been removed. Only unencrypted .nup
packages (tools/xc2_nup.py) or pre-extracted outputs are handled.
"""
import argparse
import hashlib
import json
import re
import shutil
import sys
import tomllib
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


def local_config():
    """config.local.toml, or {} when there is none."""
    path = ROOT / 'config.local.toml'
    return tomllib.loads(path.read_text(encoding='utf-8')) if path.is_file() else {}


def configured_packages(config):
    """input.base and input.updates of config.local.toml."""
    found = config.get('input', {})
    require(found.get('base'),
            'name the .nup package, or copy config.example.toml to config.local.toml and set input.base')
    return [Path(p) for p in (found['base'], *found.get('updates', []))]


def configured_output(config):
    """The extracted folder in work.dir of config.local.toml (default build; a relative one is below the repository)."""
    return ROOT / config.get('work', {}).get('dir', 'build') / 'extracted'


def place_exefs(nup, package, target, check):
    """The package's ExeFS as target, once check(folder) accepts it. Written beside target first, so a package that is
    refused leaves nothing there."""
    import xc2_nup
    part = target.with_name('.exefs.part')
    shutil.rmtree(part, ignore_errors=True)
    try:
        xc2_nup.write_tree(nup, package.exefs, part)
        check(part)
        if target.exists():
            try:
                check(target)
            except ValueError as e:
                raise ValueError(f'{shown(target)} is there and does not match ({e}); move it away first') from None
            say(f'  {shown(target)}: already extracted, matches')
        else:
            part.rename(target)
            say(f'  {shown(target)}: extracted, matches')
    finally:
        shutil.rmtree(part, ignore_errors=True)


def extract_packages(paths, out):
    """Extract the base game and the newest update of the .nup packages below out. Returns the update's folder."""
    import xc2_nup
    nups = [xc2_nup.Nup(p) for p in paths]
    bases = [(n, p) for n in nups for p in n.of_kind(xc2_nup.BASE)]
    updates = [(n, p) for n in nups for p in n.of_kind(xc2_nup.UPDATE)]
    require(len(bases) == 1, f'the packages hold {len(bases)} base games, expected 1')
    require(updates, 'the packages hold no update; add the .nup of the update')
    region = xc2_titles.of_title(bases[0][1].title)
    require(region, f'title {bases[0][1].title} is not Xenoblade Chronicles 2')
    versions = load_expected(region)
    base = next((e for e in versions.values() if e['version'] == 0), None)
    require(base, f'tools/data has no expected files for the {region.name} release')

    def check_base(exefs):
        problems = exefs_problems(exefs, base)
        require(not problems, f'the base game in {exefs.parent.name} differs from 1.0.0: {", ".join(problems)}')

    folder = out / version_dir(base, region)
    folder.mkdir(parents=True, exist_ok=True)
    place_exefs(*bases[0], folder / 'exefs', check_base)

    nup, package = max(updates, key=lambda x: x[1].version)
    main = package.exefs.get('main')
    require(main, f'the update in {nup.path.name} has no main module')
    expected = next((e for e in versions.values() if e['version'] and e['exefs_sha256']['main'] == main.sha256), None)
    require(expected, f'update main {main.sha256[:16]}... matches no supported version of the {region.name} release')
    sources = xc2_nup.layered_romfs(nups)
    digest = expected['romfs'].get('files_sha256')
    require(digest and xc2_nup.romfs_digest(sources) == digest,
            f'the RomFS of the packages does not match {expected["display_version"]}')

    def check_update(exefs):
        problems = exefs_problems(exefs, expected)
        require(not problems, f'the update differs from {expected["display_version"]}: {", ".join(problems)}')
        # its hash may differ (report_npdm), but the game reads the file at start
        require((exefs / 'main.npdm').is_file(), 'the update has no main.npdm')

    folder = out / version_dir(expected, region)
    folder.mkdir(parents=True, exist_ok=True)
    place_exefs(nup, package, folder / 'exefs', check_update)
    report_npdm(folder / 'exefs', expected)
    addons = sum(len(n.of_kind(xc2_nup.ADDON)) for n in nups)
    if addons:
        say(f'  add-on content skipped ({addons} package(s)): this tool writes no aoc folder, the setup does')
    romfs = folder / 'romfs'
    if romfs.exists():
        require(romfs_verified(romfs, expected), f'{shown(romfs)} is there and does not match; move it away first')
        # romfs_verified reads index.json only: check the image against the size and SHA-256 recorded there
        report, image = json.loads((romfs / 'index.json').read_text()), romfs / 'romfs.bin'
        require(image.stat().st_size == report['romfs_size'] and sha256(image) == report['romfs_sha256'],
                f'{shown(image)} does not match its index.json; move {shown(romfs)} away first')
        say(f'  {shown(romfs)}: already extracted, matches')
    else:
        report = xc2_nup.write_romfs(sources, romfs)   # checks every file against its SHA-256
        say(f'  {shown(romfs)}: {report["romfs_size"]:,} bytes, {len(report["files"]):,} files, matches')
    return folder


def main():
    ap = argparse.ArgumentParser(description='Extract an unencrypted .nup package for a developer build.')
    ap.add_argument('nup', type=Path, nargs='*', help='the .nup with the base game, then the one with the update if '
                                                      'it is separate (default: config.local.toml)')
    ap.add_argument('--out', type=Path, help='default: extracted/ in work.dir of config.local.toml, else build/extracted')
    a = ap.parse_args()
    try:
        config = local_config()
        extract_packages(a.nup or configured_packages(config), (a.out or configured_output(config)).resolve())
    except (ValueError, OSError) as e:   # NupError is a ValueError
        sys.exit(f'extract: {e}')


if __name__ == '__main__':
    main()

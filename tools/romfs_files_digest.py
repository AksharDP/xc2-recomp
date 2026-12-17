"""Compute the files digest of a verified merged RomFS: the value a .nup of the same game must match.

A .nup holds the game's RomFS as loose files, so the setup writes its own image from it (tools/xc2_nup.py write_romfs),
whose SHA-256 differs from that of the merged NSP RomFS in tools/data/expected-xc2[-jp]-<version>.json. What both have
in common is the list of files: tools/xc2_nup.py files_digest is the SHA-256 over every file's path, size and
SHA-256. This tool reads a RomFS folder tools/extract.py or the setup wrote (romfs.bin and index.json, whose
romfs_sha256 must be the expected file's) and hashes each file in it, about as long as hashing the whole image.

With --write it stores the value as romfs.files_sha256 in that expected file, which lets the setup take a .nup of that
release; it does so only when index.json records the expected file's RomFS size and SHA-256. It is run once per
release by someone with the game:

    .venv-py314\\Scripts\\python tools\\romfs_files_digest.py --romfs build\\extracted\\v301\\romfs ^
        --write tools\\data\\expected-xc2-3.0.1.json
    .venv-py314\\Scripts\\python tools\\romfs_files_digest.py --romfs build\\extracted\\v300jp\\romfs ^
        --write tools\\data\\expected-xc2-jp-3.0.0.json
    .venv-py314\\Scripts\\python tools\\romfs_files_digest.py --romfs build\\extracted\\v301jp\\romfs ^
        --write tools\\data\\expected-xc2-jp-3.0.1.json

An install folder's romfs/ works too. Only the digest goes into tools/data, never file names or data.
"""
import argparse
import hashlib
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from xc2_nup import files_digest  # noqa: E402

CHUNK = 8 << 20


def digest(romfs, progress=None):
    """The files digest of romfs/romfs.bin as romfs/index.json lists its files, and the index.json report."""
    report = json.loads((romfs / 'index.json').read_text(encoding='utf-8'))
    total, done, entries = sum(f['size'] for f in report['files']), 0, []
    with (romfs / 'romfs.bin').open('rb') as f:
        for item in report['files']:
            h, left = hashlib.sha256(), item['size']
            f.seek(item['offset'])
            while left:
                data = f.read(min(CHUNK, left))
                if not data:
                    sys.exit(f'romfs_files_digest: romfs.bin ends inside {item["path"]}')
                h.update(data)
                left -= len(data)
                done += len(data)
                if progress:
                    progress(done, total)
            entries.append((item['path'], item['size'], h.hexdigest()))
    return files_digest(entries), report


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--romfs', type=Path, required=True, help='folder with romfs.bin and index.json')
    ap.add_argument('--write', type=Path, help='expected file to store the value in (romfs.files_sha256)')
    a = ap.parse_args()
    expected = json.loads(a.write.read_text(encoding='utf-8')) if a.write else None
    if expected:
        report = json.loads((a.romfs / 'index.json').read_text(encoding='utf-8'))
        if (report.get('romfs_size'), report.get('romfs_sha256')) != (expected['romfs']['size'],
                                                                       expected['romfs']['sha256']):
            sys.exit(f'romfs_files_digest: {a.romfs} is not the RomFS {a.write.name} records (its index.json has '
                     'another size or SHA-256); extract it with tools/extract.py first')
    value, _ = digest(a.romfs, lambda d, t: print(f'\r{d / max(t, 1):6.1%}', end='', file=sys.stderr, flush=True))
    print(file=sys.stderr)
    print(value)
    if expected:
        expected['romfs']['files_sha256'] = value
        a.write.write_text(json.dumps(expected, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
        print(f'romfs_files_digest: stored in {a.write}', file=sys.stderr)


if __name__ == '__main__':
    main()

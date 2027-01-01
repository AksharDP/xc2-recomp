"""The game languages a set of XC2 game files has text for: the bdat/<folder> directories of bf2.arh.

XC2 turns the console language into the folder of its text (main 3.0.1: the table built at 0x18f228, indexed by
nn::settings::Language): ja jp, en-US gb, fr fr, de ge, it it, es sp, zh-CN cn, ko kr, nl nl, pt pt, ru ru, zh-TW tw,
en-GB gb, fr-CA fr, es-419 sp. At boot it stores that language without checking that the folder exists, so a language
whose folder is missing leaves the game on a black screen (GitHub issue 107). The releases differ: the Americas and
Europe base has fr gb ge it sp and update 3.0.1 adds kr; the Japanese base has jp cn tw and its updates 3.0.0 and
3.0.1 add kr. No release has nl, pt or ru.
The game knows no zh-Hans, zh-Hant or pt-BR (Switch codes newer than its SDK), so they are never offered.

The NACP's supported-language flags are not the text: the Americas and Europe base (1.0.0) lists British English,
French, German, Spanish and Italian, and update 3.0.1 adds Japanese, Korean and both Chinese, but its RomFS has no jp,
cn or tw folder (only the cn and tw title logos, D-pad help images and fonts), so only the folders decide. Asked for ja,
zh-CN or zh-TW, that release's game shows its English text (checked to the opening with XC2_GAME_LANGS unset), so
offering them would only rename English.

Sources, each giving the folders of the game as it runs:
  from_romfs(dir)   an extracted or installed RomFS (romfs.bin and index.json)

    python tools/xc2_languages.py --romfs DIR
print {"folders": [...], "languages": [...]} as JSON.
"""
import argparse
import json
import struct
import sys
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS))
from xc2_prompts import Archive  # noqa: E402

# The Switch codes the game can show, in the order the installer and the menu list them, and each one's text folder.
FOLDER = {'en-US': 'gb', 'en-GB': 'gb', 'ja': 'jp', 'fr': 'fr', 'fr-CA': 'fr', 'de': 'ge', 'it': 'it', 'es': 'sp',
          'es-419': 'sp', 'ko': 'kr', 'zh-CN': 'cn', 'zh-TW': 'tw'}
CODES = tuple(FOLDER)


def languages(folders):
    """The codes of CODES whose folder is among folders, in CODES order."""
    return [c for c in CODES if FOLDER[c] in set(folders)]


def arh_folders(arh):
    """The text folders named in bf2.arh (its bytes): /bdat/<folder>/<file>."""
    names = Archive.from_header(arh).names()
    return sorted({n.split('/')[2] for n in names if n.startswith('/bdat/') and n.count('/') == 3})


def romfs_file(read, name):
    """The bytes of a file in the root directory of a RomFS, read(offset, size) giving the RomFS's bytes."""
    h = struct.unpack('<10Q', read(0, 80))
    if h[0] != 80:
        raise ValueError('not a RomFS')
    dirs, files = read(h[3], h[4]), read(h[7], h[8])
    file = struct.unpack_from('<I', dirs, 12)[0]   # the root directory's first file
    while file != 0xffffffff:
        _, nxt, data, size, _, n = struct.unpack_from('<IIQQII', files, file)
        if files[file + 32:file + 32 + n].decode('utf-8', 'replace') == name:
            return read(h[9] + data, size)
        file = nxt
    raise ValueError(f'the RomFS has no {name}')


def from_romfs(romfs):
    """The text folders of an extracted RomFS folder (romfs.bin, index.json)."""
    index = json.loads((Path(romfs) / 'index.json').read_text())
    arh = next(f for f in index['files'] if f['path'] == 'bf2.arh')
    with open(Path(romfs) / 'romfs.bin', 'rb') as f:
        f.seek(arh['offset'])
        return arh_folders(f.read(arh['size']))


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--romfs', type=Path, required=True)
    args = ap.parse_args()
    folders = from_romfs(args.romfs)
    print(json.dumps({'folders': folders, 'languages': languages(folders)}))


if __name__ == '__main__':
    main()

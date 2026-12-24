"""Read a .nup package: an unencrypted Switch game dump with its update and add-on content in one file, no keys.

The format is a55uka/nup SPEC.md v1 (https://github.com/a55uka/nup): a 0x80-byte superblock, a table of contents
(package records, directory and file records, a children array and a string pool) whose SHA-256 the superblock holds,
then the file data, each file raw or one zstd frame, with the SHA-256 of its uncompressed bytes in its record. This
module is our own reader of that layout; it needs only the standard library (compression.zstd, Python 3.14) and imports
the zstd module only when a compressed file is read.

What the installer takes from it (installer/steps.py): the base game's and the newest update's ExeFS, the RomFS the
game reads (the base game's files with each update's laid over them by path, oldest update first, as SPEC.md appendix A
describes) and the RomFS of each add-on package. write_romfs writes that RomFS as one image with the index.json
tools/extract.py writes for a merged NSP RomFS ({status, romfs_size, romfs_sha256, files: [{path, offset, size}]}),
which is all the runtime (runtime/romfs.c, through tools/romfs_index.py) and the tools read of it. The image is the
files one after another in path order, each at a 16-byte boundary: not Nintendo's RomFS layout, so its SHA-256 is not
the one tools/data records for a merged NSP RomFS. What identifies the game data instead is files_digest, the SHA-256
over the list of path, size and SHA-256 of every file, which the .nup's own table gives without reading the data, and
tools/romfs_files_digest.py computes the same value from a verified merged RomFS. Every file written is hashed and
compared with its record, so the image holds exactly what the digest names.

    python tools/xc2_nup.py GAME.nup              the packages, as JSON
    python tools/xc2_nup.py GAME.nup --digest     the files_digest of its RomFS (base game with the updates)
"""
import argparse
import hashlib
import io
import json
import shutil
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from preallocate import reserve  # noqa: E402

MAGIC = b'NUP\x01'
SUPER = struct.Struct('<4sHHQQ32sQQII16s32s')   # 0x80 bytes
TOC_HEAD = struct.Struct('<4sIQQQQQ')            # 0x30
PACKAGE = struct.Struct('<QIIIIBBHIQI20s')       # 0x40
DIR = struct.Struct('<IIIIQ')                    # 0x18
FILE = struct.Struct('<IIQQQ32sBBH12s')          # 0x50
NONE = 0xFFFFFFFF
BASE, UPDATE, ADDON = 0, 1, 2
RAW, ZSTD = 0, 1
ALIGN = 16                # the image's file boundary, as the .nup's own extents
CHUNK = 8 << 20           # bytes read from the package at a time
OUT_CHUNK = 64 << 20      # the most one zstd call returns at a time


class NupError(ValueError):
    """A package that is not a .nup, breaks the format, or whose data does not match its hashes."""


@dataclass(frozen=True)
class NupFile:
    size: int
    extent: int      # absolute offset in the package
    stored: int      # bytes in the package (compressed size for zstd)
    sha256: str      # hex, of the uncompressed bytes
    codec: int


@dataclass
class Package:
    title_id: int
    version: int
    kind: int
    flags: int
    exefs: dict = field(default_factory=dict)   # path -> NupFile, '/' separated, relative to the exefs folder
    romfs: dict = field(default_factory=dict)

    @property
    def title(self):
        return f'{self.title_id:016X}'


class Nup:
    """A .nup opened and checked: the superblock, the table's SHA-256, every record's bounds and every name. The file
    data is checked as it is read (copy)."""

    def __init__(self, path):
        self.path = Path(path)
        size = self.path.stat().st_size
        with self.path.open('rb') as f:
            head = f.read(SUPER.size)
            if len(head) < SUPER.size or head[:4] != MAGIC:
                raise NupError(f'{self.path.name} is not a .nup package')
            (_, header_size, _, toc_offset, toc_size, toc_sha, blob_offset, file_size, package_count, flags, _,
             _) = SUPER.unpack(head)
            if file_size != size:
                raise NupError(f'{self.path.name} is {size} bytes, its header says {file_size}: the file is cut short')
            if (header_size < SUPER.size or toc_offset != header_size or blob_offset % ALIGN
                    or blob_offset < toc_offset + toc_size or blob_offset > size or flags or package_count < 1):
                raise NupError(f'{self.path.name} has a malformed header')
            f.seek(toc_offset)
            toc = f.read(toc_size)
        if len(toc) != toc_size or hashlib.sha256(toc).digest() != toc_sha:
            raise NupError(f'{self.path.name}: its table of contents does not match its SHA-256 (the file is damaged)')
        self.blob_offset, self.size = blob_offset, size
        self.packages = self._parse(toc, package_count)

    def _parse(self, toc, package_count):
        try:
            magic, count, dir_count, file_count, pool_off, pool_size, _ = TOC_HEAD.unpack_from(toc, 0)
            if magic != b'TOC\x01' or count != package_count:
                raise NupError('bad TOC header')
            dirs_at = TOC_HEAD.size + count * PACKAGE.size
            files_at = dirs_at + dir_count * DIR.size
            children_at = files_at + file_count * FILE.size
            dirs = [DIR.unpack_from(toc, dirs_at + i * DIR.size) for i in range(dir_count)]
            slots = sum(d[3] for d in dirs)   # the children array holds every directory's child_count slots
            if pool_off + pool_size > len(toc) or children_at + 4 * slots > len(toc):
                raise NupError('TOC regions out of bounds')
            pool = toc[pool_off:pool_off + pool_size]
            children = struct.unpack_from(f'<{slots}I', toc, children_at)
            files = []
            for i in range(file_count):
                _, _, fsize, extent, stored, sha, codec, _, _, _ = FILE.unpack_from(toc, files_at + i * FILE.size)
                if codec not in (RAW, ZSTD) or (codec == RAW and stored != fsize):
                    raise NupError(f'file {i}: codec {codec} with {stored} stored bytes for {fsize}')
                if stored and (extent < self.blob_offset or extent % ALIGN or extent + stored > self.size):
                    raise NupError(f'file {i}: data out of bounds')
                files.append(NupFile(fsize, extent, stored, sha.hex(), codec))
        except struct.error as e:
            raise NupError(f'TOC truncated ({e})') from None

        def name(offset, length):
            if offset + length > len(pool):
                raise NupError('name out of bounds')
            try:
                text = pool[offset:offset + length].decode('utf-8')
            except UnicodeDecodeError:
                raise NupError('a name is not UTF-8') from None
            if text in ('', '.', '..') or any(c in text for c in '/\\\0'):
                raise NupError(f'unsafe name {text!r}')
            return text

        def walk(index, prefix, out, seen):
            # With a stack, not recursion: a crafted table can nest folders deeper than Python's recursion limit.
            stack = [(index, prefix)]
            while stack:
                index, prefix = stack.pop()
                if index >= dir_count or index in seen:
                    raise NupError('invalid or cyclic directory')
                seen.add(index)
                _, _, first, n, _ = dirs[index]
                if first + n > len(children):
                    raise NupError('children out of bounds')
                for node in children[first:first + n]:
                    if node < dir_count:
                        stack.append((node, prefix + name(*dirs[node][:2]) + '/'))
                    elif node - dir_count < file_count:
                        rec = FILE.unpack_from(toc, files_at + (node - dir_count) * FILE.size)
                        path = prefix + name(rec[0], rec[1])
                        if path in out:
                            raise NupError(f'duplicate path {path}')
                        out[path] = files[node - dir_count]
                    else:
                        raise NupError('child out of bounds')

        packages = []
        for i in range(count):
            title_id, _, exefs_dir, romfs_dir, version, kind, pflags, _, _, _, _, _ = \
                PACKAGE.unpack_from(toc, TOC_HEAD.size + i * PACKAGE.size)
            if kind >= 5:
                raise NupError(f'package {i}: unknown kind {kind}')
            p = Package(title_id, version, kind, pflags)
            if exefs_dir != NONE:
                walk(exefs_dir, '', p.exefs, set())
            if romfs_dir != NONE:
                walk(romfs_dir, '', p.romfs, set())
            packages.append(p)
        return packages

    def of_kind(self, kind):
        return [p for p in self.packages if p.kind == kind]

    def copy(self, f, entry, out, progress=None):
        """Write the uncompressed bytes of entry (read from the open package f) to out and check their SHA-256.
        progress(n) after each piece written. Returns the bytes written."""
        h, done = hashlib.sha256(), 0

        def emit(data):
            nonlocal done
            if data:
                # a zstd frame can expand far past its record's size: stop at the size instead of filling the disk
                if done + len(data) > entry.size:
                    raise NupError(f'{self.path.name}: a file holds more than its recorded {entry.size} bytes')
                h.update(data)
                out.write(data)
                done += len(data)
                if progress:
                    progress(len(data))

        f.seek(entry.extent)
        left = entry.stored
        if entry.codec == RAW:
            while left:
                data = f.read(min(CHUNK, left))
                if not data:
                    raise NupError(f'{self.path.name} ends inside its file data')
                left -= len(data)
                emit(data)
        elif entry.size:
            from compression import zstd
            d = zstd.ZstdDecompressor()
            try:
                while not d.eof:
                    if d.needs_input:
                        if not left:
                            break
                        data = f.read(min(CHUNK, left))
                        if not data:
                            raise NupError(f'{self.path.name} ends inside its file data')
                        left -= len(data)
                    else:
                        data = b''
                    emit(d.decompress(data, min(OUT_CHUNK, entry.size - done + 1)))   # one byte over is refused
            except zstd.ZstdError as e:
                raise NupError(f'{self.path.name}: a compressed file is damaged ({e})') from None
        if done != entry.size or h.hexdigest() != entry.sha256:
            raise NupError(f'{self.path.name}: a file does not match its SHA-256 (the package is damaged)')
        return done

    def read(self, entry):
        """The uncompressed bytes of a small file, checked."""
        out = io.BytesIO()
        with self.path.open('rb') as f:
            self.copy(f, entry, out)
        return out.getvalue()


def is_nup(path):
    """True when path is a file that starts with the .nup magic (judged by content, not the extension)."""
    try:
        with open(path, 'rb') as f:
            return f.read(4) == MAGIC
    except OSError:
        return False


def layered_romfs(nups):
    """path -> (Nup, NupFile) of the RomFS the game reads: the base package's files, then every update package's over
    them by path, in version order. nups: the opened packages, the one with the base game first."""
    out = {}
    packages = [(n, p) for n in nups for p in n.of_kind(BASE)]
    packages += sorted(((n, p) for n in nups for p in n.of_kind(UPDATE)), key=lambda x: x[1].version)
    for n, p in packages:
        out.update({path: (n, e) for path, e in p.romfs.items()})
    return out


def files_digest(entries):
    """SHA-256 hex over (path, size, SHA-256 hex) of every file, in the UTF-8 byte order of the paths: what identifies
    a RomFS's contents whatever image layout holds them (tools/romfs_files_digest.py computes it from a merged
    image)."""
    h = hashlib.sha256()
    for path, size, sha in sorted(entries, key=lambda e: e[0].encode()):
        h.update(f'{path}\0{size}\0{sha}\n'.encode())
    return h.hexdigest()


def romfs_digest(sources):
    return files_digest((path, e.size, e.sha256) for path, (_, e) in sources.items())


def write_romfs(sources, output, progress=None):
    """Write output/romfs.bin and output/index.json from layered_romfs sources. output must not exist; it is filled
    under a sibling .part name and renamed when complete. progress(done, total) in image bytes. Returns the report."""
    output = Path(output)
    if output.exists():
        raise NupError(f'{output} exists')
    part = output.with_name(f'.{output.name}.part')
    if part.exists():
        shutil.rmtree(part)
    part.mkdir(parents=True)
    order = sorted(sources, key=str.encode)
    files, offset = [], 0
    for path in order:
        offset = -(-offset // ALIGN) * ALIGN
        files.append(dict(path=path, offset=offset, size=sources[path][1].size))
        offset += sources[path][1].size
    total, image, done = offset, hashlib.sha256(), 0

    class Out:   # the image file, hashed as it is written
        def __init__(self, f):
            self.f = f

        def write(self, data):
            image.update(data)
            self.f.write(data)

    def advance(n):
        nonlocal done
        done += n
        if progress:
            progress(done, total)

    handles = {}
    try:
        with (part / 'romfs.bin').open('wb') as raw:
            reserve(raw, total)   # one allocation up front: a full disk fails here, not at 90%
            out, at = Out(raw), 0
            for item in files:
                if item['offset'] > at:
                    out.write(bytes(item['offset'] - at))
                nup, entry = sources[item['path']]
                if nup.path not in handles:
                    handles[nup.path] = nup.path.open('rb')
                nup.copy(handles[nup.path], entry, out, advance)
                at = item['offset'] + item['size']
    except BaseException:
        # a damaged file or a write error: the half-written image (and the space reserved for it) is not left in the
        # install folder
        for f in handles.values():
            f.close()
        handles.clear()
        shutil.rmtree(part, ignore_errors=True)
        raise
    finally:
        for f in handles.values():
            f.close()
    report = dict(status='pass', romfs_size=total, romfs_sha256=image.hexdigest(), files=files,
                  files_sha256=romfs_digest(sources), source='nup',
                  integrity='written from a .nup, every file checked against its SHA-256 in the package')
    (part / 'index.json').write_text(json.dumps(report, indent=2) + '\n')
    part.rename(output)
    return report


# Names Windows gives to devices, whatever their extension: CON.txt opens the console, not a file.
RESERVED = {'CON', 'PRN', 'AUX', 'NUL', *(f'COM{i}' for i in range(1, 10)), *(f'LPT{i}' for i in range(1, 10))}
UNSAFE = set('<>:"|?*') | {chr(c) for c in range(32)}


def loose_names_problem(paths):
    """Why the '/'-separated paths cannot be written as loose files on Windows or Linux, else None.

    Nup._parse already refuses '/', '\\', NUL, '.' and '..' in a name. Written loose (write_tree), a name must also not
    be one Windows reads differently: a drive ('C:x' replaces the folder it is joined to), an alternate data stream
    ('a:b'), a device (CON, NUL.txt), or one ending in a dot or space, which Windows drops from a file name. Two
    paths that differ only by case are one file on Windows, and a path that is both a file and a folder cannot be
    written either."""
    seen, folders = {}, set()
    for path in paths:
        parts = path.split('/')
        for part in parts:
            if not part or any(c in UNSAFE for c in part) or part[-1] in '. ' or \
                    part.split('.')[0].rstrip(' ').upper() in RESERVED:
                return f'the name {part!r} in {path!r} cannot be written as a file'
        folded = path.casefold()
        if folded in seen:
            return f'{seen[folded]!r} and {path!r} are one file on a case-insensitive disk'
        seen[folded] = path
        folders.update('/'.join(parts[:i]).casefold() for i in range(1, len(parts)))
    clash = next((p for f, p in seen.items() if f in folders), None)
    return f'{clash!r} is both a file and a folder' if clash else None


def write_tree(nup, tree, output):
    """Write the files of a package tree (exefs or romfs: path -> NupFile) loose under output, checked. NupError,
    before anything is written, for a path that cannot be a file under output (loose_names_problem)."""
    output = Path(output)
    problem = loose_names_problem(tree)
    if problem:
        raise NupError(f'{nup.path.name}: {problem}')
    root = output.resolve()
    with nup.path.open('rb') as f:
        for path, entry in tree.items():
            target = output.joinpath(*path.split('/'))
            if not target.resolve().is_relative_to(root):   # a second guard: never write outside output
                raise NupError(f'{nup.path.name}: {path!r} leads outside {output}')
            target.parent.mkdir(parents=True, exist_ok=True)
            with target.open('wb') as out:
                nup.copy(f, entry, out)
    output.mkdir(parents=True, exist_ok=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('nup', type=Path, nargs='+', help='the .nup with the base game first, then any others')
    ap.add_argument('--digest', action='store_true', help='print the files_digest of the layered RomFS')
    a = ap.parse_args()
    try:
        nups = [Nup(p) for p in a.nup]
    except (NupError, OSError) as e:
        sys.exit(f'xc2_nup: {e}')
    if a.digest:
        print(romfs_digest(layered_romfs(nups)))
        return
    print(json.dumps([dict(file=n.path.name, title_id=p.title, version=p.version, kind=p.kind, flags=p.flags,
                           exefs=len(p.exefs), romfs=len(p.romfs)) for n in nups for p in n.packages], indent=2))


if __name__ == '__main__':
    main()

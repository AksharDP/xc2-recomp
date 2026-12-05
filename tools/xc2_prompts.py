"""Make XC2's Xbox, PlayStation and keyboard button prompts (runtime/prompts.c, XC2_PROMPTS) from the player's archive.

XC2 draws its button prompts from textures: the [ML:icon icon=<name>] tags of the BDAT messages draw cells of the
512x256 BC3 atlas at the end of menu/image/button.wilay (8x4 cells of 64 pixels), and some layouts carry their own
button art. This tool reads those layouts from bf2.arh/bf2.ard in the merged RomFS, pastes Kenney's Input Prompts
(CC0, tools/data/kenney-input-prompts) over the Switch buttons and writes the layouts as loose files. The game asks
every add-on content mount for a menu file before it reads bf2.ard, so runtime/prompts.c serves these files to those
probes, on an empty pack of the port's own for a player without add-on content (runtime/fs_host.c AOC_PORT_PACK). The
Switch prompts are the game's own and need no files.

The icons take the atlas's style: a white face, the letters or symbols in the game's blue (the face buttons in their
console's colours), a blue rim and a glow. Sets, one folder each:
  xbox, playstation                    gamepad layout Xbox (XC2_PAD_LAYOUT, runtime/input_map.h): Switch A is the
                                       bottom button, Xbox A, PlayStation cross
  xbox_nintendo, playstation_nintendo  Nintendo layout: Switch A is the right button, Xbox B, PlayStation circle
  keyboard                             the default keys and mouse buttons (runtime/input_map.c DEFAULT_KEYS); with
                                       other bind_ lines the runtime draws it again for the keys bound, from the
                                       set "keys" (key_bank): the game's layouts and the icon of every key
Only the texture blocks under a replaced cell are re-encoded; every other byte of a layout stays the game's.

The text gets one change too, in the set "text" that every redrawn set shares. Menu/msproj/bf2.msbp names a tag for
both the stick (L3, R3: the atlas's plain cells, this tool's lstick and rstick) and its click (L3_push, R3_push: this
tool's L3 and R3), but the game's text only uses the plain ones. On a Switch the two look alike; here the stick is
W A S D or the mouse and the click is Ctrl or C, so the lines that mean a click move to the click's tag (press_text).

Input: build/extracted/<version>/romfs (romfs.bin and index.json, tools/extract.py). Output: <out>/<set>/menu/image/
<file>.wilay, <out>/text/bdat/<language>/<file>.bdat, <out>/keys/ and <out>/manifest.tsv (set, path, size,
SHA-256), by default build/<version>/prompts, which
tools/build_game.py copies next to xc2.exe. Nothing it writes may be committed. --png <dir> also writes every texture
before and after as PNG; --survey <dir> writes the textures of the image layouts whose names match --match as PNG, to
look for more button art. Runs on either Python: no third-party modules.
"""
import argparse
import hashlib
import json
import math
import re
import struct
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ICONS = ROOT / 'tools' / 'data' / 'kenney-input-prompts'

# ---- bf2.arh / bf2.ard


class Archive:
    """bf2.arh: 'arh1', then nine u32 (string table length, node count, string table offset, its length, node table
    offset, its length, file table offset, file count, key). The string and node tables are XORed as u32 words with
    key ^ 0xF3F35353. The nodes are (next, prev) i32 pairs of a trie: the child of node cur for byte c is next ^ c when
    that node's prev is cur; a negative next is a leaf whose name ends at strings[-next], NUL-terminated and followed
    by the u32 file id. A file entry is u64 offset into bf2.ard, u32 compressed size, u32 size, u32 flags, u32 id."""

    def __init__(self, romfs):
        index = json.loads((romfs / 'index.json').read_text())
        if index.get('status') != 'pass':
            sys.exit(f'{romfs / "index.json"}: the extraction did not verify')
        where = {f['path']: (f['offset'], f['size']) for f in index['files'] if f['path'] in ('bf2.arh', 'bf2.ard')}
        if len(where) != 2:
            sys.exit(f'{romfs}: no bf2.arh/bf2.ard')
        self.image = romfs / 'romfs.bin'
        self.ard = where['bf2.ard'][0]
        with open(self.image, 'rb') as f:
            f.seek(where['bf2.arh'][0])
            self._load(f.read(where['bf2.arh'][1]))

    @classmethod
    def from_header(cls, arh):
        """The archive's names from the bytes of bf2.arh alone (names and lookup work; read needs the image)."""
        self = cls.__new__(cls)
        self.image, self.ard = None, None
        self._load(arh)
        return self

    def _load(self, arh):
        h = bytearray(arh)
        magic, slen, nodes, soff, _, noff, nlen, foff, nfiles, key = struct.unpack_from('<4s9I', h, 0)
        if magic != b'arh1':
            sys.exit('bf2.arh: not an arh1 header')
        k = key ^ 0xF3F35353
        for off, ln in ((soff, slen), (noff, nlen)):
            words = struct.unpack_from(f'<{ln // 4}I', h, off)
            struct.pack_into(f'<{ln // 4}I', h, off, *(w ^ k for w in words))
        self.strings = bytes(h[soff:soff + slen])
        self.nodes = struct.unpack_from(f'<{2 * nodes}i', h, noff)
        self.files = [struct.unpack_from('<QIIII', h, foff + 24 * i) for i in range(nfiles)]

    def lookup(self, path):
        """The file id of path ('/menu/image/button.wilay'), None if the archive lacks it."""
        cur, n = 0, self.nodes
        for i, c in enumerate(path.encode('latin-1')):
            nxt = n[2 * cur]
            if nxt < 0:
                return self._leaf(-nxt, path[i:])
            j = nxt ^ c
            if not 0 <= j < len(n) // 2 or n[2 * j + 1] != cur:
                return None
            cur = j
        nxt = n[2 * cur]
        return self._leaf(-nxt, '') if nxt < 0 else None

    def _leaf(self, at, rest):
        end = self.strings.index(b'\0', at)
        if self.strings[at:end].decode('latin-1') != rest:
            return None
        return struct.unpack_from('<I', self.strings, end + 1)[0]

    def names(self):
        """Every path of the archive."""
        out, stack, n = [], [(0, '')], self.nodes
        while stack:
            cur, path = stack.pop()
            nxt = n[2 * cur]
            if nxt < 0:
                end = self.strings.index(b'\0', -nxt)
                out.append(path + self.strings[-nxt:end].decode('latin-1'))
                continue
            for c in range(1, 128):
                j = nxt ^ c
                if 0 <= j < len(n) // 2 and n[2 * j + 1] == cur:
                    stack.append((j, path + chr(c)))
        return sorted(out)

    def read(self, path):
        """The file's bytes. An 'xbc1' block: u32 type (1 = zlib), size, compressed size, the body at +48."""
        fid = self.lookup(path)
        if fid is None:
            sys.exit(f'bf2.arh: no {path}')
        off, csize, size, _, _ = self.files[fid]
        with open(self.image, 'rb') as f:
            f.seek(self.ard + off)
            d = f.read(max(csize, size) + 48)
        if d[:4] == b'xbc1':
            kind, usize, clen = struct.unpack_from('<III', d, 4)
            out = zlib.decompress(d[48:48 + clen]) if kind == 1 else d[48:48 + clen]
            if len(out) != usize:
                sys.exit(f'{path}: xbc1 block of {len(out)} bytes, {usize} expected')
            return out
        return d[:size or csize]


# ---- MIBL textures: the image (block-linear), then a 40-byte footer (size, alignment, width, height, depth,
# dimension, format, mip count, version, 'LBIM') at the end of the last 4 KiB page

FORMATS = {37: ('rgba8', 4, 1), 66: ('bc1', 8, 4), 68: ('bc3', 16, 4)}


class Texture:
    def __init__(self, blob, end):
        """The MIBL whose footer ends at blob[end]."""
        if blob[end - 4:end] != b'LBIM':
            raise ValueError('no MIBL footer')
        self.size, _, self.w, self.h, _, _, self.fmt, self.mips, _ = struct.unpack_from('<9I', blob, end - 40)
        self.kind, self.bpe, self.blk = FORMATS.get(self.fmt, (None, 0, 0))
        # The footer ends the image's pages, or a page of its own when the swizzled image fills them (button.wilay:
        # 131,072 bytes of image in 135,168; mnu001_btn.wilay: 1,024 in 4,096 with the footer)
        used = self.layout()[3] if self.kind else self.size
        self.start = end - self.size if used + 40 <= self.size else end - (self.size + 40 + 4095) // 4096 * 4096

    def layout(self):
        """Width and height in elements, the block height in GOBs, and the bytes the swizzled image spans. The block
        height is the one Tegra picks for the top level: 16, 8, 4, 2 or 1 GOBs by whether one and a half times the
        height in elements reaches 128, 64, 32 or 16 (tegra_swizzle block_height_mip0)."""
        wb, hb = (self.w + self.blk - 1) // self.blk, (self.h + self.blk - 1) // self.blk
        half = hb + hb // 2
        bh = 16 if half >= 128 else 8 if half >= 64 else 4 if half >= 32 else 2 if half >= 16 else 1
        gobs_x, gobs_y = (wb * self.bpe + 63) // 64, ((hb + 7) // 8 + bh - 1) // bh * bh
        return wb, hb, bh, gobs_x * gobs_y * 512

    def offsets(self):
        """The byte offset in the image of each element (block), in row order: block-linear, 64x8-byte GOBs."""
        wb, hb, bh, _ = self.layout()
        row = wb * self.bpe
        gobs_x = (row + 63) // 64
        out = []
        for y in range(hb):
            for xb in range(0, row, self.bpe):
                gob = (y // (8 * bh)) * bh * gobs_x * 512 + (xb // 64) * 512 * bh + ((y % (8 * bh)) // 8) * 512
                out.append(gob + ((xb % 64) // 32) * 256 + ((y % 8) // 2) * 64 + ((xb % 32) // 16) * 32 +
                           (y % 2) * 16 + xb % 16)
        return wb, hb, out


def textures(blob):
    """The MIBL textures of a layout (LAHD), found by their footers."""
    out, at = [], blob.find(b'LBIM')
    while at >= 0:
        try:
            t = Texture(blob, at + 4)
            if 0 <= t.start and t.size and t.w and t.h:
                out.append(t)
        except (ValueError, struct.error):
            pass
        at = blob.find(b'LBIM', at + 4)
    return out


# ---- BC1 / BC3 blocks

def rgb565(v):
    r, g, b = v >> 11, (v >> 5) & 63, v & 31
    return (r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2)


def bc1_palette(c0, c1, four=False):
    """four: the colour half of a BC3 block, which always has four colours, whatever the endpoints' order."""
    a, b = rgb565(c0), rgb565(c1)
    if four or c0 > c1:
        return [a, b, tuple((2 * x + y + 1) // 3 for x, y in zip(a, b)), tuple((x + 2 * y + 1) // 3 for x, y in zip(a, b))]
    return [a, b, tuple((x + y) // 2 for x, y in zip(a, b)), (0, 0, 0)]


def bc1_decode(block, four=False):
    """16 RGBA pixels; index 3 of a BC1 block with c0 <= c1 is transparent (four: a BC3 block's colours)."""
    c0, c1, bits = struct.unpack_from('<HHI', block, 0)
    pal = bc1_palette(c0, c1, four)
    return [pal[k] + ((0,) if not four and c0 <= c1 and k == 3 else (255,))
            for k in ((bits >> 2 * i) & 3 for i in range(16))]


def alpha_palette(a0, a1):
    if a0 > a1:
        return [a0, a1] + [((7 - i) * a0 + i * a1 + 3) // 7 for i in range(1, 7)]
    return [a0, a1] + [((5 - i) * a0 + i * a1 + 2) // 5 for i in range(1, 5)] + [0, 255]


def bc3_alpha_decode(block):
    bits = int.from_bytes(block[2:8], 'little')
    pal = alpha_palette(block[0], block[1])
    return [pal[(bits >> 3 * i) & 7] for i in range(16)]


def nearest(value, pal, dist):
    return min(range(len(pal)), key=lambda k: dist(value, pal[k]))


def bc3_alpha_encode(alpha):
    lo, hi = min(alpha), max(alpha)
    if lo == hi:
        return bytes((hi, lo)) + bytes(6)
    pal = alpha_palette(hi, lo)   # a0 > a1: eight steps between them
    bits = 0
    for i, a in enumerate(alpha):
        bits |= nearest(a, pal, lambda x, y: abs(x - y)) << 3 * i
    return bytes((hi, lo)) + bits.to_bytes(6, 'little')


BC1_TOP = 4   # bc1_encode: the most weighted colours of a block whose pairs are tried as endpoints


def bc1_error(pixels, alpha, c0, c1):
    """The alpha-weighted squared distance of each pixel to the nearest colour of the 4-colour palette of c0 > c1."""
    pal = bc1_palette(c0, c1)
    return sum(a * min(sum((x - y) ** 2 for x, y in zip(p, k)) for k in pal) for p, a in zip(pixels, alpha) if a)


def bc1_encode(pixels, weights):
    """16 RGB triples to a 4-colour BC1 block. The endpoints are the extremes of the pixels along their principal
    axis (weighted, so pixels the alpha hides count little), or a pair of the block's most weighted colours that fits
    it better; every pixel takes the nearest of the four colours."""
    total = sum(weights) or 1.0
    mean = [sum(p[c] * w for p, w in zip(pixels, weights)) / total for c in range(3)]
    cov = [[sum((p[i] - mean[i]) * (p[j] - mean[j]) * w for p, w in zip(pixels, weights)) for j in range(3)]
           for i in range(3)]
    axis = [1.0, 1.0, 1.0]
    for _ in range(8):   # power iteration
        v = [sum(cov[i][j] * axis[j] for j in range(3)) for i in range(3)]
        n = max(abs(x) for x in v)
        if n < 1e-9:
            break
        axis = [x / n for x in v]
    used = [p for p, w in zip(pixels, weights) if w > 0] or pixels
    proj = [sum((p[c] - mean[c]) * axis[c] for c in range(3)) for p in used]
    e0, e1 = used[proj.index(max(proj))], used[proj.index(min(proj))]
    q = lambda c: (round(c[0] * 31 / 255) << 11) | (round(c[1] * 63 / 255) << 5) | round(c[2] * 31 / 255)
    c0, c1 = max(q(e0), q(e1)), min(q(e0), q(e1))
    # The extremes alone miss the block's main colour where a thin light fringe and a dark rim border it: the face
    # then takes an in-between shade unlike the blocks beside it, and an icon's edge shows 4-pixel steps (issue 306).
    # So pairs of the block's BC1_TOP most weighted colours compete with them on the alpha-weighted squared error,
    # summed in integers (round(w * 255) is the alpha again) so runtime/prompts_keys.c bc1_encode picks the same pair.
    alpha = [round(w * 255) for w in weights]
    if c0 != c1:
        weight = {}
        for p, a in zip(pixels, alpha):
            if a:
                weight[q(p)] = weight.get(q(p), 0) + a
        top = sorted(weight, key=lambda c: -weight[c])[:BC1_TOP]   # stable: first seen first among equals
        best = bc1_error(pixels, alpha, c0, c1)
        for i in range(len(top)):
            for j in range(i + 1, len(top)):
                a0, a1 = max(top[i], top[j]), min(top[i], top[j])
                err = bc1_error(pixels, alpha, a0, a1)
                if err < best:
                    best, c0, c1 = err, a0, a1
    if c0 == c1:
        return struct.pack('<HHI', c0, c1, 0)
    pal = bc1_palette(c0, c1)
    bits = 0
    for i, p in enumerate(pixels):
        bits |= nearest(p, pal, lambda x, y: sum((a - b) ** 2 for a, b in zip(x, y))) << 2 * i
    return struct.pack('<HHI', c0, c1, bits)


BLOCKS = {}   # Image.encode: each encoded block by its kind and pixels; the help pages repeat the same labels


class Image:
    """A texture's top level as rows of RGBA tuples, and its encoding back into the layout."""

    def __init__(self, blob, tex, boxes=None):
        """boxes: decode only the elements under these (x, y, w, h) pixel boxes; the rest stay transparent black and
        must not be encoded (the help pages, whose labels are all that changes)."""
        self.tex = tex
        self.w, self.h = tex.w, tex.h
        self.px = [[(0, 0, 0, 0)] * tex.w for _ in range(tex.h)]
        wb, _, offs = tex.offsets()
        data = blob[tex.start:tex.start + tex.size]
        want = None
        if boxes is not None:
            want = {(ex, ey) for x, y, w, h in boxes for ey in range(y // tex.blk, (y + h - 1) // tex.blk + 1)
                    for ex in range(x // tex.blk, (x + w - 1) // tex.blk + 1)}
        for n, o in enumerate(offs):
            bx, by = n % wb, n // wb
            if want is not None and (bx, by) not in want:
                continue
            el = data[o:o + tex.bpe]
            if tex.kind == 'rgba8':
                self.px[by][bx] = tuple(el)
                continue
            cols = bc1_decode(el[8:], four=True) if tex.kind == 'bc3' else bc1_decode(el)
            alpha = bc3_alpha_decode(el) if tex.kind == 'bc3' else [c[3] for c in cols]
            for i in range(16):
                x, y = bx * 4 + i % 4, by * 4 + i // 4
                if x < tex.w and y < tex.h:
                    self.px[y][x] = cols[i][:3] + (alpha[i],)
        self.dirty = set()   # (x, y) of the elements to encode again

    def paste(self, x0, y0, icon):
        """Replace the pixels at x0, y0 with icon (rows of RGBA tuples)."""
        for y, row in enumerate(icon):
            for x, p in enumerate(row):
                self.px[y0 + y][x0 + x] = p
                self.dirty.add(((x0 + x) // self.tex.blk, (y0 + y) // self.tex.blk))

    def encode(self, blob):
        out = bytearray(blob)
        tex = self.tex
        wb, _, offs = tex.offsets()
        for bx, by in sorted(self.dirty):
            n = by * wb + bx
            if tex.kind == 'rgba8':
                el = bytes(self.px[by][bx])
            else:
                pix = tuple(self.px[min(by * 4 + i // 4, self.h - 1)][min(bx * 4 + i % 4, self.w - 1)]
                            for i in range(16))
                el = BLOCKS.get((tex.kind, pix))
                if el is None:
                    colour = bc1_encode([p[:3] for p in pix], [p[3] / 255 for p in pix])
                    el = bc3_alpha_encode([p[3] for p in pix]) + colour if tex.kind == 'bc3' else colour
                    BLOCKS[(tex.kind, pix)] = el
            out[tex.start + offs[n]:tex.start + offs[n] + tex.bpe] = el
        return bytes(out)

    def png(self, path, background=(64, 64, 64)):
        write_png(path, self.px, background)


# ---- PNG in and out (the vendored icons are 4- and 8-bit paletted PNGs)

def read_png(path):
    """Rows of RGBA tuples of a non-interlaced 8-bit RGBA or 1/2/4/8-bit paletted PNG."""
    d = path.read_bytes()
    if d[:8] != b'\x89PNG\r\n\x1a\n':
        sys.exit(f'{path}: not a PNG')
    pos, idat, pal, trns = 8, b'', [], b''
    while pos < len(d):
        n, kind = struct.unpack_from('>I4s', d, pos)
        body = d[pos + 8:pos + 8 + n]
        if kind == b'IHDR':
            w, h, depth, ctype, _, _, interlace = struct.unpack('>IIBBBBB', body)
        elif kind == b'PLTE':
            pal = [tuple(body[i:i + 3]) for i in range(0, n, 3)]
        elif kind == b'tRNS':
            trns = body
        elif kind == b'IDAT':
            idat += body
        pos += 12 + n
    if interlace or not ((ctype == 3 and depth in (1, 2, 4, 8)) or (ctype == 6 and depth == 8)):
        sys.exit(f'{path}: PNG colour type {ctype}, depth {depth}, interlace {interlace} not read')
    raw = zlib.decompress(idat)
    bpp = 4 if ctype == 6 else 1   # bytes per pixel for the filters (at least one)
    stride = (w * (32 if ctype == 6 else depth) + 7) // 8
    rows, prev, pos = [], bytes(stride), 0
    for _ in range(h):
        f, line = raw[pos], bytearray(raw[pos + 1:pos + 1 + stride])
        pos += 1 + stride
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b, c = prev[i], prev[i - bpp] if i >= bpp else 0
            if f == 1:
                line[i] = (line[i] + a) & 255
            elif f == 2:
                line[i] = (line[i] + b) & 255
            elif f == 3:
                line[i] = (line[i] + (a + b) // 2) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        prev = bytes(line)
        if ctype == 6:
            rows.append([tuple(line[4 * x:4 * x + 4]) for x in range(w)])
        else:
            idx = [(line[x * depth // 8] >> (8 - depth - x * depth % 8)) & ((1 << depth) - 1) for x in range(w)]
            rows.append([pal[k] + (trns[k] if k < len(trns) else 255,) for k in idx])
    return rows


def write_png(path, px, background=None):
    """A PNG of px (rows of RGBA tuples), composited on background (an RGB triple) if given."""
    data = bytearray()
    for row in px:
        data.append(0)
        for r, g, b, a in row:
            if background:
                r, g, b = ((c * a + k * (255 - a)) // 255 for c, k in zip((r, g, b), background))
                a = 255
            data += bytes((r, g, b, a))
    chunk = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', len(px[0]), len(px), 8, 6, 0, 0, 0)) +
                     chunk(b'IDAT', zlib.compress(bytes(data), 9)) + chunk(b'IEND', b''))



# ---- icons

FILL = (247, 251, 255)   # the atlas's button faces
INK = (49, 138, 189)     # its letters, rims and glow
WHITE = (255, 255, 255)
TEAL = (34, 168, 190)    # the battle palette's buttons
BRAND = {   # the face buttons' colours, a little darker than the consoles' to read on white
    'xbox_button_a': (76, 160, 36), 'xbox_button_b': (214, 52, 52), 'xbox_button_x': (34, 112, 222),
    'xbox_button_y': (214, 160, 0),
    'playstation_button_cross': (72, 120, 222), 'playstation_button_circle': (222, 60, 72),
    'playstation_button_square': (206, 96, 176), 'playstation_button_triangle': (36, 168, 140),
}


def resample(src, w, h=None):
    """src (rows of RGBA) to w x h (h = w), averaging premultiplied colour over each target pixel's area."""
    h = h or w
    sh, sw = len(src), len(src[0])
    fx, fy = sw / w, sh / h
    out = []
    for y in range(h):
        row = []
        y0, y1 = y * fy, (y + 1) * fy
        for x in range(w):
            x0, x1 = x * fx, (x + 1) * fx
            acc, wsum = [0.0, 0.0, 0.0, 0.0], 0.0
            for sy in range(int(y0), min(sh, int(y1 + 0.999))):
                wy = min(y1, sy + 1) - max(y0, sy)
                for sx in range(int(x0), min(sw, int(x1 + 0.999))):
                    wt = wy * (min(x1, sx + 1) - max(x0, sx))
                    r, g, b, a = src[sy][sx]
                    acc[0] += r * a * wt
                    acc[1] += g * a * wt
                    acc[2] += b * a * wt
                    acc[3] += a * wt
                    wsum += wt
            row.append(tuple(round(c / acc[3]) for c in acc[:3]) + (round(acc[3] / wsum),) if acc[3] else (0, 0, 0, 0))
        out.append(row)
    return out


def blank(w, h):
    return [[(0, 0, 0, 0)] * w for _ in range(h)]


def over(dst, src, x0, y0):
    """src composited over dst (rows of RGBA) at x0, y0, in place."""
    for y, row in enumerate(src):
        for x, p in enumerate(row):
            if not p[3] or not (0 <= y0 + y < len(dst) and 0 <= x0 + x < len(dst[0])):
                continue
            q = dst[y0 + y][x0 + x]
            a = p[3] + q[3] * (255 - p[3]) / 255
            dst[y0 + y][x0 + x] = tuple(round((c * p[3] + d * q[3] * (255 - p[3]) / 255) / a)
                                        for c, d in zip(p[:3], q[:3])) + (round(a),)
    return dst


def icon(kit, name, size):
    return resample(read_png(ICONS / kit / f'{name}.png'), size)


# keyboard: the sticks and the d-pad as small keys side by side; (key, x, y) on a 64-pixel cell, keys of 26 pixels
KEY_GROUPS = {
    'lstick': (('keyboard_w', 19, 4), ('keyboard_a', 0, 30), ('keyboard_s', 19, 30), ('keyboard_d', 38, 30)),
    'dpad': (('keyboard_2', 19, 0), ('keyboard_1', 0, 19), ('keyboard_3', 38, 19), ('keyboard_4', 19, 38)),
    'vertical': (('keyboard_2', 18, 3), ('keyboard_4', 18, 33)),
    'horizontal': (('keyboard_1', 3, 18), ('keyboard_3', 33, 18)),
}


def source(kit, name, size):
    """The Kenney icon (or group of keys) at size x size."""
    if name in KEY_GROUPS:
        s = size / 64
        out = blank(size, size)
        for key, x, y in KEY_GROUPS[name]:
            over(out, icon(kit, key, round(28 * s)), round(x * s), round(y * s))
        return out
    return icon(kit, name, size)


def styled(src, face=FILL, letters=INK, rim=INK, scale=1.0, glow=True):
    """A Kenney icon (white shapes with the letters cut out) in the atlas's style. Inside the shape's outline the
    white becomes face, the cut-out letters letters, any other colour (the highlighted arm of a d-pad, the pressed
    mouse button) rim; around it lie a rim of two pixels at 64 (scale 1) and a glow of six, both in rim."""
    h, w = len(src), len(src[0])
    outside = [[False] * w for _ in range(h)]
    stack = [(x, y) for x in range(w) for y in (0, h - 1)] + [(x, y) for y in range(h) for x in (0, w - 1)]
    while stack:   # the transparent pixels joined to the border
        x, y = stack.pop()
        if 0 <= x < w and 0 <= y < h and not outside[y][x] and src[y][x][3] < 128:
            outside[y][x] = True
            stack += ((x + 1, y), (x - 1, y), (x, y + 1), (x, y - 1))
    dist = [[99.0 if outside[y][x] else 0.0 for x in range(w)] for y in range(h)]
    for _ in range(2):   # chamfer distance to the shape, forwards and backwards
        for ys, steps in ((range(h), ((-1, 0, 1), (0, -1, 1), (-1, -1, 1.414), (1, -1, 1.414))),
                          (range(h - 1, -1, -1), ((1, 0, 1), (0, 1, 1), (1, 1, 1.414), (-1, 1, 1.414)))):
            for y in ys:
                for x in (range(w) if steps[0][0] < 0 else range(w - 1, -1, -1)):
                    for dx, dy, c in steps:
                        if 0 <= x + dx < w and 0 <= y + dy < h and dist[y + dy][x + dx] + c < dist[y][x]:
                            dist[y][x] = dist[y + dy][x + dx] + c
    r_in, r_out = 2.0 * scale, (8.0 if glow else 2.6) * scale
    out = []
    for y in range(h):
        row = []
        for x in range(w):
            r, g, b, a = src[y][x]
            col = face if min(r, g, b) > 180 else rim
            t = a / 255
            if not outside[y][x]:   # the face, and the letters cut out of it
                # A partly transparent pixel beside the outside is the shape's own soft edge and fades to the rim; a
                # letter's edge fades to the letters. Fading the shape's edge to the letters drew a light ring inside
                # the dark rim of the battle palette's buttons, broken into dots once encoded (issue 306).
                edge = any(outside[y + dy][x + dx] for dy in (-1, 0, 1) for dx in (-1, 0, 1)
                           if 0 <= y + dy < h and 0 <= x + dx < w)
                under = rim if edge else letters
                row.append(tuple(round(l + (f - l) * t) for l, f in zip(under, col)) + (255,))
                continue
            d = dist[y][x]
            halo = 1.0 if d <= r_in else max(0.0, 1 - (d - r_in) / (r_out - r_in)) ** 1.6 * (0.9 if glow else 1.0)
            ga = halo * (1 - t)   # the rim and glow under the shape's anti-aliased edge
            al = t + ga
            row.append(tuple(round((f * t + i * ga) / al) for f, i in zip(col, rim)) + (round(al * 255),)
                       if al > 0 else rim + (0,))
        out.append(row)
    return out


def darker(c, k=0.45):
    return tuple(round(v * k) for v in c)


def gloss(px):
    """The battle palette's sheen, as the game's own buttons have one: over the box of the solid pixels (alpha above
    200) an ellipse across the upper half lightens towards white, most at the top, and the lowest 40 % darkens by up
    to 18 %. Alpha stays, so the shape and its box do not move. prompts_keys.c gloss does the same in the same order."""
    h, w = len(px), len(px[0])
    ys = [y for y in range(h) if any(q[3] > 200 for q in px[y])]
    xs = [x for x in range(w) if any(px[y][x][3] > 200 for y in range(h))]
    if not ys or ys[-1] == ys[0] or xs[-1] == xs[0]:
        return px
    x0, x1, y0, y1 = xs[0], xs[-1], ys[0], ys[-1]
    cx, hw, hh = (x0 + x1) / 2, (x1 - x0) / 2, (y1 - y0) / 2
    out = []
    for y in range(h):
        row = []
        t = (y - y0) / (y1 - y0)
        ey = (y - (y0 + hh * 0.42)) / (hh * 0.52)
        for x in range(w):
            q = px[y][x]
            if not q[3]:
                row.append(q)
                continue
            ex = (x - cx) / (hw * 0.86)
            k = 0.42 * math.sqrt(1 - t / 0.5) if 0 <= t < 0.5 and ex * ex + ey * ey <= 1 else 0.0
            col = [c + (255 - c) * k for c in q[:3]]
            if t > 0.6:
                col = [c * (1 - 0.18 * (t - 0.6) / 0.4) for c in col]
            row.append(tuple(round(c) for c in col) + (q[3],))
        out.append(row)
    return out


# ---- the sets: the icon of each Switch button

PAD = {
    'xbox': {'L': 'xbox_lb', 'R': 'xbox_rb', 'ZL': 'xbox_lt', 'ZR': 'xbox_rt', 'plus': 'xbox_button_menu',
             'minus': 'xbox_button_view', 'home': 'xbox_guide', 'capture': 'xbox_button_share', 'L3': 'xbox_ls',
             'R3': 'xbox_rs', 'lstick': 'xbox_stick_l', 'rstick': 'xbox_stick_r', 'dpad': 'xbox_dpad',
             'up': 'xbox_dpad_up', 'down': 'xbox_dpad_down', 'left': 'xbox_dpad_left', 'right': 'xbox_dpad_right',
             'vertical': 'xbox_dpad_vertical', 'horizontal': 'xbox_dpad_horizontal'},
    'playstation': {'L': 'playstation_trigger_l1', 'R': 'playstation_trigger_r1', 'ZL': 'playstation_trigger_l2',
                    'ZR': 'playstation_trigger_r2', 'plus': 'playstation5_button_options',
                    'minus': 'playstation5_button_create', 'capture': 'playstation4_button_share',
                    'L3': 'playstation_button_l3', 'R3': 'playstation_button_r3', 'lstick': 'playstation_stick_l',
                    'rstick': 'playstation_stick_r', 'dpad': 'playstation_dpad', 'up': 'playstation_dpad_up',
                    'down': 'playstation_dpad_down', 'left': 'playstation_dpad_left',
                    'right': 'playstation_dpad_right', 'vertical': 'playstation_dpad_vertical',
                    'horizontal': 'playstation_dpad_horizontal'},
}
# the bottom, right, left and top face buttons: Switch A, B, X, Y in the Xbox layout
FACE = {'xbox': ('xbox_button_a', 'xbox_button_b', 'xbox_button_x', 'xbox_button_y'),
        'playstation': ('playstation_button_cross', 'playstation_button_circle', 'playstation_button_square',
                        'playstation_button_triangle')}
# The icon of every key a bind_ line can name (runtime/input_map.c key_names), and mouse_move for the right stick that
# the mouse drives. Kenney has no numpad digits nor right-hand Shift and Ctrl: those show the plain key.
KEY_ICONS = {
    **{c: f'keyboard_{c}' for c in 'abcdefghijklmnopqrstuvwxyz0123456789'},
    **{f'num{d}': f'keyboard_{d}' for d in range(10)},
    **{f'f{n}': f'keyboard_f{n}' for n in (2, 3, 4, 5, 6, 7, 9, 12)},
    **{d: f'keyboard_arrow_{d}' for d in ('up', 'down', 'left', 'right')},
    'space': 'keyboard_space', 'tab': 'keyboard_tab', 'lshift': 'keyboard_shift', 'rshift': 'keyboard_shift',
    'lctrl': 'keyboard_ctrl', 'rctrl': 'keyboard_ctrl', 'lalt': 'keyboard_alt', 'enter': 'keyboard_enter',
    'backspace': 'keyboard_backspace', 'capslock': 'keyboard_capslock', 'insert': 'keyboard_insert',
    'delete': 'keyboard_delete', 'home': 'keyboard_home', 'end': 'keyboard_end', 'pageup': 'keyboard_page_up',
    'pagedown': 'keyboard_page_down',
    'mouse_l': 'mouse_left', 'mouse_r': 'mouse_right', 'mouse_m': 'mouse_scroll', 'mouse_x1': 'mouse_side_back',
    'mouse_x2': 'mouse_side_forward',
    'num_add': 'keyboard_numpad_plus', 'num_sub': 'keyboard_minus', 'num_mul': 'keyboard_asterisk',
    'num_div': 'keyboard_slash_forward', 'num_decimal': 'keyboard_period',
    'minus': 'keyboard_minus', 'equals': 'keyboard_equals', 'lbracket': 'keyboard_bracket_open',
    'rbracket': 'keyboard_bracket_close', 'semicolon': 'keyboard_semicolon', 'apostrophe': 'keyboard_apostrophe',
    'comma': 'keyboard_comma', 'period': 'keyboard_period', 'slash': 'keyboard_slash_forward',
    'backslash': 'keyboard_slash_back', 'grave': 'keyboard_tilde',
    'mouse_move': 'mouse_move',
    # The punctuation keys by the character the keyboard layout in use puts there (runtime/input.h input_key_char),
    # as the Controls tab labels them; a character without an icon falls back to the key's US one above.
    **{f'char:{c}': f'keyboard_{c}' for c in 'abcdefghijklmnopqrstuvwxyz0123456789'},
    'char:-': 'keyboard_minus', 'char:=': 'keyboard_equals', 'char:[': 'keyboard_bracket_open',
    'char:]': 'keyboard_bracket_close', 'char:;': 'keyboard_semicolon', "char:'": 'keyboard_apostrophe',
    'char:,': 'keyboard_comma', 'char:.': 'keyboard_period', 'char:/': 'keyboard_slash_forward',
    'char:\\': 'keyboard_slash_back', 'char:`': 'keyboard_tilde', 'char:~': 'keyboard_tilde',
    'char:!': 'keyboard_exclamation', 'char:?': 'keyboard_question', 'char::': 'keyboard_colon',
    'char:*': 'keyboard_asterisk', 'char:+': 'keyboard_plus', 'char:<': 'keyboard_bracket_less',
    'char:>': 'keyboard_bracket_greater', 'char:^': 'keyboard_caret', 'char:"': 'keyboard_quote',
    'char:_': 'keyboard_underscore',
}
# runtime/input_map.c DEFAULT_KEYS (Switch home, capture, SL and SR have no key). With other bind_ lines the runtime
# draws this set again for the keys bound (runtime/prompts_keys.c), from the icons of KEY_ICONS in prompts/keys/.
KEYS = {'A': 'keyboard_e', 'B': 'keyboard_shift', 'X': 'keyboard_space', 'Y': 'mouse_left', 'L': 'keyboard_q',
        'R': 'keyboard_r', 'ZL': 'keyboard_z', 'ZR': 'keyboard_f', 'plus': 'keyboard_tab', 'minus': 'keyboard_m',
        'L3': 'keyboard_ctrl', 'R3': 'keyboard_c', 'lstick': 'lstick', 'rstick': 'mouse_move', 'dpad': 'dpad',
        'up': 'keyboard_2', 'down': 'keyboard_4', 'left': 'keyboard_1', 'right': 'keyboard_3',
        'vertical': 'vertical', 'horizontal': 'horizontal'}


def pad_set(kit, nintendo):
    face = FACE[kit]
    if nintendo:   # Switch A B X Y on the right, bottom, top and left buttons
        face = (face[1], face[0], face[3], face[2])
    return kit, dict(zip('ABXY', face), **PAD[kit])


SETS = {
    'xbox': pad_set('xbox', False),
    'xbox_nintendo': pad_set('xbox', True),
    'playstation': pad_set('playstation', False),
    'playstation_nintendo': pad_set('playstation', True),
    'keyboard': ('keyboard', KEYS),
}


class Painter:
    """The styled icons of one set, cached by everything that shapes them."""

    def __init__(self, kit_set):
        self.kit, self.names = SETS[kit_set]
        self.cache = {}

    def has(self, button):
        return button in self.names

    def atlas_cell(self, button, size):
        name = self.names[button]
        return self._get(('atlas', name, size), lambda: styled(source(self.kit, name, size),
                                                                  letters=BRAND.get(name, INK), scale=size / 64))

    def palette(self, button, size, w=None, h=None):
        """The battle palette's style: a solid button in its brand's colour (teal for the rest) with white
        letters and a sheen (gloss)."""
        name = self.names[button]
        face = BRAND.get(name, TEAL)

        def make():
            src = source(self.kit, name, size)
            if w:
                src = resample(src, w, h)
            return gloss(styled(src, face=face, letters=WHITE, rim=darker(face), scale=size / 64, glow=False))
        return self._get(('palette', name, size, w, h), make)

    def _get(self, key, make):
        if key not in self.cache:
            self.cache[key] = make()
        return self.cache[key]


# ---- the layouts

# button.wilay and font_icon.wilay: an atlas of 8x4 cells, 64 and 24 pixels; (column, row) of each button
CELLS = {
    'dpad': (0, 0), 'capture': (1, 0), 'home': (2, 0), 'minus': (3, 0), 'plus': (4, 0), 'X': (5, 0), 'Y': (6, 0),
    'A': (7, 0), 'B': (0, 1), 'L3': (1, 1), 'R3': (2, 1), 'lstick': (3, 1), 'rstick': (4, 1), 'L': (5, 1),
    'R': (6, 1), 'ZL': (7, 1), 'ZR': (0, 2), 'ZL2': (3, 2), 'ZR2': (4, 2), 'up': (0, 3), 'down': (1, 3),
    'left': (2, 3), 'right': (3, 3), 'vertical': (4, 3), 'horizontal': (5, 3),
}   # (1, 2) and (2, 2) are SL and SR, Joy-Con only: they stay, as do the buttons a set has no icon for


def atlas(imgs, p):
    img = imgs[-1]
    size = img.w // 8
    for cell, (col, row) in CELLS.items():
        button = cell[:2] if cell in ('ZL2', 'ZR2') else cell
        if p.has(button):
            img.paste(col * size, row * size, p.atlas_cell(button, size))


def palette(imgs, p):
    """mnu032_button_icon(_new).wilay: the battle palette's A B X Y, 72-pixel cells in a row."""
    img = imgs[-1]
    for k, button in enumerate('ABXY'):
        img.paste(k * 72, 0, p.palette(button, 72))


def opaque_box(px, threshold=128):
    """x0, y0, x1, y1 (inclusive) of the pixels of px (rows of RGBA) with at least threshold alpha; None if none."""
    ys = [y for y, row in enumerate(px) if any(q[3] >= threshold for q in row)]
    xs = [x for x in range(len(px[0])) if any(row[x][3] >= threshold for row in px)]
    return (xs[0], ys[0], xs[-1], ys[-1]) if xs and ys else None


PUSH_SIDE = 7   # the raised disc's side below its face, in pixels; the pressed disc shows what is left of it


def push(imgs, p):
    """mnu032_button_push_main.wilay: textures 2 to 9 are A A B B X X Y Y as discs tilted away (96x80), each pair
    raised, then pressed: in the game's file the second disc of a pair has the same face 4 pixels lower, over a side
    that much shorter (the layouts that use them: mnu032_buttonchallenge.uio, mnu032_btnchal.wilay). Each of ours is
    drawn over the box the game's disc fills in the same texture (opaque_box), its face over a darker copy of it, so
    both of a pair sit where the game's do. Before, both were drawn alike and reached 7 pixels below the game's disc
    (looked at for issue 306)."""
    boxes = [opaque_box(img.px) for img in imgs[2:10]]
    if None in boxes:
        sys.exit('mnu032_button_push_main.wilay: a disc texture is empty')
    for k, button in enumerate('AABBXXYY'):
        img, (x0, y0, x1, y1) = imgs[2 + k], boxes[k]
        raised = boxes[k - k % 2]
        fw, fh = x1 - x0 + 1, raised[3] - raised[1] + 1 - PUSH_SIDE   # the face is the raised disc's less its side
        side_h = y1 - y0 + 1 - fh
        if fw < 8 or fh < 8 or side_h < 0:
            sys.exit(f'mnu032_button_push_main.wilay: texture {2 + k} is not a disc ({x0},{y0})-({x1},{y1})')
        # the icon's own margin: size the canvas so the opaque face is fw x fh
        first = opaque_box(p.palette(button, fw, fw, fh))
        cw = round(fw * fw / (first[2] - first[0] + 1))
        ch = round(fh * fh / (first[3] - first[1] + 1))
        top = p.palette(button, cw, cw, ch)
        tx0, ty0, _, _ = opaque_box(top)
        side = [[darker(q[:3], 0.6) + (q[3],) for q in row] for row in top]
        canvas = over(over(blank(img.w, img.h), side, x0 - tx0, y0 - ty0 + side_h), top, x0 - tx0, y0 - ty0)
        img.paste(0, 0, canvas)


def circle(imgs, p):
    """mnu032_btn_circle.wilay: a white B button (radius 37 about the centre) inside a ring; the button is drawn
    again over the ring's inside."""
    img = imgs[-1]
    cx, cy = img.w // 2, img.h // 2
    ring = img.px[cy - 46][cx]   # the ring's inside, above the button
    base = [[ring if (x - cx + 0.5) ** 2 + (y - cy + 0.5) ** 2 <= 40 ** 2 else img.px[y][x]
             for x in range(img.w)] for y in range(img.h)]
    over(base, p.atlas_cell('B', 96), cx - 48, cy - 48)
    img.paste(cx - 48, cy - 48, [row[cx - 48:cx + 48] for row in base[cy - 48:cy + 48]])


def plus(imgs, p):
    """mnu001_btn.wilay: the plus button, 32x32."""
    imgs[-1].paste(0, 0, p.atlas_cell('plus', 32))


# ---- the help pages the D-pad opens in the field (battle, field and camera controls): 1280x720 BC3 pictures of a
# Switch with labels in the atlas's style baked in, one file per language, the labels in the same places in all but
# one (HELP_MOVED). Each label is (the atlas cell the game drew, its size, x, y, the button ours shows when it is not
# that cell's). Found by matching the atlas's cells, scaled, against the English pages (masked normalised cross
# correlation), and checked on every language by help_check. The Switch drawn on them stays: it shows where the buttons
# are on the console the pages were made for, and the labels name them.

HELP_DIR = '/menu/image/'
HELP_LANGS = ('', '_cn', '_fr', '_ge', '_it', '_kr', '_sp', '_tw', '_us')
HELP_NAV = (('up', 32, 284, 631, None), ('left', 32, 255, 656, None), ('right', 32, 312, 656, None))
HELP_LABELS = {
    'mnu103_bhelp_1': (
        ('plus', 40, 694, 101, None), ('R', 38, 849, 185, None), ('lstick', 64, 365, 195, None),
        ('X', 38, 901, 260, None), ('Y', 38, 901, 339, None), ('A', 38, 901, 418, None), ('B', 38, 901, 497, None),
        ('up', 38, 341, 299, None), ('right', 38, 341, 379, None), ('down', 38, 341, 458, None),
        ('left', 38, 341, 537, None), ('rstick', 64, 842, 577, None)) + HELP_NAV,
    'mnu103_bhelp_2': (
        ('ZL2', 38, 323, 125, 'ZL'), ('ZR', 38, 920, 125, None), ('R', 60, 701, 272, None), ('Y', 60, 787, 270, None),
        ('R', 60, 701, 360, None), ('A', 60, 788, 359, None), ('R', 60, 701, 447, None),
        ('B', 60, 787, 446, None)) + HELP_NAV,
    'mnu103_fhelp_1': (
        ('plus', 40, 694, 101, None), ('minus', 40, 547, 102, None), ('R', 38, 849, 185, None),
        ('lstick', 64, 365, 195, None), ('X', 38, 901, 260, None), ('Y', 40, 900, 338, None),
        ('A', 38, 901, 418, None), ('B', 38, 901, 497, None), ('down', 38, 341, 422, None),
        ('rstick', 64, 842, 577, None)) + HELP_NAV,
    'mnu103_fhelp_2': (
        ('ZL2', 38, 323, 124, 'ZL'), ('ZR', 38, 925, 124, None), ('R', 60, 701, 329, None),
        ('B', 60, 789, 328, None)) + HELP_NAV,
    # "L + R (Press)": the camera reset is the right stick's click
    'mnu103_chelp': (
        ('L', 38, 375, 266, None), ('right', 42, 425, 264, None), ('L', 38, 375, 354, None),
        ('left', 42, 425, 352, None), ('L', 38, 375, 441, None), ('down', 42, 425, 439, None),
        ('L', 38, 1031, 485, None), ('rstick', 38, 1084, 486, None), ('L', 38, 1031, 526, None),
        ('rstick', 38, 1084, 526, 'R3')) + HELP_NAV,
}
HELP_MOVED = {('mnu103_chelp_it', 1084, 526): (1167, 526)}   # Italian puts "premi" before the click
HELP_MATCH = 24   # help_check: the most mean difference per channel from the game's own label
HELP_SOLID = 100  # help_clear: the template's alpha from which the game's label hides the page under it


def help_labels(page):
    """The labels of a help page file ('mnu103_chelp_it'): (cell, size, x, y, button)."""
    base = next(b for b in HELP_LABELS if page == b or page[len(b):] in HELP_LANGS and page.startswith(b))
    out = []
    for cell, size, x, y, button in HELP_LABELS[base]:
        x, y = HELP_MOVED.get((page, x, y), (x, y))
        out.append((cell, size, x, y, button or (cell[:2] if cell in ('ZL2', 'ZR2') else cell)))
    return out


def help_pages(arc):
    """Every help page file of the archive, as its path."""
    return [f'{HELP_DIR}{base}{lang}.wilay' for base in HELP_LABELS for lang in HELP_LANGS
            if arc.lookup(f'{HELP_DIR}{base}{lang}.wilay') is not None]


def atlas_template(atlas_px, cell, size):
    """The game's own label: the atlas cell (64 pixels, button.wilay) at size x size."""
    col, row = CELLS[cell]
    return resample([r[col * 64:(col + 1) * 64] for r in atlas_px[row * 64:(row + 1) * 64]], size)


def help_check(px, tmpl, x, y):
    """Whether the page shows the game's label tmpl at x, y: the mean difference per channel over the label's solid
    pixels is at most HELP_MATCH."""
    total = n = 0
    for j, row in enumerate(tmpl):
        for i, q in enumerate(row):
            if q[3] > 200:
                total += sum(abs(a - b) for a, b in zip(px[y + j][x + i][:3], q[:3]))
                n += 3
    return n and total / n <= HELP_MATCH


def help_clear(px, tmpl, x, y):
    """The page's pixels around the label tmpl at x, y, with the label taken out: the rows of the box the label
    spans, each pixel the label hides (alpha HELP_SOLID or more, and one pixel around) filled from the nearest visible
    pixels left and right on its row and above and below in its column, each pair interpolated by distance, the two
    averaged. The faint rest of the glow stays; ours lies over it. Returns rows of RGBA tuples."""
    s = len(tmpl)
    hide = [[False] * s for _ in range(s)]
    for j in range(s):
        for i in range(s):
            if tmpl[j][i][3] >= HELP_SOLID:
                for dj in (-1, 0, 1):
                    for di in (-1, 0, 1):
                        if 0 <= j + dj < s and 0 <= i + di < s:
                            hide[j + dj][i + di] = True
    box = [list(px[y + j][x:x + s]) for j in range(s)]
    out = [row[:] for row in box]

    def fill(a, b, da, db):   # a visible pixel da before, b one db after (None: no such pixel)
        if a is None:
            return b
        if b is None:
            return a
        return tuple((ca * db + cb * da) / (da + db) for ca, cb in zip(a, b))

    for j in range(s):
        for i in range(s):
            if not hide[j][i]:
                continue
            l = next((k for k in range(i - 1, -1, -1) if not hide[j][k]), None)
            r = next((k for k in range(i + 1, s) if not hide[j][k]), None)
            u = next((k for k in range(j - 1, -1, -1) if not hide[k][i]), None)
            d = next((k for k in range(j + 1, s) if not hide[k][i]), None)
            row = fill(None if l is None else box[j][l], None if r is None else box[j][r],
                       0 if l is None else i - l, 0 if r is None else r - i)
            col = fill(None if u is None else box[u][i], None if d is None else box[d][i],
                       0 if u is None else j - u, 0 if d is None else d - j)
            got = [c for c in (row, col) if c is not None]
            if got:
                out[j][i] = tuple(round(sum(c) / len(got)) for c in zip(*got))
    return out


def help_page(blob, atlas_px, name):
    """The page's picture and, per label it shows as the game drew it, (x, y, size, button, the box with the label
    taken out); the labels it does not show so are left as they are and reported."""
    tex = textures(blob)
    if len(tex) != 1 or tex[0].kind != 'bc3' or (tex[0].w, tex[0].h) != (1280, 720):
        sys.exit(f'{name}: not a 1280x720 BC3 help page')
    img = Image(blob, tex[0], [(x, y, size, size) for _, size, x, y, _ in help_labels(name)])
    labels = []
    for cell, size, x, y, button in help_labels(name):
        tmpl = atlas_template(atlas_px, cell, size)
        if help_check(img.px, tmpl, x, y):
            labels.append((x, y, size, button, help_clear(img.px, tmpl, x, y)))
        else:
            print(f'{name}: no {cell} label at {x},{y}; left as the game drew it')
    return img, labels


def help_draw(img, labels, p):
    """Our label over each cleared box. img.px is changed in place; dirty blocks are marked."""
    for x, y, size, button, box in labels:
        if not p.has(button):
            continue
        img.paste(x, y, over([row[:] for row in box], p.atlas_cell(button, size), 0, 0))


def xbc1(name, data):
    """data in an xbc1 block as the archive stores it: 'xbc1', u32 1 (zlib), size, compressed size, a u32 the game
    does not check (0 here), the file name in 28 bytes, then the zlib stream. The help pages go out so, a tenth of
    their size; the game reads add-on content files through the same loader as the archive's."""
    body = zlib.compress(data, 9)
    return b'xbc1' + struct.pack('<IIII', 1, len(data), len(body), 0) + name.encode()[:27].ljust(28, b'\0') + body


LAYOUTS = {
    '/menu/image/button.wilay': atlas,
    '/menu/image/font_icon.wilay': atlas,
    '/menu/image/mnu032_button_icon.wilay': palette,
    '/menu/image/mnu032_button_icon_new.wilay': palette,
    '/menu/image/mnu032_button_push_main.wilay': push,
    '/menu/image/mnu032_btn_circle.wilay': circle,
    '/menu/image/mnu001_btn.wilay': plus,
}


# ---- the text: BDAT message tables
#
# A file is u32 table count, u32 size, then a u32 offset per table. A table is 'BDAT', then at +0x08 u16 row size, +0x0e
# u16 rows offset, +0x10 u16 row count, +0x16 u16 key, +0x18 u32 strings offset, +0x1c u32 strings length, all from
# the table's start; its strings end it. A row's string column holds the string's offset from the table's start.

TEXT_SET = 'text'
TEXT_FILES = ('common_ms', 'menu_tutorial', 'menu_tutorial_chbtl')   # the tables with the L3 and R3 tags
TABLE_ALIGN = 8   # the tables of a many-table file start on this
STICK_L, STICK_R = b'icon=L3 ', b'icon=R3 '
CLICK_L, CLICK_R = b'icon=L3_push ', b'icon=R3_push '


def bdat_cipher(data, key, decode):
    """The strings' scrambling: two running keys, one for the even bytes and one for the odd, each adding the bytes
    of the scrambled text it has passed."""
    out, k = bytearray(data), [(~key >> 8) & 255, ~key & 255]
    for i, b in enumerate(data):
        c = b if decode else b ^ k[i & 1]
        out[i] = b ^ k[i & 1]
        k[i & 1] = (k[i & 1] + c) & 255
    return bytes(out)


def table_press_tags(table):
    """The table with its click lines on the click's tag; the table itself when it has none, None when it does not
    have the shape below. Every L3 line is a click. The R3 lines are, in every language, pointing the camera, the click
    that puts it behind the player, and its height and zoom: the second of three. The new strings go after the old
    ones, so only their rows change."""
    row_size, = struct.unpack_from('<H', table, 0x08)
    rows_at, rows = struct.unpack_from('<HH', table, 0x0e)
    key, = struct.unpack_from('<H', table, 0x16)
    at, length = struct.unpack_from('<II', table, 0x18)
    text = bytearray(bdat_cipher(table[at:at + length], key, True))
    strings = [(m.start(), m.group()) for m in re.finditer(rb'[^\0]+', bytes(text))]
    right = [s for s in strings if STICK_R in s[1]]
    if len(right) not in (0, 3):
        return None
    press = [s for s in strings if STICK_L in s[1]] + right[1:2]
    if not press:
        return table
    out = bytearray(table)
    for pos, s in press:
        old = struct.pack('<I', at + pos)
        new = struct.pack('<I', at + len(text))
        refs = [p for r in range(rows) for p in range(rows_at + r * row_size, rows_at + (r + 1) * row_size - 3)
                if table[p:p + 4] == old]
        if not refs:
            return None
        for p in refs:
            out[p:p + 4] = new
        text += s.replace(STICK_L, CLICK_L).replace(STICK_R, CLICK_R) + b'\0'
    text += bytes(-(len(text) - length) % TABLE_ALIGN)
    struct.pack_into('<I', out, 0x1c, len(text))
    return bytes(out[:at]) + bdat_cipher(text, key, False)


def press_text(blob):
    """The BDAT file with its click lines on the click's tag; None when a table does not have the expected shape or
    nothing changed."""
    count, = struct.unpack_from('<I', blob, 0)
    offsets = list(struct.unpack_from(f'<{count}I', blob, 8))
    out = bytearray(blob[:offsets[0]])
    for t, start in enumerate(offsets):
        table = blob[start:offsets[t + 1] if t + 1 < count else len(blob)]
        new = table_press_tags(table)
        if new is None:
            return None
        struct.pack_into('<I', out, 8 + 4 * t, len(out))
        out += new
    struct.pack_into('<I', out, 4, len(out))
    return bytes(out) if bytes(out) != blob else None


def text_files(arc):
    """The BDAT paths of TEXT_FILES in every language of the archive."""
    wanted = {f'{name}.bdat' for name in TEXT_FILES}
    return [n for n in arc.names() if n.startswith('/bdat/') and n.count('/') == 3 and n.rsplit('/', 1)[1] in wanted]


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--version', default='v301')
    ap.add_argument('--romfs', type=Path, help='default build/extracted/<version>/romfs')
    ap.add_argument('--out', type=Path, help='default build/<version>/prompts')
    ap.add_argument('--png', type=Path, help='also write the textures before and after as PNG here')
    ap.add_argument('--survey', type=Path, help='write the textures of the image layouts matching --match as PNG here')
    ap.add_argument('--match', default=r'button|btn|key|guide|icon|pad|operation|tutorial')
    args = ap.parse_args()
    arc = Archive(args.romfs or ROOT / 'build/extracted' / args.version / 'romfs')

    if args.survey:
        pat = re.compile(args.match)
        names = [n for n in arc.names() if n.startswith('/menu/image/') and n.endswith('.wilay') and pat.search(n)]
        for n in names:
            blob = arc.read(n)
            for k, t in enumerate(textures(blob)):
                if t.kind:
                    Image(blob, t).png(args.survey / f'{Path(n).stem}.{k}.png')
                else:
                    print(f'{n}: texture {k} format {t.fmt} not decoded')
        print(f'{len(names)} layouts surveyed into {args.survey}')
        return

    out = args.out or ROOT / 'build' / args.version / 'prompts'
    lines = []
    painters = {s: Painter(s) for s in SETS}
    for path, redraw in LAYOUTS.items():
        blob = arc.read(path)
        texs = textures(blob)
        if any(not t.kind for t in texs):
            sys.exit(f'{path}: a texture format this tool does not write')
        stem = Path(path).stem
        if args.png:
            for k, t in enumerate(texs):
                Image(blob, t).png(args.png / f'{stem}.{k}.game.png')
        for kit_set, painter in painters.items():
            imgs = [Image(blob, t) for t in texs]
            redraw(imgs, painter)
            new = blob
            for img in imgs:
                new = img.encode(new)
            if args.png:
                for k, t in enumerate(texs):
                    if imgs[k].dirty:
                        Image(new, t).png(args.png / f'{stem}.{k}.{kit_set}.png')
            dst = out / kit_set / path.lstrip('/')
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(new)
            lines.append(f'{kit_set}\t{path.lstrip("/")}\t{len(new)}\t{hashlib.sha256(new).hexdigest()}')
        print(f'{path}: {len(painters)} sets')
    atlas_px = Image(arc.read('/menu/image/button.wilay'), textures(arc.read('/menu/image/button.wilay'))[-1]).px
    pages, helps = help_pages(arc), []
    for path in pages:
        blob = arc.read(path)
        name = Path(path).stem
        img, labels = help_page(blob, atlas_px, name)
        helps.append((path, blob, labels))
        base = img.px
        for kit_set, painter in painters.items():
            img.px, img.dirty = [row[:] for row in base], set()
            help_draw(img, labels, painter)
            new = xbc1(Path(path).name, img.encode(blob))
            dst = out / kit_set / path.lstrip('/')
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(new)
            lines.append(f'{kit_set}\t{path.lstrip("/")}\t{len(new)}\t{hashlib.sha256(new).hexdigest()}')
    print(f'help pages: {len(pages)} in {len(painters)} sets')
    for path in text_files(arc):
        new = press_text(arc.read(path))
        if new is None:   # the game's own text stays: the wrong icon on a few lines, not a failed setup
            print(f'{path}: not the expected lines, left as it is')
            continue
        dst = out / TEXT_SET / path.lstrip('/')
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(new)
        lines.append(f'{TEXT_SET}\t{path.lstrip("/")}\t{len(new)}\t{hashlib.sha256(new).hexdigest()}')
        print(f'{path}: click prompts')
    lines += key_bank(arc, out, helps)
    (out / 'manifest.tsv').write_text('\n'.join(lines) + '\n')


KEY_SET, BANK_SET, BANK_FILE, HELP_FILE = 'keyboard', 'keys', 'keys.bin', 'help.bin'
BANK_MAGIC, HELP_MAGIC = b'XC2KEYS1', b'XC2HELP1'


def pad_icons():
    """Every icon of the gamepad sets, as (bank name, kit, file): the bank names them by their file."""
    names = {n for kit in PAD.values() for n in kit.values()} | {n for face in FACE.values() for n in face}
    return [(n, n.split('_')[0].rstrip('45'), n) for n in sorted(names)]


def key_bank(arc, out, helps):
    """What runtime/prompts_keys.c needs to draw a set again for other bindings, keyboard or gamepad: the game's own
    LAYOUTS, the base it draws on; keys.bin, every icon of KEY_ICONS and of the gamepad sets (pad_icons) at its own
    size; and the help pages as the game made them (help/, in xbc1 blocks) with help.bin, their labels. keys.bin:
    BANK_MAGIC, u32 icon count, u32 name count, each icon as u16 width, u16 height and its RGBA rows, then each name as
    u8 length, the name and the u16 index of its icon. help.bin: HELP_MAGIC, u32 page count, then per page u8 name
    length, its path under menu/image/, u16 label count and per label u16 x, y and size, u8 button name length, the
    button (CELLS) and the size x size RGBA box with the game's label taken out (help_clear). All go in the set
    "keys", which the game is never served. Returns their manifest lines."""
    files, icons, index = [], [], {}
    for path in LAYOUTS:
        files.append((path.lstrip('/'), arc.read(path)))
    keys, names = bytearray(), 0

    def add(name, kit, kenney):
        nonlocal keys, names
        if (kit, kenney) not in index:
            index[(kit, kenney)] = len(icons)
            icons.append(read_png(ICONS / kit / f'{kenney}.png'))
        keys += bytes((len(name),)) + name.encode() + struct.pack('<H', index[(kit, kenney)])
        names += 1

    for name, kenney in KEY_ICONS.items():
        add(name, KEY_SET, kenney)
    for name, kit, kenney in pad_icons():
        add(name, kit, kenney)
    bank = bytearray(BANK_MAGIC + struct.pack('<II', len(icons), names))
    for px in icons:
        bank += struct.pack('<HH', len(px[0]), len(px)) + bytes(c for row in px for p in row for c in p)
    files.append((BANK_FILE, bytes(bank + keys)))
    help_bin = bytearray(HELP_MAGIC + struct.pack('<I', len(helps)))
    for path, blob, labels in helps:
        rel = path[len(HELP_DIR):]
        help_bin += bytes((len(rel),)) + rel.encode() + struct.pack('<H', len(labels))
        for x, y, size, button, box in labels:
            help_bin += struct.pack('<HHH', x, y, size) + bytes((len(button),)) + button.encode()
            help_bin += bytes(c for row in box for p in row for c in p)
        files.append(('help/' + rel, xbc1(Path(path).name, blob)))
    files.append((HELP_FILE, bytes(help_bin)))
    lines = []
    for rel, data in files:
        dst = out / BANK_SET / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
        lines.append(f'{BANK_SET}\t{rel}\t{len(data)}\t{hashlib.sha256(data).hexdigest()}')
    print(f'{BANK_SET}: {len(icons)} icons for {names} keys and gamepad inputs, {len(LAYOUTS)} layouts, '
          f'{len(helps)} help pages')
    return lines


if __name__ == '__main__':
    main()

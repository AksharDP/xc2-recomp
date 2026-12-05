// A zlib stream decoder (zinflate.h): the zlib header, then deflate blocks as RFC 1951 3.2 lays them out (stored,
// fixed Huffman codes, codes of their own), then the Adler-32 of the output. Canonical Huffman codes are decoded a bit
// at a time from the count of codes of each length (RFC 1951 3.2.2), which is short and fast enough for the few
// megabytes the prompts read at start.
#include "zinflate.h"

#include <string.h>

typedef struct {
    const uint8_t *src;
    size_t n, pos;      // bytes of src, the next byte to read
    uint32_t bits;      // bits read but not used, low first
    int nbits;
    uint8_t *out;
    size_t cap, len;
} In;

// n bits (n <= 16) low first, or -1 past the end of the stream.
static int take(In *s, int n) {
    while (s->nbits < n) {
        if (s->pos >= s->n) return -1;
        s->bits |= (uint32_t)s->src[s->pos++] << s->nbits;
        s->nbits += 8;
    }
    int v = (int)(s->bits & ((1u << n) - 1));
    s->bits >>= n;
    s->nbits -= n;
    return v;
}

enum { MAXBITS = 15 };

typedef struct {
    uint16_t count[MAXBITS + 1];   // codes of each length
    uint16_t symbol[288];          // the symbols by code, shortest codes first
} Huff;

// The code of the lengths of n symbols (0: unused). 0 for an over-subscribed set of lengths; an incomplete one is
// allowed, as zlib allows it for a single distance code.
static int build(Huff *h, const uint8_t *len, int n) {
    memset(h->count, 0, sizeof h->count);
    for (int i = 0; i < n; i++) h->count[len[i]]++;
    int left = 1;
    for (int b = 1; b <= MAXBITS; b++) {
        left = left * 2 - h->count[b];
        if (left < 0) return 0;
    }
    uint16_t offs[MAXBITS + 2];
    offs[1] = 0;
    for (int b = 1; b <= MAXBITS; b++) offs[b + 1] = (uint16_t)(offs[b] + h->count[b]);
    for (int i = 0; i < n; i++)
        if (len[i]) h->symbol[offs[len[i]]++] = (uint16_t)i;
    return 1;
}

// The next symbol, or -1 for a code the table lacks or the end of the stream.
static int decode(In *s, const Huff *h) {
    int code = 0, first = 0, index = 0;
    for (int b = 1; b <= MAXBITS; b++) {
        int bit = take(s, 1);
        if (bit < 0) return -1;
        code |= bit;
        int count = h->count[b];
        if (code - first < count) return h->symbol[index + code - first];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

static const uint16_t LBASE[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                   31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t LEXTRA[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t DBASE[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                   193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t DEXTRA[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

// One block's symbols with the codes lit (literals and lengths) and dist. 1 at the end-of-block symbol.
static int codes(In *s, const Huff *lit, const Huff *dist) {
    for (;;) {
        int sym = decode(s, lit);
        if (sym < 0) return 0;
        if (sym < 256) {
            if (s->len >= s->cap) return 0;
            s->out[s->len++] = (uint8_t)sym;
        } else if (sym == 256) {
            return 1;
        } else {
            sym -= 257;
            if (sym >= 29) return 0;
            int e = take(s, LEXTRA[sym]);
            int d = decode(s, dist);
            if (e < 0 || d < 0 || d >= 30) return 0;
            int de = take(s, DEXTRA[d]);
            if (de < 0) return 0;
            size_t len = (size_t)LBASE[sym] + (size_t)e, back = (size_t)DBASE[d] + (size_t)de;
            if (back > s->len || len > s->cap - s->len) return 0;
            for (size_t i = 0; i < len; i++, s->len++) s->out[s->len] = s->out[s->len - back];
        }
    }
}

static int stored(In *s) {
    s->bits = 0, s->nbits = 0;   // to the next byte
    if (s->n - s->pos < 4) return 0;
    unsigned len = s->src[s->pos] | s->src[s->pos + 1] << 8, nlen = s->src[s->pos + 2] | s->src[s->pos + 3] << 8;
    s->pos += 4;
    if ((len ^ 0xffffu) != nlen || s->n - s->pos < len || s->cap - s->len < len) return 0;
    memcpy(s->out + s->len, s->src + s->pos, len);
    s->pos += len, s->len += len;
    return 1;
}

static int fixed(In *s) {
    Huff lit, dist;
    uint8_t len[288];
    for (int i = 0; i < 288; i++) len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
    build(&lit, len, 288);
    for (int i = 0; i < 30; i++) len[i] = 5;
    build(&dist, len, 30);
    return codes(s, &lit, &dist);
}

static int dynamic(In *s) {
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    int nlen = take(s, 5), ndist = take(s, 5), ncode = take(s, 4);
    if (nlen < 0 || ndist < 0 || ncode < 0) return 0;
    nlen += 257, ndist += 1, ncode += 4;
    if (nlen > 286 || ndist > 30) return 0;
    uint8_t len[320] = {0};
    for (int i = 0; i < ncode; i++) {
        int v = take(s, 3);
        if (v < 0) return 0;
        len[order[i]] = (uint8_t)v;
    }
    Huff lencode, lit, dist;
    if (!build(&lencode, len, 19)) return 0;
    memset(len, 0, sizeof len);
    for (int i = 0; i < nlen + ndist;) {
        int sym = decode(s, &lencode);
        if (sym < 0) return 0;
        if (sym < 16) {
            len[i++] = (uint8_t)sym;
            continue;
        }
        int extra, rep, v = 0;   // take is -1 past the end of the stream: refused, not read as a shorter repeat
        if (sym == 16) {
            if (!i) return 0;
            v = len[i - 1], extra = take(s, 2), rep = extra + 3;
        } else if (sym == 17) {
            extra = take(s, 3), rep = extra + 3;
        } else {
            extra = take(s, 7), rep = extra + 11;
        }
        if (extra < 0 || i + rep > nlen + ndist) return 0;
        while (rep--) len[i++] = (uint8_t)v;
    }
    if (!len[256]) return 0;   // a block without its end
    if (!build(&lit, len, nlen) || !build(&dist, len + nlen, ndist)) return 0;
    return codes(s, &lit, &dist);
}

int zinflate(const uint8_t *src, size_t n, uint8_t *out, size_t cap) {
    if (n < 6 || (src[0] & 0x0f) != 8 || ((src[0] << 8) | src[1]) % 31 || (src[1] & 0x20)) return 0;
    In s = {.src = src, .n = n - 4, .pos = 2, .out = out, .cap = cap};
    for (int last = 0; !last;) {
        last = take(&s, 1);
        int type = take(&s, 2);
        if (last < 0 || type < 0) return 0;
        int ok = type == 0 ? stored(&s) : type == 1 ? fixed(&s) : type == 2 ? dynamic(&s) : 0;
        if (!ok) return 0;
    }
    if (s.len != cap) return 0;
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < cap;) {
        size_t k = cap - i < 5552 ? cap - i : 5552;   // zlib's NMAX: the most bytes before b can overflow 32 bits
        while (k--) a += out[i++], b += a;
        a %= 65521, b %= 65521;
    }
    const uint8_t *t = src + n - 4;
    return (b << 16 | a) == ((uint32_t)t[0] << 24 | (uint32_t)t[1] << 16 | (uint32_t)t[2] << 8 | t[3]);
}

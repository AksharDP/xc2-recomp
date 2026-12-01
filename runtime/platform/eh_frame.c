// The functions an ELF executable's .eh_frame_hdr lists (plat_eh_frame_functions), for platform/linux.c
// plat_exe_functions. Plain reads of mapped memory, no OS call, so it builds and can be tested on every OS. Format: the
// Linux Standard Base Core specification, "Exception Frames" (.eh_frame, .eh_frame_hdr) and the DWARF pointer
// encodings (DW_EH_PE_*); written from the specification.
#include <string.h>

#include "platform.h"

enum { PE_OMIT = 0xff, PE_ABS = 0x00, PE_ULEB = 0x01, PE_U2 = 0x02, PE_U4 = 0x03, PE_U8 = 0x04, PE_SLEB = 0x09,
       PE_S2 = 0x0a, PE_S4 = 0x0b, PE_S8 = 0x0c, PE_PCREL = 0x10, PE_DATAREL = 0x30, PE_INDIRECT = 0x80 };

static uint64_t uleb(const uint8_t **p) {
    uint64_t v = 0;
    for (int s = 0; s < 64; s += 7) {
        uint8_t b = *(*p)++;
        v |= (uint64_t)(b & 0x7f) << s;
        if (!(b & 0x80)) break;
    }
    return v;
}

static int64_t sleb(const uint8_t **p) {
    int64_t v = 0;
    int s = 0;
    uint8_t b;
    do {
        b = *(*p)++;
        v |= (int64_t)(b & 0x7f) << s;
        s += 7;
    } while ((b & 0x80) && s < 64);
    if (s < 64 && (b & 0x40)) v |= -((int64_t)1 << s);
    return v;
}

// One encoded pointer at *p, advanced past it; datarel is the .eh_frame_hdr start. 0 on an encoding not handled here
// (indirect, or an application other than absolute, pc-relative and data-relative).
static int read_enc(const uint8_t **p, uint8_t enc, uintptr_t datarel, uint64_t *out) {
    const uint8_t *at = *p;
    uint64_t v;
    switch (enc & 0x0f) {
    case PE_ABS: case PE_U8: case PE_S8: memcpy(&v, at, 8); *p += 8; break;
    case PE_ULEB: v = uleb(p); break;
    case PE_SLEB: v = (uint64_t)sleb(p); break;
    case PE_U2: { uint16_t x; memcpy(&x, at, 2); v = x; *p += 2; break; }
    case PE_S2: { int16_t x; memcpy(&x, at, 2); v = (uint64_t)(int64_t)x; *p += 2; break; }
    case PE_U4: { uint32_t x; memcpy(&x, at, 4); v = x; *p += 4; break; }
    case PE_S4: { int32_t x; memcpy(&x, at, 4); v = (uint64_t)(int64_t)x; *p += 4; break; }
    default: return 0;
    }
    if (enc & PE_INDIRECT) return 0;
    switch (enc & 0x70) {
    case 0x00: break;
    case PE_PCREL: v += (uintptr_t)at; break;
    case PE_DATAREL: v += datarel; break;
    default: return 0;
    }
    *out = v;
    return 1;
}

// The pointer encoding of the FDEs a CIE introduces (its augmentation's 'R'; absolute without one); 0 on a CIE this
// reader does not follow.
static int cie_enc(const uint8_t *cie, uint8_t *enc) {
    const uint8_t *p = cie;
    uint32_t len32;
    memcpy(&len32, p, 4);
    p += 4;
    if (len32 == 0xffffffffu) p += 8;       // a 64-bit length; in .eh_frame the CIE id stays four bytes
    p += 4;                                 // the CIE id
    uint8_t version = *p++;
    const char *aug = (const char *)p;
    p += strlen(aug) + 1;
    if (strstr(aug, "eh")) p += 8;          // an old GCC's eh_ptr
    if (version >= 4) p += 2;               // address size, segment selector size
    (void)uleb(&p);                         // code alignment
    (void)sleb(&p);                         // data alignment
    if (version == 1) p++;
    else (void)uleb(&p);                    // return address register
    *enc = PE_ABS;
    if (aug[0] != 'z') return aug[0] == 0;
    (void)uleb(&p);                         // augmentation data length
    for (const char *a = aug + 1; *a; a++) {
        if (*a == 'R') *enc = *p++;
        else if (*a == 'L') p++;
        else if (*a == 'P') {
            uint8_t penc = *p++;
            uint64_t ignored;
            if (!read_enc(&p, penc & 0x7f, 0, &ignored)) return 0;   // the personality routine, not needed
        } else if (*a != 'S' && *a != 'B' && *a != 'G')
            return 0;
    }
    return 1;
}

size_t plat_eh_frame_functions(const uint8_t *hdr, uintptr_t base, void (*fn)(void *ctx, uint32_t lo, uint32_t hi),
                               void *ctx) {
    if (!hdr || hdr[0] != 1) return 0;
    uint8_t ptr_enc = hdr[1], count_enc = hdr[2], table_enc = hdr[3];
    if (count_enc == PE_OMIT || table_enc == PE_OMIT) return 0;   // no search table: nothing sorted to walk
    const uint8_t *p = hdr + 4;
    uintptr_t dr = (uintptr_t)hdr;
    uint64_t eh_frame, count;
    if (!read_enc(&p, ptr_enc, dr, &eh_frame) || !read_enc(&p, count_enc, dr, &count)) return 0;
    (void)eh_frame;   // the table names each FDE itself
    const uint8_t *last_cie = NULL;
    uint8_t enc = PE_ABS;
    size_t n = 0;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t loc, fde_at;
        if (!read_enc(&p, table_enc, dr, &loc) || !read_enc(&p, table_enc, dr, &fde_at)) return n;
        const uint8_t *f = (const uint8_t *)(uintptr_t)fde_at, *q = f;
        uint32_t len32;
        memcpy(&len32, q, 4);
        q += 4;
        if (len32 == 0xffffffffu) q += 8;   // a 64-bit length; in .eh_frame the CIE pointer stays four bytes
        const uint8_t *id_at = q;
        uint32_t cie_off;
        memcpy(&cie_off, q, 4);
        q += 4;
        const uint8_t *cie = id_at - cie_off;   // an FDE's CIE pointer counts back from the field itself
        if (cie != last_cie) {
            uint8_t e;   // a CIE that fails leaves the encoding of the one before intact
            if (!cie_enc(cie, &e)) continue;
            enc = e;
            last_cie = cie;
        }
        uint64_t begin, range;
        if (!read_enc(&q, enc, dr, &begin) || !read_enc(&q, enc & 0x0f, dr, &range)) continue;
        if (begin != loc || begin < base || begin + range - base > UINT32_MAX) continue;
        fn(ctx, (uint32_t)(begin - base), (uint32_t)(begin + range - base));
        n++;
    }
    return n;
}

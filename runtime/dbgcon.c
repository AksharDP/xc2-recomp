// The debug console: XC2_DEBUG_CONSOLE=<folder>. At most every 200 ms a present (dbgcon_frame) runs the lines of
// <folder>/cmd.txt, appends what they print to <folder>/out.txt and deletes cmd.txt; tools/debug_console.py writes the
// file and prints the answer. It is for test runs: finding an enemy, walking the party to it, holding buttons. Commands
// (numbers in hex where they are addresses):
//   peek A N            words and floats of N bytes at guest address A
//   pokef A F [F ...]   floats at A, A+4, ...
//   poke64 A V          a 64-bit value at A
//   findf X Z TOL       heap floats with [a] near X and [a+8] near Z (a position by its map coordinates)
//   findq V             8-aligned heap words equal to V
//   findp A BACK        8-aligned heap words in [A-BACK, A] (pointers into an object at or below A)
//   finds TEXT          heap bytes equal to TEXT
//   gcall OFF [A0 [A1]] calls main+OFF on a game thread and prints x0
//   objs                the game's object table: slot, handle, model name, position
//   near [R]            enemies within R (default 300) of the player, nearest first, with name and level
//   tp X Y Z            the player to X Y Z
//   tpto SLOT [D]       the player D (default 8) units beside object SLOT
//   bchars              the battle manager's characters
//   bdat TABLE ID       every field of a row of a loaded data table; bdat TABLE FIELD = VALUE: the rows that match
//   shot                the next present as <folder>/fNNNNN.png at full size
//   hold MS BUTTONS     holds buttons (input_script.h names), LSTICK x y and RSTICK x y for MS milliseconds
// The game-structure commands (objs to bdat) know XC2 3.0.1's main module only; dbgcon_init checks its code first and
// leaves them off for any other. Writes go to guest memory as they are: a bad address or value can crash the game.
#include "dbgcon.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "cpu.h"
#include "fnhook.h"
#include "host.h"
#include "platform/platform.h"

#define MAIN 0x7000000000ull
#define F_HANDLE_LOOKUP (MAIN + 0x5474b8)   // object handle -> table entry; called all the time by every game thread
#define F_LEVEL (MAIN + 0x12904)            // object handle -> its level
#define G_OBJECTS (MAIN + 0xb8b048)         // **: the object table
#define G_BATTLE (MAIN + 0xb83538)          // **: the battle manager
#define CHUNK 0x10000ull

static const char *dir;
static int game_ok;   // main is the 3.0.1 module the structure commands know
static FILE *out;
static PlatMutex hold_lock = PLAT_MUTEX_INIT;
static char hold_buttons[256];
static uint64_t hold_until;

static uint64_t rd64(uint64_t a) { return a >= 0x10000 && plat_mem_readable(a, 8) ? *(uint64_t *)(uintptr_t)a : 0; }

static void heap_range(uint64_t *base, uint64_t *end) {
    if (!mem_info(4, base)) *base = 0;
    *end = *base + mem_heap_committed();
}

// ---- guest calls, run by a game thread: the next entry of the handle lookup (any game thread, many times a frame)
// runs the queued batch with rt_call and puts the thread's registers back, so the lookup then runs as if nothing
// happened. The lookups inside the batch find it busy and pass through.
#define GC_MAX 128
static struct { uint64_t fn; int n; uint64_t a[2], ret; } gc[GC_MAX];
static int gc_n;
static volatile int gc_state;   // 0 idle, 1 queued, 2 running, 3 done

static void gc_observe(Cpu *c) {
    if (__atomic_load_n(&gc_state, __ATOMIC_ACQUIRE) != 1) return;
    int want = 1;
    if (!__atomic_compare_exchange_n(&gc_state, &want, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    static Cpu save;   // one batch at a time (gc_state)
    save = *c;
    for (int i = 0; i < gc_n; i++) {
        gc[i].ret = rt_call(c, gc[i].fn, gc[i].n, gc[i].a[0], gc[i].a[1]);
        *c = save;
    }
    __atomic_store_n(&gc_state, 3, __ATOMIC_RELEASE);
}

// Runs the queued batch on a game thread; 1 when it ran, 0 when no game thread took it within a second.
static int gc_run(void) {
    if (!gc_n) return 1;
    __atomic_store_n(&gc_state, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 1000 && __atomic_load_n(&gc_state, __ATOMIC_ACQUIRE) != 3; i++) plat_sleep_ms(1);
    int want = 1;
    if (__atomic_compare_exchange_n(&gc_state, &want, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    while (__atomic_load_n(&gc_state, __ATOMIC_ACQUIRE) == 2) plat_sleep_ms(1);   // taken late: wait for its end
    __atomic_store_n(&gc_state, 0, __ATOMIC_RELEASE);
    return 1;
}

static void gc_add(uint64_t fn, int n, uint64_t a0, uint64_t a1) {
    if (gc_n < GC_MAX) gc[gc_n].fn = fn, gc[gc_n].n = n, gc[gc_n].a[0] = a0, gc[gc_n].a[1] = a1, gc_n++;
}

void dbgcon_init(void) {
    dir = cfg_get("XC2_DEBUG_CONSOLE");
    if (!dir || !*dir) {
        dir = NULL;
        return;
    }
    plat_file_mkdir_p(dir);
    // The first instructions of the functions the structure commands call (XC2 3.0.1 main)
    static const struct { uint64_t at; uint32_t w[2]; } code[] = {
        {F_HANDLE_LOOKUP, {0xaa1f03e8, 0xb100041f}},
        {F_LEVEL, {0xf81e0ff3, 0xa9017bfd}},
    };
    game_ok = 1;
    for (size_t i = 0; i < sizeof code / sizeof *code; i++) {
        const uint32_t *w = (const uint32_t *)(uintptr_t)code[i].at;
        if (plat_mem_readable(code[i].at, 8) && !memcmp(w, code[i].w, 8)) continue;
        if (plat_mem_readable(code[i].at, 8))
            rt_log("debug console: main+%#llx starts %08x %08x", (unsigned long long)(code[i].at - MAIN), w[0], w[1]);
        game_ok = 0;
    }
    if (game_ok) fnhook_observe(F_HANDLE_LOOKUP, gc_observe);
    rt_log("debug console: %s/cmd.txt%s", dir, game_ok ? "" : " (not XC2 3.0.1: memory commands only)");
}

// ---- the game's data tables (BDAT), loaded and unscrambled in guest memory: "BDAT", u16 name offset +0x06, item
// size +0x08, items +0x0e, row count +0x10, first row id +0x12, members +0x20 (6 bytes each: info offset, -, name
// offset), member count +0x22; a member's info is u8 kind (1 a scalar), u8 type, u16 offset in the item; a string
// value is a u32 offset from the table.
#define BD_MAX 32
static struct { char name[32]; uint64_t at; } bd_cache[BD_MAX];
static int bd_n;

static uint16_t bd16(uint64_t t, uint32_t o) { return *(const uint16_t *)(uintptr_t)(t + o); }

static uint64_t bd_table(const char *name) {
    for (int i = 0; i < bd_n; i++)
        if (!strcmp(bd_cache[i].name, name)) return bd_cache[i].at;
    size_t len = strlen(name);
    uint64_t found = 0, base, end;
    heap_range(&base, &end);
    for (uint64_t ch = base; ch < end && !found; ch += CHUNK) {
        if (!plat_mem_readable(ch, CHUNK)) continue;
        for (uint64_t a = ch; a + 0x40 < ch + CHUNK; a += 4) {
            if (*(const uint32_t *)(uintptr_t)a != 0x54414442u) continue;   // "BDAT"
            uint16_t no = bd16(a, 6);
            if (no < 0x24 || no > 0x200 || !plat_mem_readable(a + no, len + 1)) continue;
            if (!memcmp((const char *)(uintptr_t)(a + no), name, len + 1)) {
                found = a;
                break;
            }
        }
    }
    if (found && bd_n < BD_MAX) snprintf(bd_cache[bd_n].name, 32, "%s", name), bd_cache[bd_n++].at = found;
    return found;
}

// Field `field` of row `id` as an integer (a string: its address); -1 when there is none.
static int64_t bd_get(uint64_t t, uint32_t id, const char *field, int *type) {
    if (!t) return -1;
    uint16_t first = bd16(t, 0x12), count = bd16(t, 0x10);
    if (id < first || id >= (uint32_t)first + count) return -1;
    uint64_t item = t + bd16(t, 0x0e) + (uint64_t)(id - first) * bd16(t, 0x08);
    for (int m = 0; m < bd16(t, 0x22); m++) {
        uint64_t me = t + bd16(t, 0x20) + 6ull * m;
        if (strcmp((const char *)(uintptr_t)(t + bd16(me, 4)), field)) continue;
        uint64_t info = t + bd16(me, 0);
        uint8_t kind = *(const uint8_t *)(uintptr_t)info, ty = *(const uint8_t *)(uintptr_t)(info + 1);
        if (kind != 1) return -1;
        uint64_t v = item + bd16(info, 2);
        if (type) *type = ty;
        switch (ty) {
        case 1: return *(const uint8_t *)(uintptr_t)v;
        case 2: return *(const uint16_t *)(uintptr_t)v;
        case 3: return *(const uint32_t *)(uintptr_t)v;
        case 4: return *(const int8_t *)(uintptr_t)v;
        case 5: return *(const int16_t *)(uintptr_t)v;
        case 6: return *(const int32_t *)(uintptr_t)v;
        case 7: return (int64_t)(t + *(const uint32_t *)(uintptr_t)v);
        default: return -1;
        }
    }
    return -1;
}

static void bd_row(uint64_t t, uint32_t id) {
    uint16_t first = bd16(t, 0x12), count = bd16(t, 0x10);
    if (id < first || id >= (uint32_t)first + count) {
        fprintf(out, "  no row %u (%u..%u)\n", id, first, first + count - 1);
        return;
    }
    for (int m = 0; m < bd16(t, 0x22); m++) {
        const char *mn = (const char *)(uintptr_t)(t + bd16(t + bd16(t, 0x20) + 6ull * m, 4));
        int ty = 0;
        int64_t v = bd_get(t, id, mn, &ty);
        if (ty == 7 && v > 0) fprintf(out, "  %s = \"%s\"\n", mn, (const char *)(uintptr_t)v);
        else fprintf(out, "  %s = %lld\n", mn, (long long)v);
    }
}

// ---- objects. The object table (read by the handle lookup): M = **G_OBJECTS, valid-slot bits at [M+0x420228], 4096
// entries of 0x420 bytes at [M+0x420230]; an entry has its handle at +8 and its model name at +0x404 (en* an enemy).
// Slot 0 is the character the player controls. An entry's physics body is [[[entry+0x18]+0x38]+0x10], its position
// xyz at body+0x40 with a copy at +0x20 (main+0x522104 reads it); writing both moves the object.
typedef struct { uint64_t bits, ents; } Objects;

static int objects(Objects *o) {
    uint64_t m = rd64(rd64(G_OBJECTS));
    o->bits = m ? rd64(m + 0x420228) : 0, o->ents = m ? rd64(m + 0x420230) : 0;
    return o->bits && o->ents;
}

static int obj_valid(const Objects *o, unsigned s) {
    return *(const uint32_t *)(uintptr_t)(o->bits + 4 * (s >> 5)) >> (s & 31) & 1;
}

static uint64_t obj_entry(const Objects *o, unsigned s) { return o->ents + (uint64_t)s * 0x420; }

static uint64_t obj_body(uint64_t e) {
    uint64_t comp = rd64(e + 0x18), c38 = comp ? rd64(comp + 0x38) : 0;
    return c38 ? rd64(c38 + 0x10) : 0;
}

static void obj_name(uint64_t e, char name[13]) {
    memcpy(name, (const char *)(uintptr_t)(e + 0x404), 12);
    name[12] = 0;
    for (int k = 0; k < 12 && name[k]; k++)
        if (name[k] < 0x20 || name[k] > 0x7e) name[k] = '.';
}

static void move_to(uint64_t body, const float v[3]) {
    memcpy((void *)(uintptr_t)(body + 0x20), v, 12);
    memcpy((void *)(uintptr_t)(body + 0x40), v, 12);
}

// The battle manager's record of an object, 0 when it has none: BM = **G_BATTLE, record count [BM+0x643a0], record
// indices (bytes) at BM+0x64340, records of 0x11d0 bytes from BM with the object handle at +0x138 and the enemy's
// CHR_EnArrange row (u16) at +0xd08. The game's own lookup (main+0x7b4b0) searches the sorted indices.
static uint64_t battle_record(uint64_t handle) {
    uint64_t bm = rd64(rd64(G_BATTLE)), n = bm ? rd64(bm + 0x643a0) : 0;
    for (uint64_t k = 0; k < n && k < 128; k++) {
        uint64_t r = bm + 0x11d0ull * *(const uint8_t *)(uintptr_t)(bm + 0x64340 + k);
        if (rd64(r + 0x138) == handle) return r;
    }
    return 0;
}

static void cmd_objs(void) {
    Objects o;
    if (!objects(&o)) return;
    for (unsigned s = 0; s < 4096; s++) {
        uint64_t e = obj_entry(&o, s), body;
        if (!obj_valid(&o, s) || !(body = obj_body(e))) continue;
        const float *p = (const float *)(uintptr_t)(body + 0x40);
        char name[13];
        obj_name(e, name);
        fprintf(out, "  %4u h %llx %-12s pos %.2f %.2f %.2f\n", s, (unsigned long long)rd64(e + 8), name, p[0], p[1], p[2]);
    }
}

static void cmd_near(const char *r) {
    Objects o;
    uint64_t pbody;
    if (!objects(&o) || !(pbody = obj_body(obj_entry(&o, 0)))) return;
    const float *pp = (const float *)(uintptr_t)(pbody + 0x40);
    float rad = 300;
    sscanf(r, "%f", &rad);
    struct { float d; unsigned s; } hit[GC_MAX];   // the nearest GC_MAX, by distance
    int nh = 0;
    for (unsigned s = 1; s < 4096; s++) {
        uint64_t e = obj_entry(&o, s), b;
        if (!obj_valid(&o, s) || memcmp((const char *)(uintptr_t)(e + 0x404), "en", 2) || !(b = obj_body(e))) continue;
        const float *q = (const float *)(uintptr_t)(b + 0x40);
        float dx = q[0] - pp[0], dy = q[1] - pp[1], dz = q[2] - pp[2], d = sqrtf(dx * dx + dy * dy + dz * dz);
        if (d > rad || (nh == GC_MAX && d >= hit[GC_MAX - 1].d)) continue;
        int j = nh < GC_MAX ? nh++ : GC_MAX - 1;
        for (; j > 0 && hit[j - 1].d > d; j--) hit[j] = hit[j - 1];
        hit[j].d = d, hit[j].s = s;
    }
    fprintf(out, "  player %.2f %.2f %.2f\n", pp[0], pp[1], pp[2]);
    gc_n = 0;   // levels: one batch of the game's level getter on a game thread
    for (int i = 0; i < nh; i++) gc_add(F_LEVEL, 1, rd64(obj_entry(&o, hit[i].s) + 8), 0);
    int lv_ok = gc_run();
    uint64_t arrange = bd_table("CHR_EnArrange"), names = bd_table("fld_enemyname");
    for (int i = 0; i < nh; i++) {
        uint64_t e = obj_entry(&o, hit[i].s), rec = battle_record(rd64(e + 8));
        const float *q = (const float *)(uintptr_t)(obj_body(e) + 0x40);
        char model[13];
        obj_name(e, model);
        unsigned id = rec ? *(const uint16_t *)(uintptr_t)(rec + 0xd08) : 0;
        int64_t nid = id ? bd_get(arrange, id, "Name", NULL) : -1;
        int64_t ns = nid > 0 ? bd_get(names, (uint32_t)nid, "name", NULL) : -1;
        fprintf(out, "  slot %4u %-24s Lv %3d  %-12s arrange %4u %7.1f away  pos %.2f %.2f %.2f\n", hit[i].s,
                ns > 0 ? (const char *)(uintptr_t)ns : "?", lv_ok ? (int)gc[i].ret : -1, model, id, hit[i].d, q[0],
                q[1], q[2]);
    }
}

static void cmd_tp(const char *r, int beside) {
    Objects o;
    uint64_t pbody;
    if (!objects(&o) || !(pbody = obj_body(obj_entry(&o, 0)))) return;
    float v[3];
    if (beside) {
        unsigned slot;
        float d = 8;
        if (sscanf(r, "%u %f", &slot, &d) < 1 || slot >= 4096) return;
        uint64_t b = obj_valid(&o, slot) ? obj_body(obj_entry(&o, slot)) : 0;
        if (!b) {
            fprintf(out, "  slot %u has no position\n", slot);
            return;
        }
        const float *q = (const float *)(uintptr_t)(b + 0x40);
        v[0] = q[0] + d, v[1] = q[1] + 2, v[2] = q[2];   // 2 units up: the ground there may be higher
    } else if (sscanf(r, "%f %f %f", &v[0], &v[1], &v[2]) != 3) {
        return;
    }
    move_to(pbody, v);
    fprintf(out, "  to %.2f %.2f %.2f\n", v[0], v[1], v[2]);
}

static void cmd_bchars(void) {
    uint64_t bm = rd64(rd64(G_BATTLE)), n = bm ? rd64(bm + 0x643a0) : 0;
    fprintf(out, "  count %llu\n", (unsigned long long)n);
    for (uint64_t k = 0; k < n && k < 128; k++) {
        unsigned i = *(const uint8_t *)(uintptr_t)(bm + 0x64340 + k);
        uint64_t r = bm + (uint64_t)i * 0x11d0;
        fprintf(out, "  %2llu record %2u at %llx h %llx arrange %u\n", (unsigned long long)k, i, (unsigned long long)r,
                (unsigned long long)rd64(r + 0x138), *(const uint16_t *)(uintptr_t)(r + 0xd08));
    }
}

static void cmd_bdat(const char *r) {
    char tn[64], f[64], v[128];
    unsigned id;
    uint64_t t;
    if (sscanf(r, "%63s %63s = %127[^\r\n]", tn, f, v) == 3) {
        if (!(t = bd_table(tn))) {
            fprintf(out, "  no table %s\n", tn);
            return;
        }
        int hits = 0;
        for (uint32_t i = bd16(t, 0x12); i < (uint32_t)bd16(t, 0x12) + bd16(t, 0x10) && hits < 50; i++) {
            int ty = 0;
            int64_t x = bd_get(t, i, f, &ty);
            if (ty == 7 ? x > 0 && !strcmp((const char *)(uintptr_t)x, v) : x == strtoll(v, NULL, 0))
                fprintf(out, "  row %u\n", i), hits++;
        }
    } else if (sscanf(r, "%63s %u", tn, &id) == 2) {
        if (!(t = bd_table(tn))) {
            fprintf(out, "  no table %s\n", tn);
            return;
        }
        bd_row(t, id);
    }
}

// ---- memory
static void peek(uint64_t a, uint64_t n) {
    for (uint64_t o = 0; o < n; o += 16) {
        if (!plat_mem_readable(a + o, 16)) {
            fprintf(out, "  %llx: unreadable\n", (unsigned long long)(a + o));
            break;
        }
        uint32_t w[4];
        float f[4];
        memcpy(w, (const void *)(uintptr_t)(a + o), 16);
        memcpy(f, w, 16);
        fprintf(out, "  %llx: %08x %08x %08x %08x | %12.4g %12.4g %12.4g %12.4g\n", (unsigned long long)(a + o), w[0],
                w[1], w[2], w[3], f[0], f[1], f[2], f[3]);
    }
}

// Calls m at every step-th heap address whose `width` bytes lie in one readable chunk; prints up to 300 hits.
typedef int (*Match)(uint64_t a, const void *arg);
static void scan(uint64_t step, uint64_t width, Match m, const void *arg) {
    int hits = 0;
    uint64_t base, end;
    heap_range(&base, &end);
    for (uint64_t ch = base; ch < end && hits < 300; ch += CHUNK) {
        if (!plat_mem_readable(ch, CHUNK)) continue;
        for (uint64_t a = ch; a + width <= ch + CHUNK && hits < 300; a += step)
            if (m(a, arg)) {
                const float *v = (const float *)(uintptr_t)a;
                fprintf(out, "  %llx  %.2f %.2f %.2f\n", (unsigned long long)a, v[0], v[1], v[2]);
                hits++;
            }
    }
    fprintf(out, "  %d hits\n", hits);
}

static int m_f(uint64_t a, const void *arg) {
    const float *p = arg, *v = (const float *)(uintptr_t)a;
    return fabsf(v[0] - p[0]) < p[2] && fabsf(v[2] - p[1]) < p[2];
}
static int m_q(uint64_t a, const void *arg) { return *(const uint64_t *)(uintptr_t)a == *(const uint64_t *)arg; }
static int m_p(uint64_t a, const void *arg) {
    const uint64_t *p = arg, v = *(const uint64_t *)(uintptr_t)a;
    return v <= p[0] && v >= p[0] - p[1];
}
static int m_s(uint64_t a, const void *arg) {
    const char *s = arg;
    return *(const char *)(uintptr_t)a == s[0] && !memcmp((const void *)(uintptr_t)a, s, strlen(s));
}

static void run(char *line, uint64_t n, char *shot, size_t len, int *want_shot) {
    char cmd[32];
    int k = 0;
    if (sscanf(line, "%31s%n", cmd, &k) != 1) return;
    char *r = line + k;
    line[strcspn(line, "\r\n")] = 0;
    fprintf(out, "> %s\n", line);
    static const char *const game_cmds[] = {"objs", "near", "tp", "tpto", "bchars", "bdat", "gcall"};
    for (size_t i = 0; i < sizeof game_cmds / sizeof *game_cmds; i++)
        if (!game_ok && !strcmp(cmd, game_cmds[i])) {
            fprintf(out, "  needs XC2 3.0.1\n");
            return;
        }
    unsigned long long a, v, p[2];
    float f[3];
    int m;
    if (!strcmp(cmd, "peek")) {
        if (sscanf(r, "%llx %llx", &a, &v) == 2) peek(a, v > 0x4000 ? 0x4000 : v);
    } else if (!strcmp(cmd, "pokef")) {
        if (sscanf(r, "%llx%n", &a, &m) != 1) return;
        for (r += m; sscanf(r, "%f%n", &f[0], &m) == 1; a += 4, r += m)
            if (plat_mem_readable(a, 4)) memcpy((void *)(uintptr_t)a, &f[0], 4);
    } else if (!strcmp(cmd, "poke64")) {
        if (sscanf(r, "%llx %llx", &a, &v) == 2 && plat_mem_readable(a, 8)) memcpy((void *)(uintptr_t)a, &v, 8);
    } else if (!strcmp(cmd, "findf")) {
        if (sscanf(r, "%f %f %f", &f[0], &f[1], &f[2]) == 3) scan(4, 12, m_f, f);
    } else if (!strcmp(cmd, "findq")) {
        if (sscanf(r, "%llx", &v) == 1) scan(8, 12, m_q, &v);
    } else if (!strcmp(cmd, "findp")) {
        if (sscanf(r, "%llx %llx", &p[0], &p[1]) == 2) scan(8, 12, m_p, p);
    } else if (!strcmp(cmd, "finds")) {
        char s[128];
        if (sscanf(r, " %127[^\r\n]", s) == 1) scan(1, strlen(s) > 12 ? strlen(s) : 12, m_s, s);
    } else if (!strcmp(cmd, "gcall")) {
        unsigned long long a0 = 0, a1 = 0;
        int na = sscanf(r, "%llx %llx %llx", &a, &a0, &a1);
        if (na < 1) return;
        gc_n = 0;
        gc_add(MAIN + a, na - 1, a0, a1);
        if (gc_run()) fprintf(out, "  = %llx\n", (unsigned long long)gc[0].ret);
        else fprintf(out, "  no game thread took the call\n");
    } else if (!strcmp(cmd, "objs")) {
        cmd_objs();
    } else if (!strcmp(cmd, "near")) {
        cmd_near(r);
    } else if (!strcmp(cmd, "tp") || !strcmp(cmd, "tpto")) {
        cmd_tp(r, cmd[2] == 't');
    } else if (!strcmp(cmd, "bchars")) {
        cmd_bchars();
    } else if (!strcmp(cmd, "bdat")) {
        cmd_bdat(r);
    } else if (!strcmp(cmd, "shot")) {
        snprintf(shot, len, "%s/f%05llu.png", dir, (unsigned long long)n);
        *want_shot = 1;
        fprintf(out, "  %s\n", shot);
    } else if (!strcmp(cmd, "hold")) {
        unsigned ms;
        if (sscanf(r, "%u%n", &ms, &m) != 1) return;
        plat_mutex_lock(&hold_lock);
        snprintf(hold_buttons, sizeof hold_buttons, "%s", r + m);
        hold_until = plat_now_ms() + ms;
        plat_mutex_unlock(&hold_lock);
    } else {
        fprintf(out, "  unknown command\n");
    }
}

int dbgcon_frame(uint64_t n, char *shot, size_t len) {
    static uint64_t last;
    if (!dir) return 0;
    uint64_t now = plat_now_ms();
    if (now - last < 200) return 0;
    last = now;
    char path[PLAT_PATH_MAX];
    snprintf(path, sizeof path, "%s/cmd.txt", dir);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int want_shot = 0;
    char outp[PLAT_PATH_MAX];
    snprintf(outp, sizeof outp, "%s/out.txt", dir);
    if ((out = fopen(outp, "a"))) {
        char line[512];
        while (fgets(line, sizeof line, f)) run(line, n, shot, len, &want_shot);
        fprintf(out, "= done\n");
        fclose(out);
    }
    fclose(f);
    plat_file_delete(path);
    return want_shot;
}

int dbgcon_hold(char *buttons, size_t len) {
    if (!dir) return 0;
    plat_mutex_lock(&hold_lock);
    int on = hold_until && plat_now_ms() < hold_until;
    if (on) snprintf(buttons, len, "%s", hold_buttons);
    plat_mutex_unlock(&hold_lock);
    return on;
}

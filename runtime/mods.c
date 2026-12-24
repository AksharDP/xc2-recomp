// Adapted from totk-pc-recomp runtime/mods.c @ ab1dee5b, the data writes @ fa94e36 (MIT, Copyright (c) 2026 Valiantsin Dzerakh).
// Player mods: the scan of the mods folder, its order and switches (mods.h).
//
// One subfolder per mod, as emulators take them. The base RomFS root is the first of <mod>/romfs,
// <mod>/atmosphere/contents/<title>/romfs, <mod>/contents/<title>/romfs and <mod>/<title>/romfs that exists; the ExeFS
// and cheats folders likewise. An add-on content RomFS root is <title>/romfs for an add-on content title in any of
// those three places (atmosphere/contents, contents, the mod folder itself), or the mod folder's own romfs when the
// folder is named after an add-on content title (<title>/romfs moved into mods/ alone). A mod is listed whatever it
// holds; what the port cannot use is its problem, shown in the menu and logged, and never stops the start. romfs.c
// serves the base RomFS files of the enabled mods and fs_host.c their add-on content files (mods_top_file), the top mod
// winning a path whichever pack each mod put it under (aoc_conflicts counts what the lower ones lose). The order also
// decides a code site two mods' ExeFS patches change: each mod's sets are ranked by its place (set_on, which calls
// runtime/patches.c rt_patch_rank), and runtime/patches.c rt_patch_picks runs the highest one's code there
// (code_conflicts logs and counts the others).
//
// Why add-on content: XC2 keeps its data in bf2.arh / bf2.ard and reads a file of that archive straight from bf2.ard,
// without looking for a loose file in the RomFS. Before it does, it looks the file up in each add-on content pack
// (aoc1:/bdat/common.bdat, ...). XC2 mods use that: X2plus, for one, ships bdat/ for 0100E95004039001 (pack 1). A
// loose base RomFS file serves the paths the game opens as loose files (stream/, a few probed paths) and bf2.arh /
// bf2.ard themselves; the add-on content table lists it too (index MODS_BASE_ROMFS), as fs_host.c mod_aoc_path also
// answers the packs with it, for mods made to go under any pack's title that ship a bare romfs folder.
//
// The order and the switches are xc2.ini keys (cfg.c): XC2_MODS_ORDER lists names top first, separated by '|' (a
// Windows file name cannot hold '|'; a folder whose name does on Linux is listed as unusable); a folder it does not name
// goes below the named ones, by name. XC2_MODS_DISABLED lists the switched-off names. The menu changes the list in
// place and writes both keys; the scan's state is kept to tell the menu a restart is due.
//
// ExeFS patch files: an .ips or .pchtxt file in the exefs folder or in atmosphere/exefs_patches/<name>/ is for the game
// when its build id is main's (an IPS file's name, a pchtxt file's @nsobid line); others are another version's and
// counted. tools/mod_code.py makes every mod's files into patch sets (modcode.c) and writes build-cache/exefs.status next
// to xc2.exe (tools/exefs_patches.py has the format): a file whose line is missing or has another content hash could not
// be built, and its mod stays off until it is. A file's writes into main's data (.rodata, .data, .bss) are lines of
// build-cache/exefs.data, stored into the loaded main before the game runs (mods_exefs_data), as emulators apply a patch
// file to the module before its dynamic linker runs.
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cfg.h"
#include "fs.h"
#include "host.h"
#include "modcode.h"
#include "mods.h"
#include "platform/platform.h"
#include "prompts.h"

// The title id folders are the release's (rt_title_id, host.h): 0100E95004038000 and its add-on content
// 0100E95004039NNN in the Americas and Europe, 0100F3400332C000 and 0100F3400332DNNN in Japan.
#define MAX_MODS 512

static ModInfo *mods;
static int nmods;
static char dir[2048];
static char start_order[MAX_MODS][256];   // names in the scan's order and their switches, for mods_changed
static int start_enabled[MAX_MODS];

static void aoc_build(void);
static void aoc_free(void);

// 1 when a file lies anywhere under path.
static int has_file_cb(const char *name, int kind, uint64_t size, void *ctx);
static int has_file(const char *path) {
    struct { const char *path; int found; } c = {path, 0};
    plat_fs_list(path, has_file_cb, &c);
    return c.found;
}
static int has_file_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    struct { const char *path; int found; } *c = ctx;
    if (kind == PLAT_FS_FILE) {
        c->found = 1;
    } else if (kind == PLAT_FS_DIR) {
        char sub[2100];
        if (snprintf(sub, sizeof sub, "%s/%s", c->path, name) < (int)sizeof sub) c->found = has_file(sub);
    }
    return !c->found;
}

// The first of the emulator and Atmosphere places of <mod>/<part> that is a folder, into out ("" none).
static void find_root(const char *mod, const char *part, char *out, size_t cap) {
    static const char *const forms[] = {"%s/%s%s", "%s/atmosphere/contents/%s/%s", "%s/contents/%s/%s", "%s/%s/%s"};
    char title[17];
    snprintf(title, sizeof title, "%016llX", (unsigned long long)rt_title_id);
    for (size_t i = 0; i < sizeof forms / sizeof *forms; i++) {
        if (snprintf(out, cap, forms[i], mod, i ? title : "", part) < (int)cap && plat_dir_exists(out)) return;
    }
    out[0] = 0;
}

// The add-on content index of a title id folder name, or 0 when it is none of this release's (the release's id +
// 0x1000 + the index, whose first 13 hex digits are the same for every index below 0x1000).
static int aoc_index(const char *name) {
    char aoc[17];
    snprintf(aoc, sizeof aoc, "%016llX", (unsigned long long)(rt_title_id + 0x1000));
    if (strlen(name) != 16 || strncasecmp(name, aoc, 13)) return 0;
    int v = 0;
    for (int i = 13; i < 16; i++) {
        char c = (char)tolower((unsigned char)name[i]);
        if (!isxdigit((unsigned char)c)) return 0;
        v = v * 16 + (c <= '9' ? c - '0' : c - 'a' + 10);
    }
    return v;
}

// The subfolder of title that holds a romfs folder and sorts first by name (listings come in no fixed order), as
// <sub>/romfs into out; 0 none. yuzu's and Ryujinx's own layout: load/<title id>/<mod name>/romfs, which mod archives
// copy for the emulators. One mod folder is one mod: the others such a title folder holds (a whole emulator load
// folder) are logged as left out.
typedef struct { const char *mod, *title; char *out; size_t cap; char best[256]; int logging; } SubRoot;
static int sub_root_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    SubRoot *s = ctx;
    char p[2300];
    if (kind != PLAT_FS_DIR || strlen(name) >= sizeof s->best ||
        snprintf(p, sizeof p, "%s/%s/romfs", s->title, name) >= (int)sizeof p || !plat_dir_exists(p))
        return 1;
    if (s->logging) {
        if (strcmp(name, s->best)) rt_log("mods: %s: left out %s; put each mod folder into mods on its own", s->mod, p);
    } else if (!s->best[0] || strcmp(name, s->best) < 0) {
        snprintf(s->best, sizeof s->best, "%s", name);
    }
    return 1;
}
static int sub_root(const char *mod, const char *title, char *out, size_t cap) {
    SubRoot s = {mod, title, out, cap, "", 0};
    plat_fs_list(title, sub_root_cb, &s);
    if (!s.best[0]) return 0;
    s.logging = 1;
    plat_fs_list(title, sub_root_cb, &s);
    return snprintf(out, cap, "%s/%s/romfs", title, s.best) < (int)cap;
}

// The <title>/romfs folders of add-on content titles under folder (a place of mod m), added to m->aoc; for a title
// folder without romfs, the emulators' <title>/<mod name>/romfs (sub_root).
typedef struct { ModInfo *m; const char *folder; } AocWalk;
static int aoc_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    AocWalk *w = ctx;
    ModInfo *m = w->m;
    int index = aoc_index(name);
    if (kind != PLAT_FS_DIR || !index) return 1;
    for (int k = 0; k < m->naoc; k++)
        if (m->aoc[k].index == index) return 1;   // an earlier place has this pack
    if (m->naoc == MOD_AOC_MAX) return 0;
    char root[2048], title[2048];
    if (snprintf(title, sizeof title, "%s/%s", w->folder, name) >= (int)sizeof title ||
        snprintf(root, sizeof root, "%s/romfs", title) >= (int)sizeof root)
        return 1;
    if (!plat_dir_exists(root) && !sub_root(m->name, title, root, sizeof root)) return 1;
    m->aoc[m->naoc].index = index;
    snprintf(m->aoc[m->naoc].root, sizeof m->aoc[m->naoc].root, "%s", root);
    m->naoc++;
    if (has_file(root)) m->kind |= MOD_AOC;
    return 1;
}
static void find_aoc(ModInfo *m, const char *mod) {
    static const char *const places[] = {"%s/atmosphere/contents", "%s/contents", "%s"};
    for (size_t i = 0; i < sizeof places / sizeof *places; i++) {
        char folder[2100];
        if (snprintf(folder, sizeof folder, places[i], mod) >= (int)sizeof folder || !plat_dir_exists(folder)) continue;
        AocWalk w = {m, folder};
        plat_fs_list(folder, aoc_cb, &w);
    }
}

static int ends_with_ci(const char *s, const char *tail) {
    size_t n = strlen(s), t = strlen(tail);
    return n >= t && !strcasecmp(s + n - t, tail);
}

// What the ExeFS folder holds: MOD_EXEFS for patches (.ips, .pchtxt), MOD_SUBSDK for code modules (subsdk* plugins, a
// replaced main). main.npdm alone is the process's metadata, not code: it counts as neither.
static int exefs_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    int *k = ctx;
    if (kind != PLAT_FS_FILE) return 1;
    if (ends_with_ci(name, ".ips") || ends_with_ci(name, ".pchtxt")) *k |= MOD_EXEFS;
    else if (!strncasecmp(name, "subsdk", 6) || !strcasecmp(name, "main")) *k |= MOD_SUBSDK;
    return 1;
}

// MOD_CHEATS when the cheats folder holds an Atmosphere cheat file (<build id>.txt).
static int cheats_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    if (kind == PLAT_FS_FILE && ends_with_ci(name, ".txt")) *(int *)ctx |= MOD_CHEATS;
    return 1;
}

// 1 when name is one of the '|'-separated names of list.
static int listed(const char *list, const char *name) {
    size_t n = strlen(name);
    for (const char *p = list; p && *p;) {
        const char *bar = strchr(p, '|');
        size_t len = bar ? (size_t)(bar - p) : strlen(p);
        if (len == n && !memcmp(p, name, n)) return 1;
        p = bar ? bar + 1 : NULL;
    }
    return 0;
}

// The position of name in the '|'-separated list, or -1.
static int list_pos(const char *list, const char *name) {
    size_t n = strlen(name);
    int k = 0;
    for (const char *p = list; p && *p; k++) {
        const char *bar = strchr(p, '|');
        size_t len = bar ? (size_t)(bar - p) : strlen(p);
        if (len == n && !memcmp(p, name, n)) return k;
        p = bar ? bar + 1 : NULL;
    }
    return -1;
}

static const char *order_list;   // XC2_MODS_ORDER while sorting
static int by_order(const void *a, const void *b) {
    const ModInfo *x = a, *y = b;
    int px = list_pos(order_list, x->name), py = list_pos(order_list, y->name);
    if (px >= 0 && py >= 0) return px - py;
    if (px >= 0 || py >= 0) return px >= 0 ? -1 : 1;
    return strcmp(x->name, y->name);
}

static const char *problem_name(ModProblem p) {
    switch (p) {
    case MOD_EMPTY: return "empty";
    case MOD_PLUGIN: return "has a code module (subsdk or main), not supported; the whole mod stays off";
    case MOD_EXEFS_LATER: return "ExeFS patches could not be built; the whole mod stays off";
    case MOD_EXEFS_UNSUPPORTED: return "an ExeFS patch file cannot be applied; the whole mod stays off";
    case MOD_EXEFS_OTHER: return "its ExeFS patches are for another game version";
    case MOD_BAD_NAME: return "its folder name holds '|', which the order list uses; rename the folder";
    default: return "ok";
    }
}

// ---- ExeFS patch files

static uint32_t fnv(const void *p, size_t n) {
    uint32_t h = 0x811C9DC5u;
    for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)p)[i]) * 0x01000193u;
    return h;
}

const char *mods_main_build_id(void) {
    static char bid[65];
    static int read;
    if (read) return bid;
    read = 1;
    char path[2100];
    snprintf(path, sizeof path, "%s/main", rt_config()->exefs);
    PlatFile *f = plat_file_open(path);
    uint8_t head[0x60];
    int ok = f && plat_file_pread(f, head, sizeof head, 0) == sizeof head && !memcmp(head, "NSO0", 4);
    if (f) plat_file_close(f);
    for (int i = 0; ok && i < 32; i++) snprintf(bid + 2 * i, 3, "%02x", head[0x40 + i]);
    return bid;
}

// 1 when hex (any case; trailing zeros left out or not) names main's build id; also when main's is unknown.
static int same_build(const char *hex, size_t n) {
    const char *bid = mods_main_build_id();
    if (!*bid) return 1;
    if (!n || n > 64) return 0;
    for (size_t i = 0; i < 64; i++) {
        char c = i < n ? hex[i] : '0';
        if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
        if (c != bid[i]) return 0;
    }
    return 1;
}

// build-cache/<name> next to xc2.exe, read once into *text; "" when there is none (mods_probe_cache sets the text).
static char *status_text, *data_text;
static int probe_text;   // they are a probe's (mods_probe_cache)
static const char *build_cache(const char *name, char **text) {
    if (*text) return *text;
    char path[2100];
    uint64_t n = 0;
    if (plat_exe_path(path, sizeof path)) {
        char *cut = plat_last_sep(path);
        if (cut && snprintf(cut + 1, sizeof path - (size_t)(cut + 1 - path), "build-cache/%s", name) <
                       (int)(sizeof path - (size_t)(cut + 1 - path)))
            *text = (char *)plat_file_read(path, &n);
    }
    if (!*text) *text = calloc(1, 1);
    return *text;
}

static const char *exefs_status(void) { return build_cache("exefs.status", &status_text); }
static const char *exefs_data(void) { return build_cache("exefs.data", &data_text); }

// 1 when a patch file the build has replaces the port's set name (the status file's fourth column), whether or not
// its mod is on: memory.c sizes the application pool before the mods are scanned (resolution.c res_heap_extra_bytes).
int mods_status_replaces(const char *name) {
    size_t want = strlen(name);
    for (const char *line = exefs_status(); *line;) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        const char *col = line;
        for (int tab = 0; tab < 3 && col; tab++) {
            col = memchr(col, '\t', (size_t)(line + len - col));
            if (col) col++;
        }
        const char *stop = col ? memchr(col, '\t', (size_t)(line + len - col)) : NULL;
        for (const char *s = col; s && stop && s < stop;) {
            const char *comma = memchr(s, ',', (size_t)(stop - s));
            const char *e = comma ? comma : stop;
            if ((size_t)(e - s) == want && !memcmp(s, name, want)) return 1;
            s = comma ? comma + 1 : stop;
        }
        line = end ? end + 1 : line + len;
    }
    return 0;
}

// The status line of key: its kind, built-in sets and note, NUL-terminated copies; 0 when none.
static int status_line(const char *key, const char *content, char *kind, char *over, char *note) {
    char want[20];
    snprintf(want, sizeof want, "%s\t%s\t", key, content);
    for (const char *line = exefs_status(); *line;) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        if (len > 18 && !memcmp(line, want, 18)) {
            char copy[600];   // the line after the two hashes, without the next line
            size_t rest = len - 18;
            snprintf(copy, sizeof copy, "%.*s", (int)(rest < sizeof copy ? rest : sizeof copy - 1), line + 18);
            char *t1 = strchr(copy, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
            if (!t1 || !t2) return 0;
            *t1 = *t2 = 0;
            char *r = strchr(t2 + 1, '\r');
            if (r) *r = 0;
            snprintf(kind, 16, "%s", copy);
            snprintf(over, 256, "%s", strcmp(t1 + 1, "-") ? t1 + 1 : "");
            snprintf(note, 256, "%s", t2 + 1);
            return 1;
        }
        line = end ? end + 1 : line + len;
    }
    return 0;
}

typedef struct {
    ModInfo *m;
    const char *folder, *rel;   // the folder listed and its path in the mod
    int unsupported;
} ExefsWalk;

// Keep ownership for every file counted in data_bytes. Grow in blocks so
// large mods do not need a separate allocation per patch.
static void add_patch_key(uint32_t **keys, int *n, const char *key) {
    if (*n == INT_MAX) rt_fatal("mods: too many patches");
    if (*n % 16 == 0) {
        uint32_t *p = realloc(*keys, ((size_t)*n + 16) * sizeof *p);
        if (!p) rt_fatal("mods: out of memory");
        *keys = p;
    }
    (*keys)[(*n)++] = (uint32_t)strtoul(key, NULL, 16);
}

// One file of an exefs folder: its build, then its status line.
static int exefs_file_cb(const char *leaf, int kind, uint64_t size, void *ctx) {
    (void)size;
    ExefsWalk *w = ctx;
    ModInfo *m = w->m;
    int ips = ends_with_ci(leaf, ".ips");
    if (kind != PLAT_FS_FILE || (!ips && !ends_with_ci(leaf, ".pchtxt"))) return 1;
    m->kind |= MOD_EXEFS;
    char path[4300], rel[600];
    snprintf(path, sizeof path, "%s/%s", w->folder, leaf);
    snprintf(rel, sizeof rel, "%s/%s/%s", m->name, w->rel, leaf);
    uint64_t n = 0;
    char *data = (char *)plat_file_read(path, &n);
    if (!data) {
        rt_log("mods: %s: cannot read %s", m->name, path);
        return 1;
    }
    int for_main;
    if (ips) {
        for_main = same_build(leaf, strlen(leaf) - 4);
    } else {
        char *id = NULL;   // after "@nsobid-" at the start of a line
        for (char *p = data; !id && p && data + n - p > 8;) {
            if (!memcmp(p, "@nsobid-", 8)) id = p + 8;
            p = memchr(p, '\n', (size_t)(data + n - p));
            if (p) p++;
        }
        size_t len = 0;
        while (id && id + len < data + n && isxdigit((unsigned char)id[len])) len++;
        for_main = id && same_build(id, len);
    }
    char key[9], content[9], kind_s[16], over[256], note[256];
    snprintf(key, sizeof key, "%08X", fnv(rel, strlen(rel)));
    snprintf(content, sizeof content, "%08X", fnv(data, (size_t)n));
    free(data);
    if (!for_main) {
        m->other_version++;
        return 1;
    }
    // a code file's set is in the mods' library, and a data file's writes were checked against the bytes the build's
    // code took as constants: what was made for another build does not count
    if (!status_line(key, content, kind_s, over, note) ||
        ((!strcmp(kind_s, "code") || !strcmp(kind_s, "data")) && !probe_text && !modcode_current())) {
        m->pending++;
        return 1;
    }
    if (!strcmp(kind_s, "unsupported")) {
        if (!w->unsupported) snprintf(m->note, sizeof m->note, "%s: %s", leaf, note);
        w->unsupported = 1;
    } else if (!strcmp(kind_s, "code")) {
        add_patch_key(&m->sets, &m->nsets, key);
        size_t k = strlen(m->overrides);
        if (*over) snprintf(m->overrides + k, sizeof m->overrides - k, "%s%s", k ? "," : "", over);
    } else if (!strcmp(kind_s, "data")) {
        add_patch_key(&m->data, &m->ndata, key);
    } else if (!strcmp(kind_s, "other")) {
        m->other_version++;
    }
    unsigned long bytes;   // a code or data file's data writes: exefs.data must hold them all (mods_exefs_data)
    if ((!strcmp(kind_s, "code") || !strcmp(kind_s, "data")) && sscanf(note, "data %lu", &bytes) == 1)
        m->data_bytes += (uint32_t)bytes;
    return 1;
}

// atmosphere/exefs_patches/<name>/ of a mod: each <name> folder's files.
static int exefs_patches_cb(const char *leaf, int kind, uint64_t size, void *ctx) {
    (void)size;
    ExefsWalk *w = ctx;
    if (kind != PLAT_FS_DIR) return 1;
    char folder[4300], rel[600];
    snprintf(folder, sizeof folder, "%s/%s", w->folder, leaf);
    snprintf(rel, sizeof rel, "atmosphere/exefs_patches/%s", leaf);
    ExefsWalk sub = {w->m, folder, rel, 0};
    plat_fs_list(folder, exefs_file_cb, &sub);
    w->unsupported |= sub.unsupported;
    return 1;
}

// The ExeFS patch files of mod m (folder path): 1 when one cannot be applied.
static int exefs_check(ModInfo *m, const char *path) {
    ExefsWalk w = {m, m->exefs, m->exefs + strlen(path) + 1, 0};
    if (m->exefs[0]) plat_fs_list(m->exefs, exefs_file_cb, &w);
    char patches[2200];
    snprintf(patches, sizeof patches, "%s/atmosphere/exefs_patches", path);
    ExefsWalk at = {m, patches, "", 0};
    if (plat_dir_exists(patches)) plat_fs_list(patches, exefs_patches_cb, &at);
    return w.unsupported || at.unsupported;
}

// One mod folder of the scan.
static int scan_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    const char *disabled = ctx;
    if (kind != PLAT_FS_DIR) return 1;
    if (nmods == MAX_MODS) {
        rt_log("mods: more than %d folders in %s; the rest are left out", MAX_MODS, dir);
        return 0;
    }
    ModInfo *m = &mods[nmods];
    memset(m, 0, sizeof *m);
    char path[2100];
    if (snprintf(m->name, sizeof m->name, "%s", name) >= (int)sizeof m->name ||
        snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path) {
        rt_log("mods: %s: name too long, left out", name);
        return 1;
    }
    find_root(path, "romfs", m->romfs, sizeof m->romfs);
    find_root(path, "exefs", m->exefs, sizeof m->exefs);
    find_root(path, "cheats", m->cheats, sizeof m->cheats);
    find_aoc(m, path);
    // A mod folder named after an add-on content title: an SD card or emulator mod's <title id> folder put into mods/
    // on its own, as players do when the archive wraps it in a folder named after the mod (issue 97, a PT-BR
    // translation shipped as <name>/0100e95004039002/romfs/bdat/gb). Its romfs is that pack's, not the base game's:
    // the game reads archived files from the packs only, so as base RomFS files they would never be read.
    if (aoc_index(name)) {
        AocWalk w = {m, dir};
        aoc_cb(name, PLAT_FS_DIR, 0, &w);
        char own[2200];
        snprintf(own, sizeof own, "%s/romfs", path);
        if (!strcmp(m->romfs, own)) m->romfs[0] = 0;
    }
    if (m->romfs[0] && has_file(m->romfs)) m->kind |= MOD_ROMFS;
    if (m->exefs[0]) plat_fs_list(m->exefs, exefs_cb, &m->kind);
    if (m->cheats[0]) plat_fs_list(m->cheats, cheats_cb, &m->kind);
    int unsupported = exefs_check(m, path);
    // a mod whose code part the port cannot use is off as a whole: its RomFS files may expect that code
    m->problem = strchr(m->name, '|')                                       ? MOD_BAD_NAME
               : m->kind & MOD_SUBSDK                                       ? MOD_PLUGIN
               : unsupported                                                ? MOD_EXEFS_UNSUPPORTED
               : m->pending                                                 ? MOD_EXEFS_LATER
               : m->nsets || m->ndata || m->kind & (MOD_ROMFS | MOD_AOC | MOD_CHEATS) ? MOD_OK
               : m->kind & MOD_EXEFS                                        ? MOD_EXEFS_OTHER
                                                                            : MOD_EMPTY;
    m->enabled = !listed(disabled, m->name);
    nmods++;
    return 1;
}

static int scanned;

void mods_scan(void) {
    if (scanned) return;
    scanned = 1;
    const char *d = cfg_get("XC2_MODS_DIR");
    if (d && *d) {
        snprintf(dir, sizeof dir, "%s", d);
    } else {
        char exe[2048];
        if (!plat_exe_path(exe, sizeof exe)) return;
        char *cut = plat_last_sep(exe);
        if (!cut) return;
        *cut = 0;
        snprintf(dir, sizeof dir, "%s/mods", exe);
    }
    if (!plat_dir_exists(dir)) {
        rt_log("mods: no folder %s", dir);
        return;
    }
    mods = calloc(MAX_MODS, sizeof *mods);
    if (!mods) return;
    plat_fs_list(dir, scan_cb, (void *)cfg_get("XC2_MODS_DISABLED"));
    order_list = cfg_get("XC2_MODS_ORDER");
    qsort(mods, nmods, sizeof *mods, by_order);
    order_list = NULL;
    for (int i = 0; i < nmods; i++) {
        snprintf(start_order[i], sizeof start_order[i], "%s", mods[i].name);
        start_enabled[i] = mods[i].enabled;
        const ModInfo *m = &mods[i];
        char packs[64] = "";
        for (int k = 0, n = 0; k < m->naoc; k++)
            n += snprintf(packs + n, sizeof packs - (size_t)n, "%s%d", k ? "," : " aoc ", m->aoc[k].index);
        // a usable mod's patch files for another build are left out, as the Mods tab says (menu.cpp); its other files
        // may rely on them (a translation that redirects its text through a patch for another executable)
        char other[96] = "";
        if (m->other_version && m->problem == MOD_OK)
            snprintf(other, sizeof other, "; %u ExeFS patch files for another game version left out", m->other_version);
        rt_log("mods: %s: %s,%s%s%s%s%s%s, %s%s%s%s", m->name, m->enabled ? "on" : "off",
               m->kind & MOD_ROMFS ? " romfs" : "", m->kind & MOD_AOC ? packs : "", m->kind & MOD_EXEFS ? " exefs" : "",
               m->kind & MOD_SUBSDK ? " subsdk" : "", m->kind & MOD_CHEATS ? " cheats" : "", m->kind ? "" : " no files",
               problem_name(m->problem), m->note[0] ? ": " : "", m->note, other);
    }
    rt_log("mods: %d folders in %s", nmods, dir);
    aoc_build();
}

// ---- ExeFS data writes (build-cache/exefs.data; tools/exefs_patches.py data_line has the format)

// 1 when key names one of m's usable ExeFS patch files: one with a patch set, or one with data writes only.
static int owns(const ModInfo *m, uint32_t key) {
    for (int k = 0; k < m->nsets; k++)
        if (m->sets[k] == key) return 1;
    for (int k = 0; k < m->ndata; k++)
        if (m->data[k] == key) return 1;
    return 0;
}

static int hex_digit(char c) {
    return c >= '0' && c <= '9'   ? c - '0'
         : c >= 'a' && c <= 'f'   ? c - 'a' + 10
         : c >= 'A' && c <= 'F'   ? c - 'A' + 10
                                  : -1;
}

// One line: "<file hash>\t<content hash>\t<offset in main>\t<bytes>[\tbase]", all hex. 0 when malformed.
typedef struct { char key[9], content[9]; uint64_t off; uint8_t bytes[256]; int n, base; } DataRun;
static int parse_run(const char *line, size_t len, DataRun *r) {
    char copy[1100], *f[6];
    if (len >= sizeof copy) return 0;
    memcpy(copy, line, len);
    copy[len] = 0;
    int nf = 0;
    for (char *p = copy; p && nf < 6; nf++) {
        f[nf] = p;
        p = strchr(p, '\t');
        if (p) *p++ = 0;
    }
    if (nf < 4 || nf > 5 || strlen(f[0]) != 8 || strlen(f[1]) != 8) return 0;
    memcpy(r->key, f[0], 9);
    memcpy(r->content, f[1], 9);
    char *end;
    r->off = strtoull(f[2], &end, 16);
    size_t hex = strlen(f[3]);
    if (!*f[2] || *end || !hex || hex % 2 || hex / 2 > sizeof r->bytes) return 0;
    r->n = (int)(hex / 2);
    for (int i = 0; i < r->n; i++) {
        int hi = hex_digit(f[3][2 * i]), lo = hex_digit(f[3][2 * i + 1]);
        if (hi < 0 || lo < 0) return 0;
        r->bytes[i] = (uint8_t)(hi << 4 | lo);
    }
    r->base = nf == 5;
    return nf == 4 || (!strcmp(f[4], "base") && r->n == 8);
}

// Stores n bytes into the loaded main at a: a read-only page (.rodata, loader.c seal) is writable for its part of the
// copy only, as cheats.c wr_main does. 0 when a page is neither readable nor writable.
static int store_main(uint64_t a, const uint8_t *from, int n) {
    while (n > 0) {
        uint64_t page = a & ~0xFFFull, end;
        int k = (int)(page + 0x1000 - a);
        if (k > n) k = n;
        int prot = plat_mem_state(page, page + 0x1000, &end);
        if (prot != PLAT_PROT_READ && prot != PLAT_PROT_RW) return 0;
        if (prot == PLAT_PROT_READ && !plat_mem_protect(page, 0x1000, PLAT_PROT_RW)) return 0;
        memcpy((void *)(uintptr_t)a, from, (size_t)k);
        if (prot == PLAT_PROT_READ) plat_mem_protect(page, 0x1000, PLAT_PROT_READ);
        a += (uint64_t)k;
        from += k;
        n -= k;
    }
    return 1;
}

// 1 when store_main can write n bytes at a.
static int storable(uint64_t a, int n) {
    for (uint64_t page = a & ~0xFFFull, end; page < a + (uint64_t)n; page += 0x1000) {
        int prot = plat_mem_state(page, page + 0x1000, &end);
        if (prot != PLAT_PROT_READ && prot != PLAT_PROT_RW) return 0;
    }
    return 1;
}

long mods_exefs_data(const ModInfo *m, uint64_t base, uint64_t size, uint64_t code_end,
                     int (*store)(uint64_t addr, const uint8_t *bytes, int n)) {
    if (!store) store = store_main;
    long total = 0, found = 0;
    for (int pass = 0; pass < 2; pass++) {   // pass 0 checks every line, pass 1 stores
        // exefs.data must hold every byte the status lines count: one missing or cut short would leave the code
        // patches on without their data
        if (pass && found != (long)m->data_bytes) {
            rt_log("mods: %s: build-cache/exefs.data holds %ld of the %u bytes its ExeFS patch files write", m->name,
                   found, m->data_bytes);
            return -1;
        }
        for (const char *line = exefs_data(), *next; *line; line = next) {
            const char *nl = strchr(line, '\n');
            size_t len = nl ? (size_t)(nl - line) : strlen(line);
            next = nl ? nl + 1 : line + len;
            if (len && line[len - 1] == '\r') len--;
            char key[9];
            snprintf(key, sizeof key, "%.*s", (int)(len < 8 ? len : 8), line);
            if (!len || *line == '#' || !owns(m, (uint32_t)strtoul(key, NULL, 16))) continue;
            DataRun r;
            char kind[16], over[256], note[256];
            // a line whose file the status does not list as built (another content) or that leaves main's data: the
            // two build-cache files and this build disagree
            if (!parse_run(line, len, &r) || !status_line(r.key, r.content, kind, over, note) ||
                (strcmp(kind, "code") && strcmp(kind, "data")) || r.off < code_end || r.off > size ||
                (uint64_t)r.n > size - r.off) {
                rt_log("mods: %s: a line of build-cache/exefs.data does not fit this build: %.*s", m->name, (int)len,
                       line);
                return -1;
            }
            if (!pass) {
                if (store == store_main && !storable(base + r.off, r.n)) {   // before the first byte of any line
                    rt_log("mods: %s: cannot write main+%#llx", m->name, (unsigned long long)r.off);
                    return -1;
                }
                found += r.n;
                continue;
            }
            if (r.base) {   // a DT_RELR word holds its addend; the dynamic linker adds the module's base
                uint64_t w;
                memcpy(&w, r.bytes, 8);
                w += base;
                memcpy(r.bytes, &w, 8);
            }
            if (!store(base + r.off, r.bytes, r.n)) {
                rt_log("mods: %s: cannot write main+%#llx", m->name, (unsigned long long)r.off);
                return -1;
            }
            total += r.n;
        }
    }
    return total;
}

static char *dup_text(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *d = malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

void mods_probe_cache(const char *status, const char *data) {
    free(status_text);
    free(data_text);
    probe_text = status != NULL;
    status_text = dup_text(status);
    data_text = dup_text(data);
}

void mods_rescan(void) {
    aoc_free();
    for (int i = 0; i < nmods; i++) {
        free(mods[i].sets);
        free(mods[i].data);
    }
    free(mods);
    mods = NULL;
    nmods = 0;
    scanned = 0;
}

static void aoc_build(void);

// Switches the patch set mod_<key> on, ranked by the mod's place in the order (rank, 0 top: rt_patch_rank decides the
// code sites it patches with other mods); 0 when this build lacks it (logged).
static int set_on(const ModInfo *m, uint32_t key, int rank) {
    char name[32];
    snprintf(name, sizeof name, "mod_%08x", key);
    int set = rt_patch_set(name);
    modcode_use(set);
    if (set >= 0) {
        rt_patch_rank(set, rank);
        rt_patch_switch(set, 1);
    } else {
        rt_log("mods: %s: patch set %s is not in this build", m->name, name);
    }
    return set >= 0;
}

// The enabled mod whose ExeFS patch file has switch set, or NULL.
static ModInfo *set_owner(int set) {
    for (int i = 0; i < nmods; i++)
        for (int k = 0; k < mods[i].nsets; k++) {
            char name[32];
            snprintf(name, sizeof name, "mod_%08x", mods[i].sets[k]);
            if (rt_patch_set(name) == set) return &mods[i];
        }
    return NULL;
}

// The code sites two enabled mods' patches change (the library's contested sites): which mod's code runs there, the
// higher one's, and the others' lost sites, counted as overridden as a lost file is.
static void code_conflicts(void) {
    for (int i = 0; i < rt_patch_pick_count(); i++) {
        const char *module;
        uint32_t offset;
        const uint16_t *sets;
        int n = rt_patch_pick_site(i, &module, &offset, &sets), w = rt_patch_pick_winner(i);
        if (w < 0) continue;
        ModInfo *top = set_owner(sets[w]);
        for (int j = 0; j < n; j++) {
            ModInfo *m = j == w || !rt_patch_enabled(sets[j]) ? NULL : set_owner(sets[j]);
            int seen = 0;   // a mod with two patch files at the site loses it once
            for (int k = 0; m && k < j && !seen; k++) seen = k != w && rt_patch_enabled(sets[k]) && set_owner(sets[k]) == m;
            if (!m || m == top || seen) continue;
            m->overridden++;
            if (!m->overridden_by[0] && top) snprintf(m->overridden_by, sizeof m->overridden_by, "%s", top->name);
            rt_log("mods: code at %s+%#x: %s's patch runs, %s's does not (the higher mod in the list wins)", module,
                   offset, top ? top->name : "?", m->name);
        }
    }
}

void mods_exefs_apply(uint64_t base, uint64_t size, uint64_t code_end,
                      int (*store)(uint64_t addr, const uint8_t *bytes, int n)) {
    // bottom first: the top mod's data writes land last and win, as its RomFS files do. Patch sets are only switches
    // (rt_patch_switch); their ranks, not this loop's order, pick the code that runs where two mods patch one site.
    int failed = 0;
    for (int i = nmods - 1; i >= 0; i--) {
        ModInfo *m = &mods[i];
        if (!start_enabled[i] || m->problem != MOD_OK || !(m->nsets || m->ndata)) continue;
        // the data first: a mod whose data writes cannot all be stored stays off as a whole, as one whose patches could
        // not be built
        long stored = size ? mods_exefs_data(m, base, size, code_end, store) : 0;
        if (stored < 0) {
            rt_log("mods: %s: the whole mod stays off: its ExeFS patch files' data writes could not all be stored",
                   m->name);
            m->problem = MOD_EXEFS_LATER;
            m->pending = 1;
            failed = 1;
            continue;
        }
        for (int k = 0; k < m->nsets; k++) set_on(m, m->sets[k], i);
        char over[256];
        snprintf(over, sizeof over, "%s", m->overrides);
        for (char *s = strtok(over, ","); s; s = strtok(NULL, ",")) {
            int set = rt_patch_set(s);
            if (set >= 0) rt_patch_hold(set);   // res_init and the menus switch sets after this: it stays off
            rt_log("mods: %s replaces the port's patch set %s; it stays off", m->name, s);
        }
        rt_log("mods: %s: %d ExeFS patch files on, %ld bytes of main's data stored", m->name, m->nsets + m->ndata,
               stored);
    }
    rt_patch_picks();
    if (failed) {
        if (!probe_text) modcode_discard("build-cache/exefs.data does not fit");   // the next start makes it again
        aoc_free();   // without the add-on content files of the mods that failed
        for (int i = 0; i < nmods; i++) {
            mods[i].aoc_replaced = mods[i].aoc_added = mods[i].overridden = 0;
            mods[i].overridden_by[0] = 0;
        }
        aoc_build();
    }
    code_conflicts();   // after the recount above, which clears every mod's overridden
}

void mods_exefs_switch(void) {
    mods_scan();
    const RtLoaded *main_mod = NULL;
    for (int i = 0; ldr_module(i); i++)
        if (!strcmp(ldr_module(i)->name, "main")) main_mod = ldr_module(i);
    if (main_mod) mods_exefs_apply(main_mod->base, main_mod->size, main_mod->text_end, NULL);
    else mods_exefs_apply(0, 0, 0, NULL);
}

int mods_exefs_files(void) {
    int n = 0;
    for (int i = 0; i < nmods; i++) n += (int)mods[i].pending + mods[i].nsets + mods[i].ndata;
    return n;
}

int mods_exefs_pending(void) {
    int n = 0;
    for (int i = 0; i < nmods; i++)
        if (start_enabled[i] && mods[i].problem == MOD_EXEFS_LATER) n += (int)mods[i].pending;
    return n;
}

const char *mods_dir(void) { return dir; }
int mods_count(void) { return nmods; }
ModInfo *mods_at(int i) { return i >= 0 && i < nmods ? &mods[i] : NULL; }

int mods_started(int i) {
    if (i < 0 || i >= nmods) return 0;
    for (int k = 0; k < nmods; k++)   // the menu may have moved it since the start
        if (!strcmp(start_order[k], mods[i].name)) return start_enabled[k] && mods[i].problem == MOD_OK;
    return 0;
}

// ---- add-on content files (fs_host.c open_file): one sorted table of every enabled mod's files per pack, built at
// the end of the scan, the higher mod first for a path two of them give
typedef struct { int index, mod; char *rel, *file; } AocFile;
static AocFile *aoc_files;
static size_t naoc_files, aoc_cap;
static int packs[0x1000], npacks;   // the table's distinct indices, base RomFS too, ascending (aoc_index < 0x1000)

typedef struct { int index, mod; const char *dir, *rel; } AocTree;
static void aoc_tree(int index, int mod, const char *dir, const char *rel);
static int aoc_tree_cb(const char *leaf, int kind, uint64_t size, void *ctx) {
    (void)size;
    const AocTree *t = ctx;
    char file[4200], rel[4200];
    if (snprintf(file, sizeof file, "%s/%s", t->dir, leaf) >= (int)sizeof file ||
        snprintf(rel, sizeof rel, "%s%s%s", t->rel, *t->rel ? "/" : "", leaf) >= (int)sizeof rel) {
        rt_log("mods: %s: path too long under %s; left out", mods[t->mod].name, t->dir);
        return 1;
    }
    if (kind == PLAT_FS_DIR) {
        aoc_tree(t->index, t->mod, file, rel);
    } else if (kind == PLAT_FS_FILE) {
        if (naoc_files == aoc_cap) {
            aoc_cap = aoc_cap ? aoc_cap * 2 : 64;
            aoc_files = realloc(aoc_files, aoc_cap * sizeof *aoc_files);
            if (!aoc_files) rt_fatal("mods: out of memory");
        }
        aoc_files[naoc_files++] = (AocFile){t->index, t->mod, strdup(rel), strdup(file)};
    }
    return 1;
}
static void aoc_tree(int index, int mod, const char *dir, const char *rel) {
    AocTree t = {index, mod, dir, rel};
    plat_fs_list(dir, aoc_tree_cb, &t);
}

// By pack, then path ignoring ASCII case (the game's names are lower case; a mod made on Windows may differ), then the
// higher mod first.
static int aoc_order(const void *a, const void *b) {
    const AocFile *x = a, *y = b;
    if (x->index != y->index) return x->index - y->index;
    int c = strcasecmp(x->rel, y->rel);
    return c ? c : x->mod - y->mod;
}

static int (*probe_installed)(int index);   // --probe-mods' own installs (mods_probe_packs)

void mods_probe_packs(int (*installed)(int index)) { probe_installed = installed; }

// 1 when add-on content pack index is installed (fs_host.c aoc_installed); the base RomFS always is.
int mods_pack_installed(int index) {
    if (index == MODS_BASE_ROMFS) return 1;
    if (probe_installed) return probe_installed(index);
    return fs_aoc_installed(index);   // cached per index in fs_host.c (probed per row at startup)
}

// A pack index fs_host.c aoc_accept may take a mod's files from (installed or not).
static int pack_asked(int index) {
    return index > 0 && index < MODS_PACK_MAX && index != MODS_PACK_UNSEARCHED && index != MODS_PACK_PORT;
}

int mods_pack_searched(int index) {
    return index == MODS_BASE_ROMFS || (pack_asked(index) && mods_pack_installed(index));
}

// 1 when the game gets row f's file from some pack: as fs_host.c aoc_accept takes it, from a searched pack, or for a
// file the button prompts may serve, from any pack the game asks. prompts.c prompts_listed, not prompts_file: this runs
// at boot, and prompts_file would pick the prompt set before the gamepads are open.
static int aoc_used(const AocFile *f) {
    return mods_pack_searched(f->index) || (pack_asked(f->index) && prompts_listed(f->rel));
}

// By path ignoring ASCII case, then the higher mod first: the rows of one path across every pack.
static int by_path(const void *a, const void *b) {
    const AocFile *x = *(const AocFile *const *)a, *y = *(const AocFile *const *)b;
    int c = strcasecmp(x->rel, y->rel);
    return c ? c : x->mod - y->mod;
}

// The files a mod loses: a path several mods give, under one pack, under different packs or in their base RomFS, is
// the highest mod's (mods_top_file), and each other mod counts it once as overridden, however many places it gives it
// in. Rows the game never gets (aoc_used: a pack not installed or not searched, but for button prompt files) take no
// part; a mod that loses a base RomFS
// file to another mod's base RomFS file romfs.c counts. Called on every row, before aoc_build keeps one per pack.
static void aoc_conflicts(void) {
    const AocFile **rows = malloc((naoc_files ? naoc_files : 1) * sizeof *rows);
    if (!rows) rt_fatal("mods: out of memory");
    size_t n = 0;
    for (size_t k = 0; k < naoc_files; k++)
        if (aoc_used(&aoc_files[k])) rows[n++] = &aoc_files[k];
    qsort(rows, n, sizeof *rows, by_path);
    for (size_t a = 0, b; a < n; a = b) {
        for (b = a + 1; b < n && !strcasecmp(rows[a]->rel, rows[b]->rel); b++) {}
        int top = rows[a]->mod, top_base = 0;
        for (size_t k = a; k < b && rows[k]->mod == top; k++) top_base |= rows[k]->index == MODS_BASE_ROMFS;
        for (size_t k = a, e; k < b; k = e) {   // the rows of one mod: by_path sorts by mod after the path
            int base = 0;
            for (e = k; e < b && rows[e]->mod == rows[k]->mod; e++) base |= rows[e]->index == MODS_BASE_ROMFS;
            if (rows[k]->mod == top || (base && top_base)) continue;
            ModInfo *m = &mods[rows[k]->mod];
            m->overridden++;
            if (!m->overridden_by[0]) snprintf(m->overridden_by, sizeof m->overridden_by, "%s", mods[top].name);
        }
    }
    free(rows);
}

static void aoc_build(void) {
    for (int i = 0; i < nmods; i++)
        if (mods_started(i)) {
            for (int k = 0; k < mods[i].naoc; k++) aoc_tree(mods[i].aoc[k].index, i, mods[i].aoc[k].root, "");
            if (mods[i].kind & MOD_ROMFS) aoc_tree(MODS_BASE_ROMFS, i, mods[i].romfs, "");
        }
    if (!naoc_files) return;
    qsort(aoc_files, naoc_files, sizeof *aoc_files, aoc_order);
    aoc_conflicts();
    size_t kept = 0;
    for (size_t k = 0; k < naoc_files; k++) {
        AocFile *f = &aoc_files[k], *w = kept ? &aoc_files[kept - 1] : NULL;
        if (f->index == MODS_BASE_ROMFS) {   // romfs.c counts the base RomFS files and their overrides
            if (w && w->index == f->index && !strcasecmp(w->rel, f->rel)) {
                free(f->rel);
                free(f->file);
            } else {
                aoc_files[kept++] = *f;
            }
            continue;
        }
        if (w && w->index == f->index && !strcasecmp(w->rel, f->rel)) {   // aoc_conflicts counted the loss
            free(f->rel);
            free(f->file);
            continue;
        }
        char orig[4200];
        snprintf(orig, sizeof orig, "%s/../aoc/%d/%s", rt_config()->romfs, f->index, f->rel);
        if (plat_file_exists(orig)) mods[f->mod].aoc_replaced++;
        else mods[f->mod].aoc_added++;
        aoc_files[kept++] = *f;
    }
    naoc_files = kept;
    npacks = 0;
    for (size_t k = 0; k < naoc_files; k++)
        if ((!npacks || packs[npacks - 1] != aoc_files[k].index) && npacks < (int)(sizeof packs / sizeof *packs))
            packs[npacks++] = aoc_files[k].index;
    for (int i = 0; i < nmods; i++) {
        if (!mods_started(i)) continue;
        for (int k = 0; k < mods[i].naoc; k++) {   // fs_host.c aoc_accept serves the prompts' files from any pack asked
            int index = mods[i].aoc[k].index;
            if (!pack_asked(index))
                rt_log("mods: %s: its files for add-on content pack %d are not used: the game does not look for files "
                       "in that pack", mods[i].name, index);
            else if (!mods_pack_installed(index))
                rt_log("mods: %s: its files for add-on content pack %d are not used, but for button prompt files: the "
                       "pack is not installed", mods[i].name, index);
        }
        if (mods[i].kind & MOD_AOC)
            rt_log("mods: %s: %u add-on content files (%u replace a pack's own), %u overridden%s%s", mods[i].name,
                   mods[i].aoc_replaced + mods[i].aoc_added, mods[i].aoc_replaced, mods[i].overridden,
                   mods[i].overridden ? " by " : "", mods[i].overridden_by);
    }
}

// --probe-mods scans a second folder (mods_rescan): the first scan's table goes.
static void aoc_free(void) {
    for (size_t k = 0; k < naoc_files; k++) {
        free(aoc_files[k].rel);
        free(aoc_files[k].file);
    }
    naoc_files = 0;
    npacks = 0;
}

// The first row of pack index at or after rel, or NULL.
static const AocFile *aoc_lower(int index, const char *rel) {
    size_t lo = 0, hi = naoc_files;
    while (lo < hi) {
        size_t m = lo + (hi - lo) / 2;
        const AocFile *f = &aoc_files[m];
        if (f->index < index || (f->index == index && strcasecmp(f->rel, rel) < 0)) lo = m + 1;
        else hi = m;
    }
    return lo < naoc_files && aoc_files[lo].index == index ? &aoc_files[lo] : NULL;
}

int mods_aoc_file(int index, const char *rel, char *out, size_t cap, int *is_dir) {
    mods_scan();
    while (*rel == '/') rel++;
    if (!naoc_files || !*rel) return 0;
    const AocFile *f = aoc_lower(index, rel);
    if (f && !strcasecmp(f->rel, rel)) {
        if (snprintf(out, cap, "%s", f->file) >= (int)cap) return 0;
        *is_dir = 0;
        return 1;
    }
    char folder[4200];   // a folder: some path starts with rel + '/'
    size_t n = (size_t)snprintf(folder, sizeof folder, "%s/", rel);
    if (n >= sizeof folder) return 0;
    f = aoc_lower(index, folder);
    if (f && !strncasecmp(f->rel, folder, n)) {
        *is_dir = 1;
        if (cap) out[0] = 0;
        return 1;
    }
    return 0;
}

int mods_top_file(const char *rel, int (*ok)(int index, void *ctx), void *ctx, char *out, size_t cap, int *is_dir) {
    mods_scan();
    while (*rel == '/') rel++;
    if (!naoc_files || !*rel) return 0;
    const AocFile *top = NULL;
    int dir = 0;
    char folder[4200];
    size_t n = (size_t)snprintf(folder, sizeof folder, "%s/", rel);
    if (n >= sizeof folder) return 0;
    for (int p = 0; p < npacks; p++) {
        int index = packs[p];
        if (ok(index, ctx)) {
            const AocFile *f = aoc_lower(index, rel);
            if (f && !strcasecmp(f->rel, rel)) {
                // packs[] runs from the base RomFS up: one mod's copy under a pack goes before its base RomFS copy,
                // the lowest pack as the game asks them; between mods the higher one wins
                if (!top || f->mod < top->mod || (f->mod == top->mod && top->index == MODS_BASE_ROMFS)) top = f;
            } else if (!dir) {
                f = aoc_lower(index, folder);
                dir = f && !strncasecmp(f->rel, folder, n);
            }
        }
    }
    if (top) {
        *is_dir = 0;
        return snprintf(out, cap, "%s", top->file) < (int)cap;
    }
    if (!dir) return 0;
    *is_dir = 1;
    if (cap) out[0] = 0;
    return 1;
}

// XC2_MODS_ORDER as every listed name top first; XC2_MODS_DISABLED as the switched-off names. A name holding '|'
// would split into two; it is left out of both (its mod is unusable anyway).
static void write_keys(void) {
    size_t cap = (size_t)nmods * 257 + 1;
    char *order = calloc(cap, 1), *off = calloc(cap, 1);
    if (order && off) {
        for (int i = 0; i < nmods; i++) {
            if (mods[i].problem == MOD_BAD_NAME) continue;
            if (*order) strcat(order, "|");
            strcat(order, mods[i].name);
            if (!mods[i].enabled) {
                if (*off) strcat(off, "|");
                strcat(off, mods[i].name);
            }
        }
        cfg_set("XC2_MODS_ORDER", order);
        cfg_set("XC2_MODS_DISABLED", off);
    }
    free(order);
    free(off);
}

void mods_set_enabled(int i, int on) {
    if (i < 0 || i >= nmods) return;
    mods[i].enabled = on != 0;
    write_keys();
}

void mods_move(int i, int delta) {
    int j = i + delta;
    if (i < 0 || i >= nmods || j < 0 || j >= nmods || i == j) return;
    ModInfo t = mods[i];
    mods[i] = mods[j];
    mods[j] = t;
    write_keys();
}

int mods_changed(void) {
    for (int i = 0; i < nmods; i++)
        if (strcmp(mods[i].name, start_order[i]) || mods[i].enabled != start_enabled[i]) return 1;
    return 0;
}

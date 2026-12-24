// Adapted from totk-pc-recomp runtime/mods_probe.c @ ab1dee5b, the data writes @ fa94e36 (MIT, Copyright (c) 2026 Valiantsin Dzerakh).
// --probe-mods: the mods folder scan, its order and switches, and the add-on content files of the mods (mods.c).
// Builds a mods folder of its own next to xc2.exe, scans it and removes it. Needs no game files.
#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "mods.h"
#include "platform/platform.h"

static int fails;
#define CHECK(c, what) do { if (!(c)) { fails++; fprintf(stderr, "FAIL mods: %s\n", what); } } while (0)
#define EQ(a, b) ((a) && !strcmp((a), (b)))

// root/rel as a file of a few bytes (rel ends in '/': a folder), with every folder above it.
static void put(const char *root, const char *rel) {
    char p[2048];
    snprintf(p, sizeof p, "%s/%s", root, rel);
    char *slash = strrchr(p, '/');
    *slash = 0;
    plat_file_mkdir_p(p);
    *slash = '/';
    if (slash[1]) plat_file_write(p, "probe", 5);
}

static int remove_cb(const char *name, int kind, uint64_t size, void *ctx);
static void remove_tree(const char *dir) {
    plat_fs_list(dir, remove_cb, (void *)dir);
    plat_fs_rmdir(dir);
}
static int remove_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    char sub[2048];
    snprintf(sub, sizeof sub, "%s/%s", (const char *)ctx, name);
    if (kind == PLAT_FS_DIR) remove_tree(sub);
    else plat_fs_unlink(sub);
    return 1;
}

static uint32_t fnv(const char *p, size_t n) {
    uint32_t h = 0x811C9DC5u;
    for (size_t i = 0; i < n; i++) h = (h ^ (uint8_t)p[i]) * 0x01000193u;
    return h;
}

static ModInfo *by_name(const char *name) {
    for (int i = 0; mods_at(i); i++)
        if (!strcmp(mods_at(i)->name, name)) return mods_at(i);
    return NULL;
}

// mods_exefs_data's store into a buffer standing in for main
static int store_buffer(uint64_t a, const uint8_t *p, int n) {
    memcpy((void *)(uintptr_t)a, p, (size_t)n);
    return 1;
}

// A second scan of a folder of its own: data writes of ExeFS patch files (build-cache/exefs.data, given as text).
static void probe_data(const char *root) {
    remove_tree(root);
    plat_file_mkdir_p(root);
    const char *bid = *mods_main_build_id() ? mods_main_build_id() : "0";
    char n_ips[160], p_ips[160], q_ips[160], x_ips[160], y_ips[160];
    snprintf(n_ips, sizeof n_ips, "N/exefs/%s.ips", bid);
    snprintf(p_ips, sizeof p_ips, "P/exefs/%s.ips", bid);
    snprintf(q_ips, sizeof q_ips, "Q/exefs/%s.ips", bid);
    snprintf(x_ips, sizeof x_ips, "X/exefs/%s.ips", bid);
    snprintf(y_ips, sizeof y_ips, "Y/exefs/%s.ips", bid);
    const char *files[] = {n_ips, p_ips, q_ips, x_ips, y_ips};
    for (size_t i = 0; i < sizeof files / sizeof *files; i++) put(root, files[i]);
    uint32_t kn = fnv(n_ips, strlen(n_ips)), kp = fnv(p_ips, strlen(p_ips)), kq = fnv(q_ips, strlen(q_ips));
    uint32_t kx = fnv(x_ips, strlen(x_ips)), ky = fnv(y_ips, strlen(y_ips));
    uint32_t c = fnv("probe", 5);
    char status[1536], data[1536];
    snprintf(status, sizeof status,
             "%08X\t%08X\tdata\t-\tdata 11\n%08X\t%08X\tdata\t-\tdata 1\n%08X\t%08X\tdata\t-\tdata 4\n"
             "%08X\t%08X\tdata\t-\tdata 1\n%08X\t%08X\tdata\t-\tdata 1\n",
             kn, c, kp, c, kq, c, kx, c, ky, c);
    snprintf(data, sizeof data,
             "# file hash, content hash, offset in main, bytes[, base]\n"
             "%08X\t%08X\t10\t414243\n"                   // N: three bytes of data
             "%08X\t%08X\t18\t0800000000000000\tbase\r\n"  // N: a DT_RELR word, 8 plus main's base (a CRLF line)
             "DEADBEEF\t%08X\t20\t99\n"                   // another file's: not N's
             "%08X\t%08X\t4\t77\n"                         // P: below main's data
             "%08X\t%08X\t30\t66\n"                        // Q: 1 of the 4 bytes its status counts
             "%08X\t%08X\t28\tBB\n"                        // X: the byte Y writes too
             "%08X\t%08X\t28\tAA\n",                       // Y, above X in the order: its byte stays
             kn, c, kn, c, c, kp, c, kq, c, kx, c, ky, c);
    // Include seventeen files in N. Every hash must still belong to N
    // when its writes are checked against the byte count in the status.
    for (unsigned i = 0; i < 16; i++) {
        char path[160];
        snprintf(path, sizeof path, "N/atmosphere/exefs_patches/%u/%s.ips", i, bid);
        put(root, path);
        uint32_t key = fnv(path, strlen(path));
        size_t a = strlen(status), b = strlen(data);
        snprintf(status + a, sizeof status - a, "%08X\t%08X\tdata\t-\tdata 1\n", key, c);
        snprintf(data + b, sizeof data - b, "%08X\t%08X\t%X\tAB\n", key, c, 0x40 + i);
    }
    mods_probe_cache(status, data);
    cfg_set("XC2_MODS_DIR", root);
    cfg_set("XC2_MODS_ORDER", "Y");   // Y on top, the rest by name: Y N P Q X
    cfg_set("XC2_MODS_DISABLED", "");
    mods_rescan();
    mods_scan();
    ModInfo *n = by_name("N"), *p = by_name("P"), *q = by_name("Q");
    CHECK(n && p && q && by_name("X") && by_name("Y"), "second scan: five mods");
    if (n && p && q) {
        CHECK(n->kind == MOD_EXEFS && n->problem == MOD_OK && n->ndata == 17 && !n->nsets,
              "an ExeFS patch file with data writes only makes a usable mod");
        uint8_t img[0x50];
        memset(img, 0, sizeof img);
        uint64_t base = (uint64_t)(uintptr_t)img, word;
        long stored = mods_exefs_data(n, base, sizeof img, 8, store_buffer);
        memcpy(&word, img + 0x18, 8);
        CHECK(stored == 27 && img[0x4f] == 0xAB && !memcmp(img + 0x10, "ABC", 3) && word == base + 8 && !img[0x20],
              "data writes: bytes as they are, a DT_RELR word rebased, other files' lines left");
        memset(img, 0x5A, sizeof img);
        int untouched = 1;
        CHECK(mods_exefs_data(p, base, sizeof img, 8, store_buffer) == -1, "a line below main's data keeps all out");
        CHECK(n->data_bytes == 27 && q->data_bytes == 4, "the status lines count the data bytes");
        CHECK(mods_exefs_data(q, base, sizeof img, 8, store_buffer) == -1,
              "a data file holding fewer bytes than the status counts keeps all out");
        for (size_t i = 0; i < sizeof img; i++) untouched &= img[i] == 0x5A;
        CHECK(untouched, "nothing stored when a line does not fit or bytes are missing");
        // every enabled mod as at start: X and Y write the same byte, and Y, the higher one, wins as its RomFS files
        // would; P and Q stay out as above
        memset(img, 0, sizeof img);
        CHECK(EQ(mods_at(0)->name, "Y") && EQ(mods_at(4)->name, "X"), "mods_order puts Y on top and X at the bottom");
        mods_exefs_apply(base, sizeof img, 8, store_buffer);
        CHECK(img[0x28] == 0xAA, "two mods write the same byte: the top mod's byte stays");
        CHECK(!memcmp(img + 0x10, "ABC", 3) && !img[0x30], "the other mods' data as each one stores it alone");
        int on = 0;
        for (int i = 0; mods_at(i); i++) on += mods_started(i);
        CHECK(on == 3 && p->problem == MOD_EXEFS_LATER && q->problem == MOD_EXEFS_LATER,
              "a mod whose data cannot be stored is off as a whole");
    }
    mods_probe_cache(NULL, NULL);
    remove_tree(root);
}

// s ends in tail, either path separator matching either.
static int ends_with(const char *s, const char *tail) {
    size_t n = strlen(s), t = strlen(tail);
    if (n < t) return 0;
    for (size_t i = 0; i < t; i++) {
        char a = s[n - t + i], b = tail[i];
        if (a == '\\') a = '/';
        if (b == '\\') b = '/';
        if (a != b) return 0;
    }
    return 1;
}

// The add-on content file mods_aoc_file gives for pack index and path rel ends in tail ("" for a folder, NULL for
// none).
static int aoc_is(int index, const char *rel, const char *tail) {
    char out[2048];
    int dir = -1;
    int found = mods_aoc_file(index, rel, out, sizeof out, &dir);
    if (!tail) return !found;
    if (!found) return 0;
    return *tail ? !dir && ends_with(out, tail) : dir == 1;
}

// The file mods_top_file gives for rel from every place ends in tail ("" for a folder, NULL for none).
static int any_place(int index, void *ctx) {
    (void)index;
    (void)ctx;
    return 1;
}
static int top_is(const char *rel, const char *tail) {
    char out[2048];
    int dir = -1;
    int found = mods_top_file(rel, any_place, NULL, out, sizeof out, &dir);
    if (!tail) return !found;
    if (!found) return 0;
    return *tail ? !dir && ends_with(out, tail) : dir == 1;
}

// The add-on content packs the scans of probe_title_folders take as installed, whatever the install has.
static int probe_packs_12(int index) { return index == 1 || index == 2; }
static int probe_packs_1(int index) { return index == 1; }
static int probe_packs_all(int index) { return index > 0; }

// A third scan: mod folders named after a title id, as players put an SD card mod's <title id> folder into mods/ alone
// (issue 97). An add-on content title's romfs serves that pack; the base title's stays the base RomFS.
static void probe_title_folders(const char *root) {
    remove_tree(root);
    plat_file_mkdir_p(root);
    static const char *const files[] = {
        "0100e95004039002/romfs/bdat/gb/bf01030100_ms.bdat", "0100e95004039002/romfs/menu/image/a.wilay",
        "0100E95004038000/romfs/stream/bgm/x.nop", "0100E95004039009/notromfs/x.bin",
        "0100E95004039006/Blade Pity/romfs/bdat/common.bdat", "0100E95004039006/Other Mod/romfs/bdat/o.bdat", "Yuzu/0100E95004039003/Blade Pity/romfs/bdat/x.bdat",
        "Bare/romfs/bdat/gb/y_ms.bdat", "0100e95004039002/romfs/bdat/order.bdat",
        "Low/atmosphere/contents/0100E95004039001/romfs/bdat/order.bdat", "Low/romfs/bdat/gb/y_ms.bdat",
    };
    for (size_t i = 0; i < sizeof files / sizeof *files; i++) put(root, files[i]);
    cfg_set("XC2_MODS_DIR", root);
    cfg_set("XC2_MODS_ORDER", "");
    cfg_set("XC2_MODS_DISABLED", "");
    mods_probe_packs(probe_packs_12);
    mods_rescan();
    mods_scan();
    ModInfo *pack2 = by_name("0100e95004039002"), *base = by_name("0100E95004038000");
    ModInfo *none = by_name("0100E95004039009"), *pack6 = by_name("0100E95004039006"), *yuzu = by_name("Yuzu");
    ModInfo *bare = by_name("Bare"), *low = by_name("Low");
    CHECK(mods_count() == 7 && pack2 && base && none && pack6 && yuzu && bare && low, "third scan: seven mod folders");
    if (pack2 && base && none && pack6 && yuzu && bare && low) {
        // by name: the title id folders (digits first), then Bare, Low, Yuzu. The pack 2 mod sits above Low's pack 1
        // copy of bdat/order.bdat and wins it, though the game asks pack 1 first; Bare's base file wins over Low's.
        CHECK(top_is("bdat/order.bdat", "0100e95004039002/romfs/bdat/order.bdat") &&
                  top_is("bdat/gb/y_ms.bdat", "Bare/romfs/bdat/gb/y_ms.bdat") && top_is("bdat/gb", "") &&
                  top_is("bdat/none.bdat", NULL),
              "the Mods tab's order decides a file two mods give under different packs or the base RomFS");
        // packs 1 and 2 installed (probe_packs_12); base vs base (y_ms.bdat) is romfs.c's to count
        CHECK(low->overridden == 1 && EQ(low->overridden_by, "0100e95004039002"),
              "the lower mod's file under another pack is counted as overridden, by the higher mod");
        CHECK(pack6->kind == MOD_AOC && pack6->naoc == 1 && pack6->aoc[0].index == 6 &&
                  ends_with(pack6->aoc[0].root, "0100E95004039006/Blade Pity/romfs") &&
                  yuzu->kind == MOD_AOC && yuzu->naoc == 1 && yuzu->aoc[0].index == 3 &&
                  ends_with(yuzu->aoc[0].root, "Yuzu/0100E95004039003/Blade Pity/romfs"),
              "the emulators' <title id>/<mod name>/romfs, as the mod folder or inside it");
        CHECK(aoc_is(6, "bdat/common.bdat", "0100E95004039006/Blade Pity/romfs/bdat/common.bdat") &&
                  aoc_is(3, "bdat/x.bdat", "Yuzu/0100E95004039003/Blade Pity/romfs/bdat/x.bdat"),
              "their files are their packs'");
        CHECK(aoc_is(6, "bdat/o.bdat", NULL), "a second mod folder under one title folder is left out (logged)");
        CHECK(aoc_is(MODS_BASE_ROMFS, "bdat/gb/y_ms.bdat", "Bare/romfs/bdat/gb/y_ms.bdat") &&
                  aoc_is(MODS_BASE_ROMFS, "stream/bgm/x.nop", "0100E95004038000/romfs/stream/bgm/x.nop") &&
                  aoc_is(1, "bdat/gb/y_ms.bdat", NULL) && !bare->aoc_added && !bare->aoc_replaced,
              "base RomFS files are listed for fs_host.c's fallback only, not as a pack's");
        CHECK(pack2->kind == MOD_AOC && pack2->problem == MOD_OK && !pack2->romfs[0] && pack2->naoc == 1 &&
                  pack2->aoc[0].index == 2 && ends_with(pack2->aoc[0].root, "0100e95004039002/romfs"),
              "a folder named after add-on content title ...9002 serves pack 2, not the base RomFS");
        CHECK(aoc_is(2, "bdat/gb/bf01030100_ms.bdat", "0100e95004039002/romfs/bdat/gb/bf01030100_ms.bdat") &&
                  aoc_is(2, "menu/image", "") && aoc_is(1, "bdat/gb/bf01030100_ms.bdat", NULL),
              "its files are pack 2's only");
        CHECK(base->kind == MOD_ROMFS && !base->naoc && ends_with(base->romfs, "0100E95004038000/romfs"),
              "a folder named after the base title stays a base RomFS mod");
        CHECK(none->problem == MOD_EMPTY && !none->naoc, "an add-on content title folder without romfs is empty");
    }
    mods_probe_packs(probe_packs_1);   // pack 2 not installed: its copy serves nothing, so Low loses no file to it
    mods_rescan();
    mods_scan();
    low = by_name("Low");
    CHECK(low && low->overridden == 0, "a file under a pack that is not installed overrides nothing");
    mods_probe_packs(probe_packs_all);
    remove_tree(root);
}

int probe_mods(void) {
    char root[1024];
    if (!plat_exe_path(root, sizeof root)) return 1;
    char *cut = plat_last_sep(root);
    if (!cut) return 1;
    strcpy(cut + 1, "mods-probe");
    remove_tree(root);
    plat_file_mkdir_p(root);
    static const char *const files[] = {
        "A/romfs/x.bin", "A/0100E95004039001/romfs/bdat/common.bdat",
        "B/atmosphere/contents/0100E95004038000/romfs/x.bin",
        "C/contents/0100E95004038000/romfs/y.bin", "C/contents/0100E95004039001/romfs/bdat/c.bdat",
        "D/exefs/main.pchtxt", "E/exefs/subsdk9", "F/romfs/",
        "G/romfs/z.bin", "G/exefs/1234.ips", "Ultra \xD0\x96/romfs/u.bin",
        "H/romfs/h.bin", "H/exefs/subsdk9", "I/romfs/i.bin", "I/exefs/main", "J/cheats/0123456789ABCDEF.txt",
        "K/atmosphere/contents/0100E95004039001/romfs/bdat/common.bdat",
        "K/atmosphere/contents/0100E95004039001/romfs/bdat/gb/common_ms.bdat",
        "K/0100e95004039063/romfs/stream/a.wav", "K/contents/0100E95004039009/notromfs/x.bin",
        "L/romfs/l.bin", "L/cheats/0123456789ABCDEF.txt", "L/exefs/main.npdm",
    };
    for (size_t i = 0; i < sizeof files / sizeof *files; i++) put(root, files[i]);
    // an IPS file for this game's main (any file counts as one when main cannot be read), in Atmosphere's layout
    char ips[160];
    snprintf(ips, sizeof ips, "M/atmosphere/exefs_patches/x/%s.ips", *mods_main_build_id() ? mods_main_build_id() : "0");
    put(root, ips);

    cfg_set("XC2_MODS_DIR", root);
    cfg_set("XC2_MODS_ORDER", "B|A|Gone");
    cfg_set("XC2_MODS_DISABLED", "C");
    mods_probe_packs(probe_packs_all);   // the fixtures' packs, whatever add-on content the install has
    mods_scan();

    static const char *const order[] = {"B", "A", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M",
                                        "Ultra \xD0\x96"};
    enum { N = sizeof order / sizeof *order };
    CHECK(mods_count() == N, "fourteen mod folders");
    int in_order = mods_count() == N;
    for (int i = 0; in_order && i < N; i++) in_order = EQ(mods_at(i)->name, order[i]);
    CHECK(in_order, "order: mods_order first, the rest by name");
    if (mods_count() == N && in_order) {
        ModInfo *a = mods_at(1), *b = mods_at(0), *c = mods_at(2), *d = mods_at(3), *e = mods_at(4), *f = mods_at(5),
                *g = mods_at(6), *hm = mods_at(7), *im = mods_at(8), *jm = mods_at(9), *km = mods_at(10),
                *lm = mods_at(11), *mm = mods_at(12), *u = mods_at(13);
        CHECK(hm->kind == (MOD_ROMFS | MOD_SUBSDK) && hm->problem == MOD_PLUGIN, "RomFS + subsdk plugin: unusable");
        CHECK(im->kind == (MOD_ROMFS | MOD_SUBSDK) && im->problem == MOD_PLUGIN, "RomFS + replaced exefs/main");
        CHECK(ends_with(b->romfs, "B/atmosphere/contents/0100E95004038000/romfs"), "Atmosphere RomFS root");
        CHECK(ends_with(c->romfs, "C/contents/0100E95004038000/romfs"), "contents RomFS root");
        CHECK(ends_with(a->romfs, "A/romfs") && a->kind == (MOD_ROMFS | MOD_AOC) && a->problem == MOD_OK,
              "plain RomFS mod with an add-on content folder");
        CHECK(!c->enabled && a->enabled && b->enabled && g->enabled && u->enabled, "mods_disabled switches C off");
        CHECK(d->kind == MOD_EXEFS && d->problem == MOD_EXEFS_OTHER && d->other_version == 1,
              "ExeFS patch mod without a build id: another version's");
        CHECK(e->problem == MOD_PLUGIN, "subsdk-only mod is a plugin mod");
        CHECK(f->problem == MOD_EMPTY, "empty RomFS folder");
        CHECK(g->kind == (MOD_ROMFS | MOD_EXEFS) && g->problem == MOD_OK && g->other_version == 1,
              "RomFS + another version's ExeFS patch: the RomFS is used");
        CHECK(mm->kind == MOD_EXEFS && mm->problem == MOD_EXEFS_LATER && mm->pending == 1,
              "an ExeFS patch for main the build lacks waits for the setup");
        CHECK(jm->kind == MOD_CHEATS && jm->problem == MOD_OK && ends_with(jm->cheats, "J/cheats"),
              "cheats-only mod");
        CHECK(km->kind == MOD_AOC && km->problem == MOD_OK && km->naoc == 2 && !km->romfs[0],
              "add-on content only mod: packs 1 and 99, a title folder without romfs left out");
        int k1 = km->naoc == 2 && km->aoc[0].index == 1 ? 0 : 1;
        CHECK(km->naoc == 2 && km->aoc[k1].index == 1 &&
              ends_with(km->aoc[k1].root, "K/atmosphere/contents/0100E95004039001/romfs") &&
              km->aoc[1 - k1].index == 99 && ends_with(km->aoc[1 - k1].root, "K/0100e95004039063/romfs"),
              "add-on content roots by title id, any case");
        CHECK(lm->kind == (MOD_ROMFS | MOD_CHEATS) && lm->problem == MOD_OK, "RomFS + cheats, main.npdm is no code");
        CHECK(u->kind == MOD_ROMFS && ends_with(u->romfs, "Ultra \xD0\x96/romfs"), "Unicode folder name");

        CHECK(aoc_is(1, "bdat/common.bdat", "A/0100E95004039001/romfs/bdat/common.bdat"),
              "add-on content file: the higher mod wins");
        CHECK(km->overridden == 1 && EQ(km->overridden_by, "A"), "the lower mod's file is counted as overridden");
        CHECK(aoc_is(1, "/BDAT/GB/Common_MS.bdat", "K/atmosphere/contents/0100E95004039001/romfs/bdat/gb/common_ms.bdat"),
              "add-on content path in another case, with a leading slash");
        CHECK(aoc_is(1, "bdat", "") && aoc_is(1, "bdat/gb", ""), "add-on content folders");
        CHECK(aoc_is(99, "stream/a.wav", "K/0100e95004039063/romfs/stream/a.wav"), "pack 99 (title ...9063)");
        CHECK(aoc_is(2, "bdat/common.bdat", NULL) && aoc_is(1, "bdat/missing.bdat", NULL) && aoc_is(1, "bda", NULL),
              "no file for another pack, a missing path or a part of a folder name");
        CHECK(aoc_is(1, "bdat/c.bdat", NULL), "a disabled mod's add-on content files are not served");
        CHECK(!mods_changed(), "nothing changed after the scan");

        mods_move(1, -1);
        CHECK(EQ(mods_at(0)->name, "A") && EQ(mods_at(1)->name, "B"), "move up");
        CHECK(EQ(cfg_get("XC2_MODS_ORDER"), "A|B|C|D|E|F|G|H|I|J|K|L|M|Ultra \xD0\x96"),
              "order written without the gone name");
        mods_move(0, -1);
        CHECK(EQ(mods_at(0)->name, "A"), "move up at the top does nothing");
        mods_move(N - 1, 1);
        CHECK(EQ(mods_at(N - 1)->name, "Ultra \xD0\x96"), "move down at the bottom does nothing");
        mods_set_enabled(2, 1);
        const char *dis = cfg_get("XC2_MODS_DISABLED");
        CHECK(mods_at(2)->enabled && (!dis || !*dis), "switching C on empties mods_disabled");
        mods_set_enabled(0, 0);
        CHECK(EQ(cfg_get("XC2_MODS_DISABLED"), "A"), "switching A off writes it");
        CHECK(mods_changed(), "changes seen");
        CHECK(aoc_is(1, "bdat/common.bdat", "A/0100E95004039001/romfs/bdat/common.bdat"),
              "menu changes apply at the next start");
    }
    probe_data(root);
    probe_title_folders(root);
    CHECK(mods_pack_searched(1) && mods_pack_searched(MODS_BASE_ROMFS) && !mods_pack_searched(MODS_PACK_UNSEARCHED) &&
              !mods_pack_searched(MODS_PACK_PORT) && !mods_pack_searched(MODS_PACK_MAX),
          "packs the game never asks are not searched, installed or not");
    mods_probe_packs(NULL);
    printf("mods: %s\n", fails ? "FAIL" : "ok");
    return fails ? 1 : 0;
}

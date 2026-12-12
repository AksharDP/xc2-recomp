// Xbox, PlayStation and keyboard button prompts (prompts.h).
#include "prompts.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "input.h"
#include "input_map.h"
#include "platform/platform.h"
#include "prompts_keys.h"

enum { MAX_FILES = 160 };   // a set's 7 layouts and 45 help pages, and the text (18 files in 6 languages)
// The folder under prompts/ of the keyboard set drawn for the keys bound (prompts_keys.c), outside the manifest: it
// takes the keyboard set's place for the same paths.
#define BOUND_SET "keyboard_bound"
// The same for the gamepad sets (prompts_keys.c prompts_pad_draw): prompts/<kit>_bound/ for the controller buttons
// bound takes the place of prompts/<kit>/ or prompts/<kit>_nintendo/.
#define BOUND_SUFFIX "_bound"

static PlatOnce once = PLAT_ONCE_INIT;
static char dir[1200];               // prompts/<set> of the chosen set, "" for the game's own prompts
static char set_dir[1200];           // prompts/<set> as the setup drew it, for files a redrawn set (dir) lacks
static char text_dir[1200];          // prompts/text, the text every redrawn set shares
static struct { char *path; const char *dir; } files[MAX_FILES];   // the paths from the manifest and their folder
static int nfiles;

// The set XC2_PROMPTS and the gamepad pick: a folder of tools/xc2_prompts.py, NULL for the game's own prompts. *kit is
// "xbox" or "playstation" for a gamepad set (NULL otherwise) and *layout the gamepad layout in effect.
static const char *pick(const char **why, const char **kit, int *layout_out) {
    const char *v = cfg_value("XC2_PROMPTS");
    int south = PAD_LABEL_NONE, layout = PAD_LAYOUT_XBOX;
    int pad = input_pad_identity(&south, &layout);
    if (!pad) layout = input_pad_layout_pick(cfg_value("XC2_PAD_LAYOUT"), 0);
    *layout_out = layout;
    *kit = NULL;
    const char *kind = v;
    *why = "prompts = ";
    if (!strcmp(v, "auto")) {
        kind = !pad ? "keyboard" : south == PAD_LABEL_CROSS ? "playstation" : south == PAD_LABEL_B ? "switch" : "xbox";
        *why = !pad ? "no gamepad" : south == PAD_LABEL_CROSS ? "a PlayStation gamepad"
                                   : south == PAD_LABEL_B     ? "a Nintendo gamepad" : "an Xbox or other gamepad";
    }
    if (!strcmp(kind, "switch")) return NULL;
    if (!strcmp(kind, "keyboard")) return "keyboard";
    if (!strcmp(kind, "xbox") || !strcmp(kind, "playstation")) *kit = kind;
    if (layout != PAD_LAYOUT_NINTENDO) return kind;
    return !strcmp(kind, "playstation") ? "playstation_nintendo" : "xbox_nintendo";
}

// The folder of xc2.exe with its separator; 0 when the host cannot say.
static int exe_dir(char *base, size_t cap) {
    if (!plat_exe_path(base, cap)) return 0;
    char *sep = plat_last_sep(base);
    if (sep) sep[1] = 0;
    else strcpy(base, "./");
    return 1;
}

static void init(void *arg) {
    (void)arg;
    const char *why = NULL, *kit = NULL;
    int layout = PAD_LAYOUT_XBOX;
    const char *set = pick(&why, &kit, &layout);
    const char *v = cfg_value("XC2_PROMPTS");
    if (!set) {
        rt_log("prompts: the game's own (%s%s)", why, !strcmp(why, "prompts = ") ? v : "");
        return;
    }
    char base[1100];
    if (!exe_dir(base, sizeof base)) return;
    char path[1200];
    snprintf(path, sizeof path, "%sprompts/manifest.tsv", base);
    uint64_t size = 0;
    char *m = (char *)plat_file_read(path, &size);
    if (!m) {
        rt_log("prompts: no %s (the setup writes it with tools/xc2_prompts.py); the game's own prompts", path);
        return;
    }
    // manifest lines: set, path, size, SHA-256, tab-separated
    char *text = malloc(size + 1);
    if (!text) rt_fatal("prompts manifest");
    memcpy(text, m, size);
    text[size] = 0;
    free(m);
    snprintf(dir, sizeof dir, "%sprompts/%s", base, set);
    snprintf(set_dir, sizeof set_dir, "%s", dir);
    snprintf(text_dir, sizeof text_dir, "%sprompts/text", base);
    if (!strcmp(set, "keyboard")) {   // the setup drew the default keys: other bind_ lines draw the set again
        char prompts_dir[1200], bound[1200];
        snprintf(prompts_dir, sizeof prompts_dir, "%sprompts", base);
        snprintf(bound, sizeof bound, "%sprompts/%s", base, BOUND_SET);
        if (prompts_keys_draw(prompts_dir, bound)) {
            snprintf(dir, sizeof dir, "%s", bound);
            rt_log("prompts: keyboard drawn for the keys bound");
        }
    } else if (kit) {   // the setup drew each layout's default buttons: other bind_ lines draw the set again
        char prompts_dir[1200], bound[1200];
        snprintf(prompts_dir, sizeof prompts_dir, "%sprompts", base);
        snprintf(bound, sizeof bound, "%sprompts/%s%s", base, kit, BOUND_SUFFIX);
        if (prompts_pad_draw(prompts_dir, kit, layout, bound)) {
            snprintf(dir, sizeof dir, "%s", bound);
            rt_log("prompts: %s drawn for the controller buttons bound", kit);
        }
    }
    for (char *line = text, *next; *line && nfiles < MAX_FILES; line = next) {
        next = line + strcspn(line, "\r\n");
        if (*next) *next++ = 0;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        const char *from = !strcmp(line, set) ? dir : !strcmp(line, "text") ? text_dir : NULL;
        if (!from) continue;
        tab[1 + strcspn(tab + 1, "\t")] = 0;
        files[nfiles].path = strdup(tab + 1);
        files[nfiles].dir = from;
        if (!files[nfiles].path) rt_fatal("prompts manifest");
        nfiles++;
    }
    free(text);
    rt_log("prompts: %s (%s%s), %d files in %s", set, why, !strcmp(why, "prompts = ") ? v : "", nfiles, dir);
}

int prompts_possible(void) {
    if (!strcmp(cfg_value("XC2_PROMPTS"), "switch")) return 0;
    char base[1100], path[1200];
    if (!exe_dir(base, sizeof base)) return 0;
    snprintf(path, sizeof path, "%sprompts/manifest.tsv", base);
    return plat_fs_kind(path) == PLAT_FS_FILE;
}

// Every path of the manifest, of any set (prompts_listed).
static PlatOnce listed_once = PLAT_ONCE_INIT;
static char *listed[MAX_FILES * 8];
static int nlisted;

static void list_init(void *arg) {
    (void)arg;
    char base[1100], path[1200];
    if (!prompts_possible() || !exe_dir(base, sizeof base)) return;
    snprintf(path, sizeof path, "%sprompts/manifest.tsv", base);
    uint64_t size = 0;
    char *m = (char *)plat_file_read(path, &size);
    if (!m) return;
    char *text = malloc(size + 1);
    if (!text) rt_fatal("prompts manifest");
    memcpy(text, m, size);
    text[size] = 0;
    free(m);
    for (char *line = text, *next; *line && nlisted < (int)(sizeof listed / sizeof *listed); line = next) {
        next = line + strcspn(line, "\r\n");
        if (*next) *next++ = 0;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        tab[1 + strcspn(tab + 1, "\t")] = 0;
        int seen = 0;   // the sets list the same paths
        for (int i = 0; i < nlisted && !seen; i++) seen = !strcmp(listed[i], tab + 1);
        if (seen) continue;
        if (!(listed[nlisted] = strdup(tab + 1))) rt_fatal("prompts manifest");
        nlisted++;
    }
    free(text);
}

int prompts_listed(const char *rel) {
    plat_once(&listed_once, list_init, NULL);
    if (!rel) return 0;
    while (*rel == '/') rel++;
    for (int i = 0; i < nlisted; i++)
        if (!strcmp(listed[i], rel)) return 1;
    return 0;
}

int prompts_file(const char *rel, char *out, size_t cap) {
    plat_once(&once, init, NULL);
    if (!rel) return 0;
    while (*rel == '/') rel++;
    for (int i = 0; i < nfiles; i++)
        if (!strcmp(files[i].path, rel)) {
            int n = snprintf(out, cap, "%s/%s", files[i].dir, rel);
            if (n > 0 && (size_t)n < cap && plat_fs_kind(out) == PLAT_FS_FILE) return 1;
            if (files[i].dir != dir || !strcmp(dir, set_dir)) return 0;
            // a set redrawn for the bindings holds what it redraws; the rest is the setup's
            n = snprintf(out, cap, "%s/%s", set_dir, rel);
            return n > 0 && (size_t)n < cap && plat_fs_kind(out) == PLAT_FS_FILE;
        }
    return 0;
}

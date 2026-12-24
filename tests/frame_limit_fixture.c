// Actual limiter and guest timing stores, with synthetic configuration and monitor reports.
#include <stdarg.h>
#include "../runtime/frame_rate.c"
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif
static const char *setting, *legacy;
static double refresh;
static unsigned revision;
static int patch_on, movie;
const char *cfg_get(const char *name) {
    if (!strcmp(name, "XC2_FPS_LIMIT")) return setting;
    if (!strcmp(name, "XC2_FPS60")) return legacy;
    return NULL;
}
unsigned cfg_version(void) { return revision; }
double gfx_window_refresh_hz(void) { return refresh; }
int rt_patch_set(const char *name) { return !strcmp(name, "fps60") ? 1 : -1; }
void rt_patch_switch(int set, int on) { if (set == 1) patch_on = on; }
void rt_log(const char *format, ...) { (void)format; }
int movie_playing(void) { return movie; }
int plat_mem_read(uint64_t a, void *out, size_t n) { (void)a; memset(out, 0, n); return 1; }
static float word(int n) { uint32_t bits = atomic_load(&xc2_words[n]); float f; memcpy(&f, &bits, 4); return f; }
static void snapshot(const char *name) {
    uint64_t cap = frame_step_cap_ns();
    printf("\"%s\":{\"cap_ns\":%llu,\"overlay_hz\":%.9g,\"patch_on\":%d",
           name, (unsigned long long)cap, frame_step_limit_hz(), patch_on);
    if (xc2_words) printf(",\"period\":%.9g,\"wait\":%.9g,\"ratio\":%.9g", word(0), word(2), word(3));
    putchar('}');
}
int main(int argc, char **argv) {
    if (argc != 6) return 2;
    setting = strcmp(argv[1], "default") ? argv[1] : NULL;
    legacy = !strcmp(argv[1], "legacy") ? "0" : NULL;
    if (legacy) setting = NULL;
    refresh = strtod(argv[2], NULL);
    _Atomic uint32_t words[64] = {0};
    if (atoi(argv[4])) xc2_words = words;
    xc2_game = 1;
    movie = atoi(argv[5]);
    if (movie) {
        uintptr_t addr = (RT_MAIN_BASE + 0xb75c40) & ~0xffffull;
#ifdef _WIN32
        if (!VirtualAlloc((void *)addr, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) return 3;
#else
        if (mmap((void *)addr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                 -1, 0) == MAP_FAILED) return 3;
#endif
    }
    putchar('{');
    snapshot("initial");
    refresh = strtod(argv[3], NULL);   // monitor move without a configuration change
    putchar(',');
    snapshot("moved");
    setting = "90";
    revision++;
    putchar(',');
    snapshot("live_fixed");
    puts("}");
    return 0;
}

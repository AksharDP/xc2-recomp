// Exercise device selection and the draw-side gate without opening a Vulkan device.
#include <assert.h>
#include "../runtime/vk_memory.c"

unsigned rt_trace;
static int enable, capture, host_import = 1;
static const char *mode;

void rt_log(const char *fmt, ...) { (void)fmt; }
void plat_mem_info(float *used, float *total, float *proc) { *used = *proc = 0; *total = 4096; }
int rt_knob(const char *name, const char *def) { (void)name; return atoi(def); }
const char *cfg_value(const char *key) {
    assert(!strcmp(key, "XC2_MEMORY"));
    return mode;
}
const char *cfg_get(const char *key) {
    if (!strcmp(key, "XC2_SHADOW") || !strcmp(key, "XC2_SHADOW_CAPTURE")) return capture ? "1" : "0";
    return NULL;
}
int cfg_bool(const char *key) {
    assert(!strcmp(key, "XC2_PERF_CENSUS"));
    return enable;
}

static void check(int expected) {
    mirror_mode(0, host_import, 0x8086, 0);
    assert(vk_mem_census_on == expected);
    PoolRec pool = {0};
    VkMemSpan span = {.pool = &pool};
    VK_MEM_BOUND(span);
    assert(pool.bufbound == expected);
}

int main(void) {
    mode = "import";
    enable = 1;
    check(0);
    rt_trace = RT_TRACE_PERF;
    check(1);
    enable = 0;
    check(0);
    assert(rt_trace == RT_TRACE_PERF && !vk_mirror_on);
    enable = 1;
    mode = "mirror";
    check(0);
    assert(vk_mirror_on);
    enable = 0;
    mode = "verify";
    check(0);
    assert(vk_mirror_on && mirror_verify);
    mode = "import";
    host_import = 0;
    capture = 1;
    check(0);
    assert(shadow_is_on() && shadow_cap);
    enable = 1;
    check(0);
    assert(shadow_is_on() && shadow_cap);
    capture = 0;
    check(1);
    assert(shadow_is_on() && !shadow_cap);
    enable = 0;
    check(0);
    assert(shadow_is_on() && !shadow_cap);
    return 0;
}

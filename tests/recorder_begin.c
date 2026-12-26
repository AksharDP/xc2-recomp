// Link with runtime/vk_rec.c, the host platform and Vulkan. No device or game files required.
// Run once per process with XC2_VK_RECORDER and XC2_REC_END each set to 0 or 1.
// Linux with VMA on the include path:
// clang -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -Iruntime tests/recorder_begin.c
//     runtime/vk_rec.c runtime/platform/{linux,common}.c -pthread -lvulkan -lm -o /tmp/recorder_begin
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "platform/platform.h"
#include "vk.h"

// No device initialization runs in this standalone recorder fixture.
VkApiDispatch vk_api;

VkCaps vk_caps;
unsigned rt_trace;
const char *cfg_get(const char *name) { return getenv(name); }
int rt_ab(void) { return 0; }
int rt_knob(const char *name, const char *def) {
    assert(!strcmp(name, "VK_RECORDER") || !strcmp(name, "REC_END"));
    const char *v = getenv(!strcmp(name, "VK_RECORDER") ? "XC2_VK_RECORDER" : "XC2_REC_END");
    return atoi(v ? v : def);
}
void rt_log(const char *fmt, ...) { (void)fmt; }
void rt_fatal(const char *fmt, ...) { (void)fmt; abort(); }
// vk_rec.c reports a failed queue submission through this; the test never submits.
void vk_device_fault_report(VkResult r) { (void)r; abort(); }

static uint32_t producer;
static int worker, early, end, step;
static uint64_t serial;
static VkCommandBuffer part;

static void check(VkCommandBuffer cb, int expected, int on_worker) {
    assert(cb == part && step == expected);
    assert((plat_thread_id() != producer) == on_worker);
    step++;
}

VKAPI_ATTR VkResult VKAPI_CALL vkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *info) {
    check(cb, 0, worker && early);
    assert(info->flags == VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
    return VK_SUCCESS;
}
void vk_crumb(VkCommandBuffer cb, int kind, uint64_t n) {
    assert(n == serial);
    if (kind == VK_CRUMB_SUBMIT) check(cb, 1, worker && early);
    else {
        assert(kind == VK_CRUMB_SUBMIT_END);
        check(cb, 3, worker && end);
    }
}
#undef vkCmdResetQueryPool
VKAPI_ATTR void VKAPI_CALL vkCmdResetQueryPool(VkCommandBuffer cb, VkQueryPool pool, uint32_t first, uint32_t count) {
    assert(!pool && first == 0 && count == 2);
    check(cb, 2, worker && early);
}
VKAPI_ATTR VkResult VKAPI_CALL vkEndCommandBuffer(VkCommandBuffer cb) {
    check(cb, 4, worker && end);
    return VK_SUCCESS;
}

int main(void) {
    producer = plat_thread_id();
    worker = rt_knob("VK_RECORDER", "1");
    end = rt_knob("REC_END", "1");
    for (serial = 1; serial <= 4096; serial++) {
        step = 0;
        early = serial & 1;
        part = (VkCommandBuffer)(uintptr_t)serial;
        if (early) rec_begin(part);
        rec_begin_cb(part, serial);
        rc_vkCmdResetQueryPool(part, VK_NULL_HANDLE, 0, 2);
        if (!early) rec_begin(part);
        if (!rec_end_cb(part, VK_CRUMB_SUBMIT_END, serial)) vkEndCommandBuffer(part);
        assert(step == 5);
    }
    return 0;
}

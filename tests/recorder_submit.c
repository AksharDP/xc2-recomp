// Link with runtime/vk_rec.c, the host platform and Vulkan. No device or game files required.
// Run with XC2_REC_ASYNC and XC2_VK_RECORDER each set to 0 or 1. Set TEST_DEVICE_LOST=1
// to require the fault report and fatal path (exit 42). Run each case under a timeout.
// Linux with VMA on the include path:
// clang -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -Iruntime tests/recorder_submit.c
//     runtime/vk_rec.c runtime/platform/{linux,common}.c -pthread -lvulkan -lm -o /tmp/recorder_submit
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
static int async, worker, fail, reported;
static uint32_t producer;
static uint64_t submitted;
static PlatEvent entered, resume;

const char *cfg_get(const char *name) { return getenv(name); }
int rt_ab(void) { return 0; }
int rt_knob(const char *name, const char *def) {
    if (!strcmp(name, "VK_RECORDER")) return worker;
    if (!strcmp(name, "REC_ASYNC")) return async;
    return atoi(def);
}
void rt_log(const char *fmt, ...) { (void)fmt; }
void vk_crumb(VkCommandBuffer cb, int kind, uint64_t n) { abort(); }
void vk_device_fault_report(VkResult r) { assert(fail && r == VK_ERROR_DEVICE_LOST); reported = 1; }
void rt_fatal(const char *fmt, ...) {
    if (reported && strstr(fmt, "vkQueueSubmit2")) _Exit(42);
    abort();
}

VKAPI_ATTR VkResult VKAPI_CALL vkEndCommandBuffer(VkCommandBuffer cb) { return VK_SUCCESS; }

static VKAPI_ATTR VkResult VKAPI_CALL mock_submit(VkQueue q, uint32_t count, const VkSubmitInfo2 *s, VkFence fence) {
    uint64_t i = submitted + 1;
    int nested = i % 7 == 0;
    int on_worker = async && worker && !nested;
    assert((producer != plat_thread_id()) == on_worker);
    assert(q == (VkQueue)1 && count == 1 && !fence && !s->waitSemaphoreInfoCount);
    unsigned n = 0;
    if (i & 1) assert(s->pCommandBufferInfos[n++].commandBuffer == (VkCommandBuffer)(uintptr_t)(i + 10000));
    if (i & 2) assert(s->pCommandBufferInfos[n++].commandBuffer == (VkCommandBuffer)(uintptr_t)i);
    assert(s->commandBufferInfoCount == n);
    if ((i & 2) && (i & 4)) assert(!s->signalSemaphoreInfoCount);
    else {
        assert(s->signalSemaphoreInfoCount == 1);
        assert(s->pSignalSemaphoreInfos->semaphore == (VkSemaphore)2);
        assert(s->pSignalSemaphoreInfos->value == i);
        assert(s->pSignalSemaphoreInfos->stageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    }
    if (fail) return VK_ERROR_DEVICE_LOST;
    if (i == 1 && on_worker) {
        plat_event_set(&entered);
        plat_event_wait(&resume);
    }
    vk_queue_lock();   // nested queue entry on either thread
    submitted = i;
    vk_queue_unlock();
    return VK_SUCCESS;
}

int main(void) {
    vk_api.QueueSubmit2 = mock_submit;
    worker = getenv("XC2_VK_RECORDER") && atoi(getenv("XC2_VK_RECORDER"));
    async = getenv("XC2_REC_ASYNC") && atoi(getenv("XC2_REC_ASYNC"));
    fail = getenv("TEST_DEVICE_LOST") && atoi(getenv("TEST_DEVICE_LOST"));
    producer = plat_thread_id();
    plat_event_init(&entered, 0, 0);
    plat_event_init(&resume, 0, 0);
    for (uintptr_t i = 1; i <= 4096; i++) {
        VkCommandBuffer cb = (VkCommandBuffer)i;
        rec_begin(cb);
        int owned = rec_end_cb(cb, 0, 0);
        assert(owned == worker);
        if (i % 7 == 0) vk_queue_lock();
        rec_submit((VkQueue)1, i & 1 ? (VkCommandBuffer)(i + 10000) : NULL, i & 2 ? cb : NULL,
                   (i & 2) && (i & 4) ? VK_NULL_HANDLE : (VkSemaphore)2, i, owned);
        if (i % 7 == 0) vk_queue_unlock();
        if (!fail && i == 1 && async && worker) {
            plat_event_wait(&entered);   // replay returned before the driver completed
            plat_event_set(&resume);
        }
        if (i % 3 || i == 4096) {
            vk_queue_lock();   // stand in for a present, upload or device wait
            assert(submitted == i);
            vk_queue_unlock();
        }
    }
    rec_drain();
    return 0;
}

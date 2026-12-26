// Production mode picker with deterministic Vulkan enumeration results; no device/surface is created.
#include <stdarg.h>
#include "../runtime/gfx_present.c"
static const char *scenario, *requested;
static unsigned count_calls, fill_calls;
const char *cfg_value(const char *name) { (void)name; return requested; }
void rt_log(const char *format, ...) { (void)format; }
VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfacePresentModesKHR(
    VkPhysicalDevice pd, VkSurfaceKHR surface, uint32_t *n, VkPresentModeKHR *m) {
    (void)pd; (void)surface;
    if (!m) {
        count_calls++;
        if (!strcmp(scenario, "count_error")) { *n = 999; return VK_ERROR_SURFACE_LOST_KHR; }
        *n = !strcmp(scenario, "large") ? 32 : !strcmp(scenario, "empty") ? 0 : 2;
        return VK_SUCCESS;
    }
    fill_calls++;
    if (!strcmp(scenario, "fill_error")) {
        // Even if an error leaves a plausible mode in the buffer, it is not valid enumeration data.
        if (*n) m[0] = VK_PRESENT_MODE_MAILBOX_KHR;
        *n = 1;
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    uint32_t needed = !strcmp(scenario, "large") ? 32 : 2;
    uint32_t written = *n < needed ? *n : needed;
    for (uint32_t i = 0; i < written; i++) m[i] = VK_PRESENT_MODE_FIFO_KHR;
    if (written == needed && !strcmp(scenario, "fifo_relaxed")) m[written - 1] = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
    else if (written == needed && strcmp(scenario, "unsupported")) m[written - 1] = VK_PRESENT_MODE_MAILBOX_KHR;
    *n = written;
    if (!strcmp(scenario, "changing") && fill_calls == 1) return VK_INCOMPLETE;
    if (!strcmp(scenario, "unstable")) return VK_INCOMPLETE;
    return written < needed ? VK_INCOMPLETE : VK_SUCCESS;
}
static int resize_during_build(void) {
    gfx_window_mark_dirty();
    return 1;
}
static int build_ok(void) { return 1; }
static int build_failed(void) { return 0; }

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    scenario = argv[1]; requested = argv[2];
    if (!strcmp(scenario, "resize")) {
        gfx_window_mark_dirty();
        if (!refresh_swapchain(resize_during_build) || !g_dirty) return 8;
        if (refresh_swapchain(build_failed) || !g_dirty) return 9;
        if (!refresh_swapchain(build_ok) || g_dirty) return 10;
        puts("{\"retry\":true}");
        return 0;
    }
    if (!strcmp(scenario, "failed_switch")) {
        record_present_mode(VK_ERROR_INITIALIZATION_FAILED, VK_PRESENT_MODE_FIFO_KHR, VK_NULL_HANDLE);
        if (*gfx_window_present_mode()) return 3;
        record_present_mode(VK_SUCCESS, VK_PRESENT_MODE_IMMEDIATE_KHR, VK_NULL_HANDLE);
        scenario = "fifo_relaxed";
        VkPresentModeKHR candidate = pick_present_mode(VK_NULL_HANDLE);
        if (candidate != VK_PRESENT_MODE_FIFO_RELAXED_KHR || strcmp(gfx_window_present_mode(), "immediate")) return 4;
        record_present_mode(VK_ERROR_INITIALIZATION_FAILED, candidate, (VkSwapchainKHR)(uintptr_t)1);
        if (strcmp(gfx_window_present_mode(), "immediate")) return 5;
        record_present_mode(VK_ERROR_INITIALIZATION_FAILED, candidate, VK_NULL_HANDLE);
        if (*gfx_window_present_mode()) return 6;
        record_present_mode(VK_SUCCESS, candidate, VK_NULL_HANDLE);
        printf("{\"name\":\"%s\"}\n", gfx_window_present_mode());
        return 0;
    }
    VkPresentModeKHR got = pick_present_mode(VK_NULL_HANDLE);
    if (*gfx_window_present_mode()) return 7;
    record_present_mode(VK_SUCCESS, got, VK_NULL_HANDLE);
    printf("{\"mode\":%d,\"name\":\"%s\",\"counts\":%u,\"fills\":%u}\n",
           got, gfx_window_present_mode(), count_calls, fill_calls);
}

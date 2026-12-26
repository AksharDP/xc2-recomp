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
static unsigned semaphores, views, swapchains;
VKAPI_ATTR void VKAPI_CALL vkDestroySemaphore(VkDevice d, VkSemaphore sem, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if (sem) semaphores++;
}
VKAPI_ATTR void VKAPI_CALL vkDestroyImageView(VkDevice d, VkImageView view, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if (view) views++;
}
VKAPI_ATTR void VKAPI_CALL vkDestroySwapchainKHR(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if ((uintptr_t)sc == 1 && semaphores == 2 && views == 1) swapchains++;
    else abort();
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
        finish_swapchain_replacement(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_ERROR_INITIALIZATION_FAILED, VK_PRESENT_MODE_FIFO_KHR);
        if (*gfx_window_present_mode()) return 3;
        record_present_mode(VK_SUCCESS, VK_PRESENT_MODE_IMMEDIATE_KHR);
        scenario = "fifo_relaxed";
        VkPresentModeKHR candidate = pick_present_mode(VK_NULL_HANDLE);
        if (candidate != VK_PRESENT_MODE_FIFO_RELAXED_KHR || strcmp(gfx_window_present_mode(), "immediate")) return 4;
        VkSwapchainKHR old = (VkSwapchainKHR)(uintptr_t)1;
        g_sc = old;
        g_sc_n = 2;
        g_render_done[0] = (VkSemaphore)(uintptr_t)2;
        g_render_done[1] = (VkSemaphore)(uintptr_t)3;
        g_sc_view[0] = (VkImageView)(uintptr_t)4;
        finish_swapchain_replacement(VK_NULL_HANDLE, old, VK_ERROR_OUT_OF_DATE_KHR, candidate);
        if (g_sc || g_sc_n || g_sc_view[0] || *gfx_window_present_mode() || swapchains != 1) return 5;
        VkSwapchainKHR next = (VkSwapchainKHR)(uintptr_t)5;
        g_sc = next;
        finish_swapchain_replacement(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_SUCCESS, candidate);
        if (g_sc != next || swapchains != 1 || semaphores != 2 || views != 1) return 6;
        printf("{\"name\":\"%s\"}\n", gfx_window_present_mode());
        return 0;
    }
    VkPresentModeKHR got = pick_present_mode(VK_NULL_HANDLE);
    if (*gfx_window_present_mode()) return 7;
    record_present_mode(VK_SUCCESS, got);
    printf("{\"mode\":%d,\"name\":\"%s\",\"counts\":%u,\"fills\":%u}\n",
           got, gfx_window_present_mode(), count_calls, fill_calls);
}

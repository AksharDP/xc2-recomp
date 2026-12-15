// Production mode picker with deterministic Vulkan enumeration results; no device/surface is created.
#include <stdio.h>
#include "../runtime/gfx_present_mode.h"
static const char *scenario;
static unsigned count_calls, fill_calls;
void rt_log(const char *format, ...) { (void)format; }
VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfacePresentModesKHR(
    VkPhysicalDevice pd, VkSurfaceKHR surface, uint32_t *n, VkPresentModeKHR *m) {
    (void)pd; (void)surface;
    int immediate = !strcmp(scenario, "immediate_first") || !strcmp(scenario, "immediate_last");
    uint32_t needed = !strcmp(scenario, "large") ? 32 : immediate ? 3 : 2;
    if (!m) {
        count_calls++;
        if (!strcmp(scenario, "count_error")) { *n = 999; return VK_ERROR_SURFACE_LOST_KHR; }
        *n = !strcmp(scenario, "empty") ? 0 : needed;
        return VK_SUCCESS;
    }
    fill_calls++;
    if (!strcmp(scenario, "fill_error")) {
        // Even if an error leaves a plausible mode in the buffer, it is not valid enumeration data.
        if (*n) m[0] = VK_PRESENT_MODE_MAILBOX_KHR;
        *n = 1;
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    uint32_t written = *n < needed ? *n : needed;
    for (uint32_t i = 0; i < written; i++) m[i] = VK_PRESENT_MODE_FIFO_KHR;
    if (written == needed && strcmp(scenario, "unsupported")) m[written - 1] = VK_PRESENT_MODE_MAILBOX_KHR;
    if (written == needed && immediate) {
        int first = !strcmp(scenario, "immediate_first");
        m[first ? 1 : 2] = VK_PRESENT_MODE_IMMEDIATE_KHR;
        m[first ? 2 : 1] = VK_PRESENT_MODE_MAILBOX_KHR;
    }
    *n = written;
    if (!strcmp(scenario, "changing") && fill_calls == 1) return VK_INCOMPLETE;
    if (!strcmp(scenario, "unstable")) return VK_INCOMPLETE;
    return written < needed ? VK_INCOMPLETE : VK_SUCCESS;
}
int main(int argc, char **argv) {
    if (argc != 3 && argc != 4) return 2;
    scenario = argv[1];
    VkPresentModeKHR got = gfx_pick_present_mode(VK_NULL_HANDLE, VK_NULL_HANDLE, argv[2],
                                               argc == 4 && !strcmp(argv[3], "dlssg"));
    printf("{\"mode\":%d,\"name\":\"%s\",\"counts\":%u,\"fills\":%u}\n",
           got, gfx_present_mode_name(got), count_calls, fill_calls);
}

#pragma once
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include "host.h"

// Use only complete results and bound retries if the list changes between querying its size and filling it.
static inline VkPresentModeKHR gfx_pick_present_mode(VkPhysicalDevice pd, VkSurfaceKHR surface, const char *e, int sl_fg) {
    VkPresentModeKHR want = !strcmp(e, "mailbox") ? VK_PRESENT_MODE_MAILBOX_KHR
                          : !strcmp(e, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    VkPresentModeKHR got = VK_PRESENT_MODE_FIFO_KHR;
    int complete = 0;
    VkResult query = VK_SUCCESS;
    for (int attempt = 0; attempt < 3; attempt++) {
        uint32_t n = 0;
        query = vkGetPhysicalDeviceSurfacePresentModesKHR(pd, surface, &n, NULL);
        if (query != VK_SUCCESS || !n || n > 1024) break;
        uint32_t capacity = n;
        VkPresentModeKHR local[16], *m = n <= 16 ? local : malloc((size_t)n * sizeof *m);
        if (!m) { query = VK_ERROR_OUT_OF_HOST_MEMORY; break; }
        query = vkGetPhysicalDeviceSurfacePresentModesKHR(pd, surface, &n, m);
        if (query == VK_SUCCESS && n <= capacity) {
            // DLSS-G handles pacing. Prefer immediate presentation and fall back to mailbox when available.
            for (uint32_t i = 0; i < n; i++) {
                if (!sl_fg) {
                    if (m[i] == want) got = want;
                } else if (m[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) {
                    got = m[i];
                    break;
                } else if (m[i] == VK_PRESENT_MODE_MAILBOX_KHR) got = m[i];
            }
            complete = 1;
        }
        if (m != local) free(m);
        if (complete || query != VK_INCOMPLETE) break;
    }
    if (!complete) rt_log("gfx: no complete present mode list (%d); using FIFO", (int)query);
    return got;
}

static inline const char *gfx_present_mode_name(VkPresentModeKHR mode) {
    return mode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : mode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate" : "fifo";
}

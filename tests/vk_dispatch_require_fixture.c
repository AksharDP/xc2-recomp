#include <assert.h>
#include "vk_require.h"

static int omitted;
static VKAPI_ATTR void VKAPI_CALL props(VkPhysicalDevice pd, VkPhysicalDeviceProperties *p) {
    (void)pd;
    p->apiVersion = VK_API_VERSION_1_3;
}

static VKAPI_ATTR VkResult VKAPI_CALL extensions(VkPhysicalDevice pd, const char *layer, uint32_t *count,
                                                 VkExtensionProperties *out) {
    (void)pd;
    (void)layer;
    uint32_t n = 0;
    for (int i = 0; i < VK_REQUIRE_EXT_COUNT; i++) {
        if (out) strcpy(out[n].extensionName, vk_require_ext[i]);
        n++;
    }
    for (int i = 0; i < 4; i++) {
        if (i == omitted) continue;
        if (out) strcpy(out[n].extensionName, vk_dispatch_ext[i]);
        n++;
    }
    *count = n;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL queues(VkPhysicalDevice pd, uint32_t *count, VkQueueFamilyProperties *out) {
    (void)pd;
    *count = 1;
    if (out) out->queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
}

static VKAPI_ATTR void VKAPI_CALL features(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2 *p) {
    (void)pd;
    p->features.shaderStorageImageWriteWithoutFormat = p->features.shaderInt64 = VK_TRUE;
    p->features.samplerAnisotropy = p->features.independentBlend = VK_TRUE;
    p->features.geometryShader = p->features.textureCompressionBC = VK_TRUE;
    VkPhysicalDeviceVulkan12Features *a = p->pNext;
    VkPhysicalDeviceVulkan13Features *b = a->pNext;
    a->timelineSemaphore = b->dynamicRendering = b->synchronization2 = VK_TRUE;
    VkBaseOutStructure *next = b->pNext;
    if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT) {
        VkPhysicalDeviceExtendedDynamicStateFeaturesEXT *eds = (void *)next;
        VkPhysicalDeviceExtendedDynamicState2FeaturesEXT *eds2 = eds->pNext;
        assert(eds2->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT);
        eds->extendedDynamicState = omitted != 4;
        eds2->extendedDynamicState2 = omitted != 5;
        next = eds2->pNext;
    }
    assert(next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT);
    ((VkPhysicalDeviceDepthClipControlFeaturesEXT *)next)->depthClipControl = VK_TRUE;
}

int main(void) {
    VkRequireProcs procs = {props, extensions, features, queues};
    VkRequireResult result;
    for (omitted = -1; omitted < 6; omitted++) {
        vk_require_check(&procs, VK_NULL_HANDLE, &result);
        assert(result.usable);
        vk_require_check_mode(&procs, VK_NULL_HANDLE, &result, 1);
        assert(result.usable == (omitted == -1));
        if (omitted < 0) continue;
        assert(result.n_missing == 1);
        const char *expected = omitted < 4 ? vk_dispatch_ext[omitted] :
                               omitted == 4 ? "extendedDynamicState" : "extendedDynamicState2";
        assert(!strcmp(result.missing[0], expected));
    }
    return 0;
}

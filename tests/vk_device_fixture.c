// Include the actual device creation path; all Vulkan/VMA services below are CPU mocks.
#include <assert.h>
#include <stdarg.h>
#include "../runtime/vk_device.c"

VkApiDispatch vk_api;
unsigned rt_trace;
static int missing_extension = -1, missing_feature = -1;
static int created, allocated, proc_count, queried;
static int extension_path;
static const char *const commands[] = {
    "vkCmdBeginRendering", "vkCmdEndRendering", "vkCmdPipelineBarrier2", "vkCmdWriteTimestamp2",
    "vkCmdBindVertexBuffers2", "vkQueueSubmit2", "vkCmdSetCullMode", "vkCmdSetFrontFace",
    "vkCmdSetPrimitiveTopology", "vkCmdSetViewportWithCount", "vkCmdSetScissorWithCount",
    "vkCmdSetDepthTestEnable", "vkCmdSetDepthWriteEnable", "vkCmdSetDepthCompareOp",
    "vkCmdSetStencilTestEnable", "vkCmdSetStencilOp", "vkCmdSetDepthBiasEnable",
    "vkCmdSetRasterizerDiscardEnable", "vkCmdSetPrimitiveRestartEnable"};

_Noreturn void fixture_unexpected(void) {
    fputs("unexpected external service\n", stderr);
    exit(91);
}
void rt_log(const char *format, ...) { (void)format; }
_Noreturn void rt_fatal(const char *format, ...) { (void)format; fixture_unexpected(); }
static int override_block;
const char *cfg_get(const char *name) {
    return override_block && !strcmp(name, "XC2_VMA_BLOCK_MIB") ? "64" : NULL;
}
int cfg_bool(const char *name) { (void)name; return 0; }
static int compact;
int cfg_compact(void) { return compact; }
int vk_fsr3_libraries(void) { return 0; }
void vk_caps_driver(VkPhysicalDevice pd) { (void)pd; }
void vk_caps_features(VkPhysicalDeviceFeatures *features) { (void)features; }
void vk_caps_init(VkCtx *ctx) { assert(ctx == &g_vk); }
int vk_caps_gpl(const VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT *f,
                const VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT *p) {
    (void)f; (void)p; fixture_unexpected();
}
void vk_crumbs_init(VkCtx *ctx) { assert(ctx == &g_vk); }
const VmaDeviceMemoryCallbacks *vk_headroom_callbacks(void) { return NULL; }

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateDeviceExtensionProperties(VkPhysicalDevice pd, const char *layer,
                                                                   uint32_t *count, VkExtensionProperties *out) {
    (void)pd; (void)layer;
    const char *names[7];
    unsigned n = 0;
    for (int i = 0; i < VK_REQUIRE_EXT_COUNT; i++) names[n++] = vk_require_ext[i];
    for (int i = 0; i < VK_REQUIRE_PATH_EXT_COUNT; i++)
        if (i != missing_extension) names[n++] = vk_require_path_ext[i];
    if (out) {
        assert(*count >= n);
        for (unsigned i = 0; i < n; i++) {
            memset(&out[i], 0, sizeof out[i]);
            strcpy(out[i].extensionName, names[i]);
        }
    }
    *count = n;
    return VK_SUCCESS;
}
// Validate the real pNext traversal at both query and vkCreateDevice, rather than
// inspecting source text or constructing a substitute chain in the fixture.
static void check_chain(const VkPhysicalDeviceFeatures2 *f2) {
    unsigned seen = 0;
    assert(f2->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
    for (const VkBaseInStructure *s = f2->pNext; s; s = s->pNext) {
        unsigned bit = 0;
        switch (s->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES: bit = 1; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: bit = 2; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES:
            assert(!extension_path); bit = 4; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR:
            assert(extension_path); bit = 8; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR:
            assert(extension_path); bit = 16; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT: bit = 32; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT: bit = 64; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT: bit = 128; break;
        default: assert(!"unexpected feature structure");
        }
        assert(!(seen & bit));
        seen |= bit;
    }
    assert(seen == (extension_path ? (1|2|8|16|32|64|128) : (1|2|4|32|64|128)));
}
VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFeatures2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2 *f2) {
    (void)pd;
    queried++;
    check_chain(f2);
    f2->features.shaderStorageImageWriteWithoutFormat = 1;
    f2->features.shaderInt64 = 1;
    f2->features.samplerAnisotropy = 1;
    f2->features.independentBlend = 1;
    f2->features.geometryShader = 1;
    f2->features.textureCompressionBC = 1;
    for (VkBaseOutStructure *s = f2->pNext; s; s = s->pNext) {
        switch (s->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES:
            ((VkPhysicalDeviceVulkan12Features *)s)->timelineSemaphore = 1; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES:
            ((VkPhysicalDeviceVulkan13Features *)s)->dynamicRendering = missing_feature != 0;
            ((VkPhysicalDeviceVulkan13Features *)s)->synchronization2 = missing_feature != 1; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR:
            ((VkPhysicalDeviceDynamicRenderingFeaturesKHR *)s)->dynamicRendering = missing_feature != 0; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR:
            ((VkPhysicalDeviceSynchronization2FeaturesKHR *)s)->synchronization2 = missing_feature != 1; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT:
            ((VkPhysicalDeviceDepthClipControlFeaturesEXT *)s)->depthClipControl = 1; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT:
            ((VkPhysicalDeviceExtendedDynamicStateFeaturesEXT *)s)->extendedDynamicState = missing_feature != 2; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT:
            ((VkPhysicalDeviceExtendedDynamicState2FeaturesEXT *)s)->extendedDynamicState2 = missing_feature != 3; break;
        default: break;
        }
    }
}
VKAPI_ATTR VkResult VKAPI_CALL vkCreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo *info,
                                             const VkAllocationCallbacks *callbacks, VkDevice *device) {
    (void)pd; (void)callbacks;
    created++;
    check_chain(info->pNext);
    assert(missing_feature == -1);
    const FeatureChain *enabled = info->pNext;
    assert(enabled->f12.timelineSemaphore && enabled->clip.depthClipControl);
    assert(enabled->eds.extendedDynamicState && enabled->eds2.extendedDynamicState2);
    if (extension_path) assert(enabled->dr.dynamicRendering && enabled->sync.synchronization2);
    else assert(enabled->f13.dynamicRendering && enabled->f13.synchronization2);

    assert(info->enabledExtensionCount == (extension_path ? 7u : 5u));
    for (unsigned i = 0; i < info->enabledExtensionCount; i++)
        for (unsigned j = i + 1; j < info->enabledExtensionCount; j++)
            assert(strcmp(info->ppEnabledExtensionNames[i], info->ppEnabledExtensionNames[j]));
    for (int i = 0; i < 7; i++) {
        if (!extension_path && (i == 3 || i == 4)) continue;
        const char *name = i < 3 ? vk_require_ext[i] : vk_require_path_ext[i - 3];
        int found = 0;
        for (unsigned j = 0; j < info->enabledExtensionCount; j++)
            found |= !strcmp(name, info->ppEnabledExtensionNames[j]);
        assert(found);
    }
    *device = (VkDevice)(uintptr_t)42;
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL command_stub(void) { fixture_unexpected(); }
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char *name) {
    assert(device == (VkDevice)(uintptr_t)42 && proc_count < 19);
    char expected[96];
    const char *suffix = proc_count == 4 || proc_count >= 6 ? "EXT" : "KHR";
    snprintf(expected, sizeof expected, "%s%s", commands[proc_count++], extension_path ? suffix : "");
    assert(!strcmp(name, expected));
    return command_stub;
}
VKAPI_ATTR void VKAPI_CALL vkGetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue *queue) {
    (void)device; assert(family == 0 && index == 0); *queue = (VkQueue)(uintptr_t)43;
}
VkResult vmaCreateAllocator(const VmaAllocatorCreateInfo *info, VmaAllocator *allocator) {
    allocated++;
    assert(info->vulkanApiVersion == g_vk.api_version);
    assert(info->preferredLargeHeapBlockSize == (override_block ? 64ull << 20 : compact ? VK_COMPACT_BLOCK_BYTES : 0));
    *allocator = (VmaAllocator)(uintptr_t)44;
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL vkCreateSemaphore(VkDevice device, const VkSemaphoreCreateInfo *info,
                                                const VkAllocationCallbacks *callbacks, VkSemaphore *semaphore) {
    (void)device; (void)callbacks;
    const VkSemaphoreTypeCreateInfo *type = info->pNext;
    assert(type->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE);
    *semaphore = (VkSemaphore)(uintptr_t)45;
    return VK_SUCCESS;
}
static void reset(int extensions) {
    memset(&g_vk, 0, sizeof g_vk);
    memset(&vk_api, 0, sizeof vk_api);
    extension_path = extensions;
    g_vk.api_version = extensions ? VK_API_VERSION_1_2 : VK_API_VERSION_1_3;
    g_vk.instance_api_version = g_vk.api_version;
    // A newer physical API must not select core 1.3 features when effective API is 1.2.
    g_vk.props.apiVersion = VK_MAKE_API_VERSION(0, 1, 4, 0);
    g_vk.phys = (VkPhysicalDevice)(uintptr_t)41;
    g_vk.comp_family = UINT32_MAX;
    g_vk.gfx_queue_count = 1;
    created = allocated = proc_count = queried = 0;
}
int main(void) {
    for (int path = 0; path < 2; path++) {
        for (int mode = 0; mode < 4; mode++) {
            compact = mode & 1;
            override_block = mode & 2;
            reset(path);
            assert(create_device());
            assert(created == 1 && allocated == 1 && proc_count == 19 && queried == 1);
        }
    }
    for (missing_feature = 0; missing_feature < 4; missing_feature++) {
        reset(1);
        assert(!create_device());
        assert(queried == 1 && created == 0 && allocated == 0 && proc_count == 0);
    }
    missing_feature = -1;
    for (missing_extension = 0; missing_extension < 4; missing_extension++) {
        reset(1);
        assert(!create_device());
        assert(queried == 0 && created == 0 && allocated == 0 && proc_count == 0);
    }
    return 0;
}

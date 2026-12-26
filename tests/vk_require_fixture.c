// Exercise the production requirement/query helper with a fake physical device.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "vk_require.h"
#include "vk_subgroup.h"

static int force_dispatch;
static uint32_t actual_api, selected_api;
static int missing_extension = -1, missing_feature = -1, feature_queries, have_queue = 1;
static int hide_path_extensions;
static VkShaderStageFlags stages = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT |
                                   VK_SHADER_STAGE_GEOMETRY_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
static int missing_subgroup = -1, property_queries;
static const VkSubgroupFeatureFlags subgroup_bits[] = {
    VK_SUBGROUP_FEATURE_BALLOT_BIT, VK_SUBGROUP_FEATURE_SHUFFLE_BIT, VK_SUBGROUP_FEATURE_VOTE_BIT};
static const char *const subgroup_names[] = {
    "subgroup BALLOT operations", "subgroup SHUFFLE operations", "subgroup VOTE operations"};

static const char *const feature_names[] = {
    "timelineSemaphore", "dynamicRendering", "synchronization2", "shaderStorageImageWriteWithoutFormat",
    "depthClipControl", "shaderInt64", "samplerAnisotropy", "independentBlend", "geometryShader",
    "textureCompressionBC", "extendedDynamicState", "extendedDynamicState2"};

static VKAPI_ATTR void VKAPI_CALL properties(VkPhysicalDevice pd, VkPhysicalDeviceProperties *p) {
    (void)pd;
    memset(p, 0, sizeof *p);
    p->apiVersion = actual_api;
}
static VKAPI_ATTR void VKAPI_CALL properties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *p) {
    property_queries++;
    assert(selected_api >= VK_API_VERSION_1_2);
    assert(p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
    properties(pd, &p->properties);
    VkPhysicalDeviceSubgroupProperties *subgroup = p->pNext;
    assert(subgroup && subgroup->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES);
    assert(subgroup->pNext == NULL);
    subgroup->supportedStages = stages;
    subgroup->subgroupSize = 32;
    subgroup->supportedOperations = VK_SUBGROUP_FEATURE_BASIC_BIT;
    for (int i = 0; i < 3; i++)
        if (i != missing_subgroup) subgroup->supportedOperations |= subgroup_bits[i];
}
static VKAPI_ATTR VkResult VKAPI_CALL extensions(VkPhysicalDevice pd, const char *layer,
                                                 uint32_t *count, VkExtensionProperties *out) {
    (void)pd; (void)layer;
    const char *names[8];
    int n = 0;
    for (int i = 0; i < VK_REQUIRE_EXT_COUNT; i++)
        if (i != missing_extension) names[n++] = vk_require_ext[i];
    if (!hide_path_extensions)
        for (int i = 0; i < VK_REQUIRE_PATH_EXT_COUNT; i++)
            if (i + VK_REQUIRE_EXT_COUNT != missing_extension) names[n++] = vk_require_path_ext[i];
    names[n++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    if (out) {
        assert(*count >= (uint32_t)n);
        for (int i = 0; i < n; i++) {
            memset(&out[i], 0, sizeof out[i]);
            strcpy(out[i].extensionName, names[i]);
        }
    }
    *count = (uint32_t)n;
    return VK_SUCCESS;
}
static VkBool32 feature(int index) { return missing_feature != index; }
static VKAPI_ATTR void VKAPI_CALL features(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2 *p) {
    (void)pd;
    feature_queries++;
    assert(selected_api >= VK_API_VERSION_1_2);
    p->features.shaderStorageImageWriteWithoutFormat = feature(3);
    p->features.shaderInt64 = feature(5);
    p->features.samplerAnisotropy = feature(6);
    p->features.independentBlend = feature(7);
    p->features.geometryShader = feature(8);
    p->features.textureCompressionBC = feature(9);
    unsigned seen = 0;
    int saw12 = 0, saw13 = 0;
    for (VkBaseOutStructure *s = p->pNext; s; s = s->pNext) {
        switch (s->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES:
            assert(!saw12++);
            ((VkPhysicalDeviceVulkan12Features *)s)->timelineSemaphore = feature(0);
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES:
            assert(selected_api >= VK_API_VERSION_1_3 && !saw13++);
            ((VkPhysicalDeviceVulkan13Features *)s)->dynamicRendering = feature(1);
            ((VkPhysicalDeviceVulkan13Features *)s)->synchronization2 = feature(2);
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR:
            assert(selected_api < VK_API_VERSION_1_3);
            assert(missing_extension != 3 && !hide_path_extensions);
            seen |= VK_REQUIRE_DYNAMIC_RENDERING;
            ((VkPhysicalDeviceDynamicRenderingFeaturesKHR *)s)->dynamicRendering = feature(1);
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR:
            assert(selected_api < VK_API_VERSION_1_3);
            assert(missing_extension != 4 && !hide_path_extensions);
            seen |= VK_REQUIRE_SYNCHRONIZATION2;
            ((VkPhysicalDeviceSynchronization2FeaturesKHR *)s)->synchronization2 = feature(2);
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT:
            assert(selected_api < VK_API_VERSION_1_3 || force_dispatch);
            assert(missing_extension != 5 && !hide_path_extensions);
            seen |= VK_REQUIRE_EDS;
            ((VkPhysicalDeviceExtendedDynamicStateFeaturesEXT *)s)->extendedDynamicState = feature(10);
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT:
            assert(selected_api < VK_API_VERSION_1_3 || force_dispatch);
            assert(missing_extension != 6 && !hide_path_extensions);
            seen |= VK_REQUIRE_EDS2;
            ((VkPhysicalDeviceExtendedDynamicState2FeaturesEXT *)s)->extendedDynamicState2 = feature(11);
            break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT:
            assert(missing_extension != 2);
            seen |= VK_REQUIRE_CLIP;
            ((VkPhysicalDeviceDepthClipControlFeaturesEXT *)s)->depthClipControl = feature(4);
            break;
        default: assert(!"unexpected feature structure");
        }
    }
    assert(saw12 == 1);
    assert(saw13 == (selected_api >= VK_API_VERSION_1_3));
    unsigned expected = missing_extension == 2 ? 0 : VK_REQUIRE_CLIP;
    if (selected_api < VK_API_VERSION_1_3 && !hide_path_extensions)
        for (int i = 0; i < 4; i++)
            if (missing_extension != i + 3) expected |= 1u << i;
    if (selected_api >= VK_API_VERSION_1_3 && force_dispatch && !hide_path_extensions) {
        if (missing_extension != 5) expected |= VK_REQUIRE_EDS;
        if (missing_extension != 6) expected |= VK_REQUIRE_EDS2;
    }
    assert(seen == expected);
}
static VKAPI_ATTR void VKAPI_CALL queues(VkPhysicalDevice pd, uint32_t *count, VkQueueFamilyProperties *out) {
    (void)pd;
    if (out) {
        assert(*count >= 1);
        memset(out, 0, sizeof *out);
        out->queueFlags = VK_QUEUE_GRAPHICS_BIT | (have_queue ? VK_QUEUE_COMPUTE_BIT : 0);
    }
    *count = 1;
}
static VkRequireResult check(uint32_t cap) {
    selected_api = actual_api < cap ? actual_api : cap;
    feature_queries = property_queries = 0;
    VkRequireProcs procs = {properties, extensions, features, queues, properties2};
    VkRequireResult r;
    vk_require_check_dispatch(&procs, VK_NULL_HANDLE, cap, force_dispatch, &r);
    assert(r.api_version == selected_api && r.extension_path == (selected_api < VK_API_VERSION_1_3));
    assert(r.host_import);
    assert(feature_queries == (selected_api >= VK_API_VERSION_1_2));
    assert(property_queries == (selected_api >= VK_API_VERSION_1_2));
    return r;
}
static void expect_missing(VkRequireResult r, const char *name) {
    assert(!r.usable && r.n_missing == 1);
    if (strcmp(r.missing[0], name)) {
        fprintf(stderr, "expected %s, got %s\n", name, r.missing[0]);
        assert(0);
    }
}
static uint32_t loader_version;
static VkResult loader_result = VK_SUCCESS;
static VKAPI_ATTR VkResult VKAPI_CALL instance_version(uint32_t *api) {
    *api = loader_version;
    return loader_result;
}
static void check_loader_versions(void) {
    uint32_t api = UINT32_MAX;
    assert(vk_require_instance_api(NULL, &api) == VK_ERROR_INCOMPATIBLE_DRIVER);
    assert(api == VK_API_VERSION_1_0);
    const uint32_t versions[] = {VK_API_VERSION_1_0, VK_API_VERSION_1_1, VK_API_VERSION_1_2,
                                VK_API_VERSION_1_3, VK_MAKE_API_VERSION(0, 1, 4, 0)};
    for (int i = 0; i < 5; i++) {
        loader_version = versions[i];
        assert(vk_require_instance_api(instance_version, &api) ==
               (i < 2 ? VK_ERROR_INCOMPATIBLE_DRIVER : VK_SUCCESS));
        assert(api == (i < 3 ? versions[i] : VK_API_VERSION_1_3));
    }
    loader_result = VK_ERROR_OUT_OF_HOST_MEMORY;
    assert(vk_require_instance_api(instance_version, &api) == VK_ERROR_OUT_OF_HOST_MEMORY);
    assert(api == 0);
}

int main(void) {
    // Synthetic instruction streams isolate declaration-only modules from actual stage use.
    VkShaderStageFlags partial = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    uint32_t code[] = {0x07230203, 0x10300, 0, 8, 0, (2u << 16) | 17, 64,
                       (5u << 16) | 339, 1, 2, 3, 4};
    assert(vk_subgroup_stage_ok(partial, VK_SHADER_STAGE_VERTEX_BIT, code, 7));
    assert(!vk_subgroup_stage_ok(partial, VK_SHADER_STAGE_VERTEX_BIT, code, 12));
    assert(!vk_subgroup_stage_ok(partial, VK_SHADER_STAGE_GEOMETRY_BIT, code, 12));
    assert(vk_subgroup_stage_ok(partial, VK_SHADER_STAGE_COMPUTE_BIT, code, 12));
    code[7] = (4u << 16) | 71;
    code[9] = 11;
    code[10] = 41;
    assert(!vk_subgroup_stage_ok(partial, VK_SHADER_STAGE_VERTEX_BIT, code, 11));
    code[10] = 0; // Position
    assert(vk_subgroup_stage_ok(partial, VK_SHADER_STAGE_VERTEX_BIT, code, 11));
    assert(!vk_subgroup_stage_ok(partial, VK_SHADER_STAGE_VERTEX_BIT, code, 10));
    code[7] = 0;
    assert(!vk_subgroup_stage_ok(partial, VK_SHADER_STAGE_VERTEX_BIT, code, 12));
    check_loader_versions();
    // Vulkan 1.2, core 1.3, then 1.3 with explicitly requested extension commands.
    for (int core = 0; core < 3; core++) {
        force_dispatch = core == 2;
        actual_api = core ? VK_API_VERSION_1_3 : VK_API_VERSION_1_2;
        assert(check(VK_API_VERSION_1_3).usable);
        for (int i = 0; i < (core == 1 ? 3 : 7); i++) {
            missing_extension = i;
            expect_missing(check(VK_API_VERSION_1_3), i < 3 ? vk_require_ext[i] : vk_require_path_ext[i - 3]);
        }
        missing_extension = -1;
        for (int i = 0; i < (core == 1 ? 10 : 12); i++) {
            missing_feature = i;
            expect_missing(check(VK_API_VERSION_1_3), feature_names[i]);
        }
        missing_feature = -1;
        for (missing_subgroup = 0; missing_subgroup < 3; missing_subgroup++)
            expect_missing(check(VK_API_VERSION_1_3), subgroup_names[missing_subgroup]);
        missing_subgroup = -1;
        VkShaderStageFlags all = stages;
        stages = VK_SHADER_STAGE_COMPUTE_BIT;
        assert(!check(VK_API_VERSION_1_3).usable);
        stages = partial;
        assert(check(VK_API_VERSION_1_3).usable);
        stages = all & ~VK_SHADER_STAGE_FRAGMENT_BIT;
        expect_missing(check(VK_API_VERSION_1_3), "fragment subgroup support");
        stages = all & ~VK_SHADER_STAGE_COMPUTE_BIT;
        expect_missing(check(VK_API_VERSION_1_3), "compute subgroup support");
        stages = all;
    }
    force_dispatch = 0;
    // Promoted commands need no extension names on the core 1.3 path.
    hide_path_extensions = 1;
    actual_api = VK_API_VERSION_1_3;
    assert(check(VK_API_VERSION_1_3).usable);
    hide_path_extensions = 0;
    // Force the same 1.2 chain on a physically newer API without modifying properties.
    actual_api = VK_MAKE_API_VERSION(0, 1, 4, 0);
    assert(check(VK_API_VERSION_1_2).usable);
    actual_api = VK_API_VERSION_1_1;
    expect_missing(check(VK_API_VERSION_1_3), "Vulkan 1.2");
    actual_api = VK_API_VERSION_1_2;
    have_queue = 0;
    expect_missing(check(VK_API_VERSION_1_3), "a graphics and compute queue family");
    have_queue = 1;
    VkRequireProcs procs = {properties, extensions, NULL, queues, properties2};
    VkRequireResult r;
    vk_require_check(&procs, VK_NULL_HANDLE, &r);
    expect_missing(r, "vkGetPhysicalDeviceFeatures2");
    procs.features2 = features;
    procs.props2 = NULL;
    vk_require_check(&procs, VK_NULL_HANDLE, &r);
    expect_missing(r, "vkGetPhysicalDeviceProperties2");
    VkRequireFeatureChain chain;
    vk_require_chain_init(&chain, VK_API_VERSION_1_1, 31, 0);
    assert(chain.f2.pNext == NULL);
    return 0;
}

// What the Vulkan back end needs of a device, in one place: the game's device choice and device creation
// (runtime/vk_device.c) and the installer's host check (installer/hostcheck.c) both judge a GPU by these lists, so the
// installer refuses exactly the GPUs the game would skip and names what each one lacks.
//
// Required: Vulkan 1.2 with rendering/synchronization/dynamic-state extensions, or Vulkan 1.3 core;
// the extensions in vk_require_ext; the features vk_require_features_missing lists; subgroup ballot, shuffle and vote
// in fragment and compute shaders (vertex and geometry uses are checked per module);
// a queue family with graphics and compute. Presenting to the game's window is checked by the game alone.
// VK_EXT_external_memory_host is optional: with it the CPU-visible pools are imported guest memory, without it they are
// host-visible copies kept in step with guest memory (shadow storage, runtime/vk_memory.c), as on Linux.
//
// Header-only and free of the rest of the runtime: hostcheck.c opens the Vulkan loader at run time and passes the
// entry points it looked up (VkRequireProcs); the game passes its own.
#ifndef VK_REQUIRE_H
#define VK_REQUIRE_H

#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define VK_REQUIRE_API VK_API_VERSION_1_2

// Vulkan 1.0 loaders do not export enumeration. Request at most the renderer's
// highest implemented API, and fail before instance creation if its minimum is unavailable.
static inline VkResult vk_require_instance_api(PFN_vkEnumerateInstanceVersion enumerate, uint32_t *api) {
    uint32_t loader = VK_API_VERSION_1_0;
    *api = 0;
    if (enumerate) {
        VkResult result = enumerate(&loader);
        if (result != VK_SUCCESS) return result;
    }
    *api = loader < VK_API_VERSION_1_3 ? loader : VK_API_VERSION_1_3;
    return *api >= VK_REQUIRE_API ? VK_SUCCESS : VK_ERROR_INCOMPATIBLE_DRIVER;
}

static const char *const vk_require_ext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
                                             VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME};
#define VK_REQUIRE_EXT_COUNT ((int)(sizeof vk_require_ext / sizeof *vk_require_ext))

#define VK_REQUIRE_MISSING_MAX 32

// On Vulkan 1.2 these extensions provide the commands promoted to core 1.3.
static const char *const vk_require_path_ext[] = {
    VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
    VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME};
#define VK_REQUIRE_PATH_EXT_COUNT ((int)(sizeof vk_require_path_ext / sizeof *vk_require_path_ext))
enum {
    VK_REQUIRE_DYNAMIC_RENDERING = 1u << 0,
    VK_REQUIRE_SYNCHRONIZATION2 = 1u << 1,
    VK_REQUIRE_EDS = 1u << 2,
    VK_REQUIRE_EDS2 = 1u << 3,
    VK_REQUIRE_CLIP = 1u << 4,
};

typedef struct {
    VkPhysicalDeviceFeatures2 f2;
    VkPhysicalDeviceVulkan12Features f12;
    VkPhysicalDeviceVulkan13Features f13;
    VkPhysicalDeviceDynamicRenderingFeaturesKHR dr;
    VkPhysicalDeviceSynchronization2FeaturesKHR sync;
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds;
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds2;
    VkPhysicalDeviceDepthClipControlFeaturesEXT clip;
    int extension_path;
} VkRequireFeatureChain;

// Only advertised extension structures enter the query chain. In particular, a 1.2
// query never includes the Vulkan13 aggregate or duplicate promoted feature structures.
static inline void vk_require_chain_init(VkRequireFeatureChain *c, uint32_t api, unsigned available, int force_dispatch) {
    memset(c, 0, sizeof *c);
    c->extension_path = api < VK_API_VERSION_1_3;
    c->f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    if (api < VK_REQUIRE_API) return;
    void **tail = &c->f2.pNext;
#define VK_REQUIRE_CHAIN(member, type) do { c->member.sType = type; *tail = &c->member; tail = &c->member.pNext; } while (0)
    VK_REQUIRE_CHAIN(f12, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    if (!c->extension_path) {
        VK_REQUIRE_CHAIN(f13, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
    } else {
        if (available & VK_REQUIRE_DYNAMIC_RENDERING)
            VK_REQUIRE_CHAIN(dr, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR);
        if (available & VK_REQUIRE_SYNCHRONIZATION2)
            VK_REQUIRE_CHAIN(sync, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR);
    }
    if (c->extension_path || force_dispatch) {
        if (available & VK_REQUIRE_EDS)
            VK_REQUIRE_CHAIN(eds, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT);
        if (available & VK_REQUIRE_EDS2)
            VK_REQUIRE_CHAIN(eds2, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT);
    }
    if (available & VK_REQUIRE_CLIP)
        VK_REQUIRE_CHAIN(clip, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT);
#undef VK_REQUIRE_CHAIN
}

// The caller supplies rendering/synchronization values from the selected feature
// family. Null dynamic-state pointers select their promoted core 1.3 guarantees.
static inline int vk_require_features_missing(const VkPhysicalDeviceFeatures *h, const VkPhysicalDeviceVulkan12Features *f12,
                                              VkBool32 dynamic_rendering, VkBool32 synchronization2,
                                              const VkPhysicalDeviceDepthClipControlFeaturesEXT *clip,
                                              const VkPhysicalDeviceExtendedDynamicStateFeaturesEXT *eds,
                                              const VkPhysicalDeviceExtendedDynamicState2FeaturesEXT *eds2,
                                              const char **names, int max) {
    const struct { VkBool32 ok; const char *name; } t[] = {
        {f12->timelineSemaphore, "timelineSemaphore"},
        {dynamic_rendering, "dynamicRendering"},
        {synchronization2, "synchronization2"},
        {h->shaderStorageImageWriteWithoutFormat, "shaderStorageImageWriteWithoutFormat"},
        {clip->depthClipControl, "depthClipControl"},
        {h->shaderInt64, "shaderInt64"},
        {h->samplerAnisotropy, "samplerAnisotropy"},
        {h->independentBlend, "independentBlend"},
        {h->geometryShader, "geometryShader"},
        {h->textureCompressionBC, "textureCompressionBC"},
        {!eds || eds->extendedDynamicState, "extendedDynamicState"},
        {!eds2 || eds2->extendedDynamicState2, "extendedDynamicState2"},
    };
    int n = 0;
    for (size_t i = 0; i < sizeof t / sizeof *t; i++)
        if (!t[i].ok) {
            if (n < max) names[n] = t[i].name;
            n++;
        }
    return n;
}

static inline int vk_require_chain_missing(const VkRequireFeatureChain *c, const char **names, int max) {
    return vk_require_features_missing(&c->f2.features, &c->f12,
                                       c->extension_path ? c->dr.dynamicRendering : c->f13.dynamicRendering,
                                       c->extension_path ? c->sync.synchronization2 : c->f13.synchronization2,
                                       &c->clip, c->eds.sType ? &c->eds : NULL,
                                       c->eds2.sType ? &c->eds2 : NULL, names, max);
}

typedef struct {
    PFN_vkGetPhysicalDeviceProperties props;
    PFN_vkEnumerateDeviceExtensionProperties exts;
    PFN_vkGetPhysicalDeviceFeatures2 features2;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties queues;
    PFN_vkGetPhysicalDeviceProperties2 props2;
} VkRequireProcs;

typedef struct {
    uint32_t api_version; // selected API, capped by the caller and the physical device
    int extension_path;  // selected API is below 1.3
    int usable;        // meets every requirement above
    int host_import;   // has VK_EXT_external_memory_host (else shadow storage)
    int n_missing;     // entries of missing, which holds at most VK_REQUIRE_MISSING_MAX
    const char *missing[VK_REQUIRE_MISSING_MAX];   // version, extension and feature names, static strings
} VkRequireResult;

static inline void vk_require_note(VkRequireResult *r, const char *name) {
    if (r->n_missing < VK_REQUIRE_MISSING_MAX) r->missing[r->n_missing] = name;
    r->n_missing++;
}

static inline int vk_require_has(const VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

// max_api permits the runtime to select 1.2 even on a newer device. The installer
// uses the highest supported path. Real physical properties remain unchanged.
static inline void vk_require_check_dispatch(const VkRequireProcs *p, VkPhysicalDevice pd, uint32_t max_api,
                                             int force_dispatch, VkRequireResult *r) {
    memset(r, 0, sizeof *r);
    VkPhysicalDeviceProperties props;
    p->props(pd, &props);
    r->api_version = props.apiVersion < max_api ? props.apiVersion : max_api;
    r->extension_path = r->api_version < VK_API_VERSION_1_3;
    int api_ok = r->api_version >= VK_REQUIRE_API;
    if (!api_ok) vk_require_note(r, "Vulkan 1.2");
    uint32_t ne = 0;
    p->exts(pd, NULL, &ne, NULL);
    VkExtensionProperties *e = (VkExtensionProperties *)calloc(ne ? ne : 1, sizeof *e);
    if (e) p->exts(pd, NULL, &ne, e);
    else ne = 0;
    for (int i = 0; i < VK_REQUIRE_EXT_COUNT; i++)
        if (!vk_require_has(e, ne, vk_require_ext[i])) vk_require_note(r, vk_require_ext[i]);
    r->host_import = vk_require_has(e, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    unsigned available = vk_require_has(e, ne, VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME) ? VK_REQUIRE_CLIP : 0;
    for (int i = 0; i < VK_REQUIRE_PATH_EXT_COUNT; i++) {
        if (vk_require_has(e, ne, vk_require_path_ext[i])) available |= 1u << i;
        else if (api_ok && (r->extension_path || force_dispatch)) vk_require_note(r, vk_require_path_ext[i]);
    }
    free(e);
    if (api_ok && p->features2) {
        VkRequireFeatureChain chain;
        vk_require_chain_init(&chain, r->api_version, available, force_dispatch);
        p->features2(pd, &chain.f2);
        const char *names[VK_REQUIRE_MISSING_MAX];
        int n = vk_require_chain_missing(&chain, names, VK_REQUIRE_MISSING_MAX);
        for (int i = 0; i < n && i < VK_REQUIRE_MISSING_MAX; i++) {
            // Name missing extensions once instead of repeating their unqueried features.
            unsigned bit = !strcmp(names[i], "depthClipControl") ? VK_REQUIRE_CLIP
                         : !strcmp(names[i], "dynamicRendering") ? VK_REQUIRE_DYNAMIC_RENDERING
                         : !strcmp(names[i], "synchronization2") ? VK_REQUIRE_SYNCHRONIZATION2
                         : !strcmp(names[i], "extendedDynamicState") ? VK_REQUIRE_EDS
                         : !strcmp(names[i], "extendedDynamicState2") ? VK_REQUIRE_EDS2 : 0;
            if (!bit || (bit != VK_REQUIRE_CLIP && !r->extension_path) || (available & bit))
                vk_require_note(r, names[i]);
        }
    } else if (api_ok) vk_require_note(r, "vkGetPhysicalDeviceFeatures2");
    // Ryujinx, CodeGen/Spirv/SpirvGenerator.cs Generate, declares these capabilities
    // in every translated module. They require advertised operations even if a particular
    // shader has no corresponding instruction; subgroup size alone is insufficient.
    if (api_ok && p->props2) {
        VkPhysicalDeviceSubgroupProperties subgroup = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
        VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                                    .pNext = &subgroup};
        p->props2(pd, &properties);
        const struct { VkSubgroupFeatureFlags bit; const char *name; } required[] = {
            {VK_SUBGROUP_FEATURE_BALLOT_BIT, "subgroup BALLOT operations"},
            {VK_SUBGROUP_FEATURE_SHUFFLE_BIT, "subgroup SHUFFLE operations"},
            {VK_SUBGROUP_FEATURE_VOTE_BIT, "subgroup VOTE operations"},
        };
        for (size_t i = 0; i < sizeof required / sizeof *required; i++)
            if (!(subgroup.supportedOperations & required[i].bit)) vk_require_note(r, required[i].name);
        // Some drivers expose only fragment and compute subgroups. make_module checks
        // translated vertex and geometry code before using it on those devices.
        const struct { VkShaderStageFlagBits bit; const char *name; } stages[] = {
            {VK_SHADER_STAGE_COMPUTE_BIT, "compute subgroup support"},
            {VK_SHADER_STAGE_FRAGMENT_BIT, "fragment subgroup support"},
        };
        for (size_t i = 0; i < sizeof stages / sizeof stages[0]; i++)
            if (!(subgroup.supportedStages & stages[i].bit)) vk_require_note(r, stages[i].name);
    } else if (api_ok) vk_require_note(r, "vkGetPhysicalDeviceProperties2");
    uint32_t nq = 0;
    p->queues(pd, &nq, NULL);
    VkQueueFamilyProperties *q = (VkQueueFamilyProperties *)calloc(nq ? nq : 1, sizeof *q);
    int gc = 0;
    if (q) {
        p->queues(pd, &nq, q);
        for (uint32_t i = 0; i < nq && !gc; i++)
            gc = (q[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (q[i].queueFlags & VK_QUEUE_COMPUTE_BIT);
        free(q);
    }
    if (!gc) vk_require_note(r, "a graphics and compute queue family");
    r->usable = r->n_missing == 0;
}

static inline void vk_require_check_api(const VkRequireProcs *p, VkPhysicalDevice pd, uint32_t max_api, VkRequireResult *r) {
    vk_require_check_dispatch(p, pd, max_api, 0, r);
}

static inline void vk_require_check(const VkRequireProcs *p, VkPhysicalDevice pd, VkRequireResult *r) {
    vk_require_check_api(p, pd, VK_API_VERSION_1_3, r);
}

#endif

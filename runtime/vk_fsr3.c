// AMD FSR upscaling (formerly FidelityFX Super Resolution, FSR 3.1 in FidelityFX SDK 1.1.4 and FSR Upscaling 4.x in
// the AMD FSR SDK 2.x) in place of XC2's temporal anti-aliasing and final scaling (XC2_FSR3, applies at the next frame).
//
// XC2 renders with a jittered camera at the 3D render scale, and keeps that size through its temporal resolve, bloom and
// tone map. Only the first draw of the HUD pass stretches the picture to the output size. So FSR runs there, on the
// tone-mapped colour: earlier it could only work at the reduced size. Three steps, found by following the picture from
// image to image (vk_fsr3_note):
//
// 1. The resolve, one full-screen draw with five colour targets. It reads the scene colour (texture slot 0), a motion
//    target (slot 4), depth (slot 7; standard, 0 at near), the reactivity mask (slot 9), and in fragment block c4 the
//    jitter ([2].xy, half the projection's offsets; [2].zw the last frame's), the rendered size ([3].xy), the factor from
//    motion units to pixels ([4].xy), and far - near, far * near and far ([5].xyz); vertex block c3 holds the tangent of
//    half the vertical field of view at [2].y. After it depth, motion and the mask are saved, as the game reuses those
//    targets, and target 4, the picture the frame goes on with, gets the scene colour
//    in place of the game's result: FSR needs the jittered frames. The draw itself stays, so the game's history and its
//    other targets are untouched.
// 2. The tone map, the single-target draw that reads target 4. Its target is noted.
// 3. The stretch, the draw that reads that target. Once it is recorded the pass ends, FSR replaces what it drew, and the
//    next draw begins the pass again (it loads its targets): the HUD goes on top at full size. FSR's output gets an
//    alpha of 1 first, as FSR 3.1 writes it and FSR 4 does not (fsr3_alpha.comp).
//
// If FSR is unavailable step 1 is skipped and the game's own path runs. If the steps stop completing, the raw jittered
// picture would stay on screen, so after MAX_MISSES resolves without a stretch FSR turns itself off.
//
// The jitter comes from the submission's uniform snapshot: the game may already be writing the next frame's block while
// the replay records this one, and a jitter one frame off would blur the picture. The game cycles through 8 positions;
// while FSR upscales they are as many as its output needs (jitter_phases).
//
// What upscales, in this order:
//
// - amd_fidelityfx_loader_vk.dll, the AMD FSR SDK 2.x loader (effect code in amd_fidelityfx_upscaler_vk.dll next to
//   it). It offers FSR Upscaling 4.1.2 on Radeon RX 6000 and newer with Adrenalin 26.10.1, FSR 3.1.6 and 2.3.4
//   everywhere else, and it needs the version structure chained into the create description.
// - amd_fidelityfx_vk.dll, the FidelityFX SDK 1.1.4 library from earlier releases (and the name OptiScaler replaces).
//   It knows neither the version structures nor the newer backend descriptor, so it gets the deprecated one.
// - Without either (Linux has no such library): FSR 3.1.4 from the FidelityFX SDK's source, built into the game
//   (vk_ffx.cpp). XC2_FSR_BUILTIN=1 takes it although a library is there (a test).
//
// XC2_FSR_VERSION (auto, 4, 3) pins a provider version through ffxOverrideVersion; auto takes what the API selects.
// Only the 2.x loader has versions to choose from.
//
// The depth and motion images and FSR's output are double buffered by frame: frame generation (vk_fg.c) reads them at
// the present, which can run while the next frame is already on the GPU.
#include "vk_exec.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "cfg.h"
#include "fsr3_alpha_spv.h"
#include "fsr3_prep_spv.h"
#include "host.h"
#include "platform/platform.h"
#include "vk_ffx.h"
#include "vk_sl.h"

#ifndef _WIN32
#define __declspec(x)   // the headers export their prototypes; elsewhere the library is simply not found
#endif
#include "ffx_api/api/include/vk/ffx_api_vk.h"
#include "ffx_api/upscalers/include/ffx_upscale.h"

#define FFX_LOADER "amd_fidelityfx_loader_vk.dll"   // AMD FSR SDK 2.x: the loader, with the upscaler beside it
#define FFX_LEGACY "amd_fidelityfx_vk.dll"          // FidelityFX SDK 1.1.4: FSR 3.1.4 in one library
#define SCENE_FORMAT VK_FORMAT_B10G11R11_UFLOAT_PACK32
#define PICTURE_FORMAT VK_FORMAT_R8G8B8A8_UNORM
#define FOV_DEFAULT 0.7853982f   // 45 degrees, what the dumped camera uses
#define MAX_MISSES 8

enum { API_NONE, API_LOADER, API_LEGACY, API_BUILTIN };
// Fixed at startup: a centered sample table must stay centered for the whole run.
static int scene_aa_off;
int vk_scene_aa_off(void) { return __atomic_load_n(&scene_aa_off, __ATOMIC_ACQUIRE); }
static struct { VkImage image; uint32_t w, h; } unfiltered;
// IMG_REACTIVE: the game's own reactivity mask, copied at the resolve (record_resolve). Read in the same frame's upscale,
// which the GPU runs before the next frame's resolve copies over it, so one image does.
enum { IMG_COLOUR, IMG_DEPTH, IMG_MOTION, IMG_OUT, IMG_REACTIVE, IMG_N };
enum { STAGE_NONE, STAGE_RESOLVED, STAGE_TONED };

static const VkFormat image_format[IMG_N] = {PICTURE_FORMAT, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT,
                                             VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8_UNORM};
static const uint32_t surface_format[IMG_N] = {FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM, FFX_API_SURFACE_FORMAT_R32_FLOAT,
                                               FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT,
                                               FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, FFX_API_SURFACE_FORMAT_R8_UNORM};
// Parities of each image: the colour and the mask are used within one frame's recording, the rest by frame generation too
static int parities(int i) { return i == IMG_COLOUR || i == IMG_REACTIVE ? 1 : 2; }

// AMD's library as loaded, or the built-in effect
typedef struct {
    int api;
    PfnFfxCreateContext create;
    PfnFfxDestroyContext destroy;
    PfnFfxDispatch dispatch;
    PfnFfxQuery query;
    PfnFfxConfigure configure;
    VkDeviceContext dev;           // the 2.x backend descriptor
} Lib;

static struct {
    int tried, ok;
    int want_dlss, use_dlss;       // Latch the choice at scene resolve and switch contexts once the output size is known.
    int native_taa;
    int native_supported;
    Lib l;
    ffxContext ctx;
    int builtin_ctx;               // API_BUILTIN's context exists (vk_ffx_up_create)
    char version[64];              // what the context reports, for the log
    char pinned[8];                // the XC2_FSR_VERSION the context was created for
    PFN_vkCmdPushDescriptorSetKHR push;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline prep;
    VkPipeline alpha;              // sets the output's alpha to 1 (fsr3_alpha.comp)
    VkSampler sampler;
    // IMG_COLOUR and the two images of a frame: only the depth, the motion and the output differ between the parities
    VkImage img[IMG_N][2];
    VmaAllocation alloc[IMG_N][2];
    VkImageView view[IMG_N][2];
    int par;                       // the pair the frame being recorded uses
    uint32_t w, h;                 // size of the three input images
    uint32_t ow, oh;               // size of the output image, and with w and h the context's
    uint64_t last_frame, last_ns;  // the last frame FSR ran in
    uint32_t warned;               // bits of warn_once
    int logged;
    // the frame being recorded
    int stage, misses;
    VkImageView in[2];             // the resolve's depth and motion
    VkImage mask;                  // the resolve's reactivity mask (texture slot 9), VK_NULL_HANDLE without one
    int have_mask;                 // IMG_REACTIVE holds this frame's mask
    VkImage scene;                 // the resolve's scene colour
    uint64_t scene_addr;           // address of its target 4, which the tone map reads
    VkImage tone;                  // the tone map's target
    uint64_t tone_addr;            // its address, which the stretch reads
    uint32_t rw, rh;               // rendered size
    float jitter[2];               // in pixels, as FSR takes it
    float to_pixels[2];
    float near_z, far_z, fov;
} F;

// FR: the frame the replay last upscaled, for the next present (vk_fsr3_frame_take). FR_shown: the frame the present
// thread is working on (vk_fsr3_frame_show). The images stay readable until the next frame of the same parity is
// recorded, which is two frames later; images_gen counts the sets of images, as a job may outlive its set.
static VkFsrFrame FR, FR_shown;
static uint32_t images_gen;

// What the performance overlay reports (vk_fsr3_shown): the provider version of the last upscale and when it ran.
// record_upscale writes both on the replay thread; the overlay reads them on the present thread.
static PlatMutex status_lock = PLAT_MUTEX_INIT;
static char status_version[64];
static uint64_t status_ns, dlss_status_ns;

// For the menu, which asks on the present thread (vk_fsr3_state, vk_fsr3_version4): FSR went off for the run; a context
// of FSR 4 could not be made. ffx_lock: the menu's check (check_main), this module and vk_fg.c do not enter AMD's
// libraries together, but for what its frame generation does on threads of its own. It is taken after vk_queue_lock, as
// a swapchain is made under that.
static int went_off, no_version4, dlss_failed;
static PlatMutex ffx_lock = PLAT_MUTEX_INIT;

// The menu's check of what loads here (check_main)
enum { CHECK_NONE, CHECK_RUNS, CHECK_DONE };
static int check_stage, check_up, check_four, check_fg;   // the results are written before CHECK_DONE
static int check_up_runs, check_fg_runs;                  // what already ran when it started
static PlatThread *check_thread;

static void off(void) {
    F.ok = 0;
    __atomic_store_n(&went_off, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&dlss_failed, 1, __ATOMIC_RELEASE);
}

// Disable both providers only if shared preparation fails. Otherwise isolate each provider's failures.
static int dlss_wanted(void) {
    return vk_sl_dlss_wanted() && !__atomic_load_n(&dlss_failed, __ATOMIC_ACQUIRE);
}

int vk_upscaler_enabled(void) {
    return !vk_scene_aa_off() && (dlss_wanted() || (cfg_bool("XC2_FSR3") && vk_fsr3_state() == VK_FSR_OK));
}

static void warn_once(uint32_t bit, const char *what) {
    if (F.warned & bit) return;
    F.warned |= bit;
    rt_log("vk: upscaler skipped, the game's own picture stays: %s", what);
}

static void on_message(uint32_t type, const wchar_t *message) {
    char b[256];
    size_t i = 0;
    for (; message && message[i] && i + 1 < sizeof b; i++) b[i] = message[i] < 128 ? (char)message[i] : '?';
    b[i] = 0;
    rt_log("vk: FSR %s: %s", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", b);
}

static VkResult VKAPI_CALL no_object_name(VkDevice d, const VkDebugUtilsObjectNameInfoEXT *i) {
    (void)d, (void)i;
    return VK_SUCCESS;
}
static void VKAPI_CALL no_label_begin(VkCommandBuffer cb, const VkDebugUtilsLabelEXT *l) { (void)cb, (void)l; }
static void VKAPI_CALL no_label_end(VkCommandBuffer cb) { (void)cb; }

// The library's lookups of device functions. It calls what it gets without a check, so an empty answer crashes at address
// 0. It asks for the KHR names of functions that are core here, which a device only answers when that extension is
// enabled, and for debug labels, which need an instance extension the runtime does not enable and change no result.
static PFN_vkVoidFunction VKAPI_CALL device_proc(VkDevice device, const char *name) {
    PFN_vkVoidFunction f = vkGetDeviceProcAddr(device, name);
    size_t n = strlen(name);
    if (!f && n > 3 && n < 128 && !strcmp(name + n - 3, "KHR")) {
        char core[128];
        memcpy(core, name, n - 3);
        core[n - 3] = 0;
        f = vkGetDeviceProcAddr(device, core);
    }
    if (!f && !strcmp(name, "vkSetDebugUtilsObjectNameEXT")) f = (PFN_vkVoidFunction)no_object_name;
    if (!f && !strcmp(name, "vkCmdBeginDebugUtilsLabelEXT")) f = (PFN_vkVoidFunction)no_label_begin;
    if (!f && !strcmp(name, "vkCmdEndDebugUtilsLabelEXT")) f = (PFN_vkVoidFunction)no_label_end;
    if (!f) rt_log("vk: FSR: the device has no %s", name);
    return f;
}

// The path of dll next to the executable in *path; 0 when the executable's path is unknown.
static int library_path(const char *dll, char *path, size_t size) {
    if (!plat_exe_path(path, size - strlen(dll) - 1)) return 0;
    char *end = strrchr(path, '/'), *back = strrchr(path, '\\');
    if (back > end) end = back;
    if (!end) return 0;
    snprintf(end + 1, size - (size_t)(end + 1 - path), "%s", dll);
    return 1;
}

// The library next to the executable: plat_lib_open searches only the system folder for a bare name. *path receives the
// file it found, for the log.
static void *open_library(const char *dll, char *path, size_t size) {
    return library_path(dll, path, size) ? plat_lib_open(path) : NULL;
}

static int builtin_only(void) { return cfg_bool("XC2_FSR_BUILTIN"); }

void vk_fsr3_lib_lock(void) { plat_mutex_lock(&ffx_lock); }
void vk_fsr3_lib_unlock(void) { plat_mutex_unlock(&ffx_lock); }

// AMD's library into *l; 0 when none is usable, and the built-in FSR 3.1 takes its place.
static int load_library(VkCtx *c, Lib *l) {
    if (builtin_only()) return 0;
    char path[1024];
    void *lib = open_library(FFX_LOADER, path, sizeof path);
    if (lib) {
        l->api = API_LOADER;
    } else {
        lib = open_library(FFX_LEGACY, path, sizeof path);
        if (lib) l->api = API_LEGACY;
    }
    if (!lib) return 0;
    l->create = (PfnFfxCreateContext)plat_lib_sym(lib, "ffxCreateContext");
    l->destroy = (PfnFfxDestroyContext)plat_lib_sym(lib, "ffxDestroyContext");
    l->dispatch = (PfnFfxDispatch)plat_lib_sym(lib, "ffxDispatch");
    l->query = (PfnFfxQuery)plat_lib_sym(lib, "ffxQuery");
    l->configure = (PfnFfxConfigure)plat_lib_sym(lib, "ffxConfigure");
    if (!l->create || !l->destroy || !l->dispatch) {
        rt_log("vk: FSR: %s has no ffxCreateContext, ffxDestroyContext or ffxDispatch", path);
        l->api = API_NONE;
        plat_lib_close(lib);
        return 0;
    }
    l->dev.vkDevice = c->device;
    l->dev.vkPhysicalDevice = c->phys;
    l->dev.vkDeviceProcAddr = device_proc;
    rt_log("vk: FSR from %s (%s)", path, l->api == API_LOADER ? "AMD FSR SDK 2.x" : "FidelityFX SDK 1.1.4");
    return 1;
}

// What every path needs of the device besides the API
static int device_ok(VkCtx *c) {
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(c->phys, PICTURE_FORMAT, &fp);
    return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) &&
           vkGetDeviceProcAddr(c->device, "vkCmdPushDescriptorSetKHR");
}

// A compute pipeline of F.layout from SPIR-V; 0 and *out VK_NULL_HANDLE on failure
static int make_pipeline(VkCtx *c, VkPipelineLayout layout, const uint32_t *code, size_t size, VkPipeline *out) {
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
    VkShaderModule m = VK_NULL_HANDLE;
    *out = VK_NULL_HANDLE;
    if (vkCreateShaderModule(c->device, &mi, NULL, &m) != VK_SUCCESS) return 0;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = layout};
    VkResult r = vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, NULL, out);
    vkDestroyShaderModule(c->device, m, NULL);
    if (r != VK_SUCCESS) *out = VK_NULL_HANDLE;
    return r == VK_SUCCESS;
}

static int init_fsr(VkCtx *c) {
    if (F.l.api != API_NONE) return 1;
    plat_mutex_lock(&ffx_lock);
    int lib = load_library(c, &F.l);
    plat_mutex_unlock(&ffx_lock);
    if (!lib) {
        const char *why = "";
        if (!vk_ffx_usable(c, &why)) {
            rt_log("vk: FSR off: no library of AMD's is next to the executable, and for the built-in FSR 3.1 this device "
                   "lacks %s", why);
            return 0;
        }
        F.l.api = API_BUILTIN;
        rt_log("vk: FSR 3.1.4 built into the game (%s)", builtin_only() ? "XC2_FSR_BUILTIN=1"
               : "neither " FFX_LOADER " nor " FFX_LEGACY " is next to the executable");
    }
    return 1;
}

// DLSS and FSR share scene resolve and transparency correction. DLSS alone can run without the AMD libraries.
static int init(VkCtx *c) {
    F.tried = 1;
    F.push = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(c->device, "vkCmdPushDescriptorSetKHR");
    if (!device_ok(c)) {
        rt_log("vk: upscaler off: this device cannot blit to the picture format or push descriptors");
        return 0;
    }
    VkDescriptorSetLayoutBinding b[4];
    for (uint32_t i = 0; i < 4; i++)
        b[i] = (VkDescriptorSetLayoutBinding){.binding = i, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
                                              .descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                                      : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 4, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &F.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
                              .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    if (vkCreateDescriptorSetLayout(c->device, &dci, NULL, &F.dsl) != VK_SUCCESS ||
        vkCreatePipelineLayout(c->device, &li, NULL, &F.layout) != VK_SUCCESS ||
        vkCreateSampler(c->device, &si, NULL, &F.sampler) != VK_SUCCESS) {
        rt_log("vk: upscaler off: its pipeline objects could not be created");
        return 0;
    }
    // Both shaders share the layout: the alpha pass uses only binding 2
    if (!make_pipeline(c, F.layout, fsr3_prep_spv, sizeof fsr3_prep_spv, &F.prep) ||
        !make_pipeline(c, F.layout, fsr3_alpha_spv, sizeof fsr3_alpha_spv, &F.alpha)) {
        rt_log("vk: upscaler off: its pipelines could not be created");
        return 0;
    }
    const char *mode = cfg_get("XC2_DLSS_FG_NATIVE_TAA");
    if (mode && !strcmp(mode, "1")) {
        VkFormatProperties src, dst;
        vkGetPhysicalDeviceFormatProperties(c->phys, PICTURE_FORMAT, &src);
        vkGetPhysicalDeviceFormatProperties(c->phys, VK_FORMAT_B8G8R8A8_UNORM, &dst);
        VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                      VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        F.native_supported = (src.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
                             (dst.optimalTilingFeatures & needed) == needed;
        if (!F.native_supported) rt_log("vk: native TAA unavailable, required blit formats unsupported");
    }
    return F.ok = 1;
}

// The version ids the upscaler offers, named like "4.1.2" or "3.1.6". Only the 2.x loader answers; 1.1.4 has no such
// query. 1 and in *id the newest id of the wanted major version, 0 when the answer has none, -1 without an answer.
static int offered_version(Lib *l, int major, uint64_t *id) {
    struct ffxQueryDescGetVersions q;
    memset(&q, 0, sizeof q);
    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    q.device = &l->dev;
    uint64_t n = 0;
    q.outputCount = &n;
    if (l->query(NULL, &q.header) != FFX_API_RETURN_OK || !n || n > 64) return -1;
    uint64_t ids[64];
    const char *names[64];
    memset(names, 0, sizeof names);
    q.outputCount = &n;
    q.versionIds = ids;
    q.versionNames = names;
    if (l->query(NULL, &q.header) != FFX_API_RETURN_OK) return -1;
    char want[4];
    snprintf(want, sizeof want, "%d.", major);
    for (uint64_t i = 0; i < n && i < 64; i++)
        if (names[i] && !strncmp(names[i], want, 2)) {
            *id = ids[i];
            rt_log("vk: FSR version %s (id %#llx) is offered", names[i], (unsigned long long)ids[i]);
            return 1;
        }
    return 0;
}

static int pick_version(Lib *l, int major, uint64_t *id) {
    return l->api == API_LOADER && l->query && offered_version(l, major, id) > 0;
}

// A context of AMD's library in *ctx (NULL on failure): of the version with the id *version, NULL what the library selects.
static ffxReturnCode_t create_upscaler(Lib *l, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, const uint64_t *version,
                                       ffxContext *ctx) {
    struct ffxCreateBackendVKDesc backend = {.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK},
                                             .deviceContext = l->dev};
    struct ffxCreateBackendVKDesc_DEPRECATED backend_old = {
        .header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_DEPRECATED},
        .vkDevice = l->dev.vkDevice, .vkPhysicalDevice = l->dev.vkPhysicalDevice, .vkDeviceProcAddr = l->dev.vkDeviceProcAddr};
    // The game picks its render size per frame (dynamic resolution), as the built-in context is told too (vk_ffx.cpp
    // up_create). The debug views need memory of their own, so they are asked for only with XC2_FSR_DEBUG_VIEW.
    uint32_t flags = FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
    if (cfg_bool("XC2_FSR_DEBUG_VIEW")) flags |= FFX_UPSCALE_ENABLE_DEBUG_VISUALIZATION;
    struct ffxCreateContextDescUpscale desc = {.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE},
                                               .flags = flags,
                                               .maxRenderSize = {w, h}, .maxUpscaleSize = {ow, oh},
                                               .fpMessage = on_message};
    struct ffxCreateContextDescUpscaleVersion ver = {
        .header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION}, .version = FFX_UPSCALER_VERSION};
    struct ffxOverrideVersion ov = {.header = {.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION}, .versionId = version ? *version : 0};
    if (l->api == API_LOADER) {
        ov.header.pNext = &backend.header;
        ver.header.pNext = version ? &ov.header : &backend.header;
        desc.header.pNext = &ver.header;
    } else {
        desc.header.pNext = &backend_old.header;
    }
    ffxReturnCode_t r = l->create(ctx, &desc.header, NULL);
    if (r != FFX_API_RETURN_OK) *ctx = NULL;
    return r;
}

// The version of a context of the 2.x loader, "" when the library does not say
static void provider_version(Lib *l, ffxContext *ctx, char *buf, size_t size) {
    struct ffxQueryGetProviderVersion pv = {.header = {.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION}};
    int ok = l->api == API_LOADER && l->query && l->query(ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName;
    snprintf(buf, size, "%s", ok ? pv.versionName : "");
}

static void free_image(VkCtx *c, int i, int p) {
    if (F.view[i][p]) vkDestroyImageView(c->device, F.view[i][p], NULL);
    if (F.img[i][p]) vmaDestroyImage(c->vma, F.img[i][p], F.alloc[i][p]);
    F.view[i][p] = VK_NULL_HANDLE;
    F.img[i][p] = VK_NULL_HANDLE;
}

static void forget_frames(void) {
    FR.valid = FR.fresh = 0;
    __atomic_add_fetch(&images_gen, 1, __ATOMIC_RELEASE);
}

static int have_context(void) { return F.ctx || F.builtin_ctx || F.use_dlss; }

static void free_context(void) {
    if (F.ctx) {
        plat_mutex_lock(&ffx_lock);
        F.l.destroy(&F.ctx, NULL);
        plat_mutex_unlock(&ffx_lock);
    }
    if (F.builtin_ctx) vk_ffx_up_destroy();
    F.ctx = NULL;
    F.builtin_ctx = 0;
    F.use_dlss = 0;
    F.last_frame = 0;
}

static void free_all(VkCtx *c) {
    free_context();
    for (int i = 0; i < IMG_N; i++)
        for (int p = 0; p < 2; p++) free_image(c, i, p);
    F.w = F.h = F.ow = F.oh = 0;
    F.pinned[0] = 0;
    forget_frames();
}

static int make_image(VkCtx *c, int i, int p, uint32_t w, uint32_t h) {
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                            .format = image_format[i], .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            // the mask is only copied into and read: R8 storage images are optional in Vulkan
                            .usage = (i == IMG_REACTIVE ? 0 : VK_IMAGE_USAGE_STORAGE_BIT) | VK_IMAGE_USAGE_SAMPLED_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    if (i == IMG_OUT && F.native_taa) {
        ci.format = VK_FORMAT_B8G8R8A8_UNORM;
        ci.usage &= ~VK_IMAGE_USAGE_STORAGE_BIT;
    }
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(c->vma, &ci, &ai, &F.img[i][p], &F.alloc[i][p], NULL) != VK_SUCCESS) {
        F.img[i][p] = VK_NULL_HANDLE;
        return 0;
    }
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = F.img[i][p],
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = ci.format,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vkCreateImageView(c->device, &vi, NULL, &F.view[i][p]) != VK_SUCCESS) {
        F.view[i][p] = VK_NULL_HANDLE;
        return 0;
    }
    return 1;
}

static void wait_idle(VkCtx *c) {   // earlier frames may still read the old images; as vk_fsr.c ensure_images
    vk_queue_lock();
    vk_device_wait_idle(c->device);
    vk_queue_unlock();
}

// The input images for targets of w x h. The game reallocates its targets at each step of its dynamic resolution, so the
// images only grow: a smaller frame uses their top left corner (renderSize), and FSR keeps its history and context. A new
// set waits for the GPU and makes a new context.
static int ensure_input(VkCtx *c, uint32_t w, uint32_t h) {
    if (F.img[IMG_COLOUR][0] && w <= F.w && h <= F.h) return 1;
    if (F.img[IMG_COLOUR][0]) wait_idle(c);
    if (w < F.w) w = F.w;
    if (h < F.h) h = F.h;
    free_all(c);
    for (int i = 0; i < IMG_N; i++)
        for (int p = 0; i != IMG_OUT && p < parities(i); p++)   // ensure_output makes the output at its own size
            if (!make_image(c, i, p, w, h)) {
                free_all(c);
                return 0;
            }
    F.w = w;
    F.h = h;
    return 1;
}

// The upscaler's context for an output of w x h and the version want (XC2_FSR_VERSION); F.version gets what it is.
static int make_context(uint32_t w, uint32_t h, const char *want) {
    if (F.l.api == API_BUILTIN) {
        F.builtin_ctx = vk_ffx_up_create(vk_ctx(), F.w, F.h, w, h);
        snprintf(F.version, sizeof F.version, "3.1.4");
        return F.builtin_ctx;
    }
    int pinned_major = 0;
    if (!strcmp(want, "4")) pinned_major = 4;
    else if (!strcmp(want, "3")) pinned_major = 3;
    uint64_t id = 0;
    int have_pin = pinned_major && pick_version(&F.l, pinned_major, &id);
    if (pinned_major && !have_pin)
        rt_log("vk: FSR version %d is not offered here; the newest one is used", pinned_major);
    ffxReturnCode_t r = FFX_API_RETURN_ERROR;
    for (int attempt = 0; attempt < 2; attempt++) {   // second: the newest 3.x, if the selected provider failed
        r = create_upscaler(&F.l, F.w, F.h, w, h, have_pin ? &id : NULL, &F.ctx);
        if (r == FFX_API_RETURN_OK) break;
        rt_log("vk: FSR: ffxCreateContext returned %u%s", r, attempt ? "" : ", trying FSR 3");
        if (!attempt && pinned_major != 3) __atomic_store_n(&no_version4, 1, __ATOMIC_RELEASE);
        if (!pick_version(&F.l, 3, &id)) break;
        have_pin = 1;
    }
    if (r != FFX_API_RETURN_OK) return 0;
    provider_version(&F.l, &F.ctx, F.version, sizeof F.version);
    if (pinned_major == 4 && F.version[0] && F.version[0] != '4') {   // the menu does not offer what does not run
        rt_log("vk: FSR 4 was asked for, FSR %s runs", F.version);
        __atomic_store_n(&no_version4, 1, __ATOMIC_RELEASE);
    }
    if (!F.version[0]) snprintf(F.version, sizeof F.version, "%s", F.l.api == API_LOADER ? "auto" : "3.1.4");
    if (F.l.query) {
        struct FfxApiEffectMemoryUsage mem;
        struct ffxQueryDescUpscaleGetGPUMemoryUsage q = {
            .header = {.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GPU_MEMORY_USAGE}, .gpuMemoryUsageUpscaler = &mem};
        if (F.l.query(&F.ctx, &q.header) == FFX_API_RETURN_OK)
            rt_log("vk: FSR %s holds %.1f MiB of GPU memory", F.version, mem.totalUsageInBytes / 1048576.0);
    }
    return 1;
}

// Both output images, the context, and the version the setting asks for. A changed setting (a new version, or auto
// where a version was pinned) makes a new context.
static int ensure_output(VkCtx *c, uint32_t w, uint32_t h) {
    const char *want = F.native_taa ? "bgra" : F.want_dlss ? "dlss" : cfg_value("XC2_FSR_VERSION");
    if (F.img[IMG_OUT][0] && F.img[IMG_OUT][1] && F.ow == w && F.oh == h &&
        F.use_dlss == F.want_dlss && !strcmp(want, F.pinned)) return 1;
    if (have_context() || F.img[IMG_OUT][0]) wait_idle(c);
    free_context();
    forget_frames();   // frame generation must not read the images freed here
    for (int p = 0; p < 2; p++) free_image(c, IMG_OUT, p);
    F.ow = F.oh = 0;
    F.pinned[0] = 0;
    for (int p = 0; p < 2; p++)
        if (!make_image(c, IMG_OUT, p, w, h)) {
            // Off for the run, as a failed context is. Left on, the stretch that calls this would retry the allocation after
            // every resolve, each retry waiting for the GPU, with the jittered picture on screen; note_picture has already
            // reset the miss counter, so MAX_MISSES would never turn FSR off.
            rt_log("vk: upscaler off: the output images (%ux%u) could not be created", w, h);
            free_image(c, IMG_OUT, 0);
            free_image(c, IMG_OUT, 1);
            off();
            return 0;
        }
    if (F.want_dlss) {
        // Streamline creates its context on first use and releases it at device teardown.
        F.use_dlss = 1;
        snprintf(F.version, sizeof F.version, "NVIDIA DLSS");
    } else {
        plat_mutex_lock(&ffx_lock);
        int made = make_context(w, h, want);
        plat_mutex_unlock(&ffx_lock);
        const char *why = "";
        if (!made && F.l.api != API_BUILTIN && vk_ffx_usable(c, &why)) {
            rt_log("vk: FSR: AMD's library made no context; the built-in FSR 3.1 takes its place");
            F.l.api = API_BUILTIN;
            __atomic_store_n(&no_version4, 1, __ATOMIC_RELEASE);
            made = make_context(w, h, want);
        }
        if (!made) {
            rt_log("vk: FSR off: no upscaler context could be created");
            __atomic_store_n(&went_off, 1, __ATOMIC_RELEASE);
            return 0;
        }
    }
    snprintf(F.pinned, sizeof F.pinned, "%s", want);
    F.ow = w;
    F.oh = h;
    F.logged = 0;
    return 1;
}

// n bytes of a bound uniform block as of the submit call, else as they are now
static const float *block_of(const p_bind_buf *u, uint64_t n) {
    if (!u->addr || (u->size && u->size < n)) return NULL;
    const void *p = vk_usnap_host(u->addr, n);
    VkMemSpan ms;
    if (!p && vk_mem_resolve(u->addr, n, &ms)) p = (const void *)(uintptr_t)u->addr;
    return p;
}

// The texture bound to fragment slot `slot`
static const VkTexImage *bound(VkExec *ex, int slot) {
    view_t v;
    int hv = 0;
    uint64_t h = ex->tex[1][slot];
    return h ? vk_texture_by_id(NVN_HANDLE_TEX(h), &v, &hv) : NULL;
}

// A view of t when it is what the resolve uses: of format `want`, or with VK_FORMAT_UNDEFINED any format with `aspect`
// (the depth format depends on the device, vk_formats.c)
static VkImageView input_view(const VkTexImage *t, VkFormat want, VkImageAspectFlags aspect) {
    if (!t || t->samples > 1 || !(t->aspect & aspect) || (want && t->format != want)) return VK_NULL_HANDLE;
    return vk_exec_target_view(t, t->format, VK_IMAGE_VIEW_TYPE_2D, aspect, 0, 0, 1, 0);
}

// Steps 2 and 3: a single-target draw that reads the picture of the step before
static void note_picture(VkExec *ex) {
    if (ex->pass_color[0] != PICTURE_FORMAT || !ex->color[0].img) return;
    const VkTexImage *in = bound(ex, 0);
    if (!in) return;
    if (F.stage == STAGE_RESOLVED && in->addr == F.scene_addr) {
        F.tone = ex->color[0].image;
        F.tone_addr = ex->color[0].img->addr;
        F.stage = STAGE_TONED;
    } else if (F.stage == STAGE_TONED && in->addr == F.tone_addr) {
        F.stage = STAGE_NONE;
        F.misses = 0;
        if (F.native_taa && (F.rw != ex->pass_w || F.rh != ex->pass_h)) {
            F.last_frame = 0;
            FR.valid = FR.fresh = 0;
            return;
        }
        if (ensure_output(vk_ctx(), ex->pass_w, ex->pass_h)) ex->fsr3_armed = VK_FSR3_UPSCALE;
        else warn_once(2, "its output could not be created");
    }
}

// The size the game drew its last 3D scene in, for the overlay (resolution.c res_sizes): the width in the upper half,
// the height in the lower one, 0 until the first scene. The replay thread writes it at every resolve, with FSR on or off.
static uint64_t scene_size;

// The resolve's uniform block holds the rendered size, whether the game chose it (dynamic resolution) or XC2_RENDER_SCALE.
static void note_scene_size(VkExec *ex) {
    const VkTexImage *scene = bound(ex, 0);
    if (!scene || scene->format != SCENE_FORMAT || !ex->color[4].img) return;   // a pass at boot has the same targets
    const float *c4 = block_of(&ex->ubo[1][1], 96);
    if (!c4) return;
    float w = c4[3 * 4], h = c4[3 * 4 + 1];
    if (!(w >= 1 && h >= 1 && w <= (float)ex->pass_w && h <= (float)ex->pass_h)) return;
    __atomic_store_n(&scene_size, (uint64_t)(uint32_t)w << 32 | (uint32_t)h, __ATOMIC_RELAXED);
}

int vk_scene_size(unsigned out[2]) {
    uint64_t s = __atomic_load_n(&scene_size, __ATOMIC_RELAXED);
    if (s) out[0] = (unsigned)(s >> 32), out[1] = (unsigned)s;
    return s != 0;
}

// The camera of the frame being recorded, for camera_cut. The game's G-buffer passes (six or more targets: two RGBA8, two
// RGB10A2, ...) bind its per-frame scene block as vertex block c3, 0x290 bytes: [0..2] the view matrix (world to view,
// rows of rotation and translation), [3..6] the jittered projection, [11..13] its inverse. Only the first such draw of a
// frame is read; the frame's resolve takes what it found.
static struct {
    int seen;              // this frame's camera was read
    float pos[3];          // in world units
    float rot[9];          // the view's rotation, rows (a roll moves no axis the camera looks along, so all three count)
    int have_last;
    float last_pos[3], last_rot[9];
    int have_step;
    float last_move, last_turn;   // the last frame's step, for the spike test in camera_cut
    int cut;               // the frame being recorded follows a cut
    int cut_pending;       // a cut no upscale has used yet: FSR's history goes at the next one (record_upscale)
} cam;

static void note_camera(VkExec *ex) {
    if (cam.seen || ex->pass_ncolor < 6 || !ex->pass_depth || ex->pass_color[0] != PICTURE_FORMAT ||
        ex->pass_color[1] != PICTURE_FORMAT || ex->pass_color[2] != VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
        ex->pass_color[3] != VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        return;
    const p_bind_buf *u = &ex->ubo[0][0];   // the vertex stage's c3
    if (u->size != 0x290) return;
    const float *v = block_of(u, 3 * 16);
    if (!v) return;
    // A rotation: rows of length 1. Anything else is not the block described above.
    for (int r = 0; r < 3; r++) {
        float n = v[r * 4] * v[r * 4] + v[r * 4 + 1] * v[r * 4 + 1] + v[r * 4 + 2] * v[r * 4 + 2];
        if (!(n > 0.98f && n < 1.02f)) return;
    }
    for (int i = 0; i < 3; i++) {   // position = -R^T t
        cam.pos[i] = -(v[0 * 4 + i] * v[3] + v[1 * 4 + i] * v[7] + v[2 * 4 + i] * v[11]);
        for (int r = 0; r < 3; r++) cam.rot[r * 3 + i] = v[r * 4 + i];
    }
    cam.seen = 1;
}

// At the resolve: whether the camera jumped since the last frame's. The game's resolve has no such signal: it relies on
// its colour clamp alone. Measured per frame on the new-game opening and a full-speed stick turn in the Argentum guild:
// play turns up to about 2 degrees and moves up to 0.13 units a frame; cutscene cameras pan up to 16 degrees and dolly up
// to 1.8 units a frame, but they speed up over several frames. The cuts were jumps of 38 to 144 degrees, and one of 17
// degrees and 3.75 units out of a steady dolly. So a cut is a turn of more than CUT_DEG degrees or a move of more than
// CUT_DIST units, or a spike: a turn of more than 8 degrees or a move of more than 1 unit that is over four times the last
// frame's (plus 1 degree or 0.1 unit). A frame without a step before it (the first after a cut, or after frames without a
// scene) gets no spike test: steady motion would look like one.
#define CUT_DEG 30.0f
#define CUT_DIST 8.0f
static void camera_cut(void) {
    cam.cut = 0;
    int step = cam.seen && cam.have_last;
    if (step) {
        float d2 = 0, tr = 0;
        for (int i = 0; i < 3; i++) {
            float d = cam.pos[i] - cam.last_pos[i];
            d2 += d * d;
        }
        // The angle of the rotation from the last view to this one: trace(R R_last^T) = 1 + 2 cos(angle)
        for (int i = 0; i < 9; i++) tr += cam.rot[i] * cam.last_rot[i];
        float c = (tr - 1.0f) * 0.5f;
        float move = sqrtf(d2), turn = acosf(c > 1 ? 1 : c < -1 ? -1 : c) * 57.29578f;
        cam.cut = turn > CUT_DEG || move > CUT_DIST ||
                  (cam.have_step && ((turn > 8.0f && turn > 4.0f * cam.last_turn + 1.0f) ||
                                     (move > 1.0f && move > 4.0f * cam.last_move + 0.1f)));
        cam.last_move = move;
        cam.last_turn = turn;
        cam.cut_pending |= cam.cut;   // kept until an upscale runs: the next frame's may be skipped
    }
    cam.have_step = step && !cam.cut;   // after a cut the next frame's step is measured from the new shot only
    cam.have_last = cam.seen;
    if (cam.seen) memcpy(cam.last_pos, cam.pos, sizeof cam.pos), memcpy(cam.last_rot, cam.rot, sizeof cam.rot);
    cam.seen = 0;
}

// The post-process anti-aliasing (vk_aa.c) of a frame FSR does not take: the resolve's target 4 and the rectangle drawn
// in it, then the tone map that reads it, as steps 1 and 2 above. Its pass is armed with VK_FSR3_AA; the filter runs on
// the tone map's target when that pass ends, before the stretch reads it, so the HUD stays out of it.
static struct {
    int armed;             // a resolve was seen; its tone map not yet
    uint64_t scene_addr;   // address of the resolve's target 4
    uint32_t rw, rh;       // the rectangle drawn in it
} aa;

static void note_aa_resolve(VkExec *ex) {
    aa.armed = 0;
    if (!vk_aa_wanted() || !ex->color[4].img) return;
    const float *c4 = block_of(&ex->ubo[1][1], 96);
    if (!c4) return;
    float w = c4[3 * 4], h = c4[3 * 4 + 1];
    if (!(w >= 1 && h >= 1 && w <= (float)ex->pass_w && h <= (float)ex->pass_h)) return;
    aa.scene_addr = ex->color[4].img->addr;
    aa.rw = (uint32_t)w;
    aa.rh = (uint32_t)h;
    aa.armed = 1;
}

static void note_aa_picture(VkExec *ex) {
    if (ex->pass_color[0] != PICTURE_FORMAT || !ex->color[0].img || ex->fsr3_armed) return;
    const VkTexImage *in = bound(ex, 0);
    if (!in || in->addr != aa.scene_addr) return;
    aa.armed = 0;
    ex->fsr3_armed = VK_FSR3_AA;
}

// The frame loses its anti-aliasing rather than filter some other draw's target
void vk_fsr3_skipped(void) { aa.armed = 0; }

static void note_resolve(VkExec *ex, int unfinished);

static int event_view(void) {
    int title_up;
    return frame_menu_kind(&title_up) == 2 && !title_up;
}

// Events can draw a second view before presenting (e.g. a 23.9 degree camera followed
// by a 40 degree camera). Only the first completed upscale owns the single FSR history.
// Leave subsequent views on the game's resolve, including its original colour output.
static int secondary_event_view(uint64_t frame) {
    if (!F.last_ns || F.last_frame != frame || !event_view()) return 0;
    cam.seen = 0;   // discard this camera without advancing the primary camera's cut detector
    return 1;
}

void vk_fsr3_note(VkExec *ex) {
    if (ex->pass_ncolor == 1) {
        if (F.stage) note_picture(ex);
        else if (aa.armed) note_aa_picture(ex);
        return;
    }
    note_camera(ex);
    if (ex->pass_ncolor != 5 || ex->pass_depth || ex->pass_color[0] != SCENE_FORMAT || ex->pass_color[1] != SCENE_FORMAT ||
        ex->pass_color[2] != PICTURE_FORMAT || ex->pass_color[3] != VK_FORMAT_R16_SFLOAT ||
        ex->pass_color[4] != SCENE_FORMAT)
        return;
    int unfinished = F.stage != STAGE_NONE;
    F.stage = STAGE_NONE;
    note_scene_size(ex);   // The current view's dimensions are independent of history ownership.
    if (secondary_event_view(__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED))) {
        note_aa_resolve(ex);
        return;
    }
    camera_cut();
    note_resolve(ex, unfinished);
    // Where FSR takes the frame it has the picture: it wants the jittered frames unfiltered
    if (ex->fsr3_armed == VK_FSR3_RESOLVE) aa.armed = 0;
    else note_aa_resolve(ex);
}

// Step 1, or the bypass of the game's temporal resolve when its anti-aliasing is off
static void note_resolve(VkExec *ex, int unfinished) {
    if (vk_scene_aa_off()) {
        view_t scene_view;
        int has_scene_view = 0;
        const VkTexImage *scene = vk_texture_by_id(NVN_HANDLE_TEX(ex->tex[1][0]), &scene_view, &has_scene_view);
        const float *c4 = block_of(&ex->ubo[1][1], 96);
        const VkExecTarget *out = &ex->color[4];
        // Keep the original draw and its history outputs. Only its final scene is replaced;
        // the tone map, bloom, scaling and HUD continue through the game's normal path.
        if (!scene || scene->format != SCENE_FORMAT || scene->samples > 1 ||
            scene->type != VK_IMAGE_TYPE_2D || scene->layers != 1 ||
            !(scene->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
            (has_scene_view && ((scene_view.set_levels && scene_view.base_level) ||
                                (scene_view.set_layers && scene_view.min_layer) || scene_view.set_format)) ||
            !input_view(bound(ex, 7), VK_FORMAT_UNDEFINED, VK_IMAGE_ASPECT_DEPTH_BIT) ||
            !input_view(bound(ex, 4), VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_IMAGE_ASPECT_COLOR_BIT) ||
            !out->img || !out->image || out->samples > 1 || out->is3d || out->layers != 1 ||
            !(out->img->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) || scene->image == out->image || (ex->fbl_mask & (1u << 4)) || !c4)
            return;
        // Another attachment can alias the sampled image. Its feedback-loop layout
        // cannot be passed to vkCmdCopyImage as GENERAL.
        for (uint32_t i = 0; i < ex->pass_ncolor; i++)
            if ((ex->fbl_mask & (1u << i)) && ex->color[i].image == scene->image) return;
        float w = c4[12], h = c4[13];
        if (!(w >= 1 && h >= 1 && w <= ex->pass_w && h <= ex->pass_h &&
              w <= scene->width && h <= scene->height && w <= out->width && h <= out->height)) return;
        static unsigned noted;
        if (noted < 4) {
            rt_log("vk: game TAA bypass %ux%u, camera jitter %.9g %.9g",
                   (unsigned)w, (unsigned)h, c4[8], c4[9]);
            noted++;
        }
        unfiltered.image = scene->image;
        unfiltered.w = (uint32_t)w;
        unfiltered.h = (uint32_t)h;
        ex->fsr3_armed = VK_FSR3_BYPASS;
        return;
    }
    F.want_dlss = dlss_wanted();
    if (!F.want_dlss && (!cfg_bool("XC2_FSR3") || __atomic_load_n(&went_off, __ATOMIC_ACQUIRE))) {
        F.last_frame = 0;
        return;
    }
    VkCtx *c = vk_ctx();
    if (!F.tried && !init(c)) off();
    if (!F.ok) return;
    if (!F.want_dlss && !init_fsr(c)) {
        __atomic_store_n(&went_off, 1, __ATOMIC_RELEASE);
        return;
    }
    const VkTexImage *scene = bound(ex, 0);
    F.in[0] = input_view(bound(ex, 7), VK_FORMAT_UNDEFINED, VK_IMAGE_ASPECT_DEPTH_BIT);
    F.in[1] = input_view(bound(ex, 4), VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!scene || scene->format != SCENE_FORMAT || !F.in[0] || !F.in[1] || !ex->color[4].img)
        return;   // not the resolve: a pass at boot has the same targets
    if (unfinished && ++F.misses >= MAX_MISSES) {
        rt_log("vk: upscaler off: the tone map or the stretch to the output size was not found");
        off();
        return;
    }
    const float *c4 = block_of(&ex->ubo[1][1], 96), *c3 = block_of(&ex->ubo[0][0], 48);
    if (!c4 || c4[3 * 4] < 1.0f || c4[3 * 4 + 1] < 1.0f || c4[5 * 4 + 2] <= 0.0f)
        return warn_once(1, "the resolve's uniform block is not readable");
    if (!ensure_input(c, ex->pass_w, ex->pass_h)) return warn_once(4, "its images could not be created");
    F.par ^= 1;
    vk_sl_dlssg_before_write(F.img[IMG_DEPTH][F.par]);
    F.rw = (uint32_t)c4[3 * 4] < F.w ? (uint32_t)c4[3 * 4] : F.w;
    F.rh = (uint32_t)c4[3 * 4 + 1] < F.h ? (uint32_t)c4[3 * 4 + 1] : F.h;
    int native_taa = 0;
    if (F.native_supported && F.want_dlss && vk_sl_dlssg_wanted() && !strcmp(cfg_value("XC2_RENDER_SCALE"), "100")) {
        unsigned output[2], scene_size_px[2];
        res_sizes(output, scene_size_px);
        native_taa = c4[3 * 4] == output[0] && c4[3 * 4 + 1] == output[1] &&
                     ex->pass_w == output[0] && ex->pass_h == output[1];
    }
    if (F.native_taa != native_taa) {
        F.native_taa = native_taa;
        F.last_frame = 0;
        F.logged = 0;
        FR.valid = FR.fresh = 0;
    }
    // The projection moves the picture by -2 * c4[2].x in x and -2 * c4[2].y in y, in device coordinates with y up. FSR
    // takes pixels, and its y runs down the picture. Checked in Goldmouth: of the four sign choices this is the sharpest.
    F.jitter[0] = -c4[2 * 4] * (float)F.rw;
    F.jitter[1] = c4[2 * 4 + 1] * (float)F.rh;
    F.to_pixels[0] = c4[4 * 4];
    F.to_pixels[1] = c4[4 * 4 + 1];
    F.far_z = c4[5 * 4 + 2];
    F.near_z = c4[5 * 4 + 1] / F.far_z;
    F.fov = c3 && c3[2 * 4 + 1] > 0.0f ? 2.0f * atanf(c3[2 * 4 + 1]) : FOV_DEFAULT;
    // Texture slot 9: the game's reactivity mask. Its alpha-blended effects drawn at half size (particles, smoke) write
    // their coverage into it as they are put over the scene, and the resolve takes at least that share of the current
    // frame there (max(mask, ...) of its blend weight). FSR's reactive mask means the same, so it gets this one.
    // XC2_FSR_REACTIVE=0 leaves it out (a test).
    const VkTexImage *mask = bound(ex, 9);
    F.mask = mask && mask->format == VK_FORMAT_R8_UNORM && mask->samples <= 1 && mask->type == VK_IMAGE_TYPE_2D &&
             (mask->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) && mask->width >= F.rw && mask->height >= F.rh &&
             cfg_bool("XC2_FSR_REACTIVE") ? mask->image : VK_NULL_HANDLE;
    F.scene = scene->image;
    F.scene_addr = ex->color[4].img->addr;
    F.stage = STAGE_RESOLVED;
    ex->fsr3_armed = VK_FSR3_RESOLVE;
}

static void memory_and_images(VkCommandBuffer cb, const VkImageMemoryBarrier2 *images, uint32_t count) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb,
                          .imageMemoryBarrierCount = count, .pImageMemoryBarriers = images};
    vkCmdPipelineBarrier2(cb, &d);
}

static void memory_barrier(VkCommandBuffer cb) {
    memory_and_images(cb, NULL, 0);
}

static VkImageMemoryBarrier2 layout_change(VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    return b;
}

static void image_layout(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b = layout_change(img, from, to);
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                          .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &d);
}

static void resolve_barriers(VkCommandBuffer cb, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 images[] = {layout_change(F.img[IMG_DEPTH][F.par], from, to),
                                      layout_change(F.img[IMG_MOTION][F.par], from, to)};
    memory_and_images(cb, images, 2);
}

#include "vk_rtao.h"

static void copy_picture(VkCommandBuffer cb, VkImage src, VkImage dst, VkImageLayout dst_layout, const VkExecTarget *t) {
    VkImageCopy r = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, t ? t->level : 0, t ? t->base_layer : 0, 1},
                     .extent = {F.rw, F.rh, 1}};
    vkCmdCopyImage(cb, src, VK_IMAGE_LAYOUT_GENERAL, dst, dst_layout, 1, &r);
}

// Step 1: depth and motion into the upscaler's images, the jittered scene into target 4
static void record_resolve(VkExec *ex) {
    const VkExecTarget *out = &ex->color[4];
    VkCommandBuffer cb = ex->cb;
    if (!out->image || ex->fbl_mask >> 4 & 1) {   // a target in the feedback layout: the game's picture goes on
        F.stage = STAGE_NONE;
        return;
    }
    if (F.native_taa) {
        resolve_barriers(cb, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    } else {
        memory_barrier(cb);
        image_layout(cb, F.img[IMG_DEPTH][F.par], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        image_layout(cb, F.img[IMG_MOTION][F.par], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    }
    VkDescriptorImageInfo ii[4];
    VkWriteDescriptorSet w[4];
    for (uint32_t i = 0; i < 4; i++) {
        ii[i] = i < 2 ? (VkDescriptorImageInfo){F.sampler, F.in[i], VK_IMAGE_LAYOUT_GENERAL}
                      : (VkDescriptorImageInfo){VK_NULL_HANDLE, F.view[IMG_DEPTH + i - 2][F.par], VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1,
                                      .descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                              : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                      .pImageInfo = &ii[i]};
    }
    struct { int32_t w, h; float x, y; } pc = {(int32_t)F.rw, (int32_t)F.rh, F.to_pixels[0], F.to_pixels[1]};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, F.prep);
    rec_push(F.push, cb, VK_PIPELINE_BIND_POINT_COMPUTE, F.layout, 0, 4, w);
    vkCmdPushConstants(cb, F.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cb, (F.rw + 7) / 8, (F.rh + 7) / 8, 1);
    if (!F.native_taa) copy_picture(cb, F.scene, out->image, VK_IMAGE_LAYOUT_GENERAL, out);
    F.have_mask = !F.want_dlss && F.mask != VK_NULL_HANDLE;
    if (F.have_mask) {   // copied as depth and motion are: the game may reuse its image before the upscale runs
        image_layout(cb, F.img[IMG_REACTIVE][0], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        copy_picture(cb, F.mask, F.img[IMG_REACTIVE][0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, NULL);
        image_layout(cb, F.img[IMG_REACTIVE][0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    if (F.native_taa) {
        resolve_barriers(cb, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    } else {
        image_layout(cb, F.img[IMG_DEPTH][F.par], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        image_layout(cb, F.img[IMG_MOTION][F.par], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        memory_barrier(cb);
    }
}

static struct FfxApiResource resource(int i, int p, uint32_t usage, uint32_t state) {
    return (struct FfxApiResource){.resource = F.img[i][p], .state = state,
                                   .description = {.type = FFX_API_RESOURCE_TYPE_TEXTURE2D, .format = surface_format[i],
                                                   .width = i == IMG_OUT ? F.ow : F.w, .height = i == IMG_OUT ? F.oh : F.h,
                                                   .depth = 1, .mipCount = 1, .usage = usage}};
}

// The upscaler's dispatch for the frame F describes. reset clears its history (a camera cut, or the first frame). 1 on
// success.
static int dispatch_upscale(VkCommandBuffer cb, int reset, float ms, uint64_t sl_frame_id) {
    if (F.use_dlss) {
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VkSlUpscaleParams up = {
            .color_in = F.img[IMG_COLOUR][0], .color_out = F.img[IMG_OUT][F.par],
            .depth = F.img[IMG_DEPTH][F.par], .mvec = F.img[IMG_MOTION][F.par],
            .color_in_view = F.view[IMG_COLOUR][0], .color_out_view = F.view[IMG_OUT][F.par],
            .depth_view = F.view[IMG_DEPTH][F.par], .mvec_view = F.view[IMG_MOTION][F.par],
            .color_in_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, .color_out_layout = VK_IMAGE_LAYOUT_GENERAL,
            .depth_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, .mvec_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .color_in_fmt = image_format[IMG_COLOUR], .color_out_fmt = image_format[IMG_OUT],
            .depth_fmt = image_format[IMG_DEPTH], .mvec_fmt = image_format[IMG_MOTION],
            .color_in_usage = usage, .color_out_usage = usage, .depth_usage = usage, .mvec_usage = usage,
            .img_w = F.w, .img_h = F.h, .rw = F.rw, .rh = F.rh, .ow = F.ow, .oh = F.oh,
            .jitter = {F.jitter[0], F.jitter[1]}, .near_z = F.near_z, .far_z = F.far_z, .fov = F.fov,
            .reset = reset, .frame_id = sl_frame_id,
        };
        rec_drain();   // Streamline records directly into the command buffer. Flush queued copies and barriers first.
        return vk_sl_dlss_upscale(cb, &up);
    }
    // XC2_FSR_SHARPNESS (0..100, live): FSR's own sharpening (RCAS on its output), 0 leaves that pass out. The game has a
    // sharpening pass of its own (XC2_NO_GAME_SHARPEN), so this one is off by default.
    int sharp_pct = cfg_int("XC2_FSR_SHARPNESS");
    float sharpness = sharp_pct <= 0 ? 0.0f : sharp_pct >= 100 ? 1.0f : (float)sharp_pct / 100.0f;
    int debug_view = cfg_bool("XC2_FSR_DEBUG_VIEW");
    if (F.l.api == API_BUILTIN) {
        VkFfxUpscale u = {.colour = F.img[IMG_COLOUR][0], .depth = F.img[IMG_DEPTH][F.par], .motion = F.img[IMG_MOTION][F.par],
                          .out = F.img[IMG_OUT][F.par], .w = F.w, .h = F.h, .rw = F.rw, .rh = F.rh, .ow = F.ow, .oh = F.oh,
                          .jitter = {F.jitter[0], F.jitter[1]}, .near_z = F.near_z, .far_z = F.far_z, .fov = F.fov,
                          .frame_ms = ms, .reset = reset, .sharpness = sharpness, .debug_view = debug_view,
                          .reactive = F.have_mask ? F.img[IMG_REACTIVE][0] : VK_NULL_HANDLE,
                          .fence = vk_exec_recording_fence()};
        rec_drain();   // as below
        return vk_ffx_up_dispatch(cb, &u);
    }
    struct ffxDispatchDescUpscale d = {
        .header = {.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE}, .commandList = cb,
        .color = resource(IMG_COLOUR, 0, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ),
        .depth = resource(IMG_DEPTH, F.par, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ),
        .motionVectors = resource(IMG_MOTION, F.par, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ),
        .output = resource(IMG_OUT, F.par, FFX_API_RESOURCE_USAGE_UAV, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS),
        .jitterOffset = {F.jitter[0], F.jitter[1]}, .motionVectorScale = {1.0f, 1.0f}, .renderSize = {F.rw, F.rh},
        .upscaleSize = {F.ow, F.oh}, .enableSharpening = sharpness > 0.0f, .sharpness = sharpness, .frameTimeDelta = ms,
        .preExposure = 1.0f, .reset = reset != 0, .cameraNear = F.near_z,
        .cameraFar = F.far_z, .cameraFovAngleVertical = F.fov, .viewSpaceToMetersFactor = 1.0f,
        .flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB | (debug_view ? FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW : 0)};
    if (F.have_mask)
        d.reactive = resource(IMG_REACTIVE, 0, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    rec_drain();   // the library's calls come after everything queued so far, on this thread
    plat_mutex_lock(&ffx_lock);
    ffxReturnCode_t r = F.l.dispatch(&F.ctx, &d.header);
    plat_mutex_unlock(&ffx_lock);
    if (r != FFX_API_RETURN_OK) rt_log("vk: FSR: ffxDispatch returned %u", r);
    return r == FFX_API_RETURN_OK;
}

// Step 3: the tone-mapped picture to the output size, over what the stretch drew
static void copy_native_scene(VkCommandBuffer cb, const VkExecTarget *out) {
    VkImageBlit region = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, out->level, out->base_layer, 1},
                          .srcOffsets = {{0, 0, 0}, {(int)F.ow, (int)F.oh, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .dstOffsets = {{0, 0, 0}, {(int)F.ow, (int)F.oh, 1}}};
    VkImageMemoryBarrier2 output = layout_change(F.img[IMG_OUT][F.par], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    memory_and_images(cb, &output, 1);
    vkCmdBlitImage(cb, out->image, VK_IMAGE_LAYOUT_GENERAL, F.img[IMG_OUT][F.par], VK_IMAGE_LAYOUT_GENERAL, 1,
                   &region, VK_FILTER_NEAREST);
    memory_barrier(cb);
}

static void record_upscale(VkExec *ex) {
    const VkExecTarget *out = &ex->color[0];
    VkCommandBuffer cb = ex->cb;
    if (!have_context() || !out->image || ex->fbl_mask & 1) return;
    if (F.native_taa && (!out->img || !(out->img->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
                        out->samples > 1 || out->is3d || out->layers != 1 || out->width < F.ow || out->height < F.oh ||
                        out->img->format != PICTURE_FORMAT || out->img->image != out->image)) {
        F.last_frame = 0;
        FR.valid = FR.fresh = 0;
        return;
    }
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), now = kern_now_ns();
    // A gap means the setting was off or the game drew no scene for a while: the history would not match the picture
    int reset = !F.last_frame || frame > F.last_frame + 2;
    float ms = reset ? 16.7f : (float)(now - F.last_ns) / 1e6f;   // a cut below still has a measured frame time
    if (cam.cut_pending && !reset) {   // a camera cut: the history shows another place
        reset = 1;
        static unsigned noted;
        if (noted++ < 8) rt_log("vk: %s history reset at a camera cut (frame %llu)",
                                F.use_dlss ? "DLSS" : "FSR", (unsigned long long)frame);
    }
    cam.cut_pending = 0;
    uint64_t sl_frame_id = vk_sl_replay_frame();
    if (F.native_taa) {
        if (!F.logged) {
            F.logged = 1;
            rt_log("vk: game TAA %ux%u -> %ux%u, DLSS-G inputs without SR, jitter %.3f %.3f",
                   F.rw, F.rh, F.ow, F.oh, F.jitter[0], F.jitter[1]);
        }
        copy_native_scene(cb, out);
        goto publish;
    }
    if (!F.logged) {
        F.logged = 1;
        rt_log("vk: %s%s upscales %ux%u to %ux%u: near %g far %g, fov %.1f degrees, jitter %.3f %.3f",
               F.use_dlss ? "" : "FSR ", F.version, F.rw, F.rh,
               F.ow, F.oh, F.near_z, F.far_z, F.fov * 57.29578f, F.jitter[0], F.jitter[1]);
    }
    memory_barrier(cb);
    image_layout(cb, F.img[IMG_COLOUR][0], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    copy_picture(cb, F.tone, F.img[IMG_COLOUR][0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, NULL);
    unsigned effects = F.use_dlss ? 0 : vk_ray_effects();
    // In-engine dialogue has depth. Decoded movies do not. Leave their original grading intact.
    if (effects && movie_playing()) effects = 0;
    if (effects && event_view()) effects |= 8u;
    if (effects && rtao_ready(vk_ctx(), effects)) {
        image_layout(cb, F.img[IMG_COLOUR][0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        rtao_record(cb, effects);
        image_layout(cb, F.img[IMG_COLOUR][0], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    } else {
        image_layout(cb, F.img[IMG_COLOUR][0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    image_layout(cb, F.img[IMG_OUT][F.par], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    if (!dispatch_upscale(cb, reset, ms, sl_frame_id)) {
        rt_log("vk: %s off: the upscale could not be recorded", F.use_dlss ? "DLSS" : "FSR");
        if (F.use_dlss) __atomic_store_n(&dlss_failed, 1, __ATOMIC_RELEASE);
        else __atomic_store_n(&went_off, 1, __ATOMIC_RELEASE);
        forget_frames();
        return;
    }
    plat_mutex_lock(&status_lock);
    // Report the active provider so the menu only marks an FSR version as tested when FSR ran.
    if (F.use_dlss) {
        dlss_status_ns = kern_now_ns();
        status_ns = 0;
    } else {
        if (strcmp(status_version, F.version)) snprintf(status_version, sizeof status_version, "%s", F.version);
        status_ns = kern_now_ns();
        dlss_status_ns = 0;
    }
    plat_mutex_unlock(&status_lock);
    memory_barrier(cb);
    // FSR 4.1.2 leaves the output's alpha at 0 where FSR 3.1 writes 1, and the Blade binding and resonance screens blend
    // the 3D picture onto black with its alpha: without this pass they show no character (issue 228).
    VkDescriptorImageInfo oi = {VK_NULL_HANDLE, F.view[IMG_OUT][F.par], VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet ow = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 2, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &oi};
    int32_t size[2] = {(int32_t)F.ow, (int32_t)F.oh};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, F.alpha);
    rec_push(F.push, cb, VK_PIPELINE_BIND_POINT_COMPUTE, F.layout, 0, 1, &ow);
    vkCmdPushConstants(cb, F.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof size, size);
    vkCmdDispatch(cb, (F.ow + 7) / 8, (F.oh + 7) / 8, 1);
    memory_barrier(cb);
    VkImageBlit region = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .srcOffsets = {{0, 0, 0}, {(int)F.ow, (int)F.oh, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, out->level, out->base_layer, 1},
                          .dstOffsets = {{0, 0, 0}, {(int)F.ow, (int)F.oh, 1}}};
    vkCmdBlitImage(cb, F.img[IMG_OUT][F.par], VK_IMAGE_LAYOUT_GENERAL, out->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region,
                   VK_FILTER_NEAREST);
    memory_barrier(cb);
publish:
    F.last_frame = frame;
    F.last_ns = now;
    // This frame, for frame generation: the depth and motion it reads, and the scene without the HUD it interpolates.
    FR = (VkFsrFrame){.valid = 1, .fresh = 1, .gen = __atomic_load_n(&images_gen, __ATOMIC_ACQUIRE),
                      .hudless_format = F.native_taa ? VK_FORMAT_B8G8R8A8_UNORM : image_format[IMG_OUT],
                      .depth = F.img[IMG_DEPTH][F.par], .motion = F.img[IMG_MOTION][F.par], .hudless = F.img[IMG_OUT][F.par],
                      .depth_view = F.view[IMG_DEPTH][F.par], .motion_view = F.view[IMG_MOTION][F.par],
                      .hudless_view = F.view[IMG_OUT][F.par], .sl_frame_id = sl_frame_id,
                      .w = F.w, .h = F.h, .rw = F.rw, .rh = F.rh, .ow = F.ow, .oh = F.oh, .jitter = {F.jitter[0], F.jitter[1]},
                      .near_z = F.near_z, .far_z = F.far_z, .fov = F.fov, .frame_ms = ms, .reset = reset};
}

void vk_fsr3_resolve(VkExec *ex) {
    int step = ex->fsr3_armed;
    ex->fsr3_armed = 0;
    if (step == VK_FSR3_BYPASS) {
        const VkExecTarget *out = &ex->color[4];
        VkImageCopy r = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, out->level, out->base_layer, 1},
                        .extent = {unfiltered.w, unfiltered.h, 1}};
        memory_barrier(ex->cb);
        vkCmdCopyImage(ex->cb, unfiltered.image, VK_IMAGE_LAYOUT_GENERAL, out->image,
                       VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        memory_barrier(ex->cb);
        ex->recorded += 3;
        return;
    }
    if (step == VK_FSR3_AA) {
        if (vk_aa_record(ex, aa.rw, aa.rh)) vk_exec_draw_new_cb();   // as below: its pipeline replaced the replay's
        return;
    }
    if (step == VK_FSR3_RESOLVE) record_resolve(ex);
    else record_upscale(ex);
    ex->recorded += 8;
    vk_exec_draw_new_cb();   // the pipelines and descriptors of this work replaced what the replay had bound
}

// The bias that brings the materials' mip levels back to the output size. The GPU chooses a level by how fast the texture
// moves across the rendered pixels, so at half the size it takes a level of half the detail, which no upscaler can bring
// back; with FSR the scene is sampled at other points every frame and the finer level does not shimmer as it would
// without. AMD's guide: log2(render size / output size) - 1. XC2_FSR_MIP_BIAS: 2 that, 1 without the - 1, 0 none. In
// steps of a quarter, as dynamic resolution would make a sampler for every size. Replay thread.
static float mip_bias(void) {
    int how = cfg_int("XC2_FSR_MIP_BIAS");
    if (!how || !FR.rw || !FR.ow) return 0.0f;
    float b = log2f((float)FR.rw / (float)FR.ow) - (how > 1 ? 1.0f : 0.0f);
    return roundf(b * 4.0f) / 4.0f;
}

// The length of the camera jitter (recomp/patches-v301.txt, set xc2jit). AMD's guide: 8 * (output size / render size)^2
// positions, so that every output pixel is sampled as often as at the full size. The table is written before the game
// runs, as the patched code reads it with FSR off too.
#define JITTER_MAX 72    // three times the size, more than a render scale gives
#define JITTER_TABLE 80
// The page's +0xc00 holds the count word, +0xc08 the table. Below +0xc00 lies the jiggle bones' retention table
// (frame_rate.c xc2_retention_store), whose patched read reaches +0xbff.
#define JITTER_WORD_OFFSET 0xc00
#define JITTER_TABLE_OFFSET 0xc08
static uint64_t *jitter_word;   // the patch page's JITTER_WORD_OFFSET; NULL without the set

static float halton(unsigned i, unsigned base) {
    float f = 1.0f, r = 0.0f;
    for (; i; i /= base) f /= (float)base, r += f * (float)(i % base);
    return r;
}

void vk_fsr3_jitter_init(void) {
    uint8_t *page = rt_patch_page();
    int requested = !cfg_bool("XC2_GAME_TAA");
    if (!page || !rt_patch_enabled(rt_patch_set("xc2jit"))) {
        if (requested) rt_log("vk: game TAA stays on: its camera jitter patch is unavailable");
        return;
    }
    __atomic_store_n(&scene_aa_off, requested, __ATOMIC_RELEASE);
    float t[JITTER_TABLE][2];
    // main+0x7e45d4 subtracts 0.5 from each table coordinate. Center every entry,
    // including indices left from a longer sequence, to remove projection jitter.
    for (unsigned i = 0; i < JITTER_TABLE; i++) {
        t[i][0] = requested ? 0.5f : halton(i + 1, 2);
        t[i][1] = requested ? 0.5f : halton(i + 1, 3);
    }
    if (vk_scene_aa_off()) rt_log("vk: game temporal AA off; centered camera samples, temporal upscaling and frame generation disabled");
    _Static_assert(JITTER_TABLE_OFFSET + sizeof t <= 0xfd0, "the jitter table runs into ov_inflate.c's slot");
    memcpy(page + JITTER_TABLE_OFFSET, t, sizeof t);
    jitter_word = (uint64_t *)(page + JITTER_WORD_OFFSET);
}

// FSR upscales (or not): the game's jitter takes as many positions as it needs, or the game's own number.
static void jitter_phases(int on) {
    uint64_t v = 0;
    if (!jitter_word) return;
    if (on && FR.rw && FR.ow) {
        float n = (float)FR.ow / (float)FR.rw;
        int phases = (int)ceilf(8.0f * n * n - 0.01f);
        v = (uint64_t)(phases < 8 ? 8 : phases > JITTER_MAX ? JITTER_MAX : phases) << 32 | 0xffffffffu;
    }
    __atomic_store_n(jitter_word, v, __ATOMIC_RELAXED);
}

// At every present. A frame's materials are drawn before FSR is recorded, so they take the bias of the frame before, and
// the game moves the camera by the count of an earlier one.
void vk_fsr3_frame_take(VkFsrFrame *out) {
    int on = FR.valid && FR.fresh && !F.native_taa;
    vk_sampler_scene_bias(on ? mip_bias() : 0.0f);
    jitter_phases(on);
    *out = FR;
    FR.fresh = 0;
}

void vk_fsr3_frame_show(const VkFsrFrame *fr) {
    FR_shown = *fr;
    if (fr->gen != __atomic_load_n(&images_gen, __ATOMIC_ACQUIRE)) FR_shown.valid = 0;
}

int vk_fsr3_frame_get(VkFsrFrame *out) {
    if (!FR_shown.valid) return 0;
    *out = FR_shown;
    return 1;
}

void vk_fsr3_release(void) {
    VkCtx *c = vk_ctx();
    if (check_thread) plat_thread_join(check_thread);   // it uses the device
    check_thread = NULL;
    check_stage = CHECK_NONE;
    if (!c || !F.tried) return;
    rtao_release(c);
    free_all(c);
    if (F.prep) vkDestroyPipeline(c->device, F.prep, NULL);
    if (F.alpha) vkDestroyPipeline(c->device, F.alpha, NULL);
    if (F.sampler) vkDestroySampler(c->device, F.sampler, NULL);
    if (F.layout) vkDestroyPipelineLayout(c->device, F.layout, NULL);
    if (F.dsl) vkDestroyDescriptorSetLayout(c->device, F.dsl, NULL);
    memset(&F, 0, sizeof F);
    memset(&FR, 0, sizeof FR);
    memset(&FR_shown, 0, sizeof FR_shown);
    __atomic_store_n(&went_off, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&dlss_failed, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&no_version4, 0, __ATOMIC_RELEASE);
    plat_mutex_lock(&status_lock);
    status_ns = dlss_status_ns = 0;
    plat_mutex_unlock(&status_lock);
}

// Which of the two libraries init accepts are next to the executable: bit 0 the AMD FSR SDK 2.x loader (which frame
// generation and the version choice need too), bit 1 the FidelityFX SDK 1.1.4 library. Nothing is loaded here; init
// does that on the replay thread once FSR is turned on. They are Windows DLLs: elsewhere, and with XC2_FSR_BUILTIN=1,
// there is none. The answer is kept: the files do not come and go while the game runs.
int vk_fsr3_libraries(void) {
    static int have = -1;
    if (have < 0) {
        char path[1024];
        int bits = 0;
#ifdef _WIN32
        if (builtin_only()) return have = 0;
#endif
        if (library_path(FFX_LOADER, path, sizeof path) && plat_file_exists(path)) bits |= 1;
        if (library_path(FFX_LEGACY, path, sizeof path) && plat_file_exists(path)) bits |= 2;
#ifndef _WIN32
        bits = 0;
#endif
        have = bits;
    }
    return have;
}

int vk_fsr3_state(void) {
    static int usable = -1;   // of the device, which stays the same for the run
    VkCtx *c = vk_ctx();
    if (usable < 0 && c) {
        const char *why;
        usable = device_ok(c) && (vk_fsr3_libraries() || vk_ffx_usable(c, &why));
    }
    if (!usable) return VK_FSR_NO_DEVICE;
    return __atomic_load_n(&went_off, __ATOMIC_ACQUIRE) ? VK_FSR_FAILED : VK_FSR_OK;
}

// What the menu goes by: whether FSR, FSR 4 and frame generation load here, found out by loading them. A file beside the
// executable or a feature the device reports is not enough. The check makes each context at a small size and destroys
// it, on a thread of its own as that can take a while, when the menu first asks: who never opens the menu does not load
// a library they do not use.

// 1 when AMD's library gives a context of the major version (0: any); it is destroyed under the queue lock, as the library
// may wait for the device then.
static int check_context(Lib *l, int major) {
    ffxContext x = NULL;
    uint64_t id = 0;
    char ver[64] = "";
    plat_mutex_lock(&ffx_lock);
    int ok = (!major || pick_version(l, major, &id)) &&
             create_upscaler(l, 320, 180, 640, 360, major ? &id : NULL, &x) == FFX_API_RETURN_OK;
    if (ok) provider_version(l, &x, ver, sizeof ver);
    plat_mutex_unlock(&ffx_lock);
    if (!ok) return 0;
    vk_queue_lock();
    plat_mutex_lock(&ffx_lock);
    l->destroy(&x, NULL);
    plat_mutex_unlock(&ffx_lock);
    vk_queue_unlock();
    return !major || ver[0] == '0' + major;
}

// running: FSR upscales already, which shows that it loads
static int check_upscaler(VkCtx *c, int running, int *four) {
    Lib l = {0};
    *four = 0;
    if (!device_ok(c)) return 0;
    plat_mutex_lock(&ffx_lock);
    int lib = vk_fsr3_libraries() && load_library(c, &l);
    plat_mutex_unlock(&ffx_lock);
    int ok = running || (lib && (check_context(&l, 0) || check_context(&l, 3)));
    if (lib) *four = check_context(&l, 4);
    const char *why;
    return ok || (vk_ffx_usable(c, &why) && vk_ffx_up_check(c));
}

static void check_main(void *arg) {
    VkCtx *c = arg;
    uint64_t t0 = kern_now_ns();
    check_up = check_upscaler(c, check_up_runs, &check_four);
    check_fg = vk_fg_check(c, check_fg_runs);
    rt_log("vk: FSR check: FSR %s, FSR 4 %s, frame generation %s (%.0f ms)", check_up ? "loads" : "does not load",
           check_four ? "loads" : "does not load", check_fg & 1 ? "loads from AMD's library" : check_fg ? "loads, built in"
           : "does not load", (double)(kern_now_ns() - t0) / 1e6);
    __atomic_store_n(&check_stage, CHECK_DONE, __ATOMIC_RELEASE);
}

static int check_done(void) {
    VkCtx *c = vk_ctx();
    if (__atomic_load_n(&check_stage, __ATOMIC_ACQUIRE) == CHECK_NONE && c) {
        char ver[64];
        __atomic_store_n(&check_stage, CHECK_RUNS, __ATOMIC_RELAXED);   // before its thread, which only moves it on
        check_up_runs = vk_fsr3_shown(ver, sizeof ver);
        check_fg_runs = vk_fg_active();
        check_thread = plat_thread_new(check_main, c, "fsr_check");
    }
    return __atomic_load_n(&check_stage, __ATOMIC_ACQUIRE) == CHECK_DONE;
}

int vk_fsr3_ready(void) {
    if (vk_scene_aa_off()) return 0;
    char ver[64];
    int done = check_done();
    if (vk_fsr3_state() != VK_FSR_OK) return 0;
    return vk_fsr3_shown(ver, sizeof ver) || (done && check_up) ? 1 : done || !check_thread ? 0 : -1;
}

int vk_fsr3_version4(void) { return check_done() && check_four && !__atomic_load_n(&no_version4, __ATOMIC_ACQUIRE); }

int vk_fg_ready(void) { return vk_fg_running() || (check_done() && vk_fg_loads(check_fg)); }

// 1 with the provider version ("4.1.2", "3.1.4") in buf when FSR upscaled a frame within the last second; 0 when it did
// not (turned off, no library, failed, or no 3D scene to upscale, as on a loading screen).
int vk_fsr3_shown(char *buf, size_t size) {
    plat_mutex_lock(&status_lock);
    uint64_t now = kern_now_ns();   // under the lock: read before it, it could be older than status_ns
    int on = status_ns && now - status_ns < 1000000000ull;
    if (on && size) snprintf(buf, size, "%s", status_version);
    plat_mutex_unlock(&status_lock);
    return on;
}

int vk_dlss_shown(void) {
    plat_mutex_lock(&status_lock);
    int on = dlss_status_ns && kern_now_ns() - dlss_status_ns < 1000000000ull;
    plat_mutex_unlock(&status_lock);
    return on;
}

// ---- --probe-fsr: the upscaler alone, without the game

static float half_to_float(uint16_t h) {
    uint32_t s = (uint32_t)h >> 15, e = ((uint32_t)h >> 10) & 0x1f, m = (uint32_t)h & 0x3ff;
    float v;
    if (!e) v = (float)m * (1.0f / 1024.0f);   // subnormal, close enough to zero here
    else if (e == 31) v = 1.0f;
    else {
        v = 1.0f + (float)m * (1.0f / 1024.0f);
        for (int i = 0; i < (int)e - 15; i++) v *= 2.0f;
        for (int i = 0; i < 15 - (int)e; i++) v *= 0.5f;
    }
    return s ? -v : v;
}

// --probe-fsr (host.h): creates a 1280x720 -> 1920x1080 context from the library next to the executable (without one, or
// with XC2_FSR_BUILTIN=1, the built-in one), dispatches two frames of a flat colour and checks the upscaled result is
// that colour. The menu's check runs first (check_main). The provider version the API selected (FSR Upscaling 4.1.2 on Radeon RX 6000 and newer with a new enough
// driver, FSR 3.1.6 elsewhere) goes to the log and to the output. Needs no game files.
int probe_fsr(void) {
    if (!vk_init()) return 1;
    VkCtx *c = vk_ctx();
    // Probe FSR by default. Use 1 to probe DLSS alone or dlaa to test native resolution.
    const char *probe = cfg_get("XC2_PROBE_DLSS");
    int dlaa = probe && !strcmp(probe, "dlaa");
    F.want_dlss = dlaa || (probe && !strcmp(probe, "1"));
    const uint32_t OW = 1920, OH = 1080, RW = dlaa ? OW : 1280, RH = dlaa ? OH : 720;
    const float flat[3] = {0.25f, 0.5f, 0.75f};
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation bmem = VK_NULL_HANDLE;
    VmaAllocationInfo binfo;
    int rc = 1, bad = 0;
    if (F.want_dlss) {
        if (!vk_sl_dlss_available()) {
            printf("probe-fsr: FAILED (requested DLSS probe but Streamline DLSS is unavailable)\n");
            goto out;
        }
    } else {
        check_main(c);
        printf("probe-fsr: the menu's check: FSR %d, FSR 4 %d, frame generation %d (1 AMD's library, 2 built in)\n", check_up,
               check_four, check_fg);
        check_stage = CHECK_NONE;
        const char *why;
        bad = vk_ffx_usable(c, &why) ? vk_ffx_probe(c) : 0;
        if (!init_fsr(c) || !device_ok(c)) {
            printf("probe-fsr: skipped (no FSR library next to the executable and no built-in FSR on this device)\n");
            vk_shutdown();
            return bad != 0;
        }
    }
    if (!F.tried) init(c);
    if (!F.ok) {
        printf("probe-fsr: FAILED (upscaler setup failed, see the vk: lines)\n");
        goto out;
    }
    if (!ensure_input(c, RW, RH) || !ensure_output(c, OW, OH)) {
        printf("probe-fsr: FAILED (no %ux%u -> %ux%u context)\n", RW, RH, OW, OH);
        goto out;
    }
    F.rw = RW, F.rh = RH, F.ow = OW, F.oh = OH;
    F.jitter[0] = F.jitter[1] = 0.0f;
    F.near_z = 0.1f, F.far_z = 1000.0f, F.fov = 0.7853982f;
    {
        VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                       .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, .queueFamilyIndex = c->gfx_family};
        if (vkCreateCommandPool(c->device, &pci, NULL, &pool) != VK_SUCCESS) goto out;
        VkCommandBufferAllocateInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                           .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        if (vkAllocateCommandBuffers(c->device, &cbi, &cb) != VK_SUCCESS) goto out;
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)OW * OH * 8,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        if (vmaCreateBuffer(c->vma, &bi, &ai, &buf, &bmem, &binfo) != VK_SUCCESS || !binfo.pMappedData) goto out;
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(c->device, &fi, NULL, &fence) != VK_SUCCESS) goto out;
    }
    {
        VkCommandBufferBeginInfo bci = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cb, &bci);
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkClearColorValue colour = {.float32 = {flat[0], flat[1], flat[2], 1.0f}};
        image_layout(cb, F.img[IMG_COLOUR][0], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(cb, F.img[IMG_COLOUR][0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &colour, 1, &all);
        image_layout(cb, F.img[IMG_COLOUR][0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        VkClearColorValue far = {.float32 = {1.0f, 0, 0, 0}};
        image_layout(cb, F.img[IMG_DEPTH][F.par], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(cb, F.img[IMG_DEPTH][F.par], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &far, 1, &all);
        image_layout(cb, F.img[IMG_DEPTH][F.par], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        VkClearColorValue zero = {.float32 = {0, 0, 0, 0}};
        image_layout(cb, F.img[IMG_MOTION][F.par], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(cb, F.img[IMG_MOTION][F.par], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
        image_layout(cb, F.img[IMG_MOTION][F.par], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        // A reactive mask, as the game gives one: half reactive, which must leave a flat picture flat
        VkClearColorValue half = {.float32 = {0.5f, 0, 0, 0}};
        image_layout(cb, F.img[IMG_REACTIVE][0], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(cb, F.img[IMG_REACTIVE][0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &half, 1, &all);
        image_layout(cb, F.img[IMG_REACTIVE][0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        F.have_mask = 1;
        image_layout(cb, F.img[IMG_OUT][F.par], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        for (int i = 0; i < 2; i++) {
            uint64_t sl_frame_id = F.use_dlss ? vk_sl_frame_begin() : 0;
            if (i) memory_barrier(cb);
            if (!dispatch_upscale(cb, i == 0, 16.7f, sl_frame_id)) {
                vkEndCommandBuffer(cb);
                printf("probe-fsr: FAILED (the upscale could not be recorded)\n");
                goto out;
            }
        }
        image_layout(cb, F.img[IMG_OUT][F.par], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy reg = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {OW, OH, 1}};
        vkCmdCopyImageToBuffer(cb, F.img[IMG_OUT][F.par], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &reg);
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                               .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
        VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(cb, &dep);
        vkEndCommandBuffer(cb);
    }
    {
        VkCommandBufferSubmitInfo cbsi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb};
        VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbsi};
        vk_queue_lock();
        VkResult r = vkQueueSubmit2(c->gfx_queue, 1, &si, fence);
        vk_queue_unlock();
        if (r != VK_SUCCESS || vkWaitForFences(c->device, 1, &fence, VK_TRUE, 30000000000ull) != VK_SUCCESS) {
            printf("probe-fsr: FAILED (the dispatch did not complete, %d)\n", (int)r);
            goto out;
        }
        vmaInvalidateAllocation(c->vma, bmem, 0, VK_WHOLE_SIZE);
    }
    {
        const uint16_t *p = binfo.pMappedData;
        float worst = 0.0f;
        int worst_at = 0;
        double sum[3] = {0, 0, 0};
        for (size_t i = 0; i < (size_t)OW * OH; i++) {
            for (int ch = 0; ch < 3; ch++) {
                float v = half_to_float(p[i * 4 + ch]);
                float d = v - flat[ch];
                if (d < 0) d = -d;
                sum[ch] += v;
                if (d > worst) worst = d, worst_at = (int)i;
            }
        }
        double n = (double)OW * OH;
        printf("probe-fsr: %s, %ux%u -> %ux%u, two flat frames %.3f %.3f %.3f\n", F.version, RW, RH, OW, OH, flat[0], flat[1],
               flat[2]);
        printf("probe-fsr: mean %.4f %.4f %.4f, worst deviation %.4f at pixel %d\n", sum[0] / n, sum[1] / n, sum[2] / n, worst,
               worst_at);
        rc = worst <= 0.05f ? 0 : 1;
        printf("probe-fsr: %s\n", rc ? "FAILED (the upscaled flat colour differs)" : "passed");
    }
out:
    if (buf) vmaDestroyBuffer(c->vma, buf, bmem);
    if (fence) vkDestroyFence(c->device, fence, NULL);
    if (pool) vkDestroyCommandPool(c->device, pool, NULL);
    vk_fsr3_release();
    if (vk_ffx_live()) {
        printf("probe-fsr: FAILED (%d objects of the built-in FSR are left)\n", vk_ffx_live());
        rc = 1;
    }
    if (bad) rc = 1;
    vk_shutdown();
    return rc;
}

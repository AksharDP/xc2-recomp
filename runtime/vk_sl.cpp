// NVIDIA Streamline integration: runtime dynamic Manual Hooking loader for DLSS Super Resolution / DLAA,
// DLSS Frame Generation (DLSS-G), Reflex Low Latency, and PCL.
#ifdef _WIN32
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "vk_sl.h"

#include <atomic>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
#include "cfg.h"
#include "fsr_state.h"
#include "host.h"
#include "platform/platform.h"
#include "ui/menu.h"
void vk_queue_lock(void);
void vk_queue_unlock(void);
}

#ifndef _WIN32

int vk_sl_init(void) { return 0; }
void vk_sl_release_resources(void) {}
void vk_sl_shutdown(void) {}
int vk_sl_active(void) { return 0; }
VkResult vk_sl_create_instance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *alloc, VkInstance *inst) {
    return vkCreateInstance(ci, alloc, inst);
}
void vk_sl_destroy_instance(VkInstance inst, const VkAllocationCallbacks *alloc) { vkDestroyInstance(inst, alloc); }
VkResult vk_sl_enumerate_physical_devices(VkInstance inst, uint32_t *count, VkPhysicalDevice *pds) {
    return vkEnumeratePhysicalDevices(inst, count, pds);
}
int vk_sl_physical_device_supported(VkPhysicalDevice pd) { (void)pd; return 0; }
VkResult vk_sl_create_device(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *alloc, VkDevice *dev) {
    return vkCreateDevice(pd, ci, alloc, dev);
}
void vk_sl_destroy_device(VkDevice dev, const VkAllocationCallbacks *alloc) { vkDestroyDevice(dev, alloc); }
VkResult vk_sl_device_wait_idle(VkDevice dev) { return vkDeviceWaitIdle(dev); }
VkResult vk_sl_create_win32_surface(VkInstance inst, const void *sci, const VkAllocationCallbacks *alloc, VkSurfaceKHR *s) {
    (void)inst; (void)sci; (void)alloc; (void)s; return VK_ERROR_FEATURE_NOT_PRESENT;
}
void vk_sl_destroy_surface(VkInstance inst, VkSurfaceKHR s, const VkAllocationCallbacks *alloc) { vkDestroySurfaceKHR(inst, s, alloc); }
VkResult vk_sl_create_swapchain(VkDevice dev, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *alloc, VkSwapchainKHR *sc, int want_dlssg) {
    (void)want_dlssg; return vkCreateSwapchainKHR(dev, ci, alloc, sc);
}
void vk_sl_destroy_swapchain(VkDevice dev, VkSwapchainKHR sc, const VkAllocationCallbacks *alloc) { (void)dev; (void)sc; (void)alloc; vkDestroySwapchainKHR(dev, sc, alloc); }
void vk_sl_ensure_dlssg_loaded(int loaded) { (void)loaded; }
VkResult vk_sl_get_swapchain_images(VkDevice dev, VkSwapchainKHR sc, uint32_t *count, VkImage *images) {
    return vkGetSwapchainImagesKHR(dev, sc, count, images);
}
VkResult vk_sl_acquire_next_image(VkDevice dev, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t *idx) {
    return vkAcquireNextImageKHR(dev, sc, timeout, sem, fence, idx);
}
VkResult vk_sl_queue_present(VkQueue queue, const VkPresentInfoKHR *pi, VkSlPresentFrame frame) {
    (void)frame; return vkQueuePresentKHR(queue, pi);
}
int vk_sl_dlss_available(void) { return 0; }
int vk_sl_dlssg_available(void) { return 0; }
int vk_sl_dlssg_max_gen(void) { return 0; }
int vk_sl_dlssg_dynamic_supported(void) { return 0; }
int vk_sl_reflex_available(void) { return 0; }
int vk_sl_dlss_wanted(void) { return 0; }
int vk_sl_dlssg_wanted(void) { return 0; }
int vk_sl_dlssg_active(void) { return 0; }
int vk_sl_dlssg_parallel(void) { return 0; }
int vk_sl_dlssg_pace_ready(void) { return 0; }
void vk_sl_dlssg_before_write(VkImage depth) { (void)depth; }
int vk_sl_dlssg_loaded(void) { return 0; }
int vk_sl_reflex_wanted(void) { return 0; }
int vk_sl_reflex_active(void) { return 0; }
int vk_sl_dlss_upscale(VkCommandBuffer cb, const VkSlUpscaleParams *p) { (void)cb; (void)p; return 0; }
int vk_sl_dlssg_prepare(VkCommandBuffer cb, const VkSlFgFrameParams *p, VkFormat sc_fmt) { (void)cb; (void)p; (void)sc_fmt; return 0; }
void vk_sl_dlssg_disable_present(uint64_t frame_id) { (void)frame_id; }
float vk_sl_dlssg_shown_fps(uint64_t now_ns) { (void)now_ns; return -1.0f; }
uint64_t vk_sl_frame_begin(void) { return 0; }
uint64_t vk_sl_current_frame(void) { return 0; }
void vk_sl_set_replay_frame(uint64_t frame_id) { (void)frame_id; }
uint64_t vk_sl_replay_frame(void) { return 0; }
void vk_sl_set_present_frame(uint64_t frame_id) { (void)frame_id; }
uint64_t vk_sl_present_frame(void) { return 0; }
uint64_t vk_sl_ensure_present_frame(uint64_t frame_id) { return frame_id; }
void vk_sl_reflex_sync(void) {}
void vk_sl_reflex_sleep(uint64_t frame_id) { (void)frame_id; }
void vk_sl_marker(int marker_kind, uint64_t frame_id) { (void)marker_kind; (void)frame_id; }
int vk_sl_handle_win32_msg(uint32_t msg) { (void)msg; return 0; }

#else   // _WIN32

#include <mutex>

#include "streamline/sl.h"
#include "streamline/sl_consts.h"
#include "streamline/sl_dlss.h"
#include "streamline/sl_dlss_g.h"
#include "streamline/sl_helpers.h"
#include "streamline/sl_helpers_vk.h"
#include "streamline/sl_matrix_helpers.h"
#include "streamline/sl_pcl.h"
#include "streamline/sl_reflex.h"

namespace {

// Keep the same Streamline project ID across builds.
static constexpr const char *kProjectId = "6e3c91f4-8b2d-4e7a-a519-3f8c2d6a49b1";
static constexpr size_t kFrameRingSize = 64;

struct FrameSlot {
    uint64_t id;
    sl::FrameToken *tok;
    bool constants_set;
    bool presented;
};

struct DlssModeRange {
    bool probed;
    bool valid;
    uint32_t ow, oh;
    uint32_t min_w, min_h, max_w, max_h;
};

struct HudlessImage {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkImageLayout layout;
};

struct DlssgInputWait {
    VkQueue queue;
    VkSlPresentFrame frame;
    VkSemaphoreSubmitInfo wait;
};

struct SlState {
    HMODULE lib = nullptr;
    bool init_ok = false;
    bool bound_device = false;
    bool dlssg_loaded = false;
    std::atomic<bool> parallel_requested{false};
    bool parallel_active = false;
    std::atomic<bool> pace_ready{false};
    bool parallel_probe = false;
    DlssgInputWait pending{};
    VkSemaphore last_input_semaphore = VK_NULL_HANDLE;
    uint64_t last_input_value = 0;
    std::atomic<bool> dlssg_on{false};
    std::atomic<bool> reflex_on{false};

    bool dlss_avail = false;
    bool dlssg_avail = false;
    bool reflex_avail = false;
    bool pcl_avail = false;
    std::atomic<int> dlssg_max_gen{0};
    std::atomic<bool> dlssg_dynamic_avail{false};
    DlssModeRange dlss_ranges[(size_t)sl::DLSSMode::eCount] = {};

    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkSwapchainKHR active_sc = VK_NULL_HANDLE;
    sl::DLSSGMode last_dlssg_mode = sl::DLSSGMode::eOff;
    int last_dlssg_gen = 0;
    bool last_dlssg_dyn = false;
    uint32_t last_dlssg_rw = 0;
    uint32_t last_dlssg_rh = 0;
    uint64_t last_dlssg_opt_frame = UINT64_MAX;

    // Streamline core API pointers
    PFun_slInit *pSlInit = nullptr;
    PFun_slShutdown *pSlShutdown = nullptr;
    PFun_slIsFeatureSupported *pSlIsFeatureSupported = nullptr;
    PFun_slIsFeatureLoaded *pSlIsFeatureLoaded = nullptr;
    PFun_slSetFeatureLoaded *pSlSetFeatureLoaded = nullptr;
    PFun_slGetFeatureFunction *pSlGetFeatureFunction = nullptr;
    PFun_slGetNewFrameToken *pSlGetNewFrameToken = nullptr;
    PFun_slSetConstants *pSlSetConstants = nullptr;
    PFun_slSetTagForFrame *pSlSetTagForFrame = nullptr;
    PFun_slEvaluateFeature *pSlEvaluateFeature = nullptr;
    PFun_slFreeResources *pSlFreeResources = nullptr;

    // Feature functions
    PFun_slDLSSSetOptions *pSlDLSSSetOptions = nullptr;
    PFun_slDLSSGetOptimalSettings *pSlDLSSGetOptimalSettings = nullptr;
    PFun_slDLSSGSetOptions *pSlDLSSGSetOptions = nullptr;
    PFun_slDLSSGGetState *pSlDLSSGGetState = nullptr;
    PFun_slReflexSetOptions *pSlReflexSetOptions = nullptr;
    PFun_slReflexGetState *pSlReflexGetState = nullptr;
    PFun_slReflexSleep *pSlReflexSleep = nullptr;
    PFun_slPCLSetMarker *pSlPCLSetMarker = nullptr;
    PFun_slPCLGetState *pSlPCLGetState = nullptr;

    // Vulkan proxy entry points exported by sl.interposer.dll
    PFN_vkCreateInstance pVkCreateInstance = nullptr;
    PFN_vkDestroyInstance pVkDestroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices pVkEnumeratePhysicalDevices = nullptr;
    PFN_vkCreateDevice pVkCreateDevice = nullptr;
    PFN_vkDestroyDevice pVkDestroyDevice = nullptr;
    PFN_vkDeviceWaitIdle pVkDeviceWaitIdle = nullptr;
    PFN_vkCreateWin32SurfaceKHR pVkCreateWin32SurfaceKHR = nullptr;
    PFN_vkDestroySurfaceKHR pVkDestroySurfaceKHR = nullptr;
    PFN_vkCreateSwapchainKHR pVkCreateSwapchainKHR = nullptr;
    PFN_vkDestroySwapchainKHR pVkDestroySwapchainKHR = nullptr;
    PFN_vkGetSwapchainImagesKHR pVkGetSwapchainImagesKHR = nullptr;
    PFN_vkAcquireNextImageKHR pVkAcquireNextImageKHR = nullptr;
    PFN_vkQueuePresentKHR pVkQueuePresentKHR = nullptr;

    // Double-buffered swapchain-sized HUD-less copy targets for DLSS-G
    enum { HUDLESS_RING = 4 };
    HudlessImage hudless[HUDLESS_RING] = {};
    uint32_t hudless_w = 0;
    uint32_t hudless_h = 0;
    VkFormat hudless_fmt = VK_FORMAT_UNDEFINED;
    uint32_t hudless_par = 0;

    // Cached Reflex / PCL state
    unsigned last_cfg_ver = 0;
    sl::ReflexMode last_reflex_mode = sl::ReflexMode::eOff;
    bool reflex_synced = false;
    std::atomic<uint32_t> pcl_stats_msg{0};
    std::atomic<bool> flash_driver_ctrl{false};

    // FrameToken tracking ring shared across guest / replay / present threads
    std::mutex tok_mu;
    FrameSlot frames[kFrameRingSize] = {};
    std::atomic<uint64_t> seq_id{0};
    // Repeated presents can request another token without advancing the simulation thread's frame.
    std::atomic<uint64_t> simulation_id{0};
    std::atomic<uint64_t> replay_id{0};
    std::atomic<uint64_t> present_id{0};
    std::atomic<uint32_t> sl_frame_idx{0};

    // Cached DLSS log state (logged once per mode/preset/size change)
    sl::DLSSMode last_dlss_mode = sl::DLSSMode::eOff;
    sl::DLSSPreset last_dlss_preset = sl::DLSSPreset::eCount;
    uint32_t last_dlss_rw = 0, last_dlss_rh = 0, last_dlss_ow = 0, last_dlss_oh = 0;

    // DLSS-G presented frame rate accumulator
    std::atomic<uint64_t> presented_total{0};
    uint64_t fps_t0 = 0;
    uint64_t fps_n0 = 0;
    float fps_rate = -1.0f;

    std::atomic<uint32_t> warn_mask{0};
};

static SlState S;

static void warn_bit(unsigned bit, const char *msg) {
    uint32_t m = 1u << bit;
    if (S.warn_mask.fetch_or(m, std::memory_order_relaxed) & m) return;
    rt_log("vk: Streamline: %s", msg);
}

static void sl_log_callback(sl::LogType type, const char *msg) {
    if (!msg || !*msg) return;
    static const int verbose = []() {
        const char *e = getenv("XC2_SL_LOG");
        return e && *e && strcmp(e, "0") != 0;
    }();
    if (!verbose && type == sl::LogType::eInfo) return;
    size_t n = strlen(msg);
    while (n > 0 && (msg[n - 1] == '\n' || msg[n - 1] == '\r')) n--;
    if (!n) return;
    const char *tag = type == sl::LogType::eError ? "error" : type == sl::LogType::eWarn ? "warn" : "info";
    rt_log("sl[%s]: %.*s", tag, (int)n, msg);
}

static void dlssg_error_cb(const sl::APIError &err) {
    rt_log("sl: DLSS-G Vulkan API error (%d)", (int)err.vkRes);
}

static void fill_dlssg_options(sl::DLSSGOptions &opt, sl::DLSSGMode mode, int num_gen, VkFormat hudless_fmt, VkFormat depth_fmt,
                               VkFormat sc_fmt = VK_FORMAT_UNDEFINED, uint32_t sc_w = 0, uint32_t sc_h = 0,
                               uint32_t rw = 0, uint32_t rh = 0, uint32_t ow = 0, uint32_t oh = 0, bool dynamic_res = false,
                               bool retain_when_off = true) {
    opt = sl::DLSSGOptions{};
    opt.mode = mode;
    if (S.parallel_requested) opt.queueParallelismMode = sl::DLSSGQueueParallelismMode::eBlockNoClientQueues;
    opt.numFramesToGenerate = (uint32_t)(num_gen < 1 ? 1 : num_gen);
    opt.flags = retain_when_off ? sl::DLSSGFlags::eRetainResourcesWhenOff : sl::DLSSGFlags{};
    if (dynamic_res && mode != sl::DLSSGMode::eOff && ow && oh) {
        opt.flags = opt.flags | sl::DLSSGFlags::eDynamicResolutionEnabled;
        opt.dynamicResWidth = ((ow * 4u) / 5u) & ~1u;
        opt.dynamicResHeight = ((oh * 4u) / 5u) & ~1u;
    } else if (rw && rh) {
        opt.mvecDepthWidth = rw;
        opt.mvecDepthHeight = rh;
    }
    if (mode == sl::DLSSGMode::eDynamic) opt.dynamicTargetFrameRate = 0.0f;
    opt.onErrorCallback = dlssg_error_cb;
    if (sc_w && sc_h) {
        opt.colorWidth = sc_w;
        opt.colorHeight = sc_h;
    }
    if (sc_fmt != VK_FORMAT_UNDEFINED) opt.colorBufferFormat = (uint32_t)sc_fmt;
    if (hudless_fmt != VK_FORMAT_UNDEFINED) opt.hudLessBufferFormat = (uint32_t)hudless_fmt;
    opt.mvecBufferFormat = (uint32_t)VK_FORMAT_R16G16B16A16_SFLOAT;
    if (depth_fmt != VK_FORMAT_UNDEFINED) opt.depthBufferFormat = (uint32_t)depth_fmt;
}

static int parse_dlss_fg_count(void) {
    const char *v = cfg_value("XC2_DLSS_FG");
    if (!v || !*v || !strcmp(v, "0") || !strcasecmp(v, "off")) return 0;
    int req = 1;
    const int limit = S.dlssg_max_gen.load();
    if (!strcasecmp(v, "dynamic")) req = limit > 0 ? limit : 1;
    else if (!strcmp(v, "3x") || !strcmp(v, "2")) req = 2;
    else if (!strcmp(v, "4x") || !strcmp(v, "3")) req = 3;
    else if (!strcmp(v, "1") || !strcasecmp(v, "on") || !strcmp(v, "2x")) req = 1;
    else return 0;
    if (limit > 0 && req > limit) req = limit;
    return S.dlssg_avail ? req : 0;
}

static sl::DLSSGMode desired_dlssg_mode(void) {
    const char *v = cfg_value("XC2_DLSS_FG");
    if (v && !strcasecmp(v, "dynamic"))
        return S.dlssg_dynamic_avail ? sl::DLSSGMode::eDynamic : sl::DLSSGMode::eAuto;
    return sl::DLSSGMode::eOn;
}

static sl::ReflexMode desired_reflex_mode(void) {
    if (!S.reflex_avail) return sl::ReflexMode::eOff;
    const char *v = cfg_value("XC2_REFLEX");
    sl::ReflexMode m = sl::ReflexMode::eOff;
    if (v && (!strcasecmp(v, "boost") || !strcmp(v, "2"))) m = sl::ReflexMode::eLowLatencyWithBoost;
    else if (v && (!strcasecmp(v, "on") || !strcmp(v, "1"))) m = sl::ReflexMode::eLowLatency;
    // DLSS Frame Generation hard-requires Reflex enabled.
    if ((S.dlssg_on || (parse_dlss_fg_count() && !vk_scene_aa_off() &&
         (vk_sl_dlss_wanted() || cfg_bool("XC2_FSR3")))) && m == sl::ReflexMode::eOff) m = sl::ReflexMode::eLowLatency;
    return m;
}

static bool has_upscaler_inputs(void) {
    return vk_upscaler_enabled() != 0;
}

static void resolve_dlssg_functions(void) {
    S.pSlDLSSGSetOptions = nullptr;
    S.pSlDLSSGGetState = nullptr;
    if (!S.dlssg_avail || !S.dlssg_loaded || !S.pSlGetFeatureFunction) return;
    if (S.pSlGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", (void *&)S.pSlDLSSGSetOptions) != sl::Result::eOk ||
        S.pSlGetFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGGetState", (void *&)S.pSlDLSSGGetState) != sl::Result::eOk) {
        S.pSlDLSSGSetOptions = nullptr;
        S.pSlDLSSGGetState = nullptr;
    }
}

static void resolve_feature_functions(void) {
    if (!S.pSlGetFeatureFunction) return;
    if (S.dlss_avail) {
        S.pSlGetFeatureFunction(sl::kFeatureDLSS, "slDLSSSetOptions", (void *&)S.pSlDLSSSetOptions);
        S.pSlGetFeatureFunction(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", (void *&)S.pSlDLSSGetOptimalSettings);
    }
    resolve_dlssg_functions();
    if (S.reflex_avail) {
        S.pSlGetFeatureFunction(sl::kFeatureReflex, "slReflexSetOptions", (void *&)S.pSlReflexSetOptions);
        S.pSlGetFeatureFunction(sl::kFeatureReflex, "slReflexGetState", (void *&)S.pSlReflexGetState);
        S.pSlGetFeatureFunction(sl::kFeatureReflex, "slReflexSleep", (void *&)S.pSlReflexSleep);
    }
    if (S.pcl_avail) {
        S.pSlGetFeatureFunction(sl::kFeaturePCL, "slPCLSetMarker", (void *&)S.pSlPCLSetMarker);
        S.pSlGetFeatureFunction(sl::kFeaturePCL, "slPCLGetState", (void *&)S.pSlPCLGetState);
    }
}

static void refresh_dlssg_caps_on_present(void) {
    if (!S.pSlDLSSGGetState) return;
    sl::DLSSGOptions gopt{};
    sl::DLSSGState gst{};
    gopt.mode = sl::DLSSGMode::eOff;
    if (S.pSlDLSSGGetState(sl::ViewportHandle{}, gst, &gopt) == sl::Result::eOk) {
        if (gst.numFramesToGenerateMax > 0) S.dlssg_max_gen = (int)gst.numFramesToGenerateMax;
        S.dlssg_dynamic_avail = (gst.bIsDynamicMFGSupported == sl::Boolean::eTrue);
    }
}

static void query_initial_states(void) {
    S.dlssg_max_gen = S.dlssg_avail ? 1 : 0;
    S.dlssg_dynamic_avail = false;
    if (S.dlssg_avail && S.pSlDLSSGGetState) refresh_dlssg_caps_on_present();
    if (S.pSlPCLGetState) {
        sl::PCLState pst{};
        if (S.pSlPCLGetState(pst) == sl::Result::eOk)
            S.pcl_stats_msg.store(pst.statsWindowMessage, std::memory_order_relaxed);
    }
    if (S.pSlReflexGetState) {
        sl::ReflexState rst{};
        if (S.pSlReflexGetState(rst) == sl::Result::eOk)
            S.flash_driver_ctrl.store(rst.flashIndicatorDriverControlled, std::memory_order_relaxed);
    }
}

static sl::FrameToken *token_for(uint64_t frame_id, bool *constants_set_out = nullptr) {
    if (!S.init_ok || !S.bound_device || !S.pSlGetNewFrameToken) return nullptr;
    std::lock_guard<std::mutex> lk(S.tok_mu);
    if (frame_id) {
        FrameSlot &slot = S.frames[frame_id % kFrameRingSize];
        if (slot.id == frame_id && slot.tok) {
            if (constants_set_out) *constants_set_out = slot.constants_set;
            return slot.tok;
        }
    }
    uint64_t cur = S.simulation_id.load(std::memory_order_acquire);
    if (cur) {
        FrameSlot &slot = S.frames[cur % kFrameRingSize];
        if (slot.id == cur && slot.tok) {
            if (constants_set_out) *constants_set_out = slot.constants_set;
            return slot.tok;
        }
    }
    uint32_t idx = S.sl_frame_idx.fetch_add(1, std::memory_order_relaxed);
    sl::FrameToken *tok = nullptr;
    if (S.pSlGetNewFrameToken(tok, &idx) != sl::Result::eOk || !tok) return nullptr;
    uint64_t id = S.seq_id.fetch_add(1, std::memory_order_relaxed) + 1;
    S.frames[id % kFrameRingSize] = FrameSlot{id, tok, false, false};
    if (constants_set_out) *constants_set_out = false;
    return tok;
}

static void mark_constants_set(uint64_t frame_id, sl::FrameToken *tok) {
    std::lock_guard<std::mutex> lk(S.tok_mu);
    if (frame_id) {
        FrameSlot &slot = S.frames[frame_id % kFrameRingSize];
        if (slot.id == frame_id && slot.tok == tok) {
            slot.constants_set = true;
            return;
        }
    }
    for (FrameSlot &slot : S.frames) {
        if (slot.tok == tok) {
            slot.constants_set = true;
            return;
        }
    }
}

static void build_constants(sl::Constants &c, uint32_t rw, uint32_t rh, float near_z, float far_z, float fov,
                            const float jitter[2], int reset) {
    c = sl::Constants{};
    float nz = near_z > 0.001f ? near_z : 0.1f;
    float fz = far_z > nz + 0.1f ? far_z : nz + 1000.0f;
    float fv = (fov > 0.05f && fov < 3.05f) ? fov : 0.8f;
    float aspect = (rw > 0 && rh > 0) ? ((float)rw / (float)rh) : (16.0f / 9.0f);
    float f = 1.0f / tanf(fv * 0.5f);
    float q = fz / (fz - nz);

    sl::float4x4 proj{};
    proj[0] = sl::float4{f / aspect, 0.0f, 0.0f, 0.0f};
    proj[1] = sl::float4{0.0f, f, 0.0f, 0.0f};
    proj[2] = sl::float4{0.0f, 0.0f, q, 1.0f};
    proj[3] = sl::float4{0.0f, 0.0f, -nz * q, 0.0f};
    sl::float4x4 inv_proj{};
    sl::matrixFullInvert(inv_proj, proj);

    sl::float4x4 ident{};
    ident[0] = sl::float4{1.0f, 0.0f, 0.0f, 0.0f};
    ident[1] = sl::float4{0.0f, 1.0f, 0.0f, 0.0f};
    ident[2] = sl::float4{0.0f, 0.0f, 1.0f, 0.0f};
    ident[3] = sl::float4{0.0f, 0.0f, 0.0f, 1.0f};

    c.cameraViewToClip = proj;
    c.clipToCameraView = inv_proj;
    c.clipToPrevClip = ident;
    c.prevClipToClip = ident;
    c.jitterOffset = sl::float2{jitter[0], jitter[1]};
    c.mvecScale = sl::float2{rw > 0 ? 1.0f / (float)rw : 1.0f, rh > 0 ? 1.0f / (float)rh : 1.0f};
    c.cameraPinholeOffset = sl::float2{0.0f, 0.0f};
    c.cameraPos = sl::float3{0.0f, 0.0f, 0.0f};
    c.cameraUp = sl::float3{0.0f, 1.0f, 0.0f};
    c.cameraRight = sl::float3{1.0f, 0.0f, 0.0f};
    c.cameraFwd = sl::float3{0.0f, 0.0f, 1.0f};
    c.cameraNear = nz;
    c.cameraFar = fz;
    c.cameraFOV = fv;
    c.cameraAspectRatio = aspect;
    c.cameraMotionIncluded = sl::Boolean::eTrue;
    c.depthInverted = sl::Boolean::eFalse;
    c.motionVectors3D = sl::Boolean::eFalse;
    c.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    c.motionVectorsJittered = sl::Boolean::eFalse;
    c.orthographicProjection = sl::Boolean::eFalse;
}

static uint32_t find_mem_type(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags req) {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & req) == req) return i;
    }
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if (bits & (1u << i)) return i;
    }
    return 0;
}

static void free_hudless_targets(void) {
    if (!S.device) return;
    for (int i = 0; i < (int)S.HUDLESS_RING; i++) {
        if (S.hudless[i].view) vkDestroyImageView(S.device, S.hudless[i].view, nullptr);
        if (S.hudless[i].img) vkDestroyImage(S.device, S.hudless[i].img, nullptr);
        if (S.hudless[i].mem) vkFreeMemory(S.device, S.hudless[i].mem, nullptr);
        S.hudless[i] = HudlessImage{};
    }
    S.hudless_w = 0;
    S.hudless_h = 0;
    S.hudless_fmt = VK_FORMAT_UNDEFINED;
}

// Streamline copies eOnlyValidNow inputs so it can read them at present time.
static constexpr VkImageUsageFlags hudless_usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

static bool ensure_hudless_targets(uint32_t w, uint32_t h, VkFormat fmt, bool direct) {
    if (!S.device || !S.phys || !w || !h || fmt == VK_FORMAT_UNDEFINED) return false;
    if (S.hudless_w == w && S.hudless_h == h && S.hudless_fmt == fmt && (direct || S.hudless[0].img))
        return true;
    if (S.hudless[0].img) {
        vk_queue_lock();
        VkResult idle = vk_sl_device_wait_idle(S.device);
        vk_queue_unlock();
        if (idle != VK_SUCCESS) return false;
    }
    free_hudless_targets();
    for (int i = 0; !direct && i < (int)S.HUDLESS_RING; i++) {
        VkImageCreateInfo ii{};
        ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = fmt;
        ii.extent = {w, h, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = hudless_usage;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(S.device, &ii, nullptr, &S.hudless[i].img) != VK_SUCCESS) {
            free_hudless_targets();
            return false;
        }
        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(S.device, S.hudless[i].img, &mr);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = find_mem_type(S.phys, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (vkAllocateMemory(S.device, &ai, nullptr, &S.hudless[i].mem) != VK_SUCCESS ||
            vkBindImageMemory(S.device, S.hudless[i].img, S.hudless[i].mem, 0) != VK_SUCCESS) {
            free_hudless_targets();
            return false;
        }
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = S.hudless[i].img;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = fmt;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(S.device, &vi, nullptr, &S.hudless[i].view) != VK_SUCCESS) {
            free_hudless_targets();
            return false;
        }
        S.hudless[i].layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    S.hudless_w = w;
    S.hudless_h = h;
    S.hudless_fmt = fmt;
    return true;
}

static sl::Resource make_sl_tex(VkImage img, VkImageView view, VkImageLayout layout, VkFormat fmt, uint32_t w, uint32_t h,
                                VkImageUsageFlags usage) {
    sl::Resource r(sl::ResourceType::eTex2d, img, nullptr, view, (uint32_t)layout);
    r.width = w;
    r.height = h;
    r.nativeFormat = (uint32_t)fmt;
    r.mipLevels = 1;
    r.arrayLayers = 1;
    r.usage = (uint32_t)usage;
    return r;
}

static VkImageMemoryBarrier2 image_barrier(VkImage img, VkImageLayout oldL, VkImageLayout newL,
                                            VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                                            VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
    VkImageMemoryBarrier2 b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    b.srcStageMask = srcStage;
    b.srcAccessMask = srcAccess;
    b.dstStageMask = dstStage;
    b.dstAccessMask = dstAccess;
    b.oldLayout = oldL;
    b.newLayout = newL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return b;
}

static void image_barriers(VkCommandBuffer cb, const VkImageMemoryBarrier2 *images, uint32_t count) {
    VkDependencyInfo dep{};
    dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.imageMemoryBarrierCount = count;
    dep.pImageMemoryBarriers = images;
    vkCmdPipelineBarrier2(cb, &dep);
}

static void barrier_layout(VkCommandBuffer cb, VkImage img, VkImageLayout oldL, VkImageLayout newL,
                           VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                           VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
    auto barrier = image_barrier(img, oldL, newL, srcStage, srcAccess, dstStage, dstAccess);
    image_barriers(cb, &barrier, 1);
}

static VkImageMemoryBarrier2 fg_input_barrier(VkImage image, VkImageLayout layout) {
    return image_barrier(image, layout, layout, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
}

}   // namespace

int vk_sl_init(void) {
    if (S.init_ok) return 1;
    if (S.lib) return 0;

    char dir_utf8[PLAT_PATH_MAX];
    if (!plat_exe_path(dir_utf8, sizeof dir_utf8)) return 0;
    char *sep = plat_last_sep(dir_utf8);
    if (!sep) return 0;
    *sep = 0;

    wchar_t dir_w[MAX_PATH];
    if (!MultiByteToWideChar(CP_UTF8, 0, dir_utf8, -1, dir_w, MAX_PATH)) return 0;

    wchar_t dll_w[MAX_PATH];
    if (_snwprintf(dll_w, MAX_PATH, L"%ls\\sl.interposer.dll", dir_w) < 0) return 0;
    dll_w[MAX_PATH - 1] = 0;

    if (GetFileAttributesW(dll_w) == INVALID_FILE_ATTRIBUTES) return 0;

    S.lib = LoadLibraryW(dll_w);
    if (!S.lib) {
        rt_log("vk: Streamline off: could not load sl.interposer.dll (%lu)", GetLastError());
        return 0;
    }

    auto sym = [&](auto &dst, const char *name) {
        dst = reinterpret_cast<std::remove_reference_t<decltype(dst)>>(GetProcAddress(S.lib, name));
        return dst != nullptr;
    };

    bool ok = sym(S.pSlInit, "slInit") && sym(S.pSlShutdown, "slShutdown") &&
              sym(S.pSlIsFeatureSupported, "slIsFeatureSupported") &&
              sym(S.pSlIsFeatureLoaded, "slIsFeatureLoaded") &&
              sym(S.pSlSetFeatureLoaded, "slSetFeatureLoaded") &&
              sym(S.pSlGetFeatureFunction, "slGetFeatureFunction") &&
              sym(S.pSlGetNewFrameToken, "slGetNewFrameToken") &&
              sym(S.pSlSetConstants, "slSetConstants") &&
              sym(S.pSlSetTagForFrame, "slSetTagForFrame") &&
              sym(S.pSlEvaluateFeature, "slEvaluateFeature") &&
              sym(S.pSlFreeResources, "slFreeResources") &&
              sym(S.pVkCreateInstance, "vkCreateInstance") &&
              sym(S.pVkDestroyInstance, "vkDestroyInstance") &&
              sym(S.pVkEnumeratePhysicalDevices, "vkEnumeratePhysicalDevices") &&
              sym(S.pVkCreateDevice, "vkCreateDevice") &&
              sym(S.pVkDestroyDevice, "vkDestroyDevice") &&
              sym(S.pVkDeviceWaitIdle, "vkDeviceWaitIdle") &&
              sym(S.pVkCreateWin32SurfaceKHR, "vkCreateWin32SurfaceKHR") &&
              sym(S.pVkDestroySurfaceKHR, "vkDestroySurfaceKHR") &&
              sym(S.pVkCreateSwapchainKHR, "vkCreateSwapchainKHR") &&
              sym(S.pVkDestroySwapchainKHR, "vkDestroySwapchainKHR") &&
              sym(S.pVkGetSwapchainImagesKHR, "vkGetSwapchainImagesKHR") &&
              sym(S.pVkAcquireNextImageKHR, "vkAcquireNextImageKHR") &&
              sym(S.pVkQueuePresentKHR, "vkQueuePresentKHR");
    if (!ok) {
        rt_log("vk: Streamline off: sl.interposer.dll misses required exports");
        FreeLibrary(S.lib);
        S.lib = nullptr;
        return 0;
    }

    const wchar_t *plugin_paths[] = {dir_w};
    sl::Feature features[] = {sl::kFeatureDLSS, sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};

    sl::Preferences pref{};
    pref.showConsole = false;
    pref.logLevel = sl::LogLevel::eDefault;
    pref.logMessageCallback = sl_log_callback;
    pref.pathsToPlugins = plugin_paths;
    pref.numPathsToPlugins = 1;
    pref.flags = sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    pref.renderAPI = sl::RenderAPI::eVulkan;
    pref.engine = sl::EngineType::eCustom;
    pref.engineVersion = rt_port_version;
    pref.projectId = kProjectId;
    pref.featuresToLoad = features;
    pref.numFeaturesToLoad = 4;

    sl::Result sr = S.pSlInit(pref, sl::kSDKVersion);
    if (sr != sl::Result::eOk) {
        rt_log("vk: Streamline off: slInit returned %d", (int)sr);
        FreeLibrary(S.lib);
        S.lib = nullptr;
        return 0;
    }

    S.init_ok = true;
    S.dlssg_loaded = true;
    return 1;
}

void vk_sl_release_resources(void) {
    if (!S.init_ok) return;
    if (S.device) {
        VkResult idle = vk_sl_device_wait_idle(S.device);
        if (idle != VK_SUCCESS) rt_fatal("vk: cannot release active Streamline resources (%d)", (int)idle);
        free_hudless_targets();
    }
    if (S.bound_device && S.pSlFreeResources) {
        S.pSlFreeResources(sl::kFeatureDLSS, sl::ViewportHandle{});
        if (S.dlssg_loaded) S.pSlFreeResources(sl::kFeatureDLSS_G, sl::ViewportHandle{});
    }
}

void vk_sl_shutdown(void) {
    if (!S.init_ok) return;
    vk_sl_release_resources();
    if (S.pSlShutdown) S.pSlShutdown();
    S.init_ok = false;
    S.bound_device = false;
    S.dlssg_loaded = false;
    S.dlssg_on = false;
    S.reflex_on = false;
    S.dlss_avail = false;
    S.dlssg_avail = false;
    S.reflex_avail = false;
    S.pcl_avail = false;
    S.dlssg_max_gen = 0;
    S.dlssg_dynamic_avail = false;
    S.last_dlss_mode = sl::DLSSMode::eOff;
    S.last_dlss_preset = sl::DLSSPreset::eCount;
    S.last_dlss_rw = S.last_dlss_rh = S.last_dlss_ow = S.last_dlss_oh = 0;
    S.presented_total.store(0, std::memory_order_relaxed);
    S.fps_t0 = 0;
    S.fps_n0 = 0;
    S.fps_rate = -1.0f;
    for (DlssModeRange &r : S.dlss_ranges) r = DlssModeRange{};
    S.pSlDLSSSetOptions = nullptr;
    S.pSlDLSSGetOptimalSettings = nullptr;
    S.pSlDLSSGSetOptions = nullptr;
    S.pSlDLSSGGetState = nullptr;
    S.pSlReflexSetOptions = nullptr;
    S.pSlReflexGetState = nullptr;
    S.pSlReflexSleep = nullptr;
    S.pSlPCLSetMarker = nullptr;
    S.pSlPCLGetState = nullptr;
}

int vk_sl_active(void) { return S.init_ok && S.bound_device ? 1 : 0; }

VkResult vk_sl_create_instance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *alloc, VkInstance *inst) {
    VkResult r = (S.init_ok && S.pVkCreateInstance) ? S.pVkCreateInstance(ci, alloc, inst) : vkCreateInstance(ci, alloc, inst);
    if (r == VK_SUCCESS) S.inst = *inst;
    return r;
}

void vk_sl_destroy_instance(VkInstance inst, const VkAllocationCallbacks *alloc) {
    if (S.lib && S.pVkDestroyInstance) S.pVkDestroyInstance(inst, alloc);
    else vkDestroyInstance(inst, alloc);
    S.inst = VK_NULL_HANDLE;
    if (S.lib) {
        FreeLibrary(S.lib);
        S.lib = nullptr;
    }
    S.init_ok = false;
}

VkResult vk_sl_enumerate_physical_devices(VkInstance inst, uint32_t *count, VkPhysicalDevice *pds) {
    if (S.init_ok && S.pVkEnumeratePhysicalDevices) return S.pVkEnumeratePhysicalDevices(inst, count, pds);
    return vkEnumeratePhysicalDevices(inst, count, pds);
}

int vk_sl_physical_device_supported(VkPhysicalDevice pd) {
    if (!S.init_ok || !pd || !S.pSlIsFeatureSupported) return 0;
    VkPhysicalDeviceIDProperties idp{};
    idp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDeviceProperties2 p2{};
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    p2.pNext = &idp;
    vkGetPhysicalDeviceProperties2(pd, &p2);
    const VkPhysicalDeviceProperties &p = p2.properties;
    // Skip non-NVIDIA GPUs and Microsoft Dozen virtual adapters (which carry NVIDIA vendorID without NV extensions).
    if (p.vendorID != 0x10DE || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU || !idp.deviceLUIDValid) return 0;

    sl::AdapterInfo ai{};
    ai.deviceLUID = idp.deviceLUID;
    ai.deviceLUIDSizeInBytes = sizeof(idp.deviceLUID);

    S.dlss_avail = S.pSlIsFeatureSupported(sl::kFeatureDLSS, ai) == sl::Result::eOk;
    S.dlssg_avail = S.pSlIsFeatureSupported(sl::kFeatureDLSS_G, ai) == sl::Result::eOk;
    S.reflex_avail = S.pSlIsFeatureSupported(sl::kFeatureReflex, ai) == sl::Result::eOk;
    S.pcl_avail = S.pSlIsFeatureSupported(sl::kFeaturePCL, ai) == sl::Result::eOk;
    S.phys = pd;
    return (S.dlss_avail || S.dlssg_avail || S.reflex_avail) ? 1 : 0;
}

VkResult vk_sl_create_device(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *alloc, VkDevice *dev) {
    if (!S.init_ok || !S.pVkCreateDevice) return vkCreateDevice(pd, ci, alloc, dev);
    VkResult r = S.pVkCreateDevice(pd, ci, alloc, dev);
    if (r == VK_SUCCESS) {
        S.phys = pd;
        S.device = *dev;
        S.bound_device = true;
        resolve_feature_functions();
        query_initial_states();
        rt_log("vk: Streamline initialized (DLSS=%s, DLSS-G=%s max=%dx, Reflex=%s)",
               S.dlss_avail ? "yes" : "no",
               S.dlssg_avail ? "yes" : "no", S.dlssg_avail ? (S.dlssg_max_gen + 1) : 0,
               S.reflex_avail ? "yes" : "no");
        vk_sl_reflex_sync();
    }
    return r;
}

void vk_sl_destroy_device(VkDevice dev, const VkAllocationCallbacks *alloc) {
    free_hudless_targets();
    if (S.lib && S.bound_device && S.pVkDestroyDevice) S.pVkDestroyDevice(dev, alloc);
    else vkDestroyDevice(dev, alloc);
    if (S.device == dev) S.device = VK_NULL_HANDLE;
    S.bound_device = false;
    S.active_sc = VK_NULL_HANDLE;
}

static VkResult device_idle(VkDevice dev) {
    if (S.init_ok && S.bound_device && S.pVkDeviceWaitIdle) return S.pVkDeviceWaitIdle(dev);
    return vkDeviceWaitIdle(dev);
}

VkResult vk_sl_device_wait_idle(VkDevice dev) {
    vk_sl_dlssg_before_write(VK_NULL_HANDLE);
    return device_idle(dev);
}

VkResult vk_sl_create_win32_surface(VkInstance inst, const void *sci_win32, const VkAllocationCallbacks *alloc, VkSurfaceKHR *surface) {
    const auto *sci = static_cast<const VkWin32SurfaceCreateInfoKHR *>(sci_win32);
    if (S.init_ok && S.pVkCreateWin32SurfaceKHR) return S.pVkCreateWin32SurfaceKHR(inst, sci, alloc, surface);
    return vkCreateWin32SurfaceKHR(inst, sci, alloc, surface);
}

void vk_sl_destroy_surface(VkInstance inst, VkSurfaceKHR surface, const VkAllocationCallbacks *alloc) {
    if (S.lib && S.init_ok && S.pVkDestroySurfaceKHR && S.inst) S.pVkDestroySurfaceKHR(inst, surface, alloc);
    else vkDestroySurfaceKHR(inst, surface, alloc);
}

void vk_sl_ensure_dlssg_loaded(int loaded) {
    if (!vk_sl_active() || !S.pSlSetFeatureLoaded) return;
    bool want = loaded != 0 && S.dlssg_avail;
    if (want == S.dlssg_loaded) return;
    if (!want && S.pSlFreeResources) S.pSlFreeResources(sl::kFeatureDLSS_G, sl::ViewportHandle{});
    if (S.pSlSetFeatureLoaded(sl::kFeatureDLSS_G, want) == sl::Result::eOk) {
        S.dlssg_loaded = want;
        // Refresh only the frame generation interface. The simulation thread still reads the Reflex and PCL pointers.
        resolve_dlssg_functions();
        if (want) refresh_dlssg_caps_on_present();
    } else {
        rt_log("vk: Streamline could not %s DLSS-G", want ? "load" : "unload");
    }
}

VkResult vk_sl_create_swapchain(VkDevice dev, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *alloc, VkSwapchainKHR *sc, int want_dlssg) {
    if (!vk_sl_active() || !S.pVkCreateSwapchainKHR) return vkCreateSwapchainKHR(dev, ci, alloc, sc);

    vk_sl_ensure_dlssg_loaded(want_dlssg);
    bool want = want_dlssg != 0 && S.dlssg_avail && S.dlssg_loaded;
    if (want_dlssg && (!want || !S.pSlDLSSGSetOptions || !S.pSlDLSSGGetState))
        return VK_ERROR_FEATURE_NOT_PRESENT;
    S.dlssg_on = false;
    const char *parallel = cfg_get("XC2_DLSS_FG_PARALLEL");
    S.parallel_probe = want && parallel && !strcmp(parallel, "1");
    S.pace_ready = false;
    S.parallel_requested = false;
    S.parallel_active = false;
    S.last_input_semaphore = VK_NULL_HANDLE;
    S.last_input_value = 0;
    S.last_dlssg_mode = sl::DLSSGMode::eOff;
    S.last_dlssg_gen = 0;
    S.last_dlssg_dyn = false;
    S.last_dlssg_rw = 0;
    S.last_dlssg_rh = 0;
    S.last_dlssg_opt_frame = UINT64_MAX;
    S.presented_total.store(0, std::memory_order_relaxed);
    S.fps_t0 = 0;
    S.fps_n0 = 0;
    S.fps_rate = -1.0f;

    VkResult r = S.pVkCreateSwapchainKHR(dev, ci, alloc, sc);
    if (r == VK_SUCCESS) {
        S.active_sc = *sc;
        if (want) {
            refresh_dlssg_caps_on_present();
            int gen = parse_dlss_fg_count();
            if (gen > 0) {
                S.dlssg_on = true;
                rt_log("vk: DLSS Frame Generation active (%ux%u, %dx)", ci->imageExtent.width, ci->imageExtent.height, gen + 1);
            }
        }
    }
    return r;
}

void vk_sl_destroy_swapchain(VkDevice dev, VkSwapchainKHR sc, const VkAllocationCallbacks *alloc) {
    if (sc && sc == S.active_sc) {
        S.active_sc = VK_NULL_HANDLE;
        S.dlssg_on = false;
        S.pace_ready = false;
        S.parallel_active = false;
        S.last_dlssg_mode = sl::DLSSGMode::eOff;
        S.last_dlssg_gen = 0;
        S.last_dlssg_dyn = false;
        S.last_dlssg_rw = 0;
        S.last_dlssg_rh = 0;
        S.last_dlssg_opt_frame = UINT64_MAX;
        S.fps_t0 = 0;
        S.fps_n0 = 0;
        S.fps_rate = -1.0f;
    }
    if (S.lib && S.bound_device && S.pVkDestroySwapchainKHR) S.pVkDestroySwapchainKHR(dev, sc, alloc);
    else vkDestroySwapchainKHR(dev, sc, alloc);
}

VkResult vk_sl_get_swapchain_images(VkDevice dev, VkSwapchainKHR sc, uint32_t *count, VkImage *images) {
    if (vk_sl_active() && S.pVkGetSwapchainImagesKHR) return S.pVkGetSwapchainImagesKHR(dev, sc, count, images);
    return vkGetSwapchainImagesKHR(dev, sc, count, images);
}

VkResult vk_sl_acquire_next_image(VkDevice dev, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t *idx) {
    vk_sl_dlssg_before_write(VK_NULL_HANDLE);
    if (vk_sl_active() && S.pVkAcquireNextImageKHR) return S.pVkAcquireNextImageKHR(dev, sc, timeout, sem, fence, idx);
    return vkAcquireNextImageKHR(dev, sc, timeout, sem, fence, idx);
}

static void retire_dlssg_inputs(void) {
    VkResult idle = device_idle(S.device);
    if (idle != VK_SUCCESS) rt_fatal("vk: cannot retire DLSS-G inputs (%d)", (int)idle);
}

void vk_sl_dlssg_before_write(VkImage depth) {
    vk_queue_lock();
    if (S.pending.queue && (!depth || depth == S.pending.frame.depth)) {
        const DlssgInputWait pending = S.pending;
        VkSubmitInfo2 submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        submit.waitSemaphoreInfoCount = 1;
        submit.pWaitSemaphoreInfos = &pending.wait;
        VkResult result = vkQueueSubmit2(pending.queue, 1, &submit, VK_NULL_HANDLE);
        if (result != VK_SUCCESS) {
            retire_dlssg_inputs();
            S.pace_ready = false;
            S.parallel_requested = false;
            rt_log("vk: DLSS-G input wait failed (%d) for frame %llu generation %u, reverting to serial",
                   (int)result, (unsigned long long)pending.frame.frame_id, pending.frame.generation);
        }
        S.pending = {};
    }
    vk_queue_unlock();
}

static void defer_dlssg_input_wait(VkQueue queue, VkResult present, const sl::DLSSGState &state, bool valid, VkSlPresentFrame frame) {
    if (S.pending.queue) vk_sl_dlssg_before_write(VK_NULL_HANDLE);
    const auto semaphore = reinterpret_cast<VkSemaphore>(state.inputsProcessingCompletionFence);
    const uint64_t value = state.lastPresentInputsProcessingCompletionFenceValue;
    const bool ready = (present == VK_SUCCESS || present == VK_SUBOPTIMAL_KHR) && valid &&
                       state.status == sl::DLSSGStatus::eOk && frame.depth && frame.frame_id && semaphore && value;
    const bool signaled = ready && (semaphore != S.last_input_semaphore || value > S.last_input_value);
    if (signaled) {
        S.last_input_semaphore = semaphore;
        S.last_input_value = value;
    }
    S.pace_ready = S.parallel_active && signaled && state.numFramesActuallyPresented == 3 &&
                   S.last_dlssg_gen == 2 && S.last_dlssg_mode == sl::DLSSGMode::eOn;
    if (!S.parallel_active) {
        if (signaled && state.numFramesActuallyPresented > 1 && S.last_dlssg_mode != sl::DLSSGMode::eOff &&
            frame.frame_id != S.last_dlssg_opt_frame) {
            S.parallel_requested = true;
            S.parallel_probe = false;
        }
        return;
    }
    if (signaled) {
        VkSemaphoreSubmitInfo wait{};
        wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        wait.semaphore = semaphore;
        wait.value = value;
        wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        S.pending = {queue, frame, wait};
        return;
    }
    retire_dlssg_inputs();
    S.parallel_probe = valid && state.numFramesActuallyPresented <= 1 && S.parallel_requested;
    S.parallel_requested = false;
    rt_log("vk: DLSS-G parallel input wait unavailable (frame=%llu present=%d state=%d count=%u value=%llu), reverting to serial",
           (unsigned long long)frame.frame_id, (int)present, (int)valid, (unsigned)state.numFramesActuallyPresented,
           (unsigned long long)value);
}

VkResult vk_sl_queue_present(VkQueue queue, const VkPresentInfoKHR *pi, VkSlPresentFrame frame) {
    if (!vk_sl_active() || !S.pVkQueuePresentKHR) return vkQueuePresentKHR(queue, pi);
    const uint64_t frame_id = frame.frame_id;
    if (frame_id) vk_sl_marker(VK_SL_MARKER_PRESENT_START, frame_id);
    VkResult r = S.pVkQueuePresentKHR(queue, pi);
    if (frame_id) vk_sl_marker(VK_SL_MARKER_PRESENT_END, frame_id);

    if (S.dlssg_on && S.pSlDLSSGGetState) {
        sl::DLSSGState gst{};
        bool valid = S.pSlDLSSGGetState(sl::ViewportHandle{}, gst, nullptr) == sl::Result::eOk;
        if (S.parallel_active || S.parallel_probe) defer_dlssg_input_wait(queue, r, gst, valid, frame);
        if (valid) {
            if (gst.status != sl::DLSSGStatus::eOk) {
                char msg[96];
                snprintf(msg, sizeof msg, "DLSS-G runtime status 0x%x (interpolation paused)", (unsigned)gst.status);
                warn_bit(10, msg);
            }
            S.presented_total.fetch_add(gst.numFramesActuallyPresented, std::memory_order_relaxed);
            if (rt_trace & RT_TRACE_PRESENT)
                rt_log("DLSS-G present: %llu %llu %u %u %d %llu %d %d", (unsigned long long)frame_id,
                       (unsigned long long)plat_now_ns(), (unsigned)gst.numFramesActuallyPresented, (unsigned)gst.status,
                       (int)S.parallel_active, (unsigned long long)gst.lastPresentInputsProcessingCompletionFenceValue,
                       (int)!!S.pending.queue, (int)r);
        }
    }
    return r;
}

int vk_sl_dlss_available(void) { return vk_sl_active() && S.dlss_avail ? 1 : 0; }
int vk_sl_dlssg_available(void) { return vk_sl_active() && S.dlssg_avail ? 1 : 0; }
int vk_sl_dlssg_max_gen(void) { return vk_sl_active() && S.dlssg_avail ? S.dlssg_max_gen.load() : 0; }
int vk_sl_dlssg_dynamic_supported(void) { return vk_sl_active() && S.dlssg_avail && S.dlssg_dynamic_avail ? 1 : 0; }
int vk_sl_reflex_available(void) { return vk_sl_active() && S.reflex_avail ? 1 : 0; }

int vk_sl_dlss_wanted(void) { return vk_sl_dlss_available() && cfg_bool("XC2_DLSS"); }

int vk_sl_dlssg_wanted(void) {
    if (!vk_sl_dlssg_available()) return 0;
    if (!parse_dlss_fg_count()) return 0;
    if (!has_upscaler_inputs()) {
        warn_bit(0, "DLSS Frame Generation needs XC2_DLSS=1 or XC2_FSR3=1 for depth, motion vectors and HUD-less inputs");
        return 0;
    }
    return 1;
}

int vk_sl_dlssg_active(void) { return vk_sl_active() && S.dlssg_on ? 1 : 0; }
int vk_sl_dlssg_parallel(void) { return vk_sl_dlssg_active() && S.parallel_active; }
int vk_sl_dlssg_pace_ready(void) { return S.pace_ready && S.parallel_requested && S.dlssg_on; }
int vk_sl_dlssg_loaded(void) { return vk_sl_active() && S.dlssg_loaded ? 1 : 0; }
int vk_sl_reflex_wanted(void) { return vk_sl_reflex_available() && desired_reflex_mode() != sl::ReflexMode::eOff; }
int vk_sl_reflex_active(void) { return vk_sl_active() && S.reflex_on ? 1 : 0; }

static bool dlss_mode_accepts(sl::DLSSMode mode, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh) {
    uint32_t idx = (uint32_t)mode;
    if (idx == 0 || idx >= (uint32_t)sl::DLSSMode::eCount || !ow || !oh) return false;
    DlssModeRange &r = S.dlss_ranges[idx];
    if (!r.probed || r.ow != ow || r.oh != oh) {
        r = DlssModeRange{};
        r.probed = true;
        r.ow = ow;
        r.oh = oh;
        if (S.pSlDLSSGetOptimalSettings) {
            sl::DLSSOptions probe{};
            probe.mode = mode;
            probe.outputWidth = ow;
            probe.outputHeight = oh;
            sl::DLSSOptimalSettings os{};
            if (S.pSlDLSSGetOptimalSettings(probe, os) == sl::Result::eOk && os.optimalRenderWidth > 0 &&
                os.optimalRenderHeight > 0) {
                r.valid = true;
                r.min_w = os.renderWidthMin ? os.renderWidthMin : os.optimalRenderWidth;
                r.min_h = os.renderHeightMin ? os.renderHeightMin : os.optimalRenderHeight;
                r.max_w = os.renderWidthMax ? os.renderWidthMax : os.optimalRenderWidth;
                r.max_h = os.renderHeightMax ? os.renderHeightMax : os.optimalRenderHeight;
                if (mode == sl::DLSSMode::eDLAA) {
                    r.min_w = r.max_w = ow;
                    r.min_h = r.max_h = oh;
                }
            }
        }
    }
    if (!r.valid) return false;
    return rw >= r.min_w && rw <= r.max_w && rh >= r.min_h && rh <= r.max_h;
}

static sl::DLSSPreset desired_dlss_preset(void) {
    const char *m = cfg_value("XC2_DLSS_MODEL");
    if (!m || !*m || !strcasecmp(m, "K")) return sl::DLSSPreset::ePresetK;
    if (!strcasecmp(m, "M")) return sl::DLSSPreset::ePresetM;
    if (!strcasecmp(m, "L")) return sl::DLSSPreset::ePresetL;
    if (!strcasecmp(m, "J")) return sl::DLSSPreset::ePresetJ;
    if (!strcasecmp(m, "E")) return sl::DLSSPreset::ePresetE;
    if (!strcasecmp(m, "F")) return sl::DLSSPreset::ePresetF;
    if (!strcasecmp(m, "default")) return sl::DLSSPreset::eDefault;
    return sl::DLSSPreset::ePresetK;
}

static sl::DLSSPreset select_dlss_preset(bool consts_done) {
    sl::DLSSPreset preset = desired_dlss_preset();
    if (S.last_dlss_preset != sl::DLSSPreset::eCount && preset != S.last_dlss_preset &&
        (menu_is_open() || consts_done))
        return S.last_dlss_preset;
    return preset;
}

static const char *dlss_mode_name(sl::DLSSMode m) {
    switch (m) {
    case sl::DLSSMode::eDLAA: return "DLAA";
    case sl::DLSSMode::eUltraQuality: return "UltraQuality";
    case sl::DLSSMode::eMaxQuality: return "Quality";
    case sl::DLSSMode::eBalanced: return "Balanced";
    case sl::DLSSMode::eMaxPerformance: return "Performance";
    case sl::DLSSMode::eUltraPerformance: return "UltraPerformance";
    default: return "Off";
    }
}

static const char *dlss_preset_name(sl::DLSSPreset p) {
    switch (p) {
    case sl::DLSSPreset::eDefault: return "default";
    case sl::DLSSPreset::ePresetE: return "E";
    case sl::DLSSPreset::ePresetF: return "F";
    case sl::DLSSPreset::ePresetJ: return "J";
    case sl::DLSSPreset::ePresetK: return "K";
    case sl::DLSSPreset::ePresetL: return "L";
    case sl::DLSSPreset::ePresetM: return "M";
    default: return "custom";
    }
}

static sl::DLSSMode pick_dlss_mode(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh) {
    // When render resolution is already 1:1 (for instance, while a render-scale preset awaits restart),
    // stay on native DLAA instead of feeding 1:1 inputs into a scaled preset.
    if (rw >= ow && rh >= oh) return sl::DLSSMode::eDLAA;

    const char *q = cfg_value("XC2_DLSS_QUALITY");
    sl::DLSSMode explicit_want = sl::DLSSMode::eOff;
    if (q && !strcasecmp(q, "dlaa")) explicit_want = sl::DLSSMode::eDLAA;
    else if (q && !strcasecmp(q, "ultra_quality")) explicit_want = sl::DLSSMode::eUltraQuality;
    else if (q && !strcasecmp(q, "quality")) explicit_want = sl::DLSSMode::eMaxQuality;
    else if (q && !strcasecmp(q, "balanced")) explicit_want = sl::DLSSMode::eBalanced;
    else if (q && !strcasecmp(q, "performance")) explicit_want = sl::DLSSMode::eMaxPerformance;
    else if (q && !strcasecmp(q, "ultra_performance")) explicit_want = sl::DLSSMode::eUltraPerformance;

    if (explicit_want != sl::DLSSMode::eOff) {
        // Streamline's sl.dlss plugin (dlssEntry.cpp) does not forward ultraQualityPreset to NGX or
        // recreate DLSSContext when it changes, so eUltraQuality stays stuck on NGX's title default.
        // Prefer eMaxQuality when it accepts the 75% render size so XC2_DLSS_MODEL still applies.
        if (explicit_want == sl::DLSSMode::eUltraQuality && dlss_mode_accepts(sl::DLSSMode::eMaxQuality, rw, rh, ow, oh))
            return sl::DLSSMode::eMaxQuality;
        if (dlss_mode_accepts(explicit_want, rw, rh, ow, oh)) return explicit_want;
        warn_bit(9, "selected DLSS quality preset awaits restart for 3D render scale; using compatible mode for current render size");
    }

    static const sl::DLSSMode kOrderHigh[] = {sl::DLSSMode::eMaxQuality, sl::DLSSMode::eUltraQuality,
                                              sl::DLSSMode::eBalanced, sl::DLSSMode::eMaxPerformance,
                                              sl::DLSSMode::eUltraPerformance};
    static const sl::DLSSMode kOrderQual[] = {sl::DLSSMode::eMaxQuality, sl::DLSSMode::eBalanced,
                                              sl::DLSSMode::eUltraQuality, sl::DLSSMode::eMaxPerformance,
                                              sl::DLSSMode::eUltraPerformance};
    static const sl::DLSSMode kOrderBal[] = {sl::DLSSMode::eBalanced, sl::DLSSMode::eMaxQuality,
                                             sl::DLSSMode::eMaxPerformance, sl::DLSSMode::eUltraPerformance,
                                             sl::DLSSMode::eUltraQuality};
    static const sl::DLSSMode kOrderPerf[] = {sl::DLSSMode::eMaxPerformance, sl::DLSSMode::eBalanced,
                                              sl::DLSSMode::eUltraPerformance, sl::DLSSMode::eMaxQuality};
    static const sl::DLSSMode kOrderUperf[] = {sl::DLSSMode::eUltraPerformance, sl::DLSSMode::eMaxPerformance,
                                               sl::DLSSMode::eBalanced, sl::DLSSMode::eMaxQuality};

    if (explicit_want == sl::DLSSMode::eOff && !strcmp(cfg_value("XC2_RENDER_SCALE"), "game")) {
        // Keep one mode across XC2's 70..100% dynamic range so DLSSContext does not rebuild mid-gameplay.
        for (sl::DLSSMode m : kOrderQual)
            if (dlss_mode_accepts(m, rw, rh, ow, oh)) return m;
    }
    float ratio = ow ? (float)rw / (float)ow : 1.0f;
    const sl::DLSSMode *list = kOrderQual;
    size_t n = sizeof kOrderQual / sizeof *kOrderQual;
    if (ratio >= 0.72f) { list = kOrderHigh; n = sizeof kOrderHigh / sizeof *kOrderHigh; }
    else if (ratio >= 0.62f) { list = kOrderQual; n = sizeof kOrderQual / sizeof *kOrderQual; }
    else if (ratio >= 0.54f) { list = kOrderBal; n = sizeof kOrderBal / sizeof *kOrderBal; }
    else if (ratio >= 0.41f) { list = kOrderPerf; n = sizeof kOrderPerf / sizeof *kOrderPerf; }
    else { list = kOrderUperf; n = sizeof kOrderUperf / sizeof *kOrderUperf; }
    for (size_t i = 0; i < n; i++)
        if (dlss_mode_accepts(list[i], rw, rh, ow, oh)) return list[i];
    return sl::DLSSMode::eMaxQuality;
}

int vk_sl_dlss_upscale(VkCommandBuffer cb, const VkSlUpscaleParams *p) {
    if (!vk_sl_dlss_available() || !p || !cb || !S.pSlDLSSSetOptions || !S.pSlEvaluateFeature) return 0;
    if (!p->color_in || !p->color_out || !p->depth || !p->mvec || !p->rw || !p->rh || !p->ow || !p->oh) return 0;

    bool consts_done = false;
    sl::FrameToken *tok = token_for(p->frame_id, &consts_done);
    if (!tok) return 0;

    sl::DLSSOptions dopt{};
    dopt.mode = pick_dlss_mode(p->rw, p->rh, p->ow, p->oh);
    dopt.outputWidth = p->ow;
    dopt.outputHeight = p->oh;
    dopt.colorBuffersHDR = sl::Boolean::eFalse;
    dopt.useAutoExposure = sl::Boolean::eFalse;
    dopt.exposureScale = 1.0f;
    dopt.preExposure = 1.0f;
    dopt.indicatorInvertAxisX = sl::Boolean::eFalse;
    dopt.indicatorInvertAxisY = sl::Boolean::eFalse;
    sl::DLSSPreset preset = select_dlss_preset(consts_done);
    dopt.dlaaPreset = preset;
    dopt.qualityPreset = preset;
    dopt.balancedPreset = preset;
    dopt.performancePreset = preset;
    dopt.ultraPerformancePreset = preset;
    dopt.ultraQualityPreset = preset;
    if (S.pSlDLSSSetOptions(sl::ViewportHandle{}, dopt) != sl::Result::eOk) {
        warn_bit(1, "slDLSSSetOptions failed");
        return 0;
    }
    if (dopt.mode != S.last_dlss_mode || preset != S.last_dlss_preset || p->rw != S.last_dlss_rw ||
        p->rh != S.last_dlss_rh || p->ow != S.last_dlss_ow || p->oh != S.last_dlss_oh) {
        S.last_dlss_mode = dopt.mode;
        S.last_dlss_preset = preset;
        S.last_dlss_rw = p->rw;
        S.last_dlss_rh = p->rh;
        S.last_dlss_ow = p->ow;
        S.last_dlss_oh = p->oh;
        rt_log("vk: NVIDIA DLSS mode %s, model %s (%ux%u -> %ux%u)", dlss_mode_name(dopt.mode),
               dlss_preset_name(preset), p->rw, p->rh, p->ow, p->oh);
    }

    if (!consts_done) {
        sl::Constants consts{};
        build_constants(consts, p->rw, p->rh, p->near_z, p->far_z, p->fov, p->jitter, p->reset);
        sl::Result cr = S.pSlSetConstants(consts, *tok, sl::ViewportHandle{});
        if (cr != sl::Result::eOk && cr != sl::Result::eErrorDuplicatedConstants) {
            warn_bit(2, "slSetConstants (DLSS) failed");
            return 0;
        }
        mark_constants_set(p->frame_id, tok);
    }

    uint32_t iw = p->img_w ? p->img_w : p->rw;
    uint32_t ih = p->img_h ? p->img_h : p->rh;
    sl::Resource rIn = make_sl_tex(p->color_in, p->color_in_view, p->color_in_layout, p->color_in_fmt, iw, ih, p->color_in_usage);
    sl::Resource rOut = make_sl_tex(p->color_out, p->color_out_view, p->color_out_layout, p->color_out_fmt, p->ow, p->oh, p->color_out_usage);
    sl::Resource rDep = make_sl_tex(p->depth, p->depth_view, p->depth_layout, p->depth_fmt, iw, ih, p->depth_usage);
    sl::Resource rMv = make_sl_tex(p->mvec, p->mvec_view, p->mvec_layout, p->mvec_fmt, iw, ih, p->mvec_usage);

    sl::Extent extRender{0, 0, p->rw, p->rh};
    sl::Extent extOut{0, 0, p->ow, p->oh};
    sl::ResourceTag tags[] = {
        sl::ResourceTag(&rIn, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eOnlyValidNow, &extRender),
        sl::ResourceTag(&rOut, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eOnlyValidNow, &extOut),
        sl::ResourceTag(&rDep, sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow, &extRender),
        sl::ResourceTag(&rMv, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow, &extRender),
    };
    if (S.pSlSetTagForFrame(*tok, sl::ViewportHandle{}, tags, 4, cb) != sl::Result::eOk) {
        warn_bit(3, "slSetTagForFrame (DLSS) failed");
        return 0;
    }

    sl::ViewportHandle vp{};
    const sl::BaseStructure *inputs[] = {&vp};
    sl::Result er = S.pSlEvaluateFeature(sl::kFeatureDLSS, *tok, inputs, 1, cb);
    if (er == sl::Result::eWarnOutOfVRAM) {
        warn_bit(8, "DLSS exceeded OS VRAM budget (continuing)");
        return 1;
    }
    if (er != sl::Result::eOk) {
        char msg[96];
        snprintf(msg, sizeof msg, "slEvaluateFeature (DLSS) failed (%d)", (int)er);
        warn_bit(4, msg);
        return 0;
    }
    return 1;
}

static void blit_hudless(VkCommandBuffer cb, const VkSlFgFrameParams *p, HudlessImage &dst) {
    S.hudless_par = (S.hudless_par + 1u) % S.HUDLESS_RING;

    // Clear black bars when the fitted game picture is smaller than the swapchain, then blit the HUD-less scene.
    barrier_layout(cb, dst.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0,
                   VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    if (p->rect[0] != 0 || p->rect[1] != 0 || (uint32_t)p->rect[2] != p->sc_w || (uint32_t)p->rect[3] != p->sc_h) {
        VkClearColorValue black{};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, dst.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
        VkMemoryBarrier2 mb{};
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        mb.srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
        mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT;
        mb.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        VkDependencyInfo md{};
        md.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        md.memoryBarrierCount = 1;
        md.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cb, &md);
    }

    barrier_layout(cb, p->hudless, p->hudless_layout, p->hudless_layout,
                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);

    VkImageBlit region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.srcOffsets[0] = {0, 0, 0};
    region.srcOffsets[1] = {(int32_t)p->ow, (int32_t)p->oh, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstOffsets[0] = {p->rect[0], p->rect[1], 0};
    region.dstOffsets[1] = {p->rect[0] + p->rect[2], p->rect[1] + p->rect[3], 1};
    vkCmdBlitImage(cb, p->hudless, p->hudless_layout, dst.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_LINEAR);

    barrier_layout(cb, dst.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    dst.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

int vk_sl_dlssg_prepare(VkCommandBuffer cb, const VkSlFgFrameParams *p, VkFormat sc_fmt) {
    if (!vk_sl_dlssg_active() || !p || !cb || !S.pSlDLSSGSetOptions) return 0;
    int gen = parse_dlss_fg_count();
    if (gen <= 0 || !p->hudless || !p->depth || !p->mvec || !p->depth_view || !p->mvec_view ||
        !p->ow || !p->oh || !p->sc_w || !p->sc_h || p->rect[2] <= 0 || p->rect[3] <= 0) {
        vk_sl_dlssg_disable_present(p->frame_id);
        return 0;
    }
    bool consts_done = false;
    sl::FrameToken *tok = token_for(p->frame_id, &consts_done);
    if (!tok) return 0;

    bool direct = sc_fmt == VK_FORMAT_B8G8R8A8_UNORM && p->hudless_fmt == sc_fmt && p->hudless_view &&
                  p->ow == p->sc_w && p->oh == p->sc_h && !p->rect[0] && !p->rect[1] &&
                  p->rect[2] == (int)p->sc_w && p->rect[3] == (int)p->sc_h;
    if (!ensure_hudless_targets(p->sc_w, p->sc_h, sc_fmt, direct)) return 0;
    HudlessImage src{p->hudless, VK_NULL_HANDLE, p->hudless_view, p->hudless_layout};
    HudlessImage &dst = direct ? src : S.hudless[S.hudless_par];
    VkImageMemoryBarrier2 inputs[3];
    uint32_t input_count = 0;
    if (!direct) {
        blit_hudless(cb, p, dst);
    } else {
        static bool logged;
        if (!logged) rt_log("vk: DLSS-G direct HUDless %ux%u format %u", p->sc_w, p->sc_h, (unsigned)sc_fmt);
        logged = true;
        inputs[input_count++] = fg_input_barrier(dst.img, dst.layout);
    }
    inputs[input_count++] = fg_input_barrier(p->depth, p->depth_layout);
    inputs[input_count++] = fg_input_barrier(p->mvec, p->mvec_layout);
    image_barriers(cb, inputs, input_count);

    if (!consts_done) {
        sl::Constants consts{};
        build_constants(consts, p->rw, p->rh, p->near_z, p->far_z, p->fov, p->jitter, p->reset);
        sl::Result cr = S.pSlSetConstants(consts, *tok, sl::ViewportHandle{});
        if (cr != sl::Result::eOk && cr != sl::Result::eErrorDuplicatedConstants) {
            warn_bit(5, "slSetConstants (DLSS-G) failed");
            return 0;
        }
        mark_constants_set(p->frame_id, tok);
    }

    sl::DLSSGMode want_mode = desired_dlssg_mode();
    bool dyn_res = !strcmp(cfg_value("XC2_RENDER_SCALE"), "game");
    if (S.parallel_active != S.parallel_requested || S.last_dlssg_mode != want_mode || S.last_dlssg_gen != gen ||
        S.last_dlssg_dyn != dyn_res ||
        (!dyn_res && (S.last_dlssg_rw != p->rw || S.last_dlssg_rh != p->rh))) {
        if (S.last_dlssg_opt_frame != p->frame_id) {
            sl::DLSSGOptions gopt{};
            fill_dlssg_options(gopt, want_mode, gen, sc_fmt, p->depth_fmt, sc_fmt, p->sc_w, p->sc_h, p->rw, p->rh, p->ow,
                               p->oh, dyn_res, true);
            if (S.pSlDLSSGSetOptions(sl::ViewportHandle{}, gopt) != sl::Result::eOk) {
                S.parallel_requested = false;
                warn_bit(6, "slDLSSGSetOptions (enable) failed");
                return 0;
            }
            if (S.parallel_active != S.parallel_requested)
                rt_log("vk: DLSS-G queue parallelism %s", S.parallel_requested ? "enabled" : "disabled");
            S.parallel_active = S.parallel_requested.load();
            S.last_dlssg_mode = want_mode;
            S.last_dlssg_gen = gen;
            S.last_dlssg_dyn = dyn_res;
            S.last_dlssg_rw = p->rw;
            S.last_dlssg_rh = p->rh;
            S.last_dlssg_opt_frame = p->frame_id;
        }
    }

    uint32_t iw = p->img_w ? p->img_w : p->rw;
    uint32_t ih = p->img_h ? p->img_h : p->rh;
    sl::Resource rHud = make_sl_tex(dst.img, dst.view, dst.layout, sc_fmt,
                                    p->sc_w, p->sc_h, direct ? p->hudless_usage : hudless_usage);
    sl::Resource rDep = make_sl_tex(p->depth, p->depth_view, p->depth_layout, p->depth_fmt, iw, ih, p->depth_usage);
    sl::Resource rMv = make_sl_tex(p->mvec, p->mvec_view, p->mvec_layout, p->mvec_fmt, iw, ih, p->mvec_usage);

    sl::Extent extSub{(uint32_t)p->rect[1], (uint32_t)p->rect[0], (uint32_t)p->rect[2], (uint32_t)p->rect[3]};
    sl::Extent extRender{0, 0, p->rw, p->rh};
    static const bool keep = [] {
        const char *value = cfg_get("XC2_DLSS_FG_RETAIN");
        return value && !strcmp(value, "1");
    }();
    const bool reuse = keep && direct && S.parallel_active && S.parallel_requested && gen == 2 && !dyn_res;
    static bool reported;
    if (reuse && !reported) {
        rt_log("vk: DLSS-G retain paired inputs through present");
        reported = true;
    }
    const auto lifetime = reuse ? sl::ResourceLifecycle::eValidUntilPresent : sl::ResourceLifecycle::eOnlyValidNow;
    sl::ResourceTag tags[] = {
        sl::ResourceTag(&rHud, sl::kBufferTypeHUDLessColor, lifetime, &extSub),
        sl::ResourceTag(nullptr, sl::kBufferTypeBackbuffer, sl::ResourceLifecycle{}, &extSub),
        sl::ResourceTag(&rDep, sl::kBufferTypeDepth, lifetime, &extRender),
        sl::ResourceTag(&rMv, sl::kBufferTypeMotionVectors, lifetime, &extRender),
    };
    if (S.pSlSetTagForFrame(*tok, sl::ViewportHandle{}, tags, 4, cb) != sl::Result::eOk) {
        warn_bit(7, "slSetTagForFrame (DLSS-G) failed");
        return 0;
    }
    return 1;
}

void vk_sl_dlssg_disable_present(uint64_t frame_id) {
    if (!vk_sl_active() || !S.dlssg_loaded || !S.pSlDLSSGSetOptions) return;
    if (S.last_dlssg_mode == sl::DLSSGMode::eOff) return;
    if (S.last_dlssg_opt_frame == frame_id) return;
    sl::DLSSGOptions gopt{};
    fill_dlssg_options(gopt, sl::DLSSGMode::eOff, 1, S.hudless_fmt, VK_FORMAT_R32_SFLOAT, S.hudless_fmt, S.hudless_w,
                       S.hudless_h, 0, 0, 0, 0, false, true);
    if (S.pSlDLSSGSetOptions(sl::ViewportHandle{}, gopt) != sl::Result::eOk) return;
    if (S.parallel_requested.exchange(false)) S.parallel_probe = true;
    S.pace_ready = false;
    S.parallel_active = false;
    S.last_dlssg_mode = sl::DLSSGMode::eOff;
    S.last_dlssg_opt_frame = frame_id;
    bool consts_done = false;
    sl::FrameToken *tok = token_for(frame_id, &consts_done);
    if (tok && S.pSlSetConstants && !consts_done) {
        sl::Constants consts{};
        float zero[2] = {0.0f, 0.0f};
        build_constants(consts, S.hudless_w ? S.hudless_w : 1280, S.hudless_h ? S.hudless_h : 720, 0.1f, 1000.0f,
                        0.8f, zero, 1);
        S.pSlSetConstants(consts, *tok, sl::ViewportHandle{});
        mark_constants_set(frame_id, tok);
    }
    if (tok && S.pSlSetTagForFrame) {
        sl::ResourceTag clear_hud(nullptr, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, nullptr);
        S.pSlSetTagForFrame(*tok, sl::ViewportHandle{}, &clear_hud, 1, nullptr);
    }
}

float vk_sl_dlssg_shown_fps(uint64_t now_ns) {
    if (!vk_sl_dlssg_active()) {
        S.fps_t0 = 0;
        S.fps_n0 = 0;
        S.fps_rate = -1.0f;
        return -1.0f;
    }
    uint64_t total = S.presented_total.load(std::memory_order_relaxed);
    if (!S.fps_t0 || now_ns <= S.fps_t0 || now_ns - S.fps_t0 > 2000000000ull) {
        S.fps_t0 = now_ns;
        S.fps_n0 = total;
        return S.fps_rate;
    }
    if (now_ns - S.fps_t0 < 500000000ull) return S.fps_rate;
    if (total >= S.fps_n0)
        S.fps_rate = (float)((total - S.fps_n0) * 1e9 / (double)(now_ns - S.fps_t0));
    S.fps_t0 = now_ns;
    S.fps_n0 = total;
    return S.fps_rate;
}

void vk_sl_reflex_sync(void) {
    if (!vk_sl_reflex_available() || !S.pSlReflexSetOptions) return;
    unsigned cv = cfg_version();
    sl::ReflexMode want = desired_reflex_mode();
    if (S.reflex_synced && cv == S.last_cfg_ver && want == S.last_reflex_mode) return;

    sl::ReflexOptions ropt{};
    ropt.mode = want;
    ropt.frameLimitUs = 0;   // XC2 frame_step_limit_hz and DLSS-G own frame pacing
    ropt.useMarkersToOptimize = false;
    ropt.virtualKey = 0;
    if (S.pSlReflexSetOptions(ropt) == sl::Result::eOk) {
        S.last_cfg_ver = cv;
        S.last_reflex_mode = want;
        S.reflex_synced = true;
        S.reflex_on = (want != sl::ReflexMode::eOff);
        if (S.pSlReflexGetState) {
            sl::ReflexState rst{};
            if (S.pSlReflexGetState(rst) == sl::Result::eOk)
                S.flash_driver_ctrl.store(rst.flashIndicatorDriverControlled, std::memory_order_relaxed);
        }
    }
}

uint64_t vk_sl_frame_begin(void) {
    if (!vk_sl_active() || !S.pSlGetNewFrameToken) return 0;
    vk_sl_reflex_sync();
    std::lock_guard<std::mutex> lk(S.tok_mu);
    uint32_t idx = S.sl_frame_idx.fetch_add(1, std::memory_order_relaxed);
    sl::FrameToken *tok = nullptr;
    if (S.pSlGetNewFrameToken(tok, &idx) != sl::Result::eOk || !tok) {
        S.simulation_id.store(0, std::memory_order_release);
        return 0;
    }
    uint64_t id = S.seq_id.fetch_add(1, std::memory_order_relaxed) + 1;
    S.frames[id % kFrameRingSize] = FrameSlot{id, tok, false, false};
    S.simulation_id.store(id, std::memory_order_release);
    return id;
}

uint64_t vk_sl_current_frame(void) {
    return S.simulation_id.load(std::memory_order_acquire);
}

void vk_sl_set_replay_frame(uint64_t frame_id) {
    S.replay_id.store(frame_id, std::memory_order_relaxed);
}

uint64_t vk_sl_replay_frame(void) {
    uint64_t id = S.replay_id.load(std::memory_order_relaxed);
    return id ? id : S.simulation_id.load(std::memory_order_acquire);
}

void vk_sl_set_present_frame(uint64_t frame_id) {
    S.present_id.store(frame_id, std::memory_order_release);
}

uint64_t vk_sl_present_frame(void) {
    uint64_t id = S.present_id.load(std::memory_order_acquire);
    return id ? id : vk_sl_replay_frame();
}

uint64_t vk_sl_ensure_present_frame(uint64_t frame_id) {
    if (!vk_sl_active() || !S.pSlGetNewFrameToken) return frame_id;
    std::lock_guard<std::mutex> lk(S.tok_mu);
    if (frame_id) {
        FrameSlot &slot = S.frames[frame_id % kFrameRingSize];
        if (slot.id == frame_id && slot.tok && !slot.presented) {
            slot.presented = true;
            return frame_id;
        }
    }
    uint32_t idx = S.sl_frame_idx.fetch_add(1, std::memory_order_relaxed);
    sl::FrameToken *tok = nullptr;
    if (S.pSlGetNewFrameToken(tok, &idx) != sl::Result::eOk || !tok) return frame_id;
    uint64_t id = S.seq_id.fetch_add(1, std::memory_order_relaxed) + 1;
    S.frames[id % kFrameRingSize] = FrameSlot{id, tok, false, true};
    return id;
}

void vk_sl_reflex_sleep(uint64_t frame_id) {
    if (!vk_sl_reflex_active() || !S.pSlReflexSleep) return;
    sl::FrameToken *tok = token_for(frame_id);
    if (tok) S.pSlReflexSleep(*tok);
}

void vk_sl_marker(int marker_kind, uint64_t frame_id) {
    if (!vk_sl_active() || !S.pcl_avail || !S.pSlPCLSetMarker) return;
    if (!S.reflex_on && !S.dlssg_on) return;
    sl::PCLMarker m;
    switch (marker_kind) {
    case VK_SL_MARKER_SIM_START: m = sl::PCLMarker::eSimulationStart; break;
    case VK_SL_MARKER_SIM_END: m = sl::PCLMarker::eSimulationEnd; break;
    case VK_SL_MARKER_RENDER_START: m = sl::PCLMarker::eRenderSubmitStart; break;
    case VK_SL_MARKER_RENDER_END: m = sl::PCLMarker::eRenderSubmitEnd; break;
    case VK_SL_MARKER_PRESENT_START: m = sl::PCLMarker::ePresentStart; break;
    case VK_SL_MARKER_PRESENT_END: m = sl::PCLMarker::ePresentEnd; break;
    case VK_SL_MARKER_FLASH: m = sl::PCLMarker::eTriggerFlash; break;
    default: return;
    }
    sl::FrameToken *tok = token_for(frame_id);
    if (tok) S.pSlPCLSetMarker(m, *tok);
}

int vk_sl_handle_win32_msg(uint32_t msg) {
    if (!vk_sl_active() || !S.pcl_avail || !S.pSlPCLSetMarker) return 0;
    uint32_t ping_msg = S.pcl_stats_msg.load(std::memory_order_relaxed);
    if (ping_msg && msg == ping_msg) {
        sl::FrameToken *tok = token_for(0);
        if (tok) S.pSlPCLSetMarker(sl::PCLMarker::ePCLatencyPing, *tok);
        return 1;
    }
    if (msg == WM_LBUTTONDOWN && S.reflex_on && S.flash_driver_ctrl.load(std::memory_order_relaxed)) {
        sl::FrameToken *tok = token_for(0);
        if (tok) S.pSlPCLSetMarker(sl::PCLMarker::eTriggerFlash, *tok);
    }
    return 0;
}

#endif   // _WIN32

// NVIDIA Streamline integration (DLSS Super Resolution / DLAA, DLSS Frame Generation, Reflex, PCL).
// Loaded dynamically at runtime when sl.interposer.dll and its plugins sit next to xc2.exe on Windows;
// on Linux, non-NVIDIA GPUs, or installs without Streamline DLLs every function degrades cleanly to native Vulkan.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    VK_SL_MARKER_SIM_START = 0,
    VK_SL_MARKER_SIM_END,
    VK_SL_MARKER_RENDER_START,
    VK_SL_MARKER_RENDER_END,
    VK_SL_MARKER_PRESENT_START,
    VK_SL_MARKER_PRESENT_END,
    VK_SL_MARKER_FLASH,
};

typedef struct {
    VkImage color_in, color_out, depth, mvec;
    VkImageView color_in_view, color_out_view, depth_view, mvec_view;
    VkImageLayout color_in_layout, color_out_layout, depth_layout, mvec_layout;
    VkFormat color_in_fmt, color_out_fmt, depth_fmt, mvec_fmt;
    VkImageUsageFlags color_in_usage, color_out_usage, depth_usage, mvec_usage;
    uint32_t img_w, img_h, rw, rh, ow, oh;
    float jitter[2];
    float near_z, far_z, fov;
    int reset;
    uint64_t frame_id;
} VkSlUpscaleParams;

typedef struct {
    VkImage hudless, depth, mvec;
    VkImageView hudless_view, depth_view, mvec_view;
    VkImageLayout hudless_layout, depth_layout, mvec_layout;
    VkFormat hudless_fmt, depth_fmt, mvec_fmt;
    VkImageUsageFlags hudless_usage, depth_usage, mvec_usage;
    uint32_t img_w, img_h, rw, rh, ow, oh, sc_w, sc_h;
    int rect[4];
    float jitter[2];
    float near_z, far_z, fov;
    int reset;
    uint64_t frame_id;
} VkSlFgFrameParams;

typedef struct {
    uint64_t frame_id;
    VkImage depth;
    uint32_t generation;
} VkSlPresentFrame;

// Startup & teardown (vk_device.c)
int vk_sl_init(void);
void vk_sl_release_resources(void);
void vk_sl_shutdown(void);
int vk_sl_active(void);

// Vulkan instance / device proxies (vk_device.c, gfx_window_win.c, gfx_present.c)
VkResult vk_sl_create_instance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *alloc, VkInstance *inst);
void vk_sl_destroy_instance(VkInstance inst, const VkAllocationCallbacks *alloc);
VkResult vk_sl_enumerate_physical_devices(VkInstance inst, uint32_t *count, VkPhysicalDevice *pds);
int vk_sl_physical_device_supported(VkPhysicalDevice pd);
VkResult vk_sl_create_device(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *alloc, VkDevice *dev);
void vk_sl_destroy_device(VkDevice dev, const VkAllocationCallbacks *alloc);
VkResult vk_sl_device_wait_idle(VkDevice dev);

// Surface & swapchain proxies
VkResult vk_sl_create_win32_surface(VkInstance inst, const void *sci_win32, const VkAllocationCallbacks *alloc, VkSurfaceKHR *surface);
void vk_sl_destroy_surface(VkInstance inst, VkSurfaceKHR surface, const VkAllocationCallbacks *alloc);
VkResult vk_sl_create_swapchain(VkDevice dev, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *alloc, VkSwapchainKHR *sc, int want_dlssg);
void vk_sl_ensure_dlssg_loaded(int loaded);
void vk_sl_destroy_swapchain(VkDevice dev, VkSwapchainKHR sc, const VkAllocationCallbacks *alloc);
VkResult vk_sl_get_swapchain_images(VkDevice dev, VkSwapchainKHR sc, uint32_t *count, VkImage *images);
VkResult vk_sl_acquire_next_image(VkDevice dev, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t *idx);
VkResult vk_sl_queue_present(VkQueue queue, const VkPresentInfoKHR *pi, VkSlPresentFrame frame);

// Feature availability (meaningful after physical device probe / device creation)
int vk_sl_dlss_available(void);
int vk_sl_dlssg_available(void);
int vk_sl_dlssg_max_gen(void);   // max generated frames per rendered frame (1 = 2x, 3 = 4x, etc.)
int vk_sl_dlssg_dynamic_supported(void);   // 1 when Streamline reports Dynamic MFG (DLSSGMode::eDynamic) supported
int vk_sl_reflex_available(void);

// Active state & live configuration helpers
int vk_sl_dlss_wanted(void);     // XC2_DLSS=1 and DLSS supported
int vk_sl_dlssg_wanted(void);    // XC2_DLSS_FG!=off, DLSS-G supported, and DLSS or FSR3 provides scene inputs
int vk_sl_dlssg_active(void);    // swapchain is running with DLSS-G enabled for present
int vk_sl_dlssg_parallel(void);
int vk_sl_dlssg_pace_ready(void);
uint32_t vk_dlssg_height(void);
void vk_sl_dlssg_before_write(VkImage depth);
int vk_sl_dlssg_loaded(void);    // kFeatureDLSS_G is currently loaded on the device
int vk_sl_reflex_wanted(void);   // XC2_REFLEX!=off OR DLSS-G wanted
int vk_sl_reflex_active(void);

// Frame evaluation & tagging
int vk_sl_dlss_upscale(VkCommandBuffer cb, const VkSlUpscaleParams *p);
int vk_sl_dlssg_prepare(VkCommandBuffer cb, const VkSlFgFrameParams *p, VkFormat sc_fmt);
void vk_sl_dlssg_disable_present(uint64_t frame_id);
float vk_sl_dlssg_shown_fps(uint64_t now_ns);

// Frame tokens, Reflex sleep, PCL latency markers
uint64_t vk_sl_frame_begin(void);
uint64_t vk_sl_current_frame(void);
void vk_sl_set_replay_frame(uint64_t frame_id);
uint64_t vk_sl_replay_frame(void);
void vk_sl_set_present_frame(uint64_t frame_id);
uint64_t vk_sl_present_frame(void);
uint64_t vk_sl_ensure_present_frame(uint64_t frame_id);
void vk_sl_reflex_sync(void);
void vk_sl_reflex_sleep(uint64_t frame_id);
void vk_sl_marker(int marker_kind, uint64_t frame_id);
int vk_sl_handle_win32_msg(uint32_t msg);

#ifdef __cplusplus
}
#endif

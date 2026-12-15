// Vulkan surface and swapchain, present blit, 60 Hz vsync thread, focus: the window-system-free half of the window
// (the other half: gfx_window_win.c with Win32, gfx_window_sdl.c with SDL, through gfx_wsys.h).
// Swapchain set-up ported from LAS Recomp, runtime/nvn/vulkan/device.c:254-330 (https://github.com/peiikai/LASRecomp @
// da35b83a9611d046a9a681aae668d7085954d37f, MIT, Copyright (c) 2026 Peiikai). Focus and vsync behaviour from
// MacNativeGames, games/totk/runtime/frontend.m:88-97, 175-176, 350-352 (https://github.com/ly05010419/MacNativeGames @
// b75be8cfa704df3701e86130c8ced268e79d6b11, MIT, Copyright (c) 2026 MacNativeGames contributors).
//
// Threads: the window thread (the back end's) owns the window and never runs guest code. The vsync thread signals the
// bound system events. Presents come from any host thread (the back end's present worker) and take g_pl; every queue
// submission takes the recursive queue lock (vk_queue_lock). The swapchain is rebuilt lazily: a resize only marks it
// dirty (gfx_window_mark_dirty), the next present (or gfx_window_resize) rebuilds it.
//
// The in-game menu (ui/menu.h) draws over the game image in the present's command buffer, after the blit. The window's
// size and fullscreen state are the settings XC2_WINDOW_SIZE and XC2_FULLSCREEN, which the back end applies at start
// and whenever a cfg_set changes them (window_settings_live -> gfx_window_apply_settings). A screenshot
// (gfx_screenshot) is copied out of the swapchain image between the two.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "flight.h"
#include "fs.h"
#include "gfx.h"
#include "gfx_present_mode.h"
#include "gfx_wsys.h"
#include "nvn_api.h"
#include "png.h"
#include "ui/menu.h"
#include "vk.h"
#include "vk_sl.h"
#include "platform/platform.h"

#define FRAMES 2
#define SLOTS 4    // fence slots: FRAMES, twice as many while a frame is two presents (the built-in frame generation)
#define MAX_IMAGES 16
#define VSYNC_NS 1000000000ull
#define VSYNC_HZ 60

// ---- queue lock
static PlatRMutex g_ql;
void vk_queue_lock(void) { plat_rmutex_lock(&g_ql); }
void vk_queue_unlock(void) { plat_rmutex_unlock(&g_ql); }

// ---- window state shared with the back end
static VkSurfaceKHR g_surface;
static volatile int32_t g_dirty;               // the window was resized; swapchain stale
static volatile int32_t g_focused = 1;
static volatile int32_t g_focus_msgs;
static PlatRMutex g_start_lock;       // gfx_window_start / vsync start
static int g_started;

void gfx_window_mark_dirty(void) { plat_xchg32(&g_dirty, 1); }

// The window gained or lost the focus: the game hears it as nn::oe's focus state and a notification message.
void gfx_window_focus_changed(int in) {
    plat_xchg32(&g_focused, in);
    if (oe_set_focus(in)) oe_push_message(OE_MSG_FOCUS_STATE_CHANGED);   // pinned to 1 unless XC2_ASSUME_FOCUS=0
    plat_inc32(&g_focus_msgs);
}

// The window was closed: the process ends with it, as in MNG, once a save Commit still running in the background is
// done.
void gfx_window_closed(void) { gfx_exit_saved("window closed"); }

// Ends the process after the saves, the screenshots already taken and the profile are written: the window close and
// XC2_STOP_FRAME both end this way.
void gfx_exit_saved(const char *why) {
    rt_log("gfx: %s; exiting", why);
    fs_save_flush();
    gfx_screenshot_drain();
    vk_pipeline_save();
    prof_write();   // plat_exit runs no atexit handlers
    plat_exit(0);
}

// XC2_FULLSCREEN=1: borderless window over the monitor. XC2_WINDOW_SIZE=<w>x<h>: client area of the window (the
// swapchain follows the window; the game image is scaled to it).
int gfx_cfg_fullscreen(void) { return cfg_bool("XC2_FULLSCREEN"); }

void gfx_cfg_window_size(int *w, int *h) {
    int x = 0, y = 0;
    if (sscanf(cfg_value("XC2_WINDOW_SIZE"), "%dx%d", &x, &y) != 2 || x < 640 || y < 360 || x > 7680 || y > 4320)
        sscanf(cfg_meta("WINDOW_SIZE")->def, "%dx%d", &x, &y);   // unparsable or out of range: the default
    *w = x;
    *h = y;
}

// The refresh rate of the window's monitor (XC2_FPS_LIMIT=display), measured by the back end's window thread when the
// window opens, lands on another monitor or the display mode changes; readers take the stored value.
static volatile int32_t g_rate_mhz;   // millihertz, 0 unknown

void gfx_window_set_refresh(double hz) {
    int32_t mhz = (int32_t)(hz * 1000 + 0.5);
    if (mhz <= 0) return;   // unknown: keep the last measured rate (a monitor change clears it first, gfx_window_refresh_clear)
    if (plat_xchg32(&g_rate_mhz, mhz) != mhz) rt_log("gfx: monitor refresh rate %.3f Hz", hz);
}

void gfx_window_refresh_clear(void) { plat_xchg32(&g_rate_mhz, 0); }   // the display changed: the stored rate is another monitor's (or mode's) until re-measured

double gfx_window_refresh_hz(void) { return plat_cas32(&g_rate_mhz, 0, 0) / 1000.0; }

// ---- swapchain and present state (g_pl)
static PlatRMutex g_pl;
static VkSwapchainKHR g_sc;
static VkFormat g_sc_fmt;
static VkExtent2D g_sc_ext;
static int g_scaler;                        // the last present: 0 the game image 1:1, 1 scaled by the blit, 2 by FSR
static uint32_t g_sc_n;
static VkImage g_sc_img[MAX_IMAGES];
static VkImageView g_sc_view[MAX_IMAGES];   // colour attachment views for the menu overlay
static VkSemaphore g_render_done[MAX_IMAGES];
static VkCommandPool g_pool;
static VkCommandBuffer g_cb[SLOTS];
static VkFence g_fence[SLOTS];
static VkSemaphore g_acquire[SLOTS];
static unsigned g_frame;
static int g_fence_stuck;   // set while the slot's fence has not signalled after a 5 s wait: presents check it without waiting
static int g_capture;
static VkBuffer g_cap_buf;
static VmaAllocation g_cap_alloc;
static uint8_t *g_cap_ptr;
static VkDeviceSize g_cap_size;
static int g_cap_w, g_cap_h, g_cap_valid;
static int g_cap_stale_slot = -1;
// The swapchain images whose blits are submitted and whose presents wait for vk_present_flip, oldest first: one, or the
// generated picture's and the game's of one frame (vk_present_blit_pair).
static int g_flip_n;
static struct { uint32_t idx; VkSlPresentFrame frame; } g_flip[2];
static int g_dlssg_gap = 1;
static int g_own;                // the swapchain was made for the built-in frame generation (own_wanted)
// A pair's first pass, for its second: the picture generated, the overlay laid out and the fence slot
static struct { VkImage gen; int overlay; const char *menu_shot; VkFormat fmt; VkExtent2D ext; unsigned slot; } g_pair;

// ---- screenshots (gfx_screenshot, the gamepad's Capture button). The next present copies its picture, as it lands in
// the window but without black bars or the menu overlay, into a host buffer of its own and waits for the copy (the
// press costs that wait and a memcpy). The writer thread then turns the pixels into RGB and writes them compressed
// (png.c) to <exe dir>/screenshots/xc2-YYYYMMDD-HHMMSS.png, one shot after the other. It is one thread for the process:
// a detached thread per shot would leave its PlatThread record behind, and on Linux its signal stack. The present that
// takes a press drops it when the press is older than SHOT_STALE_NS (a minimised window) or SHOT_MAX shots are still
// waiting to be written; presses before the same present make one shot. The buffer goes away once its copy is done; one
// whose present did not complete stays until that fence slot signals or the device is idle, as the GPU may still write
// it. Every orderly exit waits up to SHOT_EXIT_MS for the shots already taken (gfx_screenshot_drain).
#define SHOT_MAX 2
#define SHOT_STALE_NS 2000000000ull
#define SHOT_EXIT_MS 5000
typedef struct { uint8_t *px; int w, h, bgra; char path[PLAT_PATH_MAX + 64]; } ShotJob;
static volatile int64_t g_shot_req;    // plat_now_ns + 1 of a press waiting for a present, 0 none
static volatile int32_t g_shot_busy;   // shots taken whose file is not written yet, at most SHOT_MAX
static ShotJob *g_shot;                // this present's (g_pl)
static VkBuffer g_shot_buf;            // this present's, or one a present did not complete (g_shot_stale_slot)
static VmaAllocation g_shot_alloc;
static void *g_shot_ptr;
static int g_shot_stale_slot = -1;     // the fence slot whose submission may still write g_shot_buf; -1 none (g_pl)
static PlatMutex g_shot_lock = PLAT_MUTEX_INIT;   // the writer thread's queue
static PlatCond g_shot_cond = PLAT_COND_INIT;
static ShotJob *g_shot_q[SHOT_MAX];
static int g_shot_qn;                  // jobs queued
static int g_shot_writer;              // the writer thread: 0 not started (or its start failed: the next shot tries
                                       // again), 1 running

// ---- XC2_FLIGHT thumbnails (flight.c; g_pl): each present also blits the swapchain image down into slot frame % g_th_n
// of a host-visible ring. A slot's tag names the frame it holds complete; recording a new frame clears the tag first,
// and the tag is set once the fence of that present has signalled.
#define TH_BYTES ((VkDeviceSize)FLIGHT_THUMB_W * FLIGHT_THUMB_H * 4)
static int g_th_n, g_th_failed;
static uint64_t g_th_frame;                // frame of the next vk_present_image call (vk_thumbs_frame)
static uint64_t *g_th_tag;                 // per ring slot
static uint64_t g_th_pending[SLOTS];       // per fence slot: the frame whose thumbnail its submission writes
static VkImage g_th_img;
static VmaAllocation g_th_img_alloc;
static VkFormat g_th_fmt;
static VkBuffer g_th_buf;
static VmaAllocation g_th_alloc;
static uint8_t *g_th_ptr;

// ---- vsync
static PlatMutex g_vs_lock = PLAT_MUTEX_INIT;
static uint64_t g_vs_ev[16];
static int g_vs_nev;
static volatile int32_t *g_vs_ctr[4];
static int g_vs_nctr;
static volatile int64_t g_ticks;
static volatile int64_t g_vs_start_ns;
static int g_vs_started;

static void vsync_main(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_HIGHEST);
    uint64_t n = 0;
    for (;;) {
        uint64_t start = (uint64_t)g_vs_start_ns;
        uint64_t due = start + (n + 1) * VSYNC_NS / VSYNC_HZ;
        uint64_t now = kern_now_ns();
        if (now > due + 100000000ull) {                  // the process stalled: restart the schedule, no catch-up burst
            g_vs_start_ns = (int64_t)(now - (n + 1) * VSYNC_NS / VSYNC_HZ);
        } else if (due > now) {
            plat_wait_ns(due - now);
        }
        n++;
        plat_xchg64(&g_ticks, (int64_t)n);
        uint64_t ev[16];
        volatile int32_t *ctr[4];
        int ne, nc;
        plat_mutex_lock_shared(&g_vs_lock);
        ne = g_vs_nev;
        nc = g_vs_nctr;
        memcpy(ev, g_vs_ev, sizeof ev);
        memcpy(ctr, g_vs_ctr, sizeof ctr);
        plat_mutex_unlock_shared(&g_vs_lock);
        for (int i = 0; i < nc; i++) plat_inc32(ctr[i]);
        for (int i = 0; i < ne; i++) kern_signal_system_event(ev[i]);
    }
    return;
}

static void vsync_ensure(void) {
    plat_rmutex_lock(&g_start_lock);
    if (!g_vs_started) {
        g_vs_started = 1;
        g_vs_start_ns = (int64_t)kern_now_ns();
        if (!plat_thread_spawn(vsync_main, NULL, "vsync", 0)) rt_fatal("gfx: cannot start the vsync thread");
    }
    plat_rmutex_unlock(&g_start_lock);
}

void gfx_vsync_bind(uint64_t system_event) {
    plat_mutex_lock(&g_vs_lock);
    int have = 0;
    for (int i = 0; i < g_vs_nev; i++) have |= g_vs_ev[i] == system_event;
    if (!have) {
        if (g_vs_nev == 16) rt_fatal("gfx: more than 16 vsync events");
        g_vs_ev[g_vs_nev++] = system_event;
    }
    plat_mutex_unlock(&g_vs_lock);
    vsync_ensure();
}

void gfx_vsync_bind_counter(volatile int32_t *counter) {
    plat_mutex_lock(&g_vs_lock);
    if (g_vs_nctr == 4) rt_fatal("gfx: more than 4 vsync counters");
    g_vs_ctr[g_vs_nctr++] = counter;
    plat_mutex_unlock(&g_vs_lock);
    vsync_ensure();
}

uint64_t gfx_vsync_ticks(void) { return (uint64_t)plat_cas64(&g_ticks, 0, 0); }
uint64_t gfx_vsync_time_ns(uint64_t tick) { return (uint64_t)g_vs_start_ns + tick * VSYNC_NS / VSYNC_HZ; }

// ---- focus
int gfx_window_focused(void) { return g_focused; }
unsigned gfx_window_focus_messages(void) { return (unsigned)g_focus_msgs; }

// Present path (g_pl held): a settings change (cfg_version) reaches the window thread, which applies a changed size or
// fullscreen; a changed XC2_VK_PRESENT rebuilds the swapchain at this present.
static void window_settings_live(void) {
    static unsigned seen;
    static int started;
    static char present[16];   // the XC2_VK_PRESENT the swapchain was made with
    static int fg;             // the XC2_FRAME_GEN it was made with
    static int sl_fg;
    unsigned v = cfg_version();
    int inputs = vk_upscaler_enabled();
    int sf = inputs && vk_sl_dlssg_wanted();
    // Switching upscalers can change which FSR frame generator owns the swapchain even when frame generation stays on.
    int f = inputs && !sf && cfg_bool("XC2_FRAME_GEN") ? (vk_sl_dlss_wanted() ? 2 : 1) : 0;
    if (started && v == seen && f == fg && sf == sl_fg) return;
    seen = v;
    const char *e = cfg_value("XC2_VK_PRESENT");
    if (!started || strncmp(e, present, sizeof present - 1) || f != fg || sf != sl_fg) {
        snprintf(present, sizeof present, "%s", e);
        fg = f;
        sl_fg = sf;
        if (started) plat_xchg32(&g_dirty, 1);   // frame generation changes which swapchain exists
    }
    if (started) gfx_window_apply_settings();
    started = 1;
}

// ---- swapchain
static const char *g_present_got = "";   // the XC2_VK_PRESENT value of the mode the swapchain got; "" before one

static VkPresentModeKHR pick_present_mode(VkPhysicalDevice pd, int sl_fg) {
    const char *e = cfg_value("XC2_VK_PRESENT");
    VkPresentModeKHR got = gfx_pick_present_mode(pd, g_surface, e, sl_fg);
    const char *name = gfx_present_mode_name(got);
    __atomic_store_n(&g_present_got, name, __ATOMIC_RELEASE);
    static int logged = -1;   // the mode last logged: a change from the menu shows in the log
    if ((int)got != logged) {
        logged = (int)got;
        rt_log("gfx: present mode %s (XC2_VK_PRESENT=%s)", name, e);
    }
    return got;
}

const char *gfx_window_present_mode(void) { return __atomic_load_n(&g_present_got, __ATOMIC_ACQUIRE); }

// One writer under g_pl. Timed runs can sample this while the last blit is still queued.
// Count calls accepted by the presentation backend, including built-in interpolation.
// A library swapchain can present asynchronously, so this does not measure scanout.
static uint64_t g_accepted;
uint64_t gfx_window_accepted_presents(void) { return __atomic_load_n(&g_accepted, __ATOMIC_RELAXED); }

// Queues the present of the oldest blit vk_present_blit or vk_present_blit_pair left waiting (g_pl held).
static void flip_one(void) {
    if (!g_flip_n) return;
    uint32_t idx = g_flip[0].idx;
    const VkSlPresentFrame frame = g_flip[0].frame;
    g_flip[0] = g_flip[1];
    g_flip_n--;
    if (!g_sc) return;
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
                           .pWaitSemaphores = &g_render_done[idx], .swapchainCount = 1, .pSwapchains = &g_sc,
                           .pImageIndices = &idx};
    vk_queue_lock();
    VkResult r;
    if (vk_fg_active()) {
        vk_sl_marker(VK_SL_MARKER_PRESENT_START, frame.frame_id);
        r = vk_fg_present(vk_ctx()->gfx_queue, &pi);
        vk_sl_marker(VK_SL_MARKER_PRESENT_END, frame.frame_id);
    } else {
        r = vk_sl_queue_present(vk_ctx()->gfx_queue, &pi, frame);
    }
    vk_queue_unlock();
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
        __atomic_store_n(&g_accepted, gfx_window_accepted_presents() + 1, __ATOMIC_RELAXED);
        vk_fg_count_present();
    }
    vk_device_fault_report(r);
    if (r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        g_dlssg_gap = 1;
        plat_xchg32(&g_dirty, 1);
    } else if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) plat_xchg32(&g_dirty, 1);
}

// Every present still waiting. A swapchain rebuild and the next blit start with it; the device release drops them.
static void flip_locked(void) {
    while (g_flip_n) flip_one();
}

static void free_capture(void) {
    VkCtx *c = vk_ctx();
    if (g_cap_buf && c) vmaDestroyBuffer(c->vma, g_cap_buf, g_cap_alloc);
    g_cap_buf = VK_NULL_HANDLE;
    g_cap_ptr = NULL;
    g_cap_size = 0;
    g_cap_valid = 0;
    g_cap_stale_slot = -1;
}

// The screenshot buffer, once no submission can write it: its copy completed, its fence slot signalled since, or the
// device is idle.
static void free_shot(void) {
    VkCtx *c = vk_ctx();
    if (g_shot_buf && c) vmaDestroyBuffer(c->vma, g_shot_buf, g_shot_alloc);
    g_shot_buf = VK_NULL_HANDLE;
    g_shot_ptr = NULL;
    g_shot_stale_slot = -1;
}

// The images a swapchain asks for: one more than the least the surface needs, and another one where a frame takes two.
enum { MAX_ASKED = 8 };
static uint32_t image_count(const VkSurfaceCapabilitiesKHR *caps) {
    uint32_t n = caps->minImageCount + 1 + (g_own ? 1 : 0);
    if (caps->maxImageCount && n > caps->maxImageCount) n = caps->maxImageCount;
    return n > MAX_ASKED ? MAX_ASKED : n;
}

// Whether the swapchain is made for the built-in frame generation. It holds two images at a time, and more than
// minImageCount are needed for that: with exactly that many the second acquire may wait for ever. image_count asks for
// MAX_ASKED at the most. The menu offers it by what is told here.
static int own_wanted(VkCtx *c, const VkSurfaceCapabilitiesKHR *caps) {
    int room = caps->minImageCount < MAX_ASKED && (!caps->maxImageCount || caps->maxImageCount > caps->minImageCount);
    vk_fg_own_room(room);
    return room && vk_fg_own_wanted(c);
}

// Release the old views once the device is idle. Each backend destroys or rebuilds its own swapchain.
static void release_swapchain_attachments(VkCtx *c) {
    for (uint32_t i = 0; i < g_sc_n; i++) {
        vkDestroySemaphore(c->device, g_render_done[i], NULL);
        g_render_done[i] = VK_NULL_HANDLE;
        if (g_sc_view[i]) vkDestroyImageView(c->device, g_sc_view[i], NULL);
        g_sc_view[i] = VK_NULL_HANDLE;
    }
    g_sc_n = 0;
    g_dlssg_gap = 1;
}

static VkResult create_swapchain_attachments(VkCtx *ctx) {
    uint32_t count = 0;
    VkResult result = vk_fg_images(ctx->device, g_sc, &count, NULL);
    if (result != VK_SUCCESS) return result;
    if (!count || count > MAX_IMAGES) return VK_ERROR_INITIALIZATION_FAILED;
    VkImage images[MAX_IMAGES] = {0};
    uint32_t capacity = count;
    result = vk_fg_images(ctx->device, g_sc, &count, images);
    if (result != VK_SUCCESS) return result;
    if (count != capacity) return VK_ERROR_INITIALIZATION_FAILED;
    VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    int menu_views = 1;
    for (uint32_t index = 0; index < count; ++index) {
        if (!images[index]) return VK_ERROR_INITIALIZATION_FAILED;
        VkSemaphore semaphore = VK_NULL_HANDLE;
        result = vkCreateSemaphore(ctx->device, &semaphore_info, NULL, &semaphore);
        if (result != VK_SUCCESS) return result;
        g_render_done[index] = semaphore;
        g_sc_img[index] = images[index];
        g_sc_view[index] = VK_NULL_HANDLE;
        g_sc_n = index + 1;
        if (!menu_views) continue;
        VkImageViewCreateInfo view_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = images[index],
                                           .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = g_sc_fmt,
                                           .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkImageView view = VK_NULL_HANDLE;
        result = vkCreateImageView(ctx->device, &view_info, NULL, &view);
        if (result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
            for (uint32_t previous = 0; previous < index; ++previous) {
                vkDestroyImageView(ctx->device, g_sc_view[previous], NULL);
                g_sc_view[previous] = VK_NULL_HANDLE;
            }
            menu_views = 0;
            rt_log("gfx: menu views unavailable (%d), continuing without overlay", (int)result);
            continue;
        }
        if (result != VK_SUCCESS) return result;
        g_sc_view[index] = view;
    }
    return VK_SUCCESS;
}

static int scale_dlssg_swapchain(VkCtx *ctx, VkSwapchainCreateInfoKHR *info, VkSwapchainPresentScalingCreateInfoEXT *scale) {
    uint32_t height = vk_dlssg_height();
    if (!height || !gfx_cfg_fullscreen() || info->imageExtent.height <= height ||
        info->imageExtent.width * 9 != info->imageExtent.height * 16)
        return 0;
    uint32_t width = height * 16 / 9;
    PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR query = (PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)
        vkGetInstanceProcAddr(ctx->instance, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
    if (!query) return 0;
    VkSurfacePresentModeEXT mode = {.sType = VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_EXT, .presentMode = info->presentMode};
    VkPhysicalDeviceSurfaceInfo2KHR surface = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR,
                                              .pNext = &mode, .surface = info->surface};
    VkSurfacePresentScalingCapabilitiesEXT limits = {.sType = VK_STRUCTURE_TYPE_SURFACE_PRESENT_SCALING_CAPABILITIES_EXT};
    VkSurfaceCapabilities2KHR caps = {.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR, .pNext = &limits};
    if (query(ctx->phys, &surface, &caps) != VK_SUCCESS || !(limits.supportedPresentScaling & VK_PRESENT_SCALING_STRETCH_BIT_EXT) ||
        width < limits.minScaledImageExtent.width || width > limits.maxScaledImageExtent.width ||
        height < limits.minScaledImageExtent.height || height > limits.maxScaledImageExtent.height) {
        rt_log("gfx: scaled DLSS-G presentation unavailable (flags %u)", limits.supportedPresentScaling);
        return 0;
    }
    scale->sType = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_SCALING_CREATE_INFO_EXT;
    scale->scalingBehavior = VK_PRESENT_SCALING_STRETCH_BIT_EXT;
    info->pNext = scale;
    info->imageExtent = (VkExtent2D){width, height};
    return 1;
}

// Returns 1 with a usable swapchain, 0 when the window has no area (minimised). Called with g_pl held.
static int rebuild_swapchain(void) {
    VkCtx *c = vk_ctx();
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(c->phys, g_surface, &caps) != VK_SUCCESS) return 0;
    int cw = 0, ch = 0;
    wsys_client_size(&cw, &ch);
    VkExtent2D ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent
                                                            : (VkExtent2D){(uint32_t)cw, (uint32_t)ch};
    if (!ext.width || !ext.height) return 0;
    uint32_t nf = 0;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(c->phys, g_surface, &nf, NULL) != VK_SUCCESS || !nf) return 0;
    VkSurfaceFormatKHR fmts[64];
    if (nf > 64) nf = 64;
    VkResult formats = vkGetPhysicalDeviceSurfaceFormatsKHR(c->phys, g_surface, &nf, fmts);
    if ((formats != VK_SUCCESS && formats != VK_INCOMPLETE) || !nf) return 0;
    // UNORM: the blit writes the bytes the game wrote (no sRGB encode).
    VkSurfaceFormatKHR sf = fmts[0];
    int found = 0;
    for (uint32_t i = 0; i < nf && !found; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; found = 1; }
    for (uint32_t i = 0; i < nf && !found; i++)
        if (fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; found = 1; }
    vk_queue_lock();
    VkResult idle = vk_device_wait_idle(c->device);
    if (idle != VK_SUCCESS) {
        vk_queue_unlock();
        vk_device_fault_report(idle);
        return 0;
    }
    release_swapchain_attachments(c);
    int sl_fg = vk_upscaler_enabled() && vk_sl_dlssg_wanted();
    int fg = !sl_fg && vk_fg_wanted();
    if (vk_fg_active()) {
        // Only FFX can rebuild the proxy in place or destroy it with the context.
        if (!fg) {
            vk_fg_shutdown(c);
            g_sc = VK_NULL_HANDLE;
        }
    } else if (g_sc && (fg || sl_fg || vk_sl_dlssg_active() || vk_sl_dlssg_loaded())) {
        // Destroy the Streamline swapchain before changing its owner or toggling the DLSS-G plugin.
        vk_sl_destroy_swapchain(c->device, g_sc, NULL);
        g_sc = VK_NULL_HANDLE;
    }
    if (fg) {
        vk_sl_ensure_dlssg_loaded(0);
        if (vk_sl_dlssg_available() && vk_sl_dlssg_loaded()) {
            // Keep the swapchain away from the AMD proxy while the plugin is loaded.
            if (vk_fg_active()) {
                vk_fg_shutdown(c);
                g_sc = VK_NULL_HANDLE;
            }
            fg = 0;
        }
    }
    VkSwapchainKHR old = vk_fg_active() ? VK_NULL_HANDLE : g_sc;
    g_own = !sl_fg && !fg && own_wanted(c, &caps);
    if (!g_own) {   // the device is idle
        vk_fg_own_release();
        g_pair.gen = VK_NULL_HANDLE;   // freed: the game's picture of this pair must not read it
    }
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_surface, .minImageCount = image_count(&caps),
        .imageFormat = sf.format, .imageColorSpace = sf.colorSpace, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,   // every surface supports it (the menu overlay draws into it)
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = pick_present_mode(c->phys, sl_fg), .clipped = VK_TRUE,
        .oldSwapchain = old};
    VkResult r = VK_ERROR_INITIALIZATION_FAILED;
    if (fg) {
        int got = vk_fg_swapchain(c, &ci, &g_sc);
        if (got > 0) {
            r = VK_SUCCESS;
        } else {
            fg = 0;
            if (vk_fg_active()) vk_fg_shutdown(c);
            g_sc = VK_NULL_HANDLE;
            g_own = own_wanted(c, &caps);   // AMD's library does not do it here: the built-in interpolation, where it can
            ci.minImageCount = image_count(&caps);
        }
    }
    if (!fg) {
        VkSwapchainPresentScalingCreateInfoEXT scale = {0};
        int scaled = sl_fg && scale_dlssg_swapchain(c, &ci, &scale);
        r = vk_sl_create_swapchain(c->device, &ci, NULL, &g_sc, sl_fg);
        if (r != VK_SUCCESS && scaled) {
            rt_log("gfx: scaled DLSS-G swapchain failed (%d), retrying at native size", (int)r);
            ci.imageExtent = ext;
            ci.pNext = NULL;
            r = vk_sl_create_swapchain(c->device, &ci, NULL, &g_sc, sl_fg);
        }
        if (r != VK_SUCCESS && sl_fg) {
            rt_log("gfx: DLSS-G swapchain failed (%d), retrying without frame generation", (int)r);
            ci.presentMode = pick_present_mode(c->phys, 0);
            r = vk_sl_create_swapchain(c->device, &ci, NULL, &g_sc, 0);
        }
    }
    if (old) vk_sl_destroy_swapchain(c->device, old, NULL);
    if (r != VK_SUCCESS) {
        rt_log("gfx: vkCreateSwapchainKHR failed (%d)", (int)r);
        g_sc = VK_NULL_HANDLE;
        vk_queue_unlock();
        return 0;
    }
    g_sc_fmt = sf.format;
    g_sc_ext = sl_fg ? ci.imageExtent : ext;
    r = create_swapchain_attachments(c);
    if (r != VK_SUCCESS) {
        release_swapchain_attachments(c);
        vk_queue_unlock();
        vk_device_fault_report(r);
        rt_log("gfx: swapchain attachment setup failed (%d), retrying", (int)r);
        return 0;
    }
    rt_log("gfx: swapchain ready, %u images, %ux%u, frame generation %s", g_sc_n, g_sc_ext.width, g_sc_ext.height,
           vk_fg_active() ? "on (FSR)" : g_own ? "on (built in)" : vk_sl_dlssg_active() ? "on (DLSS-G)" : "off");
    free_capture();
    free_shot();   // the device has been idle since vkDeviceWaitIdle above
    vk_queue_unlock();
    return 1;
}

static int create_swapchain(void) {
    flip_locked();
    plat_xchg32(&g_dirty, 0);
    if (rebuild_swapchain()) return 1;
    plat_xchg32(&g_dirty, 1);
    return 0;
}

static void sync_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 s0,
                         VkAccessFlags2 a0, VkPipelineStageFlags2 s1, VkAccessFlags2 a1) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = s0, .srcAccessMask = a0,
                               .dstStageMask = s1, .dstAccessMask = a1, .oldLayout = from, .newLayout = to,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &d);
}

static int ensure_capture_buffer(void) {
    if (g_cap_stale_slot >= 0) return 0;
    VkCtx *c = vk_ctx();
    VkDeviceSize need = (VkDeviceSize)g_sc_ext.width * g_sc_ext.height * 4;
    if (g_cap_buf && g_cap_size == need && g_cap_ptr) return 1;
    free_capture();
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = need, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (vmaCreateBuffer(c->vma, &bi, &ai, &g_cap_buf, &g_cap_alloc, &info) != VK_SUCCESS) { g_cap_buf = VK_NULL_HANDLE; return 0; }
    g_cap_ptr = info.pMappedData;
    g_cap_size = need;
    if (!g_cap_ptr) free_capture();
    return g_cap_ptr != NULL;
}

static int capture_complete(VkCtx *ctx, unsigned slot) {
    VkResult result = vkWaitForFences(ctx->device, 1, &g_fence[slot], VK_TRUE, 5000000000ull);
    if (result == VK_SUCCESS) result = vmaInvalidateAllocation(ctx->vma, g_cap_alloc, 0, VK_WHOLE_SIZE);
    if (result == VK_SUCCESS) return 1;
    g_cap_valid = 0;
    g_cap_stale_slot = (int)slot;
    vk_device_fault_report(result);
    rt_log("gfx: capture unavailable (%d), retaining buffer until slot completion", (int)result);
    return 0;
}

void vk_thumbs_enable(int n) {
    plat_rmutex_lock(&g_pl);
    if (!g_th_n && n > 0 && (g_th_tag = calloc((size_t)n, sizeof *g_th_tag))) g_th_n = n;
    plat_rmutex_unlock(&g_pl);
}

void vk_thumbs_frame(uint64_t frame) {
    plat_rmutex_lock(&g_pl);
    g_th_frame = frame;
    plat_rmutex_unlock(&g_pl);
}

static void free_thumbs(void) {
    VkCtx *c = vk_ctx();
    if (g_th_img && c) vmaDestroyImage(c->vma, g_th_img, g_th_img_alloc);
    if (g_th_buf && c) vmaDestroyBuffer(c->vma, g_th_buf, g_th_alloc);
    g_th_img = VK_NULL_HANDLE, g_th_buf = VK_NULL_HANDLE, g_th_ptr = NULL;
    if (g_th_tag) memset(g_th_tag, 0, sizeof *g_th_tag * (size_t)g_th_n);
    memset(g_th_pending, 0, sizeof g_th_pending);
}

// The ring and the blit target in the swapchain's format; allocated on the first present, the image again when the
// swapchain format changes. A failure turns the thumbnails off for the session.
static int ensure_thumbs(void) {
    if (!g_th_n || g_th_failed || !g_th_frame) return 0;
    VkCtx *c = vk_ctx();
    if (!g_th_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = TH_BYTES * (VkDeviceSize)g_th_n,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        if (vmaCreateBuffer(c->vma, &bi, &ai, &g_th_buf, &g_th_alloc, &info) != VK_SUCCESS || !info.pMappedData) {
            if (g_th_buf) vmaDestroyBuffer(c->vma, g_th_buf, g_th_alloc);
            g_th_buf = VK_NULL_HANDLE;
            g_th_failed = 1;
            rt_log("gfx: flight thumbnails off: no host-visible ring of %llu MB", (unsigned long long)(bi.size >> 20));
            return 0;
        }
        g_th_ptr = info.pMappedData;
    }
    if (g_th_img && g_th_fmt != g_sc_fmt) {
        vmaDestroyImage(c->vma, g_th_img, g_th_img_alloc);   // the previous present's fence was waited for: idle
        g_th_img = VK_NULL_HANDLE;
    }
    if (!g_th_img) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = g_sc_fmt,
                                .extent = {FLIGHT_THUMB_W, FLIGHT_THUMB_H, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(c->vma, &ci, &ai, &g_th_img, &g_th_img_alloc, NULL) != VK_SUCCESS) {
            g_th_img = VK_NULL_HANDLE;
            g_th_failed = 1;
            rt_log("gfx: flight thumbnails off: no %ux%u image", FLIGHT_THUMB_W, FLIGHT_THUMB_H);
            return 0;
        }
        g_th_fmt = g_sc_fmt;
    }
    return 1;
}

// dst (TRANSFER_SRC, the swapchain image just written) -> thumbnail image -> ring slot of g_th_frame.
static void record_thumb(VkCommandBuffer cb, VkImage dst, unsigned fence_slot) {
    uint64_t f = g_th_frame;
    unsigned ring = (unsigned)(f % (uint64_t)g_th_n);
    g_th_tag[ring] = 0;   // under g_pl: vk_thumbs_read no longer hands this slot out
    sync_barrier(cb, g_th_img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageBlit region = {
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int)g_sc_ext.width, (int)g_sc_ext.height, 1}},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {FLIGHT_THUMB_W, FLIGHT_THUMB_H, 1}}};
    vkCmdBlitImage(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_th_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
                   VK_FILTER_LINEAR);
    sync_barrier(cb, g_th_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                 VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy bc = {.bufferOffset = TH_BYTES * ring, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {FLIGHT_THUMB_W, FLIGHT_THUMB_H, 1}};
    vkCmdCopyImageToBuffer(cb, g_th_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_th_buf, 1, &bc);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                           .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &d);
    g_th_pending[fence_slot] = f;
    g_th_frame = 0;
}

int vk_thumbs_read(uint64_t frame, uint8_t *rgba) {
    int ok = 0;
    plat_rmutex_lock(&g_pl);
    if (g_th_n && g_th_ptr && frame) {
        unsigned ring = (unsigned)(frame % (uint64_t)g_th_n);
        if (g_th_tag[ring] == frame) {
            VkCtx *c = vk_ctx();
            vmaInvalidateAllocation(c->vma, g_th_alloc, TH_BYTES * ring, TH_BYTES);
            memcpy(rgba, g_th_ptr + TH_BYTES * ring, TH_BYTES);
            ok = g_th_fmt == VK_FORMAT_B8G8R8A8_UNORM || g_th_fmt == VK_FORMAT_B8G8R8A8_SRGB ? 2 : 1;
        }
    }
    plat_rmutex_unlock(&g_pl);
    if (ok == 2)
        for (size_t i = 0; i < TH_BYTES; i += 4) {
            uint8_t t = rgba[i];
            rgba[i] = rgba[i + 2], rgba[i + 2] = t;
        }
    return ok != 0;
}

void vk_present_capture(int on) {
    plat_rmutex_lock(&g_pl);
    g_capture = on;
    if (!on) g_cap_valid = 0;
    plat_rmutex_unlock(&g_pl);
}

int vk_present_captured(const uint8_t **px, int *w, int *h, VkFormat *fmt) {
    plat_rmutex_lock(&g_pl);
    int ok = g_cap_valid;
    if (ok) { *px = g_cap_ptr; *w = g_cap_w; *h = g_cap_h; *fmt = g_sc_fmt; }
    plat_rmutex_unlock(&g_pl);
    return ok;
}

// The captured swapchain image as a PNG (the menu's test hook), RGBA with opaque alpha.
static void save_capture(const char *path) {
    size_t n = (size_t)g_cap_w * (size_t)g_cap_h * 4;
    uint8_t *px = malloc(n);
    if (!px) return;
    int bgra = g_sc_fmt == VK_FORMAT_B8G8R8A8_UNORM || g_sc_fmt == VK_FORMAT_B8G8R8A8_SRGB;
    for (size_t i = 0; i < n; i += 4) {
        px[i] = g_cap_ptr[i + (bgra ? 2 : 0)];
        px[i + 1] = g_cap_ptr[i + 1];
        px[i + 2] = g_cap_ptr[i + (bgra ? 0 : 2)];
        px[i + 3] = 255;
    }
    rt_write_png(path, px, (uint32_t)g_cap_w, (uint32_t)g_cap_h);
    free(px);
    rt_log("gfx: menu test shot %s (%dx%d)", path, g_cap_w, g_cap_h);
}

void gfx_screenshot(void) {
    if (plat_xchg64(&g_shot_req, (int64_t)plat_now_ns() + 1))
        rt_log("gfx: screenshot press merged with one still waiting for a frame");
}

// <exe dir>/screenshots/xc2-<local date>-<time>.png, numbered -2, -3, ... after a name already taken: an earlier press
// in the same second (whose file may not be written yet) or a file of an earlier run. 0 when the numbers up to 999 are
// all taken. g_pl serialises the callers.
static int shot_path(char *out, size_t cap) {
    static char dir[PLAT_PATH_MAX], sep = '/', last[32];
    static int seq;
    if (!dir[0]) {
        char exe[PLAT_PATH_MAX] = "";
        size_t cut = 0;
        if (plat_exe_path(exe, sizeof exe))
            for (size_t i = 0; exe[i]; i++)
                if (exe[i] == '/' || exe[i] == '\\') cut = i, sep = exe[i];
        if (cut) snprintf(dir, sizeof dir, "%.*s%cscreenshots", (int)cut, exe, sep);
        else snprintf(dir, sizeof dir, "screenshots");   // no executable path: the working directory
    }
    struct tm tm = {0};
    plat_localtime((int64_t)(plat_unix_time_ns() / 1000000000u), &tm);
    char stamp[32];
    snprintf(stamp, sizeof stamp, "%04d%02d%02d-%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
             tm.tm_min, tm.tm_sec);
    seq = strcmp(stamp, last) ? 1 : seq + 1;
    snprintf(last, sizeof last, "%s", stamp);
    for (; seq <= 999; seq++) {
        if (seq == 1) snprintf(out, cap, "%s%cxc2-%s.png", dir, sep, stamp);
        else snprintf(out, cap, "%s%cxc2-%s-%d.png", dir, sep, stamp, seq);
        if (!plat_file_exists(out)) return 1;
    }
    return 0;
}

// One shot on the writer thread: BGRA or RGBA to RGB in place (the swapchain's alpha means nothing), then the file.
static void shot_write(ShotJob *j) {
    uint64_t t0 = plat_now_ns();
    size_t n = (size_t)j->w * (size_t)j->h;
    int ri = j->bgra ? 2 : 0, bi = j->bgra ? 0 : 2;
    for (size_t i = 0; i < n; i++) {   // pixel i moves from 4i to 3i: never over a pixel not yet read
        uint8_t r = j->px[4 * i + ri], g = j->px[4 * i + 1], b = j->px[4 * i + bi];
        j->px[3 * i] = r, j->px[3 * i + 1] = g, j->px[3 * i + 2] = b;
    }
    char dir[sizeof j->path];
    snprintf(dir, sizeof dir, "%s", j->path);
    char *cut = strrchr(dir, '/'), *cut2 = strrchr(dir, '\\');
    if (cut2 && (!cut || cut2 > cut)) cut = cut2;   // the last separator of either kind
    if (cut) *cut = 0, plat_file_mkdir_p(dir);
    if (png_save(j->path, j->px, (uint32_t)j->w, (uint32_t)j->h, 3, 1))
        rt_log("gfx: screenshot %s (%dx%d, %lld KB, %llu ms)", j->path, j->w, j->h, (long long)(plat_file_size(j->path) >> 10),
               (unsigned long long)((plat_now_ns() - t0) / 1000000u));
}

// The writer thread: the queued shots in the order they were taken.
static void shot_writer(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    for (;;) {
        plat_mutex_lock(&g_shot_lock);
        while (!g_shot_qn) plat_cond_wait(&g_shot_cond, &g_shot_lock);
        ShotJob *j = g_shot_q[0];
        g_shot_qn--;
        memmove(g_shot_q, g_shot_q + 1, sizeof *g_shot_q * (size_t)g_shot_qn);
        plat_mutex_unlock(&g_shot_lock);
        shot_write(j);
        free(j->px);
        free(j);
        plat_dec32(&g_shot_busy);
    }
}

// Hands j to the writer thread, which the first shot starts. 0 when that thread could not start; a later shot starts
// it again, so one failed start (no memory for a thread at that moment) does not turn screenshots off for the run.
static int shot_queue(ShotJob *j) {
    plat_mutex_lock(&g_shot_lock);
    if (!g_shot_writer && plat_thread_spawn(shot_writer, NULL, "screenshot", 0)) g_shot_writer = 1;
    int ok = g_shot_writer > 0 && g_shot_qn < SHOT_MAX;   // g_shot_busy keeps the queue within SHOT_MAX
    if (ok) {
        g_shot_q[g_shot_qn++] = j;
        plat_cond_signal(&g_shot_cond);
    }
    plat_mutex_unlock(&g_shot_lock);
    return ok;
}

// g_shot_busy counts a shot from shot_begin until the writer thread has written it, and shot_begin and shot_finish run
// in one present_image call under g_pl, so a caller after a present (rt_frame_presented) waits only for queued shots.
void gfx_screenshot_drain(void) {
    int n = plat_cas32(&g_shot_busy, 0, 0);
    if (!n) return;
    rt_log("gfx: waiting for %d screenshot%s to be written", n, n > 1 ? "s" : "");
    for (uint64_t end = plat_now_ms() + SHOT_EXIT_MS; plat_cas32(&g_shot_busy, 0, 0) > 0 && plat_now_ms() < end;)
        plat_sleep_ms(10);
}

// Present path (g_pl held), before recording the copy of the w x h picture: 1 when a press waits and this present can
// take it, with g_shot, g_shot_buf and g_shot_ptr set.
static int shot_begin(int w, int h) {
    int64_t req = plat_xchg64(&g_shot_req, 0);
    if (!req) return 0;
    if (plat_now_ns() - ((uint64_t)req - 1) > SHOT_STALE_NS) {
        rt_log("gfx: screenshot dropped: no frame was presented within %llu s of the press",
               (unsigned long long)(SHOT_STALE_NS / 1000000000u));
        return 0;
    }
    int bgra = g_sc_fmt == VK_FORMAT_B8G8R8A8_UNORM || g_sc_fmt == VK_FORMAT_B8G8R8A8_SRGB;
    if (!bgra && g_sc_fmt != VK_FORMAT_R8G8B8A8_UNORM && g_sc_fmt != VK_FORMAT_R8G8B8A8_SRGB) {
        rt_log("gfx: screenshot dropped: the swapchain format %d is not 8-bit RGBA or BGRA", (int)g_sc_fmt);
        return 0;
    }
    if (g_shot_buf || w <= 0 || h <= 0) {
        rt_log("gfx: screenshot dropped: %s", g_shot_buf ? "the last one's present has not completed" : "no picture");
        return 0;
    }
    if (plat_inc32(&g_shot_busy) > SHOT_MAX) {
        plat_dec32(&g_shot_busy);
        rt_log("gfx: screenshot dropped: %d are still waiting to be written", SHOT_MAX);
        return 0;
    }
    char path[sizeof g_shot->path];
    if (!shot_path(path, sizeof path)) {
        plat_dec32(&g_shot_busy);
        rt_log("gfx: screenshot dropped: 999 names for this second are taken");
        return 0;
    }
    VkCtx *c = vk_ctx();
    size_t n = (size_t)w * (size_t)h * 4;
    ShotJob *j = calloc(1, sizeof *j);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info = {0};
    if (!j || !(j->px = malloc(n)) ||
        vmaCreateBuffer(c->vma, &bi, &ai, &g_shot_buf, &g_shot_alloc, &info) != VK_SUCCESS || !info.pMappedData) {
        if (g_shot_buf) vmaDestroyBuffer(c->vma, g_shot_buf, g_shot_alloc);   // not used by the GPU yet
        g_shot_buf = VK_NULL_HANDLE;
        if (j) free(j->px);
        free(j);
        plat_dec32(&g_shot_busy);
        rt_log("gfx: screenshot dropped: no memory for %dx%d", w, h);
        return 0;
    }
    g_shot_ptr = info.pMappedData;
    j->w = w, j->h = h, j->bgra = bgra;
    memcpy(j->path, path, sizeof path);
    g_shot = j;
    return 1;
}

// Present path, after the submission of fence slot slot (submitted 0: it failed, the copy never runs): waits for the
// copy, takes the pixels and queues them for the writer thread.
static void shot_finish(unsigned slot, int submitted) {
    VkCtx *c = vk_ctx();
    ShotJob *j = g_shot;
    g_shot = NULL;
    VkResult r = submitted ? vkWaitForFences(c->device, 1, &g_fence[slot], VK_TRUE, 5000000000ull) : VK_SUCCESS;
    const char *why = NULL;
    if (!submitted) why = "the present was not submitted";
    else if (r != VK_SUCCESS) why = "the present did not complete";
    else if (vmaInvalidateAllocation(c->vma, g_shot_alloc, 0, VK_WHOLE_SIZE) != VK_SUCCESS) why = "its copy could not be read";
    else memcpy(j->px, g_shot_ptr, (size_t)j->w * (size_t)j->h * 4);
    if (r == VK_SUCCESS) free_shot();
    else g_shot_stale_slot = (int)slot;   // the GPU may still write it: present_image frees it when this slot signals
    if (!why && shot_queue(j)) return;
    if (r != VK_SUCCESS) {
        vk_device_fault_report(r);
        rt_log("gfx: screenshot dropped: %s (%d)", why, (int)r);
    } else {
        rt_log("gfx: screenshot dropped: %s", why ? why : "the writer thread did not start");
    }
    free(j->px);
    free(j);
    plat_dec32(&g_shot_busy);
}

// The rectangle {x, y, w, h} of a dw x dh swapchain image the cw x ch picture goes into: the whole image with
// XC2_PICTURE_FIT=stretch, else the largest one of the picture's own aspect ratio, centred (a 16:9 picture on the Steam
// Deck's 1280x800 screen gets bars of 40 rows above and below; a wider window, bars at the sides).
void gfx_fit_rect(int cw, int ch, int dw, int dh, int out[4]) {
    out[0] = out[1] = 0, out[2] = dw, out[3] = dh;
    if (cw <= 0 || ch <= 0 || !strcmp(cfg_value("XC2_PICTURE_FIT"), "stretch")) return;
    if ((int64_t)dw * ch > (int64_t)dh * cw) out[2] = (int)(((int64_t)dh * cw + ch / 2) / ch);   // window wider: pillarbox
    else out[3] = (int)(((int64_t)dw * ch + cw / 2) / cw);                                        // taller: letterbox
    out[2] += out[2] & 1, out[3] += out[3] & 1;   // even sizes keep the bars equal
    if (out[2] > dw) out[2] = dw;
    if (out[3] > dh) out[3] = dh;
    out[0] = (dw - out[2]) / 2, out[1] = (dh - out[3]) / 2;
}

// DLSS-G shares the upscaler's images, jitter and camera. Skip interpolation for dropped frames or menus without a scene.
static void prepare_dlssg(VkCommandBuffer cb, const VkFsrFrame *fr, const int rect[4], VkSlPresentFrame *frame) {
    if (fr && fr->fresh && fr->hudless && fr->depth && fr->motion) {
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VkSlFgFrameParams p = {
            .hudless = fr->hudless, .depth = fr->depth, .mvec = fr->motion,
            .hudless_view = fr->hudless_view, .depth_view = fr->depth_view, .mvec_view = fr->motion_view,
            .hudless_layout = VK_IMAGE_LAYOUT_GENERAL,
            .depth_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .mvec_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .hudless_fmt = fr->hudless_format, .depth_fmt = VK_FORMAT_R32_SFLOAT,
            .mvec_fmt = VK_FORMAT_R16G16B16A16_SFLOAT,
            .hudless_usage = fr->hudless_format == VK_FORMAT_B8G8R8A8_UNORM ? usage & ~VK_IMAGE_USAGE_STORAGE_BIT : usage,
            .depth_usage = usage, .mvec_usage = usage,
            .img_w = fr->w, .img_h = fr->h, .rw = fr->rw, .rh = fr->rh, .ow = fr->ow, .oh = fr->oh,
            .sc_w = g_sc_ext.width, .sc_h = g_sc_ext.height,
            .rect = {rect[0], rect[1], rect[2], rect[3]}, .jitter = {fr->jitter[0], fr->jitter[1]},
            .near_z = fr->near_z, .far_z = fr->far_z, .fov = fr->fov,
            .reset = g_dlssg_gap || fr->reset, .frame_id = frame->frame_id,
        };
        if (vk_sl_dlssg_prepare(cb, &p, g_sc_fmt)) {
            frame->depth = fr->depth;
            frame->generation = fr->gen;
            g_dlssg_gap = 0;
            return;
        }
    }
    g_dlssg_gap = 1;
    vk_sl_dlssg_disable_present(frame->frame_id);
}

static VkResult submit_present(VkCtx *ctx, const VkSubmitInfo2 *submit, unsigned slot, VkResult result) {
    VkResult reset = vkResetFences(ctx->device, 1, &g_fence[slot]);
    if (reset != VK_SUCCESS) rt_fatal("gfx: present fence reset failed (%d)", (int)reset);
    vk_queue_lock();
    if (result == VK_SUCCESS) result = vkQueueSubmit2(ctx->gfx_queue, 1, submit, g_fence[slot]);
    if (result != VK_SUCCESS) {
        vk_device_fault_report(result);
        if (result != VK_ERROR_OUT_OF_HOST_MEMORY && result != VK_ERROR_OUT_OF_DEVICE_MEMORY)
            rt_fatal("gfx: present submission failed (%d)", (int)result);
        VkSemaphoreSubmitInfo acquire = *submit->pWaitSemaphoreInfos;
        acquire.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkSubmitInfo2 drain = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .waitSemaphoreInfoCount = 1,
                               .pWaitSemaphoreInfos = &acquire};
        VkResult recovered = vkQueueSubmit2(ctx->gfx_queue, 1, &drain, g_fence[slot]);
        if (recovered != VK_SUCCESS) rt_fatal("gfx: present slot recovery failed (%d)", (int)recovered);
        g_th_pending[slot] = 0;
        g_dlssg_gap = 1;
        plat_xchg32(&g_dirty, 1);
    }
    vk_queue_unlock();
    return result;
}

// The blit of a picture into the next swapchain image and, unless defer, its present. pass says what the built-in frame
// generation makes of the frame (g_own; vk_present_blit_pair): 0 nothing, 1 the interpolation is recorded and the
// generated picture shown in the game's place, when there is one, 2 the game's picture after such a pass. Screenshots,
// captures and thumbnails come from the game's picture. 1 when a generated picture's blit was submitted.
// The callers run gfx_window_start first: it takes g_start_lock and then g_pl, so it must not run with g_pl held.
static int present_image(VkImage src, VkImageLayout layout, VkFormat fmt, int w, int h, const int crop[4], int defer, int pass) {
    int general = layout == VK_IMAGE_LAYOUT_GENERAL, shown_gen = 0;
    VkCtx *c = vk_ctx();
    plat_rmutex_lock(&g_pl);
    if (pass != 2) flip_locked();
    if (!g_sc || plat_cas32(&g_dirty, 0, 0)) {
        if (!wsys_minimized() && !create_swapchain()) goto out;
    }
    if (wsys_minimized() || !g_sc || !g_sc_n) goto out;

    unsigned slot = g_frame % (g_own ? SLOTS : FRAMES);
    // The present thread's own waits: the fence of the frame FRAMES frames back (the GPU) and the swapchain image.
    // The perf waits count only the render and replay threads, so these are spans (flight recorder: pres_*).
    uint64_t fw0 = perf_begin();
    // A fence that does not signal within the wait leaves its slot busy, and g_frame stays put, so the next present
    // waits on the same fence. Once that has timed out, presents check the fence without waiting: a hung GPU costs one
    // 5 s stall instead of one per frame, and presents resume when the fence signals. vk_device_fault_report reports
    // only a device loss, so any other error just skips the frame.
    if (g_fence_stuck) {
        VkResult fs = vkGetFenceStatus(c->device, g_fence[slot]);
        if (fs != VK_SUCCESS) {
            vk_device_fault_report(fs);
            goto out;
        }
        g_fence_stuck = 0;
        rt_log("gfx: present fence signalled again; presents resume");
    } else {
        VkResult fw = vkWaitForFences(c->device, 1, &g_fence[slot], VK_TRUE, 5000000000ull);
        if (fw != VK_SUCCESS) {
            perf_span(PERF_SPAN_PRES_FENCE, fw0);   // the timed-out wait is the stall the column is there to show
            vk_device_fault_report(fw);
            g_fence_stuck = 1;
            rt_log("gfx: present fence wait timed out (%d); presents skip frames until the GPU signals it", (int)fw);
            goto out;
        }
    }
    perf_span(PERF_SPAN_PRES_FENCE, fw0);
    if (g_cap_stale_slot == (int)slot) free_capture();
    if (g_shot_stale_slot == (int)slot) free_shot();   // that slot's submission is done: no copy can write it now
    uint32_t idx = 0;
    uint64_t aq0 = perf_begin();
    VkResult r = vk_fg_acquire(c->device, g_sc, 1000000000ull, g_acquire[slot], VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        plat_xchg32(&g_dirty, 1);
        if (!create_swapchain()) {
            perf_span(PERF_SPAN_PRES_ACQUIRE, aq0);
            goto out;
        }
        r = vk_fg_acquire(c->device, g_sc, 1000000000ull, g_acquire[slot], VK_NULL_HANDLE, &idx);
    }
    perf_span(PERF_SPAN_PRES_ACQUIRE, aq0);
    vk_device_fault_report(r);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) plat_xchg32(&g_dirty, 1);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) goto out;     // lost, not ready: skip the frame
    if (idx >= g_sc_n) rt_fatal("gfx: invalid swapchain image index %u of %u", idx, g_sc_n);
    if (r == VK_SUBOPTIMAL_KHR) plat_xchg32(&g_dirty, 1);
    if (!g_own && pass == 1) pass = 0;   // a rebuild just now ended it
    if (g_th_pending[slot]) {   // that fence has signalled: the thumbnail its submission wrote is complete
        g_th_tag[g_th_pending[slot] % (uint64_t)g_th_n] = g_th_pending[slot];
        g_th_pending[slot] = 0;
    }

    int cx = 0, cy = 0, cw = w, ch = h;
    if (crop && crop[2] > 0 && crop[3] > 0) { cx = crop[0]; cy = crop[1]; cw = crop[2]; ch = crop[3]; }
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx + cw > w) cw = w - cx;
    if (cy + ch > h) ch = h - cy;
    if (cw <= 0 || ch <= 0) cx = cy = 0, cw = w, ch = h;   // a crop that starts outside the image: the whole image, not a
                                                           // blit with a negative extent
    window_settings_live();
    // The menu overlay: laid out before recording (its first frame starts the ImGui back end and uploads the font)
    const char *menu_shot = NULL;
    int overlay;
    MenuTarget mt = {c->instance, c->phys, c->device, c->gfx_family, c->gfx_queue, g_sc_fmt, g_sc_ext.width,
                     g_sc_ext.height, cw, ch, g_scaler};
    if (pass == 2) {   // what the first pass laid out is drawn again, unless a rebuild in between changed the swapchain
        menu_shot = g_pair.menu_shot;
        overlay = g_sc_view[idx] && g_pair.overlay && g_pair.fmt == g_sc_fmt && g_pair.ext.width == g_sc_ext.width &&
                  g_pair.ext.height == g_sc_ext.height;
    } else {
        overlay = g_sc_view[idx] &&
                  menu_overlay_frame(__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), &mt, &menu_shot);
    }
    int cap = (g_capture || menu_shot) && ensure_capture_buffer();
    int thumb = g_th_n && ensure_thumbs();

    VkCommandBuffer cb = g_cb[slot];
    r = vkResetCommandBuffer(cb, 0);
    if (r != VK_SUCCESS) rt_fatal("gfx: present command buffer reset failed (%d)", (int)r);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    r = vkBeginCommandBuffer(cb, &bi);
    if (r != VK_SUCCESS) rt_fatal("gfx: present command buffer begin failed (%d)", (int)r);
    uint64_t crumb = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    vk_crumb(cb, VK_CRUMB_PRESENT, crumb);
    VkImage dst = g_sc_img[idx];
    sync_barrier(cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const int rect[4] = {cx, cy, cw, ch};
    int to[4];   // where the picture goes in the swapchain image: {x, y, w, h}
    gfx_fit_rect(cw, ch, (int)g_sc_ext.width, (int)g_sc_ext.height, to);
    if (to[2] != (int)g_sc_ext.width || to[3] != (int)g_sc_ext.height) {   // black bars beside or above and below it
        VkClearColorValue black = {.float32 = {0, 0, 0, 1}};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
        sync_barrier(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                     VK_ACCESS_2_TRANSFER_WRITE_BIT);
    }
    // Frame generation (XC2_FRAME_GEN): the prepare dispatch for the frame about to be presented, with the depth, the
    // motion vectors and the HUD-less copy of the scene the present interpolates from.
    VkFsrFrame fr;
    int have = vk_fsr3_frame_get(&fr);
    int fgrect[4] = {to[0], to[1], to[2], to[3]};
    if (vk_fg_active()) vk_fg_frame(c, cb, have ? &fr : NULL, fgrect);
    // The built-in frame generation: the picture between the last frame and this one, at the game's size
    VkImage gen = VK_NULL_HANDLE;
    if (pass == 1) {
        gen = vk_fg_generate(c, cb, general && have && !cx && !cy && cw == w && ch == h ? &fr : NULL, src, fmt, w, h);
        g_pair.gen = gen, g_pair.overlay = overlay, g_pair.menu_shot = menu_shot;
        g_pair.fmt = g_sc_fmt, g_pair.ext = g_sc_ext, g_pair.slot = slot;
    }
    if (gen) src = gen, fmt = VK_FORMAT_R8G8B8A8_UNORM;
    if (gen) cap = thumb = 0;   // screenshots, captures and thumbnails are of the second pass
    // Both presents share a simulation step. Only the rendered frame consumes a Streamline token.
    VkSlPresentFrame frame = {0};
    if (!gen) {
        frame.frame_id = vk_sl_ensure_present_frame(have && fr.fresh && fr.sl_frame_id ? fr.sl_frame_id : vk_sl_present_frame());
        if (vk_sl_dlssg_active()) prepare_dlssg(cb, have ? &fr : NULL, fgrect, &frame);
    }
    // FSR (XC2_UPSCALER) when the picture's rectangle is larger than the crop; else the bilinear blit
    int fsr = general && vk_fsr_record(cb, slot, src, fmt, w, h, rect, dst, to[0], to[1], (uint32_t)to[2], (uint32_t)to[3]);
    g_scaler = fsr ? 2 : cw != to[2] || ch != to[3];
    if (!fsr) {
        if (general)   // a GENERAL source (vk_texture.c images): earlier submissions' writes become visible to the blit here
            sync_barrier(cb, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                         VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        VkImageBlit region = {
            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{cx, cy, 0}, {cx + cw, cy + ch, 1}},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{to[0], to[1], 0}, {to[0] + to[2], to[1] + to[3], 1}}};
        vkCmdBlitImage(cb, src, general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_LINEAR);
        if (general)   // later submissions that write the source wait for the blit's read
            sync_barrier(cb, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0);
    }
    if (pass == 2 && g_pair.gen && cfg_bool("XC2_FRAME_GEN_TEST")) {   // the generated picture over the left half of the game's
        sync_barrier(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                     VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageBlit half = {
            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {cw / 2, ch, 1}},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{to[0], to[1], 0}, {to[0] + to[2] / 2, to[1] + to[3], 1}}};
        vkCmdBlitImage(cb, g_pair.gen, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &half,
                       VK_FILTER_LINEAR);
    }
    // last: the image's layout, and the stage and access of its last write, as each step leaves it
    VkImageLayout last = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    VkPipelineStageFlags2 last_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    VkAccessFlags2 last_write = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    // A screenshot: the picture's rectangle, before the overlay draws over it
    int shot = !gen && shot_begin(to[2], to[3]);
    if (shot) {
        sync_barrier(cb, dst, last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, last_stage, last_write,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        VkBufferImageCopy bc = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageOffset = {to[0], to[1], 0},
                                .imageExtent = {(uint32_t)to[2], (uint32_t)to[3], 1}};
        vkCmdCopyImageToBuffer(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_shot_buf, 1, &bc);
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                               .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                               .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};   // a fence alone does not make it visible
        VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(cb, &d);
        last = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        last_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        last_write = 0;
    }
    if (overlay) {
        sync_barrier(cb, dst, last, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, last_stage, last_write,
                     VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                     VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_sc_view[idx],
                                        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_sc_ext}, .layerCount = 1,
                              .colorAttachmentCount = 1, .pColorAttachments = &ca};
        vkCmdBeginRendering(cb, &ri);
        menu_overlay_draw(cb);
        vkCmdEndRendering(cb);
        last = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        last_stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        last_write = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    }
    if (cap) {
        sync_barrier(cb, dst, last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, last_stage, last_write,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        VkBufferImageCopy bc = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .imageExtent = {g_sc_ext.width, g_sc_ext.height, 1}};
        vkCmdCopyImageToBuffer(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_cap_buf, 1, &bc);
        last = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        last_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        last_write = 0;
    }
    if (thumb) {
        if (last != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
            sync_barrier(cb, dst, last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, last_stage, last_write,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        last = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        last_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        last_write = 0;
        record_thumb(cb, dst, slot);
    }
    // AMD's frame generation swapchain shows images of its own, which it reads in a shader: it takes them in that layout
    // (ReplacementBufferTransferState in the FidelityFX SDK's FrameInterpolationSwapchainVK.cpp)
    sync_barrier(cb, dst, last, vk_fg_active() ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                 last_stage, last_write, VK_PIPELINE_STAGE_2_NONE, 0);
    vk_crumb(cb, VK_CRUMB_PRESENT_END, crumb);
    r = vkEndCommandBuffer(cb);

    VkSemaphoreSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_acquire[slot],
                                  .stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT};
    VkSemaphoreSubmitInfo sig = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_render_done[idx],
                                 .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkCommandBufferSubmitInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .waitSemaphoreInfoCount = 1, .pWaitSemaphoreInfos = &wait,
                        .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbi, .signalSemaphoreInfoCount = 1,
                        .pSignalSemaphoreInfos = &sig};
    r = submit_present(c, &si, slot, r);
    if (r == VK_SUCCESS) {
        g_flip[g_flip_n].frame = frame;
        g_flip[g_flip_n++].idx = idx;
        shown_gen = gen != VK_NULL_HANDLE;
        if (!defer || vk_sl_dlssg_parallel()) flip_locked();
    } else {
        rt_log("gfx: present submit failed (%d), rebuilding swapchain", (int)r);
        if (pass == 1) {   // the interpolation in it never ran
            vk_fg_own_lost();
            g_pair.gen = VK_NULL_HANDLE;
        }
    }
    g_frame++;
    if (cap && r == VK_SUCCESS && capture_complete(c, slot)) {
        g_cap_w = (int)g_sc_ext.width;
        g_cap_h = (int)g_sc_ext.height;
        g_cap_valid = 1;
        if (menu_shot) save_capture(menu_shot);
    }
    if (shot) shot_finish(slot, r == VK_SUCCESS);
out:
    plat_rmutex_unlock(&g_pl);
    return shown_gen;
}

void vk_present_image(VkImage src, VkImageLayout layout, VkFormat fmt, int w, int h, const int crop[4]) {
    gfx_window_start();
    present_image(src, layout, fmt, w, h, crop, 0, 0);
}

void vk_present_blit(VkImage src, VkImageLayout layout, VkFormat fmt, int w, int h, const int crop[4]) {
    gfx_window_start();
    present_image(src, layout, fmt, w, h, crop, 1, 0);
}

int vk_present_blit_pair(VkImage src, VkImageLayout layout, VkFormat fmt, int w, int h, const int crop[4]) {
    gfx_window_start();
    plat_rmutex_lock(&g_pl);
    if (present_image(src, layout, fmt, w, h, crop, 1, g_own ? 1 : 0)) present_image(src, layout, fmt, w, h, crop, 1, 2);
    int pair = g_flip_n == 2;
    plat_rmutex_unlock(&g_pl);
    return pair;
}

void vk_present_wait_drawn(void) {
    plat_rmutex_lock(&g_pl);
    VkCtx *c = vk_ctx();
    if (c && g_started && g_flip_n == 2) vkWaitForFences(c->device, 1, &g_fence[g_pair.slot], VK_TRUE, 1000000000ull);
    plat_rmutex_unlock(&g_pl);
}

void vk_present_flip(void) {
    plat_rmutex_lock(&g_pl);
    flip_one();
    plat_rmutex_unlock(&g_pl);
}

void gfx_window_resize(int cw, int chh) {
    gfx_window_start();
    wsys_resize(cw, chh);
    plat_rmutex_lock(&g_pl);
    create_swapchain();
    plat_rmutex_unlock(&g_pl);
}

// Called by vk_shutdown before the device goes away; the window and its thread stay.
void gfx_window_release_vk(void) {
    VkCtx *c = vk_ctx();
    plat_rmutex_lock(&g_pl);
    if (c && g_started) {
        vk_queue_lock();
        VkResult idle = vk_device_wait_idle(c->device);
        vk_queue_unlock();
        if (idle != VK_SUCCESS) {
            plat_rmutex_unlock(&g_pl);
            vk_device_fault_report(idle);
            rt_fatal("gfx: cannot release active presentation resources (%d)", (int)idle);
        }
        g_flip_n = 0;   // the blits are done (device idle); the swapchain goes away unpresented
        menu_vk_release();
        vk_sl_release_resources();
        vk_fsr_release();
        vk_fsr3_release();
        vk_aa_release();
        free_capture();
        free_shot();
        free_thumbs();
        for (int i = 0; i < SLOTS; i++) {
            vkDestroySemaphore(c->device, g_acquire[i], NULL);
            vkDestroyFence(c->device, g_fence[i], NULL);
        }
        release_swapchain_attachments(c);
        if (g_pool) vkDestroyCommandPool(c->device, g_pool, NULL);
        int fg_live = vk_fg_active();
        vk_fg_release(c);   // destroys the frame generation swapchain with its contexts
        if (g_sc && !fg_live) vk_sl_destroy_swapchain(c->device, g_sc, NULL);
        if (g_surface) vk_sl_destroy_surface(c->instance, g_surface, NULL);
        g_sc = VK_NULL_HANDLE; g_surface = VK_NULL_HANDLE; g_pool = VK_NULL_HANDLE; g_sc_n = 0;
        g_started = 0;     // the window and its thread stay; the next gfx_window_start makes a new surface
    }
    plat_rmutex_unlock(&g_pl);
}

void gfx_window_start(void) {
    plat_rmutex_lock(&g_start_lock);
    if (!g_started) {
        if (!vk_init()) rt_fatal("gfx: no usable Vulkan device (see the vk: lines above)");
        VkCtx *c = vk_ctx();
        static int opened;
        if (!opened && !(opened = wsys_open())) rt_fatal("gfx: window creation failed");
        g_surface = wsys_surface(c->instance);
        if (!g_surface) rt_fatal("gfx: no Vulkan surface for the window");

        VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                       .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = c->gfx_family};
        VkResult result = vkCreateCommandPool(c->device, &pci, NULL, &g_pool);
        if (result != VK_SUCCESS) rt_fatal("gfx: present command pool failed (%d)", (int)result);
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = SLOTS};
        result = vkAllocateCommandBuffers(c->device, &ai, g_cb);
        if (result != VK_SUCCESS) rt_fatal("gfx: present command buffers failed (%d)", (int)result);
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
        VkSemaphoreCreateInfo semi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (int i = 0; i < SLOTS; i++) {
            result = vkCreateFence(c->device, &fi, NULL, &g_fence[i]);
            if (result != VK_SUCCESS) rt_fatal("gfx: present fence creation failed (%d)", (int)result);
            result = vkCreateSemaphore(c->device, &semi, NULL, &g_acquire[i]);
            if (result != VK_SUCCESS) rt_fatal("gfx: acquire semaphore creation failed (%d)", (int)result);
        }
        g_frame = 0;
        g_started = 1;
        plat_rmutex_lock(&g_pl);
        create_swapchain();
        plat_rmutex_unlock(&g_pl);
        int cw = 0, ch = 0;
        wsys_client_size(&cw, &ch);
        rt_log("gfx: window %dx%d, swapchain %ux%u format %d", cw, ch, g_sc_ext.width, g_sc_ext.height, (int)g_sc_fmt);
    }
    plat_rmutex_unlock(&g_start_lock);
    vsync_ensure();
}

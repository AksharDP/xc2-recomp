// Vulkan textures of the graphics layer: a VkImage cache keyed by storage
// GPU address plus descriptor, uploads through staging buffers with block-linear deswizzle and ASTC decode (vk_astc.c),
// re-uploads when page write generations (vk_memory.c) show the storage written, ReadTexels / WriteTexels, the texture
// and sampler descriptor slots, and VkSamplers.
//
// Behaviour ported from MacNativeGames games/totk/third_party/d2r_gfx/gfx/nvn @ b75be8cf (MIT, Copyright (c) 2026
// jhaizhou; origin d2r-mobile): which textures mirror their pool memory (nvn_mtl.m tex_mirrored, 3347-3362), the
// "GPU-owned" rule that stops re-uploads once the GPU rendered into a mirrored texture (nvn_mtl.m tex_mtl, 3366-3372),
// the live texture at a storage address that a slot of a finalized texture follows (hle_nvn.c:373-393), and
// ReadTexels / WriteTexels (nvn_mtl.m:10105-10195). Image creation, upload regions and samplers are ported from LAS
// Recomp runtime/nvn/vulkan/textures.c:235-330, 778-844 @ da35b83a (MIT, Copyright (c) 2026 Peiikai).
//
// Every image lives in VK_IMAGE_LAYOUT_GENERAL. Uploads are recorded into the upload batch of vk_memory.c; the replay
// submits it (vk_upload_flush) before a submission that samples the textures.
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "flight.h"
#include "gfx.h"
#include "host.h"
#include "memory_pressure.h"
#include "nvn_api.h"
#include "nvn_hmap.h"
#include "nvn_tex.h"
#include "tex.h"
#include "vk.h"
#include "vk_texture_pool.h"
#include "vk_exec.h"
#include "platform/platform.h"

typedef struct {
    uint64_t addr;
    nvn_texdesc d;
    uint8_t has_layout, layout[8], pad[7];
} TexKey;

typedef struct Tex {
    VkTexImage pub;               // first: vk_texture_get hands out &pub
    TexKey key;
    tex_t t;                      // the newest texture object seen with this key
    TexVkFormat f;
    VmaAllocation alloc;          // own memory; NULL when bound into pool memory
    VkDeviceSize alloc_bytes;      // lazy, shared by the two released-list sweeps
    VmaAllocation bound_to;       // the pool memory it is bound into
    uint32_t wgen;                // page generation of the last upload check
    uint32_t lwgen[16];           // per-level page generation of the last upload (see level_mask)
    uint32_t checked;             // submit_epoch of the last check from a draw binding
    int uploaded, released;
    uint32_t released_at;         // submit_epoch when the entry joined the released list
    uint32_t n_up;                // uploads of this entry (vk_texture_debug)
    int last_ch;                  // last vk_mem_changed result of make_fresh: 1 written, 0 clean, -1 not tracked
    struct Tex *next_at;          // other entries at the same storage address
    uint8_t gpu_dirty;            // mirrored, and the GPU wrote the image after the last write-back to the storage
    uint8_t alloc_local;          // valid when alloc_bytes is nonzero
    uint32_t gpu_gen;             // page generation when the GPU write that set gpu_dirty was recorded
    uint64_t gpu_seq;             // order of that GPU write among all of them (gpu_writes)
    uint64_t released_seq;        // GPU write sequence at the most recent release
    uint64_t gpu_fence;           // fence of the submission that made that write (0: not recorded in one)
    uint64_t wr_fence;            // any entry: newest submission recorded to write its image (render, copy, clear,
                                  // storage binding); ReadTexels waits for it instead of draining the replay queue
    uint8_t listed;               // in owned[]
    uint32_t wt_n;                // WriteTexels into the storage since the last upload
    struct Tex *rel_prev, *rel_next;   // while released: the list of released entries, oldest first
} Tex;

// A slot keeps what vk_texture_by_id resolved for it, so a draw binding skips the key lookup and the address chain: the
// entry (ce), valid while the generation of its address (agen) is still cgen, the view and has_view handed out with it,
// and the submit_epoch of the last freshness check through the slot (cepoch). Hot fields first: a lookup that hits
// touches one or two cache lines.
typedef struct {
    struct Tex *ce;               // NULL: nothing cached (registered since, or never resolved)
    uint32_t cgen;                // agen of the slot's address when ce was resolved
    uint32_t cepoch;
    view_t cview;
    uint8_t chas_view, used, has_view;
    view_t v;
    tex_t t;
} TexSlot;
typedef struct { samp_par p; VkSampler s, sp; uint8_t used; } SampSlot;   // s: vk_sampler_for(&p) once looked up; sp:
                                                                           // its point-sampled form (vk_sampler_point_by_id_locked)

static PlatRMutex tex_lock;
static PlatOnce tex_once = PLAT_ONCE_INIT;
static nvn_hmap by_key = {.klen = sizeof(TexKey)};
static nvn_hmap by_addr = {.klen = 8};
// Slot IDs span 20 bits. Allocate only the groups the game registers. The descriptors
// are protected by tex_lock and may be freed on shutdown. The shader memo also reads
// tokens and components without the lock, so published metadata pages never move.
enum { SLOT_LIMIT = 1 << 20, SLOT_PAGE = 256 };
typedef struct {
    uint64_t token[SLOT_PAGE];   // registration serial above the 16-bit address generation index
    uint8_t component[SLOT_PAGE];
    TexSlot *slots;
} SlotPage;
static SlotPage *slot_pages[SLOT_LIMIT / SLOT_PAGE];

static SlotPage *slot_page(int id) {
    if ((unsigned)id >= SLOT_LIMIT) return NULL;
    return __atomic_load_n(&slot_pages[id / SLOT_PAGE], __ATOMIC_ACQUIRE);
}

static SlotPage *slot_allocate(int id) {
    SlotPage *p = slot_page(id);
    if (!p) {
        p = calloc(1, sizeof *p);
        if (!p) rt_fatal("vk: out of memory for texture slot tokens");
        __atomic_store_n(&slot_pages[id / SLOT_PAGE], p, __ATOMIC_RELEASE);
    }
    if (!p->slots) {
        p->slots = calloc(SLOT_PAGE, sizeof *p->slots);
        if (!p->slots) rt_fatal("vk: out of memory for texture slots");
    }
    return p;
}

static void slot_reset(void) {
    for (unsigned i = 0; i < SLOT_LIMIT / SLOT_PAGE; ++i) {
        SlotPage *p = slot_pages[i];
        if (!p || !p->slots) continue;
        free(p->slots);
        p->slots = NULL;
        for (int j = 0; j < SLOT_PAGE; ++j) {
            __atomic_store_n(&p->token[j], 0, __ATOMIC_RELEASE);
            __atomic_store_n(&p->component[j], 0, __ATOMIC_RELEASE);
        }
    }
}
static SampSlot *sslots;
static int nsslots;
static nvn_hmap samplers = {.klen = sizeof(samp_par)};
static int nreleased;
static Tex *rel_head, *rel_tail;   // released entries in release order (sweep_released drops from the head)
static uint64_t n_uploads, n_reuploads;
// Re-uploads since the last perf line (tex_lock): all, and those of textures a WriteTexels wrote since their last upload.
static uint64_t ru_n, ru_bytes, ru_ns, ru_wt_n, ru_wt_bytes, ru_wt_ns;
// XC2_TEX_ALIAS (default on; =0: a new image over live storage starts empty): a new descriptor over the storage of a
// live image that the GPU wrote gets that image's content (alias_copy). Counts since the last log line.
static int tex_alias = -1;
static uint64_t n_alias_copied, n_alias_upload, n_alias_uninit, n_alias_stale, n_alias_stale_copied;
// n_stale_total: GPU-written sources of another shape that were neither copied from nor written back, since start
// (entry_of; vk_texture_stale_refusals). Unlike n_alias_stale it is not reset by the perf line.
static uint64_t n_stale_total;
static uint32_t submit_epoch = 1;   // bumped per queue submit: draw bindings check a texture's storage once per submit
// Mirrored textures the GPU wrote into, sorted by address (vk_texture_cpu_stale, vk_texture_write_back). Changed under
// tex_lock and owned_lock; read under either.
static PlatMutex owned_lock = PLAT_MUTEX_INIT;
static Tex **owned;
static int nowned, cowned;
static uint64_t max_owned;   // largest storage size in owned[]
static uint64_t gpu_writes;  // GPU writes into mirrored textures so far: Tex.gpu_seq
// Small render targets the CPU reads without NVN's invalidate (vk_texture_write_back_small); small_pending: one may be
// dirty.
enum { WB_SMALL = 64 << 10 };
static int small_pending;
// Bumped whenever the entry a slot resolves to can change: an entry created or destroyed, released or taken back into
// use (the slot lookup and the follow of a finalized slot read only by_key, by_addr and the released flags).
static uint32_t tex_gen = 1;
// Bumped with tex_gen and whenever a slot is registered: what vk_texture_by_id returns for any slot may have changed.
static uint32_t slots_gen = 1;
// Bumped whenever a sampler slot is registered or scene_bias changes: vk_sampler_by_id may answer otherwise
static uint32_t samp_gen = 1;
static float scene_bias;     // vk_sampler_scene_bias; under tex_lock
static uint64_t n_checks;    // draw-binding storage checks (make_fresh_snap) since the last perf line
// tex_gen per storage address (hashed): a slot resolves through the entries at its own address only (slot_resolve), so
// a slot's resolution stays valid while its address's generation does. XCX finalizes and initializes transient
// textures every frame: about 90 tex_gen and 160 slots_gen bumps per frame in the monsters fight, one every 16 draws,
// which emptied every cache keyed on the global generations.
#define AGEN_N 4096
static uint32_t agen[AGEN_N];
static uint32_t reg_serial;
// Per slot id, for vk_texture_slot_component without the lock: GFX_TEX_SINT or GFX_TEX_UINT when the texture the slot
// samples has an integer format or is read in STENCIL mode, else 0. Of the registered descriptor until the slot
// resolves, then of what it resolved to.
static uint8_t component_of_desc(const tex_t *t, const view_t *v);

static uint32_t agen_idx(uint64_t addr) { return (uint32_t)(addr * 0x9E3779B97F4A7C15ull >> 52); }

// slots_gen is read lock-free by the draw memos (vk_exec_draw.c), who compare slot tokens read afterwards:
// the token a bump refers to must be published first, and the release store on slots_gen makes it visible to
// any reader that observes the new generation (ACQUIRE in vk_texture_slots_gen).
static void slots_gen_bump(void) { __atomic_add_fetch(&slots_gen, 1, __ATOMIC_RELEASE); }

static void tex_gen_bump(uint64_t addr) {
    if (!++tex_gen) tex_gen = 1;
    uint32_t *g = &agen[agen_idx(addr)];
    __atomic_store_n(g, *g + 1, __ATOMIC_RELEASE);   // the token's address generation first
    slots_gen_bump();
}

static int material_anisotropy;
static float material_lod_bias;
static volatile int32_t tex_ready;
static void tex_init(void *p) {
    (void)p;
    double bias = cfg_double("XC2_MATERIAL_LOD_BIAS");
    if (bias >= -2 && bias <= 2) material_lod_bias = (float)bias;
    int af = cfg_int("XC2_ANISOTROPY");
    if (af == 1 || af == 2 || af == 4 || af == 8 || af == 16) material_anisotropy = af;
    __atomic_store_n(&tex_ready, 1, __ATOMIC_RELEASE);
    return;
}
static void lock(void) {
    if (!__atomic_load_n(&tex_ready, __ATOMIC_ACQUIRE)) plat_once(&tex_once, tex_init, NULL);
    plat_rmutex_lock(&tex_lock);
}
static void unlock(void) { plat_rmutex_unlock(&tex_lock); }

static uint32_t umax(uint32_t a, uint32_t b) { return a > b ? a : b; }
static uint32_t mip(uint32_t v, unsigned lv) { return umax(v >> lv, 1); }

static void make_key(const tex_t *t, TexKey *k) {
    memset(k, 0, sizeof *k);
    k->addr = (uintptr_t)t->mem;
    k->d = t->d;
    k->d.dsmode = 0;   // a STENCIL-mode descriptor names the same image as its DEPTH twin (slot_resolve)
    k->has_layout = t->has_layout;
    memcpy(k->layout, t->layout, 8);
}

// Keys equal apart from the descriptor's swizzle selectors: the same storage, format and geometry.
static int same_but_swizzle(const TexKey *a, const TexKey *b) {
    TexKey x = *a, y = *b;
    x.d.swizzle_r = x.d.swizzle_g = x.d.swizzle_b = x.d.swizzle_a = 0;
    y.d.swizzle_r = y.d.swizzle_g = y.d.swizzle_b = y.d.swizzle_a = 0;
    return !memcmp(&x, &y, sizeof x);
}

// Keys of the same storage, target, format and geometry, whatever their flags and swizzle.
static int same_shape(const TexKey *a, const TexKey *b) {
    const nvn_texdesc *x = &a->d, *y = &b->d;
    return a->addr == b->addr && x->target == y->target && x->format == y->format && x->samples == y->samples &&
           x->width == y->width && x->height == y->height && x->depth == y->depth && x->levels == y->levels;
}

// MNG nvn_mtl.m tex_mirrored: textures whose content the CPU provides in pool memory. Display, compressible, zcull,
// depth, multisample and GPU-only storage stays GPU-owned.
static int tex_mirrored(const tex_t *t) {
    if (!t->mem || nvn_gpu_only((uintptr_t)t->mem)) return 0;
    if (t->has_layout) return 1;
    const pool_t *p = t->pool;
    if (!p || !(p->flags & (NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_CPU_CACHED))) return 0;
    if (t->d.flags & (NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_ADAPTIVE_ZCULL |
                      NVN_TEXTURE_FLAGS_DEPTH16_PREFER_FAST_CLEAR | NVN_TEXTURE_FLAGS_ZCULL_SUPPORT_STENCIL))
        return 0;
    if (t->d.samples > 1 || t->d.target == NVN_TEXTURE_TARGET_BUFFER) return 0;
    if (t->d.format >= 0x31 && t->d.format <= 0x36) return 0;   // stencil / depth formats
    return 1;
}

static void log_limited(volatile int32_t *n, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void log_limited(volatile int32_t *n, const char *fmt, ...) {
    if (plat_inc32(n) > 16) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    rt_log("vk: %s", buf);
}

static void barrier(VkCommandBuffer cb, VkPipelineStageFlags2 src, VkAccessFlags2 sa, VkPipelineStageFlags2 dst,
                    VkAccessFlags2 da) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = src, .srcAccessMask = sa,
                           .dstStageMask = dst, .dstAccessMask = da};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}
#define ALL_RW VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT

// ---------------------------------------------------------------- images
static VkFormatFeatureFlags features_of(VkFormat f) { return vk_format_features(f, 1); }

static VkImageAspectFlags aspect_of(const TexVkFormat *f) {
    VkImageAspectFlags a = 0;
    if (f->depth) a |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (f->stencil) a |= VK_IMAGE_ASPECT_STENCIL_BIT;
    return a ? a : VK_IMAGE_ASPECT_COLOR_BIT;
}

// Binds img into the pool memory behind its GPU address (physical pools, virtual pools through the page table) when
// the memory type, alignment and contiguous size allow; 0 otherwise.
// A depth / stencil image that needs more bytes than its NVN storage (guest_size) is not bound: AMD's RDNA2 driver
// (26.10.1) puts the depth compression metadata after the depth data, and above 1080p that tail lies over the next
// texture of the game's heap; each depth write then scrambled it (garbage band at the top, pink glow, blocks in the
// grass, a blue checkered scene in the menu). Colour images keep their place: the RX 9070 also sizes some of them
// above their storage, and nothing there showed that the GPU writes the excess.
static int format_compressed(VkFormat f) {   // vkCmdClearColorImage takes no block-compressed format
    return (f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) ||
           (f >= VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK && f <= VK_FORMAT_ASTC_12x12_SFLOAT_BLOCK);
}

static int bind_pool_memory(VkCtx *c, Tex *e, VkImage img, uint64_t guest_size) {
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(c->device, img, &req);
    if ((e->f.depth || e->f.stencil) && req.size > guest_size) return 0;
    VkMemSpan sp;
    if (!vk_mem_resolve(e->pub.addr, req.size, &sp) || !sp.alloc || sp.alloc_offset % req.alignment) return 0;
    VmaAllocationInfo info;
    vmaGetAllocationInfo(c->vma, sp.alloc, &info);
    if (!(req.memoryTypeBits >> info.memoryType & 1)) return 0;
    if (vmaBindImageMemory2(c->vma, sp.alloc, sp.alloc_offset, img, NULL) != VK_SUCCESS) return 0;
    e->bound_to = sp.alloc;
    return 1;
}

// agl's BC4 encoder draws a BC texture's blocks through an RGBA16UI view, one texel per 8-byte block (refs/nxnative
// docs/agents/04-graphics.md, Breath of the Wild and Tears of the Kingdom sections). Vulkan does it with an uncompressed
// view of a BLOCK_TEXEL_VIEW_COMPATIBLE image; EXTENDED_USAGE lets the BC image carry the COLOR_ATTACHMENT usage that
// only such views support. Whether the device takes that combination for this format and shape:
static int block_views_ok(const VkImageCreateInfo *ci) {
    VkPhysicalDeviceImageFormatInfo2 fi = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                                           .format = ci->format, .type = ci->imageType, .tiling = ci->tiling,
                                           .usage = ci->usage, .flags = ci->flags};
    VkImageFormatProperties2 p = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
    if (vkGetPhysicalDeviceImageFormatProperties2(vk_ctx()->phys, &fi, &p) != VK_SUCCESS) return 0;
    const VkImageFormatProperties *q = &p.imageFormatProperties;
    return ci->extent.width <= q->maxExtent.width && ci->extent.height <= q->maxExtent.height &&
           ci->extent.depth <= q->maxExtent.depth && ci->mipLevels <= q->maxMipLevels &&
           ci->arrayLayers <= q->maxArrayLayers;
}

// UNDEFINED -> GENERAL; new depth / stencil images start cleared (LAS textures.c: the game copies depth
// without stencil, and the stencil of those images must not be whatever the memory held).
static void init_image(Tex *e, VkCommandBuffer cb) {
    VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_NONE,
                                .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .image = e->pub.image, .subresourceRange = {e->pub.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
    vkCmdPipelineBarrier2(cb, &di);
    if (e->f.depth || e->f.stencil) {
        VkClearDepthStencilValue zero = {0.0f, 0};
        VkImageSubresourceRange rg = {e->pub.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearDepthStencilImage(cb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        barrier(cb, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    } else if (vk_fix_zero() && !e->bound_to && !e->pub.mirrored && !format_compressed(e->f.vk)) {
        // GPU-only storage that got memory of its own starts at zero, as the pool it stands for (vk_memory.c
        // alloc_physical). Images aliasing pool memory are not cleared: that would erase what other textures rendered
        // there; mirrored images are uploaded from their storage on first use.
        VkClearColorValue zero = {0};
        VkImageSubresourceRange rg = {e->pub.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        vkCmdClearColorImage(cb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        barrier(cb, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    }
}

static VkResult allocate_texture_image(const VkCtx *c, const VkImageCreateInfo *ci, VkImage *img, VmaAllocation *alloc) {
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkResult r = vmaCreateImage(c->vma, ci, &ai, img, alloc, NULL);
    if (r != VK_ERROR_OUT_OF_DEVICE_MEMORY && r != VK_ERROR_OUT_OF_HOST_MEMORY) return r;

    // We hold the texture lock. Leave texture eviction to the next submit so
    // references in the current draw stay valid. Collect only completed work
    // and retry once without sleeping or submitting the open upload batch.
    mem_request_trim();
    vk_headroom_try_release(c);
    vk_mem_collect();
    return vmaCreateImage(c->vma, ci, &ai, img, alloc, NULL);
}

// defer_init: the caller records the image's first transition (init_image or alias_copy).
static Tex *create_tex(const tex_t *t, const TexKey *k, int defer_init) {
    static volatile int32_t n_unmapped, n_unsupported, n_failed, n_unbound;
    VkCtx *c = vk_ctx();
    const nvn_texdesc *d = &t->d;
    if (!c || d->target == NVN_TEXTURE_TARGET_BUFFER) return NULL;
    TexVkFormat f;
    if (!tex_vk_format(d->format, &f)) {
        log_limited(&n_unmapped, "texture format %#x has no Vulkan format: %s", d->format, f.reason);
        return NULL;
    }
    if (!tex_vk_format_supported(&f)) {
        log_limited(&n_unsupported, "texture format %#x: VkFormat %d lacks features %#x", d->format, (int)f.vk, (unsigned)f.need);
        return NULL;
    }
    nvn_texlayout L;
    nvn_tex_layout(d, &L);
    uint32_t w = umax(d->width, 1), h = umax(d->height, 1), depth = 1, layers = 1;
    VkImageType type = VK_IMAGE_TYPE_2D;
    switch (d->target) {
    case NVN_TEXTURE_TARGET_1D: type = VK_IMAGE_TYPE_1D; h = 1; break;
    case NVN_TEXTURE_TARGET_1D_ARRAY: type = VK_IMAGE_TYPE_1D; h = 1; layers = L.layers; break;
    case NVN_TEXTURE_TARGET_3D: type = VK_IMAGE_TYPE_3D; depth = umax(d->depth, 1); break;
    case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY:
    case NVN_TEXTURE_TARGET_CUBEMAP: case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: layers = L.layers; break;
    default: break;
    }
    uint32_t levels = umax(d->levels, 1), most = 1;
    for (uint32_t s = umax(umax(w, h), depth); s > 1; s >>= 1) most++;
    if (levels > most) levels = most;
    uint32_t samples = d->samples > 1 ? (uint32_t)d->samples : 1;
    if (samples > 1) levels = 1;
    VkFormatFeatureFlags ff = features_of(f.vk);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    int ds = f.depth || f.stencil;
    if (ds && (ff & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (!ds && (ff & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if ((d->flags & NVN_TEXTURE_FLAGS_IMAGE) && (ff & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && samples == 1)
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    VkImageCreateFlags flags = ds ? 0 : VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;   // format-reinterpreting views
    if (type == VK_IMAGE_TYPE_2D && layers >= 6 && w == h && samples == 1) flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    // NVN renders into a 3D texture slice by slice (a view's min layer is the depth plane, nvn_mtl.m), e.g. the
    // grading LUT of the menu background blur. Vulkan needs a 2D view of the slice for that.
    if (type == VK_IMAGE_TYPE_3D && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = flags, .imageType = type, .format = f.vk,
                            .extent = {w, h, depth}, .mipLevels = levels, .arrayLayers = layers,
                            .samples = (VkSampleCountFlagBits)samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    int bw, bh, block_views = 0;
    // XC2_BLOCK_VIEWS_3D (default 0): a 3D BC image also gets block views. On RDNA2 cards (driver 26.10.1, TotK Recomp
    // issue #5) the 32x32x32 BC4 volume TotK creates at its logo, made BLOCK_TEXEL_VIEW_COMPATIBLE and
    // 2D_ARRAY_COMPATIBLE, took a GPU write just past the end of its memory: device lost at the first submit after it
    // when the image ended its memory block. Draws into a 3D BC image go through a stand-in instead (vk_exec.c
    // bc_target).
    static int bv3d = -1;
    if (bv3d < 0) {
        bv3d = rt_knob("BLOCK_VIEWS_3D", "0");
        rt_log("vk: 3D BC textures %s (XC2_BLOCK_VIEWS_3D=%d)", bv3d ? "get block views (renderable)" : "have no block views",
               bv3d);
    }
    if (!ds && samples == 1 && f.vk == f.ideal && nvn_fmt_bpb(d->format, &bw, &bh) && bw == 4 && bh == 4 &&
        (type != VK_IMAGE_TYPE_3D || bv3d)) {
        VkImageCreateInfo bc = ci;   // BC formats: renderable through views of their blocks (block_views_ok)
        bc.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        bc.flags |= VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        if (type == VK_IMAGE_TYPE_3D) bc.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
        if (block_views_ok(&bc)) ci = bc, usage = bc.usage, flags = bc.flags, block_views = 1;
    }
    // Feedback loops (vk.h VkCtx.feedback): every attachable image may be sampled by a draw of a pass that renders it,
    // so it gets the usage now; adding it when a loop shows up would mean recreating the image (that lost the
    // grass tile maps once).
    int fb_usage = c->feedback == VK_FEEDBACK_LAYOUT && !block_views &&
                   (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT));
    if (fb_usage) ci.usage = usage |= VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
    Tex *e = calloc(1, sizeof *e);
    if (!e) rt_fatal("vk: out of memory for a texture");
    e->key = *k;
    e->t = *t;
    e->f = f;
    e->pub.addr = k->addr;
    VkImage img = VK_NULL_HANDLE;
    if (nvn_gpu_only(k->addr)) {   // storage in a physical or virtual pool: alias the pool memory (section 3.2)
        if (vkCreateImage(c->device, &ci, NULL, &img) == VK_SUCCESS && !bind_pool_memory(c, e, img, L.size)) {
            vkDestroyImage(c->device, img, NULL);
            img = VK_NULL_HANDLE;
            log_limited(&n_unbound, "texture %#llx (%ux%u fmt %#x) cannot alias its pool memory; own memory instead",
                        (unsigned long long)k->addr, w, h, d->format);
        }
    }
    if (!img) {
        // The optional texture pool answers VK_NOT_READY when it is off, the image does not fit it, or it ran out of
        // memory; the ordinary allocation then runs with its trim-and-retry (allocate_texture_image).
        VkResult r = vk_texture_pool_image(c, &ci, &img, &e->alloc);
        if (r == VK_NOT_READY) r = allocate_texture_image(c, &ci, &img, &e->alloc);
        if (r != VK_SUCCESS) {
            log_limited(&n_failed, "image creation failed (%d): nvn fmt %#x %ux%ux%u target %d levels %u layers %u", (int)r,
                        d->format, w, h, depth, d->target, levels, layers);
            free(e);
            return NULL;
        }
    }
    VkTexImage *p = &e->pub;
    p->image = img;
    p->format = f.vk;
    p->type = type;
    p->usage = usage;
    p->aspect = aspect_of(&f);
    p->width = w, p->height = h, p->depth = depth, p->levels = levels, p->layers = layers, p->samples = samples;
    p->view_type = type == VK_IMAGE_TYPE_1D ? (d->target == NVN_TEXTURE_TARGET_1D_ARRAY ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D)
                 : type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D
                 : d->target == NVN_TEXTURE_TARGET_CUBEMAP && (flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) ? VK_IMAGE_VIEW_TYPE_CUBE
                 : d->target == NVN_TEXTURE_TARGET_CUBEMAP_ARRAY && (flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
                 : layers > 1 || d->target == NVN_TEXTURE_TARGET_2D_ARRAY || d->target == NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY
                     ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    p->alpha_one = f.alpha_one;
    memcpy(p->chan, f.chan, sizeof p->chan);
    p->swz[0] = (uint8_t)d->swizzle_r, p->swz[1] = (uint8_t)d->swizzle_g;
    p->swz[2] = (uint8_t)d->swizzle_b, p->swz[3] = (uint8_t)d->swizzle_a;
    if (!(p->swz[0] | p->swz[1] | p->swz[2] | p->swz[3]))   // descriptors built without nvnTextureBuilderSetDefaults
        p->swz[0] = NVN_TEXTURE_SWIZZLE_R, p->swz[1] = NVN_TEXTURE_SWIZZLE_G, p->swz[2] = NVN_TEXTURE_SWIZZLE_B,
        p->swz[3] = NVN_TEXTURE_SWIZZLE_A;
    p->mirrored = (uint8_t)tex_mirrored(t);
    p->bound = e->bound_to != NULL;
    p->block_views = (uint8_t)block_views;
    p->fb_usage = (uint8_t)fb_usage;

    if (!defer_init) {
        init_image(e, vk_upload_begin());
        vk_upload_end();
    }
    return e;
}

static int owned_lower(uint64_t a) {
    int lo = 0, hi = nowned;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (owned[m]->pub.addr < a) lo = m + 1;
        else hi = m;
    }
    return lo;
}

static void own_add(Tex *e) {
    if (e->listed) return;
    plat_mutex_lock(&owned_lock);
    if (nowned == cowned) {
        cowned = cowned ? 2 * cowned : 256;
        if (!(owned = realloc(owned, sizeof *owned * (size_t)cowned))) rt_fatal("vk: out of memory for the owned-texture list");
    }
    int i = owned_lower(e->pub.addr);
    memmove(owned + i + 1, owned + i, sizeof *owned * (size_t)(nowned - i));
    owned[i] = e;
    __atomic_store_n(&nowned, nowned + 1, __ATOMIC_RELEASE);
    if (e->t.L.size > max_owned) max_owned = e->t.L.size;
    e->listed = 1;
    plat_mutex_unlock(&owned_lock);
}

static void own_remove(Tex *e) {
    if (!e->listed) return;
    plat_mutex_lock(&owned_lock);
    for (int i = owned_lower(e->pub.addr); i < nowned && owned[i]->pub.addr == e->pub.addr; i++)
        if (owned[i] == e) {
            memmove(owned + i, owned + i + 1, sizeof *owned * (size_t)(nowned - i - 1));
            __atomic_store_n(&nowned, nowned - 1, __ATOMIC_RELEASE);
            break;
        }
    e->listed = 0;
    plat_mutex_unlock(&owned_lock);
}

static void rel_append(Tex *e) {
    e->released_at = submit_epoch;
    e->released_seq = gpu_writes;
    e->rel_next = NULL;
    e->rel_prev = rel_tail;
    if (rel_tail) rel_tail->rel_next = e;
    else rel_head = e;
    rel_tail = e;
}

static void rel_unlink(Tex *e) {
    if (e->rel_prev) e->rel_prev->rel_next = e->rel_next;
    else rel_head = e->rel_next;
    if (e->rel_next) e->rel_next->rel_prev = e->rel_prev;
    else rel_tail = e->rel_prev;
    e->rel_prev = e->rel_next = NULL;
}

static void destroy_tex(Tex *e) {
    own_remove(e);
    tex_gen_bump(e->key.addr);
    nvn_hm_del(&by_key, &e->key);
    Tex *head = nvn_hm_get(&by_addr, &e->key.addr);
    if (head == e) {
        if (e->next_at) nvn_hm_put(&by_addr, &e->key.addr, e->next_at);
        else nvn_hm_del(&by_addr, &e->key.addr);
    } else {
        for (Tex *p = head; p; p = p->next_at)
            if (p->next_at == e) { p->next_at = e->next_at; break; }
    }
    if (e->released) nreleased--, rel_unlink(e);
    vk_exec_image_gone(e->pub.image);
    vk_defer_image(e->pub.image, e->alloc);
    free(e);
}

// Released entries with another descriptor at the same address are replaced; past RELEASED_MAX released entries the
// oldest one goes at each release (it comes back on demand, a mirrored one re-uploaded from its storage). XCX
// finalizes and initializes transient textures every frame, so a released entry is mostly taken back within frames.
// Dropping all of them at once when the count passed 4096 destroyed thousands of images in one frame: 333-422 ms
// frames every 40-50 s on a GTX 1050 Ti, then the textures still in use were created and uploaded again.
#define RELEASED_MAX 2048
#define RELEASED_LOW_MEMORY_BYTES (64ull * 1024 * 1024)
#define RELEASED_SWEEP_INTERVAL 16
#define RELEASED_SWEEP_LIMIT 32

static int reloadable(const Tex *e) {
    return e->released && e->alloc && e->pub.mirrored && !e->pub.gpu_owned && !e->gpu_dirty && !e->wr_fence;
}

// The allocation stays with this image until destruction. Cache its size and
// heap class under tex_lock, but always check the current ownership and fences.
static uint64_t released_cpu_backed_bytes(VkCtx *c, Tex *e) {
    if (!reloadable(e)) return 0;
    if (!e->alloc_bytes) {
        VmaAllocationInfo ai;
        vmaGetAllocationInfo(c->vma, e->alloc, &ai);
        uint32_t heap = c->mem_props.memoryTypes[ai.memoryType].heapIndex;
        e->alloc_local = !!(c->mem_props.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT);
        e->alloc_bytes = ai.size;
    }
    return e->alloc_bytes;
}

// Trace only. Keep bounded fingerprints under tex_lock, never pointers to retired
// images. A slot replacement can hide a later recreation, so report it too.
typedef struct { uint64_t hash, ns; } Eviction;
static Eviction evictions[4096];
static unsigned evicted, replaced, recreated_soon, recreated_later;

static void trace_eviction(const TexKey *key, int dropping) {
    if (!(rt_trace & RT_TRACE_PERF)) return;
    uint64_t hash = nvn_hm_hash(key, sizeof *key);
    if (!hash) return;
    Eviction *slot = &evictions[hash % (sizeof evictions / sizeof *evictions)];
    if (dropping) {
        evicted++;
        if (slot->hash) replaced++;
        *slot = (Eviction){hash, plat_now_ns()};
    } else if (slot->hash == hash) {
        if (plat_now_ns() - slot->ns < 10000000000ull) recreated_soon++;
        else recreated_later++;
        slot->hash = 0;
    }
}

static void report_evictions(void) {
    if (!evicted && !recreated_soon && !recreated_later) return;
    rt_log("perf: texture evictions %u, recreated under 10s %u, later %u, displaced records %u",
           evicted, recreated_soon, recreated_later, replaced);
    evicted = replaced = recreated_soon = recreated_later = 0;
}

// Reclaim only released, reloadable images. The ordinary destruction path invalidates
// cached views and defers GPU destruction until the last use has retired.
static void trim_released(void) {
    unsigned dropped = 0;
    for (Tex *e = rel_head; e && dropped < RELEASED_SWEEP_LIMIT;) {
        Tex *next = e->rel_next;
        if (reloadable(e)) {
            trace_eviction(&e->key, 1);
            destroy_tex(e);
            ++dropped;
        }
        e = next;
    }
}

#define PRESSURE_INTERVAL 8

// Ranking hint only. Look back a bounded distance in the existing sorted
// ownership list for a newer live image covering the entire storage range.
// A missed match simply leaves this image in normal release order.
static int covered_since_release(const Tex *e) {
    uint64_t addr = e->pub.addr, size = e->t.L.size;
    if (!size || size > UINT64_MAX - addr || e->released_seq == gpu_writes) return 0;
    int i = owned_lower(addr + 1);
    for (int left = 8; i && left; --left) {
        const Tex *p = owned[--i];
        uint64_t offset = addr - p->pub.addr;
        if (offset >= max_owned) break;
        if (!p->released && p->gpu_seq > e->released_seq && p->t.L.size >= offset + size)
            return 1;
    }
    return 0;
}

static uint64_t retire_local(VkCtx *c, Tex *e) {
    uint64_t size = released_cpu_backed_bytes(c, e);
    if (!size || !e->alloc_local) return 0;
    trace_eviction(&e->key, 1);
    destroy_tex(e);
    return size;
}

// Like trim_released, called at a submit boundary with tex_lock held. A texture
// often comes back within a few submits. Give it a full interval before eviction.
static void sweep_budget(unsigned percent) {
    if (!percent || percent > 100 || submit_epoch % PRESSURE_INTERVAL || !rel_head ||
        submit_epoch - rel_head->released_at < PRESSURE_INTERVAL) return;
    uint64_t used, budget;
    int exact;
    if (!vk_mem_vram(&used, &budget, &exact) || !budget) return;
    uint64_t limit = budget / 100 * percent + budget % 100 * percent / 100;
    if (used <= limit) return;

    VkCtx *c = vk_ctx();
    if (!c) return;
    unsigned dropped = 0, preferred = 0;
    uint64_t retired = 0;
    // No sorting or allocation under pressure. Both passes share one limit.
    Tex *candidate = nowned ? rel_head : NULL;
    for (unsigned i = 0; candidate && i < RELEASED_SWEEP_LIMIT && retired < used - limit; ++i) {
        Tex *e = candidate;
        if (submit_epoch - e->released_at < PRESSURE_INTERVAL) break;
        candidate = e->rel_next;
        if (reloadable(e) && covered_since_release(e)) {
            uint64_t size = retire_local(c, e);
            retired += size;
            if (size) preferred++;
        }
    }
    dropped = preferred;
    for (Tex *e = rel_head; e && dropped < RELEASED_SWEEP_LIMIT && retired < used - limit;) {
        if (submit_epoch - e->released_at < PRESSURE_INTERVAL) break;
        Tex *next = e->rel_next;
        uint64_t size = retire_local(c, e);
        retired += size;
        if (size) dropped++;
        e = next;
    }
    if (dropped && (rt_trace & RT_TRACE_PERF))
        rt_log("perf: texture pressure: %.1f/%.1f MiB (%s), retired %u images (%u covered, %.1f MiB deferred)",
               used / 1048576.0, budget / 1048576.0, exact ? "driver" : "allocator", dropped, preferred, retired / 1048576.0);
}

static uint64_t released_target(void) {
    int mib = cfg_int("XC2_TEX_RELEASED_MIB");
    if (mib > 0 && mib <= 65536) return (uint64_t)mib << 20;
    if (!cfg_bool("XC2_LOW_TEXTURE_CACHE")) return 0;
    return cfg_compact() ? (1ull << 20) : RELEASED_LOW_MEMORY_BYTES;
}

static void sweep_released(void) {
    while (nreleased > RELEASED_MAX && rel_head) destroy_tex(rel_head);

    static uint64_t target = UINT64_MAX;
    if (target == UINT64_MAX) target = released_target();
    if (!target) return;

    // Leave recently released images available for immediate reuse. Check periodically
    // and limit each sweep so a burst of releases cannot destroy the cache in one call.
    static unsigned releases;
    if (++releases % RELEASED_SWEEP_INTERVAL) return;
    VkCtx *c = vk_ctx();
    uint64_t bytes = 0;
    for (Tex *e = rel_head; e; e = e->rel_next)
        bytes += released_cpu_backed_bytes(c, e);

    unsigned dropped = 0;
    for (Tex *e = rel_head; e && bytes > target && dropped < RELEASED_SWEEP_LIMIT;) {
        Tex *next = e->rel_next;
        uint64_t size = released_cpu_backed_bytes(c, e);
        if (size) {
            trace_eviction(&e->key, 1);
            destroy_tex(e);
            bytes -= size;
            dropped++;
        }
        e = next;
    }
}

// ---------------------------------------------------------------- uploads
static uint32_t texel_alpha_one(int format, uint32_t *elem) {
    switch (format) {
    case 0x19: *elem = 1; return 0xFF;
    case 0x1A: *elem = 1; return 0x7F;
    case 0x1B: case 0x1C: *elem = 1; return 1;
    case 0x1D: *elem = 2; return 0x3C00;
    case 0x1E: *elem = 2; return 0xFFFF;
    case 0x1F: *elem = 2; return 0x7FFF;
    case 0x20: case 0x21: *elem = 2; return 1;
    case 0x22: *elem = 4; return 0x3F800000;
    default: *elem = 4; return 1;   // 0x23, 0x24
    }
}

// 3-component texels to 4 (n texels).
static void expand_rgb(int format, const uint8_t *src, uint8_t *dst, size_t n) {
    uint32_t e, one = texel_alpha_one(format, &e);
    for (size_t i = 0; i < n; i++, src += 3 * e, dst += 4 * e) {
        memcpy(dst, src, 3 * e);
        memcpy(dst + 3 * e, &one, e);
    }
}

static void shrink_rgb(int format, const uint8_t *src, uint8_t *dst, size_t n) {
    uint32_t e;
    texel_alpha_one(format, &e);
    for (size_t i = 0; i < n; i++, src += 4 * e, dst += 3 * e) memcpy(dst, src, 3 * e);
}

// XC2_ASTC=check: the compute decoder's texels of n regions (gpu: the regions one after the other) against
// astc_decode_ldr of the same raw blocks (raw: the staging bytes the regions point into).
static void astc_check(const Tex *e, const uint8_t *raw, const VkAstcRegion *ar, int n, const uint8_t *gpu) {
    static volatile int32_t n_bad;
    static uint64_t n_tex, n_texels, n_diff_tex;
    uint32_t bw = e->f.astc_bw, bh = e->f.astc_bh;
    uint64_t diff = 0, first = UINT64_MAX;
    uint32_t want = 0, got = 0;
    int first_k = 0;
    for (int k = 0; k < n; k++) {
        const VkAstcRegion *r = &ar[k];
        size_t sb = (size_t)((r->w + bw - 1) / bw) * ((r->h + bh - 1) / bh) * 16, st = (size_t)r->w * r->h * 4;
        uint8_t *cpu = malloc(st);
        for (uint32_t z = 0; z < r->slices; z++, gpu += st) {
            astc_decode_ldr(raw + r->src + z * sb, r->w, r->h, bw, bh, e->f.astc_srgb, cpu);
            if (!memcmp(cpu, gpu, st)) continue;
            for (size_t i = 0; i < st / 4; i++)
                if (memcmp(cpu + 4 * i, gpu + 4 * i, 4)) {
                    if (first == UINT64_MAX) {
                        first = i, first_k = k;
                        memcpy(&want, cpu + 4 * i, 4), memcpy(&got, gpu + 4 * i, 4);
                    }
                    diff++;
                }
        }
        free(cpu);
        n_texels += (uint64_t)r->w * r->h * r->slices;
    }
    n_tex++;
    if (diff) {
        n_diff_tex++;
        log_limited(&n_bad, "ASTC check: texture %#llx fmt %#x %ux%u: %llu texels differ, first region %d texel %llu "
                    "cpu %08x gpu %08x", (unsigned long long)e->pub.addr, e->t.d.format, bw, bh,
                    (unsigned long long)diff, first_k, (unsigned long long)first, want, got);
    }
    if (n_tex == 1 || !(n_tex & 63) || diff)
        rt_log("vk: ASTC check: %llu textures, %llu texels compared, %llu textures differ", (unsigned long long)n_tex,
               (unsigned long long)n_texels, (unsigned long long)n_diff_tex);
}

// ---------------------------------------------------------------- deferred deswizzles (XC2_TEX_ASYNC)
// upload records the copy from staging into the image at once, but the deswizzle of a level into the staging buffer
// goes to helper threads: the GPU reads staging only once the upload batch is submitted, and vk_upload_flush waits for
// every job first (vk_texture_jobs_wait). The replay thread spent 1.3 ms of a 24 ms frame deswizzling while assets
// streamed in, holding the texture lock, which the game's texture registrations then waited for. The storage is read a
// little later than a synchronous upload reads it, at most until the next flush; the replay reads it after the game's
// submit call either way. vk_texture_range_gone waits too, before a pool's storage goes back to the guest.
#define TJ_MIN (16u << 10)   // smaller levels deswizzle inline: a job's wake-up costs about as much
#define TJ_THREADS 3
typedef struct {
    nvn_texdesc d;
    nvn_texlayout L;   // the entry's layout, so the job does not recompute it (plus level offset/tiles layouts)
    unsigned lv, ly;
    const void *mem;
    uint8_t *dst;
    uint32_t rb;
    size_t raw;
    uint64_t addr;
} TexJob;
static struct {
    PlatOnce once;
    PlatMutex lock;
    PlatCond work, done;
    TexJob *q;
    int n, cap, head, busy, threads;
} TJ = {PLAT_ONCE_INIT, .lock = PLAT_MUTEX_INIT, .work = PLAT_COND_INIT, .done = PLAT_COND_INIT};
static int tj_on = -1;

static void tj_run(const TexJob *j) {
    static volatile int32_t n_bad;
    if (nvn_deswizzle_L(&j->d, &j->L, j->lv, j->ly, j->mem, j->dst, j->rb)) {
        log_limited(&n_bad, "texture %#llx fmt %#x target %d: level %u layer %u has no CPU layout; uploaded as zeros",
                    (unsigned long long)j->addr, j->d.format, j->d.target, j->lv, j->ly);
        memset(j->dst, 0, j->raw);
    }
}

// TJ.lock held: takes the next job into *j; 0 when none is queued.
static int tj_take(TexJob *j) {
    if (TJ.head == TJ.n) return 0;
    *j = TJ.q[TJ.head++];
    TJ.busy++;
    return 1;
}

static void tj_finish_locked(void) {
    TJ.busy--;
    if (TJ.head == TJ.n && !TJ.busy) {
        TJ.n = TJ.head = 0;
        plat_cond_broadcast(&TJ.done);
    }
}

static void tj_worker(void *arg) {
    (void)arg;
    flight_thread_self(0, "tex");
    plat_mutex_lock(&TJ.lock);
    for (;;) {
        TexJob j;
        while (!tj_take(&j)) plat_cond_wait(&TJ.work, &TJ.lock);
        plat_mutex_unlock(&TJ.lock);
        tj_run(&j);
        plat_mutex_lock(&TJ.lock);
        tj_finish_locked();
    }
}

static void tj_init(void *arg) {
    (void)arg;
    for (int i = 0; i < TJ_THREADS; i++) {
        if (!plat_thread_spawn(tj_worker, NULL, "tex", 0)) break;
        TJ.threads++;
    }
    rt_log("vk: %d texture deswizzle helpers", TJ.threads);
}

static int tj_enabled(void) {
    if (tj_on < 0) {
        tj_on = !(cfg_is_set("XC2_TEX_ASYNC") && !cfg_bool("XC2_TEX_ASYNC"));
        if (tj_on) {
            plat_once(&TJ.once, tj_init, NULL);
            if (!TJ.threads) tj_on = 0;
        }
    }
    return tj_on;
}

// The deswizzle of one level and layer into dst: queued, or done here when small or the helpers are off.
static void tj_add(const nvn_texdesc *d, unsigned lv, unsigned ly, const void *mem, uint8_t *dst, uint32_t rb, size_t raw,
                   uint64_t addr, const nvn_texlayout *L) {
    TexJob j = {*d, *L, lv, ly, mem, dst, rb, raw, addr};
    if (raw < TJ_MIN || !tj_enabled()) {
        tj_run(&j);
        return;
    }
    plat_mutex_lock(&TJ.lock);
    if (TJ.n == TJ.cap) {
        int cap = TJ.cap ? TJ.cap * 2 : 64;
        TexJob *q = realloc(TJ.q, sizeof *q * (size_t)cap);
        if (!q) rt_fatal("vk: out of memory for texture jobs");
        TJ.q = q, TJ.cap = cap;
    }
    TJ.q[TJ.n++] = j;
    plat_cond_signal(&TJ.work);
    plat_mutex_unlock(&TJ.lock);
}

void vk_texture_jobs_wait(void) {
    if (tj_on <= 0) return;
    plat_mutex_lock(&TJ.lock);
    TexJob j;
    while (tj_take(&j)) {   // the caller helps with what is still queued
        plat_mutex_unlock(&TJ.lock);
        tj_run(&j);
        plat_mutex_lock(&TJ.lock);
        tj_finish_locked();
    }
    while (TJ.busy) plat_cond_wait(&TJ.done, &TJ.lock);
    plat_mutex_unlock(&TJ.lock);
}

// Retained upload buffers: upload_m and image_texels run under tex_lock and consume these synchronously
// (recorded copies are by value; the ASTC record reads its regions while recording), so grow-only buffers
// replace a calloc/malloc+free pair per upload. tmp is kept only up to UP_TMP_KEEP; larger levels malloc.
#define UP_TMP_KEEP (32ull << 20)
static VkBufferImageCopy *up_rg;
static VkAstcRegion *up_ar;
static uint8_t *up_tmp;
static size_t up_tmp_cap;
static int up_cap;
static void up_ensure(int n) {
    if (n <= up_cap) return;
    int cap = up_cap ? up_cap * 2 : 64;
    while (cap < n) cap *= 2;
    VkBufferImageCopy *nrg = realloc(up_rg, (size_t)cap * sizeof *nrg);
    VkAstcRegion *nar = realloc(up_ar, (size_t)cap * sizeof *nar);
    if (!nrg || !nar) rt_fatal("vk: out of memory for a texture upload");
    up_rg = nrg, up_ar = nar, up_cap = cap;
}
static uint8_t *up_tmp_get(size_t raw, int *owned) {
    *owned = 0;
    if (raw <= UP_TMP_KEEP) {
        if (raw > up_tmp_cap) {
            uint8_t *p = realloc(up_tmp, raw);
            if (p) up_tmp = p, up_tmp_cap = raw;
        }
        if (up_tmp_cap >= raw) return up_tmp;
    }
    uint8_t *p = malloc(raw);
    if (p) *owned = 1;
    return p;
}

static uint32_t tex_levels(const Tex *e) { return nvn_tex_is_linear(&e->t.d) ? 1 : e->pub.levels; }
static uint32_t tex_layers(const Tex *e) { return nvn_tex_is_linear(&e->t.d) ? 1 : e->pub.layers; }

// Copies the storage into the image: every level and layer it has, or only the levels mask[lv] names
// (a re-upload after writes to some levels only: level_mask).
static void upload_m(Tex *e, const uint8_t *mask) {
    static volatile int32_t n_bad, n_undecoded;
    const tex_t *t = &e->t;
    const nvn_texdesc *d = &t->d;
    int bw, bh, bpb = nvn_fmt_bpb(d->format, &bw, &bh);
    if (!bpb || !t->mem) return;
    // the copy below reads [mem, mem + L.size): both ends must be readable (a page each, cheap on every upload)
    if (!t->L.size || !plat_mem_readable((uint64_t)(uintptr_t)t->mem, 1) ||
        !plat_mem_readable((uint64_t)(uintptr_t)t->mem + t->L.size - 1, 1)) {
        static volatile int32_t n_over;
        log_limited(&n_over, "texture %#llx mem %p fmt %#x target %d %ux%ux%u levels %u flags %#x stride %u tiles %u/%u "
                    "layout %d: storage %#llx bytes, pool %p+%#llx (%#llx bytes, flags %#x) is not readable; not uploaded",
                    (unsigned long long)e->pub.addr, (void *)t->mem, d->format, d->target, d->width, d->height, d->depth,
                    d->levels, d->flags, d->stride, t->L.tileH, t->L.tileD, t->has_layout, (unsigned long long)t->L.size,
                    t->pool ? (void *)t->pool->mem : NULL, (unsigned long long)t->off,
                    t->pool ? (unsigned long long)t->pool->size : 0ull, t->pool ? t->pool->flags : 0u);
        return;
    }
    uint64_t p0 = perf_begin(), u0 = kern_now_ns();
    int linear = nvn_tex_is_linear(d), is3d = d->target == NVN_TEXTURE_TARGET_3D, one_d = e->pub.type == VK_IMAGE_TYPE_1D;
    uint32_t levels = linear ? 1 : e->pub.levels, layers = linear ? 1 : e->pub.layers;
    int astc = e->f.astc_bw != 0, rgb = e->f.expand_rgb;
    int agpu = astc && vk_astc_gpu(), acheck = agpu && vk_astc_mode() == VK_ASTC_CHECK;   // raw blocks to the GPU
    uint32_t n = levels * layers, k = 0;
    up_ensure((int)n);
    VkBufferImageCopy *rg = up_rg;
    VkAstcRegion *ar = agpu ? up_ar : NULL;
    VkDeviceSize total = 0, decoded = 0;
    for (uint32_t lv = 0; lv < levels; lv++) {
        if (mask && !mask[lv]) continue;
        for (uint32_t ly = 0; ly < layers; ly++) {
            uint32_t w = mip(d->width, lv), h = one_d ? 1 : mip(d->height, lv), sl = is3d ? mip(d->depth, lv) : 1;
            uint64_t texels = (uint64_t)w * h * sl, raw = (uint64_t)(w + bw - 1) / bw * bpb * ((h + bh - 1) / bh) * sl;
            uint64_t out = agpu ? raw : astc ? texels * 4 : rgb ? texels * (uint64_t)bpb / 3 * 4 : raw;
            rg[k++] = (VkBufferImageCopy){.bufferOffset = total, .imageSubresource = {e->pub.aspect, lv, ly, 1},
                                          .imageExtent = {w, h, sl}};
            total += (out + 15) & ~15ull;
            decoded += texels * 4;
        }
    }
    n = k;   // the copies and regions actually recorded
    VkCommandBuffer cb = vk_upload_begin();
    VkBuffer sb, rbuf = VK_NULL_HANDLE;
    VmaAllocation ralloc = NULL;
    VkDeviceSize stg_off = 0;
    uint8_t *stg = vk_staging_arena(total, &sb, &stg_off, NULL);
    if (!stg) stg = vk_staging(total, &sb, NULL);
    uint8_t *rmap = acheck ? vk_staging(decoded, &rbuf, &ralloc) : NULL;
    k = 0;
    for (uint32_t lv = 0; lv < levels; lv++) {
        if (mask && !mask[lv]) continue;
        for (uint32_t ly = 0; ly < layers; ly++, k++) {
            uint32_t w = rg[k].imageExtent.width, h = rg[k].imageExtent.height, sl = rg[k].imageExtent.depth;
            uint32_t rb = (w + bw - 1) / bw * (uint32_t)bpb, rows = (h + bh - 1) / bh;
            size_t raw = (size_t)rb * rows * sl;
            int tmp_owned = 0;
            uint8_t *dst = stg + rg[k].bufferOffset,
                    *tmp = (astc && !agpu) || rgb ? up_tmp_get(raw, &tmp_owned) : NULL;
            if (!tmp && !acheck) {   // straight into staging: nothing reads it before the batch's flush
                tj_add(d, lv, ly, t->mem, dst, rb, raw, e->pub.addr, &t->L);
            } else if (nvn_deswizzle_L(d, &t->L, lv, ly, t->mem, tmp ? tmp : dst, rb)) {
                log_limited(&n_bad, "texture %#llx fmt %#x target %d: level %u layer %u has no CPU layout; uploaded as zeros",
                            (unsigned long long)e->pub.addr, d->format, d->target, lv, ly);
                memset(tmp ? tmp : dst, 0, raw);
            }
            if (agpu) {
                ar[k] = (VkAstcRegion){.src = rg[k].bufferOffset + stg_off, .w = w, .h = h, .slices = sl, .level = lv, .layer = ly};
            } else if (astc) {
                uint64_t a0 = perf_begin();
                for (uint32_t z = 0; z < sl; z++)
                    astc_decode_ldr_mt(tmp + (size_t)z * rb * rows, w, h, e->f.astc_bw, e->f.astc_bh, e->f.astc_srgb,
                                       dst + (size_t)z * w * h * 4);
                perf_end(PERF_ASTC, a0);
                rg[k].bufferRowLength = w, rg[k].bufferImageHeight = h;
            } else if (rgb) {
                expand_rgb(d->format, tmp, dst, (size_t)w * h * sl);
                rg[k].bufferRowLength = w, rg[k].bufferImageHeight = h;
            } else {
                rg[k].bufferRowLength = rb / (uint32_t)bpb * (uint32_t)bw, rg[k].bufferImageHeight = rows * (uint32_t)bh;
            }
            if (tmp_owned) free(tmp);
        }
    }
    uint8_t *raw_copy = acheck ? malloc(total) : NULL;
    if (raw_copy) memcpy(raw_copy, stg, total);
    for (uint32_t i = 0; i < n; i++) rg[i].bufferOffset += stg_off;   // the copies read from the arena offset
    barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    int checked = 0;
    if (agpu) {
        uint64_t a0 = perf_begin();
        checked = vk_astc_record(cb, sb, total + stg_off, ar, (int)n, e->f.astc_bw, e->f.astc_bh, e->f.astc_srgb,
                                 e->pub.image, e->pub.aspect, rbuf);   // the regions name arena offsets: the range includes stg_off
        perf_end(PERF_ASTC, a0);
        if (!checked)
            log_limited(&n_undecoded, "ASTC texture %#llx (fmt %#x %ux%u) not decoded on the GPU: left as it was",
                        (unsigned long long)e->pub.addr, d->format, d->width, d->height);
    } else {
        vkCmdCopyBufferToImage(cb, sb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, n, rg);
    }
    barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    vk_upload_end();
    if (acheck) {   // waits for the GPU
        vk_upload_flush(1);
        if (checked) {
            vmaInvalidateAllocation(vk_ctx()->vma, ralloc, 0, VK_WHOLE_SIZE);
            for (uint32_t i = 0; i < n; i++) ar[i].src -= stg_off;   // raw_copy starts at the allocation, not the arena
            astc_check(e, raw_copy, ar, (int)n, rmap);
        }
        vmaDestroyBuffer(vk_ctx()->vma, rbuf, ralloc);
    }
    free(raw_copy);   // rg/ar are the retained up_* buffers
    uint64_t dt = kern_now_ns() - u0;
    if (e->uploaded) {
        n_reuploads++, perf_count(PERF_CNT_TEX_REUP);
        ru_n++, ru_bytes += t->L.size, ru_ns += dt;
        if (e->wt_n) {
            ru_wt_n++, ru_wt_bytes += t->L.size, ru_wt_ns += dt;
            if (rt_trace & RT_TRACE_PERF)
                rt_log("perf: frame %llu: re-upload after %u WriteTexels: texture %#llx fmt %#x %ux%u, %.1f KiB, %.3f ms",
                       (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), e->wt_n,
                       (unsigned long long)e->pub.addr, d->format, d->width, d->height, t->L.size / 1024.0, dt / 1e6);
        }
    } else {
        n_uploads++, perf_count(PERF_CNT_TEX_UP);
    }
    e->wt_n = 0;
    e->uploaded = 1;
    e->n_up++;
    perf_end(PERF_TEX, p0);
}

// vk_mem_changed over the pages wholly inside e's storage (all of its pages when it fills none): a neighbour that shares
// the first or last page does not count as a write to e.
static int storage_rewritten(const Tex *e, uint32_t since, uint32_t *now) {
    uint64_t lo = (e->pub.addr + 0xfff) & ~0xfffull, hi = (e->pub.addr + e->t.L.size) & ~0xfffull;
    if (hi <= lo) lo = e->pub.addr, hi = e->pub.addr + e->t.L.size;
    return vk_mem_changed(lo, hi - lo, since, now);
}

// A GPU write into a mirrored texture's image, recorded with fence (0: not in a submission): the storage no longer
// holds the newest texels until write_back copies them there. Every path that makes an image the newest content goes
// through here, so a CPU read of the storage always finds the dirty flag and the owned[] entry.
// reuse_gen: the caller just queried the storage (make_fresh, or a vk_mem_changed for the alias copy), so
// e->wgen already dates the writes it saw; reusing it as gpu_gen skips mark's own whole-storage query. An
// older baseline only over-detects a later CPU rewrite at write-back (the live recheck there stamps it
// fresh), which fails safe to keeping the CPU bytes.
static void mark_gpu_written_as(Tex *e, uint64_t fence, uint64_t seq, int reuse_gen) {
    e->gpu_dirty = 1;
    if (reuse_gen) e->gpu_gen = e->wgen;   // CPU writes up to here are older than this render
    else storage_rewritten(e, 0, &e->gpu_gen);
    e->gpu_seq = seq;   // the write-back order: a newer one is written back last
    e->gpu_fence = fence;
    if (e->t.L.size <= WB_SMALL) __atomic_store_n(&small_pending, 1, __ATOMIC_RELEASE);
    own_add(e);
}

static void mark_gpu_written(Tex *e, uint64_t fence, int reuse_gen) { mark_gpu_written_as(e, fence, ++gpu_writes, reuse_gen); }

// Full upload, then every level's generation is the entry's last check generation.
static void upload(Tex *e) {
    upload_m(e, NULL);
    uint32_t levels = tex_levels(e);
    for (uint32_t lv = 0; lv < levels && lv < 16; lv++) e->lwgen[lv] = e->wgen;
}

// Per-level freshness for a re-upload: mask[lv] is set when any layer of level lv was written since its
// last upload (or is untracked). Updates lwgen per level (and wgen to the newest). 1 when any level is dirty.
static int level_mask(Tex *e, int snap, uint8_t *mask) {
    const nvn_texdesc *d = &e->t.d;
    uint32_t levels = tex_levels(e), layers = tex_layers(e);
    uint64_t ls = e->t.L.layer_size;
    uint64_t offs[16];
    nvn_tex_level_offsets(d, offs, levels);   // one layout computation for every level, not two per level
    int any = 0;
    for (uint32_t lv = 0; lv < levels; lv++) {
        uint64_t lo = offs[lv];
        uint64_t hi = lv + 1 < levels ? offs[lv + 1] : ls;
        if (hi <= lo) hi = ls;   // linear textures report offset 0
        uint32_t now = e->lwgen[lv];
        uint32_t first_now = UINT32_MAX;   // the first layer's check generation: see the commit below
        int dirty = 0;
        for (uint32_t ly = 0; ly < layers; ly++) {
            uint64_t a = e->pub.addr + ly * ls + lo;
            int ch = snap ? vk_mem_changed_snap(a, hi - lo, e->lwgen[lv], submit_epoch, &now)
                          : vk_mem_changed(a, hi - lo, e->lwgen[lv], &now);
            if (now < first_now) first_now = now;
            if (ch) dirty = 1;   // 1 written, -1 not tracked: both re-upload the level
        }
        // Commit the earliest layer's generation, not the last: a write into an already-checked layer, stamped
        // by another query before a later layer's check advanced now, must stay newer than lwgen so the next
        // check sees it (committing the last now would bury it). A layer stamped at a later generation than the
        // committed one only costs one extra re-upload next time.
        e->lwgen[lv] = first_now == UINT32_MAX ? now : first_now;
        if (e->lwgen[lv] > e->wgen) e->wgen = e->lwgen[lv];
        mask[lv] = (uint8_t)dirty;
        any |= dirty;
    }
    return any;
}

// A mirrored texture is uploaded on first use and again when its storage pages carry a newer write generation.
// The re-upload copies only the levels written since (level_mask); levels past 16 keep the whole-storage check.
// Returns 1 when it queried the storage (e->wgen is current): mark_gpu_written_as reuses it instead of
// querying the same storage again immediately after.
static int make_fresh(Tex *e) {
    if (!e->pub.mirrored || e->pub.gpu_owned) return 0;
    uint64_t size = e->t.L.size;
    if (!e->uploaded) {
        vk_mem_changed(e->pub.addr, size, 0, &e->wgen);   // resets the write bits before the storage is read
        upload(e);
        return 1;
    }
    if (tex_levels(e) <= 16) {
        uint8_t mask[16];
        e->last_ch = level_mask(e, 0, mask);
        if (e->last_ch) upload_m(e, mask);
        return 1;
    }
    uint32_t now;
    int ch = vk_mem_changed(e->pub.addr, size, e->wgen, &now);
    e->wgen = now;
    e->last_ch = ch;
    if (ch) upload(e);   // 1 written, -1 not tracked: both upload again
    return 1;
}

// make_fresh for draw bindings: the page check answers from this submission's write-watch snapshot (vk_memory.c
// vk_mem_changed_snap) instead of a system call per texture. A write the snapshot of the texture's region missed (made
// after it, during this replay) keeps its write-watch bit and is caught by the next submission's snapshot.
static int make_fresh_snap(Tex *e) {
    if (!e->pub.mirrored || e->pub.gpu_owned) return 0;
    n_checks++;
    if (e->uploaded && tex_levels(e) <= 16) {
        uint8_t mask[16];
        e->last_ch = level_mask(e, 1, mask);
        if (e->last_ch) upload_m(e, mask);
        return 1;
    }
    uint32_t now;
    int ch = vk_mem_changed_snap(e->pub.addr, e->t.L.size, e->uploaded ? e->wgen : 0, submit_epoch, &now);
    e->wgen = now;
    if (!e->uploaded) { upload(e); return 1; }
    e->last_ch = ch;
    if (ch) upload(e);
    return 1;
}

// ---------------------------------------------------------------- aliases (XC2_TEX_ALIAS)
// Bytes per block and block size of the image's VkFormat (ASTC decodes to RGBA8, RGB expands to RGBA); 0 when the
// VkFormat substitutes another one of unknown size.
static int img_block(const Tex *e, int *bw, int *bh) {
    if (e->f.astc_bw) { *bw = *bh = 1; return 4; }
    int b = nvn_fmt_bpb(e->t.d.format, bw, bh);
    if (e->f.expand_rgb) { *bw = *bh = 1; return b / 3 * 4; }
    return e->f.vk == e->f.ideal ? b : 0;
}

// The new entry e can take src's content texel for texel: colour, one sample, the same shape (type, size, mip levels and
// layers) and storage layout, and image formats of one block size.
static int alias_compatible(const Tex *e, const Tex *src) {
    const VkTexImage *p = &e->pub, *q = &src->pub;
    if (e->f.depth || e->f.stencil || src->f.depth || src->f.stencil || p->samples > 1 || q->samples > 1) return 0;
    if (p->type != q->type || p->width != q->width || p->height != q->height || p->depth != q->depth) return 0;
    if (p->levels != q->levels || p->layers != q->layers) return 0;   // the mip chain and the layers must line up byte for byte
    if (e->t.L.size != src->t.L.size || nvn_tex_is_linear(&e->t.d) != nvn_tex_is_linear(&src->t.d)) return 0;
    int ew, eh, sw, sh, eb = img_block(e, &ew, &eh), sb = img_block(src, &sw, &sh);
    return eb && eb == sb && ew == sw && eh == sh;
}

// src holds content the storage bytes do not: the GPU wrote it and, for a mirrored texture, it was not written back
// and the CPU has not rewritten the storage since (the new entry's upload then reads the newer bytes).
static int alias_has_gpu_content(const Tex *src) {
    if (!src->pub.gpu_owned) return 0;
    if (!src->pub.mirrored) return 1;
    uint32_t now;
    return src->gpu_dirty && !storage_rewritten(src, src->gpu_gen, &now);
}

// Maxwell reads the same bytes through both descriptors: src's content goes into the new image e at the replay's
// current position, before any later command of the submission uses e. Through a buffer, since bound images share
// their memory and image copies may not overlap; e leaves UNDEFINED between the two halves, so its first transition
// cannot clobber src's bytes before they are read. 0 when no replay is recording (e is then not initialised yet).
static int alias_copy(Tex *e, const Tex *src) {
    int reopen;
    VkCommandBuffer cb = vk_exec_inline_begin(&reopen);
    if (!cb) return 0;
    int bw, bh, bpb = img_block(e, &bw, &bh);
    uint32_t levels = e->pub.levels < src->pub.levels ? e->pub.levels : src->pub.levels;
    uint32_t layers = e->pub.layers < src->pub.layers ? e->pub.layers : src->pub.layers, n = levels * layers, k = 0;
    VkBufferImageCopy *rg = calloc(n, sizeof *rg);
    if (!rg) rt_fatal("vk: out of memory for an alias copy");
    VkDeviceSize total = 0;
    for (uint32_t lv = 0; lv < levels; lv++)
        for (uint32_t ly = 0; ly < layers; ly++, k++) {
            uint32_t w = mip(e->pub.width, lv), h = mip(e->pub.height, lv), z = mip(e->pub.depth, lv);
            rg[k] = (VkBufferImageCopy){.bufferOffset = total, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lv, ly, 1},
                                        .imageExtent = {w, h, z}};
            total += ((VkDeviceSize)(w + bw - 1) / bw * ((h + bh - 1) / bh) * z * bpb + 15) & ~15ull;
        }
    VkBuffer buf = vk_exec_inline_buffer(total);
    if (!buf) {
        free(rg);
        vk_exec_inline_end(reopen);
        return 0;
    }
    barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    vkCmdCopyImageToBuffer(cb, src->pub.image, VK_IMAGE_LAYOUT_GENERAL, buf, n, rg);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
    VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .image = e->pub.image,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb,
                           .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
    vkCmdPipelineBarrier2(cb, &di);
    vkCmdCopyBufferToImage(cb, buf, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, n, rg);
    barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    vk_exec_inline_end(reopen);
    free(rg);
    return 1;
}

// ---- stale sources (entry_of): a GPU-written mirrored texture of another shape over the storage of a new texture.
// Only linear textures are copied (one level, layer and slice, colour, image texels equal to their storage bytes): row y
// of a linear texture starts at addr + y * pitch, so a piece where a row of the new texture meets a row of the source
// holds the same storage bytes in both. Those pieces are copied from the source's image, copied out tight, into the new
// texture after its storage upload. Other shapes keep the storage upload and count as refused.
#define STALE_MAX 4              // GPU-written sources one new texture takes
#define STALE_REGIONS 65536u     // buffer-to-image regions per source
#define STALE_BYTES (16u << 20)  // copy-out buffer bytes per source

static int stale_linear(const Tex *t, int *bpb) {
    if (t->f.depth || t->f.stencil || t->f.astc_bw || t->f.expand_rgb || t->pub.samples > 1) return 0;
    if (!t->pub.mirrored || t->pub.type != VK_IMAGE_TYPE_2D || t->pub.levels != 1 || t->pub.layers != 1 || t->pub.depth != 1)
        return 0;
    if (!nvn_tex_is_linear(&t->t.d)) return 0;
    int bw, bh, b = img_block(t, &bw, &bh);
    if (bw != 1 || bh != 1 || b < 4 || b > 16 || b % 4) return 0;   // a texel of 4, 8 or 16 bytes, the same in image and storage
    *bpb = b;
    return 1;
}

// Copy regions for the texels of e that src's storage holds, with src's image copied out tight (texel (x, y) at
// (y * width + x) texels in the buffer). rg NULL: count only. The count is taken first and checked against the cap, so a
// fill never writes past the array the caller sized from it.
static uint32_t stale_regions(const Tex *e, const Tex *src, int bpb, VkBufferImageCopy *rg) {
    const int64_t pe = (int64_t)e->pub.addr, ps = (int64_t)src->pub.addr, rb = bpb;
    const int64_t pitch_e = nvn_tex_linear_stride(&e->t.d), pitch_s = nvn_tex_linear_stride(&src->t.d);
    const int64_t we = e->pub.width, he = e->pub.height, ws = src->pub.width, hs = src->pub.height;
    uint32_t n = 0;
    for (int64_t y = 0; y < he; y++) {
        const int64_t b0 = pe + y * pitch_e, b1 = b0 + we * rb;
        int64_t lo = (b0 - ps) / pitch_s - 2, hi = (b1 - ps) / pitch_s + 2;   // the rows of src that can reach [b0, b1)
        if (lo < 0) lo = 0;
        if (hi > hs - 1) hi = hs - 1;
        for (int64_t ys = lo; ys <= hi; ys++) {
            const int64_t s0 = ps + ys * pitch_s, s1 = s0 + ws * rb;   // texel bytes of src's row (the pitch padding is not)
            const int64_t i0 = b0 > s0 ? b0 : s0, i1 = b1 < s1 ? b1 : s1;
            if (i0 >= i1) continue;
            if (rg) rg[n] = (VkBufferImageCopy){.bufferOffset = (VkDeviceSize)((ys * ws + (i0 - s0) / rb) * rb),
                                                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                                .imageOffset = {(int32_t)((i0 - b0) / rb), (int32_t)y, 0},
                                                .imageExtent = {(uint32_t)((i1 - i0) / rb), 1, 1}};
            if (++n > STALE_REGIONS) return n;
        }
    }
    return n;
}

// Takes the GPU content of the stale sources into e, oldest write first so the newest lands last. e gets its storage
// upload (recorded in the upload batch, which the submission flushes ahead of this replay part), then each source's
// pieces are copied over it at the replay's current position. e stays an ordinary mirrored texture, not GPU-written:
// the storage stays the reference, and when a source is written back its storage changes, so make_fresh uploads e again
// with the render. Nothing is recorded before the checks pass: 0 leaves e to the plain storage upload.
static int stale_copy(Tex *e, Tex **srcs, int n) {
    int bpb = 0, sbpb = 0;
    if (!stale_linear(e, &bpb)) return 0;
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && srcs[j - 1]->gpu_seq > srcs[j]->gpu_seq; j--) {
            Tex *t = srcs[j - 1];
            srcs[j - 1] = srcs[j], srcs[j] = t;
        }
    uint32_t nr[STALE_MAX];
    VkDeviceSize sz[STALE_MAX];
    uint32_t total = 0;
    for (int i = 0; i < n; i++) {
        if (!stale_linear(srcs[i], &sbpb) || sbpb != bpb) return 0;
        nr[i] = stale_regions(e, srcs[i], bpb, NULL);
        if (nr[i] > STALE_REGIONS) return 0;
        sz[i] = (VkDeviceSize)srcs[i]->pub.width * srcs[i]->pub.height * bpb;
        if (nr[i] && sz[i] > STALE_BYTES) return 0;
        total += nr[i];
    }
    if (!total) return 0;
    int reopen;
    VkCommandBuffer cb = vk_exec_inline_begin(&reopen);
    if (!cb) return 0;
    VkBuffer buf[STALE_MAX] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    for (int i = 0; i < n; i++) {
        if (!nr[i]) continue;
        buf[i] = vk_exec_inline_buffer(sz[i]);
        if (!buf[i]) {
            vk_exec_inline_end(reopen);
            return 0;
        }
    }
    // make_fresh's first upload, with the write bits reset before the storage is read; init_image's UNDEFINED -> GENERAL
    // comes first in the same batch
    vk_mem_changed(e->pub.addr, e->t.L.size, 0, &e->wgen);
    init_image(e, vk_upload_begin());
    vk_upload_end();
    upload(e);
    if (!e->uploaded) {
        vk_exec_inline_end(reopen);
        return 0;
    }
    for (int i = 0; i < n; i++) {
        if (!nr[i]) continue;
        const Tex *s = srcs[i];
        VkBufferImageCopy whole = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                   .imageExtent = {s->pub.width, s->pub.height, 1}};
        VkBufferImageCopy *rg = calloc(nr[i], sizeof *rg);
        if (!rg) rt_fatal("vk: out of memory for a stale copy");
        stale_regions(e, s, bpb, rg);
        barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        vkCmdCopyImageToBuffer(cb, s->pub.image, VK_IMAGE_LAYOUT_GENERAL, buf[i], 1, &whole);
        barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT);
        vkCmdCopyBufferToImage(cb, buf[i], e->pub.image, VK_IMAGE_LAYOUT_GENERAL, nr[i], rg);
        barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
        free(rg);
    }
    vk_exec_inline_end(reopen);
    return 1;
}

static Tex *entry_of(const tex_t *t) {
    TexKey k;
    make_key(t, &k);
    Tex *e = nvn_hm_get(&by_key, &k);
    if (!e) {
        if (tex_alias < 0) {
            tex_alias = cfg_bool("XC2_TEX_ALIAS");
            rt_log("vk: texture aliases: %s", tex_alias ? "a new image takes the live image's content" : "a new image starts empty");
        }
        if (!(e = create_tex(t, &k, tex_alias))) return NULL;
        trace_eviction(&k, 0);
        perf_count(PERF_CNT_TEX_NEW);
        // released entries of another descriptor at this address are replaced by the new one; a live one holding
        // GPU-written content is the alias source, preferring the one that differs only in swizzle (same_but_swizzle)
        int alias = 0, nstale = 0, stale_over = 0;
        Tex *src = NULL, *stale[STALE_MAX];
        for (Tex *p = nvn_hm_get(&by_addr, &k.addr), *nx; p; p = nx) {
            nx = p->next_at;
            if (p->released) { destroy_tex(p); continue; }
            alias = 1;
            if (tex_alias && !alias_compatible(e, p)) {
                // A GPU-written mirrored texture of another shape is no copy source: stale_copy takes its render into e when
                // both are linear; otherwise e uploads storage bytes that may lack the render. alias_has_gpu_content is the
                // exact test (the storage was not rewritten since the render), the one the compatible path uses too.
                if (p->pub.mirrored && alias_has_gpu_content(p)) {
                    if (nstale < STALE_MAX) stale[nstale++] = p;
                    else stale_over = 1;
                }
            } else if (tex_alias && alias_has_gpu_content(p)) {
                // The source is the candidate with the newest GPU write to the storage range: the copy must not take older
                // content (both mirrored: gpu_seq is the write order). Among equal candidates the first in the chain stays,
                // and a swizzle-only difference still goes first.
                int ps = same_but_swizzle(&p->key, &k);
                if (!src) src = p;
                else {
                    int ss = same_but_swizzle(&src->key, &k);
                    if ((ps && !ss) || (ps == ss && p->pub.mirrored && src->pub.mirrored && p->gpu_seq > src->gpu_seq)) src = p;
                }
            }
        }
        if (alias) perf_count(PERF_CNT_TEX_ALIAS);
        if (tex_alias) {
            if (src && alias_copy(e, src)) {
                n_alias_copied++;
                if (e->pub.mirrored) {   // the content is src's GPU render, newer than the storage bytes
                    vk_mem_changed(e->pub.addr, e->t.L.size, 0, &e->wgen);
                    e->uploaded = 1;
                    e->pub.gpu_owned = 1;
                    uint64_t f = vk_exec_recording_fence();   // alias_copy recorded the copy into this submission
                    if (f > e->wr_fence) e->wr_fence = f;
                    // The copy holds src's content, so it keeps src's place in the write-back order: a newer write to
                    // another alias still lands after it. A later render into the copy takes a new place as usual.
                    mark_gpu_written_as(e, f, src->gpu_seq ? src->gpu_seq : ++gpu_writes, 1);
                }
            } else if (!src && nstale && !stale_over && stale_copy(e, stale, nstale)) {
                n_alias_stale_copied++;
            } else {
                init_image(e, vk_upload_begin());
                vk_upload_end();
                if (alias) {
                    if (e->pub.mirrored) n_alias_upload++;
                    else n_alias_uninit++;
                }
                if (nstale) {
                    n_alias_stale++, n_stale_total++;
                    static volatile int32_t n_stale_log;
                    log_limited(&n_stale_log, "texture %#llx (%ux%u, format %#x): its storage is shared with a GPU-written "
                                "texture of another shape that is not written back yet; the new texture uploads the storage "
                                "bytes, which may be older than that render", (unsigned long long)e->pub.addr, e->pub.width,
                                e->pub.height, e->t.d.format);
                }
            }
        }
        e->next_at = nvn_hm_get(&by_addr, &k.addr);
        nvn_hm_put(&by_addr, &k.addr, e);
        nvn_hm_put(&by_key, &k, e);
        tex_gen_bump(k.addr);
    }
    if (e->released) e->released = 0, nreleased--, rel_unlink(e), tex_gen_bump(k.addr);
    e->t = *t;
    return e;
}

// vk_dump: upload bookkeeping of an image vk_texture_get / vk_texture_by_id returned. pages_written: whether its
// storage pages were written since the last check (1, 0, -1 not tracked); the query leaves that check's state alone.
void vk_texture_debug(const VkTexImage *img, uint32_t *uploads, int *last_change, int *pages_written) {
    lock();
    const Tex *e = (const Tex *)img;   // pub is the first member
    uint32_t now;
    *uploads = e->n_up;
    *last_change = e->last_ch;
    *pages_written = e->pub.mirrored && e->uploaded ? vk_mem_changed(e->pub.addr, e->t.L.size, e->wgen, &now) : 0;
    unlock();
}

const VkTexImage *vk_texture_get(const tex_t *t) {
    if (!t || !t->mem) return NULL;
    lock();
    Tex *e = entry_of(t);
    if (e) make_fresh(e);
    unlock();
    return e ? &e->pub : NULL;
}

void vk_texture_gpu_written(const tex_t *t) {
    if (!t || !t->mem) return;
    vk_exec_frame_written(t);
    lock();
    Tex *e = entry_of(t);
    if (e) {
        int queried = make_fresh(e);   // a partial render keeps what the storage held before
        e->pub.gpu_owned = 1;
        uint64_t f = vk_exec_recording_fence();
        if (f > e->wr_fence) e->wr_fence = f;
        if (e->pub.mirrored) mark_gpu_written(e, f, queried);
    }
    unlock();
}

void vk_texture_release(const tex_t *t) {
    if (!t || !t->mem) return;
    TexKey k;
    make_key(t, &k);
    lock();
    Tex *e = nvn_hm_get(&by_key, &k);
    if (e && !e->released) {
        e->released = 1;
        nreleased++;
        rel_append(e);
        tex_gen_bump(k.addr);
        sweep_released();
    }
    unlock();
}

void vk_texture_range_gone(uint64_t lo, uint64_t size, VmaAllocation alloc) {
    lock();
    // No deferred deswizzle reads the storage once the guest has it back. The wait is under tex_lock, which every
    // upload holds, so none can queue a job after it; the jobs themselves never take tex_lock.
    vk_texture_jobs_wait();
    Tex **list = malloc(sizeof *list * (size_t)(by_key.n + 1));
    if (!list) rt_fatal("vk: out of memory for a list of textures");
    int n = 0;
    for (uint32_t i = 0; i < by_key.cap; i++) {
        Tex *e = by_key.vals[i];
        if (e && ((e->key.addr >= lo && e->key.addr - lo < size) || (alloc && e->bound_to == alloc))) list[n++] = e;
    }
    for (int i = 0; i < n; i++) destroy_tex(list[i]);
    free(list);
    unlock();
}

// ---------------------------------------------------------------- descriptor slots
void vk_texture_register(int id, const tex_t *t, const view_t *v) {
    if ((unsigned)id >= SLOT_LIMIT) rt_fatal("vk: texture slot %d out of range", id);
    lock();
    SlotPage *p = slot_allocate(id);
    int index = id % SLOT_PAGE;
    TexSlot *s = &p->slots[index];
    s->t = *t;
    s->used = 1;
    s->ce = NULL;
    __atomic_store_n(&p->component[index], component_of_desc(t, v), __ATOMIC_RELEASE);
    if (!++reg_serial) reg_serial = 1;
    __atomic_store_n(&p->token[index], (uint64_t)reg_serial << 16 | agen_idx((uintptr_t)t->mem), __ATOMIC_RELEASE);
    slots_gen_bump();   // a memo observing the new generation must also observe the new token
    s->has_view = v != NULL;
    if (v) s->v = *v;
    else memset(&s->v, 0, sizeof s->v);
    unlock();
}

// GFX_TEX_* component of the sampled view of an image of format f and aspect mask `aspect`, in STENCIL mode or not.
static uint8_t component_of(VkFormat f, VkImageAspectFlags aspect, int stencil) {
    if (aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
        return (aspect & VK_IMAGE_ASPECT_STENCIL_BIT) && (stencil || !(aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) ? GFX_TEX_UINT : 0;
    switch (f) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32: return GFX_TEX_UINT;
    case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_A2B10G10R10_SINT_PACK32: return GFX_TEX_SINT;
    default: return 0;
    }
}

// That of a descriptor as registered. A buffer texture has none: the replay binds a float stand-in.
static uint8_t component_of_desc(const tex_t *t, const view_t *v) {
    TexVkFormat f;
    if (t->d.target == NVN_TEXTURE_TARGET_BUFFER || !tex_vk_format(t->d.format, &f)) return 0;
    int mode = v && v->set_dsmode ? v->dsmode : t->d.dsmode;
    return component_of(f.vk, aspect_of(&f), mode == NVN_TEXTURE_DEPTH_STENCIL_MODE_STENCIL);
}

int vk_texture_slot_component(int id) {
    SlotPage *p = slot_page(id);
    return p ? __atomic_load_n(&p->component[id % SLOT_PAGE], __ATOMIC_RELAXED) : 0;
}

// The entry slot s resolves to, and the view and has_view a caller gets with it (the slot's, with the descriptor's
// swizzle when the entry is another descriptor at the same storage). NULL when the slot names no texture.
static Tex *slot_resolve(TexSlot *s, view_t *view, int *has_view) {
    *view = s->v;
    *has_view = s->has_view;
    TexKey k;
    make_key(&s->t, &k);
    Tex *e = nvn_hm_get(&by_key, &k);
    if (!e || e->released) {   // MNG hle_nvn.c: a finalized slot follows the live texture at its storage
        // Prefer the live entry that differs from the slot descriptor only in its swizzle: transient render targets
        // share storage, and the newest one at the address is usually another size. The map screen samples its
        // 2250x1080 map target through an (R,G,B,1) descriptor and followed a 960x60 target at the same address.
        // Next comes one of the same shape with other flags: the character shadow atlas renders through a 1536x1536
        // D16 texture with flags COMPRESSIBLE and is sampled through one with COMPRESSIBLE | IMAGE, while a 512x512
        // D16 texture at the same storage is newer; following that one drew every character's shadow twice.
        Tex *own = e, *any = NULL, *shape = NULL;
        e = NULL;
        for (Tex *p = nvn_hm_get(&by_addr, &k.addr); p; p = p->next_at) {
            if (p->released) continue;
            if (!any) any = p;
            if (same_but_swizzle(&p->key, &k)) { e = p; break; }
            if (!shape && same_shape(&p->key, &k)) shape = p;
        }
        if (!e) e = shape ? shape : any ? any : own;
    }
    if (!e) e = s->t.mem ? entry_of(&s->t) : NULL;
    // A followed texture is another descriptor at the same storage: its image holds the content, but sampling takes the
    // slot descriptor's swizzle. The UI renders text into RGBA8 and samples it through a (A,A,A,A) descriptor; with the
    // render target's RGBA swizzle the text blur saw R = 1 everywhere and drew solid boxes behind tips and labels.
    if (e && !(s->has_view && s->v.set_swizzle)) {
        const nvn_texdesc *d = &s->t.d;
        uint8_t sw[4] = {(uint8_t)d->swizzle_r, (uint8_t)d->swizzle_g, (uint8_t)d->swizzle_b, (uint8_t)d->swizzle_a};
        if (!(sw[0] | sw[1] | sw[2] | sw[3]))   // descriptors built without nvnTextureBuilderSetDefaults
            sw[0] = NVN_TEXTURE_SWIZZLE_R, sw[1] = NVN_TEXTURE_SWIZZLE_G, sw[2] = NVN_TEXTURE_SWIZZLE_B,
            sw[3] = NVN_TEXTURE_SWIZZLE_A;
        if (memcmp(sw, e->pub.swz, 4)) {
            if (!s->has_view) memset(view, 0, sizeof *view);
            memcpy(view->swz, sw, 4);
            view->set_swizzle = 1;
            *has_view = 1;
        }
    }
    // A texture built in STENCIL mode samples the stencil plane unless its view says otherwise.
    if (e && s->t.d.dsmode == NVN_TEXTURE_DEPTH_STENCIL_MODE_STENCIL && !(*has_view && view->set_dsmode)) {
        if (!*has_view) memset(view, 0, sizeof *view);
        view->set_dsmode = 1;
        view->dsmode = NVN_TEXTURE_DEPTH_STENCIL_MODE_STENCIL;
        *has_view = 1;
    }
    return e;
}

void vk_texture_lock(void) { lock(); }
void vk_texture_unlock(void) { unlock(); }
uint32_t vk_texture_slots_gen(void) { return __atomic_load_n(&slots_gen, __ATOMIC_ACQUIRE); }

uint64_t vk_texture_slot_token(int id) {
    SlotPage *p = slot_page(id);
    if (!p) return 0;
    uint64_t v = __atomic_load_n(&p->token[id % SLOT_PAGE], __ATOMIC_ACQUIRE);
    return v ? (v >> 16) << 32 | __atomic_load_n(&agen[v & 0xffff], __ATOMIC_ACQUIRE) : 0;
}
uint32_t vk_sampler_gen(void) { return __atomic_load_n(&samp_gen, __ATOMIC_RELAXED); }

const VkTexImage *vk_texture_by_id(int id, view_t *view, int *has_view) {
    lock();
    const VkTexImage *r = vk_texture_by_id_locked(id, view, has_view);
    unlock();
    return r;
}

const VkTexImage *vk_texture_by_id_locked(int id, view_t *view, int *has_view) {
    SlotPage *p = slot_page(id);
    if (!p || !p->slots) return NULL;
    int index = id % SLOT_PAGE;
    TexSlot *s = &p->slots[index];
    if (!s->used) return NULL;
    uint32_t g = agen[p->token[index] & 0xffff];
    if (!s->ce || s->cgen != g) {   // resolved again: an entry at its address was created, dropped or released, or the
        view_t v;                   // slot registered (s->ce cleared); an empty result is not kept: image creation may
        int hv;                     // succeed later
        s->ce = slot_resolve(s, &v, &hv);   // entry_of may create an entry and bump g: g read before it
        s->cview = v, s->chas_view = (uint8_t)hv;
        s->cgen = g;
        // The slot may follow a texture of another format at its storage (slot_resolve), or have no image yet, when a
        // float stand-in is bound for it (vk_exec_draw.c tex_info_full): the draws after this one ask for a shader that
        // samples what is bound, and slots_gen makes them look the shader up again.
        int stencil = hv && v.set_dsmode && v.dsmode == NVN_TEXTURE_DEPTH_STENCIL_MODE_STENCIL;
        uint8_t comp = s->ce ? component_of(s->ce->pub.format, s->ce->pub.aspect, stencil) : 0;
        if (comp != p->component[index]) __atomic_store_n(&p->component[index], comp, __ATOMIC_RELEASE), slots_gen_bump();
        s->cepoch = 0;
    }
    Tex *e = s->ce;
    // Bindings of one submit share one check, answered from the submit's write-watch snapshot (guest writes during a
    // replay race the GPU read on hardware too). After one check an entry is either uploaded or never uploads (not
    // mirrored, GPU-owned or no CPU layout), so a slot that checked its entry in this submit has nothing left to do.
    if (e && s->cepoch != submit_epoch) {
        if (!e->uploaded || e->checked != submit_epoch) {
            make_fresh_snap(e);
            e->checked = submit_epoch;
        }
        s->cepoch = submit_epoch;
    }
    if (view) *view = has_view ? s->cview : s->v;
    if (has_view) *has_view = view ? s->chas_view : s->has_view;
    if (vk_capture_on && e) vk_capture_texture(&e->pub);   // XC2_CAPTURE: the textures a measured frame samples
    return e ? &e->pub : NULL;
}

// vk_dump: the swizzle selectors of the descriptor registered in slot id; 0 when the slot is empty.
int vk_texture_slot_swz(int id, uint8_t swz[4]) {
    lock();
    SlotPage *p = slot_page(id);
    int ok = p && p->slots && p->slots[id % SLOT_PAGE].used;
    if (ok) {
        const nvn_texdesc *d = &p->slots[id % SLOT_PAGE].t.d;
        swz[0] = (uint8_t)d->swizzle_r, swz[1] = (uint8_t)d->swizzle_g, swz[2] = (uint8_t)d->swizzle_b;
        swz[3] = (uint8_t)d->swizzle_a;
    }
    unlock();
    return ok;
}

uint32_t vk_texture_epoch(void) { return __atomic_load_n(&submit_epoch, __ATOMIC_RELAXED); }

void vk_texture_new_submit(void) {
    lock();
    static int pressure = -1;
    if (pressure < 0) {
        int value = cfg_int("XC2_TEX_VRAM_PRESSURE");
        pressure = value > 0 && value <= 100 ? value : 0;
    }
    if (mem_take_trim(TRIM_TEXTURES)) trim_released();
    else if (pressure) sweep_budget((unsigned)pressure);
    if (!++submit_epoch) submit_epoch = 1;
    static uint64_t log_at;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) / 60;
    static uint64_t eviction_log_at;
    if ((rt_trace & RT_TRACE_PERF) && f != eviction_log_at) {
        eviction_log_at = f;
        report_evictions();
    }
    if ((rt_trace & RT_TRACE_PERF) && f != log_at && tex_alias > 0) {
        log_at = f;
        VkCtx *c = vk_ctx();
        if (c && c->texture_pool) {
            VmaStatistics stats;
            vmaGetPoolStatistics(c->vma, c->texture_pool, &stats);
            rt_log("perf: frame %llu: texture pool %u blocks, %u allocations, %.1f of %.1f MiB used",
                   (unsigned long long)f * 60, stats.blockCount, stats.allocationCount,
                   stats.allocationBytes / 1048576.0, stats.blockBytes / 1048576.0);
        }
        rt_log("perf: frame %llu: texture aliases: content copied %llu, filled from storage %llu, left uninitialised %llu, "
               "stale source %llu refused, %llu copied", (unsigned long long)f * 60, (unsigned long long)n_alias_copied,
               (unsigned long long)n_alias_upload, (unsigned long long)n_alias_uninit, (unsigned long long)n_alias_stale,
               (unsigned long long)n_alias_stale_copied);
        n_alias_copied = n_alias_upload = n_alias_uninit = n_alias_stale = n_alias_stale_copied = 0;
        rt_log("perf: frame %llu: texture re-uploads %llu (%.1f MiB, %.2f ms), after WriteTexels %llu (%.1f MiB, %.2f ms)",
               (unsigned long long)f * 60, (unsigned long long)ru_n, ru_bytes / 1048576.0, ru_ns / 1e6,
               (unsigned long long)ru_wt_n, ru_wt_bytes / 1048576.0, ru_wt_ns / 1e6);
        ru_n = ru_bytes = ru_ns = ru_wt_n = ru_wt_bytes = ru_wt_ns = 0;
        uint64_t ck, calls, untr;
        vk_mem_snap_stats(&ck, &calls, &untr);
        rt_log("perf: frame %llu: binding storage checks %llu (texture %llu), write-watch snapshot queries %llu, untracked %llu",
               (unsigned long long)f * 60, (unsigned long long)ck, (unsigned long long)n_checks, (unsigned long long)calls,
               (unsigned long long)untr);
        n_checks = 0;
    }
    unlock();
}

// ---------------------------------------------------------------- texel reads and writes
typedef struct { unsigned level, layer0; int nz, is3d, bw, bh, bpb; size_t wb, hb, row, img, x0, y0; } Region;

static int region_of(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint64_t row, uint64_t img, Region *g) {
    g->bpb = nvn_fmt_bpb(t->d.format, &g->bw, &g->bh);
    if (!g->bpb || r->width <= 0 || r->height <= 0 || r->depth < 0 || r->xoffset < 0 || r->yoffset < 0 || r->zoffset < 0 ||
        r->xoffset % g->bw || r->yoffset % g->bh)
        return 0;
    g->level = v && v->set_levels ? v->base_level : 0;
    g->layer0 = v && v->set_layers ? v->min_layer : 0;
    g->nz = r->depth ? r->depth : 1;
    g->is3d = t->d.target == NVN_TEXTURE_TARGET_3D;
    g->wb = (size_t)((r->width + g->bw - 1) / g->bw) * (size_t)g->bpb;
    g->hb = (size_t)(r->height + g->bh - 1) / (size_t)g->bh;
    g->row = row ? row : g->wb;
    g->img = img ? img : g->row * g->hb;
    g->x0 = (size_t)(r->xoffset / g->bw) * (size_t)g->bpb;
    g->y0 = (size_t)(r->yoffset / g->bh);
    return 1;
}

// Pool bytes <-> caller rows of the region alone (nvn_texels_box). MacNativeGames' nvn_mtl.m goes through a
// linear copy of the whole level; for a small region of a large texture that cost tens of milliseconds while the guest
// thread held its virtual core and the caller the texture lock (monsters2 replay, frames 765-790).
static int storage_texels(const tex_t *t, const Region *g, const NVNcopyRegion *r, uint8_t *mem, int write) {
    for (int z = 0; z < g->nz; z++) {
        unsigned layer = g->is3d ? 0 : g->layer0 + (unsigned)r->zoffset + (unsigned)z;
        uint32_t slice = g->is3d ? (uint32_t)(r->zoffset + z) : 0;
        if (nvn_texels_box_L(&t->d, &t->L, g->level, layer, (uint32_t)g->x0, (uint32_t)g->y0, slice, (uint32_t)g->wb,
                           (uint32_t)g->hb, t->mem, mem + (size_t)z * g->img, g->row, !write))
            return 0;
    }
    return 1;
}

static int read_aspect(const Tex *e, VkImageAspectFlags *a) {
    if (!e->f.depth && !e->f.stencil) { *a = VK_IMAGE_ASPECT_COLOR_BIT; return 1; }
    switch (e->t.d.format) {   // packed depth-stencil storage has no single-aspect copy
    case 0x31: *a = VK_IMAGE_ASPECT_STENCIL_BIT; return 1;
    case 0x32: case 0x34: *a = VK_IMAGE_ASPECT_DEPTH_BIT; return 1;
    default: return 0;
    }
}

// Image <-> caller rows through staging, recorded into the open upload batch. Begin records the copy (and,
// for writes, fills staging first); readout copies out after the caller flushes the batch. write_back
// begins every level, flushes once and reads out — instead of a staging allocation, submit and fence wait
// per level. The single-call image_texels below is begin + flush(1) + readout, as before.
typedef struct {
    Tex *e;
    Region g;
    NVNcopyRegion r;
    uint8_t *mem;
    int write;
    VkBuffer sb;
    VmaAllocation sa;        // owned staging only (arena=0); arena: its allocation, for invalidate
    uint8_t *stg;
    VkDeviceSize off;        // arena offset (0 for an owned staging buffer)
    size_t slice, ib;
    uint32_t w;
    VkImageAspectFlags aspect;
    int arena;
} IxCtx;

static int image_texels_begin(Tex *e, const Region *gin, const NVNcopyRegion *rin, uint8_t *mem, int write, IxCtx *cx) {
    static volatile int32_t n_astc, n_ds, n_out;
    VkCtx *c = vk_ctx();
    *cx = (IxCtx){.e = e, .g = *gin, .r = *rin, .mem = mem, .write = write};
    const Region *g = &cx->g;
    const NVNcopyRegion *r = &cx->r;
    VkImageAspectFlags aspect;
    if (e->f.astc_bw && !write) {
        log_limited(&n_astc, "ReadTexels of ASTC texture %#llx: the image holds decoded RGBA8; zeros returned",
                    (unsigned long long)e->pub.addr);
        return 0;
    }
    if (!read_aspect(e, &aspect)) {
        log_limited(&n_ds, "texels of packed depth-stencil format %#x are not copied", e->t.d.format);
        return 0;
    }
    if (g->level >= e->pub.levels) return 0;
    uint32_t w = (uint32_t)r->width, h = (uint32_t)r->height;
    // The region comes from the game (ReadTexels, WriteTexels): a copy that leaves the level, its layers or its depth
    // planes, or names a multisampled image, is not a valid Vulkan copy and may take the driver down with it.
    uint64_t planes = g->is3d ? mip(e->pub.depth, g->level) : e->pub.layers;
    uint64_t z0 = (g->is3d ? 0 : g->layer0) + (uint64_t)r->zoffset;
    uint32_t lw = mip(e->pub.width, g->level), lh = mip(e->pub.height, g->level);
    uint64_t x1 = (uint64_t)r->xoffset + w, y1 = (uint64_t)r->yoffset + h;
    if (!e->f.astc_bw && !e->f.expand_rgb && (g->bw > 1 || g->bh > 1)) {
        // An image that is block-compressed in Vulkan too. The game may give whole blocks past the edge of a small
        // level (4x4 texels of a 2x2 one), as the storage path accepts (nvn_texels_box counts blocks); Vulkan takes
        // that copy with its extent cut at the edge. The blocks, and so the rows of the buffer, stay the same.
        uint64_t bx = ((uint64_t)lw + (uint32_t)g->bw - 1) / (uint32_t)g->bw * (uint32_t)g->bw;
        uint64_t by = ((uint64_t)lh + (uint32_t)g->bh - 1) / (uint32_t)g->bh * (uint32_t)g->bh;
        if (x1 > lw && x1 <= bx) w = lw - (uint32_t)r->xoffset, x1 = lw;
        if (y1 > lh && y1 <= by) h = lh - (uint32_t)r->yoffset, y1 = lh;
    }
    if (e->pub.samples > 1 || x1 > lw || y1 > lh || z0 + (uint64_t)g->nz > planes) {
        log_limited(&n_out, "texels %d,%d,%d %ux%ux%d of level %u are outside texture %#llx (%ux%u, %u samples): not copied",
                    r->xoffset, r->yoffset, r->zoffset, w, h, g->nz, g->level, (unsigned long long)e->pub.addr,
                    e->pub.width, e->pub.height, e->pub.samples);
        return 0;
    }
    int rgb = e->f.expand_rgb, astc = e->f.astc_bw != 0, agpu = astc && write && vk_astc_gpu();
    size_t texels = (size_t)w * h, ib = agpu ? 0 : astc ? 4 : rgb ? (size_t)g->bpb / 3 * 4 : 0;
    size_t slice = ib ? texels * ib : g->wb * g->hb;   // agpu: the raw blocks, decoded by vk_astc_record
    cx->slice = slice, cx->ib = ib, cx->w = w, cx->aspect = aspect;
    VkCommandBuffer cb = vk_upload_begin();
    uint8_t *stg = vk_staging_arena(slice * (size_t)g->nz, &cx->sb, &cx->off, &cx->sa);
    cx->arena = stg != NULL;
    if (!stg) {
        cx->off = 0;
        stg = vk_staging(slice * (size_t)g->nz, &cx->sb, &cx->sa);
    }
    cx->stg = stg;
    up_ensure((int)g->nz);
    VkBufferImageCopy *rg = up_rg;
    int tight_owned = 0;
    uint8_t *tight = (astc && !agpu) ? up_tmp_get(g->wb * g->hb, &tight_owned) : NULL;   // one buffer for every slice
    for (int z = 0; z < g->nz; z++) {
        uint8_t *s = stg + slice * (size_t)z;
        const uint8_t *m = mem + (size_t)z * g->img;
        if (write) {
            if (agpu) {
                for (size_t y = 0; y < g->hb; y++) memcpy(s + y * g->wb, m + y * g->row, g->wb);
            } else if (astc) {
                if (!tight) rt_fatal("vk: out of memory for a texel copy");
                for (size_t y = 0; y < g->hb; y++) memcpy(tight + y * g->wb, m + y * g->row, g->wb);
                uint64_t a0 = perf_begin();
                astc_decode_ldr_mt(tight, w, h, e->f.astc_bw, e->f.astc_bh, e->f.astc_srgb, s);
                perf_end(PERF_ASTC, a0);
            } else if (rgb) {
                for (size_t y = 0; y < g->hb; y++) expand_rgb(e->t.d.format, m + y * g->row, s + y * w * ib, w);
            } else {
                for (size_t y = 0; y < g->hb; y++) memcpy(s + y * g->wb, m + y * g->row, g->wb);
            }
        }
        rg[z] = (VkBufferImageCopy){.bufferOffset = slice * (size_t)z,
                                    .imageSubresource = {aspect, g->level, g->is3d ? 0 : g->layer0 + (uint32_t)r->zoffset + (uint32_t)z, 1},
                                    .imageOffset = {r->xoffset, r->yoffset, g->is3d ? r->zoffset + z : 0},
                                    .imageExtent = {w, h, 1}};
    }
    if (tight_owned) free(tight);
    for (int z = 0; z < g->nz; z++) rg[z].bufferOffset += cx->off;   // the copies read from the arena offset
    if (write) {
        if (!cx->arena) vmaFlushAllocation(c->vma, cx->sa, 0, VK_WHOLE_SIZE);   // arena flushes at the batch flush
        barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        int done = 0;
        if (agpu) {
            VkAstcRegion *ar = up_ar;
            for (int z = 0; z < g->nz; z++)
                ar[z] = (VkAstcRegion){.src = slice * (size_t)z + cx->off, .w = w, .h = h, .slices = 1, .level = rg[z].imageSubresource.mipLevel,
                                       .layer = rg[z].imageSubresource.baseArrayLayer, .offset = rg[z].imageOffset};
            uint64_t a0 = perf_begin();
            done = vk_astc_record(cb, cx->sb, slice * (size_t)g->nz, ar, g->nz, e->f.astc_bw, e->f.astc_bh, e->f.astc_srgb,
                                  e->pub.image, aspect, VK_NULL_HANDLE);
            perf_end(PERF_ASTC, a0);
        }
        if (!agpu) vkCmdCopyBufferToImage(cb, cx->sb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)g->nz, rg);
        else if (!done) log_limited(&n_astc, "WriteTexels of ASTC texture %#llx not decoded on the GPU: left as it was",
                                    (unsigned long long)e->pub.addr);
        barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, ALL_RW);
    } else {
        barrier(cb, ALL_RW, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        vkCmdCopyImageToBuffer(cb, e->pub.image, VK_IMAGE_LAYOUT_GENERAL, cx->sb, (uint32_t)g->nz, rg);
        barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                VK_ACCESS_2_HOST_READ_BIT);
    }
    vk_upload_end();
    return 1;
}

// After the batch flushed (vk_upload_flush(1) by the caller): copy a read back out, drop owned staging.
static int image_texels_readout(IxCtx *cx) {
    VkCtx *c = vk_ctx();
    Tex *e = cx->e;
    const Region *g = &cx->g;
    if (!cx->write) {
        if (cx->arena) vmaInvalidateAllocation(c->vma, cx->sa, cx->off, (VkDeviceSize)(cx->slice * (size_t)g->nz));
        else vmaInvalidateAllocation(c->vma, cx->sa, 0, VK_WHOLE_SIZE);
        for (int z = 0; z < g->nz; z++) {
            const uint8_t *s = cx->stg + cx->slice * (size_t)z;
            uint8_t *m = cx->mem + (size_t)z * g->img;
            for (size_t y = 0; y < g->hb; y++) {
                if (e->f.expand_rgb) shrink_rgb(e->t.d.format, s + y * cx->w * cx->ib, m + y * g->row, cx->w);
                else memcpy(m + y * g->row, s + y * g->wb, g->wb);
            }
        }
    }
    if (!cx->arena) vmaDestroyBuffer(c->vma, cx->sb, cx->sa);   // rg is the retained up_rg buffer
    return 1;
}

static int image_texels(Tex *e, const Region *g, const NVNcopyRegion *r, uint8_t *mem, int write) {
    IxCtx cx;
    if (!image_texels_begin(e, g, r, mem, write, &cx)) return 0;
    vk_upload_flush(1);
    return image_texels_readout(&cx);
}

static void zero_rows(const Region *g, uint8_t *dst) {
    for (int z = 0; z < g->nz; z++)
        for (size_t y = 0; y < g->hb; y++) memset(dst + (size_t)z * g->img + y * g->row, 0, g->wb);
}

int vk_texture_read_image(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint8_t *dst, uint64_t row, uint64_t img) {
    Region g;
    if (!t || !region_of(t, v, r, row, img, &g)) return 0;
    lock();
    Tex *e = entry_of(t);
    int ok = 0;
    if (e) {
        make_fresh(e);
        ok = image_texels(e, &g, r, dst, 0);
    }
    unlock();
    if (!ok) zero_rows(&g, dst);
    return ok;
}

// Replay recording (replay_rec.c, rec_arm): the content of every live image that the guest bytes do not hold. That is
// an image the GPU owns (rendered into, or the target of a copy) and an image without CPU storage (not mirrored), whose
// texels came from WriteTexels. fn is called once per level and layer (a 3D level in one call, all its slices), with
// the view and region that select the part and its texels in tight rows; px is NULL when the part cannot be read back
// (a multisampled image, a packed depth-stencil format, ASTC), so the caller can say what the capture lacks. Released
// entries are left out: a capture's frame cannot name them before a new registration replaces them. The texture lock
// is held across the calls, so the images do not change between the parts.
void vk_texture_snapshot(VkTexSnapFn fn, void *ctx) {
    lock();
    for (uint32_t i = 0; i < by_key.cap; i++) {
        Tex *e = by_key.vals[i];
        if (!e || e->released || (!e->pub.gpu_owned && e->pub.mirrored)) continue;
        const nvn_texdesc *d = &e->t.d;
        int linear = nvn_tex_is_linear(d), is3d = d->target == NVN_TEXTURE_TARGET_3D;
        uint32_t levels = linear ? 1 : e->pub.levels, layers = linear || is3d ? 1 : e->pub.layers;
        for (uint32_t lv = 0; lv < levels; lv++)
            for (uint32_t ly = 0; ly < layers; ly++) {
                view_t v = {.set_levels = 1, .set_layers = 1, .base_level = (uint8_t)lv, .min_layer = (uint16_t)ly};
                NVNcopyRegion r = {.width = (int)mip(d->width, lv),
                                   .height = d->target == 0 || d->target == 3 ? 1 : (int)mip(d->height, lv),
                                   .depth = is3d ? (int)mip(d->depth, lv) : 1};
                Region g;
                uint8_t *buf = NULL;
                size_t n = 0;
                if (e->pub.samples <= 1 && region_of(&e->t, &v, &r, 0, 0, &g)) {
                    n = g.img * (size_t)g.nz;
                    buf = malloc(n ? n : 1);
                    if (!buf) rt_fatal("vk: out of memory for an image snapshot of %zu bytes", n);
                    if (!image_texels(e, &g, &r, buf, 0)) free(buf), buf = NULL, n = 0;
                }
                fn(ctx, &e->t, &v, &r, buf, n, e->pub.gpu_owned);
                free(buf);
            }
    }
    unlock();
}

// The replay's side of vk_texture_snapshot (replay.c, RR_IMAGE): the texels go into the image itself, not into the
// texture's storage. With owned set the entry becomes GPU-owned first, as vk_texture_gpu_written leaves it: the storage
// bytes the record holds are older than the image, and an upload from them would replace what is written here.
// Returns 0 when the image cannot take the texels.
int vk_texture_restore(const tex_t *t, const view_t *v, const NVNcopyRegion *r, const uint8_t *src, int owned) {
    Region g;
    if (!t || !t->mem || !region_of(t, v, r, 0, 0, &g)) return 0;
    lock();
    Tex *e = entry_of(t);
    int ok = 0;
    if (e) {
        if (owned && !e->pub.gpu_owned) {
            int queried = make_fresh(e);   // the parts the record could not read keep what the storage holds
            e->pub.gpu_owned = 1;
            if (e->pub.mirrored) mark_gpu_written(e, 0, queried);   // the replay writes the image outside a submission
        }
        ok = image_texels(e, &g, r, (uint8_t *)src, 1);
    }
    unlock();
    return ok;
}

// ReadTexels: the pool bytes are the content of a mirrored texture the GPU has not rendered into; every other texture
// is read back from its image.
void vk_read_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint8_t *dst, uint64_t row, uint64_t img) {
    static volatile int32_t n_bad;
    Region g;
    if (!region_of(t, v, r, row, img, &g)) {
        log_limited(&n_bad, "ReadTexels: invalid region %d,%d,%d %dx%dx%d (format %#x)", r->xoffset, r->yoffset,
                    r->zoffset, r->width, r->height, r->depth, t->d.format);
        return;
    }
    lock();
    Tex *e = entry_of(t);
    int ok = 0;
    if (e && e->pub.mirrored && !e->pub.gpu_owned) ok = storage_texels(t, &g, r, dst, 0);
    else if (e) {
        make_fresh(e);
        ok = image_texels(e, &g, r, dst, 0);
    }
    unlock();
    if (!ok) zero_rows(&g, dst);
}

// WriteTexels: a mirrored texture gets the texels in its pool bytes (and in its image once the GPU owns it); every
// other texture in its image.
void vk_write_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, const uint8_t *src, uint64_t row, uint64_t img) {
    static volatile int32_t n_bad;
    Region g;
    if (!region_of(t, v, r, row, img, &g) || (v && v->set_format && v->format != t->d.format)) {
        log_limited(&n_bad, "WriteTexels: invalid region %d,%d,%d %dx%dx%d or view format (format %#x)", r->xoffset,
                    r->yoffset, r->zoffset, r->width, r->height, r->depth, t->d.format);
        return;
    }
    lock();
    Tex *e = entry_of(t);
    if (e && e->pub.mirrored) {
        if (!storage_texels(t, &g, r, (uint8_t *)src, 1))
            log_limited(&n_bad, "WriteTexels: region outside level %u of texture %#llx", g.level, (unsigned long long)e->pub.addr);
        vk_guest_written((uintptr_t)t->mem, t->L.size);
        if (e->pub.gpu_owned) image_texels(e, &g, r, (uint8_t *)src, 1);
        else if (e->uploaded) e->wt_n++;
    } else if (e) {
        image_texels(e, &g, r, (uint8_t *)src, 1);
    }
    unlock();
}

// ---------------------------------------------------------------- CPU reads of GPU-written storage
// A mirrored texture the GPU rendered into holds its texels in its image only; its storage keeps what the CPU last put
// there. The game may still read that storage with the CPU: XCX moves its generated grass maps between pools with
// memcpy once the GPU is done, and the copy then carried zeros. Such a read writes the image back first.
// The dirty flag is cleared even when a copy fails. Every failure of image_texels is a property of the texture or the
// region (ASTC read back as RGBA8, packed depth-stencil, a region outside the level), not a passing one, so a retry
// would fail the same way and keep the texture stale on every guest read. The failure is logged instead.
static void write_back(Tex *e) {
    const nvn_texdesc *d = &e->t.d;
    int linear = nvn_tex_is_linear(d), is3d = d->target == NVN_TEXTURE_TARGET_3D, ok = 1;
    uint32_t levels = linear ? 1 : e->pub.levels, layers = linear || is3d ? 1 : e->pub.layers;
    // Every level records into one upload batch; one flush serves them all, then each reads out to storage.
    static IxCtx *wb_cx;
    static uint8_t **wb_buf;
    static int wb_cap;
    int ncx = 0;
    for (uint32_t lv = 0; lv < levels; lv++)
        for (uint32_t ly = 0; ly < layers; ly++) {
            view_t v = {.set_levels = 1, .set_layers = 1, .base_level = (uint8_t)lv, .min_layer = (uint16_t)ly};
            NVNcopyRegion r = {.width = (int)mip(d->width, lv),
                               .height = d->target == 0 || d->target == 3 ? 1 : (int)mip(d->height, lv),
                               .depth = is3d ? (int)mip(d->depth, lv) : 1};
            Region g;
            if (!region_of(&e->t, &v, &r, 0, 0, &g)) continue;
            if (ncx == wb_cap) {
                int cap = wb_cap ? wb_cap * 2 : 16;
                IxCtx *nc = realloc(wb_cx, (size_t)cap * sizeof *nc);
                uint8_t **nb = realloc(wb_buf, (size_t)cap * sizeof *nb);
                if (!nc || !nb) rt_fatal("vk: out of memory for a texture write-back");
                wb_cx = nc, wb_buf = nb, wb_cap = cap;
            }
            uint8_t *buf = malloc(g.img * (size_t)g.nz);
            if (!buf) rt_fatal("vk: out of memory for a texture write-back");
            if (!image_texels_begin(e, &g, &r, buf, 0, &wb_cx[ncx])) {
                free(buf);
                ok = 0;
                continue;
            }
            wb_buf[ncx++] = buf;
        }
    if (ncx) vk_upload_flush(1);
    for (int i = 0; i < ncx; i++) {
        image_texels_readout(&wb_cx[i]);
        if (!storage_texels(&e->t, &wb_cx[i].g, &wb_cx[i].r, wb_buf[i], 1)) ok = 0;
        free(wb_buf[i]);
    }
    if (!ok) {
        static volatile int32_t n_fail;
        log_limited(&n_fail, "write-back of GPU-written texture %#llx (format %#x) to its storage failed: CPU reads of "
                    "that storage see texels from before the GPU's render", (unsigned long long)e->pub.addr, d->format);
    }
    e->gpu_dirty = 0;
}

// Mirrored textures overlapping [addr, addr+size) that the GPU wrote since their last write-back.
static int owned_dirty(uint64_t addr, uint64_t size, Tex **hit) {
    int n = 0;
    for (int i = owned_lower(addr > max_owned ? addr - max_owned : 0); i < nowned && owned[i]->pub.addr < addr + size; i++) {
        Tex *e = owned[i];
        if (__atomic_load_n(&e->gpu_dirty, __ATOMIC_RELAXED) && e->pub.addr + e->t.L.size > addr) {
            if (!hit) return 1;
            hit[n++] = e;
        }
    }
    return n;
}

// A storage image may be written by the shaders of the submission being recorded (texture lock held, vk_exec_draw.c
// tex_info). Its storage is not marked GPU-owned: only the write fence for ReadTexels.
void vk_texture_storage_bound_locked(const VkTexImage *img) {
    Tex *e = (Tex *)img;   // pub is the first member
    uint64_t f = vk_exec_recording_fence();
    if (f > e->wr_fence) e->wr_fence = f;
}

uint64_t vk_texture_last_write(const tex_t *t) {
    lock();
    Tex *e = entry_of(t);
    uint64_t f = e ? e->wr_fence : 0;
    unlock();
    return f;
}

size_t vk_texture_texel_span(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint64_t row, uint64_t img) {
    Region g;
    if (!region_of(t, v, r, row, img, &g)) return 0;
    return (size_t)(g.nz - 1) * g.img + (g.hb - 1) * g.row + g.wb;
}

uint64_t vk_texture_stale_refusals(void) {
    lock();
    uint64_t n = n_stale_total;
    unlock();
    return n;
}

int vk_texture_cpu_stale(uint64_t addr, uint64_t size) {
    if (!size || !__atomic_load_n(&nowned, __ATOMIC_ACQUIRE)) return 0;
    plat_mutex_lock_shared(&owned_lock);
    int dirty = owned_dirty(addr, size, NULL);
    plat_mutex_unlock_shared(&owned_lock);
    return dirty;
}

// The newest submission recorded to write a GPU-written mirrored texture overlapping [addr, addr+size); 0: none.
uint64_t vk_texture_dirty_fence(uint64_t addr, uint64_t size) {
    if (!size || !__atomic_load_n(&nowned, __ATOMIC_ACQUIRE)) return 0;
    lock();
    uint64_t f = 0;
    for (int i = owned_lower(addr > max_owned ? addr - max_owned : 0); i < nowned && owned[i]->pub.addr < addr + size; i++) {
        const Tex *e = owned[i];
        if (!e->gpu_dirty || e->pub.addr + e->t.L.size <= addr) continue;
        if (e->gpu_fence > f) f = e->gpu_fence;
        if (e->wr_fence > f) f = e->wr_fence;
    }
    unlock();
    return f;
}

// The image is the newest content only while nothing wrote the storage since the GPU render: XCX finalizes grass maps,
// reuses their storage for new data and memcpys that data on, and writing the old image back first handed the copy
// a stale map or stale resource bytes (wrong textures in the distance). Every hit is checked before any is written
// back, since a write-back is itself a CPU write to storage another hit may share; the hits then go back oldest render
// first, so where two descriptors share storage the newer render wins.
void vk_texture_write_back(uint64_t addr, uint64_t size) {
    lock();
    Tex **hit = malloc(sizeof *hit * (size_t)(nowned + 1));
    if (!hit) rt_fatal("vk: out of memory for a texture write-back");
    int n = owned_dirty(addr, size, hit), k = 0;   // owned[] cannot change while tex_lock is held
    for (int i = 0; i < n; i++) {
        uint32_t now;
        if (storage_rewritten(hit[i], hit[i]->gpu_gen, &now) == 1) hit[i]->gpu_dirty = 0;
        else hit[k++] = hit[i];
    }
    for (int i = 1; i < k; i++)
        for (int j = i; j > 0 && hit[j - 1]->gpu_seq > hit[j]->gpu_seq; j--) {
            Tex *x = hit[j];
            hit[j] = hit[j - 1], hit[j - 1] = x;
        }
    for (int i = 0; i < k; i++) write_back(hit[i]);
    for (int i = 0; i < k; i++) perf_count(PERF_CNT_WB);
    for (int i = k; i < n; i++) perf_count(PERF_CNT_WB_SKIP);
    free(hit);
    unlock();
}

// XCX's grass system renders a 128x128 RGBA8 map of cut and trampled grass into a CPU-cached pool every frame and its
// CPU code reads the pool bytes without nvnMemoryPoolInvalidateMappedRange (cut reactions: blades, insects, the cut
// itself). On the Switch the bytes are there once the frame's fence has passed. So when the
// CPU waits for a fence, mirrored targets up to WB_SMALL bytes rendered by work up to that fence go back to their
// storage, unless the CPU rewrote it since. Larger targets still go back on an invalidate, memcpy or ReadTexels.
int vk_texture_small_dirty(void) { return __atomic_load_n(&small_pending, __ATOMIC_ACQUIRE); }

void vk_texture_write_back_small(uint64_t fence) {
    lock();
    __atomic_store_n(&small_pending, 0, __ATOMIC_RELAXED);
    plat_mutex_lock_shared(&owned_lock);
    int n = 0, later = 0;
    for (int i = 0; i < nowned; i++) n += owned[i]->gpu_dirty && owned[i]->t.L.size <= WB_SMALL;
    Tex **hit = n ? malloc(sizeof *hit * (size_t)n) : NULL;
    if (n && !hit) rt_fatal("vk: out of memory for a texture write-back");
    n = 0;
    for (int i = 0; i < nowned; i++) {
        Tex *e = owned[i];
        if (!e->gpu_dirty || e->t.L.size > WB_SMALL) continue;
        if (e->gpu_fence > fence) later = 1;
        else hit[n++] = e;
    }
    plat_mutex_unlock_shared(&owned_lock);
    if (later) __atomic_store_n(&small_pending, 1, __ATOMIC_RELEASE);
    int k = 0;
    for (int i = 0; i < n; i++) {
        uint32_t now;
        if (storage_rewritten(hit[i], hit[i]->gpu_gen, &now) == 1) hit[i]->gpu_dirty = 0;
        else hit[k++] = hit[i];
    }
    for (int i = 1; i < k; i++)
        for (int j = i; j > 0 && hit[j - 1]->gpu_seq > hit[j]->gpu_seq; j--) {
            Tex *x = hit[j];
            hit[j] = hit[j - 1], hit[j - 1] = x;
        }
    for (int i = 0; i < k; i++) write_back(hit[i]);
    for (int i = 0; i < k; i++) perf_count(PERF_CNT_WB);
    for (int i = k; i < n; i++) perf_count(PERF_CNT_WB_SKIP);
    free(hit);
    unlock();
}

// ---------------------------------------------------------------- samplers (LAS textures.c)
static VkCompareOp compare_op(uint32_t f) {
    switch (f) {
    case NVN_COMPARE_FUNC_NEVER: return VK_COMPARE_OP_NEVER;
    case NVN_COMPARE_FUNC_LESS: return VK_COMPARE_OP_LESS;
    case NVN_COMPARE_FUNC_EQUAL: return VK_COMPARE_OP_EQUAL;
    case NVN_COMPARE_FUNC_LEQUAL: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case NVN_COMPARE_FUNC_GREATER: return VK_COMPARE_OP_GREATER;
    case NVN_COMPARE_FUNC_NOTEQUAL: return VK_COMPARE_OP_NOT_EQUAL;
    case NVN_COMPARE_FUNC_GEQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

static struct { int init, mirror_clamp_edge, minmax, border_no_format; } sf;

static void sampler_features(VkCtx *c) {
    if (sf.init) return;
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .pNext = c->has_custom_border_color ? &cbf : NULL};
    VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    vkGetPhysicalDeviceFeatures2(c->phys, &f2);
    sf.mirror_clamp_edge = f12.samplerMirrorClampToEdge;
    sf.minmax = f12.samplerFilterMinmax;
    sf.border_no_format = c->has_custom_border_color && cbf.customBorderColors && cbf.customBorderColorWithoutFormat;
    sf.init = 1;
}

static VkSampler make_sampler(VkCtx *c, const samp_par *d) {
    sampler_features(c);
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = d->magf == NVN_MAG_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    uint32_t mf = d->minf;
    si.minFilter = mf == 1 || mf == 3 || mf == 5 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = mf == 4 || mf == 5 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    VkSamplerAddressMode modes[3];
    const uint8_t wrap[3] = {d->ws, d->wt, d->wr};
    int border = 0;
    for (int i = 0; i < 3; i++) {
        switch (wrap[i]) {
        case NVN_WRAP_MODE_CLAMP: case NVN_WRAP_MODE_CLAMP_TO_EDGE: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; break;
        case NVN_WRAP_MODE_MIRROR_CLAMP: case NVN_WRAP_MODE_MIRROR_CLAMP_TO_EDGE:
            modes[i] = sf.mirror_clamp_edge ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            break;
        case NVN_WRAP_MODE_MIRROR_CLAMP_TO_BORDER: case NVN_WRAP_MODE_CLAMP_TO_BORDER:
            modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
            border = 1;
            break;
        case NVN_WRAP_MODE_MIRRORED_REPEAT: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; break;
        default: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    }
    si.addressModeU = modes[0], si.addressModeV = modes[1], si.addressModeW = modes[2];
    si.minLod = d->lod_min;
    si.maxLod = d->lod_max > 1000 ? VK_LOD_CLAMP_NONE : d->lod_max;
    if (mf <= NVN_MIN_FILTER_LINEAR) si.maxLod = si.minLod + 0.25f;   // not mipmapped: stay on the base level
    if (si.maxLod < si.minLod) si.maxLod = si.minLod;
    float lim = c->props.limits.maxSamplerLodBias;
    // Test the original material descriptor even when the user turns anisotropy off.
    float aniso = d->aniso, bias = d->lod_bias;   // includes any scene bias from FSR
    if (aniso > 1 && !d->cmp_mode && !d->reduction &&
        si.minFilter == VK_FILTER_LINEAR && si.magFilter == VK_FILTER_LINEAR && mf > NVN_MIN_FILTER_LINEAR) {
        if (material_anisotropy) aniso = (float)material_anisotropy;
        if (material_lod_bias) bias += material_lod_bias;
    }
    si.mipLodBias = fmaxf(-lim, fminf(lim, bias));
    if (aniso > 1) {
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = fminf(aniso, c->props.limits.maxSamplerAnisotropy);
    }
    if (d->cmp_mode) {
        si.compareEnable = VK_TRUE;
        si.compareOp = compare_op(d->cmp_func);
    }
    VkSamplerCustomBorderColorCreateInfoEXT cb = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    VkSamplerReductionModeCreateInfo rm = {.sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO};
    const void **tail = &si.pNext;
    if (border) {
        const float *b = d->border;
        if (b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 0) si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        else if (b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (b[0] == 1 && b[1] == 1 && b[2] == 1 && b[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else if (sf.border_no_format) {
            memcpy(cb.customBorderColor.float32, b, 16);
            si.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
            *tail = &cb;
            tail = &cb.pNext;
        } else si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
    if (d->reduction && sf.minmax && !si.compareEnable) {
        rm.reductionMode = d->reduction == NVN_SAMPLER_REDUCTION_MIN ? VK_SAMPLER_REDUCTION_MODE_MIN : VK_SAMPLER_REDUCTION_MODE_MAX;
        *tail = &rm;
    }
    VkSampler s;
    VkResult r = vkCreateSampler(c->device, &si, NULL, &s);
    if (r != VK_SUCCESS) rt_fatal("vk: vkCreateSampler failed (%d)", (int)r);
    return s;
}

void vk_sampler_register(int id, const samp_par *s) {
    if (id < 0 || id >= (1 << 12)) rt_fatal("vk: sampler slot %d out of range", id);
    lock();
    if (id >= nsslots) {
        int n = nsslots ? nsslots : 256;
        while (n <= id) n *= 2;
        SampSlot *p = realloc(sslots, sizeof *p * (size_t)n);
        if (!p) rt_fatal("vk: out of memory for sampler slots");
        memset(p + nsslots, 0, sizeof *p * (size_t)(n - nsslots));
        sslots = p, nsslots = n;
    }
    sslots[id].p = *s;
    sslots[id].s = sslots[id].sp = VK_NULL_HANDLE;
    sslots[id].used = 1;
    samp_gen++;
    unlock();
}

// Caller holds the lock.
static VkSampler sampler_for(VkCtx *c, const samp_par *s) {
    samp_par k;
    memset(&k, 0, sizeof k);
    k = *s;
    VkSampler v = (VkSampler)nvn_hm_get(&samplers, &k);
    if (!v) {
        v = make_sampler(c, &k);
        nvn_hm_put(&samplers, &k, (void *)v);
    }
    return v;
}

VkSampler vk_sampler_for(const samp_par *s) {
    VkCtx *c = vk_ctx();
    if (!c || !s) return VK_NULL_HANDLE;
    lock();
    VkSampler v = sampler_for(c, s);
    unlock();
    return v;
}

// Samplers live until shutdown, so a slot keeps the one its parameters map to until it is registered again or the bias
// of its kind changes.
VkSampler vk_sampler_by_id_locked(int id) {
    VkCtx *c = vk_ctx();
    if (!c) return VK_NULL_HANDLE;
    VkSampler v = VK_NULL_HANDLE;
    if (id >= 0 && id < nsslots && sslots[id].used) {
        SampSlot *s = &sslots[id];
        if (!s->s) {
            samp_par k = s->p;
            if (k.aniso > 1 && k.minf > NVN_MIN_FILTER_LINEAR) k.lod_bias += scene_bias;
            s->s = sampler_for(c, &k);
        }
        v = s->s;
    }
    return v;
}

// Anisotropy is what tells the materials apart: Vulkan adds a sampler's bias to an explicit level too, so it must stay
// off the reflection cubes, whose level the shaders choose by roughness, and off the blur chains, and those are sampled
// without anisotropy.
void vk_sampler_scene_bias(float bias) {
    lock();
    if (bias != scene_bias) {
        scene_bias = bias;
        for (int i = 0; i < nsslots; i++)
            if (sslots[i].p.aniso > 1) sslots[i].s = VK_NULL_HANDLE;
        __atomic_add_fetch(&samp_gen, 1, __ATOMIC_RELEASE);
    }
    unlock();
}

VkSampler vk_sampler_point_by_id_locked(int id) {
    VkCtx *c = vk_ctx();
    if (!c || id < 0 || id >= nsslots || !sslots[id].used) return VK_NULL_HANDLE;
    SampSlot *s = &sslots[id];
    if (!s->sp) {
        samp_par k = s->p;
        k.magf = NVN_MAG_FILTER_NEAREST;
        k.minf = k.minf == NVN_MIN_FILTER_LINEAR ? NVN_MIN_FILTER_NEAREST :
                 k.minf > NVN_MIN_FILTER_LINEAR ? NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST : k.minf;
        k.aniso = 1;
        s->sp = sampler_for(c, &k);
    }
    return s->sp;
}

VkSampler vk_sampler_by_id(int id) {
    lock();
    VkSampler v = vk_sampler_by_id_locked(id);
    unlock();
    return v;
}

int vk_sampler_params(int id, samp_par *out) {
    lock();
    int ok = id >= 0 && id < nsslots && sslots[id].used;
    if (ok) *out = sslots[id].p;
    unlock();
    return ok;
}

// ---------------------------------------------------------------- statistics and shutdown
void vk_texture_stats(uint64_t *images, uint64_t *uploads, uint64_t *reuploads) {
    lock();
    if (images) *images = by_key.n;
    if (uploads) *uploads = n_uploads;
    if (reuploads) *reuploads = n_reuploads;
    unlock();
}

void vk_texture_census(VkTexCensus *s) {
    VkCtx *c = vk_ctx();
    memset(s, 0, sizeof *s);
    lock();
    for (uint32_t i = 0; i < by_key.cap; i++) {
        const Tex *e = by_key.vals[i];
        if (!e) continue;
        uint64_t bytes = 0;
        if (e->alloc && c) {
            VmaAllocationInfo ai;
            vmaGetAllocationInfo(c->vma, e->alloc, &ai);
            bytes = ai.size;
        }
        if (e->released) s->released++, s->own_released += e->alloc != NULL, s->bytes_released += bytes;
        else s->live++, s->own_live += e->alloc != NULL, s->bytes_live += bytes;
    }
    unlock();
}

void vk_texture_shutdown(void) {
    VkCtx *c = vk_ctx();
    lock();
    Tex **list = malloc(sizeof *list * (size_t)(by_key.n + 1));
    if (!list) rt_fatal("vk: out of memory for a list of textures");
    int n = 0;
    for (uint32_t i = 0; i < by_key.cap; i++)
        if (by_key.vals[i]) list[n++] = by_key.vals[i];
    for (int i = 0; i < n; i++) destroy_tex(list[i]);
    free(list);
    for (uint32_t i = 0; i < samplers.cap; i++)
        if (samplers.vals[i] && c) vkDestroySampler(c->device, (VkSampler)samplers.vals[i], NULL);
    free(by_key.keys), free(by_key.vals), free(by_addr.keys), free(by_addr.vals), free(samplers.keys), free(samplers.vals);
    by_key = (nvn_hmap){.klen = sizeof(TexKey)};
    by_addr = (nvn_hmap){.klen = 8};
    samplers = (nvn_hmap){.klen = sizeof(samp_par)};
    slot_reset();
    free(sslots);
    sslots = NULL, nsslots = 0, nreleased = 0;
    rel_head = rel_tail = NULL;
    if (rt_trace & RT_TRACE_PERF) {
        report_evictions();
        memset(evictions, 0, sizeof evictions);
    }
    unlock();
}

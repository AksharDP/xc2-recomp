// Post-process anti-aliasing of the 3D picture (XC2_AA: off, fxaa, smaa; applies at the next frame), for players who
// turn the game's temporal anti-aliasing off (XC2_GAME_TAA) or want it on top of it.
//
// It runs on the tone-mapped picture at the 3D render size, before the HUD pass stretches it to the output size, so the
// HUD and its text are never filtered. vk_fsr3.c finds that picture (vk_fsr3_note: the resolve's target 4 read by a
// single-target RGBA8 draw, the tone map) and arms the tone map's pass with VK_FSR3_AA; vk_aa_record runs when that
// pass ends. While AMD FSR takes the frame it is not armed: FSR wants the jittered frames as they are, and has an
// anti-aliasing of its own.
//
// Per frame: the drawn rectangle of the tone map's target is copied into an image of ours, the filter reads that and
// writes a second one, which is copied back. The game's target needs no storage usage that way.
// - fxaa: one compute pass (shaders/aa_fxaa.comp), an FXAA-style filter of our own.
// - smaa: SMAA 1x (https://github.com/iryoku/smaa, MIT; shaders/smaa.glsl) in three compute passes: luma edges
//   (aa_smaa_edges.comp), blending weights from SMAA's area and search textures (aa_smaa_weights.comp,
//   smaa_textures.h), and the blend of each pixel with its neighbours (aa_smaa_blend.comp). Its pipelines and the two
//   textures are made the first time it runs; should that fail, FXAA runs in its place.
//
// The images are shared by all frames; each frame's first barrier orders it after the previous frame's use (one queue,
// so the barrier covers earlier submissions).
#include "vk_exec.h"

#include <string.h>

#include "aa_fxaa_spv.h"
#include "aa_smaa_blend_spv.h"
#include "aa_smaa_edges_spv.h"
#include "aa_smaa_weights_spv.h"
#include "cfg.h"
#include "host.h"
#include "smaa_textures.h"

#define FORMAT VK_FORMAT_R8G8B8A8_UNORM   // the tone map's target (vk_fsr3.c PICTURE_FORMAT)

enum { MODE_OFF, MODE_FXAA, MODE_SMAA };

// The pass's images, of the target's size (which the drawn rectangle may not fill): the copy of the picture, the
// filter's output, and for SMAA its edges and blending weights. n: 2 for FXAA, 4 for SMAA. fence: the last submission
// that recorded a use of them (vk_exec_recording_fence).
enum { IMG_IN, IMG_OUT, IMG_EDGES, IMG_WEIGHTS, NIMG };
typedef struct {
    VkImage img[NIMG];
    VmaAllocation alloc[NIMG];
    VkImageView view[NIMG];
    uint32_t w, h, n;
    uint64_t fence;
} Images;

#define RETIRED 4

static struct {
    int tried, ok;
    PFN_vkCmdPushDescriptorSetKHR push;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline fxaa;
    VkSampler sampler;
    // SMAA: smaa_tried/smaa_ok as tried/ok. One descriptor layout for its three passes (bindings 0 picture, 1 edges,
    // 2 area texture, 3 search texture, 4 weights, 5 output; each pass uses some), a nearest sampler for the search
    // texture, the two textures and their staging buffer until the upload's submission is done.
    int smaa_tried, smaa_ok;
    VkDescriptorSetLayout smaa_dsl;
    VkPipelineLayout smaa_layout;
    VkPipeline smaa[3];
    VkSampler point;
    VkImage lut[2];
    VmaAllocation lut_alloc[2];
    VkImageView lut_view[2];
    int lut_ready;
    VkBuffer staging;
    VmaAllocation staging_alloc;
    uint64_t staging_fence;
    Images cur;
    // Sets replaced at a size change. The submission being recorded may already use one (two tone maps of different
    // sizes in one submission), and it is not on the GPU yet, so no wait covers it: a set is destroyed only once its fence
    // is done.
    Images retired[RETIRED];
    int logged;   // the mode last logged
} A;

static int mode(void) {
    const char *v = cfg_value("XC2_AA");
    return !strcmp(v, "fxaa") ? MODE_FXAA : !strcmp(v, "smaa") ? MODE_SMAA : MODE_OFF;
}

int vk_aa_wanted(void) { return mode() != MODE_OFF; }

static VkPipeline compute_pipeline(VkCtx *c, VkPipelineLayout layout, const uint32_t *code, size_t size) {
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
    VkShaderModule m = VK_NULL_HANDLE;
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateShaderModule(c->device, &mi, NULL, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = layout};
    if (vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, NULL, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    vkDestroyShaderModule(c->device, m, NULL);
    return p;
}

static VkSampler make_sampler(VkCtx *c, VkFilter filter) {
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = filter, .minFilter = filter,
                              .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0};
    VkSampler s = VK_NULL_HANDLE;
    return vkCreateSampler(c->device, &si, NULL, &s) == VK_SUCCESS ? s : VK_NULL_HANDLE;
}

static int init(VkCtx *c) {
    A.tried = 1;
    A.push = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(c->device, "vkCmdPushDescriptorSetKHR");
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(c->phys, FORMAT, &fp);
    if (!A.push || !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ||
        !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
        rt_log("vk: anti-aliasing off: the device cannot push descriptors or filter and store RGBA8");
        return 0;
    }
    VkDescriptorSetLayoutBinding b[2] = {
        {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 2, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &A.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreateDescriptorSetLayout(c->device, &dci, NULL, &A.dsl) != VK_SUCCESS ||
        vkCreatePipelineLayout(c->device, &li, NULL, &A.layout) != VK_SUCCESS ||
        !(A.sampler = make_sampler(c, VK_FILTER_LINEAR))) {
        rt_log("vk: anti-aliasing off: its pipeline objects could not be created");
        return 0;
    }
    if (!(A.fxaa = compute_pipeline(c, A.layout, aa_fxaa_spv, sizeof aa_fxaa_spv))) {
        rt_log("vk: anti-aliasing off: its pipeline could not be created");
        return 0;
    }
    return A.ok = 1;
}

// A sampled lookup texture of SMAA's, in TRANSFER_DST layout until smaa_upload
static int make_lut(VkCtx *c, int i, VkFormat format, uint32_t w, uint32_t h) {
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = format,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(c->vma, &ci, &ai, &A.lut[i], &A.lut_alloc[i], NULL) != VK_SUCCESS) {
        A.lut[i] = VK_NULL_HANDLE;
        return 0;
    }
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = A.lut[i],
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    return vkCreateImageView(c->device, &vi, NULL, &A.lut_view[i]) == VK_SUCCESS;
}

static int smaa_init(VkCtx *c) {
    A.smaa_tried = 1;
    VkDescriptorSetLayoutBinding b[6];
    for (int i = 0; i < 6; i++)
        b[i] = (VkDescriptorSetLayoutBinding){
            .binding = (uint32_t)i, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            .descriptorType = i == 5 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 6, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &A.smaa_dsl, .pushConstantRangeCount = 1,
                                     .pPushConstantRanges = &pr};
    if (vkCreateDescriptorSetLayout(c->device, &dci, NULL, &A.smaa_dsl) != VK_SUCCESS ||
        vkCreatePipelineLayout(c->device, &li, NULL, &A.smaa_layout) != VK_SUCCESS ||
        !(A.point = make_sampler(c, VK_FILTER_NEAREST)) ||
        !(A.smaa[0] = compute_pipeline(c, A.smaa_layout, aa_smaa_edges_spv, sizeof aa_smaa_edges_spv)) ||
        !(A.smaa[1] = compute_pipeline(c, A.smaa_layout, aa_smaa_weights_spv, sizeof aa_smaa_weights_spv)) ||
        !(A.smaa[2] = compute_pipeline(c, A.smaa_layout, aa_smaa_blend_spv, sizeof aa_smaa_blend_spv)) ||
        !make_lut(c, 0, VK_FORMAT_R8G8_UNORM, SMAA_AREA_WIDTH, SMAA_AREA_HEIGHT) ||
        !make_lut(c, 1, VK_FORMAT_R8_UNORM, SMAA_SEARCH_WIDTH, SMAA_SEARCH_HEIGHT)) {
        rt_log("vk: SMAA could not be set up; FXAA runs in its place");
        return 0;
    }
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sizeof smaa_area + sizeof smaa_search,
                             .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                           VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info = {0};
    if (vmaCreateBuffer(c->vma, &bi, &ai, &A.staging, &A.staging_alloc, &info) != VK_SUCCESS || !info.pMappedData) {
        if (A.staging) vmaDestroyBuffer(c->vma, A.staging, A.staging_alloc);
        A.staging = VK_NULL_HANDLE;
        rt_log("vk: SMAA could not be set up; FXAA runs in its place");
        return 0;
    }
    memcpy(info.pMappedData, smaa_area, sizeof smaa_area);   // little-endian words: the upstream bytes in order
    memcpy((char *)info.pMappedData + sizeof smaa_area, smaa_search, sizeof smaa_search);
    vmaFlushAllocation(c->vma, A.staging_alloc, 0, VK_WHOLE_SIZE);
    return A.smaa_ok = 1;
}

static void free_set(VkCtx *c, Images *s) {
    for (int i = 0; i < NIMG; i++) {
        if (s->view[i]) vkDestroyImageView(c->device, s->view[i], NULL);
        if (s->img[i]) vmaDestroyImage(c->vma, s->img[i], s->alloc[i]);
    }
    memset(s, 0, sizeof *s);
}

// Destroys the retired sets, and SMAA's staging buffer, whose last submission is done
static void collect(VkCtx *c) {
    uint64_t done = vk_sync_fence_done();
    for (int i = 0; i < RETIRED; i++)
        if (A.retired[i].img[0] && A.retired[i].fence <= done) free_set(c, &A.retired[i]);
    if (A.staging && A.lut_ready && A.staging_fence <= done) {
        vmaDestroyBuffer(c->vma, A.staging, A.staging_alloc);
        A.staging = VK_NULL_HANDLE;
    }
}

static int make_set(VkCtx *c, Images *s, uint32_t w, uint32_t h, uint32_t n) {
    static const VkImageUsageFlags usage[NIMG] = {
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
    memset(s, 0, sizeof *s);
    for (uint32_t i = 0; i < n; i++) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = FORMAT, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage[i]};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(c->vma, &ci, &ai, &s->img[i], &s->alloc[i], NULL) != VK_SUCCESS) {
            s->img[i] = VK_NULL_HANDLE;
            free_set(c, s);
            return 0;
        }
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = s->img[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = FORMAT,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (vkCreateImageView(c->device, &vi, NULL, &s->view[i]) != VK_SUCCESS) {
            s->view[i] = VK_NULL_HANDLE;
            free_set(c, s);
            return 0;
        }
    }
    s->w = w;
    s->h = h;
    s->n = n;
    return 1;
}

// A.cur of size w x h with n images; 0 when it cannot be had now
static int ensure_images(VkCtx *c, uint32_t w, uint32_t h, uint32_t n) {
    collect(c);
    if (A.cur.img[0] && A.cur.w == w && A.cur.h == h && A.cur.n == n) return 1;
    if (A.cur.img[0]) {   // a new size or mode: the old set goes to the retired ones, which wait for its last submission
        int slot = -1;
        for (int i = 0; i < RETIRED && slot < 0; i++)
            if (!A.retired[i].img[0]) slot = i;
        if (slot < 0) return 0;   // sizes changing faster than submissions finish: this pass is left out
        A.retired[slot] = A.cur;
        memset(&A.cur, 0, sizeof A.cur);
    }
    return make_set(c, &A.cur, w, h, n);
}

static void memory_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &d);
}

static void image_layout(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0,
                                                    VK_REMAINING_ARRAY_LAYERS}};   // whole images, as vk_exec.c moves them
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                          .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &d);
}

// SMAA's two lookup textures from the staging buffer, once, in the command buffer of their first use
static void smaa_upload(VkCommandBuffer cb) {
    VkBufferImageCopy r[2] = {
        {.bufferOffset = 0, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
         .imageExtent = {SMAA_AREA_WIDTH, SMAA_AREA_HEIGHT, 1}},
        {.bufferOffset = sizeof smaa_area, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
         .imageExtent = {SMAA_SEARCH_WIDTH, SMAA_SEARCH_HEIGHT, 1}}};
    for (int i = 0; i < 2; i++) {
        image_layout(cb, A.lut[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyBufferToImage(cb, A.staging, A.lut[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r[i]);
        image_layout(cb, A.lut[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    uint64_t f = vk_exec_recording_fence();
    A.staging_fence = f ? f : UINT64_MAX;
    A.lut_ready = 1;
}

static VkWriteDescriptorSet sampled(uint32_t binding, const VkDescriptorImageInfo *ii) {
    return (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = binding,
                                  .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                  .pImageInfo = ii};
}

static VkWriteDescriptorSet storage(uint32_t binding, const VkDescriptorImageInfo *ii) {
    return (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = binding,
                                  .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                  .pImageInfo = ii};
}

// FXAA from IMG_IN (shader read) into IMG_OUT (general)
static void record_fxaa(VkCommandBuffer cb, const Images *s, uint32_t rw, uint32_t rh) {
    VkDescriptorImageInfo ii = {A.sampler, s->view[IMG_IN], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                          oi = {VK_NULL_HANDLE, s->view[IMG_OUT], VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[2] = {sampled(0, &ii), storage(1, &oi)};
    struct { int32_t w, h; float tx, ty; } pc = {(int32_t)rw, (int32_t)rh, 1.0f / (float)s->w, 1.0f / (float)s->h};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, A.fxaa);
    rec_push(A.push, cb, VK_PIPELINE_BIND_POINT_COMPUTE, A.layout, 0, 2, w);
    vkCmdPushConstants(cb, A.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cb, (rw + 7) / 8, (rh + 7) / 8, 1);
}

// SMAA's three passes from IMG_IN (shader read) into IMG_OUT, through IMG_EDGES and IMG_WEIGHTS (all three general).
// The first two run over the whole image so that their output outside the drawn rectangle is no edge and no weight
// (shaders/aa_smaa_edges.comp); the images start each frame undefined.
static void record_smaa(VkCommandBuffer cb, const Images *s, uint32_t rw, uint32_t rh) {
    VkDescriptorImageInfo in = {A.sampler, s->view[IMG_IN], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                          edges_w = {VK_NULL_HANDLE, s->view[IMG_EDGES], VK_IMAGE_LAYOUT_GENERAL},
                          edges_r = {A.sampler, s->view[IMG_EDGES], VK_IMAGE_LAYOUT_GENERAL},
                          area = {A.sampler, A.lut_view[0], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                          search = {A.point, A.lut_view[1], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                          weights_w = {VK_NULL_HANDLE, s->view[IMG_WEIGHTS], VK_IMAGE_LAYOUT_GENERAL},
                          weights_r = {A.sampler, s->view[IMG_WEIGHTS], VK_IMAGE_LAYOUT_GENERAL},
                          out = {VK_NULL_HANDLE, s->view[IMG_OUT], VK_IMAGE_LAYOUT_GENERAL};
    struct { float metrics[4]; int32_t w, h, pad[2]; } pc = {
        {1.0f / (float)s->w, 1.0f / (float)s->h, (float)s->w, (float)s->h}, (int32_t)rw, (int32_t)rh, {0, 0}};
    VkWriteDescriptorSet edges[2] = {sampled(0, &in), storage(5, &edges_w)};
    VkWriteDescriptorSet weights[4] = {sampled(1, &edges_r), sampled(2, &area), sampled(3, &search),
                                       storage(5, &weights_w)};
    VkWriteDescriptorSet blend[3] = {sampled(0, &in), sampled(4, &weights_r), storage(5, &out)};
    struct { VkWriteDescriptorSet *w; uint32_t n, gw, gh; } pass[3] = {
        {edges, 2, s->w, s->h}, {weights, 4, s->w, s->h}, {blend, 3, rw, rh}};
    for (int i = 0; i < 3; i++) {
        if (i) memory_barrier(cb);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, A.smaa[i]);
        rec_push(A.push, cb, VK_PIPELINE_BIND_POINT_COMPUTE, A.smaa_layout, 0, pass[i].n, pass[i].w);
        vkCmdPushConstants(cb, A.smaa_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
        vkCmdDispatch(cb, (pass[i].gw + 7) / 8, (pass[i].gh + 7) / 8, 1);
    }
}

int vk_aa_record(VkExec *ex, uint32_t rw, uint32_t rh) {
    const VkExecTarget *t = &ex->color[0];
    if (!t->image || !t->img || t->samples > 1 || t->is3d || rw > t->width || rh > t->height ||
        (t->img->usage & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) !=
            (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return 0;
    VkCtx *c = vk_ctx();
    if (!A.tried) init(c);
    if (!A.ok) return 0;
    int m = mode();
    if (m == MODE_OFF) return 0;
    if (m == MODE_SMAA && !A.smaa_tried) smaa_init(c);
    if (m == MODE_SMAA && !A.smaa_ok) m = MODE_FXAA;
    if (!ensure_images(c, t->width, t->height, m == MODE_SMAA ? NIMG : 2)) return 0;
    // Its last user, for the retirement at a size change. A pass end is always recorded into a submission; should it not
    // be, the set is never treated as done and goes only at vk_aa_release.
    uint64_t f = vk_exec_recording_fence();
    A.cur.fence = f ? f : UINT64_MAX;
    const Images *s = &A.cur;
    if (A.logged != m) {
        A.logged = m;
        rt_log("vk: %s on the 3D picture, %ux%u of %ux%u", m == MODE_SMAA ? "SMAA" : "FXAA", rw, rh, t->width,
               t->height);
    }
    // In the field the tone map's target is an image the game also samples while it is attached (VkTexImage.fb_learned),
    // so it is in the feedback-loop layout (vk_exec.c pass_learned, ex->fbl_img), where a copy cannot take it. It leaves
    // that layout for the copies and returns to it after them: vk_exec.c keeps track of which images are in it, and a pass
    // end that resumes its pass (vk_exec_snap_copy) relies on that.
    int in_fbl = 0;
    for (int i = 0; i < ex->nfbl; i++) in_fbl |= ex->fbl_img[i] == t->image;
    VkCommandBuffer cb = ex->cb;
    if (in_fbl)
        image_layout(cb, t->image, VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT, VK_IMAGE_LAYOUT_GENERAL);
    if (m == MODE_SMAA && !A.lut_ready) smaa_upload(cb);
    VkImageCopy in = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, t->level, t->base_layer, 1},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {rw, rh, 1}};
    VkImageCopy back = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, t->level, t->base_layer, 1},
                        .extent = {rw, rh, 1}};
    memory_barrier(cb);
    image_layout(cb, s->img[IMG_IN], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    for (uint32_t i = IMG_OUT; i < s->n; i++)
        image_layout(cb, s->img[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    vkCmdCopyImage(cb, t->image, VK_IMAGE_LAYOUT_GENERAL, s->img[IMG_IN], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &in);
    image_layout(cb, s->img[IMG_IN], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (m == MODE_SMAA) record_smaa(cb, s, rw, rh);
    else record_fxaa(cb, s, rw, rh);
    memory_barrier(cb);
    vkCmdCopyImage(cb, s->img[IMG_OUT], VK_IMAGE_LAYOUT_GENERAL, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &back);
    if (in_fbl) image_layout(cb, t->image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT);
    else memory_barrier(cb);
    ex->recorded += m == MODE_SMAA ? 30 : 10;
    return 1;
}

void vk_aa_release(void) {
    VkCtx *c = vk_ctx();
    if (!c || !A.tried) return;
    free_set(c, &A.cur);   // the device is idle here (gfx_present.c), so everything can go
    for (int i = 0; i < RETIRED; i++) free_set(c, &A.retired[i]);
    if (A.staging) vmaDestroyBuffer(c->vma, A.staging, A.staging_alloc);
    for (int i = 0; i < 2; i++) {
        if (A.lut_view[i]) vkDestroyImageView(c->device, A.lut_view[i], NULL);
        if (A.lut[i]) vmaDestroyImage(c->vma, A.lut[i], A.lut_alloc[i]);
    }
    for (int i = 0; i < 3; i++)
        if (A.smaa[i]) vkDestroyPipeline(c->device, A.smaa[i], NULL);
    if (A.point) vkDestroySampler(c->device, A.point, NULL);
    if (A.smaa_layout) vkDestroyPipelineLayout(c->device, A.smaa_layout, NULL);
    if (A.smaa_dsl) vkDestroyDescriptorSetLayout(c->device, A.smaa_dsl, NULL);
    if (A.fxaa) vkDestroyPipeline(c->device, A.fxaa, NULL);
    if (A.sampler) vkDestroySampler(c->device, A.sampler, NULL);
    if (A.layout) vkDestroyPipelineLayout(c->device, A.layout, NULL);
    if (A.dsl) vkDestroyDescriptorSetLayout(c->device, A.dsl, NULL);
    memset(&A, 0, sizeof A);
}

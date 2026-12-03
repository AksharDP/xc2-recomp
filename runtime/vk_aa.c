// Post-process anti-aliasing of the 3D picture (XC2_AA: off, fxaa; applies at the next frame), for players who turn the
// game's temporal anti-aliasing off (XC2_GAME_TAA) or want it on top of it.
//
// It runs on the tone-mapped picture at the 3D render size, before the HUD pass stretches it to the output size, so the
// HUD and its text are never filtered. vk_fsr3.c finds that picture (vk_fsr3_note: the resolve's target 4 read by a
// single-target RGBA8 draw, the tone map) and arms the tone map's pass with VK_FSR3_AA; vk_aa_record runs when that
// pass ends. While AMD FSR takes the frame it is not armed: FSR wants the jittered frames as they are, and has an
// anti-aliasing of its own.
//
// Per frame: the drawn rectangle of the tone map's target is copied into an image of ours, the filter
// (shaders/aa_fxaa.comp) reads that and writes a second one, which is copied back. The game's target needs no storage
// usage that way. Cost: one compute pass and two copies at the render size.
//
// The two images are shared by all frames; each frame's first barrier orders it after the previous frame's use (one
// queue, so the barrier covers earlier submissions).
#include "vk_exec.h"

#include <string.h>

#include "aa_fxaa_spv.h"
#include "cfg.h"
#include "host.h"

#define FORMAT VK_FORMAT_R8G8B8A8_UNORM   // the tone map's target (vk_fsr3.c PICTURE_FORMAT)

static struct {
    int tried, ok;
    PFN_vkCmdPushDescriptorSetKHR push;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline fxaa;
    VkSampler sampler;
    VkImage img[2];                // the copy of the picture, the filter's output
    VmaAllocation alloc[2];
    VkImageView view[2];
    uint32_t w, h;                 // their size: the target's, which the drawn rectangle may not fill
    int logged;
} A;

int vk_aa_wanted(void) { return !strcmp(cfg_value("XC2_AA"), "fxaa"); }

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
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR,
                              .minFilter = VK_FILTER_LINEAR, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0};
    if (vkCreateDescriptorSetLayout(c->device, &dci, NULL, &A.dsl) != VK_SUCCESS ||
        vkCreatePipelineLayout(c->device, &li, NULL, &A.layout) != VK_SUCCESS ||
        vkCreateSampler(c->device, &si, NULL, &A.sampler) != VK_SUCCESS) {
        rt_log("vk: anti-aliasing off: its pipeline objects could not be created");
        return 0;
    }
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof aa_fxaa_spv,
                                   .pCode = aa_fxaa_spv};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(c->device, &mi, NULL, &m) == VK_SUCCESS) {
        VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                          .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                    .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                          .layout = A.layout};
        if (vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, NULL, &A.fxaa) != VK_SUCCESS)
            A.fxaa = VK_NULL_HANDLE;
        vkDestroyShaderModule(c->device, m, NULL);
    }
    if (!A.fxaa) {
        rt_log("vk: anti-aliasing off: its pipeline could not be created");
        return 0;
    }
    return A.ok = 1;
}

static void free_images(VkCtx *c) {
    for (int i = 0; i < 2; i++) {
        if (A.view[i]) vkDestroyImageView(c->device, A.view[i], NULL);
        if (A.img[i]) vmaDestroyImage(c->vma, A.img[i], A.alloc[i]);
        A.view[i] = VK_NULL_HANDLE;
        A.img[i] = VK_NULL_HANDLE;
    }
    A.w = A.h = 0;
}

static int ensure_images(VkCtx *c, uint32_t w, uint32_t h) {
    if (A.img[0] && A.w == w && A.h == h) return 1;
    // A new output size: earlier frames may still use the old images. vkDeviceWaitIdle needs every queue externally
    // synchronized, so it holds the queue lock like a submission (as vk_fsr.c ensure_images).
    if (A.img[0]) {
        vk_queue_lock();
        vkDeviceWaitIdle(c->device);
        vk_queue_unlock();
    }
    free_images(c);
    static const VkImageUsageFlags usage[2] = {VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                               VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    for (int i = 0; i < 2; i++) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = FORMAT, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage[i]};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(c->vma, &ci, &ai, &A.img[i], &A.alloc[i], NULL) != VK_SUCCESS) {
            A.img[i] = VK_NULL_HANDLE;
            free_images(c);
            return 0;
        }
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = A.img[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = FORMAT,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (vkCreateImageView(c->device, &vi, NULL, &A.view[i]) != VK_SUCCESS) {
            A.view[i] = VK_NULL_HANDLE;
            free_images(c);
            return 0;
        }
    }
    A.w = w;
    A.h = h;
    return 1;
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

int vk_aa_record(VkExec *ex, uint32_t rw, uint32_t rh) {
    const VkExecTarget *t = &ex->color[0];
    if (!t->image || !t->img || t->samples > 1 || t->is3d || rw > t->width || rh > t->height ||
        (t->img->usage & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) !=
            (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return 0;
    VkCtx *c = vk_ctx();
    if (!A.tried) init(c);
    if (!A.ok) return 0;
    if (!ensure_images(c, t->width, t->height)) {
        if (!A.logged) rt_log("vk: anti-aliasing skipped: its images could not be created");
        A.logged = 1;
        return 0;
    }
    if (!A.logged) {
        A.logged = 1;
        rt_log("vk: FXAA on the 3D picture, %ux%u of %ux%u", rw, rh, t->width, t->height);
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
    VkImageCopy in = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, t->level, t->base_layer, 1},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {rw, rh, 1}};
    VkImageCopy back = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, t->level, t->base_layer, 1},
                        .extent = {rw, rh, 1}};
    memory_barrier(cb);
    image_layout(cb, A.img[0], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    image_layout(cb, A.img[1], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    vkCmdCopyImage(cb, t->image, VK_IMAGE_LAYOUT_GENERAL, A.img[0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &in);
    image_layout(cb, A.img[0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VkDescriptorImageInfo ii = {A.sampler, A.view[0], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                          oi = {VK_NULL_HANDLE, A.view[1], VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &oi}};
    struct { int32_t w, h; float tx, ty; } pc = {(int32_t)rw, (int32_t)rh, 1.0f / (float)A.w, 1.0f / (float)A.h};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, A.fxaa);
    rec_push(A.push, cb, VK_PIPELINE_BIND_POINT_COMPUTE, A.layout, 0, 2, w);
    vkCmdPushConstants(cb, A.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cb, (rw + 7) / 8, (rh + 7) / 8, 1);
    memory_barrier(cb);
    vkCmdCopyImage(cb, A.img[1], VK_IMAGE_LAYOUT_GENERAL, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &back);
    if (in_fbl) image_layout(cb, t->image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT);
    else memory_barrier(cb);
    ex->recorded += 10;
    return 1;
}

void vk_aa_release(void) {
    VkCtx *c = vk_ctx();
    if (!c || !A.tried) return;
    free_images(c);
    if (A.fxaa) vkDestroyPipeline(c->device, A.fxaa, NULL);
    if (A.sampler) vkDestroySampler(c->device, A.sampler, NULL);
    if (A.layout) vkDestroyPipelineLayout(c->device, A.layout, NULL);
    if (A.dsl) vkDestroyDescriptorSetLayout(c->device, A.dsl, NULL);
    memset(&A, 0, sizeof A);
}

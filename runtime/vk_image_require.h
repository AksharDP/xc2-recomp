// Query an ordinary, non-disjoint image without allocating or binding its memory.
#pragma once
#include <vulkan/vulkan.h>

// Uses core Vulkan 1.0 operations. On creation failure, requirements is unchanged.
VkResult vk_image_requirements(VkDevice device, const VkImageCreateInfo *info, VkMemoryRequirements *requirements);

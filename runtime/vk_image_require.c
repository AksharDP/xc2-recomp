#include "vk_image_require.h"

VkResult vk_image_requirements(VkDevice device, const VkImageCreateInfo *info, VkMemoryRequirements *requirements) {
    VkImage image = VK_NULL_HANDLE;
    VkResult result = vkCreateImage(device, info, NULL, &image);
    if (result != VK_SUCCESS) return result;
    vkGetImageMemoryRequirements(device, image, requirements);
    vkDestroyImage(device, image, NULL);
    return VK_SUCCESS;
}

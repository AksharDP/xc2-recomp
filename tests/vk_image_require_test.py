"""Check the production image-requirements query using only a mock Vulkan device."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

FIXTURE = r'''
#include <assert.h>
#include <stdint.h>
#include "vk_image_require.h"

static const VkDevice device = (VkDevice)(uintptr_t)0x5678;
static const VkImage image = (VkImage)(uintptr_t)0x1234;
static const VkImageCreateInfo *expected_info;
static VkMemoryRequirements *expected_output;
static int step, fail, write_on_failure;

VKAPI_ATTR VkResult VKAPI_CALL vkCreateImage(VkDevice d, const VkImageCreateInfo *info,
                                            const VkAllocationCallbacks *allocator, VkImage *out) {
    assert(step++ == 0);
    assert(d == device && info == expected_info && allocator == NULL);
    assert(*out == VK_NULL_HANDLE);
    if (fail) {
        // Even a failing mock that writes a value must not cause a query or destruction.
        if (write_on_failure) *out = image;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    *out = image;
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL vkGetImageMemoryRequirements(VkDevice d, VkImage i, VkMemoryRequirements *out) {
    assert(step++ == 1);
    assert(d == device && i == image && out == expected_output);
    *out = (VkMemoryRequirements){.size = 0x123000, .alignment = 0x10000, .memoryTypeBits = 0x42};
}
VKAPI_ATTR void VKAPI_CALL vkDestroyImage(VkDevice d, VkImage i, const VkAllocationCallbacks *allocator) {
    assert(step++ == 2);
    assert(d == device && i == image && allocator == NULL);
}
int main(void) {
    VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {256, 256, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
    expected_info = &info;
    VkMemoryRequirements requirements = {0};
    expected_output = &requirements;
    assert(vk_image_requirements(device, &info, &requirements) == VK_SUCCESS);
    assert(step == 3);
    assert(requirements.size == 0x123000 && requirements.alignment == 0x10000 && requirements.memoryTypeBits == 0x42);

    for (write_on_failure = 0; write_on_failure < 2; write_on_failure++) {
        fail = 1;
        step = 0;
        requirements = (VkMemoryRequirements){.size = 3, .alignment = 5, .memoryTypeBits = 7};
        assert(vk_image_requirements(device, &info, &requirements) == VK_ERROR_OUT_OF_HOST_MEMORY);
        assert(step == 1);
        assert(requirements.size == 3 && requirements.alignment == 5 && requirements.memoryTypeBits == 7);
    }
    return 0;
}
'''


class ImageRequirementsTest(unittest.TestCase):
    def test_unbound_image_query_and_creation_failure(self):
        def missing(message):
            if os.environ.get('XC2_TEST_REQUIRE_DEPS') == '1':
                self.fail(message)
            self.skipTest(message)

        default = 'C:/msys64/ucrt64/bin/clang.exe' if os.name == 'nt' else 'clang'
        cc = shutil.which(os.environ.get('CC', default))
        if not cc:
            missing('Clang required')
        include_env = os.environ.get('VULKAN_INCLUDE_DIR')
        includes = ([Path(include_env)] if include_env else []) + [Path(cc).parent.parent / 'include', Path('/usr/include')]
        vulkan = next((path for path in includes if (path / 'vulkan/vulkan.h').is_file()), None)
        if vulkan is None:
            missing('Vulkan headers required')
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 'fixture.c'
            exe = Path(tmp) / ('fixture.exe' if os.name == 'nt' else 'fixture')
            src.write_text(FIXTURE, encoding='utf-8')
            # No Vulkan library is linked. Only the three core 1.0 operations mocked
            # above can satisfy this production helper's Vulkan dependencies.
            built = subprocess.run([cc, '-std=c17', '-O2', '-Wall', '-Wextra', '-Werror',
                                    '-I', str(ROOT / 'runtime'), '-I', str(vulkan),
                                    str(src), str(ROOT / 'runtime/vk_image_require.c'), '-o', str(exe)],
                                   capture_output=True, text=True, timeout=60)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == '__main__':
    unittest.main()

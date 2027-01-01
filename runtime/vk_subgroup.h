// Stage checks for the translator's SPIR-V. The device must still support the declared
// capabilities. VUID-RuntimeSpirv-None-06343 separately restricts actual group operations.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>

static inline int vk_subgroup_stage_ok(VkShaderStageFlags supported, VkShaderStageFlagBits stage,
                                       const uint32_t *w, uint64_t words) {
    if (supported & stage) return 1;
    if (!w || words < 5 || w[0] != 0x07230203) return 0;
    for (uint64_t i = 5; i < words;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || n > words - i) return 0;
        // Group, GroupNonUniform and the legacy KHR ballot and vote operations.
        if ((op >= 261 && op <= 271) || (op >= 333 && op <= 366) ||
            op == 4421 || op == 4422 || (op >= 4428 && op <= 4432) || op == 5110 || op == 5111)
            return 0;
        // OpDecorate or OpMemberDecorate with a subgroup BuiltIn, including lane masks.
        if (op == 71 || op == 72) {
            uint32_t d = op == 71 ? 2 : 3;
            if (n <= d) return 0;
            if (w[i + d] == 11) {
                if (n <= d + 1) return 0;
                uint32_t id = w[i + d + 1];
                if ((id >= 36 && id <= 41) || (id >= 4416 && id <= 4420)) return 0;
            }
        }
        i += n;
    }
    return 1;
}

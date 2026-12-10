// Shader-pair interpolation repair. No Vulkan dependency, so synthetic SPIR-V can exercise the pass.
#pragma once
#include <stddef.h>
#include <stdint.h>

// Shared with vk_exec_draw.c; appended after the translator's support-buffer fields.
#define VK_VARYING_VIEWPORT_OFFSET 1408u
#define VK_VARYING_SUPPORT_BYTES 1424u

// Rebuild smooth fragment inputs from the original triangle, before host clipping loses precision.
// Returns the number of repaired inputs, 0 when the pair cannot be transformed safely, or -1 when memory ran out (a
// later call may succeed, so the caller does not keep that answer). Successful outputs are malloc-owned. Failure
// leaves both outputs NULL and the inputs untouched.
// vertex_components and fragment_components are the device's maxVertexOutputComponents and maxFragmentInputComponents:
// the pass declines a pair whose stages would exceed them with the repair's additions.
int vk_varying_rewrite(const uint32_t *vs, size_t vn, const uint32_t *fs, size_t fn,
                       unsigned vertex_components, unsigned fragment_components,
                       uint32_t **vout, size_t *vwords, uint32_t **fout, size_t *fwords);

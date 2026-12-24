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
// The fragment stage reads the three vertices' values as PerVertexKHR inputs (SPV_KHR_fragment_shader_barycentric).
int vk_varying_rewrite(const uint32_t *vs, size_t vn, const uint32_t *fs, size_t fn,
                       unsigned vertex_components, unsigned fragment_components,
                       uint32_t **vout, size_t *vwords, uint32_t **fout, size_t *fwords);

// The device limits a geometry-mode rewrite checks its stages against: maxVertexOutputComponents,
// maxFragmentInputComponents, maxGeometryInputComponents, maxGeometryOutputComponents and
// maxGeometryTotalOutputComponents.
typedef struct { unsigned vertex_out, fragment_in, geometry_in, geometry_out, geometry_total; } VkVaryingLimits;

// The same repair for a GPU without fragment shader barycentrics: a generated geometry stage (gout) hands the
// fragment stage the three vertices' values as flat arrays. The pipeline then has three stages, vout, gout and fout.
// Besides what vk_varying_rewrite declines, it declines a pair whose vertex stage writes clip or cull distances, the
// layer or the viewport index, or whose fragment stage reads a built-in or an input the geometry stage cannot pass
// (a flat or integer input it leaves alone among them: the stage cannot tell which vertex provoked the triangle), or
// whose stages would exceed the geometry stage's component or location limits.
// Returns as vk_varying_rewrite; all three outputs are malloc-owned, and all three are NULL on failure.
int vk_varying_rewrite_geometry(const uint32_t *vs, size_t vn, const uint32_t *fs, size_t fn, const VkVaryingLimits *limits,
                                uint32_t **vout, size_t *vwords, uint32_t **gout, size_t *gwords,
                                uint32_t **fout, size_t *fwords);

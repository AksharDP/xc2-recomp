// Private to vk_fsr3.c. One fixed-size mesh shared by successive frames on the graphics queue.
// A bottom-level structure holds the camera-space triangles. The top level has one identity instance.
#include "rtao_mesh_spv.h"
#include "rtao_trace_spv.h"

enum { AO_X = 192, AO_Y = 108 };
enum { AO_VERTICES, AO_INSTANCE, AO_BOTTOM, AO_TOP, AO_SCRATCH, AO_COUNT };
typedef struct {
    VkBuffer buffer;
    VmaAllocation allocation;
    VkDeviceAddress address;
} AoBuffer;
typedef struct {
    int32_t w, h, grid_x, grid_y;
    float near_z, far_z, tan_half;
    uint32_t effects;
    float jitter[2];
} AoCamera;
_Static_assert(offsetof(AoCamera, jitter) == 32 && sizeof(AoCamera) == 40, "rtao.glsl camera layout");

static struct {
    int state;
    AoBuffer buffers[AO_COUNT];
    VkAccelerationStructureKHR structures[2];
    VkAccelerationStructureGeometryKHR geometry[2];
    VkAccelerationStructureBuildGeometryInfoKHR build[2];
    VkAccelerationStructureBuildRangeInfoKHR ranges[2];
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline mesh, trace;
    PFN_vkCreateAccelerationStructureKHR create;
    PFN_vkDestroyAccelerationStructureKHR destroy;
    PFN_vkGetAccelerationStructureBuildSizesKHR sizes;
    PFN_vkGetAccelerationStructureDeviceAddressKHR address;
    PFN_vkCmdBuildAccelerationStructuresKHR record;
} ao;

static void rtao_release(VkCtx *c) {
    if (ao.mesh) vkDestroyPipeline(c->device, ao.mesh, NULL);
    if (ao.trace) vkDestroyPipeline(c->device, ao.trace, NULL);
    if (ao.layout) vkDestroyPipelineLayout(c->device, ao.layout, NULL);
    if (ao.dsl) vkDestroyDescriptorSetLayout(c->device, ao.dsl, NULL);
    for (int i = 1; i >= 0; --i)
        if (ao.structures[i]) ao.destroy(c->device, ao.structures[i], NULL);
    for (int i = 0; i < AO_COUNT; ++i)
        if (ao.buffers[i].buffer) vmaDestroyBuffer(c->vma, ao.buffers[i].buffer, ao.buffers[i].allocation);
    memset(&ao, 0, sizeof ao);
}

static int ao_buffer(VkCtx *c, int i, VkDeviceSize size, VkBufferUsageFlags usage) {
    AoBuffer *b = &ao.buffers[i];
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
    VmaAllocationCreateInfo ac = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (i == AO_INSTANCE) ac.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
    if (vmaCreateBuffer(c->vma, &bi, &ac, &b->buffer, &b->allocation, NULL) != VK_SUCCESS) return 0;
    VkBufferDeviceAddressInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b->buffer};
    b->address = vkGetBufferDeviceAddress(c->device, &info);
    return b->address != 0;
}

static int ao_pipelines(VkCtx *c) {
    VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 4, .pBindings = bindings};
    if (vkCreateDescriptorSetLayout(c->device, &ds, NULL, &ao.dsl) != VK_SUCCESS) return 0;
    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(AoCamera)};
    VkPipelineLayoutCreateInfo pl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
        .pSetLayouts = &ao.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
    return vkCreatePipelineLayout(c->device, &pl, NULL, &ao.layout) == VK_SUCCESS &&
           make_pipeline(c, ao.layout, rtao_mesh_spv, sizeof rtao_mesh_spv, &ao.mesh) &&
           make_pipeline(c, ao.layout, rtao_trace_spv, sizeof rtao_trace_spv, &ao.trace);
}

static int ao_init(VkCtx *c) {
#define AO_PROC(field, name) if (!(ao.field = (PFN_##name)vkGetDeviceProcAddr(c->device, #name))) return 0
    AO_PROC(create, vkCreateAccelerationStructureKHR);
    AO_PROC(destroy, vkDestroyAccelerationStructureKHR);
    AO_PROC(sizes, vkGetAccelerationStructureBuildSizesKHR);
    AO_PROC(address, vkGetAccelerationStructureDeviceAddressKHR);
    AO_PROC(record, vkCmdBuildAccelerationStructuresKHR);
#undef AO_PROC
    VkPhysicalDeviceAccelerationStructurePropertiesKHR limits = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
    VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &limits};
    vkGetPhysicalDeviceProperties2(c->phys, &props);
    VkFormatProperties format;
    vkGetPhysicalDeviceFormatProperties(c->phys, VK_FORMAT_R32G32B32_SFLOAT, &format);
    uint32_t count = AO_X * AO_Y * 2;
    if (!(format.bufferFeatures & VK_FORMAT_FEATURE_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR) ||
        limits.maxPrimitiveCount < count || !limits.maxInstanceCount) return 0;

    VkBufferUsageFlags input = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    if (!ao_buffer(c, AO_VERTICES, count * 3 * 16, input | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) ||
        !ao_buffer(c, AO_INSTANCE, sizeof(VkAccelerationStructureInstanceKHR), input)) return 0;
    ao.geometry[0] = (VkAccelerationStructureGeometryKHR){
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
        .flags = VK_GEOMETRY_OPAQUE_BIT_KHR,
        .geometry.triangles = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                               .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexStride = 16, .maxVertex = count * 3 - 1,
                               .vertexData.deviceAddress = ao.buffers[AO_VERTICES].address, .indexType = VK_INDEX_TYPE_NONE_KHR}};
    ao.geometry[1] = (VkAccelerationStructureGeometryKHR){
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
        .geometry.instances = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
                               .data.deviceAddress = ao.buffers[AO_INSTANCE].address}};
    VkDeviceSize scratch = 0;
    for (int i = 0; i < 2; ++i) {
        ao.ranges[i].primitiveCount = i ? 1 : count;
        ao.build[i] = (VkAccelerationStructureBuildGeometryInfoKHR){
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
            .type = i ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
            .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR,
            .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR, .geometryCount = 1, .pGeometries = &ao.geometry[i]};
        VkAccelerationStructureBuildSizesInfoKHR sz = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        ao.sizes(c->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &ao.build[i], &ao.ranges[i].primitiveCount, &sz);
        if (sz.buildScratchSize > scratch) scratch = sz.buildScratchSize;
        if (!ao_buffer(c, AO_BOTTOM + i, sz.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR))
            return 0;
        VkAccelerationStructureCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
            .buffer = ao.buffers[AO_BOTTOM + i].buffer, .size = sz.accelerationStructureSize, .type = ao.build[i].type};
        VkAccelerationStructureKHR handle;
        if (ao.create(c->device, &ci, NULL, &handle) != VK_SUCCESS) return 0;
        ao.build[i].dstAccelerationStructure = ao.structures[i] = handle;
    }
    VkDeviceSize mask = limits.minAccelerationStructureScratchOffsetAlignment - 1;
    if (!ao_buffer(c, AO_SCRATCH, scratch + mask, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) return 0;
    for (int i = 0; i < 2; ++i)
        ao.build[i].scratchData.deviceAddress = (ao.buffers[AO_SCRATCH].address + mask) & ~mask;
    VkAccelerationStructureDeviceAddressInfoKHR ai = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, .accelerationStructure = ao.structures[0]};
    VkAccelerationStructureInstanceKHR instance = {
        .transform.matrix = {{1,0,0,0}, {0,1,0,0}, {0,0,1,0}}, .mask = 255,
        .accelerationStructureReference = ao.address(c->device, &ai)};
    void *mapped;
    VmaAllocation alloc = ao.buffers[AO_INSTANCE].allocation;
    if (!instance.accelerationStructureReference || vmaMapMemory(c->vma, alloc, &mapped) != VK_SUCCESS) return 0;
    memcpy(mapped, &instance, sizeof instance);
    VkResult flushed = vmaFlushAllocation(c->vma, alloc, 0, sizeof instance);
    vmaUnmapMemory(c->vma, alloc);
    if (flushed != VK_SUCCESS) return 0;

    return ao_pipelines(c);
}

static int rtao_ready(VkCtx *c, unsigned effects) {
    if (!F.rw || !F.rh || !(F.near_z > 0 && F.far_z > F.near_z && isfinite(F.far_z) && F.fov > 0 && F.fov < 3.14f))
        return 0;
    if (!ao.state) {
        if (!ao_init(c)) {
            rtao_release(c);
            ao.state = -1;
            rt_log("vk: RTAO off, could not initialize ray tracing resources");
        } else {
            ao.state = 1;
            rt_log("vk: Vulkan ray queries on %s, AO %u reflections %u GI %u, %dx%d mesh at %ux%u",
                   c->props.deviceName, effects & 1, (effects >> 1) & 1, (effects >> 2) & 1, AO_X, AO_Y, F.rw, F.rh);
        }
    }
    return ao.state > 0;
}

static void rtao_record(VkCommandBuffer cb, unsigned effects) {
    VkDescriptorImageInfo depth = {F.sampler, F.view[IMG_DEPTH][F.par], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo colour = {VK_NULL_HANDLE, F.view[IMG_COLOUR][0], VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo vertices = {ao.buffers[AO_VERTICES].buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSetAccelerationStructureKHR top = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
        .accelerationStructureCount = 1, .pAccelerationStructures = &ao.structures[1]};
    VkWriteDescriptorSet w[] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &depth},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &vertices},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 2, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, .pNext = &top},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 3, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &colour}};
    AoCamera pc = {(int32_t)F.rw, (int32_t)F.rh, AO_X, AO_Y, F.near_z, F.far_z, tanf(F.fov * 0.5f), effects,
                   {F.jitter[0], F.jitter[1]}};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ao.mesh);
    VkWriteDescriptorSet mesh_inputs[] = {w[0], w[1], w[3]};
    rec_push(F.push, cb, VK_PIPELINE_BIND_POINT_COMPUTE, ao.layout, 0, 3, mesh_inputs);
    vkCmdPushConstants(cb, ao.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cb, (AO_X + 7) / 8, (AO_Y + 7) / 8, 1);
    for (int i = 0; i < 2; ++i) {
        // The recorder has no build packet. Finish the mesh writes, then the BLAS, before reusing scratch.
        memory_barrier(cb);
        rec_drain();
        const VkAccelerationStructureBuildRangeInfoKHR *range = &ao.ranges[i];
        ao.record(cb, 1, &ao.build[i], &range);
    }
    memory_barrier(cb);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ao.trace);
    rec_push(F.push, cb, VK_PIPELINE_BIND_POINT_COMPUTE, ao.layout, 0, 4, w);
    vkCmdDispatch(cb, (F.rw + 7) / 8, (F.rh + 7) / 8, 1);
}

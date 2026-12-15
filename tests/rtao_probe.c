// Standalone Vulkan regression. Build with function sections and link with --gc-sections and vk_vma.cpp.
// No game data or display required. The command recorder is synchronous in this test.
#define VK_REC_IMPL
#include "../runtime/vk_fsr3.c"
#include "../runtime/vk_rtao_device.h"
#include <stdarg.h>

void rt_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
void rec_drain(void) {}
void rec_push(PFN_vkCmdPushDescriptorSetKHR fn, VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout,
              uint32_t set, uint32_t n, const VkWriteDescriptorSet *w) { fn(cb, bp, layout, set, n, w); }

#define OK(call) do { VkResult result = (call); if (result) { fprintf(stderr, "%s failed %d\n", #call, result); exit(1); } } while (0)
enum { W = 192, H = 108, N = W*H };
static int menu_kind, title_visible;
int frame_menu_kind(int *title_up) { *title_up = title_visible; return menu_kind; }

int main(int argc, char **argv) {
    // First view, a second event camera in the same present, then the next primary.
    cam.seen = 1;
    menu_kind = 2;
    title_visible = 1;
    if (event_view()) return 1;
    title_visible = 0;
    if (!event_view()) return 1;
    if (secondary_event_view(0) || !cam.seen) return 1;
    F.last_frame = 1230;
    F.last_ns = 1;
    cam.have_last = 1;
    menu_kind = 0;
    if (secondary_event_view(1230) || !cam.seen) return 1;
    menu_kind = 2;
    if (!secondary_event_view(1230) || cam.seen || !cam.have_last) return 1;
    cam.seen = 1;
    if (secondary_event_view(1231) || !cam.seen) return 1;
    menu_kind = 0;
    memset(&cam, 0, sizeof cam);
    F.last_ns = F.last_frame = 0;
    int compile_only = argc == 2 && !strcmp(argv[1], "--compile-only");
    if (argc != 1 && !compile_only) return 2;
    VkPhysicalDeviceType d = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, i = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    if (rtao_score(i, 1, 1) <= rtao_score(d, 1, 0) || rtao_score(i, 0, 1) >= rtao_score(d, 0, 0) ||
        rtao_score(d, 1, 1) <= rtao_score(i, 1, 1) || rtao_score(VK_PHYSICAL_DEVICE_TYPE_CPU, 1, 1) >= rtao_score(i, 1, 0))
        return 1;
    VkCtx c = {0};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    const char *layer = "VK_LAYER_KHRONOS_validation";
    VkInstanceCreateInfo ic = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                               .enabledLayerCount = 1, .ppEnabledLayerNames = &layer};
    OK(vkCreateInstance(&ic, NULL, &c.instance));
    uint32_t n = 1;
    VkResult result = vkEnumeratePhysicalDevices(c.instance, &n, &c.phys);
    if (result < 0 || !n) return 77;
    vkGetPhysicalDeviceProperties(c.phys, &c.props);
    puts(c.props.deviceName);
    uint32_t ne;
    OK(vkEnumerateDeviceExtensionProperties(c.phys, NULL, &ne, NULL));
    VkExtensionProperties *ep = calloc(ne, sizeof *ep);
    OK(vkEnumerateDeviceExtensionProperties(c.phys, NULL, &ne, ep));
    int supported = rtao_extensions(ep, ne);
    for (uint32_t i = 0; i < ne; ++i)
        if (!strcmp(ep[i].extensionName, VK_KHR_RAY_QUERY_EXTENSION_NAME)) ep[i].extensionName[0] = 0;
    int hidden = rtao_extensions(ep, ne);
    free(ep);
    if (hidden) return 1;
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &f12};
    VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f13};
    vkGetPhysicalDeviceFeatures2(c.phys, &features);
    if (!f13.synchronization2) return 77;
    const char *extensions[4] = {"VK_KHR_push_descriptor"};
    float priority = 1;
    VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &features, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qi, .enabledExtensionCount = 1, .ppEnabledExtensionNames = extensions};
    int enabled;
    OK(rtao_create_device(c.phys, &di, &features, extensions, hidden, &c.device, &enabled, vkCreateDevice));
    if (enabled || features.pNext != &f13) return 1;
    vkDestroyDevice(c.device, NULL);
    puts("hidden ray query: ordinary Vulkan device created");
    OK(rtao_create_device(c.phys, &di, &features, extensions, supported && f12.bufferDeviceAddress,
                          &c.device, &enabled, vkCreateDevice));
    if (features.pNext != &f13) return 1;
    if (!enabled) {
        vkDestroyDevice(c.device, NULL);
        vkDestroyInstance(c.instance, NULL);
        return 77;
    }
    // Mesa DRM shim profiles compile real driver pipelines but cannot submit rendering work.
    if (compile_only) {
        int ok = ao_pipelines(&c);
        rtao_release(&c);
        vkDestroyDevice(c.device, NULL);
        vkDestroyInstance(c.instance, NULL);
        if (ok) puts("Mesh and ray query pipelines compiled");
        return ok ? 0 : 1;
    }
    vkGetDeviceQueue(c.device, 0, 0, &c.gfx_queue);
    VmaAllocatorCreateInfo ac = {.physicalDevice = c.phys, .device = c.device, .instance = c.instance,
        .vulkanApiVersion = VK_API_VERSION_1_3, .flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT};
    OK(vmaCreateAllocator(&ac, &c.vma));
    F.push = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(c.device,"vkCmdPushDescriptorSetKHR");
    VkCommandPool pool;
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    OK(vkCreateCommandPool(c.device, &pi, NULL, &pool));
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo ca = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
        .commandBufferCount = 1};
    OK(vkAllocateCommandBuffers(c.device, &ca, &cb));
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    OK(vkCreateSampler(c.device, &si, NULL, &F.sampler));
    VmaAllocation images[2], host;
    for (int i = 0; i < 2; ++i) {
        VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
            .format = image_format[i], .extent = {W,H,1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo mem = {.usage = VMA_MEMORY_USAGE_AUTO};
        OK(vmaCreateImage(c.vma, &ii, &mem, &F.img[i][0], &images[i], NULL));
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = F.img[i][0],
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = ii.format, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
        OK(vkCreateImageView(c.device, &vi, NULL, &F.view[i][0]));
    }
    VkBuffer buffer;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = N*8,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo mem = {.usage = VMA_MEMORY_USAGE_AUTO, .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT};
    OK(vmaCreateBuffer(c.vma, &bi, &mem, &buffer, &host, NULL));
    void *data;
    OK(vmaMapMemory(c.vma, host, &data));
    F.rw = W; F.rh = H; F.near_z = 0.1f; F.far_z = 100; F.fov = 1;
    if (!rtao_ready(&c, 1)) return 1;
    uint8_t regular[N*4], event[N*4];
    for (int frame = 0; frame < 12; ++frame) {
        // An odd-sized render rectangle uses only part of the allocated FSR images.
        if (frame == 3) { F.rw = W - 19; F.rh = H - 11; }
        unsigned effects = frame < 4 ? 1 : frame == 4 ? 2 : frame == 5 ? 4 : 7;
        // Same geometry under regular lighting, twice as an event, then back to gameplay.
        if (frame == 7 || frame == 8) effects |= 8u;
        if (frame >= 4) { F.rw = W; F.rh = H; }
        if (frame >= 10) {
            F.rw = W-7; F.rh = H-5; effects = 15;
            if (frame == 11) { F.jitter[0] = -0.25f; F.jitter[1] = 0.375f; }
        }
        memset(data, 200, N*4);
        for (int i = 0; i < N; ++i) {
            float x = (2*(i%W) + 1 - W) * tanf(0.5f) / H;
            // Two facing slopes. A neutral left surface should receive red light from the right.
            if (frame >= 4) {
                uint8_t *pixel = (uint8_t *)data + 4*i;
                pixel[0] = x > 0 ? 255 : 80;
                pixel[1] = pixel[2] = x > 0 ? 0 : 80;
            }
            float z = frame >= 4 ? 2 / (1 + 1.6f*fabsf(x)) : frame % 2 ? 2 / (1 + fabsf(x)) : 2;
            ((float *)data)[N+i] = (1 - F.near_z/z) / (1 - F.near_z/F.far_z);
        }
        OK(vmaFlushAllocation(c.vma, host, 0, VK_WHOLE_SIZE));
        OK(vkResetCommandPool(c.device, pool, 0));
        VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        OK(vkBeginCommandBuffer(cb, &begin));
        VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}, .imageExtent = {W,H,1}};
        for (int i = 1; i >= 0; --i) {
            copy.bufferOffset = N*4*i;
            image_layout(cb, F.img[i][0], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vkCmdCopyBufferToImage(cb, buffer, F.img[i][0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            image_layout(cb, F.img[i][0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         i ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL);
        }
        rtao_record(cb, effects);
        image_layout(cb, F.img[0][0], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        vkCmdCopyImageToBuffer(cb, F.img[0][0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
        memory_barrier(cb);
        OK(vkEndCommandBuffer(cb));
        VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        OK(vkQueueSubmit(c.gfx_queue, 1, &submit, VK_NULL_HANDLE));
        OK(vkQueueWaitIdle(c.gfx_queue));
        OK(vmaInvalidateAllocation(c.vma, host, 0, VK_WHOLE_SIZE));
        int dark = 0, red = 0, top_red = 0;
        for (int i = 0; i < N; ++i) {
            uint8_t *p = (uint8_t *)data + 4*i;
            if (p[3] != 200) return 1;
            if (frame >= 4) {
                if (frame >= 10 && (i%W >= F.rw || i/W >= F.rh)) {
                    if (p[0] != (i%W >= W/2 ? 255 : 80)) return 1;
                    continue;
                }
                if (i%W < W/2 - 4 && p[0] > p[1] + 1) {
                    ++red;
                    if (i < W) ++top_red;
                }
                continue;
            }
            if (p[0] > 200 || p[0] != p[1] || p[1] != p[2]) return 1;
            if ((i % W >= F.rw || i / W >= F.rh) && p[0] != 200) return 1;
            dark += p[0] < 200;
        }
        if (frame >= 4) {
            printf("effects %u: %d pixels receiving red light\n", effects, red);
            if (red < 100) return 1;
            if (frame == 6) memcpy(regular, data, sizeof regular);
            if (frame == 7) {
                if (!memcmp(regular, data, sizeof regular)) return 1;
                memcpy(event, data, sizeof event);
            }
            if (frame == 8 && memcmp(event, data, sizeof event)) return 1;
            if (frame == 9 && memcmp(regular, data, sizeof regular)) return 1;
            // The flat vertical depth gradient used to collapse the top row's normal.
            if (frame == 6 && !top_red) return 1;
            if (frame == 10) memcpy(event, data, sizeof event);
            if (frame == 11 && !memcmp(event, data, sizeof event)) return 1;
            continue;
        }
        printf("frame %d: %d shaded pixels\n", frame, dark);
        if ((frame % 2) != (dark > 0)) return 1;
    }
    rtao_release(&c);
    vmaUnmapMemory(c.vma, host);
    vmaDestroyBuffer(c.vma, buffer, host);
    for (int i = 0; i < 2; ++i) {
        vkDestroyImageView(c.device, F.view[i][0], NULL);
        vmaDestroyImage(c.vma, F.img[i][0], images[i]);
    }
    vkDestroySampler(c.device, F.sampler, NULL);
    vkDestroyCommandPool(c.device, pool, NULL);
    vmaDestroyAllocator(c.vma);
    vkDestroyDevice(c.device, NULL);
    vkDestroyInstance(c.instance, NULL);
    return 0;
}

// Exercise the replay's real chunk selection and mapped allocation with a scripted allocator.
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include "../runtime/vk_exec_draw.c"

uint32_t mem_trim_pending;
static VkCtx context;
static jmp_buf failed;
static int attempts, collects, sleeps, drops, fail_count, return_spare;
static VkResult error;
static uint8_t mapped, completed, active;
static Chunk in_flight;

VkCtx *vk_ctx(void) { return &context; }
void plat_mutex_lock(PlatMutex *m) { assert(!m->p); m->p = m; }
void plat_mutex_unlock(PlatMutex *m) { assert(m->p == m); m->p = NULL; }
void plat_sleep_ms(uint32_t ms) { assert(ms == 1 && !spare_lock.p); sleeps++; }
void rt_fatal(const char *fmt, ...) { assert(strstr(fmt, "transient buffer")); longjmp(failed, 1); }

void vk_mem_collect(void) {
    assert(!spare_lock.p);
    if (++collects == return_spare)
        spare_chunk[nspare_chunk++] = (Chunk){(VkBuffer)&completed, (VmaAllocation)&completed,
                                             &completed, CHUNK_BYTES, CHUNK_BYTES};
}

VkResult vmaCreateBuffer(VmaAllocator vma, const VkBufferCreateInfo *bi, const VmaAllocationCreateInfo *ai,
                         VkBuffer *buf, VmaAllocation *alloc, VmaAllocationInfo *info) {
    assert(!spare_lock.p && bi->size >= CHUNK_BYTES);
    assert(ai->requiredFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    assert(ai->flags & VMA_ALLOCATION_CREATE_MAPPED_BIT);
    if (++attempts <= fail_count) return error;
    *buf = (VkBuffer)&mapped;
    *alloc = (VmaAllocation)&mapped;
    info->pMappedData = &mapped;
    return VK_SUCCESS;
}

void vmaGetAllocationMemoryProperties(VmaAllocator vma, VmaAllocation a, VkMemoryPropertyFlags *flags) {
    assert(a == (VmaAllocation)&mapped);
    *flags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
}

void vmaDestroyBuffer(VmaAllocator vma, VkBuffer buf, VmaAllocation a) {
    assert(!spare_lock.p && buf == (VkBuffer)&completed && a == (VmaAllocation)&completed);
    drops++;
}

static void reset_case(VkResult result, int failures, int spare_at) {
    assert(!nspare_chunk && !spare_lock.p);
    error = result;
    fail_count = failures;
    return_spare = spare_at;
    attempts = collects = sleeps = drops = mem_trim_pending = 0;
}

int main(void) {
    Chunk c;
    in_flight = (Chunk){(VkBuffer)&active, (VmaAllocation)&active, &active, CHUNK_BYTES, 256};
    CbRes recording = {.chunks = &in_flight, .nchunks = 1, .cchunks = 1};
    cur = &recording;
    reset_case(VK_SUCCESS, 0, 0);
    acquire_chunk(&c, CHUNK_BYTES);
    assert(c.map == &mapped && attempts == 1 && !collects && !mem_trim_pending);

    reset_case(VK_ERROR_OUT_OF_HOST_MEMORY, 2, 0);
    acquire_chunk(&c, CHUNK_BYTES);
    assert(c.map == &mapped && attempts == 3 && sleeps == 1 && collects == 2);
    assert(mem_take_trim(TRIM_TEXTURES) && mem_take_trim(TRIM_HEADROOM));

    reset_case(VK_ERROR_OUT_OF_DEVICE_MEMORY, 10, 1);
    acquire_chunk(&c, CHUNK_BYTES);
    assert(c.map == &completed && c.used == 0 && attempts == 1 && !drops && !sleeps);

    reset_case(VK_ERROR_OUT_OF_DEVICE_MEMORY, 1, 1);
    acquire_chunk(&c, 2 * CHUNK_BYTES);
    assert(c.size == 2 * CHUNK_BYTES && c.map == &mapped && drops == 1 && attempts == 2);
    assert(in_flight.map == &active && in_flight.used == 256);

    reset_case(VK_ERROR_DEVICE_LOST, 1, 0);
    if (!setjmp(failed)) { acquire_chunk(&c, CHUNK_BYTES); assert(0); }
    assert(attempts == 1 && !mem_trim_pending && !collects && !sleeps);
    reset_case(VK_ERROR_OUT_OF_DEVICE_MEMORY, 10, 0);
    if (!setjmp(failed)) { acquire_chunk(&c, CHUNK_BYTES); assert(0); }
    assert(attempts == 4 && collects == 3 && sleeps == 2);
    puts("scratch: immediate success, recovery, spare reuse, release, device loss and exhaustion passed");
}

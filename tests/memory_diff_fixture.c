// Synthetic before/after images, with independent newer CPU data in dst.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "memory_diff.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

static void check(int ok, const char *why) {
    if (!ok) { fprintf(stderr, "%s\n", why); exit(1); }
}
static unsigned rng = 47;
static unsigned next(void) {
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return rng;
}
static void exercise(void) {
    uint8_t before[512], after[512], dst[512], expected[512];
    for (size_t size = 0; size <= 257; size++)
        for (size_t offset = 0; offset < 32; offset++)
            for (int mode = 0; mode < 6; mode++) {
                size_t ao = (offset * 7) % 32, bo = (offset * 13) % 32;
                memset(dst, 0xa5, sizeof dst);
                memcpy(expected, dst, sizeof dst);
                size_t count = 0;
                for (size_t i = 0; i < size; i++) {
                    before[bo+i] = (uint8_t)next();
                    int diff = mode == 1 || (mode == 2 && i % 2 == 0) ||
                               (mode == 3 && i % 16 == 15) || (mode == 4 && i+1 == size) ||
                               (mode == 5 && (next() & 3) == 0);
                    after[ao+i] = before[bo+i] ^ (diff ? 1 : 0);
                    if (diff) expected[offset+i] = after[ao+i], count++;
                }
                check(memory_copy_changed(dst+offset,after+ao,before+bo,size) == count, "wrong changed-byte count");
                check(!memcmp(dst,expected,sizeof dst), "CPU byte or guard overwritten, or changed byte omitted");
            }
}
// Each operand ends at an inaccessible page, catching vector loads/stores past
// the requested range. An entirely unchanged destination is read-only too.
static void guarded(void) {
#ifdef _WIN32
    SYSTEM_INFO si; GetSystemInfo(&si);
    size_t page = si.dwPageSize;
    uint8_t *p = VirtualAlloc(NULL, page*6, MEM_COMMIT|MEM_RESERVE, PAGE_READWRITE);
    check(p != NULL, "VirtualAlloc");
    DWORD old;
    for (size_t i = 1; i < 6; i += 2)
        check(VirtualProtect(p+i*page,page,PAGE_NOACCESS,&old), "VirtualProtect guard");
#else
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    uint8_t *p = mmap(NULL,page*6,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    check(p != MAP_FAILED, "mmap");
    for (size_t i = 1; i < 6; i += 2)
        check(!mprotect(p+i*page,page,PROT_NONE), "mprotect guard");
#endif
    for (size_t n = 0; n <= 129; n++) {
        uint8_t *a=p+page-n, *b=p+3*page-n, *d=p+5*page-n;
        memset(a,1,n); memset(b,0,n); memset(d,3,n);
        check(memory_copy_changed(d,a,b,n)==n, "guarded count");
        check(!memcmp(d,a,n), "guarded copy");
    }
#ifdef _WIN32
    check(VirtualProtect(p+4*page,page,PAGE_READONLY,&old), "VirtualProtect destination");
#else
    check(!mprotect(p+4*page,page,PROT_READ), "mprotect destination");
#endif
    for (size_t n = 0; n <= 129; n++) {
        uint8_t *a=p+page-n, *b=p+3*page-n, *d=p+5*page-n;
        memset(a,0,n); memset(b,0,n);
        check(!memory_copy_changed(d,a,b,n), "unchanged count");
    }
#ifdef _WIN32
    check(VirtualFree(p,0,MEM_RELEASE), "VirtualFree");
#else
    check(!munmap(p,page*6), "munmap");
#endif
}
int main(void) { exercise(); guarded(); puts("49536 content/alignment cases and 260 guarded cases passed"); }

// Synthetic DLL: its detach callback needs a lock held by a live worker.
#include <windows.h>
// A user-mode spin mutex models DLL-internal locks without abandoned-kernel-mutex
// recovery or shutdown-specific handling in Windows critical sections/SRW locks.
static volatile LONG lock;
static HANDLE release;
static void acquire_lock(void) {
    while (InterlockedCompareExchange(&lock, 1, 0)) {
        // The parent can release a deliberately blocked baseline without killing
        // a process that has already started DLL detach.
        if (release && WaitForSingleObject(release, 0) == WAIT_OBJECT_0) return;
        YieldProcessor();
    }
}
static HANDLE ready;
static DWORD WINAPI worker(void *unused) {
    (void)unused;
    acquire_lock();
    SetEvent(ready);
    Sleep(INFINITE);
    return 0;
}
__declspec(dllexport) int arm_detach_lock(HANDLE cleanup_release) {
    release = cleanup_release;
    ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ready) return 0;
    HANDLE thread = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    if (!thread) return 0;
    CloseHandle(thread);
    return WaitForSingleObject(ready, 5000) == WAIT_OBJECT_0;
}
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved) {
    (void)instance; (void)reserved;
    if (reason == DLL_PROCESS_DETACH) {
        static const char message[] = "detach entered\n";
        DWORD written;
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), message, sizeof message - 1, &written, NULL);
        acquire_lock();
    }
    return TRUE;
}

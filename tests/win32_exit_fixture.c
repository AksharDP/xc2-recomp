// Execute the production plat_exit, including its PGO and stdio handling.
#include "../runtime/platform/win32.c"
static void unwanted_atexit(void) { fputs("atexit ran\n", stdout); fflush(stdout); }
#ifdef XC2_PGO_GENERATE
int __llvm_profile_write_file(void) { fputs("profile written\n", stdout); return 0; }
#endif
int main(int argc, char **argv) {
    if (argc != 3) return 90;
    static char output[256], errors[256];
    setvbuf(stdout, output, _IOFBF, sizeof output);
    setvbuf(stderr, errors, _IOFBF, sizeof errors);
    HANDLE release = OpenEventA(SYNCHRONIZE, FALSE, argv[2]);
    if (!release) return 93;
    HMODULE library = LoadLibraryA(argv[1]);
    if (!library) return 91;
    int (*arm)(HANDLE) = (int (*)(HANDLE))(void *)GetProcAddress(library, "arm_detach_lock");
    if (!arm || !arm(release)) return 92;
    atexit(unwanted_atexit);
    fputs("buffered stdout\n", stdout);
    fputs("buffered stderr\n", stderr);
    plat_exit(37);
}

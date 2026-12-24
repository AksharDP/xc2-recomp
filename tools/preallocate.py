"""Reserve the disk space of a large output file before it is written, without writing it twice.

tools/xc2_merge_romfs.py and tools/xc2_nup.py write the game's RomFS image (about 14 GB) and reserve its space first, so
a full disk fails at the start instead of near the end, and the file system can place the image in few extents.

f.truncate(size) cannot do that on Windows: CPython grows a file there by writing zeros up to the new size, so the
image was written twice, and on a ReFS volume the zero fill took minutes while the installer showed 0 bytes done.
FileAllocationInfo (SetFileInformationByHandle) reserves the clusters without writing them or changing the file's size,
and fails with ERROR_DISK_FULL when they do not fit. Elsewhere truncate sets the size without writing data.

Standard library only: tools/xc2_nup.py, which imports it, needs no other package.
"""
import sys

FILE_ALLOCATION_INFO = 5   # FILE_INFO_BY_HANDLE_CLASS FileAllocationInfo; its structure is one LARGE_INTEGER


def reserve(f, size):
    """Reserve size bytes for the empty file f, open for writing, which the caller then writes from its start."""
    if sys.platform != 'win32':
        f.truncate(size)
        return
    import ctypes
    import msvcrt
    from ctypes import wintypes

    kernel32 = ctypes.WinDLL('kernel32', use_last_error=True)
    set_info = kernel32.SetFileInformationByHandle
    set_info.argtypes = (wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD)
    set_info.restype = wintypes.BOOL
    allocation = ctypes.c_longlong(size)
    if not set_info(msvcrt.get_osfhandle(f.fileno()), FILE_ALLOCATION_INFO, ctypes.byref(allocation),
                    ctypes.sizeof(allocation)):
        raise ctypes.WinError(ctypes.get_last_error())

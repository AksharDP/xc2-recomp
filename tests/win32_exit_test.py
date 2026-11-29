"""Check immediate Windows process exit using a synthetic DLL and actual win32.c."""
import ctypes
from ctypes import wintypes
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
import uuid

ROOT = Path(__file__).resolve().parents[1]


@unittest.skipUnless(os.name == 'nt', 'Windows process/DLL shutdown test')
class ImmediateExitTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.cc = shutil.which(os.environ.get('CC', 'C:/msys64/ucrt64/bin/clang.exe'))
        if not cls.cc:
            if os.environ.get('XC2_TEST_REQUIRE_DEPS') == '1':
                raise AssertionError('MSYS2 Clang required')
            raise unittest.SkipTest('MSYS2 Clang required')
        build = ROOT / 'build'
        build.mkdir(exist_ok=True)
        cls.tmp = tempfile.TemporaryDirectory(prefix='win32-exit-', dir=build)
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        cls.dll = out / 'detach-lock.dll'
        cls.compile(['-shared', '-O2', str(ROOT / 'tests/win32_exit_lock_dll.c'), '-o', str(cls.dll)])
        cls.executables = {}
        for pgo in (False, True):
            exe = out / ('exit-pgo.exe' if pgo else 'exit.exe')
            flags = ['-DXC2_PGO_GENERATE'] if pgo else []
            cls.compile(['-O2', '-ffunction-sections', '-fdata-sections', '-fno-asynchronous-unwind-tables',
                         '-fno-unwind-tables', *flags, str(ROOT / 'tests/win32_exit_fixture.c'),
                         '-Wl,--gc-sections', '-lbcrypt', '-lpdh', '-lpsapi', '-lwinmm', '-lshell32',
                         '-lole32', '-ladvapi32', '-luuid', '-o', str(exe)])
            cls.executables[pgo] = exe

    @classmethod
    def compile(cls, arguments):
        built = subprocess.run([cls.cc, *arguments], capture_output=True, text=True, timeout=60)
        if built.returncode:
            raise AssertionError(built.stdout + built.stderr)

    def check_exit(self, pgo):
        kernel = ctypes.WinDLL('kernel32', use_last_error=True)
        kernel.CreateEventW.argtypes = [ctypes.c_void_p, wintypes.BOOL, wintypes.BOOL, wintypes.LPCWSTR]
        kernel.CreateEventW.restype = wintypes.HANDLE
        kernel.SetEvent.argtypes = [wintypes.HANDLE]
        kernel.SetEvent.restype = wintypes.BOOL
        kernel.CloseHandle.argtypes = [wintypes.HANDLE]
        kernel.CloseHandle.restype = wintypes.BOOL
        name = 'Local\\xc2-exit-' + uuid.uuid4().hex
        release = kernel.CreateEventW(None, True, False, name)
        self.assertTrue(release)
        process = None
        timed_out = False
        try:
            process = subprocess.Popen([str(self.executables[pgo]), str(self.dll), name],
                                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            try:
                stdout, stderr = process.communicate(timeout=3)
            except subprocess.TimeoutExpired:
                timed_out = True
                # Wake the synthetic detach lock. Do not rely on terminating a
                # process after ExitProcess has assigned its exit code.
                self.assertTrue(kernel.SetEvent(release))
                stdout, stderr = process.communicate(timeout=3)
            self.assertFalse(timed_out, 'plat_exit blocked in DLL detach: ' + stdout + stderr)
            self.assertEqual(process.returncode, 37, stdout + stderr)
            self.assertIn('buffered stdout', stdout)
            self.assertIn('buffered stderr', stderr)
            self.assertEqual('profile written' in stdout, pgo)
            self.assertNotIn('detach entered', stdout)
            self.assertNotIn('atexit ran', stdout)
        finally:
            kernel.SetEvent(release)
            if process is not None and process.poll() is None:
                process.communicate(timeout=3)
            kernel.CloseHandle(release)

    def test_exit_skips_detach_and_flushes_streams(self):
        self.check_exit(False)

    def test_exit_writes_pgo_before_terminating(self):
        self.check_exit(True)


if __name__ == '__main__':
    unittest.main()

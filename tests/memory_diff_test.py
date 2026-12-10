"""Compare production write-back copying with a byte oracle and protected pages."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class MemoryDiffTest(unittest.TestCase):
    def test_cpu_bytes_bounds_and_supported_instruction_levels(self):
        default = 'C:/msys64/ucrt64/bin/clang.exe' if os.name == 'nt' else 'clang'
        cc = shutil.which(os.environ.get('CC', default))
        if not cc:
            if os.environ.get('XC2_TEST_REQUIRE_DEPS') == '1':
                self.fail('Clang required')
            self.skipTest('Clang required')
        build = ROOT / 'build'
        build.mkdir(exist_ok=True)
        run_level = int(os.environ.get('XC2_TEST_CPU_LEVEL', '1'))
        self.assertIn(run_level, (1, 2, 3))
        with tempfile.TemporaryDirectory(prefix='memory-diff-', dir=build) as tmp:
            for level, arch in enumerate(('x86-64', 'x86-64-v2', 'x86-64-v3'), 1):
                with self.subTest(arch=arch):
                    exe = Path(tmp) / 'fixture.exe'
                    # The baseline is always runnable on x86-64. A test host can
                    # opt in to executing the higher levels it supports.
                    subprocess.run([cc, '-O2', '-Wall', '-Wextra', '-Werror', f'-march={arch}',
                                    '-I', str(ROOT / 'runtime'), str(ROOT / 'tests/memory_diff_fixture.c'),
                                    '-o', str(exe)], check=True, capture_output=True, text=True, timeout=60)
                    if level <= run_level:
                        subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=30)


if __name__ == '__main__':
    unittest.main()

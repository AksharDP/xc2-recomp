"""Compile and run the production script scheduler without SDL or game files."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class InputScriptTest(unittest.TestCase):
    def test_mixed_clocks_and_event_application(self):
        default = 'C:/msys64/ucrt64/bin/clang.exe' if os.name == 'nt' else 'clang'
        cc = shutil.which(os.environ.get('CC', default))
        if not cc:
            if os.environ.get('XC2_TEST_REQUIRE_DEPS') == '1':
                self.fail('C compiler required')
            self.skipTest('C compiler required')
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / ('input-script.exe' if os.name == 'nt' else 'input-script')
            built = subprocess.run([cc, '-std=c17', '-O2', '-Wall', '-Wextra', '-Werror',
                                    '-I', str(ROOT / 'runtime'),
                                    str(ROOT / 'tests/input_script_fixture.c'),
                                    str(ROOT / 'runtime/input_script.c'), '-o', str(exe)],
                                   capture_output=True, text=True, timeout=60)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == '__main__':
    unittest.main()

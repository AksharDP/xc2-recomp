"""Check the shared Vulkan requirements without a GPU, SDL or game files."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class RequirementsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        def missing(message):
            if os.environ.get('XC2_TEST_REQUIRE_DEPS') == '1':
                raise AssertionError(message)
            raise unittest.SkipTest(message)

        default = 'C:/msys64/ucrt64/bin/clang.exe' if os.name == 'nt' else 'clang'
        cls.cc = shutil.which(os.environ.get('CC', default))
        if not cls.cc:
            missing('Clang required')
        include = Path(cls.cc).parent.parent / 'include'
        vk_env = os.environ.get('VULKAN_INCLUDE_DIR')
        vulkan = next((p for p in ([Path(vk_env)] if vk_env else []) +
                       [include, Path('/usr/include')]
                       if (p / 'vulkan/vulkan.h').is_file()), None)
        if vulkan is None:
            missing('Vulkan headers required')
        cls.includes = ['-I', str(ROOT / 'runtime'), '-I', str(vulkan)]

    def test_api_extension_feature_and_query_matrix(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / ('requirements.exe' if os.name == 'nt' else 'requirements')
            built = subprocess.run([self.cc, '-std=c17', '-O2', '-Wall', '-Wextra', '-Werror', *self.includes,
                                    str(ROOT / 'tests/vk_require_fixture.c'), '-o', str(exe)],
                                   capture_output=True, text=True, timeout=60)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == '__main__':
    unittest.main()

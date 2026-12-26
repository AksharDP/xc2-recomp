"""Surface enumeration failure/retry handling in the actual presentation implementation."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class PresentModesTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shutil.which(os.environ.get('CC', 'C:/msys64/ucrt64/bin/clang.exe' if os.name == 'nt' else 'clang'))
        inc = Path(cc).parent.parent / 'include' if cc else Path('/usr/include')
        vma_paths = ([Path(os.environ['VMA_INCLUDE_DIR'])] if os.environ.get('VMA_INCLUDE_DIR') else []) + [inc / 'vma', inc, Path('/usr/include')]
        vk_paths = ([Path(os.environ['VULKAN_INCLUDE_DIR'])] if os.environ.get('VULKAN_INCLUDE_DIR') else []) + [inc, Path('/usr/include')]
        vma = next((p for p in vma_paths if (p / 'vk_mem_alloc.h').is_file()), None)
        vulkan = next((p for p in vk_paths if (p / 'vulkan/vulkan.h').is_file()), None)
        if not cc or not vma or not vulkan:
            if os.environ.get('XC2_TEST_REQUIRE_DEPS') == '1':
                raise AssertionError('Clang and Vulkan/VMA headers required')
            raise unittest.SkipTest('Clang and Vulkan/VMA headers required')
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.exe = Path(cls.tmp.name) / ('modes.exe' if os.name == 'nt' else 'modes')
        build = subprocess.run([cc, '-std=gnu17', '-O2', '-ffunction-sections', '-fdata-sections',
                                '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '-I', str(ROOT / 'runtime'),
                                '-I', str(vma), '-I', str(vulkan), str(ROOT / 'tests/present_modes_fixture.c'),
                                '-Wl,--gc-sections', '-lm', '-o', str(cls.exe)], capture_output=True, text=True, timeout=60)
        if build.returncode:
            raise AssertionError(build.stdout + build.stderr)

    def case(self, scenario, request='mailbox'):
        run = subprocess.run([str(self.exe), scenario, request], capture_output=True, text=True, check=True, timeout=5)
        return json.loads(run.stdout)

    def test_complete_list_and_single_retry(self):
        for scenario, fills in (('normal', 1), ('large', 1), ('changing', 2)):
            with self.subTest(scenario=scenario):
                r = self.case(scenario)
                self.assertEqual(r['name'], 'mailbox')
                self.assertEqual(r['fills'], fills)

    def test_failed_and_empty_queries_use_conservative_fifo(self):
        for scenario, fills in (('count_error', 0), ('fill_error', 1), ('empty', 0), ('unstable', 3)):
            with self.subTest(scenario=scenario):
                r = self.case(scenario)
                self.assertEqual(r['name'], 'fifo')
                self.assertEqual(r['fills'], fills)

    def test_unsupported_and_default_modes_keep_fifo(self):
        self.assertEqual(self.case('unsupported')['name'], 'fifo')
        self.assertEqual(self.case('normal', 'fifo')['name'], 'fifo')
        self.assertEqual(self.case('normal', 'invalid')['name'], 'fifo')
        self.assertEqual(self.case('normal', 'fifo-relaxed')['name'], 'fifo')

    def test_failed_switch_preserves_active_mode_until_success_or_teardown(self):
        self.assertEqual(self.case('failed_switch', 'fifo-relaxed')['name'], 'fifo-relaxed')

    def test_resize_during_rebuild_survives_until_successful_retry(self):
        self.assertTrue(self.case('resize')['retry'])

    def test_fifo_relaxed_selected_when_supported(self):
        r = self.case('fifo_relaxed', 'fifo-relaxed')
        self.assertEqual(r['name'], 'fifo-relaxed')
        self.assertEqual(r['fills'], 1)


if __name__ == '__main__':
    unittest.main()

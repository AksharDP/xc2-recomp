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
        vk_paths = ([Path(os.environ['VULKAN_INCLUDE_DIR'])] if os.environ.get('VULKAN_INCLUDE_DIR') else []) + [inc, Path('/usr/include')]
        vulkan = next((p for p in vk_paths if (p / 'vulkan/vulkan.h').is_file()), None)
        if not cc or not vulkan:
            if os.environ.get('XC2_TEST_REQUIRE_DEPS') == '1':
                raise AssertionError('Clang and Vulkan headers required')
            raise unittest.SkipTest('Clang and Vulkan headers required')
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.exe = Path(cls.tmp.name) / ('modes.exe' if os.name == 'nt' else 'modes')
        build = subprocess.run([cc, '-std=gnu17', '-O2', '-I', str(ROOT / 'runtime'),
                                '-I', str(vulkan), str(ROOT / 'tests/present_modes_fixture.c'),
                                '-o', str(cls.exe)], capture_output=True, text=True, timeout=60)
        if build.returncode:
            raise AssertionError(build.stdout + build.stderr)

    def case(self, scenario, request='mailbox', dlssg=False):
        args = [str(self.exe), scenario, request]
        if dlssg:
            args.append('dlssg')
        run = subprocess.run(args, capture_output=True, text=True, check=True, timeout=5)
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

    def test_dlssg_prefers_immediate_only_while_enabled(self):
        for scenario in ('immediate_first', 'immediate_last'):
            for request in ('fifo', 'mailbox', 'immediate'):
                with self.subTest(scenario=scenario, request=request):
                    self.assertEqual(self.case(scenario, request)['name'], request)
                    self.assertEqual(self.case(scenario, request, dlssg=True)['name'], 'immediate')

    def test_dlssg_falls_back_to_mailbox_then_fifo(self):
        for scenario in ('normal', 'large', 'changing'):
            with self.subTest(scenario=scenario):
                self.assertEqual(self.case(scenario, 'fifo', dlssg=True)['name'], 'mailbox')
        for scenario in ('unsupported', 'count_error', 'fill_error', 'empty', 'unstable'):
            with self.subTest(scenario=scenario):
                self.assertEqual(self.case(scenario, dlssg=True)['name'], 'fifo')


if __name__ == '__main__':
    unittest.main()

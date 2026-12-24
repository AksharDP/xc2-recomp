"""Monitor-relative cap and game timing invariants, without a display or GPU."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class FrameLimitTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shutil.which(os.environ.get('CC', 'C:/msys64/ucrt64/bin/clang.exe' if os.name == 'nt' else 'clang'))
        if not cc:
            if os.environ.get('XC2_TEST_REQUIRE_DEPS') == '1':
                raise AssertionError('Clang required')
            raise unittest.SkipTest('Clang required')
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.exe = Path(cls.tmp.name) / ('limit.exe' if os.name == 'nt' else 'limit')
        run = subprocess.run([cc, '-std=gnu17', '-O2', '-ffunction-sections', '-fdata-sections',
                              '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '-I', str(ROOT / 'runtime'),
                              str(ROOT / 'tests/frame_limit_fixture.c'), '-Wl,--gc-sections', '-lm', '-o', str(cls.exe)],
                             capture_output=True, text=True, timeout=60)
        if run.returncode:
            raise AssertionError(run.stdout + run.stderr)

    def case(self, value, start, end, paced=1, cut=0):
        run = subprocess.run([str(self.exe), value, str(start), str(end), str(paced), str(cut)],
                             capture_output=True, text=True, timeout=5, check=True)
        return json.loads(run.stdout)

    def rate(self, result, expected, timing=None):
        self.assertAlmostEqual(result['cap_ns'], 1e9 / expected, delta=0.51)
        self.assertAlmostEqual(result['overlay_hz'], timing or expected, places=5)
        if 'wait' in result:
            self.assertAlmostEqual(result['wait'], 1 / expected, places=7)

    def test_headroom_tracks_fractional_refresh_and_monitor_changes(self):
        for start, end in ((59.94, 119.88), (60, 144), (144, 165), (240, 360), (360, 500)):
            with self.subTest(start=start, end=end):
                r = self.case('display-margin', start, end)
                self.rate(r['initial'], min(360, start - 3))
                self.rate(r['moved'], min(360, end - 3))
                self.rate(r['live_fixed'], 90)
                self.assertEqual(r['initial']['patch_on'], 1)

    def test_missing_invalid_and_low_refresh_fallbacks(self):
        for value, expected in ((0, 57), ('nan', 57), ('inf', 57), (-1, 57),
                                (23.976, 30), (24, 30), (29.97, 30), (30, 30), (32, 30), (33, 30)):
            with self.subTest(value=value):
                r = self.case('display-margin', value, value)
                self.rate(r['initial'], expected)
        r = self.case('display-margin', 0, 144)
        self.rate(r['initial'], 57)
        self.rate(r['moved'], 141)

    def test_fixed_display_default_and_legacy_paths(self):
        for setting, expected in (('60', 60), ('120', 120), ('default', 120), ('legacy', 30), ('invalid', 120)):
            with self.subTest(setting=setting):
                r = self.case(setting, 144, 240)
                self.rate(r['initial'], expected)
                self.rate(r['moved'], expected)
                self.assertEqual(r['initial']['patch_on'], int(expected != 30))
        self.rate(self.case('display', 24, 24)['initial'], 60)  # preserve the legacy display fallback
        r = self.case('display', 59.94, 144)
        self.rate(r['initial'], 59.94)
        self.rate(r['moved'], 144)

    def test_cutscene_clock_and_unpatched_overlay_are_preserved(self):
        r = self.case('display-margin', 144, 240, cut=1)
        for stage in ('initial', 'moved', 'live_fixed'):
            # The overlay reports the configured ceiling, while cutscenes remain 30 fps.
            self.rate(r[stage], 30, {'initial': 141, 'moved': 237, 'live_fixed': 90}[stage])
            self.assertAlmostEqual(r[stage]['period'], 1 / 60, places=7)
            self.assertAlmostEqual(r[stage]['ratio'], 1, places=7)
        r = self.case('display-margin', 144, 240, paced=0)
        self.assertEqual(r['initial']['overlay_hz'], 60)
        self.assertEqual(r['moved']['overlay_hz'], 60)


if __name__ == '__main__':
    unittest.main()

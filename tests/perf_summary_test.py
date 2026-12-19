"""Exercise the perf log summary with the formats emitted by runtime/perf.c."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


def interval(frame, ms, count=None):
    suffix = "" if count is None else f"; ab 0/{count}; world 1.0 s"
    return (f"perf: frame {frame}: interval avg {ms} ms max {ms} ms ({1000/ms:.1f} fps); "
            f"render thread blocked: pacing 0% pipeline build 0% texture 0%{suffix}")


def gpu(frame, ms, vram):
    return (f"perf: frame {frame}: gpu avg {ms}; fence wait per frame: render thread 1 ms, "
            f"other threads 0 ms; vram {vram}; ram working set 10 MiB, private 12 MiB; bound: cpu")


def summary(*lines, low=0):
    tool = Path(__file__).resolve().parents[1] / "tools" / "perf_summary.py"
    with tempfile.TemporaryDirectory() as tmp:
        log = Path(tmp) / "perf.log"
        log.write_text("\n".join(lines), encoding="utf-8")
        return subprocess.check_output([sys.executable, str(tool), str(log), str(low)], text=True)


class PerfSummaryTest(unittest.TestCase):
    def test_legacy_full_windows(self):
        text = summary(interval(60, 20), interval(120, 80))
        self.assertIn("mean fps 20.0", text)

    def test_partial_window_and_changing_budget(self):
        # 90 intervals take 3 seconds. GPU measurements total 1800 ms.
        text = summary(interval(60, 60, 30), gpu(60, "40 ms", "800 of 900 MiB"),
                       interval(120, 20, 60), gpu(120, "10 ms", "400 of 500 MiB"))
        self.assertIn("mean fps 30.0", text)
        self.assertIn("gpu mean 20.00 ms", text)
        self.assertIn("vram max 800 of 900 MiB", text)

    def test_missing_gpu_and_filtered_window(self):
        text = summary(interval(60, 10, 60), gpu(60, "50 ms", "900 of 990 MiB"),
                       interval(120, 20, 10), gpu(120, "n/a", "n/a"),
                       interval(180, 40, 60), gpu(180, "12 ms", "n/a"), low=60)
        self.assertIn("mean fps 26.9", text)
        self.assertIn("gpu mean 12.00 ms, vram n/a", text)

    def test_repeated_frame_numbers_across_runs(self):
        text = summary(interval(60, 60, 30), gpu(60, "40 ms", "n/a"),
                       interval(60, 20, 60), gpu(60, "10 ms", "n/a"))
        self.assertIn("gpu mean 20.00 ms", text)

    def test_unpaired_gpu_and_estimated_budget(self):
        text = summary(interval(60, 20, 10), gpu(120, "20 ms", "800 of 900 MiB (own allocations of the heap size)"),
                       interval(180, 20, 60), gpu(180, "10 ms", "400 of 500 MiB"))
        self.assertIn("gpu mean 15.00 ms", text)
        self.assertIn("vram max 800 of 900 MiB", text)


if __name__ == "__main__":
    unittest.main()

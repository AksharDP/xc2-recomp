"""Exercise the benchmark launcher with a fake executable and disposable inputs."""
import io
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import run_game  # noqa: E402


class RunGameTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        patch = mock.patch.multiple(run_game, PROFILE=self.root / 'profile', SLOTS=self.root / 'slots', MAX_RUNS=2)
        patch.start()
        self.addCleanup(patch.stop)

    def test_interrupt_during_launch(self):
        run_game.PROFILE.mkdir()
        child = mock.Mock()
        child.poll.return_value = None

        def launch(*args, **kwargs):
            signal.raise_signal(signal.SIGINT)
            return child

        with mock.patch.object(run_game.subprocess, 'Popen', side_effect=launch), mock.patch.object(run_game, 'count', return_value=0):
            with self.assertRaises(KeyboardInterrupt):
                self.launch()
        child.terminate.assert_called_once()
        child.wait.assert_called_once_with(timeout=5)
        self.assertFalse(list(self.root.glob('.xc2-run-*')))

    def test_concurrent_slots(self):
        with run_game.take_slot() as first, run_game.take_slot() as second:
            self.assertNotEqual(first.name, second.name)
        with run_game.take_slot() as again:
            self.assertEqual(again.name, first.name)

    @unittest.skipUnless(sys.platform == 'linux', 'Linux launcher')
    def test_native_launch(self):
        run_game.PROFILE.mkdir()
        original = run_game.PROFILE / 'data'
        original.write_text('safe')
        exe = self.root / 'xc2'
        exe.write_text('''#!/usr/bin/env python3
import os
import sys
from pathlib import Path
assert 'XC2_BACKGROUND_WINDOW' not in os.environ
assert sys.argv[1] == '--profile'
data = Path(sys.argv[2]) / 'data'
assert data.read_text() == 'safe'
data.write_text('changed')
''')
        exe.chmod(0o700)
        with mock.patch.dict(os.environ):
            os.environ.pop('XC2_BACKGROUND_WINDOW', None)
            self.launch()
            self.launch()
        self.assertEqual(original.read_text(), 'safe')
        self.assertFalse(list(self.root.glob('.xc2-run-*')))
        logs = list(self.root.glob('logs/run-*.log'))
        self.assertEqual(len(logs), 2)
        for log in logs:
            self.assertIn('rc=0', log.read_text())

    def launch(self):
        with (mock.patch.object(sys, 'argv', ['run_game', str(self.root), '--seconds', '1']),
              mock.patch.object(run_game.threading, 'Thread', side_effect=AssertionError),
              self.assertRaises(SystemExit) as result):
            run_game.main()
        self.assertEqual(result.exception.code, 0)

    @unittest.skipUnless(sys.platform == 'linux', 'Linux process lifetime')
    def test_parent_interrupt(self):
        run_game.PROFILE.mkdir()
        exe = self.root / 'xc2'
        exe.write_text('#!/usr/bin/env python3\nimport os,time\nfrom pathlib import Path\n'
                       'Path("ready").write_text(str(os.getpid()))\ntime.sleep(15)\n')
        exe.chmod(0o700)
        script = ("from pathlib import Path; import sys; sys.path.insert(0, sys.argv.pop(1)); "
                  "import run_game as r; p=Path(sys.argv[1]); r.PROFILE=p/'profile'; "
                  "r.SLOTS=p/'slots'; r.main()")
        for sig in (signal.SIGINT, signal.SIGTERM):
            with self.subTest(sig=sig):
                ready = self.root / 'ready'
                ready.unlink(missing_ok=True)
                with subprocess.Popen([sys.executable, '-c', script, str(Path(run_game.__file__).parent),
                                       str(self.root), '--seconds', '1'], stderr=subprocess.PIPE) as runner:
                    try:
                        deadline = time.monotonic() + 5
                        while not (ready.exists() and ready.read_text()) and time.monotonic() < deadline:
                            time.sleep(.02)
                        pid = int(ready.read_text())
                        runner.send_signal(sig)
                        self.assertNotEqual(runner.wait(timeout=8), 0)
                        with self.assertRaises(ProcessLookupError):
                            os.kill(pid, 0)
                        self.assertFalse(list(self.root.glob('.xc2-run-*')))
                    finally:
                        if runner.poll() is None:
                            runner.kill()

    @unittest.skipUnless(sys.platform == 'linux', 'Linux inherited locks')
    def test_recover_only_idle_profile(self):
        folder = self.root / '.xc2-run-test'
        profile = folder / 'profile'
        profile.mkdir(parents=True)
        marker = folder / '.xc2-run'
        marker.write_bytes(b'xc2-run-v1')
        with marker.open('rb') as owner:
            self.assertTrue(run_game.try_lock(owner))
            child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(10)'],
                                     pass_fds=(owner.fileno(),))
        try:
            run_game.cleanup_stale(self.root)
            self.assertTrue(profile.exists())
        finally:
            child.terminate()
            child.wait()
        with (mock.patch.object(run_game.shutil, 'rmtree', side_effect=PermissionError('busy')),
              mock.patch('sys.stderr', new_callable=io.StringIO) as err):
            run_game.cleanup_stale(self.root)
            self.assertIn(str(folder), err.getvalue())
        run_game.cleanup_stale(self.root)
        self.assertFalse(folder.exists())
        self.assertTrue(self.root.exists())


if __name__ == '__main__':
    unittest.main()

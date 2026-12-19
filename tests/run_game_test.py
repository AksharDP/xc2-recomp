"""Exercise the benchmark launcher with a fake executable and disposable inputs."""
import sys
import tempfile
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
import sys
from pathlib import Path
assert sys.argv[1] == '--profile'
data = Path(sys.argv[2]) / 'data'
assert data.read_text() == 'safe'
data.write_text('changed')
''')
        exe.chmod(0o700)
        with (mock.patch.object(sys, 'argv', ['run_game', str(self.root), '--seconds', '1']),
              mock.patch.object(run_game.threading, 'Thread', side_effect=AssertionError),
              self.assertRaises(SystemExit) as result):
            run_game.main()
        self.assertEqual(result.exception.code, 0)
        self.assertEqual(original.read_text(), 'safe')
        self.assertFalse(list(self.root.glob('prof-*')))
        self.assertIn('rc=0', (self.root / 'logs/run.log').read_text())


if __name__ == '__main__':
    unittest.main()

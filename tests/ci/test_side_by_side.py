"""Commands run side by side share one fate: a failure or a cancelled step leaves nothing running."""
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOL = [sys.executable, str(ROOT / 'tools/ci/side_by_side.py')]
# A command with a child of its own, like npm or git. It says who they are and then stays.
STAYS = 'sleep 300 & echo $$ $! > pids.new; mv pids.new pids; echo ready; wait'


def after(name):
    return f'until [ -e {name} ]; do sleep 0.05; done; '


class SideBySide(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='pgside-')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)

    def run_tool(self, *commands):
        # Returns only once nothing holds the output open any more.
        return subprocess.run([*TOOL, *commands], cwd=self.root, capture_output=True, text=True, timeout=60)

    def assert_nothing_stayed(self):
        pids = (self.root / 'pids').read_text().split()
        self.assertEqual(len(pids), 2)
        self.assertEqual([pid for pid in pids if Path('/proc', pid).exists()], [])

    def test_commands_overlap_and_all_finish(self):
        done = self.run_tool('touch a; ' + after('b') + 'echo first', 'touch b; ' + after('a') + 'echo second')
        self.assertEqual((done.returncode, sorted(done.stdout.split())), (0, ['first', 'second']), done.stderr)

    def test_a_failure_stops_the_others_and_keeps_its_status(self):
        for commands in ((STAYS, after('pids') + 'exit 7'), (after('pids') + 'exit 7', STAYS)):
            with self.subTest(commands=commands):
                (self.root / 'pids').unlink(missing_ok=True)
                self.assertEqual(self.run_tool(*commands).returncode, 7)
                self.assert_nothing_stayed()

    def test_a_command_stops_at_its_first_failure(self):
        done = self.run_tool('false; echo went on')
        self.assertEqual((done.returncode, done.stdout), (1, ''))

    def test_a_cancelled_step_stops_every_command(self):
        with subprocess.Popen([*TOOL, STAYS], cwd=self.root, stdout=subprocess.PIPE, text=True) as step:
            self.assertEqual(step.stdout.readline(), 'ready\n')
            step.send_signal(signal.SIGTERM)
            self.assertEqual(step.wait(timeout=60), 128 + signal.SIGTERM)
        self.assert_nothing_stayed()

    def test_the_package_jobs_start_no_background_command_of_their_own(self):
        for name in ('.github/workflows/package.yml', 'tools/releases/build-arch.sh'):
            text = (ROOT / name).read_text()
            self.assertNotRegex(text, r'[^&>]&(?: \w+=\$!|\n)')
            self.assertIn('tools/ci/side_by_side.py', text)


if __name__ == '__main__':
    unittest.main()

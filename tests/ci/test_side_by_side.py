"""Commands run side by side share one fate: a failure or a cancelled step leaves nothing running."""
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOL = [sys.executable, str(ROOT / 'tools/ci/side_by_side.py')]
# A command with a child of its own, like npm or git. Both hold the output open until they end.
STAYS = 'sleep 300 & touch stays; echo ready; wait'


def after(name):
    return f'until [ -e {name} ]; do sleep 0.05; done; '


class SideBySide(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='pgside-')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)

    def run_tool(self, *commands):
        # Returns only once nothing holds the output open any more, so a command left running fails the test.
        return subprocess.run([*TOOL, *commands], cwd=self.root, capture_output=True, text=True, timeout=60)

    def test_commands_overlap_and_all_finish(self):
        done = self.run_tool('touch a; ' + after('b') + 'echo first', 'touch b; ' + after('a') + 'echo second')
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertLessEqual({'first', 'second'}, set(done.stdout.splitlines()))

    def test_commands_get_the_environment_of_the_step(self):
        # Python changes LC_CTYPE where the locale is C or not set, and then the compiler cache had almost no hits.
        for given in ({}, {'LC_CTYPE': 'C'}, {'LC_CTYPE': ''}, {'LC_CTYPE': 'C.UTF-8'}, {'LANG': 'C.UTF-8', 'NAME': 'a = value'}):
            with self.subTest(given=given):
                environment = {'PATH': '/usr/bin:/bin'} | given
                wanted = subprocess.run(['bash', '-ec', 'env'], env=environment, capture_output=True, text=True, check=True)
                done = subprocess.run([*TOOL, 'env'], env=environment, capture_output=True, text=True, timeout=60)
                self.assertEqual(done.returncode, 0, done.stderr)
                self.assertEqual(*(sorted(line for line in text.splitlines() if not line.startswith(('Started', 'SHLVL=')))
                                   for text in (done.stdout, wanted.stdout)))

    def test_a_failure_stops_the_others_and_keeps_its_status(self):
        for commands in ((STAYS, after('stays') + 'exit 7'), (after('stays') + 'exit 7', STAYS)):
            with self.subTest(commands=commands):
                (self.root / 'stays').unlink(missing_ok=True)
                self.assertEqual(self.run_tool(*commands).returncode, 7)

    def test_a_command_stops_at_its_first_failure(self):
        done = self.run_tool('false; echo went on')
        self.assertEqual(done.returncode, 1)
        self.assertNotIn('went on', done.stdout)

    def test_a_cancelled_step_stops_every_command(self):
        with subprocess.Popen([*TOOL, STAYS, STAYS], cwd=self.root, stdout=subprocess.PIPE, text=True) as step:
            # The tool's own line comes once it has started them all.
            self.assertEqual(sorted(step.stdout.readline() for _ in range(3)),
                             ['Started 2 commands side by side\n', 'ready\n', 'ready\n'])
            step.send_signal(signal.SIGTERM)
            self.assertEqual(step.communicate(timeout=60), ('', None))
        self.assertEqual(step.returncode, 128 + signal.SIGTERM)

    def test_the_package_jobs_start_no_background_command_of_their_own(self):
        for name in ('.github/workflows/package.yml', 'tools/releases/build-arch.sh'):
            text = (ROOT / name).read_text()
            self.assertNotRegex(text, r'[^&>]&(?: \w+=\$!|\n)')
            self.assertIn('tools/ci/side_by_side.py', text)


if __name__ == '__main__':
    unittest.main()

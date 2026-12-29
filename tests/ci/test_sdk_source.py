"""tools/ci/download-sdk-source.sh starts a hanging download over once, and never cuts the second try off."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SOURCE = 'build/dependencies/aws-sdk-cpp'


class SdkSource(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        for name in ('tools/ci/download-sdk-source.sh', 'tools/ci/sdk-source.sh', 'cmake/dependency-lock.json'):
            (self.root / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / name, self.root / name)
        (self.root / 'tools/verify_dependencies.py').write_text('print("verified", *__import__("sys").argv[1:])\n')
        self.bin = self.root / 'bin'
        self.bin.mkdir()
        self.limit(90)

    def limit(self, seconds):
        """The first try gets this long instead of 90 seconds."""
        text = (ROOT / 'tools/ci/download-sdk-source.sh').read_text()
        self.assertEqual(text.count('time.monotonic() + 90'), 1)
        (self.root / 'tools/ci/download-sdk-source.sh').write_text(text.replace('time.monotonic() + 90', f'time.monotonic() + {seconds}'))

    def tool(self, name, body):
        (self.bin / name).write_text('#!/bin/sh\n' + body + '\n')
        (self.bin / name).chmod(0o755)

    def git(self, submodules):
        """A git whose clone leaves files behind, and whose submodule download does what the test says."""
        self.tool('git', f'''echo "$1" >> {self.root}/commands
case " $* " in
  *" clone "*) mkdir -p {SOURCE}; test ! -e {SOURCE}/partial || exit 128; : > {SOURCE}/partial ;;
  *" submodule "*) echo try >> {self.root}/tries; tries=$(wc -l < {self.root}/tries)
    {submodules} ;;
esac''')

    def run_script(self):
        return subprocess.run(['bash', 'tools/ci/download-sdk-source.sh'], cwd=self.root, capture_output=True, text=True, timeout=60,
                              env={'PATH': f'{self.bin}:/usr/bin:/bin'})

    def tries(self):
        return len((self.root / 'tries').read_text().splitlines())

    def test_a_usual_download_runs_once_and_is_verified(self):
        self.git(':')
        done = self.run_script()
        self.assertEqual((done.returncode, done.stdout, done.stderr), (0, f'verified {SOURCE}\n', ''))
        self.assertEqual(self.tries(), 1)

    def test_a_hanging_download_starts_over_and_a_slow_one_may_finish(self):
        self.limit(3)
        self.git('if [ $tries = 1 ]; then sleep 600; else sleep 5; fi')
        done = self.run_script()
        self.assertEqual((done.returncode, done.stdout), (0, f'verified {SOURCE}\n'), done.stderr)
        self.assertIn('Downloading the AWS SDK source again', done.stderr)
        self.assertEqual(self.tries(), 2)

    def test_nothing_of_a_stopped_download_goes_on(self):
        # The first try ignores a polite request to stop, or fails and leaves a helper at work.
        # The second fails if it still finds it working.
        work = f"trap '' TERM; for i in $(seq 100); do echo >> {self.root}/work; sleep 0.1; done"
        for first in (work, f'({work}) & sleep 1; exit 7'):
            with self.subTest(first=first):
                for name in ('tries', 'work'):
                    (self.root / name).unlink(missing_ok=True)
                shutil.rmtree(self.root / SOURCE, ignore_errors=True)
                self.limit(3)
                self.git(f'''if [ $tries = 1 ]; then {first}
    else before=$(wc -l < {self.root}/work); sleep 1; test $before = $(wc -l < {self.root}/work) || exit 9; fi''')
                done = self.run_script()
                self.assertEqual((done.returncode, done.stdout), (0, f'verified {SOURCE}\n'), done.stderr)
                self.assertEqual(self.tries(), 2)

    def test_a_failure_beside_the_download_stops_it(self):
        self.git('sleep 600')
        # This only returns once nobody holds the output open, like a CI step.
        done = subprocess.run(['python3', ROOT / 'tools/ci/side_by_side.py', 'bash tools/ci/download-sdk-source.sh',
                               f'until [ -e {self.root}/tries ]; do sleep 0.1; done; exit 3'], cwd=self.root,
                              capture_output=True, text=True, timeout=60, env={'PATH': f'{self.bin}:/usr/bin:/bin'})
        self.assertEqual(done.returncode, 3, done.stderr)
        self.assertEqual(self.tries(), 1)

    def test_a_download_that_fails_twice_fails_the_step(self):
        self.git('exit 7')
        done = self.run_script()
        self.assertEqual((done.returncode, done.stdout), (7, ''))
        self.assertEqual(self.tries(), 2)

    def test_a_directory_that_was_there_before_is_never_deleted(self):
        self.git(':')
        (self.root / SOURCE).mkdir(parents=True)
        (self.root / SOURCE / 'kept').touch()
        self.assertEqual(self.run_script().returncode, 1)
        self.assertTrue((self.root / SOURCE / 'kept').exists())
        shutil.rmtree(self.root / SOURCE)
        (self.root / SOURCE).symlink_to('nowhere')
        self.assertEqual(self.run_script().returncode, 1)
        self.assertTrue((self.root / SOURCE).is_symlink())
        self.assertFalse((self.root / 'commands').exists())


if __name__ == '__main__':
    unittest.main()

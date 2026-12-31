"""packaging/linux/package-updated.sh runs as root on every update (#4571)."""
import os
from pathlib import Path
import subprocess
import tempfile
import time
import unittest

SCRIPT = Path(__file__).parents[2] / "packaging/linux/package-updated.sh"
REPLACED = "/usr/bin/putgd (deleted)"


class PackageUpdatedTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.calls = self.root / "calls"
        self.calls.touch()
        for name in ("bin", "proc", "run/user", "run/systemd/system"):
            (self.root / name).mkdir(parents=True)
        # The owner a test gives a process, and what would be sent to a person's session.
        self.program("stat", 'cat "$3/owner"')
        self.program("systemd-run", f'echo "$@" >> "{self.calls}"')
        # The script itself takes no paths from outside, so its two fixed roots are moved here.
        text = SCRIPT.read_text().replace("/proc/", f"{self.root}/proc/").replace("/run/", f"{self.root}/run/")
        text = text.replace("[ -S ", "[ -e ")
        self.script = self.root / "script"
        self.script.write_text(text)

    def program(self, name, body):
        path = self.root / "bin" / name
        path.write_text(f"#!/bin/sh\n{body}\n")
        path.chmod(0o755)

    def process(self, pid, exe, owner, session=True):
        (self.root / f"proc/{pid}").mkdir()
        (self.root / f"proc/{pid}/exe").symlink_to(exe)
        (self.root / f"proc/{pid}/owner").write_text(f"{owner}\n")
        if session:
            (self.root / f"run/user/{owner}").mkdir(exist_ok=True)
            (self.root / f"run/user/{owner}/bus").touch()

    def run_script(self):
        done = subprocess.run(["sh", self.script], env={"PATH": f"{self.root}/bin:{os.environ['PATH']}"},
                              capture_output=True, text=True, timeout=20)
        self.assertEqual((done.returncode, done.stdout, done.stderr), (0, "", ""))
        return self.calls.read_text().splitlines()

    def test_tells_each_person_once(self):
        self.process(101, REPLACED, 1000)
        self.process(102, REPLACED, 1000)
        self.process(103, REPLACED, 1001)
        calls = self.run_script()
        self.assertEqual(sorted(call.split()[1] for call in calls), ["--machine=1000@.host", "--machine=1001@.host"])
        for call in calls:
            self.assertTrue(call.startswith("--user "))
            self.assertTrue(call.endswith(" /usr/bin/putgd-launcher --package-updated"))

    def test_quiet_when_nobody_runs_the_old_version(self):
        self.process(101, "/usr/bin/putgd", 1000)
        self.process(102, "/home/someone/putgd (deleted)", 1000)
        self.process(103, "/usr/bin/putgd-ui (deleted)", 1000)
        self.assertEqual(self.run_script(), [])

    def test_quiet_without_a_session(self):
        self.process(101, REPLACED, 1000, session=False)
        self.process(102, REPLACED, 0)
        self.process(103, REPLACED, "1000;id")
        self.assertEqual(self.run_script(), [])

    def test_quiet_without_systemd(self):
        self.process(101, REPLACED, 1000)
        (self.root / "run/systemd/system").rmdir()
        self.assertEqual(self.run_script(), [])

    def test_a_failure_stays_silent(self):
        self.program("systemd-run", "echo broken >&2; exit 1")
        self.process(101, REPLACED, 1000)
        self.assertEqual(self.run_script(), [])

    def test_a_session_that_hangs_ends_with_the_callers_limit(self):
        self.program("systemd-run", "exec sleep 30")
        self.process(101, REPLACED, 1000)
        start = time.monotonic()
        done = subprocess.run(["timeout", "2", "sh", self.script], env={"PATH": f"{self.root}/bin:{os.environ['PATH']}"},
                              capture_output=True, timeout=20)
        self.assertEqual(done.returncode, 124)
        self.assertLess(time.monotonic() - start, 10)

    def test_every_package_sets_the_limit(self):
        repository = SCRIPT.parents[2]
        for name in ("packaging/linux/CMakeLists.txt", "packaging/arch/putgd-updated.hook"):
            self.assertRegex((repository / name).read_text(), r"timeout 2 (/bin/)?sh /usr/share/putgd/package-updated\.sh")


if __name__ == "__main__":
    unittest.main()

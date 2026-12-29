"""Package installs on a hosted runner never wait long for one slow Ubuntu mirror (#4136).

The mirror that held `contracts` for 23 minutes never stopped sending: it sent 50 to 100 kB/s, so no
silence limit ended the attempt. The steps run here as the workflows have them, with a pretend apt-get."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import textwrap
import unittest

ROOT = Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / '.github/workflows'
CONTRACTS = ('contracts', 'contracts-surface')
INSTALL = 'tools/ci/install-packages.sh'
# Downloads from a mirror named slow never end, and print a line all the while.
APT_GET = '''#!/bin/bash
mirror=$(head -n 1 "$PUTGD_APT_ROOT/putgd-mirrors.txt" | cut -f1)
case " $* " in *" --download-only "*) step=download ;; *" update "*) step=update ;; *) step=install ;; esac
echo "$step $mirror" >> "$CALLS"
if [ "$step" = download ]; then
  while [[ $mirror == *slow* ]]; do echo "Get:1 $mirror"; sleep 0.1; done
fi
'''


def job(workflow, name):
    text = (WORKFLOWS / workflow).read_text()
    return re.search(rf'^  {name}:\n(.*?)(?=^  [\w-]+:\n|\Z)', text, re.S | re.M)[1]


def install_step(workflow, name):
    """Environment and commands of the one step of the job that installs packages."""
    found = [step for step in re.split(r'^      - ', job(workflow, name), flags=re.M) if INSTALL in step]
    assert len(found) == 1, f'{workflow} {name}: {len(found)} steps install packages'
    env = re.search(r'^        env:\n((?:          .*\n)+)', found[0], re.M)
    block = re.search(r'^        run: \|\n((?:          .*\n)+)', found[0], re.M)
    line = re.search(r'^        run: (.*)', found[0], re.M)
    return {'env': dict(re.findall(r"^ +(\w+): '?([^'\n]*)'?$", env[1], re.M)) if env else {},
            'run': textwrap.dedent(block[1]) if block else line[1]}


class HostedPackages(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.root)
        self.bin = self.root / 'bin'
        self.bin.mkdir()
        self.calls = self.root / 'calls'
        self.calls.touch()

    def program(self, name, text='#!/bin/bash\n'):
        (self.bin / name).write_text(text)
        (self.bin / name).chmod(0o755)

    def install(self, mirrors):
        """Run the contracts job's install with these ranked mirrors, and a limit of a second instead of its own."""
        step = install_step('ci.yml', 'contracts')
        self.program('apt-get', APT_GET)
        self.program('dpkg')
        # The probe of the last-resort mirrors: every one of them answers.
        self.program('curl', '#!/bin/bash\necho 5000000\n')
        self.program('sudo', '#!/bin/bash\nwhile [[ $1 == -* ]]; do shift; done\nexec "$@"\n')
        (self.root / 'putgd-mirrors.txt').write_text(
            ''.join(f'http://{name}/ubuntu/\tpriority:{n}\n' for n, name in enumerate(mirrors, 1)))
        (self.root / 'putgd-mirrors.txt.usable').write_text(f'{len(mirrors)}\n')
        command = step['run'][step['run'].index('sudo --preserve-env'):]
        environment = {**os.environ, **step['env'], 'PATH': f'{self.bin}:{os.environ["PATH"]}', 'CALLS': str(self.calls),
                       'PUTGD_APT_ROOT': str(self.root), 'PUTGD_PKG_TIMEOUT': '1', 'PUTGD_PKG_BACKOFF': '0'}
        environment.pop('GITHUB_STEP_SUMMARY', None)
        done = subprocess.run(['bash', '-e', '-c', command], cwd=ROOT, env=environment, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        return done, [line.split() for line in self.calls.read_text().splitlines()]

    @unittest.skipIf(shutil.which('dnf'), 'the installer would use the real dnf here')
    def test_a_slow_mirror_is_left_for_the_next_one(self):
        done, calls = self.install(['slow.example', 'good.example'])
        self.assertEqual(done.returncode, 0, done.stdout)
        self.assertEqual([mirror for step, mirror in calls if step == 'download'],
                         ['http://slow.example/ubuntu/', 'http://good.example/ubuntu/'], done.stdout)
        self.assertEqual(calls[-1][0], 'install')
        self.assertIn('ran over the 1 s attempt limit', done.stdout)

    @unittest.skipIf(shutil.which('dnf'), 'the installer would use the real dnf here')
    def test_other_mirrors_take_over_when_every_ranked_one_is_slow(self):
        done, calls = self.install([f'slow{n}.example' for n in range(4)])
        self.assertEqual(done.returncode, 0, done.stdout)
        downloads = [mirror for step, mirror in calls if step == 'download']
        self.assertEqual(downloads[:-1], [f'http://slow{n}.example/ubuntu/' for n in range(3)], done.stdout)
        self.assertIn(downloads[-1], (ROOT / 'tools/ci/apt-last-resort-mirrors.txt').read_text().splitlines())
        self.assertEqual(calls[-1][0], 'install')

    def test_both_contract_jobs_rank_the_mirrors_first_and_give_up_early(self):
        first, second = (install_step('ci.yml', name) for name in CONTRACTS)
        self.assertEqual(first['env'], second['env'])
        commands = [[line for line in step['run'].splitlines() if not line.startswith('#')] for step in (first, second)]
        self.assertEqual(*commands)
        self.assertEqual(commands[0][:2], ['sudo python3 tools/ci/hosted_apt_mirrors.py', 'sudo bash tools/ci/ubuntu-mirrors.sh'])
        limits = {name: value for name, value in first['env'].items() if name.startswith('PUTGD_')}
        # sudo drops every variable that isn't named.
        kept = commands[0][2].partition('--preserve-env=')[2].split()[0].split(',')
        self.assertEqual(set(kept), {'GITHUB_STEP_SUMMARY', *limits})
        self.assertLessEqual(int(limits['PUTGD_PKG_TIMEOUT']), 120)
        # Every attempt and the last resort together still end well before the shorter job's own limit.
        attempts, wait = int(limits['PUTGD_PKG_ATTEMPTS']), int(limits['PUTGD_PKG_BACKOFF'])
        longest = attempts * int(limits['PUTGD_PKG_TIMEOUT']) + wait * (2 ** (attempts - 1) - 1) + int(limits['PUTGD_PKG_LAST_RESORT_TIMEOUT'])
        shortest = min(int(re.search(r'^    timeout-minutes: (\d+)', job('ci.yml', name), re.M)[1]) for name in CONTRACTS)
        self.assertLess(longest, 60 * shortest * 2 / 3)

    def test_rpm_tools_the_runner_has_are_not_installed_again(self):
        tools = ('rpm2cpio', 'cpio')
        run = install_step('package.yml', 'sbom')['run']
        for present in (tools, tools[:1], tools[1:], ()):
            for installs in (True, False):
                with self.subTest(present=present, installs=installs):
                    for tool in tools:
                        (self.bin / tool).unlink(missing_ok=True)
                    for tool in present:
                        self.program(tool)
                    # The installer either brings both tools, or says it worked and brings none.
                    self.program('sudo', '#!/bin/bash\necho "$*" >> "$CALLS"\n' + ''.join(
                        f'printf "#!/bin/bash\\n" > {self.bin / tool}; /bin/chmod +x {self.bin / tool}\n' for tool in tools if installs))
                    self.calls.write_text('')
                    done = subprocess.run(['/bin/bash', '-e', '-c', run], env={'PATH': str(self.bin), 'CALLS': str(self.calls)},
                                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
                    complete = present == tools
                    self.assertEqual(INSTALL in self.calls.read_text(), not complete)
                    self.assertEqual(done.returncode, 0 if complete or installs else 1, done.stdout)
                    self.assertEqual('is missing' in done.stdout, not complete and not installs)


if __name__ == '__main__':
    unittest.main()

import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

spec = importlib.util.spec_from_file_location('provision', Path(__file__).with_name('provision_runtime.py'))
provision = importlib.util.module_from_spec(spec)
spec.loader.exec_module(provision)


class CryptoSourceTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.source = self.root / 'source'
        self.source.mkdir()
        self.package = self.source / 'packages/crypto'
        (self.package / 'src').mkdir(parents=True)
        (self.package / 'src/index.ts').write_text('export const selected = true;\n')
        (self.package / 'package.json').write_text(json.dumps({'name': '@protontech/crypto', 'version': '2.0.1', 'license': 'GPL-3.0'}))
        (self.source / 'LICENSE').write_text('Synthetic license fixture\n')
        (self.source / 'README.md').write_text('Synthetic source fixture\n')
        self.git('init', '-q')
        self.git('add', '--', 'packages', 'LICENSE', 'README.md')
        self.git('-c', 'user.name=Fixture', '-c', 'user.email=fixture@invalid', 'commit', '-qm', 'fixture')
        self.lock = {'cryptoVersion': '2.0.1', 'cryptoRegistryBootstrapVersion': '2.0.0', 'cryptoSourceUrl': 'https://github.com/ProtonMail/WebPackages.git',
                     'cryptoSourceReference': self.git('rev-parse', 'HEAD').strip(),
                     'cryptoLicenseSha256': hashlib.sha256((self.source / 'LICENSE').read_bytes()).hexdigest()}
        self.work = self.root / 'build'
        self.target = self.work / 'node_modules/@protontech/crypto'
        (self.target / 'src').mkdir(parents=True)
        (self.target / 'src/obsolete.ts').write_text('obsolete bootstrap code')
        (self.target / 'node_modules').mkdir()
        (self.target / 'node_modules/keep').write_text('locked dependency')
        (self.work / 'package-lock.json').write_text(json.dumps({'packages': {
            '': {}, 'node_modules/@protontech/crypto': {'version': '2.0.0', 'integrity': 'sha512-synthetic'}}}))

    def git(self, *args):
        return subprocess.run(['git', '-C', str(self.source), *args], check=True,
                              capture_output=True, text=True).stdout

    def test_explicit_source_replaces_bootstrap_and_preserves_locked_dependencies(self):
        record = provision.apply_crypto_source(self.work, self.source, self.lock)
        self.assertFalse((self.target / 'src/obsolete.ts').exists())
        self.assertTrue((self.target / 'src/index.ts').is_file())
        self.assertEqual((self.target / 'node_modules/keep').read_text(), 'locked dependency')
        self.assertEqual(record['registryVersion'], '2.0.0')
        self.assertEqual(record['version'], '2.0.1')
        self.assertEqual((self.target / 'LICENSE').read_bytes(), (self.source / 'LICENSE').read_bytes())

    def test_wrong_source_commit_is_rejected_before_replacement(self):
        self.lock['cryptoSourceReference'] = '0' * 40
        with self.assertRaisesRegex(ValueError, 'commit'):
            provision.apply_crypto_source(self.work, self.source, self.lock)
        self.assertTrue((self.target / 'src/obsolete.ts').exists())

    def test_dirty_source_is_rejected_before_replacement(self):
        (self.package / 'src/index.ts').write_text('modified')
        with self.assertRaises((ValueError, subprocess.CalledProcessError)):
            provision.apply_crypto_source(self.work, self.source, self.lock)
        self.assertTrue((self.target / 'src/obsolete.ts').exists())

    def test_ignored_dependency_is_rejected_before_replacement(self):
        (self.source / '.git/info/exclude').write_text('node_modules/\n')
        ignored = self.package / 'src/node_modules/openpgp'
        ignored.mkdir(parents=True)
        (ignored / 'index.js').write_text('export const shadow = true;')
        with self.assertRaisesRegex(ValueError, 'dirty'):
            provision.apply_crypto_source(self.work, self.source, self.lock)
        self.assertTrue((self.target / 'src/obsolete.ts').exists())

    def test_wrong_bootstrap_version_is_rejected_before_replacement(self):
        self.lock['cryptoRegistryBootstrapVersion'] = '9.9.9'
        with self.assertRaisesRegex(ValueError, 'bootstrap'):
            provision.apply_crypto_source(self.work, self.source, self.lock)
        self.assertTrue((self.target / 'src/obsolete.ts').exists())

    def test_symlink_source_root_is_rejected_before_replacement(self):
        original = self.package / 'src'
        original.rename(self.package / 'original-src')
        original.symlink_to('original-src', target_is_directory=True)
        with self.assertRaisesRegex(ValueError, 'dirty|symlink'):
            provision.apply_crypto_source(self.work, self.source, self.lock)
        self.assertTrue((self.target / 'src/obsolete.ts').exists())

    def test_wrong_license_text_is_rejected_before_replacement(self):
        self.lock['cryptoLicenseSha256'] = '0' * 64
        with self.assertRaisesRegex(ValueError, 'license'):
            provision.apply_crypto_source(self.work, self.source, self.lock)
        self.assertTrue((self.target / 'src/obsolete.ts').exists())


class DownloadTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        (self.root / 'bin').mkdir()
        (self.root / 'work').mkdir()
        self.copy = self.root / 'new/copy'
        source = self.root / 'source'
        for name in ('cli/a', 'web/b', 'LICENSE'):
            (source / name).parent.mkdir(parents=True, exist_ok=True)
            (source / name).write_text(name)
        for args in (['init', '-q'], ['config', 'uploadpack.allowFilter', 'true'], ['add', '-A'],
                      ['-c', 'user.name=Fixture', '-c', 'user.email=fixture@invalid', 'commit', '-qm', 'fixture']):
            subprocess.run(['git', '-C', str(source), *args], check=True)
        self.commit = subprocess.check_output(['git', '-C', str(source), 'rev-parse', 'HEAD'], text=True).strip()

    def stand_in(self, name, command, script):
        """A program that runs the script before the real one when it is called with this command."""
        path = self.root / 'bin' / name
        path.write_text(f'''#!/bin/bash
case "$*" in "{command}"*)
  echo >> {self.root}/tries; tries=$(wc -l < {self.root}/tries)
  {script};;
esac
exec {shutil.which(name) or 'true'} "$@"
''')
        path.chmod(0o755)

    def call(self, code):
        program = f'''import importlib.util, pathlib
spec = importlib.util.spec_from_file_location('provision', {spec.origin!r})
provision = importlib.util.module_from_spec(spec)
spec.loader.exec_module(provision)
{code}
print('done')
'''
        # Like a CI step, this waits until nobody holds the output open.
        return subprocess.run([sys.executable, '-c', program], capture_output=True, text=True, timeout=30,
                              env=os.environ | {'PATH': f"{self.root / 'bin'}:{os.environ['PATH']}", 'PYTHONPATH': str(Path(spec.origin).parent)})

    def fetch(self, limit=60):
        return self.call(f"provision.FIRST_TRY_SECONDS = {limit}\n"
                         f"provision.fetch_source({'file://' + str(self.root / 'source')!r}, {self.commit!r}, ['cli'], pathlib.Path({str(self.copy)!r}))")

    def tries(self):
        return len((self.root / 'tries').read_text().splitlines())

    def test_a_usual_download_takes_one_try_and_only_the_named_directories(self):
        self.stand_in('git', 'clone', ':')
        done = self.fetch()
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(self.tries(), 1)
        self.assertEqual(sorted(path.name for path in self.copy.iterdir()), ['.git', 'LICENSE', 'cli'])
        self.assertEqual([path.name for path in self.copy.parent.iterdir()], ['copy'])

    def test_a_hanging_download_starts_over_and_a_slow_one_may_finish(self):
        # The files come with the checkout, so that can hang too. A helper of the stopped git
        # lives on, here until the test has ended. Each command of the first try gets three seconds here instead of 60.
        for command in ('clone', 'checkout'):
            with self.subTest(command=command):
                shutil.rmtree(self.copy, ignore_errors=True)
                (self.root / 'tries').unlink(missing_ok=True)
                self.stand_in('git', command, f'''if [ $tries = 1 ]; then
    (for i in $(seq 600); do [ -e {self.root} ] || exit; sleep 0.1; done) &
    printf hanging; exec sleep 600
  else sleep 5; fi''')
                done = self.fetch(limit=3)
                self.assertEqual(done.returncode, 0, done.stderr)
                self.assertRegex(done.stdout, r'hanging\n::warning::Downloading file://.* again\n(.*\n)*done\n$')
                self.assertEqual(self.tries(), 2)
                self.assertEqual(sorted(path.name for path in self.copy.iterdir()), ['.git', 'LICENSE', 'cli'])
                self.assertEqual([path.name for path in self.copy.parent.iterdir()], ['copy'])

    def test_a_download_that_fails_twice_stops_the_build(self):
        self.stand_in('git', 'clone', 'exit 7')
        self.assertNotEqual(self.fetch().returncode, 0)
        self.assertEqual(self.tries(), 2)

    def test_packages_are_installed_again_once_and_never_when_offline(self):
        # An installation that hangs is stopped; here after three seconds instead of 60. The second may be slower.
        hangs = 'if [ $tries = 1 ]; then exec sleep 600; else sleep 5; fi'
        for script, offline, works, tries in ((':', False, True, 1), ('[ $tries = 2 ] || exit 152', False, True, 2),
                                              (hangs, False, True, 2), ('exit 152', False, False, 2),
                                              ('exit 152', True, False, 1)):
            with self.subTest(script=script, offline=offline):
                (self.root / 'tries').unlink(missing_ok=True)
                self.stand_in('npm', 'ci --ignore-scripts', f'echo "$*" > {self.root}/arguments; {script}; exit 0')
                done = self.call(f"provision.FIRST_TRY_SECONDS = {3 if script == hangs else 60}\n"
                                 f"provision.install_packages(pathlib.Path({str(self.root / 'work')!r}), {offline})")
                self.assertEqual((done.returncode == 0, self.tries()), (works, tries), done.stderr)
                self.assertEqual('--offline' in (self.root / 'arguments').read_text(), offline)


if __name__ == '__main__':
    unittest.main()

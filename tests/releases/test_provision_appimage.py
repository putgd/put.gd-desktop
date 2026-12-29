"""The AppImage's pinned sources: which ones, and which of their files, each kind of run downloads."""
import importlib.util
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location('provision_appimage', ROOT / 'tools/releases/provision-appimage.py')
provision = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(provision)


class Checkouts(unittest.TestCase):
    def setUp(self):
        self.lock = provision.pins(ROOT)

    def sources(self, skip_build):
        return {name: (item, files) for name, item, files in provision.checkouts(self.lock, skip_build)}

    def test_every_license_source_of_the_image_is_downloaded_at_its_pin(self):
        named = set(re.findall(r'--license-source build/dependencies/appimage/(\S+)',
                               (ROOT / 'tools/releases/build-appimage.sh').read_text()))
        for skip_build in (False, True):
            sources = self.sources(skip_build)
            self.assertEqual(named - set(sources), set())
            for item, _ in sources.values():
                self.assertRegex(item['commit'], r'^[0-9a-f]{40}$')

    def test_a_restored_icu_still_gets_its_license_and_every_file_the_patch_changes(self):
        patched = re.findall(r'(?m)^\+\+\+ b(/\S+)', (ROOT / 'packaging/appimage/icu-23572.patch').read_text())
        self.assertTrue(patched)
        self.assertLessEqual({'/icu4c/LICENSE', *patched}, set(self.sources(True)['icu'][1]))
        self.assertIsNone(self.sources(False)['icu'][1])

    def test_only_the_bundled_languages_are_downloaded(self):
        data = self.lock['tessdata_fast']
        self.assertEqual(set(self.sources(True)['tessdata_fast'][1]),
                         {'/LICENSE', '/' + data['file'], *('/' + name for name in data['scriptFiles'])})


class Download(unittest.TestCase):
    """Against a local repository, with a stand-in in front of the real git."""

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        source, self.bin = self.root / 'source', self.root / 'bin'
        self.bin.mkdir()
        git = ('git', '-C', str(source), '-c', 'user.name=t', '-c', 'user.email=t@example.test')
        subprocess.run(['git', 'init', '-q', str(source)], check=True)
        for name in ('LICENSE', 'large'):
            (source / name).write_text(name)
        subprocess.run([*git, 'add', '.'], check=True)
        subprocess.run([*git, 'commit', '-qm', 'one'], check=True)
        subprocess.run([*git, 'config', 'uploadpack.allowFilter', 'true'], check=True)
        self.item = {'repository': source.as_uri(), 'commit': subprocess.check_output(
            [*git, 'rev-parse', 'HEAD'], text=True).strip()}

    def checkout(self, action, command='fetch --depth'):
        """Run ACTION before each git COMMAND. The first try gets two seconds here instead of 60."""
        (self.bin / 'git').write_text(f"""#!/bin/sh
case " $* " in *' {command} '*)
  echo try >> {self.root}/tries; tries=$(wc -l < {self.root}/tries)
  {action} ;;
esac
exec {shutil.which('git')} "$@"
""")
        (self.bin / 'git').chmod(0o755)
        with patch.dict(os.environ, PATH=f'{self.bin}:{os.environ["PATH"]}'), patch.object(provision, 'FIRST_TRY_SECONDS', 2):
            provision.checkout(self.item, self.root / 'copy', ('/LICENSE',))

    def tries(self):
        return len((self.root / 'tries').read_text().splitlines())

    def files(self):
        return sorted(path.name for path in (self.root / 'copy').iterdir())

    def test_a_usual_download_takes_one_try_and_only_the_named_files(self):
        self.checkout(':')
        self.assertEqual((self.tries(), self.files()), (1, ['.git', 'LICENSE']))
        self.assertEqual(sorted(path.name for path in self.root.iterdir()), ['bin', 'copy', 'source', 'tries'])

    def test_a_hanging_download_starts_over_and_a_slow_one_may_finish(self):
        # The files come with the checkout, so that can hang too. A helper of the stopped git goes on
        # writing for three seconds, while the second try runs.
        for command in ('fetch --depth', 'checkout --detach'):
            with self.subTest(command=command):
                self.checkout('''if [ $tries = 1 ]; then
    (for i in $(seq 30); do mkdir -p "$2/.git"; : > "$2/late"; : > "$2/.git/index.lock"; sleep 0.1; done) &
    exec sleep 600
  else sleep 4; fi''', command)
                self.assertEqual((self.tries(), self.files()), (2, ['.git', 'LICENSE']))
                self.assertFalse((self.root / 'copy/.git/index.lock').exists())
                shutil.rmtree(self.root / 'copy')
                (self.root / 'tries').unlink()

    def test_a_download_that_fails_twice_or_brings_another_commit_stops_the_job(self):
        with self.assertRaises(subprocess.CalledProcessError):
            self.checkout('exit 7')
        self.assertEqual(self.tries(), 2)
        shutil.rmtree(self.root / 'copy')
        self.item['commit'] = 'HEAD'
        with self.assertRaises(ValueError):
            self.checkout(':')


if __name__ == '__main__':
    unittest.main()

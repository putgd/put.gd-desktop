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
    """Against a local repository; git and timeout are stand-ins in front of the real ones."""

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
        # The limit runs 60 times faster here.
        self.tool('timeout', f'shift; limit=$1; shift; exec {shutil.which("timeout")} "$((limit / 60))" "$@"')

    def tool(self, name, body):
        (self.bin / name).write_text('#!/bin/sh\n' + body + '\n')
        (self.bin / name).chmod(0o755)

    def checkout(self, fetch):
        self.tool('git', f"""case " $* " in *' fetch --depth '*)
  echo try >> {self.root}/tries; tries=$(wc -l < {self.root}/tries)
  {fetch} ;;
esac
exec {shutil.which('git')} "$@\"""")
        with patch.dict(os.environ, PATH=f'{self.bin}:{os.environ["PATH"]}'):
            provision.checkout(self.item, self.root / 'copy', ('/LICENSE',))

    def tries(self):
        return len((self.root / 'tries').read_text().splitlines())

    def test_a_usual_download_takes_one_try_and_only_the_named_files(self):
        self.checkout(':')
        self.assertEqual(self.tries(), 1)
        self.assertEqual([path.name for path in (self.root / 'copy').iterdir() if path.name != '.git'], ['LICENSE'])

    def test_a_hanging_download_starts_over_and_a_slow_one_may_finish(self):
        self.checkout('if [ $tries = 1 ]; then sleep 600; else sleep 3; fi')
        self.assertEqual(self.tries(), 2)
        self.assertEqual((self.root / 'copy/LICENSE').read_text(), 'LICENSE')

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

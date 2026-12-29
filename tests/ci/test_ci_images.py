"""The two jobs every build and test waits for: which images to use, and which jobs to run."""
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/ci'))
import ci_images  # noqa: E402


def small_checkout(workflow, job, target):
    """Copy to TARGET only the files the job's checkout asks for."""
    text = (ROOT / '.github/workflows' / workflow).read_text()
    steps = re.search(rf'^  {job}:\n(.*?)(?=^  \S|\Z)', text, re.S | re.M)[1]
    listed = re.search(r'sparse-checkout: \|\n((?: {12}/\S+\n)+) {10}sparse-checkout-cone-mode: false\n', steps)[1]
    for path in listed.split():
        source, copy = ROOT / path[1:], target / path[1:]
        copy.parent.mkdir(parents=True, exist_ok=True)
        if path.endswith('/'):
            shutil.copytree(source, copy, ignore=shutil.ignore_patterns('__pycache__'))
        else:
            shutil.copy2(source, copy)


class ImagePlan(unittest.TestCase):
    def test_the_lookup_has_every_file_it_names_the_images_from(self):
        with tempfile.TemporaryDirectory() as folder:
            small_checkout('ci-images.yml', 'plan', Path(folder))
            self.assertEqual(ci_images.plan('registry', '2026w01', False, Path(folder)),
                             ci_images.plan('registry', '2026w01', False))

    def test_a_missing_image_falls_back_to_an_earlier_week_or_is_built(self):
        names = ['linux-24.04', 'sanitizers', 'appimage', 'pipewire']
        tags = {name: [f'registry:{ci_images.tag(ci_images.load(), name, week)}'
                       for week in ('2026w02', '2026w01', '2025w52', '2025w51', '2025w50', '2025w49')] for name in names}
        there = {tags['linux-24.04'][0], tags['linux-24.04'][1], tags['sanitizers'][2], tags['sanitizers'][3],
                 tags['appimage'][5]}  # five weeks old is too old
        with patch.object(ci_images, 'exists', side_effect=there.__contains__):
            images, missing, stale = ci_images.plan('registry', '2026w02', True, profiles=names)
        self.assertEqual(images, {'linux-24.04': tags['linux-24.04'][0], 'sanitizers': tags['sanitizers'][2],
                                  'appimage': tags['appimage'][0], 'pipewire': tags['pipewire'][0]})
        self.assertEqual((missing, stale), (['appimage', 'pipewire'], ['sanitizers']))

    def test_the_registry_is_asked_about_all_images_at_once(self):
        together = threading.Barrier(len(ci_images.load()['profiles']), timeout=20)
        with patch.object(ci_images, 'exists', side_effect=lambda image: together.wait() >= 0):
            images, missing, stale = ci_images.plan('registry', '2026w01', True)
        self.assertEqual((len(images), missing, stale), (together.parties, [], []))


class JobSelection(unittest.TestCase):
    def test_the_selection_has_every_file_it_runs(self):
        with tempfile.TemporaryDirectory() as folder:
            small_checkout('ci.yml', 'changes', Path(folder))
            tools = Path(folder) / 'tools/ci'
            result = subprocess.run([sys.executable, '-B', '-c', 'import changes, reuse_ci; print(changes.select(None)["build"])'],
                                    cwd=tools, env={'PATH': '/usr/bin:/bin'}, capture_output=True, text=True, timeout=30)
            self.assertEqual((result.stdout, result.stderr), ('True\n', ''))


if __name__ == '__main__':
    unittest.main()

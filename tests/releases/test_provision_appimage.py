"""The AppImage's pinned sources: which ones, and which of their files, each kind of run downloads."""
import importlib.util
import json
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location('provision_appimage', ROOT / 'tools/releases/provision-appimage.py')
provision = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(provision)


class Checkouts(unittest.TestCase):
    def setUp(self):
        self.lock = json.loads((ROOT / 'packaging/appimage/tools.lock.json').read_text())['buildInputs']

    def sources(self, skip_build):
        return {name: (item, files) for name, item, files in provision.checkouts(self.lock, skip_build)}

    def test_every_license_source_of_the_image_is_downloaded_at_its_pin(self):
        named = set(re.findall(r'--license-source build/dependencies/appimage/(\S+)',
                               (ROOT / 'tools/releases/build-appimage.sh').read_text()))
        for skip_build in (False, True):
            sources = self.sources(skip_build)
            # provision-ort.py downloads ONNX Runtime itself.
            self.assertEqual(named - {'onnxruntime'} - set(sources), set())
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


if __name__ == '__main__':
    unittest.main()

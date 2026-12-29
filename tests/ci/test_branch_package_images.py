import pathlib
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2] / 'tools' / 'ci'))
import branch_package_images as branch  # noqa: E402


class BranchPackageImages(unittest.TestCase):
    def test_selected_package_and_catalog_use_verified_image_digests(self):
        tag = 'ghcr.io/example/putgd-ci:image'
        digest = 'sha256:' + 'a' * 64
        with patch.object(branch.ci_images, 'plan', return_value=({'native-archlinux': tag}, [], [])) as plan, \
                patch.object(branch.subprocess, 'check_output', return_value=digest + '\n'):
            self.assertEqual(branch.resolve('archlinux', 'ghcr.io/example/putgd-ci'), {'native-archlinux': tag + '@' + digest})
        self.assertEqual(plan.call_args.kwargs['profiles'], ['linux-26.04', 'native-archlinux'])

    def test_missing_builder_cannot_trigger_an_image_build(self):
        with patch.object(branch.ci_images, 'plan', return_value=({}, ['native-fedora45'], [])), \
                patch.object(branch.subprocess, 'check_output') as docker:
            with self.assertRaisesRegex(ValueError, 'no existing build image for native-fedora45'):
                branch.resolve('fedora45', 'ghcr.io/example/putgd-ci')
        docker.assert_not_called()

    def test_all_formats_include_the_appimage_profile(self):
        self.assertEqual(set(branch.profiles('all')), {
            'linux-26.04', 'native-archlinux', 'appimage', 'native-ubuntu24.04', 'native-ubuntu26.04',
            'native-debian13', 'native-fedora44', 'native-fedora45',
        })

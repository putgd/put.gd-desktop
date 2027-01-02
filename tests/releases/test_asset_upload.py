"""Upload token host restriction and draft-only unfinished asset deletion."""
import contextlib
import io
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/releases'))
import asset_upload


class FakeGitHub:
    repository = 'owner/repo'

    def __init__(self):
        self.assets, self.deleted = {}, []

    def json(self, path, method=None):
        if method == 'DELETE':
            number = int(path.removeprefix('releases/assets/'))
            name = next(name for name, asset in self.assets.items() if asset['id'] == number)
            self.deleted.append((name, self.assets.pop(name)['state']))
            return None
        assert path == 'releases/7', path
        return {'id': 7, 'draft': True, 'assets': [dict(asset) for asset in self.assets.values()]}


class Upload(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='pg-asset-upload-')
        self.addCleanup(temporary.cleanup)
        self.path = Path(temporary.name) / 'complete-source.tar.gz'
        self.path.write_bytes(b'fixture')
        self.github = FakeGitHub()
        self.release = {'id': 7, 'tag_name': 'sources-fixture', 'draft': True,
                        'upload_url': 'https://uploads.github.com/repos/owner/repo/releases/7/assets{?name,label}'}

    def test_the_token_goes_to_no_other_host_and_no_token_means_gh(self):
        for token, url in (('', self.release['upload_url']),
                           ('fixture-token', 'https://uploads.invalid/repos/owner/repo/releases/7/assets'),
                           ('fixture-token', 'http://uploads.github.com/repos/owner/repo/releases/7/assets')):
            with self.subTest(token=bool(token), url=url):
                output = io.StringIO()
                release = {**self.release, 'upload_url': url}
                with patch.object(asset_upload, '_connect', side_effect=AssertionError('must not connect')), \
                        patch.dict(os.environ, {'GH_TOKEN': token}), \
                        patch.object(asset_upload.subprocess, 'run') as gh, \
                        contextlib.redirect_stderr(output), contextlib.redirect_stdout(output):
                    asset_upload.upload(self.github, release, [self.path])
                gh.assert_called_once()
                self.assertNotIn('fixture-token', output.getvalue())

    def test_only_unfinished_files_of_a_draft_are_deleted(self):
        self.github.assets = {name: {'id': number, 'name': name, 'state': state}
                              for number, (name, state) in enumerate(
                                  {'whole': 'uploaded', 'half': 'starter', 'other-half': 'starter'}.items(), 1)}
        release = {**self.github.json('releases/7'), 'author': {'login': 'github-actions[bot]'}}
        expected = {'whole', 'half', 'other-half', 'missing'}
        with contextlib.redirect_stderr(io.StringIO()):
            for change, names in (({'draft': False}, expected), ({'author': {'login': 'someone'}}, expected),
                                  ({'author': None}, expected), ({}, expected - {'other-half'})):
                with self.subTest(change=change, names=names):
                    asset_upload.resume(self.github, {**release, **change}, names)
                    self.assertEqual(self.github.deleted, [])
            resumed = asset_upload.resume(self.github, release, expected)
        self.assertEqual(self.github.deleted, [('half', 'starter'), ('other-half', 'starter')])
        self.assertEqual([asset['name'] for asset in resumed['assets']], ['whole'])


if __name__ == '__main__':
    unittest.main()

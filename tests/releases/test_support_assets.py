"""Linked sources remain complete, immutable and verified before publishing installers."""
import copy
import hashlib
import re
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/releases'))
import support_assets as sources


class API:
    repository = 'owner/repo'

    def __init__(self, release, delivery):
        self.release = release
        self.tag_commit = release['gitCommit']
        self.metadata = {'id': 2, 'tag_name': delivery['tag'], 'draft': False, 'prerelease': True,
                         'author': {'login': 'github-actions[bot]'},
                         'assets': [{'id': i, 'name': name, 'size': item['bytes'], 'state': 'uploaded',
                                     'digest': 'sha256:' + item['sha256'], 'updated_at': 'fixed'}
                                    for i, (name, item) in enumerate(delivery['assets'].items(), 1)]}
        self.after = None
        self.mutations = []
        self.has_tag = self.has_release = True
        self.uploads = []

    def upload(self, api, metadata, paths):
        """Stands in for asset_upload.upload: every file arrives whole."""
        self.uploads += [path.name for path in paths]
        for path in paths:
            data = path.read_bytes()
            self.metadata['assets'].append({'id': 100 + len(self.uploads), 'name': path.name, 'size': len(data),
                                            'state': 'uploaded', 'updated_at': 'later',
                                            'digest': 'sha256:' + hashlib.sha256(data).hexdigest()})

    def json(self, path, **kwargs):
        if kwargs.get('method'):
            self.mutations.append((path, kwargs))
            if kwargs['method'] == 'DELETE':
                number = int(path.removeprefix('releases/assets/'))
                self.metadata['assets'] = [a for a in self.metadata['assets'] if a['id'] != number]
                return None
            if path == 'git/refs':
                self.has_tag = True
                return kwargs['data']
            if path == 'releases':
                self.has_release = True
                self.metadata.update(kwargs['data'])
            if kwargs['method'] == 'PATCH':
                self.metadata.update(kwargs['data'])
            return copy.deepcopy(self.metadata)
        if path.startswith('git/matching-refs/'):
            return [[{'ref': 'refs/tags/' + self.metadata['tag_name']}]] if self.has_tag else [[]]
        if path.startswith('git/ref/'):
            return {'object': {'type': 'commit', 'sha': self.tag_commit}}
        if path.startswith('releases?'):
            return [[copy.deepcopy(self.metadata)]] if self.has_release else [[]]
        if path == 'releases/2' and self.after:
            return copy.deepcopy(self.after)
        return copy.deepcopy(self.metadata)


class Sources(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='pg-sources-test-')
        self.addCleanup(self.temp.cleanup)
        self.fixture('nightly', '26.1026.7-nightly')

    def fixture(self, channel, version):
        self.directory = Path(self.temp.name) / channel
        self.directory.mkdir()
        self.release = {'tag': 'v' + version, 'version': version, 'gitCommit': 'a' * 40, 'channel': channel}
        for suffix in ('-source.tar.gz', '-appimage-complete-source.tar.gz'):
            (self.directory / ('putgd-' + self.release['version'] + suffix)).write_bytes(b'synthetic source')
        (self.directory / ('putgd-gnome50-' + self.release['version'] + '.zip')).write_bytes(b'synthetic extension')
        self.delivery = sources.describe(self.directory, self.release, 'owner/repo')
        self.api = API(self.release, self.delivery)

    def test_nightly_stages_sources_under_the_planned_tag_without_creating_a_ref(self):
        self.api.has_release = False
        sources.publish(self.api, self.delivery, self.release, self.directory)
        self.assertEqual([path for path, _ in self.api.mutations], ['releases', 'releases/2'])
        self.assertEqual(self.api.mutations[0][1]['data']['tag_name'], self.delivery['tag'])

    def test_missing_or_changed_nightly_source_tag_blocks_publication_before_any_write(self):
        self.api.has_release = False
        self.api.has_tag = False
        with self.assertRaisesRegex(ValueError, 'Missing planned source tag'):
            sources.publish(self.api, self.delivery, self.release, self.directory)
        self.api.has_tag = True
        self.api.tag_commit = 'b' * 40
        with self.assertRaisesRegex(ValueError, 'source tag identifies another commit'):
            sources.publish(self.api, self.delivery, self.release, self.directory)
        self.assertFalse(self.api.mutations)

    def test_stable_staging_still_creates_its_source_tag(self):
        self.fixture('stable', '26.1026.7')
        self.api.has_release = self.api.has_tag = False
        sources.publish(self.api, self.delivery, self.release, self.directory)
        self.assertEqual(self.api.mutations[0], ('git/refs', {'method': 'POST',
            'data': {'ref': 'refs/tags/sources-v26.1026.7-files', 'sha': self.release['gitCommit']}}))

    def test_published_sources_are_reused_without_uploads_or_mutation(self):
        with patch.object(sources.subprocess, 'run') as upload:
            result = sources.publish(self.api, self.delivery, self.release, self.directory)
        self.assertEqual(result['gitCommit'], self.release['gitCommit'])
        upload.assert_not_called()
        self.assertFalse(self.api.mutations)

    def test_sources_cannot_be_selected_as_a_nightly_by_the_download_site(self):
        self.assertIsNone(re.search(r'-nightly(\.[1-9][0-9]*)?$', self.delivery['tag']))
        self.assertFalse(self.delivery['tag'].startswith('v'))

    def test_corrupt_local_sources_block_before_any_mutation(self):
        (self.directory / next(iter(self.delivery['assets']))).write_bytes(b'corrupt')
        with self.assertRaisesRegex(ValueError, 'Local source'):
            sources.publish(self.api, self.delivery, self.release, self.directory)
        self.assertFalse(self.api.mutations)

    def test_conflicting_remote_bytes_never_get_replaced(self):
        self.api.metadata['draft'] = True
        self.api.metadata['assets'][0]['digest'] = 'sha256:' + 'b' * 64
        with patch.object(sources.subprocess, 'run') as upload, self.assertRaises(ValueError):
            sources.publish(self.api, self.delivery, self.release, self.directory)
        upload.assert_not_called()
        self.assertFalse(self.api.mutations)

    def test_a_rerun_continues_a_draft_whose_run_died_uploading(self):
        self.api.metadata['draft'] = True
        missing = self.api.metadata['assets'].pop()['name']
        half = self.api.metadata['assets'][0]
        half.update(state='starter', size=0, digest=None)
        with patch.object(sources.asset_upload, 'upload', side_effect=self.api.upload):
            sources.publish(self.api, self.delivery, self.release, self.directory)
        self.assertEqual(self.api.uploads, sorted([missing, half['name']]))
        self.assertEqual([(path, kwargs['method']) for path, kwargs in self.api.mutations],
                         [('releases/assets/1', 'DELETE'), ('releases/2', 'PATCH')])

    def test_a_draft_with_another_file_is_refused_and_loses_nothing(self):
        self.api.metadata['draft'] = True
        self.api.metadata['assets'][0].update(state='starter', size=0, digest=None)
        self.api.metadata['assets'].append({'id': 9, 'name': 'unrelated', 'state': 'starter', 'size': 0})
        with self.assertRaisesRegex(ValueError, 'inventory differs'):
            sources.publish(self.api, self.delivery, self.release, self.directory)
        self.assertFalse(self.api.mutations)

    def test_an_upload_that_arrives_wrong_never_goes_public(self):
        self.api.metadata['draft'] = True
        self.api.metadata['assets'].pop()

        def corrupt(*arguments):
            self.api.upload(*arguments)
            self.api.metadata['assets'][-1]['digest'] = 'sha256:' + 'b' * 64
        with patch.object(sources.asset_upload, 'upload', side_effect=corrupt), \
                self.assertRaisesRegex(ValueError, 'digest differs'):
            sources.publish(self.api, self.delivery, self.release, self.directory)
        self.assertFalse(self.api.mutations)

    def test_missing_or_mutating_public_source_is_rejected(self):
        self.api.metadata['assets'].pop()
        with self.assertRaises(ValueError):
            sources.verify_public(self.api, self.delivery, self.release)
        self.api = API(self.release, self.delivery)
        self.api.after = copy.deepcopy(self.api.metadata)
        self.api.after['assets'][0]['id'] = 999
        with self.assertRaisesRegex(ValueError, 'changed'):
            sources.verify_public(self.api, self.delivery, self.release)

    def test_wrong_identity_extra_files_and_unsafe_names_are_rejected(self):
        for field, value in [('tag', 'v26.1026.7-nightly'), ('repository', 'other/repo'),
                             ('gitCommit', 'b' * 40), ('assets', {'../payload': {}})]:
            with self.subTest(field=field), self.assertRaises(ValueError):
                sources.validate({**self.delivery, field: value}, self.release, 'owner/repo')

    def test_proton_links_must_match_public_checksum_pinned_parts(self):
        asset = self.api.metadata['assets'][0]
        part = {'file': asset['name'], 'bytes': asset['size'], 'sha256': asset['digest'][7:],
                'url': 'https://github.com/owner/repo/releases/download/pinned/' + asset['name']}
        sources.verify_proton(self.api, {'delivery': {'parts': [part]}})
        self.api.metadata['prerelease'] = False
        with self.assertRaisesRegex(ValueError, 'prerelease'):
            sources.verify_proton(self.api, {'delivery': {'parts': [part]}})
        self.api.metadata['prerelease'] = True
        for field, value in [('sha256', 'c' * 64), ('bytes', 0), ('url', 'https://evil.invalid/source'),
                             ('url', 'https://github.com/owner/repo/releases/download/pinned/other')]:
            with self.subTest(field=field), self.assertRaises(ValueError):
                sources.verify_proton(self.api, {'delivery': {'parts': [{**part, field: value}]}})


if __name__ == '__main__':
    unittest.main()

"""Nightlies share one published copy of their third-party sources, and still account for every byte."""
import copy
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/releases'))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import appimage_complete_sources as complete
import shared_sources
from complete_source_fixture import add_inventory, build_source

REPOSITORY = 'owner/repo'
LOCK = complete.ROOT / 'packaging/appimage/runtime-source.json'


def image(version, commit):
    return add_inventory({'build': {'gitCommit': commit * 40, 'version': version},
                          'artifact': {'file': version + '.AppImage', 'sha256': commit * 64}})


class API:
    """Serves the permanent release from a directory of published files."""
    repository = REPOSITORY

    def __init__(self, directory, names):
        self.metadata = {'draft': False, 'prerelease': True, 'assets': [
            {'id': number, 'name': name, 'state': 'uploaded', 'size': (directory / name).stat().st_size,
             'digest': 'sha256:' + complete.sha256(directory / name)} for number, name in enumerate(names, 1)]}
        self.files = {asset['id']: directory / asset['name'] for asset in self.metadata['assets']}

    def json(self, path):
        assert path == 'releases/tags/' + shared_sources.TAG
        return copy.deepcopy(self.metadata)

    def asset_bytes(self, number):
        return self.files[number].read_bytes()


class SharedSources(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='pgsrc-')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.first = image('26.1229.1-nightly', 'a')
        self.output = self.root / 'first'
        self.calls = []
        self.receipt = build_source(self.output, self.first, self.root / 'cache', calls=self.calls,
                                    shared_repository=REPOSITORY)
        self.shared = self.receipt['shared']

    def api(self):
        return API(self.output, (self.shared['manifest'], self.shared['archive']))

    def members(self, path):
        with tarfile.open(path) as packed:
            return {member.name for member in packed}

    def test_both_archives_hold_what_one_full_archive_held(self):
        full = build_source(self.root / 'full', self.first, self.root / 'cache')
        self.assertNotIn('shared', full)
        complete.verify(self.root / 'full', full, self.first)
        complete.verify(self.output, self.receipt, self.first, whole=True)
        own = self.members(self.output / self.receipt['file'])
        third_party = self.members(self.output / self.shared['archive'])
        # Unpacking both into one folder replaces nothing.
        self.assertFalse(own & third_party)
        self.assertEqual(own | third_party, self.members(self.root / 'full' / full['file'])
                         | {'THIRD-PARTY-README.txt', 'THIRD-PARTY-SOURCES.json'})
        with tarfile.open(self.output / self.receipt['file']) as packed:
            readme = packed.extractfile('README.txt').read().decode()
        self.assertIn(self.shared['archive'], readme)
        self.assertIn(self.shared['url'], readme)

    def test_the_next_nightly_downloads_nothing_and_names_the_same_set(self):
        self.assertTrue(self.calls)
        second, output, calls = image('26.1229.2-nightly', 'b'), self.root / 'second', []
        self.assertEqual(complete.find_shared(second, output, LOCK, self.api()), 'published')
        receipt = build_source(output, second, self.root / 'cache', calls=calls, shared_repository=REPOSITORY)
        self.assertEqual((calls, receipt['shared']), ([], self.shared))
        self.assertFalse((output / self.shared['archive']).exists())
        complete.verify(output, receipt, second)
        # A release audit asks for the shared bytes as well.
        with self.assertRaisesRegex(ValueError, 'Shared source archive differs'):
            complete.verify(output, receipt, second, whole=True)

    def test_the_archive_is_the_same_whether_the_set_was_new_or_already_published(self):
        output = self.root / 'repeat'
        self.assertEqual(complete.find_shared(self.first, output, LOCK, self.api()), 'published')
        repeat = build_source(output, self.first, self.root / 'cache', shared_repository=REPOSITORY)
        self.assertEqual(repeat, self.receipt)

    def test_a_changed_component_needs_a_new_set(self):
        changed = image('26.1229.2-nightly', 'b')
        next(item for item in changed['notices']['inventory']['components']
             if item['id'] == 'ubuntu:gtk')['source']['sourceVersion'] = '3.24.41-4ubuntu2'
        output = self.root / 'second'
        self.assertEqual(complete.find_shared(changed, output, LOCK, self.api()), 'new')
        with self.assertRaisesRegex(ValueError, 'cover other components'):
            shared_sources.load_manifest(self.output / self.shared['manifest'], self.shared,
                                         complete.third_party(complete.inventory(changed), self.receipt['runtime']))

    def test_equal_sources_make_equal_files(self):
        again = build_source(self.root / 'again', image('26.1229.2-nightly', 'b'), self.root / 'other-cache',
                             shared_repository=REPOSITORY)
        self.assertEqual(again['shared'], self.shared)

    def test_any_doubt_about_the_shared_release_means_a_full_archive(self):
        def state(change):
            api = self.api()
            change(api)
            return complete.find_shared(self.first, self.root / 'found', LOCK, api)

        def absent(api):
            def fail(path):
                raise subprocess.CalledProcessError(1, 'gh', stderr='gh: Not Found (HTTP 404)')
            api.json = fail

        def republished(**changes):
            def change(api):
                manifest = {**json.loads(api.files[1].read_text()), **changes}
                data = shared_sources.encode(manifest)
                names = shared_sources.names(data, manifest['contents'])
                api.files[1] = self.root / names[0]
                api.files[1].write_bytes(data)
                api.metadata['assets'][0].update(size=len(data), digest='sha256:' + complete.sha256(api.files[1]))
                for asset, name in zip(api.metadata['assets'], names):
                    asset['name'] = name
            return change
        self.assertEqual(state(lambda api: None), 'published')
        for name, change, expected in (
                ('no release yet', absent, 'none'),
                ('draft', lambda api: api.metadata.update(draft=True), 'none'),
                ('empty release', lambda api: api.metadata.update(assets=[]), 'new'),
                ('cannot seed', lambda api: api.metadata.update(assets=[], immutable=True), 'none'),
                ('manifest gone', lambda api: api.metadata['assets'].pop(0), 'none'),
                ('archive gone', lambda api: api.metadata['assets'].pop(), 'none'),
                ('another manifest for the same sources', republished(note='x'), 'published'),
                ('manifest in another format', republished(format='other'), 'none'),
                ('manifest without a file list', republished(files=None), 'none'),
                ('incomplete inventory', republished(files=[{'file': 'foo', 'bytes': 1, 'sha256': 'a' * 64}]), 'none'),
                ('manifest replaced', lambda api: api.metadata['assets'][0].update(digest='sha256:' + '0' * 64), 'none'),
                ('archive replaced', lambda api: api.metadata['assets'][1].update(digest='sha256:' + '0' * 64), 'none'),
                ('manifest upload unfinished', lambda api: api.metadata['assets'][0].update(state='starter'), 'none')):
            with self.subTest(name):
                self.assertEqual(state(change), expected)

    def test_a_reference_must_match_its_files(self):
        manifest = json.loads((self.output / self.shared['manifest']).read_text())
        shared_sources.validate(self.shared)
        for change in ({'tag': 'other'}, {'url': 'https://example.invalid/'}, {'archive': '../archive.tar.gz'},
                       {'assets': {}}, {'manifest': self.shared['manifest'].replace('-source-', '-sources-')}):
            with self.subTest(change=change), self.assertRaises(ValueError):
                shared_sources.validate({**self.shared, **change})
        archive = self.output / self.shared['archive']
        # Even a matching digest cannot excuse a member that differs from the manifest.
        manifest['files'][0]['sha256'] = '0' * 64
        with self.assertRaisesRegex(ValueError, 'files differ'):
            shared_sources.verify_archive(archive, self.shared, manifest)


if __name__ == '__main__':
    unittest.main()

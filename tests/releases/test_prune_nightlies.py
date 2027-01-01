"""Retention is conservative, dependency-aware, and never mutates git tags."""
import copy
import gzip
import hashlib
import io
import json
from pathlib import Path
import subprocess
import sys
import unittest
from unittest.mock import patch
from urllib.error import HTTPError

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/releases'))
import prune_nightlies as prune


def release(tag, number=1, **extra):
    return {'id': number, 'tag_name': tag, 'draft': False, 'prerelease': True,
            'published_at': f'2026-10-31T01:{number:02}:00Z', 'assets': [],
            'author': {'login': 'github-actions[bot]'}, **extra}


class API:
    repository = 'owner/repo'

    def __init__(self, releases):
        self.releases = releases
        self.data = {}
        self.mutations = []

    def json(self, path, **kwargs):
        if kwargs.get('method'):
            self.mutations.append((path, kwargs['method']))
            return None
        assert path == 'releases?per_page=100' and kwargs['paginate']
        return [copy.deepcopy(self.releases[:4]), copy.deepcopy(self.releases[4:])]

    def delete_release(self, release_id):
        self.mutations.append((f'releases/{release_id}', 'DELETE'))

    def asset_bytes(self, asset_id):
        return self.data[asset_id]

    def manifest(self, rel, name, value):
        data = json.dumps(value).encode()
        number = len(self.data) + 1
        self.data[number] = data
        rel['assets'].append({'id': number, 'name': name, 'size': len(data),
                              'state': 'uploaded', 'digest': 'sha256:' + hashlib.sha256(data).hexdigest()})

    def delivery(self, rel, source):
        self.manifest(rel, 'source-delivery.json', {
            'schemaVersion': 1, 'repository': self.repository, 'tag': source['tag_name'],
            'url': f'https://github.com/{self.repository}/releases/tag/{source["tag_name"]}',
            'assets': {'source.tar.gz': {}}})
        source['assets'] = [{'name': 'source.tar.gz'}]


class Retention(unittest.TestCase):
    def setUp(self):
        self.releases = [release(f'v26.1031.{n}-nightly', n) for n in range(1, 8)]
        self.api = API(self.releases)
        self.site = {'repo': self.api.repository, 'nightly': None, 'stable': None}

    def plan(self, indexes=None):
        return prune.plan(self.api, self.releases, indexes or {}, self.site)

    def deleted(self, **kwargs):
        return {item['tag'] for item in self.plan(**kwargs)['delete']}

    def test_keep_five_numeric_versions_with_pagination_not_lexical_order(self):
        self.releases.append(release('v26.1031.10-nightly', 10))
        self.assertEqual(self.deleted(), {f'v26.1031.{n}-nightly' for n in (1, 2, 3)})
        self.assertEqual(len(prune.inventory(self.api)), 8)

    def test_stable_proton_unknown_legacy_drafts_and_orphan_sources_are_preserved(self):
        for n, tag in enumerate(('v26.1031.8', 'proton-sources-shared', 'unknown',
                                 'v0.1.1-nightly.88', 'sources-v26.1031.98-nightly-files'), 20):
            self.releases.append(release(tag, n, prerelease=False))
        self.releases.append(release('v26.1031.99-nightly', 40, draft=True))
        self.releases.append(release('v26.1031.100-nightly', 41, prerelease=False))
        self.assertEqual(self.deleted(), {'v26.1031.1-nightly', 'v26.1031.2-nightly'})

    def test_the_next_nightly_removes_both_drafts_of_a_failed_one(self):
        failed = 'v26.1031.6-nightly'
        self.releases[5]['draft'] = True  # number 6 failed, 7 is public
        self.releases.insert(0, release('v26.1030.1-nightly', 0))
        # Both releases are drafts, and the installers' manifest links a file the sources never got.
        source = release(prune.source_tag(failed), 20, draft=True)
        self.releases.append(source)
        self.api.delivery(self.releases[6], source)
        source['assets'] = []
        self.assertEqual(self.deleted(), {'v26.1030.1-nightly', 'v26.1031.1-nightly', failed, source['tag_name']})
        # The sources were already public: only the draft goes.
        source['draft'] = False
        self.assertEqual(self.deleted(), {'v26.1030.1-nightly', 'v26.1031.1-nightly', failed})
        # Only the sources' draft exists.
        source['draft'] = True
        self.releases.remove(self.releases[6])
        self.assertEqual(self.deleted(), {'v26.1030.1-nightly', 'v26.1031.1-nightly', source['tag_name']})

    def test_a_draft_that_a_person_made_stays(self):
        self.releases += [release('v26.1030.5-nightly', 20, draft=True, author={'login': 'someone'}),
                          release(prune.source_tag('v26.1030.6-nightly'), 21, draft=True, author=None)]
        # The workflow's sources stay with the installers' draft that a person made.
        self.releases.append(release(prune.source_tag('v26.1030.5-nightly'), 22, draft=True))
        self.api.delivery(self.releases[-3], self.releases[-1])
        self.assertEqual(self.deleted(), {'v26.1031.1-nightly', 'v26.1031.2-nightly'})

    def test_drafts_that_are_newer_stable_or_beside_a_public_nightly_stay(self):
        self.releases += [release('v26.1031.8-nightly', 20, draft=True),
                          release(prune.source_tag('v26.1031.8-nightly'), 21, draft=True),
                          release('v26.1030.5', 22, draft=True, prerelease=False),
                          release(prune.source_tag('v26.1030.5'), 23, draft=True)]
        for installer, source in (self.releases[-4:-2], self.releases[-2:]):
            self.api.delivery(installer, source)
        self.assertEqual(self.deleted(), {'v26.1031.1-nightly', 'v26.1031.2-nightly'})
        beside = release(prune.source_tag('v26.1031.7-nightly'), 24, draft=True)
        self.releases.append(beside)
        self.api.delivery(self.releases[6], beside)
        with self.assertRaisesRegex(ValueError, 'no public release'):
            self.plan()

    def test_package_repositories_and_site_protect_older_versions_and_pairs(self):
        for number in (1, 2):
            source = release(prune.source_tag(self.releases[number - 1]['tag_name']), 10 + number)
            self.api.delivery(self.releases[number - 1], source)
            self.releases.append(source)
        self.site['nightly'] = {'tag': self.releases[1]['tag_name']}
        self.assertEqual(self.deleted(indexes={'apt': ['v26.1031.1-nightly']}), set())

    def test_site_published_at_selection_is_preserved_after_republishing_old_tag(self):
        self.releases[0]['published_at'] = '2026-11-01T00:00:00Z'
        self.assertEqual(self.deleted(), {'v26.1031.2-nightly'})

    def test_only_paired_deleted_installer_sources_can_be_deleted(self):
        for number in (1, 7):
            source = release(prune.source_tag(self.releases[number - 1]['tag_name']), 10 + number)
            self.api.delivery(self.releases[number - 1], source)
            self.releases.append(source)
        self.assertEqual(self.deleted(), {'v26.1031.1-nightly', 'v26.1031.2-nightly',
                                         'sources-v26.1031.1-nightly-files'})

    def test_kept_source_delivery_and_proton_catalog_links_protect_transitive_dependencies(self):
        source = release(prune.source_tag(self.releases[0]['tag_name']), 10)
        self.releases.append(source)
        self.api.delivery(self.releases[-2], source)
        self.api.manifest(source, 'proton-source-catalog.json', {
            'schemaVersion': 1, 'delivery': {'parts': [{
                'url': 'https://github.com/owner/repo/releases/download/v26.1031.2-nightly/part1',
                'file': 'part1'}]}})
        self.releases[1]['assets'].append({'name': 'part1'})
        self.assertEqual(self.deleted(), {'v26.1031.1-nightly'})
        self.assertIn(source['tag_name'], self.plan()['keep'])

    def test_broken_or_missing_manifests_and_links_abort(self):
        self.api.manifest(self.releases[-1], 'source-delivery.json', {
            'schemaVersion': 1, 'repository': self.api.repository, 'tag': 'absent', 'assets': {'source': {}}})
        with self.assertRaisesRegex(ValueError, 'no public release'):
            self.plan()
        self.releases[-1]['assets'] = []
        self.releases.append(release(prune.source_tag(self.releases[6]['tag_name']), 20))
        with self.assertRaisesRegex(ValueError, 'no source-delivery'):
            self.plan()

    def test_catalogs_with_local_parts_are_checked_and_manifests_are_authenticated(self):
        rel = self.releases[-1]
        self.api.manifest(rel, 'proton-source-catalog.json', {
            'schemaVersion': 1, 'delivery': {'parts': [{'file': 'part1'}]}})
        with self.assertRaisesRegex(ValueError, 'no asset'):
            self.plan()
        rel['assets'].append({'name': 'part1'})
        self.plan()
        rel['assets'][0]['digest'] = 'sha256:' + '0' * 64
        with self.assertRaisesRegex(ValueError, 'digest mismatch'):
            self.plan()

    def test_dry_run_never_mutates_and_live_deletes_only_release_ids_installers_first(self):
        source = release(prune.source_tag(self.releases[0]['tag_name']), 10)
        self.releases.append(source)
        with patch.object(prune, 'repository_tags', return_value={}), patch('sys.stdout', new=io.StringIO()):
            result = prune.run(self.api, dry_run=True, get=lambda _: json.dumps(self.site).encode())
            self.assertEqual(len(result['delete']), 3)
            self.assertEqual(self.api.mutations, [])
            prune.run(self.api, dry_run=False, get=lambda _: json.dumps(self.site).encode())
        self.assertEqual(self.api.mutations, [('releases/1', 'DELETE'), ('releases/2', 'DELETE'),
                                             ('releases/10', 'DELETE')])

    def test_changed_protection_input_or_unreachable_repository_aborts_all_deletions(self):
        with patch.object(prune, 'repository_tags', side_effect=[{}, {'rpm': ['v26.1031.1-nightly']}]), \
                patch('sys.stdout', new=io.StringIO()):
            with self.assertRaisesRegex(ValueError, 'inputs changed'):
                prune.run(self.api, dry_run=False, get=lambda _: json.dumps(self.site).encode())
        with patch.object(prune, 'repository_tags', side_effect=OSError('unreachable')):
            with self.assertRaises(OSError):
                prune.run(self.api, dry_run=False)
        self.assertFalse(self.api.mutations)

    def test_invalid_proton_url_and_missing_target_asset_abort(self):
        rel = self.releases[-1]
        for url in ('https://elsewhere.test/part1',
                    'https://github.com/owner/repo/releases/download/v26.1031.1-nightly/wrong-file',
                    'https://github.com/owner/repo/releases/download/v26.1031.1-nightly/part1'):
            rel['assets'] = []
            self.api.manifest(rel, 'proton-source-catalog.json', {
                'schemaVersion': 1, 'delivery': {'parts': [{'file': 'part1', 'url': url}]}})
            with self.subTest(url=url), self.assertRaises(ValueError):
                self.plan()

    def test_failed_installer_deletion_leaves_its_sources_untouched(self):
        self.releases.append(release(prune.source_tag(self.releases[0]['tag_name']), 10))
        attempted = []
        def fail(release_id):
            attempted.append(release_id)
            raise OSError('deletion failed')
        with patch.object(prune, 'repository_tags', return_value={}), \
                patch.object(self.api, 'delete_release', side_effect=fail), patch('sys.stdout', new=io.StringIO()):
            with self.assertRaises(OSError):
                prune.run(self.api, dry_run=False, get=lambda _: json.dumps(self.site).encode())
        # The installer is deleted first; its failure stops before any source release.
        self.assertEqual(attempted, [1])
        self.assertFalse(self.api.mutations)

    def test_concurrent_release_asset_change_aborts_before_deletion(self):
        original = self.api.json
        reads = []
        def changed(path, **kwargs):
            result = original(path, **kwargs)
            if not kwargs.get('method'):
                reads.append(path)
                if len(reads) == 2:
                    result[0][0]['assets'].append({'id': 88, 'name': 'changed'})
            return result
        with patch.object(prune, 'repository_tags', return_value={}), \
                patch.object(self.api, 'json', side_effect=changed), patch('sys.stdout', new=io.StringIO()):
            with self.assertRaisesRegex(ValueError, 'inputs changed'):
                prune.run(self.api, dry_run=False, get=lambda _: json.dumps(self.site).encode())
        self.assertFalse(self.api.mutations)


class Delete(unittest.TestCase):
    """One release is deleted through a stand-in for gh, which gives these replies in turn."""
    EMPTY = subprocess.CalledProcessError(1, 'gh', stderr='unexpected end of JSON input\n')
    GONE = subprocess.CalledProcessError(1, 'gh', stderr='gh: Not Found (HTTP 404)\n')
    BUSY = subprocess.CalledProcessError(1, 'gh', stderr='gh: Bad Gateway (HTTP 502)\n')
    SLOW = subprocess.TimeoutExpired('gh', 60)

    def delete(self, *replies):
        pauses = []
        api = prune.GitHub('owner/repo', sleep=pauses.append, clock=lambda: 0)
        with patch.object(subprocess, 'check_output', side_effect=replies) as gh, patch('sys.stderr', new=io.StringIO()):
            try:
                api.delete_release(7)
            finally:
                self.assertEqual({tuple(call.args[0]) for call in gh.call_args_list},
                                 {('gh', 'api', 'repos/owner/repo/releases/7', '--method', 'DELETE')})
                for call in gh.call_args_list:  # without stderr no status is seen, and a 404 looks like a failure
                    self.assertEqual((call.kwargs['stderr'], call.kwargs['timeout']), (subprocess.PIPE, 60))
                self.assertEqual(gh.call_count, len(replies))
                self.assertEqual(len(pauses), len(replies) - 1)

    def test_a_lost_or_failed_reply_is_tried_again(self):
        for reply in (self.EMPTY, self.BUSY, self.SLOW):
            with self.subTest(reply=str(reply)):
                self.delete(reply, '')
                self.delete(reply, reply, reply, '')

    def test_a_release_that_is_already_gone_counts_as_deleted(self):
        self.delete(self.GONE)
        self.delete(self.EMPTY, self.GONE)  # the first attempt worked, and only its reply was lost

    def test_a_deletion_that_keeps_failing_or_is_refused_still_fails(self):
        for reply in (self.EMPTY, self.BUSY):
            with self.assertRaises(subprocess.CalledProcessError):
                self.delete(*[reply] * 4)
        with self.assertRaises(subprocess.CalledProcessError):
            self.delete(subprocess.CalledProcessError(1, 'gh', stderr='gh: Resource not accessible (HTTP 403)\n'))

    def test_only_a_release_id_is_accepted(self):
        with patch.object(subprocess, 'check_output') as gh:
            for value in (None, True, 0, -7, '7', '7/assets', ''):
                with self.subTest(value=value), self.assertRaises(ValueError):
                    prune.GitHub('owner/repo').delete_release(value)
            gh.assert_not_called()


class Repositories(unittest.TestCase):
    def test_apt_reads_every_putgd_stanza_including_stable_and_empty_suites(self):
        self.assertEqual(prune.apt_tags(b''), set())
        self.assertEqual(prune.apt_tags(b'Package: putgd\nVersion: 26.1031.20~nightly\n\n'
                                        b'Package: putgd\nVersion: 26.1030.19\n'),
                         {'v26.1031.20-nightly', 'v26.1030.19'})
        for data in (b'<html>error</html>', b'Version: 26.1031.20', b'Package: putgd',
                     b'Package: putgd\nVersion: nonsense'):
            with self.subTest(data=data), self.assertRaises((ValueError, KeyError)):
                prune.apt_tags(data)

    def fixture(self):
        xml = (f'<metadata xmlns="{prune.PRIMARY_NS[1:-1]}" packages="2">'
               '<package><name>putgd</name><version ver="26.1031.20~nightly"/></package>'
               '<package><name>putgd</name><version ver="26.1030.19"/></package></metadata>').encode()
        compressed = gzip.compress(xml)
        repomd = (f'<repomd xmlns="{prune.REPO_NS[1:-1]}"><data type="primary">'
                  '<location href="repodata/test-primary.xml.gz"/>'
                  f'<checksum type="sha256">{hashlib.sha256(compressed).hexdigest()}</checksum>'
                  f'<size>{len(compressed)}</size><open-size>{len(xml)}</open-size>'
                  '</data></repomd>').encode()
        return xml, compressed, repomd

    def test_rpm_follows_primary_location_and_checks_compressed_bytes_and_package_count(self):
        xml, compressed, repomd = self.fixture()
        get = lambda url: repomd if url.endswith('repomd.xml') else compressed
        self.assertEqual(prune.rpm_tags('https://pkg.test/', get),
                         {'v26.1031.20-nightly', 'v26.1030.19'})
        with self.assertRaisesRegex(ValueError, 'checksum mismatch'):
            prune.rpm_tags('https://pkg.test/', lambda url: repomd if url.endswith('repomd.xml') else b'bad')
        with self.assertRaisesRegex(ValueError, 'Incomplete RPM'):
            prune.primary_tags(xml.replace(b'packages="2"', b'packages="3"'))
        self.assertEqual(prune.primary_tags(
            f'<metadata xmlns="{prune.PRIMARY_NS[1:-1]}" packages="0"/>'.encode()), set())

    def test_all_ten_repository_indexes_are_required_and_kept(self):
        seen = []
        def get(url):
            seen.append(url)
            return b'Package: putgd\nVersion: 26.1031.20~nightly\n'
        with patch.object(prune, 'rpm_tags', return_value={'v26.1030.19'}) as rpm:
            result = prune.repository_tags(get)
        self.assertEqual(len(seen), 6)
        self.assertEqual(len(result), 10)
        self.assertEqual(rpm.call_count, 4)
        self.assertTrue(any('/rpm/fedora/45/x86_64/stable/' in url for url in result))
        self.assertTrue(any('/debian13/dists/stable/' in url for url in seen))

    def test_only_an_absent_stable_rpm_repository_counts_as_empty(self):
        _, compressed, repomd = self.fixture()
        def get(url):
            if '/rpm/fedora/45/x86_64/stable/' in url or missing in url:
                raise HTTPError(url, 404, 'Not Found', {}, None)
            if '/rpm/' in url:
                return repomd if url.endswith('repomd.xml') else compressed
            return b'Package: putgd\nVersion: 26.1031.20~nightly\n'
        missing = 'no such url'
        result = prune.repository_tags(get)
        self.assertEqual(len(result), 10)
        self.assertEqual(result[prune.MIRROR + 'rpm/fedora/45/x86_64/stable/repodata/repomd.xml'], [])
        # A missing nightly repository, and a stable one that has lost its primary index, abort.
        for missing in ('/rpm/fedora/45/x86_64/nightly/repodata/repomd.xml',
                        '/rpm/fedora/44/x86_64/stable/repodata/test-primary'):
            with self.subTest(missing=missing), self.assertRaises(HTTPError):
                prune.repository_tags(get)


class Workflow(unittest.TestCase):
    def test_pruning_runs_only_after_successful_publication_with_existing_write_token(self):
        text = (Path(__file__).resolve().parents[2] / '.github/workflows/nightly-publish.yml').read_text()
        publish = text.split('\n  publish:\n')[1]
        self.assertLess(publish.index('publish.py --tag'), publish.index('prune_nightlies.py'))
        self.assertIn('GH_TOKEN: ${{ github.token }}', publish)
        self.assertIn('contents: write', publish)
        step = publish.split('- name: Prune older nightly')[1].split('- name: Retain nightly')[0]
        self.assertNotIn('if: always()', step)
        self.assertNotIn('--dry-run', step)
        self.assertLess(step.index('bash tools/ci/ensure-zstd.sh'),
                        step.index('python3 tools/releases/prune_nightlies.py'))
        self.assertIn('if: always()', publish.split('- name: Retain nightly retention plan')[1])

    def test_retention_reuses_only_patched_working_zstd(self):
        # Use dpkg's real version comparison. Simulate the packages, codec and
        # installer so even a failed repair cannot change the test environment.
        probe = r"""
            state=$1
            after=$2
            dpkg-query() {
              case "$state:${!#}" in
                missing:zstd:*) return 1 ;;
                removed:libzstd1:*) echo 'config-files 1.5.5+dfsg2-2ubuntu0.1' ;;
                old:zstd:*|old-lib:libzstd1:*) echo 'installed 1.5.5+dfsg2-2build1.1' ;;
                newer:*) echo 'installed 1.5.5+dfsg2-2ubuntu0.2' ;;
                *) echo 'installed 1.5.5+dfsg2-2ubuntu0.1' ;;
              esac
            }
            zstd() {
              if [[ "$*" == '-q -d -c' && $state == broken ]]; then
                cat >/dev/null
                echo wrong
              else
                cat
              fi
            }
            sudo() {
              echo "$*"
              state=$after
            }
            source tools/ci/ensure-zstd.sh
        """
        install = 'bash tools/ci/install-packages.sh --no-install-recommends zstd libzstd1'
        for state, after in [('patched', 'patched'), ('newer', 'newer'), ('old', 'patched'),
                             ('old-lib', 'patched'), ('missing', 'patched'), ('broken', 'patched'),
                             ('removed', 'patched'), ('old', 'old'), ('broken', 'broken')]:
            with self.subTest(state=state, after=after):
                result = subprocess.run(['bash', '-c', probe, 'test', state, after],
                                        cwd=Path(__file__).resolve().parents[2], capture_output=True, text=True)
                self.assertEqual(result.stdout.splitlines(), [] if state in ('patched', 'newer') else [install])
                self.assertEqual(result.returncode, 1 if after in ('broken', 'old') else 0, result.stderr)


if __name__ == '__main__':
    unittest.main()

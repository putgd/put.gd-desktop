#!/usr/bin/env python3
"""Publication contracts: remote draft bytes must equal accepted package bytes."""
import copy
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import call, patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/releases'))
spec = importlib.util.spec_from_file_location('release_publish', ROOT / 'tools/releases/publish.py')
publish = importlib.util.module_from_spec(spec)
spec.loader.exec_module(publish)


class RemoteDraftTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='pg-publish-test-')
        self.addCleanup(self.temporary.cleanup)
        self.directory = Path(self.temporary.name)
        self.files = {'putgd-test.deb': b'accepted package', 'release-builds.json': b'{}'}
        self.listed = {name: hashlib.sha256(body).hexdigest() for name, body in self.files.items()}
        self.files['SHA256SUMS'] = ''.join(d + '  ' + n + '\n' for n, d in self.listed.items()).encode()
        for name, body in self.files.items():
            (self.directory / name).write_bytes(body)
        self.metadata = {'id': 42, 'tag_name': 'v0.1.1-rc.1', 'draft': True,
                         'assets': [{'id': i, 'name': n, 'size': len(b), 'state': 'uploaded',
                                     'updated_at': '2026-10-12T00:00:00Z'}
                                    for i, (n, b) in enumerate(self.files.items(), 1)]}
        self.remote_files = dict(self.files)
        self.tag = {'object': {'type': 'commit', 'sha': 'a' * 40}}
        self.after = None

    def api(self, *arguments):
        endpoint = arguments[-1]
        if 'releases?per_page=' in endpoint:
            self.assertEqual(arguments[:2], ('--paginate', '--slurp'))
            return [[copy.deepcopy(self.metadata)]]
        if '/git/' in endpoint:
            return copy.deepcopy(self.tag)
        self.assertEqual(endpoint, 'repos/{owner}/{repo}/releases/42')
        return copy.deepcopy(self.after or self.metadata)

    def download(self, command, **kwargs):
        self.assertEqual(command[:6], ['gh', 'api', '--method', 'GET', '-H',
                                      'Accept: application/octet-stream'])
        asset_id = int(command[-1].rsplit('/', 1)[1])
        asset = next(a for a in self.metadata['assets'] if a['id'] == asset_id)
        kwargs['stdout'].write(self.remote_files[asset['name']])
        return subprocess.CompletedProcess(command, 0)

    def verify(self):
        with patch.object(publish, 'github_json', side_effect=self.api), patch.object(publish.subprocess, 'run', side_effect=self.download):
            return publish.verify_remote_draft('v0.1.1-rc.1', self.directory, self.listed, 'a' * 40)

    def test_command_requires_exact_acceptance_before_public_mutation(self):
        release = {'gitCommit': 'a' * 40}
        self.files = {name: ('synthetic ' + name).encode() for name in
                      publish.public_inventory('v0.1.1-rc.1') - {'SHA256SUMS'}}
        for name, body in self.files.items():
            (self.directory / name).write_bytes(body)
        self.listed = {name: hashlib.sha256(body).hexdigest() for name, body in self.files.items()}
        (self.directory / 'release-builds.json').write_text(json.dumps({'release': release}))
        self.listed['release-builds.json'] = publish.sha256(self.directory / 'release-builds.json')
        (self.directory / 'SHA256SUMS').write_text(''.join(d + '  ' + n + '\n' for n, d in self.listed.items()))
        acceptance = self.directory / 'acceptance.json'
        accepted = {'tag': 'v0.1.1-rc.1', 'gitCommit': 'a' * 40, 'status': 'passed', 'assetSha256': self.listed}
        argv = ['publish.py', '--tag', 'v0.1.1-rc.1', '--directory', str(self.directory), '--publish', '--acceptance', str(acceptance)]
        for field, bad in [('tag', 'other'), ('gitCommit', 'b' * 40), ('status', 'failed'), ('assetSha256', {})]:
            with self.subTest(field=field):
                invalid = {**accepted, field: bad}
                acceptance.write_text(json.dumps(invalid))
                with patch.object(sys, 'argv', argv), patch.object(publish, 'verify', return_value=release), patch.object(publish, 'verify_remote_draft') as remote, patch.object(publish.subprocess, 'run') as mutate:
                    with self.assertRaises(ValueError):
                        publish.main()
                    remote.assert_not_called()
                    mutate.assert_not_called()
        acceptance.write_text(json.dumps(accepted))
        with patch.object(sys, 'argv', argv), patch.object(publish, 'verify', return_value=release), patch.object(publish, 'verify_remote_draft', return_value={'releaseId': 42}) as remote, patch.object(publish.subprocess, 'run') as mutate:
            publish.main()
            remote.assert_called_once_with('v0.1.1-rc.1', self.directory, self.listed, 'a' * 40)
            self.assertEqual(mutate.call_args_list, [
                call(['gh', 'release', 'edit', 'v0.1.1-rc.1', '--draft=false'], check=True),
                call(['gh', 'api', 'repos/putgd/put.gd-site/dispatches', '-f', 'event_type=release-published',
                      '-f', 'client_payload[tag]=v0.1.1-rc.1', '-F', 'client_payload[prerelease]=true'], check=True)])
        receipt = json.loads((self.directory / 'publication.json').read_text())
        self.assertEqual((receipt['published'], receipt['siteNotified']), (True, True))
        with patch.object(sys, 'argv', argv), patch.object(publish, 'verify', return_value=release), patch.object(publish, 'verify_remote_draft', side_effect=ValueError('remote bytes differ')), patch.object(publish.subprocess, 'run') as mutate:
            with self.assertRaisesRegex(ValueError, 'remote bytes differ'):
                publish.main()
            mutate.assert_not_called()

    def test_candidate_and_stable_incomplete_inventory_block_public_mutation(self):
        for tag in ('v0.1.1-rc.1', 'v0.1.1'):
            with self.subTest(tag=tag):
                release = {'gitCommit': 'a' * 40}
                (self.directory / 'release-builds.json').write_text(json.dumps({'release': release}))
                self.listed['release-builds.json'] = publish.sha256(self.directory / 'release-builds.json')
                (self.directory / 'SHA256SUMS').write_text(''.join(d + '  ' + n + '\n' for n, d in self.listed.items()))
                acceptance = self.directory / 'acceptance.json'
                acceptance.write_text(json.dumps({'tag': tag, 'gitCommit': 'a' * 40,
                    'status': 'passed', 'assetSha256': self.listed}))
                argv = ['publish.py', '--tag', tag, '--directory', str(self.directory),
                        '--publish', '--acceptance', str(acceptance)]
                with patch.object(sys, 'argv', argv), patch.object(publish, 'verify', return_value=release), \
                        patch.object(publish, 'verify_remote_draft', return_value={'releaseId': 42}) as remote, \
                        patch.object(publish.subprocess, 'run') as mutate:
                    with self.assertRaisesRegex(ValueError, 'inventory'):
                        publish.main()
                    remote.assert_not_called()
                    mutate.assert_not_called()

    def test_first_draft_is_created_verified_and_uploaded_without_replacement(self):
        draft = copy.deepcopy(self.metadata)
        draft['assets'] = []
        release = {'gitCommit': 'a' * 40, 'version': '0.1.1-rc.1', 'prerelease': True}
        notes = self.directory / 'notes.md'
        notes.write_text('Synthetic release notes\n')
        with patch.object(publish, 'remote_tag_commit', return_value='a' * 40), patch.object(publish, 'matching_releases', side_effect=[[], [draft]]), patch.object(publish.subprocess, 'run') as commands:
            publish.stage_draft('v0.1.1-rc.1', self.directory, self.listed, release, notes)
        create, upload = [command.args[0] for command in commands.call_args_list]
        self.assertEqual(create[:4], ['gh', 'release', 'create', 'v0.1.1-rc.1'])
        for flag in ('--verify-tag', '--draft', '--prerelease'):
            self.assertIn(flag, create)
        self.assertEqual(upload[:4], ['gh', 'release', 'upload', 'v0.1.1-rc.1'])
        self.assertEqual({Path(path).name for path in upload[4:]}, set(self.files))
        self.assertNotIn('--clobber', upload)

    def test_conflicting_partial_draft_is_never_replaced(self):
        partial = copy.deepcopy(self.metadata)
        partial['assets'] = partial['assets'][:1]
        self.remote_files['putgd-test.deb'] = b'corrupt package!'
        release = {'gitCommit': 'a' * 40}
        with patch.object(publish, 'remote_tag_commit', return_value='a' * 40), patch.object(publish, 'matching_releases', return_value=[partial]), patch.object(publish.subprocess, 'run', side_effect=self.download):
            with self.assertRaisesRegex(ValueError, 'bytes differ'):
                publish.stage_draft('v0.1.1-rc.1', self.directory, self.listed, release, self.directory / 'notes.md')

    def test_matching_draft_bytes_and_remote_commit_pass(self):
        result = self.verify()
        self.assertEqual(result['releaseId'], 42)
        self.assertEqual(set(result['sha256']), set(self.files))

    def test_same_size_corrupt_remote_package_is_rejected(self):
        self.remote_files['putgd-test.deb'] = b'corrupt package!'
        self.assertEqual(len(self.remote_files['putgd-test.deb']), len(self.files['putgd-test.deb']))
        with self.assertRaisesRegex(ValueError, 'bytes differ'):
            self.verify()

    def test_missing_or_extra_asset_is_rejected(self):
        for extra in (False, True):
            with self.subTest(extra=extra):
                original = copy.deepcopy(self.metadata)
                if extra:
                    self.metadata['assets'].append({'name': 'unaccepted.rpm'})
                else:
                    self.metadata['assets'].pop()
                with self.assertRaisesRegex(ValueError, 'inventory differs'):
                    self.verify()
                self.metadata = original

    def test_multiple_matching_drafts_are_rejected(self):
        with patch.object(publish, 'github_json', return_value=[[self.metadata, self.metadata]]), patch.object(publish.subprocess, 'run') as mutate:
            with self.assertRaisesRegex(ValueError, 'exactly one'):
                publish.verify_remote_draft('v0.1.1-rc.1', self.directory, self.listed, 'a' * 40)
            mutate.assert_not_called()

    def test_wrong_remote_commit_is_rejected(self):
        self.tag['object']['sha'] = 'b' * 40
        with self.assertRaisesRegex(ValueError, 'Remote tag differs'):
            self.verify()

    def test_changed_asset_during_verification_is_rejected(self):
        self.after = copy.deepcopy(self.metadata)
        self.after['assets'][0]['id'] = 100
        with self.assertRaisesRegex(ValueError, 'changed during'):
            self.verify()

    def test_already_public_release_is_rejected(self):
        self.metadata['draft'] = False
        with self.assertRaisesRegex(ValueError, 'matching existing draft'):
            self.verify()

    def test_server_sha256_verifies_uploaded_bytes_without_downloading_them_again(self):
        for asset in self.metadata['assets']:
            asset['digest'] = 'sha256:' + hashlib.sha256(self.remote_files[asset['name']]).hexdigest()
        with patch.object(publish, 'github_json', side_effect=self.api), \
                patch.object(publish.subprocess, 'run') as download:
            publish.verify_remote_draft('v0.1.1-rc.1', self.directory, self.listed, 'a' * 40)
        download.assert_not_called()
        self.metadata['assets'][0]['digest'] = 'sha256:' + 'f' * 64
        with self.assertRaisesRegex(ValueError, 'digest differs'):
            self.verify()


class NightlyPublicationTest(unittest.TestCase):
    """Drive the CLI against synthetic GitHub protocol state, without live mutations."""
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='pg-nightly-publish-')
        self.addCleanup(self.temporary.cleanup)
        self.directory = Path(self.temporary.name)
        self.tag = 'v26.1022.42-nightly'
        self.release = {'schemaVersion': 1, 'tag': self.tag, 'version': self.tag[1:],
                        'baseVersion': '26.1022.42', 'packageVersion': '26.1022.42~nightly',
                        'channel': 'nightly', 'prerelease': True, 'gitCommit': 'a' * 40,
                        'gitTree': 'b' * 40, 'commitCount': 42}
        names = sorted(publish.public_inventory(self.tag) - {'SHA256SUMS'})
        self.files = {name: ('synthetic ' + name).encode() for name in names}
        self.files['release-builds.json'] = json.dumps({'release': self.release}).encode()
        self.listed = {name: hashlib.sha256(data).hexdigest() for name, data in self.files.items()}
        self.files['SHA256SUMS'] = ''.join(d + '  ' + n + '\n' for n, d in sorted(self.listed.items())).encode()
        for name, data in self.files.items():
            (self.directory / name).write_bytes(data)
        self.metadata = None
        self.remote_files = {}
        self.commands = []
        self.deleted = []
        self.commit = 'a' * 40
        self.environment = {'GITHUB_REPOSITORY': 'fixture/putgd', 'GITHUB_RUN_ID': '77',
                            'GITHUB_RUN_ATTEMPT': '1', 'GITHUB_SERVER_URL': 'https://github.com',
                            'GITHUB_WORKFLOW_REF': 'fixture/putgd/.github/workflows/nightly.yml@refs/heads/nightly'}

    def metadata_for(self, draft, names=None):
        ordered = sorted(self.files)
        return {'id': 42, 'tag_name': self.tag, 'draft': draft, 'prerelease': True,
            'author': {'login': 'github-actions[bot]'},
            'assets': [{'id': ordered.index(name) + 1, 'name': name, 'size': len(self.files[name]),
                        'state': 'uploaded', 'updated_at': '2026-10-12T00:00:00Z'}
                       for name in (ordered if names is None else names)]}

    def output(self, command, **kwargs):
        endpoint = next(value for value in command if value.startswith('repos/'))
        path = endpoint.split('/', 3)[3]
        if 'DELETE' in command:
            number = int(path.removeprefix('releases/assets/'))
            self.deleted += [a['name'] for a in self.metadata['assets'] if a['id'] == number]
            self.metadata['assets'] = [a for a in self.metadata['assets'] if a['id'] != number]
            return ''
        if path.startswith('releases/assets/'):
            asset = next(a for a in self.metadata['assets'] if a['id'] == int(path.rsplit('/', 1)[1]))
            return self.remote_files[asset['name']]
        if path.startswith('git/'):
            value = {'object': {'type': 'commit', 'sha': self.commit}}
        elif path.startswith('releases?'):
            value = [[self.metadata]] if self.metadata else [[]]
        elif path.startswith('releases/'):
            value = self.metadata
        else:
            raise AssertionError(command)
        return json.dumps(value)

    def command(self, command, **kwargs):
        if command[:2] == ['gh', 'api']:
            kwargs['stdout'].write(self.output(command))
            return subprocess.CompletedProcess(command, 0)
        self.commands.append(command)
        if command[:3] == ['gh', 'release', 'create']:
            self.metadata = self.metadata_for(True, [])
        elif command[:3] == ['gh', 'release', 'upload']:
            names = [Path(path).name for path in command[4:]]
            self.remote_files.update({name: (self.directory / name).read_bytes() for name in names})
            self.metadata['assets'] += self.metadata_for(True, names)['assets']
        elif command[:3] == ['gh', 'release', 'edit']:
            self.metadata['draft'] = False
        else:
            raise AssertionError(command)
        return subprocess.CompletedProcess(command, 0)

    def changes(self, root, tag, repository, server, released=None):
        self.assertEqual((tag, repository, server), (self.tag, 'fixture/putgd', 'https://github.com'))
        self.assertIs(released, publish.changelog.released_tags)
        return f"## What's changed\n\n- Synthetic change in {tag}\n\n## Downloads and sources\n\n"

    def invoke(self, *extra):
        argv = ['publish.py', '--tag', self.tag, '--directory', str(self.directory), '--nightly', *extra]
        with patch.object(sys, 'argv', argv), patch.dict(os.environ, self.environment, clear=True), \
             patch.object(publish, 'verify', return_value=self.release), \
             patch.object(publish.changelog, 'section', side_effect=self.changes), \
             patch.object(subprocess, 'check_output', side_effect=self.output), \
             patch.object(subprocess, 'run', side_effect=self.command):
            publish.main()

    def installer_fixture(self):
        sources = self.directory / 'sources'
        sources.mkdir()
        for name in (f'putgd-{self.release["version"]}-source.tar.gz',
                     f'putgd-{self.release["version"]}-appimage-complete-source.tar.gz',
                     f'putgd-gnome50-{self.release["version"]}.zip'):
            (sources / name).write_bytes(b'synthetic source fixture')
        delivery = publish.support_assets.describe(sources, self.release, 'fixture/putgd')
        self.files = {name: ('synthetic ' + name).encode() for name in
                      publish.support_assets.inventory(self.release['version']) - {'SHA256SUMS'}}
        self.files['release-builds.json'] = json.dumps({'release': self.release, 'sources': delivery,
            'schemaVersion': 2, 'assetLayout': publish.support_assets.LAYOUT}).encode()
        self.files['source-delivery.json'] = json.dumps(delivery).encode()
        self.files['proton-source-catalog.json'] = (ROOT / 'tools/proton/notices/SOURCES.json').read_bytes()
        self.listed = {name: hashlib.sha256(data).hexdigest() for name, data in self.files.items()}
        self.files['SHA256SUMS'] = ''.join(d + '  ' + n + '\n' for n, d in sorted(self.listed.items())).encode()
        for name, data in self.files.items():
            (self.directory / name).write_bytes(data)

    def reused_record(self, **producer):
        record = {'gitCommit': self.commit, 'reused': True, 'packages': True, 'reason': 'fixture',
                  'producer': {'runId': 900, 'runAttempt': 2, 'gitCommit': self.commit,
                               'url': 'https://github.com/fixture/putgd/actions/runs/900',
                               'jobs': {'CI': 1}, 'artifacts': {'release-sbom': 5}, **producer}}
        path = self.directory / 'reused-ci.json'
        path.write_text(json.dumps(record))
        return path

    def test_installer_release_publishes_only_installers_and_support_files(self):
        self.installer_fixture()
        with patch.object(publish.support_assets, 'publish') as linked, \
                patch.object(publish.support_assets, 'verify_public'), \
                patch.object(publish.support_assets, 'verify_proton'):
            self.invoke()
        linked.assert_called_once()
        self.assertEqual(set(self.remote_files), publish.support_assets.inventory(self.release['version']))
        self.assertEqual(len(self.remote_files), 19)
        self.assertFalse(self.metadata['draft'])
        self.assertTrue(self.metadata['prerelease'])
        self.assertIn('--latest=false', self.commands[0])
        self.assertIn('--prerelease', self.commands[0])
        self.assertEqual(self.commands[-1], ['gh', 'release', 'edit', self.tag,
                         '--draft=false', '--prerelease', '--latest=false'])
        receipt = json.loads((self.directory / 'publication.json').read_text())
        self.assertEqual((receipt['channel'], receipt['gitCommit'], receipt['published']),
                         ('nightly', 'a' * 40, True))
        self.assertEqual(receipt['producer']['runId'], 77)

    def test_a_record_of_another_commit_run_or_a_rehearsal_cannot_be_published(self):
        self.installer_fixture()
        for change in ({'gitCommit': 'c' * 40}, {'url': 'https://github.com/other/repo/actions/runs/900'},
                       {'runId': 0}, {'artifacts': None}, {'rehearsal': True}):
            record = self.reused_record(**change)
            with self.subTest(change=change), patch.object(publish.support_assets, 'publish') as linked, \
                    patch.object(publish.support_assets, 'verify_proton'), \
                    self.assertRaisesRegex(ValueError, 'reused push-CI run record'):
                self.invoke('--built-by', str(record))
            self.assertFalse(self.commands)
            linked.assert_not_called()
        record = self.reused_record()
        data = json.loads(record.read_text())
        data['reused'] = False
        record.write_text(json.dumps(data))
        with patch.object(publish.support_assets, 'publish') as linked, \
                patch.object(publish.support_assets, 'verify_proton'), \
                self.assertRaisesRegex(ValueError, 'reused push-CI run record'):
            self.invoke('--built-by', str(record))
        self.assertFalse(self.commands)
        linked.assert_not_called()

    def test_a_rehearsal_writes_the_notes_and_stops_before_any_github_write(self):
        self.installer_fixture()
        record = self.reused_record(rehearsal=True, event='workflow_dispatch', headBranch='ci/topic')
        with patch.object(publish.support_assets, 'publish') as linked, \
                patch.object(publish.support_assets, 'verify_proton') as proton:
            self.invoke('--built-by', str(record), '--rehearse')
        linked.assert_not_called()
        proton.assert_called_once()
        self.assertEqual(self.commands, [])
        self.assertFalse((self.directory / 'publication.json').exists())
        rehearsal = json.loads((self.directory / 'publication-rehearsal.json').read_text())
        self.assertEqual((rehearsal['rehearsal'], rehearsal['published']), (True, False))
        self.assertEqual(rehearsal['builder']['event'], 'workflow_dispatch')
        self.assertTrue((self.directory / 'release-notes.md').is_file())

    def test_missing_linked_sources_block_installer_publication(self):
        self.installer_fixture()
        with patch.object(publish.support_assets, 'verify_proton'), \
                patch.object(publish.support_assets, 'publish', side_effect=ValueError('source unavailable')):
            with self.assertRaisesRegex(ValueError, 'source unavailable'):
                self.invoke()
        self.assertNotIn('edit', [command[2] for command in self.commands])
        self.assertTrue(self.metadata['draft'])
        self.assertFalse((self.directory / 'publication.json').exists())
        # The next run continues with that draft.
        self.commands.clear()
        with patch.object(publish.support_assets, 'verify_proton'), \
                patch.object(publish.support_assets, 'verify_public'), \
                patch.object(publish.support_assets, 'publish'):
            self.invoke()
        self.assertEqual([command[2] for command in self.commands], ['edit'])

    def test_a_draft_that_is_refused_loses_no_file(self):
        half = sorted(self.files)[0]
        for change, error in (({'prerelease': False}, 'must be a prerelease'), ({'author': {'login': 'someone'}}, 'incomplete'),
                              ({'assets': [{'id': 99, 'name': 'unrelated', 'size': 0, 'state': 'starter'}]}, 'inventory'),
                              ({'tag': 'b' * 40}, 'differs from the release source')):
            with self.subTest(change=change):
                self.metadata = self.metadata_for(True, [half])
                self.metadata['assets'][0].update(state='starter', size=0)
                self.metadata['assets'] += change.pop('assets', [])
                self.commit = change.pop('tag', 'a' * 40)
                self.metadata.update(change)
                with self.assertRaisesRegex(ValueError, error):
                    self.invoke()
                self.assertEqual((self.deleted, self.commands), ([], []))

    def test_a_rerun_after_a_run_died_uploading_replaces_only_the_unfinished_file(self):
        whole, half = sorted(self.files)[:2]
        self.metadata = self.metadata_for(True, [whole, half])
        self.metadata['assets'][1].update(state='starter', size=0)
        self.remote_files = {whole: self.files[whole]}
        self.invoke()
        self.assertEqual(self.deleted, [half])
        self.assertEqual(self.remote_files, self.files)
        self.assertEqual({Path(path).name for path in self.commands[0][4:]}, set(self.files) - {whole})
        self.assertFalse(self.metadata['draft'])

    def test_installer_inventory_error_names_missing_and_extra_files_before_mutation(self):
        self.installer_fixture()
        installer = f'putgd-{self.release["version"]}-x86_64.AppImage'
        extra = 'unexpected.zip'
        (self.directory / extra).write_bytes(b'unexpected archive')
        for problem in ('missing', 'extra'):
            with self.subTest(problem=problem):
                listed = dict(self.listed)
                if problem == 'missing':
                    del listed[installer]
                else:
                    listed[extra] = publish.sha256(self.directory / extra)
                (self.directory / 'SHA256SUMS').write_text(
                    ''.join(d + '  ' + n + '\n' for n, d in sorted(listed.items())))
                with self.assertRaises(ValueError) as error:
                    self.invoke()
                self.assertIn(installer if problem == 'missing' else extra, str(error.exception))
                self.assertFalse(self.commands)

    def test_missing_or_invalid_run_identity_blocks_before_mutation(self):
        for key, value in (('GITHUB_RUN_ID', None), ('GITHUB_RUN_ID', '0'), ('GITHUB_RUN_ATTEMPT', 'x'),
                           ('GITHUB_WORKFLOW_REF', 'other/repo/.github/workflows/nightly.yml@refs/heads/nightly'),
                           ('GITHUB_WORKFLOW_REF', None)):
            with self.subTest(key=key, value=value):
                original = dict(self.environment)
                if value is None:
                    del self.environment[key]
                else:
                    self.environment[key] = value
                with self.assertRaisesRegex(ValueError, 'run identity'):
                    self.invoke()
                self.assertEqual(self.commands, [])
                self.assertIsNone(self.metadata)
                self.environment = original

    def test_automated_mode_rejects_stable_and_candidate_before_mutation(self):
        original_tag, original_release = self.tag, self.release
        for tag, channel in [('v26.1022.42', 'stable'), ('v0.1.1', 'stable'), ('v0.1.1-rc.1', 'candidate')]:
            with self.subTest(tag=tag):
                self.tag = tag
                self.release = {**original_release, 'tag': tag, 'channel': channel}
                with self.assertRaisesRegex(ValueError, 'strict nightly'):
                    self.invoke()
                self.assertEqual(self.commands, [])
        self.tag, self.release = original_tag, original_release

    def test_conflicting_partial_draft_and_wrong_flags_are_preserved(self):
        name = next(iter(self.files))
        self.metadata = self.metadata_for(True, [name])
        self.remote_files = {name: bytes([self.files[name][0] ^ 1]) + self.files[name][1:]}
        with self.assertRaisesRegex(ValueError, 'bytes differ'):
            self.invoke()
        self.assertEqual(self.commands, [])
        self.remote_files[name] = self.files[name]
        self.metadata['prerelease'] = False
        with self.assertRaisesRegex(ValueError, 'must be a prerelease'):
            self.invoke()
        self.assertEqual(self.commands, [])

    def test_changed_tag_or_draft_during_partial_verification_blocks_upload(self):
        original = self.command
        name = next(iter(self.files))
        for change in ('tag', 'metadata'):
            with self.subTest(change=change):
                self.metadata = self.metadata_for(True, [name])
                self.remote_files = {name: self.files[name]}
                self.commit = 'a' * 40
                def changed(command, **kwargs):
                    result = original(command, **kwargs)
                    if command[:2] == ['gh', 'api']:
                        if change == 'tag':
                            self.commit = 'b' * 40
                        else:
                            self.metadata['prerelease'] = False
                    return result
                with patch.object(self, 'command', side_effect=changed):
                    with self.assertRaisesRegex(ValueError, 'changed during staging'):
                        self.invoke()
                self.assertEqual(self.commands, [])

    def test_stable_and_candidate_still_require_acceptance_to_publish(self):
        for tag, channel in [('v26.1022.42', 'stable'), ('v0.1.1', 'stable'), ('v0.1.1-rc.1', 'candidate')]:
            release = {**self.release, 'tag': tag, 'channel': channel, 'version': tag[1:]}
            for name in publish.public_inventory(tag) - {'SHA256SUMS'}:
                (self.directory / name).write_bytes(('synthetic ' + name).encode())
            (self.directory / 'release-builds.json').write_text(json.dumps({'release': release}))
            listed = {name: publish.sha256(self.directory / name)
                      for name in publish.public_inventory(tag) - {'SHA256SUMS'}}
            (self.directory / 'SHA256SUMS').write_text(''.join(d + '  ' + n + '\n' for n, d in sorted(listed.items())))
            argv = ['publish.py', '--tag', tag, '--directory', str(self.directory), '--publish']
            with self.subTest(tag=tag), patch.object(sys, 'argv', argv), \
                 patch.object(publish, 'verify', return_value=release), \
                 patch.object(subprocess, 'run') as mutate, patch.object(sys, 'stderr', io.StringIO()):
                with self.assertRaises(SystemExit) as error:
                    publish.main()
                self.assertEqual(error.exception.code, 2)
                mutate.assert_not_called()

    def test_stable_staging_records_run_without_publishing(self):
        self.tag = 'v26.1022.42'
        self.release.update(tag=self.tag, version=self.tag[1:], packageVersion=self.tag[1:],
                            channel='stable', prerelease=False)
        self.installer_fixture()
        self.environment['GITHUB_WORKFLOW_REF'] = 'fixture/putgd/.github/workflows/release.yml@refs/heads/main'
        argv = ['publish.py', '--tag', self.tag, '--directory', str(self.directory)]
        with patch.object(sys, 'argv', argv), patch.dict(os.environ, self.environment, clear=True), \
             patch.object(publish, 'verify', return_value=self.release), \
             patch.object(publish.changelog, 'section', side_effect=self.changes), \
             patch.object(subprocess, 'check_output', side_effect=self.output), \
             patch.object(subprocess, 'run', side_effect=self.command), \
             patch.object(publish.support_assets, 'verify_proton'), \
             patch.object(publish.support_assets, 'publish') as linked:
            publish.main()
        linked.assert_called_once()
        self.assertEqual([command[2] for command in self.commands], ['create', 'upload'])
        self.assertNotIn('--prerelease', self.commands[0])
        self.assertTrue(self.metadata['draft'])
        staged = json.loads((self.directory / 'staging.json').read_text())
        self.assertEqual((staged['tag'], staged['channel'], staged['draft']), (self.tag, 'stable', True))

    def test_stable_installers_publish_requires_verified_public_sources(self):
        self.tag = 'v26.1022.42'
        self.release.update(tag=self.tag, version=self.tag[1:], packageVersion=self.tag[1:],
                            channel='stable', prerelease=False)
        self.installer_fixture()
        self.metadata = self.metadata_for(True)
        self.remote_files = dict(self.files)
        acceptance = self.directory / 'acceptance.json'
        acceptance.write_text(json.dumps({'tag': self.tag, 'gitCommit': self.commit,
            'status': 'passed', 'assetSha256': self.listed}))
        argv = ['publish.py', '--tag', self.tag, '--directory', str(self.directory),
                '--publish', '--acceptance', str(acceptance)]
        lookup = ['gh', 'repo', 'view', '--json', 'nameWithOwner', '--jq', '.nameWithOwner']
        output = lambda command, **kwargs: 'fixture/putgd\n' if command == lookup else self.output(command, **kwargs)
        with patch.object(sys, 'argv', argv), patch.dict(os.environ, {}, clear=True), \
             patch.object(publish, 'verify', return_value=self.release), \
             patch.object(subprocess, 'check_output', side_effect=output), \
             patch.object(subprocess, 'run', side_effect=self.command), \
             patch.object(publish.support_assets, 'verify_proton'), \
             patch.object(publish.support_assets, 'verify_public', side_effect=ValueError('sources missing')), \
             patch.object(publish, 'notify_site', return_value=True):
            with self.assertRaisesRegex(ValueError, 'sources missing'):
                publish.main()
        self.assertEqual(self.commands, [])
        self.assertTrue(self.metadata['draft'])
        with patch.object(sys, 'argv', argv), patch.dict(os.environ, {}, clear=True), \
             patch.object(publish, 'verify', return_value=self.release), \
             patch.object(subprocess, 'check_output', side_effect=output), \
             patch.object(subprocess, 'run', side_effect=self.command), \
             patch.object(publish.support_assets, 'verify_proton'), \
             patch.object(publish.support_assets, 'verify_public') as linked, \
             patch.object(publish, 'notify_site', return_value=True):
            publish.main()
        linked.assert_called_once()
        self.assertEqual(self.commands, [['gh', 'release', 'edit', self.tag, '--draft=false']])
        self.assertFalse(self.metadata['draft'])

    def test_nightly_cannot_use_acceptance_mode_to_bypass_producer_verification(self):
        argv = ['publish.py', '--tag', self.tag, '--directory', str(self.directory),
                '--publish', '--acceptance', str(self.directory / 'acceptance.json')]
        with patch.object(sys, 'argv', argv), patch.object(publish, 'verify', return_value=self.release), \
             patch.object(subprocess, 'run') as mutate, patch.object(sys, 'stderr', io.StringIO()):
            with self.assertRaises(SystemExit) as error:
                publish.main()
            self.assertEqual(error.exception.code, 2)
            mutate.assert_not_called()


if __name__ == '__main__':
    unittest.main()

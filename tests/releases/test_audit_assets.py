"""Exact download checks fail closed on missing, extra or changed release bytes."""
import datetime
import hashlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/releases'))
import audit_assets
import quiet_git  # noqa: F401


class DownloadChecks(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        (self.root / 'package.deb').write_bytes(b'exact downloaded bytes')
        self.digest = hashlib.sha256(b'exact downloaded bytes').hexdigest()
        (self.root / 'SHA256SUMS').write_text(self.digest + '  package.deb\n')
        self.expected = {'SHA256SUMS', 'package.deb'}

    def test_missing_extra_duplicate_or_changed(self):
        for text in ('', self.digest + '  ../package.deb\n',
                     (self.digest + '  package.deb\n') * 2, '0' * 64 + '  package.deb\n'):
            with self.subTest(text=text):
                (self.root / 'SHA256SUMS').write_text(text)
                with self.assertRaises(ValueError):
                    audit_assets.checksums(self.root, self.expected)
        (self.root / 'extra').touch()
        with self.assertRaises(ValueError):
            audit_assets.checksums(self.root, self.expected)

    def test_symlink_is_rejected(self):
        package = self.root / 'package.deb'
        package.unlink()
        package.symlink_to('/dev/null')
        with self.assertRaises(ValueError):
            audit_assets.checksums(self.root, self.expected)

    def test_duplicate_draft_on_later_page_is_rejected(self):
        first = [{'id': 1, 'tag_name': 'v26.1031.3384'}] + [
            {'id': n + 2, 'tag_name': 'unrelated-' + str(n)} for n in range(99)]
        second = [{'id': 200, 'tag_name': 'v26.1031.3384'}]
        with patch.object(audit_assets, 'run', side_effect=[json.dumps(first), json.dumps(second)]) as api:
            with self.assertRaisesRegex(ValueError, 'Ambiguous release tag'):
                audit_assets.remote_snapshot('owner/repo', 'v26.1031.3384', self.root, {'package.deb'})
        self.assertEqual(api.call_count, 2)


class SourceChecks(unittest.TestCase):
    def make_archive(self, directory, path, body=b'source', recorded=None):
        artifact = directory / 'source.tar.gz'
        identity = {'gitCommit': 'a' * 40}
        content = {'source/source-info.json': json.dumps({'identity': identity, 'files': [
            {'path': path, 'mode': '0644', 'bytes': len(body), 'sha256': hashlib.sha256(recorded or body).hexdigest()}]}).encode(),
            'source/' + path: body}
        with tarfile.open(artifact, 'w:gz') as archive:
            directories = set()
            for name in content:
                parent = Path(name).parent
                while str(parent) != '.':
                    directories.add(parent.as_posix())
                    parent = parent.parent
            for name in sorted(directories):
                member = tarfile.TarInfo(name)
                member.type = tarfile.DIRTYPE
                member.mode = 0o755
                archive.addfile(member)
            for name, value in content.items():
                member = tarfile.TarInfo(name)
                member.size = len(value)
                archive.addfile(member, io.BytesIO(value))
        return artifact, {'archiveRoot': 'source', 'identity': identity, 'members': [
            {'path': path, 'mode': '0644', 'bytes': len(body), 'sha256': hashlib.sha256(recorded or body).hexdigest()},
            {'path': 'source-info.json', 'mode': '0644', 'bytes': len(content['source/source-info.json']),
             'sha256': hashlib.sha256(content['source/source-info.json']).hexdigest()}]}

    def test_source_hashes_and_private_path_exclusion(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            artifact, receipt = self.make_archive(root, 'src/main.cpp')
            self.assertEqual(audit_assets.source_export(artifact, receipt)['files'], 1)
            for path, recorded in (('work/local.txt', None), ('src/credentials.txt', None),
                                   ('src/main.cpp', b'other')):
                artifact, receipt = self.make_archive(root, path, recorded=recorded)
                with self.subTest(path=path), self.assertRaises(ValueError):
                    audit_assets.source_export(artifact, receipt)

    def test_forged_archive_and_receipt_cannot_substitute_committed_source(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary) / 'git'
            (root / 'src').mkdir(parents=True)
            (root / 'src/main.cpp').write_text('// committed source\n')
            def git(*args):
                return subprocess.check_output(['git', '-C', str(root), *args], text=True).strip()
            git('init', '-q')
            git('add', 'src/main.cpp')
            git('-c', 'user.name=Audit fixture', '-c', 'user.email=audit@example.invalid',
                '-c', 'commit.gpgsign=false', '-c', 'core.hooksPath=/dev/null', 'commit', '-qm', 'fixture')
            identity = {'version': '26.1031.1-nightly', 'baseVersion': '26.1031.1',
                        'packageVersion': '26.1031.1~nightly', 'gitCommit': git('rev-parse', 'HEAD'),
                        'gitTree': git('rev-parse', 'HEAD^{tree}'), 'commitCount': 1,
                        'dirty': False, 'sourceProvenance': 'git'}
            artifact = Path(temporary) / 'source.tar.gz'
            receipt = audit_assets.source_archive.create_archive(root, artifact, identity)
            audit_assets.source_export(artifact, receipt, root)
            prefix = receipt['archiveRoot'] + '/'
            with tarfile.open(artifact) as tar:
                contents = {m.name: tar.extractfile(m).read() for m in tar if m.isfile()}
            changed = b'// substituted source\n'
            contents[prefix + 'src/main.cpp'] = changed
            info = json.loads(contents[prefix + 'source-info.json'])
            for item in info['files']:
                if item['path'] == 'src/main.cpp':
                    item.update(bytes=len(changed), sha256=hashlib.sha256(changed).hexdigest())
            contents[prefix + 'source-info.json'] = json.dumps(info).encode()
            receipt['members'] = info['files'] + [{'path': 'source-info.json', 'mode': '0644',
                'bytes': len(contents[prefix + 'source-info.json']),
                'sha256': hashlib.sha256(contents[prefix + 'source-info.json']).hexdigest()}]
            with tarfile.open(artifact, 'w:gz') as tar:
                for name, body in contents.items():
                    member = tarfile.TarInfo(name)
                    member.size = len(body)
                    tar.addfile(member, io.BytesIO(body))
            with self.assertRaisesRegex(ValueError, 'differs from committed Git source'):
                audit_assets.source_export(artifact, receipt, root)


class AdvisoryRanges(unittest.TestCase):
    def test_upstream_acceptance_covers_only_its_exact_unexpired_advisory(self):
        policy = {'severities': ['Critical', 'High'], 'requireFix': True, 'upstreamAdvisories': [
            {'id': 'GHSA-test', 'component': 'bun', 'version': '1.4.4', 'helperSha256': 'a' * 64,
             'reason': 'not reached', 'expires': '2027-01-15', 'issue': 1,
             'evidence': 'packaging/sbom/dispositions/1.json'}]}
        def finding(**changes):
            return {'ghsa_id': 'GHSA-test', 'severity': 'high', 'component': 'bun', 'version': '1.4.4',
                    'fixedIn': '1.4.5', **changes}
        accepted, other_id, other_version, low = (finding(), finding(ghsa_id='GHSA-new'),
                                                  finding(version='1.4.3'), finding(severity='low'))
        blocking = audit_assets.upstream_blocking([accepted, other_id, other_version, low], policy, 'a' * 64,
                                                  datetime.date(2027, 1, 15))
        self.assertEqual(blocking, [other_id, other_version])
        self.assertEqual(accepted['status'], 'accepted until 2027-01-15')
        self.assertEqual(low['status'], 'reported')
        rebuilt = finding()
        self.assertEqual(audit_assets.upstream_blocking([rebuilt], policy, 'b' * 64, datetime.date(2026, 11, 24)), [rebuilt])
        expired = finding()
        self.assertEqual(audit_assets.upstream_blocking([expired], policy, 'a' * 64, datetime.date(2027, 1, 16)), [expired])
        self.assertEqual(expired['status'], 'blocking (acceptance expired 2027-01-15)')
        self.assertNotIn('acceptance', expired)


if __name__ == '__main__':
    unittest.main()

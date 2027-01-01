"""Release collection rejects bytes/source mismatches before exposing any output."""
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/releases'))
import quiet_git  # noqa: F401  (disables git background maintenance, #99)
import appimage_update
import collect
import proton_sources
import support_assets
from appimage_fixture import make_appimage, make_zsync
from complete_source_fixture import add_inventory, write_source
from source_archive import create_archive
from stage_artifacts import stage

# The fixture's one commit, 23:30 at -05:00: October 22 in UTC, so v26.1022.1 (#373).
COMMITTED = '2026-10-21T23:30:00-0500'
TAG = 'v26.1022.1'


class BundledSources(unittest.TestCase):
    def test_bundled_sources_rejects_tamper_extra_duplicate_and_traversal(self):
        sources = collect.appimage_complete_sources
        image = add_inventory({'build': {'gitCommit': 'c' * 40, 'version': TAG[1:]},
                               'artifact': {'file': 'fixture.AppImage', 'sha256': 'a' * 64}})
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            receipt = write_source(directory, image)
            path = directory / receipt['file']
            self.assertEqual(sources.verify(directory, receipt, image), path)
            with tarfile.open(path) as packed:
                entries = [(member.name, packed.extractfile(member).read()) for member in packed]
            name, data = entries[0]
            self.assertTrue(name.endswith('/source.tar'))
            for changed, error in (
                    ([(name, b'x' * len(data)), *entries[1:]], 'differs from catalog'),
                    (entries[1:], 'missing from catalog'),
                    ([entry for entry in entries if entry[0] != 'SOURCES.json'], 'catalog differs from receipt'),
                    (entries + [('extra/file', data)], 'differs from catalog'),
                    (entries + [entries[0]], 'Unsafe source archive member'),
                    (entries + [('../source', data)], 'Unsafe source archive member')):
                with self.subTest(error=error):
                    with tarfile.open(path, 'w:gz') as packed:
                        for filename, content in changed:
                            info = tarfile.TarInfo(filename)
                            info.size = len(content)
                            packed.addfile(info, io.BytesIO(content))
                    # Even a matching outer receipt cannot excuse a bad member.
                    receipt.update(sha256=sources.sha256(path), bytes=path.stat().st_size)
                    with self.assertRaisesRegex(ValueError, error):
                        sources.verify(directory, receipt, image)


class ReleaseCollection(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='pgrel-')
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        (self.root / 'CMakeLists.txt').write_text('project(putgd LANGUAGES C CXX)\n')
        (self.root / '.gitignore').write_text('/build/\n')
        (self.root / 'LICENSE').write_text('synthetic license fixture\n')
        (self.root / 'CMakePresets.json').write_text('{}\n')
        (self.root / 'THIRD_PARTY_NOTICES.md').write_text('synthetic notices fixture\n')
        for name in ('src/main.cpp', 'cmake/Dependencies.cmake', 'packaging/linux/CMakeLists.txt'):
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('// synthetic compilation-closure fixture\n')
        extension = self.root / 'integrations/gnome'
        extension.mkdir(parents=True)
        (extension / 'extension.js').write_text('// synthetic extension fixture\n')
        (extension / 'metadata.json').write_text('{}\n')
        # The GNOME ZIP carries the strings.js this catalog generates.
        catalog_dir = self.root / 'src/strings/en'
        catalog_dir.mkdir(parents=True)
        (catalog_dir / 'gnome.toml').write_text('[gnome.demo.label]\ntext = "Synthetic"\nused_by = ["gnome"]\ncontext = "Fixture."\n')
        self.proton_catalog = self.root / 'tools/proton/notices/SOURCES.json'
        self.proton_catalog.parent.mkdir(parents=True)
        catalog = {'schemaVersion': 1, 'materialsReady': True, 'helperSha256': 'a' * 64,
            'delivery': {'file': proton_sources.BUNDLE_NAME, 'bytes': 20, 'sha256': 'b' * 64,
                'parts': [{'file': name, 'bytes': 10, 'sha256': 'c' * 64}
                          for name in proton_sources.PART_NAMES]},
            'artifacts': [{'filename': 'helper-source.tar.gz', 'bytes': 10, 'sha256': 'd' * 64}]}
        self.proton_catalog.write_text(json.dumps(catalog))
        self.proton_inventory = {'runtimeSha256': catalog['helperSha256'],
            'sourceCatalogSha256': hashlib.sha256(self.proton_catalog.read_bytes()).hexdigest()}
        commands = [['git', 'init', '-q', str(self.root)],
                    ['git', '-C', str(self.root), 'add', '.'],
                    ['git', '-C', str(self.root), '-c', 'user.name=Fixture', '-c', 'user.email=fixture@example.invalid', 'commit', '-qm', 'fixture',
                     '--date', COMMITTED],
                    ['git', '-C', str(self.root), 'tag', TAG]]
        for command in commands:
            subprocess.run(command, check=True, env=dict(os.environ, GIT_COMMITTER_DATE=COMMITTED))
        self.release = collect.verify(self.root, TAG)
        identity = {field: self.release[field] for field in ('version', 'baseVersion', 'packageVersion', 'gitCommit', 'gitTree', 'commitCount')}
        identity.update(schemaVersion=1, dirty=False, sourceProvenance='git')
        self.inputs = self.root / 'build/inputs'
        for distro, kind, suffix, arch in [('ubuntu24.04', 'DEB', '.deb', 'amd64'), ('ubuntu26.04', 'DEB', '.deb', 'amd64'), ('debian13', 'DEB', '.deb', 'amd64'), ('fedora44', 'RPM', '.rpm', 'x86_64'), ('fedora45', 'RPM', '.rpm', 'x86_64'), ('archlinux', 'PACMAN', '.pkg.tar.zst', 'x86_64')]:
            directory = self.inputs / ('release-native-' + distro)
            directory.mkdir(parents=True)
            path = directory / ('synthetic' + suffix)
            path.write_bytes(b'byte-integrity fixture, not a native package')
            receipt = {'manifest': dict(identity), 'proton': self.proton_inventory, 'package': {'format': kind, 'architecture': arch, 'file': path.name, 'sha256': hashlib.sha256(path.read_bytes()).hexdigest(), 'size': path.stat().st_size}}
            (directory / 'native-audit.json').write_text(json.dumps(receipt))
        directory = self.inputs / 'release-appimage'
        directory.mkdir()
        path = directory / 'synthetic.AppImage'
        path.write_bytes(b'byte-integrity fixture, not an AppImage')
        image_sha = hashlib.sha256(path.read_bytes()).hexdigest()
        runtime = {'ffmpeg': {'commit': 'f' * 40}, 'gplComponents': [
            {'file': 'libx264.so.164', 'binaryPackage': 'libx264-164', 'binaryVersion': '2:0.164', 'sourcePackage': 'x264', 'sourceVersion': '2:0.164', 'publishSource': True}]}
        image_path = directory / 'appimage-build.json'
        image_path.write_text(json.dumps({'format': 'AppImage', 'architecture': 'x86_64', 'build': identity, 'postDeploymentAudit': {'proton': self.proton_inventory}, 'recordingRuntime': runtime, 'artifact': {'file': path.name, 'sha256': image_sha, 'bytes': path.stat().st_size}}))
        image = add_inventory(json.loads(image_path.read_text()))
        image_path.write_text(json.dumps(image))
        write_source(directory, image)
        self.write_appimage(TAG)
        directory = self.inputs / 'release-native-ubuntu24.04'
        archive = directory / ('putgd-' + identity['version'] + '-source.tar.gz')
        self.source_receipt = create_archive(self.root, archive, identity)
        (directory / 'source-archive.json').write_text(json.dumps(self.source_receipt))
        compiled = {**identity, 'dirty': None, 'sourceProvenance': 'supplied',
                    'version': self.source_receipt['localBuild']['version'],
                    'packageVersion': identity['baseVersion'] + '~dev+g' + identity['gitCommit'][:12]}
        self.source_result = {'passed': True, 'archive': self.source_receipt['artifact'], 'compiledBuild': compiled,
                              'rebuiltProton': {'sha256': catalog['helperSha256'], 'bundledSha256': catalog['helperSha256']},
                              'identityMatchedPrograms': ['putgd', 'putgd-cli', 'putgd-ui', 'putgd-capture', 'putgd-s3-worker', 'putgd-b2-worker', 'putgd-http-worker', 'putgd-webdav-worker', 'putgd-sftp-worker', 'putgd-gcs-worker', 'putgd-gdrive-worker', 'putgd-dropbox-worker', 'putgd-uguu-worker', 'putgd-catbox-worker', 'putgd-imgur-worker', 'putgd-ocr']}
        directory = self.inputs / 'release-source-build'
        directory.mkdir(exist_ok=True)
        (directory / 'source-build-results.json').write_text(json.dumps(self.source_result))
        self.output = self.root / 'build/output'

    def write_appimage(self, tag, information=None, url=None):
        """The image embeds tag's update information; its .zsync names the signer's mirror copy (#293)."""
        directory = self.inputs / 'release-appimage'
        path = directory / 'synthetic.AppImage'
        make_appimage(path, appimage_update.update_information(tag) if information is None else information,
                      b'byte-integrity fixture, not an AppImage' * 100)
        name = 'putgd-' + tag[1:] + '-x86_64.AppImage'
        url = url or appimage_update.mirror_url(tag, name)
        zsync = directory / 'synthetic.AppImage.zsync'
        make_zsync(zsync, path, name, url)
        receipt_path = directory / 'appimage-build.json'
        receipt = json.loads(receipt_path.read_text())
        receipt['artifact'] = {'file': path.name, 'sha256': hashlib.sha256(path.read_bytes()).hexdigest(),
                               'bytes': path.stat().st_size}
        receipt['update'] = {'information': appimage_update.update_information(tag),
            'zsync': {'file': zsync.name, 'url': url, 'sha256': hashlib.sha256(zsync.read_bytes()).hexdigest(),
                      'bytes': zsync.stat().st_size}}
        receipt_path.write_text(json.dumps(receipt))
        write_source(directory, receipt)
        self.write_sboms()
        return receipt_path, zsync

    def write_sboms(self):
        """Each package's SBOM names that package's bytes (sbom.py, #420)."""
        directory = self.inputs / 'release-sbom'
        shutil.rmtree(directory, ignore_errors=True)
        directory.mkdir()
        receipts = {}
        for label in ('appimage', 'ubuntu24.04', 'ubuntu26.04', 'debian13', 'fedora44', 'fedora45', 'archlinux'):
            package = (self.inputs / 'release-appimage/synthetic.AppImage' if label == 'appimage' else
                       self.inputs / ('release-native-' + label) / ('synthetic.pkg.tar.zst' if label == 'archlinux' else 'synthetic.rpm' if label.startswith('fedora') else 'synthetic.deb'))
            digest = hashlib.sha256(package.read_bytes()).hexdigest()
            path = directory / ('putgd-' + self.release['version'] + '-' + label + '.cdx.json')
            path.write_text(json.dumps({'bomFormat': 'CycloneDX', 'metadata': {'component': {
                'name': package.name, 'hashes': [{'alg': 'SHA-256', 'content': digest}]}}, 'components': []}))
            receipts[label] = {'label': label, 'file': path.name, 'sha256': hashlib.sha256(path.read_bytes()).hexdigest(),
                               'packageSha256': digest}
        (directory / 'sbom-receipts.json').write_text(json.dumps({'schemaVersion': 1, 'sboms': receipts}))

    def run_collection(self):
        return collect.collect(self.root, self.inputs, self.output, TAG, installers_only=True)

    def test_installer_layout_links_sources_and_keeps_debug_out_of_public_assets(self):
        (self.inputs / 'credentials.txt').write_text('synthetic excluded fixture')
        self.run_collection()
        files = {p.name for p in self.output.iterdir() if p.is_file()}
        self.assertEqual(files, support_assets.inventory(self.release['version']))
        self.assertEqual(len(files), 19)
        self.assertNotIn('credentials.txt', files)
        self.assertFalse((self.output / 'sources/credentials.txt').exists())
        self.assertFalse(any(name.endswith(('.tar.gz', '.zip', '.part1', '.part2')) or (name.endswith('.tar.zst') and not name.endswith('.pkg.tar.zst')) for name in files))
        for line in (self.output / 'SHA256SUMS').read_text().splitlines():
            digest, name = line.split('  ', 1)
            self.assertEqual(digest, collect.sha256(self.output / name))
        delivery = json.loads((self.output / 'source-delivery.json').read_text())
        support_assets.validate(delivery, self.release, appimage_update.REPOSITORY)
        for name, item in delivery['assets'].items():
            path = self.output / 'sources' / name
            self.assertEqual(collect.sha256(path), item['sha256'])
            self.assertEqual(path.stat().st_size, item['bytes'])
        manifest = json.loads((self.output / 'release-builds.json').read_text())
        self.assertEqual(manifest['assetLayout'], support_assets.LAYOUT)
        self.assertEqual(manifest['sources'], delivery)

    def test_installer_layout_still_requires_exact_appimage_source_bytes(self):
        path = next((self.inputs / 'release-appimage').glob('*-appimage-complete-source.tar.gz'))
        path.write_bytes(b'corrupt sources')
        with self.assertRaisesRegex(ValueError, 'source bytes'):
            self.run_collection()
        self.assertFalse(self.output.exists())

    def test_source_staging_retains_exact_archive_and_build_evidence_only(self):
        build = self.root / 'build/source-staging'
        export = build / 'source-export'
        export.mkdir(parents=True)
        for name in ('source-archive.json', 'putgd-26.1022.1-source.tar.gz', 'private-context.txt'):
            (export / name).write_bytes(name.encode())
        compile_dir = build / 'source-build'
        compile_dir.mkdir()
        for name in ('results.json', 'parameters.json', 'build.log', 'private-context.txt'):
            (compile_dir / name).write_bytes(name.encode())
        output = build / 'artifact'
        stage(build, output, 'native')
        self.assertEqual({p.name for p in output.iterdir()}, {'source-archive.json', 'putgd-26.1022.1-source.tar.gz'})
        output = build / 'source-build-artifact'
        stage(build, output, 'source-build')
        self.assertEqual({p.name for p in output.iterdir()},
                         {'source-build-results.json', 'source-build-parameters.json', 'source-build.log'})
        self.assertEqual((output / 'source-build-results.json').read_bytes(), b'results.json')

    def test_other_helper_or_catalog_package_inventory_rejected_before_output(self):
        path = self.inputs / 'release-native-fedora44/native-audit.json'
        original = json.loads(path.read_text())
        for field in ('runtimeSha256', 'sourceCatalogSha256'):
            receipt = json.loads(json.dumps(original))
            receipt['proton'][field] = '0' * 64
            path.write_text(json.dumps(receipt))
            with self.assertRaisesRegex(ValueError, 'Proton package'):
                self.run_collection()
            self.assertFalse(self.output.exists())

    def test_corrupt_source_archive_rejected_before_output(self):
        archive = self.inputs / 'release-native-ubuntu24.04' / self.source_receipt['artifact']['file']
        original = archive.read_bytes()
        archive.write_bytes(bytes([original[0] ^ 1]) + original[1:])
        self.assertEqual(archive.stat().st_size, len(original))
        with self.assertRaisesRegex(ValueError, 'Source archive bytes'):
            self.run_collection()
        self.assertFalse(self.output.exists())

    def test_failed_other_commit_or_missing_helper_source_build_rejected(self):
        path = self.inputs / 'release-source-build/source-build-results.json'
        for changed in ({'passed': False}, {'archive': {**self.source_receipt['artifact'], 'sha256': '0' * 64}}, {'compiledBuild': {**self.source_result['compiledBuild'], 'gitCommit': '0' * 40}},
                        {'identityMatchedPrograms': ['putgd']}):
            with self.subTest(changed=changed):
                path.write_text(json.dumps({**self.source_result, **changed}))
                with self.assertRaisesRegex(ValueError, 'successful production build'):
                    self.run_collection()
                self.assertFalse(self.output.exists())
        path.write_text(json.dumps({**self.source_result,
                                    'rebuiltProton': {'sha256': '0' * 64, 'bundledSha256': '0' * 64}}))
        with self.assertRaisesRegex(ValueError, 'rebuilt Proton helper'):
            self.run_collection()
        self.assertFalse(self.output.exists())

    def test_sbom_of_other_bytes_rejected_before_output(self):
        directory = self.inputs / 'release-sbom'
        receipts = json.loads((directory / 'sbom-receipts.json').read_text())
        receipts['sboms']['fedora44']['packageSha256'] = '0' * 64
        (directory / 'sbom-receipts.json').write_text(json.dumps(receipts))
        with self.assertRaisesRegex(ValueError, 'SBOM differs from its receipt or package: fedora44'):
            self.run_collection()
        self.assertFalse(self.output.exists())
        self.write_sboms()
        path = directory / receipts['sboms']['appimage']['file']
        bom = json.loads(path.read_text())
        bom['metadata']['component']['hashes'][0]['content'] = '0' * 64
        path.write_text(json.dumps(bom))
        receipts = json.loads((directory / 'sbom-receipts.json').read_text())
        receipts['sboms']['appimage']['sha256'] = hashlib.sha256(path.read_bytes()).hexdigest()
        (directory / 'sbom-receipts.json').write_text(json.dumps(receipts))
        with self.assertRaisesRegex(ValueError, 'SBOM names another package: appimage'):
            self.run_collection()
        self.assertFalse(self.output.exists())
        del receipts['sboms']['debian13']
        (directory / 'sbom-receipts.json').write_text(json.dumps(receipts))
        with self.assertRaisesRegex(ValueError, 'SBOMs differ from the release packages'):
            self.run_collection()

    def test_corrupt_bytes_rejected_before_output(self):
        path = self.inputs / 'release-native-ubuntu24.04/synthetic.deb'
        original = path.read_bytes()
        path.write_bytes(bytes([original[0] ^ 1]) + original[1:])
        self.assertEqual(path.stat().st_size, len(original))
        with self.assertRaisesRegex(ValueError, 'bytes'):
            self.run_collection()
        self.assertFalse(self.output.exists())

    def test_same_version_other_source_rejected_before_output(self):
        for rel, key in (('release-appimage/appimage-build.json', 'build'),
                         ('release-native-fedora44/native-audit.json', 'manifest')):
            path = self.inputs / rel
            original = path.read_text()
            receipt = json.loads(original)
            receipt[key]['gitCommit'] = '0' * 40
            path.write_text(json.dumps(receipt))
            try:
                with self.subTest(receipt=rel), self.assertRaisesRegex(ValueError, 'identity'):
                    self.run_collection()
                self.assertFalse(self.output.exists())
            finally:
                path.write_text(original)

    def test_appimage_update_information_and_zsync_bind_release_before_output(self):
        # A lab or development image, another channel, another repository or a
        # .zsync for other bytes never reaches a release (#293).
        cases = [('update information', dict(information='zsync|http://127.0.0.1:8765/appimage.zsync')),
                 ('update information', dict(information='')),
                 ('update information', dict(information='zsync|https://app.put.gd/dl/nightly/appimage.zsync')),
                 # The GitHub asset redirects, which zsync2 can't follow on Fedora 44 (#297).
                 ('release mirror', dict(url=appimage_update.asset_url(appimage_update.REPOSITORY, TAG,
                                                                       'putgd-26.1022.1-x86_64.AppImage')))]
        for message, change in cases:
            self.write_appimage(TAG, **change)
            with self.assertRaisesRegex(ValueError, message):
                self.run_collection()
            self.assertFalse(self.output.exists())
        receipt_path, zsync = self.write_appimage(TAG)
        image = zsync.with_name('synthetic.AppImage')
        make_zsync(zsync, image, 'putgd-26.1022.1-x86_64.AppImage', json.loads(receipt_path.read_text())['update']['zsync']['url'],
                   length=image.stat().st_size // 2048 * 2048)
        receipt = json.loads(receipt_path.read_text())
        receipt['update']['zsync'].update(sha256=hashlib.sha256(zsync.read_bytes()).hexdigest(), bytes=zsync.stat().st_size)
        receipt_path.write_text(json.dumps(receipt))
        with self.assertRaisesRegex(ValueError, 'other image bytes'):
            self.run_collection()
        zsync.write_bytes(b'tampered')
        with self.assertRaisesRegex(ValueError, '.zsync bytes'):
            self.run_collection()
        zsync.unlink()
        with self.assertRaisesRegex(ValueError, 'missing'):
            self.run_collection()
        receipt['update'] = None
        receipt_path.write_text(json.dumps(receipt))
        with self.assertRaisesRegex(ValueError, 'update information'):
            self.run_collection()
        self.assertFalse(self.output.exists())
        self.write_appimage(TAG)
        self.run_collection()
        self.assertEqual((self.output / 'putgd-26.1022.1-x86_64.AppImage.zsync').read_bytes(), zsync.read_bytes())

    def test_missing_or_foreign_debian_package_rejected_before_output(self):
        directory = self.inputs / 'release-native-debian13'
        path = directory / 'native-audit.json'
        receipt = json.loads(path.read_text())
        receipt['package']['format'] = 'RPM'
        path.write_text(json.dumps(receipt))
        with self.assertRaisesRegex(ValueError, 'debian13'):
            self.run_collection()
        self.assertFalse(self.output.exists())
        shutil.rmtree(directory)
        with self.assertRaises(FileNotFoundError):
            self.run_collection()
        self.assertFalse(self.output.exists())


if __name__ == '__main__':
    unittest.main()

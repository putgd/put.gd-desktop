"""Synthetic source inventory/bytes for collector tests; never desktop evidence."""
import hashlib
import io
import json
from pathlib import Path
import subprocess
import tarfile
from unittest.mock import patch

import appimage_complete_sources as complete


def add_inventory(image):
    lock = json.loads((complete.ROOT / 'packaging/appimage/runtime-source.json').read_text())
    pins = []
    components = []
    for name in ('putgd', 'proton-helper', 'appimage-runtime', 'ffmpeg', 'icu', 'layershell', 'aws-sdk-cpp', 'qtbase', 'ubuntu:gtk'):
        source = {'repository': 'https://example.invalid/' + name.replace(':', '-'), 'commit': 'a' * 40}
        if name == 'putgd':
            source['commit'] = image['build']['gitCommit']
        if name == 'proton-helper':
            source = {'sourceCatalog': 'SOURCES.json', 'commit': 'b' * 40}
        if name == 'ubuntu:gtk':
            source = {'sourcePackage': 'gtk+3.0', 'sourceVersion': '3.24.41-4ubuntu1'}
        if name == 'qtbase':
            pins.append({**source, 'release': '6.12.0'})
        components.append({'id': name, 'source': source})
    image['notices'] = {'inventory': {'components': components}}
    image['toolLock'] = {'buildInputs': {'qtLicenseSources': pins}, 'tools': [{'name': 'runtime-x86_64', **lock['runtime']}]}
    return image


def write_source(directory, image):
    components = complete.inventory(image)
    files = {}
    records = []
    for item in components:
        if 'external' in item:
            records.append(item)
        else:
            name = item['id'].replace(':', '-')
            records.append({**item, 'directory': name})
            files[name + '/source.tar'] = b'synthetic source archive'
    runtime = complete.runtime_inputs(image, complete.ROOT / 'packaging/appimage/runtime-source.json')
    catalog = {'components': records, 'runtime': runtime, 'appImage': image['artifact'],
               'files': [{'file': name, 'sha256': hashlib.sha256(data).hexdigest(), 'bytes': len(data)} for name, data in files.items()]}
    files['SOURCES.json'] = json.dumps(catalog).encode()
    files['README.txt'] = b'synthetic source fixture'
    path = directory / complete.archive_name(image['build']['version'])
    with tarfile.open(path, 'w:gz') as tar:
        for name, data in files.items():
            info = tarfile.TarInfo(name); info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
    receipt = {'format': 'appimage-complete-source', 'file': path.name, 'sha256': complete.sha256(path),
               'bytes': path.stat().st_size, 'appImage': image['artifact'], 'components': components, 'runtime': runtime}
    (directory / complete.RECEIPT_NAME).write_text(json.dumps(receipt))
    return receipt


def build_source(output, image, cache, *, calls=None, **options):
    """Run the real collector on synthetic downloads; calls records which sources it fetched."""
    calls = [] if calls is None else calls

    def git(source, _cache, target):
        calls.append(source['repository'])
        target.mkdir()
        (target / 'tree.tar').write_bytes(source['commit'].encode())
        (target / 'TREES.json').write_text('[]\n')
        return [{'file': 'tree.tar', 'treePath': '', 'commit': source['commit']}]

    def apt(package, version, target):
        calls.append(package)
        data = b'synthetic distro source'
        (target / 'source.tar.xz').write_bytes(data)
        (target / 'source.dsc').write_text(f'Source: {package}\nVersion: {version}\nChecksums-Sha256:\n '
                                           f'{hashlib.sha256(data).hexdigest()} {len(data)} source.tar.xz\n')
        return {'method': 'synthetic'}

    def fetch(item, target):
        calls.append(item['file'])
        target.write_bytes(item['file'].encode())

    def show(*args, **_):
        # Build recipes come from the image's commit, which a synthetic image does not have.
        assert args[3] == 'show' and args[4].startswith(image['build']['gitCommit'] + ':'), args
        return subprocess.CompletedProcess(args, 0, args[4].encode())

    output.mkdir(parents=True, exist_ok=True)
    receipt = output / 'appimage-build.json'
    receipt.write_text(json.dumps(image))
    with patch.object(complete, '_run', show):
        return complete.build(receipt, output, 1, cache, complete.ROOT / 'packaging/appimage/runtime-source.json',
                              git=git, apt=apt, fetch=fetch, **options)

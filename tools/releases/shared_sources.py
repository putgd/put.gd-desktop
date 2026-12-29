"""Third-party AppImage sources that many nightlies share, published once.

The bundled Ubuntu packages, Qt, the AWS SDK, FFmpeg and the other components change rarely, but
their sources are nearly all of the 1.5 GB source archive. One permanent GitHub release holds each
distinct set of them. A nightly's own source archive then carries only its build recipes and a
catalog, which names the shared files by name, size and SHA-256.

A set's file names start with the key of what it covers and end with the digest of its manifest, so
different bytes never share a name and a published file is never replaced. The manifest is uploaded
after its archive. A partial pair is never used to publish a new nightly.
"""
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import tarfile
from urllib.parse import quote

from audit_native import sha256

TAG = 'appimage-third-party-sources'
PREFIX = 'appimage-third-party-source-'
FORMAT = 'appimage-third-party-source'
NAME = re.compile(re.escape(PREFIX) + r'([0-9a-f]{16})-([0-9a-f]{16})\.(json|tar\.gz)')


def encode(value):
    return json.dumps(value, sort_keys=True, indent=1).encode() + b'\n'


def key(contents):
    """Identify a set by what it covers: Ubuntu packages, pinned repositories and the runtime closure."""
    return hashlib.sha256(encode({'format': 1, **contents})).hexdigest()


def names(manifest_bytes, contents):
    """The set's manifest and archive file names."""
    stem = PREFIX + key(contents)[:16] + '-' + hashlib.sha256(manifest_bytes).hexdigest()[:16]
    return stem + '.json', stem + '.tar.gz'


def reference(repository, manifest_bytes, manifest):
    """What a nightly records about the set it relies on."""
    name, archive = names(manifest_bytes, manifest['contents'])
    return {'repository': repository, 'tag': TAG, 'url': f'https://github.com/{repository}/releases/tag/{TAG}',
            'manifest': name, 'archive': archive,
            'assets': {name: {'sha256': hashlib.sha256(manifest_bytes).hexdigest(), 'bytes': len(manifest_bytes)},
                       # Spelled out, so a set just made and the same set read back give the same bytes.
                       archive: {field: manifest['archive'][field] for field in ('sha256', 'bytes')}}}


def release_note(shared):
    """The sentence release notes use, linking straight to the archive."""
    link = f'https://github.com/{shared["repository"]}/releases/download/{TAG}/{shared["archive"]}'
    return f'The sources of the AppImage\'s third-party components are in [{shared["archive"]}]({link}). '


def validate(shared):
    """Reject a reference whose names, link or checksums could not have come from reference()."""
    manifest, archive = (NAME.fullmatch(str(shared.get(field, ''))) for field in ('manifest', 'archive'))
    assets = shared.get('assets', {})
    if (not manifest or not archive or manifest[3] != 'json' or archive[3] != 'tar.gz'
            or manifest.group(1, 2) != archive.group(1, 2) or set(assets) != {shared['manifest'], shared['archive']}
            or shared.get('tag') != TAG
            or shared.get('url') != f'https://github.com/{shared.get("repository")}/releases/tag/{TAG}'):
        raise ValueError('Shared source reference is malformed')
    for item in assets.values():
        if (type(item.get('bytes')) is not int or item['bytes'] <= 0
                or not re.fullmatch('[0-9a-f]{64}', str(item.get('sha256', '')))):
            raise ValueError('Invalid shared source checksum or size')
    if not assets[shared['manifest']]['sha256'].startswith(manifest[2]):
        raise ValueError('Shared source manifest differs from its name')


def load_manifest(path, shared, contents):
    """Read the manifest a reference names, checked against its digest and what the image needs."""
    validate(shared)
    if path.is_symlink() or not path.is_file():
        raise ValueError('Shared source manifest is missing')
    data = path.read_bytes()
    manifest = json.loads(data)
    if reference(shared['repository'], data, manifest) != shared or manifest.get('format') != FORMAT:
        raise ValueError('Shared source manifest differs from its reference')
    if manifest['contents'] != contents:
        raise ValueError('Shared sources cover other components than this image')
    check_files(manifest)
    return manifest


def verify_archive(path, shared, manifest):
    """Check a downloaded or new archive member by member against its manifest."""
    expected = shared['assets'][shared['archive']]
    if (path.is_symlink() or not path.is_file() or path.stat().st_size != expected['bytes']
            or sha256(path) != expected['sha256']):
        raise ValueError('Shared source archive differs from its manifest')
    files = {item['file']: (item['bytes'], item['sha256']) for item in manifest['files']}
    found = {}
    with tarfile.open(path) as packed:
        for member in packed:
            if (not member.isfile() or Path(member.name).is_absolute() or '..' in Path(member.name).parts
                    or member.name in found):
                raise ValueError('Unsafe source archive member')
            with packed.extractfile(member) as stream:
                found[member.name] = (member.size, hashlib.file_digest(stream, 'sha256').hexdigest())
    if found != files or len(files) != len(manifest['files']):
        raise ValueError('Shared source archive files differ from its manifest')


def ubuntu_directory(key):
    return 'ubuntu/' + key.split('@', 1)[0] + '-' + hashlib.sha256(key.encode()).hexdigest()[:12]


def check_files(manifest):
    """Check the published inventory before skipping the source downloads."""
    files = set()
    for item in manifest['files']:
        name = item['file']
        if (not isinstance(name, str) or not name or Path(name).is_absolute() or '..' in Path(name).parts
                or name in files or type(item['bytes']) is not int or item['bytes'] < 0
                or not re.fullmatch('[0-9a-f]{64}', item['sha256'])):
            raise ValueError('Invalid shared source file')
        files.add(name)
    contents = manifest['contents']
    required = {'THIRD-PARTY-SOURCES.json', 'THIRD-PARTY-README.txt', 'runtime/source-lock.json'}
    required.update('runtime/' + archive['file'] for archive in contents['runtime']['archives'])
    directories = {'upstream/' + name for name in contents['upstream']}
    directories.update(ubuntu_directory(key) for key in contents['ubuntu'])
    directories.update('runtime/' + recipe['id'] for recipe in contents['runtime']['recipes'])
    if not required.issubset(files) or not directories.issubset({str(Path(name).parent) for name in files}):
        raise ValueError('Incomplete shared source inventory')


def uploaded(asset, expected):
    return (asset.get('state') == 'uploaded' and asset.get('size') == expected['bytes']
            and asset.get('digest') == 'sha256:' + expected['sha256'])


def lookup(api, contents, *, seed=None):
    """Return a published manifest, or None if we can add or finish a verified local pair."""
    metadata = api.json('releases/tags/' + quote(TAG, safe=''))
    if metadata.get('draft') is not False or metadata.get('prerelease') is not True:
        raise ValueError('The shared source release must be a public prerelease')
    assets = {asset['name']: asset for asset in metadata['assets']}
    prefix = PREFIX + key(contents)[:16] + '-'
    matching = {name for name in assets if name.startswith(prefix)}
    if seed is not None and not matching.issubset(seed):
        raise ValueError('Another shared source set exists for these components')
    for name in sorted(matching):
        if not name.endswith('.json'):
            continue
        if assets[name].get('state') != 'uploaded':
            continue
        data = api.asset_bytes(assets[name]['id'])
        manifest = json.loads(data)
        shared = reference(api.repository, data, manifest)
        validate(shared)
        if (shared['manifest'] != name or manifest['contents'] != contents
                or manifest.get('format') != FORMAT or manifest.get('schemaVersion') != 1
                or not isinstance(manifest.get('files'), list) or not manifest['files']):
            raise ValueError('Published shared source set is damaged: ' + name)
        check_files(manifest)
        for filename, expected in shared['assets'].items():
            if not uploaded(assets.get(filename, {}), expected):
                raise ValueError('Published shared source file is damaged: ' + filename)
        return data, manifest
    # Only the publisher with both verified files can finish its interrupted first upload.
    # A fresh package build cannot rely on an archive without a published manifest.
    for name in matching:
        if seed is None or (assets[name].get('state') != 'starter' and not uploaded(assets[name], seed[name])):
            raise ValueError('Shared source upload is incomplete or conflicting')
    if metadata.get('immutable') or len(assets) + 2 - len(matching) > 1000:
        raise ValueError('Shared source release cannot accept a new pair')
    return None


def available(api, contents, *, seed=None):
    """Return (use the shared release, the published set or None). Any doubt means a full archive."""
    try:
        return True, lookup(api, contents, seed=seed)
    except (subprocess.SubprocessError, OSError, ValueError, KeyError, TypeError) as error:
        # Without the release there is nothing to share, and every run would warn about it.
        missing = 'HTTP 404' in str(getattr(error, 'stderr', ''))
        print(('' if missing else '::warning::') + f'Collecting the full source archive: no usable {TAG} release ({error})',
              file=sys.stderr, flush=True)
        return False, None

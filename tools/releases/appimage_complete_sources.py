#!/usr/bin/env python3
"""Collect complete AppImage sources, bound to every component of its receipt.

put.gd and Proton sources remain the release's separately verified assets. All
other bundled components (including static runtime dependencies) are collected
here. Downloads never execute source code. Missing exact sources are fatal.
"""
import argparse
from collections import deque
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
import hashlib
import http.client
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request
import urllib.error
from urllib.parse import urlencode, urlsplit
import zlib

import appimage_gst
from audit_native import sha256

RECEIPT_NAME = 'appimage-complete-source.json'
ROOT = Path(__file__).resolve().parents[2]


def archive_name(version):
    if not re.fullmatch(r'[0-9][A-Za-z0-9.+~_-]{0,127}', version):
        raise ValueError('Unsafe source asset version')
    return 'putgd-' + version + '-appimage-complete-source.tar.gz'


def inventory(receipt):
    components = receipt['notices']['inventory']['components']
    records = []
    seen = set()
    for item in components:
        name = item['id']
        if name in seen or name in ('.', '..') or not re.fullmatch(r'[A-Za-z0-9:+_.-]+', name):
            raise ValueError('Duplicate or unsafe component in AppImage inventory')
        seen.add(name)
        source = item['source']
        if name == 'putgd':
            if source.get('commit') != receipt['build']['gitCommit']:
                raise ValueError('put.gd source identity differs from AppImage')
            record = {'id': name, 'external': 'putgd-' + receipt['build']['version'] + '-source.tar.gz', 'source': source}
        elif name == 'proton-helper':
            record = {'id': name, 'external': 'proton-source-catalog.json', 'source': source}
        elif name.startswith('ubuntu:'):
            if not re.fullmatch(r'[a-z0-9][a-z0-9+.-]*', source.get('sourcePackage', '')) or not re.fullmatch(r'[A-Za-z0-9:.+~_-]+', source.get('sourceVersion', '')):
                raise ValueError('Distro component has no exact source package')
            record = {'id': name, 'source': source}
        elif source.get('repository') and re.fullmatch(r'[0-9a-f]{40}', source.get('commit', '')):
            record = {'id': name, 'source': source}
        else:
            raise ValueError('Bundled component has no complete source mapping: ' + name)
        records.append(record)
    required = {'putgd', 'proton-helper', 'appimage-runtime', 'ffmpeg', 'icu', 'layershell', 'aws-sdk-cpp'}
    if not required.issubset(seen):
        raise ValueError('Incomplete AppImage component inventory')
    for name in ('leptonica', 'tesseract', 'zxing', 'tessdata_fast'):
        pin = receipt['toolLock']['buildInputs'].get(name)
        if pin:
            match = next((r for r in records if r['id'] == name), None)
            if match is None or match['source']['commit'] != pin['commit']:
                raise ValueError('OCR source inventory differs from pinned input: ' + name)
    icu = receipt['toolLock']['buildInputs'].get('icu')
    if icu and 'patchSha256' in icu:
        source = next(r['source'] for r in records if r['id'] == 'icu')
        if source != {key: icu[key] for key in ('repository', 'commit', 'patchSha256')}:
            raise ValueError('ICU source or backport differs from pinned input')
    # Also require every current Qt module pin, rather than silently accepting
    # an old inventory that predates Qt's complete SPDX/module mapping.
    qt = receipt['toolLock']['buildInputs']['qtLicenseSources']
    for pin in qt:
        name = pin['repository'].rsplit('/', 1)[-1].removesuffix('.git')
        match = next((r for r in records if r['id'] == name), None)
        if match is None or match['source']['commit'] != pin['commit']:
            raise ValueError('Qt source inventory differs from pinned modules')
    return sorted(records, key=lambda item: item['id'])


def distro_source_key(source):
    return source['sourcePackage'] + '@' + source['sourceVersion']


def distro_cache_entry(key):
    return hashlib.sha256(key.encode()).hexdigest()


def distro_cache_key(receipt):
    """Identify the Ubuntu source downloads this image needs: each source package and version.

    These pairs alone choose what lands in the cached tree. The tree holds nothing else, and
    each download's checksums come from its own .dsc, so no pin file or description belongs here.
    """
    keys = {distro_source_key(item['source']) for item in inventory(receipt) if item['id'].startswith('ubuntu:')}
    return hashlib.sha256('\n'.join(sorted(keys)).encode()).hexdigest()


def git_cache_key(receipt, closure):
    """Identify the git sources this image needs: each repository and its pinned commit."""
    pins = [item['source'] for item in inventory(receipt)
            if 'external' not in item and not item['id'].startswith('ubuntu:')] + closure['recipes']
    return hashlib.sha256('\n'.join(sorted({git_source_key(pin) for pin in pins})).encode()).hexdigest()


def runtime_inputs(receipt, path):
    lock = json.loads(path.read_text())
    runtime = next(t for t in receipt['toolLock']['tools'] if t['name'] == 'runtime-x86_64')
    if lock['runtime'] != {k: runtime[k] for k in ('commit', 'sha256')}:
        raise ValueError('Runtime source closure is for another runtime binary')
    if not lock.get('archives') or not lock.get('recipes'):
        raise ValueError('Runtime source closure is incomplete')
    return lock


def _run(*args, **kwargs):
    return subprocess.run(list(args), check=True, stdout=subprocess.PIPE, **kwargs)


GIT_ATTEMPTS = 3
GIT_COMMAND_SECONDS = 240
# Now and then a connection hangs before any data arrives, and a new one works at once. So a first try gets
# 45 seconds. Every source needs less than 30, except this one.
GIT_FIRST_TRY_SECONDS = 45
GIT_SLOW_SOURCE = 'https://github.com/aws/aws-sdk-cpp'
# Git gives up on a transfer that stays under 1000 bytes a second for two minutes.
# aws-sdk-cpp takes 52 to 76 seconds, and GitHub can be silent while it prepares the data.
GIT_NETWORK = {'GIT_HTTP_LOW_SPEED_LIMIT': '1000', 'GIT_HTTP_LOW_SPEED_TIME': '120', 'GIT_TERMINAL_PROMPT': '0'}


def checkout_git(repository, commit, checkout, *, sleep=time.sleep):
    """Fetch one pinned commit and its submodules, starting afresh when a transfer fails or stalls."""
    environment = {**os.environ, **GIT_NETWORK}
    slow = repository.removesuffix('.git') == GIT_SLOW_SOURCE

    def git(*args):
        seconds = GIT_FIRST_TRY_SECONDS if attempt == 1 and not slow else GIT_COMMAND_SECONDS
        # timeout also ends git's transfer helper, which would otherwise keep our pipe open.
        _run('timeout', '--kill-after=10', str(seconds), 'git', '-C', str(checkout), *args, env=environment)

    for attempt in range(1, GIT_ATTEMPTS + 1):
        try:
            _run('git', 'init', str(checkout))
            git('remote', 'add', 'origin', repository)
            git('fetch', '--depth=1', 'origin', commit)
            git('sparse-checkout', 'set', '--no-cone', '/.gitmodules')
            git('checkout', '--detach', commit)
            git('submodule', 'update', '--init', '--recursive', '--depth=1', '--jobs=4')
            return
        except subprocess.CalledProcessError as error:
            shutil.rmtree(checkout, ignore_errors=True)
            if attempt == GIT_ATTEMPTS:
                raise
            print(f'::warning::Fetching {repository} again: attempt {attempt} of {GIT_ATTEMPTS} '
                  f'ended with status {error.returncode}', file=sys.stderr, flush=True)
            sleep(5 * attempt)


def git_source_key(source):
    return source['repository'] + '@' + source['commit']


def git_cache_entry(key):
    return hashlib.sha256(key.encode()).hexdigest()


def submodules(repository, commit):
    """List the path and pinned commit of each submodule in a commit's tree."""
    found = []
    for entry in _run('git', '-C', str(repository), 'ls-tree', '-rz', commit).stdout.split(b'\0'):
        if entry.startswith(b'160000 '):
            metadata, path = entry.split(b'\t', 1)
            found.append((path.decode(), metadata.split()[2].decode()))
    return found


def download_lfs(checkout, commit, *, sleep=time.sleep):
    """Make Git LFS put every file a commit's archive needs into the checkout's repository.

    It downloads a file when git archive writes it, so a second attempt only gets what is missing.
    """
    for attempt in range(1, GIT_ATTEMPTS + 1):
        try:
            _run('timeout', '--kill-after=10', str(GIT_COMMAND_SECONDS), 'git', '-C', str(checkout),
                 'archive', '--format=tar', '--output=/dev/null', commit, env={**os.environ, **GIT_NETWORK})
            return
        except subprocess.CalledProcessError as error:
            if attempt == GIT_ATTEMPTS:
                raise
            print(f'::warning::Archiving {commit} again: attempt {attempt} of {GIT_ATTEMPTS} '
                  f'ended with status {error.returncode}', file=sys.stderr, flush=True)
            sleep(5 * attempt)


def pack_checkout(checkout, commit, packs):
    """Write a fetched commit and its recursive submodules as one git pack each, and their Git LFS files."""
    download_lfs(checkout, commit)
    directory = _run('git', '-C', str(checkout), 'rev-parse', '--path-format=absolute', '--git-common-dir')
    for path in (Path(directory.stdout.decode().strip()) / 'lfs/objects').rglob('*'):
        if path.is_file():
            (packs / 'lfs').mkdir(exist_ok=True)
            shutil.copyfile(path, packs / 'lfs' / path.name)
    with (packs / (commit + '.pack')).open('wb') as stream:
        subprocess.run(['git', '-C', str(checkout), 'pack-objects', '--revs', '--stdout', '--quiet'],
                       input=(commit + '\n').encode(), stdout=stream, check=True)
    for path, child in submodules(checkout, commit):
        pack_checkout(checkout / path, child, packs)


def fetch_packs(repository, commit, packs):
    with tempfile.TemporaryDirectory(prefix='pggit-') as temp:
        checkout = Path(temp) / 'checkout'
        checkout_git(repository, commit, checkout)
        actual = _run('git', '-C', str(checkout), 'rev-parse', 'HEAD').stdout.decode().strip()
        if actual != commit:
            raise ValueError('Source checkout differs from component commit')
        packs.mkdir(parents=True)
        pack_checkout(checkout, commit, packs)


def open_lfs(packs, store):
    """Lay out the Git LFS files kept with a source, each under the SHA-256 of its own bytes.

    The pinned tree names an LFS file by its SHA-256, so git archive cannot find one that changed,
    and fails: the rebuilt repository has no server to ask.
    """
    for path in (packs / 'lfs').glob('*'):
        copy = store / 'copy'
        shutil.copyfile(path, copy)
        digest = sha256(copy)
        target = store / 'objects' / digest[:2] / digest[2:4] / digest
        target.parent.mkdir(parents=True, exist_ok=True)
        copy.rename(target)


def open_pack(pack, commit, repository):
    """Rebuild a repository from a pack, which may come from a cache.

    index-pack takes nothing on trust: it computes every object's ID from the object's bytes.
    A changed object therefore no longer has the ID that the pinned commit leads to. fsck then
    fails, as it does for an object left out. git archive alone would not always notice: it
    ignores a missing .gitattributes, whose rules decide what it writes.
    """
    _run('git', 'init', '--quiet', '--bare', str(repository))
    with pack.open('rb') as stream:
        _run('git', '-C', str(repository), 'index-pack', '--stdin', stdin=stream)
    _run('git', '-C', str(repository), 'update-ref', '--no-deref', 'HEAD', commit)
    # As after a fetch of this one commit: export-subst in .gitattributes can print that its parents are cut off.
    header = _run('git', '-C', str(repository), 'cat-file', 'commit', commit).stdout.split(b'\n\n', 1)[0]
    if b'\nparent ' in header:
        (repository / 'shallow').write_text(commit + '\n')
    _run('git', '-C', str(repository), 'fsck', '--connectivity-only', '--no-dangling', '--no-progress', commit)


def archive_packs(source, packs, target):
    """Archive the pinned tree and its recursive submodules, including sparse trees."""
    for path in (packs, *packs.rglob('*')):
        # A restored cache can hold links and pipes. This one was saved without any.
        if path.is_symlink() or not (path.is_file() or path.is_dir()):
            raise ValueError('not a plain file or directory: ' + path.name)
    target.mkdir()
    result = []
    with tempfile.TemporaryDirectory(prefix='pggit-') as temp:
        store = Path(temp) / 'lfs'
        store.mkdir()
        open_lfs(packs, store)

        def archive_tree(commit, relative):
            repository = Path(temp) / commit
            if not repository.exists():
                open_pack(packs / (commit + '.pack'), commit, repository)
                (repository / 'lfs').symlink_to(store)
            file = target / (hashlib.sha256(relative.encode()).hexdigest()[:16] + '.tar')
            _run('git', '-C', str(repository), 'archive', '--format=tar', '--output=' + str(file), commit,
                 '--', *source.get('paths', []))
            result.append({'file': file.name, 'treePath': relative, 'commit': commit})
            for path, child in submodules(repository, commit):
                archive_tree(child, (relative + '/' + path).lstrip('/'))
        archive_tree(source['commit'], '')
    (target / 'TREES.json').write_text(json.dumps(result, indent=2) + '\n')
    return result


# Written when a git source came from its server, so CI knows its cache needs saving.
GIT_FETCHED = 'git-fetched'


def git_source(source, cache, target):
    """Archive a pinned source, reusing a restored copy only if it still yields the pinned commit."""
    repository, commit = source['repository'], source['commit']
    if not repository.startswith('https://') or urlsplit(repository).username is not None or not re.fullmatch(r'[0-9a-f]{40}', commit):
        raise ValueError('Source repository must be HTTPS with a full commit pin')
    packs = cache / 'git' / git_cache_entry(git_source_key(source))
    if packs.exists() or packs.is_symlink():
        try:
            return archive_packs(source, packs, target)
        except (subprocess.CalledProcessError, ValueError, OSError) as error:
            print(f'::warning::Fetching {repository} again: its restored copy is unusable ({error})',
                  file=sys.stderr, flush=True)
            shutil.rmtree(target, ignore_errors=True)
            _discard(packs)
    fetch_packs(repository, commit, packs)
    (cache / GIT_FETCHED).touch()
    return archive_packs(source, packs, target)


FETCH_WORKERS = 6


def archive_git_sources(requests, cache, git):
    """Archive every (source, target) at once and return each target's trees.

    Sources at the same pin share one checkout, so they stay on one worker.
    """
    groups = {}
    for source, target in requests:
        groups.setdefault((source['repository'], source['commit']), []).append((source, target))

    def archive(group):
        return [(target, git(source, cache, target)) for source, target in group]

    with ThreadPoolExecutor(FETCH_WORKERS) as pool:
        return {target: trees for group in pool.map(archive, groups.values()) for target, trees in group}


# apt gives up on a silent server after 30 s; `timeout` ends one that only trickles.
APT_GET = ('timeout', '--kill-after=10', '300', 'apt-get', '-o', 'Acquire::Retries=3',
           '-o', 'Acquire::http::Timeout=30', '-o', 'Acquire::https::Timeout=30')
SNAPSHOT_ATTEMPTS = 5
SNAPSHOT_PAUSE_SECONDS = 20


def snapshot_source(args, stamp, target):
    # A source collector runs without root. Keep snapshot indexes, caches and
    # configuration private; never update the runner's system apt state/hooks.
    with tempfile.TemporaryDirectory(prefix='pgapt-') as temp:
        root = Path(temp)
        for name in ('parts', 'sourceparts', 'trustedparts', 'lists/partial', 'archives/partial', 'log'):
            (root / name).mkdir(parents=True)
        (root / 'empty.conf').touch()
        (root / 'status').touch()
        (root / 'ubuntu.sources').write_text(
            'Types: deb-src\nURIs: https://archive.ubuntu.com/ubuntu/\n'
            'Suites: noble noble-updates noble-security\n'
            'Components: main restricted universe multiverse\n'
            'Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg\nSnapshot: yes\n')
        settings = {'Dir::Etc::main': root / 'empty.conf', 'Dir::Etc::parts': root / 'parts',
                    'Dir::Etc::sourcelist': root / 'ubuntu.sources',
                    'Dir::Etc::sourceparts': root / 'sourceparts',
                    'Dir::Etc::trusted': Path('/usr/share/keyrings/ubuntu-archive-keyring.gpg'),
                    'Dir::Etc::trustedparts': root / 'trustedparts',
                    'Dir::State::lists': root / 'lists', 'Dir::State::status': root / 'status',
                    'Dir::Cache::archives': root / 'archives',
                    'Dir::Cache::pkgcache': root / 'pkgcache.bin',
                    'Dir::Cache::srcpkgcache': root / 'srcpkgcache.bin', 'Dir::Log': root / 'log'}
        config = root / 'apt.conf'
        config.write_text(''.join(key + ' ' + json.dumps(str(value)) + ';\n'
                                  for key, value in settings.items()))
        env = {**os.environ, 'APT_CONFIG': str(config)}
        # snapshot.ubuntu.com answers some index requests with 502 or 503 for a short
        # while. apt-get update still exits 0 then, and only the download fails, so
        # both are retried together.
        for attempt in range(1, SNAPSHOT_ATTEMPTS + 1):
            if (subprocess.run([*APT_GET, 'update', '-qq', '--snapshot', stamp], env=env).returncode == 0
                    and subprocess.run([*args, '--snapshot', stamp], env=env, cwd=target).returncode == 0):
                return
            if attempt < SNAPSHOT_ATTEMPTS:
                time.sleep(SNAPSHOT_PAUSE_SECONDS * attempt)
        raise RuntimeError(f'apt could not download {args[-1]} from the Ubuntu snapshot at {stamp} in '
                           f'{SNAPSHOT_ATTEMPTS} attempts. See its warnings above: a failed fetch from '
                           'snapshot.ubuntu.com means that service was failing; without one, the version '
                           'is missing from that snapshot or its signature was refused.')


def apt_source(package, version, target):
    args = [*APT_GET, 'source', '--download-only', '-qq', package + '=' + version]
    try:
        subprocess.run(args, check=True, cwd=target)
        return {'method': 'apt-signed-current'}
    except subprocess.CalledProcessError:
        # Runner images can contain versions already retired from live indexes.
        # Launchpad chooses a historical date only; apt still authenticates the
        # snapshot's signed Ubuntu indexes and downloads the exact version.
        params = urlencode({'ws.op': 'getPublishedSources', 'source_name': package,
                            'version': version, 'exact_match': 'true'})
        url = 'https://api.launchpad.net/1.0/ubuntu/+archive/primary?' + params
        with urllib.request.urlopen(url, timeout=30) as response:
            entries = json.load(response)['entries']
        for entry in entries:
            if (entry.get('source_package_name') != package or entry.get('source_package_version') != version
                    or not entry.get('date_published') or not entry.get('date_superseded')):
                continue
            start = datetime.fromisoformat(entry['date_published'])
            end = datetime.fromisoformat(entry['date_superseded'])
            if end <= start:
                continue
            stamp = (start + (end - start) / 2).astimezone(timezone.utc).strftime('%Y%m%dT%H%M%SZ')
            snapshot_source(args, stamp, target)
            return {'method': 'apt-signed-snapshot', 'snapshot': stamp, 'publication': entry['self_link']}
        raise ValueError('No authenticated source publication for exact retired version: ' + package + '=' + version)


def validate_dsc(target, package, version):
    files = list(target.iterdir())
    dsc = [p for p in files if p.suffix == '.dsc']
    if len(dsc) != 1 or dsc[0].is_symlink() or not dsc[0].is_file():
        raise ValueError('Missing exact distro source package: ' + package)
    text = dsc[0].read_text()
    if not re.search(r'(?m)^Source: ' + re.escape(package) + r'$', text) or not re.search(r'(?m)^Version: ' + re.escape(version) + r'$', text):
        raise ValueError('Distro source identity differs from bundled package')
    checksums = re.search(r'(?m)^Checksums-Sha256:\n((?: [^\n]+\n)+)', text)
    if checksums is None:
        raise ValueError('Distro source package has no SHA-256 manifest')
    expected = {dsc[0].name}
    for line in checksums[1].splitlines():
        digest, size, name = line.split()
        if Path(name).name != name or name in expected:
            raise ValueError('Unsafe or duplicate distro source file')
        expected.add(name)
        path = target / name
        if not path.is_file() or path.is_symlink() or sha256(path) != digest or path.stat().st_size != int(size):
            raise ValueError('Distro source checksum differs: ' + name)
    if {p.name for p in files} != expected:
        raise ValueError('Unrecorded distro source file')


def _discard(path):
    if path.is_dir() and not path.is_symlink():
        shutil.rmtree(path)
    else:
        path.unlink()


def distro_download(cached, package, version, apt):
    """Return a download's provenance, reusing a restored copy only if it matches its .dsc.

    A restored entry that fails is fetched again. Keeping it would fail every later run
    too, since a failed run saves nothing to replace it.
    """
    source_files, metadata = cached / 'files', cached / 'download.json'
    if cached.exists() or cached.is_symlink():
        try:
            validate_dsc(source_files, package, version)
            origin = json.loads(metadata.read_text())
            if not isinstance(origin, dict):
                raise ValueError('its download.json is not an object')
            return origin
        except (ValueError, OSError) as error:
            print(f'::warning::Downloading {package}={version} again: its restored copy is unusable ({error})',
                  file=sys.stderr)
            _discard(cached)
    source_files.mkdir(parents=True)
    origin = apt(package, version, source_files)
    validate_dsc(source_files, package, version)
    metadata.write_text(json.dumps(origin))
    return origin


def prune_cache(root, entries):
    """Drop restored sources of versions this image no longer bundles.

    The tree is restored across updates and saved again, so without this it would grow
    with every superseded version.
    """
    if root.is_dir() and not root.is_symlink():
        for path in root.iterdir():
            if path.name not in entries:
                _discard(path)


ARCHIVE_SECONDS = 120


def fetch_archive(item, target):
    urls = [item['url'], *item.get('mirrors', [])]
    if not all(isinstance(url, str) and url.startswith('https://') and urlsplit(url).username is None for url in urls) or not re.fullmatch(r'[A-Za-z0-9._+-]+', item['file']):
        raise ValueError('Unsafe runtime source URL or filename')
    algorithm = item.get('algorithm', 'sha256')
    if algorithm not in ('sha256', 'sha512'):
        raise ValueError('Unsupported runtime source digest')
    # Every address twice: a server that fails once often answers a moment later.
    for url in urls * 2:
        deadline = time.monotonic() + ARCHIVE_SECONDS
        try:
            response = urllib.request.urlopen(url, timeout=30)
        except (OSError, http.client.HTTPException):
            continue
        finished = False
        with response, target.open('wb') as stream:
            while time.monotonic() < deadline:
                try:
                    # read1 returns after one receive, so a trickle cannot outlast the deadline.
                    block = response.read1(1024 * 1024)
                except (OSError, http.client.HTTPException):
                    break
                if not block:
                    finished = True
                    break
                # Local open/write/close failures must not trigger mirror retries.
                stream.write(block)
        if not finished:
            continue
        with target.open('rb') as stream:
            actual = hashlib.file_digest(stream, algorithm).hexdigest()
        if actual == item['digest']:
            return
    raise ValueError('Cannot obtain runtime source with its pinned checksum: ' + item['file'])


class ParallelGzip:
    """Compress a stream on every core, as consecutive gzip members.

    Every member holds MEMBER bytes of input, so the number of cores never changes the file.
    """
    MEMBER = 8 * 1024 * 1024

    def __init__(self, stream, workers=None):
        self.stream = stream
        self.workers = workers or os.cpu_count()
        self.pool = ThreadPoolExecutor(self.workers)
        self.input = bytearray()
        self.members = deque()

    def __enter__(self):
        return self

    def __exit__(self, kind, error, trace):
        try:
            if kind is None:
                self._compress(bytes(self.input))
                while self.members:
                    self.stream.write(self.members.popleft().result())
        finally:
            self.pool.shutdown(cancel_futures=True)

    def _compress(self, data):
        # wbits 31 writes a gzip header without a name or time.
        self.members.append(self.pool.submit(zlib.compress, data, 1, wbits=31))
        # Reading is faster than compressing: wait rather than hold the whole archive in memory.
        while len(self.members) > 2 * self.workers:
            self.stream.write(self.members.popleft().result())

    def write(self, data):
        self.input += data
        while len(self.input) >= self.MEMBER:
            self._compress(bytes(self.input[:self.MEMBER]))
            del self.input[:self.MEMBER]
        return len(data)


def staged_files(stage):
    paths = [path for path in sorted(stage.rglob('*')) if path.is_file()]
    with ThreadPoolExecutor(os.cpu_count()) as pool:
        return [{'file': path.relative_to(stage).as_posix(), 'sha256': digest, 'bytes': path.stat().st_size}
                for path, digest in zip(paths, pool.map(sha256, paths))]


def pack(stage, archive, timestamp):
    with archive.open('wb') as stream, ParallelGzip(stream) as zipped:
        with tarfile.open(fileobj=zipped, mode='w|', format=tarfile.PAX_FORMAT) as packed:
            for path in sorted(stage.rglob('*')):
                if path.is_file():
                    info = packed.gettarinfo(str(path), path.relative_to(stage).as_posix())
                    info.uid = info.gid = 0
                    info.uname = info.gname = 'root'
                    info.mtime = timestamp
                    info.mode = 0o644
                    with path.open('rb') as data:
                        packed.addfile(info, data)


def build(receipt_path, output, timestamp, cache, runtime_lock, *, git=git_source, apt=apt_source, fetch=fetch_archive):
    receipt = json.loads(receipt_path.read_text())
    components = inventory(receipt)
    closure = runtime_inputs(receipt, runtime_lock)
    output.mkdir(parents=True, exist_ok=True)
    cache.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='pgsrc-') as temp:
        stage = Path(temp)
        for name in ('upstream', 'runtime'):
            (stage / name).mkdir()
        requests = ([(item['source'], stage / 'upstream' / item['id']) for item in components
                     if 'external' not in item and not item['id'].startswith('ubuntu:')]
                    + [(item, stage / 'runtime' / item['id']) for item in closure['recipes']])
        trees = archive_git_sources(requests, cache, git)
        prune_cache(cache / 'git', {git_cache_entry(git_source_key(source)) for source, _ in requests})
        with ThreadPoolExecutor(FETCH_WORKERS) as pool:
            list(pool.map(lambda item: fetch(item, stage / 'runtime' / item['file']), closure['archives']))
        sources = []
        distro_entries = set()
        for item in components:
            if 'external' in item:
                sources.append(item)
                continue
            source = item['source']
            if item['id'].startswith('ubuntu:'):
                key = distro_source_key(source)
                previous = next((s for s in sources if s.get('sourceKey') == key), None)
                if previous:
                    sources.append({**item, 'sourceKey': key, 'directory': previous['directory']})
                    continue
                name = 'ubuntu/' + source['sourcePackage'] + '-' + hashlib.sha256(key.encode()).hexdigest()[:12]
                target = stage / name
                target.mkdir(parents=True)
                entry = distro_cache_entry(key)
                distro_entries.add(entry)
                cached = cache / 'ubuntu' / entry
                download = distro_download(cached, source['sourcePackage'], source['sourceVersion'], apt)
                if source['sourcePackage'] == 'gst-plugins-bad1.0':
                    for filename, digest in appimage_gst.INPUTS.items():
                        appimage_gst.check(cached / 'files' / filename, digest)
                for path in (cached / 'files').iterdir():
                    shutil.copyfile(path, target / path.name)
                sources.append({**item, 'sourceKey': key, 'directory': name, 'download': download})
            else:
                name = 'upstream/' + item['id']
                sources.append({**item, 'directory': name, 'trees': trees[stage / name]})
        prune_cache(cache / 'ubuntu', distro_entries)
        (stage / 'runtime/source-lock.json').write_text(json.dumps(closure, indent=2) + '\n')
        # Include exact build recipes, patches and configure options from the
        # release commit; never scrape arbitrary worktree files or payloads.
        recipes = ['tools/releases/provision-appimage.py', 'tools/releases/provision-ort.py',
                   'tools/releases/build-appimage.sh', 'packaging/appimage/icu-23572.patch',
                   'packaging/appimage/icu-check.cpp',
                   'packaging/appimage/tools.lock.json', 'packaging/appimage/media.json',
                   'tools/releases/appimage_gst.py', 'tools/releases/http_retry.py',
                   'packaging/appimage/gst-plugins-bad-CVE-2025-3887.patch',
                   'packaging/appimage/components.json', 'packaging/appimage/BSD-3-Clause.txt',
                   'cmake/dependency-lock.json']
        for name in recipes:
            data = _run('git', '-C', str(ROOT), 'show', receipt['build']['gitCommit'] + ':' + name).stdout
            path = stage / 'build-recipes' / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        catalog = {'schemaVersion': 1, 'appImage': receipt['artifact'], 'components': sources,
                   'runtime': closure, 'files': staged_files(stage)}
        (stage / 'SOURCES.json').write_text(json.dumps(catalog, indent=2) + '\n')
        (stage / 'README.txt').write_text(
            'Complete bundled-component source for put.gd AppImage ' + receipt['build']['version'] + '.\n'
            'SOURCES.json binds every component to its exact image/source and lists file checksums.\n'
            'put.gd itself accompanies this archive in the linked sources release. The installer\n'
            'release carries proton-source-catalog.json with permanent, checksum-pinned Proton links.\n'
            'upstream/*/TREES.json maps each git archive to its original submodule path; extract each\n'
            'archive there (root first). Ubuntu .dsc + orig/debian archives unpack with dpkg-source -x.\n'
            'Build the image with the exact scripts/configure options in build-recipes; Qt modules\n'
            'include their embedded third-party sources. Runtime source includes its build scripts,\n'
            'libfuse patch, static-library sources and Alpine packaging recipes/patches. See runtime/\n'
            'source-lock.json for the upstream binary identity and version/provenance evidence.\n')
        archive = output / archive_name(receipt['build']['version'])
        pack(stage, archive, timestamp)
        result = {'schemaVersion': 1, 'format': 'appimage-complete-source', 'appImage': receipt['artifact'],
                  'file': archive.name, 'sha256': sha256(archive), 'bytes': archive.stat().st_size,
                  'components': components, 'runtime': closure}
        (output / RECEIPT_NAME).write_text(json.dumps(result, indent=2) + '\n')
        return result


def verify(directory, receipt, image):
    path = directory / archive_name(image['build']['version'])
    if receipt.get('format') != 'appimage-complete-source' or receipt.get('file') != path.name:
        raise ValueError('Complete AppImage source asset is required')
    if path.is_symlink() or not path.is_file() or sha256(path) != receipt['sha256'] or path.stat().st_size != receipt['bytes']:
        raise ValueError('Complete AppImage source bytes differ from receipt')
    if receipt['appImage'] != image['artifact'] or receipt['components'] != inventory(image):
        raise ValueError('Complete source component inventory differs from AppImage')
    if receipt['runtime'] != runtime_inputs(image, ROOT / 'packaging/appimage/runtime-source.json'):
        raise ValueError('Runtime source closure differs from approved sources')
    # A lookup by name scans to the end and rewinds the gzip stream. Hash
    # each member as it arrives, even if the catalog comes after the files.
    found, measured, catalog = set(), {}, None
    with tarfile.open(path) as packed:
        for member in packed:
            if not member.isfile() or Path(member.name).is_absolute() or '..' in Path(member.name).parts or member.name in found:
                raise ValueError('Unsafe source archive member')
            found.add(member.name)
            if member.name == 'README.txt':
                continue
            with packed.extractfile(member) as stream:
                if member.name == 'SOURCES.json':
                    catalog = json.load(stream)
                else:
                    measured[member.name] = (member.size, hashlib.file_digest(stream, 'sha256').hexdigest())
    if not catalog or catalog['appImage'] != image['artifact'] or catalog['runtime'] != receipt['runtime']:
        raise ValueError('Archived source catalog differs from receipt')
    projected = [{k: v for k, v in item.items() if k in ('id', 'source', 'external')}
                 for item in catalog['components']]
    if projected != receipt['components']:
        raise ValueError('Archived source coverage differs from component inventory')
    expected = {item['file']: item for item in catalog['files']}
    patch = image['toolLock']['buildInputs'].get('icu', {}).get('patchSha256')
    if patch and expected.get('build-recipes/packaging/appimage/icu-23572.patch', {}).get('sha256') != patch:
        raise ValueError('ICU backport missing or changed in complete source')
    for name, (size, digest) in measured.items():
        item = expected.get(name)
        if item is None or item['bytes'] != size or item['sha256'] != digest:
            raise ValueError('Archived source file differs from catalog')
    if found != set(expected) | {'SOURCES.json', 'README.txt'}:
        raise ValueError('Archived source files missing from catalog')
    for item in catalog['components']:
        if 'external' not in item and not any(name.startswith(item['directory'] + '/') for name in found):
            raise ValueError('Bundled component source is empty')
    return path


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--receipt', type=Path, required=True)
    p.add_argument('--output-dir', type=Path)
    p.add_argument('--timestamp', type=int)
    p.add_argument('--print-cache-key', action='store_true', help='Print the Ubuntu source cache key and exit')
    p.add_argument('--print-git-cache-key', action='store_true', help='Print the git source cache key and exit')
    p.add_argument('--cache', type=Path, default=ROOT / 'build/dependencies/appimage-complete-source')
    p.add_argument('--runtime-lock', type=Path, default=ROOT / 'packaging/appimage/runtime-source.json')
    a = p.parse_args()
    if a.print_cache_key:
        print(distro_cache_key(json.loads(a.receipt.read_text())))
        return
    if a.print_git_cache_key:
        receipt = json.loads(a.receipt.read_text())
        print(git_cache_key(receipt, runtime_inputs(receipt, a.runtime_lock)))
        return
    if a.output_dir is None or a.timestamp is None:
        p.error('--output-dir and --timestamp are required to collect sources')
    print(json.dumps(build(a.receipt, a.output_dir, a.timestamp, a.cache, a.runtime_lock)))


if __name__ == '__main__':
    main()

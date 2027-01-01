"""Upload files to a draft release, starting a slow one again on a new connection.

GitHub takes each file as one upload, and now and then one runs at 2 MB/s where most
reach 20. The next upload from the same runner is usually fast again (#4339), so an
upload that would take minutes more is dropped and sent again. After ATTEMPTS, or
without a token here, `gh release upload` sends the file with no speed limit.
The caller checks every name, size and digest before it publishes anything.
"""
from concurrent.futures import ThreadPoolExecutor
import http.client
import os
import subprocess
import sys
from time import monotonic
from urllib.parse import quote, urlsplit

HOST = 'uploads.github.com'
ATTEMPTS = 8
WARM_UP_SECONDS = 5  # not measured
WINDOW_SECONDS = 10  # how long each speed measurement takes
LONGEST_SECONDS = 120  # start again if the rest would take longer than this
STALL_SECONDS = 30
REPLY_SECONDS = 300
CHUNK_BYTES = 1 << 20


class TooSlow(Exception):
    pass


class _Watched:
    """A file for http.client to read, which stops the upload when it is too slow."""

    def __init__(self, stream, size):
        self.stream, self.left = stream, size
        self.since, self.sent = monotonic() + WARM_UP_SECONDS, 0

    def read(self, amount):
        elapsed = monotonic() - self.since
        if elapsed < 0:
            self.sent = 0
        elif elapsed >= WINDOW_SECONDS:
            speed = self.sent / elapsed
            if self.left > speed * LONGEST_SECONDS:
                raise TooSlow(f'{speed / 1e6:.1f} MB/s with {self.left / 1e6:.0f} MB left')
            self.since, self.sent = monotonic(), 0
        data = self.stream.read(amount)
        self.sent += len(data)
        self.left -= len(data)
        return data


def _connect():
    return http.client.HTTPSConnection(HOST, timeout=STALL_SECONDS, blocksize=CHUNK_BYTES)


def _send(endpoint, path, token):
    size = path.stat().st_size
    connection = _connect()
    try:
        with path.open('rb') as stream:
            connection.connect()
            connection.request('POST', f'{endpoint}?name={quote(path.name)}', _Watched(stream, size), {
                'Authorization': 'Bearer ' + token, 'Accept': 'application/vnd.github+json',
                'Content-Type': 'application/octet-stream', 'Content-Length': str(size),
                'User-Agent': 'putgd-release'})
        connection.sock.settimeout(REPLY_SECONDS)
        status = connection.getresponse().status
        if status != 201:
            raise http.client.HTTPException(f'HTTP {status}')
    finally:
        connection.close()


def by_workflow(release):
    """True if one of this repository's workflows made the release, not a person."""
    return (release.get('author') or {}).get('login') == 'github-actions[bot]'


def drop_unfinished(api, release, names):
    """Delete what a dropped upload left in a draft, because its name blocks the next one.

    Only assets with one of these names that GitHub never got in full are deleted.
    """
    if release['draft'] is not True:
        return
    for asset in release['assets']:
        if asset['state'] != 'uploaded' and asset['name'] in names:
            api.json(f'releases/assets/{asset["id"]}', method='DELETE')
            print('Deleted the unfinished ' + asset['name'], file=sys.stderr, flush=True)


def resume(api, release, expected):
    """Clear the files a dead run left half uploaded in its draft, and return the draft as it is then.

    A draft made by a person or holding any other file stays as it is; the caller refuses it.
    """
    names = {asset['name'] for asset in release['assets']}
    if (not by_workflow(release) or not names.issubset(expected)
            or all(asset['state'] == 'uploaded' for asset in release['assets'])):
        return release
    drop_unfinished(api, release, names)
    return api.json(f'releases/{release["id"]}')


def _finished(api, release_id, name):
    """True if GitHub has the whole file after all; otherwise clear its name."""
    try:
        release = api.json(f'releases/{release_id}')
        if any(asset['name'] == name and asset['state'] == 'uploaded' for asset in release['assets']):
            return True
        drop_unfinished(api, release, {name})
    except subprocess.SubprocessError as error:
        # GitHub refuses the next upload while the name is taken, so nothing is overwritten.
        print(f'Could not clear the unfinished {name}: {type(error).__name__}', file=sys.stderr, flush=True)
    return False


def _upload(api, release, path):
    token = os.environ.get('GH_TOKEN')
    url = urlsplit(release.get('upload_url', '').split('{')[0])
    if token and url.scheme == 'https' and url.netloc == HOST:
        for attempt in range(1, ATTEMPTS + 1):
            started = monotonic()
            try:
                _send(url.path, path, token)
                print(f'Uploaded {path.name} in {monotonic() - started:.0f} s', flush=True)
                return
            except (TooSlow, OSError, http.client.HTTPException) as error:
                print(f'Upload {attempt}/{ATTEMPTS} of {path.name} stopped after {monotonic() - started:.0f} s: '
                      f'{type(error).__name__} {error}', file=sys.stderr, flush=True)
            if _finished(api, release['id'], path.name):
                return
    subprocess.run(['gh', 'release', 'upload', release['tag_name'], '--repo', api.repository, str(path)],
                   check=True, timeout=1800)


def upload(api, release, paths):
    """Add files the draft doesn't have yet, all at the same time."""
    with ThreadPoolExecutor(len(paths)) as pool:
        for upload_one in [pool.submit(_upload, api, release, path) for path in paths]:
            upload_one.result()

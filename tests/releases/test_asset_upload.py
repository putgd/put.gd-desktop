"""A slow upload to a draft release starts again; only its own unfinished file is deleted."""
import contextlib
import copy
import hashlib
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import os
from pathlib import Path
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch
from urllib.parse import parse_qs, urlsplit

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/releases'))
import asset_upload


class GitHub:
    """A release and its upload server. An upload that breaks off leaves a "starter" asset."""
    repository = 'owner/repo'

    def __init__(self):
        self.assets, self.bodies, self.deleted, self.requests = {}, {}, [], []
        self.reply = None  # status to answer with instead of storing the file
        self.break_reply = False  # store the file, then drop the connection
        self.connections = 0
        self.arrived = threading.Condition()
        github = self

        class Handler(BaseHTTPRequestHandler):
            def do_POST(self):
                github.receive(self)

            def log_message(self, *arguments):
                pass

        self.server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def close(self):
        self.server.shutdown()
        self.server.server_close()

    def receive(self, request):
        url = urlsplit(request.path)
        name = parse_qs(url.query)['name'][0]
        with self.arrived:
            self.arrived.notify_all()
            self.requests.append((url.path, name, request.headers['Authorization']))
            status = self.reply or (422 if name in self.assets else 201)
            if status == 201:
                asset = self.assets[name] = {'id': len(self.requests), 'name': name, 'state': 'starter'}
        body = b''
        length = int(request.headers['Content-Length'])
        with contextlib.suppress(ConnectionError):
            while len(body) < length and (part := request.rfile.read1(length - len(body))):
                body += part
        if len(body) < length:
            return
        if status == 201:
            asset['state'] = 'uploaded'
            self.bodies[name] = body
            if self.break_reply:
                request.close_connection = True
                return
        request.send_response(status)
        request.send_header('Content-Length', '0')
        request.end_headers()

    def json(self, path, method=None):
        if method == 'DELETE':
            number = int(path.removeprefix('releases/assets/'))
            name = next(name for name, asset in self.assets.items() if asset['id'] == number)
            self.deleted.append((name, self.assets.pop(name)['state']))
            return None
        assert path == 'releases/7', path
        with self.arrived:  # the server knows about every upload before the client asks
            assert self.arrived.wait_for(lambda: len(self.requests) >= self.connections, 10)
        return {'id': 7, 'draft': True, 'assets': copy.deepcopy(list(self.assets.values()))}


class Upload(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='pg-asset-upload-')
        self.addCleanup(temporary.cleanup)
        self.path = Path(temporary.name) / 'complete-source.tar.gz'
        self.path.write_bytes(os.urandom(3 << 20))
        self.github = GitHub()
        self.addCleanup(self.github.close)
        self.release = {'id': 7, 'tag_name': 'sources-fixture', 'draft': True,
                        'upload_url': 'https://uploads.github.com/repos/owner/repo/releases/7/assets{?name,label}'}
        self.seconds = 0.0
        self.pace = [0.01]  # seconds each read takes, per attempt; the last one repeats

    def clock(self):
        attempt = min(max(self.github.connections, 1), len(self.pace)) - 1
        self.seconds += self.pace[attempt]
        return self.seconds

    def connect(self):
        self.github.connections += 1
        return http.client.HTTPConnection(*self.github.server.server_address, timeout=10, blocksize=1 << 16)

    def run_upload(self, *paths, token='fixture-token'):
        output = io.StringIO()
        with patch.object(asset_upload, '_connect', self.connect), patch.object(asset_upload, 'monotonic', self.clock), \
                patch.dict(os.environ, {'GH_TOKEN': token}), patch.object(asset_upload.subprocess, 'run') as gh, \
                contextlib.redirect_stderr(output), contextlib.redirect_stdout(output):
            asset_upload.upload(self.github, self.release, list(paths or [self.path]))
        self.assertNotIn('fixture-token', output.getvalue())
        return gh, output.getvalue()

    def assert_uploaded(self):
        self.assertEqual(hashlib.sha256(self.github.bodies[self.path.name]).digest(),
                         hashlib.sha256(self.path.read_bytes()).digest())

    def test_a_normal_upload_sends_every_byte_once(self):
        other = self.path.with_name('SHA256SUMS')
        other.write_bytes(b'small')
        gh, _ = self.run_upload(self.path, other)
        self.assert_uploaded()
        self.assertEqual(self.github.bodies['SHA256SUMS'], b'small')
        self.assertEqual({request[::2] for request in self.github.requests},
                         {('/repos/owner/repo/releases/7/assets', 'Bearer fixture-token')})
        self.assertEqual((len(self.github.requests), self.github.deleted), (2, []))
        gh.assert_not_called()

    def test_a_slow_upload_is_dropped_and_sent_again(self):
        # 64 KiB every 6 s leaves minutes to go; the second try is fast.
        self.pace = [6, 0.01]
        gh, output = self.run_upload()
        self.assert_uploaded()
        self.assertEqual(self.github.deleted, [(self.path.name, 'starter')])
        self.assertEqual(len(self.github.requests), 2)
        self.assertIn('TooSlow', output)
        gh.assert_not_called()

    def test_an_upload_that_is_slow_but_nearly_done_carries_on(self):
        self.pace = [1]  # 48 reads of 64 KiB: under a minute in all
        self.run_upload()
        self.assert_uploaded()
        self.assertEqual(len(self.github.requests), 1)

    def test_after_every_try_was_slow_gh_uploads_without_a_limit(self):
        self.pace = [6]
        gh, _ = self.run_upload()
        self.assertEqual(len(self.github.requests), asset_upload.ATTEMPTS)
        self.assertEqual(self.github.assets, {})
        self.assertEqual(gh.call_args.args[0], ['gh', 'release', 'upload', 'sources-fixture', '--repo', 'owner/repo',
                                                str(self.path)])
        self.assertTrue(gh.call_args.kwargs['check'])

    def test_a_refused_upload_falls_back_to_gh(self):
        self.github.reply = 502
        gh, output = self.run_upload()
        self.assertIn('HTTP 502', output)
        gh.assert_called_once()

    def test_a_finished_upload_whose_reply_got_lost_is_not_sent_again(self):
        self.github.break_reply = True
        gh, _ = self.run_upload()
        self.assert_uploaded()
        self.assertEqual((len(self.github.requests), self.github.deleted), (1, []))
        gh.assert_not_called()

    def test_the_token_goes_to_no_other_host_and_no_token_means_gh(self):
        gh, _ = self.run_upload(token='')
        gh.assert_called_once()
        self.release['upload_url'] = 'https://uploads.invalid/repos/owner/repo/releases/7/assets'
        gh, _ = self.run_upload()
        gh.assert_called_once()
        self.assertEqual(self.github.requests, [])

    def test_only_unfinished_files_of_a_draft_are_deleted(self):
        self.github.assets = {name: {'id': number, 'name': name, 'state': state}
                              for number, (name, state) in enumerate(
                                  {'whole': 'uploaded', 'half': 'starter', 'other-half': 'starter'}.items(), 1)}
        release = {**self.github.json('releases/7'), 'author': {'login': 'github-actions[bot]'}}
        expected = {'whole', 'half', 'other-half', 'missing'}
        with contextlib.redirect_stderr(io.StringIO()):
            for change, names in (({'draft': False}, expected), ({'author': {'login': 'someone'}}, expected),
                                  ({'author': None}, expected), ({}, expected - {'other-half'})):
                with self.subTest(change=change, names=names):
                    asset_upload.resume(self.github, {**release, **change}, names)
                    self.assertEqual(self.github.deleted, [])
            resumed = asset_upload.resume(self.github, release, expected)
        self.assertEqual(self.github.deleted, [('half', 'starter'), ('other-half', 'starter')])
        self.assertEqual([asset['name'] for asset in resumed['assets']], ['whole'])


if __name__ == '__main__':
    unittest.main()

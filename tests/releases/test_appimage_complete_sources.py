"""The AppImage's source collector fetches its pins side by side and never waits on a silent server."""
import contextlib
import gzip
import http.server
import io
from pathlib import Path
import socket
import subprocess
import sys
import tarfile
import tempfile
import threading
import unittest
import urllib.request
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/releases'))
import appimage_complete_sources as sources
import quiet_git  # noqa: F401


class Directory(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='pgsrc-')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)


class ParallelArchives(Directory):
    def request(self, name, commit):
        return {'repository': 'https://example.invalid/tree.git', 'commit': commit * 40}, self.root / name

    def test_different_pins_overlap_and_one_pin_has_one_writer(self):
        both = threading.Barrier(2, timeout=10)
        done = []

        def archive(source, cache, target):
            if target.name == 'recipe':
                self.assertIn('first', done)
            else:
                both.wait()
            done.append(target.name)
            return [target.name]

        requests = [self.request('first', 'a'), self.request('second', 'b'), self.request('recipe', 'a')]
        self.assertEqual(sources.archive_git_sources(requests, self.root / 'cache', archive),
                         {self.root / name: [name] for name in ('first', 'second', 'recipe')})

    def test_one_failed_pin_fails_the_collection(self):
        def archive(source, cache, target):
            if target.name == 'second':
                raise ValueError('wrong commit')
            return []

        with self.assertRaisesRegex(ValueError, 'wrong commit'):
            sources.archive_git_sources([self.request('first', 'a'), self.request('second', 'b')],
                                        self.root / 'cache', archive)


class Checkout(Directory):
    def test_a_failed_fetch_starts_afresh_and_reaches_the_pin(self):
        origin, checkout = self.root / 'origin', self.root / 'checkout'

        def git(*args):
            return subprocess.run(['git', '-C', str(origin), '-c', 'user.name=t', '-c', 'user.email=t@example.invalid', *args],
                                  check=True, capture_output=True, text=True).stdout.strip()
        origin.mkdir()
        git('init')
        (origin / 'file').write_text('pinned\n')
        git('add', 'file')
        git('commit', '-m', 'pin')
        commit = git('rev-parse', 'HEAD')
        real, failures = sources._run, []

        def flaky(*args, **kwargs):
            if 'fetch' in args and not failures:
                failures.append(args)
                raise subprocess.CalledProcessError(124, args)
            return real(*args, **kwargs)

        with patch.object(sources, '_run', flaky):
            sources.checkout_git(str(origin), commit, checkout, sleep=lambda _: None)
        self.assertEqual(len(failures), 1)
        self.assertEqual(real('git', '-C', str(checkout), 'rev-parse', 'HEAD').stdout.decode().strip(), commit)

    def test_only_the_first_try_of_a_quick_source_has_the_short_limit(self):
        def limits(repository):
            seen = []

            def hang(*args, **kwargs):
                if 'fetch' in args:
                    self.assertEqual(args[:2], ('timeout', '--kill-after=10'))
                    seen.append(int(args[2]))
                    raise subprocess.CalledProcessError(124, args)

            with patch.object(sources, '_run', hang), contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(subprocess.CalledProcessError):
                    sources.checkout_git(repository, 'a' * 40, self.root / 'checkout', sleep=lambda _: None)
            return seen

        self.assertEqual(limits('https://github.com/microsoft/onnxruntime.git'), [45, 240, 240])
        for name in ('aws-sdk-cpp', 'aws-sdk-cpp.git'):
            self.assertEqual(limits('https://github.com/aws/' + name), [240, 240, 240])

    def test_a_server_that_never_answers_ends_every_attempt(self):
        # The kernel accepts the connection and nothing ever replies.
        with socket.create_server(('127.0.0.1', 0)) as server:
            url = f'http://127.0.0.1:{server.getsockname()[1]}/tree.git'
            pauses = []
            with patch.dict(sources.GIT_NETWORK, GIT_HTTP_LOW_SPEED_TIME='1', no_proxy='127.0.0.1'):
                with self.assertRaises(subprocess.CalledProcessError) as failed:
                    sources.checkout_git(url, 'a' * 40, self.root / 'checkout', sleep=pauses.append)
        # Git's own stall limit ended it (128), not the longer command limit (124).
        self.assertEqual(failed.exception.returncode, 128)
        self.assertEqual(len(pauses), sources.GIT_ATTEMPTS - 1)
        self.assertFalse((self.root / 'checkout').exists())


class Compression(Directory):
    def test_the_number_of_cores_never_changes_the_file(self):
        stage = self.root / 'stage'
        stage.mkdir()
        (stage / 'large').write_bytes(bytes(range(256)) * 4096 * 20)
        (stage / 'small').write_text('small\n')
        real, written = sources.ParallelGzip, []
        for workers in (1, 2, 7):
            archive = self.root / f'{workers}.tar.gz'
            with patch.object(sources, 'ParallelGzip', lambda stream: real(stream, workers)):
                sources.pack(stage, archive, 1700000000)
            written.append(archive.read_bytes())
        self.assertEqual(len(set(written)), 1)
        self.assertGreater(written[0].count(b'\x1f\x8b\x08\x00\x00\x00\x00\x00'), 1)
        # Python's own reader and gzip's command both read every member.
        self.assertEqual(subprocess.run(['gzip', '-dc', str(archive)], check=True, stdout=subprocess.PIPE).stdout,
                         gzip.decompress(written[0]))
        with tarfile.open(archive) as packed:
            self.assertEqual([member.name for member in packed], ['large', 'small'])
            self.assertEqual(packed.extractfile('large').read(), (stage / 'large').read_bytes())


class Archive(Directory):
    def test_a_trickling_server_is_dropped_at_the_deadline(self):
        stop = threading.Event()
        requests = []

        class Trickle(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                requests.append(self.path)
                self.send_response(200)
                self.end_headers()
                try:
                    while not stop.wait(0.05):
                        self.wfile.write(b'.')
                except OSError:
                    pass

            def log_message(self, *args):
                pass

        server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Trickle)
        server.daemon_threads = True
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        self.addCleanup(stop.set)
        address = f'http://127.0.0.1:{server.server_port}/'
        # No proxy may answer for the local server.
        direct = urllib.request.build_opener(urllib.request.ProxyHandler({})).open
        target = self.root / 'a.tar.gz'
        item = {'url': 'https://example.invalid/a.tar.gz', 'file': 'a.tar.gz', 'digest': '0' * 64}
        with patch.object(sources, 'ARCHIVE_SECONDS', 0.5), \
                patch.object(sources.urllib.request, 'urlopen', lambda url, timeout: direct(address, timeout=timeout)):
            with self.assertRaisesRegex(ValueError, 'pinned checksum: a.tar.gz'):
                sources.fetch_archive(item, target)
        # Both tries reached the server, and bytes were still arriving when the last one ended.
        self.assertEqual(len(requests), 2)
        self.assertGreater(target.stat().st_size, 0)


if __name__ == '__main__':
    unittest.main()

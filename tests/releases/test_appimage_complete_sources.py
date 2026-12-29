"""The AppImage's source collector fetches its pins side by side and never waits on a silent server."""
import contextlib
import gzip
import hashlib
import http.server
import io
import os
from pathlib import Path
import shutil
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


class GitSource(Directory):
    """A cached git source yields the bytes a fetch does, or it is fetched again."""
    URL = 'https://example.invalid/tree.git'

    def setUp(self):
        super().setUp()
        count = int(os.environ.get('GIT_CONFIG_COUNT') or 0)
        # The fixture's submodule is a local path, which git refuses by default. large.bin goes through
        # a filter that works as Git LFS does: the tree holds the SHA-256, and the bytes come from the
        # repository's store, or else from its remote's server. The origin's own file holds just the ID.
        self.server = self.root / 'server'
        self.server.mkdir()
        smudge = self.root / 'smudge.sh'
        smudge.write_text(
            'set -e\nread -r id\nstore=$(git rev-parse --path-format=absolute --git-common-dir)/lfs/objects\n'
            'file=$store/$(echo "$id" | cut -c1-2)/$(echo "$id" | cut -c3-4)/$id\n'
            'if [ ! -f "$file" ]; then\n  git config remote.origin.url > /dev/null\n'
            f'  mkdir -p "${{file%/*}}"\n  cp "{self.server}/$id" "$file"\nfi\ncat "$file"\n')
        settings = (('protocol.file.allow', 'always'), ('filter.store.clean', 'cat'),
                    ('filter.store.smudge', f"sh '{smudge}'"), ('filter.store.required', 'true'))
        environment = patch.dict(os.environ, {
            'GIT_CONFIG_COUNT': str(count + len(settings)),
            **{f'GIT_CONFIG_KEY_{count + n}': key for n, (key, _) in enumerate(settings)},
            **{f'GIT_CONFIG_VALUE_{count + n}': value for n, (_, value) in enumerate(settings)}})
        environment.start()
        self.addCleanup(environment.stop)
        self.origin, child = self.root / 'origin', self.root / 'child'
        self.repository(child, {'inside.txt': 'submodule\n'})
        large = hashlib.sha256(b'large file\n').hexdigest()
        (self.server / large).write_bytes(b'large file\n')
        self.repository(self.origin, {
            '.gitattributes': 'hidden.txt export-ignore\nversion.txt export-subst\nlarge.bin filter=store\n',
            'large.bin': large + '\n', 'hidden.txt': 'not exported\n', 'version.txt': '$Format:%H %d$\n', 'kept.txt': 'original\n'}, child)
        # A fetched pin has parents, which the fetch cuts off.
        self.git(self.origin, 'commit', '--allow-empty', '-m', 'pin with a parent')
        self.commit = self.git(self.origin, 'rev-parse', 'HEAD').decode().strip()
        self.cache = self.root / 'cache'
        self.fetches = 0
        real = sources.checkout_git

        def local(repository, commit, checkout):
            self.assertEqual(repository, self.URL)
            self.fetches += 1
            real(str(self.origin), commit, checkout)
        replaced = patch.object(sources, 'checkout_git', local)
        replaced.start()
        self.addCleanup(replaced.stop)

    def git(self, where, *args, **kwargs):
        return subprocess.run(['git', '-C', str(where), '-c', 'user.name=t', '-c', 'user.email=t@example.invalid', *args],
                              check=True, capture_output=True, **kwargs).stdout

    def repository(self, path, files, submodule=None):
        path.mkdir()
        self.git(path, 'init')
        for name, text in files.items():
            (path / name).write_text(text)
        if submodule:
            self.git(path, 'submodule', 'add', str(submodule), 'deps/child')
        self.git(path, 'add', '.')
        self.git(path, 'commit', '-m', 'pin')
        return self.git(path, 'rev-parse', 'HEAD').decode().strip()

    def archive(self, name, **source):
        target = self.root / name
        with contextlib.redirect_stderr(io.StringIO()) as warnings:
            trees = sources.git_source({'repository': self.URL, 'commit': self.commit, **source}, self.cache, target)
        return trees, {path.name: path.read_bytes() for path in target.iterdir()}, warnings.getvalue()

    def pack(self):
        found, = self.cache.glob('git/*/' + self.commit + '.pack')
        return found

    def replace_pack(self, repository, objects):
        """Put a well-formed pack of other objects where the pinned one was."""
        data = self.git(repository, 'pack-objects', '--stdout', '--quiet', input='\n'.join(objects).encode() + b'\n')
        self.pack().write_bytes(data)

    def test_a_cached_source_needs_no_fetch_and_yields_the_same_archives(self):
        trees, fetched, _ = self.archive('fetched')
        self.assertEqual([tree['treePath'] for tree in trees], ['', 'deps/child'])
        self.assertTrue((self.cache / sources.GIT_FETCHED).exists())
        self.assertEqual(self.archive('cached'), (trees, fetched, ''))
        self.assertEqual(self.fetches, 1)
        with tarfile.open(self.root / 'cached' / trees[0]['file']) as packed:
            self.assertNotIn('hidden.txt', packed.getnames())
            self.assertEqual(packed.extractfile('large.bin').read(), b'large file\n')
            self.assertEqual(packed.extractfile('version.txt').read().decode(), self.commit + '  (grafted, HEAD)\n')

    def test_the_archives_equal_those_of_the_checkout_itself(self):
        trees, fetched, _ = self.archive('fetched')
        checkout = self.root / 'checkout'
        sources.checkout_git(self.URL, self.commit, checkout)
        for tree in trees:
            self.assertEqual(self.git(checkout / tree['treePath'], 'archive', '--format=tar', tree['commit']),
                             fetched[tree['file']])

    def test_an_unusable_cached_source_is_fetched_again(self):
        trees, fetched, _ = self.archive('fetched')
        listed = self.git(self.origin, 'rev-list', '--objects', self.commit).decode().splitlines()
        objects = [line.split()[0] for line in listed]
        kept, = [line.split()[0] for line in listed if line.endswith(' kept.txt')]
        other = self.repository(self.root / 'other', {'kept.txt': 'replaced\n'})
        replaced = self.git(self.root / 'other', 'rev-parse', other + ':kept.txt').decode().strip()
        self.git(self.origin, 'hash-object', '-w', str(self.root / 'other/kept.txt'))

        def damaged():
            data = bytearray(self.pack().read_bytes())
            data[len(data) // 2] ^= 1
            self.pack().write_bytes(data)
        def large_file():
            found, = self.cache.glob('git/*/lfs/*')
            return found
        def linked():
            # The bytes are right, but a restored link could name any file on the runner.
            self.pack().rename(self.root / 'elsewhere')
            (next(self.cache.glob('git/*')) / (self.commit + '.pack')).symlink_to(self.root / 'elsewhere')
        # The later files are intact in themselves, so only the pinned commit shows that they are wrong.
        cases = {'truncated': lambda: self.pack().write_bytes(self.pack().read_bytes()[:40]),
                 'damaged': damaged,
                 'a link': linked,
                 'missing': lambda: self.pack().unlink(),
                 'large file missing': lambda: large_file().unlink(),
                 'large file replaced': lambda: large_file().write_bytes(b'other bytes'),
                 'another commit': lambda: self.replace_pack(self.root / 'other', [other]),
                 'a file left out': lambda: self.replace_pack(self.origin, [o for o in objects if o != kept]),
                 'a file replaced': lambda: self.replace_pack(self.origin, [replaced if o == kept else o for o in objects])}
        for number, (name, spoil) in enumerate(cases.items(), start=2):
            with self.subTest(name):
                spoil()
                again, files, warnings = self.archive(name.replace(' ', '-'))
                self.assertEqual((again, files), (trees, fetched))
                self.assertIn(f'::warning::Fetching {self.URL} again', warnings)
                self.assertEqual(self.fetches, number)

    def test_missing_attributes_cannot_change_what_a_partial_archive_holds(self):
        # git archive itself ignores a missing .gitattributes that is not among the paths it writes.
        paths = ['*.txt']
        expected = self.archive('fetched', paths=paths)[:2]
        listed = self.git(self.origin, 'rev-list', '--objects', self.commit).decode().splitlines()
        self.replace_pack(self.origin, [line.split()[0] for line in listed if not line.endswith(' .gitattributes')])
        *again, warnings = self.archive('again', paths=paths)
        self.assertEqual(tuple(again), expected)
        self.assertIn(f'::warning::Fetching {self.URL} again', warnings)
        self.assertEqual(self.fetches, 2)

    def test_a_large_file_that_fails_to_download_is_tried_again(self):
        checkout = self.root / 'checkout'
        sources.checkout_git(self.URL, self.commit, checkout)
        away = self.server.rename(self.root / 'away')
        pauses = []

        def answer_again(seconds):
            pauses.append(seconds)
            if len(pauses) == 2:
                away.rename(self.server)
        with contextlib.redirect_stderr(io.StringIO()) as warnings:
            sources.download_lfs(checkout, self.commit, sleep=answer_again)
        self.assertEqual((len(pauses), warnings.getvalue().count('::warning::')), (2, 2))
        self.server.rename(away)
        shutil.rmtree(checkout / '.git/lfs')
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(subprocess.CalledProcessError):
            sources.download_lfs(checkout, self.commit, sleep=pauses.append)
        self.assertEqual(len(pauses), 2 + sources.GIT_ATTEMPTS - 1)

    def test_sources_no_longer_pinned_leave_the_cache(self):
        self.archive('fetched')
        (self.cache / 'git/superseded').mkdir()
        used = sources.git_cache_entry(sources.git_source_key({'repository': self.URL, 'commit': self.commit}))
        sources.prune_cache(self.cache / 'git', {used})
        self.assertEqual([path.name for path in (self.cache / 'git').iterdir()], [used])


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

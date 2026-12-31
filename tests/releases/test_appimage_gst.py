"""The two Noble packages keep their identities. Only the parser is rebuilt."""
import contextlib
import hashlib
import http.client
import io
from pathlib import Path
import re
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch
import urllib.error

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/releases"))
import appimage_gst as gst
import http_retry


class _FakeResponse:
    def __init__(self, body):
        self._stream = io.BytesIO(body)
        self.headers = {"Content-Length": str(len(body))}

    def read1(self, size=-1):
        return self._stream.read(size)

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self._stream.close()
        return False


class _TruncatedResponse(_FakeResponse):
    def read1(self, size=-1):
        chunk = super().read1(size)
        if chunk:
            return chunk
        raise http.client.HTTPException("truncated stream")


class AppImageGStreamer(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.library = self.root / gst.LIBRARY
        self.library.parent.mkdir(parents=True)
        self.library.write_bytes(b"original")
        self.rebuilt = self.root / "codec-parser.so"
        self.rebuilt.write_bytes(b"rebuilt without the fix")
        self.components = [
            {"name": name, "source": {"sourcePackage": "gst-plugins-bad1.0", "sourceVersion": gst.VERSION},
             "files": files}
            for name, files in (("gstreamer1.0-plugins-bad", ["usr/lib/gstreamer-1.0/libgstvideoparsersbad.so"]),
                                ("libgstreamer-plugins-bad1.0-0", [gst.LIBRARY]))
        ]

    def test_wrong_source_or_ownership_keeps_the_distro_library(self):
        self.components[0]["source"]["sourceVersion"] = "new"
        with self.assertRaisesRegex(ValueError, "changed Noble"):
            gst.install(self.root, self.components, self.rebuilt)
        self.components[0]["source"]["sourceVersion"] = gst.VERSION
        self.components[1]["files"].clear()
        with self.assertRaisesRegex(ValueError, "deployment"):
            gst.install(self.root, self.components, self.rebuilt)
        self.assertEqual(self.library.read_bytes(), b"original")

    def test_bind_backport_to_extracted_bytes(self):
        gst.check(gst.PATCH, gst.PATCH_SHA)
        with self.assertRaisesRegex(ValueError, "reference check"):
            gst.install(self.root, self.components, self.rebuilt)
        self.rebuilt.write_bytes(b"Invalid stream, too many reference pictures")
        gst.install(self.root, self.components, self.rebuilt)
        self.assertEqual(self.library.read_bytes(), self.rebuilt.read_bytes())
        self.assertNotIn("backport", self.components[0]["source"])
        gst.audit(self.root, self.components)
        self.library.write_bytes(self.library.read_bytes() + b"changed")
        with self.assertRaisesRegex(ValueError, "provenance"):
            gst.audit(self.root, self.components)

    def test_the_rebuild_runs_beside_other_work_and_is_done_after_it(self):
        started, finished = threading.Event(), threading.Event()

        def build(work, destination):
            started.set()
            self.assertTrue(finished.wait(60))
            destination.write_bytes(b"built beside")

        with patch.object(gst, "build", build):
            with gst.rebuilding(self.rebuilt):
                self.assertTrue(started.wait(60))
                finished.set()
        self.assertEqual(self.rebuilt.read_bytes(), b"built beside")

    def test_a_failed_rebuild_or_failed_work_stops_the_package(self):
        with patch.object(gst, "build", side_effect=ValueError("Unexpected GStreamer input")):
            with self.assertRaisesRegex(ValueError, "GStreamer input"):
                with gst.rebuilding(self.rebuilt):
                    pass
        with patch.object(gst, "build"), self.assertRaisesRegex(OSError, "linuxdeploy"):
            with gst.rebuilding(self.rebuilt):
                raise OSError("linuxdeploy")

    def test_failed_work_waits_for_the_rebuild_before_its_directory_goes(self):
        seen = []

        def build(work, destination):
            time.sleep(0.5)
            seen.append(work.is_dir())

        with patch.object(gst, "build", build), self.assertRaisesRegex(OSError, "linuxdeploy"):
            with gst.rebuilding(self.rebuilt):
                raise OSError("linuxdeploy")
        self.assertEqual(seen, [True])

    def test_403_on_primary_falls_back_to_azure_mirror_and_verifies_pin(self):
        name = gst.DSC
        primary = "https://archive.ubuntu.com/ubuntu/pool/universe/g/gst-plugins-bad1.0/" + name
        fallback = "https://azure.archive.ubuntu.com/ubuntu/pool/universe/g/gst-plugins-bad1.0/" + name
        self.assertEqual(gst.POOL + name, primary)
        payload = b"valid noble dsc\n"
        digest = hashlib.sha256(payload).hexdigest()

        calls, sleeps = [], []
        response_body = payload

        def opener(url, timeout):
            calls.append((url, timeout))
            if url == primary:
                raise urllib.error.HTTPError(url, 403, "Forbidden", {}, None)
            self.assertEqual(url, fallback)
            return _FakeResponse(response_body)

        def download(url, target, timeout):
            return http_retry.download(url, target, timeout, opener=opener, sleep=sleeps.append)

        work = self.root / "fallback-ok"
        work.mkdir()
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            fetched = gst.ensure_input(work, name, digest, download=download)
        self.assertEqual(fetched, work / name)
        self.assertEqual((work / name).read_bytes(), payload)
        self.assertEqual(calls, [(primary, 60), (fallback, 60)])
        self.assertEqual(sleeps, [])
        self.assertIn(primary, stderr.getvalue())
        self.assertIn(fallback, stderr.getvalue())

        calls.clear()
        sleeps.clear()
        response_body = b"tampered bytes\n"
        tampered = self.root / "fallback-tampered"
        tampered.mkdir()
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaisesRegex(ValueError, f"Unexpected GStreamer input: {re.escape(name)}"):
                gst.ensure_input(tampered, name, digest, download=download)
        self.assertEqual(calls, [(primary, 60), (fallback, 60)])
        self.assertEqual(sleeps, [])

    def test_403_on_both_mirrors_fails_fast_with_both_urls_and_no_partial_file(self):
        name = gst.DSC
        primary = "https://archive.ubuntu.com/ubuntu/pool/universe/g/gst-plugins-bad1.0/" + name
        fallback = "https://azure.archive.ubuntu.com/ubuntu/pool/universe/g/gst-plugins-bad1.0/" + name
        digest = hashlib.sha256(b"unused").hexdigest()

        calls, sleeps = [], []

        def opener(url, timeout):
            calls.append((url, timeout))
            raise urllib.error.HTTPError(url, 403, "Forbidden", {}, None)

        def download(url, target, timeout):
            return http_retry.download(url, target, timeout, opener=opener, sleep=sleeps.append)

        work = self.root / "both-403"
        work.mkdir()
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(RuntimeError) as raised:
                gst.ensure_input(work, name, digest, download=download)
        self.assertEqual(calls, [(primary, 60), (fallback, 60)])
        self.assertEqual(sleeps, [])
        self.assertFalse((work / name).exists())
        message = str(raised.exception)
        self.assertIn(primary, message)
        self.assertIn(fallback, message)
        self.assertIn("403", message)
        self.assertIsInstance(raised.exception.__cause__, urllib.error.HTTPError)

    def test_partial_download_is_removed_before_fallback_and_on_total_failure(self):
        name = gst.DSC
        primary = "https://archive.ubuntu.com/ubuntu/pool/universe/g/gst-plugins-bad1.0/" + name
        fallback = "https://azure.archive.ubuntu.com/ubuntu/pool/universe/g/gst-plugins-bad1.0/" + name
        digest = hashlib.sha256(b"unused").hexdigest()
        work = self.root / "partial"
        work.mkdir()

        calls, sleeps, exists_at_fallback = [], [], []

        def opener(url, timeout):
            calls.append((url, timeout))
            if url == primary:
                return _TruncatedResponse(b"partial first")
            exists_at_fallback.append((work / name).exists())
            return _TruncatedResponse(b"partial second")

        def download(url, target, timeout):
            return http_retry.download(url, target, timeout, opener=opener, sleep=sleeps.append)

        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(RuntimeError) as raised:
                gst.ensure_input(work, name, digest, download=download)
        self.assertEqual(calls, [(primary, 60), (fallback, 60)])
        self.assertEqual(sleeps, [])
        self.assertEqual(exists_at_fallback, [False])
        self.assertFalse((work / name).exists())
        self.assertIn(primary, str(raised.exception))
        self.assertIn(fallback, str(raised.exception))

    def test_existing_offline_input_skips_download_and_still_verifies_pin(self):
        name = gst.DSC
        payload = b"offline archive bytes\n"
        digest = hashlib.sha256(payload).hexdigest()
        work = self.root / "offline"
        work.mkdir()
        (work / name).write_bytes(payload)

        def fail_download(url, target, timeout):
            self.fail(f"unexpected download of {url}")

        self.assertEqual(gst.ensure_input(work, name, digest, download=fail_download), work / name)
        (work / name).write_bytes(b"corrupted offline bytes\n")
        with self.assertRaisesRegex(ValueError, f"Unexpected GStreamer input: {re.escape(name)}"):
            gst.ensure_input(work, name, digest, download=fail_download)

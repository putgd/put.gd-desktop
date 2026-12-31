"""The two Noble packages keep their identities. Only the parser is rebuilt."""
import contextlib
import hashlib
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
import urllib.request

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/releases"))
import appimage_gst as gst
import http_retry

PRIMARY_DSC = "https://archive.ubuntu.com/ubuntu/pool/universe/g/gst-plugins-bad1.0/" + gst.DSC
FALLBACK_DSC = "https://azure.archive.ubuntu.com/ubuntu/pool/universe/g/gst-plugins-bad1.0/" + gst.DSC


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

    def test_403_falls_back_to_azure_mirror_checks_pin_and_sends_user_agent(self):
        payload = b"valid noble dsc\n"
        digest = hashlib.sha256(payload).hexdigest()
        seen, sleeps = [], []
        response_body = payload

        def opener(request, timeout):
            self.assertIsInstance(request, urllib.request.Request)
            seen.append((request.full_url, request.get_header("User-agent"), timeout))
            if request.full_url == PRIMARY_DSC:
                raise urllib.error.HTTPError(request.full_url, 403, "Forbidden", {}, None)
            self.assertEqual(request.full_url, FALLBACK_DSC)
            return _FakeResponse(response_body)

        def download(url, target, timeout):
            return http_retry.download(url, target, timeout, opener=opener, sleep=sleeps.append)

        work = self.root / "fallback-ok"
        work.mkdir()
        with contextlib.redirect_stderr(io.StringIO()):
            fetched = gst.ensure_input(work, gst.DSC, digest, download=download)
        self.assertEqual(fetched, work / gst.DSC)
        self.assertEqual((work / gst.DSC).read_bytes(), payload)
        self.assertEqual(
            seen,
            [
                (PRIMARY_DSC, http_retry.DEFAULT_USER_AGENT, 60),
                (FALLBACK_DSC, http_retry.DEFAULT_USER_AGENT, 60),
            ],
        )
        self.assertEqual(sleeps, [])

        # Pin mismatch on the fallback mirror still fails, and an explicit User-Agent is kept.
        seen.clear()
        response_body = b"tampered bytes\n"
        tampered = self.root / "fallback-tampered"
        tampered.mkdir()
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaisesRegex(ValueError, f"Unexpected GStreamer input: {re.escape(gst.DSC)}"):
                gst.ensure_input(tampered, gst.DSC, digest, download=download)
        self.assertEqual(sleeps, [])

        custom_seen = []
        custom = urllib.request.Request(PRIMARY_DSC, headers={"User-Agent": "custom-agent/2"})
        http_retry.download(
            custom,
            self.root / "custom.out",
            timeout=60,
            opener=lambda req, timeout: (custom_seen.append(req.get_header("User-agent")), _FakeResponse(payload))[1],
            sleep=sleeps.append,
        )
        self.assertEqual(custom_seen, ["custom-agent/2"])

    def test_403_on_both_mirrors_fails_fast_with_both_urls(self):
        digest = hashlib.sha256(b"unused").hexdigest()
        seen, sleeps = [], []

        def opener(request, timeout):
            seen.append((request.full_url, request.get_header("User-agent"), timeout))
            raise urllib.error.HTTPError(request.full_url, 403, "Forbidden", {}, None)

        def download(url, target, timeout):
            return http_retry.download(url, target, timeout, opener=opener, sleep=sleeps.append)

        work = self.root / "both-403"
        work.mkdir()
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(RuntimeError) as raised:
                gst.ensure_input(work, gst.DSC, digest, download=download)
        self.assertEqual(
            seen,
            [
                (PRIMARY_DSC, http_retry.DEFAULT_USER_AGENT, 60),
                (FALLBACK_DSC, http_retry.DEFAULT_USER_AGENT, 60),
            ],
        )
        self.assertEqual(sleeps, [])
        self.assertFalse((work / gst.DSC).exists())
        message = str(raised.exception)
        self.assertIn(PRIMARY_DSC, message)
        self.assertIn(FALLBACK_DSC, message)
        self.assertIn("403", message)

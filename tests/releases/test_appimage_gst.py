"""The two Noble packages keep their identities. Only the parser is rebuilt."""
from pathlib import Path
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/releases"))
import appimage_gst as gst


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

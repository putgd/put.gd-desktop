"""Extracted native-package checks; actual ELF/desktop validation runs on real builds."""
import gzip
import json
from pathlib import Path
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools/releases"))
import audit_native as audit


class NativeInventoryTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="pgpkg-")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.manifest = {"version": "0.1.2-rc.1", "gitCommit": "a" * 40, "dirty": False}
        self.write("usr/share/putgd/build-info.json", json.dumps(self.manifest))
        self.write("usr/share/putgd/dependency-lock.json", "{}")
        self.write("usr/share/putgd/strings/en.cat", "PUTGDSTR")
        self.write("usr/share/doc/putgd/LICENSE", "MIT License\nCopyright (c) 2026 Patrick Hudson")
        for license_name in audit.SDK_LICENSES:
            self.write("usr/share/doc/putgd/" + license_name, "license")
        self.write("usr/share/doc/putgd/runtime-notices.txt", "notice")
        self.write("usr/share/doc/putgd/qrcodegen-LICENSE", "MIT notice")
        self.write("usr/share/doc/putgd/paddleocr-LICENSE", "Apache-2.0")
        self.write("usr/share/doc/putgd/onnxruntime-LICENSE", "MIT notice")
        self.write("usr/share/doc/putgd/scroll-tracker-LICENSE", "MIT notice")
        self.write("usr/share/doc/putgd/copyright", "Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/\n")
        path = self.root / "usr/share/doc/putgd/changelog.gz"
        path.write_bytes(gzip.compress(b"putgd (0.1.2-rc.1) unstable; urgency=medium\n"))
        self.write("usr/share/doc/putgd/wayland-ext-data-control-v1.xml", "protocol")
        self.write("usr/share/doc/putgd/wayland-wlr-data-control-unstable-v1.xml", "protocol")
        for name in ("ext-image-copy-capture-v1", "ext-image-capture-source-v1", "ext-foreign-toplevel-list-v1",
                     "wlr-foreign-toplevel-management-unstable-v1", "hyprland-global-shortcuts-v1",
                     "hyprland-toplevel-mapping-v1", "wlr-layer-shell-unstable-v1",
                     "wlr-virtual-pointer-unstable-v1", "fake-input", "wlr-screencopy-unstable-v1"):
            self.write(f"usr/share/doc/putgd/wayland-{name}.xml", "protocol")
        for asset in audit.DESKTOP_ASSETS:
            self.write("usr/" + asset, "asset")
        self.write(audit.UPDATE_SCRIPT, "script")
        for name in audit.PROGRAMS:
            self.write("usr/bin/" + name, "binary", 0o755)
        self.write("usr/bin/putgd-sftp-askpass", "binary", 0o755)
        self.write("usr/lib64/putgd/libaws-c-common.so", "SDK")
        self.write("usr/lib64/putgd/libputgd-s3.so", "module")
        runtime = {"libraries": [{"file": "libaws-c-common.so", "sha256": audit.sha256(self.root / "usr/lib64/putgd/libaws-c-common.so")}],
                   "module": {"file": "libputgd-s3.so", "contractVersion": 2, "buildIdentity": "b" * 64,
                              "sha256": audit.sha256(self.root / "usr/lib64/putgd/libputgd-s3.so")}}
        self.write("usr/share/putgd/aws-runtime-manifest.json", json.dumps(runtime))

    def write(self, name, data, mode=0o644):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(data)
        path.chmod(mode)
        return path

    def test_release_excludes_credentials_and_fixtures(self):
        for name in ("usr/share/putgd/credentials.txt", "usr/bin/putgd-desktop-fixture", "usr/bin/putgd-view-bench"):
            with self.subTest(name=name):
                path = self.write(name, "synthetic", 0o755)
                with self.assertRaisesRegex(ValueError, "Forbidden release file"):
                    audit.validate_inventory(self.root, self.manifest)
                path.unlink()

    def test_runtime_digest_detects_package_postprocessing(self):
        self.write("usr/lib64/putgd/libputgd-s3.so", "stripped module")
        with self.assertRaisesRegex(ValueError, "Runtime digest mismatch"):
            audit.validate_inventory(self.root, self.manifest)

    def test_required_license_missing(self):
        (self.root / "usr/share/doc/putgd/LICENSE").unlink()
        with self.assertRaisesRegex(ValueError, "Required release file"):
            audit.validate_inventory(self.root, self.manifest)

    def test_expected_manifest_must_match_extracted_package(self):
        with self.assertRaisesRegex(ValueError, "Build manifest mismatch"):
            audit.validate_inventory(self.root, {**self.manifest, "gitCommit": "c" * 40})

    def test_test_only_hooks_rejected_in_release_binaries(self):
        self.write("usr/bin/putgd-ui", "binary PUTGD_TEST_CRASH", 0o755)
        with self.assertRaisesRegex(ValueError, "test-only crash trigger: putgd-ui"):
            audit.validate_inventory(self.root, self.manifest)
        for hook in audit.FORBIDDEN_TEST_HOOKS:
            with self.subTest(hook=hook.decode()):
                self.write("usr/bin/putgd-ui", f"binary {hook.decode()}", 0o755)
                with self.assertRaisesRegex(ValueError, f"test-only hook {hook.decode()}: putgd-ui"):
                    audit.validate_inventory(self.root, self.manifest)
        self.write("usr/bin/putgd-ui", "binary", 0o755)


if __name__ == "__main__":
    unittest.main()

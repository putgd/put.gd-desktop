#!/usr/bin/python3
"""Start the Amber mock in a disposable lab desktop using lab test --ci-run.

The desktop launches put.gd before this script. Three local HTTP upload paths
and every object they receive live only for the lifetime of this job.
"""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import threading
import time
from uuid import uuid4


ROOT = Path.home() / ".amber"
PLACES = {"gallery": "Gallery", "team": "Project files", "notes": "Notes"}


def cli(method, **params):
    result = subprocess.run(["putgd-cli", method, json.dumps(params)],
                            capture_output=True, timeout=35)
    response = json.loads(result.stdout)
    if not response["ok"]:
        raise RuntimeError((method, response["error"]["code"], response["error"]["message"]))
    return response["result"]


class Receiver(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def respond(self, data, mime):
        self.send_response(200)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_POST(self):
        target = self.path.removeprefix("/")
        length = int(self.headers.get("Content-Length", "0"))
        if target not in PLACES or not 0 < length <= 32 * 1024 * 1024:
            return self.send_error(400)
        data = self.rfile.read(length)
        if len(data) != length:
            return self.send_error(400)
        ext = "png" if data.startswith(b"\x89PNG") else "txt" if data.startswith(b"put.gd connection test") else "html"
        path = f"/{target}/{uuid4().hex}.{ext}"
        (ROOT / path[1:]).write_bytes(data)
        self.respond((self.server.base + path).encode(), "text/plain")

    def do_GET(self):
        parts = self.path.split("/")
        if len(parts) != 3 or parts[1] not in PLACES or not parts[2] or parts[2] in (".", ".."):
            return self.send_error(404)
        file = ROOT / parts[1] / parts[2]
        if not file.is_file():
            return self.send_error(404)
        self.respond(file.read_bytes(), {".html": "text/html", ".png": "image/png",
                                         ".txt": "text/plain"}[file.suffix])


def profile(place, base):
    settings = dict(accepts=["image", "text", "file"], allowInsecureHttp=False,
                    arguments=[], body="binary", connectTimeoutMs=10000,
                    data="", dataSecret=False, deletionUrl="", errorMessage="",
                    fileFormName="file", headers=[], parameters=[], requestMethod="POST",
                    requestTimeoutMs=30000, requestUrl=f"{base}/{place}",
                    responseUrl="", secrets=[], thumbnailUrl="")
    return dict(id=place, label=PLACES[place], provider="custom-http",
                credentials=dict(mode="session", reference=None), settings=settings)


def patch(**changes):
    revision = cli("settings.get")["metadata"]["observedRevision"]
    cli("settings.patch", expectedRevision=revision, patch=changes)


def prepare():
    if os.getuid() != 1000 or not Path("/run/user/1000/lab-ready").exists() or not Path("/lab-test/settings.json").exists():
        raise SystemExit("Requires a disposable lab desktop with the Amber package.")
    if cli("settings.get")["document"].get("profiles"):
        raise SystemExit("Use a fresh lab desktop.")
    os.umask(0o077)
    ROOT.mkdir()
    for place in PLACES:
        (ROOT / place).mkdir()
    server = ThreadingHTTPServer(("127.0.0.1", 0), Receiver)
    server.base = f"http://127.0.0.1:{server.server_port}"
    threading.Thread(target=server.serve_forever, daemon=True).start()
    profiles = [profile(place, server.base) for place in PLACES]
    patch(profiles=profiles,
          captureDefaults=dict(destination="upload", profileId="gallery", publicationMode="default"),
          actions=dict(region=dict(destination="default", profileId=None, shortcut="Ctrl+Shift+1"),
                       clipboard=dict(destination="upload", profileId="gallery"),
                       window=dict(destination="default", profileId=None),
                       desktop=dict(destination="default", profileId=None),
                       monitor=dict(destination="default", profileId=None),
                       edit=dict(destination="default", profileId=None),
                       scroll=dict(destination="default", profileId=None),
                       copyimage=dict(shortcut="Ctrl+Shift+6"), repeat=dict(shortcut="Ctrl+Shift+8")),
          archive=dict(root=str(Path.home() / "Pictures" / "Captures"), keepUploads=False,
                       saveShortcut="Ctrl+Shift+7"))
    for place in PLACES:
        revision = cli("settings.get")["metadata"]["observedRevision"]
        job = cli("setup.testDestination", expectedRevision=revision, profileId=place)
        deadline = time.monotonic() + 40
        while time.monotonic() < deadline:
            check = cli("setup.inspect", id=job["setupId"])
            if check["state"] == "completed":
                if check["result"].get("encrypt", {}).get("state") != "passed":
                    raise RuntimeError(("Encrypted link check", place, check["result"].get("encrypt", {}).get("state")))
                break
            if check["state"] == "failed":
                raise RuntimeError((place, check["error"]["code"]))
            time.sleep(.15)
        else:
            raise RuntimeError(("Test unfinished", place))
        for test_object in (ROOT / place).iterdir():
            test_object.unlink()
    profiles[1]["hotkeys"] = {"regionencrypted": "Ctrl+Shift+4"}
    profiles[2]["hotkeys"] = {"region": "Ctrl+Shift+5"}
    patch(profiles=profiles)
    cli("ui.show", view="destinations")
    print("Amber ready. Ctrl+Shift with 1 Gallery, 4 Project files (encrypted), 5 Notes, "
          "6 copy, 7 save, 8 repeat.", flush=True)
    (ROOT / "ready").touch()
    try:
        while not (ROOT / "done").exists():
            time.sleep(.5)
    finally:
        server.shutdown()
        server.server_close()


if __name__ == "__main__":
    prepare()

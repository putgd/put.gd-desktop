#!/usr/bin/python3
"""Prepare a fresh lab desktop for trying the cedar extra-hotkeys mock live.

Starts a local made-up HTTP upload receiver on 127.0.0.1:18421 (detached),
configures three synthetic destinations (Public board, Work vault, Team notes),
runs destination and encrypted-link checks so uploads and encryption work
immediately, creates two extra region hotkeys, and opens Settings -> Hotkeys.

Usage inside a lab desktop container:
    python3 tools/mock-cedar/setup.py
    python3 tools/mock-cedar/setup.py --hold-seconds 3600
"""
import argparse
import email
import http.server
import json
import mimetypes
import os
import pathlib
import re
import socket
import subprocess
import sys
import threading
import time
import urllib.parse

HOST = "127.0.0.1"
PORT = 18421
DATA_DIR = pathlib.Path("/tmp/cedar-receiver")
HOME = pathlib.Path.home()
APPIMAGE = HOME / ".local/bin/putgd.AppImage"
CLI = [str(APPIMAGE), "--cli"] if APPIMAGE.exists() else ["putgd-cli"]


def _parse_multipart(content_type: str, body: bytes):
    raw = f"Content-Type: {content_type}\r\nMIME-Version: 1.0\r\n\r\n".encode("utf-8") + body
    msg = email.message_from_bytes(raw)
    if not msg.is_multipart():
        return None, None
    for part in msg.walk():
        disp = part.get("Content-Disposition", "")
        if "form-data" not in disp:
            continue
        filename = part.get_filename()
        if filename is not None:
            payload = part.get_payload(decode=True)
            return filename, payload if payload is not None else b""
    return None, None


def _safe_name(name: str) -> str:
    base = os.path.basename(name or "upload.bin")
    cleaned = re.sub(r"[^A-Za-z0-9._-]", "_", base)
    return cleaned or "upload.bin"


def run_receiver_server():
    DATA_DIR.mkdir(parents=True, exist_ok=True)
    lock = threading.Lock()
    counter = {"n": 0}

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def _send_bytes(self, code: int, body: bytes, content_type: str):
            self.send_response(code)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            parsed = urllib.parse.urlsplit(self.path)
            parts = [p for p in parsed.path.split("/") if p]
            if len(parts) != 2 or parts[0] != "upload":
                self._send_bytes(404, b"not found", "text/plain")
                return
            bucket = re.sub(r"[^a-z0-9_-]", "", parts[1].lower()) or "default"
            length = int(self.headers.get("Content-Length", "0"))
            body = self.rfile.read(length) if length > 0 else b""
            ctype = self.headers.get("Content-Type", "")
            filename, payload = _parse_multipart(ctype, body)
            if payload is None:
                filename, payload = "upload.bin", body

            with lock:
                counter["n"] += 1
                seq = counter["n"]

            safe = _safe_name(filename)
            stored_name = f"{seq:04d}-{safe}"
            bucket_dir = DATA_DIR / bucket
            bucket_dir.mkdir(parents=True, exist_ok=True)
            (bucket_dir / stored_name).write_bytes(payload)

            url = f"http://{HOST}:{PORT}/files/{bucket}/{stored_name}"
            delete_url = f"http://{HOST}:{PORT}/delete/{bucket}/{stored_name}"
            record = {
                "bucket": bucket,
                "filename": stored_name,
                "original": safe,
                "bytes": len(payload),
                "url": url,
                "ts": time.time(),
            }
            with lock:
                with (DATA_DIR / "uploads.jsonl").open("a", encoding="utf-8") as fh:
                    fh.write(json.dumps(record) + "\n")

            reply = json.dumps({"url": url, "deleteUrl": delete_url}).encode("utf-8")
            self._send_bytes(200, reply, "application/json")

        def do_GET(self):
            parsed = urllib.parse.urlsplit(self.path)
            if parsed.path == "/health":
                self._send_bytes(200, b"ok", "text/plain")
                return
            parts = [p for p in parsed.path.split("/") if p]
            if len(parts) == 3 and parts[0] == "delete":
                bucket = re.sub(r"[^a-z0-9_-]", "", parts[1].lower())
                fname = _safe_name(urllib.parse.unquote(parts[2]))
                target = DATA_DIR / bucket / fname
                if target.is_file():
                    target.unlink()
                self._send_bytes(200, b"deleted", "text/plain")
                return
            if len(parts) != 3 or parts[0] != "files":
                self._send_bytes(404, b"not found", "text/plain")
                return
            bucket = re.sub(r"[^a-z0-9_-]", "", parts[1].lower())
            fname = _safe_name(urllib.parse.unquote(parts[2]))
            target = DATA_DIR / bucket / fname
            if not target.is_file():
                self._send_bytes(404, b"not found", "text/plain")
                return
            if fname.lower().endswith(".html") or fname.lower().endswith(".htm"):
                ctype = "text/html"
            else:
                ctype = mimetypes.guess_type(fname)[0] or "application/octet-stream"
            self._send_bytes(200, target.read_bytes(), ctype)

        def do_DELETE(self):
            parsed = urllib.parse.urlsplit(self.path)
            parts = [p for p in parsed.path.split("/") if p]
            if len(parts) != 3 or parts[0] != "files":
                self._send_bytes(404, b"not found", "text/plain")
                return
            bucket = re.sub(r"[^a-z0-9_-]", "", parts[1].lower())
            fname = _safe_name(urllib.parse.unquote(parts[2]))
            target = DATA_DIR / bucket / fname
            if target.is_file():
                target.unlink()
            self._send_bytes(200, b"deleted", "text/plain")

    class ReusableServer(http.server.ThreadingHTTPServer):
        allow_reuse_address = True

    server = ReusableServer((HOST, PORT), Handler)
    (DATA_DIR / "server.pid").write_text(f"{os.getpid()}\n", encoding="utf-8")
    server.serve_forever()


def receiver_listening() -> bool:
    try:
        with socket.create_connection((HOST, PORT), timeout=0.5):
            return True
    except OSError:
        return False


def ensure_receiver():
    if receiver_listening():
        print(f"ok   local receiver already listening on {HOST}:{PORT}", flush=True)
        return
    DATA_DIR.mkdir(parents=True, exist_ok=True)
    log_path = DATA_DIR / "server.log"
    with log_path.open("ab") as log:
        subprocess.Popen(
            [sys.executable, os.path.abspath(__file__), "--serve-receiver"],
            stdin=subprocess.DEVNULL,
            stdout=log,
            stderr=log,
            start_new_session=True,
        )
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if receiver_listening():
            print(f"ok   local receiver started on {HOST}:{PORT}", flush=True)
            return
        time.sleep(0.1)
    sys.exit("FAIL local HTTP receiver did not start")


def cli(method: str, timeout: int = 60, **params):
    proc = subprocess.run(
        [*CLI, method, json.dumps(params)],
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    if not proc.stdout.strip():
        raise RuntimeError(f"{method} returned no output (rc={proc.returncode}): {proc.stderr.strip()}")
    reply = json.loads(proc.stdout)
    if not reply.get("ok"):
        raise RuntimeError(f"{method} failed: {reply.get('error')}")
    return reply["result"]


def ensure_putgd():
    try:
        cli("settings.get", timeout=5)
        print("ok   putgd resident is already running", flush=True)
        return
    except Exception:
        pass
    cmd = [str(APPIMAGE)] if APPIMAGE.exists() else ["putgd"]
    subprocess.Popen(
        cmd,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )
    deadline = time.monotonic() + 25
    while time.monotonic() < deadline:
        try:
            cli("settings.get", timeout=5)
            print("ok   putgd resident started", flush=True)
            return
        except Exception:
            time.sleep(0.5)
    sys.exit("FAIL putgd resident did not become ready")


def http_profile(profile_id: str, label: str, bucket: str):
    return {
        "id": profile_id,
        "provider": "custom-http",
        "label": label,
        "settings": {
            "accepts": ["image", "text", "file"],
            "allowInsecureHttp": True,
            "arguments": [],
            "body": "multipart",
            "connectTimeoutMs": 10000,
            "data": "",
            "dataSecret": False,
            "deletionUrl": "{json:deleteUrl}",
            "errorMessage": "",
            "fileFormName": "file",
            "headers": [],
            "parameters": [],
            "requestMethod": "POST",
            "requestTimeoutMs": 600000,
            "requestUrl": f"http://{HOST}:{PORT}/upload/{bucket}",
            "responseUrl": "{json:url}",
            "secrets": [],
            "thumbnailUrl": "",
        },
        "credentials": {"mode": "session", "reference": None},
    }


def wait_setup_job(job_id: str, profile_id: str):
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        info = cli("setup.inspect", id=job_id)
        state = info.get("state")
        if state in ("completed", "failed", "cancelled", "canceled"):
            if state != "completed":
                raise RuntimeError(f"testDestination failed for {profile_id}: {info}")
            print(f"ok   destination tested (with encrypted-link probe): {profile_id}", flush=True)
            return
        time.sleep(0.25)
    raise RuntimeError(f"testDestination timed out for {profile_id}")


def configure_mock(with_extra_hotkeys: bool = True):
    state = cli("settings.get")
    revision = state["metadata"]["observedRevision"]
    profiles = [
        http_profile("public-board", "Public board", "public"),
        http_profile("work-vault", "Work vault", "vault"),
        http_profile("team-notes", "Team notes", "notes"),
    ]
    hotkeys = []
    if with_extra_hotkeys:
        hotkeys = [
            {
                "id": "hotkeya",
                "action": "region",
                "output": "upload",
                "profileId": "work-vault",
                "encrypt": True,
                "shortcut": "Ctrl+Alt+Shift+E",
            },
            {
                "id": "hotkeyb",
                "action": "region",
                "output": "local",
                "profileId": None,
                "shortcut": "Ctrl+Alt+Shift+S",
            },
        ]
    patch = {
        "profiles": profiles,
        "captureDefaults": {
            "destination": "upload",
            "profileId": "public-board",
            "publicationMode": "default",
        },
        "archive": {
            "keepUploads": True,
        },
        "actions": {
            "region": {"destination": "default", "profileId": None, "shortcut": "Ctrl+Alt+R"},
            "window": {"destination": "default", "profileId": None, "shortcut": "Ctrl+Alt+W"},
            "monitor": {"destination": "default", "profileId": None, "shortcut": ""},
            "desktop": {"destination": "default", "profileId": None, "shortcut": "Ctrl+Alt+Shift+D"},
            "scroll": {"destination": "default", "profileId": None, "shortcut": ""},
            "edit": {"destination": "default", "profileId": None, "shortcut": ""},
            "clipboard": {"destination": "default", "profileId": None, "shortcut": ""},
            "repeat": {"shortcut": "Ctrl+Alt+Shift+P"},
        },
        "hotkeys": hotkeys,
    }
    cli("settings.patch", expectedRevision=revision, patch=patch)
    revision = cli("settings.get")["metadata"]["observedRevision"]
    print(f"ok   configured 3 made-up destinations and {len(hotkeys)} extra hotkeys", flush=True)

    for prof in profiles:
        started = cli("setup.testDestination", profileId=prof["id"], expectedRevision=revision)
        job_id = started.get("setupId") or started.get("id") or started.get("jobId")
        if job_id:
            wait_setup_job(job_id, prof["id"])

    cli("ui.show", view="settings")
    time.sleep(0.6)
    cli("ui.settingsPage", action="show", page="Shortcuts")
    print("ok   Settings opened to Hotkeys", flush=True)


def main():
    parser = argparse.ArgumentParser(description="Prepare a fresh lab desktop for the cedar mock.")
    parser.add_argument("--serve-receiver", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--empty", action="store_true", help="Configure destinations only, with no extra hotkeys yet.")
    parser.add_argument("--hold-seconds", type=int, default=0, help="Keep process alive for N seconds after setup.")
    args = parser.parse_args()

    if args.serve_receiver:
        run_receiver_server()
        return

    ensure_receiver()
    ensure_putgd()
    configure_mock(with_extra_hotkeys=not args.empty)
    print("READY cedar mock desktop is ready (Settings -> Hotkeys open)", flush=True)

    if args.hold_seconds > 0:
        print(f"holding desktop open for {args.hold_seconds} s...", flush=True)
        time.sleep(args.hold_seconds)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Local mock Google OAuth2 + Google Drive API v3 server for put.gd integration tests."""
import hashlib
import http.server
import json
import re
import socketserver
import threading
import urllib.parse
import uuid


class ThreadingServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


class State:
    def __init__(self, port: int):
        self.port = port
        self.lock = threading.Lock()
        self.client_id = "test-client-id.apps.googleusercontent.com"
        self.client_secret = "test-client-secret-value"
        self.account = {
            "permissionId": "acct-perm-001",
            "displayName": "Alex Synthetic",
            "emailAddress": "alex@example.test",
        }
        self.refresh_tokens = {}  # refresh_token -> {account_id, active}
        self.access_tokens = {}   # access_token -> {refresh_token, valid}
        self.rotate_refresh_next = False
        self.fail_next_auth_once = False
        self.next_multipart_status = None
        self.refresh_count = 0
        self.upload_count = 0
        self.multipart_attempts = 0
        self.files = {}  # file_id -> {id, name, mimeType, parents, data, md5, version, trashed, appProperties, permissions}

    def base_url(self) -> str:
        return f"http://127.0.0.1:{self.port}"

    def make_file_resource(self, f: dict) -> dict:
        res = {
            "id": f["id"],
            "name": f["name"],
            "mimeType": f["mimeType"],
            "parents": list(f["parents"]),
            "trashed": bool(f["trashed"]),
            "version": str(f["version"]),
            "appProperties": dict(f["appProperties"]),
            "webViewLink": f"{self.base_url()}/file/d/{f['id']}/view?usp=sharing",
        }
        if f["mimeType"] != "application/vnd.google-apps.folder":
            res["size"] = str(len(f["data"]))
            res["md5Checksum"] = f["md5"]
            res["headRevisionId"] = f.get("head_rev", "rev-1")
        return res


def parse_drive_query(q: str, files: list) -> list:
    """Minimal Drive v3 query evaluator supporting our exact queries."""
    results = []
    for f in files:
        if "trashed = false" in q and f["trashed"]:
            continue
        m_eq = re.search(r"mimeType\s*=\s*'([^']*)'", q)
        if m_eq and f["mimeType"] != m_eq.group(1):
            continue
        m_ne = re.search(r"mimeType\s*!=\s*'([^']*)'", q)
        if m_ne and f["mimeType"] == m_ne.group(1):
            continue
        m_par = re.search(r"'((?:\\.|[^'\\])*)'\s+in\s+parents", q)
        if m_par:
            parent = m_par.group(1).replace("\\'", "'").replace("\\\\", "\\")
            if parent not in f["parents"]:
                continue
        m_name = re.search(r"name\s*=\s*'((?:\\.|[^'\\])*)'", q)
        if m_name:
            name = m_name.group(1).replace("\\'", "'").replace("\\\\", "\\")
            if f["name"] != name:
                continue
        m_prop = re.search(
            r"appProperties\s+has\s*\{\s*key='((?:\\.|[^'\\])*)'\s+and\s+value='((?:\\.|[^'\\])*)'\s*\}",
            q,
        )
        if m_prop:
            pk = m_prop.group(1).replace("\\'", "'").replace("\\\\", "\\")
            pv = m_prop.group(2).replace("\\'", "'").replace("\\\\", "\\")
            if f["appProperties"].get(pk) != pv:
                continue
        results.append(f)
    return results


def parse_multipart_related(content_type: str, body: bytes):
    m = re.search(r"boundary=([^\s;]+)", content_type)
    if not m:
        return None, None
    boundary = ("--" + m.group(1).strip('"')).encode("ascii")
    parts = body.split(boundary)
    if len(parts) < 4:
        return None, None
    p1 = parts[1].split(b"\r\n\r\n", 1)
    p2 = parts[2].split(b"\r\n\r\n", 1)
    if len(p1) != 2 or len(p2) != 2:
        return None, None
    meta = json.loads(p1[1].rstrip(b"\r\n").decode("utf-8"))
    data = p2[1]
    if data.endswith(b"\r\n"):
        data = data[:-2]
    return meta, data


def make_handler(state: State):
    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, format, *args):
            pass

        def send_json(self, code: int, obj: dict, extra_headers=None):
            raw = json.dumps(obj).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(raw)))
            for k, v in (extra_headers or []):
                self.send_header(k, v)
            self.end_headers()
            self.wfile.write(raw)

        def send_empty(self, code: int, extra_headers=None):
            self.send_response(code)
            self.send_header("Content-Length", "0")
            for k, v in (extra_headers or []):
                self.send_header(k, v)
            self.end_headers()

        def read_body(self) -> bytes:
            length = int(self.headers.get("Content-Length", "0"))
            return self.rfile.read(length) if length > 0 else b""

        def check_auth(self) -> bool:
            auth = self.headers.get("Authorization", "")
            if not auth.startswith("Bearer "):
                self.send_json(401, {"error": {"code": 401, "message": "Missing token"}})
                return False
            token = auth[7:].strip()
            with state.lock:
                if state.fail_next_auth_once:
                    state.fail_next_auth_once = False
                    self.send_json(401, {"error": {"code": 401, "message": "Expired token"}})
                    return False
                info = state.access_tokens.get(token)
                if not info or not info["valid"]:
                    self.send_json(401, {"error": {"code": 401, "message": "Invalid token"}})
                    return False
                rt = state.refresh_tokens.get(info["refresh_token"])
                if not rt or not rt["active"]:
                    self.send_json(401, {"error": {"code": 401, "message": "Revoked token"}})
                    return False
            return True

        def do_GET(self):
            parsed = urllib.parse.urlparse(self.path)
            path = parsed.path
            qs = urllib.parse.parse_qs(parsed.query)

            if path == "/__admin/state":
                with state.lock:
                    self.send_json(200, {
                        "refreshCount": state.refresh_count,
                        "uploadCount": state.upload_count,
                        "multipartAttempts": state.multipart_attempts,
                    })
                return

            if not self.check_auth():
                return

            if path == "/drive/v3/files":
                q = qs.get("q", [""])[0]
                with state.lock:
                    matched = parse_drive_query(q, list(state.files.values()))
                    matched.sort(key=lambda item: item["name"])
                    out = [state.make_file_resource(item) for item in matched]
                self.send_json(200, {"files": out})
                return

            m_perms = re.match(r"^/drive/v3/files/([^/]+)/permissions$", path)
            if m_perms:
                fid = urllib.parse.unquote(m_perms.group(1))
                with state.lock:
                    f = state.files.get(fid)
                    if not f:
                        self.send_json(404, {"error": {"code": 404, "message": "Not found"}})
                        return
                    perms = list(f["permissions"].values())
                self.send_json(200, {"permissions": perms})
                return

            m_file = re.match(r"^/drive/v3/files/([^/]+)$", path)
            if m_file:
                fid = urllib.parse.unquote(m_file.group(1))
                with state.lock:
                    if fid == "root":
                        self.send_json(404, {"error": {"code": 404, "message": "File not found: root"}})
                        return
                    f = state.files.get(fid)
                    if not f:
                        self.send_json(404, {"error": {"code": 404, "message": "Not found"}})
                        return
                    self.send_json(200, state.make_file_resource(f))
                return

            self.send_json(404, {"error": "unknown_route"})

        def do_POST(self):
            parsed = urllib.parse.urlparse(self.path)
            path = parsed.path
            qs = urllib.parse.parse_qs(parsed.query)
            raw = self.read_body()

            if path == "/__admin/config":
                cfg = json.loads(raw.decode("utf-8"))
                with state.lock:
                    if "rotateRefreshNext" in cfg:
                        state.rotate_refresh_next = bool(cfg["rotateRefreshNext"])
                    if "failNextAuthOnce" in cfg:
                        state.fail_next_auth_once = bool(cfg["failNextAuthOnce"])
                    if "nextMultipartStatus" in cfg:
                        state.next_multipart_status = cfg["nextMultipartStatus"]
                    if "addPermission" in cfg:
                        ap = cfg["addPermission"]
                        fid = ap["fileId"]
                        if fid in state.files:
                            pid = ap.get("id") or ("perm-" + uuid.uuid4().hex[:10])
                            state.files[fid]["permissions"][pid] = {
                                "id": pid,
                                "type": ap.get("type", "anyone"),
                                "role": ap.get("role", "reader"),
                            }
                    if "mutateFile" in cfg:
                        fid = cfg["mutateFile"]["id"]
                        if fid in state.files:
                            state.files[fid]["version"] += 1
                            state.files[fid]["head_rev"] = "rev-" + uuid.uuid4().hex[:8]
                            state.files[fid]["data"] = b"externally modified"
                            state.files[fid]["md5"] = hashlib.md5(state.files[fid]["data"]).hexdigest()
                    if "seedSession" in cfg:
                        rt = cfg["seedSession"]["refreshToken"]
                        at = cfg["seedSession"]["accessToken"]
                        state.refresh_tokens[rt] = {"account_id": state.account["permissionId"], "active": True}
                        state.access_tokens[at] = {"refresh_token": rt, "valid": True}
                self.send_json(200, {"ok": True})
                return

            if path == "/token":
                form = urllib.parse.parse_qs(raw.decode("utf-8"))
                grant = form.get("grant_type", [""])[0]
                cid = form.get("client_id", [""])[0]
                csec = form.get("client_secret", [""])[0]
                with state.lock:
                    client_ok = cid == state.client_id and csec == state.client_secret
                if not client_ok:
                    self.send_json(401, {"error": "invalid_client"})
                    return
                if grant == "refresh_token":
                    rt = form.get("refresh_token", [""])[0]
                    with state.lock:
                        info = state.refresh_tokens.get(rt)
                        if not info or not info["active"]:
                            self.send_json(400, {"error": "invalid_grant"})
                            return
                        state.refresh_count += 1
                        new_rt = None
                        if state.rotate_refresh_next:
                            state.rotate_refresh_next = False
                            new_rt = "1//refresh-rot-" + uuid.uuid4().hex
                            state.refresh_tokens[new_rt] = {"account_id": info["account_id"], "active": True}
                            info["active"] = False
                        effective_rt = new_rt or rt
                        at = "ya29.refreshed-" + uuid.uuid4().hex
                        state.access_tokens[at] = {"refresh_token": effective_rt, "valid": True}
                    resp = {
                        "access_token": at,
                        "expires_in": 3600,
                        "scope": "https://www.googleapis.com/auth/drive.file",
                        "token_type": "Bearer",
                    }
                    if new_rt:
                        resp["refresh_token"] = new_rt
                    self.send_json(200, resp)
                    return
                self.send_json(400, {"error": "unsupported_grant_type"})
                return

            if not self.check_auth():
                return

            if path == "/drive/v3/files":
                meta = json.loads(raw.decode("utf-8"))
                fid = "fld-" + uuid.uuid4().hex[:12] if meta.get("mimeType") == "application/vnd.google-apps.folder" else "fil-" + uuid.uuid4().hex[:12]
                entry = {
                    "id": fid,
                    "name": meta.get("name", "untitled"),
                    "mimeType": meta.get("mimeType", "application/octet-stream"),
                    "parents": list(meta.get("parents") or ["root"]),
                    "data": b"",
                    "md5": hashlib.md5(b"").hexdigest(),
                    "version": 1,
                    "trashed": False,
                    "appProperties": dict(meta.get("appProperties") or {}),
                    "permissions": {},
                }
                with state.lock:
                    state.files[fid] = entry
                    out = state.make_file_resource(entry)
                self.send_json(200, out)
                return

            m_perms = re.match(r"^/drive/v3/files/([^/]+)/permissions$", path)
            if m_perms:
                fid = urllib.parse.unquote(m_perms.group(1))
                body = json.loads(raw.decode("utf-8"))
                with state.lock:
                    f = state.files.get(fid)
                    if not f or f["trashed"]:
                        self.send_json(404, {"error": {"code": 404, "message": "Not found"}})
                        return
                    pid = "perm-" + uuid.uuid4().hex[:10]
                    perm = {"id": pid, "type": body.get("type", ""), "role": body.get("role", "")}
                    f["permissions"][pid] = perm
                    f["version"] += 1
                self.send_json(200, perm)
                return

            if path == "/upload/drive/v3/files":
                upload_type = qs.get("uploadType", [""])[0]
                if upload_type == "multipart":
                    with state.lock:
                        state.multipart_attempts += 1
                        status = state.next_multipart_status
                        state.next_multipart_status = None
                    if status == 307:
                        self.send_empty(307, [("Location", self.path)])
                        return
                    meta, data = parse_multipart_related(self.headers.get("Content-Type", ""), raw)
                    if meta is None:
                        self.send_json(400, {"error": {"code": 400, "message": "Invalid multipart"}})
                        return
                    fid = "fil-" + uuid.uuid4().hex[:12]
                    entry = {
                        "id": fid,
                        "name": meta.get("name", "untitled"),
                        "mimeType": meta.get("mimeType", "application/octet-stream"),
                        "parents": list(meta.get("parents") or ["root"]),
                        "data": data,
                        "md5": hashlib.md5(data).hexdigest(),
                        "version": 1,
                        "trashed": False,
                        "appProperties": dict(meta.get("appProperties") or {}),
                        "permissions": {},
                    }
                    with state.lock:
                        state.upload_count += 1
                        state.files[fid] = entry
                        out = state.make_file_resource(entry)
                    self.send_json(200, out)
                    return

            self.send_json(404, {"error": "unknown_post"})

        def do_DELETE(self):
            parsed = urllib.parse.urlparse(self.path)
            path = parsed.path
            if not self.check_auth():
                return

            m_perm = re.match(r"^/drive/v3/files/([^/]+)/permissions/([^/]+)$", path)
            if m_perm:
                fid = urllib.parse.unquote(m_perm.group(1))
                pid = urllib.parse.unquote(m_perm.group(2))
                with state.lock:
                    f = state.files.get(fid)
                    if not f or pid not in f["permissions"]:
                        self.send_empty(404)
                        return
                    del f["permissions"][pid]
                    f["version"] += 1
                self.send_empty(204)
                return

            m_file = re.match(r"^/drive/v3/files/([^/]+)$", path)
            if m_file:
                fid = urllib.parse.unquote(m_file.group(1))
                with state.lock:
                    if fid not in state.files:
                        self.send_empty(404)
                        return
                    del state.files[fid]
                self.send_empty(204)
                return

            self.send_json(404, {"error": "unknown_delete"})

    return Handler


def main():
    server = ThreadingServer(("127.0.0.1", 0), None)
    port = server.server_address[1]
    state = State(port)
    server.RequestHandlerClass = make_handler(state)
    print(json.dumps({"port": port, "url": state.base_url()}), flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()

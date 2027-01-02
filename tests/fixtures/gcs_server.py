#!/usr/bin/env python3
"""Offline Google Cloud Storage JSON API v1 + OAuth2 + V4 Signed URL fixture (#2339)."""
import base64
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import re
import subprocess
import tempfile
import threading
from urllib.parse import parse_qs, quote, unquote, urlparse


def rfc3986_encode(text: str) -> str:
    out = []
    for b in text.encode("utf-8"):
        if (65 <= b <= 90) or (97 <= b <= 122) or (48 <= b <= 57) or b in (45, 46, 95, 126):
            out.append(chr(b))
        else:
            out.append(f"%{b:02X}")
    return "".join(out)


def verify_rs256_openssl(pubkey_pem: str, data: bytes, signature: bytes) -> bool:
    with tempfile.NamedTemporaryFile(delete=True) as pub_f, \
         tempfile.NamedTemporaryFile(delete=True) as data_f, \
         tempfile.NamedTemporaryFile(delete=True) as sig_f:
        pub_f.write(pubkey_pem.encode("utf-8"))
        pub_f.flush()
        data_f.write(data)
        data_f.flush()
        sig_f.write(signature)
        sig_f.flush()
        r = subprocess.run(
            ["openssl", "dgst", "-sha256", "-verify", pub_f.name, "-signature", sig_f.name, data_f.name],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=10,
        )
        return r.returncode == 0


class State:
    def __init__(self):
        self.lock = threading.Lock()
        self.reset({})

    def reset(self, cfg):
        self.bucket = cfg.get("bucket", "gcs.put.gd")
        self.public_bucket = cfg.get("publicBucket", True)
        self.versioning = cfg.get("versioning", False)
        self.list_status = cfg.get("listStatus", 200)
        self.bucket_get_status = cfg.get("bucketGetStatus", 403)
        self.pubkey_pem = cfg.get("publicKeyPem", "")
        self.client_email = cfg.get("clientEmail", "synthetic@example-project.iam.gserviceaccount.com")
        self.token = "synthetic-gcs-access-token"
        self.gen_seq = 1700000000000000
        self.objects = {}
        self.noncurrent = {}
        self.resumable = {}
        self.events = []
        self.rules = []

    def next_gen(self):
        self.gen_seq += 1
        return str(self.gen_seq)

    def match_rule(self, call_name):
        for rule in self.rules:
            if rule.get("call") != call_name:
                continue
            rem = rule.get("times", 1)
            if rem <= 0:
                continue
            rule["times"] = rem - 1
            return rule
        return None


STATE = State()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def send_json(self, status, obj, extra_headers=None):
        raw = json.dumps(obj).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=UTF-8")
        self.send_header("Content-Length", str(len(raw)))
        for k, v in (extra_headers or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(raw)

    def send_empty(self, status, extra_headers=None):
        self.send_response(status)
        self.send_header("Content-Length", "0")
        for k, v in (extra_headers or {}).items():
            self.send_header(k, v)
        self.end_headers()

    def read_body(self):
        length = int(self.headers.get("Content-Length", "0"))
        return self.rfile.read(length) if length > 0 else b""

    def check_auth(self):
        if self.headers.get("Authorization", "") != f"Bearer {STATE.token}":
            self.send_json(401, {"error": {"code": 401, "message": "Invalid Credentials",
                                           "errors": [{"reason": "authError"}]}})
            return False
        return True

    def record(self, call, extra=None):
        ev = {"call": call}
        if extra:
            ev.update(extra)
        STATE.events.append(ev)

    def apply_rule(self, call):
        rule = STATE.match_rule(call)
        if not rule:
            return False
        if "status" in rule:
            body = rule.get("body", {"error": {"code": rule["status"], "message": "injected",
                                               "errors": [{"reason": rule.get("reason", "backendError")}]}})
            self.send_json(rule["status"], body, rule.get("headers"))
            return True
        return False

    def make_object_json(self, rec):
        return {
            "kind": "storage#object",
            "bucket": STATE.bucket,
            "name": rec["name"],
            "generation": rec["generation"],
            "metageneration": rec["metageneration"],
            "contentType": rec["contentType"],
            "size": str(len(rec["data"])),
            "md5Hash": base64.b64encode(hashlib.md5(rec["data"]).digest()).decode("ascii"),
            "crc32c": "AAAAAA==",
            "etag": f'"{rec["generation"]}-{rec["metageneration"]}"',
            "storageClass": rec.get("storageClass", "STANDARD"),
            "metadata": rec.get("metadata", {}),
        }

    def commit_object(self, meta, data, q):
        name = meta["name"]
        live = STATE.objects.get(name)
        if "ifGenerationMatch" in q:
            want = q["ifGenerationMatch"][0]
            actual = live["generation"] if live else "0"
            if want != actual:
                return 412, {"error": {"code": 412, "message": "Precondition Failed",
                                       "errors": [{"reason": "conditionNotMet"}]}}
        if "ifMetagenerationMatch" in q:
            want_m = q["ifMetagenerationMatch"][0]
            actual_m = live["metageneration"] if live else "0"
            if want_m != actual_m:
                return 412, {"error": {"code": 412, "message": "Precondition Failed",
                                       "errors": [{"reason": "conditionNotMet"}]}}
        if live and STATE.versioning:
            STATE.noncurrent[(name, live["generation"])] = live
        rec = {
            "name": name,
            "generation": STATE.next_gen(),
            "metageneration": "1",
            "contentType": meta.get("contentType", "application/octet-stream"),
            "storageClass": meta.get("storageClass", "STANDARD"),
            "metadata": meta.get("metadata", {}),
            "data": data,
        }
        STATE.objects[name] = rec
        return 200, self.make_object_json(rec)

    def do_POST(self):
        parsed = urlparse(self.path)
        body = self.read_body()
        with STATE.lock:
            if parsed.path == "/__reset":
                STATE.reset(json.loads(body or b"{}"))
                self.send_json(200, {"ok": True})
                return
            if parsed.path == "/__rules":
                STATE.rules = json.loads(body or b"{}").get("rules", [])
                self.send_json(200, {"ok": True})
                return
            if parsed.path == "/__put_foreign":
                req = json.loads(body or b"{}")
                name = req["name"]
                data = req.get("body", "foreign").encode("utf-8")
                if name in STATE.objects and STATE.versioning:
                    old = STATE.objects[name]
                    STATE.noncurrent[(name, old["generation"])] = old
                rec = {
                    "name": name,
                    "generation": STATE.next_gen(),
                    "metageneration": "1",
                    "contentType": "text/plain",
                    "storageClass": "STANDARD",
                    "metadata": req.get("metadata", {}),
                    "data": data,
                }
                STATE.objects[name] = rec
                self.send_json(200, self.make_object_json(rec))
                return
            if parsed.path == "/token":
                self.record("token")
                form = parse_qs(body.decode("utf-8"))
                assertion = form.get("assertion", [""])[0]
                parts = assertion.split(".")
                if len(parts) != 3:
                    self.send_json(400, {"error": "invalid_grant"})
                    return
                if STATE.pubkey_pem:
                    sig_b64 = parts[2] + "=" * ((4 - len(parts[2]) % 4) % 4)
                    sig = base64.urlsafe_b64decode(sig_b64)
                    if not verify_rs256_openssl(STATE.pubkey_pem, (parts[0] + "." + parts[1]).encode("ascii"), sig):
                        self.send_json(400, {"error": "invalid_grant"})
                        return
                self.send_json(200, {"access_token": STATE.token, "token_type": "Bearer", "expires_in": 3600})
                return

            m = re.match(r"^/upload/storage/v1/b/([^/]+)/o$", parsed.path)
            if m:
                if not self.check_auth():
                    return
                bucket = unquote(m.group(1))
                if bucket != STATE.bucket:
                    self.send_json(404, {"error": {"code": 404, "message": "The specified bucket does not exist.",
                                                   "errors": [{"reason": "notFound"}]}})
                    return
                q = parse_qs(parsed.query)
                utype = q.get("uploadType", [""])[0]
                if utype == "multipart":
                    self.record("upload_multipart")
                    if self.apply_rule("upload_multipart"):
                        return
                    ct = self.headers.get("Content-Type", "")
                    bm = re.search(r"boundary=([^\s;]+)", ct)
                    if not bm:
                        self.send_json(400, {"error": {"code": 400, "message": "Missing boundary"}})
                        return
                    boundary = ("--" + bm.group(1)).encode("ascii")
                    sections = body.split(boundary)
                    if len(sections) < 4:
                        self.send_json(400, {"error": {"code": 400, "message": "Malformed multipart"}})
                        return
                    meta_part = sections[1].split(b"\r\n\r\n", 1)[1].rstrip(b"\r\n")
                    data_part = sections[2].split(b"\r\n\r\n", 1)[1]
                    if data_part.endswith(b"\r\n"):
                        data_part = data_part[:-2]
                    meta = json.loads(meta_part.decode("utf-8"))
                    status, resp = self.commit_object(meta, data_part, q)
                    self.send_json(status, resp)
                    return
                if utype == "resumable":
                    self.record("resumable_start")
                    meta = json.loads(body.decode("utf-8"))
                    sid = f"sess-{STATE.next_gen()}"
                    STATE.resumable[sid] = {"meta": meta, "query": q, "aborted": False}
                    loc = f"http://{self.headers.get('Host')}/upload/storage/v1/b/{quote(bucket, safe='')}/o?uploadType=resumable&upload_id={sid}"
                    self.send_empty(200, {"Location": loc})
                    return
        self.send_json(404, {"error": {"code": 404, "message": "Not Found"}})

    def do_GET(self):
        parsed = urlparse(self.path)
        with STATE.lock:
            if parsed.path == "/__state":
                self.send_json(200, {
                    "events": STATE.events,
                    "objects": {k: self.make_object_json(v) for k, v in STATE.objects.items()},
                    "noncurrent": [f"{k[0]}#{k[1]}" for k in STATE.noncurrent.keys()],
                    "resumable": {k: {"aborted": v["aborted"]} for k, v in STATE.resumable.items()},
                })
                return

            bm = re.match(r"^/storage/v1/b/([^/]+)$", parsed.path)
            if bm:
                if not self.check_auth():
                    return
                self.send_json(STATE.bucket_get_status, {"error": {"code": STATE.bucket_get_status, "message": "Forbidden"}})
                return

            lm = re.match(r"^/storage/v1/b/([^/]+)/o$", parsed.path)
            if lm:
                if not self.check_auth():
                    return
                if unquote(lm.group(1)) != STATE.bucket:
                    self.send_json(404, {"error": {"code": 404, "message": "The specified bucket does not exist.",
                                                   "errors": [{"reason": "notFound"}]}})
                    return
                if STATE.list_status != 200:
                    self.send_json(STATE.list_status, {"error": {"code": STATE.list_status, "message": "list status"}})
                    return
                self.send_json(200, {"kind": "storage#objects", "items": []})
                return

            om = re.match(r"^/storage/v1/b/([^/]+)/o/(.+)$", parsed.path)
            if om:
                if not self.check_auth():
                    return
                self.record("object_get")
                if self.apply_rule("object_get"):
                    return
                if unquote(om.group(1)) != STATE.bucket:
                    self.send_json(404, {"error": {"code": 404, "message": "The specified bucket does not exist.",
                                                   "errors": [{"reason": "notFound"}]}})
                    return
                name = unquote(om.group(2))
                gen = parse_qs(parsed.query).get("generation", [None])[0]
                rec = STATE.objects.get(name)
                if gen is not None:
                    if rec and rec["generation"] == gen:
                        self.send_json(200, self.make_object_json(rec))
                        return
                    nc = STATE.noncurrent.get((name, gen))
                    if nc:
                        self.send_json(200, self.make_object_json(nc))
                        return
                    self.send_json(404, {"error": {"code": 404, "message": "No such object", "errors": [{"reason": "notFound"}]}})
                    return
                if not rec:
                    self.send_json(404, {"error": {"code": 404, "message": "No such object", "errors": [{"reason": "notFound"}]}})
                    return
                self.send_json(200, self.make_object_json(rec))
                return

            dm = re.match(r"^/([^/]+)/(.+)$", parsed.path)
            if dm:
                bucket = unquote(dm.group(1))
                name = unquote(dm.group(2))
                q = parse_qs(parsed.query, keep_blank_values=True)
                has_sig = "X-Goog-Signature" in q
                if bucket != STATE.bucket:
                    self.send_json(404, {"error": "NoSuchBucket"})
                    return
                if has_sig:
                    alg = q.get("X-Goog-Algorithm", [""])[0]
                    cred = q.get("X-Goog-Credential", [""])[0]
                    date = q.get("X-Goog-Date", [""])[0]
                    exp = q.get("X-Goog-Expires", [""])[0]
                    shdr = q.get("X-Goog-SignedHeaders", [""])[0]
                    sig_hex = q.get("X-Goog-Signature", [""])[0]
                    if alg != "GOOG4-RSA-SHA256" or shdr != "host" or not cred.startswith(STATE.client_email + "/"):
                        self.send_json(403, {"error": "SignatureDoesNotMatch"})
                        return
                    scope = cred.split("/", 1)[1]
                    pairs = sorted([
                        ("X-Goog-Algorithm", alg),
                        ("X-Goog-Credential", cred),
                        ("X-Goog-Date", date),
                        ("X-Goog-Expires", exp),
                        ("X-Goog-SignedHeaders", shdr),
                    ])
                    canon_q = "&".join(f"{rfc3986_encode(k)}={rfc3986_encode(v)}" for k, v in pairs)
                    host = self.headers.get("Host", "").lower()
                    canon_req = f"GET\n{parsed.path}\n{canon_q}\nhost:{host}\n\nhost\nUNSIGNED-PAYLOAD"
                    canon_hash = hashlib.sha256(canon_req.encode("utf-8")).hexdigest()
                    sts = f"GOOG4-RSA-SHA256\n{date}\n{scope}\n{canon_hash}"
                    if STATE.pubkey_pem:
                        try:
                            sig_bytes = bytes.fromhex(sig_hex)
                        except ValueError:
                            self.send_json(403, {"error": "SignatureDoesNotMatch"})
                            return
                        if not verify_rs256_openssl(STATE.pubkey_pem, sts.encode("utf-8"), sig_bytes):
                            self.send_json(403, {"error": "SignatureDoesNotMatch"})
                            return
                elif not STATE.public_bucket:
                    self.send_json(403, {"error": "AccessDenied"})
                    return
                rec = STATE.objects.get(name)
                if not rec:
                    self.send_json(404, {"error": "NoSuchKey"})
                    return
                self.send_response(200)
                self.send_header("Content-Type", rec["contentType"])
                self.send_header("Content-Length", str(len(rec["data"])))
                self.end_headers()
                self.wfile.write(rec["data"])
                return
        self.send_json(404, {"error": "NotFound"})

    def do_DELETE(self):
        parsed = urlparse(self.path)
        self.read_body()
        with STATE.lock:
            rm = re.match(r"^/upload/storage/v1/b/([^/]+)/o$", parsed.path)
            sid = parse_qs(parsed.query).get("upload_id", [None])[0]
            if rm and sid:
                if not self.check_auth():
                    return
                if sid in STATE.resumable:
                    STATE.resumable[sid]["aborted"] = True
                self.send_empty(499)
                return

            om = re.match(r"^/storage/v1/b/([^/]+)/o/(.+)$", parsed.path)
            if om:
                if not self.check_auth():
                    return
                if unquote(om.group(1)) != STATE.bucket:
                    self.send_json(404, {"error": {"code": 404, "message": "No such bucket"}})
                    return
                name = unquote(om.group(2))
                q = parse_qs(parsed.query)
                gen = q.get("generation", [None])[0]
                if_gen = q.get("ifGenerationMatch", [None])[0]
                if_meta = q.get("ifMetagenerationMatch", [None])[0]
                live = STATE.objects.get(name)
                if if_gen is not None:
                    actual_gen = live["generation"] if live else "0"
                    if if_gen != actual_gen:
                        self.send_json(412, {"error": {"code": 412, "message": "Precondition Failed",
                                                       "errors": [{"reason": "conditionNotMet"}]}})
                        return
                target = None
                is_live = False
                if gen is not None:
                    if live and live["generation"] == gen:
                        target = live
                        is_live = True
                    elif (name, gen) in STATE.noncurrent:
                        target = STATE.noncurrent[(name, gen)]
                else:
                    target = live
                    is_live = True
                if not target:
                    self.send_json(404, {"error": {"code": 404, "message": "No such object", "errors": [{"reason": "notFound"}]}})
                    return
                if if_meta is not None and target["metageneration"] != if_meta:
                    self.send_json(412, {"error": {"code": 412, "message": "Precondition Failed",
                                                   "errors": [{"reason": "conditionNotMet"}]}})
                    return
                if gen is not None:
                    if is_live:
                        del STATE.objects[name]
                    else:
                        del STATE.noncurrent[(name, gen)]
                else:
                    if STATE.versioning:
                        STATE.noncurrent[(name, live["generation"])] = live
                    del STATE.objects[name]
                self.send_empty(204)
                return
        self.send_json(404, {"error": "NotFound"})


if __name__ == "__main__":
    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    print(server.server_port, flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass

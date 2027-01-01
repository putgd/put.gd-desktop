// Offline SFTP session integration test: verifies upload, collision safety (CREAT|EXCL),
// missing folder / auth refusal / dropped-write partial cleanup, conditional delete,
// credential/target session isolation, and symlink folder re-resolution.
#include "storage/sftp/SftpProvider.h"
#include "fixtures/ChildProcesses.h"
#include "fixtures/FixtureServer.h"
#include "fixtures/Waits.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <atomic>
#include <memory>

using namespace putgd;

namespace {
QJsonObject httpJson(const QString& url, const QByteArray& postBody = {}) {
    QNetworkAccessManager nam;
    QNetworkRequest req{QUrl(url)};
    if (!postBody.isEmpty()) req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    auto* reply = postBody.isEmpty() ? nam.get(req) : nam.post(req, postBody);
    if (!test::waitFor([&] { return reply->isFinished(); }, 30000)) reply->abort();
    const auto body = reply->readAll();
    reply->deleteLater();
    return QJsonDocument::fromJson(body).object();
}
}

class SftpSessionTest final : public QObject {
    Q_OBJECT
    QTemporaryDir dir_;
    QString origPath_;
    QProcess server_;
    int sftpPort_ = 0;
    int sftpPort2_ = 0;
    int ctrlPort_ = 0;
    QString knownHosts_;
    QString plainKey_;
    QString shimModeFile_;

    QString ctrlUrl(const QString& path) const { return QStringLiteral("http://127.0.0.1:%1%2").arg(ctrlPort_).arg(path); }
    QJsonObject serverState() const { return httpJson(ctrlUrl(QStringLiteral("/state"))); }
    void serverCtrl(const QJsonObject& cmd) const { httpJson(ctrlUrl(QStringLiteral("/ctrl")), QJsonDocument(cmd).toJson(QJsonDocument::Compact)); }
    void setShimMode(const QString& mode) const {
        QFile f(shimModeFile_);
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            f.write(QJsonDocument(QJsonObject{{"mode", mode}, {"identityFiles", QJsonArray{plainKey_}}}).toJson(QJsonDocument::Compact));
    }

    Artifact artifact(const QString& name, const QByteArray& bytes) {
        Artifact a;
        a.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        a.path = dir_.filePath(a.id);
        QFile file(a.path);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()) qFatal("synthetic sftp artifact");
        a.name = name;
        a.bytes = bytes.size();
        a.sha256 = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
        return a;
    }

    Destination destination() const {
        auto s = sftp::defaults();
        s["server"] = QStringLiteral("127.0.0.1:%1").arg(sftpPort_);
        s["user"] = QStringLiteral("synth");
        s["folder"] = QStringLiteral("/srv/shots");
        return {"sftp", "sftp-sess", "r1", s, QJsonObject{{"mode", "session"}, {"reference", QJsonValue::Null}}};
    }

    UploadResult upload(SftpProvider& provider, const Destination& d, const Artifact& a) {
        UploadRequest req;
        req.destination = d;
        req.artifact = a;
        req.candidate = a.name;
        req.publicationId = a.id;
        req.condition = QStringLiteral("absent");
        req.cancellation = std::make_shared<std::atomic_bool>(false);
        req.checkpoint = [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); };
        UploadResult out;
        provider.upload(req, [&](UploadResult r) { out = r; });
        return out;
    }

private slots:
    void initTestCase() {
        QVERIFY(dir_.isValid());
        origPath_ = qEnvironmentVariable("PATH");
        const QString serverScript = dir_.filePath(QStringLiteral("sftp_server.py"));
        const QByteArray py =
            "import collections, http.server, json, socket, socketserver, stat, struct, threading\n"
            "lock = threading.Lock()\n"
            "state = {'folder_exists': True, 'extra_dirs': set(), 'symlinks': {}, 'drop_after_writes': 0, 'files': {}, 'pkts': collections.Counter(), 'conns': 0}\n"
            "PKTS = {1:'INIT',3:'OPEN',4:'CLOSE',5:'READ',6:'WRITE',7:'LSTAT',8:'FSTAT',13:'REMOVE',14:'MKDIR',16:'REALPATH',17:'STAT',200:'EXTENDED'}\n"
            "def resolve_path(ps, symlinks, extra_dirs, folder_exists):\n"
            "    if ps == '.': return '/home/synth'\n"
            "    if not ps.startswith('/'): ps = '/home/synth/' + ps\n"
            "    parts = [seg for seg in ps.split('/') if seg and seg != '.']\n"
            "    resolved, idx, hops = [], 0, 0\n"
            "    while idx < len(parts):\n"
            "        seg = parts[idx]\n"
            "        if seg == '..':\n"
            "            if resolved: resolved.pop()\n"
            "            idx += 1\n"
            "            continue\n"
            "        cur = '/' + '/'.join(resolved + [seg])\n"
            "        if cur in symlinks:\n"
            "            hops += 1\n"
            "            if hops > 16: return None\n"
            "            tparts = [t for t in symlinks[cur].split('/') if t and t != '.']\n"
            "            parts = tparts + parts[idx + 1:]\n"
            "            resolved, idx = [], 0\n"
            "            continue\n"
            "        resolved.append(seg)\n"
            "        idx += 1\n"
            "    out = '/' + '/'.join(resolved)\n"
            "    if out == '/srv/shots': return out if folder_exists else None\n"
            "    if out in ('/', '/srv', '/home/synth') or out in extra_dirs: return out\n"
            "    return None\n"
            "def sstr(b): return struct.pack('>I', len(b)) + b\n"
            "def spkt(t, p): return struct.pack('>IB', len(p) + 1, t) + p\n"
            "def sstat(rid, code): return spkt(101, struct.pack('>II', rid, code) + sstr(b'') + sstr(b''))\n"
            "def sattrs(size, is_dir=False): return struct.pack('>IQIIIII', 0x0f, size, 1000, 1000, (stat.S_IFDIR|0o755) if is_dir else (stat.S_IFREG|0o644), 1735500000, 1735500000)\n"
            "def recv_exact(s, n):\n"
            "    buf = bytearray()\n"
            "    while len(buf) < n:\n"
            "        c = s.recv(n - len(buf))\n"
            "        if not c: return None\n"
            "        buf.extend(c)\n"
            "    return bytes(buf)\n"
            "def rstr(b, o):\n"
            "    ln = struct.unpack_from('>I', b, o)[0]\n"
            "    return b[o+4:o+4+ln], o+4+ln\n"
            "def serve_sftp(sock):\n"
            "    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)\n"
            "    handles, hseq, writes_on_conn = {}, 0, 0\n"
            "    try:\n"
            "        while True:\n"
            "            hdr = recv_exact(sock, 4)\n"
            "            if not hdr: break\n"
            "            body = recv_exact(sock, struct.unpack('>I', hdr)[0])\n"
            "            if not body: break\n"
            "            pt = body[0]\n"
            "            pn = PKTS.get(pt, f'T{pt}')\n"
            "            if pt == 1:\n"
            "                with lock: state['pkts'][pn] += 1\n"
            "                sock.sendall(spkt(2, struct.pack('>I', 3) + sstr(b'limits@openssh.com') + sstr(b'1') + sstr(b'fsync@openssh.com') + sstr(b'1')))\n"
            "                continue\n"
            "            rid = struct.unpack_from('>I', body, 1)[0]\n"
            "            off = 5\n"
            "            if pt == 200:\n"
            "                ext, off = rstr(body, off)\n"
            "                en = ext.decode()\n"
            "                with lock: state['pkts'][f'EXT:{en}'] += 1\n"
            "                if en == 'limits@openssh.com':\n"
            "                    sock.sendall(spkt(201, struct.pack('>IQQQQ', rid, 262144, 65536, 65536, 64)))\n"
            "                else:\n"
            "                    sock.sendall(sstat(rid, 0 if en == 'fsync@openssh.com' else 4))\n"
            "            elif pt == 16:\n"
            "                p, _ = rstr(body, off)\n"
            "                ps = p.decode()\n"
            "                with lock:\n"
            "                    state['pkts'][f'REALPATH:{ps}'] += 1\n"
            "                    rp = resolve_path(ps, state['symlinks'], state['extra_dirs'], state['folder_exists'])\n"
            "                if rp is not None:\n"
            "                    rb = rp.encode()\n"
            "                    sock.sendall(spkt(104, struct.pack('>II', rid, 1) + sstr(rb) + sstr(rb) + sattrs(0, True)))\n"
            "                else:\n"
            "                    sock.sendall(sstat(rid, 2))\n"
            "            elif pt in (7, 17):\n"
            "                p, _ = rstr(body, off)\n"
            "                ps = p.decode()\n"
            "                with lock:\n"
            "                    is_dir_probe = ps in ('/', '/srv', '/srv/shots', '/home/synth') or ps in state['extra_dirs']\n"
            "                    is_known_dir = ps in ('/', '/srv', '/home/synth') or (ps == '/srv/shots' and state['folder_exists']) or ps in state['extra_dirs']\n"
            "                    state['pkts'][f'{pn}:{ps}' if is_dir_probe else f'{pn}:file'] += 1\n"
            "                    exists = state['folder_exists']\n"
            "                    rec = state['files'].get(ps) if (exists or not ps.startswith('/srv/shots/')) else None\n"
            "                if is_known_dir:\n"
            "                    sock.sendall(spkt(105, struct.pack('>I', rid) + sattrs(0, True)))\n"
            "                elif rec is not None:\n"
            "                    sock.sendall(spkt(105, struct.pack('>I', rid) + sattrs(len(rec['data']), False)))\n"
            "                else:\n"
            "                    sock.sendall(sstat(rid, 2))\n"
            "            elif pt == 14:\n"
            "                p, _ = rstr(body, off)\n"
            "                ps = p.decode()\n"
            "                with lock:\n"
            "                    state['pkts']['MKDIR'] += 1\n"
            "                    if ps == '/srv/shots': state['folder_exists'] = True\n"
            "                sock.sendall(sstat(rid, 0))\n"
            "            elif pt == 3:\n"
            "                p, off = rstr(body, off)\n"
            "                pflags = struct.unpack_from('>I', body, off)[0]\n"
            "                ps = p.decode()\n"
            "                with lock:\n"
            "                    state['pkts']['OPEN'] += 1\n"
            "                    parent = ps.rsplit('/', 1)[0] or '/'\n"
            "                    parent_ok = (parent == '/srv/shots' and state['folder_exists']) or parent in ('/', '/srv', '/home/synth') or parent in state['extra_dirs']\n"
            "                    if not parent_ok:\n"
            "                        sock.sendall(sstat(rid, 2))\n"
            "                        continue\n"
            "                    if (pflags & 0x20) and ps in state['files']:\n"
            "                        sock.sendall(sstat(rid, 4))\n"
            "                        continue\n"
            "                    if not (pflags & 0x08) and ps not in state['files']:\n"
            "                        sock.sendall(sstat(rid, 2))\n"
            "                        continue\n"
            "                    rec = state['files'].setdefault(ps, {'data': bytearray()})\n"
            "                hseq += 1\n"
            "                h = f'h{hseq}'.encode()\n"
            "                handles[h] = {'path': ps, 'rec': rec}\n"
            "                sock.sendall(spkt(102, struct.pack('>I', rid) + sstr(h)))\n"
            "            elif pt == 5:\n"
            "                h, off = rstr(body, off)\n"
            "                foff = struct.unpack_from('>Q', body, off)[0]\n"
            "                rlen = struct.unpack_from('>I', body, off + 8)[0]\n"
            "                info = handles.get(h)\n"
            "                with lock:\n"
            "                    state['pkts']['READ'] += 1\n"
            "                    if not info: chunk = None\n"
            "                    else:\n"
            "                        buf = info['rec']['data']\n"
            "                        chunk = bytes(buf[foff:foff + rlen]) if foff < len(buf) else b''\n"
            "                if chunk is None: sock.sendall(sstat(rid, 4))\n"
            "                elif not chunk: sock.sendall(sstat(rid, 1))\n"
            "                else: sock.sendall(spkt(103, struct.pack('>I', rid) + sstr(chunk)))\n"
            "            elif pt == 8:\n"
            "                h, _ = rstr(body, off)\n"
            "                with lock: state['pkts']['FSTAT'] += 1\n"
            "                info = handles.get(h)\n"
            "                if not info: sock.sendall(sstat(rid, 4))\n"
            "                else:\n"
            "                    with lock: sz = len(info['rec']['data'])\n"
            "                    sock.sendall(spkt(105, struct.pack('>I', rid) + sattrs(sz, False)))\n"
            "            elif pt == 6:\n"
            "                h, off = rstr(body, off)\n"
            "                foff = struct.unpack_from('>Q', body, off)[0]\n"
            "                data, _ = rstr(body, off + 8)\n"
            "                info = handles.get(h)\n"
            "                with lock:\n"
            "                    state['pkts']['WRITE'] += 1\n"
            "                    drop_at = state['drop_after_writes']\n"
            "                    writes_on_conn += 1\n"
            "                    should_drop = drop_at > 0 and writes_on_conn >= drop_at\n"
            "                    if should_drop: state['drop_after_writes'] = 0\n"
            "                    if info:\n"
            "                        buf = info['rec']['data']\n"
            "                        end = foff + len(data)\n"
            "                        if end > len(buf): buf.extend(b'\\x00' * (end - len(buf)))\n"
            "                        buf[foff:end] = data\n"
            "                if should_drop:\n"
            "                    try: sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))\n"
            "                    except OSError: pass\n"
            "                    sock.close()\n"
            "                    return\n"
            "                sock.sendall(sstat(rid, 0))\n"
            "            elif pt == 4:\n"
            "                h, _ = rstr(body, off)\n"
            "                with lock: state['pkts']['CLOSE'] += 1\n"
            "                handles.pop(h, None)\n"
            "                sock.sendall(sstat(rid, 0))\n"
            "            elif pt == 13:\n"
            "                p, _ = rstr(body, off)\n"
            "                with lock:\n"
            "                    state['pkts']['REMOVE'] += 1\n"
            "                    existed = state['files'].pop(p.decode(), None) is not None\n"
            "                sock.sendall(sstat(rid, 0 if existed else 2))\n"
            "            else:\n"
            "                sock.sendall(sstat(rid, 4))\n"
            "    except OSError:\n"
            "        pass\n"
            "    finally:\n"
            "        try: sock.close()\n"
            "        except OSError: pass\n"
            "sftp_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)\n"
            "sftp_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)\n"
            "sftp_sock.bind(('127.0.0.1', 0))\n"
            "sftp_port = sftp_sock.getsockname()[1]\n"
            "sftp_sock.listen(64)\n"
            "sftp_sock2 = socket.socket(socket.AF_INET, socket.SOCK_STREAM)\n"
            "sftp_sock2.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)\n"
            "sftp_sock2.bind(('127.0.0.1', 0))\n"
            "sftp_port2 = sftp_sock2.getsockname()[1]\n"
            "sftp_sock2.listen(64)\n"
            "def accept_loop(listen_sock):\n"
            "    while True:\n"
            "        try: c, _ = listen_sock.accept()\n"
            "        except OSError: break\n"
            "        with lock: state['conns'] += 1\n"
            "        threading.Thread(target=serve_sftp, args=(c,), daemon=True).start()\n"
            "threading.Thread(target=accept_loop, args=(sftp_sock,), daemon=True).start()\n"
            "threading.Thread(target=accept_loop, args=(sftp_sock2,), daemon=True).start()\n"
            "class CtrlSrv(socketserver.ThreadingMixIn, http.server.HTTPServer):\n"
            "    daemon_threads = True\n"
            "class CtrlHandler(http.server.BaseHTTPRequestHandler):\n"
            "    def log_message(self, *a): pass\n"
            "    def _send(self, code, obj):\n"
            "        b = json.dumps(obj).encode()\n"
            "        self.send_response(code); self.send_header('Content-Length', str(len(b))); self.send_header('Content-Type', 'application/json'); self.end_headers(); self.wfile.write(b)\n"
            "    def do_GET(self):\n"
            "        with lock:\n"
            "            self._send(200, {'pkts': dict(state['pkts']), 'files': {k: bytes(v['data']).decode('utf-8', 'replace') for k, v in state['files'].items()}, 'conns': state['conns'], 'sftp_port2': sftp_port2})\n"
            "    def do_POST(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        body = json.loads(self.rfile.read(n).decode()) if n else {}\n"
            "        with lock:\n"
            "            if body.get('reset'): state['pkts'].clear(); state['conns'] = 0\n"
            "            if body.get('clear_files'): state['files'].clear()\n"
            "            if 'folder_exists' in body: state['folder_exists'] = bool(body['folder_exists'])\n"
            "            if 'extra_dirs' in body: state['extra_dirs'] = set(str(d) for d in body['extra_dirs'])\n"
            "            if 'symlinks' in body: state['symlinks'] = {str(k): str(v) for k, v in body['symlinks'].items()}\n"
            "            if 'drop_after_writes' in body: state['drop_after_writes'] = int(body['drop_after_writes'])\n"
            "            if 'overwrite_file' in body:\n"
            "                spec = body['overwrite_file']\n"
            "                state['files'][spec['path']] = {'data': bytearray(spec['data'].encode())}\n"
            "        self._send(200, {'ok': True})\n"
            "ctrl = CtrlSrv(('127.0.0.1', 0), CtrlHandler)\n"
            "print(f'{sftp_port} {ctrl.server_address[1]}', flush=True)\n"
            "ctrl.serve_forever()\n";
        QFile sf(serverScript);
        QVERIFY(sf.open(QIODevice::WriteOnly));
        QCOMPARE(sf.write(py), py.size());
        sf.close();

        const auto parts = test::startFixtureServer(server_, {serverScript}).split(' ');
        QCOMPARE(parts.size(), 2);
        sftpPort_ = parts[0].toInt();
        ctrlPort_ = parts[1].toInt();
        QVERIFY(sftpPort_ > 0 && ctrlPort_ > 0);
        sftpPort2_ = serverState()["sftp_port2"].toInt();
        QVERIFY(sftpPort2_ > 0 && sftpPort2_ != sftpPort_);

        const QString shimDir = dir_.filePath(QStringLiteral("shim"));
        QVERIFY(QDir().mkpath(shimDir));
        const QString keyBase = shimDir + QStringLiteral("/host_ed25519");
        QProcess kg;
        kg.start(QStringLiteral("ssh-keygen"), {QStringLiteral("-t"), QStringLiteral("ed25519"), QStringLiteral("-N"), QString(), QStringLiteral("-f"), keyBase});
        QVERIFY(kg.waitForFinished(10000) && kg.exitCode() == 0);
        plainKey_ = keyBase;
        QFile pubFile(keyBase + QStringLiteral(".pub"));
        QVERIFY(pubFile.open(QIODevice::ReadOnly));
        const auto pubParts = QString::fromUtf8(pubFile.readAll()).trimmed().split(' ');
        QVERIFY(pubParts.size() >= 2);

        knownHosts_ = dir_.filePath(QStringLiteral("ssh/known_hosts"));
        QVERIFY(QDir().mkpath(dir_.filePath(QStringLiteral("ssh"))));
        QVERIFY(QFile::setPermissions(dir_.filePath(QStringLiteral("ssh")), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QFile kh(knownHosts_);
        QVERIFY(kh.open(QIODevice::WriteOnly));
        kh.write(QStringLiteral("[127.0.0.1]:%1 %2 %3\n").arg(sftpPort_).arg(pubParts[0], pubParts[1]).toUtf8());
        kh.write(QStringLiteral("[127.0.0.1]:%1 %2 %3\n").arg(sftpPort2_).arg(pubParts[0], pubParts[1]).toUtf8());
        kh.close();
        QVERIFY(QFile::setPermissions(knownHosts_, QFileDevice::ReadOwner | QFileDevice::WriteOwner));

        shimModeFile_ = dir_.filePath(QStringLiteral("shim_mode.json"));
        setShimMode(QStringLiteral("normal"));

        const QString sshShim = shimDir + QStringLiteral("/ssh");
        const QByteArray shimPy = QStringLiteral(
            "#!/usr/bin/env python3\n"
            "import json, os, select, socket, sys\n"
            "args = sys.argv[1:]\n"
            "port, user, host = 22, 'synth', '127.0.0.1'\n"
            "is_g = '-G' in args\n"
            "verbose = '-v' in args\n"
            "cli_identities = []\n"
            "i = 0\n"
            "while i < len(args):\n"
            "    if args[i] == '-p' and i + 1 < len(args): port = int(args[i+1]); i += 2; continue\n"
            "    if args[i] == '-l' and i + 1 < len(args): user = args[i+1]; i += 2; continue\n"
            "    if args[i] == '-i' and i + 1 < len(args): cli_identities.append(args[i+1]); i += 2; continue\n"
            "    if args[i] == '--' and i + 1 < len(args): host = args[i+1]; i += 2; continue\n"
            "    i += 1\n"
            "cfg = {'mode': 'normal', 'identityFiles': []}\n"
            "try:\n"
            "    with open('%2', 'r') as f: cfg.update(json.load(f))\n"
            "except OSError: pass\n"
            "if is_g:\n"
            "    print(f'hostname {host}')\n"
            "    print(f'port {port}')\n"
            "    print(f'user {user}')\n"
            "    print('userknownhostsfile %1')\n"
            "    print('globalknownhostsfile none')\n"
            "    print('identityagent none')\n"
            "    print('gssapiauthentication no')\n"
            "    print('hostbasedauthentication no')\n"
            "    print('pkcs11provider none')\n"
            "    for p in (cli_identities if cli_identities else list(cfg.get('identityFiles', []))):\n"
            "        print(f'identityfile {p}')\n"
            "    sys.exit(0)\n"
            "if cfg.get('mode') == 'auth_refuse_all':\n"
            "    sys.stderr.write(f'{user}@{host}: Permission denied (publickey).\\n')\n"
            "    sys.stderr.flush()\n"
            "    sys.exit(255)\n"
            "if verbose:\n"
            "    sys.stderr.write(f'Authenticated to {host} ([127.0.0.1]:{port}) using \"publickey\".\\r\\n')\n"
            "    sys.stderr.flush()\n"
            "s = socket.create_connection((host, port), timeout=10.0)\n"
            "s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)\n"
            "in_fd, out_fd, s_fd = sys.stdin.fileno(), sys.stdout.fileno(), s.fileno()\n"
            "os.set_blocking(in_fd, False); os.set_blocking(s_fd, False)\n"
            "to_sock, to_out, in_eof = bytearray(), bytearray(), False\n"
            "try:\n"
            "    while True:\n"
            "        r, w, _ = select.select([s_fd] + ([] if in_eof else [in_fd]), ([s_fd] if to_sock else []) + ([out_fd] if to_out else []), [], 1.0)\n"
            "        if in_fd in r:\n"
            "            try: d = os.read(in_fd, 65536)\n"
            "            except BlockingIOError: d = None\n"
            "            if d == b'':\n"
            "                in_eof = True\n"
            "                if not to_sock: break\n"
            "            elif d: to_sock.extend(d)\n"
            "        if s_fd in r:\n"
            "            try: d = s.recv(65536)\n"
            "            except BlockingIOError: d = None\n"
            "            if d == b'':\n"
            "                if to_out: os.write(out_fd, to_out)\n"
            "                break\n"
            "            elif d: to_out.extend(d)\n"
            "        if s_fd in w and to_sock:\n"
            "            try: n = s.send(to_sock); del to_sock[:n]\n"
            "            except BlockingIOError: pass\n"
            "            if in_eof and not to_sock: break\n"
            "        if out_fd in w and to_out:\n"
            "            n = os.write(out_fd, to_out); del to_out[:n]\n"
            "except OSError: pass\n"
            "finally: s.close()\n").arg(knownHosts_, shimModeFile_).toUtf8();
        QFile shimFile(sshShim);
        QVERIFY(shimFile.open(QIODevice::WriteOnly));
        QCOMPARE(shimFile.write(shimPy), shimPy.size());
        shimFile.close();
        QVERIFY(QFile::setPermissions(sshShim, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("PATH", (shimDir + QStringLiteral(":") + origPath_).toUtf8());
    }

    void cleanupTestCase() {
        qputenv("PATH", origPath_.toUtf8());
        test::stopFixtureServer(server_);
    }

    void uploadCollisionDeleteAndFailureRecovery() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const auto dest = destination();
        const auto restoreMode = qScopeGuard([this] { setShimMode(QStringLiteral("normal")); });

        {
            SftpProvider provider(store, knownHosts_);
            serverCtrl({{"reset", true}, {"clear_files", true}, {"folder_exists", true}, {"drop_after_writes", 0}});

            // 1. Upload smoke test and collision safety without overwriting.
            const auto a = artifact(QStringLiteral("seq-0.txt"), QByteArray("sftp-seq-0"));
            NameCheck nc;
            provider.checkName(dest, a.name, [&](NameCheck r) { nc = r; });
            QVERIFY2(!nc.error, qPrintable(nc.error.code + ": " + nc.error.message));
            QCOMPARE(nc.status, QString("absent"));
            const auto up = upload(provider, dest, a);
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(up.receipt.concurrencyToken, a.sha256);

            provider.checkName(dest, a.name, [&](NameCheck r) { nc = r; });
            QCOMPARE(nc.status, QString("present"));
            const auto dup = upload(provider, dest, artifact(a.name, "OVERWRITE"));
            QCOMPARE(dup.status, QString("collision"));
            QCOMPARE(serverState()["files"].toObject()["/srv/shots/seq-0.txt"].toString(), QString("sftp-seq-0"));

            // 2. Conditional delete removes own file, refuses externally changed file.
            StatResult st;
            provider.stat(up.receipt, [&](StatResult r) { st = r; });
            QCOMPARE(st.status, QString("own"));
            DeleteRequest delReq;
            delReq.receipt = up.receipt;
            delReq.cancellation = std::make_shared<std::atomic_bool>(false);
            DeleteResult delRes;
            provider.remove(delReq, [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); }, [&](DeleteResult r) { delRes = r; });
            QCOMPARE(delRes.status, QString("removed"));
            QVERIFY(!serverState()["files"].toObject().contains("/srv/shots/seq-0.txt"));

            const auto up2 = upload(provider, dest, artifact(QStringLiteral("owned.txt"), "original"));
            QCOMPARE(up2.status, QString("uploaded"));
            serverCtrl({{"overwrite_file", QJsonObject{{"path", QStringLiteral("/srv/shots/owned.txt")}, {"data", QStringLiteral("replaced")}}}});
            DeleteRequest delChanged;
            delChanged.receipt = up2.receipt;
            delChanged.cancellation = std::make_shared<std::atomic_bool>(false);
            DeleteResult changedRes;
            provider.remove(delChanged, [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); }, [&](DeleteResult r) { changedRes = r; });
            QCOMPARE(changedRes.status, QString("changed"));
            QCOMPARE(serverState()["files"].toObject()["/srv/shots/owned.txt"].toString(), QString("replaced"));

            // 3. Missing folder fails honestly without auto-creating; dropped write removes partial file.
            serverCtrl({{"folder_exists", false}});
            const auto missing = upload(provider, dest, artifact(QStringLiteral("missing.txt"), "nope"));
            QCOMPARE(missing.status, QString("failed"));
            QCOMPARE(missing.error.code, QString("sftp_folder_missing"));
            Error createErr;
            provider.setup(QStringLiteral("createFolder"), dest, {{"name", QStringLiteral("/srv/shots")}, {"path", QStringLiteral("/srv/shots")}}, createErr);
            QVERIFY2(!createErr, qPrintable(createErr.code + ": " + createErr.message));

            serverCtrl({{"drop_after_writes", 2}});
            const auto dropped = upload(provider, dest, artifact(QStringLiteral("dropped.bin"), QByteArray(200 * 1024, 'd')));
            QCOMPARE(dropped.status, QString("failed"));
            QCOMPARE(dropped.error.code, QString("sftp_connection_lost"));
            QVERIFY(!serverState()["files"].toObject().contains("/srv/shots/dropped.bin"));
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 4. Auth refusal fails cleanly.
        setShimMode(QStringLiteral("auth_refuse_all"));
        {
            SftpProvider provider(store, knownHosts_);
            const auto denied = upload(provider, dest, artifact(QStringLiteral("auth-denied.txt"), "nope"));
            QCOMPARE(denied.status, QString("failed"));
            QCOMPARE(denied.error.code, QString("ssh_auth_failed"));
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    void credentialAndTargetIsolation() {
        CredentialStore store;
        Credentials pw1;
        pw1.values = {{sftp::passwordKey(), QStringLiteral("pw-one")}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), pw1);
        const auto d0 = destination();

        setShimMode(QStringLiteral("normal"));
        serverCtrl({{"reset", true}, {"clear_files", true}, {"folder_exists", true}, {"drop_after_writes", 0}});

        {
            SftpProvider provider(store, knownHosts_);

            // Identical destination & credentials reuse 1 warm worker.
            auto up = upload(provider, d0, artifact(QStringLiteral("iso-0a.txt"), "iso-0a"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 1);
            up = upload(provider, d0, artifact(QStringLiteral("iso-0b.txt"), "iso-0b"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 1);

            // Different password, credential generation, user, port, or hostKeyFingerprint each isolate to a new connection.
            Credentials pw2;
            pw2.values = {{sftp::passwordKey(), QStringLiteral("pw-two")}, {sftp::passphraseKey(), QString()}};
            store.setSession(QStringLiteral("sftp-sess"), pw2);
            up = upload(provider, d0, artifact(QStringLiteral("iso-pw.txt"), "iso-pw"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 2);

            store.setSession(QStringLiteral("sftp-sess"), pw2);
            up = upload(provider, d0, artifact(QStringLiteral("iso-gen.txt"), "iso-gen"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 3);

            auto dUser = d0;
            dUser.settings["user"] = QStringLiteral("otheruser");
            up = upload(provider, dUser, artifact(QStringLiteral("iso-user.txt"), "iso-user"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 4);

            auto dPort = d0;
            dPort.settings["server"] = QStringLiteral("127.0.0.1:%1").arg(sftpPort2_);
            up = upload(provider, dPort, artifact(QStringLiteral("iso-port.txt"), "iso-port"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 5);

            auto dFp1 = d0;
            dFp1.settings["hostKeyFingerprint"] = QStringLiteral("ED25519 SHA256:") + QString(43, QLatin1Char('A'));
            up = upload(provider, dFp1, artifact(QStringLiteral("iso-fp1.txt"), "iso-fp1"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 6);

            auto dFp2 = d0;
            dFp2.settings["hostKeyFingerprint"] = QStringLiteral("ED25519 SHA256:") + QString(43, QLatin1Char('B'));
            up = upload(provider, dFp2, artifact(QStringLiteral("iso-fp2.txt"), "iso-fp2"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 7);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    void symlinkFoldersNeverCache() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);

        setShimMode(QStringLiteral("normal"));
        const auto restore = qScopeGuard([this] {
            serverCtrl({{"reset", true}, {"clear_files", true}, {"folder_exists", true},
                        {"extra_dirs", QJsonArray{}}, {"symlinks", QJsonObject{}}});
        });

        serverCtrl({{"reset", true}, {"clear_files", true}, {"folder_exists", true},
                    {"extra_dirs", QJsonArray{QStringLiteral("/srv/dirA"), QStringLiteral("/srv/dirB")}},
                    {"symlinks", QJsonObject{{QStringLiteral("/srv/link"), QStringLiteral("/srv/dirA")}}}});
        {
            SftpProvider provider(store, knownHosts_);
            auto dest = destination();
            dest.settings["folder"] = QStringLiteral("/srv/link");

            const auto up1 = upload(provider, dest, artifact(QStringLiteral("sym-1.txt"), "payload-a"));
            QVERIFY2(up1.status == QLatin1String("uploaded"), qPrintable(up1.error.code + ": " + up1.error.message));
            QCOMPARE(up1.receipt.objectReference["path"].toString(), QStringLiteral("/srv/dirA/sym-1.txt"));

            serverCtrl({{"symlinks", QJsonObject{{QStringLiteral("/srv/link"), QStringLiteral("/srv/dirB")}}}});
            const auto up2 = upload(provider, dest, artifact(QStringLiteral("sym-2.txt"), "payload-b"));
            QVERIFY2(up2.status == QLatin1String("uploaded"), qPrintable(up2.error.code + ": " + up2.error.message));
            QCOMPARE(up2.receipt.objectReference["path"].toString(), QStringLiteral("/srv/dirB/sym-2.txt"));

            const auto files = serverState()["files"].toObject();
            QCOMPARE(files["/srv/dirA/sym-1.txt"].toString(), QStringLiteral("payload-a"));
            QVERIFY(!files.contains(QStringLiteral("/srv/dirB/sym-1.txt")));
            QCOMPARE(files["/srv/dirB/sym-2.txt"].toString(), QStringLiteral("payload-b"));
            QVERIFY(!files.contains(QStringLiteral("/srv/dirA/sym-2.txt")));
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }
};

QTEST_GUILESS_MAIN(SftpSessionTest)
#include "test_sftp_session.moc"

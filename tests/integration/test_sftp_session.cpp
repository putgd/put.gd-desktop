// Offline SFTP session integration test: verifies folder resolution caching, pipelined
// connect/upload RTT reduction, concurrent SFTP upload workers (maximumConcurrentRequests == 4),
// collision safety (CREAT|EXCL), mid-session deleted-folder cache invalidation, and dropped
// connection recovery with clean partial-file removal.
#include "storage/sftp/SftpProvider.h"
#include "fixtures/ChildProcesses.h"
#include "fixtures/FixtureServer.h"
#include "fixtures/Waits.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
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
#include <thread>
#include <vector>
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
    int ctrlPort_ = 0;
    QString knownHosts_;
    QString shimModeFile_;

    QString ctrlUrl(const QString& path) const { return QStringLiteral("http://127.0.0.1:%1%2").arg(ctrlPort_).arg(path); }
    QJsonObject serverState() const { return httpJson(ctrlUrl(QStringLiteral("/state"))); }
    void serverCtrl(const QJsonObject& cmd) const { httpJson(ctrlUrl(QStringLiteral("/ctrl")), QJsonDocument(cmd).toJson(QJsonDocument::Compact)); }
    void setShimMode(const QString& mode) const {
        QFile f(shimModeFile_);
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(mode.toUtf8());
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
            "import collections, http.server, json, socket, socketserver, stat, struct, threading, time\n"
            "lock = threading.Lock()\n"
            "state = {'folder_exists': True, 'drop_after_writes': 0, 'write_delay_s': 0.0, 'limits_mode': 'normal', 'max_conns': 0, 'active_conns': 0, 'refused_conns': 0, 'files': {}, 'pkts': collections.Counter(), 'conns': 0, 'active_writes': 0, 'peak_writes': 0}\n"
            "PKTS = {1:'INIT',3:'OPEN',4:'CLOSE',5:'READ',6:'WRITE',7:'LSTAT',8:'FSTAT',13:'REMOVE',14:'MKDIR',16:'REALPATH',17:'STAT',200:'EXTENDED'}\n"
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
            "                with lock:\n"
            "                    state['pkts'][pn] += 1\n"
            "                    lm = state['limits_mode']\n"
            "                if lm == 'omit':\n"
            "                    sock.sendall(spkt(2, struct.pack('>I', 3) + sstr(b'fsync@openssh.com') + sstr(b'1')))\n"
            "                else:\n"
            "                    sock.sendall(spkt(2, struct.pack('>I', 3) + sstr(b'limits@openssh.com') + sstr(b'1') + sstr(b'fsync@openssh.com') + sstr(b'1')))\n"
            "                continue\n"
            "            rid = struct.unpack_from('>I', body, 1)[0]\n"
            "            off = 5\n"
            "            if pt == 200:\n"
            "                ext, off = rstr(body, off)\n"
            "                en = ext.decode()\n"
            "                with lock:\n"
            "                    state['pkts'][f'EXT:{en}'] += 1\n"
            "                    lm = state['limits_mode']\n"
            "                if en == 'limits@openssh.com':\n"
            "                    if lm == 'unsupported':\n"
            "                        sock.sendall(sstat(rid, 8))\n"
            "                    else:\n"
            "                        sock.sendall(spkt(201, struct.pack('>IQQQQ', rid, 262144, 65536, 65536, 64)))\n"
            "                else:\n"
            "                    sock.sendall(sstat(rid, 0 if en == 'fsync@openssh.com' else 4))\n"
            "            elif pt == 16:\n"
            "                p, _ = rstr(body, off)\n"
            "                ps = p.decode()\n"
            "                with lock:\n"
            "                    state['pkts'][f'REALPATH:{ps}'] += 1\n"
            "                    exists = state['folder_exists']\n"
            "                if ps == '.':\n"
            "                    rb = b'/home/synth'\n"
            "                    sock.sendall(spkt(104, struct.pack('>II', rid, 1) + sstr(rb) + sstr(rb) + sattrs(0, True)))\n"
            "                elif ps.rstrip('/') == '/srv/shots' and exists:\n"
            "                    rb = b'/srv/shots'\n"
            "                    sock.sendall(spkt(104, struct.pack('>II', rid, 1) + sstr(rb) + sstr(rb) + sattrs(0, True)))\n"
            "                else:\n"
            "                    sock.sendall(sstat(rid, 2))\n"
            "            elif pt in (7, 17):\n"
            "                p, _ = rstr(body, off)\n"
            "                ps = p.decode()\n"
            "                with lock:\n"
            "                    state['pkts'][f'{pn}:{ps}' if ps in ('/srv/shots', '/srv', '/home/synth') else f'{pn}:file'] += 1\n"
            "                    exists = state['folder_exists']\n"
            "                    rec = state['files'].get(ps) if exists else None\n"
            "                if ps == '/srv' or ps == '/home/synth' or (ps == '/srv/shots' and exists):\n"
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
            "                    if not state['folder_exists']:\n"
            "                        sock.sendall(sstat(rid, 2))\n"
            "                        continue\n"
            "                    if (pflags & 0x20) and ps in state['files']:\n"
            "                        sock.sendall(sstat(rid, 4))\n"
            "                        continue\n"
            "                    rec = state['files'].setdefault(ps, {'data': bytearray()})\n"
            "                hseq += 1\n"
            "                h = f'h{hseq}'.encode()\n"
            "                handles[h] = {'path': ps, 'rec': rec}\n"
            "                sock.sendall(spkt(102, struct.pack('>I', rid) + sstr(h)))\n"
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
            "                    delay = state['write_delay_s']\n"
            "                    state['active_writes'] += 1\n"
            "                    state['peak_writes'] = max(state['peak_writes'], state['active_writes'])\n"
            "                    drop_at = state['drop_after_writes']\n"
            "                    writes_on_conn += 1\n"
            "                    should_drop = drop_at > 0 and writes_on_conn >= drop_at\n"
            "                    if should_drop: state['drop_after_writes'] = 0\n"
            "                    if info:\n"
            "                        buf = info['rec']['data']\n"
            "                        end = foff + len(data)\n"
            "                        if end > len(buf): buf.extend(b'\\x00' * (end - len(buf)))\n"
            "                        buf[foff:end] = data\n"
            "                if delay > 0: time.sleep(delay)\n"
            "                with lock: state['active_writes'] -= 1\n"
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
            "        with lock: state['active_conns'] = max(0, state['active_conns'] - 1)\n"
            "        try: sock.close()\n"
            "        except OSError: pass\n"
            "sftp_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)\n"
            "sftp_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)\n"
            "sftp_sock.bind(('127.0.0.1', 0))\n"
            "sftp_port = sftp_sock.getsockname()[1]\n"
            "sftp_sock.listen(64)\n"
            "def accept_loop():\n"
            "    while True:\n"
            "        try: c, _ = sftp_sock.accept()\n"
            "        except OSError: break\n"
            "        with lock:\n"
            "            if state['max_conns'] > 0 and state['active_conns'] >= state['max_conns']:\n"
            "                state['refused_conns'] += 1\n"
            "                refused = True\n"
            "            else:\n"
            "                state['conns'] += 1\n"
            "                state['active_conns'] += 1\n"
            "                refused = False\n"
            "        if refused:\n"
            "            try: c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))\n"
            "            except OSError: pass\n"
            "            c.close()\n"
            "            continue\n"
            "        threading.Thread(target=serve_sftp, args=(c,), daemon=True).start()\n"
            "threading.Thread(target=accept_loop, daemon=True).start()\n"
            "class CtrlSrv(socketserver.ThreadingMixIn, http.server.HTTPServer):\n"
            "    daemon_threads = True\n"
            "class CtrlHandler(http.server.BaseHTTPRequestHandler):\n"
            "    def log_message(self, *a): pass\n"
            "    def _send(self, code, obj):\n"
            "        b = json.dumps(obj).encode()\n"
            "        self.send_response(code); self.send_header('Content-Length', str(len(b))); self.send_header('Content-Type', 'application/json'); self.end_headers(); self.wfile.write(b)\n"
            "    def do_GET(self):\n"
            "        with lock:\n"
            "            self._send(200, {'pkts': dict(state['pkts']), 'files': {k: bytes(v['data']).decode('utf-8', 'replace') for k, v in state['files'].items()}, 'conns': state['conns'], 'refused_conns': state['refused_conns'], 'peak_writes': state['peak_writes'], 'folder_exists': state['folder_exists']})\n"
            "    def do_POST(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        body = json.loads(self.rfile.read(n).decode()) if n else {}\n"
            "        with lock:\n"
            "            if body.get('reset'): state['pkts'].clear(); state['peak_writes'] = 0; state['conns'] = 0; state['refused_conns'] = 0\n"
            "            if 'folder_exists' in body: state['folder_exists'] = bool(body['folder_exists'])\n"
            "            if 'drop_after_writes' in body: state['drop_after_writes'] = int(body['drop_after_writes'])\n"
            "            if 'write_delay_s' in body: state['write_delay_s'] = float(body['write_delay_s'])\n"
            "            if 'limits_mode' in body: state['limits_mode'] = str(body['limits_mode'])\n"
            "            if 'max_conns' in body: state['max_conns'] = int(body['max_conns'])\n"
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

        // Generate a real synthetic ed25519 host key for known_hosts verification via ssh-keygen -F.
        const QString shimDir = dir_.filePath(QStringLiteral("shim"));
        QVERIFY(QDir().mkpath(shimDir));
        const QString keyBase = shimDir + QStringLiteral("/host_ed25519");
        QProcess kg;
        kg.start(QStringLiteral("ssh-keygen"), {QStringLiteral("-t"), QStringLiteral("ed25519"), QStringLiteral("-N"), QString(), QStringLiteral("-f"), keyBase});
        QVERIFY(kg.waitForFinished(10000) && kg.exitCode() == 0);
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
        kh.close();
        QVERIFY(QFile::setPermissions(knownHosts_, QFileDevice::ReadOwner | QFileDevice::WriteOwner));

        shimModeFile_ = dir_.filePath(QStringLiteral("shim_mode.txt"));
        setShimMode(QStringLiteral("normal"));

        const QString sshShim = shimDir + QStringLiteral("/ssh");
        const QByteArray shimPy = QStringLiteral(
            "#!/usr/bin/env python3\n"
            "import os, select, socket, subprocess, sys\n"
            "args = sys.argv[1:]\n"
            "port, user, host = 22, 'synth', '127.0.0.1'\n"
            "is_g = '-G' in args\n"
            "i = 0\n"
            "while i < len(args):\n"
            "    if args[i] == '-p' and i + 1 < len(args): port = int(args[i+1]); i += 2; continue\n"
            "    if args[i] == '-l' and i + 1 < len(args): user = args[i+1]; i += 2; continue\n"
            "    if args[i] == '--' and i + 1 < len(args): host = args[i+1]; i += 2; continue\n"
            "    i += 1\n"
            "if is_g:\n"
            "    print(f'hostname {host}')\n"
            "    print(f'port {port}')\n"
            "    print(f'user {user}')\n"
            "    print('userknownhostsfile %1')\n"
            "    print('globalknownhostsfile none')\n"
            "    print('identityagent none')\n"
            "    sys.exit(0)\n"
            "mode = ''\n"
            "try:\n"
            "    with open('%2', 'r') as f: mode = f.read().strip()\n"
            "except OSError: pass\n"
            "if mode == 'touch':\n"
            "    ap = os.environ.get('SSH_ASKPASS', '')\n"
            "    if ap:\n"
            "        env = dict(os.environ)\n"
            "        env['SSH_ASKPASS_PROMPT'] = 'none'\n"
            "        subprocess.run([ap, 'Confirm user presence for key ED25519-SK'], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)\n"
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

    void folderCacheCollisionDeletionDropAndConcurrency() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const auto dest = destination();

        {
            SftpProvider provider(store, knownHosts_);
            QCOMPARE(provider.maximumConcurrentRequests(dest), 4);

            // 1. Sequential 3 files: folder REALPATH+STAT runs only ONCE across all 6 calls (3 checkName + 3 upload).
            serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.0}});
            for (int i = 0; i < 3; ++i) {
                const auto a = artifact(QStringLiteral("seq-%1.txt").arg(i), QByteArray("sftp-seq-") + QByteArray::number(i));
                NameCheck nc;
                provider.checkName(dest, a.name, [&](NameCheck r) { nc = r; });
                QVERIFY2(!nc.error, qPrintable(nc.error.code + ": " + nc.error.message));
                QCOMPARE(nc.status, QString("absent"));
                const auto up = upload(provider, dest, a);
                QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
                QCOMPARE(up.receipt.concurrencyToken, a.sha256);
            }
            auto pkts = serverState()["pkts"].toObject();
            QCOMPARE(pkts["REALPATH:/srv/shots"].toInt(), 1);
            QCOMPARE(pkts["STAT:/srv/shots"].toInt(), 1);
            QCOMPARE(pkts["OPEN"].toInt(), 3);
            QCOMPARE(pkts["FSYNC"].toInt() + pkts["EXT:fsync@openssh.com"].toInt(), 3);
            QCOMPARE(pkts["CLOSE"].toInt(), 3);

            // 2. Collision safety: checkName returns present, direct upload returns collision without overwriting.
            {
                NameCheck nc;
                provider.checkName(dest, QStringLiteral("seq-0.txt"), [&](NameCheck r) { nc = r; });
                QCOMPARE(nc.status, QString("present"));
                const auto dup = upload(provider, dest, artifact(QStringLiteral("seq-0.txt"), "OVERWRITE"));
                QCOMPARE(dup.status, QString("collision"));
                QCOMPARE(serverState()["files"].toObject()["/srv/shots/seq-0.txt"].toString(), QString("sftp-seq-0"));
            }

            // 3. Mid-session deleted folder: OPEN returns ENOENT -> cache invalidates -> sftp_folder_missing (never auto-creates).
            //    Explicit createFolder recreates it, and the next upload succeeds.
            serverCtrl({{"folder_exists", false}});
            {
                const auto missing = upload(provider, dest, artifact(QStringLiteral("missing.txt"), "nope"));
                QCOMPARE(missing.status, QString("failed"));
                QCOMPARE(missing.error.code, QString("sftp_folder_missing"));
            }
            {
                Error createErr;
                provider.setup(QStringLiteral("createFolder"), dest, {{"name", QStringLiteral("/srv/shots")}, {"path", QStringLiteral("/srv/shots")}}, createErr);
                QVERIFY2(!createErr, qPrintable(createErr.code + ": " + createErr.message));
            }
            {
                const auto afterCreate = upload(provider, dest, artifact(QStringLiteral("after-create.txt"), "ok"));
                QVERIFY2(afterCreate.status == QLatin1String("uploaded"), qPrintable(afterCreate.error.code + ": " + afterCreate.error.message));
            }

            // 4. Dropped connection mid-write: fails cleanly, discardFresh removes partial file, next upload recovers cleanly.
            serverCtrl({{"drop_after_writes", 2}});
            {
                const auto big = artifact(QStringLiteral("dropped.bin"), QByteArray(200 * 1024, 'd'));
                const auto dropped = upload(provider, dest, big);
                QCOMPARE(dropped.status, QString("failed"));
                QCOMPARE(dropped.error.code, QString("sftp_connection_lost"));
                // Partial file must have been removed by discardFresh (zero corrupt/partial file left!).
                QVERIFY(!serverState()["files"].toObject().contains("/srv/shots/dropped.bin"));
            }
            {
                const auto recovered = upload(provider, dest, artifact(QStringLiteral("after-drop.txt"), "recovered"));
                QVERIFY2(recovered.status == QLatin1String("uploaded"), qPrintable(recovered.error.code + ": " + recovered.error.message));
            }

            // 5. Concurrent uploads: 4 parallel upload calls run simultaneously across 4 workers and park cleanly.
            serverCtrl({{"reset", true}, {"write_delay_s", 0.08}});
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("par-%1.txt").arg(i), QByteArray("parallel-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) {
                threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            }
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i) {
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            }
            const auto parState = serverState();
            QVERIFY2(parState["peak_writes"].toInt() >= 2, qPrintable(QString::number(parState["peak_writes"].toInt())));
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 4);
        }
        // Destructor retires all 4 pooled workers cleanly.
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    void interactiveAuthStaysSingleWorker() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const auto dest = destination();

        setShimMode(QStringLiteral("touch"));
        const auto restoreMode = qScopeGuard([this] { setShimMode(QStringLiteral("normal")); });
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.05}, {"limits_mode", "normal"}, {"max_conns", 0}});

        {
            SftpProvider provider(store, knownHosts_);
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("touch-%1.txt").arg(i), QByteArray("touch-data-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) {
                threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            }
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i) {
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            }
            const auto st = serverState();
            // Interactive FIDO touch serialized the first connect and capped concurrency at 1:
            // all 4 concurrent uploads reused the single SSH connection (zero extra prompts!).
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(st["peak_writes"].toInt(), 1);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    void refusedExtraConnectionFallsBackToExistingWorker() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const auto dest = destination();

        setShimMode(QStringLiteral("normal"));
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.25}, {"limits_mode", "normal"}, {"max_conns", 1}});
        const auto restoreCap = qScopeGuard([this] { serverCtrl({{"max_conns", 0}, {"write_delay_s", 0.0}}); });

        {
            SftpProvider provider(store, knownHosts_);
            // First burst: initial connect succeeds (non-interactive), extra concurrent workers
            // are refused by server max_conns=1 -> provider lowers cap to 1 and falls back cleanly
            // to reusing the existing warm worker so all 4 uploads succeed.
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("cap1-%1.txt").arg(i), QByteArray("cap1-data-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) {
                threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            }
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i) {
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            }
            const auto firstBurst = serverState();
            QCOMPARE(firstBurst["conns"].toInt(), 1);
            QVERIFY2(firstBurst["refused_conns"].toInt() >= 1, qPrintable(QString::number(firstBurst["refused_conns"].toInt())));
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);

            // Second burst: cap stays at 1, so zero additional connection refusals occur!
            const int refusedBefore = firstBurst["refused_conns"].toInt();
            serverCtrl({{"write_delay_s", 0.05}});
            std::vector<std::thread> threads2;
            std::vector<UploadResult> results2(3);
            std::vector<Artifact> arts2;
            for (int i = 0; i < 3; ++i) arts2.push_back(artifact(QStringLiteral("cap2-%1.txt").arg(i), QByteArray("cap2-data-") + QByteArray::number(i)));
            for (int i = 0; i < 3; ++i) {
                threads2.emplace_back([&, i] { results2[i] = upload(provider, dest, arts2[i]); });
            }
            for (auto& t : threads2) t.join();
            for (int i = 0; i < 3; ++i) {
                QVERIFY2(results2[i].status == QLatin1String("uploaded"), qPrintable(results2[i].error.code + ": " + results2[i].error.message));
            }
            const auto secondBurst = serverState();
            QCOMPARE(secondBurst["conns"].toInt(), 1);
            QCOMPARE(secondBurst["refused_conns"].toInt(), refusedBefore);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    void pipelinedHandshakeHandlesMissingOrUnsupportedLimits() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const auto dest = destination();

        setShimMode(QStringLiteral("normal"));
        const auto restoreLimits = qScopeGuard([this] { serverCtrl({{"limits_mode", "normal"}, {"max_conns", 0}, {"write_delay_s", 0.0}}); });

        // 1. Server omits limits@openssh.com from VERSION completely.
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.0}, {"limits_mode", "omit"}, {"max_conns", 0}});
        {
            SftpProvider provider(store, knownHosts_);
            const auto up = upload(provider, dest, artifact(QStringLiteral("no-limits.txt"), "omit-limits-ok"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            const auto pkts = serverState()["pkts"].toObject();
            QCOMPARE(pkts["EXT:limits@openssh.com"].toInt(), 0);
            QCOMPARE(pkts["REALPATH:."].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 2. Server advertises limits@openssh.com in VERSION but replies SSH_FX_OP_UNSUPPORTED (8).
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.0}, {"limits_mode", "unsupported"}, {"max_conns", 0}});
        {
            SftpProvider provider(store, knownHosts_);
            const auto up = upload(provider, dest, artifact(QStringLiteral("unsupported-limits.txt"), "unsupported-limits-ok"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            const auto pkts = serverState()["pkts"].toObject();
            QCOMPARE(pkts["EXT:limits@openssh.com"].toInt(), 1);
            QCOMPARE(pkts["REALPATH:."].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }
};
QTEST_GUILESS_MAIN(SftpSessionTest)
#include "test_sftp_session.moc"

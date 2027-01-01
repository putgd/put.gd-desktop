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
#include <QElapsedTimer>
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
#include <QtEndian>
#include <atomic>
#include <cstring>
#include <memory>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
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
    int sftpPort2_ = 0;
    int ctrlPort_ = 0;
    QString knownHosts_;
    QString plainKey_;
    QString encKey_;
    QString skKey_;
    QString agentSock_;
    int agentFd_ = -1;
    QString shimModeFile_;
    QString shimLogFile_;
    QString authLockFile_;
    QString authRefusedFile_;

    QString ctrlUrl(const QString& path) const { return QStringLiteral("http://127.0.0.1:%1%2").arg(ctrlPort_).arg(path); }
    QJsonObject serverState() const { return httpJson(ctrlUrl(QStringLiteral("/state"))); }
    void serverCtrl(const QJsonObject& cmd) const { httpJson(ctrlUrl(QStringLiteral("/ctrl")), QJsonDocument(cmd).toJson(QJsonDocument::Compact)); }
    void setShimConfig(const QJsonObject& cfg) const {
        QFile f(shimModeFile_);
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(QJsonDocument(cfg).toJson(QJsonDocument::Compact));
    }
    void setShimMode(const QString& mode) const {
        setShimConfig({{"mode", mode}, {"identityAgent", QStringLiteral("none")}, {"identityFiles", QJsonArray{plainKey_}}});
    }
    void clearShimLog() const { QFile::remove(shimLogFile_); }
    QList<QJsonObject> readShimLog() const {
        QList<QJsonObject> entries;
        QFile f(shimLogFile_);
        if (!f.open(QIODevice::ReadOnly)) return entries;
        for (const auto& line : f.readAll().split('\n')) {
            if (line.trimmed().isEmpty()) continue;
            entries.append(QJsonDocument::fromJson(line).object());
        }
        return entries;
    }
    int authRefusedCount() const {
        QFile f(authRefusedFile_);
        if (!f.open(QIODevice::ReadOnly)) return 0;
        return int(f.readAll().count('\n'));
    }
    void clearAuthRefused() const { QFile::remove(authRefusedFile_); }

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

    UploadResult upload(SftpProvider& provider, const Destination& d, const Artifact& a,
                        std::shared_ptr<std::atomic_bool> cancellation = {}) {
        UploadRequest req;
        req.destination = d;
        req.artifact = a;
        req.candidate = a.name;
        req.publicationId = a.id;
        req.condition = QStringLiteral("absent");
        req.cancellation = cancellation ? std::move(cancellation) : std::make_shared<std::atomic_bool>(false);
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
            "import collections, http.server, json, select, socket, socketserver, stat, struct, threading, time\n"
            "lock = threading.Lock()\n"
            "live_socks = set()\n"
            "silent_socks = set()\n"  // open, but nothing they ask is answered any more
            "state = {'folder_exists': True, 'extra_dirs': set(), 'symlinks': {}, 'drop_after_writes': 0, 'write_delay_s': 0.0, 'write_together': 0, 'owner_delay_s': 0.0, 'lstat_delay_s': 0.0, 'drop_lstats': 0, 'limits_mode': 'normal', 'max_conns': 0, 'active_conns': 0, 'refused_conns': 0, 'files': {}, 'pkts': collections.Counter(), 'conns': 0, 'active_writes': 0, 'peak_writes': 0, 'active_lstats': 0, 'peak_lstats': 0}\n"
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
            "    with lock: live_socks.add(sock)\n"
            "    try:\n"
            "        while True:\n"
            "            hdr = recv_exact(sock, 4)\n"
            "            if not hdr: break\n"
            "            body = recv_exact(sock, struct.unpack('>I', hdr)[0])\n"
            "            if not body: break\n"
            "            if sock in silent_socks: continue\n"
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
            "                    is_file_lstat = pt == 7 and not is_dir_probe\n"
            "                    state['pkts'][f'{pn}:{ps}' if is_dir_probe else f'{pn}:file'] += 1\n"
            "                    exists = state['folder_exists']\n"
            "                    rec = state['files'].get(ps) if (exists or not ps.startswith('/srv/shots/')) else None\n"
            "                    lstat_delay = state['lstat_delay_s'] if is_file_lstat else 0.0\n"
            "                    should_drop = False\n"
            "                    if is_file_lstat:\n"
            "                        state['active_lstats'] += 1\n"
            "                        state['peak_lstats'] = max(state['peak_lstats'], state['active_lstats'])\n"
            "                        if state['drop_lstats'] > 0:\n"
            "                            state['drop_lstats'] -= 1\n"
            "                            should_drop = True\n"
            "                if lstat_delay > 0: time.sleep(lstat_delay)\n"
            "                if is_file_lstat:\n"
            "                    with lock: state['active_lstats'] -= 1\n"
            "                if should_drop:\n"
            "                    try: sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))\n"
            "                    except OSError: pass\n"
            "                    sock.close()\n"
            "                    return\n"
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
            "                with lock: state['pkts']['FSTAT'] += 1; owner_delay, state['owner_delay_s'] = state['owner_delay_s'], 0.0\n"
            "                if owner_delay > 0: select.select([sock], [], [], owner_delay)\n"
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
            "                give_up = time.monotonic() + 10\n"
            "                while state['peak_writes'] < state['write_together'] and time.monotonic() < give_up: time.sleep(0.01)\n"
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
            "        with lock:\n"
            "            live_socks.discard(sock)\n"
            "            state['active_conns'] = max(0, state['active_conns'] - 1)\n"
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
            "            self._send(200, {'pkts': dict(state['pkts']), 'files': {k: bytes(v['data']).decode('utf-8', 'replace') for k, v in state['files'].items()}, 'conns': state['conns'], 'active_conns': state['active_conns'], 'refused_conns': state['refused_conns'], 'active_writes': state['active_writes'], 'peak_writes': state['peak_writes'], 'active_lstats': state['active_lstats'], 'peak_lstats': state['peak_lstats'], 'folder_exists': state['folder_exists'], 'sftp_port2': sftp_port2})\n"
            "    def do_POST(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        body = json.loads(self.rfile.read(n).decode()) if n else {}\n"
            "        close_socks = []\n"
            "        with lock:\n"
            "            if body.get('reset'): state['pkts'].clear(); state['write_together'] = 0; state['peak_writes'] = 0; state['peak_lstats'] = 0; state['conns'] = 0; state['refused_conns'] = 0\n"
            "            if body.get('clear_files'): state['files'].clear()\n"
            "            if 'folder_exists' in body: state['folder_exists'] = bool(body['folder_exists'])\n"
            "            if 'extra_dirs' in body: state['extra_dirs'] = set(str(d) for d in body['extra_dirs'])\n"
            "            if 'symlinks' in body: state['symlinks'] = {str(k): str(v) for k, v in body['symlinks'].items()}\n"
            "            if 'drop_after_writes' in body: state['drop_after_writes'] = int(body['drop_after_writes'])\n"
            "            if 'write_delay_s' in body: state['write_delay_s'] = float(body['write_delay_s'])\n"
            "            if 'write_together' in body: state['write_together'] = int(body['write_together'])\n"
            "            if 'owner_delay_s' in body: state['owner_delay_s'] = float(body['owner_delay_s'])\n"
            "            if body.get('silence_all'): silent_socks.update(live_socks)\n"
            "            if 'lstat_delay_s' in body: state['lstat_delay_s'] = float(body['lstat_delay_s'])\n"
            "            if 'drop_lstats' in body: state['drop_lstats'] = int(body['drop_lstats'])\n"
            "            if 'limits_mode' in body: state['limits_mode'] = str(body['limits_mode'])\n"
            "            if 'max_conns' in body: state['max_conns'] = int(body['max_conns'])\n"
            "            if body.get('close_all'): close_socks = list(live_socks)\n"
            "        for cs in close_socks:\n"
            "            try: cs.shutdown(socket.SHUT_RDWR)\n"
            "            except OSError: pass\n"
            "            try: cs.close()\n"
            "            except OSError: pass\n"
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

        // Generate real synthetic ed25519 keys (plain + passphrase-encrypted) and a synthetic
        // FIDO sk-ssh-ed25519 key file plus a real listening Unix socket for agent tests.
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

        encKey_ = shimDir + QStringLiteral("/client_enc_ed25519");
        QProcess kgEnc;
        kgEnc.start(QStringLiteral("ssh-keygen"), {QStringLiteral("-t"), QStringLiteral("ed25519"), QStringLiteral("-N"), QStringLiteral("synth-pp"), QStringLiteral("-f"), encKey_});
        QVERIFY(kgEnc.waitForFinished(10000) && kgEnc.exitCode() == 0);

        skKey_ = shimDir + QStringLiteral("/client_sk_ed25519");
        {
            auto u32 = [](quint32 v) { QByteArray out(4, '\0'); qToBigEndian(v, out.data()); return out; };
            auto sshStr = [&](const QByteArray& s) { return u32(quint32(s.size())) + s; };
            QByteArray blob("openssh-key-v1", 15);
            blob += sshStr("none") + sshStr("none") + sshStr({}) + u32(1) +
                    sshStr(sshStr("sk-ssh-ed25519@openssh.com") + sshStr("pubdata")) + sshStr("priv");
            const QByteArray begin = QByteArray("-----BEGIN OPENSSH ") + "PRIVATE " + "KEY-----\n";
            const QByteArray end = QByteArray("\n-----END OPENSSH ") + "PRIVATE " + "KEY-----\n";
            QFile skFile(skKey_);
            QVERIFY(skFile.open(QIODevice::WriteOnly));
            const QByteArray content = begin + blob.toBase64() + end;
            QCOMPARE(skFile.write(content), content.size());
            skFile.close();
            QVERIFY(QFile::setPermissions(skKey_, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        }

        agentSock_ = dir_.filePath(QStringLiteral("agent.sock"));
        {
            const auto encoded = QFile::encodeName(agentSock_);
            sockaddr_un addr{};
            QVERIFY(size_t(encoded.size()) < sizeof(addr.sun_path));
            agentFd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            QVERIFY(agentFd_ >= 0);
            addr.sun_family = AF_UNIX;
            std::memcpy(addr.sun_path, encoded.constData(), size_t(encoded.size()));
            QVERIFY(::bind(agentFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
            QVERIFY(::listen(agentFd_, 4) == 0);
        }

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
        shimLogFile_ = dir_.filePath(QStringLiteral("shim_invocations.jsonl"));
        authLockFile_ = dir_.filePath(QStringLiteral("auth_confirm.lock"));
        authRefusedFile_ = dir_.filePath(QStringLiteral("auth_refused.count"));
        setShimMode(QStringLiteral("normal"));

        const QString sshShim = shimDir + QStringLiteral("/ssh");
        const QByteArray shimPy = QStringLiteral(
            "#!/usr/bin/env python3\n"
            "import fcntl, json, os, select, socket, subprocess, sys\n"
            "args = sys.argv[1:]\n"
            "port, user, host = 22, 'synth', '127.0.0.1'\n"
            "is_g = '-G' in args\n"
            "verbose = '-v' in args\n"
            "cli_identities = []\n"
            "cli_opts = []\n"
            "i = 0\n"
            "while i < len(args):\n"
            "    if args[i] == '-p' and i + 1 < len(args): port = int(args[i+1]); i += 2; continue\n"
            "    if args[i] == '-l' and i + 1 < len(args): user = args[i+1]; i += 2; continue\n"
            "    if args[i] == '-i' and i + 1 < len(args): cli_identities.append(args[i+1]); i += 2; continue\n"
            "    if args[i] == '-o' and i + 1 < len(args): cli_opts.append(args[i+1]); i += 2; continue\n"
            "    if args[i] == '--' and i + 1 < len(args): host = args[i+1]; i += 2; continue\n"
            "    i += 1\n"
            "cfg = {'mode': 'normal', 'identityAgent': 'none', 'identityFiles': [], 'gssapi': 'yes', 'hostbased': 'no', 'pkcs11': 'none'}\n"
            "try:\n"
            "    with open('%2', 'r') as f: cfg.update(json.load(f))\n"
            "except OSError: pass\n"
            "if is_g:\n"
            "    print(f'hostname {host}')\n"
            "    print(f'port {port}')\n"
            "    print(f'user {user}')\n"
            "    print('userknownhostsfile %1')\n"
            "    print('globalknownhostsfile none')\n"
            "    print('identityagent ' + str(cfg.get('identityAgent', 'none')))\n"
            "    print('gssapiauthentication ' + str(cfg.get('gssapi', 'yes')))\n"
            "    print('hostbasedauthentication ' + str(cfg.get('hostbased', 'no')))\n"
            "    print('pkcs11provider ' + str(cfg.get('pkcs11', 'none')))\n"
            "    ids = cli_identities if cli_identities else list(cfg.get('identityFiles', []))\n"
            "    for p in ids:\n"
            "        print(f'identityfile {p}')\n"
            "    if cfg.get('proxyJump'):\n"
            "        print('proxyjump ' + str(cfg['proxyJump']))\n"
            "    sys.exit(0)\n"
            "with open('%5', 'a') as lf:\n"
            "    lf.write(json.dumps({'args': args, 'opts': cli_opts, 'hasAuthSock': bool(os.environ.get('SSH_AUTH_SOCK'))}) + '\\n')\n"
            "mode = str(cfg.get('mode', 'normal'))\n"
            "auth_lock_fd = None\n"
            "if mode == 'auth_refuse_all':\n"
            "    sys.stderr.write(f'{user}@{host}: Permission denied (publickey).\\n')\n"
            "    sys.stderr.flush()\n"
            "    sys.exit(255)\n"
            "if mode == 'auth_refuse_extra':\n"
            "    auth_lock_fd = open('%3', 'a+')\n"
            "    try:\n"
            "        fcntl.flock(auth_lock_fd.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)\n"
            "    except BlockingIOError:\n"
            "        with open('%4', 'a') as rf: rf.write('1\\n')\n"
            "        sys.stderr.write(f'{user}@{host}: Permission denied (publickey).\\n')\n"
            "        sys.stderr.flush()\n"
            "        sys.exit(255)\n"
            "if cfg.get('requirePubkey') and ('PubkeyAuthentication=no' in cli_opts or 'IdentityAgent=none' in cli_opts):\n"
            "    sys.stderr.write(f'{user}@{host}: Permission denied (publickey).\\n')\n"
            "    sys.stderr.flush()\n"
            "    sys.exit(255)\n"
            "if mode == 'touch':\n"
            "    ap = os.environ.get('SSH_ASKPASS', '')\n"
            "    if ap:\n"
            "        env = dict(os.environ)\n"
            "        env['SSH_ASKPASS_PROMPT'] = 'none'\n"
            "        subprocess.run([ap, 'Confirm user presence for key ED25519-SK'], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)\n"
            "if cfg.get('askPassword'):\n"
            "    ap = os.environ.get('SSH_ASKPASS', '')\n"
            "    res = subprocess.run([ap, f\"{user}@{host}'s password: \"], env=dict(os.environ), capture_output=True) if ap else None\n"
            "    got = res.stdout.decode('utf-8', 'replace').rstrip('\\r\\n') if res and res.returncode == 0 else ''\n"
            "    if got != str(cfg.get('expectedPassword', '')):\n"
            "        sys.stderr.write(f'{user}@{host}: Permission denied (password).\\n')\n"
            "        sys.stderr.flush()\n"
            "        sys.exit(255)\n"
            "if cfg.get('askPassphraseKey'):\n"
            "    ap = os.environ.get('SSH_ASKPASS', '')\n"
            "    kp = str(cfg['askPassphraseKey']).encode('utf-8')[:100].decode('utf-8', 'ignore')\n"
            "    res = subprocess.run([ap, f\"Enter passphrase for key '{kp}': \"], env=dict(os.environ), capture_output=True) if ap else None\n"
            "    got = res.stdout.decode('utf-8', 'replace').rstrip('\\r\\n') if res and res.returncode == 0 else ''\n"
            "    if got != str(cfg.get('expectedPassphrase', '')):\n"
            "        sys.stderr.write(f'{user}@{host}: Permission denied (publickey).\\n')\n"
            "        sys.stderr.flush()\n"
            "        sys.exit(255)\n"
            "if verbose:\n"
            "    if cfg.get('partialAuth'):\n"
            "        sys.stderr.write('Authenticated using \"publickey\" with partial success.\\r\\n')\n"
            "    auth_method = cfg.get('authMethod')\n"
            "    if cfg.get('acceptedKey') and 'IdentityAgent=none' not in cli_opts:\n"
            "        sys.stderr.write('debug1: Server accepts key: ' + str(cfg['acceptedKey']) + '\\r\\n')\n"
            "    if auth_method != 'omit':\n"
            "        if not auth_method:\n"
            "            auth_method = 'password' if cfg.get('askPassword') else 'publickey'\n"
            "        sys.stderr.write(f'Authenticated to {host} ([127.0.0.1]:{port}) using \"{auth_method}\".\\r\\n')\n"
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
            "                select.select([], [], [], float(cfg.get('endsLate', 0)))\n"
            "                break\n"
            "            elif d: to_out.extend(d)\n"
            "        if s_fd in w and to_sock:\n"
            "            try: n = s.send(to_sock); del to_sock[:n]\n"
            "            except BlockingIOError: pass\n"
            "            if in_eof and not to_sock: break\n"
            "        if out_fd in w and to_out:\n"
            "            n = os.write(out_fd, to_out); del to_out[:n]\n"
            "except OSError: pass\n"
            "finally: s.close()\n").arg(knownHosts_, shimModeFile_, authLockFile_, authRefusedFile_, shimLogFile_).toUtf8();
        QFile shimFile(sshShim);
        QVERIFY(shimFile.open(QIODevice::WriteOnly));
        QCOMPARE(shimFile.write(shimPy), shimPy.size());
        shimFile.close();
        QVERIFY(QFile::setPermissions(sshShim, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("PATH", (shimDir + QStringLiteral(":") + origPath_).toUtf8());
    }

    void cleanupTestCase() {
        if (agentFd_ >= 0) { ::close(agentFd_); agentFd_ = -1; }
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
            // Each write is answered once four are under way, or after 10 seconds when they don't overlap.
            serverCtrl({{"reset", true}, {"write_together", 4}});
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

    void authRefusalOnExtraWorkerFallsBackToWarmWorker() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const auto dest = destination();

        clearAuthRefused();
        setShimMode(QStringLiteral("auth_refuse_extra"));
        const auto restoreMode = qScopeGuard([this] {
            setShimMode(QStringLiteral("normal"));
            serverCtrl({{"write_delay_s", 0.0}, {"max_conns", 0}});
        });
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.25}, {"limits_mode", "normal"}, {"max_conns", 0}});

        {
            SftpProvider provider(store, knownHosts_);
            // First burst: worker #1 signs in cleanly (simulating an agent-held FIDO or
            // `ssh-add -c` confirm key); extra concurrent workers get `ssh_auth_failed`
            // ("Permission denied (publickey).") -> provider lowers maxConcurrent to 1 and
            // falls back cleanly to the warm worker so every batch item succeeds.
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("authfb1-%1.txt").arg(i), QByteArray("authfb1-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) {
                threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            }
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i) {
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            }
            const auto firstBurst = serverState();
            QCOMPARE(firstBurst["conns"].toInt(), 1);
            QCOMPARE(firstBurst["pkts"].toObject()["OPEN"].toInt(), 4);
            const int refusedBefore = authRefusedCount();
            QVERIFY2(refusedBefore >= 1, qPrintable(QString::number(refusedBefore)));
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);

            // Second burst: cap stays at 1, so zero extra auth refusals happen.
            serverCtrl({{"write_delay_s", 0.05}});
            std::vector<std::thread> threads2;
            std::vector<UploadResult> results2(3);
            std::vector<Artifact> arts2;
            for (int i = 0; i < 3; ++i) arts2.push_back(artifact(QStringLiteral("authfb2-%1.txt").arg(i), QByteArray("authfb2-") + QByteArray::number(i)));
            for (int i = 0; i < 3; ++i) {
                threads2.emplace_back([&, i] { results2[i] = upload(provider, dest, arts2[i]); });
            }
            for (auto& t : threads2) t.join();
            for (int i = 0; i < 3; ++i) {
                QVERIFY2(results2[i].status == QLatin1String("uploaded"), qPrintable(results2[i].error.code + ": " + results2[i].error.message));
            }
            QCOMPARE(serverState()["conns"].toInt(), 1);
            QCOMPARE(authRefusedCount(), refusedBefore);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // When no sibling is warm or active, `ssh_auth_failed` must fail cleanly without fallback.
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
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.0}, {"limits_mode", "normal"}, {"max_conns", 0}});

        {
            SftpProvider provider(store, knownHosts_);

            // Baseline: two uploads with identical destination & credentials reuse 1 warm worker.
            auto up = upload(provider, d0, artifact(QStringLiteral("iso-0a.txt"), "iso-0a"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 1);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);

            up = upload(provider, d0, artifact(QStringLiteral("iso-0b.txt"), "iso-0b"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 1);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);

            // Different password -> separate worker & SSH connection.
            Credentials pw2;
            pw2.values = {{sftp::passwordKey(), QStringLiteral("pw-two")}, {sftp::passphraseKey(), QString()}};
            store.setSession(QStringLiteral("sftp-sess"), pw2);
            up = upload(provider, d0, artifact(QStringLiteral("iso-pw.txt"), "iso-pw"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 2);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 2);

            // Different credential generation (same password text, new store generation) -> separate worker.
            store.setSession(QStringLiteral("sftp-sess"), pw2);
            up = upload(provider, d0, artifact(QStringLiteral("iso-gen.txt"), "iso-gen"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 3);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 3);

            // Different username -> separate worker & SSH connection.
            auto dUser = d0;
            dUser.settings["user"] = QStringLiteral("otheruser");
            up = upload(provider, dUser, artifact(QStringLiteral("iso-user.txt"), "iso-user"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 4);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 4);

            // Different port -> separate worker & SSH connection.
            auto dPort = d0;
            dPort.settings["server"] = QStringLiteral("127.0.0.1:%1").arg(sftpPort2_);
            up = upload(provider, dPort, artifact(QStringLiteral("iso-port.txt"), "iso-port"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 5);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 5);

            // Different hostKeyFingerprint -> separate worker & SSH connection.
            auto dFp1 = d0;
            dFp1.settings["hostKeyFingerprint"] = QStringLiteral("ED25519 SHA256:") + QString(43, QLatin1Char('A'));
            up = upload(provider, dFp1, artifact(QStringLiteral("iso-fp1.txt"), "iso-fp1"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 6);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 6);

            auto dFp2 = d0;
            dFp2.settings["hostKeyFingerprint"] = QStringLiteral("ED25519 SHA256:") + QString(43, QLatin1Char('B'));
            up = upload(provider, dFp2, artifact(QStringLiteral("iso-fp2.txt"), "iso-fp2"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 7);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 7);

            // Original destination at its current generation still reuses its own warm worker.
            up = upload(provider, d0, artifact(QStringLiteral("iso-reuse.txt"), "iso-reuse"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 7);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 7);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    void testDestinationProbesFolderLive() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const auto dest = destination();

        setShimMode(QStringLiteral("normal"));
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.0}, {"limits_mode", "normal"}, {"max_conns", 0}});
        const auto restoreFolder = qScopeGuard([this] { serverCtrl({{"folder_exists", true}}); });

        {
            SftpProvider provider(store, knownHosts_);
            // Upload caches /srv/shots on the warm worker.
            const auto up = upload(provider, dest, artifact(QStringLiteral("pre-test.txt"), "cached-folder"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(serverState()["pkts"].toObject()["REALPATH:/srv/shots"].toInt(), 1);

            // Delete the folder on the server, then call testDestination: it must probe live
            // (bypassing the cached folder path) and report sftp_folder_missing.
            serverCtrl({{"folder_exists", false}});
            QJsonObject out;
            Error err;
            auto checkpoint = [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); };
            provider.testDestination(dest, checkpoint, [&](QJsonObject r, Error e) { out = r; err = e; });
            QCOMPARE(err.code, QString("sftp_folder_missing"));
            QCOMPARE(out["createFolder"].toString(), QString("/srv/shots"));
            bool sawFailedFolderStep = false;
            for (const auto& stepVal : out["steps"].toArray()) {
                const auto s = stepVal.toObject();
                if (s["step"].toString() == QLatin1String("folder") && s["status"].toString() == QLatin1String("failed")) sawFailedFolderStep = true;
            }
            QVERIFY(sawFailedFolderStep);
            QCOMPARE(serverState()["pkts"].toObject()["REALPATH:/srv/shots"].toInt(), 2);

            // Restore the folder and verify testDestination passes end-to-end (including read-back & cleanup).
            serverCtrl({{"folder_exists", true}});
            QJsonObject out2;
            Error err2;
            provider.testDestination(dest, checkpoint, [&](QJsonObject r, Error e) { out2 = r; err2 = e; });
            QVERIFY2(!err2, qPrintable(err2.code + ": " + err2.message));
            bool folderPassed = false, uploadPassed = false, cleanupPassed = false;
            for (const auto& stepVal : out2["steps"].toArray()) {
                const auto s = stepVal.toObject();
                if (s["step"].toString() == QLatin1String("folder") && s["status"].toString() == QLatin1String("passed")) folderPassed = true;
                if (s["step"].toString() == QLatin1String("upload") && s["status"].toString() == QLatin1String("passed")) uploadPassed = true;
                if (s["step"].toString() == QLatin1String("cleanup") && s["status"].toString() == QLatin1String("passed")) cleanupPassed = true;
            }
            QVERIFY(folderPassed && uploadPassed && cleanupPassed);
            QCOMPARE(serverState()["pkts"].toObject()["REALPATH:/srv/shots"].toInt(), 3);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    void warmIdleConnectionDyingReconnectsTransparently() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const auto dest = destination();

        // ssh ends only four seconds after the server dropped it (#4615).
        setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", QStringLiteral("none")}, {"identityFiles", QJsonArray{plainKey_}}, {"endsLate", 4}});
        const auto restore = qScopeGuard([this] { setShimMode(QStringLiteral("normal")); });
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.0}, {"limits_mode", "normal"}, {"max_conns", 0}});

        {
            SftpProvider provider(store, knownHosts_);
            const auto first = upload(provider, dest, artifact(QStringLiteral("idle-die-1.txt"), "before-restart"));
            QVERIFY2(first.status == QLatin1String("uploaded"), qPrintable(first.error.code + ": " + first.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 1);
            QCOMPARE(serverState()["pkts"].toObject()["REALPATH:/srv/shots"].toInt(), 1);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);

            // Simulate the server dropping / restarting while the worker sits idle in the pool.
            serverCtrl({{"close_all", true}});
            PUTGD_TRY_VERIFY_WITH_TIMEOUT(serverState()["active_conns"].toInt() == 0, 5000);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);
            test::settle(1100);  // a connection that answered within the last second isn't asked again

            // Next request detects the dead connection, clears cached folder state, and reconnects transparently.
            const auto second = upload(provider, dest, artifact(QStringLiteral("idle-die-2.txt"), "after-restart"));
            QVERIFY2(second.status == QLatin1String("uploaded"), qPrintable(second.error.code + ": " + second.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 2);
            QCOMPARE(serverState()["pkts"].toObject()["REALPATH:/srv/shots"].toInt(), 2);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);

            // Subsequent request reuses the freshly reconnected warm session.
            const auto third = upload(provider, dest, artifact(QStringLiteral("idle-die-3.txt"), "reused-again"));
            QVERIFY2(third.status == QLatin1String("uploaded"), qPrintable(third.error.code + ": " + third.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 2);
            QCOMPARE(serverState()["pkts"].toObject()["REALPATH:/srv/shots"].toInt(), 2);

            // The connection stays open but the server is out of reach, as after sleep or a change of network.
            // A cancel doesn't wait for it.
            serverCtrl({{"silence_all", true}});
            test::settle(1100);
            const auto cancel = std::make_shared<std::atomic_bool>(false);
            std::thread later([cancel] { std::this_thread::sleep_for(std::chrono::milliseconds(300)); *cancel = true; });
            NameCheck checked;
            QElapsedTimer took;
            took.start();
            provider.checkName(dest, QStringLiteral("idle-die-4.txt"), [&](NameCheck result) { checked = result; }, cancel);
            const auto elapsed = took.elapsed();
            later.join();
            QCOMPARE(checked.error.code, QString("cancelled"));
            QVERIFY2(elapsed < 9000, qPrintable(QString::number(elapsed)));
            QCOMPARE(serverState()["conns"].toInt(), 2);

            // A deletion signs in again and runs once.
            const auto fourth = upload(provider, dest, artifact(QStringLiteral("idle-die-5.txt"), "after-silence"));
            QVERIFY2(fourth.status == QLatin1String("uploaded"), qPrintable(fourth.error.code + ": " + fourth.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 3);
            serverCtrl({{"silence_all", true}});
            test::settle(1100);
            DeleteRequest request;
            request.receipt = fourth.receipt;
            request.cancellation = std::make_shared<std::atomic_bool>(false);
            DeleteResult removed;
            provider.remove(request, [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); }, [&](DeleteResult result) { removed = result; });
            QCOMPARE(removed.status, QString("removed"));
            QCOMPARE(serverState()["conns"].toInt(), 4);
            QCOMPARE(serverState()["pkts"].toObject()["REMOVE"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    // #4633: beside a big upload on a slow line every answer takes many seconds. The one about the new
    // file's owner is awaited like the others, unless the upload is cancelled.
    void slowAnswerAboutTheNewFileDoesntFailTheUpload() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const auto dest = destination();
        setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", QStringLiteral("none")}, {"identityFiles", QJsonArray{plainKey_}}});
        const auto restore = qScopeGuard([this] { setShimMode(QStringLiteral("normal")); serverCtrl({{"owner_delay_s", 0.0}}); });
        serverCtrl({{"reset", true}, {"clear_files", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.0}, {"limits_mode", "normal"}, {"max_conns", 0}});
        {
            SftpProvider provider(store, knownHosts_);
            serverCtrl({{"owner_delay_s", 7.0}});
            const auto slow = upload(provider, dest, artifact(QStringLiteral("slow-owner.txt"), "arrives late"));
            QVERIFY2(slow.status == QLatin1String("uploaded"), qPrintable(slow.error.code + ": " + slow.error.message));
            QCOMPARE(serverState()["conns"].toInt(), 1);

            serverCtrl({{"owner_delay_s", 30.0}});
            const auto cancel = std::make_shared<std::atomic_bool>(false);
            const int asked = serverState()["pkts"].toObject()["FSTAT"].toInt();
            UploadResult stopped;
            std::thread sending([&] { stopped = upload(provider, dest, artifact(QStringLiteral("slow-owner-cancel.txt"), "never sent"), cancel); });
            const auto ended = qScopeGuard([&] { *cancel = true; if (sending.joinable()) sending.join(); });
            PUTGD_TRY_VERIFY_WITH_TIMEOUT(serverState()["pkts"].toObject()["FSTAT"].toInt() > asked, 10000);
            QElapsedTimer took;
            took.start();
            *cancel = true;
            sending.join();
            const auto elapsed = took.elapsed();
            QCOMPARE(stopped.error.code, QString("sftp_timeout"));
            QVERIFY2(elapsed < 20000, qPrintable(QString::number(elapsed)));
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    // #4616: a deletion, its check and Test upload don't wait for a big upload that holds the only
    // connection. They share one more sign-in, and only while an upload runs.
    void deletionAndTestDontWaitBehindAnUpload() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const auto dest = destination();
        const auto restore = qScopeGuard([this] {
            setShimMode(QStringLiteral("normal"));
            serverCtrl({{"write_delay_s", 0.0}, {"max_conns", 0}});
        });
        const auto accept = [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); };
        // Only the agent holds the key, so there is one connection for uploads.
        setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", agentSock_}, {"identityFiles", QJsonArray{}}});
        serverCtrl({{"reset", true}, {"clear_files", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.0}, {"limits_mode", "normal"}, {"max_conns", 0}});
        const auto removal = [&](SftpProvider& provider, const StorageReceipt& receipt) {
            DeleteRequest request;
            request.receipt = receipt;
            request.cancellation = std::make_shared<std::atomic_bool>(false);
            DeleteResult out;
            provider.remove(request, accept, [&](DeleteResult r) { out = r; });
            return out;
        };
        {
            SftpProvider provider(store, knownHosts_);
            std::vector<StorageReceipt> old;
            for (int i = 0; i < 4; ++i) {
                const auto up = upload(provider, dest, artifact(QStringLiteral("old-%1.txt").arg(i), QByteArray("old-") + QByteArray::number(i)));
                QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
                old.push_back(up.receipt);
            }
            // Without an upload under way, deletions take turns on the one connection.
            serverCtrl({{"reset", true}});
            {
                DeleteResult a, b;
                std::thread first([&] { a = removal(provider, old[0]); }), second([&] { b = removal(provider, old[1]); });
                first.join();
                second.join();
                QCOMPARE(a.status, QString("removed"));
                QCOMPARE(b.status, QString("removed"));
                QVERIFY(serverState()["conns"].toInt() <= 1);
                QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);
            }
            serverCtrl({{"reset", true}, {"write_delay_s", 6.0}});
            UploadResult big;
            const auto bigArtifact = artifact(QStringLiteral("big.txt"), "the big one");
            std::atomic_bool done{false};
            std::thread holder([&] { big = upload(provider, dest, bigArtifact); done = true; });
            const auto joined = qScopeGuard([&] { if (holder.joinable()) holder.join(); });
            PUTGD_TRY_VERIFY_WITH_TIMEOUT(serverState()["active_writes"].toInt() >= 1, 5000);
            StatResult seen;
            provider.stat(old[2], [&](StatResult r) { seen = r; });
            QCOMPARE(seen.status, QString("own"));
            QCOMPARE(removal(provider, old[2]).status, QString("removed"));
            QCOMPARE(removal(provider, old[3]).status, QString("removed"));
            QVERIFY(!done);
            // The upload took the open connection; one more beside it, however many requests came.
            QCOMPARE(serverState()["conns"].toInt(), 1);
            serverCtrl({{"write_delay_s", 0.0}});
            Error failed;
            provider.testDestination(dest, accept, [&](QJsonObject, Error e) { failed = e; });
            QVERIFY2(!failed, qPrintable(failed.code + ": " + failed.message));
            QVERIFY(!done);
            holder.join();
            QVERIFY2(big.status == QLatin1String("uploaded"), qPrintable(big.error.code + ": " + big.error.message));
            QCOMPARE(serverState()["files"].toObject()["/srv/shots/big.txt"].toString(), QString("the big one"));
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // A server that takes one connection only: after one refusal, deletions wait their turn and still succeed.
        serverCtrl({{"reset", true}, {"clear_files", true}, {"write_delay_s", 0.0}});
        {
            SftpProvider provider(store, knownHosts_);
            const auto one = upload(provider, dest, artifact(QStringLiteral("one.txt"), "one")), two = upload(provider, dest, artifact(QStringLiteral("two.txt"), "two"));
            QCOMPARE(one.status, QString("uploaded"));
            QCOMPARE(two.status, QString("uploaded"));
            serverCtrl({{"max_conns", 1}, {"write_delay_s", 1.5}});
            UploadResult big;
            const auto bigArtifact = artifact(QStringLiteral("big-2.txt"), "the second big one");
            std::thread holder([&] { big = upload(provider, dest, bigArtifact); });
            const auto joined = qScopeGuard([&] { if (holder.joinable()) holder.join(); });
            PUTGD_TRY_VERIFY_WITH_TIMEOUT(serverState()["active_writes"].toInt() >= 1, 5000);
            DeleteResult a, b;
            std::thread first([&] { a = removal(provider, one.receipt); }), second([&] { b = removal(provider, two.receipt); });
            first.join();
            second.join();
            holder.join();
            QVERIFY2(a.status == QLatin1String("removed"), qPrintable(a.status + " " + a.error.code + ": " + a.error.message));
            QVERIFY2(b.status == QLatin1String("removed"), qPrintable(b.status + " " + b.error.code + ": " + b.error.message));
            QCOMPARE(big.status, QString("uploaded"));
            QCOMPARE(serverState()["refused_conns"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    void cancelKillAndShutdownWakePoolWaiters() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const auto dest = destination();

        // Touch mode pins maxConcurrent = 1 so a second concurrent call deterministically waits in poolCv_.
        setShimMode(QStringLiteral("touch"));
        const auto restore = qScopeGuard([this] {
            setShimMode(QStringLiteral("normal"));
            serverCtrl({{"write_delay_s", 0.0}, {"max_conns", 0}});
        });
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.0}, {"limits_mode", "normal"}, {"max_conns", 0}});

        {
            SftpProvider provider(store, knownHosts_);
            const auto warm = upload(provider, dest, artifact(QStringLiteral("pool-warm.txt"), "warm"));
            QVERIFY2(warm.status == QLatin1String("uploaded"), qPrintable(warm.error.code + ": " + warm.error.message));

            serverCtrl({{"write_delay_s", 1.2}});

            // 1. Cancellation while waiting for a slot in poolCv_ wakes promptly without blocking on the holder.
            {
                const auto holdArt = artifact(QStringLiteral("pool-hold-1.txt"), "hold-1");
                const auto waitArt = artifact(QStringLiteral("pool-cancel.txt"), "cancel-me");
                UploadResult holdRes, waitRes;
                auto cancelWait = std::make_shared<std::atomic_bool>(false);
                std::thread tHold([&] { holdRes = upload(provider, dest, holdArt); });
                std::thread tWait;
                const auto joinAll = qScopeGuard([&] {
                    *cancelWait = true;
                    if (tWait.joinable()) tWait.join();
                    if (tHold.joinable()) tHold.join();
                });
                PUTGD_TRY_VERIFY_WITH_TIMEOUT(serverState()["active_writes"].toInt() >= 1, 5000);
                tWait = std::thread([&] { waitRes = upload(provider, dest, waitArt, cancelWait); });
                PUTGD_TRY_VERIFY_WITH_TIMEOUT(provider.diagnostics()["activeRequests"].toInt() == 2, 5000);
                QElapsedTimer wakeTimer;
                wakeTimer.start();
                *cancelWait = true;
                tWait.join();
                QVERIFY2(wakeTimer.elapsed() < 1000, qPrintable(QString::number(wakeTimer.elapsed())));
                QCOMPARE(waitRes.status, QString("failed"));
                QCOMPARE(waitRes.error.code, QString("cancelled"));
                tHold.join();
                QVERIFY2(holdRes.status == QLatin1String("uploaded"), qPrintable(holdRes.error.code + ": " + holdRes.error.message));
                QCOMPARE(provider.diagnostics()["activeRequests"].toInt(), 0);
            }

            // 2. Quit/kill flag on statForRemoval while waiting in poolCv_ wakes promptly.
            {
                const auto holdArt = artifact(QStringLiteral("pool-hold-2.txt"), "hold-2");
                UploadResult holdRes;
                StatResult statRes;
                auto killWait = std::make_shared<std::atomic_bool>(false);
                std::thread tHold([&] { holdRes = upload(provider, dest, holdArt); });
                std::thread tWait;
                const auto joinAll = qScopeGuard([&] {
                    *killWait = true;
                    if (tWait.joinable()) tWait.join();
                    if (tHold.joinable()) tHold.join();
                });
                PUTGD_TRY_VERIFY_WITH_TIMEOUT(serverState()["active_writes"].toInt() >= 1, 5000);
                tWait = std::thread([&] { provider.statForRemoval(warm.receipt, killWait, [&](StatResult r) { statRes = r; }); });
                PUTGD_TRY_VERIFY_WITH_TIMEOUT(provider.diagnostics()["activeRequests"].toInt() == 2, 5000);
                QElapsedTimer killTimer;
                killTimer.start();
                *killWait = true;
                tWait.join();
                QVERIFY2(killTimer.elapsed() < 1000, qPrintable(QString::number(killTimer.elapsed())));
                QCOMPARE(statRes.status, QString("unknown"));
                QCOMPARE(statRes.error.code, QString("sftp_transport_unknown"));
                QCOMPARE(statRes.error.details["reason"].toString(), QString("quit"));
                tHold.join();
                QVERIFY2(holdRes.status == QLatin1String("uploaded"), qPrintable(holdRes.error.code + ": " + holdRes.error.message));
                QCOMPARE(provider.diagnostics()["activeRequests"].toInt(), 0);
            }

            // 3. shutdown() while waiting in poolCv_ wakes immediately and exits cleanly without leaking workers.
            {
                const auto holdArt = artifact(QStringLiteral("pool-hold-3.txt"), "hold-3");
                const auto waitArt = artifact(QStringLiteral("pool-shutdown.txt"), "shutdown-me");
                UploadResult holdRes, waitRes;
                std::thread tHold([&] { holdRes = upload(provider, dest, holdArt); });
                std::thread tWait;
                const auto joinAll = qScopeGuard([&] {
                    provider.shutdown();
                    if (tWait.joinable()) tWait.join();
                    if (tHold.joinable()) tHold.join();
                });
                PUTGD_TRY_VERIFY_WITH_TIMEOUT(serverState()["active_writes"].toInt() >= 1, 5000);
                tWait = std::thread([&] { waitRes = upload(provider, dest, waitArt); });
                PUTGD_TRY_VERIFY_WITH_TIMEOUT(provider.diagnostics()["activeRequests"].toInt() == 2, 5000);
                QElapsedTimer shutTimer;
                shutTimer.start();
                provider.shutdown();
                tWait.join();
                QVERIFY2(shutTimer.elapsed() < 1000, qPrintable(QString::number(shutTimer.elapsed())));
                QCOMPARE(waitRes.status, QString("failed"));
                QCOMPARE(waitRes.error.code, QString("operation_cancelled"));
                tHold.join();
                QCOMPARE(provider.diagnostics()["activeRequests"].toInt(), 0);
            }
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    void agentKeyFastConnectStaysSingleWorker() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const auto restore = qScopeGuard([this] {
            setShimMode(QStringLiteral("normal"));
            serverCtrl({{"write_delay_s", 0.0}, {"max_conns", 0}});
        });

        // 1. Agent-only key with fast (< 3 s) connect (models ssh-add -c, FIDO key in agent,
        //    or password-manager agent answered quickly): strictly 1 connection for a 4-file batch.
        setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", agentSock_}, {"identityFiles", QJsonArray{}}});
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.08}, {"limits_mode", "normal"}, {"max_conns", 0}});
        {
            SftpProvider provider(store, knownHosts_);
            const auto dest = destination();
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("agent-fast-%1.txt").arg(i), QByteArray("agent-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i)
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            const auto st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(st["peak_writes"].toInt(), 1);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 2. Explicit local keyFile (-i + IdentitiesOnly=yes) WHILE an agent is available:
        //    OpenSSH still signs via ssh-agent when the agent holds that key, so keep 1 worker.
        setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", agentSock_}, {"identityFiles", QJsonArray{plainKey_}}});
        serverCtrl({{"reset", true}, {"write_delay_s", 0.08}});
        {
            SftpProvider provider(store, knownHosts_);
            auto dest = destination();
            dest.settings["keyFile"] = plainKey_;
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("agent-chosen-%1.txt").arg(i), QByteArray("chosen-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i)
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            const auto st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(st["peak_writes"].toInt(), 1);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 2b. #4616: the same, with ssh saying the agent signed: 1 connection. 2c. With ssh saying it read
        //     the key file itself, the agent (often an empty one) changes nothing: uploads overlap, and
        //     the further connections never see the agent.
        for (const bool agentSigns : {true, false}) {
            setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", agentSock_}, {"identityFiles", QJsonArray{plainKey_}},
                           {"acceptedKey", plainKey_ + QStringLiteral(" ED25519 SHA256:c3ludGhldGlj explicit") + (agentSigns ? QStringLiteral(" agent") : QString())}});
            serverCtrl({{"reset", true}, {"write_delay_s", 0.25}, {"write_together", agentSigns ? 0 : 2}});
            clearShimLog();
            {
                SftpProvider provider(store, knownHosts_);
                auto dest = destination();
                dest.settings["keyFile"] = plainKey_;
                std::vector<std::thread> threads;
                std::vector<UploadResult> results(4);
                std::vector<Artifact> arts;
                for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("signer-%1-%2.txt").arg(int(agentSigns)).arg(i), QByteArray("signer-") + QByteArray::number(i)));
                for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
                for (auto& t : threads) t.join();
                for (int i = 0; i < 4; ++i)
                    QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
                const auto st = serverState();
                if (agentSigns) {
                    QCOMPARE(st["conns"].toInt(), 1);
                    QCOMPARE(st["peak_writes"].toInt(), 1);
                } else {
                    QVERIFY2(st["conns"].toInt() >= 2 && st["conns"].toInt() <= 4, qPrintable(QString::number(st["conns"].toInt())));
                    QVERIFY(st["peak_writes"].toInt() >= 2);
                    int withAgent = 0;
                    for (const auto& entry : readShimLog()) withAgent += entry["hasAuthSock"].toBool() || !entry["opts"].toArray().contains(QStringLiteral("IdentityAgent=none"));
                    QCOMPARE(withAgent, 1);
                }
            }
            PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
        }

        // 3. Encrypted key file without stored passphrase (unlocked in agent): strictly 1 worker.
        setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", agentSock_}, {"identityFiles", QJsonArray{encKey_}}});
        serverCtrl({{"reset", true}, {"write_delay_s", 0.08}});
        {
            SftpProvider provider(store, knownHosts_);
            auto dest = destination();
            dest.settings["keyFile"] = encKey_;
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("agent-enc-%1.txt").arg(i), QByteArray("enc-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i)
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            const auto st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(st["peak_writes"].toInt(), 1);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    void securityKeyAndProxyStaySingleWorkerWithoutAgent() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const auto restore = qScopeGuard([this] {
            setShimMode(QStringLiteral("normal"));
            serverCtrl({{"write_delay_s", 0.0}, {"max_conns", 0}});
        });

        // 1. Local FIDO sk-* key file even with IdentityAgent=none and fast connect (no touch notice).
        setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", QStringLiteral("none")}, {"identityFiles", QJsonArray{skKey_}}});
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.08}, {"limits_mode", "normal"}, {"max_conns", 0}});
        {
            SftpProvider provider(store, knownHosts_);
            auto dest = destination();
            dest.settings["keyFile"] = skKey_;
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("sk-local-%1.txt").arg(i), QByteArray("sk-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i)
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            const auto st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(st["peak_writes"].toInt(), 1);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 2. ProxyJump destination even with non-SK key and IdentityAgent=none: jump host may prompt.
        setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", QStringLiteral("none")},
                       {"identityFiles", QJsonArray{plainKey_}}, {"proxyJump", QStringLiteral("bastion.example.com")}});
        serverCtrl({{"reset", true}, {"write_delay_s", 0.08}});
        {
            SftpProvider provider(store, knownHosts_);
            const auto dest = destination();
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("proxy-%1.txt").arg(i), QByteArray("proxy-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i)
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            const auto st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(st["peak_writes"].toInt(), 1);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    void passwordAuthPoolsWithDesktopAgentAndFallsBackOn2fa() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QStringLiteral("synth-pass")}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const QByteArray origAuthSock = qgetenv("SSH_AUTH_SOCK");
        qputenv("SSH_AUTH_SOCK", agentSock_.toUtf8());
        const auto restore = qScopeGuard([this, origAuthSock] {
            if (origAuthSock.isEmpty()) qunsetenv("SSH_AUTH_SOCK");
            else qputenv("SSH_AUTH_SOCK", origAuthSock);
            setShimMode(QStringLiteral("normal"));
            serverCtrl({{"write_delay_s", 0.0}, {"max_conns", 0}});
        });

        // 1. Stored password auth with desktop SSH_AUTH_SOCK present: pools across concurrent
        //    workers, and every extra worker locks out the agent and pubkey auth.
        clearShimLog();
        setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", agentSock_}, {"identityFiles", QJsonArray{}},
                       {"askPassword", true}, {"expectedPassword", QStringLiteral("synth-pass")}});
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.25}, {"write_together", 2}, {"limits_mode", "normal"}, {"max_conns", 0}});
        {
            SftpProvider provider(store, knownHosts_);
            const auto dest = destination();
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("pw-pool-%1.txt").arg(i), QByteArray("pw-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i)
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            const auto st = serverState();
            QVERIFY2(st["peak_writes"].toInt() >= 2, qPrintable(QString::number(st["peak_writes"].toInt())));

            const auto log = readShimLog();
            QVERIFY2(log.size() >= 2 && log.size() <= 4, qPrintable(QString::number(log.size())));
            QVERIFY(log[0]["args"].toArray().contains(QStringLiteral("-v")));
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), int(log.size()));
            int lockedExtras = 0;
            for (qsizetype i = 1; i < log.size(); ++i) {
                const auto opts = log[i]["opts"].toArray();
                const auto args = log[i]["args"].toArray();
                QVERIFY(!args.contains(QStringLiteral("-v")));
                QVERIFY(opts.contains(QStringLiteral("IdentityAgent=none")));
                QVERIFY(opts.contains(QStringLiteral("PubkeyAuthentication=no")));
                QVERIFY(opts.contains(QStringLiteral("GSSAPIAuthentication=no")));
                QVERIFY(opts.contains(QStringLiteral("PreferredAuthentications=password")));
                QVERIFY(!log[i]["hasAuthSock"].toBool());
                ++lockedExtras;
            }
            QCOMPARE(lockedExtras, int(log.size()) - 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 2. publickey,password 2FA server: extra workers run with IdentityAgent=none +
        //    PubkeyAuthentication=no (zero extra agent touches/prompts), get refused, cap at 1,
        //    and fall back cleanly to the warm worker so all uploads succeed.
        clearShimLog();
        setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", agentSock_}, {"identityFiles", QJsonArray{}},
                       {"askPassword", true}, {"expectedPassword", QStringLiteral("synth-pass")}, {"requirePubkey", true}});
        serverCtrl({{"reset", true}, {"write_delay_s", 0.25}});
        {
            SftpProvider provider(store, knownHosts_);
            const auto dest = destination();
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("pw-2fa-%1.txt").arg(i), QByteArray("2fa-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i)
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            QCOMPARE(serverState()["conns"].toInt(), 1);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);

            // Every invocation after the first must have had agent disabled and no SSH_AUTH_SOCK.
            const auto log = readShimLog();
            QVERIFY(log.size() >= 2);
            for (qsizetype i = 1; i < log.size(); ++i) {
                const auto opts = log[i]["opts"].toArray();
                QVERIFY(opts.contains(QStringLiteral("IdentityAgent=none")));
                QVERIFY(opts.contains(QStringLiteral("PubkeyAuthentication=no")));
                QVERIFY(!log[i]["hasAuthSock"].toBool());
            }

            // Second burst stays capped at 1 with zero additional ssh invocations.
            const auto invocationsBefore = log.size();
            serverCtrl({{"write_delay_s", 0.05}});
            std::vector<std::thread> threads2;
            std::vector<UploadResult> results2(3);
            std::vector<Artifact> arts2;
            for (int i = 0; i < 3; ++i) arts2.push_back(artifact(QStringLiteral("pw-2fa2-%1.txt").arg(i), QByteArray("2fa2-") + QByteArray::number(i)));
            for (int i = 0; i < 3; ++i) threads2.emplace_back([&, i] { results2[i] = upload(provider, dest, arts2[i]); });
            for (auto& t : threads2) t.join();
            for (int i = 0; i < 3; ++i)
                QVERIFY2(results2[i].status == QLatin1String("uploaded"), qPrintable(results2[i].error.code + ": " + results2[i].error.message));
            QCOMPARE(serverState()["conns"].toInt(), 1);
            QCOMPARE(readShimLog().size(), invocationsBefore);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    void encryptedNonSkKeyWithStoredPassphrasePoolsWithDesktopAgent() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QStringLiteral("synth-pp")}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const QByteArray origAuthSock = qgetenv("SSH_AUTH_SOCK");
        qputenv("SSH_AUTH_SOCK", agentSock_.toUtf8());
        const auto restore = qScopeGuard([this, origAuthSock] {
            if (origAuthSock.isEmpty()) qunsetenv("SSH_AUTH_SOCK");
            else qputenv("SSH_AUTH_SOCK", origAuthSock);
            setShimMode(QStringLiteral("normal"));
            serverCtrl({{"write_delay_s", 0.0}, {"max_conns", 0}});
        });

        clearShimLog();
        setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", agentSock_}, {"identityFiles", QJsonArray{encKey_}},
                       {"askPassphraseKey", encKey_}, {"expectedPassphrase", QStringLiteral("synth-pp")}});
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.25}, {"write_together", 2}, {"limits_mode", "normal"}, {"max_conns", 0}});
        {
            SftpProvider provider(store, knownHosts_);
            auto dest = destination();
            dest.settings["keyFile"] = encKey_;
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("enc-pool-%1.txt").arg(i), QByteArray("encp-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i)
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            const auto st = serverState();
            QVERIFY2(st["peak_writes"].toInt() >= 2, qPrintable(QString::number(st["peak_writes"].toInt())));

            const auto log = readShimLog();
            QVERIFY2(log.size() >= 2 && log.size() <= 4, qPrintable(QString::number(log.size())));
            QVERIFY(log[0]["args"].toArray().contains(QStringLiteral("-v")));
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), int(log.size()));
            int lockedExtras = 0;
            for (qsizetype i = 1; i < log.size(); ++i) {
                const auto opts = log[i]["opts"].toArray();
                const auto args = log[i]["args"].toArray();
                QVERIFY(!args.contains(QStringLiteral("-v")));
                QVERIFY(opts.contains(QStringLiteral("IdentityAgent=none")));
                QVERIFY(opts.contains(QStringLiteral("PasswordAuthentication=no")));
                QVERIFY(opts.contains(QStringLiteral("GSSAPIAuthentication=no")));
                QVERIFY(opts.contains(QStringLiteral("PreferredAuthentications=publickey")));
                QVERIFY(!log[i]["hasAuthSock"].toBool());
                ++lockedExtras;
            }
            QCOMPARE(lockedExtras, int(log.size()) - 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    void gssapiDefaultPoolsLocalAuthAndStaysSingleForKerberos() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const auto restore = qScopeGuard([this] {
            setShimMode(QStringLiteral("normal"));
            serverCtrl({{"write_delay_s", 0.0}, {"max_conns", 0}});
        });

        // 1. Real Kerberos/GSSAPI server (gssapiauthentication yes + `Authenticated to ... using
        //    "gssapi-with-mic".`) with a plain local key also present: MUST stay strictly at 1
        //    worker with ZERO extra ssh invocations and ZERO failed login attempts (fail2ban-safe).
        clearShimLog();
        setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", QStringLiteral("none")},
                       {"identityFiles", QJsonArray{plainKey_}}, {"gssapi", QStringLiteral("yes")},
                       {"authMethod", QStringLiteral("gssapi-with-mic")}});
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.08}, {"limits_mode", "normal"}, {"max_conns", 0}});
        {
            SftpProvider provider(store, knownHosts_);
            const auto dest = destination();
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("krb-%1.txt").arg(i), QByteArray("krb-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i)
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            const auto st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(st["peak_writes"].toInt(), 1);
            QCOMPARE(st["pkts"].toObject()["OPEN"].toInt(), 4);
            QCOMPARE(int(readShimLog().size()), 1);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 2. Multi-factor partial auth (e.g., publickey,password): `Authenticated using "publickey"
        //    with partial success.` on primary keeps max 1 worker with ZERO extra ssh invocations.
        clearShimLog();
        setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", QStringLiteral("none")},
                       {"identityFiles", QJsonArray{plainKey_}}, {"gssapi", QStringLiteral("yes")},
                       {"partialAuth", true}, {"authMethod", QStringLiteral("publickey")}});
        serverCtrl({{"reset", true}, {"write_delay_s", 0.08}});
        {
            SftpProvider provider(store, knownHosts_);
            const auto dest = destination();
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("partial-%1.txt").arg(i), QByteArray("partial-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i)
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            const auto st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(st["pkts"].toObject()["OPEN"].toInt(), 4);
            QCOMPARE(int(readShimLog().size()), 1);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 3. Distro-default gssapiauthentication yes with missing -v auth line fails closed to 1 worker.
        clearShimLog();
        setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", QStringLiteral("none")},
                       {"identityFiles", QJsonArray{plainKey_}}, {"gssapi", QStringLiteral("yes")},
                       {"authMethod", QStringLiteral("omit")}});
        serverCtrl({{"reset", true}, {"write_delay_s", 0.08}});
        {
            SftpProvider provider(store, knownHosts_);
            const auto dest = destination();
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("no-v-%1.txt").arg(i), QByteArray("nov-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i)
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            const auto st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(st["pkts"].toObject()["OPEN"].toInt(), 4);
            QCOMPARE(int(readShimLog().size()), 1);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 4. Distro-default gssapiauthentication yes with plain local key and `-v` proving
        //    `publickey` succeeded: scales to >1 concurrent worker with GSSAPIAuthentication=no
        //    and IdentityAgent=none on every extra worker.
        clearShimLog();
        setShimConfig({{"mode", QStringLiteral("normal")}, {"identityAgent", QStringLiteral("none")},
                       {"identityFiles", QJsonArray{plainKey_}}, {"gssapi", QStringLiteral("yes")},
                       {"authMethod", QStringLiteral("publickey")}});
        serverCtrl({{"reset", true}, {"write_delay_s", 0.25}, {"write_together", 2}});
        {
            SftpProvider provider(store, knownHosts_);
            const auto dest = destination();
            std::vector<std::thread> threads;
            std::vector<UploadResult> results(4);
            std::vector<Artifact> arts;
            for (int i = 0; i < 4; ++i) arts.push_back(artifact(QStringLiteral("gss-key-%1.txt").arg(i), QByteArray("gsskey-") + QByteArray::number(i)));
            for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { results[i] = upload(provider, dest, arts[i]); });
            for (auto& t : threads) t.join();
            for (int i = 0; i < 4; ++i)
                QVERIFY2(results[i].status == QLatin1String("uploaded"), qPrintable(results[i].error.code + ": " + results[i].error.message));
            const auto st = serverState();
            QVERIFY2(st["peak_writes"].toInt() >= 2, qPrintable(QString::number(st["peak_writes"].toInt())));
            QCOMPARE(st["pkts"].toObject()["OPEN"].toInt(), 4);

            const auto log = readShimLog();
            QVERIFY2(log.size() >= 2 && log.size() <= 4, qPrintable(QString::number(log.size())));
            QVERIFY(log[0]["args"].toArray().contains(QStringLiteral("-v")));
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), int(log.size()));
            for (qsizetype i = 1; i < log.size(); ++i) {
                const auto opts = log[i]["opts"].toArray();
                const auto args = log[i]["args"].toArray();
                QVERIFY(!args.contains(QStringLiteral("-v")));
                QVERIFY(opts.contains(QStringLiteral("GSSAPIAuthentication=no")));
                QVERIFY(opts.contains(QStringLiteral("IdentityAgent=none")));
                QVERIFY(opts.contains(QStringLiteral("PasswordAuthentication=no")));
                QVERIFY(opts.contains(QStringLiteral("PreferredAuthentications=publickey")));
                QVERIFY(!log[i]["hasAuthSock"].toBool());
            }
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    void parallelCheckNameDeliversEveryReplyWhenConnectionDiesOrSignInFails() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);
        const auto dest = destination();
        const auto restore = qScopeGuard([this] {
            setShimMode(QStringLiteral("normal"));
            serverCtrl({{"write_delay_s", 0.0}, {"lstat_delay_s", 0.0}, {"drop_lstats", 0}, {"max_conns", 0}});
        });

        // Mirrors OperationService's parallel batch preflight (#4352): 4 worker threads pull
        // candidate names concurrently from a batch and await every checkName() callback.
        auto runParallelBatch = [&](SftpProvider& provider, const QStringList& candidates,
                                    std::vector<NameCheck>& results, std::vector<int>& replyCounts) -> bool {
            const int n = int(candidates.size());
            results.assign(size_t(n), NameCheck{});
            replyCounts.assign(size_t(n), 0);
            auto perItem = std::make_unique<std::atomic_int[]>(size_t(n));
            for (int i = 0; i < n; ++i) perItem[size_t(i)].store(0);
            std::atomic_int next{0};
            std::atomic_int finishedWorkers{0};
            constexpr int workers = 4;
            std::vector<std::thread> threads;
            threads.reserve(workers);
            for (int w = 0; w < workers; ++w) {
                threads.emplace_back([&] {
                    while (true) {
                        const int idx = next.fetch_add(1);
                        if (idx >= n) break;
                        provider.checkName(dest, candidates[idx], [&, idx](NameCheck r) {
                            results[size_t(idx)] = std::move(r);
                            perItem[size_t(idx)].fetch_add(1);
                        });
                    }
                    finishedWorkers.fetch_add(1);
                });
            }
            const bool done = test::waitFor([&] { return finishedWorkers.load() == workers; }, 15000);
            if (!done) provider.shutdown();
            for (auto& t : threads) t.join();
            for (int i = 0; i < n; ++i) replyCounts[size_t(i)] = perItem[size_t(i)].load();
            return done;
        };

        // 1. Mid-batch connection death: after initial connection succeeds and pooling is active,
        //    drop 2 connections mid-LSTAT during an 8-item parallel checkName batch across 4
        //    threads. Every check must receive exactly 1 reply (valid absent/present with
        //    objectReference, or inconclusive with sftp_connection_lost), zero hangs/leaks, and
        //    the pool must remain completely healthy for the next parallel batch.
        setShimMode(QStringLiteral("normal"));
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.0},
                    {"lstat_delay_s", 0.0}, {"drop_lstats", 0}, {"limits_mode", "normal"}, {"max_conns", 0}});
        {
            SftpProvider provider(store, knownHosts_);
            const auto seeded = upload(provider, dest, artifact(QStringLiteral("check-existing.txt"), "existing"));
            QVERIFY2(seeded.status == QLatin1String("uploaded"), qPrintable(seeded.error.code + ": " + seeded.error.message));

            serverCtrl({{"reset", true}, {"lstat_delay_s", 0.35}, {"drop_lstats", 2}});
            QStringList dropCandidates{QStringLiteral("check-existing.txt")};
            for (int i = 1; i < 8; ++i) dropCandidates.append(QStringLiteral("par-drop-%1.txt").arg(i));
            std::vector<NameCheck> results;
            std::vector<int> replyCounts;
            QVERIFY(runParallelBatch(provider, dropCandidates, results, replyCounts));
            int dropped = 0, answered = 0;
            for (int i = 0; i < 8; ++i) {
                QCOMPARE(replyCounts[size_t(i)], 1);
                const auto& r = results[size_t(i)];
                if (r.status == QLatin1String("inconclusive")) {
                    QCOMPARE(r.error.code, QString("sftp_connection_lost"));
                    ++dropped;
                } else {
                    QVERIFY2(!r.error, qPrintable(r.error.code + ": " + r.error.message));
                    QCOMPARE(r.status, i == 0 ? QString("present") : QString("absent"));
                    QVERIFY(!r.objectReference.isEmpty());
                    ++answered;
                }
            }
            QCOMPARE(dropped, 2);
            QCOMPARE(answered, 6);
            QVERIFY2(serverState()["peak_lstats"].toInt() >= 2, qPrintable(QString::number(serverState()["peak_lstats"].toInt())));
            QCOMPARE(provider.diagnostics()["activeRequests"].toInt(), 0);

            // Pool recovers cleanly for a follow-up parallel checkName batch.
            serverCtrl({{"lstat_delay_s", 0.05}, {"drop_lstats", 0}});
            QStringList afterCandidates{QStringLiteral("check-existing.txt")};
            for (int i = 1; i < 8; ++i) afterCandidates.append(QStringLiteral("par-after-%1.txt").arg(i));
            QVERIFY(runParallelBatch(provider, afterCandidates, results, replyCounts));
            for (int i = 0; i < 8; ++i) {
                QCOMPARE(replyCounts[size_t(i)], 1);
                const auto& r = results[size_t(i)];
                QVERIFY2(!r.error, qPrintable(r.error.code + ": " + r.error.message));
                QCOMPARE(r.status, i == 0 ? QString("present") : QString("absent"));
                QVERIFY(!r.objectReference.isEmpty());
            }
            QCOMPARE(provider.diagnostics()["activeRequests"].toInt(), 0);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 2a. Mid-batch sign-in failure WITH a surviving warm sibling (ssh_auth_failed on extra
        //     workers): primary connects and scales pool, extra workers hit auth refusal mid-batch,
        //     provider demotes maxConcurrent to 1 and falls back to the warm sibling so all 8/8
        //     checks get valid answers and subsequent batches stay at 1 with zero extra refusals.
        clearAuthRefused();
        setShimMode(QStringLiteral("auth_refuse_extra"));
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"drop_after_writes", 0}, {"write_delay_s", 0.0},
                    {"lstat_delay_s", 0.25}, {"drop_lstats", 0}, {"limits_mode", "normal"}, {"max_conns", 0}});
        {
            SftpProvider provider(store, knownHosts_);
            QStringList candidates{QStringLiteral("check-existing.txt")};
            for (int i = 1; i < 8; ++i) candidates.append(QStringLiteral("par-auth-extra-%1.txt").arg(i));
            std::vector<NameCheck> results;
            std::vector<int> replyCounts;
            QVERIFY(runParallelBatch(provider, candidates, results, replyCounts));
            for (int i = 0; i < 8; ++i) {
                QCOMPARE(replyCounts[size_t(i)], 1);
                const auto& r = results[size_t(i)];
                QVERIFY2(!r.error, qPrintable(r.error.code + ": " + r.error.message));
                QCOMPARE(r.status, i == 0 ? QString("present") : QString("absent"));
                QVERIFY(!r.objectReference.isEmpty());
            }
            QCOMPARE(serverState()["conns"].toInt(), 1);
            const int refusedBefore = authRefusedCount();
            QVERIFY2(refusedBefore >= 1, qPrintable(QString::number(refusedBefore)));
            QCOMPARE(provider.diagnostics()["activeRequests"].toInt(), 0);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);

            serverCtrl({{"lstat_delay_s", 0.05}});
            QStringList nextCandidates;
            for (int i = 0; i < 4; ++i) nextCandidates.append(QStringLiteral("par-auth-next-%1.txt").arg(i));
            QVERIFY(runParallelBatch(provider, nextCandidates, results, replyCounts));
            for (int i = 0; i < 4; ++i) {
                QCOMPARE(replyCounts[size_t(i)], 1);
                QVERIFY2(!results[size_t(i)].error, qPrintable(results[size_t(i)].error.code + ": " + results[size_t(i)].error.message));
                QCOMPARE(results[size_t(i)].status, QString("absent"));
                QVERIFY(!results[size_t(i)].objectReference.isEmpty());
            }
            QCOMPARE(serverState()["conns"].toInt(), 1);
            QCOMPARE(authRefusedCount(), refusedBefore);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 2b. Mid-batch server connection cap (max_conns=1) during parallel checkName: extra
        //     workers are refused by the server, provider demotes to 1 and falls back cleanly to
        //     the warm sibling so all 8/8 checks receive valid answers.
        setShimMode(QStringLiteral("normal"));
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"lstat_delay_s", 0.25}, {"drop_lstats", 0}, {"max_conns", 1}});
        {
            SftpProvider provider(store, knownHosts_);
            QStringList candidates{QStringLiteral("check-existing.txt")};
            for (int i = 1; i < 8; ++i) candidates.append(QStringLiteral("par-cap1-%1.txt").arg(i));
            std::vector<NameCheck> results;
            std::vector<int> replyCounts;
            QVERIFY(runParallelBatch(provider, candidates, results, replyCounts));
            for (int i = 0; i < 8; ++i) {
                QCOMPARE(replyCounts[size_t(i)], 1);
                const auto& r = results[size_t(i)];
                QVERIFY2(!r.error, qPrintable(r.error.code + ": " + r.error.message));
                QCOMPARE(r.status, i == 0 ? QString("present") : QString("absent"));
                QVERIFY(!r.objectReference.isEmpty());
            }
            const auto st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QVERIFY2(st["refused_conns"].toInt() >= 1, qPrintable(QString::number(st["refused_conns"].toInt())));
            QCOMPARE(provider.diagnostics()["activeRequests"].toInt(), 0);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 3. Mid-batch connection death AND all logins failing with NO surviving warm sibling:
        //    warm worker dies mid-LSTAT while extra workers hit auth_refuse_all. Dead worker is
        //    retired (not parked as warmIdle), maxConcurrent demotes to 1, and all 8/8 checks
        //    still receive inconclusive replies with concrete errors (1 sftp_connection_lost +
        //    7 ssh_auth_failed), zero hangs, zero leaked slots/workers.
        setShimMode(QStringLiteral("normal"));
        serverCtrl({{"reset", true}, {"folder_exists", true}, {"lstat_delay_s", 0.0}, {"drop_lstats", 0}, {"max_conns", 0}});
        {
            SftpProvider provider(store, knownHosts_);
            NameCheck warm;
            provider.checkName(dest, QStringLiteral("check-existing.txt"), [&](NameCheck r) { warm = std::move(r); });
            QVERIFY2(!warm.error, qPrintable(warm.error.code + ": " + warm.error.message));
            QCOMPARE(warm.status, QString("present"));
            QCOMPARE(serverState()["conns"].toInt(), 1);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);

            clearShimLog();
            serverCtrl({{"reset", true}, {"lstat_delay_s", 0.05}, {"drop_lstats", 1}});
            setShimMode(QStringLiteral("auth_refuse_all"));
            QStringList failCandidates;
            for (int i = 0; i < 8; ++i) failCandidates.append(QStringLiteral("par-fail-all-%1.txt").arg(i));
            std::vector<NameCheck> results;
            std::vector<int> replyCounts;
            QVERIFY(runParallelBatch(provider, failCandidates, results, replyCounts));
            int connLost = 0, authFailed = 0;
            for (int i = 0; i < 8; ++i) {
                QCOMPARE(replyCounts[size_t(i)], 1);
                const auto& r = results[size_t(i)];
                QCOMPARE(r.status, QString("inconclusive"));
                if (r.error.code == QLatin1String("sftp_connection_lost")) ++connLost;
                else if (r.error.code == QLatin1String("ssh_auth_failed")) ++authFailed;
                else QFAIL(qPrintable(r.error.code + ": " + r.error.message));
            }
            QCOMPARE(connLost, 1);
            QCOMPARE(authFailed, 7);
            const auto failLog = readShimLog();
            QVERIFY2(failLog.size() <= 7, qPrintable(QString::number(failLog.size())));
            QCOMPARE(provider.diagnostics()["activeRequests"].toInt(), 0);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 0);

            // Once logins succeed again, concurrency stays demoted at 1 until cooldown expires.
            setShimMode(QStringLiteral("normal"));
            serverCtrl({{"reset", true}, {"lstat_delay_s", 0.08}, {"drop_lstats", 0}});
            QStringList recoverCandidates;
            for (int i = 0; i < 4; ++i) recoverCandidates.append(QStringLiteral("par-recover-%1.txt").arg(i));
            QVERIFY(runParallelBatch(provider, recoverCandidates, results, replyCounts));
            for (int i = 0; i < 4; ++i) {
                QCOMPARE(replyCounts[size_t(i)], 1);
                QVERIFY2(!results[size_t(i)].error, qPrintable(results[size_t(i)].error.code + ": " + results[size_t(i)].error.message));
                QCOMPARE(results[size_t(i)].status, QString("absent"));
                QVERIFY(!results[size_t(i)].objectReference.isEmpty());
            }
            const auto recState = serverState();
            QCOMPARE(recState["conns"].toInt(), 1);
            QCOMPARE(recState["peak_lstats"].toInt(), 1);
            QCOMPARE(provider.diagnostics()["activeRequests"].toInt(), 0);
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }

    void symlinkFoldersNeverCacheWhileNonSymlinkFoldersStayCached() {
        CredentialStore store;
        Credentials creds;
        creds.values = {{sftp::passwordKey(), QString()}, {sftp::passphraseKey(), QString()}};
        store.setSession(QStringLiteral("sftp-sess"), creds);

        setShimMode(QStringLiteral("normal"));
        const auto restore = qScopeGuard([this] {
            setShimMode(QStringLiteral("normal"));
            serverCtrl({{"reset", true}, {"clear_files", true}, {"folder_exists", true},
                        {"extra_dirs", QJsonArray{}}, {"symlinks", QJsonObject{}},
                        {"write_delay_s", 0.0}, {"lstat_delay_s", 0.0}, {"drop_lstats", 0}, {"max_conns", 0}});
        });

        // 1. Direct symlink upload folder swapped mid-session on the same open connection:
        //    file 1 lands in dirA, symlink swaps to dirB, file 2 lands in dirB on the same
        //    worker connection (ssh_spawns == 1, conns == 1) with REALPATH running on both.
        clearShimLog();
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

            auto st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(int(readShimLog().size()), 1);
            QCOMPARE(st["pkts"].toObject()["REALPATH:/srv/link"].toInt(), 1);
            QCOMPARE(st["pkts"].toObject()["STAT:/srv/dirA"].toInt(), 1);
            QCOMPARE(st["files"].toObject()["/srv/dirA/sym-1.txt"].toString(), QStringLiteral("payload-a"));
            QVERIFY(!st["files"].toObject().contains(QStringLiteral("/srv/dirB/sym-1.txt")));

            // Retarget /srv/link -> /srv/dirB while the worker connection stays open.
            serverCtrl({{"symlinks", QJsonObject{{QStringLiteral("/srv/link"), QStringLiteral("/srv/dirB")}}}});
            const auto up2 = upload(provider, dest, artifact(QStringLiteral("sym-2.txt"), "payload-b"));
            QVERIFY2(up2.status == QLatin1String("uploaded"), qPrintable(up2.error.code + ": " + up2.error.message));
            QCOMPARE(up2.receipt.objectReference["path"].toString(), QStringLiteral("/srv/dirB/sym-2.txt"));

            st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(int(readShimLog().size()), 1);
            QCOMPARE(st["pkts"].toObject()["REALPATH:/srv/link"].toInt(), 2);
            QCOMPARE(st["pkts"].toObject()["STAT:/srv/dirA"].toInt(), 1);
            QCOMPARE(st["pkts"].toObject()["STAT:/srv/dirB"].toInt(), 1);
            QCOMPARE(st["files"].toObject()["/srv/dirA/sym-1.txt"].toString(), QStringLiteral("payload-a"));
            QVERIFY(!st["files"].toObject().contains(QStringLiteral("/srv/dirB/sym-1.txt")));
            QCOMPARE(st["files"].toObject()["/srv/dirB/sym-2.txt"].toString(), QStringLiteral("payload-b"));
            QVERIFY(!st["files"].toObject().contains(QStringLiteral("/srv/dirA/sym-2.txt")));
            QCOMPARE(provider.diagnostics()["idleSessions"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 2. Symlink in a parent directory (/srv/linkParent/sub where linkParent -> realParentA
        //    then swapped to realParentB) re-resolves on both uploads over the same connection.
        clearShimLog();
        serverCtrl({{"reset", true}, {"clear_files", true}, {"folder_exists", true},
                    {"extra_dirs", QJsonArray{QStringLiteral("/srv/realParentA"), QStringLiteral("/srv/realParentA/sub"),
                                              QStringLiteral("/srv/realParentB"), QStringLiteral("/srv/realParentB/sub")}},
                    {"symlinks", QJsonObject{{QStringLiteral("/srv/linkParent"), QStringLiteral("/srv/realParentA")}}}});
        {
            SftpProvider provider(store, knownHosts_);
            auto dest = destination();
            dest.settings["folder"] = QStringLiteral("/srv/linkParent/sub");

            const auto up1 = upload(provider, dest, artifact(QStringLiteral("par-1.txt"), "parent-a"));
            QVERIFY2(up1.status == QLatin1String("uploaded"), qPrintable(up1.error.code + ": " + up1.error.message));
            QCOMPARE(up1.receipt.objectReference["path"].toString(), QStringLiteral("/srv/realParentA/sub/par-1.txt"));

            serverCtrl({{"symlinks", QJsonObject{{QStringLiteral("/srv/linkParent"), QStringLiteral("/srv/realParentB")}}}});
            const auto up2 = upload(provider, dest, artifact(QStringLiteral("par-2.txt"), "parent-b"));
            QVERIFY2(up2.status == QLatin1String("uploaded"), qPrintable(up2.error.code + ": " + up2.error.message));
            QCOMPARE(up2.receipt.objectReference["path"].toString(), QStringLiteral("/srv/realParentB/sub/par-2.txt"));

            const auto st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(int(readShimLog().size()), 1);
            QCOMPARE(st["pkts"].toObject()["REALPATH:/srv/linkParent/sub"].toInt(), 2);
            QCOMPARE(st["pkts"].toObject()["STAT:/srv/realParentA/sub"].toInt(), 1);
            QCOMPARE(st["pkts"].toObject()["STAT:/srv/realParentB/sub"].toInt(), 1);
            QCOMPARE(st["files"].toObject()["/srv/realParentA/sub/par-1.txt"].toString(), QStringLiteral("parent-a"));
            QCOMPARE(st["files"].toObject()["/srv/realParentB/sub/par-2.txt"].toString(), QStringLiteral("parent-b"));
            QVERIFY(!st["files"].toObject().contains(QStringLiteral("/srv/realParentA/sub/par-2.txt")));
            QVERIFY(!st["files"].toObject().contains(QStringLiteral("/srv/realParentB/sub/par-1.txt")));
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 3. checkName followed by symlink swap followed by upload on the same connection:
        //    checkName must not cache the symlinked folder, so upload resolves the new target.
        clearShimLog();
        serverCtrl({{"reset", true}, {"clear_files", true}, {"folder_exists", true},
                    {"extra_dirs", QJsonArray{QStringLiteral("/srv/dirA"), QStringLiteral("/srv/dirB")}},
                    {"symlinks", QJsonObject{{QStringLiteral("/srv/link"), QStringLiteral("/srv/dirA")}}}});
        {
            SftpProvider provider(store, knownHosts_);
            auto dest = destination();
            dest.settings["folder"] = QStringLiteral("/srv/link");

            NameCheck nc;
            provider.checkName(dest, QStringLiteral("checked.txt"), [&](NameCheck r) { nc = std::move(r); });
            QVERIFY2(!nc.error, qPrintable(nc.error.code + ": " + nc.error.message));
            QCOMPARE(nc.status, QStringLiteral("absent"));
            QCOMPARE(nc.objectReference["path"].toString(), QStringLiteral("/srv/dirA/checked.txt"));

            serverCtrl({{"symlinks", QJsonObject{{QStringLiteral("/srv/link"), QStringLiteral("/srv/dirB")}}}});
            const auto up = upload(provider, dest, artifact(QStringLiteral("checked.txt"), "after-check-swap"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(up.receipt.objectReference["path"].toString(), QStringLiteral("/srv/dirB/checked.txt"));

            const auto st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(int(readShimLog().size()), 1);
            QCOMPARE(st["pkts"].toObject()["REALPATH:/srv/link"].toInt(), 2);
            QCOMPARE(st["pkts"].toObject()["STAT:/srv/dirA"].toInt(), 1);
            QCOMPARE(st["pkts"].toObject()["STAT:/srv/dirB"].toInt(), 1);
            QCOMPARE(st["files"].toObject()["/srv/dirB/checked.txt"].toString(), QStringLiteral("after-check-swap"));
            QVERIFY(!st["files"].toObject().contains(QStringLiteral("/srv/dirA/checked.txt")));
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 4. Relative symlink folder and '..' traversal across a symlink with a same-parent
        //    target (/srv/parent/link/../real where link -> /srv/parent/sub -> /srv/other/sub)
        //    both skip the folder cache and track mid-session retargets over 1 connection.
        clearShimLog();
        serverCtrl({{"reset", true}, {"clear_files", true}, {"folder_exists", true},
                    {"extra_dirs", QJsonArray{QStringLiteral("/srv/dirA"), QStringLiteral("/srv/dirB"),
                                              QStringLiteral("/srv/parent"), QStringLiteral("/srv/parent/sub"), QStringLiteral("/srv/parent/real"),
                                              QStringLiteral("/srv/other"), QStringLiteral("/srv/other/sub"), QStringLiteral("/srv/other/real")}},
                    {"symlinks", QJsonObject{{QStringLiteral("/home/synth/link-rel"), QStringLiteral("/srv/dirA")},
                                             {QStringLiteral("/srv/parent/link"), QStringLiteral("/srv/parent/sub")}}}});
        {
            SftpProvider provider(store, knownHosts_);
            auto relDest = destination();
            relDest.settings["folder"] = QStringLiteral("link-rel");
            const auto r1 = upload(provider, relDest, artifact(QStringLiteral("rel-sym-1.txt"), "rel-a"));
            QVERIFY2(r1.status == QLatin1String("uploaded"), qPrintable(r1.error.code + ": " + r1.error.message));
            QCOMPARE(r1.receipt.objectReference["path"].toString(), QStringLiteral("/srv/dirA/rel-sym-1.txt"));

            serverCtrl({{"symlinks", QJsonObject{{QStringLiteral("/home/synth/link-rel"), QStringLiteral("/srv/dirB")},
                                                 {QStringLiteral("/srv/parent/link"), QStringLiteral("/srv/parent/sub")}}}});
            const auto r2 = upload(provider, relDest, artifact(QStringLiteral("rel-sym-2.txt"), "rel-b"));
            QVERIFY2(r2.status == QLatin1String("uploaded"), qPrintable(r2.error.code + ": " + r2.error.message));
            QCOMPARE(r2.receipt.objectReference["path"].toString(), QStringLiteral("/srv/dirB/rel-sym-2.txt"));
            QCOMPARE(serverState()["conns"].toInt(), 1);
            QCOMPARE(serverState()["pkts"].toObject()["REALPATH:/home/synth/link-rel"].toInt(), 2);

            auto ddDest = destination();
            ddDest.settings["folder"] = QStringLiteral("/srv/parent/link/../real");
            const auto d1 = upload(provider, ddDest, artifact(QStringLiteral("dd-1.txt"), "dd-a"));
            QVERIFY2(d1.status == QLatin1String("uploaded"), qPrintable(d1.error.code + ": " + d1.error.message));
            QCOMPARE(d1.receipt.objectReference["path"].toString(), QStringLiteral("/srv/parent/real/dd-1.txt"));

            serverCtrl({{"symlinks", QJsonObject{{QStringLiteral("/home/synth/link-rel"), QStringLiteral("/srv/dirB")},
                                                 {QStringLiteral("/srv/parent/link"), QStringLiteral("/srv/other/sub")}}}});
            const auto d2 = upload(provider, ddDest, artifact(QStringLiteral("dd-2.txt"), "dd-b"));
            QVERIFY2(d2.status == QLatin1String("uploaded"), qPrintable(d2.error.code + ": " + d2.error.message));
            QCOMPARE(d2.receipt.objectReference["path"].toString(), QStringLiteral("/srv/other/real/dd-2.txt"));
            const auto st = serverState();
            QCOMPARE(st["conns"].toInt(), 2);
            QCOMPARE(st["pkts"].toObject()["REALPATH:/srv/parent/link/../real"].toInt(), 2);
            QVERIFY(!st["files"].toObject().contains(QStringLiteral("/srv/parent/real/dd-2.txt")));
            QCOMPARE(st["files"].toObject()["/srv/other/real/dd-2.txt"].toString(), QStringLiteral("dd-b"));
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);

        // 5. Non-symlink folders STILL hit the folder cache (0 extra REALPATH/STAT on upload 2):
        //    tested for absolute with trailing slash, absolute with redundant slashes + '.',
        //    and relative non-symlink paths.
        serverCtrl({{"reset", true}, {"clear_files", true}, {"folder_exists", true},
                    {"extra_dirs", QJsonArray{QStringLiteral("/home/synth/uploads")}},
                    {"symlinks", QJsonObject{}}});
        {
            SftpProvider provider(store, knownHosts_);

            // 5a. Absolute path with trailing slash (/srv/shots/).
            clearShimLog();
            auto absSlash = destination();
            absSlash.settings["folder"] = QStringLiteral("/srv/shots/");
            for (int i = 0; i < 2; ++i) {
                const auto up = upload(provider, absSlash, artifact(QStringLiteral("abs-slash-%1.txt").arg(i), QByteArray("as-") + QByteArray::number(i)));
                QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
                QCOMPARE(up.receipt.objectReference["path"].toString(), QStringLiteral("/srv/shots/abs-slash-%1.txt").arg(i));
            }
            auto st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(int(readShimLog().size()), 1);
            QCOMPARE(st["pkts"].toObject()["REALPATH:/srv/shots"].toInt(), 1);
            QCOMPARE(st["pkts"].toObject()["STAT:/srv/shots"].toInt(), 1);

            // 5b. Absolute path with redundant slashes and '.' (/srv//./shots/).
            serverCtrl({{"reset", true}});
            clearShimLog();
            auto absDirty = destination();
            absDirty.settings["folder"] = QStringLiteral("/srv//./shots/");
            for (int i = 0; i < 2; ++i) {
                const auto up = upload(provider, absDirty, artifact(QStringLiteral("abs-dirty-%1.txt").arg(i), QByteArray("ad-") + QByteArray::number(i)));
                QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
                QCOMPARE(up.receipt.objectReference["path"].toString(), QStringLiteral("/srv/shots/abs-dirty-%1.txt").arg(i));
            }
            st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(int(readShimLog().size()), 1);
            QCOMPARE(st["pkts"].toObject()["REALPATH:/srv//./shots"].toInt(), 1);
            QCOMPARE(st["pkts"].toObject()["STAT:/srv/shots"].toInt(), 1);

            // 5c. Relative non-symlink folder (uploads -> /home/synth/uploads).
            serverCtrl({{"reset", true}});
            clearShimLog();
            auto relClean = destination();
            relClean.settings["folder"] = QStringLiteral("uploads");
            for (int i = 0; i < 2; ++i) {
                const auto up = upload(provider, relClean, artifact(QStringLiteral("rel-clean-%1.txt").arg(i), QByteArray("rc-") + QByteArray::number(i)));
                QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
                QCOMPARE(up.receipt.objectReference["path"].toString(), QStringLiteral("/home/synth/uploads/rel-clean-%1.txt").arg(i));
            }
            st = serverState();
            QCOMPARE(st["conns"].toInt(), 1);
            QCOMPARE(int(readShimLog().size()), 1);
            QCOMPARE(st["pkts"].toObject()["REALPATH:/home/synth/uploads"].toInt(), 1);
            QCOMPARE(st["pkts"].toObject()["STAT:/home/synth/uploads"].toInt(), 1);
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(test::childProcesses("putgd-sftp-worker").isEmpty(), 5000);
    }
};
QTEST_GUILESS_MAIN(SftpSessionTest)
#include "test_sftp_session.moc"

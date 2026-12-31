// The Nextcloud TLS refusal uses PUTGD_TEST_NEXTCLOUD_UNTRUSTED_URL,
// PUTGD_TEST_NEXTCLOUD_USER and PUTGD_TEST_NEXTCLOUD_PASSWORD_FILE.
// The WebDAV session test runs against a private loopback server.
// Passwords are read from their files inside this process and never printed. A lab certificate
// authority is trusted the way the AppImage trusts the host's: PUTGD_CA_BUNDLE.
#include "storage/dav/DavProvider.h"
#include "core/CaBundle.h"
#include "core/Operation.h"
#include "fixtures/ChildProcesses.h"
#include "fixtures/FixtureServer.h"
#include "fixtures/U2Fixtures.h"
#include "fixtures/Waits.h"
#include <QCryptographicHash>
#include <QFile>
#include <QJsonDocument>
#include <QProcess>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <atomic>
using namespace putgd;
namespace {
QString env(const char* name) { return qEnvironmentVariable(name); }
QString secret(const char* name) {
    QFile file(env(name));
    if (!file.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(file.readAll()).trimmed();
}
// A GET as a visitor: no credentials, no cookies kept; the lab CA trusted like the worker trusts it.
QByteArray fetch(const QUrl& url, int* status = nullptr) {
    QNetworkAccessManager nam;
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    auto* reply = nam.get(request);
    // A server that never answers ends as status 0.
    if (!test::waitFor([&] { return reply->isFinished(); }, 30000)) reply->abort();
    if (status) *status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const auto body = reply->readAll();
    reply->deleteLater();
    return body;
}
}
class DavIntegrationTest final : public QObject {
    Q_OBJECT
    QTemporaryDir files_;
    CredentialStore credentials_;
    Error bound_; // the binding inspection's outcome for the last nextcloud() destination
    QString run_ = "putgd-it-" + QUuid::createUuid().toString(QUuid::Id128).left(12);
    Destination nextcloud(const QString& server, const QString& folder) {
        auto settings = dav::nextcloudDefaults();
        settings["server"] = server;
        settings["folder"] = folder;
        Destination d{dav::nextcloudId, "it-nextcloud", "r1", settings, {{"mode", "session"}, {"reference", QJsonValue::Null}}};
        // Bound to this server, as a store from Settings binds them.
        credentials_.setSession(d.profileId, {env("PUTGD_TEST_NEXTCLOUD_USER"), secret("PUTGD_TEST_NEXTCLOUD_PASSWORD_FILE"), dav::binding(settings, dav::nextcloudId)});
        // A password stored by hand is bound to its account before anything uses it, as Test does.
        DavProvider binder(credentials_, dav::nextcloudId);
        binder.bindThen(d, [](auto work, auto done) { Error e; auto r = work(e); done(e, r); }, {}, [this](Error e) { bound_ = e; });
        return d;
    }
    Artifact artifact(const QString& name, const QByteArray& bytes, const QString& mime = "application/octet-stream") {
        Artifact a;
        a.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        a.path = files_.filePath(a.id);
        QFile file(a.path);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()) qFatal("synthetic file");
        a.name = name;
        a.mime = mime;
        a.bytes = bytes.size();
        a.sha256 = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
        return a;
    }
    UploadResult upload(DavProvider& provider, const Destination& d, const Artifact& a) {
        UploadRequest request;
        request.destination = d;
        request.artifact = a;
        request.candidate = a.name;
        request.publicationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        request.condition = "absent";
        request.cancellation = std::make_shared<std::atomic_bool>(false);
        request.checkpoint = [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); };
        UploadResult out;
        provider.upload(request, [&](UploadResult r) { out = r; });
        return out;
    }
private slots:
    // This process's own visitor requests trust the lab CA as the worker does.
    void initTestCase() { useHostCaBundle(); }
    void nextcloudUntrustedCertificate() {
        if (env("PUTGD_TEST_NEXTCLOUD_UNTRUSTED_URL").isEmpty()) QSKIP("PUTGD_TEST_NEXTCLOUD_UNTRUSTED_URL names no server");
        DavProvider provider(credentials_, dav::nextcloudId);
        const auto d = nextcloud(env("PUTGD_TEST_NEXTCLOUD_UNTRUSTED_URL"), "putgd-it/" + run_);
        // The first request with a hand-stored password is the inspection that binds it (Test runs it
        // first too): that is where an untrusted certificate is refused.
        const auto error = bound_;
        QCOMPARE(error.code, QStringLiteral("webdav_tls_failed"));
        QVERIFY2(error.message.contains("doesn't trust") && error.message.contains("SHA-256") && error.message.contains("sudo"), qPrintable(error.message));
    }
    // #2397: offline loopback WebDAV test verifying openSession keeps one putgd-webdav-worker
    // and its keep-alive HTTP/1.1 connection across checkName, upload and stat, isolates distinct
    // credentials, stays one-shot outside a session, and exits cleanly when the session ends.
    void sessionKeepsOneWebDavWorkerUntilItEnds() {
        QTemporaryDir serverDir;
        QVERIFY(serverDir.isValid());
        const QString scriptPath = serverDir.filePath("dav_loopback.py");
        const QByteArray serverPy =
            "import base64, http.server, json, socketserver, sys\n"
            "files = {}\n"
            "conns = {'count': 0}\n"
            "class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):\n"
            "    daemon_threads = True\n"
            "    def get_request(self):\n"
            "        req, addr = super().get_request()\n"
            "        conns['count'] += 1\n"
            "        return req, addr\n"
            "class Handler(http.server.BaseHTTPRequestHandler):\n"
            "    protocol_version = 'HTTP/1.1'\n"
            "    def log_message(self, *args): pass\n"
            "    def _send(self, code, body=b'', headers=None):\n"
            "        self.send_response(code)\n"
            "        self.send_header('Content-Length', str(len(body)))\n"
            "        if headers:\n"
            "            for k, v in headers.items(): self.send_header(k, v)\n"
            "        self.end_headers()\n"
            "        if body: self.wfile.write(body)\n"
            "    def _auth_user(self):\n"
            "        h = self.headers.get('Authorization', '')\n"
            "        if not h.startswith('Basic '): return ''\n"
            "        raw = base64.b64decode(h[6:]).decode('utf-8')\n"
            "        return raw\n"
            "    def do_GET(self):\n"
            "        if self.path == '/__state':\n"
            "            self._send(200, json.dumps({'connections': conns['count']}).encode(), {'Content-Type': 'application/json'})\n"
            "            return\n"
            "        rec = files.get((self._auth_user(), self.path))\n"
            "        if rec and self.headers.get('If-Match') == rec['etag']:\n"
            "            self._send(200, rec['data'])\n"
            "            return\n"
            "        self._send(404)\n"
            "    def do_PROPFIND(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        if n: self.rfile.read(n)\n"
            "        auth = self._auth_user()\n"
            "        if auth not in ('alice:secret1', 'bob:secret2'):\n"
            "            self._send(401)\n"
            "            return\n"
            "        if self.path in ('/dav', '/dav/'):\n"
            "            xml = (b'<?xml version=\"1.0\"?><d:multistatus xmlns:d=\"DAV:\"><d:response>'\n"
            "                   b'<d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop>'\n"
            "                   b'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>')\n"
            "            self._send(207, xml, {'Content-Type': 'application/xml'})\n"
            "            return\n"
            "        rec = files.get((auth, self.path))\n"
            "        if not rec:\n"
            "            self._send(404)\n"
            "            return\n"
            "        xml = (f'<?xml version=\"1.0\"?><d:multistatus xmlns:d=\"DAV:\"><d:response>'\n"
            "               f'<d:propstat><d:prop><d:getetag>{rec[\"etag\"]}</d:getetag>'\n"
            "               f'<d:getcontentlength>{rec[\"size\"]}</d:getcontentlength></d:prop>'\n"
            "               f'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>').encode()\n"
            "        self._send(207, xml, {'Content-Type': 'application/xml'})\n"
            "    def do_PUT(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        data = self.rfile.read(n) if n else b''\n"
            "        auth = self._auth_user()\n"
            "        if auth not in ('alice:secret1', 'bob:secret2'):\n"
            "            self._send(401)\n"
            "            return\n"
            "        if self.headers.get('If-None-Match') == '*' and (auth, self.path) in files:\n"
            "            self._send(412)\n"
            "            return\n"
            "        etag = '\"etag-1\"'\n"
            "        files[(auth, self.path)] = {'size': len(data), 'etag': etag, 'data': data}\n"
            "        self._send(201, b'', {'ETag': etag})\n"
            "srv = Server(('127.0.0.1', 0), Handler)\n"
            "print(srv.server_address[1], flush=True)\n"
            "srv.serve_forever()\n";
        QFile sf(scriptPath);
        QVERIFY(sf.open(QIODevice::WriteOnly));
        QCOMPARE(sf.write(serverPy), serverPy.size());
        sf.close();

        QProcess srv;
        struct StopServer { QProcess& p; ~StopServer() { test::stopFixtureServer(p); } } stopSrv{srv};
        const int port = test::startFixtureServer(srv, {scriptPath}).toInt();
        QVERIFY(port > 0);

        const QString base = QStringLiteral("http://127.0.0.1:%1").arg(port);
        auto settings = dav::webdavDefaults();
        settings["address"] = base + QStringLiteral("/dav/");
        settings["allowInsecureHttp"] = true;
        Destination destA{dav::webdavId, "dav-sess-a", "r1", settings, {{"mode", "session"}, {"reference", QJsonValue::Null}}};
        Destination destB{dav::webdavId, "dav-sess-b", "r1", settings, {{"mode", "session"}, {"reference", QJsonValue::Null}}};
        CredentialStore store;
        store.setSession(destA.profileId, {"alice", "secret1", dav::binding(settings, dav::webdavId)});
        store.setSession(destB.profileId, {"bob", "secret2", dav::binding(settings, dav::webdavId)});

        DavProvider provider(store, dav::webdavId);
        const auto workers = [] { return test::childProcesses("putgd-webdav-worker"); };
        const auto connCount = [&] {
            int status = 0;
            const auto body = fetch(QUrl(base + QStringLiteral("/__state")), &status);
            return status == 200 ? QJsonDocument::fromJson(body).object()["connections"].toInt() : -1;
        };

        const Artifact art = artifact("kept-dav.txt", "webdav kept payload");
        {
            const auto sessA = provider.openSession(destA);
            NameCheck nc;
            provider.checkName(destA, art.name, [&](NameCheck r) { nc = r; });
            QVERIFY2(!nc.error, qPrintable(nc.error.code + ": " + nc.error.message));
            QCOMPARE(nc.status, QString("absent"));
            const auto keptA = workers();
            QCOMPARE(keptA.size(), 1);
            QCOMPARE(provider.diagnostics()["retainedHelpers"].toInt(), 1);

            const auto up = upload(provider, destA, art);
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QCOMPARE(workers(), keptA);

            StatResult st;
            provider.stat(up.receipt, [&](StatResult r) { st = r; });
            QVERIFY2(st.status == QLatin1String("own"), qPrintable(st.error.code + ": " + st.error.message));
            QCOMPARE(workers(), keptA);
            auto target = art;
            target.path = files_.filePath("downloaded");
            QVERIFY(provider.receiptCapabilities(up.receipt).previewDownload);
            const auto download = provider.downloadPreviewSource(up.receipt, target, std::make_shared<std::atomic_bool>(false));
            QVERIFY2(!download, qPrintable(download.code));
            QFile recovered(target.path);
            QVERIFY(recovered.open(QIODevice::ReadOnly));
            QCOMPARE(recovered.readAll(), QByteArray("webdav kept payload"));
            auto changed = up.receipt;
            changed.concurrencyToken = QStringLiteral("unquoted");
            QVERIFY(!provider.receiptCapabilities(changed).previewDownload);
            changed.concurrencyToken = QStringLiteral("\"different\"");
            target.path = files_.filePath("refused");
            QVERIFY(provider.downloadPreviewSource(changed, target, std::make_shared<std::atomic_bool>(false)));
            QVERIFY(!QFileInfo::exists(target.path));
            // checkName + upload + stat + recovery all reused 1 keep-alive TCP connection (plus 1 for /__state check itself).
            const int connsAfterA = connCount();
            QCOMPARE(connsAfterA, 2);

            // Second profile/user under its own session must use a separate worker (zero credential bleed).
            const auto sessB = provider.openSession(destB);
            NameCheck ncB;
            provider.checkName(destB, art.name, [&](NameCheck r) { ncB = r; });
            QVERIFY2(!ncB.error, qPrintable(ncB.error.code + ": " + ncB.error.message));
            QCOMPARE(ncB.status, QString("absent")); // Bob doesn't see Alice's file!
            QCOMPARE(workers().size(), 2);
        }
        QVERIFY(workers().isEmpty());
        QCOMPARE(provider.diagnostics()["retainedHelpers"].toInt(), 0);

        // Outside a session, requests stay one-shot.
        NameCheck oneShot;
        provider.checkName(destA, QStringLiteral("oneshot.txt"), [&](NameCheck r) { oneShot = r; });
        QVERIFY(!oneShot.error);
        QVERIFY(workers().isEmpty());
        QCOMPARE(provider.diagnostics()["retainedHelpers"].toInt(), 0);
    }

    // Verifies plain WebDAV caches the verified folder per session while preserving post-PUT
    // oc:fileid lookup, keeps collision protection, probes live on testDestination, and clears
    // the in-worker session cache on 401, folder deletion, and transport drops.
    void webdavSessionCachesFolderAndRecoversOnErrors() {
        QTemporaryDir serverDir;
        QVERIFY(serverDir.isValid());
        const QString scriptPath = serverDir.filePath("dav_cache_server.py");
        const QByteArray serverPy =
            "import collections, http.server, json, socketserver, struct, threading\n"
            "lock = threading.Lock()\n"
            "state = {'folder_exists': True, 'drop_next_put': False, 'drop_next_propfind': False,\n"
            "         'fail_next_put_401': False, 'files': {}, 'next_id': 100, 'counts': collections.Counter()}\n"
            "class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):\n"
            "    daemon_threads = True\n"
            "    allow_reuse_address = True\n"
            "class Handler(http.server.BaseHTTPRequestHandler):\n"
            "    protocol_version = 'HTTP/1.1'\n"
            "    def log_message(self, *args): pass\n"
            "    def _send(self, code, body=b'', headers=None):\n"
            "        self.send_response(code)\n"
            "        self.send_header('Content-Length', str(len(body)))\n"
            "        if headers:\n"
            "            for k, v in headers.items(): self.send_header(k, v)\n"
            "        self.end_headers()\n"
            "        if body: self.wfile.write(body)\n"
            "    def _reset_conn(self):\n"
            "        try: self.connection.setsockopt(1, 13, struct.pack('ii', 1, 0))\n"
            "        except OSError: pass\n"
            "        self.close_connection = True\n"
            "        self.connection.close()\n"
            "    def _record(self, key):\n"
            "        with lock: state['counts'][key] += 1\n"
            "    def do_GET(self):\n"
            "        if self.path == '/__state':\n"
            "            with lock:\n"
            "                out = {'counts': dict(state['counts']), 'files': {k: v['data'].decode('utf-8', 'replace') for k, v in state['files'].items()}, 'folder_exists': state['folder_exists']}\n"
            "            self._send(200, json.dumps(out).encode(), {'Content-Type': 'application/json'})\n"
            "            return\n"
            "        if self.path == '/status.php':\n"
            "            self._send(404)\n"
            "            return\n"
            "        with lock:\n"
            "            rec = state['files'].get(self.path) if state['folder_exists'] else None\n"
            "        if rec:\n"
            "            self._send(200, rec['data'], {'Content-Type': 'text/plain'})\n"
            "            return\n"
            "        self._send(404)\n"
            "    def do_POST(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        body = json.loads(self.rfile.read(n).decode()) if n else {}\n"
            "        if self.path == '/__ctrl':\n"
            "            with lock:\n"
            "                for key in ('folder_exists', 'drop_next_put', 'drop_next_propfind', 'fail_next_put_401'):\n"
            "                    if key in body: state[key] = bool(body[key])\n"
            "            self._send(200, b'{}', {'Content-Type': 'application/json'})\n"
            "            return\n"
            "        self._send(404)\n"
            "    def do_DELETE(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        if n: self.rfile.read(n)\n"
            "        with lock:\n"
            "            rec = state['files'].get(self.path) if state['folder_exists'] else None\n"
            "            if not rec:\n"
            "                self._send(404)\n"
            "                return\n"
            "            if_match = self.headers.get('If-Match')\n"
            "            if if_match and if_match != rec['etag']:\n"
            "                self._send(412)\n"
            "                return\n"
            "            del state['files'][self.path]\n"
            "        self._send(204)\n"
            "    def do_PROPFIND(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        if n: self.rfile.read(n)\n"
            "        if self.path in ('/dav', '/dav/'):\n"
            "            self._record('PROPFIND:folder')\n"
            "            with lock: exists = state['folder_exists']\n"
            "            if not exists:\n"
            "                self._send(404)\n"
            "                return\n"
            "            xml = (b'<?xml version=\"1.0\"?><d:multistatus xmlns:d=\"DAV:\"><d:response>'\n"
            "                   b'<d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop>'\n"
            "                   b'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>')\n"
            "            self._send(207, xml, {'Content-Type': 'application/xml'})\n"
            "            return\n"
            "        self._record('PROPFIND:file')\n"
            "        with lock:\n"
            "            drop = state['drop_next_propfind']\n"
            "            if drop: state['drop_next_propfind'] = False\n"
            "        if drop:\n"
            "            self._reset_conn()\n"
            "            return\n"
            "        with lock:\n"
            "            exists = state['folder_exists']\n"
            "            rec = state['files'].get(self.path) if exists else None\n"
            "        if not rec:\n"
            "            self._send(404)\n"
            "            return\n"
            "        xml = (f'<?xml version=\"1.0\"?><d:multistatus xmlns:d=\"DAV:\" xmlns:oc=\"http://owncloud.org/ns\"><d:response>'\n"
            "               f'<d:propstat><d:prop><d:getetag>{rec[\"etag\"]}</d:getetag>'\n"
            "               f'<d:getcontentlength>{rec[\"size\"]}</d:getcontentlength><oc:fileid>{rec[\"fileId\"]}</oc:fileid></d:prop>'\n"
            "               f'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>').encode()\n"
            "        self._send(207, xml, {'Content-Type': 'application/xml'})\n"
            "    def do_PUT(self):\n"
            "        self._record('PUT:file')\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        with lock:\n"
            "            drop = state['drop_next_put']\n"
            "            if drop: state['drop_next_put'] = False\n"
            "        if drop:\n"
            "            if n > 0: self.rfile.read(min(n, 4))\n"
            "            self._reset_conn()\n"
            "            return\n"
            "        data = self.rfile.read(n) if n else b''\n"
            "        with lock:\n"
            "            if state['fail_next_put_401']:\n"
            "                state['fail_next_put_401'] = False\n"
            "                self._send(401)\n"
            "                return\n"
            "            if not state['folder_exists']:\n"
            "                self._send(409)\n"
            "                return\n"
            "            if self.headers.get('If-None-Match') == '*' and self.path in state['files']:\n"
            "                self._send(412)\n"
            "                return\n"
            "            state['next_id'] += 1\n"
            "            fid = str(state['next_id'])\n"
            "            etag = f'\"etag-{fid}\"'\n"
            "            state['files'][self.path] = {'size': len(data), 'etag': etag, 'fileId': fid, 'data': data}\n"
            "        self._send(201, b'', {'ETag': etag})\n"
            "srv = Server(('127.0.0.1', 0), Handler)\n"
            "print(srv.server_address[1], flush=True)\n"
            "srv.serve_forever()\n";
        QFile sf(scriptPath);
        QVERIFY(sf.open(QIODevice::WriteOnly));
        QCOMPARE(sf.write(serverPy), serverPy.size());
        sf.close();

        QProcess srv;
        struct StopServer { QProcess& p; ~StopServer() { test::stopFixtureServer(p); } } stopSrv{srv};
        const int port = test::startFixtureServer(srv, {scriptPath}).toInt();
        QVERIFY(port > 0);

        const QString base = QStringLiteral("http://127.0.0.1:%1").arg(port);
        const auto getState = [&] {
            int status = 0;
            const auto body = fetch(QUrl(base + QStringLiteral("/__state")), &status);
            Q_ASSERT(status == 200);
            return QJsonDocument::fromJson(body).object();
        };
        const auto postCtrl = [&](const QJsonObject& payload) {
            QNetworkAccessManager nam;
            QNetworkRequest req(QUrl(base + QStringLiteral("/__ctrl")));
            req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
            auto* reply = nam.post(req, QJsonDocument(payload).toJson(QJsonDocument::Compact));
            if (!test::waitFor([&] { return reply->isFinished(); }, 30000)) reply->abort();
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            reply->deleteLater();
            QCOMPARE(status, 200);
        };
        const auto workers = [] { return test::childProcesses("putgd-webdav-worker"); };

        auto settings = dav::webdavDefaults();
        settings["address"] = base + QStringLiteral("/dav/");
        settings["allowInsecureHttp"] = true;
        Destination dest{dav::webdavId, "dav-cache", "r1", settings, {{"mode", "session"}, {"reference", QJsonValue::Null}}};
        CredentialStore store;
        store.setSession(dest.profileId, {"alice", "secret1", dav::binding(settings, dav::webdavId)});
        DavProvider provider(store, dav::webdavId);

        const auto sess = provider.openSession(dest);
        QList<qint64> keptPid;
        for (int i = 0; i < 3; ++i) {
            const auto a = artifact(QStringLiteral("file-%1.txt").arg(i), QByteArray("payload-") + QByteArray::number(i));
            NameCheck nc;
            provider.checkName(dest, a.name, [&](NameCheck r) { nc = r; });
            QCOMPARE(nc.status, QString("absent"));
            const auto up = upload(provider, dest, a);
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            // Plain WebDAV preserves post-PUT PROPFIND fileId lookup for ownCloud/WebDAV servers.
            QVERIFY(!up.receipt.objectReference["fileId"].toString().isEmpty());
            if (i == 0) {
                keptPid = workers();
                QCOMPARE(keptPid.size(), 1);
            } else {
                QCOMPARE(workers(), keptPid);
            }
        }
        auto counts = getState()["counts"].toObject();
        // Folder checked once across all 3 uploads; each file has 1 checkName + 1 storedReceipt PROPFIND.
        QCOMPARE(counts["PROPFIND:folder"].toInt(), 1);
        QCOMPARE(counts["PROPFIND:file"].toInt(), 6);
        QCOMPARE(counts["PUT:file"].toInt(), 3);

        // Collision: checkName sees present, direct PUT returns 412 collision without overwriting.
        {
            NameCheck nc;
            provider.checkName(dest, QStringLiteral("file-0.txt"), [&](NameCheck r) { nc = r; });
            QCOMPARE(nc.status, QString("present"));
            const auto dup = upload(provider, dest, artifact(QStringLiteral("file-0.txt"), "OVERWRITE"));
            QCOMPARE(dup.status, QString("collision"));
            QCOMPARE(getState()["files"].toObject()["/dav/file-0.txt"].toString(), QString("payload-0"));
            QCOMPARE(workers(), keptPid);
        }

        // Mid-session deleted folder: PUT fails with 409 -> webdav_folder_missing & cache invalidated.
        postCtrl({{"folder_exists", false}});
        {
            const auto missing = upload(provider, dest, artifact(QStringLiteral("file-missing.txt"), "nope"));
            QCOMPARE(missing.status, QString("failed"));
            QCOMPARE(missing.error.code, QString("webdav_folder_missing"));
            QCOMPARE(workers(), keptPid);
        }
        postCtrl({{"folder_exists", true}});
        {
            const auto recovered = upload(provider, dest, artifact(QStringLiteral("file-3.txt"), "after-recreate"));
            QVERIFY2(recovered.status == QLatin1String("uploaded"), qPrintable(recovered.error.code));
            QCOMPARE(workers(), keptPid);
        }
        counts = getState()["counts"].toObject();
        QCOMPARE(counts["PROPFIND:folder"].toInt(), 2);

        // testDestination always probes the server live even while a session has the folder cached.
        postCtrl({{"folder_exists", false}});
        {
            QJsonObject testOut;
            Error testErr;
            provider.testDestination(dest, [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                                     [&](QJsonObject r, Error e) { testOut = r; testErr = e; });
            QCOMPARE(testErr.code, QString("webdav_folder_missing"));
            QCOMPARE(getState()["counts"].toObject()["PROPFIND:folder"].toInt(), 3);
        }
        postCtrl({{"folder_exists", true}});
        {
            QJsonObject testOut;
            Error testErr;
            provider.testDestination(dest, [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                                     [&](QJsonObject r, Error e) { testOut = r; testErr = e; });
            QVERIFY2(!testErr, qPrintable(testErr.code + ": " + testErr.message));
            QVERIFY(testOut["publicReachable"].toBool());
            QCOMPARE(testOut["cleanupStatus"].toString(), QString("removed"));
            QVERIFY(testOut["conditionalCreate"].toBool());
            QVERIFY(testOut["conditionalDelete"].toBool());
            // testDestination probed folder live (folder check + upload ensureFolder with useCache_ == false).
            QCOMPARE(getState()["counts"].toObject()["PROPFIND:folder"].toInt(), 5);
            QCOMPARE(workers(), keptPid);
        }

        // 401 on the kept worker clears its in-worker SessionCache without respawning the worker.
        {
            const int foldersBefore = getState()["counts"].toObject()["PROPFIND:folder"].toInt();
            postCtrl({{"fail_next_put_401", true}});
            const auto authFail = upload(provider, dest, artifact(QStringLiteral("file-401.txt"), "auth-fail"));
            QCOMPARE(authFail.status, QString("failed"));
            QCOMPARE(authFail.error.code, QString("webdav_auth_failed"));
            QCOMPARE(workers(), keptPid);

            const auto after401 = upload(provider, dest, artifact(QStringLiteral("file-after-401.txt"), "after-401"));
            QVERIFY2(after401.status == QLatin1String("uploaded"), qPrintable(after401.error.code));
            QCOMPARE(workers(), keptPid);
            QCOMPARE(getState()["counts"].toObject()["PROPFIND:folder"].toInt(), foldersBefore + 1);
        }

        // Transport drop (status == 0) on a read clears the in-worker SessionCache without respawning.
        {
            const int foldersBefore = getState()["counts"].toObject()["PROPFIND:folder"].toInt();
            postCtrl({{"drop_next_propfind", true}});
            NameCheck nc;
            provider.checkName(dest, QStringLiteral("file-drop-probe.txt"), [&](NameCheck r) { nc = r; });
            QCOMPARE(nc.status, QString("inconclusive"));
            QCOMPARE(workers(), keptPid);

            const auto afterDropProbe = upload(provider, dest, artifact(QStringLiteral("file-after-drop-probe.txt"), "after-drop-probe"));
            QVERIFY2(afterDropProbe.status == QLatin1String("uploaded"), qPrintable(afterDropProbe.error.code));
            QCOMPARE(workers(), keptPid);
            QCOMPARE(getState()["counts"].toObject()["PROPFIND:folder"].toInt(), foldersBefore + 1);
        }

        // Dropped connection mid-PUT leaves no corrupt file and recovers cleanly.
        {
            const int foldersBefore = getState()["counts"].toObject()["PROPFIND:folder"].toInt();
            postCtrl({{"drop_next_put", true}});
            const auto dropped = upload(provider, dest, artifact(QStringLiteral("file-drop.txt"), "dropped-payload"));
            QVERIFY(dropped.status == QLatin1String("unknown") || dropped.status == QLatin1String("failed"));
            QVERIFY(!getState()["files"].toObject().contains("/dav/file-drop.txt"));

            const auto afterDrop = upload(provider, dest, artifact(QStringLiteral("file-4.txt"), "after-drop"));
            QVERIFY2(afterDrop.status == QLatin1String("uploaded"), qPrintable(afterDrop.error.code));
            QCOMPARE(getState()["counts"].toObject()["PROPFIND:folder"].toInt(), foldersBefore + 1);
        }
    }

    // Verifies Nextcloud per-session caching of /cloud/user, enabled /cloud/capabilities, and folder,
    // while keeping pre-share identity + share lookups live, refusing to cache disabled capabilities,
    // healing mid-session deleted folders via MKCOL, probing live on testDestination, and clearing
    // the in-worker cache on 401 and transport drops.
    void nextcloudSessionCachesMetadataHealsFolderAndRecovers() {
        QTemporaryDir serverDir;
        QVERIFY(serverDir.isValid());
        const QString scriptPath = serverDir.filePath("nc_cache_server.py");
        const QByteArray serverPy =
            "import collections, http.server, json, socketserver, struct, threading, urllib.parse\n"
            "lock = threading.Lock()\n"
            "state = {'folder_exists': True, 'public_links_enabled': False, 'drop_next_put': False,\n"
            "         'drop_next_propfind': False, 'fail_next_put_401': False,\n"
            "         'files': {}, 'shares': [], 'next_id': 10, 'counts': collections.Counter()}\n"
            "class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):\n"
            "    daemon_threads = True\n"
            "    allow_reuse_address = True\n"
            "class Handler(http.server.BaseHTTPRequestHandler):\n"
            "    protocol_version = 'HTTP/1.1'\n"
            "    def log_message(self, *args): pass\n"
            "    def _send(self, code, body=b'', headers=None):\n"
            "        self.send_response(code)\n"
            "        self.send_header('Content-Length', str(len(body)))\n"
            "        if headers:\n"
            "            for k, v in headers.items(): self.send_header(k, v)\n"
            "        self.end_headers()\n"
            "        if body: self.wfile.write(body)\n"
            "    def _reset_conn(self):\n"
            "        try: self.connection.setsockopt(1, 13, struct.pack('ii', 1, 0))\n"
            "        except OSError: pass\n"
            "        self.close_connection = True\n"
            "        self.connection.close()\n"
            "    def _ocs(self, data):\n"
            "        body = json.dumps({'ocs': {'meta': {'status': 'ok', 'statuscode': 200, 'message': 'OK'}, 'data': data}}).encode()\n"
            "        self._send(200, body, {'Content-Type': 'application/json'})\n"
            "    def _rec(self, k):\n"
            "        with lock: state['counts'][k] += 1\n"
            "    def do_GET(self):\n"
            "        p = urllib.parse.urlsplit(self.path)\n"
            "        if p.path == '/__state':\n"
            "            with lock:\n"
            "                out = {'counts': dict(state['counts']), 'files': {k: v['data'].decode('utf-8', 'replace') for k, v in state['files'].items()}, 'folder_exists': state['folder_exists'], 'shares': len(state['shares'])}\n"
            "            self._send(200, json.dumps(out).encode(), {'Content-Type': 'application/json'})\n"
            "            return\n"
            "        if p.path == '/ocs/v2.php/cloud/user':\n"
            "            self._rec('GET:user')\n"
            "            return self._ocs({'id': 'alice', 'display-name': 'Alice'})\n"
            "        if p.path == '/ocs/v2.php/cloud/capabilities':\n"
            "            self._rec('GET:capabilities')\n"
            "            with lock: enabled = state['public_links_enabled']\n"
            "            return self._ocs({'capabilities': {'files_sharing': {'api_enabled': True, 'public': {'enabled': enabled, 'password': {'enforced': False}, 'expire_date': {'enforced': False}}}}})\n"
            "        if p.path == '/ocs/v2.php/apps/files_sharing/api/v1/shares':\n"
            "            self._rec('GET:shares')\n"
            "            q = urllib.parse.parse_qs(p.query)\n"
            "            target = q.get('path', [''])[0]\n"
            "            with lock: matching = [s for s in state['shares'] if s['path'] == target]\n"
            "            return self._ocs(matching)\n"
            "        if p.path.startswith('/s/') and p.path.endswith('/download'):\n"
            "            tok = p.path[3:-len('/download')]\n"
            "            with lock:\n"
            "                sh = next((s for s in state['shares'] if s['token'] == tok), None)\n"
            "                rec = state['files'].get('/remote.php/dav/files/alice' + sh['path']) if sh else None\n"
            "            if rec:\n"
            "                self._send(200, rec['data'], {'Content-Type': 'text/plain'})\n"
            "                return\n"
            "            self._send(404)\n"
            "            return\n"
            "        self._send(404)\n"
            "    def do_POST(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        raw = self.rfile.read(n) if n else b''\n"
            "        p = urllib.parse.urlsplit(self.path)\n"
            "        if p.path == '/__ctrl':\n"
            "            body = json.loads(raw.decode()) if raw else {}\n"
            "            with lock:\n"
            "                for key in ('folder_exists', 'public_links_enabled', 'drop_next_put', 'drop_next_propfind', 'fail_next_put_401'):\n"
            "                    if key in body: state[key] = bool(body[key])\n"
            "                if 'replace_file' in body:\n"
            "                    rec = state['files'].get(body['replace_file'])\n"
            "                    if rec:\n"
            "                        rec['etag'] = '\"replaced-etag\"'\n"
            "                        rec['data'] = b'REPLACED'\n"
            "                        rec['size'] = len(rec['data'])\n"
            "            self._send(200, b'{}', {'Content-Type': 'application/json'})\n"
            "            return\n"
            "        if p.path == '/ocs/v2.php/apps/files_sharing/api/v1/shares':\n"
            "            self._rec('POST:shares')\n"
            "            form = dict(urllib.parse.parse_qsl(raw.decode()))\n"
            "            path = form.get('path', '')\n"
            "            with lock:\n"
            "                if not state['public_links_enabled']:\n"
            "                    self._send(403, json.dumps({'ocs': {'meta': {'status': 'failure', 'statuscode': 403, 'message': 'Public link sharing is disabled'}}}).encode(), {'Content-Type': 'application/json'})\n"
            "                    return\n"
            "                rec = state['files'].get('/remote.php/dav/files/alice' + path)\n"
            "                if not rec:\n"
            "                    self._send(404)\n"
            "                    return\n"
            "                state['next_id'] += 1\n"
            "                sid = str(state['next_id'])\n"
            "                share = {'id': sid, 'share_type': 3, 'permissions': 1, 'token': f'tok{sid}', 'password': '', 'label': form.get('label', ''), 'path': path, 'item_source': rec['fileId'], 'expiration': ''}\n"
            "                state['shares'].append(share)\n"
            "            return self._ocs(share)\n"
            "        self._send(404)\n"
            "    def do_DELETE(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        if n: self.rfile.read(n)\n"
            "        p = urllib.parse.urlsplit(self.path)\n"
            "        if p.path.startswith('/remote.php/dav/files/alice/'):\n"
            "            with lock:\n"
            "                rec = state['files'].get(p.path)\n"
            "                if not rec:\n"
            "                    self._send(404)\n"
            "                    return\n"
            "                if_match = self.headers.get('If-Match')\n"
            "                if if_match and if_match != rec['etag']:\n"
            "                    self._send(412)\n"
            "                    return\n"
            "                del state['files'][p.path]\n"
            "            self._send(204)\n"
            "            return\n"
            "        self._send(404)\n"
            "    def do_MKCOL(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        if n: self.rfile.read(n)\n"
            "        self._rec('MKCOL:folder')\n"
            "        with lock: state['folder_exists'] = True\n"
            "        self._send(201)\n"
            "    def do_PROPFIND(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        if n: self.rfile.read(n)\n"
            "        if self.path.rstrip('/') == '/remote.php/dav/files/alice/put.gd':\n"
            "            self._rec('PROPFIND:folder')\n"
            "            with lock: exists = state['folder_exists']\n"
            "            if not exists:\n"
            "                self._send(404)\n"
            "                return\n"
            "            xml = (b'<?xml version=\"1.0\"?><d:multistatus xmlns:d=\"DAV:\" xmlns:oc=\"http://owncloud.org/ns\"><d:response>'\n"
            "                   b'<d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop>'\n"
            "                   b'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>')\n"
            "            self._send(207, xml, {'Content-Type': 'application/xml'})\n"
            "            return\n"
            "        self._rec('PROPFIND:file')\n"
            "        with lock:\n"
            "            drop = state['drop_next_propfind']\n"
            "            if drop: state['drop_next_propfind'] = False\n"
            "        if drop:\n"
            "            self._reset_conn()\n"
            "            return\n"
            "        with lock:\n"
            "            rec = state['files'].get(self.path) if state['folder_exists'] else None\n"
            "        if not rec:\n"
            "            self._send(404)\n"
            "            return\n"
            "        xml = (f'<?xml version=\"1.0\"?><d:multistatus xmlns:d=\"DAV:\" xmlns:oc=\"http://owncloud.org/ns\"><d:response>'\n"
            "               f'<d:propstat><d:prop><d:getetag>{rec[\"etag\"]}</d:getetag>'\n"
            "               f'<d:getcontentlength>{rec[\"size\"]}</d:getcontentlength><oc:fileid>{rec[\"fileId\"]}</oc:fileid></d:prop>'\n"
            "               f'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>').encode()\n"
            "        self._send(207, xml, {'Content-Type': 'application/xml'})\n"
            "    def do_PUT(self):\n"
            "        self._rec('PUT:file')\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        with lock:\n"
            "            drop = state['drop_next_put']\n"
            "            if drop: state['drop_next_put'] = False\n"
            "        if drop:\n"
            "            if n > 0: self.rfile.read(min(n, 4))\n"
            "            self._reset_conn()\n"
            "            return\n"
            "        data = self.rfile.read(n) if n else b''\n"
            "        with lock:\n"
            "            if state['fail_next_put_401']:\n"
            "                state['fail_next_put_401'] = False\n"
            "                self._send(401)\n"
            "                return\n"
            "            if not state['folder_exists']:\n"
            "                self._send(409)\n"
            "                return\n"
            "            if self.headers.get('If-None-Match') == '*' and self.path in state['files']:\n"
            "                self._send(412)\n"
            "                return\n"
            "            state['next_id'] += 1\n"
            "            fid = str(state['next_id'])\n"
            "            etag = f'\"nc-etag-{fid}\"'\n"
            "            state['files'][self.path] = {'size': len(data), 'etag': etag, 'fileId': fid, 'data': data}\n"
            "        self._send(201, b'', {'ETag': etag, 'OC-FileId': f'{int(fid):08d}ocinst'})\n"
            "srv = Server(('127.0.0.1', 0), Handler)\n"
            "print(srv.server_address[1], flush=True)\n"
            "srv.serve_forever()\n";
        QFile sf(scriptPath);
        QVERIFY(sf.open(QIODevice::WriteOnly));
        QCOMPARE(sf.write(serverPy), serverPy.size());
        sf.close();

        QProcess srv;
        struct StopServer { QProcess& p; ~StopServer() { test::stopFixtureServer(p); } } stopSrv{srv};
        const int port = test::startFixtureServer(srv, {scriptPath}).toInt();
        QVERIFY(port > 0);

        const QString base = QStringLiteral("http://127.0.0.1:%1").arg(port);
        const auto getState = [&] {
            int status = 0;
            const auto body = fetch(QUrl(base + QStringLiteral("/__state")), &status);
            Q_ASSERT(status == 200);
            return QJsonDocument::fromJson(body).object();
        };
        const auto postCtrl = [&](const QJsonObject& payload) {
            QNetworkAccessManager nam;
            QNetworkRequest req(QUrl(base + QStringLiteral("/__ctrl")));
            req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
            auto* reply = nam.post(req, QJsonDocument(payload).toJson(QJsonDocument::Compact));
            if (!test::waitFor([&] { return reply->isFinished(); }, 30000)) reply->abort();
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            reply->deleteLater();
            QCOMPARE(status, 200);
        };
        const auto workers = [] { return test::childProcesses("putgd-webdav-worker"); };

        auto settings = dav::nextcloudDefaults();
        settings["server"] = base;
        settings["folder"] = QStringLiteral("put.gd");
        settings["allowInsecureHttp"] = true;
        Destination dest{dav::nextcloudId, "nc-cache", "r1", settings, {{"mode", "session"}, {"reference", QJsonValue::Null}}};
        CredentialStore store;
        store.setSession(dest.profileId, {"alice", "app-pw", dav::binding(settings, dav::nextcloudId, QStringLiteral("alice"))});
        DavProvider provider(store, dav::nextcloudId);

        const auto sess = provider.openSession(dest);

        // Disabled public-link capabilities must NOT be cached so re-enabling works immediately
        // on the same kept worker.
        {
            const auto blocked = upload(provider, dest, artifact(QStringLiteral("nc-disabled.txt"), "blocked"));
            QCOMPARE(blocked.status, QString("failed"));
            QCOMPARE(blocked.error.code, QString("nextcloud_sharing_disabled"));
        }
        const auto keptPid = workers();
        QCOMPARE(keptPid.size(), 1);
        postCtrl({{"public_links_enabled", true}});

        StorageReceipt firstReceipt;
        for (int i = 0; i < 3; ++i) {
            const auto a = artifact(QStringLiteral("nc-%1.txt").arg(i), QByteArray("nc-body-") + QByteArray::number(i));
            NameCheck nc;
            provider.checkName(dest, a.name, [&](NameCheck r) { nc = r; });
            QCOMPARE(nc.status, QString("absent"));
            const auto up = upload(provider, dest, a);
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QVERIFY(!up.receipt.objectReference["fileId"].toString().isEmpty());
            ShareResult sh;
            provider.share(ShareRequest{QStringLiteral("share-%1").arg(i), QStringLiteral("create"), up.receipt, {}, {}, std::make_shared<std::atomic_bool>(false)},
                           [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                           [&](ShareResult r) { sh = r; });
            QVERIFY2(sh.status == QLatin1String("shared"), qPrintable(sh.error.code + ": " + sh.error.message));
            QVERIFY(sh.receipt.directUrl.contains(QStringLiteral("/s/tok")));
            QCOMPARE(workers(), keptPid);
            if (i == 0) firstReceipt = sh.receipt;
        }
        auto counts = getState()["counts"].toObject();
        // 1 user (cached from the first request), 2 capabilities (1 disabled uncached + 1 enabled cached),
        // 1 folder PROPFIND, 6 file PROPFINDs (3 checkName + 3 live pre-share identity checks),
        // 3 GET shares (live pre-share lookups), 3 PUT, 3 POST shares.
        QCOMPARE(counts["GET:user"].toInt(), 1);
        QCOMPARE(counts["GET:capabilities"].toInt(), 2);
        QCOMPARE(counts["PROPFIND:folder"].toInt(), 1);
        QCOMPARE(counts["PROPFIND:file"].toInt(), 6);
        QCOMPARE(counts["GET:shares"].toInt(), 3);
        QCOMPARE(counts["PUT:file"].toInt(), 3);
        QCOMPARE(counts["POST:shares"].toInt(), 3);

        // Safety invariant: a file replaced between upload and share creation gets NO link.
        {
            const auto up = upload(provider, dest, artifact(QStringLiteral("nc-replaced.txt"), "original"));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            postCtrl({{"replace_file", QStringLiteral("/remote.php/dav/files/alice/put.gd/nc-replaced.txt")}});
            ShareResult sh;
            provider.share(ShareRequest{QStringLiteral("share-replaced"), QStringLiteral("create"), up.receipt, {}, {}, std::make_shared<std::atomic_bool>(false)},
                           [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                           [&](ShareResult r) { sh = r; });
            QCOMPARE(sh.status, QString("changed"));
            QVERIFY(sh.receipt.directUrl.isEmpty());
            QCOMPARE(getState()["counts"].toObject()["POST:shares"].toInt(), 3);
            QCOMPARE(workers(), keptPid);
        }

        // Live inspect still runs PROPFIND + GET /shares.
        {
            const auto before = getState()["counts"].toObject();
            ShareResult inspected;
            provider.share(ShareRequest{QStringLiteral("inspect-0"), QStringLiteral("inspect"), firstReceipt, {}, {}, std::make_shared<std::atomic_bool>(false)},
                           [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                           [&](ShareResult r) { inspected = r; });
            QCOMPARE(inspected.status, QString("shared"));
            counts = getState()["counts"].toObject();
            QCOMPARE(counts["PROPFIND:file"].toInt(), before["PROPFIND:file"].toInt() + 1);
            QCOMPARE(counts["GET:shares"].toInt(), before["GET:shares"].toInt() + 1);
            QCOMPARE(workers(), keptPid);
        }

        // Mid-session deleted folder self-heals via MKCOL and retries PUT cleanly.
        postCtrl({{"folder_exists", false}});
        {
            const auto healed = upload(provider, dest, artifact(QStringLiteral("nc-healed.txt"), "healed-body"));
            QVERIFY2(healed.status == QLatin1String("uploaded"), qPrintable(healed.error.code + ": " + healed.error.message));
            const auto st = getState();
            QVERIFY(st["folder_exists"].toBool());
            QCOMPARE(st["counts"].toObject()["MKCOL:folder"].toInt(), 1);
            QCOMPARE(st["files"].toObject()["/remote.php/dav/files/alice/put.gd/nc-healed.txt"].toString(), QString("healed-body"));
            QCOMPARE(workers(), keptPid);
        }

        // Collision: checkName sees present, direct upload returns 412 collision without overwriting.
        {
            NameCheck nc;
            provider.checkName(dest, QStringLiteral("nc-0.txt"), [&](NameCheck r) { nc = r; });
            QCOMPARE(nc.status, QString("present"));
            const auto dup = upload(provider, dest, artifact(QStringLiteral("nc-0.txt"), "OVERWRITE"));
            QCOMPARE(dup.status, QString("collision"));
            QCOMPARE(getState()["files"].toObject()["/remote.php/dav/files/alice/put.gd/nc-0.txt"].toString(), QString("nc-body-0"));
            QCOMPARE(workers(), keptPid);
        }

        // testDestination always probes the server live even while a session has metadata cached.
        {
            const auto before = getState()["counts"].toObject();
            QJsonObject testOut;
            Error testErr;
            provider.testDestination(dest, [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                                     [&](QJsonObject r, Error e) { testOut = r; testErr = e; });
            QVERIFY2(!testErr, qPrintable(testErr.code + ": " + testErr.message));
            QVERIFY(testOut["publicReachable"].toBool());
            QCOMPARE(testOut["cleanupStatus"].toString(), QString("removed"));
            const auto after = getState()["counts"].toObject();
            QCOMPARE(after["GET:user"].toInt(), before["GET:user"].toInt() + 1);
            QCOMPARE(after["GET:capabilities"].toInt(), before["GET:capabilities"].toInt() + 1);
            QVERIFY(after["PROPFIND:folder"].toInt() >= before["PROPFIND:folder"].toInt() + 2);

            postCtrl({{"public_links_enabled", false}});
            QJsonObject disabledOut;
            Error disabledErr;
            provider.testDestination(dest, [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                                     [&](QJsonObject r, Error e) { disabledOut = r; disabledErr = e; });
            QCOMPARE(disabledErr.code, QString("nextcloud_sharing_disabled"));
            postCtrl({{"public_links_enabled", true}});
            QCOMPARE(workers(), keptPid);
        }

        // 401 on the kept worker clears its in-worker SessionCache without respawning the worker.
        {
            const auto before = getState()["counts"].toObject();
            postCtrl({{"fail_next_put_401", true}});
            const auto authFail = upload(provider, dest, artifact(QStringLiteral("nc-401.txt"), "auth-fail"));
            QCOMPARE(authFail.status, QString("failed"));
            QCOMPARE(authFail.error.code, QString("webdav_auth_failed"));
            QCOMPARE(workers(), keptPid);

            const auto after401 = upload(provider, dest, artifact(QStringLiteral("nc-after-401.txt"), "after-401"));
            QVERIFY2(after401.status == QLatin1String("uploaded"), qPrintable(after401.error.code + ": " + after401.error.message));
            QCOMPARE(workers(), keptPid);
            const auto after = getState()["counts"].toObject();
            QCOMPARE(after["GET:user"].toInt(), before["GET:user"].toInt() + 1);
            QCOMPARE(after["GET:capabilities"].toInt(), before["GET:capabilities"].toInt() + 1);
            QCOMPARE(after["PROPFIND:folder"].toInt(), before["PROPFIND:folder"].toInt() + 1);
        }

        // Transport drop (status == 0) on a read clears the in-worker SessionCache without respawning.
        {
            const auto before = getState()["counts"].toObject();
            postCtrl({{"drop_next_propfind", true}});
            NameCheck nc;
            provider.checkName(dest, QStringLiteral("nc-drop-probe.txt"), [&](NameCheck r) { nc = r; });
            QCOMPARE(nc.status, QString("inconclusive"));
            QCOMPARE(workers(), keptPid);

            const auto afterDropProbe = upload(provider, dest, artifact(QStringLiteral("nc-after-drop-probe.txt"), "after-drop-probe"));
            QVERIFY2(afterDropProbe.status == QLatin1String("uploaded"), qPrintable(afterDropProbe.error.code + ": " + afterDropProbe.error.message));
            QCOMPARE(workers(), keptPid);
            const auto after = getState()["counts"].toObject();
            QCOMPARE(after["GET:user"].toInt(), before["GET:user"].toInt() + 1);
            QCOMPARE(after["GET:capabilities"].toInt(), before["GET:capabilities"].toInt() + 1);
            QCOMPARE(after["PROPFIND:folder"].toInt(), before["PROPFIND:folder"].toInt() + 1);
        }

        // Dropped connection mid-PUT leaves no corrupt file and recovers cleanly.
        {
            const auto before = getState()["counts"].toObject();
            postCtrl({{"drop_next_put", true}});
            const auto dropped = upload(provider, dest, artifact(QStringLiteral("nc-drop.txt"), "dropped"));
            QVERIFY(dropped.status == QLatin1String("unknown") || dropped.status == QLatin1String("failed"));
            QVERIFY(!getState()["files"].toObject().contains("/remote.php/dav/files/alice/put.gd/nc-drop.txt"));

            const auto recovered = upload(provider, dest, artifact(QStringLiteral("nc-after-drop.txt"), "after-drop"));
            QVERIFY2(recovered.status == QLatin1String("uploaded"), qPrintable(recovered.error.code + ": " + recovered.error.message));
            const auto after = getState()["counts"].toObject();
            QCOMPARE(after["GET:user"].toInt(), before["GET:user"].toInt() + 1);
            QCOMPARE(after["GET:capabilities"].toInt(), before["GET:capabilities"].toInt() + 1);
        }
    }

    // Verifies Nextcloud chunked upload v2 recovers when the cached target folder was deleted
    // before assembly MOVE (both 409 and 404), recreating the folder via MKCOL and retrying MOVE.
    void nextcloudChunkedUploadHealsDeletedFolder() {
        QTemporaryDir serverDir;
        QVERIFY(serverDir.isValid());
        const QString scriptPath = serverDir.filePath("nc_chunked_server.py");
        const QByteArray serverPy =
            "import collections, http.server, json, socketserver, threading, urllib.parse\n"
            "lock = threading.Lock()\n"
            "state = {'folder_exists': True, 'move_missing_status': 409, 'files': {}, 'chunks': {},\n"
            "         'next_id': 50, 'counts': collections.Counter()}\n"
            "class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):\n"
            "    daemon_threads = True\n"
            "    allow_reuse_address = True\n"
            "class Handler(http.server.BaseHTTPRequestHandler):\n"
            "    protocol_version = 'HTTP/1.1'\n"
            "    def log_message(self, *args): pass\n"
            "    def _send(self, code, body=b'', headers=None):\n"
            "        self.send_response(code)\n"
            "        self.send_header('Content-Length', str(len(body)))\n"
            "        if headers:\n"
            "            for k, v in headers.items(): self.send_header(k, v)\n"
            "        self.end_headers()\n"
            "        if body: self.wfile.write(body)\n"
            "    def _ocs(self, data):\n"
            "        body = json.dumps({'ocs': {'meta': {'status': 'ok', 'statuscode': 200, 'message': 'OK'}, 'data': data}}).encode()\n"
            "        self._send(200, body, {'Content-Type': 'application/json'})\n"
            "    def _rec(self, k):\n"
            "        with lock: state['counts'][k] += 1\n"
            "    def do_GET(self):\n"
            "        p = urllib.parse.urlsplit(self.path)\n"
            "        if p.path == '/__state':\n"
            "            with lock:\n"
            "                out = {'counts': dict(state['counts']), 'files': {k: v['data'].decode('utf-8', 'replace') for k, v in state['files'].items()}, 'folder_exists': state['folder_exists']}\n"
            "            self._send(200, json.dumps(out).encode(), {'Content-Type': 'application/json'})\n"
            "            return\n"
            "        if p.path == '/ocs/v2.php/cloud/user':\n"
            "            self._rec('GET:user')\n"
            "            return self._ocs({'id': 'alice', 'display-name': 'Alice'})\n"
            "        if p.path == '/ocs/v2.php/cloud/capabilities':\n"
            "            self._rec('GET:capabilities')\n"
            "            return self._ocs({'capabilities': {'files_sharing': {'api_enabled': True, 'public': {'enabled': True, 'password': {'enforced': False}, 'expire_date': {'enforced': False}}}}})\n"
            "        self._send(404)\n"
            "    def do_POST(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        raw = self.rfile.read(n) if n else b''\n"
            "        if self.path == '/__ctrl':\n"
            "            body = json.loads(raw.decode()) if raw else {}\n"
            "            with lock:\n"
            "                if 'folder_exists' in body: state['folder_exists'] = bool(body['folder_exists'])\n"
            "                if 'move_missing_status' in body: state['move_missing_status'] = int(body['move_missing_status'])\n"
            "            self._send(200, b'{}', {'Content-Type': 'application/json'})\n"
            "            return\n"
            "        self._send(404)\n"
            "    def do_MKCOL(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        if n: self.rfile.read(n)\n"
            "        if self.path.startswith('/remote.php/dav/uploads/alice/'):\n"
            "            self._rec('MKCOL:chunks')\n"
            "            with lock: state['chunks'][self.path.rstrip('/')] = {}\n"
            "            self._send(201)\n"
            "            return\n"
            "        self._rec('MKCOL:folder')\n"
            "        with lock: state['folder_exists'] = True\n"
            "        self._send(201)\n"
            "    def do_PROPFIND(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        if n: self.rfile.read(n)\n"
            "        if self.path.rstrip('/') == '/remote.php/dav/files/alice/put.gd':\n"
            "            self._rec('PROPFIND:folder')\n"
            "            with lock: exists = state['folder_exists']\n"
            "            if not exists:\n"
            "                self._send(404)\n"
            "                return\n"
            "            xml = (b'<?xml version=\"1.0\"?><d:multistatus xmlns:d=\"DAV:\" xmlns:oc=\"http://owncloud.org/ns\"><d:response>'\n"
            "                   b'<d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop>'\n"
            "                   b'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>')\n"
            "            self._send(207, xml, {'Content-Type': 'application/xml'})\n"
            "            return\n"
            "        self._send(404)\n"
            "    def do_PUT(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        data = self.rfile.read(n) if n else b''\n"
            "        if self.path.startswith('/remote.php/dav/uploads/alice/'):\n"
            "            self._rec('PUT:chunk')\n"
            "            chunk_dir, chunk_name = self.path.rsplit('/', 1)\n"
            "            with lock:\n"
            "                if chunk_dir not in state['chunks']:\n"
            "                    self._send(404)\n"
            "                    return\n"
            "                state['chunks'][chunk_dir][chunk_name] = data\n"
            "            self._send(201)\n"
            "            return\n"
            "        self._rec('PUT:file')\n"
            "        with lock:\n"
            "            if not state['folder_exists']:\n"
            "                self._send(409)\n"
            "                return\n"
            "            state['next_id'] += 1\n"
            "            fid = str(state['next_id'])\n"
            "            etag = f'\"nc-etag-{fid}\"'\n"
            "            state['files'][self.path] = {'size': len(data), 'etag': etag, 'fileId': fid, 'data': data}\n"
            "        self._send(201, b'', {'ETag': etag, 'OC-FileId': f'{int(fid):08d}ocinst'})\n"
            "    def do_MOVE(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        if n: self.rfile.read(n)\n"
            "        self._rec('MOVE:chunk')\n"
            "        chunk_dir = self.path.rsplit('/', 1)[0]\n"
            "        dest_path = urllib.parse.urlsplit(self.headers.get('Destination', '')).path\n"
            "        with lock:\n"
            "            if not state['folder_exists']:\n"
            "                self._send(state['move_missing_status'])\n"
            "                return\n"
            "            parts = state['chunks'].pop(chunk_dir, None)\n"
            "            if parts is None:\n"
            "                self._send(404)\n"
            "                return\n"
            "            if self.headers.get('Overwrite') == 'F' and dest_path in state['files']:\n"
            "                self._send(412)\n"
            "                return\n"
            "            data = b''.join(parts[k] for k in sorted(parts))\n"
            "            state['next_id'] += 1\n"
            "            fid = str(state['next_id'])\n"
            "            etag = f'\"nc-chunk-etag-{fid}\"'\n"
            "            state['files'][dest_path] = {'size': len(data), 'etag': etag, 'fileId': fid, 'data': data}\n"
            "        self._send(201, b'', {'ETag': etag, 'OC-FileId': f'{int(fid):08d}ocinst'})\n"
            "    def do_DELETE(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        if n: self.rfile.read(n)\n"
            "        with lock: state['chunks'].pop(self.path.rstrip('/'), None)\n"
            "        self._send(204)\n"
            "srv = Server(('127.0.0.1', 0), Handler)\n"
            "print(srv.server_address[1], flush=True)\n"
            "srv.serve_forever()\n";
        QFile sf(scriptPath);
        QVERIFY(sf.open(QIODevice::WriteOnly));
        QCOMPARE(sf.write(serverPy), serverPy.size());
        sf.close();

        QProcess srv;
        struct StopServer { QProcess& p; ~StopServer() { test::stopFixtureServer(p); } } stopSrv{srv};
        const int port = test::startFixtureServer(srv, {scriptPath}).toInt();
        QVERIFY(port > 0);

        const QString base = QStringLiteral("http://127.0.0.1:%1").arg(port);
        const auto getState = [&] {
            int status = 0;
            const auto body = fetch(QUrl(base + QStringLiteral("/__state")), &status);
            Q_ASSERT(status == 200);
            return QJsonDocument::fromJson(body).object();
        };
        const auto postCtrl = [&](const QJsonObject& payload) {
            QNetworkAccessManager nam;
            QNetworkRequest req(QUrl(base + QStringLiteral("/__ctrl")));
            req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
            auto* reply = nam.post(req, QJsonDocument(payload).toJson(QJsonDocument::Compact));
            if (!test::waitFor([&] { return reply->isFinished(); }, 30000)) reply->abort();
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            reply->deleteLater();
            QCOMPARE(status, 200);
        };
        const auto workers = [] { return test::childProcesses("putgd-webdav-worker"); };

        auto settings = dav::nextcloudDefaults();
        settings["server"] = base;
        settings["folder"] = QStringLiteral("put.gd");
        settings["allowInsecureHttp"] = true;
        Destination dest{dav::nextcloudId, "nc-chunked", "r1", settings, {{"mode", "session"}, {"reference", QJsonValue::Null}}};
        CredentialStore store;
        store.setSession(dest.profileId, {"alice", "app-pw", dav::binding(settings, dav::nextcloudId, QStringLiteral("alice"))});
        // Low chunk threshold so small synthetic payloads exercise chunked upload v2.
        DavProvider provider(store, dav::nextcloudId, 16, 16);

        const auto sess = provider.openSession(dest);
        const auto warm = upload(provider, dest, artifact(QStringLiteral("warm.txt"), "small-10b!"));
        QVERIFY2(warm.status == QLatin1String("uploaded"), qPrintable(warm.error.code + ": " + warm.error.message));
        const auto keptPid = workers();
        QCOMPARE(keptPid.size(), 1);
        QCOMPARE(getState()["counts"].toObject()["PROPFIND:folder"].toInt(), 1);

        // Folder disappears before chunked assembly MOVE -> server returns 409 -> worker heals via MKCOL and retries MOVE.
        postCtrl({{"folder_exists", false}, {"move_missing_status", 409}});
        {
            const QByteArray body(32, 'A');
            const auto up = upload(provider, dest, artifact(QStringLiteral("chunked-409.bin"), body));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QVERIFY(!up.receipt.objectReference["fileId"].toString().isEmpty());
            QCOMPARE(workers(), keptPid);
            const auto st = getState();
            QVERIFY(st["folder_exists"].toBool());
            const auto counts = st["counts"].toObject();
            QCOMPARE(counts["MKCOL:folder"].toInt(), 1);
            QCOMPARE(counts["MOVE:chunk"].toInt(), 2);
            QCOMPARE(st["files"].toObject()["/remote.php/dav/files/alice/put.gd/chunked-409.bin"].toString(), QString::fromLatin1(body));
        }

        // Folder disappears again before chunked assembly MOVE -> server returns 404 -> worker heals via MKCOL and retries MOVE.
        postCtrl({{"folder_exists", false}, {"move_missing_status", 404}});
        {
            const QByteArray body(32, 'B');
            const auto up = upload(provider, dest, artifact(QStringLiteral("chunked-404.bin"), body));
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
            QVERIFY(!up.receipt.objectReference["fileId"].toString().isEmpty());
            QCOMPARE(workers(), keptPid);
            const auto st = getState();
            QVERIFY(st["folder_exists"].toBool());
            const auto counts = st["counts"].toObject();
            QCOMPARE(counts["MKCOL:folder"].toInt(), 2);
            QCOMPARE(counts["MOVE:chunk"].toInt(), 4);
            QCOMPARE(st["files"].toObject()["/remote.php/dav/files/alice/put.gd/chunked-404.bin"].toString(), QString::fromLatin1(body));
        }
    }

    // Verifies changing password, username/account, or server URL never reuses cached identity,
    // folders, or capabilities — both across DavProvider sessions and inside one kept worker process.
    void credentialAndUrlChangeIsolatesSessionCache() {
        QTemporaryDir serverDir;
        QVERIFY(serverDir.isValid());
        const QString scriptPath = serverDir.filePath("nc_iso_server.py");
        const QByteArray serverPy =
            "import base64, collections, http.server, json, socketserver, threading, urllib.parse\n"
            "ALLOWED = {'alice:pw1': 'alice', 'alice:pw2': 'alice', 'bob:pw2': 'bob'}\n"
            "lock = threading.Lock()\n"
            "state = {'files': {}, 'next_id': 1, 'counts': collections.Counter()}\n"
            "class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):\n"
            "    daemon_threads = True\n"
            "    allow_reuse_address = True\n"
            "class Handler(http.server.BaseHTTPRequestHandler):\n"
            "    protocol_version = 'HTTP/1.1'\n"
            "    def log_message(self, *args): pass\n"
            "    def _send(self, code, body=b'', headers=None):\n"
            "        self.send_response(code)\n"
            "        self.send_header('Content-Length', str(len(body)))\n"
            "        if headers:\n"
            "            for k, v in headers.items(): self.send_header(k, v)\n"
            "        self.end_headers()\n"
            "        if body: self.wfile.write(body)\n"
            "    def _ocs(self, data):\n"
            "        body = json.dumps({'ocs': {'meta': {'status': 'ok', 'statuscode': 200, 'message': 'OK'}, 'data': data}}).encode()\n"
            "        self._send(200, body, {'Content-Type': 'application/json'})\n"
            "    def _auth(self):\n"
            "        h = self.headers.get('Authorization', '')\n"
            "        if not h.startswith('Basic '): return None, None\n"
            "        raw = base64.b64decode(h[6:]).decode('utf-8')\n"
            "        uid = ALLOWED.get(raw)\n"
            "        return (raw, uid) if uid else (None, None)\n"
            "    def _rec(self, k):\n"
            "        with lock: state['counts'][k] += 1\n"
            "    def do_GET(self):\n"
            "        p = urllib.parse.urlsplit(self.path)\n"
            "        if p.path == '/__state':\n"
            "            with lock:\n"
            "                out = {'counts': dict(state['counts']), 'files': {f'{k[0]}:{k[1]}': v['data'].decode('utf-8', 'replace') for k, v in state['files'].items()}}\n"
            "            self._send(200, json.dumps(out).encode(), {'Content-Type': 'application/json'})\n"
            "            return\n"
            "        auth, uid = self._auth()\n"
            "        if not uid:\n"
            "            self._send(401)\n"
            "            return\n"
            "        if p.path == '/ocs/v2.php/cloud/user':\n"
            "            self._rec('GET:user')\n"
            "            self._rec('GET:user:' + auth)\n"
            "            return self._ocs({'id': uid, 'display-name': uid.title()})\n"
            "        if p.path == '/ocs/v2.php/cloud/capabilities':\n"
            "            self._rec('GET:capabilities')\n"
            "            self._rec('GET:capabilities:' + auth)\n"
            "            return self._ocs({'capabilities': {'files_sharing': {'api_enabled': True, 'public': {'enabled': True, 'password': {'enforced': False}, 'expire_date': {'enforced': False}}}}})\n"
            "        self._send(404)\n"
            "    def do_PROPFIND(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        if n: self.rfile.read(n)\n"
            "        auth, uid = self._auth()\n"
            "        if not uid:\n"
            "            self._send(401)\n"
            "            return\n"
            "        if self.path.rstrip('/') == f'/remote.php/dav/files/{uid}/put.gd':\n"
            "            self._rec('PROPFIND:folder')\n"
            "            self._rec('PROPFIND:folder:' + auth)\n"
            "            xml = (b'<?xml version=\"1.0\"?><d:multistatus xmlns:d=\"DAV:\" xmlns:oc=\"http://owncloud.org/ns\"><d:response>'\n"
            "                   b'<d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop>'\n"
            "                   b'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>')\n"
            "            self._send(207, xml, {'Content-Type': 'application/xml'})\n"
            "            return\n"
            "        self._send(404)\n"
            "    def do_PUT(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        data = self.rfile.read(n) if n else b''\n"
            "        auth, uid = self._auth()\n"
            "        if not uid:\n"
            "            self._send(401)\n"
            "            return\n"
            "        if not self.path.startswith(f'/remote.php/dav/files/{uid}/put.gd/'):\n"
            "            self._send(403)\n"
            "            return\n"
            "        self._rec('PUT:file:' + auth)\n"
            "        with lock:\n"
            "            state['next_id'] += 1\n"
            "            fid = str(state['next_id'])\n"
            "            etag = f'\"iso-etag-{fid}\"'\n"
            "            state['files'][(uid, self.path)] = {'size': len(data), 'etag': etag, 'fileId': fid, 'data': data}\n"
            "        self._send(201, b'', {'ETag': etag, 'OC-FileId': f'{int(fid):08d}ocinst'})\n"
            "srv = Server(('127.0.0.1', 0), Handler)\n"
            "print(srv.server_address[1], flush=True)\n"
            "srv.serve_forever()\n";
        QFile sf(scriptPath);
        QVERIFY(sf.open(QIODevice::WriteOnly));
        QCOMPARE(sf.write(serverPy), serverPy.size());
        sf.close();

        QProcess srv1, srv2;
        struct StopServers { QProcess& a; QProcess& b; ~StopServers() { test::stopFixtureServer(a); test::stopFixtureServer(b); } } stopSrvs{srv1, srv2};
        const int port1 = test::startFixtureServer(srv1, {scriptPath}).toInt();
        const int port2 = test::startFixtureServer(srv2, {scriptPath}).toInt();
        QVERIFY(port1 > 0);
        QVERIFY(port2 > 0);

        const QString base1 = QStringLiteral("http://127.0.0.1:%1").arg(port1);
        const QString base2 = QStringLiteral("http://127.0.0.1:%1").arg(port2);
        const auto getState = [](const QString& base) {
            int status = 0;
            const auto body = fetch(QUrl(base + QStringLiteral("/__state")), &status);
            Q_ASSERT(status == 200);
            return QJsonDocument::fromJson(body).object();
        };
        const auto workers = [] { return test::childProcesses("putgd-webdav-worker"); };

        auto settings1 = dav::nextcloudDefaults();
        settings1["server"] = base1;
        settings1["folder"] = QStringLiteral("put.gd");
        settings1["allowInsecureHttp"] = true;
        Destination dest1{dav::nextcloudId, "iso-p1", "r1", settings1, {{"mode", "session"}, {"reference", QJsonValue::Null}}};

        auto settings2 = settings1;
        settings2["server"] = base2;
        Destination dest2{dav::nextcloudId, "iso-p2", "r1", settings2, {{"mode", "session"}, {"reference", QJsonValue::Null}}};

        // Part A: DavProvider isolates password, username, and URL changes across sessions.
        {
            CredentialStore store;
            store.setSession(dest1.profileId, {"alice", "pw1", dav::binding(settings1, dav::nextcloudId, QStringLiteral("alice"))});
            store.setSession(dest2.profileId, {"bob", "pw2", dav::binding(settings2, dav::nextcloudId, QStringLiteral("bob"))});
            DavProvider provider(store, dav::nextcloudId);

            const auto sess1 = provider.openSession(dest1);
            QCOMPARE(upload(provider, dest1, artifact(QStringLiteral("p1-a1.txt"), "a1")).status, QString("uploaded"));
            QCOMPARE(upload(provider, dest1, artifact(QStringLiteral("p1-a2.txt"), "a2")).status, QString("uploaded"));
            auto c1 = getState(base1)["counts"].toObject();
            QCOMPARE(c1["GET:user:alice:pw1"].toInt(), 1);
            QCOMPARE(c1["GET:capabilities:alice:pw1"].toInt(), 1);
            QCOMPARE(c1["PROPFIND:folder:alice:pw1"].toInt(), 1);

            // Change password only.
            store.setSession(dest1.profileId, {"alice", "pw2", dav::binding(settings1, dav::nextcloudId, QStringLiteral("alice"))});
            QCOMPARE(upload(provider, dest1, artifact(QStringLiteral("p1-a3.txt"), "a3")).status, QString("uploaded"));
            c1 = getState(base1)["counts"].toObject();
            QCOMPARE(c1["GET:user:alice:pw2"].toInt(), 1);
            QCOMPARE(c1["GET:capabilities:alice:pw2"].toInt(), 1);
            QCOMPARE(c1["PROPFIND:folder:alice:pw2"].toInt(), 1);

            // Change username/account only (same password).
            store.setSession(dest1.profileId, {"bob", "pw2", dav::binding(settings1, dav::nextcloudId, QStringLiteral("bob"))});
            QCOMPARE(upload(provider, dest1, artifact(QStringLiteral("p1-b1.txt"), "b1")).status, QString("uploaded"));
            c1 = getState(base1)["counts"].toObject();
            QCOMPARE(c1["GET:user:bob:pw2"].toInt(), 1);
            QCOMPARE(c1["GET:capabilities:bob:pw2"].toInt(), 1);
            QCOMPARE(c1["PROPFIND:folder:bob:pw2"].toInt(), 1);
            QVERIFY(getState(base1)["files"].toObject().contains("bob:/remote.php/dav/files/bob/put.gd/p1-b1.txt"));

            // Change server URL only (same username/password).
            const auto sess2 = provider.openSession(dest2);
            QCOMPARE(upload(provider, dest2, artifact(QStringLiteral("p2-b1.txt"), "b2")).status, QString("uploaded"));
            const auto c2 = getState(base2)["counts"].toObject();
            QCOMPARE(c2["GET:user:bob:pw2"].toInt(), 1);
            QCOMPARE(c2["GET:capabilities:bob:pw2"].toInt(), 1);
            QCOMPARE(c2["PROPFIND:folder:bob:pw2"].toInt(), 1);
        }
        QVERIFY(workers().isEmpty());

        // Part B: Direct in-worker SessionCache::ensureIdentity isolation on ONE kept worker PID.
        {
            worker::SessionPool pool(1);
            const QString key = QStringLiteral("forced-same-worker");
            const auto directSess = pool.openSession(key);
            const worker::ExchangePolicy policy{
                QStringLiteral("webdav"), QStringLiteral("Nextcloud"), QStringLiteral("Nextcloud"),
                QStringLiteral("webdav_transport_unknown"), QStringLiteral("start"), QStringLiteral("stalled"),
                QStringLiteral("missing"), {QStringLiteral("upload"), QStringLiteral("remove"), QStringLiteral("share"), QStringLiteral("testDestination")},
                true, true, {}};
            std::atomic_bool stopping{false};
            const auto directUpload = [&](const Destination& d, const QString& user, const QString& pass, const QString& uid, const Artifact& a) {
                QJsonObject params{
                    {"schemaVersion", 1},
                    {"method", QStringLiteral("upload")},
                    {"destination", d.toJson()},
                    {"binding", dav::parseBinding(dav::binding(d.settings, dav::nextcloudId, uid))},
                    {"credentials", QJsonObject{{"user", user}, {"password", pass}}},
                    {"artifact", a.toJson()},
                    {"candidate", a.name},
                    {"publicationId", QUuid::createUuid().toString(QUuid::WithoutBraces)},
                    {"condition", QStringLiteral("absent")},
                    {"chunkThresholdBytes", double(dav::chunkThresholdBytes)},
                    {"chunkBytes", double(dav::chunkBytes)},
                };
                Error err;
                bool uncertain = false;
                const auto final = pool.exchange(DavProvider::workerPath(), QStringLiteral("upload"), std::move(params), 60000,
                                                 policy, stopping, err, &uncertain, key, key, key, true, {}, {},
                                                 [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); });
                QVERIFY2(!err, qPrintable(err.code + ": " + err.message));
                QVERIFY(final["ok"].toBool());
                QCOMPARE(final["result"].toObject()["status"].toString(), QString("uploaded"));
            };

            const auto base1Start = getState(base1)["counts"].toObject();
            const auto base2Start = getState(base2)["counts"].toObject();

            // Cold populate on single kept worker.
            directUpload(dest1, QStringLiteral("alice"), QStringLiteral("pw1"), QStringLiteral("alice"), artifact(QStringLiteral("w-a1.txt"), "wa1"));
            const auto keptPid = workers();
            QCOMPARE(keptPid.size(), 1);
            auto c1 = getState(base1)["counts"].toObject();
            QCOMPARE(c1["GET:user:alice:pw1"].toInt(), base1Start["GET:user:alice:pw1"].toInt() + 1);
            QCOMPARE(c1["GET:capabilities:alice:pw1"].toInt(), base1Start["GET:capabilities:alice:pw1"].toInt() + 1);
            QCOMPARE(c1["PROPFIND:folder:alice:pw1"].toInt(), base1Start["PROPFIND:folder:alice:pw1"].toInt() + 1);

            // Same credentials + URL hits the worker's SessionCache.
            directUpload(dest1, QStringLiteral("alice"), QStringLiteral("pw1"), QStringLiteral("alice"), artifact(QStringLiteral("w-a2.txt"), "wa2"));
            QCOMPARE(workers(), keptPid);
            c1 = getState(base1)["counts"].toObject();
            QCOMPARE(c1["GET:user:alice:pw1"].toInt(), base1Start["GET:user:alice:pw1"].toInt() + 1);
            QCOMPARE(c1["GET:capabilities:alice:pw1"].toInt(), base1Start["GET:capabilities:alice:pw1"].toInt() + 1);
            QCOMPARE(c1["PROPFIND:folder:alice:pw1"].toInt(), base1Start["PROPFIND:folder:alice:pw1"].toInt() + 1);

            // Password change invalidates SessionCache inside the SAME worker process.
            directUpload(dest1, QStringLiteral("alice"), QStringLiteral("pw2"), QStringLiteral("alice"), artifact(QStringLiteral("w-a3.txt"), "wa3"));
            QCOMPARE(workers(), keptPid);
            c1 = getState(base1)["counts"].toObject();
            QCOMPARE(c1["GET:user:alice:pw2"].toInt(), base1Start["GET:user:alice:pw2"].toInt() + 1);
            QCOMPARE(c1["GET:capabilities:alice:pw2"].toInt(), base1Start["GET:capabilities:alice:pw2"].toInt() + 1);
            QCOMPARE(c1["PROPFIND:folder:alice:pw2"].toInt(), base1Start["PROPFIND:folder:alice:pw2"].toInt() + 1);

            // Username/account change invalidates SessionCache inside the SAME worker process.
            directUpload(dest1, QStringLiteral("bob"), QStringLiteral("pw2"), QStringLiteral("bob"), artifact(QStringLiteral("w-b1.txt"), "wb1"));
            QCOMPARE(workers(), keptPid);
            c1 = getState(base1)["counts"].toObject();
            QCOMPARE(c1["GET:user:bob:pw2"].toInt(), base1Start["GET:user:bob:pw2"].toInt() + 1);
            QCOMPARE(c1["GET:capabilities:bob:pw2"].toInt(), base1Start["GET:capabilities:bob:pw2"].toInt() + 1);
            QCOMPARE(c1["PROPFIND:folder:bob:pw2"].toInt(), base1Start["PROPFIND:folder:bob:pw2"].toInt() + 1);

            // Server URL change (same username + password) invalidates SessionCache inside the SAME worker process.
            directUpload(dest2, QStringLiteral("bob"), QStringLiteral("pw2"), QStringLiteral("bob"), artifact(QStringLiteral("w-s2-b1.txt"), "wb2"));
            QCOMPARE(workers(), keptPid);
            const auto c2 = getState(base2)["counts"].toObject();
            QCOMPARE(c2["GET:user:bob:pw2"].toInt(), base2Start["GET:user:bob:pw2"].toInt() + 1);
            QCOMPARE(c2["GET:capabilities:bob:pw2"].toInt(), base2Start["GET:capabilities:bob:pw2"].toInt() + 1);
            QCOMPARE(c2["PROPFIND:folder:bob:pw2"].toInt(), base2Start["PROPFIND:folder:bob:pw2"].toInt() + 1);
        }
        QVERIFY(workers().isEmpty());
    }
    // #4390: when an https:// public link redirects down to http://, Test upload and link reports
    // that put.gd refused the redirect instead of a generic HTTP 30x error.
    void testDestinationExplainsRefusedHttpsToHttpRedirect() {
        QTemporaryDir serverDir;
        QVERIFY(serverDir.isValid());
        const auto openssl = QStandardPaths::findExecutable("openssl");
        QVERIFY2(!openssl.isEmpty(), "openssl is required to generate the loopback TLS certificate");
        const QString certPath = serverDir.filePath("cert.pem");
        const QString keyPath = serverDir.filePath("key.pem");
        QProcess makeCert;
        makeCert.start(openssl, {"req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes",
            "-days", "2", "-subj", "/CN=putgd-dav-test", "-addext", "subjectAltName=IP:127.0.0.1",
            "-keyout", keyPath, "-out", certPath});
        QVERIFY(makeCert.waitForFinished(30000));
        QCOMPARE(makeCert.exitStatus(), QProcess::NormalExit);
        QCOMPARE(makeCert.exitCode(), 0);

        const bool hadCa = qEnvironmentVariableIsSet("PUTGD_CA_BUNDLE");
        const QByteArray previousCa = qgetenv("PUTGD_CA_BUNDLE");
        qputenv("PUTGD_CA_BUNDLE", certPath.toLocal8Bit());
        const auto restoreCa = qScopeGuard([&] {
            if (hadCa) qputenv("PUTGD_CA_BUNDLE", previousCa);
            else qunsetenv("PUTGD_CA_BUNDLE");
        });

        const QString scriptPath = serverDir.filePath("dav_https_redirect.py");
        const QByteArray serverPy =
            "import base64, http.server, socketserver, ssl, sys\n"
            "cert_path, key_path = sys.argv[1], sys.argv[2]\n"
            "files = {}\n"
            "class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):\n"
            "    daemon_threads = True\n"
            "class Handler(http.server.BaseHTTPRequestHandler):\n"
            "    protocol_version = 'HTTP/1.1'\n"
            "    def log_message(self, *args): pass\n"
            "    def _send(self, code, body=b'', headers=None):\n"
            "        self.send_response(code)\n"
            "        self.send_header('Content-Length', str(len(body)))\n"
            "        if headers:\n"
            "            for k, v in headers.items(): self.send_header(k, v)\n"
            "        self.end_headers()\n"
            "        if body: self.wfile.write(body)\n"
            "    def _auth(self):\n"
            "        h = self.headers.get('Authorization', '')\n"
            "        if not h.startswith('Basic '): return ''\n"
            "        return base64.b64decode(h[6:]).decode('utf-8')\n"
            "    def do_GET(self):\n"
            "        if self.path == '/status.php':\n"
            "            self._send(404)\n"
            "            return\n"
            "        if self.path.startswith('/dav/'):\n"
            "            port = self.server.server_address[1]\n"
            "            self._send(302, b'', {'Location': f'http://127.0.0.1:{port}{self.path}'})\n"
            "            return\n"
            "        self._send(404)\n"
            "    def do_PROPFIND(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        if n: self.rfile.read(n)\n"
            "        if self._auth() != 'alice:secret1':\n"
            "            self._send(401)\n"
            "            return\n"
            "        if self.path in ('/dav', '/dav/'):\n"
            "            xml = (b'<?xml version=\"1.0\"?><d:multistatus xmlns:d=\"DAV:\"><d:response>'\n"
            "                   b'<d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop>'\n"
            "                   b'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>')\n"
            "            self._send(207, xml, {'Content-Type': 'application/xml'})\n"
            "            return\n"
            "        rec = files.get(self.path)\n"
            "        if not rec:\n"
            "            self._send(404)\n"
            "            return\n"
            "        xml = (f'<?xml version=\"1.0\"?><d:multistatus xmlns:d=\"DAV:\"><d:response>'\n"
            "               f'<d:propstat><d:prop><d:getetag>{rec[\"etag\"]}</d:getetag>'\n"
            "               f'<d:getcontentlength>{rec[\"size\"]}</d:getcontentlength></d:prop>'\n"
            "               f'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>').encode()\n"
            "        self._send(207, xml, {'Content-Type': 'application/xml'})\n"
            "    def do_PUT(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        data = self.rfile.read(n) if n else b''\n"
            "        if self._auth() != 'alice:secret1':\n"
            "            self._send(401)\n"
            "            return\n"
            "        if self.headers.get('If-None-Match') == '*' and self.path in files:\n"
            "            self._send(412)\n"
            "            return\n"
            "        etag = '\"etag-1\"'\n"
            "        files[self.path] = {'size': len(data), 'etag': etag}\n"
            "        self._send(201, b'', {'ETag': etag})\n"
            "    def do_DELETE(self):\n"
            "        if self._auth() != 'alice:secret1':\n"
            "            self._send(401)\n"
            "            return\n"
            "        rec = files.get(self.path)\n"
            "        if not rec:\n"
            "            self._send(404)\n"
            "            return\n"
            "        if self.headers.get('If-Match') != rec['etag']:\n"
            "            self._send(412)\n"
            "            return\n"
            "        del files[self.path]\n"
            "        self._send(200)\n"
            "srv = Server(('127.0.0.1', 0), Handler)\n"
            "ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)\n"
            "ctx.load_cert_chain(cert_path, key_path)\n"
            "srv.socket = ctx.wrap_socket(srv.socket, server_side=True)\n"
            "print(srv.server_address[1], flush=True)\n"
            "srv.serve_forever()\n";
        QFile sf(scriptPath);
        QVERIFY(sf.open(QIODevice::WriteOnly));
        QCOMPARE(sf.write(serverPy), serverPy.size());
        sf.close();

        QProcess srv;
        struct StopServer { QProcess& p; ~StopServer() { test::stopFixtureServer(p); } } stopSrv{srv};
        const int port = test::startFixtureServer(srv, {scriptPath, certPath, keyPath}).toInt();
        QVERIFY(port > 0);

        auto settings = dav::webdavDefaults();
        settings["address"] = QStringLiteral("https://127.0.0.1:%1/dav/").arg(port);
        Destination dest{dav::webdavId, "dav-https-redirect", "r1", settings, {{"mode", "session"}, {"reference", QJsonValue::Null}}};
        CredentialStore store;
        store.setSession(dest.profileId, {"alice", "secret1", dav::binding(settings, dav::webdavId)});
        DavProvider provider(store, dav::webdavId);

        QJsonObject result;
        Error error;
        provider.testDestination(dest,
            [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
            [&](QJsonObject r, Error e) { result = r; error = e; });
        QCOMPARE(error.code, QStringLiteral("public_url_unreachable"));
        QVERIFY2(error.message.contains("redirects to an address put.gd doesn't follow"), qPrintable(error.message));
        QVERIFY2(!error.message.contains("HTTP 302"), qPrintable(error.message));
        QCOMPARE(result["cleanupStatus"].toString(), QStringLiteral("removed"));
    }
    // #4426: a WebDAV server that ignores If-None-Match. The second of two overlapping uploads of one name checks it while
    // the first is still being sent; neither may replace the other, nor claim the other's file as its own.
    void overlappingUploadsOfOneNameKeepBothFiles_data() {
        QTest::addColumn<QByteArray>("secondBytes");
        QTest::newRow("different") << QByteArray("second");
        QTest::newRow("identical") << QByteArray("first");
    }
    void overlappingUploadsOfOneNameKeepBothFiles() {
        QFETCH(QByteArray, secondBytes);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray serverPy = R"PY(
import http.server, json, threading
lock = threading.Lock()
release = threading.Event()
state = {'files': {}, 'checks': 0, 'puts': 0}
class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, *args): pass
    def reply(self, code, body=b'', headers={}):
        self.send_response(code)
        self.send_header('Content-Length', str(len(body)))
        for k, v in headers.items(): self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)
    def do_GET(self):
        if self.path == '/__release': release.set()
        with lock: body = state['files'].get(self.path) or json.dumps(state)
        self.reply(200, body.encode())
    def do_PROPFIND(self):
        self.rfile.read(int(self.headers.get('Content-Length', '0')))
        if self.path in ('/dav', '/dav/'): prop = '<d:resourcetype><d:collection/></d:resourcetype>'
        else:
            with lock:
                state['checks'] += 1
                data = state['files'].get(self.path)
            if data is None: return self.reply(404)
            prop = f'<d:getetag>"{data}"</d:getetag><d:getcontentlength>{len(data)}</d:getcontentlength>'
        self.reply(207, ('<?xml version="1.0"?><d:multistatus xmlns:d="DAV:"><d:response><d:propstat><d:prop>' + prop +
                         '</d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>').encode(), {'Content-Type': 'application/xml'})
    def do_PUT(self):
        data = self.rfile.read(int(self.headers.get('Content-Length', '0'))).decode()
        with lock:
            state['puts'] += 1
            held = state['puts'] == 1
        if held: release.wait(30)
        with lock: state['files'][self.path] = data
        self.reply(201, headers={'ETag': f'"{data}"'})
srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
print(srv.server_address[1], flush=True)
srv.serve_forever()
)PY";
        QFile script(dir.filePath("dav_ignoring_server.py"));
        QVERIFY(script.open(QIODevice::WriteOnly));
        QCOMPARE(script.write(serverPy), serverPy.size());
        script.close();
        QProcess srv;
        struct StopServer { QProcess& p; ~StopServer() { test::stopFixtureServer(p); } } stopSrv{srv};
        const auto port = test::startFixtureServer(srv, {script.fileName()});
        QVERIFY(!port.isEmpty());
        const QString base = "http://127.0.0.1:" + QString::fromUtf8(port);
        const auto state = [&] { return QJsonDocument::fromJson(fetch(QUrl(base + "/__state"))).object(); };

        auto address = dav::webdavDefaults();
        address["address"] = base + "/dav/";
        address["allowInsecureHttp"] = true;
        CredentialStore store;
        store.setSession("test", {"alice", "synthetic", dav::binding(address, dav::webdavId)});
        ProviderRegistry registry;
        registry.add(dav::webdavId, std::make_shared<DavProvider>(store, dav::webdavId));
        SettingsService settings(dir.filePath("config.json"), [&](auto id, auto value) { return registry.validate(id, value); });
        auto doc = test::configuration(dir.path());
        doc["profiles"] = QJsonArray{QJsonObject{{"id", "test"}, {"label", "Synthetic WebDAV"}, {"provider", dav::webdavId}, {"settings", address},
                                                 {"credentials", QJsonObject{{"mode", "session"}, {"reference", QJsonValue::Null}}}}};
        auto naming = doc["naming"].toObject();
        naming["mode"] = "original";
        naming["collisionPolicy"] = "rename";
        doc["naming"] = naming;
        const auto saved = settings.save(doc, {});
        QVERIFY2(saved, qPrintable(saved.error.code));
        test::Source source;
        OperationService operations(dir.filePath("data"), settings, registry, source);
        PUTGD_TRY_VERIFY(operations.ready());
        const auto start = [&](const QString& label, const QByteArray& bytes) {
            const auto folder = dir.filePath(label);
            QDir().mkpath(folder);
            source.payload.kind = "files";
            source.payload.files = {test::fixture(folder, "capture.txt", bytes)};
            QString id;
            operations.invoke("clipboard", [&](auto error, auto value) { if (!error) id = value["operationId"].toString(); });
            return test::waitFor([&] { return !id.isEmpty(); }, 5000) ? id : QString();
        };
        const auto first = start("one", "first");
        QVERIFY(!first.isEmpty());
        PUTGD_TRY_COMPARE(state()["puts"].toInt(), 1);
        const auto second = start("two", secondBytes);
        QVERIFY(!second.isEmpty());
        PUTGD_TRY_COMPARE(state()["checks"].toInt(), 2);
        fetch(QUrl(base + "/__release"));
        PUTGD_TRY_COMPARE(operations.diagnostics()["activeOperations"].toInt(), 0);
        HistoryStore journal(operations.databasePath());
        const auto one = journal.operation(first).items[0], two = journal.operation(second).items[0];
        QCOMPARE(one.uploadStatus, QString("uploaded"));
        QCOMPARE(two.uploadStatus, QString("uploaded"));
        const auto files = state()["files"].toObject();
        QCOMPARE(files["/dav/" + one.candidate].toString(), QString("first"));
        QCOMPARE(files["/dav/" + two.candidate].toString(), QString::fromUtf8(secondBytes));
        QCOMPARE(one.candidate, QString("capture.txt"));
        QVERIFY(two.candidate != one.candidate);
        QCOMPARE(state()["puts"].toInt(), 2);
        // Each name check and each receipt asks once: the second upload checks its name, checks it again, then the new one.
        QCOMPARE(state()["checks"].toInt(), 6);
        operations.shutdown();
    }
};
QTEST_GUILESS_MAIN(DavIntegrationTest)
#include "test_dav.moc"

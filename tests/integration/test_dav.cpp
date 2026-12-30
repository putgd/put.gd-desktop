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
#include <QCryptographicHash>
#include <QFile>
#include <QJsonDocument>
#include <QProcess>
#include <QNetworkAccessManager>
#include <QNetworkReply>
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

    // Verifies plain WebDAV skips redundant post-PUT PROPFIND (oc-fileid is Nextcloud-only),
    // caches verified folder per session, preserves collision protection, and resets cache on
    // folder deletion and dropped connections.
    void webdavSessionCachesFolderAndRecoversOnErrors() {
        QTemporaryDir serverDir;
        QVERIFY(serverDir.isValid());
        const QString scriptPath = serverDir.filePath("dav_cache_server.py");
        const QByteArray serverPy =
            "import collections, http.server, json, socketserver, struct, threading\n"
            "lock = threading.Lock()\n"
            "state = {'folder_exists': True, 'drop_next_put': False, 'files': {}, 'counts': collections.Counter()}\n"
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
            "    def _record(self, key):\n"
            "        with lock: state['counts'][key] += 1\n"
            "    def do_GET(self):\n"
            "        if self.path == '/__state':\n"
            "            with lock:\n"
            "                out = {'counts': dict(state['counts']), 'files': {k: v['data'].decode('utf-8', 'replace') for k, v in state['files'].items()}, 'folder_exists': state['folder_exists']}\n"
            "            self._send(200, json.dumps(out).encode(), {'Content-Type': 'application/json'})\n"
            "            return\n"
            "        self._send(404)\n"
            "    def do_POST(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        body = json.loads(self.rfile.read(n).decode()) if n else {}\n"
            "        if self.path == '/__ctrl':\n"
            "            with lock:\n"
            "                if 'folder_exists' in body: state['folder_exists'] = bool(body['folder_exists'])\n"
            "                if 'drop_next_put' in body: state['drop_next_put'] = bool(body['drop_next_put'])\n"
            "            self._send(200, b'{}', {'Content-Type': 'application/json'})\n"
            "            return\n"
            "        self._send(404)\n"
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
            "            exists = state['folder_exists']\n"
            "            rec = state['files'].get(self.path) if exists else None\n"
            "        if not rec:\n"
            "            self._send(404)\n"
            "            return\n"
            "        xml = (f'<?xml version=\"1.0\"?><d:multistatus xmlns:d=\"DAV:\"><d:response>'\n"
            "               f'<d:propstat><d:prop><d:getetag>{rec[\"etag\"]}</d:getetag>'\n"
            "               f'<d:getcontentlength>{rec[\"size\"]}</d:getcontentlength></d:prop>'\n"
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
            "            try: self.connection.setsockopt(1, 13, struct.pack('ii', 1, 0))\n"
            "            except OSError: pass\n"
            "            self.close_connection = True\n"
            "            self.connection.close()\n"
            "            return\n"
            "        data = self.rfile.read(n) if n else b''\n"
            "        with lock:\n"
            "            if not state['folder_exists']:\n"
            "                self._send(409)\n"
            "                return\n"
            "            if self.headers.get('If-None-Match') == '*' and self.path in state['files']:\n"
            "                self._send(412)\n"
            "                return\n"
            "            etag = f'\"etag-{len(state[\"files\"]) + 1}\"'\n"
            "            state['files'][self.path] = {'size': len(data), 'etag': etag, 'data': data}\n"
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

        auto settings = dav::webdavDefaults();
        settings["address"] = base + QStringLiteral("/dav/");
        settings["allowInsecureHttp"] = true;
        Destination dest{dav::webdavId, "dav-cache", "r1", settings, {{"mode", "session"}, {"reference", QJsonValue::Null}}};
        CredentialStore store;
        store.setSession(dest.profileId, {"alice", "secret1", dav::binding(settings, dav::webdavId)});
        DavProvider provider(store, dav::webdavId);

        const auto sess = provider.openSession(dest);
        for (int i = 0; i < 3; ++i) {
            const auto a = artifact(QStringLiteral("file-%1.txt").arg(i), QByteArray("payload-") + QByteArray::number(i));
            NameCheck nc;
            provider.checkName(dest, a.name, [&](NameCheck r) { nc = r; });
            QCOMPARE(nc.status, QString("absent"));
            const auto up = upload(provider, dest, a);
            QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
        }
        auto counts = getState()["counts"].toObject();
        // Folder checked once across all 3 uploads; 0 post-PUT PROPFINDs (only 3 checkName PROPFINDs).
        QCOMPARE(counts["PROPFIND:folder"].toInt(), 1);
        QCOMPARE(counts["PROPFIND:file"].toInt(), 3);
        QCOMPARE(counts["PUT:file"].toInt(), 3);

        // Collision: checkName sees present, direct PUT returns 412 collision without overwriting.
        {
            NameCheck nc;
            provider.checkName(dest, QStringLiteral("file-0.txt"), [&](NameCheck r) { nc = r; });
            QCOMPARE(nc.status, QString("present"));
            const auto dup = upload(provider, dest, artifact(QStringLiteral("file-0.txt"), "OVERWRITE"));
            QCOMPARE(dup.status, QString("collision"));
            QCOMPARE(getState()["files"].toObject()["/dav/file-0.txt"].toString(), QString("payload-0"));
        }

        // Mid-session deleted folder: PUT fails with 409 -> webdav_folder_missing & cache invalidated.
        postCtrl({{"folder_exists", false}});
        {
            const auto missing = upload(provider, dest, artifact(QStringLiteral("file-missing.txt"), "nope"));
            QCOMPARE(missing.status, QString("failed"));
            QCOMPARE(missing.error.code, QString("webdav_folder_missing"));
        }
        postCtrl({{"folder_exists", true}});
        {
            const auto recovered = upload(provider, dest, artifact(QStringLiteral("file-3.txt"), "after-recreate"));
            QVERIFY2(recovered.status == QLatin1String("uploaded"), qPrintable(recovered.error.code));
        }
        counts = getState()["counts"].toObject();
        QCOMPARE(counts["PROPFIND:folder"].toInt(), 2);

        // Dropped connection mid-PUT: returns unknown/failed, leaves no corrupt file, resets session cache.
        postCtrl({{"drop_next_put", true}});
        {
            const auto dropped = upload(provider, dest, artifact(QStringLiteral("file-drop.txt"), "dropped-payload"));
            QVERIFY(dropped.status == QLatin1String("unknown") || dropped.status == QLatin1String("failed"));
            QVERIFY(!getState()["files"].toObject().contains("/dav/file-drop.txt"));
        }
        {
            const auto afterDrop = upload(provider, dest, artifact(QStringLiteral("file-4.txt"), "after-drop"));
            QVERIFY2(afterDrop.status == QLatin1String("uploaded"), qPrintable(afterDrop.error.code));
        }
        counts = getState()["counts"].toObject();
        // Cache was reset on transport error, so folder was re-verified once more.
        QCOMPARE(counts["PROPFIND:folder"].toInt(), 3);
    }

    // Verifies Nextcloud per-session caching of /cloud/user, /cloud/capabilities, folder, and
    // post-upload share creation, plus mid-session deleted folder MKCOL self-healing, collision
    // protection, and dropped-connection cache reset.
    void nextcloudSessionCachesMetadataHealsFolderAndRecovers() {
        QTemporaryDir serverDir;
        QVERIFY(serverDir.isValid());
        const QString scriptPath = serverDir.filePath("nc_cache_server.py");
        const QByteArray serverPy =
            "import collections, http.server, json, socketserver, struct, threading, urllib.parse\n"
            "lock = threading.Lock()\n"
            "state = {'folder_exists': True, 'drop_next_put': False, 'files': {}, 'shares': [], 'next_id': 10, 'counts': collections.Counter()}\n"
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
            "                out = {'counts': dict(state['counts']), 'files': {k: v['data'].decode('utf-8', 'replace') for k, v in state['files'].items()}, 'folder_exists': state['folder_exists'], 'shares': len(state['shares'])}\n"
            "            self._send(200, json.dumps(out).encode(), {'Content-Type': 'application/json'})\n"
            "            return\n"
            "        if p.path == '/ocs/v2.php/cloud/user':\n"
            "            self._rec('GET:user')\n"
            "            return self._ocs({'id': 'alice', 'display-name': 'Alice'})\n"
            "        if p.path == '/ocs/v2.php/cloud/capabilities':\n"
            "            self._rec('GET:capabilities')\n"
            "            return self._ocs({'capabilities': {'files_sharing': {'api_enabled': True, 'public': {'enabled': True, 'password': {'enforced': False}, 'expire_date': {'enforced': False}}}}})\n"
            "        if p.path == '/ocs/v2.php/apps/files_sharing/api/v1/shares':\n"
            "            self._rec('GET:shares')\n"
            "            q = urllib.parse.parse_qs(p.query)\n"
            "            target = q.get('path', [''])[0]\n"
            "            with lock: matching = [s for s in state['shares'] if s['path'] == target]\n"
            "            return self._ocs(matching)\n"
            "        self._send(404)\n"
            "    def do_POST(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        raw = self.rfile.read(n) if n else b''\n"
            "        p = urllib.parse.urlsplit(self.path)\n"
            "        if p.path == '/__ctrl':\n"
            "            body = json.loads(raw.decode()) if raw else {}\n"
            "            with lock:\n"
            "                if 'folder_exists' in body: state['folder_exists'] = bool(body['folder_exists'])\n"
            "                if 'drop_next_put' in body: state['drop_next_put'] = bool(body['drop_next_put'])\n"
            "            self._send(200, b'{}', {'Content-Type': 'application/json'})\n"
            "            return\n"
            "        if p.path == '/ocs/v2.php/apps/files_sharing/api/v1/shares':\n"
            "            self._rec('POST:shares')\n"
            "            form = dict(urllib.parse.parse_qsl(raw.decode()))\n"
            "            path = form.get('path', '')\n"
            "            with lock:\n"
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
            "            try: self.connection.setsockopt(1, 13, struct.pack('ii', 1, 0))\n"
            "            except OSError: pass\n"
            "            self.close_connection = True\n"
            "            self.connection.close()\n"
            "            return\n"
            "        data = self.rfile.read(n) if n else b''\n"
            "        with lock:\n"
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

        auto settings = dav::nextcloudDefaults();
        settings["server"] = base;
        settings["folder"] = QStringLiteral("put.gd");
        settings["allowInsecureHttp"] = true;
        Destination dest{dav::nextcloudId, "nc-cache", "r1", settings, {{"mode", "session"}, {"reference", QJsonValue::Null}}};
        CredentialStore store;
        store.setSession(dest.profileId, {"alice", "app-pw", dav::binding(settings, dav::nextcloudId, QStringLiteral("alice"))});
        DavProvider provider(store, dav::nextcloudId);

        const auto sess = provider.openSession(dest);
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
            if (i == 0) firstReceipt = sh.receipt;
        }
        auto counts = getState()["counts"].toObject();
        // 3 files across one session: 1 user, 1 capabilities, 1 folder PROPFIND, 3 checkName PROPFINDs, 0 GET shares, 3 PUT, 3 POST shares = 12 total (down from 33).
        QCOMPARE(counts["GET:user"].toInt(), 1);
        QCOMPARE(counts["GET:capabilities"].toInt(), 1);
        QCOMPARE(counts["PROPFIND:folder"].toInt(), 1);
        QCOMPARE(counts["PROPFIND:file"].toInt(), 3);
        QCOMPARE(counts["GET:shares"].toInt(), 0);
        QCOMPARE(counts["PUT:file"].toInt(), 3);
        QCOMPARE(counts["POST:shares"].toInt(), 3);

        // Live inspect still runs PROPFIND + GET /shares (never uses stale upload fast-path).
        {
            ShareResult inspected;
            provider.share(ShareRequest{QStringLiteral("inspect-0"), QStringLiteral("inspect"), firstReceipt, {}, {}, std::make_shared<std::atomic_bool>(false)},
                           [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                           [&](ShareResult r) { inspected = r; });
            QCOMPARE(inspected.status, QString("shared"));
            counts = getState()["counts"].toObject();
            QCOMPARE(counts["PROPFIND:file"].toInt(), 4);
            QCOMPARE(counts["GET:shares"].toInt(), 1);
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
        }

        // Collision: checkName sees present, direct upload returns 412 collision without overwriting.
        {
            NameCheck nc;
            provider.checkName(dest, QStringLiteral("nc-0.txt"), [&](NameCheck r) { nc = r; });
            QCOMPARE(nc.status, QString("present"));
            const auto dup = upload(provider, dest, artifact(QStringLiteral("nc-0.txt"), "OVERWRITE"));
            QCOMPARE(dup.status, QString("collision"));
            QCOMPARE(getState()["files"].toObject()["/remote.php/dav/files/alice/put.gd/nc-0.txt"].toString(), QString("nc-body-0"));
        }

        // Dropped connection mid-PUT resets the entire session cache and leaves no corrupt file.
        postCtrl({{"drop_next_put", true}});
        {
            const auto dropped = upload(provider, dest, artifact(QStringLiteral("nc-drop.txt"), "dropped"));
            QVERIFY(dropped.status == QLatin1String("unknown") || dropped.status == QLatin1String("failed"));
            QVERIFY(!getState()["files"].toObject().contains("/remote.php/dav/files/alice/put.gd/nc-drop.txt"));
        }
        {
            const auto recovered = upload(provider, dest, artifact(QStringLiteral("nc-after-drop.txt"), "after-drop"));
            QVERIFY2(recovered.status == QLatin1String("uploaded"), qPrintable(recovered.error.code + ": " + recovered.error.message));
            counts = getState()["counts"].toObject();
            // User and capabilities were re-fetched after the transport drop cleared the cache.
            QCOMPARE(counts["GET:user"].toInt(), 2);
            QCOMPARE(counts["GET:capabilities"].toInt(), 2);
        }
    }
};
QTEST_GUILESS_MAIN(DavIntegrationTest)
#include "test_dav.moc"

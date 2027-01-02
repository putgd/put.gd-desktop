// WebDAV and Nextcloud offline integration tests: upload smoke tests, honest errors,
// collision safety, conditional delete (If-Match), share identity safety, credential isolation,
// and overlapping upload rename safety (#4426).
#include "storage/dav/DavProvider.h"
#include "core/Operation.h"
#include "fixtures/FixtureServer.h"
#include "fixtures/U2Fixtures.h"
#include "fixtures/Waits.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QProcess>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <atomic>

using namespace putgd;

namespace {
QByteArray fetch(const QUrl& url, int* status = nullptr) {
    QNetworkAccessManager nam;
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    auto* reply = nam.get(request);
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
    void webdavUploadErrorsConditionalDeleteAndCredentialIsolation() {
        QTemporaryDir serverDir;
        QVERIFY(serverDir.isValid());
        const QString scriptPath = serverDir.filePath("dav_loopback.py");
        const QByteArray serverPy =
            "import base64, http.server, json, socketserver, threading\n"
            "lock = threading.Lock()\n"
            "state = {'folder_exists': True, 'fail_next_put_401': False, 'files': {}, 'next_id': 100}\n"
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
            "    def _auth_user(self):\n"
            "        h = self.headers.get('Authorization', '')\n"
            "        if not h.startswith('Basic '): return ''\n"
            "        return base64.b64decode(h[6:]).decode('utf-8')\n"
            "    def do_GET(self):\n"
            "        if self.path == '/__state':\n"
            "            with lock:\n"
            "                out = {'files': {f'{k[0]}|{k[1]}': v['data'].decode('utf-8', 'replace') for k, v in state['files'].items()}}\n"
            "            self._send(200, json.dumps(out).encode(), {'Content-Type': 'application/json'})\n"
            "            return\n"
            "        with lock:\n"
            "            rec = state['files'].get((self._auth_user(), self.path))\n"
            "        if rec and self.headers.get('If-Match') == rec['etag']:\n"
            "            self._send(200, rec['data'])\n"
            "            return\n"
            "        self._send(404)\n"
            "    def do_POST(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        body = json.loads(self.rfile.read(n).decode()) if n else {}\n"
            "        if self.path == '/__ctrl':\n"
            "            with lock:\n"
            "                for key in ('folder_exists', 'fail_next_put_401'):\n"
            "                    if key in body: state[key] = bool(body[key])\n"
            "                if 'replace_file' in body:\n"
            "                    rec = state['files'].get(('alice:secret1', body['replace_file']))\n"
            "                    if rec:\n"
            "                        rec['etag'] = '\"replaced-etag\"'\n"
            "                        rec['data'] = b'REPLACED'\n"
            "                        rec['size'] = len(rec['data'])\n"
            "            self._send(200, b'{}', {'Content-Type': 'application/json'})\n"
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
            "            with lock: exists = state['folder_exists']\n"
            "            if not exists:\n"
            "                self._send(404)\n"
            "                return\n"
            "            xml = (b'<?xml version=\"1.0\"?><d:multistatus xmlns:d=\"DAV:\"><d:response>'\n"
            "                   b'<d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop>'\n"
            "                   b'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>')\n"
            "            self._send(207, xml, {'Content-Type': 'application/xml'})\n"
            "            return\n"
            "        with lock:\n"
            "            rec = state['files'].get((auth, self.path)) if state['folder_exists'] else None\n"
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
            "        with lock:\n"
            "            if state['fail_next_put_401']:\n"
            "                state['fail_next_put_401'] = False\n"
            "                self._send(401)\n"
            "                return\n"
            "            if not state['folder_exists']:\n"
            "                self._send(409)\n"
            "                return\n"
            "            if self.headers.get('If-None-Match') == '*' and (auth, self.path) in state['files']:\n"
            "                self._send(412)\n"
            "                return\n"
            "            state['next_id'] += 1\n"
            "            etag = f'\"etag-{state[\"next_id\"]}\"'\n"
            "            state['files'][(auth, self.path)] = {'size': len(data), 'etag': etag, 'data': data}\n"
            "        self._send(201, b'', {'ETag': etag})\n"
            "    def do_DELETE(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        if n: self.rfile.read(n)\n"
            "        auth = self._auth_user()\n"
            "        if auth not in ('alice:secret1', 'bob:secret2'):\n"
            "            self._send(401)\n"
            "            return\n"
            "        with lock:\n"
            "            rec = state['files'].get((auth, self.path))\n"
            "            if not rec:\n"
            "                self._send(404)\n"
            "                return\n"
            "            if self.headers.get('If-Match') and self.headers.get('If-Match') != rec['etag']:\n"
            "                self._send(412)\n"
            "                return\n"
            "            del state['files'][(auth, self.path)]\n"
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

        auto settings = dav::webdavDefaults();
        settings["address"] = base + QStringLiteral("/dav/");
        settings["allowInsecureHttp"] = true;
        Destination destA{dav::webdavId, "dav-sess-a", "r1", settings, {{"mode", "session"}, {"reference", QJsonValue::Null}}};
        Destination destB{dav::webdavId, "dav-sess-b", "r1", settings, {{"mode", "session"}, {"reference", QJsonValue::Null}}};
        CredentialStore store;
        store.setSession(destA.profileId, {"alice", "secret1", dav::binding(settings, dav::webdavId)});
        store.setSession(destB.profileId, {"bob", "secret2", dav::binding(settings, dav::webdavId)});
        DavProvider provider(store, dav::webdavId);

        const auto sessA = provider.openSession(destA);
        const Artifact art = artifact("kept-dav.txt", "webdav kept payload");
        NameCheck nc;
        provider.checkName(destA, art.name, [&](NameCheck r) { nc = r; });
        QVERIFY2(!nc.error, qPrintable(nc.error.code + ": " + nc.error.message));
        QCOMPARE(nc.status, QString("absent"));

        // Upload works, collision refuses overwrite, stat confirms own, preview download verifies ETag.
        const auto up = upload(provider, destA, art);
        QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
        const auto dup = upload(provider, destA, artifact(art.name, "OVERWRITE"));
        QCOMPARE(dup.status, QString("collision"));
        QCOMPARE(getState()["files"].toObject()["alice:secret1|/dav/kept-dav.txt"].toString(), QString("webdav kept payload"));

        StatResult st;
        provider.stat(up.receipt, [&](StatResult r) { st = r; });
        QCOMPARE(st.status, QString("own"));
        auto target = art;
        target.path = files_.filePath("downloaded");
        QVERIFY(!provider.downloadPreviewSource(up.receipt, target, std::make_shared<std::atomic_bool>(false)));
        QFile recovered(target.path);
        QVERIFY(recovered.open(QIODevice::ReadOnly));
        QCOMPARE(recovered.readAll(), QByteArray("webdav kept payload"));
        auto changed = up.receipt;
        changed.concurrencyToken = QStringLiteral("\"different\"");
        target.path = files_.filePath("refused");
        QVERIFY(provider.downloadPreviewSource(changed, target, std::make_shared<std::atomic_bool>(false)));
        QVERIFY(!QFileInfo::exists(target.path));

        // Credential isolation: Bob does not see Alice's file under his own session.
        const auto sessB = provider.openSession(destB);
        NameCheck ncB;
        provider.checkName(destB, art.name, [&](NameCheck r) { ncB = r; });
        QVERIFY2(!ncB.error, qPrintable(ncB.error.code + ": " + ncB.error.message));
        QCOMPARE(ncB.status, QString("absent"));

        // Honest failures: 401 auth failure and missing folder.
        postCtrl({{"fail_next_put_401", true}});
        const auto authFail = upload(provider, destA, artifact(QStringLiteral("file-401.txt"), "auth-fail"));
        QCOMPARE(authFail.status, QString("failed"));
        QCOMPARE(authFail.error.code, QString("webdav_auth_failed"));

        postCtrl({{"folder_exists", false}});
        const auto missing = upload(provider, destA, artifact(QStringLiteral("file-missing.txt"), "nope"));
        QCOMPARE(missing.status, QString("failed"));
        QCOMPARE(missing.error.code, QString("webdav_folder_missing"));
        postCtrl({{"folder_exists", true}});

        // Conditional delete: own file removed, externally modified file refused.
        DeleteResult delOk;
        provider.remove(DeleteRequest{QStringLiteral("d1"), up.receipt, {}, std::make_shared<std::atomic_bool>(false)},
                        [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                        [&](DeleteResult r) { delOk = r; });
        QCOMPARE(delOk.status, QString("removed"));
        QVERIFY(!getState()["files"].toObject().contains("alice:secret1|/dav/kept-dav.txt"));

        const auto up2 = upload(provider, destA, artifact(QStringLiteral("owned-dav.txt"), "original"));
        QCOMPARE(up2.status, QString("uploaded"));
        postCtrl({{"replace_file", QStringLiteral("/dav/owned-dav.txt")}});
        DeleteResult delChanged;
        provider.remove(DeleteRequest{QStringLiteral("d2"), up2.receipt, {}, std::make_shared<std::atomic_bool>(false)},
                        [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                        [&](DeleteResult r) { delChanged = r; });
        QCOMPARE(delChanged.status, QString("changed"));
        QCOMPARE(getState()["files"].toObject()["alice:secret1|/dav/owned-dav.txt"].toString(), QString("REPLACED"));
    }

    void nextcloudUploadShareSafetyCollisionAndConditionalDelete() {
        QTemporaryDir serverDir;
        QVERIFY(serverDir.isValid());
        const QString scriptPath = serverDir.filePath("nc_server.py");
        const QByteArray serverPy =
            "import collections, http.server, json, socketserver, threading, urllib.parse\n"
            "lock = threading.Lock()\n"
            "state = {'public_links_enabled': False, 'fail_next_put_401': False, 'files': {}, 'shares': [], 'next_id': 10, 'counts': collections.Counter()}\n"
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
            "    def do_GET(self):\n"
            "        p = urllib.parse.urlsplit(self.path)\n"
            "        if p.path == '/__state':\n"
            "            with lock:\n"
            "                out = {'counts': dict(state['counts']), 'files': {k: v['data'].decode('utf-8', 'replace') for k, v in state['files'].items()}}\n"
            "            self._send(200, json.dumps(out).encode(), {'Content-Type': 'application/json'})\n"
            "            return\n"
            "        if p.path == '/ocs/v2.php/cloud/user':\n"
            "            return self._ocs({'id': 'alice', 'display-name': 'Alice'})\n"
            "        if p.path == '/ocs/v2.php/cloud/capabilities':\n"
            "            with lock: enabled = state['public_links_enabled']\n"
            "            return self._ocs({'capabilities': {'files_sharing': {'api_enabled': True, 'public': {'enabled': enabled, 'password': {'enforced': False}, 'expire_date': {'enforced': False}}}}})\n"
            "        if p.path == '/ocs/v2.php/apps/files_sharing/api/v1/shares':\n"
            "            target = urllib.parse.parse_qs(p.query).get('path', [''])[0]\n"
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
            "                for key in ('public_links_enabled', 'fail_next_put_401'):\n"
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
            "            with lock:\n"
            "                state['counts']['POST:shares'] += 1\n"
            "                form = dict(urllib.parse.parse_qsl(raw.decode()))\n"
            "                path = form.get('path', '')\n"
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
            "        with lock:\n"
            "            rec = state['files'].get(p.path)\n"
            "            if not rec:\n"
            "                self._send(404)\n"
            "                return\n"
            "            if self.headers.get('If-Match') and self.headers.get('If-Match') != rec['etag']:\n"
            "                self._send(412)\n"
            "                return\n"
            "            del state['files'][p.path]\n"
            "        self._send(204)\n"
            "    def do_PROPFIND(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        if n: self.rfile.read(n)\n"
            "        if self.path.rstrip('/') == '/remote.php/dav/files/alice/put.gd':\n"
            "            xml = (b'<?xml version=\"1.0\"?><d:multistatus xmlns:d=\"DAV:\" xmlns:oc=\"http://owncloud.org/ns\"><d:response>'\n"
            "                   b'<d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop>'\n"
            "                   b'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>')\n"
            "            self._send(207, xml, {'Content-Type': 'application/xml'})\n"
            "            return\n"
            "        with lock:\n"
            "            rec = state['files'].get(self.path)\n"
            "        if not rec:\n"
            "            self._send(404)\n"
            "            return\n"
            "        xml = (f'<?xml version=\"1.0\"?><d:multistatus xmlns:d=\"DAV:\" xmlns:oc=\"http://owncloud.org/ns\"><d:response>'\n"
            "               f'<d:propstat><d:prop><d:getetag>{rec[\"etag\"]}</d:getetag>'\n"
            "               f'<d:getcontentlength>{rec[\"size\"]}</d:getcontentlength><oc:fileid>{rec[\"fileId\"]}</oc:fileid></d:prop>'\n"
            "               f'<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>').encode()\n"
            "        self._send(207, xml, {'Content-Type': 'application/xml'})\n"
            "    def do_PUT(self):\n"
            "        n = int(self.headers.get('Content-Length', '0'))\n"
            "        data = self.rfile.read(n) if n else b''\n"
            "        with lock:\n"
            "            if state['fail_next_put_401']:\n"
            "                state['fail_next_put_401'] = False\n"
            "                self._send(401)\n"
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

        // Honest failure when public sharing is disabled.
        const auto blocked = upload(provider, dest, artifact(QStringLiteral("nc-disabled.txt"), "blocked"));
        QCOMPARE(blocked.status, QString("failed"));
        QCOMPARE(blocked.error.code, QString("nextcloud_sharing_disabled"));

        // Upload + share creation + collision protection.
        postCtrl({{"public_links_enabled", true}});
        const auto up = upload(provider, dest, artifact(QStringLiteral("nc-0.txt"), "nc-body-0"));
        QVERIFY2(up.status == QLatin1String("uploaded"), qPrintable(up.error.code + ": " + up.error.message));
        ShareResult sh;
        provider.share(ShareRequest{QStringLiteral("share-0"), QStringLiteral("create"), up.receipt, {}, {}, std::make_shared<std::atomic_bool>(false)},
                       [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                       [&](ShareResult r) { sh = r; });
        QVERIFY2(sh.status == QLatin1String("shared"), qPrintable(sh.error.code + ": " + sh.error.message));
        QVERIFY(sh.receipt.directUrl.contains(QStringLiteral("/s/tok")));

        const auto dup = upload(provider, dest, artifact(QStringLiteral("nc-0.txt"), "OVERWRITE"));
        QCOMPARE(dup.status, QString("collision"));
        QCOMPARE(getState()["files"].toObject()["/remote.php/dav/files/alice/put.gd/nc-0.txt"].toString(), QString("nc-body-0"));

        // Safety invariant: a file replaced between upload and share/delete gets NO link and is NOT deleted.
        const auto upRepl = upload(provider, dest, artifact(QStringLiteral("nc-replaced.txt"), "original"));
        QCOMPARE(upRepl.status, QString("uploaded"));
        postCtrl({{"replace_file", QStringLiteral("/remote.php/dav/files/alice/put.gd/nc-replaced.txt")}});
        ShareResult shRepl;
        provider.share(ShareRequest{QStringLiteral("share-repl"), QStringLiteral("create"), upRepl.receipt, {}, {}, std::make_shared<std::atomic_bool>(false)},
                       [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                       [&](ShareResult r) { shRepl = r; });
        QCOMPARE(shRepl.status, QString("changed"));
        QVERIFY(shRepl.receipt.directUrl.isEmpty());
        QCOMPARE(getState()["counts"].toObject()["POST:shares"].toInt(), 1);

        DeleteResult delRepl;
        provider.remove(DeleteRequest{QStringLiteral("del-repl"), upRepl.receipt, {}, std::make_shared<std::atomic_bool>(false)},
                        [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                        [&](DeleteResult r) { delRepl = r; });
        QCOMPARE(delRepl.status, QString("changed"));
        QCOMPARE(getState()["files"].toObject()["/remote.php/dav/files/alice/put.gd/nc-replaced.txt"].toString(), QString("REPLACED"));

        // Conditional delete removes unchanged own file.
        DeleteResult delOwn;
        provider.remove(DeleteRequest{QStringLiteral("del-own"), up.receipt, {}, std::make_shared<std::atomic_bool>(false)},
                        [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                        [&](DeleteResult r) { delOwn = r; });
        QCOMPARE(delOwn.status, QString("removed"));
        QVERIFY(!getState()["files"].toObject().contains("/remote.php/dav/files/alice/put.gd/nc-0.txt"));
    }

    // #4426: a WebDAV server that ignores If-None-Match. Two overlapping uploads of one name
    // must keep both files without overwriting each other.
    void overlappingUploadsOfOneNameKeepBothFiles() {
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
        const auto second = start("two", "second");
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
        QCOMPARE(files["/dav/" + two.candidate].toString(), QString("second"));
        QCOMPARE(one.candidate, QString("capture.txt"));
        QVERIFY(two.candidate != one.candidate);
        operations.shutdown();
    }
};

QTEST_GUILESS_MAIN(DavIntegrationTest)
#include "test_dav.moc"

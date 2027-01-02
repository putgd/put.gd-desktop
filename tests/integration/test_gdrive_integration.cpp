#include "storage/gdrive/GDriveProvider.h"
#include "fixtures/FixtureServer.h"
#include "fixtures/Waits.h"
#include "secrets/CredentialStore.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QProcess>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>

using namespace putgd;
using namespace putgd::gdrive;

namespace {
class MockGDriveServer {
public:
    bool start() {
        proc_.setProcessChannelMode(QProcess::SeparateChannels);
        const auto line = putgd::test::startFixtureServer(proc_, {QStringLiteral(GDRIVE_FIXTURE_PATH)});
        const auto obj = QJsonDocument::fromJson(line).object();
        port_ = obj["port"].toInt();
        url_ = obj["url"].toString();
        return port_ > 0 && !url_.isEmpty();
    }
    ~MockGDriveServer() { putgd::test::stopFixtureServer(proc_); }
    QString url() const { return url_; }

    QJsonObject adminGet(const QString& path) const {
        QNetworkAccessManager nam;
        auto* reply = nam.get(QNetworkRequest(QUrl(url_ + path)));
        waitForReply(*reply, path);
        const auto data = reply->readAll();
        reply->deleteLater();
        return QJsonDocument::fromJson(data).object();
    }

    bool adminPost(const QString& path, const QJsonObject& payload) const {
        QNetworkAccessManager nam;
        QNetworkRequest req(QUrl(url_ + path));
        req.setHeader(QNetworkRequest::ContentTypeHeader, QByteArray("application/json"));
        auto* reply = nam.post(req, QJsonDocument(payload).toJson(QJsonDocument::Compact));
        waitForReply(*reply, path);
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        reply->deleteLater();
        return code >= 200 && code < 300;
    }

    QString clientJson(const QString& clientId = QStringLiteral("test-client-id.apps.googleusercontent.com"),
                       const QString& clientSecret = QStringLiteral("test-client-secret-value")) const {
        const QJsonObject doc{
            {"installed", QJsonObject{
                {"client_id", clientId},
                {"client_secret", clientSecret},
                {"auth_uri", url_ + QStringLiteral("/o/oauth2/v2/auth")},
                {"token_uri", url_ + QStringLiteral("/token")},
                {"revoke_uri", url_ + QStringLiteral("/revoke")}}}};
        return QString::fromUtf8(QJsonDocument(doc).toJson(QJsonDocument::Compact));
    }

private:
    void waitForReply(QNetworkReply& reply, const QString& path) const {
        if (!stalled_ && putgd::test::waitFor([&] { return reply.isFinished(); }, 15000)) return;
        if (!stalled_) QTest::qFail(qPrintable(QStringLiteral("MockGDriveServer %1 timed out").arg(path)), __FILE__, __LINE__);
        stalled_ = true;
        reply.abort();
    }

    mutable bool stalled_ = false;
    QProcess proc_;
    int port_ = 0;
    QString url_;
};

Artifact writeTempArtifact(const QTemporaryDir& dir, const QString& name, const QByteArray& bytes, const QString& mime = QStringLiteral("text/plain")) {
    const QString path = dir.filePath(name);
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(bytes) != bytes.size()) {
        qFatal("Failed to write temporary test artifact: %s", qPrintable(path));
    }
    f.close();
    Artifact a;
    a.path = path;
    a.bytes = bytes.size();
    a.mime = mime;
    a.sha256 = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
    return a;
}
}

class GDriveIntegrationTest final : public QObject {
    Q_OBJECT
private:
    static Destination makeDest(const QString& apiUrl, const QString& folderId = {}, const QString& accountId = {}, bool shareByDefault = true) {
        auto s = defaults();
        s["apiUrl"] = apiUrl;
        s["accountId"] = accountId;
        s["accountName"] = accountId.isEmpty() ? QString() : QStringLiteral("Alex Synthetic");
        s["folderId"] = folderId;
        s["folderName"] = folderId == rootFolderId ? QStringLiteral("My Drive (root)") : QStringLiteral("put.gd");
        s["shareByDefault"] = shareByDefault;
        return Destination{providerId, QStringLiteral("gdrive-1"), QStringLiteral("rev-1"), s,
                           QJsonObject{{"mode", QStringLiteral("session")}, {"reference", QJsonValue::Null}}};
    }

    static void seedCredentials(CredentialStore& store, const MockGDriveServer& server, const Destination& dest,
                                const QString& accessToken = QStringLiteral("ya29.seed-access"),
                                const QString& refreshToken = QStringLiteral("1//seed-refresh"),
                                qint64 expiresAt = 0) {
        QVERIFY(server.adminPost(QStringLiteral("/__admin/config"),
                                 {{"seedSession", QJsonObject{{"accessToken", accessToken}, {"refreshToken", refreshToken}}}}));
        // Load a saved version 1 login independently of the current serializer.
        const QJsonObject session{
            {"schemaVersion", 1}, {"accessToken", accessToken}, {"refreshToken", refreshToken},
            {"expiresAt", double(expiresAt > 0 ? expiresAt : QDateTime::currentSecsSinceEpoch() + 3600)},
            {"clientId", QStringLiteral("test-client-id.apps.googleusercontent.com")},
            {"tokenUri", server.url() + QStringLiteral("/token")}, {"revokeUri", server.url() + QStringLiteral("/revoke")},
            {"accountId", QStringLiteral("acct-perm-001")}, {"accountEmail", QStringLiteral("alex@example.test")},
            {"accountName", QStringLiteral("Alex Synthetic")}, {"apiOrigin", server.url()}};
        Credentials creds;
        creds.values.insert(QStringLiteral("oauthClientJson"), server.clientJson());
        creds.values.insert(QStringLiteral("oauthSessionJson"), QString::fromUtf8(QJsonDocument(session).toJson(QJsonDocument::Compact)));
        store.setSession(dest.profileId, creds);
    }

private slots:
    void multipartUploadCollisionReconcileSharingAndConditionalDelete() {
        MockGDriveServer server;
        QVERIFY(server.start());
        CredentialStore store;
        GDriveProvider provider(store);
        auto dest = makeDest(server.url(), rootFolderId, QStringLiteral("acct-perm-001"));
        seedCredentials(store, server, dest);

        // Create a target folder first.
        QString folderId;
        const GDriveProvider::Background bg = [](std::function<QJsonObject(Error&)> work, std::function<void(Error, QJsonObject)> done) {
            Error e; auto r = work(e); done(e, r);
        };
        provider.setup(QStringLiteral("createFolder"), dest, {{"name", QStringLiteral("put.gd")}}, bg,
                       [&](Error e, QJsonObject r) { QVERIFY(!e); folderId = r["folderId"].toString(); }, {}, {});
        dest.settings["folderId"] = folderId;

        QTemporaryDir tmp;
        const QByteArray payload = "hello google drive screenshot payload";
        const Artifact art = writeTempArtifact(tmp, QStringLiteral("shot'1.png"), payload, QStringLiteral("image/png"));

        // Upload via multipart.
        UploadRequest req;
        req.destination = dest;
        req.artifact = art;
        req.candidate = QStringLiteral("shot'1.png");
        req.publicationId = QStringLiteral("pub-001");
        req.condition = QStringLiteral("absent");

        UploadResult upRes;
        provider.upload(req, [&](UploadResult r) { upRes = r; });
        QVERIFY2(!upRes.error, qPrintable(upRes.error.code + ": " + upRes.error.message));
        QCOMPARE(upRes.status, QStringLiteral("uploaded"));
        QVERIFY(!upRes.receipt.objectReference["fileId"].toString().isEmpty());
        QVERIFY(upRes.receipt.directUrl.isEmpty());

        // Collision check on duplicate name with single quote.
        UploadResult dupRes;
        req.publicationId = QStringLiteral("pub-002");
        provider.upload(req, [&](UploadResult r) { dupRes = r; });
        QCOMPARE(dupRes.status, QStringLiteral("collision"));

        // Stat -> own, Reconcile -> own.
        StatResult statRes;
        provider.stat(upRes.receipt, [&](StatResult r) { statRes = r; });
        QCOMPARE(statRes.status, QStringLiteral("own"));

        req.publicationId = QStringLiteral("pub-001");
        StatResult recRes;
        provider.reconcile(req, [&](StatResult r) { recRes = r; });
        QCOMPARE(recRes.status, QStringLiteral("own"));
        QCOMPARE(recRes.receipt.objectReference["fileId"], upRes.receipt.objectReference["fileId"]);

        // Two-step sharing: create -> inspect -> revoke (file stays intact).
        const DurableCheckpoint shareCp = [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); };
        ShareResult created;
        provider.share({QStringLiteral("sh-1"), QStringLiteral("create"), upRes.receipt, {}, {}, {}}, shareCp,
                       [&](ShareResult r) { created = r; });
        QVERIFY2(!created.error, qPrintable(created.error.message));
        QCOMPARE(created.status, QStringLiteral("shared"));
        QVERIFY(created.receipt.directUrl.contains(upRes.receipt.objectReference["fileId"].toString()));
        QVERIFY(!created.progress["permissionId"].toString().isEmpty());

        ShareResult inspected;
        provider.share({QStringLiteral("sh-2"), QStringLiteral("inspect"), created.receipt, {}, created.progress, {}}, shareCp,
                       [&](ShareResult r) { inspected = r; });
        QCOMPARE(inspected.status, QStringLiteral("shared"));

        ShareResult revoked;
        provider.share({QStringLiteral("sh-3"), QStringLiteral("revoke"), created.receipt, {}, created.progress, {}}, shareCp,
                       [&](ShareResult r) { revoked = r; });
        QCOMPARE(revoked.status, QStringLiteral("private"));
        QVERIFY(revoked.receipt.directUrl.isEmpty());
        QVERIFY(!revoked.progress.contains(QStringLiteral("permissionId")));

        // File must still exist after revoking its share link.
        StatResult afterRevoke;
        provider.stat(upRes.receipt, [&](StatResult r) { afterRevoke = r; });
        QCOMPARE(afterRevoke.status, QStringLiteral("own"));

        // External modification -> stat reports foreign, remove refuses with changed.
        QVERIFY(server.adminPost(QStringLiteral("/__admin/config"),
                                 {{"mutateFile", QJsonObject{{"id", upRes.receipt.objectReference["fileId"].toString()}}}}));
        StatResult mutatedStat;
        provider.stat(upRes.receipt, [&](StatResult r) { mutatedStat = r; });
        QCOMPARE(mutatedStat.status, QStringLiteral("foreign"));

        DeleteResult changedDel;
        provider.remove({QStringLiteral("del-1"), upRes.receipt, {}, {}, {}},
                        [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                        [&](DeleteResult r) { changedDel = r; });
        QCOMPARE(changedDel.status, QStringLiteral("changed"));

        // Fresh upload -> conditional remove succeeds cleanly.
        req.candidate = QStringLiteral("clean-delete.txt");
        req.publicationId = QStringLiteral("pub-del");
        UploadResult up2;
        provider.upload(req, [&](UploadResult r) { up2 = r; });
        QCOMPARE(up2.status, QStringLiteral("uploaded"));

        DeleteResult removed;
        provider.remove({QStringLiteral("del-2"), up2.receipt, {}, {}, {}},
                        [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                        [&](DeleteResult r) { removed = r; });
        QCOMPARE(removed.status, QStringLiteral("removed"));

        // HTTP 404 in stat and remove preserves unknown (cannot prove deletion vs lost access under drive.file).
        StatResult afterDel;
        provider.stat(up2.receipt, [&](StatResult r) { afterDel = r; });
        QCOMPARE(afterDel.status, QStringLiteral("unknown"));
        QCOMPARE(afterDel.error.code, QStringLiteral("gdrive_not_found"));

        DeleteResult del404;
        provider.remove({QStringLiteral("del-3"), up2.receipt, {}, {}, {}},
                        [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                        [&](DeleteResult r) { del404 = r; });
        QCOMPARE(del404.status, QStringLiteral("unknown"));
        QCOMPARE(del404.error.code, QStringLiteral("gdrive_not_found"));
    }

    void privateUploadRefusedInSharedFolderAndRedirectNotFollowed() {
        MockGDriveServer server;
        QVERIFY(server.start());
        CredentialStore store;
        GDriveProvider provider(store);
        const auto bg = [](std::function<QJsonObject(Error&)> work, std::function<void(Error, QJsonObject)> done) {
            Error e; auto r = work(e); done(e, r);
        };
        const auto dest = makeDest(server.url(), rootFolderId, QStringLiteral("acct-perm-001"), true);
        seedCredentials(store, server, dest);

        QTemporaryDir tmp;
        const Artifact art = writeTempArtifact(tmp, QStringLiteral("secret.txt"), "private payload");

        // Redirect on upload must fail honestly without following or committing.
        QVERIFY(server.adminPost(QStringLiteral("/__admin/config"), {{"nextMultipartStatus", 307}}));
        UploadRequest redirReq;
        redirReq.destination = dest;
        redirReq.artifact = art;
        redirReq.candidate = QStringLiteral("redirected.txt");
        redirReq.publicationId = QStringLiteral("pub-redir");
        redirReq.condition = QStringLiteral("absent");
        UploadResult redirRes;
        provider.upload(redirReq, [&](UploadResult r) { redirRes = r; });
        QCOMPARE(redirRes.status, QStringLiteral("failed"));
        const auto st = server.adminGet(QStringLiteral("/__admin/state"));
        QCOMPARE(st["multipartAttempts"].toInt(), 1);
        QCOMPARE(st["uploadCount"].toInt(), 0);

        // Private upload into a shared folder (anyone permission) is refused before uploading.
        QJsonObject folderRes;
        Error folderErr;
        provider.setup(QStringLiteral("createFolder"), dest, {{"name", QStringLiteral("SharedFolder")}}, bg,
                       [&](Error e, QJsonObject r) { folderErr = e; folderRes = r; }, {}, {});
        QVERIFY2(!folderErr, qPrintable(folderErr.message));
        const QString sharedFolderId = folderRes["folderId"].toString();
        QVERIFY(server.adminPost(QStringLiteral("/__admin/config"),
                                 {{"addPermission", QJsonObject{{"fileId", sharedFolderId},
                                                                {"type", QStringLiteral("anyone")},
                                                                {"role", QStringLiteral("reader")}}}}));
        auto privateDest = makeDest(server.url(), sharedFolderId, QStringLiteral("acct-perm-001"), false);
        UploadRequest privReq;
        privReq.destination = privateDest;
        privReq.artifact = art;
        privReq.candidate = QStringLiteral("secret.txt");
        privReq.publicationId = QStringLiteral("pub-priv-refused");
        privReq.condition = QStringLiteral("absent");
        privReq.linkFollows = false;
        privReq.privateUpload = true;
        UploadResult privRes;
        provider.upload(privReq, [&](UploadResult r) { privRes = r; });
        QCOMPARE(privRes.status, QStringLiteral("failed"));
        QCOMPARE(privRes.error.code, QStringLiteral("gdrive_folder_shared"));

        // Share revoke refuses to report private when another anyone permission remains.
        UploadRequest pubReq;
        pubReq.destination = dest;
        pubReq.artifact = art;
        pubReq.candidate = QStringLiteral("shared.txt");
        pubReq.publicationId = QStringLiteral("pub-shared");
        pubReq.condition = QStringLiteral("absent");
        UploadResult upRes;
        provider.upload(pubReq, [&](UploadResult r) { upRes = r; });
        QCOMPARE(upRes.status, QStringLiteral("uploaded"));

        ShareResult sh;
        provider.share({QStringLiteral("s-extra-1"), QStringLiteral("create"), upRes.receipt, {}, {}, {}},
                       [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                       [&](ShareResult r) { sh = r; });
        QCOMPARE(sh.status, QStringLiteral("shared"));
        QVERIFY(server.adminPost(QStringLiteral("/__admin/config"),
                                 {{"addPermission", QJsonObject{{"fileId", upRes.receipt.objectReference["fileId"].toString()},
                                                                {"id", QStringLiteral("ext-anyone-writer")},
                                                                {"type", QStringLiteral("anyone")},
                                                                {"role", QStringLiteral("writer")}}}}));
        ShareResult revExtra;
        provider.share({QStringLiteral("s-extra-2"), QStringLiteral("revoke"), sh.receipt, {}, sh.progress, {}},
                       [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                       [&](ShareResult r) { revExtra = r; });
        QCOMPARE(revExtra.status, QStringLiteral("unknown"));
        QCOMPARE(revExtra.error.code, QStringLiteral("gdrive_share_ambiguous"));
    }

    void tokenRefreshAndRotationPersistence() {
        MockGDriveServer server;
        QVERIFY(server.start());
        CredentialStore store;
        GDriveProvider provider(store);
        const auto dest = makeDest(server.url(), rootFolderId, QStringLiteral("acct-perm-001"));

        // Expired access token + rotated refresh_token persists to CredentialStore.
        seedCredentials(store, server, dest, QStringLiteral("ya29.expired"), QStringLiteral("1//old-refresh"), 1);
        QVERIFY(server.adminPost(QStringLiteral("/__admin/config"), {{"rotateRefreshNext", true}}));

        NameCheck check;
        provider.checkName(dest, QStringLiteral("probe.png"), [&](NameCheck c) { check = c; });
        QVERIFY2(!check.error, qPrintable(check.error.code + ": " + check.error.message));
        QCOMPARE(check.status, QStringLiteral("absent"));

        const auto after = store.cached(dest.profileId, dest.credentialReference);
        QVERIFY(after.has_value());
        const auto updated = parseOAuthSessionJson(after->values.value(oauthSessionKey()));
        QVERIFY(updated.has_value());
        QVERIFY(updated->refreshToken != QLatin1String("1//old-refresh"));
        QVERIFY(updated->refreshToken.startsWith(QStringLiteral("1//refresh-rot-")));

        // 401 auto-retry inside worker also succeeds cleanly.
        QVERIFY(server.adminPost(QStringLiteral("/__admin/config"), {{"failNextAuthOnce", true}}));
        NameCheck retryCheck;
        provider.checkName(dest, QStringLiteral("probe2.png"), [&](NameCheck c) { retryCheck = c; });
        QVERIFY2(!retryCheck.error, qPrintable(retryCheck.error.code + ": " + retryCheck.error.message));
        QCOMPARE(retryCheck.status, QStringLiteral("absent"));
        QVERIFY(server.adminGet(QStringLiteral("/__admin/state"))["refreshCount"].toInt() >= 2);
    }
};

QTEST_GUILESS_MAIN(GDriveIntegrationTest)
#include "test_gdrive_integration.moc"

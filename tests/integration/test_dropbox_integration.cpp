#include "storage/dropbox/DropboxProvider.h"
#include "fixtures/Waits.h"
#include "secrets/CredentialStore.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QProcess>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QUrl>

using namespace putgd;
using namespace putgd::dropbox;

namespace {
class MockDropboxServer {
public:
    bool start() {
        proc_.setProgram(QStringLiteral("python3"));
        proc_.setArguments({QString::fromUtf8(DROPBOX_FIXTURE_PATH), QStringLiteral("0")});
        proc_.setProcessChannelMode(QProcess::MergedChannels);
        proc_.start();
        if (!proc_.waitForStarted(putgd::test::scaled(10000))) return false;
        QByteArray buf;
        QDeadlineTimer deadline(putgd::test::scaled(10000), Qt::PreciseTimer);
        while (!deadline.hasExpired()) {
            const int slice = qMin<int>(100, qMax<int>(1, int(deadline.remainingTime())));
            if (proc_.waitForReadyRead(slice) || proc_.bytesAvailable() > 0)
                buf.append(proc_.readAllStandardOutput());
            const int nl = buf.indexOf('\n');
            if (nl >= 0) {
                const QString line = QString::fromUtf8(buf.left(nl)).trimmed();
                if (line.startsWith(QLatin1String("READY "))) {
                    port_ = line.mid(6).toUShort();
                    return port_ > 0;
                }
            }
            if (proc_.state() == QProcess::NotRunning && proc_.bytesAvailable() == 0) break;
        }
        return false;
    }

    ~MockDropboxServer() {
        if (proc_.state() != QProcess::NotRunning) {
            proc_.terminate();
            if (!proc_.waitForFinished(3000)) {
                proc_.kill();
                proc_.waitForFinished(1000);
            }
        }
    }

    QString baseUrl() const { return QStringLiteral("http://127.0.0.1:%1").arg(port_); }

    QJsonObject control(const QJsonObject& body) {
        return requestJson(QStringLiteral("POST"), QStringLiteral("/__control"), &body);
    }

    QJsonObject state() {
        return requestJson(QStringLiteral("GET"), QStringLiteral("/__state"), nullptr);
    }

private:
    QJsonObject requestJson(const QString& verb, const QString& path, const QJsonObject* body) {
        QNetworkAccessManager nam;
        QNetworkRequest req(QUrl(baseUrl() + path));
        QEventLoop loop;
        QNetworkReply* reply = nullptr;
        if (body) {
            req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
            reply = nam.post(req, QJsonDocument(*body).toJson(QJsonDocument::Compact));
        } else {
            reply = nam.get(req);
        }
        bool timedOut = false;
        QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, [reply, &loop, &timedOut]() {
            timedOut = true;
            reply->abort();
            loop.quit();
        });
        timeout.start(putgd::test::scaled(15000));
        if (!reply->isFinished()) loop.exec();
        timeout.stop();
        const auto netErr = reply->error();
        const auto errStr = reply->errorString();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray raw = reply->readAll();
        reply->deleteLater();
        if (timedOut) {
            QTest::qFail(qPrintable(QStringLiteral("MockDropboxServer %1 %2 timed out").arg(verb, path)), __FILE__, __LINE__);
            return {};
        }
        if (netErr != QNetworkReply::NoError || httpStatus != 200) {
            QTest::qFail(qPrintable(QStringLiteral("MockDropboxServer %1 %2 failed: http=%3 error=%4 body=%5")
                                        .arg(verb, path)
                                        .arg(httpStatus)
                                        .arg(errStr, QString::fromUtf8(raw.left(256)))),
                         __FILE__, __LINE__);
            return {};
        }
        QJsonParseError parseErr;
        const auto doc = QJsonDocument::fromJson(raw, &parseErr);
        if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
            QTest::qFail(qPrintable(QStringLiteral("MockDropboxServer %1 %2 returned invalid JSON: %3")
                                        .arg(verb, path, parseErr.errorString())),
                         __FILE__, __LINE__);
            return {};
        }
        return doc.object();
    }

    QProcess proc_;
    quint16 port_ = 0;
};

class MockKeychainStore final : public CredentialStore {
public:
    void seed(const QString& profileId, const QJsonObject& ref, Credentials value) {
        rememberRead(profileId, ref, std::move(value));
    }

    void unlock(const QString& profileId, const QJsonObject& ref, std::function<void(Error)> reply) override {
        if (cached(profileId, ref)) { reply({}); return; }
        reply({QStringLiteral("credential_setup_required"), QStringLiteral("Not found"), {{"missing", true}}});
    }

    void save(const QString& profileId, const QJsonObject& ref, Credentials value, std::function<void(Error)> reply) override {
        rememberRead(profileId, ref, std::move(value));
        reply({});
    }

    void updateIfGeneration(const QString& profileId, const QJsonObject& ref, quint64 expectedGeneration,
                            Credentials value, std::function<void(Error, quint64)> reply) override {
        const auto cur = cached(profileId, ref);
        if (!cur || cur->generation != expectedGeneration) {
            reply({QStringLiteral("credential_stale"), QStringLiteral("Stale generation"),
                   {{"durableWriteCommitted", false}}}, 0);
            return;
        }
        rememberRead(profileId, ref, std::move(value));
        const auto after = cached(profileId, ref);
        reply({}, after ? after->generation : 0);
    }

    void erase(const QString& profileId, const QJsonObject& ref, std::function<void(Error)> reply) override {
        forget(profileId, ref);
        reply({});
    }
};

DropboxProvider::Background syncBackground() {
    return [](std::function<QJsonObject(Error&)> work, std::function<void(Error, QJsonObject)> done) {
        Error e;
        auto r = work(e);
        done(e, r);
    };
}

Destination makeDest(const QString& apiUrl, const QString& profileId = QStringLiteral("dbx-1"),
                     const QString& folderPath = QString(), bool shareByDefault = true,
                     const QString& accountId = QStringLiteral("dbid:AAH4f99T0taONIb-OurWxbNQ6ywGRopQngc"),
                     const QJsonObject& ref = QJsonObject{{"mode", QStringLiteral("session")}, {"reference", QJsonValue::Null}}) {
    auto s = defaults();
    s["apiUrl"] = apiUrl;
    s["accountId"] = accountId;
    s["accountName"] = QStringLiteral("Alex Synthetic");
    s["folderPath"] = folderPath;
    s["shareByDefault"] = shareByDefault;
    return {providerId, profileId, QStringLiteral("1"), s, ref};
}

void seedSession(CredentialStore& store, MockDropboxServer& srv, const Destination& dest,
                 const QString& appKey = QStringLiteral("test-dropbox-app-key"), bool expired = false) {
    const auto tok = srv.control({{"seed_session", QJsonObject{
        {"client_id", appKey}, {"account_id", dest.settings["accountId"].toString()}, {"expired", expired}}}});
    // Load a saved version 1 login independently of the current serializer.
    const QJsonObject session{
        {"schemaVersion", 1}, {"refreshToken", tok["refresh_token"]}, {"accessToken", tok["access_token"]},
        {"expiresAt", double(QDateTime::currentSecsSinceEpoch() + (expired ? -60 : 14400))},
        {"appKey", appKey}, {"tokenUri", tokenUriFor(dest.settings)}, {"revokeUri", revokeUriFor(dest.settings)},
        {"accountId", dest.settings["accountId"].toString()}, {"accountName", QStringLiteral("Alex Synthetic")},
        {"accountEmail", QStringLiteral("alex@example.test")}, {"apiOrigin", canonicalApiUrl(dest.settings)}};
    Credentials creds;
    creds.values.insert(QStringLiteral("appKey"), appKey);
    creds.values.insert(QStringLiteral("oauthSessionJson"), QString::fromUtf8(QJsonDocument(session).toJson(QJsonDocument::Compact)));
    if (dest.credentialReference["mode"].toString() == QLatin1String("session")) {
        store.setSession(dest.profileId, creds);
    } else {
        auto* mock = dynamic_cast<MockKeychainStore*>(&store);
        Q_ASSERT(mock);
        mock->seed(dest.profileId, dest.credentialReference, creds);
    }
}

Artifact writeArtifact(QTemporaryDir& dir, const QString& name, const QByteArray& bytes) {
    const QString path = dir.filePath(name);
    QFile f(path);
    f.open(QIODevice::WriteOnly);
    f.write(bytes);
    f.close();
    Artifact a;
    a.path = path;
    a.bytes = bytes.size();
    a.mime = QStringLiteral("application/octet-stream");
    a.sha256 = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
    return a;
}
}

class DropboxIntegrationTest final : public QObject {
    Q_OBJECT
private slots:

    void singleShotUploadShareRevokeAndAtomicParentRevDelete() {
        MockDropboxServer srv;
        QVERIFY(srv.start());
        CredentialStore store;
        DropboxProvider provider(store);
        const Destination dest = makeDest(srv.baseUrl());
        seedSession(store, srv, dest);

        // Create subfolder via setup.createFolder.
        Error cfErr;
        QJsonObject cfRes;
        provider.setup(QStringLiteral("createFolder"), dest, {{"name", QStringLiteral("put.gd")}},
                       syncBackground(), [&](Error e, QJsonObject r) { cfErr = e; cfRes = r; }, {}, {});
        QVERIFY2(!cfErr, qPrintable(cfErr.message));
        QCOMPARE(cfRes["folderPath"].toString(), QStringLiteral("/put.gd"));

        Destination subDest = dest;
        subDest.settings["folderPath"] = QStringLiteral("/put.gd");
        subDest.settings["folderName"] = QStringLiteral("put.gd");

        const QString unicodeName = QString::fromUtf8("café-📷.txt");
        NameCheck nc;
        provider.checkName(subDest, unicodeName, [&](NameCheck r) { nc = r; });
        QCOMPARE(nc.status, QStringLiteral("absent"));

        QTemporaryDir tmp;
        const auto art = writeArtifact(tmp, QStringLiteral("payload.txt"), QByteArray("hello dropbox unicode!"));
        UploadRequest upReq;
        upReq.destination = subDest;
        upReq.artifact = art;
        upReq.candidate = unicodeName;
        upReq.publicationId = QStringLiteral("pub-1");
        upReq.condition = QStringLiteral("absent");
        UploadResult upRes;
        provider.upload(upReq, [&](UploadResult r) { upRes = r; });
        QVERIFY2(upRes.status == QLatin1String("uploaded"), qPrintable(upRes.error.code + ": " + upRes.error.message));
        QVERIFY(!upRes.receipt.concurrencyToken.isEmpty());
        QVERIFY(!upRes.receipt.objectReference["fileId"].toString().isEmpty());
        QCOMPARE(upRes.receipt.objectReference["contentHash"].toString().toLatin1(),
                 computeContentHash(QByteArray("hello dropbox unicode!")));

        // Duplicate name hits server-side mode:"add" collision.
        UploadResult dupRes;
        provider.upload(upReq, [&](UploadResult r) { dupRes = r; });
        QCOMPARE(dupRes.status, QStringLiteral("collision"));

        // Stat confirms ownership by receipt; reconcile never adopts by hash alone (returns unknown).
        StatResult stRes;
        provider.stat(upRes.receipt, [&](StatResult r) { stRes = r; });
        QCOMPARE(stRes.status, QStringLiteral("own"));
        StatResult recRes;
        provider.reconcile(upReq, [&](StatResult r) { recRes = r; });
        QCOMPARE(recRes.status, QStringLiteral("unknown"));
        QCOMPARE(recRes.error.code, QStringLiteral("publication_unknown"));

        // Share create, already_exists recovery, inspect, revoke.
        ShareResult sh;
        provider.share({QStringLiteral("s1"), QStringLiteral("create"), upRes.receipt, {}, {}, {}},
                       [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                       [&](ShareResult r) { sh = r; });
        QCOMPARE(sh.status, QStringLiteral("shared"));
        QVERIFY(sh.receipt.directUrl.contains(QStringLiteral("/scl/fi/")));

        ShareResult shDup;
        provider.share({QStringLiteral("s1b"), QStringLiteral("create"), upRes.receipt, {}, {}, {}},
                       [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                       [&](ShareResult r) { shDup = r; });
        QCOMPARE(shDup.status, QStringLiteral("shared"));
        QCOMPARE(shDup.receipt.directUrl, sh.receipt.directUrl);

        ShareResult insp;
        provider.share({QStringLiteral("s1c"), QStringLiteral("inspect"), sh.receipt, {}, sh.progress, {}},
                       [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                       [&](ShareResult r) { insp = r; });
        QCOMPARE(insp.status, QStringLiteral("shared"));

        ShareResult rev;
        provider.share({QStringLiteral("s2"), QStringLiteral("revoke"), sh.receipt, {}, sh.progress, {}},
                       [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                       [&](ShareResult r) { rev = r; });
        QCOMPARE(rev.status, QStringLiteral("private"));
        QVERIFY(rev.receipt.directUrl.isEmpty());

        // Atomic parent_rev race guard: server mutates rev AFTER get_metadata, right on delete_v2!
        srv.control({{"simulate_parent_rev_race", true}});
        DeleteResult raceDel;
        provider.remove({QStringLiteral("d-race"), upRes.receipt, {}, {}, {}},
                        [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                        [&](DeleteResult r) { raceDel = r; });
        QCOMPARE(raceDel.status, QStringLiteral("changed"));
        QCOMPARE(raceDel.error.code, QStringLiteral("remote_changed"));

        // Upload a second file and verify normal atomic parent_rev delete + already_missing on repeat.
        UploadRequest upReq2 = upReq;
        upReq2.candidate = QStringLiteral("delete-me.txt");
        upReq2.publicationId = QStringLiteral("pub-2");
        UploadResult upRes2;
        provider.upload(upReq2, [&](UploadResult r) { upRes2 = r; });
        QCOMPARE(upRes2.status, QStringLiteral("uploaded"));

        DeleteResult delOk;
        provider.remove({QStringLiteral("d-ok"), upRes2.receipt, {}, {}, {}},
                        [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                        [&](DeleteResult r) { delOk = r; });
        QCOMPARE(delOk.status, QStringLiteral("removed"));

        DeleteResult delAgain;
        provider.remove({QStringLiteral("d-again"), upRes2.receipt, {}, {}, {}},
                        [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                        [&](DeleteResult r) { delAgain = r; });
        QCOMPARE(delAgain.status, QStringLiteral("already_missing"));
    }

    void deleteTracksImmutableFileIdAndRefusesWrongAppNamespace() {
        MockDropboxServer srv;
        QVERIFY(srv.start());
        srv.control({{"add_app_key", QStringLiteral("second-dropbox-app-key")}});

        MockKeychainStore store;
        DropboxProvider provider(store);
        const QJsonObject kcRef{{"mode", QStringLiteral("keychain")}, {"reference", QStringLiteral("putgd/dropbox/dbx-hard")}};
        const Destination dest = makeDest(srv.baseUrl(), QStringLiteral("dbx-hard"), QString(), true,
                                          QStringLiteral("dbid:AAH4f99T0taONIb-OurWxbNQ6ywGRopQngc"), kcRef);
        seedSession(store, srv, dest, QStringLiteral("test-dropbox-app-key"));

        QTemporaryDir tmp;
        const auto art = writeArtifact(tmp, QStringLiteral("same.txt"), QByteArray("identical-payload"));
        UploadResult firstUp;
        provider.upload({dest, art, QStringLiteral("same.txt"), QStringLiteral("pub-orig"), QStringLiteral("absent"), {}, {}, {}, {}, {}, {}, {}, {}, {}, false, {}},
                        [&](UploadResult r) { firstUp = r; });
        QCOMPARE(firstUp.status, QStringLiteral("uploaded"));

        // Move original file to /moved.txt and place an unrelated replacement at /same.txt.
        // Delete MUST act on the original immutable fileId, leaving /same.txt intact.
        srv.control({{"move_and_replace_file", QJsonObject{
            {"from", QStringLiteral("/same.txt")},
            {"to", QStringLiteral("/moved.txt")},
            {"replacement", QStringLiteral("foreign-replacement")}}}});

        DeleteResult delOrig;
        provider.remove({QStringLiteral("del-orig"), firstUp.receipt, {}, {}, {}},
                        [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                        [&](DeleteResult r) { delOrig = r; });
        QCOMPARE(delOrig.status, QStringLiteral("removed"));
        NameCheck replStillThere;
        provider.checkName(dest, QStringLiteral("same.txt"), [&](NameCheck r) { replStillThere = r; });
        QCOMPARE(replStillThere.status, QStringLiteral("present"));

        // Swapping to a second App key on the same account refuses operations on earlier receipts/uploads.
        const auto art2 = writeArtifact(tmp, QStringLiteral("ns.txt"), QByteArray("ns-payload"));
        UploadResult up2;
        provider.upload({dest, art2, QStringLiteral("ns.txt"), QStringLiteral("pub-ns"), QStringLiteral("absent"), {}, {}, {}, {}, {}, {}, {}, {}, {}, false, {}},
                        [&](UploadResult r) { up2 = r; });
        QCOMPARE(up2.status, QStringLiteral("uploaded"));

        const Destination dest2 = makeDest(srv.baseUrl(), QStringLiteral("dbx-app2"), QString(), true,
                                           QStringLiteral("dbid:AAH4f99T0taONIb-OurWxbNQ6ywGRopQngc"),
                                           QJsonObject{{"mode", QStringLiteral("keychain")}, {"reference", QStringLiteral("putgd/dropbox/dbx-app2")}});
        seedSession(store, srv, dest2, QStringLiteral("second-dropbox-app-key"));
        StorageReceipt wrongNsReceipt = up2.receipt;
        wrongNsReceipt.destination = dest2;
        DeleteResult delWrongNs;
        provider.remove({QStringLiteral("del-ns"), wrongNsReceipt, {}, {}, {}},
                        [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                        [&](DeleteResult r) { delWrongNs = r; });
        QCOMPARE(delWrongNs.status, QStringLiteral("failed"));
        QCOMPARE(delWrongNs.error.code, QStringLiteral("credential_setup_required"));
        QCOMPARE(delWrongNs.error.details["reason"].toString(), QStringLiteral("binding"));

        // Upload bound to App A fails honestly under App B without uploading.
        UploadRequest badUp;
        badUp.destination = dest2;
        badUp.artifact = art2;
        badUp.candidate = QStringLiteral("ns-upload.txt");
        badUp.publicationId = QStringLiteral("pub-ns-up");
        badUp.condition = QStringLiteral("absent");
        badUp.resume = QJsonObject{{"sessionId", QStringLiteral("sess-from-app-a")},
                                   {"offset", 16384},
                                   {"publicationId", QStringLiteral("pub-ns-up")},
                                   {"appNamespace", appNamespaceHash(QStringLiteral("test-dropbox-app-key"))}};
        UploadResult badUpRes;
        provider.upload(badUp, [&](UploadResult r) { badUpRes = r; });
        QCOMPARE(badUpRes.status, QStringLiteral("failed"));
        QCOMPARE(badUpRes.error.code, QStringLiteral("credential_setup_required"));
        QCOMPARE(badUpRes.error.details["reason"].toString(), QStringLiteral("binding"));
    }

    void signOutRefreshesExpiredAccessTokenAndPreservesSharedGrant() {
        MockDropboxServer srv;
        QVERIFY(srv.start());
        MockKeychainStore store;
        DropboxProvider provider(store);
        const QJsonObject kcRef{{"mode", QStringLiteral("keychain")}, {"reference", QStringLiteral("putgd/dropbox/dbx-a")}};
        const Destination dest = makeDest(srv.baseUrl(), QStringLiteral("dbx-a"), QString(), true,
                                          QStringLiteral("dbid:AAH4f99T0taONIb-OurWxbNQ6ywGRopQngc"), kcRef);
        seedSession(store, srv, dest, QStringLiteral("test-dropbox-app-key"), /*expired=*/true);

        // 1. Shared-reference sign-out detaches without revoking peer's grant.
        QJsonObject doc{{"profiles", QJsonArray{
            QJsonObject{{"id", QStringLiteral("dbx-a")}, {"provider", providerId},
                        {"settings", dest.settings}, {"credentials", kcRef}},
            QJsonObject{{"id", QStringLiteral("dbx-b")}, {"provider", providerId},
                        {"settings", dest.settings}, {"credentials", kcRef}}}}};
        Error soErr;
        QJsonObject soRes;
        provider.setup(
            QStringLiteral("signOut"), dest, {}, syncBackground(),
            [&](Error e, QJsonObject r) { soErr = e; soRes = r; }, {}, {},
            [](const Destination&) { return true; },
            [](const QString&, const QString&, const QString&) { return true; },
            [](const QString&, const QJsonObject&) { return true; },
            [&](const QString& pid, const QJsonObject& expected, const QJsonObject& newRef) -> Result {
                return {DropboxProvider::detachProfileInDocument(doc, pid, expected, dest.settings["apiUrl"], newRef), true, true};
            });
        QVERIFY2(!soErr, qPrintable(soErr.code + ": " + soErr.message));
        QVERIFY(!soRes["revoked"].toBool());
        QVERIFY(soRes["sharedGrantPreserved"].toBool());
        QVERIFY(soRes["credentialReferenceDetached"].toBool());
        QCOMPARE(srv.state()["counts"].toObject()["token_revoke"].toInt(), 0);
        QVERIFY(store.cached(QStringLiteral("dbx-b"), kcRef).has_value());

        // 2. Non-shared sign-out on expired access token refreshes first, then revokes.
        Error soErr2;
        QJsonObject soRes2;
        provider.setup(
            QStringLiteral("signOut"), dest, {}, syncBackground(),
            [&](Error e, QJsonObject r) { soErr2 = e; soRes2 = r; }, {}, {},
            [](const Destination&) { return true; });
        QVERIFY2(!soErr2, qPrintable(soErr2.code + ": " + soErr2.message));
        QVERIFY(soRes2["revoked"].toBool());
        QCOMPARE(srv.state()["counts"].toObject()["token_revoke"].toInt(), 1);
        QCOMPARE(srv.state()["revoked_refresh_count"].toInt(), 1);
    }
};

QTEST_GUILESS_MAIN(DropboxIntegrationTest)
#include "test_dropbox_integration.moc"

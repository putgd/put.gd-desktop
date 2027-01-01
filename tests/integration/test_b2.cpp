// Backblaze B2 native destination (#282) against the offline b2api v3 oracle.
#include "storage/b2/B2Provider.h"
#include "fixtures/FixtureServer.h"
#include "fixtures/HttpControl.h"
#include "fixtures/Waits.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QTemporaryDir>
#include <QTest>
#include <future>
#include <memory>

using namespace putgd;

namespace {
constexpr qint64 mib = 1024 * 1024;

class B2Fixture {
public:
    QProcess process;
    QTemporaryDir directory;
    CredentialStore credentials;
    B2Provider provider;
    QString base;
    Destination destination;

    explicit B2Fixture(b2::UploadPolicy policy = {6 * mib, 5 * mib}) : provider(credentials, policy) {
        const auto port = test::startFixtureServer(process, {B2_FIXTURE_PATH});
        if (port.isEmpty()) qFatal("fixture failed to start");
        base = "http://127.0.0.1:" + QString::fromUtf8(port);
        resetDestination();
        credentials.setSession(destination.profileId, {"PUTGD_SYNTHETIC_B2_KEY_ID", "putgd-synthetic-b2-application-key-not-real", {}});
    }
    ~B2Fixture() { test::stopFixtureServer(process); }

    void resetDestination() {
        auto settings = b2::defaults();
        settings["apiUrl"] = base;
        settings["bucket"] = "putgd-fixture-public";
        settings["objectPrefix"] = "prefix é";
        settings["requestTimeoutMs"] = test::scaled(5000);
        settings["connectTimeoutMs"] = test::scaled(1000);
        destination = {"backblaze-b2", "fixture-profile", "revision-one", settings, {{"mode", "session"}, {"reference", QJsonValue::Null}}};
    }

    QJsonObject control(const QString& path, const QJsonObject& value = {}, bool post = false) { return test::httpControl(base, path, value, post); }
    void reset(const QJsonObject& value = {}) {
        resetDestination();
        control("/__reset", value, true);
    }
    void rules(const QJsonArray& rules) { control("/__rules", {{"rules", rules}}, true); }
    QJsonObject state() { return control("/__state"); }
    QJsonArray events(const QString& call = {}) {
        QJsonArray out;
        for (const auto& e : state()["events"].toArray())
            if (call.isEmpty() || e.toObject()["call"] == call) out.append(e);
        return out;
    }
    QJsonArray versions(const QString& name = {}) {
        QJsonArray out;
        for (const auto& v : state()["versions"].toArray())
            if (name.isEmpty() || v.toObject()["fileName"] == name) out.append(v);
        return out;
    }
    template<class T, class F> T await(F start) {
        auto promise = std::make_shared<std::promise<T>>();
        auto future = promise->get_future();
        start([promise](T value) { promise->set_value(std::move(value)); });
        return future.get();
    }
    UploadRequest request(const QString& name = "a b.png", const QByteArray& bytes = "synthetic payload") {
        Artifact artifact;
        artifact.id = "synthetic-item";
        artifact.path = directory.filePath(name);
        artifact.name = name;
        artifact.mime = "image/png";
        artifact.sha256 = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
        artifact.bytes = bytes.size();
        QFile file(artifact.path);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()) qFatal("artifact fixture failed");
        file.close();
        const auto checked = await<NameCheck>([&](auto cb) { provider.checkName(destination, name, cb); });
        return UploadRequest{destination, artifact, name, "synthetic-operation/item", "absent", checked.objectReference, checked.concurrencyToken, std::make_shared<std::atomic_bool>(false)};
    }
    UploadResult upload(const UploadRequest& r) { return await<UploadResult>([&](auto cb) { provider.upload(r, cb); }); }
    DeleteResult remove(const StorageReceipt& receipt, QJsonObject progress = {}, DurableCheckpoint save = {}) {
        if (!save) save = [](auto, auto ack) { ack({}); };
        return await<DeleteResult>([&](auto cb) { provider.remove({"synthetic-delete", receipt, progress, {}}, save, cb); });
    }
};
}

class B2Test final : public QObject {
    Q_OBJECT
    std::unique_ptr<B2Fixture> fixture_;

private slots:
    void initTestCase() { fixture_ = std::make_unique<B2Fixture>(); }
    void cleanupTestCase() { fixture_.reset(); }

    void plainHttpApiIsRefused() {
        auto s = b2::defaults();
        s["bucket"] = "putgd-fixture";
        QVERIFY(!b2::validateSettings(s));
        s["apiUrl"] = "http://api.backblazeb2.com";
        QVERIFY(b2::validateSettings(s));
    }

    void singleUploadPublicLinkStatExactDeletionAndNoSecretLeak() {
        auto& f = *fixture_;
        f.reset();
        const auto request = f.request();
        QCOMPARE(request.objectReference["baseline"].toArray().size(), 0);
        const auto uploaded = f.upload(request);
        QCOMPARE(uploaded.status, QString("uploaded"));
        const auto key = QString("prefix é/a b.png");
        QCOMPARE(uploaded.receipt.objectReference["key"].toString(), key);
        const auto fileId = uploaded.receipt.objectReference["fileId"].toString();
        QVERIFY(!fileId.isEmpty());
        QCOMPARE(uploaded.receipt.concurrencyToken, fileId);
        QCOMPARE(uploaded.receipt.directUrl, f.base + "/file/putgd-fixture-public/prefix%20%C3%A9/a%20b.png");
        const auto upload = f.events("upload_file")[0].toObject();
        QCOMPARE(upload["name"].toString(), key);
        QCOMPARE(upload["info"].toObject()["putgd-publication"].toString(), QString("synthetic-operation/item"));
        QCOMPARE(upload["info"].toObject()["putgd-sha256"].toString(), request.artifact.sha256);

        const auto stat = f.await<StatResult>([&](auto cb) { f.provider.stat(uploaded.receipt, cb); });
        QCOMPARE(stat.status, QString("own"));
        QCOMPARE(stat.receipt.objectReference, uploaded.receipt.objectReference);

        // No application key or account token reaches receipts, stats, or oracle records.
        for (const auto& kept : {QJsonDocument(request.objectReference).toJson(),
                                 QJsonDocument(uploaded.receipt.toJson()).toJson(),
                                 QJsonDocument(stat.receipt.toJson()).toJson()})
            QVERIFY(!kept.contains("account-token") && !kept.contains("putgd-synthetic-b2-application-key"));
        QVERIFY(!QJsonDocument(f.state()).toJson().contains("putgd-synthetic-b2-application-key"));

        // Exact version deletion by fileId; repeat reports missing.
        QStringList phases;
        const auto removed = f.remove(uploaded.receipt, {}, [&](auto progress, auto ack) { phases << progress["phase"].toString(); ack({}); });
        QCOMPARE(removed.status, QString("removed"));
        QCOMPARE(phases, QStringList({"delete_intent", "done"}));
        QCOMPARE(f.events("b2_delete_file_version")[0].toObject()["body"].toObject()["fileId"].toString(), fileId);
        QVERIFY(f.versions(key).isEmpty());
        QCOMPARE(f.remove(uploaded.receipt).status, QString("missing"));
    }

    void collisionOverwriteLostReplyAndChangedVersionDeleteSafety() {
        auto& f = *fixture_;

        // Concurrent competitor upload of the same name is detected as collision and our copy is removed.
        f.reset();
        auto raceReq = f.request("race.png");
        f.rules({QJsonObject{{"call", "upload_file"}, {"competitor", true}}});
        const auto raceRes = f.upload(raceReq);
        QCOMPARE(raceRes.status, QString("collision"));
        QCOMPARE(raceRes.error.code, QString("precondition_changed"));
        const auto left = f.versions("prefix é/race.png");
        QCOMPARE(left.size(), 1);
        QVERIFY(left[0].toObject()["fileId"].toString().startsWith("competitor-"));

        // Overwrite (condition="match") is refused honestly before uploading any bytes.
        f.reset();
        auto overwriteReq = f.request();
        overwriteReq.condition = "match";
        const auto overwriteRes = f.upload(overwriteReq);
        QCOMPARE(overwriteRes.status, QString("failed"));
        QCOMPARE(overwriteRes.error.code, QString("unsupported_capability"));
        QVERIFY(f.events("upload_file").isEmpty());

        // Dropped upload reply stays unknown and is never resent automatically.
        f.reset();
        f.rules(QJsonArray{QJsonObject{{"call", "upload_file"}, {"drop", true}}});
        const auto lostRes = f.upload(f.request("lost.png"));
        QCOMPARE(lostRes.status, QString("unknown"));
        QCOMPARE(f.events("upload_file").size(), 1);

        // Changed publicationId refuses deletion without sending b2_delete_file_version.
        f.reset();
        const auto uploaded = f.upload(f.request("owned.png"));
        QCOMPARE(uploaded.status, QString("uploaded"));
        auto altered = uploaded.receipt;
        altered.publicationId = "someone-else";
        QCOMPARE(f.remove(altered).status, QString("changed"));
        QVERIFY(f.events("b2_delete_file_version").isEmpty());
    }

    void authorizedLinkScopingForeignRefusalAndJournalRedaction() {
        auto& f = *fixture_;
        f.reset();
        f.destination.settings["bucket"] = "putgd-fixture-private";
        f.destination.settings["linkMode"] = "authorized";
        f.destination.settings["linkValidityDays"] = 3;

        const auto uploaded = f.upload(f.request("private.png"));
        QCOMPARE(uploaded.status, QString("uploaded"));
        QVERIFY(uploaded.receipt.directUrl.endsWith("/file/putgd-fixture-private/prefix%20%C3%A9/private.png?Authorization=dl%3Aprefix%20%C3%A9%2Fprivate.png"));
        const auto auth = f.events("b2_get_download_authorization")[0].toObject()["body"].toObject();
        QCOMPARE(auth["fileNamePrefix"].toString(), QString("prefix é/private.png"));
        QCOMPARE(auth["validDurationInSeconds"].toInt(), 3 * 86400);

        // Replacing the file with a newer foreign version makes refreshLink refuse cleanly.
        const auto recorded = f.versions().first().toObject();
        auto replacement = recorded;
        replacement["fileId"] = "newer-foreign-version";
        replacement["fileInfo"] = QJsonObject{};
        f.reset({{"versions", QJsonArray{recorded, replacement}}});
        f.destination.settings["bucket"] = "putgd-fixture-private";
        f.destination.settings["linkMode"] = "authorized";
        auto expired = uploaded.receipt;
        expired.objectReference["linkExpiresAt"] = "2000-01-01T00:00:00.000Z";
        const auto refused = f.await<StatResult>([&](auto cb) { f.provider.refreshLink(expired, cb); });
        QCOMPARE(refused.status, QString("foreign"));
        QVERIFY(f.events("b2_get_download_authorization").isEmpty());

        // #1680: testDestination opens its authorized link, cleans up, and keeps no download token in journal or result.
        f.reset();
        f.destination.settings["bucket"] = "putgd-fixture-private";
        f.destination.settings["linkMode"] = "authorized";
        QJsonArray journal;
        const auto tested = f.await<std::pair<QJsonObject, Error>>([&](auto cb) {
            f.provider.testDestination(f.destination, [&journal](auto value, auto ack) { journal.append(value); ack({}); },
                                       [cb](QJsonObject value, Error e) { cb({std::move(value), std::move(e)}); });
        });
        QVERIFY2(!tested.second, qPrintable(tested.second.message));
        QVERIFY(tested.first["publicReachable"].toBool());
        QCOMPARE(tested.first["cleanupStatus"].toString(), QString("removed"));
        QVERIFY(!journal.isEmpty());
        for (const auto& written : {QJsonDocument(journal).toJson(), QJsonDocument(tested.first).toJson()})
            QVERIFY(!written.contains("Authorization="));
    }
};

QTEST_GUILESS_MAIN(B2Test)
#include "test_b2.moc"

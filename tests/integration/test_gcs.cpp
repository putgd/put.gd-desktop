// Google Cloud Storage JSON API v1 destination (#2339) against the offline mock GCS oracle.
#include "storage/gcs/GcsProvider.h"
#include "fixtures/FixtureServer.h"
#include "fixtures/HttpControl.h"
#include "fixtures/Waits.h"
#include <QCryptographicHash>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QProcess>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>
#include <future>
#include <memory>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

using namespace putgd;

namespace {
constexpr qint64 kib = 1024;

struct RsaPair {
    QString privatePem;
    QString publicPem;
};

RsaPair generateKeyPair() {
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> ctx(EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), &EVP_PKEY_CTX_free);
    if (!ctx || EVP_PKEY_keygen_init(ctx.get()) != 1 || EVP_PKEY_CTX_set_rsa_keygen_bits(ctx.get(), 2048) != 1)
        qFatal("failed to initialize RSA keygen context");
    EVP_PKEY* raw = nullptr;
    if (EVP_PKEY_keygen(ctx.get(), &raw) != 1 || !raw)
        qFatal("failed to generate RSA keypair");
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey(raw, &EVP_PKEY_free);

    std::unique_ptr<BIO, decltype(&BIO_free)> privBio(BIO_new(BIO_s_mem()), &BIO_free);
    if (!privBio || PEM_write_bio_PrivateKey(privBio.get(), pkey.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1)
        qFatal("failed to serialize RSA private key");
    char* privPtr = nullptr;
    const long privLen = BIO_get_mem_data(privBio.get(), &privPtr);

    std::unique_ptr<BIO, decltype(&BIO_free)> pubBio(BIO_new(BIO_s_mem()), &BIO_free);
    if (!pubBio || PEM_write_bio_PUBKEY(pubBio.get(), pkey.get()) != 1)
        qFatal("failed to serialize RSA public key");
    char* pubPtr = nullptr;
    const long pubLen = BIO_get_mem_data(pubBio.get(), &pubPtr);
    if (!privPtr || privLen <= 0 || !pubPtr || pubLen <= 0)
        qFatal("empty RSA key PEM");

    return {QString::fromLatin1(privPtr, qsizetype(privLen)), QString::fromLatin1(pubPtr, qsizetype(pubLen))};
}

class GcsFixture {
public:
    QProcess process;
    QTemporaryDir directory;
    CredentialStore credentials;
    GcsProvider provider;
    RsaPair keyPair;
    QString base;
    Destination destination;

    explicit GcsFixture(gcs::UploadPolicy policy = {512 * kib, 256 * kib})
        : provider(credentials, policy), keyPair(generateKeyPair()) {
        const auto port = test::startFixtureServer(process, {QStringLiteral(GCS_FIXTURE_PATH)});
        if (port.isEmpty()) qFatal("gcs fixture failed to start");
        base = QStringLiteral("http://127.0.0.1:") + QString::fromUtf8(port);
        resetDestination();
        const QJsonObject sa{
            {"type", QStringLiteral("service_account")},
            {"client_email", QStringLiteral("synthetic@example-project.iam.gserviceaccount.com")},
            {"private_key", keyPair.privatePem},
            {"token_uri", base + QStringLiteral("/token")},
        };
        Credentials c;
        c.values.insert(gcs::serviceAccountKey(), QString::fromUtf8(QJsonDocument(sa).toJson(QJsonDocument::Compact)));
        credentials.setSession(destination.profileId, c);
    }
    ~GcsFixture() { test::stopFixtureServer(process); }

    void resetDestination() {
        auto settings = gcs::defaults();
        settings["apiUrl"] = base;
        settings["bucket"] = QStringLiteral("gcs.put.gd");
        settings["objectPrefix"] = QStringLiteral("prefix é");
        settings["requestTimeoutMs"] = test::scaled(10000);
        settings["connectTimeoutMs"] = test::scaled(2000);
        destination = {gcs::providerId, QStringLiteral("fixture-gcs"), QStringLiteral("rev-1"), settings,
                       {{"mode", QStringLiteral("session")}, {"reference", QJsonValue::Null}}};
    }

    QJsonObject control(const QString& path, const QJsonObject& value = {}, bool post = false) {
        return test::httpControl(base, path, value, post);
    }
    void reset(QJsonObject value = {}) {
        resetDestination();
        value["publicKeyPem"] = keyPair.publicPem;
        value["clientEmail"] = QStringLiteral("synthetic@example-project.iam.gserviceaccount.com");
        control(QStringLiteral("/__reset"), value, true);
    }
    void rules(const QJsonArray& list) { control(QStringLiteral("/__rules"), {{"rules", list}}, true); }
    QJsonObject state() { return control(QStringLiteral("/__state")); }
    QJsonObject putForeign(const QString& name, const QString& body = QStringLiteral("foreign"), const QJsonObject& metadata = {}) {
        QJsonObject req{{"name", name}, {"body", body}};
        if (!metadata.isEmpty()) req["metadata"] = metadata;
        return control(QStringLiteral("/__put_foreign"), req, true);
    }

    template<class T, class F> T await(F start) {
        auto promise = std::make_shared<std::promise<T>>();
        auto future = promise->get_future();
        start([promise](T value) { promise->set_value(std::move(value)); });
        return future.get();
    }

    UploadRequest request(const QString& name = QStringLiteral("a b.png"), const QByteArray& bytes = "synthetic gcs payload") {
        Artifact artifact;
        artifact.id = QStringLiteral("synthetic-item-") + name;
        artifact.path = directory.filePath(name);
        artifact.name = name;
        artifact.mime = QStringLiteral("image/png");
        artifact.sha256 = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
        artifact.bytes = bytes.size();
        QFile file(artifact.path);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()) qFatal("artifact write failed");
        file.close();
        const auto checked = await<NameCheck>([&](auto cb) { provider.checkName(destination, name, cb); });
        return UploadRequest{destination, artifact, name, QStringLiteral("pub-") + name, QStringLiteral("absent"),
                             checked.objectReference, checked.concurrencyToken, std::make_shared<std::atomic_bool>(false)};
    }

    UploadResult upload(const UploadRequest& r) { return await<UploadResult>([&](auto cb) { provider.upload(r, cb); }); }
    StatResult stat(const StorageReceipt& receipt) { return await<StatResult>([&](auto cb) { provider.stat(receipt, cb); }); }
    StatResult refresh(const StorageReceipt& receipt) { return await<StatResult>([&](auto cb) { provider.refreshLink(receipt, cb); }); }
    StatResult reconcile(const UploadRequest& r) { return await<StatResult>([&](auto cb) { provider.reconcile(r, cb); }); }
    DeleteResult remove(const StorageReceipt& receipt, QJsonObject progress = {}, DurableCheckpoint save = {}) {
        if (!save) save = [](auto, auto ack) { ack({}); };
        return await<DeleteResult>([&](auto cb) { provider.remove({QStringLiteral("del-1"), receipt, progress, {}}, save, cb); });
    }
    QPair<int, QByteArray> fetch(const QString& urlText) {
        QNetworkAccessManager nam;
        QNetworkRequest req{QUrl(urlText, QUrl::StrictMode)};
        auto* reply = nam.get(req);
        if (!test::waitFor([&] { return reply->isFinished(); }, 15000)) reply->abort();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray body = reply->readAll();
        reply->deleteLater();
        return {status, body};
    }
};
}

class GcsIntegrationTest final : public QObject {
    Q_OBJECT
    std::unique_ptr<GcsFixture> fixture_;

private slots:
    void initTestCase() { fixture_ = std::make_unique<GcsFixture>(); }
    void cleanupTestCase() { fixture_.reset(); }

    void uploadCollisionPermanentDeleteAndFailedCheckpointSafety() {
        auto& f = *fixture_;
        f.reset();

        const QByteArray payload = "hello google cloud storage!";
        auto req = f.request(QStringLiteral("shot 1.png"), payload);
        const auto uploaded = f.upload(req);
        QCOMPARE(uploaded.status, QString("uploaded"));
        QVERIFY(!uploaded.error);
        const auto& receipt = uploaded.receipt;
        QCOMPARE(receipt.objectReference["key"].toString(), QStringLiteral("prefix é/shot 1.png"));
        QCOMPARE(receipt.directUrl, f.base + QStringLiteral("/gcs.put.gd/prefix%20%C3%A9/shot%201.png"));

        // Anonymous public fetch works, stat confirms own, reconcile matches publication+sha256.
        const auto [status, body] = f.fetch(receipt.directUrl);
        QCOMPARE(status, 200);
        QCOMPARE(body, payload);
        QCOMPARE(f.stat(receipt).status, QString("own"));
        QCOMPARE(f.reconcile(req).status, QString("own"));

        // Second upload with condition=absent hits HTTP 412 -> collision without overwriting.
        const auto dup = f.upload(req);
        QCOMPARE(dup.status, QString("collision"));
        QCOMPARE(dup.error.code, QString("precondition_changed"));

        // Failed checkpoint blocks destructive delete.
        const auto blockedDel = f.remove(receipt, {}, [](const QJsonObject&, std::function<void(Error)> ack) {
            ack({QStringLiteral("journal_failed"), QStringLiteral("disk full"), {}});
        });
        QCOMPARE(blockedDel.status, QString("failed"));
        QCOMPARE(f.stat(receipt).status, QString("own"));

        // Conditional delete checkpoints delete_intent before DELETE, then removes object.
        QList<QJsonObject> checkpoints;
        const auto del = f.remove(receipt, {}, [&](const QJsonObject& cp, std::function<void(Error)> ack) {
            checkpoints.append(cp);
            ack({});
        });
        QCOMPARE(del.status, QString("removed"));
        QVERIFY(checkpoints.size() >= 2);
        QCOMPARE(checkpoints.first()["phase"].toString(), QString("delete_intent"));
        QCOMPARE(checkpoints.last()["phase"].toString(), QString("done"));
        QCOMPARE(f.stat(receipt).status, QString("missing"));

        // Versioned bucket permanent delete leaves zero noncurrent copies.
        f.reset({{"versioning", true}});
        const auto vUp = f.upload(f.request(QStringLiteral("ver.txt"), "versioned data"));
        QCOMPARE(vUp.status, QString("uploaded"));
        QCOMPARE(f.remove(vUp.receipt).status, QString("removed"));
        QCOMPARE(f.state()["noncurrent"].toArray().size(), 0);
        QCOMPARE(f.state()["objects"].toObject().size(), 0);
    }

    void v4SignedUrlForeignRefusalAndErrorSafety() {
        auto& f = *fixture_;
        f.reset({{"publicBucket", false}});
        f.destination.settings["linkMode"] = QStringLiteral("signed");
        f.destination.settings["linkValidityDays"] = 3;

        const QByteArray payload = "private gcs payload";
        const auto uploaded = f.upload(f.request(QStringLiteral("priv.png"), payload));
        QCOMPARE(uploaded.status, QString("uploaded"));
        const auto& receipt = uploaded.receipt;
        QVERIFY(receipt.directUrl.contains(QStringLiteral("X-Goog-Algorithm=GOOG4-RSA-SHA256")));
        QVERIFY(receipt.directUrl.contains(QStringLiteral("X-Goog-Signature=")));

        // Unsigned URL is rejected (403); signed URL passes full RS256 verification (200).
        const QString unsignedUrl = f.base + QStringLiteral("/gcs.put.gd/prefix%20%C3%A9/priv.png");
        QCOMPARE(f.fetch(unsignedUrl).first, 403);
        const auto [signedStatus, signedBody] = f.fetch(receipt.directUrl);
        QCOMPARE(signedStatus, 200);
        QCOMPARE(signedBody, payload);

        // Replacing object with a foreign object makes stat, refreshLink, and remove refuse cleanly.
        f.putForeign(QStringLiteral("prefix é/priv.png"), QStringLiteral("replaced"));
        QCOMPARE(f.stat(receipt).status, QString("foreign"));
        QCOMPARE(f.refresh(receipt).status, QString("foreign"));
        QCOMPARE(f.remove(receipt).status, QString("changed"));

        // Reconcile requires exact putgd-sha256 (rejects foreign object missing sha256 metadata).
        f.reset();
        auto strictReq = f.request(QStringLiteral("strict.txt"), "reconcile strict payload");
        f.putForeign(QStringLiteral("prefix é/strict.txt"), QStringLiteral("reconcile strict payload"),
                     QJsonObject{{"putgd-publication-id", strictReq.publicationId}});
        QCOMPARE(f.reconcile(strictReq).status, QString("foreign"));

        // Mismatched resumable journal pointing to an untrusted host fails honestly without sending tokens there.
        auto badReq = f.request(QStringLiteral("baduri.bin"), "bad-journal");
        badReq.resume = QJsonObject{
            {"schemaVersion", 1}, {"bucket", "gcs.put.gd"}, {"key", "prefix é/other.bin"},
            {"uploadId", "https://evil.example.com/upload/storage/v1/b/gcs.put.gd/o?upload_id=x"},
            {"artifactId", "other"}, {"sha256", "other"}, {"bytes", 1234}};
        const auto badUp = f.upload(badReq);
        QCOMPARE(badUp.status, QString("failed"));
        QCOMPARE(badUp.error.code, QString("gcs_journal_invalid"));
    }

    void testDestinationScrubsSignatureAndRejectsPublicBucketInSignedMode() {
        auto& f = *fixture_;
        f.reset({{"publicBucket", false}, {"bucketGetStatus", 403}, {"listStatus", 403}});
        f.destination.settings["linkMode"] = QStringLiteral("signed");

        QList<QJsonObject> checkpoints;
        QJsonObject out;
        Error err;
        auto promise = std::make_shared<std::promise<void>>();
        auto future = promise->get_future();
        f.provider.testDestination(
            f.destination,
            [&](const QJsonObject& cp, std::function<void(Error)> ack) { checkpoints.append(cp); ack({}); },
            [&](QJsonObject result, Error e) { out = std::move(result); err = std::move(e); promise->set_value(); });
        future.get();

        QVERIFY2(!err, qPrintable(err.code + ": " + err.message));
        QCOMPARE(out["uploadStatus"].toString(), QString("uploaded"));
        QVERIFY(out["signedReachable"].toBool());
        QVERIFY(out["unsignedDenied"].toBool());
        QCOMPARE(out["cleanupStatus"].toString(), QString("removed"));
        for (const auto& cp : checkpoints)
            QVERIFY(!QString::fromUtf8(QJsonDocument(cp).toJson(QJsonDocument::Compact)).contains("X-Goog-Signature"));
        QVERIFY(!out["receipt"].toObject()["directUrl"].toString().contains("X-Goog-Signature"));
        QCOMPARE(f.state()["objects"].toObject().size(), 0);

        // Signed-mode testDestination MUST fail on a publicly readable bucket.
        f.reset({{"publicBucket", true}});
        f.destination.settings["linkMode"] = QStringLiteral("signed");
        QJsonObject pubOut;
        Error pubErr;
        auto p2 = std::make_shared<std::promise<void>>();
        auto fut2 = p2->get_future();
        f.provider.testDestination(
            f.destination,
            [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
            [&](QJsonObject result, Error e) { pubOut = std::move(result); pubErr = std::move(e); p2->set_value(); });
        fut2.get();
        QCOMPARE(pubErr.code, QString("public_url_unreachable"));
        QVERIFY(!pubOut["unsignedDenied"].toBool());
        QCOMPARE(pubOut["cleanupStatus"].toString(), QString("removed"));
        QCOMPARE(f.state()["objects"].toObject().size(), 0);
    }
};

QTEST_GUILESS_MAIN(GcsIntegrationTest)
#include "test_gcs.moc"

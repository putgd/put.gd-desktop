#include "storage/proton/ProtonProvider.h"
#include "app/LocalServer.h"
#include "core/HistoryStore.h"
#include "fixtures/U2Fixtures.h"
#include "fixtures/Waits.h"
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QTest>
#include <atomic>
#include <memory>

using namespace putgd;

namespace {
class SharingFixture final : public StorageProvider {
public:
    putgd::test::OpaqueProvider storage;
    std::atomic_int shares{0};
    bool privateDefault = false;
    bool changedShareIdentity = false;
    QString recordShareId;
    QString sharedLink = QStringLiteral("https://example.invalid/recorded#secret");
    QList<QJsonObject> requestProgress;

    ProviderCapabilities capabilities(const Destination& d) const override {
        auto c = storage.capabilities(d);
        c.sharing = true;
        c.privateUploads = true;
        return c;
    }
    QString defaultPublicationMode(const Destination&) const override {
        return privateDefault ? QStringLiteral("private") : QStringLiteral("share");
    }
    QString serializationKey(const Destination& d, const QJsonObject& o, const QString& n) const override { return storage.serializationKey(d, o, n); }
    Error validateSettings(const QJsonObject& s) const override { return storage.validateSettings(s); }
    void checkName(const Destination& d, const QString& n, std::function<void(NameCheck)> cb, std::shared_ptr<std::atomic_bool> cancellation = {}) override {
        storage.checkName(d, n, cb, cancellation);
    }
    void upload(const UploadRequest& r, std::function<void(UploadResult)> cb) override {
        storage.upload(r, [cb](UploadResult result) {
            result.receipt.directUrl.clear();
            cb(result);
        });
    }
    void stat(const StorageReceipt& r, std::function<void(StatResult)> cb) override { storage.stat(r, cb); }
    void reconcile(const UploadRequest& r, std::function<void(StatResult)> cb) override { storage.reconcile(r, cb); }
    void remove(const DeleteRequest& r, DurableCheckpoint d, std::function<void(DeleteResult)> cb) override { storage.remove(r, d, cb); }
    void share(const ShareRequest& r, DurableCheckpoint durable, std::function<void(ShareResult)> cb) override {
        requestProgress.append(r.progress);
        const QJsonObject recorded = recordShareId.isEmpty() || r.action != QLatin1String("create")
            ? QJsonObject{}
            : QJsonObject{{"schemaVersion", 1}, {"phase", "created"}, {"shareId", recordShareId}};
        const auto complete = [this, r, cb, recorded](Error e) {
            if (e) { cb({"failed", r.receipt, {}, e}); return; }
            auto receipt = r.receipt;
            if (r.action == QLatin1String("inspect")) {
                receipt.directUrl = QStringLiteral("https://example.invalid/recorded#secret");
                cb({"shared", receipt, {}, {}, {}});
                return;
            }
            ++shares;
            if (r.action == QLatin1String("create")) receipt.directUrl = sharedLink;
            else receipt.directUrl.clear();
            if (changedShareIdentity) receipt.concurrencyToken = QStringLiteral("different-revision");
            cb({r.action == QLatin1String("create") ? "shared" : "revoked", receipt, recorded, {}, {}});
        };
        if (r.action == QLatin1String("inspect")) complete({});
        else durable({{"schemaVersion", 1}, {"phase", "intent"}}, complete);
    }
};
}

class ProtonTest final : public QObject {
    Q_OBJECT

    static Operation uploaded() {
        Operation op;
        op.id = QStringLiteral("operation");
        op.created = QStringLiteral("2026-10-13T00:00:00Z");
        OperationItem item;
        item.artifact.id = QStringLiteral("item");
        item.artifact.name = QStringLiteral("sample.txt");
        item.uploadStatus = QStringLiteral("uploaded");
        item.receipt.destination = {"proton-drive", "profile", "revision", ProtonProvider::defaults(),
                                    {{"mode", "keychain"}, {"reference", "putgd/proton/profile"}}};
        item.receipt.objectReference = {{"nodeUid", "synthetic-node"}, {"revisionUid", "synthetic-revision"}};
        item.receipt.publicationId = QStringLiteral("publication");
        item.receipt.concurrencyToken = QStringLiteral("synthetic-revision");
        item.receipt.directUrl = QStringLiteral("https://drive.proton.me/urls/synthetic#access");
        item.shareStatus = QStringLiteral("shared");
        op.items = {item};
        return op;
    }

private slots:
    // #2005: no Bun switch or caller-set Proton variable reaches the helper.
    void helperEnvironmentDropsBunAndProtonSwitches() {
        QProcessEnvironment host;
        host.insert("PATH", "/usr/bin");
        host.insert("HOME", "/home/synthetic");
        host.insert("DBUS_SESSION_BUS_ADDRESS", "unix:path=/run/user/1000/bus");
        host.insert("BUN_OPTIONS", "--experimental-http3-fetch");
        host.insert("BUN_FEATURE_FLAG_EXPERIMENTAL_HTTP3_CLIENT", "1");
        host.insert("BUN_BE_BUN", "1");
        host.insert("PROTON_DRIVE_API", "https://example.invalid");
        host.insert("PUTGD_PROTON_DATA_DIR", "/tmp/elsewhere");
        const auto env = ProtonProvider::helperEnvironment(host, "/run/synthetic/proton");
        for (const auto& key : env.keys())
            QVERIFY2(!key.startsWith("BUN_") && !key.startsWith("PROTON_DRIVE_"), qPrintable(key));
        QCOMPARE(env.value("PUTGD_PROTON_DATA_DIR"), QString("/run/synthetic/proton"));
        QCOMPARE(env.value("PATH"), QString("/usr/bin"));
        QCOMPARE(env.value("HOME"), QString("/home/synthetic"));
    }

    void credentialModesSettingsAndCapabilities() {
        ProtonProvider provider;
        auto settings = provider.defaults();
        QVERIFY(!provider.validateSettings(settings));

        // Secrets never live in settings.
        auto withSecret = settings;
        withSecret["password"] = "must-not-be-settings";
        QVERIFY(provider.validateSettings(withSecret));

        // Older configs without folderName and configs with Unicode folderName both validate.
        settings["accountRootUid"] = QString(22, 'a') + "~" + QString(22, 'b');
        settings["folderUid"] = QString(22, 'a') + "~" + QString(22, 'c');
        settings["folderName"] = QString::fromUtf8("Synthetic folder – 📁");
        QVERIFY(!provider.validateSettings(settings));
        auto missingFolder = settings;
        missingFolder["folderUid"] = "";
        QVERIFY(provider.validateSettings(missingFolder));

        const auto caps = provider.capabilities({});
        QVERIFY(caps.conditionalCreate && caps.sharing && caps.privateUploads);
        QVERIFY(!caps.conditionalReplace && !caps.remove);

        // Proton requires keychain mode; session mode is refused by SettingsService and LocalServer.
        ProviderRegistry registry;
        registry.add("proton-drive", std::make_shared<ProtonProvider>());
        registry.add("opaque", std::make_shared<SharingFixture>());
        QTemporaryDir tmp;
        auto doc = putgd::test::configuration(tmp.path());
        auto profile = doc["profiles"].toArray().first().toObject();
        profile["provider"] = "proton-drive";
        profile["settings"] = ProtonProvider::defaults();
        doc["profiles"] = QJsonArray{profile};
        SettingsService svc(tmp.filePath("config.json"),
                            [&](auto id, auto value) { return registry.validate(id, value); },
                            nullptr,
                            [&](auto id, auto value) { return registry.validateCredentials(id, value); });
        QCOMPARE(svc.save(doc, {}).error.code, QString("config_invalid"));
        putgd::test::Source source;
        OperationService operations(tmp.filePath("data"), svc, registry, source);
        HistoryService history(operations);
        LocalServer server(svc, operations, history);
        Error validation;
        server.dispatch({{"schemaVersion", 1}, {"requestId", "synthetic"}, {"session", server.socketPath()},
                         {"method", "settings.validate"}, {"params", QJsonObject{{"document", doc}}}},
                        [&](Error e, QJsonObject) { validation = e; });
        QCOMPARE(validation.code, QString("config_invalid"));
        profile["credentials"] = QJsonObject{{"mode", "keychain"}, {"reference", "putgd/proton/synthetic"}};
        doc["profiles"] = QJsonArray{profile};
        QVERIFY(svc.save(doc, {}));
    }

    // #1872: Nextcloud revoke carries the recorded share ID and token digest, never the raw token,
    // and neither field leaks to History or IPC clients.
    void nextcloudRevokeCarriesTheRecordedShareWithoutLeakingTokens() {
        QTemporaryDir tmp;
        ProviderRegistry registry;
        auto provider = std::make_shared<SharingFixture>();
        provider->recordShareId = QStringLiteral("7");
        provider->sharedLink = QStringLiteral("https://cloud.example.invalid/s/SyntheticShareToken1");
        registry.add("nextcloud", provider);
        auto doc = putgd::test::configuration(tmp.path());
        auto profiles = doc["profiles"].toArray();
        auto profile = profiles[0].toObject();
        profile["provider"] = "nextcloud";
        profiles[0] = profile;
        doc["profiles"] = profiles;
        SettingsService settings(tmp.filePath("config.json"), [&](auto id, auto value) { return registry.validate(id, value); });
        QVERIFY(settings.save(doc, {}));
        putgd::test::Source source;
        source.payload = putgd::test::textPayload();
        OperationService operations(tmp.filePath("data"), settings, registry, source);
        HistoryService history(operations);
        PUTGD_TRY_VERIFY(operations.ready());
        QString id;
        operations.invoke("clipboard", [&](Error e, QJsonObject d) { QVERIFY(!e); id = d["operationId"].toString(); });
        PUTGD_TRY_VERIFY(!id.isEmpty());
        PUTGD_TRY_COMPARE(operations.diagnostics()["activeOperations"].toInt(), 0);
        HistoryStore store(operations.databasePath());
        const auto item = store.operation(id).items.first();
        QCOMPARE(item.shareStatus, QString("shared"));

        QJsonObject reply;
        QString revokeId;
        history.changeSharing(item.artifact.id, "revoke", {}, [&](Error e, QJsonObject d) {
            QVERIFY(!e);
            reply = d;
            revokeId = d["shareOperationId"].toString();
        });
        PUTGD_TRY_COMPARE(store.sharing(revokeId)["status"].toString(), QString("revoked"));
        const auto sent = provider->requestProgress.last();
        QCOMPARE(sent["shareId"].toString(), QString("7"));
        QCOMPARE(sent["tokenDigest"].toString(),
                 QString::fromLatin1(QCryptographicHash::hash("SyntheticShareToken1", QCryptographicHash::Sha256).toHex()));
        QVERIFY(!QJsonDocument(sent).toJson().contains("SyntheticShareToken1"));
        QVERIFY(!reply["sharing"].toObject()["progress"].toObject().contains("tokenDigest"));
        QVERIFY(!reply["sharing"].toObject()["progress"].toObject().contains("shareId"));

        QJsonObject detail;
        history.detail(item.artifact.id, [&](Error e, QJsonObject d) { QVERIFY(!e); detail = d; });
        PUTGD_TRY_VERIFY(!detail.isEmpty());
        QVERIFY(!detail["shareProgress"].toObject().contains("shareId"));
        QVERIFY(!detail["shareProgress"].toObject().contains("tokenDigest"));
        operations.shutdown();
    }

    void changedShareReceiptIsNeverExposed() {
        QTemporaryDir tmp;
        ProviderRegistry registry;
        auto provider = std::make_shared<SharingFixture>();
        provider->changedShareIdentity = true;
        registry.add("opaque", provider);
        SettingsService settings(tmp.filePath("config.json"), [&](auto id, auto value) { return registry.validate(id, value); });
        QVERIFY(settings.save(putgd::test::configuration(tmp.path()), {}));
        putgd::test::Source source;
        source.payload = putgd::test::textPayload();
        OperationService operations(tmp.filePath("data"), settings, registry, source);
        PUTGD_TRY_VERIFY(operations.ready());
        QString id;
        operations.invoke("clipboard", [&](Error e, QJsonObject d) { QVERIFY(!e); id = d["operationId"].toString(); });
        PUTGD_TRY_VERIFY(!id.isEmpty());
        PUTGD_TRY_COMPARE(operations.diagnostics()["activeOperations"].toInt(), 0);
        HistoryStore store(operations.databasePath());
        const auto item = store.operation(id).items.first();
        QCOMPARE(item.shareStatus, QString("unknown"));
        QVERIFY(item.receipt.directUrl.isEmpty());
        QCOMPARE(source.copies, 0);
        QVERIFY(!store.detail(item.artifact.id)["linkAvailable"].toBool());
        operations.shutdown();
    }

    // S1: a private upload makes no link, sharing later needs no reupload, and Retry never re-shares a revoked link.
    void privateUploadSharesLaterWithoutReupload() {
        QTemporaryDir tmp;
        ProviderRegistry registry;
        auto provider = std::make_shared<SharingFixture>();
        provider->privateDefault = true;
        registry.add("opaque", provider);
        SettingsService settings(tmp.filePath("config.json"), [&](auto id, auto value) { return registry.validate(id, value); });
        QVERIFY(settings.save(putgd::test::configuration(tmp.path()), {}));
        putgd::test::Source source;
        source.payload = putgd::test::textPayload();
        OperationService operations(tmp.filePath("data"), settings, registry, source);
        PUTGD_TRY_VERIFY(operations.ready());
        QString operationId;
        operations.invoke("clipboard", [&](Error e, QJsonObject d) { QVERIFY(!e); operationId = d["operationId"].toString(); });
        PUTGD_TRY_VERIFY(!operationId.isEmpty());
        PUTGD_TRY_COMPARE(provider->storage.uploads.load(), 1);
        PUTGD_TRY_COMPARE(operations.diagnostics()["activeOperations"].toInt(), 0);
        QCOMPARE(source.copies, 0);
        QCOMPARE(provider->shares.load(), 0);
        HistoryStore store(operations.databasePath());
        const auto item = store.operation(operationId).items.first();
        QCOMPARE(item.shareStatus, QString("private"));

        HistoryService history(operations);
        QString shareId;
        history.changeSharing(item.artifact.id, "create", {}, [&](Error e, QJsonObject r) { QVERIFY(!e); shareId = r["shareOperationId"].toString(); });
        PUTGD_TRY_VERIFY(!shareId.isEmpty());
        PUTGD_TRY_COMPARE(store.sharing(shareId)["status"].toString(), QString("shared"));
        QVERIFY(store.detail(item.artifact.id)["linkAvailable"].toBool());
        QCOMPARE(provider->storage.uploads.load(), 1);

        QString revokeId;
        history.changeSharing(item.artifact.id, "revoke", {}, [&](Error e, QJsonObject r) { QVERIFY(!e); revokeId = r["shareOperationId"].toString(); });
        PUTGD_TRY_VERIFY(!revokeId.isEmpty());
        PUTGD_TRY_COMPARE(store.sharing(revokeId)["status"].toString(), QString("revoked"));
        QVERIFY(!store.detail(item.artifact.id)["linkAvailable"].toBool());

        bool retried = false;
        operations.retry(operationId, [&](Error e, QJsonObject) { QVERIFY(!e); retried = true; });
        PUTGD_TRY_VERIFY(retried);
        PUTGD_TRY_COMPARE(operations.diagnostics()["activeOperations"].toInt(), 0);
        QCOMPARE(provider->shares.load(), 2);
        QCOMPARE(provider->storage.uploads.load(), 1);
        QVERIFY(!store.detail(item.artifact.id)["linkAvailable"].toBool());
        operations.shutdown();
    }

    void compiledRuntimeRejectsInvalidInputWithoutAccountAccess() {
#if PUTGD_TEST_PROTON_BUNDLED
        ProtonProvider provider;
        Destination destination{"proton-drive", "synthetic", "revision", ProtonProvider::defaults(),
                                {{"mode", "keychain"}, {"reference", "putgd/proton/synthetic-parser-test"}}};
        Error error;
        destination.settings["accountRootUid"] = QString(22, 'a') + "~" + QString(22, 'b');
        destination.settings["folderUid"] = QString(22, 'a') + "~" + QString(22, 'c');
        destination.settings["folderName"] = QStringLiteral("Synthetic folder");
        provider.setup("storeSharePassword", destination, {{"reference", "synthetic-reference"}, {"password", ""}}, error);
        QCOMPARE(error.code, QString("invalid_request"));
        QCOMPARE(provider.diagnostics()["activeHelpers"].toInt(), 0);
#else
        QSKIP("This build intentionally excludes the separately provisioned runtime");
#endif
    }

    void failedCheckpointPreventsHelperStart() {
        ProtonProvider provider;
        ShareRequest req;
        req.id = QStringLiteral("share");
        req.action = QStringLiteral("revoke");
        req.receipt = uploaded().items.first().receipt;
        int callbacks = 0;
        provider.share(req,
                       [](const QJsonObject&, auto acknowledge) { acknowledge({"history_io", "Synthetic commit failure", {}}); },
                       [&](ShareResult r) {
                           ++callbacks;
                           QCOMPARE(r.status, QString("failed"));
                           QCOMPARE(r.error.code, QString("history_io"));
                       });
        QCOMPARE(callbacks, 1);
        QCOMPARE(provider.diagnostics()["activeHelpers"].toInt(), 0);
    }

    void revocationAndInterruptedSharingProtectHistoryLinks() {
        QTemporaryDir tmp;
        HistoryStore store(tmp.filePath("history.sqlite"));
        auto op = uploaded();
        QVERIFY(!store.saveOperation(op));
        auto receipt = op.items.first().receipt;
        receipt.directUrl.clear();
        QJsonObject revoked{{"id", "share"}, {"historyId", "item"}, {"action", "revoke"}, {"state", "completed"},
                            {"status", "revoked"}, {"receipt", receipt.toJson()}, {"progress", QJsonObject{{"schemaVersion", 1}}}};
        QVERIFY(!store.saveSharing(revoked));
        // Stale operation rewrite must not resurrect a revoked link.
        QVERIFY(!store.saveOperation(op));
        QVERIFY(!store.detail("item")["linkAvailable"].toBool());
        QVERIFY(store.detail("item")["receipt"].toObject()["directUrl"].toString().isEmpty());

        QTemporaryDir tmp2;
        HistoryStore store2(tmp2.filePath("history2.sqlite"));
        QVERIFY(!store2.saveOperation(op));
        QJsonObject running{{"id", "share"}, {"historyId", "item"}, {"action", "revoke"}, {"state", "running"},
                            {"status", "pending"}, {"receipt", op.items.first().receipt.toJson()},
                            {"progress", QJsonObject{{"schemaVersion", 1}}}};
        QVERIFY(!store2.saveSharing(running));
        store2.recover();
        QCOMPARE(store2.sharing("share")["status"].toString(), QString("unknown"));
        QVERIFY(!store2.detail("item")["linkAvailable"].toBool());
        QVERIFY(!store2.clear());
        QCOMPARE(store2.list({}).total, 1);
    }
};

QTEST_GUILESS_MAIN(ProtonTest)
#include "test_proton.moc"

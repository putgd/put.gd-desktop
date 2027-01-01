#include "fixtures/S3Fixture.h"
#include "fixtures/U2Fixtures.h"
#include "fixtures/Waits.h"
using namespace putgd::test;
class CollisionTest : public QObject {
    Q_OBJECT
    QJsonObject configuration(S3Fixture& fixture, const QString& policy, bool archive = false) {
        auto doc = putgd::test::configuration(fixture.directory.path());
        auto naming = doc["naming"].toObject();
        naming["mode"] = "original";
        naming["collisionPolicy"] = policy;
        doc["naming"] = naming;
        doc["profiles"] = QJsonArray{QJsonObject{{"id", fixture.destination.profileId}, {"label", "Synthetic S3"}, {"provider", "s3"}, {"settings", fixture.destination.settings}, {"credentials", fixture.destination.credentialReference}}};
        auto actions = doc["actions"].toObject();
        for (const auto& key : Settings::actionNames()) {
            auto action = actions[key].toObject();
            action["profileId"] = fixture.destination.profileId;
            actions[key] = action;
        }
        doc["actions"] = actions;
        auto archiveSettings = doc["archive"].toObject();
        archiveSettings["keepUploads"] = archive;
        doc["archive"] = archiveSettings;
        return doc;
    }
    static Operation waitOperation(OperationService& operations, const QString& id) {
        Operation result;
        QElapsedTimer elapsed;elapsed.start();
        // Thirty-two guarded HEAD probes include durable checkpoints and worker IPC.
        const bool terminal = putgd::test::waitFor([&] {
            HistoryStore store(operations.databasePath());
            result = store.operation(id);
            return QStringList{"completed", "partial", "failed", "cancelled"}.contains(result.stateName());
        }, 15000);
        if (terminal) {
            qInfo("collision_fixture_terminal_ms=%lld",elapsed.elapsed());
            return result;
        }
        QTest::qFail("Operation did not reach a terminal state within the 15-second budget",__FILE__,__LINE__);
        return result;
    }
private slots:
    void existingKeyPolicies_data() {
        QTest::addColumn<QString>("policy");
        QTest::newRow("rename") << QString("rename");
        QTest::newRow("skip") << QString("skip");
        QTest::newRow("overwrite") << QString("overwrite");
    }
    void existingKeyPolicies() {
        QFETCH(QString, policy);
        S3Fixture f;
        f.reset();
        auto original = f.upload(f.request("report.pdf", "original fixture"));
        QCOMPARE(original.status, QString("uploaded"));
        ProviderRegistry registry;
        auto provider = std::make_shared<S3Provider>(f.credentials);
        registry.add("s3", provider);
        SettingsService settings(f.directory.filePath("config.json"), [&](auto id, auto value) { return registry.validate(id, value); });
        const auto saved = settings.save(configuration(f, policy), {});
        QVERIFY2(saved, qPrintable(saved.error.code));
        Source source;
        source.payload.kind = "files";
        source.payload.files = {putgd::test::fixture(f.directory.path(), "report.pdf", "new fixture")};
        OperationService operations(f.directory.filePath("data"), settings, registry, source);
        PUTGD_TRY_VERIFY(operations.ready());
        QString id;
        operations.invoke("clipboard", [&](auto error, auto result) { QVERIFY(!error); id = result["operationId"].toString(); });
        PUTGD_TRY_VERIFY(!id.isEmpty());
        auto operation = waitOperation(operations, id);
        QCOMPARE(operation.items.size(), 1);
        const auto item = operation.items[0];
        if (policy == "skip") {
            QCOMPARE(item.uploadStatus, QString("skipped"));
            QCOMPARE(f.events("PUT").size(), 1);
            QCOMPARE(source.copies, 0);
            QVERIFY(item.receipt.directUrl.isEmpty());
        } else {
            QCOMPARE(item.uploadStatus, QString("uploaded"));
            PUTGD_TRY_COMPARE(source.copies, 1);
            QCOMPARE(source.copied.text, item.receipt.directUrl);
            if (policy == "rename") {
                QVERIFY(item.candidate.startsWith("report-"));
                QVERIFY(item.candidate.endsWith(".pdf"));
                QVERIFY(item.candidate != "report.pdf");
            } else {
                QCOMPARE(item.candidate, QString("report.pdf"));
                QCOMPARE(f.events("PUT")[1].toObject()["headers"].toObject()["if-match"].toString(), original.receipt.concurrencyToken);
            }
            const auto objects = f.state()["objects"].toObject();
            const auto key = item.receipt.objectReference["key"].toString();
            QCOMPARE(QByteArray::fromBase64(objects[key].toArray().last().toObject()["body"].toString().toUtf8()), QByteArray("new fixture"));
            if (policy == "rename") QCOMPARE(QByteArray::fromBase64(objects["prefix é/report.pdf"].toArray().last().toObject()["body"].toString().toUtf8()), QByteArray("original fixture"));
        }
    }
    void partialBatchRetriesOnlyFailedAndRetainsArchives() {
        S3Fixture f;
        f.reset({{"rules", QJsonArray{QJsonObject{{"method", "PUT"}, {"key", "prefix é/Upload-b.txt"}, {"status", 403}}}}});
        ProviderRegistry registry;
        registry.add("s3", std::make_shared<S3Provider>(f.credentials));
        SettingsService settings(f.directory.filePath("config.json"), [&](auto id, auto value) { return registry.validate(id, value); });
        auto document=configuration(f, "rename", true);
        auto naming=document["naming"].toObject();naming["mode"]="template";naming["fileTemplate"]="Upload-{name}.{ext}";document["naming"]=naming;
        QVERIFY(settings.save(document, {}));
        Source source;
        source.payload.kind = "files";
        source.payload.files = {putgd::test::fixture(f.directory.path(), "a.txt", "a synthetic"), putgd::test::fixture(f.directory.path(), "b.txt", "b synthetic")};
        OperationService operations(f.directory.filePath("data"), settings, registry, source);
        PUTGD_TRY_VERIFY(operations.ready());
        QString id;
        operations.invoke("clipboard", [&](auto error, auto result) { QVERIFY(!error); id = result["operationId"].toString(); });
        PUTGD_TRY_VERIFY(!id.isEmpty());
        auto operation = waitOperation(operations, id);
        QCOMPARE(operation.stateName(), QString("partial"));
        QCOMPARE(operation.items[0].uploadStatus, QString("uploaded"));
        QCOMPARE(operation.items[1].uploadStatus, QString("failed"));
        QCOMPARE(operation.items[0].candidate,QString("Upload-a.txt"));
        QCOMPARE(operation.items[1].candidate,QString("Upload-b.txt"));
        QCOMPARE(operation.items[1].artifact.name,QString("Upload-b.txt"));
        QCOMPARE(f.events("PUT").size(), 2);
        const auto savedReceipt = operation.items[0].receipt.toJson();
        for (const auto& item : operation.items) {
            QCOMPARE(item.local.status, QString("saved"));
            QVERIFY(QFile::exists(item.local.path));
            QCOMPARE(QFileInfo(item.local.path).fileName(),item.artifact.name);
        }
        PUTGD_TRY_COMPARE(source.copies, 1);
        QCOMPARE(source.copied.text, operation.items[0].receipt.directUrl);
        PUTGD_TRY_COMPARE(operations.diagnostics()["activeOperations"].toInt(), 0);
        naming["mode"]="generated";naming["fileTemplate"]="Changed-{uuid}.{ext}";document["naming"]=naming;
        QVERIFY(settings.save(document,settings.revision()));
        bool retryAccepted = false;
        operations.retry(id, [&](auto error, auto) { QVERIFY(!error); retryAccepted = true; });
        PUTGD_TRY_VERIFY(retryAccepted);
        PUTGD_TRY_COMPARE(HistoryStore(operations.databasePath()).operation(id).items[1].uploadStatus, QString("uploaded"));
        PUTGD_TRY_COMPARE(operations.diagnostics()["activeOperations"].toInt(), 0);
        operation = waitOperation(operations, id);
        QCOMPARE(operation.items[0].receipt.toJson(), savedReceipt);
        QCOMPARE(operation.items[1].uploadStatus, QString("uploaded"));
        QCOMPARE(f.events("PUT").size(), 3);
        QCOMPARE(f.events("PUT")[2].toObject()["key"].toString(), QString("prefix é/Upload-b.txt"));
        QCOMPARE(operation.items[1].artifact.name,QString("Upload-b.txt"));
        QCOMPARE(operation.settings.namingMode,QString("template"));
        QCOMPARE(operation.settings.fileTemplate,QString("Upload-{name}.{ext}"));
        for (const auto& item : operation.items) QVERIFY(QFile::exists(item.local.path));
    }
    void realHistoryDeletionPersistsSdkPhasesAndPreservesLocalCopy() {
        S3Fixture f;
        f.reset({{"versioning", "Enabled"}});
        ProviderRegistry registry;
        registry.add("s3", std::make_shared<S3Provider>(f.credentials));
        SettingsService settings(f.directory.filePath("config.json"), [&](auto id, auto value) { return registry.validate(id, value); });
        QVERIFY(settings.save(configuration(f, "rename", true), {}));
        Source source;
        source.payload.kind = "files";
        source.payload.files = {putgd::test::fixture(f.directory.path(), "history.txt", "history synthetic bytes")};
        OperationService operations(f.directory.filePath("data"), settings, registry, source);
        HistoryService history(operations);
        PUTGD_TRY_VERIFY(operations.ready());
        QString operationId;
        operations.invoke("clipboard", [&](auto error, auto value) { QVERIFY(!error); operationId = value["operationId"].toString(); });
        PUTGD_TRY_VERIFY(!operationId.isEmpty());
        const auto uploaded = waitOperation(operations, operationId).items[0];
        QCOMPARE(uploaded.uploadStatus, QString("uploaded"));
        QVERIFY(QFile::exists(uploaded.local.path));
        HistoryStore store(operations.databasePath());
        const auto originalReceipt = store.detail(uploaded.artifact.id)["receipt"].toObject();
        // Make the actions local-only after upload; history must retain its origin. The destination
        // stays in Settings: with it removed, nothing is deleted (#1759, storage_contract).
        auto local = putgd::test::configuration(f.directory.path(), true);
        local["profiles"] = configuration(f, "rename", true)["profiles"];
        QVERIFY(settings.save(local, settings.revision()));
        QJsonObject preview;
        history.prepareDelete({uploaded.artifact.id}, [&](auto error, auto value) { QVERIFY(!error); preview = value; });
        PUTGD_TRY_VERIFY(!preview.isEmpty());
        // Delay the marker's response so its durable intent can be observed while
        // a real SDK destructive request is already on the fixture wire.
        f.reset({{"objects", f.state()["objects"]}, {"versioning", "Enabled"},
                 {"rules", QJsonArray{QJsonObject{{"method", "DELETE"}, {"barrier", "history-marker"}}}}});
        QString deletionId;
        history.deleteConfirmed({uploaded.artifact.id}, preview["acknowledgement"].toString(), [&](auto error, auto value) {
            QVERIFY(!error);
            deletionId = value["deleteOperationId"].toString();
        });
        PUTGD_TRY_VERIFY(!deletionId.isEmpty());
        PUTGD_TRY_COMPARE(f.events("DELETE").size(), 1);
        auto journal = store.deletion(deletionId);
        const auto persistedIntent = journal["items"].toArray()[0].toObject()["progress"].toObject();
        QCOMPARE(persistedIntent["phase"].toString(), QString("marker_intent"));
        QCOMPARE(persistedIntent["target"].toObject(), originalReceipt);
        f.control("/__release", {{"barrier", "history-marker"}}, true);
        PUTGD_TRY_COMPARE(store.detail(uploaded.artifact.id)["remoteStatus"].toString(), QString("removed"));
        journal = store.deletion(deletionId);
        const auto finalProgress = journal["items"].toArray()[0].toObject()["progress"].toObject();
        QCOMPARE(finalProgress["phase"].toString(), QString("done"));
        QVERIFY(!finalProgress["markerVersionId"].toString().isEmpty());
        QCOMPARE(finalProgress["target"].toObject(), originalReceipt);
        QCOMPARE(store.detail(uploaded.artifact.id)["receipt"].toObject(), originalReceipt);
        QVERIFY(QFile::exists(uploaded.local.path));
        const auto events = f.events("DELETE");
        QCOMPARE(events.size(), 2);
        QVERIFY(!events[0].toObject()["path"].toString().contains("versionId"));
        QVERIFY(events[1].toObject()["path"].toString().contains("versionId=" + uploaded.receipt.objectReference["versionId"].toString()));
        for (auto event : events) {
            QVERIFY(event.toObject()["signatureValid"].toBool());
            QCOMPARE(event.toObject()["bucket"].toString(), QString("isolated-fixture"));
        }
    }
    void exhaustedRenameAndDeniedHeadsNeverPut() {
        S3Fixture f;
        f.reset({{"rules", QJsonArray{QJsonObject{{"method", "HEAD"}, {"remaining", 100}, {"status", 403}}}}});
        ProviderRegistry registry;
        registry.add("s3", std::make_shared<S3Provider>(f.credentials));
        SettingsService settings(f.directory.filePath("config.json"), [&](auto id, auto value) { return registry.validate(id, value); });
        QVERIFY(settings.save(configuration(f, "rename"), {}));
        Source source;
        source.payload.kind = "files";
        source.payload.files = {putgd::test::fixture(f.directory.path(), "report.pdf", "synthetic")};
        OperationService operations(f.directory.filePath("data"), settings, registry, source);
        PUTGD_TRY_VERIFY(operations.ready());
        QString id;
        operations.invoke("clipboard", [&](auto error, auto result) { QVERIFY(!error); id = result["operationId"].toString(); });
        PUTGD_TRY_VERIFY(!id.isEmpty());
        auto operation = waitOperation(operations, id);
        QCOMPARE(operation.items[0].uploadStatus, QString("failed"));
        QCOMPARE(f.events("PUT").size(), 0);
        QCOMPARE(source.copies, 0);
    }
    // #4426: like Garage and Zenko, the server ignores "only if free". Two uploads of one name overlap: the second checks
    // the name while the first is still being sent. Neither may replace the other.
    void overlappingUploadsOfOneNameKeepBothFiles() {
        S3Fixture f;
        // The first PUT is held while the test watches the second upload.
        f.destination.settings["requestTimeoutMs"] = scaled(15000);
        f.destination.settings["lowSpeedTimeSeconds"] = 600;
        f.reset({{"ignoreConditions", true}, {"rules", QJsonArray{QJsonObject{{"method", "PUT"}, {"barrier", "first-upload"}}}}});
        ProviderRegistry registry;
        registry.add("s3", std::make_shared<S3Provider>(f.credentials));
        SettingsService settings(f.directory.filePath("config.json"), [&](auto id, auto value) { return registry.validate(id, value); });
        QVERIFY(settings.save(configuration(f, "rename"), {}));
        Source source;
        OperationService operations(f.directory.filePath("data"), settings, registry, source);
        PUTGD_TRY_VERIFY(operations.ready());
        const QString name = "capture.txt", key = "prefix é/capture.txt";
        const auto start = [&](const QByteArray& bytes) {
            const auto folder = f.directory.filePath(QString::fromUtf8(bytes));
            QDir().mkpath(folder);
            source.payload.kind = "files";
            source.payload.files = {putgd::test::fixture(folder, name, bytes)};
            QString id;
            operations.invoke("clipboard", [&](auto error, auto value) { if (!error) id = value["operationId"].toString(); });
            return putgd::test::waitFor([&] { return !id.isEmpty(); }, 5000) ? id : QString();
        };
        const auto checks = [&] {
            int count = 0;
            for (const auto& event : f.events("HEAD")) count += event.toObject()["key"] == key;
            return count;
        };
        const auto first = start("first");
        QVERIFY(!first.isEmpty());
        PUTGD_TRY_COMPARE(f.events("PUT").size(), 1);
        const auto second = start("second");
        QVERIFY(!second.isEmpty());
        PUTGD_TRY_COMPARE(checks(), 2);
        f.control("/__release", {{"barrier", "first-upload"}}, true);
        const auto one = waitOperation(operations, first).items[0], two = waitOperation(operations, second).items[0];
        QCOMPARE(one.uploadStatus, QString("uploaded"));
        QCOMPARE(two.uploadStatus, QString("uploaded"));
        const auto objects = f.state()["objects"].toObject();
        const auto content = [&](const OperationItem& item) {
            return QByteArray::fromBase64(objects[item.receipt.objectReference["key"].toString()].toArray().last().toObject()["body"].toString().toUtf8());
        };
        QCOMPARE(content(one), QByteArray("first"));
        QCOMPARE(content(two), QByteArray("second"));
        QCOMPARE(one.candidate, name);
        QVERIFY(two.candidate != name);
        QCOMPARE(f.events("PUT").size(), 2);
        // One more check of the taken name, and one of the new name.
        QCOMPARE(checks(), 3);
        QCOMPARE(f.events("HEAD").size(), 4);
        // An upload no other one overlaps is still one check and one PUT.
        PUTGD_TRY_COMPARE(operations.diagnostics()["activeOperations"].toInt(), 0);
        f.reset({{"ignoreConditions", true}});
        const auto alone = start("alone");
        QVERIFY(!alone.isEmpty());
        QCOMPARE(waitOperation(operations, alone).items[0].candidate, name);
        QCOMPARE(f.events("HEAD").size(), 1);
        QCOMPARE(f.events("PUT").size(), 1);
    }
};
QTEST_GUILESS_MAIN(CollisionTest)
#include "test_collision_policy.moc"

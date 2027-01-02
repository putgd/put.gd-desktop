#include "fixtures/S3Fixture.h"
using namespace putgd::test;
class S3DeleteTest : public QObject {
    Q_OBJECT
    static QJsonObject rules(std::initializer_list<QJsonObject> list) {
        QJsonArray result;
        for (const auto& rule : list) result.append(rule);
        return {{"rules", result}};
    }
private slots:
    void guardedUnversionedAndOriginalDestination() {
        S3Fixture f;
        f.reset();
        auto uploaded = f.upload(f.request());
        QCOMPARE(uploaded.status, QString("uploaded"));
        f.destination.settings["bucket"] = "edited-bucket";
        f.destination.settings["endpoint"] = "https://unrelated.example";
        QStringList checkpoints;
        auto removed = f.remove(uploaded.receipt, {}, [&](auto progress, auto ack) {
            checkpoints.append(progress["phase"].toString());
            // A destructive request must not yet exist when intent is acknowledged.
            if (progress["phase"] == "object_intent") {
                QCOMPARE(f.events("DELETE").size(), 0);
            }
            ack({});
        });
        QCOMPARE(removed.status, QString("removed"));
        QCOMPARE(checkpoints, QStringList({"object_intent", "done"}));
        const auto event = f.events("DELETE")[0].toObject();
        QVERIFY(event["signatureValid"].toBool());
        QCOMPARE(event["bucket"].toString(), QString("isolated-fixture"));
        QCOMPARE(event["headers"].toObject()["if-match"].toString(), uploaded.receipt.concurrencyToken);
        QCOMPARE(f.remove(uploaded.receipt).status, QString("missing"));
        QCOMPARE(f.events("DELETE").size(), 1);
    }
    void deniedIdentityAndCheckpointBlockDelete() {
        S3Fixture f;
        f.reset();
        auto uploaded = f.upload(f.request());
        auto objects = f.state()["objects"].toObject();
        auto configuration = rules({{{"method", "HEAD"}, {"status", 403}}});
        configuration["objects"] = objects;
        f.reset(configuration);
        QCOMPARE(f.remove(uploaded.receipt).status, QString("unknown"));
        QCOMPARE(f.events("DELETE").size(), 0);
        auto versions = objects["prefix é/a b.txt"].toArray();
        auto replacement = versions[0].toObject();
        replacement["metadata"] = QJsonObject{};
        versions[0] = replacement;
        objects["prefix é/a b.txt"] = versions;
        f.reset({{"objects", objects}});
        QCOMPARE(f.remove(uploaded.receipt).status, QString("changed"));
        QCOMPARE(f.events("DELETE").size(), 0);
        replacement["metadata"] = QJsonObject{{"putgd-publication", uploaded.receipt.publicationId}, {"putgd-sha256", uploaded.receipt.objectReference["sha256"]}};
        versions[0] = replacement;
        objects["prefix é/a b.txt"] = versions;
        f.reset({{"objects", objects}});
        auto result = f.remove(uploaded.receipt, {}, [](auto, auto ack) { ack({"disk_full", "synthetic checkpoint failure", {}}); });
        QCOMPARE(result.status, QString("failed"));
        QCOMPARE(result.error.code, QString("disk_full"));
        QCOMPARE(f.events("DELETE").size(), 0);
    }
    void unsupportedJournalNeverDeletes_data() {
        QTest::addColumn<QJsonObject>("progress");
        QTest::newRow("future-schema") << QJsonObject{{"schemaVersion", 2}};
        QTest::newRow("unknown-phase") << QJsonObject{{"schemaVersion", 1}, {"phase", "future-phase"}, {"target", QJsonObject{}}};
    }
    void unsupportedJournalNeverDeletes() {
        QFETCH(QJsonObject, progress);
        S3Fixture f;
        f.reset({{"versioning", "Enabled"}});
        auto uploaded = f.upload(f.request());
        const auto before = f.events().size();
        auto result = f.remove(uploaded.receipt, progress);
        QCOMPARE(result.status, QString("failed"));
        QCOMPARE(result.error.code, QString("delete_progress_unsupported"));
        QCOMPARE(f.events().size(), before);
        QCOMPARE(f.events("DELETE").size(), 0);
    }
    void retentionAndConflict_data() {
        QTest::addColumn<int>("http");
        QTest::addColumn<QString>("service");
        QTest::addColumn<QString>("status");
        QTest::newRow("access") << 403 << QString("AccessDenied") << QString("failed");
        QTest::newRow("precondition") << 412 << QString("PreconditionFailed") << QString("changed");
    }
    void retentionAndConflict() {
        QFETCH(int, http); QFETCH(QString, service); QFETCH(QString, status);
        S3Fixture f;
        f.reset();
        auto uploaded = f.upload(f.request());
        auto configuration = rules({{{"method", "DELETE"}, {"status", http}, {"code", service}}});
        configuration["objects"] = f.state()["objects"];
        f.reset(configuration);
        QCOMPARE(f.remove(uploaded.receipt).status, status);
        QCOMPARE(f.events("DELETE").size(), 1);
        QVERIFY(!f.state()["objects"].toObject()["prefix é/a b.txt"].toArray().isEmpty());
    }
    void enabledCurrentHidesBeforeRemovingExactVersion() {
        S3Fixture f;
        f.reset({{"versioning", "Enabled"}});
        auto first = f.upload(f.request("a b.txt", "old synthetic"));
        auto current = f.upload(f.request("a b.txt", "new synthetic"));
        QCOMPARE(current.status, QString("uploaded"));
        QStringList phases;
        auto result = f.remove(current.receipt, {}, [&](auto progress, auto ack) { phases.append(progress["phase"].toString()); ack({}); });
        QCOMPARE(result.status, QString("removed"));
        QCOMPARE(phases, QStringList({"marker_intent", "marker_done", "version_intent", "done"}));
        auto deletes = f.events("DELETE");
        QCOMPARE(deletes.size(), 2);
        QVERIFY(!deletes[0].toObject()["path"].toString().contains("versionId"));
        QCOMPARE(deletes[0].toObject()["headers"].toObject()["if-match"].toString(), current.receipt.concurrencyToken);
        QVERIFY(deletes[1].toObject()["path"].toString().contains("versionId=" + current.receipt.objectReference["versionId"].toString()));
        auto versions = f.state()["objects"].toObject()["prefix é/a b.txt"].toArray();
        QCOMPARE(versions.size(), 2);
        QCOMPARE(versions[0].toObject()["version"], first.receipt.objectReference["versionId"]);
        QVERIFY(versions[1].toObject()["marker"].toBool());
        QCOMPARE(versions[1].toObject()["version"], result.progress["markerVersionId"]);
        for (auto event : deletes) QVERIFY(event.toObject()["signatureValid"].toBool());
    }
    void enabledNoncurrentKeepsReplacement() {
        S3Fixture f;
        f.reset({{"versioning", "Enabled"}});
        auto old = f.upload(f.request());
        auto replacement = f.upload(f.request("a b.txt", "replacement synthetic"));
        auto result = f.remove(old.receipt);
        QCOMPARE(result.status, QString("removed"));
        QCOMPARE(f.events("DELETE").size(), 1);
        auto versions = f.state()["objects"].toObject()["prefix é/a b.txt"].toArray();
        QCOMPARE(versions.size(), 1);
        QCOMPARE(versions[0].toObject()["version"], replacement.receipt.objectReference["versionId"]);
        QVERIFY(!versions[0].toObject()["marker"].toBool());
    }
    void missingRecordedVersionAfterVersioningChangeNeverDeletes() {
        S3Fixture f;
        f.reset();
        auto uploaded = f.upload(f.request());
        QVERIFY(uploaded.receipt.objectReference["versionId"].toString().isEmpty());
        auto objects = f.state()["objects"].toObject();
        f.reset({{"objects", objects}, {"versioning", "Enabled"}});
        auto result = f.remove(uploaded.receipt);
        QCOMPARE(result.status, QString("unsupported_safe_removal"));
        QCOMPARE(f.events("DELETE").size(), 0);
        QCOMPARE(f.state()["objects"].toObject()["prefix é/a b.txt"], objects["prefix é/a b.txt"]);
    }
    void suspendedNullSafety_data() {
        QTest::addColumn<QString>("nullState");
        QTest::newRow("unselected-null-object") << QString("object");
        QTest::newRow("denied-null-head") << QString("denied");
    }
    void suspendedNullSafety() {
        QFETCH(QString, nullState);
        S3Fixture f;
        f.reset({{"versioning", "Enabled"}});
        auto uploaded = f.upload(f.request());
        auto objects = f.state()["objects"].toObject();
        auto versions = objects["prefix é/a b.txt"].toArray();
        if (nullState == "object" || nullState == "marker") {
            versions.prepend(QJsonObject{{"version", "null"}, {"body", ""}, {"metadata", QJsonObject{}}, {"etag", "\"null\""}, {"marker", nullState == "marker"}});
            objects["prefix é/a b.txt"] = versions;
        }
        QJsonArray wireRules;
        if (nullState == "denied" || nullState == "timeout")
            wireRules.append(QJsonObject{{"method", "HEAD"}, {"query", "versionId=null"}, {"status", nullState == "denied" ? 403 : 500}});
        f.reset({{"objects", objects}, {"versioning", "Suspended"}, {"rules", wireRules}});
        const auto result = f.remove(uploaded.receipt);
        QCOMPARE(result.status, QString("unsupported_safe_removal"));
        QCOMPARE(f.events("DELETE").size(), 0);
        QCOMPARE(f.state()["objects"].toObject(), objects);
    }
    void partialVersionFailureRetainsMarkerAndResumesOnlyExactVersion() {
        S3Fixture f;
        f.reset({{"versioning", "Enabled"}});
        auto uploaded = f.upload(f.request());
        auto configuration = rules({{{"method", "DELETE"}, {"query", "versionId="}, {"status", 403}}});
        configuration["objects"] = f.state()["objects"];
        configuration["versioning"] = "Enabled";
        f.reset(configuration);
        auto result = f.remove(uploaded.receipt);
        QCOMPARE(result.status, QString("hidden_version_retained"));
        QCOMPARE(result.error.code, QString("s3_permission_denied"));
        QCOMPARE(result.error.details["requestStage"].toString(), QString("delete_version"));
        QVERIFY(result.error.message.contains("s3:DeleteObjectVersion"));
        QVERIFY(result.error.message.contains("bucket policy"));
        QVERIFY(result.progress.contains("markerVersionId"));
        QCOMPARE(f.events("DELETE").size(), 2);
        const QJsonValue objects = f.state().value("objects");
        auto marker = result.progress["markerVersionId"];
        f.reset({{"objects", objects}, {"versioning", "Enabled"}});
        auto resumed = f.remove(uploaded.receipt, result.progress);
        QCOMPARE(resumed.status, QString("removed"));
        QCOMPARE(f.events("DELETE").size(), 1);
        QVERIFY(f.events("DELETE")[0].toObject()["path"].toString().contains("versionId=" + uploaded.receipt.objectReference["versionId"].toString()));
        auto versions = f.state()["objects"].toObject()["prefix é/a b.txt"].toArray();
        QCOMPARE(versions.size(), 1);
        QCOMPARE(versions[0].toObject()["version"], marker);
    }
    void lostUnversionedReplyReconcilesAndReplacementSurvives() {
        S3Fixture f;
        f.reset();
        auto uploaded = f.upload(f.request());
        auto configuration = rules({{{"method", "DELETE"}, {"drop", true}}});
        configuration["objects"] = f.state()["objects"];
        f.reset(configuration);
        auto result = f.remove(uploaded.receipt);
        QCOMPARE(result.status, QString("unknown"));
        QCOMPARE(f.remove(uploaded.receipt, result.progress).status, QString("removed"));
        QCOMPARE(f.events("DELETE").size(), 1);
        auto replacement = f.upload(f.request("a b.txt", "replacement"));
        QCOMPARE(replacement.status, QString("uploaded"));
        QCOMPARE(f.remove(uploaded.receipt, result.progress).status, QString("changed"));
        QCOMPARE(f.events("DELETE").size(), 1);
    }
    // Cloudflare R2 (#145): a version ID on every write, no versioning, 501 for versionId.
    void versionlessBucketChecksAndRemovesLikeUnversioned() {
        S3Fixture f;
        f.reset({{"versionless", true}});
        const auto uploaded = f.upload(f.request());
        QCOMPARE(uploaded.status, QString("uploaded"));
        QVERIFY(!uploaded.receipt.objectReference["versionId"].toString().isEmpty());
        // History checks the recorded identity before deleting; the receipt stays as recorded.
        const auto stat = f.await<StatResult>([&](auto cb) { f.provider.stat(uploaded.receipt, cb); });
        QCOMPARE(stat.status, QString("own"));
        QCOMPARE(stat.receipt.objectReference, uploaded.receipt.objectReference);
        QCOMPARE(stat.receipt.concurrencyToken, uploaded.receipt.concurrencyToken);
        QStringList phases;
        QJsonObject journal;
        const auto removed = f.remove(uploaded.receipt, {}, [&](auto progress, auto ack) {
            phases.append(progress["phase"].toString());
            journal = progress;
            ack({});
        });
        QCOMPARE(removed.status, QString("removed"));
        QCOMPARE(phases, QStringList({"object_intent", "done"}));
        QVERIFY(journal["versionless"].toBool());
        QCOMPARE(journal["target"].toObject(), uploaded.receipt.toJson());
        const auto deletes = f.events("DELETE");
        QCOMPARE(deletes.size(), 1);
        QVERIFY(!deletes[0].toObject()["path"].toString().contains("versionId"));
        QCOMPARE(deletes[0].toObject()["headers"].toObject()["if-match"].toString(), uploaded.receipt.concurrencyToken);
        QVERIFY(f.state()["objects"].toObject()["prefix é/a b.txt"].toArray().isEmpty());
        // A retry from that journal stays unversioned and finds the object gone.
        QCOMPARE(f.remove(uploaded.receipt, journal).status, QString("removed"));
        QCOMPARE(f.events("DELETE").size(), 1);
    }
    void versionIgnoringBucketStillRefusesAReplacedObject() {
        S3Fixture f;
        f.reset({{"versionIgnored", true}, {"ignoreConditions", true}});
        const auto uploaded = f.upload(f.request());
        QCOMPARE(uploaded.status, QString("uploaded"));
        auto objects = f.state()["objects"].toObject();
        auto versions = objects["prefix é/a b.txt"].toArray();
        auto replaced = versions.last().toObject();
        replaced["etag"] = "\"someone-else\"";
        versions.replace(versions.size() - 1, replaced);
        objects["prefix é/a b.txt"] = versions;
        QJsonObject configuration{{"objects", objects}, {"versionIgnored", true}, {"ignoreConditions", true}};
        f.reset(configuration);
        const auto result = f.remove(uploaded.receipt);
        QCOMPARE(result.status, QString("changed"));
        QCOMPARE(f.events("DELETE").size(), 0);
    }
    // A denied versioning check stops deletion with the versioning guidance (#1677). Off Cloudflare
    // R2's endpoint that holds even when a front answers 501 to requests naming a version: the
    // bucket behind it may keep versions, and an unversioned delete would leave the recorded
    // version behind a marker (Enabled) or remove a null version for good (Suspended).
    void deniedVersioningCheckNeverDeletesWithoutProof_data() {
        QTest::addColumn<QString>("versioning");QTest::addColumn<bool>("refusesVersions");QTest::addColumn<bool>("recordedVersion");
        QTest::newRow("versioned-bucket") << QString("Enabled") << false << true;
        QTest::newRow("versioned-bucket-behind-501") << QString("Enabled") << true << true;
    }
    void deniedVersioningCheckNeverDeletesWithoutProof() {
        QFETCH(QString, versioning);QFETCH(bool, refusesVersions);QFETCH(bool, recordedVersion);
        S3Fixture f;
        f.reset({{"versioning", versioning}});
        auto uploaded = f.upload(f.request());
        QCOMPARE(uploaded.status, QString("uploaded"));
        if (!recordedVersion) uploaded.receipt.objectReference["versionId"] = "";
        QJsonArray denied{QJsonObject{{"method", "GET"}, {"query", "versioning"}, {"status", 403}, {"remaining", 1000}}};
        if (refusesVersions) denied.append(QJsonObject{{"method", "HEAD"}, {"query", "versionId"}, {"status", 501}, {"code", "NotImplemented"}, {"remaining", 1000}});
        f.reset({{"objects", f.state()["objects"]}, {"versioning", versioning}, {"rules", denied}});
        const auto result = f.remove(uploaded.receipt);
        QCOMPARE(result.status, QString("unknown"));
        QCOMPARE(result.error.code, QString("s3_permission_denied"));
        QVERIFY(result.error.message.contains("s3:GetBucketVersioning"));
        QVERIFY(!result.progress.contains("versionless"));
        QCOMPARE(f.events("DELETE").size(), 0);
    }
};
QTEST_GUILESS_MAIN(S3DeleteTest)
#include "test_s3_delete.moc"

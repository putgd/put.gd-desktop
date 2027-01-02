#include "storage/s3/S3WorkerProtocol.h"
#include "storage/s3/PublicUrl.h"
#include "storage/s3/S3Journal.h"
#include <QJsonArray>
#include <QTest>

using namespace putgd;
namespace wire = putgd::s3wire;
namespace {
Destination destination() {
    return {"s3", "synthetic-profile", "synthetic-revision",
            {{"bucket", "isolated-fixture"}, {"region", "eu-west-3"}, {"endpoint", "http://127.0.0.1:12345"},
             {"objectPrefix", "prefix é"}, {"storageClass", "STANDARD"}, {"aclMode", "omit"},
             {"publicUrlBase", QJsonValue::Null}, {"addressing", "path"}, {"connectTimeoutMs", 500},
             {"requestTimeoutMs", 2000}, {"lowSpeedBytesPerSecond", 1}, {"lowSpeedTimeSeconds", 1}},
            {{"mode", "session"}, {"reference", QJsonValue::Null}}};
}
Artifact artifact() {
    return {"synthetic-item", "/tmp/synthetic-opaque-artifact", "a b.txt", "text/plain", "", QString(64, 'a'), 17, false, {}, false};
}
UploadRequest upload() {
    return {destination(), artifact(), "a b.txt", "synthetic-operation/item", "absent",
            {{"schemaVersion", 1}, {"key", "prefix é/a b.txt"}}, {}, std::make_shared<std::atomic_bool>(false)};
}
StorageReceipt receipt() {
    StorageReceipt value;
    value.destination = destination();
    value.objectReference = {{"schemaVersion", 1}, {"key", "prefix é/a b.txt"}, {"versionId", "synthetic-version"},
                             {"sha256", QString(64, 'a')}, {"bytes", 17}};
    value.concurrencyToken = "\"synthetic-etag\"";
    value.publicationId = "synthetic-operation/item";
    value.directUrl = publicObjectUrl(value.destination.settings, value.objectReference["key"].toString());
    return value;
}
Error failure() { return {"s3_request_failed", "S3 request failed; check destination access, ACL and retention settings",
                          {{"httpStatus", 403}, {"serviceCode", "AccessDenied"}}}; }
}
class S3WorkerProtocolTest final : public QObject {
    Q_OBJECT
private slots:
    void requestsRoundTripAndCancellationStaysLocal() {
        auto original = upload();
        original.progress = [](const UploadProgress&) {};
        UploadRequest decoded;
        QVERIFY(wire::decode(wire::encode(original), decoded));
        QCOMPARE(wire::encode(decoded), wire::encode(original));
        QVERIFY(!decoded.cancellation);
        QVERIFY(!decoded.progress);
        QVERIFY(!wire::encode(original).contains("cancellation"));
        QVERIFY(!wire::encode(original).contains("progress"));
        QVERIFY(wire::validateRequest("upload", wire::encode(original)));
        QVERIFY(wire::validateRequest("reconcile", wire::encode(original)));
        auto replace = original;
        replace.condition = "match";
        replace.objectReference["versionId"] = "null";
        replace.concurrencyToken = "\"old-etag\"";
        QVERIFY(wire::decode(wire::encode(replace), decoded));
        QCOMPARE(decoded.concurrencyToken, replace.concurrencyToken);
        const DeleteRequest remove{"synthetic-delete", receipt(), {}, std::make_shared<std::atomic_bool>(true)};
        DeleteRequest deleted;
        QVERIFY(wire::decode(wire::encode(remove), deleted));
        QCOMPARE(wire::encode(deleted), wire::encode(remove));
        QVERIFY(!deleted.cancellation);
        QVERIFY(wire::validateRequest("remove", wire::encode(remove)));
        QVERIFY(wire::validateRequest("stat", receipt().toJson()));
        QVERIFY(wire::validateRequest("testDestination", {{"destination", destination().toJson()}}));
        QVERIFY(wire::validateRequest("checkName", {{"destination", destination().toJson()}, {"candidate", "a b.txt"}}));
        QVERIFY(!wire::validateRequest("unknownMethod", {}));
    }
    void destinationSchemaAndSettingsAreStrict() {
        const auto valid = destination().toJson();
        Destination decoded;
        QVERIFY(wire::decode(valid, decoded));
        QCOMPARE(decoded.toJson(), valid);
        auto modified = valid;
        modified["providerId"] = "another-provider";
        QVERIFY(!wire::decode(modified, decoded));
        modified = valid;
        auto settings = modified["settings"].toObject();
        settings["endpoint"] = "http://example.com";
        modified["settings"] = settings;
        QVERIFY(!wire::decode(modified, decoded));
        settings["endpoint"] = "https://user:password@example.com";
        modified["settings"] = settings;
        QVERIFY(!wire::decode(modified, decoded));
        modified = valid;
        modified["credentials"] = QJsonObject{{"mode", "session"}, {"reference", QJsonValue::Null}, {"secretKey", "synthetic-only"}};
        QVERIFY(!wire::decode(modified, decoded));
    }
    void receiptsRequireRealIdentityAndCanonicalUrl() {
        const auto valid = receipt().toJson();
        StorageReceipt decoded;
        QVERIFY(wire::decode(valid, decoded));
        QCOMPARE(decoded.toJson(), valid);
        for (const auto& field : {"schemaVersion", "objectReference", "concurrencyToken", "publicationId", "directUrl"}) {
            auto modified = valid;
            modified.remove(QLatin1String(field));
            QVERIFY(!wire::decode(modified, decoded));
        }
        auto modified = valid;
        modified["schemaVersion"] = 1.5;
        QVERIFY(!wire::decode(modified, decoded));
        modified = valid;
        modified["directUrl"] = "https://example.com/wrong-object";
        QVERIFY(!wire::decode(modified, decoded));
        modified = valid;
        auto object = modified["objectReference"].toObject();
        object.remove("sha256");
        modified["objectReference"] = object;
        QVERIFY(!wire::decode(modified, decoded));
        modified = valid;
        object = modified["objectReference"].toObject();
        object["versionId"] = "null";
        modified["objectReference"] = object;
        QVERIFY(wire::decode(modified, decoded));
    }
    // A link spelled for the key as typed (before #1582) is accepted only as the link the
    // checked receipt already holds, never for a new publication.
    void oldLinkSpellingOnlyForTheCheckedReceipt() {
        auto old = receipt();
        old.objectReference["key"] = "a//b/p.txt";
        old.directUrl = s3LegacyPublicObjectUrl(old.destination.settings, "a//b/p.txt");
        QVERIFY(old.directUrl != publicObjectUrl(old.destination.settings, "a//b/p.txt"));
        StorageReceipt decoded;
        QVERIFY(!wire::decode(old.toJson(), decoded));
        QVERIFY(wire::decode(old.toJson(), decoded, old.directUrl));
        UploadResult uploaded;
        QVERIFY(!wire::decode(wire::encode(UploadResult{"uploaded", old, {}}), uploaded));
        StatResult stat;
        QVERIFY(!wire::decode(wire::encode(StatResult{"own", old, {}}), stat));
        QVERIFY(wire::decode(wire::encode(StatResult{"own", old, {}}), stat, old));
        auto other = old;
        other.directUrl = s3LegacyPublicObjectUrl(old.destination.settings, "a//b/q.txt");
        QVERIFY(!wire::decode(wire::encode(StatResult{"own", old, {}}), stat, other));
    }
    void errorDetailsCannotCarryRawSdkMessages() {
        Error decoded;
        QVERIFY(wire::decode(wire::encode(Error{}), decoded));
        QVERIFY(wire::decode(wire::encode(failure()), decoded));
        auto modified = wire::encode(failure());
        modified["details"] = QJsonObject{{"httpStatus", "403"}, {"serviceCode", "AccessDenied"}};
        QVERIFY(!wire::decode(modified, decoded));
        modified["details"] = QJsonObject{{"httpStatus", 403}, {"serviceCode", "arbitrary SDK string"}};
        QVERIFY(!wire::decode(modified, decoded));
        modified["details"] = QJsonObject{{"checkpoint", QJsonObject{{"schemaVersion", 1}, {"retained", true}}}};
        QVERIFY(wire::decode(modified, decoded));
        QCOMPARE(decoded.details, modified["details"].toObject());
        modified = wire::encode(Error{});
        modified["message"] = "nonempty message with success code";
        QVERIFY(!wire::decode(modified, decoded));
        modified = wire::encode(failure());
        modified["code"] = false;
        QVERIFY(!wire::decode(modified, decoded));
    }
    void syntheticDestinationResultsMatchActualDriverShapes() {
        const QJsonObject completed{{"uploadStatus", "uploaded"}, {"receipt", receipt().toJson()}, {"publicReachable", true},
                                   {"cleanupStatus", "removed"}, {"cleanupProgress", QJsonObject{}}};
        QVERIFY(wire::decodeTestDestinationResult(completed));
        // #1680: the result's cleanup target never carries a signed link back into the test journal.
        for (const auto* suffix : {"?x-amz-signature=abc&X-Amz-Credential=AKIDSYNTHETIC", "#Authorization=token"}) {
            auto target = receipt().toJson();
            target["directUrl"] = target["directUrl"].toString() + suffix;
            auto withTarget = completed;
            withTarget["cleanupProgress"] = QJsonObject{{"target", target}};
            QVERIFY2(!wire::decodeTestDestinationResult(withTarget), suffix);
        }
        QVERIFY(!wire::decodeTestDestinationResult({{"uploadStatus", "uploaded"}}));
        QVERIFY(!wire::decodeTestDestinationResult({{"uploadStatus", "failed"}, {"receipt", receipt().toJson()}}));
    }
    // Every saved stage and phase string reads back as itself (#1435): a journal one
    // build writes resumes on the next, and a value no build writes is unreadable,
    // never taken for another one on the way to a DELETE.
    void savedStagesAndPhasesRoundTripAndAnUnknownOneIsUnreadable() {
        auto check = [](const QStringList& expected, const auto& names, auto parse, auto name) {
            QCOMPARE(qsizetype(std::size(names)), expected.size());
            for (const auto& text : expected) {
                const auto value = parse(QJsonValue(text));
                QVERIFY2(value && name(*value) == text, qPrintable(text));
            }
            QVERIFY(!parse(QJsonValue("completed_later")));
            QVERIFY(!parse(QJsonValue(1)));
        };
        check({"name_head", "object_head", "current_head", "upload_put", "upload_create", "upload_part", "upload_list_parts", "upload_complete",
               "upload_abort", "delete_versioning", "delete_current_head", "delete_marker", "delete_version", "delete_object",
               "delete_version_list"},
              s3StageNames, s3Stage, s3StageName);
        check({"parts", "completing"}, s3UploadPhaseNames, s3UploadPhase, s3UploadPhaseName);
        check({"", "marker_intent", "marker_unknown", "marker_failed", "marker_cancelled", "marker_done", "version_ready", "version_intent",
               "version_unknown", "version_failed", "version_cancelled", "object_intent", "object_unknown", "object_failed", "object_cancelled", "done"},
              s3DeletePhaseNames, s3DeletePhase, s3DeletePhaseName);
        QCOMPARE(s3DeletePhase(QJsonValue(QJsonValue::Undefined)), std::optional(S3DeletePhase::None));
        QVERIFY(!s3DeletePhase(QJsonValue(QJsonValue::Null)));
    }
};
QTEST_GUILESS_MAIN(S3WorkerProtocolTest)
#include "test_s3_worker_protocol.moc"

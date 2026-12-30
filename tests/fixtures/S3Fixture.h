#pragma once
#include "storage/s3/S3Provider.h"
#include "core/Settings.h"
#include <QTest>
#include <QProcess>
#include <QTemporaryDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTimer>
#include <QCryptographicHash>
#include <QFile>
#include <atomic>
#include <future>
#include "fixtures/FixtureServer.h"
#include "fixtures/HttpControl.h"
#include "fixtures/Waits.h"
using namespace putgd;
namespace putgd::test {
class S3Fixture {
public:
    QProcess process;
    QTemporaryDir directory;
    CredentialStore credentials;
    S3Provider provider;
    QString endpoint;
    Destination destination;
    explicit S3Fixture(S3UploadPolicy policy = {}, int lanes = 0) : provider(credentials, policy, lanes) {
        const auto port = startFixtureServer(process, {S3_FIXTURE_PATH});
        if (port.isEmpty()) qFatal("fixture failed to start");
        endpoint = "http://127.0.0.1:" + QString::fromUtf8(port);
        destination = {"s3", "fixture-profile", "revision-one", Settings::developmentTemplate()["profiles"].toArray()[0].toObject()["settings"].toObject(), {{"mode", "session"}, {"reference", QJsonValue::Null}}};
        destination.settings["endpoint"] = endpoint;
        destination.settings["bucket"] = "isolated-fixture";
        destination.settings["region"] = "eu-west-3";
        destination.settings["objectPrefix"] = "prefix é";
        destination.settings["aclMode"] = "omit";
        destination.settings["publicUrlBase"] = QJsonValue::Null;
        // Budgets like any test wait. A test about a timeout sets its own.
        destination.settings["requestTimeoutMs"] = scaled(2000);
        destination.settings["connectTimeoutMs"] = scaled(500);
        destination.settings["lowSpeedTimeSeconds"] = scaled(1);
        credentials.setSession(destination.profileId, {"PUTGD_SYNTHETIC_ACCESS", "putgd-synthetic-secret-not-a-real-key", {}});
    }
    ~S3Fixture() { stopFixtureServer(process); }
    QJsonObject control(const QString& path, const QJsonObject& value = {}, bool post = false) {
        return httpControl(endpoint, path, value, post);
    }
    void reset(const QJsonObject& value = {}) { control("/__reset", value, true); }
    QJsonObject state() { return control("/__state"); }
    QJsonArray events(const QString& method = {}) {
        QJsonArray result;
        for (auto event : state()["events"].toArray())
            if (method.isEmpty() || event.toObject()["method"] == method) result.append(event);
        return result;
    }
    template<class T, class F> T await(F invoke) {
        auto promise = std::make_shared<std::promise<T>>();
        auto future = promise->get_future();
        invoke([promise](T value) { promise->set_value(std::move(value)); });
        if (!putgd::test::waitFor([&] { return future.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready; }, 15000))
            qFatal("Provider callback did not complete within fixture deadline");
        return future.get();
    }
    UploadRequest request(const QString& name = "a b.txt", const QByteArray& bytes = "synthetic payload") {
        Artifact artifact;
        artifact.id = "synthetic-item";
        artifact.path = directory.filePath(name);
        artifact.name = name;
        artifact.mime = "text/plain";
        artifact.sha256 = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
        artifact.bytes = bytes.size();
        QFile file(artifact.path);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()) qFatal("artifact fixture failed");
        file.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
        auto checked = await<NameCheck>([&](auto callback) { provider.checkName(destination, name, callback); });
        return {destination, artifact, name, "synthetic-operation/item", checked.status == "present" ? "match" : "absent", checked.objectReference, checked.concurrencyToken, {}};
    }
    UploadResult upload(const UploadRequest& request) { return await<UploadResult>([&](auto cb) { provider.upload(request, cb); }); }
    DeleteResult remove(const StorageReceipt& receipt, QJsonObject progress = {}, DurableCheckpoint save = {}) {
        if (!save) save = [](auto, auto ack) { ack({}); };
        return await<DeleteResult>([&](auto cb) { provider.remove({"synthetic-delete", receipt, progress, {}}, save, cb); });
    }
};
}

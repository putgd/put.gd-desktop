#include "storage/s3/S3Module.h"
#include "core/Settings.h"
#include "fixtures/S3Fixture.h"
#include "storage/s3/S3ProcessDriver.h"
#include "storage/s3/S3Provider.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QTest>
#include <atomic>
#include <chrono>
#include <future>
#ifdef Q_OS_UNIX
#include <cerrno>
#include <csignal>
#endif
#include "fixtures/Waits.h"

using namespace putgd;
namespace {
QJsonObject state() {
    QFile file(qEnvironmentVariable("PUTGD_S3_FAULT_STATE"));
    if (!file.open(QIODevice::ReadOnly) || file.size() > 4096) return {};
    return QJsonDocument::fromJson(file.read(4096)).object();
}
bool processExists(qint64 pid) {
#ifdef Q_OS_UNIX
    if (pid <= 0) return true;
    errno = 0;
    return ::kill(pid_t(pid), 0) == 0 || errno != ESRCH;
#else
    Q_UNUSED(pid);
    return true;
#endif
}
Destination destination() {
    const auto profile = Settings::developmentTemplate()["profiles"].toArray()[0].toObject();
    Destination result{"s3", "fault-fixture", "fault-fixture-revision", profile["settings"].toObject(),
                       {{"mode", "session"}, {"reference", QJsonValue::Null}}};
    result.settings["endpoint"] = "http://127.0.0.1:1";
    result.settings["bucket"] = "isolated-fixture";
    result.settings["objectPrefix"] = "";
    result.settings["aclMode"] = "omit";
    result.settings["addressing"] = "path";
    result.settings["publicUrlBase"] = QJsonValue::Null;
    return result;
}
}
class S3WorkerTest final : public QObject {
    Q_OBJECT
private slots:
    void faultyChildren_data() {
        QTest::addColumn<QString>("mode");
        for (const auto* mode : {"normal", "wrong_build", "wrong_nonce", "terminal_then_crash"})
            QTest::newRow(mode) << QString::fromLatin1(mode);
    }
    void faultyChildren() {
#ifndef Q_OS_LINUX
        QSKIP("The production one-shot S3 worker is Linux-only");
#else
        QFETCH(QString, mode);
        // Relocation selects the production deployed sibling lookup without any
        // test-only helper override in S3ProcessDriver.
        QTemporaryDir directory(QDir::tempPath() + "/p-s3-XXXXXX");
        QVERIFY(directory.isValid());
        QVERIFY(QFile::setPermissions(directory.path(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QDir root(directory.path());
        QVERIFY(root.mkdir("bin"));
        const auto bin = root.filePath("bin");
        QVERIFY(QFile::setPermissions(bin, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const auto executable = QDir(bin).filePath("test_s3_worker");
        const auto helper = QDir(bin).filePath("putgd-s3-worker");
        QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), executable));
        QVERIFY(QFile::copy(QString::fromUtf8(S3_WORKER_FIXTURE_PATH), helper));
        const auto executablePermissions = QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner;
        QVERIFY(QFile::setPermissions(executable, executablePermissions));
        QVERIFY(QFile::setPermissions(helper, executablePermissions));
        QProcess child;
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert("PUTGD_S3_FAULT_CHILD", "1");
        environment.insert("PUTGD_S3_FAULT", mode);
        environment.insert("PUTGD_S3_FAULT_STATE", root.filePath("worker-state.json"));
        child.setProcessEnvironment(environment);
        child.setProcessChannelMode(QProcess::SeparateChannels);
        child.start(executable, {"isolatedFaultCase"});
        QVERIFY(child.waitForStarted(5000));
        if (!child.waitForFinished(25000)) {
            child.kill();
            child.waitForFinished(5000);
            QFAIL("Isolated faulty-child test exceeded its deadline");
        }
        const auto output = child.readAllStandardOutput().left(8192) + child.readAllStandardError().left(4096);
        QVERIFY2(child.exitStatus() == QProcess::NormalExit && child.exitCode() == 0, output.constData());
#endif
    }
    void isolatedFaultCase() {
        if (qEnvironmentVariable("PUTGD_S3_FAULT_CHILD") != "1") QSKIP("Runs only in the relocated isolated child");
        const auto mode = qEnvironmentVariable("PUTGD_S3_FAULT");
        CredentialStore credentials;
        const auto target = destination();
        credentials.setSession(target.profileId, {"PUTGD_SYNTHETIC_ACCESS", "synthetic-only-not-a-real-key", {}});
        std::atomic_int callbacks{0};
        std::atomic_bool aliveAtCallback{true};
        std::atomic_bool acknowledgedAtCallback{false};
        auto delivered = std::make_shared<std::promise<NameCheck>>();
        auto result = delivered->get_future();
        {
            S3Provider provider(credentials);
            provider.checkName(target, "synthetic.txt", [&](NameCheck value) {
                const auto snapshot = state();
                aliveAtCallback.store(processExists(snapshot["pid"].toString().toLongLong()));
                acknowledgedAtCallback.store(snapshot["resultAck"].toBool());
                if (callbacks.fetch_add(1) == 0) delivered->set_value(std::move(value));
            });
            PUTGD_TRY_VERIFY_WITH_TIMEOUT(result.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready, 20000);
            const auto checked = result.get();
            QCOMPARE(callbacks.load(), 1);
            QVERIFY(!aliveAtCallback.load());
            if (mode == "normal") {
                QCOMPARE(checked.status, QString("absent"));
                QVERIFY(!checked.error);
                QCOMPARE(checked.objectReference, (QJsonObject{{"schemaVersion", 1}, {"key", "synthetic.txt"}}));
                QVERIFY(checked.concurrencyToken.isEmpty());
                QVERIFY(acknowledgedAtCallback.load());
            } else {
                QCOMPARE(checked.status, QString("inconclusive"));
                const bool preparation = mode == "wrong_build" || mode == "wrong_nonce";
                QCOMPARE(checked.error.code, preparation ? QString("s3_module_unavailable") : QString("s3_transport_unknown"));
                QVERIFY(checked.objectReference.isEmpty());
                QVERIFY(checked.concurrencyToken.isEmpty());
                if (mode == "terminal_then_crash") QVERIFY(acknowledgedAtCallback.load());
            }
            PUTGD_TRY_COMPARE_WITH_TIMEOUT(provider.diagnostics()["queuedRequests"].toInt(), 0, 5000);
            QCOMPARE(provider.diagnostics()["retainedDrivers"].toInt(), 0);
            putgd::test::settle(100);
            PUTGD_TRY_COMPARE(callbacks.load(), 1);
        }
        const auto snapshot = state();
        QVERIFY(!processExists(snapshot["pid"].toString().toLongLong()));
        QCOMPARE(callbacks.load(), 1);
    }
    void minimalReconcileAndHistoricalUrlRequestsKeepParity() {
        test::S3Fixture fixture;
        const auto request = fixture.request("historical-url.txt");
        auto uploaded = fixture.upload(request);
        QCOMPARE(uploaded.status, QString("uploaded"));
        Error error;
        auto driver = std::unique_ptr<S3Driver>(createS3ProcessDriver(S3Module::defaultPath(),
            [&](const QString& profile, const QJsonObject& reference) { return fixture.credentials.cached(profile, reference); },
            [&](const Destination& value) { return fixture.provider.readiness(value); }, error));
        QVERIFY(driver && !error);
        UploadRequest minimal;
        minimal.destination = uploaded.receipt.destination;
        minimal.publicationId = uploaded.receipt.publicationId;
        minimal.artifact.sha256 = uploaded.receipt.objectReference["sha256"].toString();
        minimal.artifact.bytes = uploaded.receipt.objectReference["bytes"].toInteger();
        minimal.artifact.path = "relative-unused-path";
        minimal.objectReference = {{"key", uploaded.receipt.objectReference["key"]}};
        StatResult reconciled;
        driver->reconcile(minimal, [&](StatResult value) { reconciled = std::move(value); });
        QCOMPARE(reconciled.status, QString("own"));
        QVERIFY(!reconciled.error);
        QCOMPARE(reconciled.receipt.publicationId, uploaded.receipt.publicationId);
        auto historical = uploaded.receipt;
        historical.directUrl = "https://old.example.invalid/legacy-object?old-link=1";
        auto optionalToken = historical; optionalToken.concurrencyToken.clear();
        StatResult inspected;
        driver->stat(optionalToken, [&](StatResult value) { inspected = std::move(value); });
        QCOMPARE(inspected.status, QString("own"));
        QVERIFY(!inspected.error);
        QCOMPARE(inspected.receipt.directUrl, uploaded.receipt.directUrl);
        const QJsonObject progress{{"schemaVersion", 1}, {"phase", "object_intent"}, {"target", historical.toJson()}};
        int callbacks = 0; DeleteResult removed;
        driver->remove({"", historical, progress, {}}, [](auto, auto ack) { ack({}); },
            [&](DeleteResult value) { ++callbacks; removed = std::move(value); });
        QCOMPARE(callbacks, 1);
        QCOMPARE(removed.status, QString("removed"));
        QCOMPARE(removed.progress["target"].toObject(), historical.toJson());
        QCOMPARE(fixture.events("DELETE").size(), 1);
        QCOMPARE(fixture.events("DELETE")[0].toObject()["bucket"].toString(), QString("isolated-fixture"));
    }
    void invalidWireRequestsNeverHaveRemoteEffects() {
        test::S3Fixture fixture;
        auto request = fixture.request("invalid-wire.txt");
        auto uploaded = fixture.upload(request);
        QCOMPARE(uploaded.status, QString("uploaded"));
        const auto before = fixture.events().size();
        Error error;
        auto driver = std::unique_ptr<S3Driver>(createS3ProcessDriver(S3Module::defaultPath(),
            [&](const QString& profile, const QJsonObject& reference) { return fixture.credentials.cached(profile, reference); },
            [&](const Destination& value) { return fixture.provider.readiness(value); }, error));
        QVERIFY(driver && !error);
        request.artifact.mime.clear();
        int callbacks = 0; UploadResult badUpload;
        driver->upload(request, [&](UploadResult value) { ++callbacks; badUpload = std::move(value); });
        QCOMPARE(callbacks, 1);
        QCOMPARE(badUpload.status, QString("failed"));
        QCOMPARE(badUpload.error.code, QString("artifact_invalid"));
        QCOMPARE(fixture.events().size(), before);
        auto receipt = uploaded.receipt; receipt.schemaVersion = 2;
        QJsonObject progress{{"schemaVersion", 1}, {"phase", "object_intent"}, {"target", uploaded.receipt.toJson()}};
        DeleteResult badDelete;
        driver->remove({"invalid-receipt-delete", receipt, progress, {}}, [](auto, auto ack) { ack({}); },
            [&](DeleteResult value) { ++callbacks; badDelete = std::move(value); });
        QCOMPARE(callbacks, 2);
        QCOMPARE(badDelete.status, QString("failed"));
        QCOMPARE(badDelete.error.code, QString("receipt_invalid"));
        QCOMPARE(badDelete.progress, progress);
        QCOMPARE(fixture.events().size(), before);
        QCOMPARE(fixture.events("DELETE").size(), 0);
        NameCheck invalidKey;
        driver->checkName(fixture.destination, QString("bad") + QChar(0) + "key", [&](NameCheck value) { ++callbacks; invalidKey = std::move(value); });
        QCOMPARE(invalidKey.status, QString("inconclusive"));
        QCOMPARE(invalidKey.error.code, QString("s3_key_invalid"));
        QCOMPARE(fixture.events().size(), before);
        auto longPrefix = fixture.destination;
        longPrefix.settings["objectPrefix"] = QString(1022, 'p');
        driver->checkName(longPrefix, "ab", [&](NameCheck value) { ++callbacks; invalidKey = std::move(value); });
        QCOMPARE(invalidKey.error.code, QString("s3_key_invalid"));
        QCOMPARE(callbacks, 4);
        QCOMPARE(fixture.events().size(), before);
    }
};
QTEST_GUILESS_MAIN(S3WorkerTest)
#include "test_s3_worker.moc"

// Uguu: the production provider and putgd-uguu-worker against the scripted loopback Uguu
// server. Synthetic payloads only.
#include "fixtures/FileHostUpload.h"
#include "fixtures/FixtureServer.h"
#include "fixtures/HttpControl.h"
#include "fixtures/Waits.h"
#include "storage/uguu/UguuProvider.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QTemporaryDir>
#include <QTest>
#include <memory>

using namespace putgd;
using namespace putgd::test;

namespace {
class UguuFixture {
public:
    QProcess process;
    QTemporaryDir directory;
    UguuProvider uguu;
    QString base;

    UguuFixture() {
        const auto port = test::startFixtureServer(process, {UGUU_FIXTURE_PATH});
        if (port.isEmpty()) qFatal("fixture failed to start");
        base = "http://127.0.0.1:" + QString::fromUtf8(port);
        reset();
    }
    ~UguuFixture() { test::stopFixtureServer(process); }

    QJsonObject settings(const QJsonObject& extra = {}) const {
        auto s = uguu::defaults();
        s["server"] = base;
        s["requestTimeoutMs"] = putgd::test::scaled(8000);
        s["connectTimeoutMs"] = putgd::test::scaled(3000);
        for (auto it = extra.begin(); it != extra.end(); ++it) s[it.key()] = it.value();
        return s;
    }
    Destination destination(const QJsonObject& extra = {}) const {
        return {uguu::providerId, "fixture-profile", "revision-one", settings(extra), {{"mode", "session"}, {"reference", QJsonValue::Null}}};
    }
    QJsonObject control(const QString& path, const QJsonObject& value = {}, bool post = false) { return test::httpControl(base, path, value, post); }
    void reset() { control("/__reset", {}, true); }
    void rules(std::initializer_list<QJsonObject> list) { QJsonArray out; for (const auto& rule : list) out.append(rule); control("/__rules", {{"rules", out}}, true); }
    UploadResult upload(const QString& name, const QByteArray& bytes, const Destination& target) {
        return uploadPng(uguu, directory, name, bytes, target);
    }
};
}

class UguuIntegrationTest final : public QObject {
    Q_OBJECT
    std::unique_ptr<UguuFixture> fixture_;

private slots:
    void initTestCase() { fixture_ = std::make_unique<UguuFixture>(); }
    void cleanupTestCase() { fixture_.reset(); }

    void uploadFailureRedirectAndUntrustedReplySafety() {
        auto& f = *fixture_;
        f.reset();

        // Smoke test: real worker completes upload and returns a link on this server.
        const auto ok = f.upload("ok.png", "png bytes", f.destination());
        QVERIFY2(ok.status == "uploaded", qPrintable(ok.error.code + ": " + ok.error.message));
        QVERIFY(ok.receipt.directUrl.startsWith(f.base + "/files/"));

        // Untrusted host reply is never recorded as a link or echoed in the error message.
        f.rules({{{"call", "upload"}, {"status", 200}, {"body", "{\"success\":true,\"files\":[{\"url\":\"https://elsewhere.example/abcdefgh.png\",\"size\":{size}}]}"}, {"store", true}}});
        const auto untrusted = f.upload("a.png", "png bytes", f.destination());
        QCOMPARE(untrusted.status, QString("unknown"));
        QCOMPARE(untrusted.error.code, QString("uguu_response_unusable"));
        QVERIFY(untrusted.receipt.directUrl.isEmpty());
        QVERIFY2(!untrusted.error.message.contains("elsewhere.example"), qPrintable(untrusted.error.message));

        // Uguu's own rate-limit refusal fails honestly; dropped reply and redirect stay unknown (never followed).
        f.rules({{{"call", "upload"}, {"status", 500}, {"body", "{\"success\":false,\"errorcode\":500,\"description\":\"Rate limit, please wait 60 seconds before uploading again.\"}"}}});
        const auto refused = f.upload("b.png", "png", f.destination());
        QCOMPARE(refused.status, QString("failed"));
        QCOMPARE(refused.error.code, QString("uguu_rate_limited"));
        QVERIFY(refused.error.message.contains("Rate limit, please wait 60 seconds"));

        f.rules({{{"call", "upload"}, {"store", true}, {"drop", true}}});
        const auto lost = f.upload("c.png", "png", f.destination());
        QCOMPARE(lost.status, QString("unknown"));
        QCOMPARE(lost.error.code, QString("uguu_outcome_unknown"));

        f.rules({{{"call", "upload"}, {"status", 301}, {"body", ""}, {"store", true}}});
        const auto redirected = f.upload("d.png", "png", f.destination());
        QCOMPARE(redirected.status, QString("unknown"));
        QCOMPARE(redirected.error.code, QString("uguu_redirected"));
        QVERIFY(redirected.receipt.directUrl.isEmpty());
    }
};

QTEST_GUILESS_MAIN(UguuIntegrationTest)
#include "test_uguu_integration.moc"

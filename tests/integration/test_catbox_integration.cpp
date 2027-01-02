// Catbox and Litterbox: the production provider and putgd-catbox-worker against the scripted
// loopback stand-in. Synthetic userhash and payloads only.
#include "fixtures/FileHostUpload.h"
#include "fixtures/FixtureServer.h"
#include "fixtures/HttpControl.h"
#include "fixtures/Waits.h"
#include "storage/catbox/CatboxProvider.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QTemporaryDir>
#include <QTest>
#include <memory>

using namespace putgd;
using namespace putgd::test;

namespace {
const QString userhash = "SyntheticUserhash0123456789";

class CatboxFixture {
public:
    QProcess process;
    QTemporaryDir directory;
    CredentialStore credentials;
    CatboxProvider catboxHost, litterboxHost;
    QString base;

    CatboxFixture() : catboxHost(credentials, catbox::catboxId), litterboxHost(credentials, catbox::litterboxId) {
        const auto port = test::startFixtureServer(process, {CATBOX_FIXTURE_PATH});
        if (port.isEmpty()) qFatal("fixture failed to start");
        base = "http://127.0.0.1:" + QString::fromUtf8(port);
        reset();
    }
    ~CatboxFixture() { test::stopFixtureServer(process); }

    CatboxProvider& provider(const QString& id) { return id == catbox::litterboxId ? litterboxHost : catboxHost; }
    QJsonObject settings(const QString& id, const QJsonObject& extra = {}) const {
        auto s = catbox::defaults(id);
        s["apiUrl"] = base + (id == catbox::litterboxId ? "/resources/internals/api.php" : "/user/api.php");
        s["requestTimeoutMs"] = putgd::test::scaled(8000);
        s["connectTimeoutMs"] = putgd::test::scaled(3000);
        for (auto it = extra.begin(); it != extra.end(); ++it) s[it.key()] = it.value();
        return s;
    }
    Destination destination(const QString& id, const QJsonObject& extra = {}, const QString& profile = "fixture-profile") const {
        return {id, profile, "revision-one", settings(id, extra), {{"mode", "session"}, {"reference", QJsonValue::Null}}};
    }
    void storeUserhash(const QString& profile = "fixture-profile", const QString& value = userhash) {
        Credentials stored;
        stored.values = {{catbox::userhashKey(), value}};
        credentials.setSession(profile, stored);
    }
    QJsonObject control(const QString& path, const QJsonObject& value = {}, bool post = false) { return test::httpControl(base, path, value, post); }
    void reset() { control("/__reset", {}, true); }
    void rules(std::initializer_list<QJsonObject> list) { QJsonArray out; for (const auto& rule : list) out.append(rule); control("/__rules", {{"rules", out}}, true); }
    QJsonObject state() { return control("/__state"); }
    QJsonArray uploads() { return state()["uploads"].toArray(); }
    UploadResult upload(const QString& name, const QByteArray& bytes, const Destination& target) {
        return uploadPng(provider(target.providerId), directory, name, bytes, target);
    }
};
}

class CatboxIntegrationTest final : public QObject {
    Q_OBJECT
    std::unique_ptr<CatboxFixture> fixture_;

private slots:
    void initTestCase() { fixture_ = std::make_unique<CatboxFixture>(); }
    void cleanupTestCase() { fixture_.reset(); }

    void uploadFailureAndUntrustedLinkSafety() {
        auto& f = *fixture_;
        f.reset();

        // Smoke test: real worker completes Catbox and Litterbox uploads.
        const auto okCatbox = f.upload("ok.png", "png", f.destination(catbox::catboxId));
        QVERIFY2(okCatbox.status == "uploaded", qPrintable(okCatbox.error.code + ": " + okCatbox.error.message));
        QVERIFY(okCatbox.receipt.directUrl.startsWith(f.base + "/"));

        const auto okLitter = f.upload("ok.png", "png", f.destination(catbox::litterboxId, {{"expiry", "1h"}}));
        QVERIFY2(okLitter.status == "uploaded", qPrintable(okLitter.error.code + ": " + okLitter.error.message));

        // Untrusted host reply is never recorded as a link.
        f.rules({{{"call", "upload"}, {"status", 200}, {"body", "https://evil.example/abc123.png"}, {"store", true}}});
        const auto untrusted = f.upload("bad.png", "png", f.destination(catbox::catboxId));
        QCOMPARE(untrusted.status, QString("unknown"));
        QCOMPARE(untrusted.error.code, QString("catbox_response_unusable"));
        QVERIFY(untrusted.receipt.directUrl.isEmpty());

        // Refusal fails honestly; dropped reply stays unknown.
        f.rules({{{"call", "upload"}, {"status", 412}, {"body", "File type not allowed."}}});
        const auto refused = f.upload("b.png", "png", f.destination(catbox::catboxId));
        QCOMPARE(refused.status, QString("failed"));
        QCOMPARE(refused.error.code, QString("catbox_request_refused"));
        QVERIFY(refused.error.message.contains("File type not allowed."));

        f.rules({{{"call", "upload"}, {"store", true}, {"drop", true}}});
        const auto lost = f.upload("c.png", "png", f.destination(catbox::catboxId));
        QCOMPARE(lost.status, QString("unknown"));
        QCOMPARE(lost.error.code, QString("catbox_outcome_unknown"));
    }

    void aLinkOnTheRealHostIsTheOnlyOneProductionAccepts() {
        const auto catboxSettings = catbox::defaults(catbox::catboxId);
        QCOMPARE(catbox::acceptedLink(catbox::catboxId, catboxSettings, "https://files.catbox.moe/eh871k.png\n"), QString("https://files.catbox.moe/eh871k.png"));
        QVERIFY(catbox::acceptedLink(catbox::catboxId, catboxSettings, "http://files.catbox.moe/eh871k.png").isEmpty());
        QVERIFY(catbox::acceptedLink(catbox::catboxId, catboxSettings, "https://litter.catbox.moe/eh871k.png").isEmpty());
        QVERIFY(catbox::acceptedLink(catbox::catboxId, catboxSettings, "https://files.catbox.moe.evil.example/eh871k.png").isEmpty());
        const auto litter = catbox::defaults(catbox::litterboxId);
        QCOMPARE(catbox::acceptedLink(catbox::litterboxId, litter, "https://litter.catbox.moe/a1b2c3.mp4"), QString("https://litter.catbox.moe/a1b2c3.mp4"));
        QVERIFY(catbox::acceptedLink(catbox::litterboxId, litter, "https://files.catbox.moe/a1b2c3.mp4").isEmpty());
    }

    void userhashNeverLeaksAndMissingUserhashNeverUploadsAnonymously() {
        auto& f = *fixture_;
        f.reset();

        // Missing userhash refuses upload instead of silently falling back to anonymous.
        const auto noHash = f.upload("anon.png", "png", f.destination(catbox::catboxId, {{"useUserhash", true}}, "missing-profile"));
        QCOMPARE(noHash.status, QString("failed"));
        QCOMPARE(noHash.error.code, QString("credential_setup_required"));
        QCOMPARE(f.uploads().size(), 0);

        // Userhash echoed in error message or returned link is redacted/refused and absent from diagnostics.
        f.storeUserhash();
        const auto target = f.destination(catbox::catboxId, {{"useUserhash", true}});
        f.rules({{{"call", "upload"}, {"status", 412}, {"body", "Bad userhash " + userhash + " for this account"}}});
        auto result = f.upload("a.png", "png", target);
        QCOMPARE(result.status, QString("failed"));
        QVERIFY2(!result.error.message.contains(userhash), qPrintable(result.error.message));
        QVERIFY(result.error.message.contains("[userhash]"));
        QVERIFY(!QJsonDocument(result.error.toJson()).toJson().contains(userhash.toUtf8()));

        f.rules({{{"call", "upload"}, {"status", 200}, {"body", f.base + "/" + userhash + ".png"}, {"store", true}}});
        result = f.upload("b.png", "png", target);
        QCOMPARE(result.status, QString("unknown"));
        QVERIFY(result.receipt.directUrl.isEmpty());
        QVERIFY(!result.error.message.contains(userhash));

        QVERIFY(!QJsonDocument(f.catboxHost.diagnosticSettings(target.settings)).toJson().contains(userhash.toUtf8()));
        QVERIFY(!QJsonDocument(f.catboxHost.capabilities(target).toJson()).toJson().contains(userhash.toUtf8()));
        QVERIFY(!QJsonDocument(f.catboxHost.diagnostics()).toJson().contains(userhash.toUtf8()));
    }
};

QTEST_GUILESS_MAIN(CatboxIntegrationTest)
#include "test_catbox_integration.moc"

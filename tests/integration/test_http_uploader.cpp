// Custom HTTP uploader (#1361) and URL shortener integration tests: upload smoke test,
// honest failure & secret redaction, redirect/host safety, conditional/confirmed deletion safety,
// keychain import isolation, and shortener token/delete safety.
#include "fixtures/U2Fixtures.h"
#include "core/Shorteners.h"
#include "app/ShortenerClient.h"
#include "fixtures/FixtureServer.h"
#include "fixtures/HttpControl.h"
#include "fixtures/Waits.h"
#include "storage/http/HttpImport.h"
#include "storage/http/HttpProvider.h"
#include "storage/http/HttpTemplate.h"
#include <QCryptographicHash>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>
#include <QUuid>
#include <memory>

using namespace putgd;
using namespace putgd::test;

namespace {
const QString token = "putgd-synthetic-uploader-token-not-real";
QJsonArray rows(std::initializer_list<QJsonObject> list) { QJsonArray out; for (const auto& row : list) out.append(row); return out; }
QJsonObject secretRow(const QString& name) { return {{"name", name}, {"secret", true}}; }
QJsonObject plainRow(const QString& name, const QString& value) { return {{"name", name}, {"secret", false}, {"value", value}}; }

class ShortenerKeys final : public CredentialStore {
public:
    void seed(const QJsonObject& definition) {
        Credentials value;
        value.values.insert("token", token);
        rememberRead("shortener:test", shorteners::reference(definition), value);
    }
    void save(const QString& id, const QJsonObject& reference, Credentials value, std::function<void(Error)> reply) override {
        rememberRead(id, reference, std::move(value));
        reply({});
    }
    void erase(const QString&, const QJsonObject&, std::function<void(Error)> reply) override { reply({}); }
};

class HttpFixture {
public:
    QProcess process;
    QTemporaryDir directory;
    CredentialStore credentials;
    HttpUploaderProvider provider;
    QString base;
    Destination destination;

    HttpFixture() : provider(credentials) {
        const auto port = test::startFixtureServer(process, {HTTP_FIXTURE_PATH});
        if (port.isEmpty()) qFatal("fixture failed to start");
        base = "http://127.0.0.1:" + QString::fromUtf8(port);
        destination = {"custom-http", "fixture-profile", "revision-one", settings("json"), {{"mode", "session"}, {"reference", QJsonValue::Null}}};
        store({{"headers/Authorization", "Bearer " + token}});
    }
    ~HttpFixture() { test::stopFixtureServer(process); }

    QJsonObject settings(const QString& style) const {
        auto s = http::defaults();
        s["requestUrl"] = base + "/upload/" + style;
        s["headers"] = rows({secretRow("Authorization")});
        s["requestTimeoutMs"] = putgd::test::scaled(5000);
        s["connectTimeoutMs"] = putgd::test::scaled(2000);
        if (style == "json" || style == "away" || style == "pretend") {
            s["responseUrl"] = "{json:files[0].url}";
            s["thumbnailUrl"] = "{json:files[0].thumb}";
            s["deletionUrl"] = "{json:files[0].delete}";
        }
        s["errorMessage"] = "{json:error}";
        return s;
    }

    void store(const QMap<QString, QString>& values) {
        Credentials value;
        value.values = values;
        credentials.setSession(destination.profileId, value);
    }

    QJsonObject control(const QString& path, const QJsonObject& value = {}, bool post = false) { return test::httpControl(base, path, value, post); }
    void reset(const QJsonObject& value = {}) {
        control("/__reset", value, true);
        store({{"headers/Authorization", "Bearer " + token}});
    }
    void rules(std::initializer_list<QJsonObject> list) { QJsonArray out; for (const auto& rule : list) out.append(rule); control("/__rules", {{"rules", out}}, true); }
    QJsonObject state() { return control("/__state"); }
    QJsonArray events(const QString& call) {
        QJsonArray out;
        for (const auto& e : state()["events"].toArray()) if (e.toObject()["call"] == call) out.append(e);
        return out;
    }
    int stored() { int count = 0; for (const auto& file : state()["files"].toObject()) if (!file.toObject()["deleted"].toBool()) ++count; return count; }

    Artifact artifact(const QString& name, const QByteArray& bytes, const QString& mime, const QString& category) {
        Artifact out;
        out.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        out.path = fixture(directory.path(), out.id, bytes);
        out.name = name;
        out.mime = mime;
        out.category = category;
        out.bytes = bytes.size();
        out.sha256 = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
        return out;
    }
    Artifact image(const QByteArray& bytes = "\x89PNG synthetic image bytes \x01\x02\x03") { return artifact("shot one.png", bytes, "image/png", "images"); }

    UploadResult upload(const Artifact& artifact, const Destination& target) {
        NameCheck check;
        provider.checkName(target, artifact.name, [&](NameCheck result) { check = result; });
        if (check.status != "absent") return {"failed", {}, check.error};
        UploadRequest request{target, artifact, artifact.name, "publication-" + artifact.id, "absent", check.objectReference, check.concurrencyToken, {}};
        UploadResult out;
        provider.upload(request, [&](UploadResult result) { out = result; });
        return out;
    }
    UploadResult upload(const Artifact& artifact) { return upload(artifact, destination); }

    DeleteResult remove(const StorageReceipt& receipt, const QJsonObject& progress = {}) {
        DeleteResult out;
        provider.remove({"delete-" + receipt.publicationId, receipt, progress, {}},
                        [](const QJsonObject&, std::function<void(Error)> ack) { ack({}); },
                        [&](DeleteResult result) { out = result; });
        return out;
    }

    QPair<int, QByteArray> fetch(const QString& link) {
        const QUrl url(link);
        QTcpSocket socket;
        socket.connectToHost(url.host(), quint16(url.port()));
        if (!socket.waitForConnected(scaled(5000))) return {0, {}};
        socket.write("GET " + url.toEncoded(QUrl::RemoveScheme | QUrl::RemoveAuthority) + " HTTP/1.1\r\nHost: " + url.authority().toUtf8() + "\r\nConnection: close\r\n\r\n");
        QByteArray response;
        while (socket.waitForReadyRead(scaled(3000))) response += socket.readAll();
        response += socket.readAll();
        const auto boundary = response.indexOf("\r\n\r\n");
        return {response.mid(9, 3).toInt(), boundary < 0 ? QByteArray() : response.mid(boundary + 4)};
    }
};
}

class HttpUploaderTest final : public QObject {
    Q_OBJECT
    std::unique_ptr<HttpFixture> fixture_;

    static QJsonObject configuration(HttpFixture& f, const QString& root, const QString& policy = "rename") {
        auto doc = putgd::test::configuration(root);
        auto naming = doc["naming"].toObject();
        naming["mode"] = "original";
        naming["collisionPolicy"] = policy;
        doc["naming"] = naming;
        doc["profiles"] = QJsonArray{QJsonObject{{"id", f.destination.profileId}, {"label", "Scripted receiver"}, {"provider", "custom-http"}, {"settings", f.destination.settings}, {"credentials", f.destination.credentialReference}}};
        auto actions = doc["actions"].toObject();
        for (const auto& key : Settings::actionNames()) {
            auto action = actions[key].toObject();
            action["profileId"] = f.destination.profileId;
            actions[key] = action;
        }
        doc["actions"] = actions;
        return doc;
    }

    static Operation waitOperation(OperationService& operations, const QString& id) {
        Operation result;
        const bool terminal = waitFor([&] {
            HistoryStore store(operations.databasePath());
            result = store.operation(id);
            return QStringList{"completed", "partial", "failed", "cancelled"}.contains(result.stateName());
        }, 20000);
        if (!terminal) QTest::qFail("Operation did not reach a terminal state", __FILE__, __LINE__);
        return result;
    }

private slots:
    void initTestCase() { fixture_ = std::make_unique<HttpFixture>(); }
    void cleanupTestCase() { fixture_.reset(); }

    void diagnosticsShowTheShapeOfSettingsNotTheirText() {
        auto settings = http::defaults();
        settings["requestUrl"] = "https://media.example.test:8443/hooks/typed-in-key/{filename}";
        settings["headers"] = QJsonArray{QJsonObject{{"name", "Authorization"}, {"secret", true}},
                                         QJsonObject{{"name", "X-Album"}, {"secret", false}, {"value", "private-album"}}};
        settings["data"] = "{\"album\":\"private-album\"}";
        settings["responseUrl"] = "https://cdn.example.test/typed-in-key/{json:files[0].name}";
        settings["deletionUrl"] = "{json:url}/delete/{secret:headers/Authorization}";
        settings["errorMessage"] = "typed-in-key {regex:error=(\\\\w+)|1}";
        const auto bytes = QJsonDocument(fixture_->provider.diagnosticSettings(settings)).toJson();
        QVERIFY(!bytes.contains("typed-in-key") && !bytes.contains("private-album") && !bytes.contains("files[0]"));
    }

    void uploadSuccessFailureAndSecretRedaction() {
        auto& f = *fixture_;
        f.reset();

        // Upload smoke test: real worker completes upload and returns a working link + deletion capability.
        const auto art = f.image();
        const auto uploaded = f.upload(art);
        QVERIFY2(uploaded.status == "uploaded", qPrintable(uploaded.error.code + ": " + uploaded.error.message));
        const auto link = uploaded.receipt.directUrl;
        QVERIFY2(link.startsWith(f.base + "/f/"), qPrintable(link));
        const auto fetched = f.fetch(link);
        QCOMPARE(fetched.first, 200);
        QCOMPARE(qint64(fetched.second.size()), art.bytes);
        QVERIFY(f.provider.receiptCapabilities(uploaded.receipt).remove);

        // Wrong token fails honestly and redacts the echoed credential from error message and details.
        f.reset();
        f.store({{"headers/Authorization", "Bearer wrong-" + token}});
        const auto refused = f.upload(f.image());
        QCOMPARE(refused.status, QString("failed"));
        QCOMPARE(refused.error.code, QString("http_authentication_failed"));
        QVERIFY2(refused.error.message.contains("<redacted>"), qPrintable(refused.error.message));
        QVERIFY(!refused.error.message.contains(token));
        QVERIFY(!QJsonDocument(refused.error.details).toJson().contains(token.toUtf8()));
        QCOMPARE(f.stored(), 0);

        // Query token never leaks into the receipt, and {responseurl} without redirect is never recorded as a link.
        f.reset({{"auth", "query"}});
        auto queryDest = f.destination;
        auto qs = f.settings("json");
        qs["headers"] = QJsonArray{};
        qs["parameters"] = rows({secretRow("key")});
        f.store({{"parameters/key", token}});
        queryDest.settings = qs;
        const auto queryUp = f.upload(f.image(), queryDest);
        QVERIFY2(queryUp.status == "uploaded", qPrintable(queryUp.error.code + ": " + queryUp.error.message));
        QVERIFY(f.events("upload")[0].toObject()["query"].toObject().contains("key"));
        QVERIFY(!QJsonDocument(queryUp.receipt.toJson()).toJson().contains(token.toUtf8()));

        auto noLinkDest = queryDest;
        noLinkDest.settings = f.settings("nolink");
        noLinkDest.settings["headers"] = QJsonArray{};
        noLinkDest.settings["parameters"] = rows({secretRow("key")});
        noLinkDest.settings["responseUrl"] = "{responseurl}";
        const auto noLink = f.upload(f.image(), noLinkDest);
        QCOMPARE(noLink.status, QString("unknown"));
        QCOMPARE(noLink.error.code, QString("http_response_unreadable"));
        QVERIFY(noLink.receipt.directUrl.isEmpty());
        QVERIFY(!QJsonDocument(QJsonObject{{"receipt", noLink.receipt.toJson()}, {"error", noLink.error.toJson()}}).toJson().contains(token.toUtf8()));
    }

    void redirectsKeepCredentialsOnTheirHost() {
        auto& f = *fixture_;
        f.reset();
        auto destination = f.destination;

        // 303 to a result on another host name is followed with a GET carrying no Authorization header.
        destination.settings = f.settings("away");
        const auto uploaded = f.upload(f.image(), destination);
        QVERIFY2(uploaded.status == "uploaded", qPrintable(uploaded.error.code + ": " + uploaded.error.message));
        const auto result = f.events("result");
        QCOMPARE(result.size(), 1);
        QVERIFY(result[0].toObject()["headers"].toObject()["host"].toString().startsWith("localhost"));
        QVERIFY(!result[0].toObject()["headers"].toObject().contains("authorization"));

        // 307 to another host is refused so neither the file nor the token leaves the configured host.
        f.reset();
        destination.settings = f.settings("moved-away");
        const auto refused = f.upload(f.image(), destination);
        QCOMPARE(refused.status, QString("failed"));
        QCOMPARE(refused.error.code, QString("http_redirect_refused"));
        QCOMPARE(f.events("upload").size(), 1);
        QCOMPARE(f.stored(), 0);
    }

    void deletionSafetyHostBindingAndFakeDeleteRejection() {
        auto& f = *fixture_;
        f.reset();
        const QString key = "putgd-synthetic-delete-key-0001";
        auto destination = f.destination;
        destination.settings["secrets"] = rows({secretRow("delete-key")});
        destination.settings["deletionUrl"] = "{json:files[0].delete}?key={secret:secrets/delete-key}";
        destination.settings["arguments"] = rows({plainRow("text", "{input}"), plainRow("file", "{filename}")});
        f.store({{"headers/Authorization", "Bearer " + token}, {"secrets/delete-key", key}});

        // 1. Deletion URL pointing to another host is never recorded when it carries a stored secret.
        f.rules({{{"call", "upload"}, {"store", true}, {"elsewhere", "delete"}}});
        const auto offHost = f.upload(f.image(), destination);
        QVERIFY2(offHost.status == "uploaded", qPrintable(offHost.error.code + ": " + offHost.error.message));
        QVERIFY(!offHost.receipt.objectReference.contains("deletionUrl"));
        QVERIFY(!f.provider.receiptCapabilities(offHost.receipt).remove);
        QVERIFY(!QJsonDocument(offHost.receipt.toJson()).toJson().contains(key.toUtf8()));

        // 2. On-host deletion URL records the secret placeholder (never the value), refuses missing
        //    credentials, refuses off-host deletion receipts and off-host redirects, then deletes cleanly.
        f.reset();
        f.store({{"headers/Authorization", "Bearer " + token}, {"secrets/delete-key", key}});
        const auto local = f.upload(f.image(), destination);
        QVERIFY2(local.status == "uploaded", qPrintable(local.error.code + ": " + local.error.message));
        QVERIFY(local.receipt.objectReference["deletionUrl"].toString().endsWith("?key={secret:secrets/delete-key}"));
        QVERIFY(!QJsonDocument(local.receipt.toJson()).toJson().contains(key.toUtf8()));

        f.credentials.forget(destination.profileId, destination.credentialReference);
        const auto noCred = f.remove(local.receipt);
        QCOMPARE(noCred.status, QString("failed"));
        QCOMPARE(noCred.error.code, QString("credential_setup_required"));
        QCOMPARE(f.events("delete").size(), 0);

        f.store({{"headers/Authorization", "Bearer " + token}, {"secrets/delete-key", key}});
        auto moved = local.receipt;
        moved.objectReference["deletionUrl"] = moved.objectReference["deletionUrl"].toString().replace("127.0.0.1", "localhost");
        QCOMPARE(f.remove(moved).status, QString("unsupported_safe_removal"));
        QCOMPARE(f.events("delete").size(), 0);

        f.rules({{{"call", "delete"}, {"status", 302}, {"location", QString(f.base).replace("127.0.0.1", "localhost") + "/delete/moved/away?key=" + key}}});
        const auto redirDel = f.remove(local.receipt);
        QCOMPARE(redirDel.status, QString("unknown"));
        QCOMPARE(f.events("delete").size(), 1);
        QVERIFY(!f.events("delete")[0].toObject()["headers"].toObject()["host"].toString().startsWith("localhost"));

        f.rules({});
        const auto removed = f.remove(local.receipt);
        QCOMPARE(removed.status, QString("removed"));
        QCOMPARE(f.events("delete")[1].toObject()["query"].toObject()["key"].toString(), key);
        QVERIFY(!f.events("delete")[1].toObject()["headers"].toObject().contains("authorization"));
        QVERIFY(!QJsonDocument(removed.progress).toJson().contains(key.toUtf8()));
        QCOMPARE(f.stored(), 0);

        // 3. A server that answers 200 to DELETE without deleting is NOT believed.
        f.reset();
        auto pretendDest = f.destination;
        pretendDest.settings = f.settings("pretend");
        const auto pretendUp = f.upload(f.image(), pretendDest);
        QCOMPARE(pretendUp.status, QString("uploaded"));
        const auto fakeDel = f.remove(pretendUp.receipt);
        QCOMPARE(fakeDel.status, QString("failed"));
        QCOMPARE(fakeDel.error.code, QString("http_delete_unconfirmed"));
        QCOMPARE(f.fetch(pretendUp.receipt.directUrl).first, 200);
        QCOMPARE(f.stored(), 1);

        // 4. Deletion progress journaled for one upload is never applied to another upload.
        f.reset();
        const auto first = f.upload(f.image());
        f.rules({{{"call", "delete"}, {"store", true}, {"drop", true}, {"remaining", 8}}});
        const auto lost = f.remove(first.receipt);
        QCOMPARE(lost.status, QString("unknown"));
        QCOMPARE(lost.progress["phase"].toString(), QString("delete_intent"));
        f.rules({});
        const auto other = f.upload(f.image());
        QCOMPARE(f.remove(other.receipt, lost.progress).status, QString("changed"));
        QCOMPARE(f.stored(), 1);
    }

    void storedValueEchoedInReturnedLinkIsRefused() {
        auto& f = *fixture_;
        const QString secret = "putgd-synthetic/credential+not=real&0123";
        const QList<QByteArray> spellings{secret.toUtf8(), QUrl::toPercentEncoding(secret), QUrl::toPercentEncoding(secret).toLower()};
        f.reset({{"auth", "query"}, {"token", secret}});
        auto destination = f.destination;
        auto s = f.settings("json");
        s["headers"] = QJsonArray{};
        s["parameters"] = rows({secretRow("key")});
        f.store({{"parameters/key", secret}});
        destination.settings = s;
        f.rules({{{"call", "upload"}, {"store", true}, {"echo", "url"}, {"encoding", "percent"}}});
        const auto result = f.upload(f.image(), destination);
        const auto kept = QJsonDocument(QJsonObject{{"receipt", result.receipt.toJson()}, {"error", result.error.toJson()}}).toJson();
        for (const auto& spelling : spellings) QVERIFY2(!kept.contains(spelling), kept.constData());
        QCOMPARE(result.status, QString("unknown"));
        QCOMPARE(result.error.code, QString("http_link_holds_secret"));
        QVERIFY(result.receipt.directUrl.isEmpty());
    }

    void anImportDoesNotTakeAnotherDestinationsKeychainEntry() {
        QTemporaryDir dir;
        CredentialStore credentials;
        ProviderRegistry registry;
        registry.add("custom-http", std::make_shared<HttpUploaderProvider>(credentials));
        SettingsService settings(dir.filePath("config.json"), [&](auto id, auto value) { return registry.validate(id, value); });
        auto document = putgd::test::configuration(dir.path(), true);
        auto existing = http::defaults();
        existing["requestUrl"] = "https://first.example.test/upload";
        document["profiles"] = QJsonArray{QJsonObject{{"id", "first"}, {"label", "First"}, {"provider", "custom-http"}, {"settings", existing},
                                                      {"credentials", QJsonObject{{"mode", "keychain"}, {"reference", "putgd/http/shared"}}}}};
        QVERIFY2(settings.save(document, {}), "the starting configuration was refused");
        const auto path = dir.filePath("uploader.sxcu");
        {
            QFile out(path);
            QVERIFY(out.open(QIODevice::WriteOnly));
            out.write(QJsonDocument(QJsonObject{{"Version", "17.0.0"}, {"Name", "Uploader"}, {"DestinationType", "ImageUploader"}, {"RequestMethod", "POST"},
                                                {"RequestURL", "https://media.example.test/upload"}, {"Headers", QJsonObject{{"Authorization", token}}},
                                                {"Body", "MultipartFormData"}, {"FileFormName", "file"}, {"URL", "{json:url}"}}).toJson());
        }
        bool done = false;
        Error error;
        http::importUploaderFile(settings, credentials, {{"path", path}, {"expectedRevision", settings.metadata()["observedRevision"].toString()}, {"credentialMode", "keychain"}, {"profileId", "shared"}},
                                 [&](Error e, QJsonObject) { error = e; done = true; });
        QVERIFY(waitFor([&] { return done; }, 10000));
        QCOMPARE(error.code, QString("credential_reference_in_use"));
        QCOMPARE(settings.document()["profiles"].toArray().size(), 1);
        QVERIFY(!credentials.cached("shared", {{"mode", "keychain"}, {"reference", "putgd/http/shared"}}).has_value());
    }

    void sameNamesAreSeparateUploadsAndHistoryDeletesByReference() {
        auto& f = *fixture_;
        f.reset();
        QTemporaryDir dir;
        ProviderRegistry registry;
        registry.add("custom-http", std::make_shared<HttpUploaderProvider>(f.credentials));
        SettingsService settings(dir.filePath("config.json"), [&](auto id, auto value) { return registry.validate(id, value); });
        QVERIFY(settings.save(configuration(f, dir.path(), "skip"), {}));
        QDir(dir.path()).mkpath("a");
        QDir(dir.path()).mkpath("b");
        Source source;
        source.payload.kind = "files";
        source.payload.files = {fixture(dir.filePath("a"), "same.txt", "first"), fixture(dir.filePath("b"), "same.txt", "second")};
        OperationService operations(dir.filePath("data"), settings, registry, source);
        HistoryService history(operations);
        PUTGD_TRY_VERIFY(operations.ready());
        QString id;
        operations.invoke("clipboard", [&](auto error, auto result) { QVERIFY(!error); id = result["operationId"].toString(); });
        PUTGD_TRY_VERIFY(!id.isEmpty());
        const auto operation = waitOperation(operations, id);
        QCOMPARE(operation.stateName(), QString("completed"));
        QCOMPARE(operation.items.size(), 2);
        QVERIFY(operation.items[0].receipt.directUrl != operation.items[1].receipt.directUrl);
        QCOMPARE(f.stored(), 2);

        const auto target = operation.items[0];
        QJsonObject preparation;
        history.prepareDelete({target.artifact.id}, [&](Error e, QJsonObject data) { QVERIFY2(!e, qPrintable(e.code + ": " + e.message)); preparation = data; });
        PUTGD_TRY_VERIFY(!preparation.isEmpty());
        bool confirmed = false;
        history.deleteConfirmed({target.artifact.id}, preparation["acknowledgement"].toString(), [&](Error e, QJsonObject) { QVERIFY2(!e, qPrintable(e.code + ": " + e.message)); confirmed = true; });
        PUTGD_TRY_VERIFY(confirmed);
        PUTGD_TRY_COMPARE_WITH_TIMEOUT(HistoryStore(operations.databasePath()).detail(target.artifact.id)["remoteStatus"].toString(), QString("removed"), 20000);
        QCOMPARE(f.fetch(target.receipt.directUrl).first, 404);
        QCOMPARE(f.fetch(operation.items[1].receipt.directUrl).second, QByteArray("second"));
        QCOMPARE(f.stored(), 1);
        operations.shutdown();
    }

    void shortenerSafetyAndEncodedTokenRejection() {
        auto& f = *fixture_;

        // 1. #4386: Short API tokens echoed in double percent-encoding or base64 are rejected.
        const QString shortToken = QStringLiteral("a1b2c3d4e5");
        f.reset({{"token", shortToken}});
        const QJsonObject shlinkDef{{"service", "shlink"}, {"baseUrl", f.base}, {"id", "lab"}, {"label", "Lab"}};
        const QString doubleEncoded = QStringLiteral("%25611b2c3d4e5");
        const QString base64Encoded = QString::fromLatin1(shortToken.toUtf8().toBase64(QByteArray::Base64Encoding | QByteArray::OmitTrailingEquals));
        f.rules({{{"call", "shorten"}, {"path", doubleEncoded}},
                 {{"call", "shorten"}, {"path", base64Encoded}},
                 {{"call", "shorten"}, {"path", "safe"}}});
        for (int i = 0; i < 2; ++i) {
            const auto echoed = shorteners::request(shlinkDef, shortToken, "https://example.org/page", {});
            QVERIFY(echoed.url.isEmpty());
            QVERIFY(echoed.unknown);
            QCOMPARE(echoed.error.code, QString("shortener_unknown"));
        }
        const auto clean = shorteners::request(shlinkDef, shortToken, "https://example.org/page", {});
        QVERIFY2(!clean.error, qPrintable(clean.error.message));
        QCOMPARE(clean.url, f.base + "/safe");

        // 2. Deleting a shortened link refuses when the shortener's baseUrl changed, then deletes when unchanged.
        f.reset();
        QTemporaryDir dir;
        ProviderRegistry registry;
        SettingsService settings(dir.filePath("config.json"), [](auto, auto) { return Error{}; });
        auto doc = Settings::defaults();
        QJsonObject def{{"service", "shlink"}, {"baseUrl", f.base}, {"id", "test"}, {"label", "Test"}};
        doc["shorteners"] = QJsonArray{def};
        doc["clipboardShortener"] = "test";
        QVERIFY(settings.save(doc, {}));
        ShortenerKeys keys;
        keys.seed(def);
        Source source;
        source.payload.kind = "text";
        source.payload.bytes = "https://private.example/a";
        OperationService operations(dir.filePath("data"), settings, registry, source);
        operations.setShortenerCredentials(&keys);
        PUTGD_TRY_VERIFY(operations.ready());
        bool done = false;
        Error error;
        QJsonObject result;
        const auto received = [&](Error e, QJsonObject data) { done = true; error = e; result = data; };
        operations.invoke("shorten", received);
        PUTGD_TRY_VERIFY(done);
        QVERIFY2(!error, qPrintable(error.message));
        const auto id = result["historyId"].toString();

        auto moved = doc;
        auto movedDef = def;
        movedDef["baseUrl"] = f.base + "/new";
        moved["shorteners"] = QJsonArray{movedDef};
        QVERIFY(settings.save(moved, settings.revision()));
        done = false;
        operations.deleteShortLink(id, received);
        PUTGD_TRY_VERIFY(done);
        QCOMPARE(error.code, QString("shortener_changed"));

        QVERIFY(settings.save(doc, settings.revision()));
        done = false;
        operations.deleteShortLink(id, received);
        PUTGD_TRY_VERIFY(done);
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(f.events("delete-short-link").size(), 1);
        operations.shutdown();

        // 3. Kutt deletion returning an HTML sign-in page on HTTP 200 is treated as unknown, never removed.
        f.reset();
        const QJsonObject kuttDef{{"service", "kutt"}, {"baseUrl", f.base}, {"id", "kutt"}, {"label", "Kutt"}};
        const auto created = shorteners::request(kuttDef, token, "https://example.org/page", {}, true);
        QVERIFY2(!created.error, qPrintable(created.error.message));
        const auto ambiguous = shorteners::request(kuttDef, token, {}, {}, false, created.deletionId);
        QVERIFY(ambiguous.unknown);
        QCOMPARE(ambiguous.error.code, QString("shortener_delete_unknown"));
    }
};

QTEST_GUILESS_MAIN(HttpUploaderTest)
#include "test_http_uploader.moc"

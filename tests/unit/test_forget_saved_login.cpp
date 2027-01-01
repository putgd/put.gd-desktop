// #3090: removing a destination deletes its login from the keychain, and only that one. The keychain is a fake here;
// nothing reaches the OS store.
#include "app/SetupService.h"
#include "fixtures/U2Fixtures.h"
#include "fixtures/Waits.h"
#include "storage/proton/ProtonProvider.h"
#include <QJsonArray>
#include <QTemporaryDir>
#include <QTest>
using namespace putgd;
namespace {
struct FakeKeychain final : CredentialStore {
    QStringList deleted;
    Error refusal;
    QStringList asked; // the entries an unlock read
    QList<bool> allowedPrompt;
    bool locked = false;
    bool unlockOnFirst = false;
    bool keychainLocked() const override { return locked; }
    void unlock(const QString&, const QJsonObject& reference, std::function<void(Error)> reply) override {
        asked.append(reference["reference"].toString());
        allowedPrompt.append(collectionUnlockAllowed());
        if (locked && unlockOnFirst) { locked = false; reply({}); return; }
        reply(locked ? Error{"credential_store_unavailable", "synthetic", {}} : Error{});
    }
    void save(const QString&, const QJsonObject&, Credentials, std::function<void(Error)> reply) override { reply({}); }
    void eraseEntry(const QString&, const QJsonObject& reference, std::function<void(Error)> reply) override {
        if (!refusal) deleted.append(reference["reference"].toString());
        reply(refusal);
    }
};
const QString login = "putgd/first";
QJsonObject keychain(const QString& reference) { return {{"mode", "keychain"}, {"reference", reference}}; }
struct Rig {
    QTemporaryDir dir;
    SettingsService settings{dir.filePath("config.json"), [](auto, auto) { return Error{}; }};
    FakeKeychain store;
    DestinationStatus status{dir.filePath("destination-status.json"), settings};
    SetupService setup{settings, store, {}};
    Rig() { setup.setDestinationStatus(&status); }
    void use(const QStringList& ids, const QJsonObject& encrypt = {}, bool shared = true) {
        auto document = test::configuration(dir.path(), true);
        const auto model = test::configuration(dir.path())["profiles"].toArray().first().toObject();
        QJsonArray profiles;
        for (const auto& id : ids) {
            auto profile = model;
            profile["id"] = id;
            profile["label"] = "Synthetic " + id;
            profile["credentials"] = keychain(shared ? login : "putgd/" + id);
            if (!encrypt.isEmpty()) profile["encrypt"] = encrypt;
            profiles.append(profile);
        }
        document["profiles"] = profiles;
        const auto saved = settings.save(document, settings.revision());
        if (!saved) qFatal("synthetic configuration refused: %s", qPrintable(saved.error.message));
    }
    QJsonObject run(const QString& kind, const QString& id, const QJsonObject& input = {}) {
        QString job;
        QJsonObject state;
        setup.start(kind, id, settings.revision(), input, [&](Error e, QJsonObject result) { if (e) qFatal("%s", qPrintable(e.message)); job = result["setupId"].toString(); });
        const auto ended = [&] { setup.inspect(job, [&](Error, QJsonObject value) { state = value; }); return state["state"] != "running"; };
        if (!test::waitFor(ended, 5000)) qFatal("the step never ended");
        return state;
    }
    void storeLogin(const QString& id) { run("storeCredentials", id, {{"accessKey", "synthetic"}, {"secretKey", "synthetic"}, {"sessionToken", ""}}); }
};
}
class ForgetSavedLogin : public QObject {
    Q_OBJECT
private slots:
    void theLastDestinationTakesTheLoginWithIt_data() {
        QTest::addColumn<QString>("removedFirst");
        QTest::newRow("the one that stored it goes first") << "first";
        QTest::newRow("the other one goes first") << "second";
    }
    void theLastDestinationTakesTheLoginWithIt() {
        QFETCH(QString, removedFirst);
        const auto other = removedFirst == "first" ? QString("second") : QString("first");
        Rig rig;
        rig.use({"first", "second"});
        rig.storeLogin("first");
        QCOMPARE(rig.run("forgetCredentials", removedFirst)["result"].toObject()["kept"].toString(), QString("shared"));
        QVERIFY(rig.store.deleted.isEmpty());
        rig.use({other});
        QVERIFY(rig.run("forgetCredentials", other)["result"].toObject()["deleted"].toBool());
        QCOMPARE(rig.store.deleted, QStringList{login});
    }
    // #3136: GNOME asks for the keychain's password at each read. After Cancel put.gd asks no more by itself;
    // Unlock saved credentials still does. An open keychain is read for every destination.
    void cancelAtStartCountsForEveryDestination_data() {
        QTest::addColumn<bool>("locked");
        QTest::newRow("cancelled") << true;
        QTest::newRow("open") << false;
    }
    void cancelAtStartCountsForEveryDestination() {
        QFETCH(bool, locked);
        Rig rig;
        rig.store.locked = locked;
        rig.setup.setNamedCredentials([](const QJsonObject&, const QMap<QString, QString>&, QStringList* names) { names->append("token"); return Error{}; });
        rig.use({"first", "second", "third"}, {}, false);
        rig.setup.unlockSavedCredentials();
        QVERIFY(!rig.setup.savedCredentialsSettled());
        QCOMPARE(rig.store.asked.size(), 1);
        PUTGD_TRY_VERIFY(rig.setup.savedCredentialsSettled());
        rig.store.asked.sort();
        if (locked) QCOMPARE(rig.store.asked.size(), 1);
        else QCOMPARE(rig.store.asked, QStringList({"putgd/first", "putgd/second", "putgd/third"}));
        rig.store.asked.clear();
        rig.run("unlockCredentials", "third");
        QCOMPARE(rig.store.asked, QStringList{"putgd/third"});
    }
    // #3969: at startup, only destinations put.gd saved keys for may trigger the oo7 collection unlock;
    // unsaved ones are still read quietly, and the explicit Unlock button always allows prompting.
    void startupOnlyAllowsCollectionUnlockForSavedDestinations() {
        Rig rig;
        rig.store.locked = true;
        rig.setup.setNamedCredentials([](const QJsonObject&, const QMap<QString, QString>&, QStringList* names) { names->append("token"); return Error{}; });
        rig.use({"unsaved", "saved"}, {}, false);
        // Only unsaved destination configured: startup reads it quietly without collection unlock.
        rig.setup.unlockSavedCredentials();
        PUTGD_TRY_VERIFY(rig.setup.savedCredentialsSettled());
        QCOMPARE(rig.store.asked.size(), 1);
        QCOMPARE(rig.store.allowedPrompt, QList<bool>{false});
        // Explicit Unlock button always allows collection unlock.
        rig.store.asked.clear();
        rig.store.allowedPrompt.clear();
        rig.run("unlockCredentials", "unsaved");
        QCOMPARE(rig.store.allowedPrompt, QList<bool>{true});
        // With two saved destinations and a locked keyring, Cancel at start asks only once;
        // once the first unlock opens the keyring, both destinations load without prompting again.
        Rig rig2;
        rig2.store.locked = true;
        rig2.setup.setNamedCredentials([](const QJsonObject&, const QMap<QString, QString>&, QStringList* names) { names->append("token"); return Error{}; });
        rig2.use({"unsaved", "saved-a", "saved-b"}, {}, false);
        rig2.status.keychainWritten("putgd/saved-a");
        rig2.status.keychainWritten("putgd/saved-b");
        rig2.setup.unlockSavedCredentials();
        PUTGD_TRY_VERIFY(rig2.setup.savedCredentialsSettled());
        QCOMPARE(rig2.store.asked.size(), 1);
        QVERIFY(rig2.store.asked.first() == "putgd/saved-a" || rig2.store.asked.first() == "putgd/saved-b");
        QCOMPARE(rig2.store.allowedPrompt, QList<bool>{true});
        // Once the first startup unlock opens the keyring, the second saved destination loads too.
        Rig rig3;
        rig3.store.locked = true;
        rig3.store.unlockOnFirst = true;
        rig3.setup.setNamedCredentials([](const QJsonObject&, const QMap<QString, QString>&, QStringList* names) { names->append("token"); return Error{}; });
        rig3.use({"unsaved", "saved-a", "saved-b"}, {}, false);
        rig3.status.keychainWritten("putgd/saved-a");
        rig3.status.keychainWritten("putgd/saved-b");
        rig3.setup.unlockSavedCredentials();
        PUTGD_TRY_VERIFY(rig3.setup.savedCredentialsSettled());
        QVERIFY(rig3.store.asked.contains("putgd/saved-a"));
        QVERIFY(rig3.store.asked.contains("putgd/saved-b"));
        QCOMPARE(rig3.store.allowedPrompt.first(), true);
        // S1: an encrypted-links passphrase (allowed to prompt) runs before an unsaved destination's quiet read.
        Rig rig4;
        rig4.store.locked = true;
        rig4.setup.setNamedCredentials([](const QJsonObject&, const QMap<QString, QString>&, QStringList* names) { names->append("token"); return Error{}; });
        rig4.use({"unsaved"}, {{"mode", "passphrase"}, {"passphraseCredentials", keychain("putgd/passphrase")}}, false);
        rig4.setup.unlockSavedCredentials();
        PUTGD_TRY_VERIFY(rig4.setup.savedCredentialsSettled());
        QCOMPARE(rig4.store.asked, QStringList{"putgd/passphrase"});
        QCOMPARE(rig4.store.allowedPrompt, QList<bool>{true});
    }
    // Older encrypted links need their passphrase, so only the login goes.
    void anEncryptedLinksPassphraseStays() {
        Rig rig;
        rig.use({"first"}, {{"mode", "off"}, {"passphraseCredentials", keychain("putgd/passphrase")}});
        rig.storeLogin("first");
        QVERIFY(rig.run("forgetCredentials", "first")["result"].toObject()["deleted"].toBool());
        QCOMPARE(rig.store.deleted, QStringList{login});
    }
    void anEntryPutgdDidNotSaveStays() {
        Rig rig;
        rig.use({"first"});
        QCOMPARE(rig.run("forgetCredentials", "first")["result"].toObject()["kept"].toString(), QString("not_saved_by_putgd"));
        QVERIFY(rig.store.deleted.isEmpty());
    }
    // #3151: Proton's helper keeps the login, so it deletes it, with the link password unless another destination has it.
    void aProtonLoginIsDeletedByItsHelper_data() {
        QTest::addColumn<QString>("password");
        QTest::addColumn<QString>("othersPassword");
        QTest::addColumn<QString>("deletedPassword");
        const QString own = "putgd/proton/link/first", others = "putgd/proton/link/second";
        QTest::newRow("own link password") << own << others << own;
        QTest::newRow("shared link password") << own << own << QString();
        QTest::newRow("named like another login") << "putgd/proton/second" << others << QString();
        QTest::newRow("named like its own login") << "putgd/proton/first" << others << QString();
    }
    void aProtonLoginIsDeletedByItsHelper() {
        QFETCH(QString, password);
        QFETCH(QString, othersPassword);
        QFETCH(QString, deletedPassword);
        Rig rig;
        auto document = test::configuration(rig.dir.path(), true);
        QJsonArray profiles;
        for (const QString id : {"first", "second"}) {
            auto settings = ProtonProvider::defaults();
            settings["sharePasswordReference"] = id == "first" ? password : othersPassword;
            profiles.append(QJsonObject{{"id", id}, {"label", "Synthetic " + id}, {"provider", "proton-drive"}, {"settings", settings}, {"credentials", keychain("putgd/proton/" + id)}});
        }
        document["profiles"] = profiles;
        const auto saved = rig.settings.save(document, rig.settings.revision());
        QVERIFY2(saved, qPrintable(saved.error.message));
        QList<QJsonObject> asked;
        rig.setup.setProviderSetup([&](const QString& kind, const Destination& destination, const QJsonObject& input, JsonReply reply, auto) {
            if (kind == "forgetCredentials") asked.append({{"login", destination.credentialReference["reference"]}, {"input", input}});
            reply({}, {{"deleted", true}, {"revoked", false}});
        });
        QCOMPARE(rig.run("forgetCredentials", "first")["result"].toObject()["kept"].toString(), QString("not_saved_by_putgd"));
        QVERIFY(asked.isEmpty());
        rig.run("connectAccount", "first");
        const auto result = rig.run("forgetCredentials", "first")["result"].toObject();
        QVERIFY(result["deleted"].toBool() && !result["revoked"].toBool(true));
        QCOMPARE(asked.size(), 1);
        QCOMPARE(asked[0]["login"].toString(), QString("putgd/proton/first"));
        QCOMPARE(asked[0]["input"].toObject()["passwordReference"].toString(), deletedPassword);
        QVERIFY(rig.store.deleted.isEmpty() && !rig.status.keychainSaved("putgd/proton/first"));
    }
    void aLockedKeychainSaysSoAndCanBeTriedAgain() {
        Rig rig;
        rig.use({"first"});
        rig.storeLogin("first");
        rig.store.refusal = {"credential_access_denied", "Synthetic lock", {{"locked", true}}};
        const auto job = rig.run("forgetCredentials", "first");
        QCOMPARE(job["state"].toString(), QString("failed"));
        QVERIFY(job["error"].toObject()["details"].toObject()["locked"].toBool());
        rig.store.refusal = {};
        QVERIFY(rig.run("forgetCredentials", "first")["result"].toObject()["deleted"].toBool());
    }
    // #4620: upgrading a stable status file backfills keychainEntries for existing custom-http
    // destinations with secret values once, without reading the keychain when startup unlock is off,
    // and leaves newly added manual custom-http destinations unmarked afterwards (#3969).
    void stableUpgradeBackfillsImportedCustomHttpWithoutStartupKeychainRead() {
        Rig rig;
        auto customProfile = [](const QString& id, bool secretHeader, const QString& mode, const QString& customRef = {}) {
            QJsonArray headers;
            if (secretHeader) headers.append(QJsonObject{{"name", "Authorization"}, {"secret", true}});
            const QString ref = customRef.isEmpty() ? ("putgd/http/" + id) : customRef;
            return QJsonObject{
                {"id", id},
                {"label", "Synthetic " + id},
                {"provider", "custom-http"},
                {"credentials", mode == "keychain" ? keychain(ref) : QJsonObject{{"mode", "session"}, {"reference", QJsonValue::Null}}},
                {"settings", QJsonObject{{"requestMethod", "POST"}, {"requestUrl", "http://127.0.0.1:1/upload"}, {"body", "multipart"}, {"fileFormName", "file"}, {"headers", headers}, {"allowInsecureHttp", true}}},
            };
        };
        auto hasSecretHeader = [](const QJsonObject& profile) {
            if (profile["provider"] != "custom-http") return true;
            for (const auto& h : profile["settings"].toObject()["headers"].toArray())
                if (h.toObject()["secret"].toBool()) return true;
            return false;
        };
        rig.status.setUsesCredentials(hasSecretHeader);
        rig.store.setKeychainKnown([&](const QString& ref) { return rig.status.keychainSaved(ref); });
        rig.setup.setNamedCredentials([](const QJsonObject& profile, const QMap<QString, QString>&, QStringList* names) {
            if (profile["provider"] != "custom-http") return Error{"setup_unsupported", "not custom-http", {}};
            for (const auto& h : profile["settings"].toObject()["headers"].toArray())
                if (h.toObject()["secret"].toBool()) names->append("headers/" + h.toObject()["name"].toString());
            return Error{};
        });

        auto document = test::configuration(rig.dir.path(), true);
        auto s3 = test::configuration(rig.dir.path())["profiles"].toArray().first().toObject();
        s3["id"] = "s3-main";
        s3["provider"] = "s3";
        s3["credentials"] = keychain("putgd/s3-main");
        document["profiles"] = QJsonArray{
            s3,
            customProfile("custom-imported", true, "keychain"),
            customProfile("custom-foreign-ref", true, "keychain", "external/my-token"),
            customProfile("custom-no-secrets", false, "keychain"),
            customProfile("custom-session", true, "session"),
        };
        auto prefs = document["preferences"].toObject();
        prefs["unlockCredentialsAtStartup"] = false;
        document["preferences"] = prefs;
        QVERIFY2(rig.settings.save(document, rig.settings.revision()), "save failed");

        // Write a stable-era destination-status.json that already has keychainEntries (only S3)
        // and no keychainEntriesVersion.
        {
            QFile file(rig.dir.filePath("destination-status.json"));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(QJsonDocument(QJsonObject{
                {"schemaVersion", 1},
                {"destinations", QJsonObject{}},
                {"credentialRevisions", QJsonObject{{"s3-main", 1}}},
                {"keychainEntries", QJsonArray{"putgd/s3-main"}},
                {"encryptChecks", QJsonObject{}},
            }).toJson(QJsonDocument::Compact));
        }

        rig.status.load();
        rig.setup.unlockSavedCredentials();
        // Automatic unlocking is off: nothing may read the keychain at startup.
        QVERIFY(rig.store.asked.isEmpty());
        QVERIFY(rig.status.keychainSaved("putgd/http/custom-imported"));
        // S1: a user-edited custom keychain reference must NEVER be claimed as written by put.gd.
        QVERIFY(!rig.status.keychainSaved("external/my-token"));
        QCOMPARE(rig.run("forgetCredentials", "custom-foreign-ref")["result"].toObject()["kept"].toString(), QString("not_saved_by_putgd"));
        QVERIFY(rig.store.deleted.isEmpty());
        QVERIFY(!rig.status.keychainSaved("putgd/http/custom-no-secrets"));

        const auto states = rig.setup.destinationCredentials();
        QCOMPARE(states["s3-main"].toString(), QString("locked"));
        QCOMPARE(states["custom-imported"].toString(), QString("locked"));
        QCOMPARE(states["custom-foreign-ref"].toString(), QString("missing"));
        QCOMPARE(states["custom-no-secrets"].toString(), QString("available"));
        QCOMPARE(states["custom-session"].toString(), QString("missing"));

        QJsonObject hint;
        rig.setup.credentialHint("custom-imported", rig.settings.revision(), [&](Error e, QJsonObject h) { QVERIFY(!e); hint = h; });
        QVERIFY(hint["locked"].toBool());
        QVERIFY(rig.store.asked.isEmpty());

        // Explicit unlock and forget both recognize the backfilled entry.
        QCOMPARE(rig.run("unlockCredentials", "custom-imported")["state"].toString(), QString("completed"));
        QCOMPARE(rig.store.asked, QStringList{"putgd/http/custom-imported"});
        QVERIFY(rig.run("forgetCredentials", "custom-imported")["result"].toObject()["deleted"].toBool());
        QCOMPARE(rig.store.deleted, QStringList{"putgd/http/custom-imported"});

        // After the one-time backfill (keychainEntriesVersion == 2), a newly added unsaved manual
        // custom-http destination is NOT marked as saved on subsequent loads (#3969).
        {
            QFile file(rig.dir.filePath("destination-status.json"));
            QVERIFY(file.open(QIODevice::ReadOnly));
            const auto savedStatus = QJsonDocument::fromJson(file.readAll()).object();
            QCOMPARE(savedStatus["schemaVersion"].toInt(), 1);
            QCOMPARE(savedStatus["keychainEntriesVersion"].toInt(), 2);
        }
        auto profiles = document["profiles"].toArray();
        profiles.append(customProfile("custom-manual-new", true, "keychain"));
        document["profiles"] = profiles;
        QVERIFY(rig.settings.save(document, rig.settings.revision()));
        rig.status.load();
        QVERIFY(!rig.status.keychainSaved("putgd/http/custom-manual-new"));
        QCOMPARE(rig.setup.destinationCredentials()["custom-manual-new"].toString(), QString("missing"));
    }
    // #4620 (S2): if config.json fails validation on the first start after updating, backfill is
    // deferred without writing keychainEntriesVersion: 2 and runs once a valid config is accepted.
    void invalidConfigAtFirstStartDefersCustomHttpBackfillUntilAccepted() {
        QTemporaryDir dir;
        {
            QFile cfg(dir.filePath("config.json"));
            QVERIFY(cfg.open(QIODevice::WriteOnly));
            cfg.write("{ invalid json");
        }
        {
            QFile st(dir.filePath("destination-status.json"));
            QVERIFY(st.open(QIODevice::WriteOnly));
            st.write(QJsonDocument(QJsonObject{
                {"schemaVersion", 1},
                {"destinations", QJsonObject{}},
                {"credentialRevisions", QJsonObject{}},
                {"keychainEntries", QJsonArray{}},
                {"encryptChecks", QJsonObject{}},
            }).toJson(QJsonDocument::Compact));
        }
        SettingsService settings(dir.filePath("config.json"), [](auto, auto) { return Error{}; });
        QVERIFY(!settings.metadata()["validation"].toObject()["ok"].toBool());
        DestinationStatus status(dir.filePath("destination-status.json"), settings);
        QObject::connect(&settings, &SettingsService::accepted, &status, [&status] { status.prune(); });
        status.load();
        // Status file still must not carry keychainEntriesVersion: 2 before backfill has run.
        {
            QFile st(dir.filePath("destination-status.json"));
            QVERIFY(st.open(QIODevice::ReadOnly));
            const auto json = QJsonDocument::fromJson(st.readAll()).object();
            QVERIFY(!json.contains("keychainEntriesVersion"));
        }
        // Now the user fixes config.json with their imported custom-http destination.
        auto doc = test::configuration(dir.path(), true);
        doc["profiles"] = QJsonArray{QJsonObject{
            {"id", "custom-imported"},
            {"label", "Synthetic Imported"},
            {"provider", "custom-http"},
            {"credentials", keychain("putgd/http/custom-imported")},
            {"settings", QJsonObject{{"requestMethod", "POST"}, {"requestUrl", "http://127.0.0.1:1/upload"}, {"body", "multipart"}, {"fileFormName", "file"}, {"headers", QJsonArray{QJsonObject{{"name", "Authorization"}, {"secret", true}}}}, {"allowInsecureHttp", true}}},
        }};
        QVERIFY2(settings.save(doc, settings.metadata()["observedRevision"].toString()), "save fixed config failed");
        QVERIFY(status.keychainSaved("putgd/http/custom-imported"));
        {
            QFile st(dir.filePath("destination-status.json"));
            QVERIFY(st.open(QIODevice::ReadOnly));
            const auto json = QJsonDocument::fromJson(st.readAll()).object();
            QCOMPARE(json["keychainEntriesVersion"].toInt(), 2);
            QVERIFY(json["keychainEntries"].toArray().contains(QJsonValue("putgd/http/custom-imported")));
        }
    }
    // A new install has neither file. The first destination's login is missing until it is typed, not locked in the keychain.
    void firstDestinationOfANewInstallHasNoSavedLogin_data() {
        QTest::addColumn<bool>("damagedSettings");
        QTest::newRow("new install") << false;
        QTest::newRow("settings from before, damaged") << true;
    }
    void firstDestinationOfANewInstallHasNoSavedLogin() {
        QFETCH(bool, damagedSettings);
        QTemporaryDir dir;
        if (damagedSettings) {
            QFile config(dir.filePath("config.json"));
            QVERIFY(config.open(QIODevice::WriteOnly));
            config.write("{ invalid json");
        }
        SettingsService settings(dir.filePath("config.json"), [](auto, auto) { return Error{}; });
        DestinationStatus status(dir.filePath("destination-status.json"), settings);
        QObject::connect(&settings, &SettingsService::accepted, &status, [&status] { status.prune(); });
        status.load();
        auto document = test::configuration(dir.path(), true);
        document["profiles"] = QJsonArray{QJsonObject{
            {"id", "first"}, {"label", "Synthetic first"}, {"provider", "custom-http"}, {"credentials", keychain("putgd/http/first")},
            {"settings", QJsonObject{{"requestMethod", "POST"}, {"requestUrl", "http://127.0.0.1:1/upload"}, {"body", "multipart"}, {"fileFormName", "file"}, {"headers", QJsonArray{QJsonObject{{"name", "Authorization"}, {"secret", true}}}}, {"allowInsecureHttp", true}}},
        }};
        QVERIFY2(settings.save(document, settings.metadata()["observedRevision"].toString()), "save failed");
        QCOMPARE(status.keychainSaved("putgd/http/first"), damagedSettings);
    }
};
QTEST_GUILESS_MAIN(ForgetSavedLogin)
#include "test_forget_saved_login.moc"

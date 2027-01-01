#include "core/SettingsService.h"
#include "core/Shorteners.h"
#include "core/CommandText.h"
#include "core/TextJobProtocol.h"
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QTest>
#include <limits>
#include "fixtures/Waits.h"
#ifdef Q_OS_UNIX
#include "fixtures/FileSizeLimit.h"
#endif

class SettingsContract final : public QObject {
    Q_OBJECT
    static void replace(const QString& path, const QByteArray& bytes) {
        QSaveFile file(path);
        file.setDirectWriteFallback(false);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(bytes), bytes.size());
        QVERIFY(file.commit());
    }
    static QByteArray read(const QString& path) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) return {};
        return file.readAll();
    }
    static QStringList unreadableCopies(const QString& folder) {
        return QDir(folder).entryList({"config.unreadable-*"}, QDir::Files | QDir::Hidden, QDir::Name);
    }
private slots:
    void rejectedAccessKeyIsNeitherSavedNorEchoed() {
        QTemporaryDir dir;
        putgd::SettingsService service(dir.filePath(QStringLiteral("config.json")));
        auto doc = putgd::SettingsService::defaults();
        doc[QStringLiteral("accessKey")] = QStringLiteral("synthetic-secret");
        auto result = service.save(doc, QString{});
        QCOMPARE(result.error.code, QStringLiteral("config_invalid"));
        QVERIFY(!result.error.message.contains(QStringLiteral("synthetic-secret")));
        QVERIFY(!QFile::exists(service.path()));
    }
    void invalidRedactionTermStaysPrivate() {
        const QString secret = QStringLiteral("Synthetic-Hostname-Not-Real");
        auto document = putgd::Settings::defaults();
        auto preferences = document["preferences"].toObject();
        preferences["quickRedactTerms"] = QJsonArray{"fine", secret + "\nsecond line"};
        document["preferences"] = preferences;
        const auto error = putgd::Settings::validate(document);
        QCOMPARE(error.code, QStringLiteral("config_invalid"));
        QVERIFY(!error.message.contains(secret));
        QVERIFY(!QJsonDocument(error.details).toJson().contains(secret.toUtf8()));
    }
    void shortenerCannotReceiveAccessLinksOrReuseAKeyOnAnotherServer() {
        using namespace putgd;
        const auto validator = [](auto, auto) { return Error{}; };
        auto doc = Settings::developmentTemplate();
        auto profile = doc["profiles"].toArray().first().toObject();
        profile["shortener"] = "team";
        QJsonObject def{{"id", "team"}, {"label", "Team"}, {"service", "shlink"}, {"baseUrl", "https://short.example"}};
        doc["profiles"] = QJsonArray{profile};
        doc["shorteners"] = QJsonArray{def};
        QVERIFY(!Settings::validate(doc, validator));
        QCOMPARE(shorteners::service("kutt")->base, QString("https://kutt.to"));
        auto clipboard = doc;
        clipboard["clipboardShortener"] = "team";
        QVERIFY(!Settings::validate(clipboard, validator));
        for (const auto value : QJsonArray{"missing", true}) {
            clipboard["clipboardShortener"] = value;
            QCOMPARE(Settings::validate(clipboard, validator).details["path"].toString(), QString("/clipboardShortener"));
        }
        clipboard["clipboardShortener"] = QJsonValue::Null;
        QVERIFY(!Settings::validate(clipboard, validator));
        auto actions = clipboard["actions"].toObject();
        actions["shorten"] = QJsonObject{{"shortcut", ""}, {"destination", "upload"}};
        clipboard["actions"] = actions;
        QVERIFY(Settings::validate(clipboard, validator));
        auto retired = def;
        retired["service"] = "kutt";
        for (const auto host : {"https://kutt.it", "https://API.KUTT.IT.:443/root"}) {
            retired["baseUrl"] = host;
            doc["shorteners"] = QJsonArray{retired};
            QVERIFY(Settings::validate(doc, validator).message.contains("https://kutt.to"));
            QVERIFY(!shorteners::valid(retired));
        }
        doc["shorteners"] = QJsonArray{def};
        auto settings = profile["settings"].toObject();
        for (const auto mode : {"presigned", "authorized", "signed"}) {
            settings["linkMode"] = mode;
            profile["settings"] = settings;
            doc["profiles"] = QJsonArray{profile};
            QCOMPARE(Settings::validate(doc, validator).details["path"].toString(), QString("/profiles/shortener"));
        }
        const auto ref = shorteners::reference(def);
        def["label"] = "New label";
        QCOMPARE(shorteners::reference(def), ref);
        def["baseUrl"] = "https://other.example";
        QVERIFY(shorteners::reference(def) != ref);
        def["token"] = "synthetic";
        QVERIFY(!shorteners::valid(def));
    }
 // #1759: deletion goes through the destination this picks; a wrong match deletes from the wrong place.
 void receiptsFindTheirCurrentDestination(){
  const QJsonObject s3{{"providerId","s3"},{"profileId","old"},{"settings",QJsonObject{{"endpoint","https://S3.example.com/"},{"addressing","path"},{"bucket","shots"}}}};
  const QJsonObject same{{"id","old"},{"provider","s3"},{"settings",QJsonObject{{"endpoint","https://elsewhere.example.com"},{"bucket","other"}}}};
  const QJsonObject readded{{"id","new"},{"provider","s3"},{"settings",QJsonObject{{"endpoint","https://s3.example.com"},{"addressing","path"},{"bucket","shots"}}}};
  const QJsonObject otherBucket{{"id","b"},{"provider","s3"},{"settings",QJsonObject{{"endpoint","https://s3.example.com"},{"addressing","path"},{"bucket","shots2"}}}};
  const QJsonObject otherService{{"id","r"},{"provider","backblaze-b2"},{"settings",QJsonObject{{"bucket","shots"}}}};
  QCOMPARE(putgd::Settings::profileForDestination(s3,{same,readded})["id"].toString(),QString("old"));
  QCOMPARE(putgd::Settings::profileForDestination(s3,{otherBucket,readded})["id"].toString(),QString("new"));
  QVERIFY(putgd::Settings::profileForDestination(s3,{otherBucket,otherService}).isEmpty());
  QVERIFY(putgd::Settings::profileForDestination(s3,{}).isEmpty());
  // #1778: addressing picks the host S3 requests go to, and an IPv6 literal keeps its brackets.
  QVERIFY(putgd::Settings::profileForDestination(s3,{QJsonObject{{"id","v"},{"provider","s3"},{"settings",QJsonObject{{"endpoint","https://s3.example.com"},{"addressing","virtual"},{"bucket","shots"}}}}}).isEmpty());
  const QJsonObject r2{{"providerId","s3"},{"profileId","gone"},{"settings",QJsonObject{{"endpoint","https://acct.r2.cloudflarestorage.com"},{"addressing","path"},{"bucket","shots"}}}};
  QCOMPARE(putgd::Settings::profileForDestination(r2,{QJsonObject{{"id","a"},{"provider","s3"},{"settings",QJsonObject{{"endpoint","https://acct.r2.cloudflarestorage.com"},{"addressing","auto"},{"bucket","shots"}}}}})["id"].toString(),QString("a"));
  const QJsonObject aws{{"providerId","s3"},{"profileId","gone"},{"settings",QJsonObject{{"endpoint","https://s3.us-east-2.amazonaws.com"},{"addressing","path"},{"bucket","shots"}}}};
  QVERIFY(putgd::Settings::profileForDestination(aws,{QJsonObject{{"id","c"},{"provider","s3"},{"settings",QJsonObject{{"endpoint","https://s3.us-east-2.amazonaws.com"},{"addressing","auto"},{"bucket","shots"}}}}}).isEmpty());
  const QJsonObject ipv6{{"providerId","backblaze-b2"},{"profileId","gone"},{"settings",QJsonObject{{"apiUrl","https://[2001:db8::1]:443"},{"bucket","shots"}}}};
  QVERIFY(putgd::Settings::profileForDestination(ipv6,{QJsonObject{{"id","u"},{"provider","backblaze-b2"},{"settings",QJsonObject{{"apiUrl","https://[2001:db8::1:443]"},{"bucket","shots"}}}}}).isEmpty());
  QCOMPARE(putgd::Settings::profileForDestination(ipv6,{QJsonObject{{"id","t"},{"provider","backblaze-b2"},{"settings",QJsonObject{{"apiUrl","https://[2001:DB8::1]:443/"},{"bucket","shots"}}}}})["id"].toString(),QString("t"));
  // A path compares exactly (a key must never go to another tenant's path); a custom uploader never moves.
  const QJsonObject b2{{"providerId","backblaze-b2"},{"profileId","gone"},{"settings",QJsonObject{{"apiUrl","https://API.example.com/Tenant-A"},{"bucket","shots"}}}};
  QVERIFY(putgd::Settings::profileForDestination(b2,{QJsonObject{{"id","x"},{"provider","backblaze-b2"},{"settings",QJsonObject{{"apiUrl","https://api.example.com/tenant-a"},{"bucket","shots"}}}}}).isEmpty());
  QCOMPARE(putgd::Settings::profileForDestination(b2,{QJsonObject{{"id","y"},{"provider","backblaze-b2"},{"settings",QJsonObject{{"apiUrl","https://api.example.com/Tenant-A/"},{"bucket","shots"}}}}})["id"].toString(),QString("y"));
  const QJsonObject nested{{"providerId","backblaze-b2"},{"profileId","gone"},{"settings",QJsonObject{{"apiUrl","https://api.example.com/tenant/a"},{"bucket","shots"}}}};
  QVERIFY(putgd::Settings::profileForDestination(nested,{QJsonObject{{"id","w"},{"provider","backblaze-b2"},{"settings",QJsonObject{{"apiUrl","https://api.example.com/tenant%2Fa"},{"bucket","shots"}}}}}).isEmpty());
  const QJsonObject http{{"providerId","custom-http"},{"profileId","gone"},{"settings",QJsonObject{{"requestUrl","https://up.example.com/upload"}}}};
  QVERIFY(putgd::Settings::profileForDestination(http,{QJsonObject{{"id","z"},{"provider","custom-http"},{"settings",QJsonObject{{"requestUrl","https://up.example.com/upload"}}}}}).isEmpty());
 }
    void legacyLayoutIsRetiredOnNextSave() {
        QTemporaryDir dir;
        const auto path=dir.filePath("config.json");
        auto doc=putgd::Settings::defaults();
        auto preferences=doc["preferences"].toObject();
        preferences["mainCaptureAction"]="scroll";
        doc["preferences"]=preferences;
        for (bool choice:{true,false}) {
            auto legacy=doc;
            auto old=preferences;
            old["silverUi"]=choice;
            legacy["preferences"]=old;
            const auto bytes=QJsonDocument(legacy).toJson();
            replace(path,bytes);
            putgd::SettingsService service(path);
            QCOMPARE(service.document(),doc);
            QCOMPARE(read(path),bytes);
            QVERIFY(!service.patch({{"preferences",QJsonObject{{"silverUi",choice}}}},service.revision()));
            QVERIFY(service.patch({{"preferences",QJsonObject{{"captureDelaySeconds",5}}}},service.revision()));
            auto expected=doc;
            auto saved=preferences;
            saved["captureDelaySeconds"]=5;
            expected["preferences"]=saved;
            QCOMPARE(QJsonDocument::fromJson(read(path)).object(),putgd::Settings::withoutUnsetKeys(expected));
            QCOMPARE(putgd::SettingsService(path).document(),expected);
        }
        for(const auto& bad:{QJsonValue(1),QJsonValue("true"),QJsonValue(QJsonValue::Null)}){
            preferences["silverUi"]=bad;
            doc["preferences"]=preferences;
            replace(path,QJsonDocument(doc).toJson());
            putgd::SettingsService service(path);
            QVERIFY(service.revision().isEmpty());
        }
    }
    void captureDefaultFollowsFutureChangesWithoutChangingExplicitExceptions() {
        auto doc=putgd::Settings::developmentTemplate();
        doc["captureDefaults"]=QJsonObject{{"destination","upload"},{"profileId","development-s3"},{"publicationMode","private"}};
        auto actions=doc["actions"].toObject();
        for(const auto& name:putgd::Settings::actionNames()){auto action=actions[name].toObject();action["destination"]="default";action["profileId"]=QJsonValue::Null;actions[name]=action;}
        auto clipboard=actions["clipboard"].toObject();clipboard["destination"]="local";actions["clipboard"]=clipboard;doc["actions"]=actions;
        auto validator=[](const QString&,const QJsonObject&){return putgd::Error{};};
        QVERIFY(!putgd::Settings::validate(doc,validator));const auto accepted=putgd::Settings::fromValidated(doc);
        QCOMPARE(accepted.actions["region"].profileId,QString("development-s3"));QCOMPARE(accepted.actions["region"].publicationMode,QString("private"));
        doc["captureDefaults"]=QJsonObject{{"destination","local"},{"profileId",QJsonValue::Null},{"publicationMode","default"}};
        QVERIFY(!putgd::Settings::validate(doc,validator));const auto changed=putgd::Settings::fromValidated(doc);
        for(const auto& name:putgd::Settings::actionNames())QCOMPARE(changed.actions[name].destination,QString("local"));
        QCOMPARE(accepted.actions["region"].destination,QString("upload"));QCOMPARE(changed.document["actions"].toObject()["clipboard"].toObject()["destination"].toString(),QString("local"));
        doc.remove("captureDefaults");QVERIFY(putgd::Settings::validate(doc,validator));
    }

    void existingConfigWithTheFormerDefaultLoadsAsAuto() {
        QTemporaryDir directory;
        const auto path = directory.filePath("config.json");
        auto legacy = putgd::Settings::defaults();
        auto limits = legacy["limits"].toObject();
        for (const auto& key : putgd::Settings::artifactByteLimitKeys()) limits[key] = 2147483648.0;
        legacy["limits"] = limits;
        replace(path, QJsonDocument(legacy).toJson());
        putgd::SettingsService service(path);
        QVERIFY(!service.reload().error);
        for (const auto& key : putgd::Settings::artifactByteLimitKeys()) QCOMPARE(service.document()["limits"].toObject()[key], QJsonValue("auto"));
        // The next save writes the migrated value.
        QVERIFY(!service.patch({{"retention", QJsonObject{{"recentActivityLimit", 50}}}}, service.metadata()["observedRevision"].toString()).error);
        const auto saved = QJsonDocument::fromJson(read(path)).object();
        QCOMPARE(saved["limits"].toObject()["maxFileBytes"], QJsonValue("auto"));
    }
    // #1804: off with card, key and list until chosen; only the seven Quick redact names, each once.
    void sensitiveTextCheckIsOffByDefaultAndTakesOnlyKnownKinds() {
        const auto defaults = putgd::Settings::fromValidated(putgd::SettingsService::defaults());
        QVERIFY(!defaults.sensitiveTextCheck);
        QCOMPARE(defaults.sensitiveTextCategories, (QStringList{"card", "key", "list"}));
        const auto with = [](const QJsonValue& check) {auto doc = putgd::SettingsService::defaults();auto preferences = doc["preferences"].toObject();preferences["sensitiveTextCheck"] = check;doc["preferences"] = preferences;return doc;};
        const auto document = with(QJsonObject{{"enabled", true}, {"categories", QJsonArray{"key", "email"}}});
        const auto refused = putgd::Settings::validate(document);
        QVERIFY2(!refused, qPrintable(refused.message));
        const auto chosen = putgd::Settings::fromValidated(document);
        QVERIFY(chosen.sensitiveTextCheck);QCOMPARE(chosen.sensitiveTextCategories, (QStringList{"email", "key"}));
        for (const auto& wrong : {QJsonValue(true), QJsonValue(QJsonObject{{"enabled", true}}), QJsonValue(QJsonObject{{"enabled", true}, {"categories", QJsonArray{}}}),
                                  QJsonValue(QJsonObject{{"enabled", true}, {"categories", QJsonArray{"card", "card"}}}), QJsonValue(QJsonObject{{"enabled", true}, {"categories", QJsonArray{"password"}}}),
                                  QJsonValue(QJsonObject{{"enabled", "yes"}, {"categories", QJsonArray{"card"}}})})
            QVERIFY(bool(putgd::Settings::validate(with(wrong))));
    }
    // #1820: each kind is off, warn or redact; #1804's categories list carries forward with its kinds on warn.
    void sensitiveTextKindsAreOffWarnOrRedactAndTheOldListMeansWarn() {
        const auto with = [](const QJsonValue& check) {auto doc = putgd::SettingsService::defaults();auto preferences = doc["preferences"].toObject();preferences["sensitiveTextCheck"] = check;doc["preferences"] = preferences;return doc;};
        const auto legacy = putgd::Settings::fromValidated(with(QJsonObject{{"enabled", true}, {"categories", QJsonArray{"key", "email"}}}));
        QCOMPARE(legacy.sensitiveTextCategories, (QStringList{"email", "key"}));QVERIFY(legacy.sensitiveTextCover.isEmpty());
        const auto kinds = with(QJsonObject{{"enabled", true}, {"kinds", QJsonObject{{"card", "redact"}, {"key", "warn"}, {"list", "off"}, {"email", "redact"}}}});
        const auto refused = putgd::Settings::validate(kinds);QVERIFY2(!refused, qPrintable(refused.message));
        const auto chosen = putgd::Settings::fromValidated(kinds);
        QCOMPARE(chosen.sensitiveTextCategories, (QStringList{"email", "card", "key"}));QCOMPARE(chosen.sensitiveTextCover, (QStringList{"email", "card"}));
        // A kind kinds doesn't name follows the older list beside it (a patch of one kind keeps the rest).
        const auto patched = putgd::Settings::fromValidated(with(QJsonObject{{"enabled", true}, {"categories", QJsonArray{"key", "phone"}}, {"kinds", QJsonObject{{"card", "redact"}}}}));
        QCOMPARE(patched.sensitiveTextCategories, (QStringList{"phone", "card", "key"}));QCOMPARE(patched.sensitiveTextCover, (QStringList{"card"}));
        // Every kind off is allowed: nothing is checked.
        QVERIFY(!putgd::Settings::validate(with(QJsonObject{{"enabled", true}, {"kinds", QJsonObject{{"card", "off"}, {"key", "off"}, {"list", "off"}}}})));
        for (const auto& wrong : {QJsonValue(QJsonObject{{"enabled", true}, {"kinds", QJsonObject{{"card", "hide"}}}}), QJsonValue(QJsonObject{{"enabled", true}, {"kinds", QJsonObject{{"password", "warn"}}}}),
                                  QJsonValue(QJsonObject{{"enabled", true}, {"kinds", QJsonArray{"card"}}}), QJsonValue(QJsonObject{{"enabled", true}, {"kinds", QJsonObject{}}, {"extra", 1}})})
            QVERIFY(bool(putgd::Settings::validate(with(wrong))));
    }
    void quickRedactListsAreStoredTrimmedAndOnceWhoeverSendsThem() {
        QTemporaryDir dir;
        const auto path = dir.filePath("config.json");
        putgd::SettingsService service(path);
        QVERIFY(service.save(putgd::SettingsService::defaults(), QString{}));
        const auto patched = service.patch({{"preferences", QJsonObject{{"quickRedactTerms", QJsonArray{"  Project Aurora ", "Project Aurora", "project aurora", "projectalpha", "ProjectAlpha", "d69", "d69 ", "acme"}},
                                                                        {"quickRedactPatterns", QJsonArray{"\\bJIRA-\\d+\\b", "\\bJIRA-\\d+\\b", " \\bJIRA-\\d+\\b"}}}}},
                                          service.metadata()["observedRevision"].toString());
        QVERIFY2(!patched.error, qPrintable(patched.error.message));
        const auto saved = QJsonDocument::fromJson(read(path)).object()["preferences"].toObject();
        // Only exact repeats go: entries that differ in case can match differently (ProjectAlpha also reads as Project Alpha).
        QCOMPARE(saved["quickRedactTerms"].toArray(), (QJsonArray{"Project Aurora", "project aurora", "projectalpha", "ProjectAlpha", "d69", "acme"}));
        // A pattern's spaces are part of it, so only exact repeats go.
        QCOMPARE(saved["quickRedactPatterns"].toArray(), (QJsonArray{"\\bJIRA-\\d+\\b", " \\bJIRA-\\d+\\b"}));
        QCOMPARE(service.snapshot().quickRedactTerms, (QStringList{"Project Aurora", "project aurora", "projectalpha", "ProjectAlpha", "d69", "acme"}));
    }
    void filenameTemplatesAreOptionalAndLegacyChoicesRemainUnchanged() {
        auto document = putgd::Settings::defaults();
        QCOMPARE(document["naming"].toObject()["mode"].toString(), QString("original"));
        const QJsonObject legacyNaming{{"mode", "generated"}, {"collisionPolicy", "skip"}};
        document["naming"] = legacyNaming;
        QVERIFY(!putgd::Settings::validate(document));
        QCOMPARE(putgd::Settings::fromValidated(document).document["naming"].toObject(), legacyNaming);
        QCOMPARE(putgd::Settings::fromValidated(document).captureTemplate,QString("Screen-Capture-{yyyy}-{MM}-{dd}-{HH}-{mm}-{ss}.{ext}"));
        QCOMPARE(putgd::Settings::fromValidated(document).fileTemplate,QString("{name}.{ext}"));
        auto naming = legacyNaming;
        naming["mode"] = "template";
        naming["fileTemplate"] = "{name}-{yyyy}-{MM}-{dd}-{HH}-{mm}-{ss}-{uuid}.{ext}";
        naming["captureTemplate"] = "Screen-Capture-{yyyy}-{MM}-{dd}-{HH}-{mm}-{ss}.{ext}";
        naming["imageTemplate"] = "Image-{uuid}.{ext}";
        naming["textTemplate"] = "Text-{uuid}.{ext}";
        document["naming"] = naming;
        QVERIFY(!putgd::Settings::validate(document));
        QCOMPARE(putgd::Settings::fromValidated(document).document["naming"].toObject(), naming);
        for (const auto& value : QStringList{"{unknown}.png", "{yyyy.png", "../{name}.{ext}", "{name}/x", "{name}\\x", "", ".", ".."}) {
            naming["captureTemplate"] = value;
            document["naming"] = naming;
            QCOMPARE(putgd::Settings::validate(document).code, QString("config_invalid"));
        }
    }
    void asynchronousWritesAndTemplateRemainExplicit() {
        QTemporaryDir dir;putgd::SettingsService service(dir.filePath("config.json"));
        const auto templ=putgd::Settings::developmentTemplate();QVERIFY(!templ["profiles"].toArray().isEmpty());QVERIFY(service.document()["profiles"].toArray().isEmpty());
        bool saved=false;service.saveAsync(putgd::Settings::defaults(),{},[&](putgd::Result result){QVERIFY(result);saved=true;});PUTGD_TRY_VERIFY(saved);const auto revision=service.revision();QVERIFY(!revision.isEmpty());
        bool patched=false;service.patchAsync({{"preferences",QJsonObject{{"notifications",false}}}},revision,[&](putgd::Result result){QVERIFY(result);patched=true;});PUTGD_TRY_VERIFY(patched);QVERIFY(!service.snapshot().notifications);
        bool conflict=false;service.patchAsync({},revision,[&](putgd::Result result){QCOMPARE(result.error.code,QString("config_conflict"));conflict=true;});PUTGD_TRY_VERIFY(conflict);QVERIFY(!service.snapshot().notifications);
        bool rejected=false;service.saveAsync(templ,service.revision(),[&](putgd::Result result){QCOMPARE(result.error.code,QString("config_invalid"));rejected=true;});PUTGD_TRY_VERIFY(rejected);QVERIFY(service.document()["profiles"].toArray().isEmpty());
    }
    void freshStartupDoesNotSelectDevelopmentDestination() {
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("config.json"));
        putgd::SettingsService service(path);
        QVERIFY(service.revision().isEmpty());
        QVERIFY(!QFile::exists(path));
        QVERIFY(service.document()[QStringLiteral("profiles")].toArray().isEmpty());
        QVERIFY(service.document()[QStringLiteral("actions")].toObject()[QStringLiteral("region")]
                    .toObject()[QStringLiteral("profileId")].isNull());
    }
    void atomicSaveAndConflict() {
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("config.json"));
        putgd::SettingsService service(path);
        auto doc = putgd::SettingsService::defaults();
        QVERIFY(service.save(doc, QString{}));
        const auto first = service.revision();
        QVERIFY(!first.isEmpty());
        auto preferences = doc[QStringLiteral("preferences")].toObject();
        preferences[QStringLiteral("notifications")] = false;
        doc[QStringLiteral("preferences")] = preferences;
        QVERIFY(service.save(doc, first));
        QVERIFY(service.revision() != first);
        const auto bytes = read(path);
        const auto result = service.save(putgd::SettingsService::defaults(), first);
        QCOMPARE(result.error.code, QStringLiteral("config_conflict"));
        QCOMPARE(read(path), bytes);
#ifdef Q_OS_UNIX
        const auto permissions = QFile::permissions(path);
        QVERIFY(!(permissions & (QFile::ReadGroup | QFile::WriteGroup | QFile::ReadOther | QFile::WriteOther)));
#endif
    }
    void invalidEditRetainsAcceptedSettingsAndBadFile() {
        QTemporaryDir dir;
        const auto path = dir.filePath(QStringLiteral("config.json"));
        putgd::SettingsService service(path);
        QVERIFY(service.save(putgd::SettingsService::defaults(), QString{}));
        const auto revision = service.revision();
        const auto accepted = service.document();
        const QByteArray invalid("{broken");
        replace(path, invalid);
        QVERIFY(!service.reload());
        QCOMPARE(service.revision(), revision);
        QCOMPARE(service.document(), accepted);
        QCOMPARE(read(path), invalid);
        QVERIFY(!service.metadata()[QStringLiteral("validation")].toObject()[QStringLiteral("ok")].toBool());
    }
    // #2803: a save that replaces a file put.gd can't load keeps that file's exact bytes first.
    void anUnreadableFileIsKeptBeforeASaveReplacesIt_data() {
        QTest::addColumn<QByteArray>("bytes");
        QTest::newRow("broken JSON") << QByteArray("{\"profiles\": [\"mine\"");
        auto newer = putgd::SettingsService::defaults();
        auto actions = newer["actions"].toObject();
        actions["fromanewerversion"] = QJsonObject{{"shortcut", ""}};
        newer["actions"] = actions;
        QTest::newRow("newer version") << QJsonDocument(newer).toJson();
        auto invalid = putgd::SettingsService::defaults();
        auto retention = invalid["retention"].toObject();
        retention["recentActivityLimit"] = "many";
        invalid["retention"] = retention;
        QTest::newRow("failed validation") << QJsonDocument(invalid).toJson();
    }
    void anUnreadableFileIsKeptBeforeASaveReplacesIt() {
        QFETCH(QByteArray, bytes);
        QTemporaryDir dir;
        const auto path = dir.filePath("config.json");
        replace(path, bytes);
        QVERIFY(QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup | QFile::ReadOther));
        putgd::SettingsService service(path);
        const auto observed = [&] { return service.metadata()["observedRevision"].toString(); };
        const QJsonObject change{{"preferences", QJsonObject{{"notifications", false}}}};
        // A refused save copies nothing.
        QCOMPARE(service.patch(change, "stale").error.code, QString("config_conflict"));
        QVERIFY(unreadableCopies(dir.path()).isEmpty());
        QVERIFY(service.patch(change, observed()));
        QVERIFY(!service.snapshot().notifications);
        QVERIFY(service.metadata()["validation"].toObject()["ok"].toBool());
        const auto copies = unreadableCopies(dir.path());
        QCOMPARE(copies.size(), 1);
        const auto copy = dir.filePath(copies.first());
        QCOMPARE(read(copy), bytes);
        QVERIFY(!(QFile::permissions(copy) & (QFile::ReadGroup | QFile::WriteGroup | QFile::ReadOther | QFile::WriteOther)));
        QCOMPARE(service.metadata()["unreadableCopy"].toString(), copy);
        // A readable file is replaced without a copy, and the same unreadable one isn't copied twice.
        QVERIFY(service.patch({{"preferences", QJsonObject{{"notifications", true}}}}, service.revision()));
        replace(path, bytes);
        QVERIFY(!service.reload());
        QVERIFY(service.patch(change, observed()));
        QCOMPARE(unreadableCopies(dir.path()), copies);
    }
    void onlyTheNewestUnreadableCopiesStay() {
        QTemporaryDir dir;
        const auto path = dir.filePath("config.json");
        // Names of the user's own are never counted or removed.
        const QStringList own{"config.unreadable-2026-12-20.json", "config.unreadable-20261220-120000-000-keep.json"};
        for (const auto& name : own) replace(dir.filePath(name), "mine");
        putgd::SettingsService service(path);
        const auto saveOver = [&](int i) {
            replace(path, "{broken " + QByteArray::number(i));
            service.reload();
            return service.save(putgd::SettingsService::defaults(), service.metadata()["observedRevision"].toString()).error;
        };
        const auto kept = [&] {
            QList<QByteArray> result;
            for (const auto& name : unreadableCopies(dir.path())) if (!own.contains(name)) result.append(read(dir.filePath(name)));
            return result;
        };
        for (int i = 0; i < 7; ++i) QVERIFY(!saveOver(i));
        QCOMPARE(kept(), (QList<QByteArray>{"{broken 2", "{broken 3", "{broken 4", "{broken 5", "{broken 6"}));
        // A copy used again is the newest one, so the next save removes another; also when the
        // clock went back since the others were made.
        const auto later = QDateTime::currentDateTimeUtc().addDays(1);
        for (const auto& name : unreadableCopies(dir.path())) {
            QFile copy(dir.filePath(name));
            QVERIFY(copy.open(QIODevice::ReadOnly) && copy.setFileTime(later, QFileDevice::FileModificationTime));
        }
        QVERIFY(!saveOver(2));
        QVERIFY(!saveOver(7));
        QCOMPARE(kept(), (QList<QByteArray>{"{broken 2", "{broken 4", "{broken 5", "{broken 6", "{broken 7"}));
#ifdef Q_OS_UNIX
        // A save that fails after the copy removes none: the copy fits under the limit, the settings don't.
        {
            FileSizeLimit limit(1024);
            QVERIFY(limit.set);
            QCOMPARE(saveOver(8).code, QString("config_unwritable"));
        }
        QCOMPARE(read(path), QByteArray("{broken 8"));
        QCOMPARE(kept().size(), 6);
#endif
        for (const auto& name : own) QCOMPARE(read(dir.filePath(name)), QByteArray("mine"));
    }
#ifdef Q_OS_UNIX
    // Qt 6.4 buffers a small write and forgets when it fails on commit; a large one skips the buffer.
    void aFailedCopyLeavesTheUnreadableFile_data() {
        QTest::addColumn<int>("size");
        QTest::newRow("buffered") << 8 * 1024;
        QTest::newRow("unbuffered") << 512 * 1024;
    }
    void aFailedCopyLeavesTheUnreadableFile() {
        QFETCH(int, size);
        QTemporaryDir dir;
        const auto path = dir.filePath("config.json");
        const auto bytes = "{broken" + QByteArray(size, ' ');
        replace(path, bytes);
        putgd::SettingsService service(path);
        {
            FileSizeLimit limit(size / 2);
            QVERIFY(limit.set);
            QCOMPARE(service.save(putgd::SettingsService::defaults(), service.metadata()["observedRevision"].toString()).error.code, QString("config_copy_failed"));
        }
        QCOMPARE(read(path), bytes);
        QVERIFY(unreadableCopies(dir.path()).isEmpty());
        QVERIFY(!service.metadata().contains("unreadableCopy"));
    }
#endif
    // #2803: 26.1216.8716 refuses a file with a key it doesn't know. These are the names it knows;
    // never add to them. Someone who never set a link shortener keeps a file it can load.
    void aFileWithoutShortenersLoadsIn8716() {
        const QStringList root{"actions", "archive", "captureDefaults", "limits", "naming", "preferences", "profiles", "retention", "schemaVersion"};
        const QStringList actions{"album", "albumimages", "clipboard", "copyimage", "desktop", "edit", "monitor", "record", "region",
            "regionencrypted", "repeat", "scroll", "scrolledit", "text", "uploadencrypted", "uploadfiles", "window"};
        QTemporaryDir dir;
        putgd::SettingsService service(dir.filePath("config.json"));
        auto doc = putgd::SettingsService::defaults();
        QVERIFY(doc["actions"].toObject().contains("shorten"));
        doc["shorteners"] = QJsonArray{};
        doc["clipboardShortener"] = QJsonValue::Null;
        // A file 26.1220.8990 already wrote with them still loads.
        replace(service.path(), QJsonDocument(doc).toJson());
        QVERIFY(service.reload());
        const auto accepted = service.document();
        QVERIFY(service.patch({{"preferences", QJsonObject{{"updates", QJsonObject{{"channel", "stable"}}}}}}, service.revision()));
        const auto saved = QJsonDocument::fromJson(read(service.path())).object();
        for (const auto& key : saved.keys()) QVERIFY2(root.contains(key), qPrintable(key));
        for (const auto& key : saved["actions"].toObject().keys()) QVERIFY2(actions.contains(key), qPrintable(key));
        // Nothing the user sees changed: every action is still there, unassigned.
        QCOMPARE(service.document()["actions"], accepted["actions"]);
        for (const auto& name : putgd::Settings::shortcutOrder()) QVERIFY2(service.snapshot().actions.contains(name), qPrintable(name));
        // Every cleared hotkey stays cleared, also for an action whose default has one.
        QJsonObject cleared;
        for (const auto& name : putgd::Settings::shortcutOrder()) cleared[name] = QJsonObject{{"shortcut", ""}};
        QVERIFY(service.patch({{"actions", cleared}}, service.revision()));
        const auto reopened = putgd::SettingsService(service.path()).snapshot().actions;
        for (const auto& name : putgd::Settings::shortcutOrder()) QVERIFY2(reopened[name].shortcut.isEmpty(), qPrintable(name));
        // A hotkey the user sets is written, and clearing it removes the action again.
        const auto shorten = [&](const char* key) { return service.patch({{"actions", QJsonObject{{"shorten", QJsonObject{{"shortcut", key}}}}}}, service.revision()); };
        const auto written = [&] { return QJsonDocument::fromJson(read(service.path())).object()["actions"].toObject().contains("shorten"); };
        QVERIFY(shorten("Ctrl+Alt+S"));
        QVERIFY(written());
        QCOMPARE(service.snapshot().actions["shorten"].shortcut, QString("Ctrl+Alt+S"));
        QVERIFY(shorten(""));
        QVERIFY(!written());
    }
    void lockContentionDoesNotOverwrite() {
        QTemporaryDir dir;
        const auto path = dir.filePath("config.json");
        putgd::SettingsService service(path);
        QVERIFY(service.save(putgd::SettingsService::defaults(), QString{}));
        const auto bytes = read(path);
        QLockFile lock(path + ".lock");
        QVERIFY(lock.tryLock());
        QCOMPARE(service.save(putgd::SettingsService::defaults(), service.revision()).error.code, QStringLiteral("config_busy"));
        QCOMPARE(read(path), bytes);
    }
    void missingAndOversizedFilesPreserveAcceptedState() {
        QTemporaryDir dir;
        const auto path = dir.filePath("config.json");
        putgd::SettingsService service(path);
        QVERIFY(service.save(putgd::SettingsService::defaults(), QString{}));
        const auto revision = service.revision();
        const auto accepted = service.document();
        QVERIFY(QFile::remove(path));
        QCOMPARE(service.reload().error.code, QStringLiteral("config_missing"));
        QCOMPARE(service.revision(), revision);
        QCOMPARE(service.document(), accepted);
        const QByteArray excessive(1024 * 1024 + 1, ' ');
        replace(path, excessive);
        QCOMPARE(service.reload().error.code, QStringLiteral("config_too_large"));
        QCOMPARE(service.document(), accepted);
        QCOMPARE(read(path), excessive);
    }
#ifdef Q_OS_UNIX
    void unwritableParentIsReportedWithoutChangingFile() {
        QTemporaryDir dir;
        const auto path = dir.filePath("config.json");
        putgd::SettingsService service(path);
        QVERIFY(service.save(putgd::SettingsService::defaults(), QString{}));
        const auto bytes = read(path);
        const auto originalPermissions = QFile::permissions(dir.path());
        QVERIFY(QFile::setPermissions(dir.path(), QFile::ReadOwner | QFile::ExeOwner));
        const auto result = service.save(putgd::SettingsService::defaults(), service.revision());
        const auto unchanged = read(path);
        QVERIFY(QFile::setPermissions(dir.path(), originalPermissions));
        QCOMPARE(result.error.code, QStringLiteral("config_unwritable"));
        QCOMPARE(unchanged, bytes);
    }
#endif
    void recordingProjectionFollowsRegionExceptionsAndPreservesTheDocument() {
        auto document = putgd::Settings::developmentTemplate();
        document["captureDefaults"] = QJsonObject{{"destination", "upload"}, {"profileId", "development-s3"}, {"publicationMode", "share"}};
        auto actions = document["actions"].toObject();
        auto region = actions["region"].toObject();
        region["destination"] = "local"; region["profileId"] = QJsonValue::Null; region["publicationMode"] = "private";
        actions["region"] = region; actions["record"] = QJsonObject{{"shortcut", "Ctrl+Shift+9"}};
        document["actions"] = actions;
        const auto original = document;
        auto effective = putgd::Settings::effectiveAction(document, "record");
        QCOMPARE(effective["destination"].toString(), QString("local"));
        QCOMPARE(effective["publicationMode"].toString(), QString("private"));
        QCOMPARE(effective["shortcut"].toString(), QString("Ctrl+Shift+9"));
        QCOMPARE(document, original);
        actions["record"] = QJsonObject{{"destination", "upload"}, {"profileId", "development-s3"}, {"publicationMode", "share"}, {"shortcut", "Ctrl+Shift+9"}};
        document["actions"] = actions;
        QVERIFY(!putgd::Settings::validate(document, [](const QString&, const QJsonObject&){ return putgd::Error{}; }));
        effective = putgd::Settings::effectiveAction(document, "record");
        QCOMPARE(effective, actions["record"].toObject());
        QCOMPARE(putgd::Settings::fromValidated(document).actions["region"].destination, QString("local"));
        QCOMPARE(putgd::Settings::fromValidated(document).actions["record"].destination, QString("upload"));
    }
    void absentRecordActionInheritsTheRegionRouteWithoutAShortcut() {
        auto document = putgd::Settings::defaults();
        auto actions = document["actions"].toObject();
        auto region = actions["region"].toObject();
        region["destination"] = "local";
        actions["region"] = region;
        actions.remove("edit");
        actions.remove("record");
        document["actions"] = actions;
        QVERIFY(!putgd::Settings::validate(document));
        const auto normalized = putgd::Settings::normalized(document);
        const auto edit = normalized["actions"].toObject()["edit"].toObject();
        QCOMPARE(edit["destination"].toString(), QStringLiteral("local"));
        QVERIFY(edit["shortcut"].toString().isEmpty());
        // Record stays a shortcut-only entry so it keeps following the region route.
        const auto record = normalized["actions"].toObject()["record"].toObject();
        QCOMPARE(record.keys(), QStringList{"shortcut"});
        QVERIFY(!putgd::Settings::validate(normalized));
        const auto settings = putgd::Settings::fromValidated(document);
        QCOMPARE(settings.actions.value("record").destination, QStringLiteral("local"));
        QVERIFY(settings.actions.value("record").shortcut.isEmpty());
        QVERIFY(putgd::Settings::invocableActionNames().contains(QStringLiteral("record")));
        // A document that binds the recording key keeps it; it never inherits the region key.
        auto bound = normalized;
        auto boundActions = bound["actions"].toObject();
        auto keyed = boundActions["record"].toObject();
        keyed["shortcut"] = "Ctrl+Shift+9";
        boundActions["record"] = keyed;
        bound["actions"] = boundActions;
        QVERIFY(!putgd::Settings::validate(bound));
        QCOMPARE(putgd::Settings::fromValidated(bound).actions.value("record").shortcut, QStringLiteral("Ctrl+Shift+9"));
        QCOMPARE(putgd::Settings::fromValidated(bound).actions.value("region").shortcut, QStringLiteral("Ctrl+Shift+1"));
    }
    // Capture monitor and Repeat last region (#1363) came after schema 1 shipped:
    // an older document's monitor captures go where its desktop captures go, and a
    // repeat where its region captures go, never to a default upload.
    void absentMonitorAndRepeatKeepTheirCapturesRoutes() {
        auto document = putgd::Settings::defaults();
        auto actions = document["actions"].toObject();
        auto desktop = actions["desktop"].toObject();
        desktop["destination"] = "local";
        actions["desktop"] = desktop;
        actions.remove("monitor");
        actions.remove("repeat");
        document["actions"] = actions;
        QVERIFY(!putgd::Settings::validate(document));
        const auto normalized = putgd::Settings::normalized(document);
        const auto monitor = normalized["actions"].toObject()["monitor"].toObject();
        QCOMPARE(monitor["destination"].toString(), QStringLiteral("local"));
        QVERIFY(monitor["shortcut"].toString().isEmpty());
        QCOMPARE(normalized["actions"].toObject()["repeat"].toObject().keys(), QStringList{"shortcut"});
        const auto settings = putgd::Settings::fromValidated(document);
        QCOMPARE(settings.actions.value("monitor").destination, QStringLiteral("local"));
        // Repeat always follows the region route and only its key is its own.
        QCOMPARE(settings.actions.value("repeat").destination, settings.actions.value("region").destination);
    }
    // A configuration written before Copy image existed (#2178) has no copyimage
    // action. It must still load, and the new entry takes a hotkey and nothing else.
    void configurationFromBeforeCopyImageStillLoads() {
        auto document = putgd::Settings::defaults();
        auto actions = document["actions"].toObject();
        actions.remove("copyimage");
        document["actions"] = actions;
        QVERIFY(!putgd::Settings::validate(document));
        const auto normalized = putgd::Settings::normalized(document);
        QCOMPARE(normalized["actions"].toObject()["copyimage"].toObject(), (QJsonObject{{"shortcut", QString{}}}));
        const auto settings = putgd::Settings::fromValidated(normalized);
        QVERIFY(settings.actions.contains("copyimage"));
        QVERIFY(settings.actions.value("copyimage").destination.isEmpty());
        auto routed = normalized;
        actions = routed["actions"].toObject();
        actions["copyimage"] = actions["region"];
        routed["actions"] = actions;
        QCOMPARE(putgd::Settings::validate(routed).details["path"].toString(), QStringLiteral("/actions/copyimage"));
    }
    // A configuration written before Copy text existed (#1428) has no text action
    // and no languages preference. It must still load, with its routes as they
    // were; a refusal here would stop the resident starting after an update.
    void configurationFromBeforeCopyTextStillLoads() {
        auto document = putgd::Settings::defaults();
        auto actions = document["actions"].toObject();
        actions.remove("text");
        document["actions"] = actions;
        QVERIFY(!document["preferences"].toObject().contains("textRecognitionLanguages"));
        QVERIFY(!putgd::Settings::validate(document));
        const auto normalized = putgd::Settings::normalized(document);
        QCOMPARE(normalized["actions"].toObject()["text"].toObject(), (QJsonObject{{"shortcut", QString{}}}));
        QVERIFY(!putgd::Settings::validate(normalized));
        const auto settings = putgd::Settings::fromValidated(document);
        QVERIFY(settings.actions.value("text").shortcut.isEmpty());
        QVERIFY(settings.actions.value("text").destination.isEmpty());
        QVERIFY(settings.textRecognitionLanguages.isEmpty());
        QCOMPARE(settings.actions.value("region").destination, putgd::Settings::fromValidated(putgd::Settings::defaults()).actions.value("region").destination);
        // What the new build writes is a hotkey and nothing else, and language identifiers only.
        auto routed = normalized;
        actions = routed["actions"].toObject();
        actions["text"] = actions["region"];
        routed["actions"] = actions;
        QCOMPARE(putgd::Settings::validate(routed).details["path"].toString(), QStringLiteral("/actions/text"));
        const auto withLanguages = [&](const QJsonValue& languages) {
            auto changed = normalized;
            auto preferences = changed["preferences"].toObject();
            preferences["textRecognitionLanguages"] = languages;
            changed["preferences"] = preferences;
            return changed;
        };
        QVERIFY(!putgd::Settings::validate(withLanguages(QJsonArray{"deu", "eng", "chi_sim"})));
        QCOMPARE(putgd::Settings::fromValidated(withLanguages(QJsonArray{"deu", "eng"})).textRecognitionLanguages, (QStringList{"deu", "eng"}));
        for (const auto& refused : {QJsonValue(QJsonArray{}), QJsonValue(QJsonArray{"eng", "eng"}), QJsonValue(QJsonArray{"../eng"}), QJsonValue(QJsonArray{"eng", "deu", "fra", "spa"}), QJsonValue("eng")})
            QCOMPARE(putgd::Settings::validate(withLanguages(refused)).details["path"].toString(), QStringLiteral("/preferences/textRecognitionLanguages"));
    }
    // #2183: a configuration from before Capture scrolling region & edit still loads; the new key follows the
    // edit route (a local-only edit route keeps it local) and takes nothing but a hotkey.
    void editScrollingRegionFollowsTheEditRoute() {
        auto document = putgd::Settings::defaults();
        auto actions = document["actions"].toObject();
        actions.remove("scrolledit");
        auto edit = actions["edit"].toObject();edit["destination"] = "local";actions["edit"] = edit;
        document["actions"] = actions;
        QVERIFY(!putgd::Settings::validate(document));
        const auto normalized = putgd::Settings::normalized(document);
        QCOMPARE(normalized["actions"].toObject()["scrolledit"].toObject(), (QJsonObject{{"shortcut", QString{}}}));
        auto keyed = normalized;actions = keyed["actions"].toObject();actions["scrolledit"] = QJsonObject{{"shortcut", "Ctrl+Alt+E"}};keyed["actions"] = actions;
        QVERIFY(!putgd::Settings::validate(keyed));
        const auto settings = putgd::Settings::fromValidated(keyed);
        QCOMPARE(settings.actions.value("scrolledit").destination, QStringLiteral("local"));
        QCOMPARE(settings.actions.value("scrolledit").shortcut, QStringLiteral("Ctrl+Alt+E"));
        QVERIFY(putgd::Settings::invocableActionNames().contains("scrolledit"));
        actions["scrolledit"] = actions["region"];keyed["actions"] = actions;
        QCOMPARE(putgd::Settings::validate(keyed).details["path"].toString(), QStringLiteral("/actions/scrolledit"));
    }
    // #1618: Quick redact's saved words and regular expressions are optional
    // arrays under preferences, absent by default.
    void quickRedactListDefaultsAndRoundTrip() {
        const auto defaults = putgd::Settings::defaults();
        QVERIFY(!defaults["preferences"].toObject().contains("quickRedactTerms"));
        QVERIFY(!defaults["preferences"].toObject().contains("quickRedactPatterns"));
        QVERIFY(!putgd::Settings::validate(defaults));
        const auto none = putgd::Settings::fromValidated(defaults);
        QVERIFY(none.quickRedactTerms.isEmpty());
        QVERIFY(none.quickRedactPatterns.isEmpty());
        auto document = defaults;
        auto preferences = document["preferences"].toObject();
        // Terms are trimmed and each exact repeat is dropped, in the order written; a different case is a different entry.
        preferences["quickRedactTerms"] = QJsonArray{"Project Aurora", "  acme.corp  ", "Project Aurora ", "PROJECT aurora", "d69"};
        preferences["quickRedactPatterns"] = QJsonArray{"\\bJIRA-\\d+\\b", "(?i)\\b[a-z0-9-]+\\.corp\\.example\\b"};
        document["preferences"] = preferences;
        QVERIFY(!putgd::Settings::validate(document));
        const auto settings = putgd::Settings::fromValidated(document);
        QCOMPARE(settings.quickRedactTerms, (QStringList{"Project Aurora", "acme.corp", "PROJECT aurora", "d69"}));
        QCOMPARE(settings.quickRedactPatterns, (QStringList{"\\bJIRA-\\d+\\b", "(?i)\\b[a-z0-9-]+\\.corp\\.example\\b"}));
        QVERIFY(!putgd::Settings::validate(putgd::Settings::normalized(document)));
    }
    // A pattern that does not compile or matches empty text is refused by its position.
    void quickRedactInvalidPatternsAreRefusedWithoutTheirText() {
        const QString secret = QStringLiteral("(Synthetic-Pattern-Not-Real");
        for (const auto& bad : {QString("("), QString("[a-"), secret, QString("a*"), QString("^"), QString("(?:)")}) {
            auto document = putgd::Settings::defaults();
            auto preferences = document["preferences"].toObject();
            preferences["quickRedactPatterns"] = QJsonArray{"\\bJIRA-\\d+\\b", bad};
            document["preferences"] = preferences;
            const auto error = putgd::Settings::validate(document);
            QVERIFY2(error, qPrintable(bad));
            QCOMPARE(error.details["path"].toString(), QStringLiteral("/preferences/quickRedactPatterns/1"));
            QVERIFY(!error.message.contains("Synthetic-Pattern"));
            QVERIFY(!QJsonDocument(error.details).toJson().contains("Synthetic-Pattern"));
        }
    }
    // validate() once read each action through a reference into a destroyed
    // temporary object, and the Debian 13 resident crashed saving this document
    // on its worker thread. Debug builds read the dead object by luck, so
    // json_ref_lifetime_contract rejects that source pattern itself.
    void localActionsAndRecordEntriesValidateOnTheWorkerThread() {
        auto document = putgd::Settings::defaults();
        auto actions = document["actions"].toObject();
        for (const auto& name : putgd::Settings::actionNames()) {
            auto action = actions[name].toObject();
            action["destination"] = "local";
            actions[name] = action;
        }
        document["actions"] = actions;
        document["captureDefaults"] = QJsonObject{{"destination", "local"}, {"profileId", QJsonValue::Null}, {"publicationMode", "default"}};
        auto archive = document["archive"].toObject();
        archive["keepUploads"] = true;
        document["archive"] = archive;
        QTemporaryDir dir;
        putgd::SettingsService service(dir.filePath("config.json"));
        bool saved = false;
        service.saveAsync(document, {}, [&](putgd::Result result) { QVERIFY(result); saved = true; });
        PUTGD_TRY_VERIFY(saved);
        QCOMPARE(service.snapshot().actions.value("record").destination, QStringLiteral("local"));
        auto withRecord = [&](const QJsonValue& record) {
            auto candidate = document;
            auto routes = candidate["actions"].toObject();
            routes["record"] = record;
            candidate["actions"] = routes;
            return putgd::Settings::validate(candidate);
        };
        QVERIFY(!withRecord(QJsonObject{{"shortcut", "Ctrl+Shift+7"}}));
        QVERIFY(!withRecord(QJsonObject{{"destination", "default"}, {"profileId", QJsonValue::Null}, {"shortcut", ""}}));
        QVERIFY(!withRecord(QJsonObject{{"destination", "upload"}, {"profileId", QJsonValue::Null}, {"shortcut", ""}, {"publicationMode", "private"}}));
        for (const auto& invalid : {QJsonValue("local"), QJsonValue(QJsonObject{{"shortcut", 7}}),
                 QJsonValue(QJsonObject{{"destination", "local"}, {"shortcut", ""}}),
                 QJsonValue(QJsonObject{{"destination", "default"}, {"profileId", "missing"}, {"shortcut", ""}})}) {
            const auto error = withRecord(invalid);
            QCOMPARE(error.code, QStringLiteral("config_invalid"));
            QCOMPARE(error.details["path"].toString(), QStringLiteral("/actions/record"));
        }
        const auto badKey = withRecord(QJsonObject{{"shortcut", "Ctrl+Shift+Nope"}});
        QCOMPARE(badKey.details["path"].toString(), QStringLiteral("/actions/record/shortcut"));
    }
};
QTEST_GUILESS_MAIN(SettingsContract)
#include "test_settings.moc"

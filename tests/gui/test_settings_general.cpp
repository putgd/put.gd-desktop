#include "SettingsGuiFixture.h"
#include "app/DiagnosticsBundle.h"
#include "core/Log.h"
#include "putgd/strings/settings.h"
#include "storage/b2/B2Provider.h"
#include "storage/proton/ProtonProvider.h"
#include "ui/ViewState.h"
#include <QDialog>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QTest>
#include <QTimer>
#include <QToolButton>
namespace {
// A value the configuration schema allows; an object gets every property it lists.
QJsonValue schemaSample(const QJsonObject& root,QJsonObject schema){
 if(schema.contains("$ref"))schema=root["$defs"].toObject()[schema["$ref"].toString().section('/',-1)].toObject();
 if(schema.contains("default"))return schema["default"];
 if(schema.contains("enum"))return schema["enum"].toArray().first();
 if(!schema.contains("type"))return schemaSample(root,schema["anyOf"].toArray().first().toObject());
 const auto type=schema["type"].isArray()?schema["type"].toArray().first().toString():schema["type"].toString();
 if(type=="object"){QJsonObject all;const auto properties=schema["properties"].toObject();for(auto it=properties.begin();it!=properties.end();++it)all[it.key()]=schemaSample(root,it.value().toObject());return all;}
 if(type=="array")return QJsonArray{schemaSample(root,schema["items"].toObject())};
 if(type=="boolean")return true;
 if(type=="integer")return schema["minimum"];
 for(const auto* text:{"/sample","eng","#dc2626"})if(QRegularExpression(schema["pattern"].toString()).match(text).hasMatch())return text;
 return {};
}
}
class SettingsGui:public QObject {
 Q_OBJECT
private slots:
 // #2816: a setting kept in an optional group goes back to its default after a change, whether the
 // change was saved first or is still being saved. Without its key the file would be refused.
 void aGroupedSettingGoesBackToItsDefault_data(){
  QTest::addColumn<QString>("changed");QTest::addColumn<QString>("original");QTest::addColumn<QString>("group");QTest::addColumn<QJsonObject>("before");QTest::addColumn<QJsonObject>("after");QTest::addColumn<bool>("saved");
  for(const bool saved:{true,false}){
   const char* when=saved?"after saving":"while saving";
   QTest::addRow("dark theme, %s",when)<<QString("schemeCard_dark")<<"schemeCard_system"<<"appearance"<<QJsonObject{{"theme","dark"}}<<QJsonObject{{"theme","system"}}<<saved;
  }
 }
 void aGroupedSettingGoesBackToItsDefault(){
  QFETCH(QString,changed);QFETCH(QString,original);QFETCH(QString,group);QFETCH(QJsonObject,before);QFETCH(QJsonObject,after);QFETCH(bool,saved);
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(threeDestinations(),{}));
  const auto stored=[&]{return service.document()["preferences"].toObject()[group].toObject();};
  QVERIFY(!service.document()["preferences"].toObject().contains(group));
  CredentialStore secrets;UiSessionFixture fixture(service,secrets);QJsonObject checkpoint;
  // The first window starts from a file without the group; the second opens from the first one's
  // checkpoint, as Settings does when it was closed and opened again.
  for(int opened=0;opened<2;++opened){
   MainWindow window(fixture.session);auto* settings=window.settings();if(opened)QVERIFY(settings->restoreViewState(checkpoint));
   window.navigate("settings");window.show();
   auto* change=window.findChild<QAbstractButton*>(changed);auto* back=window.findChild<QAbstractButton*>(original);auto* status=window.findChild<QLabel*>("settingsStatus");QVERIFY(change&&back&&status);
   const auto settled=[&]{
    QVERIFY2(status->property("feedbackTone").toString()!="error",qPrintable(status->text()));
    const auto unsaved=settings->actionSaveError();QVERIFY2(!unsaved,qPrintable(unsaved.message));
    QCOMPARE(back->isChecked(),change!=back);
   };
   if(opened)settled();
   if(QTest::currentTestFailed())return;
   for(int round=0;round<2;++round){
    change->click();
    if(saved)PUTGD_TRY_COMPARE(stored(),before);
    back->click();
    PUTGD_TRY_VERIFY(settings->flushAutosave());
    settled();if(QTest::currentTestFailed())return;
    QCOMPARE(stored(),after);
   }
   checkpoint=settings->saveViewState();
  }
 }
 // #2803: a change made while the file can't be loaded keeps that file, and Settings says where.
 void aChangeKeepsAnUnreadableFileAndSaysWhere(){
  QTemporaryDir dir;const auto path=dir.filePath("config.json");
  auto old=Settings::defaults();auto actions=old["actions"].toObject();actions["fromanewerversion"]=QJsonObject{{"shortcut",""}};old["actions"]=actions;
  const auto bytes=QJsonDocument(old).toJson();{QFile file(path);QVERIFY(file.open(QIODevice::WriteOnly));QCOMPARE(file.write(bytes),bytes.size());}
  SettingsService service(path,[](auto,auto){return Error{};});CredentialStore secrets;UiSessionFixture fixture(service,secrets);
  MainWindow window(fixture.session);window.navigate("settings");window.show();
  auto* line=window.findChild<QLabel*>("configFileError");QVERIFY(line&&line->isVisible());
  QVERIFY(line->text().startsWith("Couldn't load the configuration file")&&line->text().endsWith(strings::settings::settings_window::config_copied_before_saving()));
  auto* notifications=window.findChild<QCheckBox*>("notifications");QVERIFY(notifications);notifications->click();
  PUTGD_TRY_VERIFY(!service.snapshot().notifications&&window.settings()->flushAutosave());
  const auto copies=QDir(dir.path()).entryInfoList({"config.unreadable-*.json"},QDir::Files);QCOMPARE(copies.size(),1);
  QFile copy(copies.first().filePath());QVERIFY(copy.open(QIODevice::ReadOnly));QCOMPARE(copy.readAll(),bytes);
  PUTGD_TRY_COMPARE(line->accessibleName(),strings::settings::settings_window::config_copy_kept(copies.first().filePath()));
  QVERIFY(line->isVisible());QCOMPARE(line->property("visualRole").toString(),QString("secondary"));
  // Once the user moves or removes the copy, nothing names it.
  QVERIFY(QFile::remove(copies.first().filePath()));PUTGD_TRY_VERIFY(line->isHidden());QVERIFY(!service.metadata().contains("unreadableCopy"));
 }
 // #2803: 26.1220.8990 could save an empty shortener list. A save drops it, and the window must
 // not take its own older draft for an unsaved change that conflicts with the next one.
 void droppingAnEmptyShortenerListLeavesNothingUnsaved(){
  QTemporaryDir dir;const auto path=dir.filePath("config.json");
  auto old=Settings::defaults();old["shorteners"]=QJsonArray{};old["clipboardShortener"]=QJsonValue::Null;
  {QFile file(path);QVERIFY(file.open(QIODevice::WriteOnly));QVERIFY(file.write(QJsonDocument(old).toJson())>0);}
  SettingsService service(path,[](auto,auto){return Error{};});QVERIFY(!service.revision().isEmpty());CredentialStore secrets;UiSessionFixture fixture(service,secrets);
  MainWindow window(fixture.session);window.navigate("settings");window.show();
  auto* notifications=window.findChild<QCheckBox*>("notifications");QVERIFY(notifications);notifications->click();
  PUTGD_TRY_VERIFY(!service.snapshot().notifications&&window.settings()->flushAutosave());
  QVERIFY(!window.settings()->saveViewState()["dirty"].toBool());
  QVERIFY(service.patch({{"preferences",QJsonObject{{"notifications",true}}}},service.revision()));
  PUTGD_TRY_VERIFY(notifications->isChecked());QVERIFY(!window.settings()->saveViewState()["conflict"].toBool());
 }
 // Opening Settings on an existing configuration (mixed providers, an action
 // routed to a non-default destination) rewrites nothing: routes stay as saved.
 void openingExistingConfigurationPreservesExactFileAndRoutes(){
  QTemporaryDir dir;
  SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=threeDestinations();auto profiles=doc["profiles"].toArray();
  auto proton=profiles[1].toObject();proton["provider"]="proton-drive";proton["settings"]=ProtonProvider::defaults();profiles[1]=proton;
  auto backblaze=profiles[2].toObject();backblaze["provider"]="backblaze-b2";auto settings=b2::defaults();settings["bucket"]="synthetic-bucket";backblaze["settings"]=settings;profiles[2]=backblaze;
  doc["profiles"]=profiles;
  QVERIFY(service.save(doc,{}));
  QFile file(service.path());QVERIFY(file.open(QIODevice::ReadOnly));const auto bytes=file.readAll();file.close();
  const auto revision=service.revision();
  CredentialStore secrets;UiSessionFixture fixture(service,secrets);
  int writes=0;
  fixture.client.beforeDispatch=[&](const QString& method,const QJsonObject&){if(method=="settings.save"||method=="settings.patch")++writes;};
  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  QCOMPARE(window.findChild<QListWidget*>("destinationList")->count(),doc["profiles"].toArray().size());
  const auto state=window.settings()->saveViewState();QVERIFY(!state.contains("stateError"));
  MainWindow reopened(fixture.session);QVERIFY(reopened.settings()->restoreViewState(state));
  fixture.session.invalidate();PUTGD_COMPARE_STEADY(writes,0,650);
  QCOMPARE(writes,0);QCOMPARE(service.document(),doc);QCOMPARE(service.revision(),revision);
  QVERIFY(file.open(QIODevice::ReadOnly));QCOMPARE(file.readAll(),bytes);
 }
 void recordingNamesAndResourceLimitsInOlderFiles(){
  QTemporaryDir dir;
  SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=Settings::developmentTemplate();
  auto naming=doc["naming"].toObject();naming.remove("recordingTemplate");doc["naming"]=naming;
  auto limits=doc["limits"].toObject();limits.remove("recordingAnimationSeconds");limits.remove("recordingAnimationEdge");doc["limits"]=limits;
  QVERIFY(service.save(doc,{}));
  CredentialStore secrets;UiSessionFixture fixture(service,secrets);
  MainWindow window(fixture.session);window.navigate("settings");window.show();
  QVERIFY(window.settings()->showPage("Output"));
  QVERIFY(window.settings()->showPage("Advanced"));
  QVERIFY(window.settings()->showPage("General"));
  auto* pattern=window.findChild<QLineEdit*>("recordingTemplate");
  auto* duration=window.findChild<QLineEdit*>("recordingAnimationSeconds");
  auto* edge=window.findChild<QLineEdit*>("recordingAnimationEdge");
  auto* days=window.findChild<QLineEdit*>("logDays");
  auto* size=window.findChild<QLineEdit*>("logBytes");
  QVERIFY(pattern&&duration&&edge&&days&&size);
  QCOMPARE(pattern->text(),Settings{}.recordingTemplate);
  QCOMPARE(duration->text(),QString("60"));QCOMPARE(edge->text(),QString("1280"));
  QCOMPARE(days->text(),QString("14"));QCOMPARE(size->text(),QString("50"));
  auto* notifications=window.findChild<QCheckBox*>("notifications");QVERIFY(notifications);
  notifications->click();
  PUTGD_TRY_VERIFY(!service.snapshot().notifications&&window.settings()->flushAutosave());
  QVERIFY(!service.document()["naming"].toObject().contains("recordingTemplate"));
  QVERIFY(!service.document()["limits"].toObject().contains("recordingAnimationSeconds"));
  QVERIFY(!service.document()["limits"].toObject().contains("recordingAnimationEdge"));
  QVERIFY(!service.document()["retention"].toObject().contains("logDays"));
  QVERIFY(!service.document()["retention"].toObject().contains("logBytes"));
  pattern->setText("Demo-{yyyy}.{ext}");
  duration->setText("45");edge->setText("960");days->setText("21");size->setText("80.5");
  PUTGD_TRY_VERIFY(window.settings()->flushAutosave()&&service.snapshot().logBytes==84410368);
  const auto saved=service.snapshot();
  QCOMPARE(saved.recordingTemplate,QString("Demo-{yyyy}.{ext}"));
  QCOMPARE(saved.limits.recordingAnimationSeconds,45);
  QCOMPARE(saved.limits.recordingAnimationEdge,960);
  QCOMPARE(saved.logDays,21);
  auto* limitsToggle=window.findChild<QToolButton*>("resourceLimitsToggle");QVERIFY(limitsToggle);
  limitsToggle->setChecked(false);
  days->setText("366");
  PUTGD_TRY_VERIFY(window.settings()->flushAutosave()&&days->property("invalid").toBool());
  QVERIFY(limitsToggle->isChecked());
  QCOMPARE(service.snapshot().logDays,21);
  QPushButton* reset=nullptr;
  const auto resetName=putgd::strings::settings::settings_window::reset_to_default(days->accessibleName());
  for(auto* button:window.findChildren<QPushButton*>())if(button->accessibleName()==resetName)reset=button;
  QVERIFY(reset);reset->click();
  PUTGD_TRY_VERIFY(window.settings()->flushAutosave()&&service.snapshot().logDays==Settings{}.logDays);
  QVERIFY(!days->property("invalid").toBool());
  QCOMPARE(service.snapshot().logBytes,saved.logBytes);
  // Flush the same pending edits as the typing timer without waiting for it.
  // Saving just the first digit could immediately prune logs and reports.
  QVERIFY(window.settings()->showPage("Advanced"));window.activateWindow();
  limitsToggle->setChecked(true);days->setFocus();PUTGD_TRY_VERIFY(days->hasFocus());
  days->selectAll();QTest::keyClicks(days,"3");QCOMPARE(days->text(),QString("3"));
  PUTGD_TRY_VERIFY(window.settings()->flushAutosave());
  QCOMPARE(service.snapshot().logDays,14);
  const auto checkpoint=window.settings()->saveViewState();
  QCOMPARE(checkpoint["numbers"].toObject()["logDays"].toString(),QString("14"));
  QCOMPARE(checkpoint["draft"].toObject()["retention"].toObject().value("logDays"),
           service.document()["retention"].toObject().value("logDays"));
  QTest::keyClicks(days,"0");QTest::keyClick(days,Qt::Key_Return);
  PUTGD_TRY_COMPARE(service.snapshot().logDays,30);
  size->setFocus();PUTGD_TRY_VERIFY(size->hasFocus());
  size->selectAll();QTest::keyClicks(size,"9");QCOMPARE(size->text(),QString("9"));
  PUTGD_TRY_VERIFY(window.settings()->flushAutosave());
  QCOMPARE(service.snapshot().logBytes,saved.logBytes);
  QTest::keyClicks(size,"0");days->setFocus();
  PUTGD_TRY_COMPARE(service.snapshot().logBytes,90*1024*1024);
  // Alt+F4 must finish the edit before the close handshake disables the window.
  PUTGD_TRY_VERIFY(days->hasFocus());
  days->selectAll();QTest::keyClicks(days,"28");
  PUTGD_TRY_VERIFY(window.settings()->flushForClose());
  QCOMPARE(service.snapshot().logDays,28);
  window.setEnabled(false);
  QVERIFY(!window.settings()->saveViewState().contains("stateError"));
 }
 // Recording routed to its own destination with its own sharing mode: opening the
 // Capture page rewrites nothing, and changing the default keeps that route.
 void recordingOutputPreservesInheritanceAndExplicitRoutes(){
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});auto doc=threeDestinations();auto actions=doc["actions"].toObject();auto region=actions["region"].toObject();region["destination"]="upload";region["profileId"]="synthetic-alternate";region["publicationMode"]="private";actions["region"]=region;
  auto record=actions["record"].toObject();record["shortcut"]="Ctrl+Shift+9";record["destination"]="upload";record["profileId"]="synthetic-third";record["publicationMode"]="share";actions["record"]=record;doc["actions"]=actions;QVERIFY(service.save(doc,{}));const auto original=service.document();QFile stored(service.path());QVERIFY(stored.open(QIODevice::ReadOnly));const auto bytes=stored.readAll();stored.close();
  CredentialStore secrets;UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);window.navigate("settings");QVERIFY(window.settings()->showPage("Output"));window.show();window.findChild<QToolButton*>("captureExceptionsToggle")->setChecked(true);
  PUTGD_COMPARE_STEADY(service.document(),original,500);QVERIFY(stored.open(QIODevice::ReadOnly));QCOMPARE(stored.readAll(),bytes);stored.close();
  auto* base=window.findChild<QComboBox*>("defaultCaptureDestination");base->setCurrentIndex(base->findData("synthetic-alternate"));PUTGD_TRY_COMPARE(service.document()["captureDefaults"].toObject()["profileId"].toString(),QString("synthetic-alternate"));QCOMPARE(service.document()["actions"].toObject()["record"].toObject(),record);
 }
 // #1820: #1804's {enabled, categories} stays as saved while its controls are untouched, so the window is not left dirty.
 void anOlderSensitiveTextCheckStaysAsSaved(){
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto document=threeDestinations();auto preferences=document["preferences"].toObject();
  const QJsonObject older{{"enabled",true},{"categories",QJsonArray{"card"}}};preferences["sensitiveTextCheck"]=older;document["preferences"]=preferences;QVERIFY(service.save(document,{}));
  CredentialStore secrets;UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);window.navigate("settings");QVERIFY(window.settings()->showPage("Text"));window.show();
  auto* card=window.findChild<QComboBox*>("sensitiveTextKind_card");QVERIFY(card);PUTGD_TRY_COMPARE(card->currentData().toString(),QString("warn"));
  QJsonObject state;PUTGD_TRY_VERIFY((state=window.settings()->saveViewState(),!state.contains("stateError")));
  QCOMPARE(state["draft"].toObject()["preferences"].toObject()["sensitiveTextCheck"].toObject(),older);QVERIFY(!state["dirty"].toBool());
 }
 // #2844: Settings and the window-state check each list the settings they know. One missing from the
 // second list kept the window from closing.
 void theWindowStateTakesEverySettingTheConfigurationDoes(){
  QFile file(QStringLiteral(PUTGD_SOURCE_DIR "/schemas/config.schema.json"));QVERIFY(file.open(QIODevice::ReadOnly));
  const auto schema=QJsonDocument::fromJson(file.readAll()).object();
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"));CredentialStore secrets;UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);
  auto state=window.settings()->saveViewState();QStringList refused;
  for(const auto& section:{"limits","naming","preferences","retention"}){
   const auto properties=schema["properties"].toObject()[section].toObject()["properties"].toObject();QVERIFY(!properties.isEmpty());
   for(auto it=properties.begin();it!=properties.end();++it){
    auto draft=Settings::defaults();auto values=draft[section].toObject();values[it.key()]=schemaSample(schema,it.value().toObject());draft[section]=values;
    const auto error=Settings::validate(draft,{},{});QVERIFY2(!error,qPrintable(it.key()+": "+error.message));
    state["draft"]=draft;
    if(validateUiState({{"schemaVersion",1},{"settings",state}}))refused.append(QString(section)+"."+it.key());
   }
  }
  QVERIFY2(refused.isEmpty(),qPrintable(refused.join(", ")));
 }
 // #158: a diagnostics package (logs and history) is uploaded only when Upload is
 // ticked for that save; the box never starts ticked, so a plain Save stays local.
 void diagnosticsPackageOffersAWorkingUpload(){
  QTemporaryDir dir;logging::open(dir.filePath("state/logs"),{},"putgd-test");auto closeLog=qScopeGuard([]{logging::close();});
  logging::info(logApp(),"Synthetic diagnostics record");logging::flush();
  ProviderRegistry providers;auto provider=std::make_shared<test::OpaqueProvider>();providers.add("opaque",provider);
  SettingsService service(dir.filePath("config.json"),[&](auto id,auto value){return providers.validate(id,value);});QVERIFY(service.save(test::configuration(dir.path()),{}));
  test::Source source;OperationService operations(dir.filePath("data"),service,providers,source);PUTGD_TRY_VERIFY(operations.ready());HistoryService history(operations);
  UiSessionFixture fixture(service,operations,history);
  DiagnosticsBundles bundles(operations,dir.filePath("state"));fixture.server.setDiagnosticsBundles(&bundles);
  bundles.setDestinationTest([&](const QString&,std::function<void(Error)> done){done({});});
  MainWindow window(fixture.session);window.navigate("settings");window.show();fixture.session.refreshSnapshot();auto* settings=window.settings();
  auto command=[&](const QJsonObject& params)->std::pair<Error,QJsonObject>{bool done=false;Error error{"test_timeout","No answer",{}};QJsonObject result;settings->diagnosticsCommand(params,[&](Error e,QJsonObject r){error=e;result=r;done=true;});if(!putgd::test::waitFor([&]{return done;},15000))qWarning("diagnostics command timed out");return {error,result};};
  auto package=[&]{return settings->diagnosticsState()["package"].toObject();};
  const int uploadsBefore=provider->uploads.load();
  command({{"action","openPackage"}});PUTGD_TRY_VERIFY(package()["uploadTarget"].toObject()["available"].toBool());
  auto* dialog=settings->findChild<QDialog*>("diagnosticsPackageDialog");QVERIFY(dialog);
  auto* upload=dialog->findChild<QCheckBox*>("uploadPackage");
  QVERIFY(upload);QVERIFY(!upload->isChecked());QVERIFY(!package()["upload"].toBool());
  auto [local,localState]=command({{"action","savePackage"}});QVERIFY2(!local,qPrintable(local.message));QVERIFY(!localState["package"].toObject()["saved"].toObject().contains("link"));QCOMPARE(provider->uploads.load(),uploadsBefore);
  command({{"action","closePackage"}});
  command({{"action","openPackage"}});PUTGD_TRY_VERIFY(package()["uploadTarget"].toObject()["available"].toBool());upload->click();QVERIFY(package()["upload"].toBool());
  auto [started,startedState]=command({{"action","savePackage"}});QVERIFY2(!started,qPrintable(started.message));
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(package().contains("saved"),20000);QVERIFY(package()["saved"].toObject()["link"].toString().startsWith("https://"));QCOMPARE(provider->uploads.load(),uploadsBefore+1);
  command({{"action","closePackage"}});
  command({{"action","openPackage"}});PUTGD_TRY_VERIFY(package()["uploadTarget"].toObject()["available"].toBool());
  QVERIFY(!upload->isChecked());QVERIFY(!package()["upload"].toBool());
  auto [plain,plainState]=command({{"action","savePackage"}});QVERIFY(!plain);QVERIFY(!plainState["package"].toObject()["saved"].toObject().contains("link"));PUTGD_COMPARE_STEADY(provider->uploads.load(),uploadsBefore+1,50);
  command({{"action","closePackage"}});
  operations.shutdown();
 }
 void checkpointRestoreDoesNotOverwriteNewerFileLimitsOnLazyAdvancedVisit(){
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=Settings::developmentTemplate();
  auto retention=doc["retention"].toObject();retention["logDays"]=14;doc["retention"]=retention;
  QVERIFY(service.save(doc,{}));
  CredentialStore secrets;UiSessionFixture fixture(service,secrets);
  QJsonObject checkpoint;
  {
   MainWindow source(fixture.session);source.navigate("settings");source.show();
   QVERIFY(source.settings()->showPage("Advanced"));
   QCOMPARE(source.findChild<QLineEdit*>("logDays")->text(),QStringLiteral("14"));
   QVERIFY(source.settings()->showPage("General"));
   checkpoint=source.settings()->saveViewState();
   QVERIFY2(!checkpoint.contains("stateError"),qPrintable(checkpoint.value("stateError").toString()));
  }
  MainWindow window(fixture.session);window.navigate("settings");window.show();
  QVERIFY(window.settings()->restoreViewState(checkpoint));
  QVERIFY(!window.findChild<QLineEdit*>("logDays"));
  // External update advances the configuration revision before Advanced is ever visited.
  auto updated=service.document();
  auto updatedRetention=updated["retention"].toObject();updatedRetention["logDays"]=30;updated["retention"]=updatedRetention;
  QVERIFY(service.save(updated,service.revision()));
  PUTGD_TRY_COMPARE(fixture.session.document()["retention"].toObject()["logDays"].toInt(),30);
  QVERIFY(window.settings()->showPage("Advanced"));
  auto* days=window.findChild<QLineEdit*>("logDays");QVERIFY(days);
  QCOMPARE(days->text(),QStringLiteral("30"));
  QVERIFY(!window.settings()->hasUnsavedEdits());
  QVERIFY(window.settings()->flushAutosave());
  QCOMPARE(service.snapshot().logDays,30);
 }
 void lazyEditSwitchSaveCancelPromptAndClosePreserveUnvisitedSettings(){
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=threeDestinations();
  auto prefs=doc["preferences"].toObject();prefs["captureDelaySeconds"]=5;doc["preferences"]=prefs;
  auto archive=doc["archive"].toObject();archive["root"]=dir.filePath("preserved-archive");doc["archive"]=archive;
  auto retention=doc["retention"].toObject();retention["logDays"]=21;doc["retention"]=retention;
  QVERIFY(service.save(doc,{}));
  CredentialStore secrets;UiSessionFixture fixture(service,secrets);
  MainWindow window(fixture.session);window.resize(1280,840);window.navigate("settings");window.show();
  // Only General is built initially; Capture, Output, Advanced and Destinations stay deferred.
  QVERIFY(!window.findChild<QComboBox*>("captureDelaySeconds"));
  QVERIFY(!window.findChild<QLineEdit*>("archiveRoot"));
  QVERIFY(!window.findChild<QLineEdit*>("logDays"));
  QVERIFY(!window.findChild<QListWidget*>("destinationList"));
  auto* notifications=window.findChild<QCheckBox*>("notifications");QVERIFY(notifications);
  const bool initialNotifications=service.document()["preferences"].toObject()["notifications"].toBool();
  // 1. Save path: change General, switch to unvisited Capture, verify save & unvisited pages intact.
  notifications->click();
  QVERIFY(window.settings()->showPage("Capture"));
  PUTGD_TRY_COMPARE(service.document()["preferences"].toObject()["notifications"].toBool(),!initialNotifications);
  QCOMPARE(window.findChild<QComboBox*>("captureDelaySeconds")->currentData().toInt(),5);
  QCOMPARE(service.document()["archive"].toObject()["root"].toString(),dir.filePath("preserved-archive"));
  QCOMPARE(service.document()["retention"].toObject()["logDays"].toInt(),21);
  QVERIFY(!window.findChild<QLineEdit*>("archiveRoot"));
  QVERIFY(!window.findChild<QLineEdit*>("logDays"));
  // 2. Cancel + unsaved-changes prompt: block autosave, edit General, switch to unvisited Advanced,
  // trigger Reload from file, verify the prompt lists the unsaved General edit, Cancel keeps it,
  // and confirming Reload resets cleanly while preserving unvisited Output settings.
  fixture.client.failOnce.insert("settings.save",Error{"config_unwritable","Synthetic refusal.",{}});
  QVERIFY(window.settings()->showPage("General"));
  notifications->click();
  PUTGD_TRY_VERIFY(window.settings()->saveViewState()["autosaveBlocked"].toBool());
  QVERIFY(window.settings()->hasUnsavedEdits());
  QVERIFY(window.settings()->showPage("Advanced"));
  QVERIFY(!window.findChild<QLineEdit*>("archiveRoot"));
  QCOMPARE(window.findChild<QLineEdit*>("logDays")->text(),QStringLiteral("21"));
  const auto blockedState=window.settings()->saveViewState();
  QVERIFY(blockedState["dirty"].toBool());
  QVERIFY(blockedState["autosaveBlocked"].toBool());
  QCOMPARE(blockedState["draft"].toObject()["archive"].toObject()["root"].toString(),dir.filePath("preserved-archive"));
  QCOMPARE(blockedState["draft"].toObject()["retention"].toObject()["logDays"].toInt(),21);
  auto* reload=window.findChild<QPushButton*>("reloadSettings");QVERIFY(reload);
  QString promptText;
  QTimer::singleShot(0,[&]{
   for(auto* widget:QApplication::topLevelWidgets())
    if(auto* box=qobject_cast<QMessageBox*>(widget);box&&box->isVisible()){
     promptText=box->text()+QLatin1Char('\n')+box->informativeText();
     box->button(QMessageBox::Cancel)->click();
    }
  });
  reload->click();
  QVERIFY2(promptText.contains(QStringLiteral("General")),qPrintable(promptText));
  QVERIFY(window.settings()->hasUnsavedEdits());
  QCOMPARE(notifications->isChecked(),initialNotifications);
  // Confirming Reload discards only the unsaved General edit and leaves unvisited Output intact.
  QTimer::singleShot(0,[&]{
   for(auto* widget:QApplication::topLevelWidgets())
    if(auto* box=qobject_cast<QMessageBox*>(widget);box&&box->isVisible())
     box->button(QMessageBox::Yes)->click();
  });
  reload->click();
  PUTGD_TRY_VERIFY(!window.settings()->hasUnsavedEdits());
  QCOMPARE(notifications->isChecked(),!initialNotifications);
  QCOMPARE(service.document()["archive"].toObject()["root"].toString(),dir.filePath("preserved-archive"));
  // 3. Close path: hold save, edit General, switch to unvisited Output, verify unsaved edits
  // are tracked while save is in flight, then release save & close cleanly.
  fixture.client.hold=[](const QString& method,const QJsonObject&){return method=="settings.save";};
  QVERIFY(window.settings()->showPage("General"));
  notifications->click();
  PUTGD_TRY_COMPARE(fixture.client.held.size(),qsizetype(1));
  QVERIFY(window.settings()->showPage("Output"));
  QCOMPARE(window.findChild<QLineEdit*>("archiveRoot")->text(),dir.filePath("preserved-archive"));
  QVERIFY(window.settings()->hasUnsavedEdits());
  QCOMPARE(window.settings()->saveViewState()["stateError"].toString(),QStringLiteral("request_awaiting_acceptance"));
  fixture.client.hold={};
  fixture.client.release();
  PUTGD_TRY_VERIFY(fixture.client.held.isEmpty()&&window.settings()->flushAutosave());
  window.close();
  QCOMPARE(service.document()["preferences"].toObject()["notifications"].toBool(),initialNotifications);
  QCOMPARE(service.document()["preferences"].toObject()["captureDelaySeconds"].toInt(),5);
  QCOMPARE(service.document()["archive"].toObject()["root"].toString(),dir.filePath("preserved-archive"));
  QCOMPARE(service.document()["retention"].toObject()["logDays"].toInt(),21);
 }
};
QTEST_MAIN(SettingsGui)
#include "test_settings_general.moc"

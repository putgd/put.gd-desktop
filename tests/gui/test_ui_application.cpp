// Settings edits survive quit and close, and a capture started from Settings
// never photographs a credential the user is typing.
#include "ui/UiApplicationController.h"
#include "ui/MainWindow.h"
#include "ui/SettingsWindow.h"
#include "ui/AboutWindow.h"
#include "fixtures/ControlDevice.h"
#include "fixtures/UiSessionFixture.h"
#include <QAction>
#include <QApplication>
#include <QJsonDocument>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QToolButton>
#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include "fixtures/Waits.h"
using namespace putgd;using namespace putgd::test;
static MainWindow* mainWindow(){MainWindow* window=nullptr;for(auto* widget:QApplication::topLevelWidgets())if(auto* candidate=qobject_cast<MainWindow*>(widget))window=candidate;return window;}
static QToolButton* railButton(MainWindow* window,const QString& action){for(auto* candidate:window->findChildren<QToolButton*>("captureActionButton"))if(candidate->property("captureAction")==action)return candidate;return nullptr;}
class UiApplicationTest:public QObject {
 Q_OBJECT
private slots:
 // A capture started from the rail saves the open edits first and hides every
 // put.gd window for a screen action, so none of them lands in the image.
 void railActionsFlushSettingsAndHideScreenWindowsBeforeDispatch_data(){QTest::addColumn<QString>("action");QTest::newRow("region")<<QString("region");QTest::newRow("clipboard")<<QString("clipboard");}
 void railActionsFlushSettingsAndHideScreenWindowsBeforeDispatch(){
  QFETCH(QString,action);QTemporaryDir dir;SettingsService settings(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(settings.save(Settings::developmentTemplate(),{}));CredentialStore secrets;UiSessionFixture fixture(settings,secrets);fixture.client.replyDelayMs["settings.save"]=300;
  ControlDevice device;UiControl control(device);UiApplicationController controller(fixture.session,control,{});device.send("activate",{{"view","settings"}});device.send("activate",{{"view","about"}});MainWindow* window=mainWindow();AboutWindow* about=nullptr;for(auto* widget:QApplication::topLevelWidgets())if(auto* candidate=dynamic_cast<AboutWindow*>(widget))about=candidate;QVERIFY(window&&about);
  const auto output=dir.filePath("saved-before-rail");QVERIFY(window->settings()->showPage("Output"));window->findChild<QLineEdit*>("archiveRoot")->setText(output);int invoked=0;bool mainVisible=false,aboutVisible=false;double mainOpacity=1,aboutOpacity=1;QString savedAtInvocation;
  // The synthetic rejection keeps the fixture from capturing anything.
  fixture.client.beforeDispatch=[&](const QString& method,const QJsonObject&){if(method!="action.invoke")return;++invoked;mainVisible=window->isVisible();aboutVisible=about->isVisible();mainOpacity=window->windowOpacity();aboutOpacity=about->windowOpacity();savedAtInvocation=settings.document()["archive"].toObject()["root"].toString();fixture.client.failOnce[method]={"fixture_capture_rejected","Synthetic rejection",{}};};
  auto* button=railButton(window,action);QVERIFY(button);button->click();PUTGD_TRY_COMPARE(invoked,1);QCOMPARE(savedAtInvocation,output);QCOMPARE(mainVisible,action=="clipboard");QCOMPARE(aboutVisible,action=="clipboard");
  // Transparent before they hide: a desktop that fades a closed window has nothing to show (#3076).
  QCOMPARE(mainOpacity,action=="clipboard"?1.0:0.0);QCOMPARE(aboutOpacity,action=="clipboard"?1.0:0.0);
  PUTGD_TRY_VERIFY(window->isVisible()&&about->isVisible());QCOMPARE(window->windowOpacity(),1.0);QCOMPARE(about->windowOpacity(),1.0);
 }
 // A credential typed but not stored yet stays in its window: the screen
 // capture does not start while it could show it.
 void screenRailActionKeepsUnstoredCredentialsInTheirWindow_data(){QTest::addColumn<bool>("cached");QTest::newRow("active-destination")<<false;QTest::newRow("other-destination")<<true;}
 void screenRailActionKeepsUnstoredCredentialsInTheirWindow(){
  QFETCH(bool,cached);QTemporaryDir dir;SettingsService settings(dir.filePath("config.json"),[](auto,auto){return Error{};});auto document=Settings::developmentTemplate();auto profiles=document["profiles"].toArray();auto other=profiles.first().toObject();other["id"]="synthetic-alternate";other["label"]="Synthetic alternate";profiles.append(other);document["profiles"]=profiles;QVERIFY(settings.save(document,{}));CredentialStore secrets;UiSessionFixture fixture(settings,secrets);ControlDevice device;UiControl control(device);UiApplicationController controller(fixture.session,control,{});device.send("activate",{{"view","destinations"}});MainWindow* window=mainWindow();QVERIFY(window);
  auto* secret=window->findChild<QLineEdit*>("credentialSecretKey");secret->setText("synthetic-unfinished-input");if(cached)window->findChild<QListWidget*>("destinationList")->setCurrentRow(1);int invoked=0;fixture.client.beforeDispatch=[&](const QString& method,const QJsonObject&){if(method=="action.invoke")++invoked;};
  auto* button=railButton(window,"region");QVERIFY(button);button->click();PUTGD_COMPARE_STEADY(invoked,0,300);if(cached)window->findChild<QListWidget*>("destinationList")->setCurrentRow(0);QCOMPARE(secret->text(),QString("synthetic-unfinished-input"));
 }
 // Quit saves the finished edits before the resident stops, also while a
 // destination test holds the save back.
 void explicitQuitFlushesFinishedEditsBeforeStoppingTheResident_data(){QTest::addColumn<bool>("setupPending");QTest::newRow("debounce")<<false;QTest::newRow("accepted-setup")<<true;}
 void explicitQuitFlushesFinishedEditsBeforeStoppingTheResident(){
  QFETCH(bool,setupPending);QTemporaryDir dir;SettingsService settings(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(settings.save(Settings::developmentTemplate(),{}));CredentialStore secrets;std::function<void(Error)> complete;UiSessionFixture fixture(settings,secrets,[&](auto,auto,auto reply){complete=reply;});ControlDevice device;UiControl control(device);UiApplicationController controller(fixture.session,control,{});device.send("activate",{{"view","settings"}});MainWindow* window=mainWindow();QVERIFY(window);
  if(setupPending){window->navigate("destinations");window->findChild<QPushButton*>("testDestination")->click();PUTGD_TRY_VERIFY(bool(complete));}const auto output=dir.filePath("saved-before-quit");fixture.client.replyDelayMs["settings.save"]=350;bool quit=false;QString savedAtQuit;fixture.server.setUiQuit([&]{quit=true;savedAtQuit=settings.document()["archive"].toObject()["root"].toString();});QVERIFY(window->settings()->showPage("Output"));window->findChild<QLineEdit*>("archiveRoot")->setText(output);window->findChild<QAction*>("quitApplication")->trigger();
  if(setupPending){PUTGD_VERIFY_STEADY(!quit,500);complete({});}PUTGD_TRY_VERIFY(quit);QCOMPARE(savedAtQuit,output);
 }
 // Closing the last window during a destination test waits for its save.
 void finalCloseWaitsForPendingAutosaveDuringAcceptedSetup(){
  QTemporaryDir dir;SettingsService settings(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(settings.save(Settings::developmentTemplate(),{}));CredentialStore secrets;std::function<void(Error)> complete;UiSessionFixture fixture(settings,secrets,[&](auto,auto,auto reply){complete=reply;});ControlDevice device;UiControl control(device);UiApplicationController controller(fixture.session,control,{});device.send("activate",{{"view","settings"}});MainWindow* window=mainWindow();QVERIFY(window);
  window->navigate("destinations");window->findChild<QPushButton*>("testDestination")->click();PUTGD_TRY_VERIFY(bool(complete));const auto output=dir.filePath("saved-before-close");QVERIFY(window->settings()->showPage("Output"));window->findChild<QLineEdit*>("archiveRoot")->setText(output);window->close();
  PUTGD_VERIFY_STEADY(device.last("closeRequested").isEmpty(),500);complete({});PUTGD_TRY_COMPARE(settings.document()["archive"].toObject()["root"].toString(),output);
 }
 // #1704: the sequence an agent drives through the resident. A move sent while a label save is
 // held reports saving, quitting waits for the whole queue, and the resident's document has both.
 void agentMoveAndQuitSaveTheWholeQueue(){
  QTemporaryDir dir;SettingsService settings(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto document=Settings::developmentTemplate();auto profiles=document["profiles"].toArray();
  for(const auto* id:{"second","third"}){auto profile=profiles.first().toObject();profile["id"]=id;profile["label"]=QString(id)+" destination";profile["credentials"]=QJsonObject{{"mode","keychain"},{"reference",QString("putgd/")+id}};profiles.append(profile);}
  document["profiles"]=profiles;QVERIFY(settings.save(document,{}));
  CredentialStore secrets;UiSessionFixture fixture(settings,secrets);fixture.client.hold=[](const QString& method,const QJsonObject&){return method=="settings.save";};
  ControlDevice device;UiControl control(device);UiApplicationController controller(fixture.session,control,{});device.send("activate",{{"view","settings"}});MainWindow* window=mainWindow();QVERIFY(window);window->navigate("destinations");
  auto* label=window->findChild<QLineEdit*>("destinationLabel");QVERIFY(label);label->setText("Renamed first");QMetaObject::invokeMethod(label,"editingFinished");
  PUTGD_TRY_COMPARE(fixture.client.held.size(),qsizetype(1));
  device.send("command",{{"version",1},{"command","moveDestination"},{"params",QJsonObject{{"direction","up"},{"profileId","third"}}}});
  PUTGD_TRY_VERIFY(!device.last("commandResult").isEmpty());
  const auto moved=device.last("commandResult")["payload"].toObject();
  QVERIFY2(moved["error"].toObject().isEmpty()||moved["error"].toObject()["code"].toString().isEmpty(),qPrintable(QJsonDocument(moved).toJson()));
  QCOMPARE(moved["result"].toObject()["saving"].toBool(),true);
  bool quit=false;QJsonObject atQuit;fixture.server.setUiQuit([&]{quit=true;atQuit=settings.document();});
  emit window->quitRequested();
  PUTGD_VERIFY_STEADY(!quit,500);
  PUTGD_TRY_VERIFY((fixture.client.release(),quit));
  QStringList ids;for(const auto& value:atQuit["profiles"].toArray())ids.append(value.toObject()["id"].toString());
  QCOMPARE(ids,QStringList({"development-s3","third","second"}));
  QCOMPARE(atQuit["profiles"].toArray()[0].toObject()["label"].toString(),QString("Renamed first"));
 }
 // A refused close keeps the window and its draft, sends no unsaved secret
 // to the resident, and a second close can still succeed.
 void closeRejectionRetainsTheDraftAndAllowsRetry(){
  QTemporaryDir dir;SettingsService settings(dir.filePath("config.json"));CredentialStore secrets;UiSessionFixture fixture(settings,secrets);
  ControlDevice device;UiControl control(device);UiApplicationController controller(fixture.session,control,{});
  int exits=0;connect(&controller,&UiApplicationController::exitRequested,this,[&]{++exits;});device.send("activate",{{"view","settings"}});
  MainWindow* window=mainWindow();QVERIFY(window);QVERIFY(window->settings()->showPage("Output"));window->findChild<QLineEdit*>("archiveRoot")->setText("/tmp/retained-draft");
  window->navigate("destinations");window->findChild<QLineEdit*>("credentialSecretKey")->setText("synthetic-secret-never-checkpointed");window->close();
  PUTGD_TRY_VERIFY(!device.last("closeRequested").isEmpty());const auto request=device.last("closeRequested");QVERIFY(!device.output.contains("synthetic-secret"));
  device.send("closeRejected",{{"replyTo",request["sequence"]},{"error",QJsonObject{{"code","test_reject"},{"message","Try again"}}}});
  QVERIFY(window->isVisible());QCOMPARE(exits,0);
  QCOMPARE(window->findChild<QLineEdit*>("archiveRoot")->text(),QString("/tmp/retained-draft"));
  for(auto* widget:QApplication::topLevelWidgets())if(auto* message=qobject_cast<QMessageBox*>(widget))message->close();
  QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);
  window->close();QVERIFY(device.last("closeRequested")["sequence"]!=request["sequence"]);
  device.send("closeAccepted",{{"replyTo",device.last("closeRequested")["sequence"]}});QCOMPARE(exits,1);
 }
 // #4673: an unfinished unused destination never blocks capture, recording or upload (and keeps its draft word for word),
 // while typed secrets or an unfinished default destination stop cleanly with one named dialog and a jump button.
 void unsavedUnusedDestinationAllowsActionsWhileUsedOrSecretsStopWithOneNamedNotice(){
  QTemporaryDir dir,data;SettingsService settings(dir.filePath("config.json"),[](const QString& provider,const QJsonObject& s){
   if(provider=="s3"&&s["bucket"].toString().trimmed().isEmpty())return Error{"s3_settings_invalid","Bucket is required.",{}};
   return Error{};
  });
  auto doc=Settings::developmentTemplate();
  auto archive=doc["archive"].toObject();archive["keepUploads"]=true;doc["archive"]=archive;
  doc["captureDefaults"]=QJsonObject{{"destination","upload"},{"profileId","development-s3"},{"publicationMode","default"}};
  QVERIFY(settings.save(doc,{}));
  ProviderRegistry registry;registry.add("s3",std::make_shared<OpaqueProvider>());
  Source source;OperationService operations(data.path(),settings,registry,source);HistoryService history(operations);
  UiSessionFixture fixture(settings,operations,history);
  PUTGD_TRY_VERIFY(fixture.operations().ready());

  auto visibleBlockNotices=[]{
   QList<QMessageBox*> boxes;
   for(auto* w:QApplication::topLevelWidgets())if(auto* m=qobject_cast<QMessageBox*>(w);m&&m->objectName()=="actionBlockNotice"&&m->isVisible())boxes.append(m);
   return boxes;
  };
  auto makeHalfFinishedS3=[&](MainWindow* window){
   window->navigate("destinations");
   auto* s=window->settings();QVERIFY(s);
   auto state=s->saveViewState();
   auto draft=state["draft"].toObject();
   auto profiles=draft["profiles"].toArray();
   QJsonObject unused{{"id","draft-s3"},{"label","Unused Draft S3"},{"provider","s3"},{"credentials",QJsonObject{{"mode","keychain"},{"reference","putgd/draft-s3"}}},{"settings",QJsonObject{{"bucket",""},{"region","us-east-1"},{"endpoint","https://s3.us-east-1.amazonaws.com"},{"objectPrefix","draft/prefix"},{"addressing","auto"},{"aclMode","omit"},{"linkMode","public"},{"linkValidityDays",7},{"storageClass","STANDARD"},{"connectTimeoutMs",5000},{"requestTimeoutMs",60000},{"lowSpeedBytesPerSecond",1},{"lowSpeedTimeSeconds",30}}}};
   profiles.append(unused);draft["profiles"]=profiles;
   state["draft"]=draft;state["dirty"]=true;state["profileIndex"]=profiles.size()-1;
   QVERIFY(s->restoreViewState(state));
   PUTGD_TRY_VERIFY(s->flushAutosave());
   QVERIFY(s->actionSaveError()); // raw actionSaveError still sees the unfinished draft
  };

  // 1. Half-finished new unused destination: capture, recording, and clipboard upload all go ahead,
  //    and the checkpointed draft survives close + reopen word for word.
  QJsonObject savedCheckpoint;
  {
   ControlDevice device;UiControl control(device);UiApplicationController controller(fixture.session,control,{});
   device.send("activate",{{"view","destinations"}});
   MainWindow* window=mainWindow();QVERIFY(window);PUTGD_TRY_VERIFY(window->isVisible());
   makeHalfFinishedS3(window);
   window->navigate("history");

   QStringList invoked;int answered=0;
   fixture.client.beforeDispatch=[&](const QString& method,const QJsonObject& p){
    if(method!="action.invoke")return;
    invoked.append(p["action"].toString());
    if(p["action"].toString()=="record")fixture.client.failOnce[method]={"fixture_capture_rejected","Synthetic rejection",{}};
   };
   fixture.client.answered=[&](const QString& method){if(method=="action.invoke")++answered;};
   // Non-screen upload (clipboard) and Upload files… go ahead immediately with the unused draft.
   int uploadFilesShown=0;
   fixture.client.beforeDispatch=[&](const QString& method,const QJsonObject& p){
    if(method=="ui.show"&&p["view"]=="uploadFiles"){++uploadFilesShown;fixture.client.failOnce[method]={"fixture_upload_rejected","Synthetic",{}};}
    if(method!="action.invoke")return;
    invoked.append(p["action"].toString());
    if(p["action"].toString()=="record")fixture.client.failOnce[method]={"fixture_capture_rejected","Synthetic rejection",{}};
   };
   emit window->uploadFilesRequested(false);
   PUTGD_TRY_COMPARE(uploadFilesShown,1);
   PUTGD_VERIFY_STEADY(visibleBlockNotices().isEmpty(),80);
   for(auto* w:QApplication::topLevelWidgets())if(auto* m=qobject_cast<QMessageBox*>(w);m&&m->isVisible())m->close();

   emit window->actionRequested("clipboard");
   PUTGD_TRY_COMPARE(answered,1);
   QVERIFY(invoked.contains("clipboard"));
   PUTGD_VERIFY_STEADY(visibleBlockNotices().isEmpty(),80);

   // Recording goes ahead (using saved development-s3, not draft-s3).
   emit window->actionRequested("record");
   PUTGD_TRY_COMPARE(answered,2);
   QVERIFY(invoked.contains("record"));
   QVERIFY(visibleBlockNotices().isEmpty());
   // Dismiss the synthetic error notice from fixture_capture_rejected so MainWindow can close cleanly.
   for(auto* w:QApplication::topLevelWidgets())if(auto* m=qobject_cast<QMessageBox*>(w);m&&m->isVisible())m->close();
   PUTGD_TRY_VERIFY(window->isVisible());

   // Region capture goes ahead and closes MainWindow with a checkpoint preserving the unused draft.
   emit window->actionRequested("region");
   PUTGD_TRY_COMPARE(answered,3);
   QVERIFY(invoked.contains("region"));
   PUTGD_TRY_VERIFY(!device.last("closeRequested").isEmpty());
   savedCheckpoint=device.last("closeRequested")["payload"].toObject()["state"].toObject();
   device.send("closeAccepted",{{"replyTo",device.last("closeRequested")["sequence"]}});
  }
  // Reopen from checkpoint: draft-s3 is still there word for word!
  {
   ControlDevice device;UiControl control(device);UiApplicationController controller(fixture.session,control,savedCheckpoint);
   device.send("activate",{{"view","destinations"}});
   MainWindow* window=mainWindow();QVERIFY(window);PUTGD_TRY_VERIFY(window->isVisible());
   auto* label=window->findChild<QLineEdit*>("destinationLabel");
   auto* prefix=window->findChild<QLineEdit*>("s3ObjectPrefix");
   auto* bucket=window->findChild<QLineEdit*>("s3Bucket");
   QVERIFY(label&&prefix&&bucket);
   QCOMPARE(label->text(),QStringLiteral("Unused Draft S3"));
   QCOMPARE(prefix->text(),QStringLiteral("draft/prefix"));
   QCOMPARE(bucket->text(),QString());

   // 2. Typed secret on the unused draft stops screen capture, keeps the secret untouched, and names the destination.
   auto* secret=window->findChild<QLineEdit*>("credentialSecretKey");QVERIFY(secret);
   secret->setText("keep-this-typed-secret");
   window->navigate("history");
   QStringList invoked;int answered=0;
   fixture.client.beforeDispatch=[&](const QString& method,const QJsonObject& p){if(method=="action.invoke")invoked.append(p["action"].toString());};
   fixture.client.answered=[&](const QString& method){if(method=="action.invoke")++answered;};
   emit window->actionRequested("region");
   PUTGD_TRY_COMPARE(visibleBlockNotices().size(),1);
   QVERIFY(invoked.isEmpty());
   QVERIFY(visibleBlockNotices().first()->text().contains("Unused Draft S3"));
   QCOMPARE(secret->text(),QStringLiteral("keep-this-typed-secret"));
   // Clicking twice still shows only one notice!
   emit window->actionRequested("record");
   PUTGD_COMPARE_STEADY(visibleBlockNotices().size(),1,80);
   visibleBlockNotices().first()->close();
   secret->clear();

   // Now with secret cleared, a typed Encrypted links passphrase also stops screen capture and names the destination.
   auto* pass=window->findChild<QLineEdit*>("encryptedLinksPassphrase");QVERIFY(pass);
   pass->setText("keep-this-passphrase");
   emit window->actionRequested("region");
   PUTGD_TRY_COMPARE(visibleBlockNotices().size(),1);
   QVERIFY(invoked.isEmpty());
   QVERIFY(visibleBlockNotices().first()->text().contains("Unused Draft S3"));
   QCOMPARE(pass->text(),QStringLiteral("keep-this-passphrase"));
   visibleBlockNotices().first()->close();
   pass->clear();

   // Now with both secret and passphrase cleared, region capture goes ahead!
   emit window->actionRequested("region");
   PUTGD_TRY_COMPARE(answered,1);
   QVERIFY(invoked.contains("region"));
   PUTGD_TRY_VERIFY(!device.last("closeRequested").isEmpty());
   device.send("closeAccepted",{{"replyTo",device.last("closeRequested")["sequence"]}});
  }

  // 3. Unsaved invalid change on the DEFAULT destination stops capture and Upload files…, names it,
  //    never stacks on two clicks, button jumps to Destinations at s3Bucket, and ui.settingsPage unsaved matches.
  {
   ControlDevice device;UiControl control(device);UiApplicationController controller(fixture.session,control,{});
   device.send("activate",{{"view","destinations"}});
   MainWindow* window=mainWindow();QVERIFY(window);PUTGD_TRY_VERIFY(window->isVisible());
   auto* bucket=window->findChild<QLineEdit*>("s3Bucket");QVERIFY(bucket);
   bucket->setText("");
   QTest::keyClick(bucket,Qt::Key_Return);
   PUTGD_TRY_VERIFY(window->settings()->flushAutosave());
   window->navigate("history");

   int invoked=0,uploadFilesShown=0;
   fixture.client.beforeDispatch=[&](const QString& method,const QJsonObject& p){
    if(method=="action.invoke")++invoked;
    if(method=="ui.show"&&p["view"]=="uploadFiles")++uploadFilesShown;
   };
   fixture.client.answered={};
   emit window->uploadFilesRequested(false);
   PUTGD_TRY_COMPARE(visibleBlockNotices().size(),1);
   QCOMPARE(uploadFilesShown,0);
   emit window->actionRequested("region");
   emit window->actionRequested("record");
   PUTGD_COMPARE_STEADY(visibleBlockNotices().size(),1,80);
   QCOMPARE(invoked,0);
   const auto devName=doc["profiles"].toArray().first().toObject()["label"].toString();
   auto* box=visibleBlockNotices().first();
   QVERIFY2(box->text().contains(devName),qPrintable(box->text()));
   auto* go=box->findChild<QPushButton*>("actionBlockOpenTarget");QVERIFY(go);
   QVERIFY2(go->text().contains(devName),qPrintable(go->text()));
   go->click();
   auto* destPage=window->findChild<QWidget*>("destinationsPage");QVERIFY(destPage);
   PUTGD_TRY_VERIFY(destPage->isVisible());
   PUTGD_TRY_VERIFY(bucket->hasFocus());

   // Session method ui.settingsPage {"action":"unsaved","forAction":"region","open":true}
   window->navigate("history");
   device.send("command",{{"version",1},{"command","settingsPage"},{"params",QJsonObject{{"action","unsaved"},{"forAction","region"},{"open",true}}}});
   PUTGD_TRY_VERIFY(!device.last("commandResult").isEmpty());
   const auto res=device.last("commandResult")["payload"].toObject()["result"].toObject();
   QVERIFY(res["blocked"].toBool());
   QVERIFY(res["opened"].toBool());
   QCOMPARE(res["profileId"].toString(),QStringLiteral("development-s3"));
   QCOMPARE(res["field"].toString(),QStringLiteral("settings/bucket"));
   PUTGD_TRY_VERIFY(bucket->hasFocus());
  }

  // 4. Safety rules: otherUploads fallback chain, draft routing change, and destination reorder all stop capture.
  {
   fixture.client.beforeDispatch={};fixture.client.answered={};
   auto chainDoc=doc;
   auto profiles=chainDoc["profiles"].toArray();
   auto primary=profiles[0].toObject();primary["otherUploads"]="fallback-s3";profiles[0]=primary;
   auto fallback=profiles[0].toObject();fallback.remove("otherUploads");fallback["id"]="fallback-s3";fallback["label"]="Fallback S3";profiles.append(fallback);
   chainDoc["profiles"]=profiles;
   QVERIFY(settings.save(chainDoc,settings.revision()));
   PUTGD_TRY_COMPARE(fixture.session.document()["profiles"].toArray().size(),2);
   ControlDevice device;UiControl control(device);UiApplicationController controller(fixture.session,control,{});
   device.send("activate",{{"view","destinations"}});
   MainWindow* window=mainWindow();QVERIFY(window);PUTGD_TRY_VERIFY(window->isVisible());
   auto* s=window->settings();QVERIFY(s);

   // 4a. Unsaved edit on fallback-s3 (chained via saved otherUploads) must stop region capture and name Fallback S3.
   auto st=s->saveViewState();auto dr=st["draft"].toObject();auto ps=dr["profiles"].toArray();
   auto fb=ps[1].toObject();auto fbSet=fb["settings"].toObject();fbSet["bucket"]="";fb["settings"]=fbSet;ps[1]=fb;
   dr["profiles"]=ps;st["draft"]=dr;st["dirty"]=true;st["profileIndex"]=1;
   QVERIFY(s->restoreViewState(st));PUTGD_TRY_VERIFY(s->flushAutosave());
   const auto chainBlock=s->actionBlock("region",true);
   QVERIFY(chainBlock);QCOMPARE(chainBlock.profileId,QStringLiteral("fallback-s3"));
   QVERIFY(chainBlock.error.message.contains("Fallback S3"));
  }
  {
   // 4b. Unsaved routing change (captureDefaults) must stop even when destinations themselves match saved.
   ControlDevice device;UiControl control(device);UiApplicationController controller(fixture.session,control,{});
   device.send("activate",{{"view","destinations"}});
   MainWindow* window=mainWindow();QVERIFY(window);PUTGD_TRY_VERIFY(window->isVisible());
   auto* s=window->settings();QVERIFY(s);
   fixture.client.hold=[](const QString& m,const QJsonObject&){return m=="settings.save"||m=="settings.patch"||m=="settings.reorderProfiles";};
   auto st=s->saveViewState();auto dr=fixture.session.document();
   dr["captureDefaults"]=QJsonObject{{"destination","local"},{"profileId",QJsonValue::Null},{"publicationMode","default"}};
   st["draft"]=dr;st["dirty"]=true;
   QVERIFY(s->restoreViewState(st));
   const auto routeBlock=s->actionBlock("region",true);
   QVERIFY(routeBlock);QCOMPARE(routeBlock.tab,QStringLiteral("settings"));QCOMPARE(routeBlock.page,QStringLiteral("Output"));
   fixture.client.hold={};fixture.client.held.clear();
  }
  {
   // 4c. Unsaved destination reorder must stop even when each destination's fields match saved.
   ControlDevice device;UiControl control(device);UiApplicationController controller(fixture.session,control,{});
   device.send("activate",{{"view","destinations"}});
   MainWindow* window=mainWindow();QVERIFY(window);PUTGD_TRY_VERIFY(window->isVisible());
   auto* s=window->settings();QVERIFY(s);
   fixture.client.hold=[](const QString& m,const QJsonObject&){return m=="settings.reorderProfiles";};
   QJsonObject moved;QVERIFY(!s->moveSelectedDestination(-1,QStringLiteral("fallback-s3"),moved));
   const auto orderBlock=s->actionBlock("region",true);
   QVERIFY(orderBlock);QCOMPARE(orderBlock.tab,QStringLiteral("destinations"));
   fixture.client.hold={};fixture.client.held.clear();
  }
 }
};
QTEST_MAIN(UiApplicationTest)
#include "test_ui_application.moc"

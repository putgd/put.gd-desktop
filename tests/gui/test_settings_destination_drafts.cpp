#include "SettingsGuiFixture.h"
#include "core/Shorteners.h"
#include "storage/proton/ProtonProvider.h"
#include "storage/dav/DavCommon.h"
#include "storage/s3/S3Provider.h"
#include "storage/s3/R2Provider.h"
#include "storage/s3/R2Settings.h"
#include "storage/http/HttpImport.h"
#include "storage/http/HttpProvider.h"
#include "ui/CustomUploaderPanel.h"
#include "ui/Ui.h"
#include <QInputDialog>
#include <QListWidget>
#include <QTest>
#include <QTimer>
// Removing destinations, restored drafts and checkpoints, routes, and the R2 and custom uploader forms.
class SettingsGui:public QObject {
 Q_OBJECT
private slots:
 // Saving a shortener while a destination edit is in flight must not lose a
 // private draft or turn this window's own save into a conflict.
 void shortenerSavePreservesDestinationDraft(){
  struct TestStore final:CredentialStore {
   QList<QJsonObject> erased;
   void erase(const QString&,const QJsonObject& ref,std::function<void(Error)> reply) override {
    erased.append(ref);reply({});
   }
  } secrets;
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=threeDestinations();auto profiles=doc["profiles"].toArray();
  doc["clipboardShortener"]="team";
  doc["shorteners"]=QJsonArray{QJsonObject{{"id","team"},{"service","shlink"},{"label","Team"},{"baseUrl","https://short.example"}}};
  for(int i=0;i<2;++i){auto profile=profiles[i].toObject();profile["shortener"]="team";profiles[i]=profile;}
  doc["profiles"]=profiles;
  QVERIFY(service.save(doc,{}));
  UiSessionFixture fixture(service,secrets);
  fixture.client.hold=[](const QString& method,const QJsonObject&){return method=="settings.save";};
  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* secret=window.findChild<QLineEdit*>("credentialSecretKey");
  secret->setText("synthetic-pending-input");
  auto* label=window.findChild<QLineEdit*>("destinationLabel");
  label->setText("Renamed");QMetaObject::invokeMethod(label,"editingFinished");
  PUTGD_TRY_COMPARE(fixture.client.held.size(),qsizetype(1));
  auto* passphrase=window.findChild<QLineEdit*>("encryptedLinksPassphrase");
  passphrase->setText("synthetic-pending-passphrase");
  QVERIFY(window.settings()->showPage("Shorteners"));
  auto* list=window.findChild<QListWidget*>("savedShorteners");
  QCOMPARE(list->count(),1);list->itemClicked(list->item(0));
  window.findChild<QLineEdit*>("shortenerLabel")->setText("New name");
  auto* base=window.findChild<QLineEdit*>("shortenerBase");
  base->setText("https://new.example");base->textEdited(base->text());
  window.findChild<QPushButton*>("shortenerSave")->click();
  QCOMPARE(fixture.client.held.size(),qsizetype(1));
  QVERIFY(fixture.client.release());
  PUTGD_TRY_COMPARE(fixture.client.held.size(),qsizetype(1));
  QVERIFY(fixture.client.release());
  PUTGD_TRY_VERIFY(service.document()["shorteners"].toArray().first().toObject()["label"]=="New name"&&window.settings()->flushAutosave());
  const auto saved=service.document()["shorteners"].toArray().first().toObject();
  const auto oldKey=shorteners::reference(doc["shorteners"].toArray().first().toObject());
  QCOMPARE(secrets.erased,QList<QJsonObject>{oldKey});
  QCOMPARE(service.document()["clipboardShortener"].toString(),QString("team"));
  QCOMPARE(saved["id"].toString(),QString("team"));
  QCOMPARE(saved["baseUrl"].toString(),QString("https://new.example"));
  for(int i=0;i<2;++i)QCOMPARE(service.document()["profiles"].toArray().at(i).toObject()["shortener"].toString(),QString("team"));
  QCOMPARE(passphrase->text(),QString("synthetic-pending-passphrase"));
  window.findChild<QPushButton*>("shortenerRemove")->click();
  PUTGD_TRY_COMPARE(fixture.client.held.size(),qsizetype(1));
  QVERIFY(fixture.client.release());
  PUTGD_TRY_VERIFY(service.document()["shorteners"].toArray().isEmpty()&&window.settings()->flushAutosave());
  QVERIFY(!service.document().contains("clipboardShortener"));
  QCOMPARE(secrets.erased,(QList<QJsonObject>{oldKey,shorteners::reference(saved)}));
  for(int i=0;i<2;++i)QVERIFY(!service.document()["profiles"].toArray().at(i).toObject().contains("shortener"));
  QCOMPARE(passphrase->text(),QString("synthetic-pending-passphrase"));
  QCOMPARE(service.document()["profiles"].toArray().first().toObject()["label"].toString(),QString("Renamed"));
  QVERIFY(!window.settings()->saveViewState()["conflict"].toBool());
  QCOMPARE(secret->text(),QString("synthetic-pending-input"));
  QVERIFY(!QJsonDocument(service.document()).toJson().contains("synthetic-pending-input"));
 }
 // #1762: removing the default destination leaves no unsaved edits behind, so a change made
 // elsewhere afterwards updates the window quietly instead of showing "Settings changed elsewhere".
 void removingTheDefaultLeavesNothingUnsaved(){
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=threeDestinations();doc["captureDefaults"]=QJsonObject{{"destination","upload"},{"profileId","development-s3"},{"publicationMode","share"}};
  QVERIFY(service.save(doc,{}));
  UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);window.navigate("destinations");window.show();
  QTimer::singleShot(0,[]{for(auto* widget:QApplication::topLevelWidgets())if(auto* message=qobject_cast<QMessageBox*>(widget))message->button(QMessageBox::Yes)->click();});window.findChild<QPushButton*>("removeDestination")->click();
  PUTGD_TRY_VERIFY(!profileIds(service.document()).contains("development-s3")&&window.settings()->flushAutosave());
  auto elsewhere=service.document();auto preferences=elsewhere["preferences"].toObject();preferences["captureDelaySeconds"]=5;elsewhere["preferences"]=preferences;QVERIFY(service.save(elsewhere,service.revision()));
  QVERIFY(window.settings()->showPage("Capture"));
  auto* delay=window.settings()->findChild<QComboBox*>("captureDelaySeconds");QVERIFY(delay);
  PUTGD_TRY_COMPARE(delay->currentData().toInt(),5);
  PUTGD_VERIFY_STEADY(!window.settings()->saveViewState()["conflict"].toBool()&&!window.findChild<QWidget*>("destinationConflictBanner")->isVisible(),500);
 }
 // #3118: the page without destinations still says that removing the last one wasn't saved, and offers Retry saving.
 void unsavedRemovalOfTheLastDestinationIsShown(){
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(Settings::developmentTemplate(),{}));
  UiSessionFixture fixture(service,secrets);fixture.client.failOnce.insert("settings.save",Error{"config_unwritable","Synthetic refusal.",{}});
  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  QTimer::singleShot(0,[]{for(auto* widget:QApplication::topLevelWidgets())if(auto* message=qobject_cast<QMessageBox*>(widget))message->button(QMessageBox::Yes)->click();});window.findChild<QPushButton*>("removeDestination")->click();
  auto* status=window.findChild<QLabel*>("destinationStatus");auto* retry=window.findChild<QPushButton*>("retryDestinationAutosave");QVERIFY(status&&retry);
  PUTGD_TRY_VERIFY(window.findChild<QWidget*>("destinationStart")->isVisible()&&status->isVisible()&&status->text().contains("Synthetic refusal.")&&retry->isVisible());
  QCOMPARE(profileIds(service.document()).size(),1);
  retry->click();PUTGD_TRY_VERIFY(profileIds(service.document()).isEmpty()&&!retry->isVisible()&&status->text().isEmpty()&&window.findChild<QWidget*>("destinationStatusRow")->height()==0);
 }
 // #3080: a sign-out that a locked keychain refused leaves the login there, and only the destination can try
 // again: it stays. Any other failure still removes it, and says where the login may be.
 void lockedKeychainKeepsTheDestination_data(){
  QTest::addColumn<bool>("locked");
  QTest::newRow("nextcloud, locked")<<true;
  QTest::newRow("nextcloud, no keychain")<<false;
 }
 void lockedKeychainKeepsTheDestination(){
  QFETCH(bool,locked);
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=threeDestinations();auto profiles=doc["profiles"].toArray();auto profile=profiles[1].toObject();profile["provider"]="nextcloud";
  profile["settings"]=dav::defaults("nextcloud");profiles[1]=profile;
  doc["profiles"]=profiles;const auto saved=service.save(doc,{});QVERIFY2(saved,qPrintable(saved.error.message));
  UiSessionFixture fixture(service,secrets);int signOuts=0;QListWidget* list=nullptr;
  // Another destination is selected while it signs out.
  fixture.setup.setProviderSetup([&](const QString& kind,const Destination&,const QJsonObject&,auto reply,auto){if(kind!="signOut"){reply({},{});return;}
   ++signOuts;list->setCurrentRow(0);reply(locked?Error{"credential_access_denied","Synthetic lock",{{"locked",true}}}:Error{"credential_store_unavailable","Synthetic failure",{}},{});});
  MainWindow window(fixture.session);window.navigate("destinations");window.show();list=window.findChild<QListWidget*>("destinationList");list->setCurrentRow(1);
  QTimer::singleShot(0,[]{for(auto* widget:QApplication::topLevelWidgets())if(auto* message=qobject_cast<QMessageBox*>(widget))message->button(QMessageBox::Yes)->click();});window.findChild<QPushButton*>("removeDestination")->click();
  auto* status=window.findChild<QLabel*>("destinationStatus");QVERIFY(status);
  PUTGD_TRY_VERIFY(status->text().contains(locked?"wasn't removed":"may still be in the system keychain"));
  QCOMPARE(signOuts,1);
  if(!locked){
   PUTGD_TRY_VERIFY(!profileIds(service.document()).contains("synthetic-alternate"));
   PUTGD_VERIFY_STEADY(status->isVisible()&&status->text().contains("may still be in the system keychain"),500);
   return;
  }
  QCOMPARE(list->currentRow(),1);
  PUTGD_VERIFY_STEADY(profileIds(service.document()).contains("synthetic-alternate"),500);
 }
 // #3090: the saved login goes with the destination. A locked keychain keeps both, any other failure is said, and a
 // login that another destination uses stays, signed in.
 void removalDeletesTheSavedLogin_data(){
  QTest::addColumn<QString>("provider");QTest::addColumn<QString>("refusal");QTest::addColumn<bool>("shared");
  QTest::newRow("deleted")<<QString("s3")<<QString()<<false;
  QTest::newRow("locked")<<QString("s3")<<QString("credential_access_denied")<<false;
  QTest::newRow("shared Proton login")<<QString("proton-drive")<<QString()<<true;
 }
 void removalDeletesTheSavedLogin(){
  QFETCH(QString,provider);QFETCH(QString,refusal);QFETCH(bool,shared);const bool locked=refusal=="credential_access_denied";
  struct TestStore final:CredentialStore {
   QStringList deleted;Error refusal;
   void eraseEntry(const QString&,const QJsonObject& ref,std::function<void(Error)> reply)override{if(!refusal)deleted.append(ref["reference"].toString());reply(refusal);}
  } secrets;
  if(!refusal.isEmpty())secrets.refusal={refusal,"Synthetic refusal",{{"locked",locked}}};
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=threeDestinations();auto profiles=doc["profiles"].toArray();
  for(int i=0;i<profiles.size();++i){auto profile=profiles[i].toObject();
   if(i&&provider=="proton-drive"){profile["provider"]=provider;profile["settings"]=ProtonProvider::defaults();}
   profile["credentials"]=QJsonObject{{"mode","keychain"},{"reference",i&&shared?QString("putgd/shared"):"putgd/"+profile["id"].toString()}};profiles[i]=profile;}
  doc["profiles"]=profiles;const auto saved=service.save(doc,{});QVERIFY2(saved,qPrintable(saved.error.message));
  DestinationStatus written(dir.filePath("status.json"),service);written.keychainWritten("putgd/synthetic-alternate");written.keychainWritten("putgd/shared");
  UiSessionFixture fixture(service,secrets);fixture.setup.setDestinationStatus(&written);fixture.server.setDestinationStatus(&written);int signOuts=0;
  bool told=false;fixture.session.refreshSnapshot([&](Error error){told=!error;});PUTGD_TRY_VERIFY(told);
  fixture.setup.setProviderSetup([&](const QString& kind,const Destination& d,const QJsonObject&,auto reply,auto){
   signOuts+=kind=="signOut";QJsonObject result;
   if(kind=="forgetCredentials"){secrets.deleted.append(d.credentialReference["reference"].toString());result={{"deleted",true},{"revoked",false}};}
   reply({},result);});
  MainWindow window(fixture.session);window.navigate("destinations");window.show();window.findChild<QListWidget*>("destinationList")->setCurrentRow(1);
  QString asked;QTimer::singleShot(0,[&]{for(auto* widget:QApplication::topLevelWidgets())if(auto* message=qobject_cast<QMessageBox*>(widget)){asked=message->text()+message->informativeText();message->button(QMessageBox::Yes)->click();}});window.findChild<QPushButton*>("removeDestination")->click();
  QVERIFY(!asked.isEmpty());QCOMPARE(asked.contains("signed out at Proton"),provider=="proton-drive"&&!shared);
  auto* status=window.findChild<QLabel*>("destinationStatus");
  if(locked){
   PUTGD_TRY_VERIFY(status->text().contains("wasn't removed"));
   PUTGD_VERIFY_STEADY(profileIds(service.document()).contains("synthetic-alternate"),500);
   return;
  }
  PUTGD_TRY_VERIFY(!profileIds(service.document()).contains("synthetic-alternate"));
  QCOMPARE(secrets.deleted,refusal.isEmpty()&&!shared?QStringList{"putgd/synthetic-alternate"}:QStringList());QCOMPARE(signOuts,0);
 }
 // #3090: while settings changed elsewhere hold saving back, a removal may still be dropped by Reload: the login stays.
 void aConflictKeepsTheSavedLogin(){
  struct TestStore final:CredentialStore {
   int deleted=0;void eraseEntry(const QString&,const QJsonObject&,std::function<void(Error)> reply)override{++deleted;reply({});}
  } secrets;
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=threeDestinations();auto profiles=doc["profiles"].toArray();auto profile=profiles[1].toObject();profile["credentials"]=QJsonObject{{"mode","keychain"},{"reference","putgd/first"}};profiles[1]=profile;doc["profiles"]=profiles;QVERIFY(service.save(doc,{}));
  DestinationStatus written(dir.filePath("status.json"),service);written.keychainWritten("putgd/first");
  UiSessionFixture fixture(service,secrets);fixture.setup.setDestinationStatus(&written);fixture.server.setDestinationStatus(&written);
  fixture.client.hold=[](const QString& method,const QJsonObject&){return method=="settings.save";};
  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* label=window.findChild<QLineEdit*>("destinationLabel");label->setText("Renamed");emit label->editingFinished();PUTGD_TRY_VERIFY(!fixture.client.held.isEmpty());
  auto elsewhere=service.document();auto preferences=elsewhere["preferences"].toObject();preferences["captureDelaySeconds"]=5;elsewhere["preferences"]=preferences;QVERIFY(service.save(elsewhere,service.revision()));
  fixture.client.hold={};QVERIFY(fixture.client.release());auto* retry=window.findChild<QPushButton*>("retryDestinationAutosave");PUTGD_TRY_VERIFY(retry->isVisible());
  bool told=false;fixture.session.refreshSnapshot([&](Error error){told=!error;});PUTGD_TRY_VERIFY(told);
  window.findChild<QListWidget*>("destinationList")->setCurrentRow(1);
  QTimer::singleShot(0,[]{for(auto* widget:QApplication::topLevelWidgets())if(auto* message=qobject_cast<QMessageBox*>(widget))message->button(QMessageBox::Yes)->click();});window.findChild<QPushButton*>("removeDestination")->click();
  PUTGD_VERIFY_STEADY(!secrets.deleted&&profileIds(service.document()).contains("synthetic-alternate"),500);
 }
 // #3090: put.gd wrote the login of an imported custom uploader too, so it goes with the destination.
 void anImportedLoginIsKnownAsSavedByPutgd(){
  struct TestStore final:CredentialStore {void save(const QString&,const QJsonObject&,Credentials,std::function<void(Error)> reply)override{reply({});}} secrets;
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(threeDestinations(),{}));
  DestinationStatus written(dir.filePath("status.json"),service);UiSessionFixture fixture(service,secrets);fixture.server.setDestinationStatus(&written);
  fixture.server.setUploaderImport([&](const QJsonObject& params,JsonReply reply){http::importUploaderFile(service,secrets,params,std::move(reply));});
  QFile file(dir.filePath("uploader.sxcu"));QVERIFY(file.open(QIODevice::WriteOnly));
  file.write(QJsonDocument(QJsonObject{{"Version","17.0.0"},{"Name","Uploader"},{"DestinationType","ImageUploader"},{"RequestMethod","POST"},{"RequestURL","https://media.example.test/upload"},{"Headers",QJsonObject{{"Authorization","synthetic-value"}}},{"Body","MultipartFormData"},{"FileFormName","file"},{"URL","{json:url}"}}).toJson());file.close();
  QString id;Error failed;fixture.session.request("settings.importUploader",{{"path",file.fileName()},{"expectedRevision",service.revision()}},this,[&](Error error,QJsonObject result){failed=error;id=result["profileId"].toString();});
  PUTGD_TRY_VERIFY(!id.isEmpty()||failed);QVERIFY2(!failed,qPrintable(failed.message));
  QVERIFY(written.keychainSaved("putgd/http/"+id));
 }
 // #1704: removing the destination the default route uses falls back only the routes the file still
 // has on it when the removal is sent: a route changed elsewhere to another destination meanwhile
 // stays after Retry saving.
 void removalFallbackKeepsARouteChangedElsewhere(){
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(threeDestinations(),{}));
  QCOMPARE(service.document()["captureDefaults"].toObject()["profileId"].toString(),QString("development-s3"));
  UiSessionFixture fixture(service,secrets);fixture.client.hold=[](const QString& method,const QJsonObject&){return method=="settings.save";};
  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  // A rename of another destination is in flight, so the removal waits behind it.
  window.findChild<QListWidget*>("destinationList")->setCurrentRow(1);auto* label=window.findChild<QLineEdit*>("destinationLabel");label->setText("Renamed alternate");QMetaObject::invokeMethod(label,"editingFinished");
  PUTGD_TRY_COMPARE(fixture.client.held.size(),qsizetype(1));
  window.findChild<QListWidget*>("destinationList")->setCurrentRow(0);
  QTimer::singleShot(0,[]{for(auto* widget:QApplication::topLevelWidgets())if(auto* message=qobject_cast<QMessageBox*>(widget))message->button(QMessageBox::Yes)->click();});window.findChild<QPushButton*>("removeDestination")->click();
  // Elsewhere the default route moves to the third destination.
  auto elsewhere=service.document();auto capture=elsewhere["captureDefaults"].toObject();capture["profileId"]="synthetic-third";elsewhere["captureDefaults"]=capture;QVERIFY(service.save(elsewhere,service.revision()));
  QVERIFY(fixture.client.release());
  auto* retry=window.findChild<QPushButton*>("retryDestinationAutosave");PUTGD_TRY_VERIFY(retry->isVisible()&&window.findChild<QWidget*>("destinationConflictBanner")->isVisible());
  retry->click();
  PUTGD_TRY_VERIFY((fixture.client.release(),!profileIds(service.document()).contains("development-s3")&&service.document()["profiles"].toArray()[0].toObject()["label"]=="Renamed alternate"));
  PUTGD_VERIFY_STEADY((fixture.client.release(),service.document()["captureDefaults"].toObject()["profileId"]=="synthetic-third"),800);
 }
 // #1704: a destination added and removed before its add was sent leaves nothing to remove, so an
 // ID someone else uses meanwhile is never removed by Retry saving.
 void cancelledUnsentAddNeverRemovesAnotherDestination(){
  QTemporaryDir dir;CredentialStore secrets;S3Provider provider(secrets);SettingsService service(dir.filePath("config.json"),[&](auto,auto value){return provider.validateSettings(value);});QVERIFY(service.save(threeDestinations(),{}));
  UiSessionFixture fixture(service,secrets);fixture.client.hold=[](const QString& method,const QJsonObject&){return method=="settings.save";};
  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* list=window.findChild<QListWidget*>("destinationList");auto* label=window.findChild<QLineEdit*>("destinationLabel");
  list->setCurrentRow(0);label->setText("First renamed");QMetaObject::invokeMethod(label,"editingFinished");
  PUTGD_TRY_COMPARE(fixture.client.held.size(),qsizetype(1));
  auto* add=window.findChild<QAction*>("addS3");QVERIFY(add);
  QTimer::singleShot(0,[]{for(auto* widget:QApplication::topLevelWidgets())if(auto* dialog=qobject_cast<QInputDialog*>(widget)){dialog->setTextValue("Later");dialog->accept();}});add->trigger();
  QTimer::singleShot(0,[]{for(auto* widget:QApplication::topLevelWidgets())if(auto* message=qobject_cast<QMessageBox*>(widget))message->button(QMessageBox::Yes)->click();});window.findChild<QPushButton*>("removeDestination")->click();
  // Elsewhere, a destination with the ID the cancelled one had.
  auto elsewhere=service.document();auto profiles=elsewhere["profiles"].toArray();auto theirs=profiles[0].toObject();theirs["id"]="later";theirs["label"]="Theirs";theirs["credentials"]=QJsonObject{{"mode","keychain"},{"reference","putgd/later"}};profiles.append(theirs);elsewhere["profiles"]=profiles;QVERIFY(service.save(elsewhere,service.revision()));
  QVERIFY(fixture.client.release());
  auto* retry=window.findChild<QPushButton*>("retryDestinationAutosave");PUTGD_TRY_VERIFY(retry->isVisible());retry->click();
  PUTGD_TRY_VERIFY((fixture.client.release(),fixture.client.held.isEmpty()&&service.document()["profiles"].toArray()[0].toObject()["label"]=="First renamed"));
  PUTGD_VERIFY_STEADY((fixture.client.release(),profileIds(service.document()).contains("later")),800);
 }
 // #1704: a draft restored from a checkpoint, checkpointed again and restored again still replays
 // only its own changes, against the configuration it was first based on: a destination added
 // elsewhere meanwhile stays, and a destination added here whose ID was taken is saved anew.
 void twiceRestoredDraftReplaysOnlyItsOwnChanges(){
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(Settings::developmentTemplate(),{}));
  UiSessionFixture fixture(service,secrets);fixture.client.failOnce.insert("settings.save",Error{"synthetic_transport","Synthetic transport failure",{}});
  QJsonObject checkpoint;
  {MainWindow first(fixture.session);first.navigate("destinations");first.show();
   auto* add=first.findChild<QAction*>("addS3");QVERIFY(add);
   QTimer::singleShot(0,[]{for(auto* widget:QApplication::topLevelWidgets())if(auto* dialog=qobject_cast<QInputDialog*>(widget)){dialog->setTextValue("Later");dialog->accept();}});add->trigger();
   PUTGD_TRY_VERIFY(first.findChild<QPushButton*>("retryDestinationAutosave")->isVisible());
   first.findChild<QListWidget*>("destinationList")->setCurrentRow(0);auto* label=first.findChild<QLineEdit*>("destinationLabel");label->setText("Renamed here");QMetaObject::invokeMethod(label,"editingFinished");
   checkpoint=first.settings()->saveViewState();QVERIFY2(!checkpoint.contains("stateError"),qPrintable(checkpoint.value("stateError").toString()));}
  // Elsewhere: a destination added, and another one under the ID this window's new one has.
  auto elsewhere=service.document();auto profiles=elsewhere["profiles"].toArray();
  for(const auto* id:{"elsewhere-added","later"}){auto p=profiles.first().toObject();p["id"]=id;p["label"]=QString("Theirs ")+id;p["credentials"]=QJsonObject{{"mode","keychain"},{"reference",QString("putgd/")+id}};profiles.append(p);}
  elsewhere["profiles"]=profiles;QVERIFY(service.save(elsewhere,service.revision()));
  // A helper that restores a checkpoint has the current file already.
  PUTGD_TRY_COMPARE(fixture.session.revision(),service.revision());
  QJsonObject again;
  {MainWindow second(fixture.session);QVERIFY(second.settings()->restoreViewState(checkpoint));again=second.settings()->saveViewState();QVERIFY2(!again.contains("stateError"),qPrintable(again.value("stateError").toString()));}
  MainWindow third(fixture.session);QVERIFY(third.settings()->restoreViewState(again));third.navigate("destinations");third.show();
  auto* retry=third.findChild<QPushButton*>("retryDestinationAutosave");PUTGD_TRY_VERIFY(retry->isVisible());retry->click();
  const auto label=[&](const QString& id){for(const auto& value:service.document()["profiles"].toArray())if(value.toObject()["id"]==id)return value.toObject()["label"].toString();return QString();};
  PUTGD_TRY_VERIFY(label("development-s3")=="Renamed here"&&label("later-2")=="Later");
  PUTGD_VERIFY_STEADY(label("elsewhere-added")=="Theirs elsewhere-added"&&label("later")=="Theirs later",800);
 }
 // #1704: an older checkpoint has no base, and the file has changed since: Retry saving says the
 // changes can't be merged and writes nothing; the draft stays visible.
 void legacyCheckpointIsNotMergedIntoAChangedFile(){
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(Settings::developmentTemplate(),{}));
  UiSessionFixture fixture(service,secrets);fixture.client.failOnce.insert("settings.save",Error{"synthetic_transport","Synthetic transport failure",{}});
  QJsonObject checkpoint;
  {MainWindow first(fixture.session);first.navigate("destinations");first.show();auto* label=first.findChild<QLineEdit*>("destinationLabel");label->setText("Renamed here");QMetaObject::invokeMethod(label,"editingFinished");
   PUTGD_TRY_VERIFY(first.findChild<QPushButton*>("retryDestinationAutosave")->isVisible());checkpoint=first.settings()->saveViewState();QVERIFY(!checkpoint.contains("stateError"));}
  checkpoint.remove("baseDocument");
  auto elsewhere=service.document();auto preferences=elsewhere["preferences"].toObject();preferences["captureDelaySeconds"]=5;elsewhere["preferences"]=preferences;QVERIFY(service.save(elsewhere,service.revision()));
  const auto saved=service.document();
  PUTGD_TRY_COMPARE(fixture.session.revision(),service.revision());
  MainWindow second(fixture.session);QVERIFY(second.settings()->restoreViewState(checkpoint));second.navigate("destinations");second.show();
  auto* retry=second.findChild<QPushButton*>("retryDestinationAutosave");PUTGD_TRY_VERIFY(retry->isVisible());retry->click();
  auto* status=second.findChild<QLabel*>("settingsStatus");
  PUTGD_TRY_VERIFY(status->text().contains("can't be merged automatically")||second.findChild<Ui::Banner*>("destinationConflictBanner")->textLabel()->text().contains("can't be merged automatically"));
  PUTGD_VERIFY_STEADY(service.document()==saved&&second.findChild<QLineEdit*>("destinationLabel")->text()=="Renamed here",800);
 }
 // #1704 (Sol T6): removing the destination an explicit recording route uses leaves no route to it
 // behind: a later route edit doesn't queue one that would wait forever, and nothing stays unsaved.
 void removingRecordingDestinationStrandsNoRoute(){
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=threeDestinations();auto actions=doc["actions"].toObject();auto record=actions["record"].toObject();record["destination"]="upload";record["profileId"]="synthetic-third";actions["record"]=record;doc["actions"]=actions;
  {const auto saved=service.save(doc,{});QVERIFY2(saved,qPrintable(saved.error.message));}
  UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);window.navigate("destinations");window.show();
  window.findChild<QListWidget*>("destinationList")->setCurrentRow(2);
  QTimer::singleShot(0,[]{for(auto* widget:QApplication::topLevelWidgets())if(auto* message=qobject_cast<QMessageBox*>(widget))message->button(QMessageBox::Yes)->click();});window.findChild<QPushButton*>("removeDestination")->click();
  PUTGD_TRY_VERIFY(!profileIds(service.document()).contains("synthetic-third"));
  QVERIFY(window.settings()->showPage("Output"));
  auto* route=window.settings()->findChild<QComboBox*>("defaultCaptureDestination");route->setCurrentIndex(route->findData("synthetic-alternate"));
  PUTGD_TRY_COMPARE(service.document()["captureDefaults"].toObject()["profileId"].toString(),QString("synthetic-alternate"));
  PUTGD_TRY_VERIFY(window.settings()->flushAutosave()&&!window.settings()->actionSaveError());
  QCOMPARE(service.document()["actions"].toObject()["record"].toObject()["destination"].toString(),QString("local"));
 }
 // #1699 Q1: a destination another writer converted to Cloudflare R2 while this window showed it as
 // S3 is never converted back from here: an edit made in the stale form sends that edit, not the
 // whole old destination, even after the conflict and Retry saving.
 void conversionElsewhereIsNeverUndoneFromAStaleForm(){
  QTemporaryDir dir;CredentialStore secrets;auto s3=std::make_shared<S3Provider>(secrets);R2Provider r2(s3);
  SettingsService service(dir.filePath("config.json"),[&](const QString& id,const QJsonObject& value){return id==r2::providerId?r2.validateSettings(value):s3->validateSettings(value);});
  QVERIFY(service.save(Settings::developmentTemplate(),{}));
  UiSessionFixture fixture(service,secrets);fixture.client.hold=[](const QString& method,const QJsonObject&){return method=="settings.save";};
  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* label=window.findChild<QLineEdit*>("destinationLabel");auto* retry=window.findChild<QPushButton*>("retryDestinationAutosave");QVERIFY(label&&retry);
  label->setFocus();label->setText("Renamed once");emit label->editingFinished();
  PUTGD_TRY_VERIFY(!fixture.client.held.isEmpty());
  // Elsewhere: the destination becomes Cloudflare R2 while this window's rename is in flight.
  auto doc=service.document();auto profiles=doc["profiles"].toArray();auto profile=profiles[0].toObject();auto settings=r2::defaults();
  settings["accountId"]="0123456789abcdef0123456789abcdef";settings["bucket"]="elsewhere-bucket";profile["provider"]=r2::providerId;profile["settings"]=settings;profiles[0]=profile;doc["profiles"]=profiles;
  QVERIFY(service.save(doc,service.revision()));
  // The window learns of it as the resident's notice makes it: the accepted document is R2 now, while
  // the form still shows the S3 destination with this window's rename on top.
  fixture.client.hold={};QVERIFY(fixture.client.release());
  bool refreshed=false;fixture.session.refreshSnapshot([&](Error){refreshed=true;});PUTGD_TRY_VERIFY(refreshed);
  QCOMPARE(window.findChild<QComboBox*>("storageProvider")->currentData().toString(),QString("s3"));
  label->setFocus();label->setText("Renamed twice");emit label->editingFinished();
  PUTGD_TRY_VERIFY((retry->isVisible()?retry->click():void(),!retry->isVisible()&&window.settings()->flushAutosave()));
  const auto saved=service.document()["profiles"].toArray()[0].toObject();
  QCOMPARE(saved["provider"].toString(),r2::providerId);QCOMPARE(saved["settings"].toObject()["bucket"].toString(),QString("elsewhere-bucket"));
 }
 // #1678: an S3 destination on Cloudflare R2 becomes a Cloudflare R2 destination only when Move to
 // Cloudflare R2 is pressed, keeping its ID, routes and credentials; showing it saves nothing.
 void moveToCloudflareR2KeepsIdRoutesAndCredentials(){
  QTemporaryDir dir;CredentialStore secrets;auto s3=std::make_shared<S3Provider>(secrets);R2Provider r2(s3);
  SettingsService service(dir.filePath("config.json"),[&](const QString& id,const QJsonObject& value){return id==r2::providerId?r2.validateSettings(value):s3->validateSettings(value);});
  auto doc=Settings::developmentTemplate();auto profiles=doc["profiles"].toArray();auto profile=profiles[0].toObject();auto settings=profile["settings"].toObject();
  settings["endpoint"]="https://0123456789abcdef0123456789abcdef.eu.r2.cloudflarestorage.com";settings["region"]="Western North America (WNAM)";settings["bucket"]="lab-bucket";settings["aclMode"]="omit";settings["storageClass"]="STANDARD";
  // A Link domain S3 accepts (plain HTTP on loopback) and R2 refuses.
  settings["linkMode"]="public";settings["publicUrlBase"]="http://127.0.0.1:9000/pub";
  profile["settings"]=settings;profiles[0]=profile;doc["profiles"]=profiles;QVERIFY(service.save(doc,{}));
  auto before=service.document();
  UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* move=window.findChild<QPushButton*>("moveToCloudflareR2");QVERIFY(move);PUTGD_TRY_VERIFY(move->isVisibleTo(&window));
  PUTGD_COMPARE_STEADY(service.document(),before,300);
  // #1699 Q2: what R2 would refuse is said first and nothing moves, so the move never saves without it.
  move->click();
  PUTGD_COMPARE_STEADY(service.document(),before,300);
  QVERIFY2(window.findChild<QLabel*>("destinationStatus")->text().startsWith("Before moving to Cloudflare R2:"),qPrintable(window.findChild<QLabel*>("destinationStatus")->text()));
  auto* link=window.findChild<QLineEdit*>("s3PublicUrlBase");link->setFocus();link->setText("https://pub-0123456789abcdef.r2.dev");emit link->editingFinished();
  PUTGD_TRY_COMPARE(service.document()["profiles"].toArray()[0].toObject()["settings"].toObject()["publicUrlBase"].toString(),QString("https://pub-0123456789abcdef.r2.dev"));
  settings["publicUrlBase"]="https://pub-0123456789abcdef.r2.dev";before=service.document();
  move->click();
  const auto moved=[&]{return service.document()["profiles"].toArray()[0].toObject();};
  PUTGD_TRY_COMPARE(moved()["provider"].toString(),r2::providerId);
  QCOMPARE(moved()["id"],profile["id"]);QCOMPARE(moved()["label"],profile["label"]);QCOMPARE(moved()["credentials"],profile["credentials"]);
  QCOMPARE(service.document()["actions"],before["actions"]);
  QCOMPARE(moved()["settings"].toObject()["accountId"].toString(),QString("0123456789abcdef0123456789abcdef"));
  QCOMPARE(r2::s3Settings(moved()["settings"].toObject())["endpoint"],settings["endpoint"]);
  QVERIFY(!move->isVisibleTo(&window));
 }
 void customUploaderImportKeepsItsTokenOutOfSettingsAndCheckpoints(){
  const QByteArray token="PUTGD-SYNTHETIC-GUI-TOKEN-0123456789abcdef";
  QTemporaryDir dir;CredentialStore secrets;ProviderRegistry registry;
  registry.add("s3",std::make_shared<S3Provider>(secrets));registry.add("custom-http",std::make_shared<HttpUploaderProvider>(secrets));
  SettingsService service(dir.filePath("config.json"),[&](auto id,auto values){return registry.validate(id,values);},nullptr,[&](auto id,auto reference){return registry.validateCredentials(id,reference);});
  QVERIFY(service.save(Settings::developmentTemplate(),{}));
  UiSessionFixture fixture(service,secrets);fixture.setup.setNamedCredentials(http::namedCredentials);
  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* provider=window.findChild<QComboBox*>("storageProvider");
  QVERIFY(provider->findData("custom-http")>=0);
  provider->setCurrentIndex(provider->findData("custom-http"));
  const auto saved=[&]{return service.document()["profiles"].toArray()[0].toObject();};
  PUTGD_TRY_COMPARE(saved()["provider"].toString(),QString("custom-http"));
  // A new one is saved with its defaults and says what it still needs.
  QCOMPARE(saved()["settings"].toObject(),http::defaults());
  auto* panel=window.findChild<CustomUploaderPanel*>("customUploaderEditor");QVERIFY(panel&&panel->isVisible());
  QVERIFY(!window.findChild<QLineEdit*>("credentialAccessKey")->isVisible());
  auto* mode=window.findChild<QComboBox*>("credentialMode");mode->setCurrentIndex(mode->findData("session"));emit mode->activated(mode->currentIndex());
  PUTGD_TRY_COMPARE(saved()["credentials"].toObject()["mode"].toString(),QString("session"));
  // The file repeats its token in the deletion URL, as XBackBone's does.
  const QByteArray file="{\"Version\":\"16.1.0\",\"Name\":\"Lab media\",\"DestinationType\":\"ImageUploader, FileUploader\",\"RequestMethod\":\"POST\",\"RequestURL\":\"https://media.example.test/upload\",\"Body\":\"MultipartFormData\",\"Arguments\":{\"file\":\"{filename}\",\"token\":\""+token+"\"},\"FileFormName\":\"upload\",\"URL\":\"{json:url}\",\"DeletionURL\":\"{json:url}/delete/"+token+"\"}";
  QVERIFY(!panel->importBytes(file));
  // The notice says what happened and never repeats the file's Name (#1614).
  auto* notice=window.findChild<QLabel*>("uploaderNotice");QVERIFY(notice);
  QVERIFY2(notice->text().startsWith("Imported uploader.")&&!notice->text().contains("Lab media"),qPrintable(notice->text()));
  PUTGD_TRY_COMPARE(saved()["settings"].toObject()["requestUrl"].toString(),QString("https://media.example.test/upload"));
  const auto settings=saved()["settings"].toObject();
  QCOMPARE(settings["arguments"].toArray(),QJsonArray({QJsonObject{{"name","file"},{"secret",false},{"value","{filename}"}},QJsonObject{{"name","token"},{"secret",true}}}));
  QCOMPARE(settings["deletionUrl"].toString(),QString("{json:url}/delete/{secret:arguments/token}"));
  QCOMPARE(settings["accepts"].toArray(),QJsonArray({"image","file"}));
  // Held in the window, masked, and nowhere else.
  QCOMPARE(panel->typedSecrets().value("arguments/token"),QString::fromLatin1(token));
  auto* value=window.findChild<QLineEdit*>("uploaderFieldValue1");QVERIFY(value);
  QCOMPARE(value->echoMode(),QLineEdit::Password);
  QVERIFY(window.settings()->hasCredentialInputs());
  QFile config(dir.filePath("config.json"));QVERIFY(config.open(QIODevice::ReadOnly));QVERIFY(!config.readAll().contains(token));config.close();
  const auto checkpoint=window.settings()->saveViewState();
  QVERIFY2(!checkpoint.contains("stateError"),qPrintable(checkpoint.value("stateError").toString()));
  QVERIFY(!QJsonDocument(checkpoint).toJson().contains(token));
  QVERIFY(!QJsonDocument(panel->state()).toJson().contains(token));
  QCOMPARE(panel->missingSecrets(),QStringList());
  // Stored for the session: the field empties and shows the value as stored.
  auto* store=window.findChild<QPushButton*>("storeCredentials");PUTGD_TRY_VERIFY(store->isEnabled());store->click();
  PUTGD_TRY_VERIFY(panel->typedSecrets().isEmpty());
  QVERIFY(value->text().isEmpty());
  const auto cached=secrets.cached("development-s3",saved()["credentials"].toObject());
  QVERIFY(cached);QCOMPARE(cached->values.value("arguments/token"),QString::fromLatin1(token));
  QVERIFY(!window.settings()->hasCredentialInputs());
  QVERIFY(config.open(QIODevice::ReadOnly));QVERIFY(!config.readAll().contains(token));config.close();
  QVERIFY(!QJsonDocument(window.settings()->saveViewState()).toJson().contains(token));
  // Plain HTTP beyond loopback is refused beside the address until the destination allows it.
  auto* url=window.findChild<QLineEdit*>("uploaderUrl");url->setText("http://media.example.test/upload");emit url->editingFinished();
  auto* problem=window.findChild<QLabel*>("uploaderUrlError");QVERIFY(problem);
  PUTGD_TRY_VERIFY(problem->isVisible()&&problem->text().contains("plain HTTP"));
  QCOMPARE(saved()["settings"].toObject()["requestUrl"].toString(),QString("https://media.example.test/upload"));
  auto* allow=window.findChild<QCheckBox*>("uploaderAllowHttp");QVERIFY(allow->isVisible());allow->click();
  PUTGD_TRY_COMPARE(saved()["settings"].toObject()["requestUrl"].toString(),QString("http://media.example.test/upload"));
  QCOMPARE(saved()["settings"].toObject()["allowInsecureHttp"].toBool(),true);
  // The deletion URL names this value, so it cannot stop being a secret: the change is
  // refused beside the form and the saved row stays as it was.
  auto* secret=window.findChild<QCheckBox*>("uploaderFieldSecret1");secret->click();
  auto* refused=window.findChild<QLabel*>("uploaderSecretsError");QVERIFY(refused);
  PUTGD_TRY_VERIFY(refused->isVisible()&&refused->text().contains("isn't stored"));
  QCOMPARE(saved()["settings"].toObject()["arguments"].toArray()[1].toObject(),QJsonObject({{"name","token"},{"secret",true}}));
 }
};
QTEST_MAIN(SettingsGui)
#include "test_settings_destination_drafts.moc"

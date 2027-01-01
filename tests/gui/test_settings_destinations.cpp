#include "SettingsGuiFixture.h"
#include "fixtures/WheelProbe.h"
#include "app/DestinationStatus.h"
#include "core/DestinationCheck.h"
#include "storage/sftp/SftpProvider.h"
#include "storage/gcs/GcsProvider.h"
#include "storage/catbox/CatboxProvider.h"
#include "storage/s3/R2Settings.h"
#include "storage/s3/S3Provider.h"
#include <atomic>
#include <QAbstractScrollArea>
#include <QCryptographicHash>
#include <QInputDialog>
#include <QScrollBar>
#include <QSpinBox>
#include <QTimer>
namespace {
// One Cloudflare R2 destination with expiring links.
QJsonObject r2Destination(){
 auto doc=Settings::developmentTemplate();auto profile=doc["profiles"].toArray().first().toObject();auto settings=r2::defaults();
 settings["accountId"]="0123456789abcdef0123456789abcdef";settings["bucket"]="lab-bucket";
 profile["provider"]=r2::providerId;profile["settings"]=settings;profile["credentials"]=QJsonObject{{"mode","keychain"},{"reference","putgd/synthetic"}};
 doc["profiles"]=QJsonArray{profile};return doc;
}
}
// Destination edits, credentials and routes stay with the destination they belong to.
class SettingsGui:public QObject {
 Q_OBJECT
private slots:
 // #26, #2117: the wheel over safety-relevant closed controls scrolls the pane and never
 // changes encryption, provider, ACL, or link-mode values.
 void closedControlsLeaveTheWheelToThePane(){
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(threeDestinations(),{}));
  CredentialStore secrets;UiSessionFixture fixture(service,secrets);
  // A passed encryption check, so the Encrypted links choice is enabled as it was where #2117 was found.
  DestinationStatus checks(dir.filePath("destination-status.json"),service);fixture.server.setDestinationStatus(&checks);
  const auto first=service.document()["profiles"].toArray().first().toObject();
  checks.encryptChecked(first["id"].toString(),destinationcheck::fingerprint(first),true,{});fixture.session.invalidate();
  MainWindow window(fixture.session);window.resize(960,560);window.navigate("destinations");window.show();
  QVERIFY(putgd::test::waitForWindowExposed(&window));
  auto* encrypted=window.findChild<QComboBox*>("encryptedLinksMode");QVERIFY(encrypted);
  PUTGD_TRY_VERIFY(encrypted->isEnabled());QCOMPARE(encrypted->currentData().toString(),QString("off"));
  QScrollBar* page=nullptr;for(auto* p=encrypted->parentWidget();p&&!page;p=p->parentWidget())if(auto* area=qobject_cast<QAbstractScrollArea*>(p))page=area->verticalScrollBar();
  QVERIFY(page&&page->maximum()>0);page->setValue(page->minimum());
  putgd::test::wheelOver(encrypted,-120);
  QCOMPARE(encrypted->currentData().toString(),QString("off"));QVERIFY(page->value()>page->minimum());
  for(const auto* name:{"storageProvider","s3AclMode","b2LinkMode"}){
   auto* combo=window.findChild<QComboBox*>(name);
   QVERIFY2(combo&&combo->isEnabled()&&combo->count()>=2,name);
   const int before=combo->currentIndex();
   putgd::test::wheelOver(combo,-120);
   QCOMPARE(combo->currentIndex(),before);
  }
  auto* linkDays=window.findChild<QSpinBox*>("b2LinkDays");QVERIFY(linkDays);
  const int beforeDays=linkDays->value();
  putgd::test::wheelOver(linkDays,-120);
  QCOMPARE(linkDays->value(),beforeDays);
 }
 // Each setting that says where R2 requests go, what a key may reach or which link was opened, and the keys.
 void r2ConnectionChangesNeedANewTest(){
  const auto profile=r2Destination()["profiles"].toArray().first().toObject();const auto before=destinationcheck::fingerprint(profile);
  for(const auto& [key,value]:std::initializer_list<std::pair<const char*,const char*>>{{"accountId","fedcba9876543210fedcba9876543210"},{"jurisdiction","eu"},{"bucket","other-bucket"},{"objectPrefix","shots"},{"linkMode","public"},{"publicUrlBase","https://cdn.example.com"}}){
   auto changed=profile;auto settings=changed["settings"].toObject();settings[key]=value;changed["settings"]=settings;QVERIFY2(destinationcheck::fingerprint(changed)!=before,key);
  }
  auto keys=profile;keys["credentials"]=QJsonObject{{"mode","keychain"},{"reference","putgd/other"}};QVERIFY(destinationcheck::fingerprint(keys)!=before);
 }
 // #4301: a check an earlier version recorded, by every setting, still counts after the update, also
 // once link validity changes and put.gd restarts. One made for another bucket doesn't.
 void r2ChecksFromAnEarlierVersionStillCount(){
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(r2Destination(),{}));
  const auto saved=[&]{return service.document()["profiles"].toArray().first().toObject();};const auto id=saved()["id"].toString();const auto path=dir.filePath("destination-status.json");
  const auto earlier=[&](const QJsonObject& settings){return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(QJsonObject{{"provider","cloudflare-r2"},{"settings",settings},{"credentials",saved()["credentials"]}}).toJson(QJsonDocument::Compact),QCryptographicHash::Sha256).toHex());};
  const auto write=[&](const QString& fingerprint){QFile file(path);return file.open(QIODevice::WriteOnly|QIODevice::Truncate)&&file.write(QJsonDocument(QJsonObject{{"schemaVersion",1},{"credentialRevisions",QJsonObject{{id,2}}},{"keychainEntries",QJsonArray{"putgd/synthetic"}},
   {"destinations",QJsonObject{{id,QJsonObject{{"state","passed"},{"source","test"},{"fingerprint",fingerprint},{"credentialRevision",2}}}}},{"encryptChecks",QJsonObject{{id,QJsonObject{{"passed",true},{"reason",""},{"fingerprint",fingerprint},{"credentialRevision",2}}}}}}).toJson())>0;};
  const auto states=[&]{DestinationStatus checks(path,service);checks.load();return QStringList{checks.publicJson()[id].toObject()["state"].toString(),checks.encryptCheck(id)["state"].toString()};};
  QVERIFY(write(earlier(saved()["settings"].toObject())));QCOMPARE(states(),QStringList({"passed","passed"}));
  auto doc=service.document();auto profile=saved();auto settings=profile["settings"].toObject();settings["linkValidityDays"]=3;profile["settings"]=settings;doc["profiles"]=QJsonArray{profile};QVERIFY(service.save(doc,service.revision()));
  QCOMPARE(states(),QStringList({"passed","passed"}));
  settings["bucket"]="other-bucket";QVERIFY(write(earlier(settings)));QCOMPARE(states(),QStringList({"untested","changed"}));
 }
 // Moving a destination keeps its unstored credential input and every action's route.
 void reorderingDestinationsKeepsSelectionEditsAndRouting(){
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(threeDestinations(),{}));
  auto routing=[&]{auto doc=service.document();doc.remove("profiles");return doc;};const auto routes=routing();
  CredentialStore secrets;UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* list=window.findChild<QListWidget*>("destinationList");auto* down=window.findChild<QAction*>("moveDestinationDown");QVERIFY(list&&down);
  list->setCurrentRow(1);auto* access=window.findChild<QLineEdit*>("credentialAccessKey");access->setText("SYNTHETICACCESSKEY");
  down->trigger();
  QCOMPARE(list->currentRow(),2);QCOMPARE(window.findChild<QLineEdit*>("destinationId")->text(),QString("synthetic-alternate"));QCOMPARE(access->text(),QString("SYNTHETICACCESSKEY"));
  PUTGD_TRY_COMPARE(profileIds(service.document()),QStringList({"development-s3","synthetic-third","synthetic-alternate"}));
  QCOMPARE(routing(),routes);QCOMPARE(service.snapshot().actions["clipboard"].profileId,QString("synthetic-third"));
 }
 // #1871: a pasted sftp:// address saves as Server, User and Folder on server, never as one Server
 // that would send the user's key to a host named "alice@…"; Store keeps the password under its
 // own name and the untyped passphrase empty, so neither answers the other's prompt.
 void sftpPasteFillsItsFieldsAndStoresTheSecretsByName(){
  QTemporaryDir dir;CredentialStore secrets;ProviderRegistry registry;registry.add("s3",std::make_shared<S3Provider>(secrets));registry.add("sftp",std::make_shared<SftpProvider>(secrets,dir.filePath("known_hosts")));
  SettingsService service(dir.filePath("config.json"),[&](auto id,auto values){return registry.validate(id,values);},nullptr,[&](auto id,auto reference){return registry.validateCredentials(id,reference);});QVERIFY(service.save(Settings::developmentTemplate(),{}));
  UiSessionFixture fixture(service,secrets);fixture.setup.setNamedCredentials(sftp::namedCredentials);MainWindow window(fixture.session);window.navigate("destinations");window.show();
  const auto saved=[&]{return service.document()["profiles"].toArray()[0].toObject();};
  auto* provider=window.findChild<QComboBox*>("storageProvider");provider->setCurrentIndex(provider->findData("sftp"));
  PUTGD_TRY_COMPARE(saved()["provider"].toString(),QString("sftp"));
  auto* server=window.findChild<QLineEdit*>("sftpServer");QVERIFY(server);
  server->setFocus();server->setText("sftp://alice@files.example.com:2222/srv/www/shots");emit server->textEdited(server->text());
  PUTGD_TRY_VERIFY(saved()["settings"].toObject()["server"]=="files.example.com:2222"&&saved()["settings"].toObject()["user"]=="alice"&&saved()["settings"].toObject()["folder"]=="/srv/www/shots");
  QCOMPARE(server->text(),QString("files.example.com:2222"));
  auto* password=window.findChild<QLineEdit*>("sftpPassword");QVERIFY(password);password->setText("synthetic-catalog-password");
  auto* store=window.findChild<QPushButton*>("storeCredentials");PUTGD_TRY_VERIFY(window.settings()->flushAutosave()&&store->isVisible()&&store->isEnabled());store->click();
  const auto stored=[&]{return secrets.cached(saved()["id"].toString(),saved()["credentials"].toObject());};
  PUTGD_TRY_VERIFY(stored().has_value());
  QCOMPARE(stored()->values.value("password"),QString("synthetic-catalog-password"));
  QVERIFY(stored()->values.contains("passphrase")&&stored()->values.value("passphrase").isEmpty());
  PUTGD_TRY_VERIFY(password->text().isEmpty());
 }
 void removingDestinationBeforeDebounceNeverAppliesItsEditToNextDestination(){
  QTemporaryDir dir;CredentialStore secrets;S3Provider provider(secrets);SettingsService service(dir.filePath("config.json"),[&](auto,auto value){return provider.validateSettings(value);});auto doc=Settings::developmentTemplate();auto profiles=doc["profiles"].toArray();auto second=profiles[0].toObject();second["id"]="second-destination";second["label"]="Second destination";auto fields=second["settings"].toObject();fields["bucket"]="second-bucket";second["settings"]=fields;profiles.append(second);doc["profiles"]=profiles;QVERIFY(service.save(doc,{}));UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);window.navigate("destinations");window.show();window.findChild<QLineEdit*>("s3Bucket")->setText("edited-first-bucket");QMetaObject::invokeMethod(window.findChild<QLineEdit*>("s3Bucket"),"editingFinished");QTimer::singleShot(0,[]{for(auto* widget:QApplication::topLevelWidgets())if(auto* dialog=qobject_cast<QMessageBox*>(widget))dialog->button(QMessageBox::Yes)->click();});window.findChild<QPushButton*>("removeDestination")->click();PUTGD_TRY_COMPARE(service.document()["profiles"].toArray().size(),1);QCOMPARE(service.document()["profiles"].toArray()[0].toObject(),second);
 }
 // #3105: Settings closed with a refused value and opened again says why it isn't saved, and the saved destination
 // stays in use until the rest is typed. The destination was just switched to another service.
 void aHeldBackValueIsNamedAfterReopening(){
  QTemporaryDir dir;CredentialStore secrets;S3Provider s3(secrets);std::atomic<bool> tried=false;
  SettingsService service(dir.filePath("config.json"),[&](auto id,auto value){if(value["bucket"].toString()=="sy")tried=true;return id==gcs::providerId?gcs::validateSettings(value):s3.validateSettings(value);});
  QVERIFY(service.save(Settings::developmentTemplate(),{}));
  const auto saved=[&]{return service.document()["profiles"].toArray()[0].toObject();};const auto before=saved();
  UiSessionFixture fixture(service,secrets);QJsonObject closed;QString message;
  const auto type=[](MainWindow& window,const QString& text){auto* bucket=window.findChild<QLineEdit*>("s3Bucket");bucket->setFocus();bucket->setText(text);emit bucket->textEdited(text);};
  {MainWindow window(fixture.session);window.navigate("destinations");window.show();
   auto* kind=window.findChild<QComboBox*>("storageProvider");kind->setCurrentIndex(kind->findData(gcs::providerId));type(window,"sy");
   PUTGD_TRY_VERIFY(tried&&window.settings()->flushAutosave());message=window.findChild<QLabel*>("destinationStatus")->text();QVERIFY(!message.isEmpty());
   closed=window.settings()->saveViewState();QVERIFY2(!closed.contains("stateError"),qPrintable(closed.value("stateError").toString()));}
  QCOMPARE(saved(),before);
  MainWindow window(fixture.session);QVERIFY(window.settings()->restoreViewState(closed));window.navigate("destinations");window.show();
  auto* status=window.findChild<QLabel*>("destinationStatus");QCOMPARE(window.findChild<QLineEdit*>("s3Bucket")->text(),QString("sy"));
  PUTGD_TRY_COMPARE(status->text(),message);QCOMPARE(saved(),before);
  type(window,"synthetic-shots");
  PUTGD_TRY_COMPARE(saved()["settings"].toObject()["bucket"].toString(),QString("synthetic-shots"));QCOMPARE(saved()["provider"].toString(),gcs::providerId);
  PUTGD_TRY_COMPARE(status->text(),QString());
 }
 // #3105: a destination switched to another service, then removed elsewhere while Settings is closed, isn't added
 // again by Retry saving.
 void aSwitchedDestinationRemovedElsewhereStaysRemoved(){
  QTemporaryDir dir;CredentialStore secrets;S3Provider s3(secrets);std::atomic<bool> tried=false,refuse=true;
  SettingsService service(dir.filePath("config.json"),[&](auto id,auto value){if(id==gcs::providerId&&refuse){tried=true;return Error{"gcs_settings_invalid","Refused by this test",{{"field","bucket"}}};}return id==gcs::providerId?gcs::validateSettings(value):s3.validateSettings(value);});
  auto doc=Settings::developmentTemplate();auto profiles=doc["profiles"].toArray();auto second=profiles[0].toObject();second["id"]="second";second["label"]="Second";profiles.append(second);doc["profiles"]=profiles;QVERIFY(service.save(doc,{}));
  UiSessionFixture fixture(service,secrets);QJsonObject closed;
  {MainWindow window(fixture.session);window.navigate("destinations");window.show();
   window.findChild<QComboBox*>("destinationProfile")->setCurrentIndex(1);
   auto* kind=window.findChild<QComboBox*>("storageProvider");kind->setCurrentIndex(kind->findData(gcs::providerId));
   auto* bucket=window.findChild<QLineEdit*>("s3Bucket");bucket->setFocus();bucket->setText("synthetic-later");emit bucket->textEdited(bucket->text());
   PUTGD_TRY_VERIFY(tried&&window.settings()->flushAutosave());closed=window.settings()->saveViewState();QVERIFY2(!closed.contains("stateError"),qPrintable(closed.value("stateError").toString()));}
  refuse=false;auto without=service.document();profiles=without["profiles"].toArray();QCOMPARE(profiles.size(),2);profiles.removeAt(1);without["profiles"]=profiles;QVERIFY(service.save(without,service.revision()));
  UiSessionFixture reopened(service,secrets);MainWindow window(reopened.session);QVERIFY(window.settings()->restoreViewState(closed));window.navigate("destinations");window.show();
  auto* retry=window.findChild<QPushButton*>("retryDestinationAutosave");PUTGD_TRY_VERIFY(retry->isVisible());retry->click();
  PUTGD_TRY_VERIFY(window.settings()->flushAutosave()&&retry->isHidden());QCOMPARE(service.document()["profiles"].toArray().size(),1);
 }
 // #1701: a Region that can't be saved on one destination never stops another from saving. The
 // new destination saves, the first keeps its accepted Region, and the footer names the first.
 void unsavableRegionNeverBlocksAnotherDestination(){
  QTemporaryDir dir;CredentialStore secrets;S3Provider provider(secrets);SettingsService service(dir.filePath("config.json"),[&](auto,auto value){return provider.validateSettings(value);});QVERIFY(service.save(Settings::developmentTemplate(),{}));
  const auto first=service.document()["profiles"].toArray()[0].toObject();
  UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* region=window.findChild<QLineEdit*>("s3Region");QVERIFY(region);region->setText("Western North America (WNAM)");QMetaObject::invokeMethod(region,"editingFinished");
  auto* add=window.findChild<QAction*>("addS3");QVERIFY(add);
  QTimer::singleShot(0,[]{for(auto* widget:QApplication::topLevelWidgets())if(auto* dialog=qobject_cast<QInputDialog*>(widget)){dialog->setTextValue("Second");dialog->accept();}});add->trigger();
  auto* bucket=window.findChild<QLineEdit*>("s3Bucket");bucket->setText("second-bucket");QMetaObject::invokeMethod(bucket,"editingFinished");
  const auto profiles=[&]{return service.document()["profiles"].toArray();};
  PUTGD_TRY_VERIFY(profiles().size()==2&&profiles()[1].toObject()["settings"].toObject()["bucket"]=="second-bucket");
  QCOMPARE(profiles()[0].toObject()["settings"].toObject()["region"],first["settings"].toObject()["region"]);
  auto* footer=window.findChild<QLabel*>("settingsStatus");QVERIFY(footer);
  PUTGD_TRY_VERIFY2(footer->text().startsWith(first["label"].toString()+" wasn't saved:"),qPrintable(footer->text()));
 }
 // #1704: after a conflict with a configuration file the resident refuses, Retry saving keeps
 // saving stopped and the file as it is: that file's revision never lets the queued edit replace it.
 void retryNeverOverwritesARefusedFile(){
  QTemporaryDir dir;CredentialStore secrets;S3Provider provider(secrets);const auto path=dir.filePath("config.json");
  SettingsService service(path,[&](auto,auto value){return provider.validateSettings(value);});QVERIFY(service.save(Settings::developmentTemplate(),{}));
  UiSessionFixture fixture(service,secrets);fixture.client.hold=[](const QString& method,const QJsonObject&){return method=="settings.save";};
  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* label=window.findChild<QLineEdit*>("destinationLabel");label->setText("Renamed here");QMetaObject::invokeMethod(label,"editingFinished");
  PUTGD_TRY_COMPARE(fixture.client.held.size(),qsizetype(1));
  // Edited elsewhere into a file the resident refuses.
  auto refused=service.document();auto profiles=refused["profiles"].toArray();auto profile=profiles[0].toObject();auto fields=profile["settings"].toObject();fields["bucket"]="x";profile["settings"]=fields;profile["label"]="Edited elsewhere";profiles[0]=profile;refused["profiles"]=profiles;
  {QFile file(path);QVERIFY(file.open(QIODevice::WriteOnly|QIODevice::Truncate));file.write(QJsonDocument(refused).toJson());}
  QFile read(path);QVERIFY(read.open(QIODevice::ReadOnly));const auto written=read.readAll();read.close();
  QVERIFY(fixture.client.release());
  auto* retry=window.findChild<QPushButton*>("retryDestinationAutosave");auto* banner=window.findChild<QWidget*>("destinationConflictBanner");auto* fileLine=window.findChild<QLabel*>("destinationConfigFileError");QVERIFY(retry&&banner&&fileLine);
  PUTGD_TRY_VERIFY(banner->isVisible()&&retry->isVisible());
  retry->click();
  PUTGD_TRY_VERIFY(fileLine->isVisible()&&fileLine->text().startsWith("Couldn't load the configuration file"));
  PUTGD_VERIFY_STEADY(banner->isVisible()&&fixture.client.held.isEmpty(),800);
  QVERIFY(read.open(QIODevice::ReadOnly));QCOMPARE(read.readAll(),written);
 }
 // Catbox: userhash stays masked and never leaves the window into command state, view state, or config.
 void catboxAndLitterboxFormsDiscloseAndKeepTheUserhashInside(){
  QTemporaryDir dir;CredentialStore secrets;CatboxProvider catboxHost(secrets,catbox::catboxId);S3Provider s3(secrets);
  SettingsService service(dir.filePath("config.json"),[&](const QString& provider,const QJsonObject& value){
   return provider==catbox::catboxId?catboxHost.validateSettings(value):s3.validateSettings(value);
  });
  QVERIFY(service.save(Settings::developmentTemplate(),{}));
  UiSessionFixture fixture(service,secrets);
  fixture.setup.setNamedCredentials(catbox::namedCredentials);
  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* settings=window.settings();QVERIFY(settings);
  const auto drive=[&](const QJsonObject& cmd,QJsonObject& out){
   Error err;settings->catboxCommand(cmd,[&out,&err](Error e,QJsonObject r){err=e;out=r;});
   QVERIFY2(!err,qPrintable(err.code+": "+err.message));
  };
  QJsonObject state;
  drive({{"action","add"},{"label","Catbox"}},state);
  QCOMPARE(state["credentialsShown"].toBool(true),false);
  auto* encryptSection=window.findChild<QWidget*>("encryptedLinksSection");
  if(encryptSection)QVERIFY(!encryptSection->isVisibleTo(&window));
  drive({{"action","set"},{"field","uploads"},{"value","userhash"}},state);
  PUTGD_TRY_VERIFY([&]{QJsonObject s;drive({{"action","inspect"}},s);return s["credentialsShown"].toBool();}());
  auto* input=window.findChild<QLineEdit*>("catboxUserhash");QVERIFY(input&&input->isVisibleTo(&window));
  QCOMPARE(input->echoMode(),QLineEdit::Password);
  const QString typed="SyntheticUserhash0123456789";
  input->setText(typed);
  drive({{"action","inspect"}},state);
  QVERIFY(state["hasUserhashInput"].toBool());
  QVERIFY(state["userhashInputValid"].toBool());
  QVERIFY(!QJsonDocument(state).toJson().contains(typed.toUtf8()));
  QVERIFY(!QJsonDocument(settings->saveViewState()).toJson().contains(typed.toUtf8()));
  QVERIFY(!QJsonDocument(service.document()).toJson().contains(typed.toUtf8()));
 }
 // #4393: pasting userinfo into SFTP Link address warns, then clearing/replacing Link address or
 // switching to another SFTP destination clears the warning and invalid state.
 void sftpLinkAddressUserInfoWarningClearsAndDoesNotBleed(){
  QTemporaryDir dir;CredentialStore secrets;ProviderRegistry registry;registry.add("sftp",std::make_shared<SftpProvider>(secrets,dir.filePath("known_hosts")));
  SettingsService service(dir.filePath("config.json"),[&](auto id,auto values){return registry.validate(id,values);},nullptr,[&](auto id,auto reference){return registry.validateCredentials(id,reference);});
  auto doc=Settings::defaults();
  const QJsonObject creds{{"mode","session"},{"reference",QJsonValue::Null}};
  doc["profiles"]=QJsonArray{
   QJsonObject{{"id","sftp-one"},{"label","SFTP One"},{"provider","sftp"},{"settings",QJsonObject{{"server","files1.example.com"},{"user","alice"},{"folder","shots"},{"publicUrlBase",QJsonValue::Null},{"hostKeyFingerprint",QJsonValue::Null}}},{"credentials",creds}},
   QJsonObject{{"id","sftp-two"},{"label","SFTP Two"},{"provider","sftp"},{"settings",QJsonObject{{"server","files2.example.com"},{"user","bob"},{"folder","shots"},{"publicUrlBase",QJsonValue::Null},{"hostKeyFingerprint",QJsonValue::Null}}},{"credentials",creds}},
  };
  QVERIFY(service.save(doc,{}));
  UiSessionFixture fixture(service,secrets);fixture.setup.setNamedCredentials(sftp::namedCredentials);
  fixture.setup.setProviderSetup([](const QString&,const Destination&,const QJsonObject&,JsonReply reply,auto){reply({},{{"line","Connects as alice"}});});
  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* list=window.findChild<QListWidget*>("destinationList");
  auto* link=window.findChild<QLineEdit*>("sftpPublicUrlBase");
  auto* error=window.findChild<QLabel*>("sftpPublicUrlBaseError");
  QVERIFY(list&&link&&error);
  const auto pasteUserInfo=[&]{
   link->setFocus();link->setText("https://user:pass@files.example.com/shots/");emit link->textEdited(link->text());
   QCOMPARE(link->text(),QString("https://files.example.com/shots/"));
   QVERIFY(error->isVisible()&&error->text().contains("user name or password"));
   QVERIFY(link->property("invalid").toBool());
  };

  // 1. Pasting userinfo warns, then switching to a second SFTP destination clears the warning.
  pasteUserInfo();
  list->setCurrentRow(1);
  PUTGD_TRY_COMPARE(window.findChild<QLineEdit*>("destinationId")->text(),QString("sftp-two"));
  QVERIFY(!error->isVisible());QCOMPARE(error->text(),QString());QVERIFY(!link->property("invalid").toBool());

  // 2. Back on the first destination, pasting userinfo then clearing Link address clears the warning.
  list->setCurrentRow(0);
  PUTGD_TRY_COMPARE(window.findChild<QLineEdit*>("destinationId")->text(),QString("sftp-one"));
  pasteUserInfo();
  link->setText("");emit link->textEdited("");emit link->editingFinished();
  QVERIFY(!error->isVisible());QCOMPARE(error->text(),QString());QVERIFY(!link->property("invalid").toBool());

  // 3. Pasting userinfo then replacing Link address with a clean address clears the warning too.
  pasteUserInfo();
  link->setText("https://cdn.example.com/shots/");emit link->textEdited(link->text());emit link->editingFinished();
  QVERIFY(!error->isVisible());QCOMPARE(error->text(),QString());QVERIFY(!link->property("invalid").toBool());
 }
};
QTEST_MAIN(SettingsGui)
#include "test_settings_destinations.moc"

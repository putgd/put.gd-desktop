#include "SettingsGuiFixture.h"
#include "fixtures/Parts.h"
#include "Announcements.h"
#include "storage/b2/B2Common.h"
#include "storage/s3/R2Settings.h"
#include "storage/s3/S3Provider.h"
#include "storage/sftp/SftpCommon.h"
#include "storage/gcs/GcsCommon.h"
#include "storage/http/HttpCommon.h"
#include "storage/http/HttpImport.h"
#include "storage/catbox/CatboxCommon.h"
#include "storage/dav/DavCommon.h"
#include "storage/dropbox/DropboxCommon.h"
#include "storage/gdrive/GDriveCommon.h"
#include "storage/imgur/ImgurCommon.h"
#include "storage/proton/ProtonRules.h"
#include "storage/uguu/UguuCommon.h"
#include "ui/Ui.h"
#include "ui/ViewState.h"
#include "ui/CustomUploaderPanel.h"
#include "ui/EncryptedLinksPanel.h"
#include "app/DestinationStatus.h"
#include "app/ErrorLog.h"
#include "app/SetupService.h"
#include "core/DestinationCheck.h"
#include <QAccessible>
#include <QFormLayout>
#include <QHash>
#include <QHBoxLayout>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QSet>
#include <QScrollBar>
#include <QToolButton>
#include <QTabBar>
#include <QTabWidget>
#include <QToolTip>
#include <QTreeWidget>
// Secrets typed, stored or revealed in Settings never reach the configuration,
// saved view state, a credential hint reply or another destination.
class SettingsGui:public QObject {
 Q_OBJECT
private slots:
 void destinationsUseFriendlyEnumsAndKeepCredentialsOutOfConfigAndCheckpoint(){
  QTemporaryDir dir;CredentialStore secrets;S3Provider s3(secrets);SettingsService service(dir.filePath("config.json"),[&](auto,auto settings){return s3.validateSettings(settings);});QVERIFY(service.save(Settings::developmentTemplate(),{}));UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);window.navigate("destinations");window.show();
  window.findChild<QLineEdit*>("credentialSecretKey")->setText("synthetic-never-export-me");window.findChild<QLineEdit*>("credentialAccessKey")->setText("synthetic-access");
  const auto encoded=QJsonDocument(window.settings()->saveViewState()).toJson();QVERIFY(!encoded.contains("synthetic-never-export-me"));QVERIFY(!encoded.contains("synthetic-access"));QVERIFY(!QJsonDocument(window.saveViewState()).toJson().contains("synthetic-never-export-me"));
  PUTGD_VERIFY_STEADY(!QJsonDocument(service.document()).toJson().contains("synthetic-never-export-me"),50);
 }
 void storedCredentialHintsNeverExportFullKeysOrOverwriteInputs(){
  QTemporaryDir dir;CredentialStore secrets;S3Provider s3(secrets);auto doc=Settings::developmentTemplate();auto profiles=doc["profiles"].toArray();auto profile=profiles[0].toObject();profile["credentials"]=QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}};profiles[0]=profile;doc["profiles"]=profiles;SettingsService service(dir.filePath("config.json"),[&](auto,auto value){return s3.validateSettings(value);});QVERIFY(service.save(doc,{}));secrets.setSession("development-s3",{"AKIA-synthetic-full-access","synthetic-full-secret","synthetic-token"});UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);window.navigate("destinations");auto* hint=window.findChild<QLabel*>("storedCredentialHint");PUTGD_TRY_VERIFY(hint->text().contains("AKIA"));
  QVERIFY(!hint->text().contains("synthetic-full-access"));QVERIFY(window.findChild<QLineEdit*>("credentialAccessKey")->text().isEmpty());QVERIFY(window.findChild<QLineEdit*>("credentialSecretKey")->text().isEmpty());
  const auto state=QJsonDocument(window.settings()->saveViewState()).toJson();QVERIFY(!state.contains("AKIA"));QVERIFY(!state.contains("synthetic-full-secret"));
  bool done=false;QJsonObject reply;fixture.session.request("setup.credentialHint",{{"profileId","development-s3"},{"expectedRevision",service.revision()}},this,[&](Error error,QJsonObject value){QVERIFY(!error);reply=value;done=true;});PUTGD_TRY_VERIFY(done);const auto encoded=QJsonDocument(reply).toJson();QVERIFY(!encoded.contains("synthetic-full-access"));QVERIFY(!encoded.contains("synthetic-full-secret"));QVERIFY(!encoded.contains("synthetic-token"));
 }
 // A revealed secret stays out of saved state and is never left showing for another destination.
 void savedSecretCanBeShownHiddenAndNeverRetainedAsAnInput(){
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=Settings::developmentTemplate();auto profiles=doc["profiles"].toArray();auto profile=profiles[0].toObject();
  profile["credentials"]=QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}};profiles[0]=profile;
  auto second=profile;second["id"]="second";profiles.append(second);doc["profiles"]=profiles;QVERIFY(service.save(doc,{}));
  secrets.setSession("development-s3",{"synthetic-access","synthetic-saved-secret",{}});
  UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* secret=window.findChild<QLineEdit*>("credentialSecretKey");QPushButton* show=nullptr;
  for(auto* button:window.findChildren<QPushButton*>())if(button->accessibleName()=="Show secret access key")show=button;
  QVERIFY(show);QVERIFY(secret->text().isEmpty());show->click();
  PUTGD_TRY_COMPARE(secret->text(),QString("synthetic-saved-secret"));
  QVERIFY(!window.settings()->hasCredentialInputs());
  QVERIFY(!QJsonDocument(window.saveViewState()).toJson().contains("synthetic-saved-secret"));
  QVERIFY(!QJsonDocument(window.settings()->saveViewState()).toJson().contains("synthetic-saved-secret"));
  QVERIFY(!QJsonDocument(service.document()).toJson().contains("synthetic-saved-secret"));
  auto* list=window.findChild<QListWidget*>("destinationList");list->setCurrentRow(1);QVERIFY(secret->text().isEmpty());list->setCurrentRow(0);QVERIFY(secret->text().isEmpty());
 }
 void uiStateStrictlyRejectsUnexpectedAndSecretFields(){
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"));CredentialStore secrets;UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);auto state=QJsonObject{{"schemaVersion",1},{"settings",window.settings()->saveViewState()},{"main",window.saveViewState()}};QVERIFY(!validateUiState(state));
  // A Test still running when Settings closes carries the fingerprint it started with (#1692).
  {auto settings=state["settings"].toObject();settings["setupJobs"]=QJsonArray{QJsonObject{{"setupId","job"},{"kind","testDestination"},{"profileId","p"},{"revision","1"},{"fingerprint",QString(64,'a')},{"provider","s3"}}};auto withJob=state;withJob["settings"]=settings;QVERIFY(!validateUiState(withJob));
   settings["setupJobs"]=QJsonArray{QJsonObject{{"setupId","job"},{"kind","testDestination"},{"profileId","p"},{"fingerprint","https://example.invalid/bucket"}}};withJob["settings"]=settings;QVERIFY(validateUiState(withJob));
   settings["setupJobs"]=QJsonArray{QJsonObject{{"setupId","job"},{"kind","testDestination"},{"profileId","p"},{"fingerprint",QString(64,'a')+"\n"}}};withJob["settings"]=settings;QVERIFY(validateUiState(withJob));}
  // #2079: a destination's Encrypted links choice is part of its profile in the checkpoint; any other shape isn't.
  {auto settings=state["settings"].toObject();auto draft=settings["draft"].toObject();
   const auto profileWith=[](const QJsonValue& encrypt){return QJsonObject{{"id","p"},{"label","P"},{"provider","s3"},{"settings",QJsonObject{}},{"credentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}},{"encrypt",encrypt}};};
   auto withEncrypt=state;draft["profiles"]=QJsonArray{profileWith(QJsonObject{{"mode","passphrase"},{"passphraseCredentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}})};settings["draft"]=draft;withEncrypt["settings"]=settings;
   QVERIFY2(!validateUiState(withEncrypt),qPrintable(validateUiState(withEncrypt).message));
   draft["profiles"]=QJsonArray{profileWith(QJsonObject{{"mode","on"},{"passphrase","not here"}})};settings["draft"]=draft;withEncrypt["settings"]=settings;QVERIFY(validateUiState(withEncrypt));
   draft["profiles"]=QJsonArray{profileWith(QJsonObject{{"mode","always"}})};settings["draft"]=draft;withEncrypt["settings"]=settings;QVERIFY(validateUiState(withEncrypt));}
  auto main=state["main"].toObject();main["secretKey"]="synthetic-secret";state["main"]=main;auto error=validateUiState(state);QVERIFY(error);QVERIFY(!QJsonDocument(error.toJson()).toJson().contains("synthetic-secret"));
 }
 // #2079: a profile whose Encrypted links mode isn't edited comes back exactly as saved, fields
 // the settings allow (a kept passphrase reference) included, so it never reads as an edit; a
 // typed passphrase goes when Settings clears its typed secrets.
 void encryptedLinksKeepAnUneditedProfile(){
  QWidget host;auto* form=new QFormLayout(&host);EncryptedLinksPanel panel(&host);
  panel.build(form,[](QFormLayout* rows,const QString& label,QWidget* control,const QString&){auto* row=new QWidget;auto* line=new QHBoxLayout(row);line->addWidget(control);rows->addRow(label,row);return row;});
  const QJsonObject reference{{"mode","session"},{"reference",QJsonValue::Null}};
  for(const auto* mode:{"off","on","passphrase"}){
   const QJsonObject profile{{"id","p"},{"provider","s3"},{"credentials",reference},{"encrypt",QJsonObject{{"mode",mode},{"passphraseCredentials",reference}}}};
   panel.load(profile,{{"encrypt",QJsonObject{{"state","passed"}}}},false,false);QCOMPARE(panel.apply(profile),profile);
  }
  auto* typed=host.findChild<QLineEdit*>("encryptedLinksPassphrase");QVERIFY(typed);typed->setText("typed but never saved");panel.clearPassphrase();QVERIFY(typed->text().isEmpty());
  // Closing Settings clears a passphrase typed and never saved, with the other typed secrets.
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(Settings::developmentTemplate(),{}));
  UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* field=window.findChild<QLineEdit*>("encryptedLinksPassphrase");QVERIFY(field);field->setText("typed but never saved");
  window.settings()->close();QVERIFY(field->text().isEmpty());
 }
 // #2118: ui.encryptedLinks test answers once the resident accepted the test, and for the
 // destination it was asked about, even when another is shown by then.
 void encryptedLinksTestAnswersForTheDestinationAsked(){
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=threeDestinations();auto profiles=doc["profiles"].toArray();auto first=profiles[0].toObject();first["credentials"]=QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}};profiles[0]=first;doc["profiles"]=profiles;QVERIFY(service.save(doc,{}));
  const auto asked=first["id"].toString();secrets.setSession(asked,{"synthetic-access","synthetic-secret",{}});
  UiSessionFixture fixture(service,secrets);DestinationStatus checks(dir.filePath("destination-status.json"),service);fixture.server.setDestinationStatus(&checks);
  std::function<void(Error)> running;SetupService setup(service,secrets,[&](const QString&,const QJsonObject&,std::function<void(Error)> reply){running=std::move(reply);});setup.setDestinationStatus(&checks);fixture.server.setSetupService(&setup);
  MainWindow window(fixture.session);window.navigate("destinations");window.show();auto* settings=window.settings();
  QVERIFY(waitFor([&]{auto state=std::make_shared<QJsonObject>();settings->encryptedLinksCommand({{"action","inspect"},{"profileId",asked}},[state](Error,QJsonObject s){*state=s;});return waitFor([&]{return !state->isEmpty();})&&(*state)["testEnabled"].toBool();}));
  fixture.client.hold=[](const QString& method,const QJsonObject&){return method=="setup.testDestination";};
  struct Answer{bool done=false;Error error;QJsonObject state;};auto answer=std::make_shared<Answer>();
  settings->encryptedLinksCommand({{"action","test"},{"profileId",asked}},[answer](Error e,QJsonObject s){answer->done=true;answer->error=e;answer->state=s;});
  QVERIFY(waitFor([&]{return fixture.client.held.size()==1;}));QVERIFY(!answer->done);
  // Another destination is shown before the resident takes the test.
  window.findChild<QListWidget*>("destinationList")->setCurrentRow(1);
  fixture.client.hold={};QVERIFY(fixture.client.release());
  QVERIFY(waitFor([&]{return answer->done;},10000));QVERIFY2(!answer->error,qPrintable(answer->error.message));
  QCOMPARE(answer->state["profileId"].toString(),asked);QVERIFY(answer->state["testing"].toBool());
  // The test passes; back on the destination asked about, lastTest describes its own connection.
  QVERIFY(waitFor([&]{return bool(running);}));running({});
  window.findChild<QListWidget*>("destinationList")->setCurrentRow(0);
  QVERIFY(waitFor([&]{auto state=std::make_shared<QJsonObject>();settings->encryptedLinksCommand({{"action","inspect"},{"profileId",asked}},[state](Error,QJsonObject s){*state=s;});
   return waitFor([&]{return !state->isEmpty();})&&(*state)["lastTest"].toObject()["state"]=="passed";},10000));
 }
 // #4326: hovering "Test upload and link" shows its tooltip, which Qt keeps as a child of the button. When another
 // control shows its own tooltip while the click turns the form's controls off, Qt deletes the first one at once.
 void connectionTestStartsWhileItsTooltipShows(){
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(threeDestinations(),{}));
  UiSessionFixture fixture(service,secrets);
  fixture.client.hold=[](const QString& method,const QJsonObject&){return method=="setup.testDestination";};
  MainWindow window(fixture.session);window.navigate("destinations");window.show();window.activateWindow();QVERIFY(putgd::test::waitForWindowActive(&window));
  auto* button=window.findChild<QPushButton*>("testDestination");QVERIFY(button);
  PUTGD_TRY_VERIFY(button->isVisible()&&button->isEnabled());
  QToolTip::showText(button->mapToGlobal(button->rect().center()),"Shown on hover",button);
  QPointer<QWidget> tooltip;for(auto* child:button->findChildren<QWidget*>())if(child->inherits("QTipLabel"))tooltip=child;
  QVERIFY(tooltip);
  struct Another:QObject {QWidget* owner;explicit Another(QWidget* widget):owner(widget){}
   bool eventFilter(QObject* watched,QEvent* event)override{if(event->type()==QEvent::EnabledChange)QToolTip::showText(owner->mapToGlobal(QPoint()),"Shown by another control",owner);return QObject::eventFilter(watched,event);}} another(&window);
  // This field is turned off in the same round as the button, before it.
  auto* field=window.findChild<QLineEdit*>("credentialAccessKey");QVERIFY(field&&field->isVisible()&&field->isEnabled());
  field->installEventFilter(&another);QTest::mouseClick(button,Qt::LeftButton);field->removeEventFilter(&another);QToolTip::hideText();
  QVERIFY2(!tooltip,"The click no longer deletes the tooltip, so this test checks nothing");
  QVERIFY(waitFor([&]{return fixture.client.held.size()==1;}));
 }
 // #4337: leaving User saves it and put.gd looks up how ssh will connect, while the password is typed.
 // Typing goes on where it is, whenever the answer comes, and an answer for older values isn't shown.
 void typingGoesOnWhileSftpIsLookedUp(){
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=Settings::defaults();doc["profiles"]=QJsonArray{QJsonObject{{"id","sftp-typed"},{"label","SFTP here"},{"provider","sftp"},
   {"settings",QJsonObject{{"server","127.0.0.1:2222"},{"user",""},{"folder","shots"},{"publicUrlBase",QJsonValue::Null},{"hostKeyFingerprint",QJsonValue::Null}}},
   {"credentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}}};QVERIFY(service.save(doc,{}));
  UiSessionFixture fixture(service,secrets);fixture.setup.setNamedCredentials(sftp::namedCredentials);
  QStringList asked;QList<JsonReply> lookups,tests;
  fixture.setup.setProviderSetup([&](const QString& kind,const Destination& dest,const QJsonObject&,JsonReply reply,auto){
   if(kind=="testDestination"){tests.append(reply);return;}
   asked.append(dest.settings["user"].toString());lookups.append(reply);});
  const auto answer=[&](const QString& line){lookups.takeFirst()({},{{"line",line}});};
  MainWindow window(fixture.session);window.navigate("destinations");window.show();window.activateWindow();QVERIFY(putgd::test::waitForWindowActive(&window));
  const auto field=[&](const char* name){return window.findChild<QLineEdit*>(name);};
  auto *user=field("sftpUser"),*key=field("sftpKeyFile"),*password=field("sftpPassword"),*passphrase=field("sftpPassphrase");
  auto* line=window.findChild<QLabel*>("sftpResolved");auto* store=window.findChild<QPushButton*>("storeCredentials");auto* test=window.findChild<QPushButton*>("testDestination");
  const auto idle=[&]{const auto state=window.settings()->saveViewState();return !state.contains("stateError")&&state["setupJobs"].toArray().isEmpty();};
  PUTGD_TRY_COMPARE(asked,QStringList{""});answer("Connects as nobody");PUTGD_TRY_COMPARE(line->text(),QString("Connects as nobody"));PUTGD_TRY_VERIFY(idle());

  // The issue's steps: a name in User, a click on Password, and typing while the lookup runs.
  user->setFocus();QTest::keyClicks(user,"anna");QTest::mouseClick(password,Qt::LeftButton);
  PUTGD_TRY_COMPARE(asked,(QStringList{"","anna"}));
  // Each field of the section, with the answer in the middle of the typing and the cursor inside the text.
  const auto type=[](const QString& text){for(const auto letter:text)if(auto* at=QApplication::focusWidget())QTest::keyClick(at,letter.toLatin1());};
  const auto typedThrough=[&](QLineEdit* edit,const QString& next){
   QTest::mouseClick(edit,Qt::LeftButton);if(QApplication::focusWidget()!=edit)return false;
   type("abcd");QTest::keyClick(QApplication::focusWidget(),Qt::Key_Left);type("ef");
   if(edit->text()!="abcefd"||edit->cursorPosition()!=5||!edit->hasFocus())return false;
   if(!next.isEmpty()){answer(next);if(!waitFor([&]{return idle();}))return false;}
   if(edit->text()!="abcefd"||edit->cursorPosition()!=5||!edit->hasFocus())return false;
   type("gh");return edit->text()=="abcefghd"&&edit->hasFocus();};
  QVERIFY(typedThrough(password,"Connects as anna"));QCOMPARE(line->text(),QString("Connects as anna"));

  // Again for Key passphrase; User is edited once more before the answer, which is then for an older name.
  user->setFocus();user->selectAll();QTest::keyClicks(user,"berta");QTest::mouseClick(passphrase,Qt::LeftButton);
  PUTGD_TRY_COMPARE(asked,(QStringList{"","anna","berta"}));
  QVERIFY(user->isEnabled());user->setFocus();user->selectAll();QTest::keyClicks(user,"carla");
  lookups.takeFirst()({},{{"line","Connects as berta"}});PUTGD_TRY_VERIFY(idle());
  QCOMPARE(user->text(),QString("carla"));QVERIFY(user->hasFocus());QCOMPARE(line->text(),QString("Connects as anna"));
  QTest::mouseClick(passphrase,Qt::LeftButton);PUTGD_TRY_COMPARE(asked,(QStringList{"","anna","berta","carla"}));
  QVERIFY(typedThrough(passphrase,"Connects as carla"));QCOMPARE(line->text(),QString("Connects as carla"));

  // And for SSH key, where the typed path is itself looked up afterwards.
  user->setFocus();user->selectAll();QTest::keyClicks(user,"dora");QTest::mouseClick(key,Qt::LeftButton);
  PUTGD_TRY_COMPARE(int(asked.size()),5);
  QVERIFY(typedThrough(key,"Connects as dora"));
  key->selectAll();QTest::keyClick(key,Qt::Key_Delete);QTest::mouseClick(password,Qt::LeftButton);
  PUTGD_TRY_VERIFY(!lookups.isEmpty());QCOMPARE(password->text(),QString("abcefghd"));QCOMPARE(passphrase->text(),QString("abcefghd"));

  // Save clicked during the lookup is done after it, and locks the form as before.
  QVERIFY(store->isEnabled());QTest::mouseClick(store,Qt::LeftButton);QVERIFY(!store->isEnabled());QVERIFY(!password->isEnabled());
  QVERIFY(!secrets.cached("sftp-typed",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}));
  answer("Connects as dora");
  const auto stored=[&]{return secrets.cached("sftp-typed",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}});};
  PUTGD_TRY_VERIFY(stored().has_value());QCOMPARE(stored()->values.value("password"),QString("abcefghd"));QCOMPARE(stored()->values.value("passphrase"),QString("abcefghd"));
  // A stored password can change how ssh signs in, so that is looked up again (#4498).
  PUTGD_TRY_VERIFY(!lookups.isEmpty());answer("Connects as dora with a password");
  PUTGD_TRY_VERIFY(idle()&&password->isEnabled()&&password->text().isEmpty());

  // So is Test upload; a running test holds the fields.
  while(!lookups.isEmpty())answer("Connects as dora");PUTGD_TRY_VERIFY(idle());const auto before=asked.size();
  user->setFocus();user->selectAll();QTest::keyClicks(user,"emma");password->setFocus();PUTGD_TRY_COMPARE(asked.size(),before+1);
  QVERIFY(test->isEnabled());test->click();QVERIFY(!test->isEnabled());QVERIFY(tests.isEmpty());
  answer("Connects as emma");PUTGD_TRY_COMPARE(int(tests.size()),1);
  QVERIFY(!password->isEnabled()&&!key->isEnabled()&&!passphrase->isEnabled());
  tests.takeFirst()({},{{"summary","Connected"}});PUTGD_TRY_VERIFY(password->isEnabled()&&test->isEnabled());
 }
 // #4359: a press on Save takes the keyboard from the field just changed, which saves that field. Save stays on meanwhile and
 // stores the login once the field is saved. When the field can't be saved, no login is stored: put.gd says why beside the
 // button, and what was typed is still there.
 void saveRightAfterAnEditIsCarriedOut_data(){
  QTest::addColumn<QString>("kind");QTest::addColumn<QString>("field");QTest::addColumn<QString>("setting");QTest::addColumn<QString>("value");QTest::addColumn<QString>("trouble");
  QTest::newRow("SFTP, Folder on server")<<"sftp"<<"sftpFolder"<<"folder"<<"captures2"<<"";
  QTest::newRow("SFTP, Save to keychain")<<"sftp"<<"sftpFolder"<<"folder"<<"captures2"<<"keychain";
  QTest::newRow("WebDAV, Address")<<"webdav"<<"webdavAddress"<<"address"<<"https://dav.example.com/shots2/"<<"";
  QTest::newRow("S3, Bucket")<<"s3"<<"s3Bucket"<<"bucket"<<"synthetic-bucket2"<<"";
  QTest::newRow("SFTP, saved during the press")<<"sftp"<<"sftpFolder"<<"folder"<<"captures2"<<"at once";
  QTest::newRow("WebDAV, saved during the press")<<"webdav"<<"webdavAddress"<<"address"<<"https://dav.example.com/shots2/"<<"at once";
  QTest::newRow("S3, saved during the press")<<"s3"<<"s3Bucket"<<"bucket"<<"synthetic-bucket2"<<"at once";
  QTest::newRow("the folder isn't valid")<<"sftp"<<"sftpFolder"<<"folder"<<"~berta/captures"<<"invalid";
  QTest::newRow("the folder is refused")<<"sftp"<<"sftpFolder"<<"folder"<<"captures2"<<"sftp_settings_invalid";
  QTest::newRow("the file can't be written")<<"sftp"<<"sftpFolder"<<"folder"<<"captures2"<<"config_unwritable";
  QTest::newRow("the file was changed elsewhere")<<"sftp"<<"sftpFolder"<<"folder"<<"captures2"<<"config_conflict";
 }
 void saveRightAfterAnEditIsCarriedOut(){
  QFETCH(QString,kind);QFETCH(QString,field);QFETCH(QString,setting);QFETCH(QString,value);QFETCH(QString,trouble);const bool keychain=trouble=="keychain",atOnce=trouble=="at once",saves=trouble.isEmpty()||keychain||atOnce;
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  const QJsonObject credentials{{"mode",keychain?"keychain":"session"},{"reference",keychain?QJsonValue("putgd/synthetic-saved"):QJsonValue(QJsonValue::Null)}};
  auto profile=Settings::developmentTemplate()["profiles"].toArray().first().toObject();
  if(kind!="s3")profile=QJsonObject{{"id",""},{"label","Synthetic"},{"provider",kind},{"settings",kind=="sftp"
   ?QJsonObject{{"server","127.0.0.1:2222"},{"user","anna"},{"folder","captures"},{"publicUrlBase",QJsonValue::Null},{"hostKeyFingerprint",QJsonValue::Null}}
   :QJsonObject{{"address","https://dav.example.com/shots/"},{"linkBase",QJsonValue::Null},{"allowInsecureHttp",false}}}};
  profile["id"]="synthetic-saved";profile["credentials"]=credentials;auto doc=Settings::defaults();doc["profiles"]=QJsonArray{profile};QVERIFY(service.save(doc,{}));
  UiSessionFixture fixture(service,secrets);fixture.setup.setNamedCredentials(sftp::namedCredentials);
  fixture.setup.setProviderSetup([](const QString&,const Destination&,const QJsonObject&,JsonReply reply,auto){reply({},{{"line","Connects as anna"}});});
  int asked=0;fixture.client.beforeDispatch=[&asked](const QString& method,const QJsonObject&){if(method=="setup.storeCredentials")++asked;};
  // The keychain of the computer the test runs on is left alone.
  if(keychain)fixture.client.failOnce.insert("setup.storeCredentials",{"synthetic_refusal","Synthetic refusal.",{}});
  MainWindow window(fixture.session);window.resize(1120,900);window.navigate("destinations");window.show();window.activateWindow();QVERIFY(putgd::test::waitForWindowActive(&window));
  const auto edit=[&](const char* name){return window.findChild<QLineEdit*>(name);};auto* save=window.findChild<QPushButton*>("storeCredentials");auto* scroll=window.findChild<QScrollArea*>("destinationScroll");
  const auto idle=[&]{const auto state=window.settings()->saveViewState();return !state.contains("stateError")&&state["setupJobs"].toArray().isEmpty();};
  if(kind=="sftp")PUTGD_TRY_COMPARE(window.findChild<QLabel*>("sftpResolved")->text(),QString("Connects as anna"));
  // The page is at rest: what it looks up when it opens has been shown, so only the edit can move Save.
  PUTGD_TRY_VERIFY(idle()&&save->isVisible()&&save->isEnabled());putgd::test::settle(600);
  const auto typed=kind=="sftp"?QList<QLineEdit*>{edit("sftpPassword")}:QList<QLineEdit*>{edit("credentialAccessKey"),edit("credentialSecretKey")};
  for(auto* secret:typed)secret->setText("synthetic-login");
  // The cursor is still in the field. Its save is answered only after the click, as it can be on a slow disk, or during it.
  // Then put.gd is still asking which login is stored when the button goes up.
  auto* changed=edit(field.toLatin1());changed->setFocus();changed->selectAll();QTest::keyClicks(changed,value);QVERIFY(changed->hasFocus());
  scroll->ensureWidgetVisible(save);const auto at=save->mapTo(&window,save->rect().center());QVERIFY(window.childAt(at)==save);
  const int scrolled=scroll->verticalScrollBar()->value();
  fixture.client.hold=[atOnce](const QString& method,const QJsonObject&){return method==(atOnce?"setup.credentialHint":"settings.save");};if(trouble.contains('_'))fixture.client.failOnce.insert("settings.save",{trouble,"Synthetic trouble.",{{"field","folder"}}});
  const auto folder=[&]{return service.document()["profiles"].toArray().first().toObject()["settings"].toObject()[setting].toString();};
  QTest::mousePress(window.windowHandle(),Qt::LeftButton,{},at);if(atOnce)PUTGD_TRY_COMPARE(folder(),value);putgd::test::settle(50);QTest::mouseRelease(window.windowHandle(),Qt::LeftButton,{},at);
  // One click is enough: Save is off until this one is done.
  if(!atOnce)QCOMPARE(asked,0);
  QVERIFY2(!save->isEnabled(),qPrintable(QString("The click was lost: Save moved by %1, the page scrolled by %2").arg(save->mapTo(&window,save->rect().center()).y()-at.y()).arg(scroll->verticalScrollBar()->value()-scrolled)));
  fixture.client.hold={};if(trouble!="invalid")QVERIFY(fixture.client.release());while(atOnce&&fixture.client.release()){}
  if(!saves){
   auto* why=window.findChild<QLabel*>("credentialStoreReason");PUTGD_TRY_VERIFY(why->isVisible()&&!why->text().isEmpty()&&!why->text().startsWith("Wait for"));
   PUTGD_VERIFY_STEADY(asked==0&&!save->isEnabled(),300);QVERIFY(!secrets.cached("synthetic-saved",credentials));
   for(auto* secret:typed)QCOMPARE(secret->text(),QString("synthetic-login"));
   QCOMPARE(changed->text(),value);QCOMPARE(folder(),QString("captures"));return;}
  PUTGD_TRY_COMPARE(asked,1);QCOMPARE(folder(),value);if(keychain)return;
  PUTGD_TRY_VERIFY(secrets.cached("synthetic-saved",credentials).has_value());PUTGD_TRY_VERIFY(idle()&&save->isEnabled());
  for(auto* secret:typed)QVERIFY(secret->text().isEmpty());
  QCOMPARE(asked,1);
 }
 // #4460: Save and Test are off while they work, which takes the keyboard from the button that was pressed. The page stays where
 // it is all the same, whether the step works or fails, and the keyboard is back on the button afterwards.
 void pageStaysWhileSaveOrTestRuns_data(){
  QTest::addColumn<QString>("kind");QTest::addColumn<bool>("advanced");QTest::addColumn<QString>("press");QTest::addColumn<bool>("fails");QTest::addColumn<bool>("top");
  const auto row=[](const char* name,const char* kind,bool advanced,const char* press,bool fails,bool top=false){QTest::newRow(name)<<kind<<advanced<<press<<fails<<top;};
  row("S3 Save, advanced settings open","s3",true,"storeCredentials",false);row("S3 Test","s3",false,"testDestination",false);row("S3 Test fails","s3",false,"testDestination",true);
  row("SFTP Save","sftp",false,"storeCredentials",false);row("WebDAV Test fails","webdav",false,"testDestination",true);row("Custom uploader Test","custom-http",false,"testDestination",false);
  row("WebDAV Save, page at the top","webdav",false,"storeCredentials",false,true);
 }
 void pageStaysWhileSaveOrTestRuns(){
  QFETCH(QString,kind);QFETCH(bool,advanced);QFETCH(QString,press);QFETCH(bool,fails);QFETCH(bool,top);
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto profile=Settings::developmentTemplate()["profiles"].toArray().first().toObject();
  if(kind=="s3"){auto settings=profile["settings"].toObject();settings["endpoint"]="https://storage.example.com";profile["settings"]=settings;}
  else profile["settings"]=kind==http::providerId?http::defaults()
   :kind=="webdav"?QJsonObject{{"address","https://dav.example.com/shots/"},{"linkBase",QJsonValue::Null},{"allowInsecureHttp",false}}
   :QJsonObject{{"server","127.0.0.1:2222"},{"user","anna"},{"folder","captures"},{"publicUrlBase",QJsonValue::Null},{"hostKeyFingerprint",QJsonValue::Null}};
  profile["id"]="stays-here";profile["label"]="Synthetic";profile["provider"]=kind;profile["credentials"]=QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}};
  auto doc=Settings::defaults();doc["profiles"]=QJsonArray{profile};QVERIFY(service.save(doc,{}));
  // A test answers when the page has long been drawn without the button.
  const auto answer=fails?Error{"access_denied","Synthetic refusal.",{}}:Error{};
  UiSessionFixture fixture(service,secrets,[&](const QString&,const QJsonObject&,auto reply){QTimer::singleShot(150,qApp,[=]{reply(answer);});});fixture.setup.setNamedCredentials(sftp::namedCredentials);
  fixture.setup.setProviderSetup([&](const QString& step,const Destination&,const QJsonObject&,JsonReply reply,auto){
   if(step=="testDestination")QTimer::singleShot(150,qApp,[=]{reply(answer,{});});else reply({},{{"line","Connects as anna"}});});
  QStringList moves,wrong,focus;int row=0;   // written to until the window is gone
  MainWindow window(fixture.session);window.resize(1120,640);window.navigate("destinations");window.show();window.activateWindow();QVERIFY(putgd::test::waitForWindowActive(&window));
  auto* button=window.findChild<QPushButton*>(press);auto* scroll=window.findChild<QScrollArea*>("destinationScroll");auto* bar=scroll->verticalScrollBar();
  if(auto* disclosure=window.findChild<QToolButton*>("advancedSettings");disclosure&&disclosure->isVisible())disclosure->setChecked(advanced);
  const auto idle=[&]{const auto state=window.settings()->saveViewState();return !state.contains("stateError")&&state["setupJobs"].toArray().isEmpty();};
  if(kind=="sftp")window.findChild<QLineEdit*>("sftpPassword")->setText("synthetic-login");
  else for(const char* name:{"credentialAccessKey","credentialSecretKey"})if(auto* edit=window.findChild<QLineEdit*>(name);edit->isVisible())edit->setText("synthetic-login");
  PUTGD_TRY_VERIFY(idle()&&button->isVisible()&&button->isEnabled());putgd::test::settle(300);

  const auto name=[](QWidget* widget){if(!widget)return QString("nothing");for(auto* at=widget;at;at=at->parentWidget())if(!at->objectName().isEmpty())return at->objectName()+(at==widget?QString():QString(" > %1").arg(widget->metaObject()->className()));return QString(widget->metaObject()->className());};
  connect(bar,&QScrollBar::valueChanged,&window,[&](int value){moves.append(QString("%1 -> %2 (range %3), focus on %4, row at %5").arg(row).arg(value).arg(bar->maximum()).arg(name(window.focusWidget())).arg(button->mapTo(&window,QPoint()).y()));row=value;});
  connect(qApp,&QApplication::focusChanged,&window,[&](QWidget*,QWidget* now){focus.append(name(now));});
  for(const bool keyboard:{false,true}){
   if(top)bar->setValue(0);else scroll->ensureWidgetVisible(button,0,60);
   putgd::test::settle(50);row=bar->value();const auto at=button->mapTo(&window,button->rect().center());
   // Nothing is proven on a page that has nowhere to go.
   QVERIFY2(bar->maximum()>0,"The page fits the window, so it can't scroll");moves.clear();focus.clear();
   if(keyboard||top){button->setFocus(Qt::TabFocusReason);window.setAttribute(Qt::WA_KeyboardFocusChange);QTest::keyClick(button,Qt::Key_Space);}else QTest::mouseClick(window.windowHandle(),Qt::LeftButton,{},at);
   QVERIFY(!button->isEnabled());PUTGD_TRY_VERIFY(idle()&&button->isEnabled());putgd::test::settle(100);
   const auto told=QString("%1: page moved [%2]\n focus went [%3], button from %4 to %5").arg(keyboard||top?"keyboard":"mouse",moves.join("; "),focus.join(", ")).arg(at.y()).arg(button->mapTo(&window,button->rect().center()).y());
   if(!moves.isEmpty()||window.focusWidget()!=button)wrong.append(told);
   if((keyboard||top)&&!Ui::keyboardFocus(button))wrong.append("no focus frame after "+told);
   if(press=="storeCredentials")break;   // the login is stored now and its fields are empty
  }
  QVERIFY2(wrong.isEmpty(),qPrintable(wrong.join("\n")));
 }
 // The page holds the keyboard while Test is off. It gives it back only to someone who is still there, and what is typed meanwhile does nothing.
 void keyboardComesBackOnlyToSomeoneStillThere_data(){
  QTest::addColumn<QString>("meanwhile");for(const char* what:{"types","tabs away","clicks elsewhere","shows History","closes the window","the button goes"})QTest::newRow(what)<<what;
 }
 void keyboardComesBackOnlyToSomeoneStillThere(){
  QFETCH(QString,meanwhile);QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(threeDestinations(),{}));
  std::function<void(Error)> finish;int asked=0;UiSessionFixture fixture(service,secrets,[&](const QString&,const QJsonObject&,auto reply){finish=reply;});
  fixture.client.beforeDispatch=[&](const QString& method,const QJsonObject&){if(method.startsWith("setup.")&&method!="setup.inspect"&&method!="setup.credentialHint")++asked;};
  MainWindow window(fixture.session);window.resize(1120,640);window.navigate("destinations");window.show();window.activateWindow();QVERIFY(putgd::test::waitForWindowActive(&window));
  auto* test=window.findChild<QPushButton*>("testDestination");auto* scroll=window.findChild<QScrollArea*>("destinationScroll");auto* list=window.findChild<QListWidget*>("destinationList");
  const auto idle=[&]{const auto state=window.settings()->saveViewState();return !state.contains("stateError")&&state["setupJobs"].toArray().isEmpty();};
  PUTGD_TRY_VERIFY(idle()&&test->isVisible()&&test->isEnabled());putgd::test::settle(300);scroll->ensureWidgetVisible(test,0,60);
  test->setFocus(Qt::TabFocusReason);QTest::keyClick(test,Qt::Key_Space);PUTGD_TRY_VERIFY(bool(finish));
  PUTGD_COMPARE_STEADY(window.focusWidget(),scroll,50);const int place=scroll->verticalScrollBar()->value();const auto saved=service.revision();const auto profile=window.findChild<QLineEdit*>("s3Bucket")->text();
  if(meanwhile=="types")QTest::keyClicks(window.focusWidget(),"synthetic \r");
  else if(meanwhile=="tabs away")QTest::keyClick(window.focusWidget(),Qt::Key_Tab);
  else if(meanwhile=="clicks elsewhere")QTest::mouseClick(window.windowHandle(),Qt::LeftButton,{},list->viewport()->mapTo(&window,list->visualItemRect(list->currentItem()).center()));
  else if(meanwhile=="shows History")window.navigate("history");
  else if(meanwhile=="closes the window")window.close();
  else test->hide();
  putgd::test::settle(50);QPointer<QWidget> chosen=window.focusWidget();const int now=scroll->verticalScrollBar()->value();
  if(meanwhile=="types"||meanwhile=="the button goes")QCOMPARE(now,place);
  if(meanwhile=="types"){QCOMPARE(asked,1);QCOMPARE(service.revision(),saved);QCOMPARE(window.findChild<QLineEdit*>("s3Bucket")->text(),profile);}
  if(meanwhile=="tabs away"||meanwhile=="clicks elsewhere"||meanwhile=="shows History")QVERIFY2(chosen&&chosen!=scroll&&chosen!=test,qPrintable(chosen?chosen->objectName():QString("nothing")));
  finish({});PUTGD_TRY_VERIFY(idle());PUTGD_TRY_VERIFY(test->isEnabled());putgd::test::settle(150);
  auto* after=window.focusWidget();const auto told=QString("the keyboard was on %1 and is on %2").arg(chosen?chosen->objectName():QString("nothing"),after?after->objectName():QString("nothing"));
  QCOMPARE(asked,1);QCOMPARE(service.revision(),saved);
  if(meanwhile=="types")QVERIFY2(after==test,qPrintable(told));
  else if(meanwhile=="the button goes")QVERIFY2(after&&after!=scroll&&after->isEnabled()&&!after->visibleRegion().isEmpty()&&scroll->isAncestorOf(after),qPrintable(told));
  else if(meanwhile=="closes the window"){
   QVERIFY(!window.isVisible());QVERIFY2(after!=test,qPrintable(told));
   window.show();window.activateWindow();QVERIFY(putgd::test::waitForWindowActive(&window));PUTGD_VERIFY_STEADY(window.focusWidget()!=test,150);QCOMPARE(scroll->verticalScrollBar()->value(),place);
  }
  else QVERIFY2(after==chosen,qPrintable(told));
  if(meanwhile!="shows History")QCOMPARE(scroll->verticalScrollBar()->value(),now);
 }
 // #4469: Tab goes through the header, the list on the left and then the page from top to bottom, and Shift+Tab the same way back:
 // on every page and every kind of destination. Tab walks each one the first time it shows, Shift+Tab when it is shown again.
 void tabGoesDownEveryPage(){
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  const QJsonObject login{{"mode","keychain"},{"reference","putgd/synthetic"}},none{{"mode","session"},{"reference",QJsonValue::Null}};
  const auto s3=Settings::developmentTemplate()["profiles"].toArray().first().toObject()["settings"].toObject();
  // A custom uploader's rows are made when it loads, or by a press on their button.
  auto uploader=http::defaults();for(const auto& [list,secret]:QList<QPair<QString,bool>>{{"headers",true},{"parameters",false},{"arguments",false},{"secrets",true}})uploader[list]=QJsonArray{QJsonObject{{"name","first"},{"secret",secret}},QJsonObject{{"name","second"},{"secret",secret}}};
  const QList<QPair<QString,QJsonObject>> kinds{{"s3",s3},{"backblaze-b2",b2::defaults()},{r2::providerId,r2::defaults()},{dav::webdavId,{{"address","https://dav.example.com/shots/"},{"linkBase",QJsonValue::Null},{"allowInsecureHttp",false}}},{dav::nextcloudId,dav::nextcloudDefaults()},
   {sftp::providerId,sftp::defaults()},{gcs::providerId,gcs::defaults()},{gdrive::providerId,gdrive::defaults()},{dropbox::providerId,dropbox::defaults()},{"catbox",catbox::defaults("catbox")},{"litterbox",catbox::defaults("litterbox")},{uguu::providerId,uguu::defaults()},{imgur::providerId,imgur::defaults()},{"proton-drive",proton::defaults()},{http::providerId,uploader}};
  QJsonArray profiles;for(const auto& [kind,settings]:kinds)profiles.append(QJsonObject{{"id","demo-"+kind},{"label",kind},{"provider",kind},{"settings",settings},{"credentials",kind=="s3"?login:none}});
  auto doc=Settings::defaults();doc["profiles"]=profiles;const auto saved=service.save(doc,{});QVERIFY2(saved,qPrintable(saved.error.message));
  UiSessionFixture fixture(service,secrets);fixture.setup.setNamedCredentials(sftp::namedCredentials);
  ErrorLog log(fixture.operations());fixture.server.setErrorLog(&log);QVERIFY(!log.record("upload",{"s3_network","Upload failed.",{}}).isEmpty());
  MainWindow window(fixture.session);window.resize(1000,640);window.show();window.activateWindow();QVERIFY(putgd::test::waitForWindowActive(&window));
  auto* header=window.findChild<Ui::WindowHeader*>("windowHeader");auto* menu=header->menuButton();QStringList wrong;QHash<QString,QList<QPointer<QWidget>>> orders;
  const auto name=[](QWidget* w){for(auto* at=w;at;at=at->parentWidget())if(!at->objectName().isEmpty())return at->objectName();return QString(w->metaObject()->className());};
  const auto press=[&](Qt::Key key,const QString& page){QList<QWidget*> stops;menu->setFocus(Qt::TabFocusReason);
   do{QTest::keyClick(window.focusWidget(),key,key==Qt::Key_Backtab?Qt::ShiftModifier:Qt::NoModifier);stops.append(window.focusWidget());}while(stops.last()&&stops.last()!=menu&&stops.size()<200);
   if(stops.last()!=menu)wrong.append(page+": never comes back to the menu button");
   stops.removeLast();if(QSet<QWidget*>(stops.cbegin(),stops.cend()).size()!=stops.size())wrong.append(page+": stops at a control twice");
   return stops;};
  const auto walk=[&](QWidget* list,QWidget* shown,const QString& page,const QStringList& below){
   auto* scroll=qobject_cast<QScrollArea*>(shown);auto* body=scroll?scroll->widget():shown;
   // Reload from file… and Retry saving stand below every page.
   const bool again=orders.contains(page);const QString key=again?"Shift+Tab":"Tab";for(const auto& button:below){auto* at=window.findChild<QWidget*>(button);at->parentWidget()->show();at->show();}
   // Where everything stands once nothing moves any more.
   const auto places=[&]{QHash<QWidget*,QRect> at;for(auto* control:body->findChildren<QWidget*>())at.insert(control,{control->mapTo(body,QPoint()),control->size()});return at;};
   QHash<QWidget*,QRect> at;for(int turn=0;turn<50;++turn){const auto now=places();if(turn&&now==at)break;at=now;putgd::test::settle(20);}
   auto there=press(again?Qt::Key_Backtab:Qt::Key_Tab,page);
   for(auto* control:body->findChildren<QWidget*>())if(control->isVisible()&&control->isEnabled()&&(control->focusPolicy()&Qt::TabFocus)&&!control->focusProxy()&&!there.contains(control))wrong.append(QString("%1: %2 never reaches %3").arg(page,key,name(control)));
   if(again){
    std::reverse(there.begin(),there.end());QList<QWidget*> first;for(const auto& stop:std::as_const(orders[page]))if(stop)first.append(stop);
    // A page can show more or fewer controls by then. Those it had both times keep their order.
    auto second=there;second.removeIf([&](QWidget* stop){return !first.contains(stop);});first.removeIf([&](QWidget* stop){return !there.contains(stop);});
    if(first.size()<8||first!=second)wrong.append(page+": Shift+Tab goes another way back");
   }else for(auto* stop:there)orders[page].append(stop);
   // The parts in the order they come: the header, the list and its button, the page, what stands below it, and the header's window buttons.
   QString parts;QWidget* last=nullptr;for(auto* stop:there){const QChar part=header->isAncestorOf(stop)?'h':list->parentWidget()->isAncestorOf(stop)&&!shown->isAncestorOf(stop)?'l':below.contains(stop->objectName())?'b':stop!=shown&&shown->isAncestorOf(stop)?'p':'-';if(part!='-'&&!parts.endsWith(part))parts.append(part);
    if(part!='p')continue;
    // What a list or a pane holds can be scrolled out above it.
    if(last&&!last->isAncestorOf(stop)&&at[stop].bottom()<at[last].top())wrong.append(QString("%1: %2 has %3 at %4 before %5 at %6, which stands higher").arg(page,key,name(last)).arg(at[last].top()).arg(name(stop)).arg(at[stop].top()));
    last=stop;}
   if(!parts.startsWith("hlpb")||parts.count('p')!=1||parts.count('b')!=1)wrong.append(QString("%1: with %2 the parts come as %3").arg(page,key,parts));};
  for(int time=0;time<2;++time){
   window.navigate("settings");auto* tabs=window.findChild<QTabWidget*>("settingsTabs");
   for(const char* page:{"General","Capture","Output","Shorteners","Text","Shortcuts","Advanced","Errors"}){window.settings()->showPage(page);
    // A selected entry's facts are made when it is selected.
    if(QString(page)=="Errors"){auto* table=window.findChild<QTreeWidget*>("errorLogTable");PUTGD_TRY_COMPARE(table->topLevelItemCount(),1);table->setCurrentItem(table->topLevelItem(0));PUTGD_TRY_VERIFY(window.findChild<QWidget*>("errorLogFact_When"));}
    walk(window.findChild<QWidget*>("settingsNavigation"),tabs->currentWidget(),page,{"reloadConflict","retryAutosave"});}
   window.navigate("destinations");auto* scroll=window.findChild<QScrollArea*>("destinationScroll");auto* advanced=window.findChild<QToolButton*>("advancedSettings");
   for(const auto& [kind,settings]:kinds){QVERIFY(window.settings()->selectDestination("demo-"+kind));
    if(kind==http::providerId)for(const char* add:{"uploaderAddHeader","uploaderAddParameter","uploaderAddField","uploaderAddSecret"})window.findChild<QPushButton*>(add)->click();
    for(const bool open:{false,true}){if(open&&!advanced->isVisible())break;advanced->setChecked(open);walk(window.findChild<QWidget*>("destinationList"),scroll,kind+(open?" with advanced settings":""),{"reloadDestinationConflict","retryDestinationAutosave"});}}
  }
  QVERIFY(orders.size()>23);QVERIFY2(wrong.isEmpty(),qPrintable(QString::number(wrong.size())+"\n"+wrong.join("\n")));
 }
 // #4366: the Stored login row is there, as high and never empty, while put.gd checks, once it knows and when it can't find out.
 // Nothing below it moves.
 void storedLoginRowKeepsItsPlace(){
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  const QJsonObject credentials{{"mode","session"},{"reference",QJsonValue::Null}};auto doc=Settings::defaults();
  doc["profiles"]=QJsonArray{QJsonObject{{"id","dav-row"},{"label","WebDAV here"},{"provider","webdav"},{"credentials",credentials},
   {"settings",QJsonObject{{"address","https://dav.example.com/shots/"},{"linkBase",QJsonValue::Null},{"allowInsecureHttp",false}}}}};QVERIFY(service.save(doc,{}));
  UiSessionFixture fixture(service,secrets);auto& client=fixture.client;const auto asks=[](const QString& method,const QJsonObject&){return method=="setup.credentialHint";};
  client.hold=asks;
  MainWindow window(fixture.session);window.resize(1120,900);window.navigate("destinations");window.show();window.activateWindow();QVERIFY(putgd::test::waitForWindowActive(&window));
  auto* hint=window.findChild<QLabel*>("storedCredentialHint");const QList<QWidget*> below{window.findChild<QPushButton*>("storeCredentials"),window.findChild<QPushButton*>("testDestination")};
  const auto places=[&]{QList<int> at;for(auto* button:below)at.append(button->mapTo(&window,QPoint()).y());return at;};
  // What the row says, also to a screen reader, while and after put.gd asks.
  const auto says=[&](const QString& text){auto* heard=QAccessible::queryAccessibleInterface(hint);return hint->isVisible()&&hint->text().contains(text)&&heard&&heard->text(QAccessible::Name)==hint->text();};
  const auto answer=[&]{client.hold={};while(client.release()){}};
  const auto again=[&]{client.hold=asks;emit fixture.session.credentialsChanged();PUTGD_TRY_VERIFY(!client.held.isEmpty());};
  // The first answer also changes the state line above the card, so this step looks at the card alone: the row, and Save and Test below it.
  const auto card=[&]{QStringList at{QString::number(hint->parentWidget()->height())};for(const int y:places())at.append(QString::number(y-hint->parentWidget()->mapTo(&window,QPoint()).y()));return at.join(' ');};
  PUTGD_TRY_VERIFY(says("Checking…")&&!client.held.isEmpty());putgd::test::settle(300);const auto checking=card();
  // A preference saved before the answer makes that answer one about the settings as they were: put.gd asks once more.
  const auto old=service.revision();QVERIFY(window.settings()->showPage("Output"));window.findChild<QCheckBox*>("keepUploadCopies")->click();
  PUTGD_TRY_VERIFY(service.revision()!=old&&fixture.session.revision()==service.revision());QVERIFY(says("Checking…"));
  answer();PUTGD_TRY_VERIFY(says("None stored"));PUTGD_COMPARE_STEADY(card(),checking,300);const auto start=places();
  again();PUTGD_VERIFY_STEADY(says("None stored")&&places()==start,300);
  client.failOnce.insert("setup.credentialHint",{"synthetic_trouble","Synthetic trouble.",{}});answer();
  PUTGD_TRY_VERIFY(says("Couldn't check"));PUTGD_VERIFY_STEADY(places()==start,300);
  secrets.setSession("dav-row",{"synthetic-user","synthetic-password",{}});again();PUTGD_VERIFY_STEADY(says("Checking…")&&places()==start,300);
  answer();PUTGD_TRY_VERIFY(says("Password stored"));PUTGD_VERIFY_STEADY(places()==start,300);
  again();PUTGD_VERIFY_STEADY(says("Password stored")&&places()==start,300);
 }
 // #4486: with a login stored, the empty fields ask for a new one in the words of their own labels.
 void storedLoginFieldsUseTheirOwnNames_data(){
  QTest::addColumn<QString>("kind");QTest::addColumn<QString>("login");QTest::addColumn<QString>("secret");
  QTest::newRow("WebDAV")<<QString(dav::webdavId)<<"Type a new user to replace it"<<"Type a new password to replace it";
  QTest::newRow("Nextcloud")<<QString(dav::nextcloudId)<<"Type a new login name to replace it"<<"Type a new app password to replace it";
  QTest::newRow("Backblaze B2")<<"backblaze-b2"<<"Type a new key ID to replace it"<<"Type a new application key to replace it";
  QTest::newRow("Amazon S3")<<"s3"<<"Type a new key ID to replace it"<<"Type a new secret to replace it";
 }
 void storedLoginFieldsUseTheirOwnNames(){
  QFETCH(QString,kind);QFETCH(QString,login);QFETCH(QString,secret);
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  const QJsonObject credentials{{"mode","session"},{"reference",QJsonValue::Null}};
  const auto made=[&](const QString& id,const QString& provider){
   auto profile=Settings::developmentTemplate()["profiles"].toArray().first().toObject();profile["id"]=id;profile["label"]="Synthetic "+id;profile["provider"]=provider;profile["credentials"]=credentials;
   if(dav::isDav(provider)){auto settings=dav::defaults(provider);settings[provider==dav::nextcloudId?"server":"address"]="https://files.example.test/";profile["settings"]=settings;}
   else if(provider=="backblaze-b2"){auto settings=b2::defaults();settings["bucket"]="synthetic-bucket";profile["settings"]=settings;}
   secrets.setSession(id,{"synthetic-user","synthetic-password",{}});return profile;};
  // Another kind of destination beside it: its words never stay in the fields.
  auto doc=Settings::defaults();doc["profiles"]=QJsonArray{made("first",kind),made("second",kind=="s3"?QString(dav::webdavId):QString("s3"))};QVERIFY(service.save(doc,{}));
  UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);window.resize(1120,900);window.show();window.navigate("destinations");
  auto* list=window.findChild<QListWidget*>("destinationList");QVERIFY(list);PUTGD_TRY_COMPARE(list->count(),2);
  auto* access=window.findChild<QLineEdit*>("credentialAccessKey");auto* key=window.findChild<QLineEdit*>("credentialSecretKey");QVERIFY(access&&key);
  PUTGD_TRY_COMPARE(access->placeholderText(),login);QCOMPARE(key->placeholderText(),secret);
  list->setCurrentRow(1);PUTGD_TRY_COMPARE(access->placeholderText(),QString(kind=="s3"?"Type a new user to replace it":"Type a new key ID to replace it"));
  list->setCurrentRow(0);PUTGD_TRY_COMPARE(access->placeholderText(),login);QCOMPARE(key->placeholderText(),secret);
 }
 // #4470: with Qt 6.4.0 to 6.4.2 the rows a destination leaves out were still counted, and one shown row was drawn over the next:
 // Password under Credential storage. Every card keeps its rows apart, also after another destination and back.
 void cardRowsNeverOverlap_data(){
  QTest::addColumn<QString>("kind");
  for(const char* kind:{"s3","cloudflare-r2","webdav","nextcloud","gcs","sftp"})QTest::newRow(kind)<<kind;
 }
 void cardRowsNeverOverlap(){
  QFETCH(QString,kind);QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  const auto profile=[](const QString& provider,const QString& id){
   auto made=Settings::developmentTemplate()["profiles"].toArray().first().toObject();auto settings=made["settings"].toObject();
   if(provider==gcs::providerId){settings=gcs::defaults();settings["bucket"]="synthetic-bucket";}
   else if(provider==r2::providerId){settings=r2::defaults();settings["accountId"]=QString(32,'a');settings["bucket"]="synthetic-bucket";}
   else if(provider=="sftp"){settings=sftp::defaults();settings["server"]="files.example.test";}
   else if(dav::isDav(provider)){settings=dav::defaults(provider);settings[provider==dav::nextcloudId?"server":"address"]="https://files.example.test/";}
   made["id"]=id;made["label"]="Synthetic "+id;made["provider"]=provider;made["settings"]=settings;made["credentials"]=QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}};return made;};
  auto doc=Settings::defaults();doc["profiles"]=QJsonArray{profile(kind,"first"),profile(kind=="s3"?"webdav":"s3","second")};QVERIFY(service.save(doc,{}));
  UiSessionFixture fixture(service,secrets);MainWindow window(fixture.session);window.resize(1120,900);window.show();window.navigate("destinations");
  auto* list=window.findChild<QListWidget*>("destinationList");QVERIFY(list);PUTGD_TRY_COMPARE(list->count(),2);
  auto* advanced=window.findChild<QToolButton*>("advancedSettings");QVERIFY(advanced);
  for(const bool open:{false,true})for(const int row:{0,1,0}){
   advanced->setChecked(open);list->setCurrentRow(row);PUTGD_TRY_COMPARE(overlappingRows(window),QString());PUTGD_COMPARE_STEADY(overlappingRows(window),QString(),200);
   QVERIFY(window.findChild<QComboBox*>("credentialMode")->isVisible());
  }
 }
 // #4370: while the desktop asks for a keyring's password, the typed login stays in the form, masked and locked. It goes once it
 // is stored, and is still there after Cancel or an error. A late answer never touches what is typed for another destination.
 void typedLoginStaysUntilItIsStored_data(){QTest::addColumn<QString>("kind");for(const char* kind:{"s3","webdav","sftp"})QTest::newRow(kind)<<kind;}
 void typedLoginStaysUntilItIsStored(){
  QFETCH(QString,kind);
  // A keychain whose question stays open until the test answers it.
  struct AskingStore final:CredentialStore{
   int asked=0;std::function<void(Error)> reply;
   // SFTP looks for its other stored secret first. There is none.
   void unlock(const QString&,const QJsonObject&,std::function<void(Error)> done)override{done({});}
   void save(const QString&,const QJsonObject&,Credentials,std::function<void(Error)> done)override{++asked;reply=std::move(done);}
   void answer(const Error& error={}){std::exchange(reply,{})(error);}
  } secrets;
  const Error cancelled{"credential_access_denied","Synthetic cancel.",{}},refused{"credential_store_unavailable","Synthetic trouble.",{}};
  const auto keychain=[](const char* name){return QJsonObject{{"mode","keychain"},{"reference",name}};};
  const QJsonObject dav{{"address","https://dav.example.com/shots/"},{"linkBase",QJsonValue::Null},{"allowInsecureHttp",false}};
  auto profile=Settings::developmentTemplate()["profiles"].toArray().first().toObject();
  if(kind!="s3")profile=QJsonObject{{"label","Synthetic"},{"provider",kind},{"settings",kind=="webdav"?dav
   :QJsonObject{{"server","127.0.0.1:2222"},{"user","anna"},{"folder","captures"},{"publicUrlBase",QJsonValue::Null},{"hostKeyFingerprint",QJsonValue::Null}}}};
  profile["id"]="typed-here";profile["credentials"]=keychain("putgd/typed-here");auto doc=Settings::defaults();
  doc["profiles"]=QJsonArray{profile,QJsonObject{{"id","other-one"},{"label","Another"},{"provider","webdav"},{"settings",dav},{"credentials",keychain("putgd/other-one")}}};
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(doc,{}));
  UiSessionFixture fixture(service,secrets);fixture.setup.setNamedCredentials(sftp::namedCredentials);
  fixture.setup.setProviderSetup([](const QString&,const Destination&,const QJsonObject&,JsonReply reply,auto){reply({},{{"line","Connects as anna"}});});
  MainWindow window(fixture.session);window.resize(1120,900);window.navigate("destinations");window.show();
  const auto fields=[](MainWindow& in,bool named){QList<QLineEdit*> all;for(const char* name:named?std::initializer_list<const char*>{"sftpPassword"}:std::initializer_list<const char*>{"credentialAccessKey","credentialSecretKey"})all.append(in.findChild<QLineEdit*>(name));return all;};
  const auto here=fields(window,kind=="sftp"),other=fields(window,false);auto* save=window.findChild<QPushButton*>("storeCredentials");auto* list=window.findChild<QListWidget*>("destinationList");
  const auto type=[](const QList<QLineEdit*>& into,const QString& text){for(auto* field:into)field->setText(text);};
  const auto holds=[](const QList<QLineEdit*>& all,const QString& text){return std::all_of(all.begin(),all.end(),[&](auto* field){return field->text()==text;});};
  const auto answered=[&]{const auto state=window.settings()->saveViewState();return !state.contains("stateError")&&state["setupJobs"].toArray().isEmpty();};
  const auto idle=[&]{return answered()&&save->isEnabled();};
  // Presses Save twice, as an impatient person does, and waits until the desktop asks.
  const auto press=[&]{const int before=secrets.asked;save->click();save->click();
   return waitFor([&]{return bool(secrets.reply)&&!window.settings()->saveViewState()["setupJobs"].toArray().isEmpty();})&&secrets.asked==before+1&&!save->isEnabled();};
  PUTGD_TRY_VERIFY(idle());type(here,"synthetic-login");
  if(kind=="s3"){window.findChild<QPushButton*>("showCredentialSecret")->click();QCOMPARE(here.last()->echoMode(),QLineEdit::Normal);}
  QVERIFY(press());
  PUTGD_VERIFY_STEADY(holds(here,"synthetic-login")&&secrets.asked==1&&here.last()->echoMode()==QLineEdit::Password&&!here.first()->isEnabled(),300);
  // Nothing but the form has it: not the state a crashed window comes back with, and not the configuration.
  {const auto state=window.settings()->saveViewState();QVERIFY(!QJsonDocument(state).toJson().contains("synthetic-login"));QVERIFY(!QJsonDocument(service.document()).toJson().contains("synthetic-login"));
   MainWindow again(fixture.session);QVERIFY(again.settings()->restoreViewState(state));QVERIFY(holds(fields(again,kind=="sftp"),{}));}
  secrets.answer(cancelled);PUTGD_TRY_VERIFY(idle());QVERIFY(holds(here,"synthetic-login"));
  QVERIFY(press());secrets.answer(refused);PUTGD_TRY_VERIFY(idle());QVERIFY(holds(here,"synthetic-login"));
  QVERIFY(press());secrets.answer();PUTGD_TRY_VERIFY(idle());QVERIFY(holds(here,{}));
  // Another destination is opened while the desktop still asks.
  list->setCurrentRow(1);PUTGD_TRY_VERIFY(idle());type(other,"synthetic-other");
  for(const auto& outcome:{Error{},cancelled}){
   list->setCurrentRow(0);PUTGD_TRY_VERIFY(idle());type(here,"synthetic-second");QVERIFY(press());
   list->setCurrentRow(1);QVERIFY(holds(other,"synthetic-other"));
   secrets.answer(outcome);PUTGD_TRY_VERIFY(idle());QVERIFY(holds(other,"synthetic-other"));
   list->setCurrentRow(0);PUTGD_TRY_VERIFY(idle());QVERIFY(holds(here,outcome?QString("synthetic-second"):QString()));
  }
  // Another service is chosen for the same destination while the desktop still asks. The login typed for it earlier stays.
  auto* services=window.findChild<QComboBox*>("storageProvider");const QString elsewhere=kind=="webdav"?"s3":"webdav";
  const auto choose=[&](const QString& service){services->setCurrentIndex(services->findData(service));};
  choose(elsewhere);type(other,"synthetic-earlier");choose(kind);PUTGD_TRY_VERIFY(idle());type(here,"synthetic-third");QVERIFY(press());
  choose(elsewhere);QVERIFY(holds(other,"synthetic-earlier")&&!other.first()->isEnabled());
  secrets.answer();PUTGD_TRY_VERIFY(answered());QVERIFY(holds(other,"synthetic-earlier"));
  choose(kind);PUTGD_TRY_VERIFY(idle());QVERIFY(holds(here,{}));
  // Imgur takes the answer of a setup step by itself. The stored login goes all the same.
  type(here,"synthetic-fourth");QVERIFY(press());choose("imgur");secrets.answer();PUTGD_TRY_VERIFY(answered());
  choose(kind);PUTGD_TRY_VERIFY(idle());QVERIFY(holds(here,{}));type(here,"synthetic-fifth");
  // Closing the page clears it as before, and a late Cancel doesn't bring it back.
  QVERIFY(press());window.settings()->close();QVERIFY(holds(here,{}));
  secrets.answer(cancelled);PUTGD_VERIFY_STEADY(holds(here,{}),300);
 }
 // #4370 with lazy Settings pages and provider panels: storing a login clears typed inputs
 // safely while other provider panels were never built, when switching to another page or
 // destination before the keyring answers, and across closing and reopening Settings.
 void storedLoginClearsSafelyWithLazyPanels(){
  struct AskingStore final:CredentialStore{
   int asked=0;std::function<void(Error)> reply;
   void unlock(const QString&,const QJsonObject&,std::function<void(Error)> done)override{done({});}
   void save(const QString&,const QJsonObject&,Credentials,std::function<void(Error)> done)override{++asked;reply=std::move(done);}
   void answer(const Error& error={}){std::exchange(reply,{})(error);}
  } secrets;
  const Error cancelled{"credential_access_denied","Synthetic cancel.",{}};
  const auto keychain=[](const char* name){return QJsonObject{{"mode","keychain"},{"reference",name}};};
  const QJsonObject dav{{"address","https://dav.example.com/shots/"},{"linkBase",QJsonValue::Null},{"allowInsecureHttp",false}};
  const QJsonObject sftpSettings{{"server","127.0.0.1:2222"},{"user","anna"},{"folder","captures"},{"publicUrlBase",QJsonValue::Null},{"hostKeyFingerprint",QJsonValue::Null}};
  auto s3Profile=Settings::developmentTemplate()["profiles"].toArray().first().toObject();
  s3Profile["id"]="s3-here";s3Profile["credentials"]=keychain("putgd/s3-here");
  auto doc=Settings::defaults();
  doc["profiles"]=QJsonArray{
   s3Profile,
   QJsonObject{{"id","dav-other"},{"label","WebDAV"},{"provider","webdav"},{"settings",dav},{"credentials",keychain("putgd/dav-other")}},
   QJsonObject{{"id","sftp-unopened"},{"label","SFTP"},{"provider","sftp"},{"settings",sftpSettings},{"credentials",keychain("putgd/sftp-unopened")}},
  };
  QTemporaryDir dir;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(doc,{}));
  UiSessionFixture fixture(service,secrets);fixture.setup.setNamedCredentials(sftp::namedCredentials);
  const auto credFields=[](MainWindow& in){return QList<QLineEdit*>{in.findChild<QLineEdit*>("credentialAccessKey"),in.findChild<QLineEdit*>("credentialSecretKey")};};
  const auto type=[](const QList<QLineEdit*>& into,const QString& text){for(auto* field:into)field->setText(text);};
  const auto holds=[](const QList<QLineEdit*>& all,const QString& text){return std::all_of(all.begin(),all.end(),[&](auto* field){return field&&field->text()==text;});};
  const auto answered=[](MainWindow& in){const auto state=in.settings()->saveViewState();return !state.contains("stateError")&&state["setupJobs"].toArray().isEmpty();};
  const auto idle=[&](MainWindow& in){auto* save=in.findChild<QPushButton*>("storeCredentials");return save&&answered(in)&&save->isEnabled();};
  const auto press=[&](MainWindow& in){
   auto* save=in.findChild<QPushButton*>("storeCredentials");
   const int before=secrets.asked;save->click();
   return waitFor([&]{return bool(secrets.reply)&&!in.settings()->saveViewState()["setupJobs"].toArray().isEmpty();})&&secrets.asked==before+1&&!save->isEnabled();
  };
  const auto unopenedPanelsAbsent=[](MainWindow& in){
   for(const char* name:{"sftpDestinationEditor","customUploaderEditor","gcsPanel","gdriveDestinationEditor","dropboxDestinationEditor","catboxDestinationEditor","protonDestinationEditor"})
    if(in.findChild<QWidget*>(name))return false;
   return true;
  };
  QJsonObject savedState;
  {
   MainWindow window(fixture.session);window.resize(1120,900);window.navigate("destinations");window.show();
   const auto fields=credFields(window);auto* list=window.findChild<QListWidget*>("destinationList");
   QVERIFY(unopenedPanelsAbsent(window));
   QVERIFY(!window.findChild<QWidget*>("davDestinationEditor"));
   PUTGD_TRY_VERIFY(idle(window));
   // 1. Save a login on S3, then switch to another Settings page before the keyring answers,
   // while no other provider panel was ever constructed.
   type(fields,"synthetic-page-switch");QVERIFY(press(window));
   window.navigate("settings");QVERIFY(window.settings()->showPage("Output"));
   QVERIFY(unopenedPanelsAbsent(window));QVERIFY(!window.findChild<QWidget*>("davDestinationEditor"));
   secrets.answer();PUTGD_TRY_VERIFY(answered(window));
   QVERIFY(unopenedPanelsAbsent(window));QVERIFY(!window.findChild<QWidget*>("davDestinationEditor"));
   window.navigate("destinations");PUTGD_TRY_VERIFY(idle(window));
   QVERIFY(holds(fields,{}));
   // 2. Save a login on S3, then switch to another destination (WebDAV) before the keyring answers;
   // the other destination keeps its draft and never-opened panels stay unbuilt.
   list->setCurrentRow(1);PUTGD_TRY_VERIFY(idle(window));type(fields,"synthetic-dav-draft");
   list->setCurrentRow(0);PUTGD_TRY_VERIFY(idle(window));type(fields,"synthetic-dest-switch");QVERIFY(press(window));
   list->setCurrentRow(1);QVERIFY(holds(fields,"synthetic-dav-draft"));
   QVERIFY(unopenedPanelsAbsent(window));
   secrets.answer();PUTGD_TRY_VERIFY(idle(window));
   QVERIFY(holds(fields,"synthetic-dav-draft"));QVERIFY(unopenedPanelsAbsent(window));
   list->setCurrentRow(0);PUTGD_TRY_VERIFY(idle(window));QVERIFY(holds(fields,{}));
   // 3. Save a login on S3, switch to General, capture view state and close Settings before the
   // keyring answers; typed credentials clear immediately and never leak into the checkpoint.
   type(fields,"synthetic-reopen");QVERIFY(press(window));
   window.navigate("settings");QVERIFY(window.settings()->showPage("General"));
   savedState=window.settings()->saveViewState();
   QVERIFY(!savedState.contains("stateError"));
   QVERIFY(!savedState["setupJobs"].toArray().isEmpty());
   QVERIFY(!QJsonDocument(savedState).toJson().contains("synthetic-reopen"));
   window.settings()->close();QVERIFY(holds(fields,{}));
  }
  // 4. Reopen Settings in a fresh window from saved state (never opening Destinations or other
  // provider panels first); the keyring answers OK and clears cleanly with all other panels absent.
  MainWindow reopened(fixture.session);reopened.resize(1120,900);
  QVERIFY(reopened.settings()->restoreViewState(savedState));
  QVERIFY(unopenedPanelsAbsent(reopened));QVERIFY(!reopened.findChild<QWidget*>("davDestinationEditor"));
  secrets.answer();PUTGD_TRY_VERIFY(answered(reopened));
  QVERIFY(unopenedPanelsAbsent(reopened));QVERIFY(!reopened.findChild<QWidget*>("davDestinationEditor"));
  reopened.navigate("destinations");reopened.show();PUTGD_TRY_VERIFY(idle(reopened));
  const auto reopenedFields=credFields(reopened);
  QVERIFY(holds(reopenedFields,{}));
  // 5. Save again, close Settings before the keyring cancels, then reopen Settings and Destinations:
  // a late Cancel never restores a cleared login and never constructs unopened panels.
  type(reopenedFields,"synthetic-late-cancel");QVERIFY(press(reopened));
  reopened.navigate("settings");reopened.settings()->close();QVERIFY(holds(reopenedFields,{}));
  secrets.answer(cancelled);PUTGD_TRY_VERIFY(answered(reopened));
  reopened.navigate("destinations");reopened.navigate("settings");reopened.navigate("destinations");
  PUTGD_TRY_VERIFY(idle(reopened));
  QVERIFY(holds(reopenedFields,{}));
  QVERIFY(unopenedPanelsAbsent(reopened));QVERIFY(!reopened.findChild<QWidget*>("davDestinationEditor"));
 }
 // #4342: after Trust key, and after Create folder for SFTP and WebDAV, put.gd asks for another test. It says so beside Test upload,
 // brings that row into view and covers nothing of the button.
 void testAgainIsSaidBesideTheButton(){
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=Settings::defaults();doc["profiles"]=QJsonArray{QJsonObject{{"id","sftp-again"},{"label","SFTP here"},{"provider","sftp"},
   {"settings",QJsonObject{{"server","127.0.0.1:2222"},{"user","anna"},{"folder","/upload/captures"},{"publicUrlBase",QJsonValue::Null},{"hostKeyFingerprint",QJsonValue::Null}}},
   {"credentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}},
   QJsonObject{{"id","dav-again"},{"label","WebDAV here"},{"provider","webdav"},{"settings",QJsonObject{{"address","http://127.0.0.1:8080/dav/shots/"},{"linkBase",QJsonValue::Null},{"allowInsecureHttp",true}}},
   {"credentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}}};QVERIFY(service.save(doc,{}));secrets.setSession("dav-again",{"synthetic-user","synthetic-password",{}});
  UiSessionFixture fixture(service,secrets);fixture.setup.setNamedCredentials(sftp::namedCredentials);
  QStringList steps;QList<JsonReply> replies;
  fixture.setup.setProviderSetup([&](const QString& kind,const Destination&,const QJsonObject&,JsonReply reply,auto){
   if(kind=="inspectAccount"){reply({},{{"line","Connects as anna"}});return;}
   steps.append(kind);replies.append(reply);});
  MainWindow window(fixture.session);window.resize(1120,640);window.navigate("destinations");window.show();window.activateWindow();QVERIFY(putgd::test::waitForWindowActive(&window));
  auto* test=window.findChild<QPushButton*>("testDestination");auto* scroll=window.findChild<QScrollArea*>("destinationScroll");
  const auto uncovered=[&]{const auto r=test->rect().adjusted(4,4,-4,-4);for(const auto& at:{r.topLeft(),r.topRight(),r.center(),r.bottomLeft(),r.bottomRight()})if(window.childAt(test->mapTo(&window,at))!=test)return false;return true;};
  // SFTP's own status, answered at once; empty while another kind of destination shows.
  const auto status=[&]{QString text;window.settings()->sftpCommand({{"action","inspect"}},[&text](Error,QJsonObject state){text=state["status"].toString();});return text;};
  // Nothing is being saved or looked up: put.gd takes a click on Trust key or Create folder only then.
  const auto idle=[&]{const auto state=window.settings()->saveViewState();return !state.contains("stateError")&&state["setupJobs"].toArray().isEmpty();};
  // Presses Test upload as a person does, with time between press and release in which nothing may move. It
  // fails with this error; then comes the button that offers the way out. Answers the step that went wrong.
  bool outOfSight=false;
  const auto failsWith=[&](const Error& error,const char* offer)->QString{
   const auto now=[&](const char* step){const auto place=test->mapTo(&window,QPoint());return QString("%1: Test upload at %2,%3 enabled %4 down %5, steps [%6], says \"%7\"").arg(step).arg(place.x()).arg(place.y()).arg(test->isEnabled()).arg(test->isDown()).arg(steps.join(' '),status());};
   // A person presses a button that has come to rest, not one the page is still laying out.
   QPoint place;QElapsedTimer still;still.start();
   if(!waitFor([&]{const auto at=test->mapTo(&window,QPoint());if(at==place&&test->isEnabled()&&uncovered()&&idle())return still.elapsed()>=250;place=at;still.restart();scroll->ensureWidgetVisible(test);return false;}))return now("Test upload isn't ready");
   steps.clear();const auto at=test->mapTo(&window,test->rect().center());auto* native=window.windowHandle();
   QTest::mousePress(native,Qt::LeftButton,{},at);const auto pressed=now("pressed");putgd::test::settle(100);const auto held=now("held");QTest::mouseRelease(native,Qt::LeftButton,{},at);
   if(!waitFor([&]{return steps==QStringList{"testDestination"};}))return now("the press is lost")+"\n"+pressed+"\n"+held;
   replies.takeFirst()(error,{});auto* button=window.findChild<QPushButton*>(offer);
   if(!waitFor([&]{return button->isVisible()&&button->isEnabled()&&idle();}))return now("the way out isn't offered");
   scroll->verticalScrollBar()->setValue(0);scroll->ensureWidgetVisible(button);outOfSight=!uncovered();
   steps.clear();QTest::mouseClick(button,Qt::LeftButton);return waitFor([&]{return steps.size()==1;})?QString{}:now("the way out doesn't start");};
  Announcements heard;const int narrowest=scroll->widget()->minimumSizeHint().width();
  const QString fingerprint="ED25519 SHA256:lKD1cde7y8vs6nPz/4s3tCa5I1qSUf7Et8Vb93KG/90";
  QCOMPARE(failsWith({"ssh_host_unknown_key","Unknown host key",{{"fingerprint",fingerprint}}},"sftpTrustKey"),QString());QVERIFY(outOfSight);QCOMPARE(steps,QStringList{"trustHostKey"});
  replies.takeFirst()({},{{"fingerprint",fingerprint}});
  PUTGD_TRY_VERIFY(status().contains("Test again"));PUTGD_TRY_VERIFY(uncovered());
  auto* notice=window.findChild<QLabel*>("destinationTestNotice");QVERIFY(notice&&notice->isVisible());
  QVERIFY(notice->text().contains(fingerprint));QCOMPARE(status(),notice->text());
  // The fingerprint is one long word. It doesn't make the page wider, which would push the button out of a narrow window.
  PUTGD_TRY_COMPARE(scroll->widget()->minimumSizeHint().width(),narrowest);
  if(Announcements::supported)PUTGD_TRY_COMPARE(Announcements::said().count(notice->text()),1);

  // Every line of it shows in a narrow window as well.
  const auto wide=window.size();
  for(const int width:{800,660}){window.resize(width,640);PUTGD_TRY_VERIFY(window.width()==width&&notice->height()>=notice->heightForWidth(notice->width()));}
  window.resize(wide);PUTGD_TRY_COMPARE(window.size(),wide);scroll->ensureWidgetVisible(test);PUTGD_TRY_VERIFY(uncovered());

  // The press starts the test, though it takes the keyboard from a field, and the message is gone. A folder the server lacks is the other way to it.
  window.findChild<QLineEdit*>("sftpServer")->setFocus();
  QCOMPARE(failsWith({"sftp_folder_missing","No such folder",{{"path","/upload/captures"}}},"sftpCreateFolder"),QString());QCOMPARE(steps,QStringList{"createFolder"});
  QVERIFY(notice->isHidden());
  replies.takeFirst()({},{{"path","/upload/captures"}});
  PUTGD_TRY_VERIFY(notice->isVisible()&&notice->text().contains("/upload/captures"));PUTGD_TRY_VERIFY(uncovered());QCOMPARE(status(),notice->text());
  if(Announcements::supported)PUTGD_TRY_COMPARE(Announcements::said().count(notice->text()),1);

  // Another folder is another question: the message doesn't stay beside it.
  auto* folder=window.findChild<QLineEdit*>("sftpFolder");folder->setFocus();folder->selectAll();QTest::keyClicks(folder,"/upload/other");
  QVERIFY(notice->isHidden());test->setFocus();

  // WebDAV asks for the same press after Create folder. Its message doesn't follow to another destination.
  auto* list=window.findChild<QListWidget*>("destinationList");list->setCurrentRow(1);
  QCOMPARE(failsWith({"webdav_folder_missing","No such folder",{{"createFolder",true}}},"webdavCreateFolder"),QString());QCOMPARE(steps,QStringList{"createFolder"});
  replies.takeFirst()({},{{"created",true}});
  PUTGD_TRY_COMPARE(notice->text(),QString("Folder created. Test again to check it."));QVERIFY(notice->isVisible());PUTGD_TRY_VERIFY(uncovered());
  list->setCurrentRow(0);PUTGD_TRY_VERIFY(notice->isHidden());
 }
 // #2103: ui.encryptedLinks answers a mode change only once the file has it, so an agent's next
 // call (setup.storeEncryptPassphrase reads the saved mode) never races the save. Two Capture
 // changes made from outside, as a second client makes them, come first; a conflict answers
 // settings_not_saved, never ok.
 void encryptedLinksModeAnswersOnlyOnceSaved(){
  QFETCH(bool,settle);QFETCH(bool,conflict);
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(threeDestinations(),{}));
  UiSessionFixture fixture(service,secrets);DestinationStatus checks(dir.filePath("destination-status.json"),service);fixture.server.setDestinationStatus(&checks);
  const auto saved=[&]{return service.document()["profiles"].toArray().first().toObject();};
  checks.encryptChecked(saved()["id"].toString(),destinationcheck::fingerprint(saved()),true,{});fixture.session.invalidate();
  MainWindow window(fixture.session);window.navigate("destinations");window.show();auto* settings=window.settings();
  // The reply may come up to 8 s later; the shared state outlives a wait that times out.
  const auto drive=[&](const QJsonObject& command,Error* error,QJsonObject* state){struct Answer{bool done=false;Error error;QJsonObject state;};auto answer=std::make_shared<Answer>();settings->encryptedLinksCommand(command,[answer](Error e,QJsonObject s){answer->error=e;answer->state=s;answer->done=true;});if(!waitFor([&]{return answer->done;},10000))return false;*error=answer->error;*state=answer->state;return true;};
  const auto fileMode=[&]{return saved()["encrypt"].toObject()["mode"].toString("off");};
  const auto patch=[&](const QString& publication){bool done=false;Error error;fixture.server.dispatch({{"schemaVersion",1},{"requestId","outside-"+publication},{"session",fixture.server.socketPath()},{"method","settings.patch"},{"params",QJsonObject{{"patch",QJsonObject{{"captureDefaults",QJsonObject{{"publicationMode",publication}}}}},{"expectedRevision",service.revision()}}}},[&](Error e,QJsonObject){error=e;done=true;});return waitFor([&]{return done;})&&!error;};
  Error error;QJsonObject state;
  QVERIFY(waitFor([&]{return drive({{"action","inspect"}},&error,&state)&&state["available"].toBool();}));
  QVERIFY(drive({{"action","mode"},{"mode","on"}},&error,&state));QVERIFY2(!error,qPrintable(error.message));QCOMPARE(fileMode(),QStringLiteral("on"));QVERIFY(state["saved"].toBool());
  QVERIFY(patch("private"));QVERIFY(patch("default"));
  if(settle)QVERIFY(waitFor([&]{return settings->saveViewState()["baseRevision"].toString()==service.revision();}));
  // The resident refuses the next save as a conflict, as it does when the file changed under it.
  if(conflict)fixture.client.failOnce.insert("settings.save",{"config_conflict","Settings changed elsewhere.",{}});
  QVERIFY(drive({{"action","mode"},{"mode","passphrase"}},&error,&state));
  if(conflict){QCOMPARE(error.code,QStringLiteral("settings_not_saved"));QCOMPARE(fileMode(),QStringLiteral("on"));}
  else{QVERIFY2(!error,qPrintable(error.message));QCOMPARE(fileMode(),QStringLiteral("passphrase"));QVERIFY(state["saved"].toBool());}
  QCOMPARE(service.document()["captureDefaults"].toObject()["publicationMode"].toString(),QStringLiteral("default"));
 }
 // #2103: a window that hasn't yet read a change made elsewhere never answers from its stale copy:
 // with Off saved by another client, choosing the passphrase mode the window still shows isn't ok
 // until the resident confirms it.
 void encryptedLinksModeIsConfirmedByTheResident(){
  QFETCH(bool,late);
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});QVERIFY(service.save(threeDestinations(),{}));
  UiSessionFixture fixture(service,secrets);DestinationStatus checks(dir.filePath("destination-status.json"),service);fixture.server.setDestinationStatus(&checks);
  const auto saved=[&]{return service.document()["profiles"].toArray().first().toObject();};
  checks.encryptChecked(saved()["id"].toString(),destinationcheck::fingerprint(saved()),true,{});fixture.session.invalidate();
  MainWindow window(fixture.session);window.navigate("destinations");window.show();auto* settings=window.settings();
  struct Answer{bool done=false;Error error;};
  const auto drive=[&](const QString& mode){auto answer=std::make_shared<Answer>();settings->encryptedLinksCommand({{"action","mode"},{"mode",mode}},[answer](Error e,QJsonObject){answer->error=e;answer->done=true;});return answer;};
  const auto fileMode=[&]{return saved()["encrypt"].toObject()["mode"].toString("off");};
  QVERIFY(waitFor([&]{auto inspect=std::make_shared<QJsonObject>();settings->encryptedLinksCommand({{"action","inspect"}},[inspect](Error,QJsonObject s){*inspect=s;});return waitFor([&]{return !inspect->isEmpty();})&&(*inspect)["available"].toBool();}));
  {auto answer=drive("passphrase");QVERIFY(waitFor([&]{return answer->done;},10000));QVERIFY2(!answer->error,qPrintable(answer->error.message));QCOMPARE(fileMode(),QStringLiteral("passphrase"));}
  // Another client turns it off; the window doesn't read that until the held snapshots go, or
  // (late) a snapshot the resident read before the change answers after it. The resident tells a
  // window about a change with refreshSnapshot (UiApplicationController), which joins one in flight.
  QObject::disconnect(&service,&SettingsService::statusChanged,&fixture.session,&UiSession::invalidate);
  QObject::connect(&service,&SettingsService::statusChanged,&fixture.session,[&]{fixture.session.refreshSnapshot();});
  if(late){bool read=false;fixture.client.replyDelayMs.insert("ui.snapshot",300);fixture.client.beforeDispatch=[&](const QString& method,const QJsonObject&){if(method=="ui.snapshot")read=true;};fixture.session.refreshSnapshot();const bool dispatched=waitFor([&]{return read;});fixture.client.beforeDispatch={};QVERIFY(dispatched);}
  else fixture.client.hold=[](const QString& method,const QJsonObject&){return method=="ui.snapshot";};
  auto off=service.document();auto profiles=off["profiles"].toArray();auto profile=profiles.first().toObject();profile["encrypt"]=QJsonObject{{"mode","off"}};profiles[0]=profile;off["profiles"]=profiles;
  bool done=false;fixture.server.dispatch({{"schemaVersion",1},{"requestId","outside-off"},{"session",fixture.server.socketPath()},{"method","settings.save"},{"params",QJsonObject{{"document",off},{"expectedRevision",service.revision()}}}},[&](Error e,QJsonObject){QVERIFY(!e);done=true;});QVERIFY(waitFor([&]{return done;}));QCOMPARE(fileMode(),QStringLiteral("off"));
  auto answer=drive("passphrase");
  PUTGD_VERIFY_STEADY(!answer->done||answer->error,100);
  fixture.client.hold={};while(fixture.client.release()){}
  QVERIFY(waitFor([&]{return answer->done;},10000));
  if(!answer->error)QCOMPARE(fileMode(),QStringLiteral("passphrase"));else QCOMPARE(answer->error.code,QStringLiteral("settings_not_saved"));
 }
 void encryptedLinksModeIsConfirmedByTheResident_data(){QTest::addColumn<bool>("late");QTest::newRow("snapshot held")<<false;QTest::newRow("snapshot read before the change, answered after")<<true;}
 void encryptedLinksModeAnswersOnlyOnceSaved_data(){
  QTest::addColumn<bool>("settle");QTest::addColumn<bool>("conflict");
  QTest::newRow("right after the outside changes")<<false<<false;QTest::newRow("once the window has them")<<true<<false;QTest::newRow("refused as a conflict")<<true<<true;
 }
 // #3769: a brand-new keychain destination has never saved credentials, so it never shows
 // "Unlock saved credentials" or "Locked in the system keychain". Once credentials have been
 // written to the keychain and aren't loaded yet, Unlock appears as before.
 void newKeychainDestinationNeverShowsUnlockSavedCredentials(){
  QTemporaryDir dir;CredentialStore secrets;
  SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=Settings::defaults();
  QVERIFY(service.save(doc,{}));
  DestinationStatus checks(dir.filePath("destination-status.json"),service);
  checks.load();
  secrets.setKeychainKnown([&checks](const QString& ref){return checks.keychainSaved(ref);});
  // Add a brand-new keychain S3 destination AFTER startup (as Add destination does).
  auto profile=Settings::developmentTemplate()["profiles"].toArray().first().toObject();
  profile["id"]="brand-new-s3";
  profile["credentials"]=QJsonObject{{"mode","keychain"},{"reference","putgd/brand-new-s3"}};
  doc["profiles"]=QJsonArray{profile};
  QVERIFY(service.save(doc,service.revision()));

  UiSessionFixture fixture(service,secrets);
  fixture.setup.setNamedCredentials(http::namedCredentials);
  fixture.server.setDestinationStatus(&checks);
  fixture.setup.setDestinationStatus(&checks);
  S3Provider s3(secrets);
  fixture.setup.setProviderSetup([&](const QString& kind,const Destination& dest,const QJsonObject&,JsonReply reply,auto){
   if(kind!="testDestination"){reply({"setup_unsupported","",{}},{});return;}
   if(auto err=s3.readiness(dest)){reply(err,{});return;}
   reply({},{{"publicReachable",true},{"cleanupStatus","removed"}});
  });

  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* unlock=window.findChild<QPushButton*>("unlockCredentials");
  auto* hint=window.findChild<QLabel*>("storedCredentialHint");
  QVERIFY(unlock&&hint);
  PUTGD_TRY_VERIFY(hint->text()==QStringLiteral("None stored"));
  QVERIFY(!unlock->isVisibleTo(&window));

  // Testing with empty fields on a brand-new destination never mentions Unlock saved credentials.
  window.findChild<QPushButton*>("testDestination")->click();
  auto* status=window.findChild<QLabel*>("destinationStatus");
  QVERIFY(status);
  PUTGD_TRY_VERIFY(!status->text().isEmpty()&&status->text().contains("No credentials are entered"));
  QVERIFY(!status->text().contains("Unlock saved credentials"));

  // Once put.gd has recorded a saved keychain entry (and it isn't cached), Unlock IS offered.
  checks.keychainWritten("putgd/brand-new-s3");
  bool hinted=false;QJsonObject hintReply;
  fixture.session.request("setup.credentialHint",{{"profileId","brand-new-s3"},{"expectedRevision",service.revision()}},this,[&](Error e,QJsonObject v){QVERIFY(!e);hintReply=v;hinted=true;});
  PUTGD_TRY_VERIFY(hinted);
  QCOMPARE(hintReply["locked"].toBool(),true);
  emit fixture.session.credentialsChanged();
  PUTGD_TRY_VERIFY(hint->text().contains("Locked in the system keychain"));
  QVERIFY(unlock->isVisibleTo(&window));
 }
 // #3769: typing credentials into the form and clicking Test upload / Test upload and link
 // tests those credentials in memory without saving them, falls back to saved values for empty
 // fields, and gives the real error for partial credentials.
 void testDestinationUsesTypedCredentialsInMemoryAndFallsBackToSaved(){
  QTemporaryDir dir;CredentialStore secrets;
  SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto s3Profile=Settings::developmentTemplate()["profiles"].toArray().first().toObject();
  s3Profile["id"]="s3-new";
  s3Profile["credentials"]=QJsonObject{{"mode","keychain"},{"reference","putgd/s3-new"}};
  QJsonObject sftpProfile{
   {"id","sftp-new"},{"label","My SFTP"},{"provider","sftp"},
   {"settings",QJsonObject{{"server","127.0.0.1:2222"},{"user","demo"},{"folder","/uploads"},{"publicUrlBase",QJsonValue::Null},{"hostKeyFingerprint",QJsonValue::Null}}},
   {"credentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}
  };
  QJsonObject webdavProfile{
   {"id","dav-new"},{"label","My WebDAV"},{"provider","webdav"},
   {"settings",QJsonObject{{"address","http://127.0.0.1:8080/dav/"},{"linkBase",QJsonValue::Null},{"allowInsecureHttp",true}}},
   {"credentials",QJsonObject{{"mode","keychain"},{"reference","putgd/webdav/dav-new"}}}
  };
  auto catboxSettings=catbox::defaults(catbox::catboxId);
  catboxSettings["useUserhash"]=true;
  QJsonObject catboxProfile{
   {"id","catbox-new"},{"label","My Catbox"},{"provider","catbox"},
   {"settings",catboxSettings},
   {"credentials",QJsonObject{{"mode","keychain"},{"reference","putgd/catbox/catbox-new"}}}
  };
  auto doc=Settings::defaults();
  doc["profiles"]=QJsonArray{s3Profile,sftpProfile,webdavProfile,catboxProfile};
  QVERIFY(service.save(doc,{}));
  DestinationStatus checks(dir.filePath("destination-status.json"),service);
  checks.load();
  secrets.setKeychainKnown([&checks](const QString& ref){return checks.keychainSaved(ref);});
  // Reset keychain entries so all four act like freshly added destinations.
  checks.keychainErased("putgd/s3-new");
  checks.keychainErased("putgd/webdav/dav-new");
  checks.keychainErased("putgd/catbox/catbox-new");

  UiSessionFixture fixture(service,secrets);
  fixture.setup.setNamedCredentials(http::namedCredentials);
  fixture.server.setDestinationStatus(&checks);
  fixture.setup.setDestinationStatus(&checks);
  fixture.setup.setNamedCredentials([](const QJsonObject& profile,const QMap<QString,QString>& values,QStringList* names){
   if(profile["provider"]=="sftp")return sftp::namedCredentials(profile,values,names);
   if(profile["provider"]=="gcs")return gcs::namedCredentials(profile,values,names);
   if(catbox::isCatboxFamily(profile["provider"].toString()))return catbox::namedCredentials(profile,values,names);
   return http::namedCredentials(profile,values,names);
  });

  QString lastProfile;QJsonObject lastInput;int testCalls=0;
  fixture.setup.setProviderSetup([&](const QString& kind,const Destination& dest,const QJsonObject& input,JsonReply reply,auto){
   if(kind!="testDestination"){reply({},{});return;}
   ++testCalls;lastProfile=dest.profileId;lastInput=input;
   if(dest.providerId=="sftp")reply({},{{"summary","Connected to 127.0.0.1:2222 as demo. Upload and cleanup succeeded."}});
   else if(dest.providerId=="catbox")reply({},{{"service","Catbox"},{"uploaded",false},{"reachable",true},{"userhash","format_ok"}});
   else reply({},{{"publicReachable",true},{"cleanupStatus","removed"}});
  });

  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* list=window.findChild<QListWidget*>("destinationList");
  auto* access=window.findChild<QLineEdit*>("credentialAccessKey");
  auto* secret=window.findChild<QLineEdit*>("credentialSecretKey");
  auto* testBtn=window.findChild<QPushButton*>("testDestination");
  auto* status=window.findChild<QLabel*>("destinationStatus");
  QVERIFY(list&&access&&secret&&testBtn&&status);

  // 1. S3: type access + secret without clicking Save to keychain -> test uses them in memory, never saves.
  access->setText("TYPED-S3-ACCESS");
  secret->setText("TYPED-S3-SECRET-CANARY");
  testBtn->click();
  PUTGD_TRY_COMPARE(testCalls,1);
  QCOMPARE(lastProfile,QStringLiteral("s3-new"));
  QCOMPARE(lastInput["accessKey"].toString(),QStringLiteral("TYPED-S3-ACCESS"));
  QCOMPARE(lastInput["secretKey"].toString(),QStringLiteral("TYPED-S3-SECRET-CANARY"));
  PUTGD_TRY_VERIFY(window.settings()->saveViewState()["setupJobs"].toArray().isEmpty());
  // Typed credentials stay in fields and were NEVER saved to CredentialStore, config, or DestinationStatus.
  QCOMPARE(access->text(),QStringLiteral("TYPED-S3-ACCESS"));
  QCOMPARE(secret->text(),QStringLiteral("TYPED-S3-SECRET-CANARY"));
  QVERIFY(!secrets.cached("s3-new",s3Profile["credentials"].toObject()).has_value());
  QVERIFY(!checks.keychainSaved("putgd/s3-new"));
  QCOMPARE(checks.publicJson()["s3-new"].toObject()["state"].toString(),QStringLiteral("untested"));
  QVERIFY(!QJsonDocument(service.document()).toJson().contains("TYPED-S3-SECRET-CANARY"));
  QVERIFY(!QJsonDocument(window.settings()->saveViewState()).toJson().contains("TYPED-S3-SECRET-CANARY"));

  // 2. S3 partial typed with NO saved credentials: real error naming the missing secret access key.
  secret->clear();
  testBtn->click();
  PUTGD_TRY_VERIFY(status->text().contains("Enter the secret access key"));
  QVERIFY(!status->text().contains("Unlock saved credentials"));
  QCOMPARE(testCalls,1);

  // 3. S3 partial typed WITH saved credentials: empty Access key ID falls back to saved one.
  access->clear();
  secrets.setSession("s3-new",{"SAVED-S3-ACCESS","SAVED-S3-SECRET","SAVED-S3-TOKEN"});
  // Use session mode so cached() finds the session entry.
  {
   auto d=service.document();auto p=d["profiles"].toArray();auto o=p[0].toObject();
   o["credentials"]=QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}};
   p[0]=o;d["profiles"]=p;QVERIFY(service.save(d,service.revision()));
  }
  PUTGD_TRY_COMPARE(fixture.session.revision(),service.revision());
  PUTGD_TRY_VERIFY(window.settings()->flushAutosave());
  secret->setText("NEW-TYPED-SECRET");
  testBtn->click();
  PUTGD_TRY_COMPARE(testCalls,2);
  QCOMPARE(lastInput["accessKey"].toString(),QStringLiteral("SAVED-S3-ACCESS"));
  QCOMPARE(lastInput["secretKey"].toString(),QStringLiteral("NEW-TYPED-SECRET"));
  QCOMPARE(lastInput["sessionToken"].toString(),QStringLiteral("SAVED-S3-TOKEN"));
  PUTGD_TRY_VERIFY(window.settings()->saveViewState()["setupJobs"].toArray().isEmpty());
  // Saved credential remains untouched!
  QCOMPARE(secrets.cached("s3-new",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}})->secretKey,QStringLiteral("SAVED-S3-SECRET"));

  // 4. SFTP: type password without saving, while a passphrase IS saved -> merges typed password + saved passphrase!
  Credentials savedSftp;savedSftp.values.insert("passphrase","SAVED-SSH-PASSPHRASE");
  secrets.setSession("sftp-new",savedSftp);
  list->setCurrentRow(1);
  auto* sftpPass=window.findChild<QLineEdit*>("sftpPassword");
  QVERIFY(sftpPass);
  sftpPass->setText("TYPED-SFTP-PASS-CANARY");
  testBtn->click();
  PUTGD_TRY_COMPARE(testCalls,3);
  QCOMPARE(lastProfile,QStringLiteral("sftp-new"));
  QCOMPARE(lastInput["values"].toObject()["password"].toString(),QStringLiteral("TYPED-SFTP-PASS-CANARY"));
  QCOMPARE(lastInput["values"].toObject()["passphrase"].toString(),QStringLiteral("SAVED-SSH-PASSPHRASE"));
  PUTGD_TRY_VERIFY(window.settings()->saveViewState()["setupJobs"].toArray().isEmpty());
  // Saved SFTP store still has no password!
  QVERIFY(secrets.cached("sftp-new",sftpProfile["credentials"].toObject())->values.value("password").isEmpty());
  QVERIFY(!QJsonDocument(window.settings()->saveViewState()).toJson().contains("TYPED-SFTP-PASS-CANARY"));

  // 5. WebDAV: typed user + password tested in memory without saving.
  list->setCurrentRow(2);
  access->setText("davuser");
  secret->setText("TYPED-DAV-PASS");
  testBtn->click();
  PUTGD_TRY_COMPARE(testCalls,4);
  QCOMPARE(lastProfile,QStringLiteral("dav-new"));
  QCOMPARE(lastInput["accessKey"].toString(),QStringLiteral("davuser"));
  QCOMPARE(lastInput["secretKey"].toString(),QStringLiteral("TYPED-DAV-PASS"));
  PUTGD_TRY_VERIFY(window.settings()->saveViewState()["setupJobs"].toArray().isEmpty());
  QVERIFY(!secrets.cached("dav-new",webdavProfile["credentials"].toObject()).has_value());

  // 6. Catbox with userhash: typed userhash tested in memory without saving.
  list->setCurrentRow(3);
  auto* catboxHash=window.findChild<QLineEdit*>("catboxUserhash");
  QVERIFY(catboxHash);
  catboxHash->setText("abcdef1234567890");
  testBtn->click();
  PUTGD_TRY_COMPARE(testCalls,5);
  QCOMPARE(lastProfile,QStringLiteral("catbox-new"));
  QCOMPARE(lastInput["values"].toObject()["userhash"].toString(),QStringLiteral("abcdef1234567890"));
  PUTGD_TRY_VERIFY(window.settings()->saveViewState()["setupJobs"].toArray().isEmpty());
  QVERIFY(!secrets.cached("catbox-new",catboxProfile["credentials"].toObject()).has_value());
 }
 // #3916: the Destinations list reports every destination's credential state on open without
 // selecting rows or touching the OS keyring, never claims "Ready to test" when credentials are
 // missing or locked, and never flickers a destination whose credentials are already loaded.
 void destinationListReportsCredentialsForAllRowsWithoutUnlocking(){
  struct CountingStore final:CredentialStore {
   int unlockCalls=0;
   void unlock(const QString&,const QJsonObject&,std::function<void(Error)> reply)override{++unlockCalls;reply({});}
   void loadKeychain(const QString& id,const QJsonObject& ref,Credentials value){rememberRead(id,ref,std::move(value));}
  };
  QTemporaryDir dir;CountingStore secrets;
  SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=Settings::developmentTemplate();
  auto base=doc["profiles"].toArray().first().toObject();
  auto makeS3=[&](const QString& id,const QString& label,const QString& mode,const QJsonValue& ref){
   auto p=base;p["id"]=id;p["label"]=label;p["credentials"]=QJsonObject{{"mode",mode},{"reference",ref}};return p;
  };
  const QJsonObject storedRef{{"mode","keychain"},{"reference","putgd/stored-s3"}};
  doc["profiles"]=QJsonArray{
   makeS3("stored-s3","Stored S3","keychain","putgd/stored-s3"),
   makeS3("no-creds-s3","No Creds S3","keychain","putgd/no-creds-s3"),
   makeS3("session-s3","Session S3","session",QJsonValue::Null)
  };
  doc["captureDefaults"]=QJsonObject{{"destination","upload"},{"profileId","stored-s3"},{"publicationMode","default"}};
  auto actions=doc["actions"].toObject();
  for(const auto& name:Settings::actionNames()){auto action=actions[name].toObject();action["destination"]="default";action["profileId"]=QJsonValue::Null;actions[name]=action;}
  doc["actions"]=actions;
  const auto saved=service.save(doc,{});QVERIFY2(saved,qPrintable(saved.error.code+": "+saved.error.message));
  DestinationStatus checks(dir.filePath("destination-status.json"),service);
  checks.load();
  checks.keychainWritten("putgd/stored-s3");
  checks.keychainErased("putgd/no-creds-s3");
  secrets.setKeychainKnown([&checks](const QString& ref){return checks.keychainSaved(ref);});

  // 1. Keyring locked (stored-s3 saved in keychain, not cached): no row says "Ready to test".
  {
   UiSessionFixture fixture(service,secrets);
   fixture.server.setDestinationStatus(&checks);
   fixture.setup.setDestinationStatus(&checks);
   MainWindow window(fixture.session);window.navigate("destinations");window.show();
   auto* list=window.findChild<QListWidget*>("destinationList");
   QVERIFY(list&&list->count()==3);
   QCOMPARE(list->item(0)->text(),QStringLiteral("Stored S3\nDefault · Locked in the system keychain"));
   QCOMPARE(list->item(1)->text(),QStringLiteral("No Creds S3\nNeeds credentials"));
   QCOMPARE(list->item(2)->text(),QStringLiteral("Session S3\nNeeds credentials"));
   QCOMPARE(secrets.unlockCalls,0);
   // After stored-s3 is unlocked and the snapshot refreshes, row 0 updates without touching rows 1-2.
   secrets.loadKeychain("stored-s3",storedRef,{"DEMOKEY1111","demo-secret",{}});
   fixture.session.refreshSnapshot();
   PUTGD_TRY_COMPARE(list->item(0)->text(),QStringLiteral("Stored S3\nDefault · Ready to test"));
   QCOMPARE(list->item(1)->text(),QStringLiteral("No Creds S3\nNeeds credentials"));
   QCOMPARE(list->item(2)->text(),QStringLiteral("Session S3\nNeeds credentials"));
   QCOMPARE(secrets.unlockCalls,0);
  }
  // 2. Keyring unlocked (stored-s3 already cached before Destinations opens): zero flicker on row 0,
  // and rows 1-2 immediately show "Needs credentials" before any click or credentialHint reply.
  {
   UiSessionFixture fixture(service,secrets);
   fixture.server.setDestinationStatus(&checks);
   fixture.setup.setDestinationStatus(&checks);
   MainWindow window(fixture.session);window.navigate("destinations");window.show();
   auto* list=window.findChild<QListWidget*>("destinationList");
   QVERIFY(list&&list->count()==3);
   QCOMPARE(list->item(0)->text(),QStringLiteral("Stored S3\nDefault · Ready to test"));
   QCOMPARE(list->item(1)->text(),QStringLiteral("No Creds S3\nNeeds credentials"));
   QCOMPARE(list->item(2)->text(),QStringLiteral("Session S3\nNeeds credentials"));
   PUTGD_COMPARE_STEADY(list->item(0)->text(),QStringLiteral("Stored S3\nDefault · Ready to test"),100);
   QCOMPARE(secrets.unlockCalls,0);
  }
 }
 // #4300: Credential storage switched to Session only and back in one window names the same keychain
 // entry again, so put.gd still knows that it saved the login there.
 void switchingToSessionAndBackKeepsTheSavedLogin_data(){
  QTest::addColumn<QString>("provider");QTest::addColumn<QString>("reference");QTest::addColumn<QJsonObject>("settings");
  auto r2Settings=r2::defaults();r2Settings["accountId"]=QString(32,'a');r2Settings["bucket"]="synthetic-bucket";
  QTest::newRow("Cloudflare R2")<<r2::providerId<<"putgd/r2/kept"<<r2Settings;
  auto b2Settings=b2::defaults();b2Settings["bucket"]="synthetic-bucket";
  QTest::newRow("Backblaze B2")<<"backblaze-b2"<<"putgd/b2/kept"<<b2Settings;
  auto nextcloudSettings=dav::defaults(dav::nextcloudId);nextcloudSettings["server"]="https://cloud.example.test";
  QTest::newRow("Nextcloud")<<QString(dav::nextcloudId)<<"putgd/nextcloud/kept"<<nextcloudSettings;
  auto webdavSettings=dav::defaults(dav::webdavId);webdavSettings["address"]="https://dav.example.test/files/";
  QTest::newRow("WebDAV")<<QString(dav::webdavId)<<"putgd/webdav/kept"<<webdavSettings;
  auto httpSettings=http::defaults();httpSettings["requestUrl"]="https://media.example.test/upload";
  QTest::newRow("Custom uploader")<<QString(http::providerId)<<"putgd/http/kept"<<httpSettings;
 }
 void switchingToSessionAndBackKeepsTheSavedLogin(){
  QFETCH(QString,provider);QFETCH(QString,reference);QFETCH(QJsonObject,settings);
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=Settings::defaults();const QJsonObject keychain{{"mode","keychain"},{"reference",reference}};
  doc["profiles"]=QJsonArray{QJsonObject{{"id","kept"},{"label","Kept"},{"provider",provider},{"settings",settings},{"credentials",keychain}}};
  const auto saved=service.save(doc,{});QVERIFY2(saved,qPrintable(saved.error.code+": "+saved.error.message));
  DestinationStatus checks(dir.filePath("destination-status.json"),service);
  UiSessionFixture fixture(service,secrets);checks.follow(fixture.operations());
  fixture.server.setDestinationStatus(&checks);fixture.setup.setDestinationStatus(&checks);
  checks.keychainWritten(reference);QVERIFY(checks.publicJson()["kept"].toObject()["savedLogin"].toBool());
  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* storage=window.findChild<QComboBox*>("credentialMode");QVERIFY(storage);
  const auto credentials=[&]{return service.document()["profiles"].toArray().first().toObject()["credentials"].toObject();};
  storage->setCurrentIndex(storage->findData("session"));PUTGD_COMPARE_STEADY(credentials()["mode"].toString(),QString("session"),300);
  storage->setCurrentIndex(storage->findData("keychain"));PUTGD_TRY_COMPARE(credentials(),keychain);
  QVERIFY(checks.publicJson()["kept"].toObject()["savedLogin"].toBool());
 }
 // #4318: after a restart the window no longer knows which keychain entry the destination named before This session only.
 void backToTheKeychainAfterARestartNamesTheSavedEntry_data(){
  QTest::addColumn<QString>("provider");QTest::addColumn<QString>("entry");
  QTest::newRow("WebDAV")<<QString(dav::webdavId)<<"putgd/webdav/kept";
  QTest::newRow("Cloudflare R2 moved from S3")<<r2::providerId<<"putgd/kept";
 }
 void backToTheKeychainAfterARestartNamesTheSavedEntry(){
  QFETCH(QString,provider);QFETCH(QString,entry);
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto settings=provider==r2::providerId?r2::defaults():dav::defaults(provider);
  if(provider==r2::providerId){settings["accountId"]=QString(32,'a');settings["bucket"]="synthetic-bucket";}else settings["address"]="https://dav.example.test/files/";
  auto doc=Settings::defaults();const QJsonObject keychain{{"mode","keychain"},{"reference",entry}};
  const auto use=[&](const QJsonObject& credentials){
   doc["profiles"]=QJsonArray{QJsonObject{{"id","kept"},{"label","Kept"},{"provider",provider},{"settings",settings},{"credentials",credentials}}};
   return service.save(doc,service.revision());
  };
  QVERIFY(use(keychain));
  {DestinationStatus before(dir.filePath("destination-status.json"),service);before.keychainWritten(entry);}
  QVERIFY(use({{"mode","session"},{"reference",QJsonValue::Null}}));
  DestinationStatus checks(dir.filePath("destination-status.json"),service);checks.load();
  UiSessionFixture fixture(service,secrets);checks.follow(fixture.operations());
  fixture.server.setDestinationStatus(&checks);fixture.setup.setDestinationStatus(&checks);
  bool told=false;fixture.session.refreshSnapshot([&](Error error){told=!error;});PUTGD_TRY_VERIFY(told);
  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* storage=window.findChild<QComboBox*>("credentialMode");QVERIFY(storage);
  storage->setCurrentIndex(storage->findData("keychain"));
  PUTGD_TRY_COMPARE(service.document()["profiles"].toArray().first().toObject()["credentials"].toObject(),keychain);
  QVERIFY(checks.publicJson()["kept"].toObject()["savedLogin"].toBool());
 }
 // #4299: "Add credentials…" goes to the control that this destination's credential is entered in, for every
 // type in Add destination. A new type fails here until it's listed.
 void addCredentialsGoesToEachDestinationsOwnField(){
  const auto with=[](QJsonObject settings,const QJsonObject& changes){for(auto it=changes.begin();it!=changes.end();++it)settings[it.key()]=it.value();return settings;};
  const auto s3Settings=Settings::developmentTemplate()["profiles"].toArray().first().toObject()["settings"].toObject();
  const QJsonObject bucket{{"bucket","synthetic-bucket"}};
  const QJsonObject driveAccount{{"accountId","synthetic-account"},{"accountName","designer@example.invalid"},{"folderId","root"}};
  const QJsonObject dropboxAccount{{"accountId","synthetic-account"},{"accountName","designer@example.invalid"}};
  struct Case{QString provider;QJsonObject settings;QString field;QMap<QString,QString> stored={};};
  const QList<Case> cases{
   {"s3",with(s3Settings,bucket),"credentialAccessKey"},
   {"backblaze-b2",with(b2::defaults(),bucket),"credentialAccessKey"},
   {r2::providerId,with(r2::defaults(),bucket),"credentialAccessKey"},
   {gcs::providerId,with(gcs::defaults(),bucket),"gcsServiceAccountJson"},
   {catbox::catboxId,with(catbox::defaults(catbox::catboxId),{{"useUserhash",true}}),"catboxUserhash"},
   {dav::webdavId,with(dav::defaults(dav::webdavId),{{"address","https://files.example.invalid/dav/"}}),"credentialAccessKey"},
   {dav::nextcloudId,with(dav::defaults(dav::nextcloudId),{{"server","https://cloud.example.invalid"},{"accountName","designer"}}),"nextcloudSignIn"},
   // Signing in needs an OAuth client: the build's own, or the one stored here.
   {gdrive::providerId,with(gdrive::defaults(),driveAccount),gdrive::hasBuiltInOAuthClient()?"gdriveSignIn":"gdriveClientJson"},
   {gdrive::providerId,with(gdrive::defaults(),driveAccount),"gdriveSignIn",{{gdrive::oauthClientKey(),"synthetic-client"}}},
   {dropbox::providerId,with(dropbox::defaults(),dropboxAccount),dropbox::hasBuiltInOAuthClient()?"dropboxSignIn":"dropboxAppKey"},
   {dropbox::providerId,with(dropbox::defaults(),dropboxAccount),"dropboxSignIn",{{dropbox::appKeyKey(),"synthetic-key"}}},
   {http::providerId,with(http::defaults(),{{"requestUrl","https://upload.example.invalid/"},{"headers",QJsonArray{QJsonObject{{"name","X-Key"},{"secret",true}}}}}),"uploaderHeaderValue0"},
  };
  // These never show "Needs credentials": they have none, or keep them optional or in an account of their own.
  QSet<QString> listed{"sftp","proton-drive","uguu","litterbox","imgur"};
  for(const auto& c:cases)listed.insert(c.provider);
  for(const auto& type:SettingsWindow::destinationTypes())QVERIFY2(listed.contains(type.id),qPrintable(type.id+": say where its Add credentials link goes"));

  QTemporaryDir dir;CredentialStore secrets;
  SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=Settings::defaults();QJsonArray profiles;
  for(const auto& c:cases){
   const auto id="synthetic-"+QString::number(profiles.size());
   if(!c.stored.isEmpty()){Credentials value;value.values=c.stored;secrets.setSession(id,value);}
   profiles.append(QJsonObject{{"id",id},{"label",id},{"provider",c.provider},{"settings",c.settings},{"credentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}});
  }
  doc["profiles"]=profiles;const auto saved=service.save(doc,{});QVERIFY2(saved,qPrintable(saved.error.message));
  UiSessionFixture fixture(service,secrets);
  fixture.setup.setNamedCredentials([](const QJsonObject& profile,const QMap<QString,QString>& values,QStringList* names)->Error{
   const auto provider=profile["provider"].toString();
   if(provider==gdrive::providerId)return gdrive::namedCredentials(profile,values,names);
   if(provider==dropbox::providerId)return dropbox::namedCredentials(profile,values,names);
   if(provider==gcs::providerId)return gcs::namedCredentials(profile,values,names);
   if(provider==catbox::catboxId)return catbox::namedCredentials(profile,values,names);
   if(provider==http::providerId)return http::namedCredentials(profile,values,names);
   return {};
  });
  MainWindow window(fixture.session);window.resize(1060,680);window.navigate("destinations");window.show();window.activateWindow();
  auto* list=window.findChild<QListWidget*>("destinationList");auto* link=window.findChild<QPushButton*>("addDestinationCredentials");
  QVERIFY(list&&link);QCOMPARE(list->count(),int(cases.size()));
  // Every miss is reported, not only the first.
  QStringList missed;
  const auto follow=[&](const QString& name,const QString& field){
   list->setFocus();
   if(!waitFor([&]{return link->isVisible();})){missed.append(name+": no Add credentials link");return;}
   link->click();
   const auto reached=[&]{auto* focus=window.focusWidget();return focus&&focus->objectName()==field&&focus->isVisible()&&focus->visibleRegion().contains(focus->rect().center());};
   if(!waitFor(reached,2000)){auto* focus=window.focusWidget();missed.append(name+": "+field+" not reached, focus is on "+(focus?focus->objectName()+(focus->isVisible()?"":" (hidden)"):QString("nothing")));}
  };
  for(int row=0;row<cases.size();++row){
   const auto& c=cases[row];const auto name=c.provider+(c.stored.isEmpty()?"":" with its client");
   list->setCurrentRow(row);
   // Once the resident has said what's stored, the page stops changing.
   if(!waitFor([&]{const auto text=window.findChild<QLabel*>("storedCredentialHint")->text();return !text.isEmpty()&&text!=QStringLiteral("Checking…");}))missed.append(name+": no stored credential state");
   follow(name,c.field);
   // Nextcloud asks for a login and an app password instead once that is chosen.
   if(c.provider==dav::nextcloudId){window.findChild<QPushButton*>("nextcloudUseAppPassword")->click();follow(name+" app password","credentialAccessKey");}
  }
  QVERIFY2(missed.isEmpty(),qPrintable(missed.join("\n")));
 }
 // #4392: after importing an .sxcu with a JSON/XML secret body, the body is held waiting for Store,
 // so "Add credentials…" focuses Store instead of the empty Body text box.
 void addCredentialsFocusesStoreAfterImportingSecretBody(){
  QTemporaryDir dir;CredentialStore secrets;
  SettingsService service(dir.filePath("config.json"),[](auto provider,auto value){return provider==http::providerId?http::validateSettings(value):Error{};});
  auto doc=Settings::defaults();
  doc["profiles"]=QJsonArray{QJsonObject{{"id","synthetic-http"},{"label","Custom HTTP"},{"provider",http::providerId},
   {"settings",http::defaults()},{"credentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}}};
  const auto saved=service.save(doc,{});QVERIFY2(saved,qPrintable(saved.error.message));
  UiSessionFixture fixture(service,secrets);
  fixture.setup.setNamedCredentials(http::namedCredentials);
  MainWindow window(fixture.session);window.resize(1060,680);window.navigate("destinations");window.show();window.activateWindow();
  auto* panel=window.findChild<CustomUploaderPanel*>("customUploaderEditor");
  auto* data=window.findChild<QPlainTextEdit*>("uploaderData");
  auto* link=window.findChild<QPushButton*>("addDestinationCredentials");
  auto* store=window.findChild<QPushButton*>("storeCredentials");
  auto* list=window.findChild<QListWidget*>("destinationList");
  auto* hint=window.findChild<QLabel*>("storedCredentialHint");
  QVERIFY(panel&&data&&link&&store&&list&&hint);
  const QByteArray sxcu=QJsonDocument(QJsonObject{{"Version","15.0.0"},{"Name","Paste host"},{"DestinationType","TextUploader"},
   {"RequestMethod","POST"},{"RequestURL","https://paste.example.test/api"},{"Body","JSON"},
   {"Data","{\"token\":\"synthetic-body-token-1234\",\"text\":\"{input}\"}"},{"URL","https://paste.example.test/{json:id}"}}).toJson();
  const auto imported=panel->importBytes(sxcu);QVERIFY2(!imported,qPrintable(imported.message));
  PUTGD_TRY_VERIFY(window.settings()->flushAutosave());
  PUTGD_TRY_VERIFY(!hint->text().isEmpty()&&hint->text()!=QStringLiteral("Checking…"));
  PUTGD_TRY_VERIFY(link->isVisible()&&store->isVisible()&&store->isEnabled());
  QVERIFY(panel->missingSecrets().isEmpty());
  QVERIFY(data->toPlainText().isEmpty());
  QVERIFY(data->placeholderText().contains("imported",Qt::CaseInsensitive));

  // The imported secret body is already held: Add credentials… jumps to Store.
  list->setFocus();
  link->click();
  PUTGD_TRY_VERIFY2(window.focusWidget()==store&&store->visibleRegion().contains(store->rect().center()),
   qPrintable(QString("expected storeCredentials, got %1").arg(window.focusWidget()?window.focusWidget()->objectName():QString("nothing"))));

  // Once the held body is cleared, the body is missing again and Add credentials… jumps to it.
  panel->clearTypedSecrets();
  PUTGD_TRY_VERIFY(!panel->missingSecrets().isEmpty());
  list->setFocus();
  link->click();
  PUTGD_TRY_VERIFY2(window.focusWidget()==data&&data->visibleRegion().contains(data->rect().center()),
   qPrintable(QString("expected uploaderData, got %1").arg(window.focusWidget()?window.focusWidget()->objectName():QString("nothing"))));
 }
 // #4620: when a custom-http destination's keychain entry is recorded and locked at startup,
 // selecting it in Destinations shows "Locked in the system keychain" with Unlock saved credentials,
 // never "Needs credentials" / "Add credentials…".
 void lockedCustomUploaderShowsLockedNotNeedsCredentials(){
  QTemporaryDir dir;CredentialStore secrets;
  SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto doc=Settings::defaults();
  doc["profiles"]=QJsonArray{QJsonObject{
   {"id","imported-http"},{"label","Imported HTTP"},{"provider","custom-http"},
   {"credentials",QJsonObject{{"mode","keychain"},{"reference","putgd/http/imported-http"}}},
   {"settings",QJsonObject{{"requestMethod","POST"},{"requestUrl","https://media.example.test/upload"},{"body","multipart"},{"fileFormName","file"},{"headers",QJsonArray{QJsonObject{{"name","Authorization"},{"secret",true}}}}}},
  }};
  QVERIFY(service.save(doc,{}));
  DestinationStatus checks(dir.filePath("destination-status.json"),service);
  checks.load();
  checks.keychainWritten("putgd/http/imported-http");
  UiSessionFixture fixture(service,secrets);
  fixture.setup.setNamedCredentials(http::namedCredentials);
  fixture.server.setDestinationStatus(&checks);
  fixture.setup.setDestinationStatus(&checks);
  MainWindow window(fixture.session);window.navigate("destinations");window.show();
  auto* list=window.findChild<QListWidget*>("destinationList");
  auto* state=window.findChild<QLabel*>("destinationProviderState");
  auto* add=window.findChild<QPushButton*>("addDestinationCredentials");
  auto* unlock=window.findChild<QPushButton*>("unlockCredentials");
  auto* hint=window.findChild<QLabel*>("storedCredentialHint");
  QVERIFY(list&&state&&add&&unlock&&hint);
  PUTGD_TRY_VERIFY(hint->text().contains("Locked in the system keychain"));
  QVERIFY(unlock->isVisibleTo(&window));
  QCOMPARE(state->text(),QStringLiteral("Locked in the system keychain"));
  QVERIFY(list->count()==1&&list->item(0)->text().contains("Locked in the system keychain"));
  QVERIFY(!list->item(0)->text().contains("Needs credentials"));
  QVERIFY(!add->isVisibleTo(&window));
 }
};
PUTGD_TEST_MAIN_IN_PARTS(SettingsGui)
#include "test_settings_credentials.moc"

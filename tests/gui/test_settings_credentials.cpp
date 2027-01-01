#include "SettingsGuiFixture.h"
#include "storage/s3/R2Settings.h"
#include "storage/s3/S3Provider.h"
#include "storage/sftp/SftpCommon.h"
#include "storage/dav/DavCommon.h"
#include "ui/Ui.h"
#include "ui/ViewState.h"
#include "ui/EncryptedLinksPanel.h"
#include "app/DestinationStatus.h"
#include "app/SetupService.h"
#include "core/DestinationCheck.h"
#include <QFormLayout>
#include <QHBoxLayout>
#include <QPushButton>
#include <QTest>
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
 // #4370: while the desktop asks for a keyring's password, the typed login stays in the form, masked and locked. It goes once it
 // is stored, and is still there after Cancel or an error. A late answer never touches what is typed for another destination.
 void typedLoginStaysUntilItIsStored_data(){QTest::addColumn<QString>("kind");for(const char* kind:{"s3","sftp"})QTest::newRow(kind)<<kind;}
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
  if(kind!="s3")profile=QJsonObject{{"label","Synthetic"},{"provider",kind},{"settings",QJsonObject{{"server","127.0.0.1:2222"},{"user","anna"},{"folder","captures"},{"publicUrlBase",QJsonValue::Null},{"hostKeyFingerprint",QJsonValue::Null}}}};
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
  auto* services=window.findChild<QComboBox*>("storageProvider");const QString elsewhere="webdav";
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
 void encryptedLinksModeAnswersOnlyOnceSaved_data(){
  QTest::addColumn<bool>("settle");QTest::addColumn<bool>("conflict");
  QTest::newRow("right after the outside changes")<<false<<false;QTest::newRow("refused as a conflict")<<true<<true;
 }
 // #2103: a window that hasn't yet read a change made elsewhere never answers from its stale copy:
 // with Off saved by another client, choosing the passphrase mode the window still shows isn't ok
 // until the resident confirms it.
 void encryptedLinksModeIsConfirmedByTheResident(){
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
  // Another client turns it off; the window doesn't read that until the held snapshots go.
  QObject::disconnect(&service,&SettingsService::statusChanged,&fixture.session,&UiSession::invalidate);
  QObject::connect(&service,&SettingsService::statusChanged,&fixture.session,[&]{fixture.session.refreshSnapshot();});
  fixture.client.hold=[](const QString& method,const QJsonObject&){return method=="ui.snapshot";};
  auto off=service.document();auto profiles=off["profiles"].toArray();auto profile=profiles.first().toObject();profile["encrypt"]=QJsonObject{{"mode","off"}};profiles[0]=profile;off["profiles"]=profiles;
  bool done=false;fixture.server.dispatch({{"schemaVersion",1},{"requestId","outside-off"},{"session",fixture.server.socketPath()},{"method","settings.save"},{"params",QJsonObject{{"document",off},{"expectedRevision",service.revision()}}}},[&](Error e,QJsonObject){QVERIFY(!e);done=true;});QVERIFY(waitFor([&]{return done;}));QCOMPARE(fileMode(),QStringLiteral("off"));
  auto answer=drive("passphrase");
  PUTGD_VERIFY_STEADY(!answer->done||answer->error,100);
  fixture.client.hold={};while(fixture.client.release()){}
  QVERIFY(waitFor([&]{return answer->done;},10000));
  if(!answer->error)QCOMPARE(fileMode(),QStringLiteral("passphrase"));else QCOMPARE(answer->error.code,QStringLiteral("settings_not_saved"));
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
  auto doc=Settings::defaults();
  doc["profiles"]=QJsonArray{s3Profile,sftpProfile};
  QVERIFY(service.save(doc,{}));
  DestinationStatus checks(dir.filePath("destination-status.json"),service);
  checks.load();
  secrets.setKeychainKnown([&checks](const QString& ref){return checks.keychainSaved(ref);});
  checks.keychainErased("putgd/s3-new");

  UiSessionFixture fixture(service,secrets);
  fixture.server.setDestinationStatus(&checks);
  fixture.setup.setDestinationStatus(&checks);
  fixture.setup.setNamedCredentials(sftp::namedCredentials);

  QString lastProfile;QJsonObject lastInput;int testCalls=0;
  fixture.setup.setProviderSetup([&](const QString& kind,const Destination& dest,const QJsonObject& input,JsonReply reply,auto){
   if(kind!="testDestination"){reply({},{});return;}
   ++testCalls;lastProfile=dest.profileId;lastInput=input;
   if(dest.providerId=="sftp")reply({},{{"summary","Connected to 127.0.0.1:2222 as demo. Upload and cleanup succeeded."}});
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
  QVERIFY(secrets.cached("sftp-new",sftpProfile["credentials"].toObject())->values.value("password").isEmpty());
  QVERIFY(!QJsonDocument(window.settings()->saveViewState()).toJson().contains("TYPED-SFTP-PASS-CANARY"));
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
  auto webdavSettings=dav::defaults(dav::webdavId);webdavSettings["address"]="https://dav.example.test/files/";
  QTest::newRow("WebDAV")<<QString(dav::webdavId)<<"putgd/webdav/kept"<<webdavSettings;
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
 void backToTheKeychainAfterARestartNamesTheSavedEntry(){
  const QString provider=r2::providerId,entry="putgd/kept";
  QTemporaryDir dir;CredentialStore secrets;SettingsService service(dir.filePath("config.json"),[](auto,auto){return Error{};});
  auto settings=r2::defaults();settings["accountId"]=QString(32,'a');settings["bucket"]="synthetic-bucket";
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
};
QTEST_MAIN(SettingsGui)
#include "test_settings_credentials.moc"

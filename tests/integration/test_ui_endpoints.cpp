#include "fixtures/U2Fixtures.h"
#include "app/LocalServer.h"
#include "app/SetupService.h"
#include <QSignalSpy>
#include "fixtures/Waits.h"
using namespace putgd;
using namespace putgd::test;

class UiEndpointsTest : public QObject {
 Q_OBJECT
 struct Fixture {
  QTemporaryDir root;
  ProviderRegistry providers;
  SettingsService settings{root.filePath("config.json"),[](const QString& provider,const QJsonObject& value){
   if(provider=="opaque"&&value==QJsonObject{{"workspace","fixture-workspace"}})return Error{};
   return Error{"config_invalid","Synthetic provider settings required",{}};
  }};
  Source source;
  OperationService operations{root.filePath("data"),settings,providers,source};
  HistoryService history{operations};
  LocalServer server{settings,operations,history};
  bool saveProfiles(int count=1) {
   auto document=configuration(root.path(),true);QJsonArray profiles;
   for(int i=0;i<count;++i)profiles.append(QJsonObject{{"id",count==1?"test":QString("profile%1").arg(i)},{"label","Synthetic destination"},{"provider","opaque"},{"settings",QJsonObject{{"workspace","fixture-workspace"}}},{"credentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}});
   document["profiles"]=profiles;return bool(settings.save(document,settings.revision()));
  }
 };
 static void request(LocalServer& server,const QString& method,const QJsonObject& params,JsonReply reply) {
  server.dispatch({{"schemaVersion",1},{"requestId","ui-endpoint-test"},{"session",server.socketPath()},{"method",method},{"params",params}},std::move(reply));
 }
private slots:
 void sessionCredentialsBecomeResidentJobsWithoutPersistedSecrets() {
  Fixture f;QVERIFY(f.saveProfiles());CredentialStore credentials;SetupService setup(f.settings,credentials,{});
  QSignalSpy changed(&setup,&SetupService::changed);Error error;QJsonObject accepted;
  const QJsonObject input{{"accessKey","synthetic-access"},{"secretKey","synthetic-secret"},{"sessionToken","synthetic-token"}};
  setup.start("storeCredentials","test",f.settings.revision(),input,[&](Error e,QJsonObject value){error=e;accepted=value;});
  QVERIFY2(!error,qPrintable(error.code));QCOMPARE(accepted.keys(),QStringList{"setupId"});const auto id=accepted["setupId"].toString();QVERIFY(!id.isEmpty());
  QJsonObject record;setup.inspect(id,[&](Error e,QJsonObject value){error=e;record=value;});QVERIFY(!error);QCOMPARE(record["state"].toString(),QString("running"));
  setup.start("storeCredentials","test",f.settings.revision(),input,[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("setup_busy"));
  PUTGD_TRY_VERIFY(changed.count()>=2);setup.inspect(id,[&](Error e,QJsonObject value){error=e;record=value;});QVERIFY(!error);QCOMPARE(record["state"].toString(),QString("completed"));
  QCOMPARE(record["kind"].toString(),QString("storeCredentials"));QCOMPARE(record["profileId"].toString(),QString("test"));QVERIFY(record["error"].isObject());
  const auto reference=f.settings.snapshot().profiles["test"]["credentials"].toObject();const auto cached=credentials.cached("test",reference);QVERIFY(cached);QCOMPARE(cached->sessionToken,QString("synthetic-token"));QVERIFY(!credentials.cached("other",reference));
  const auto bytes=QJsonDocument(record).toJson()+QJsonDocument(f.settings.document()).toJson();QVERIFY(!bytes.contains("synthetic-access"));QVERIFY(!bytes.contains("synthetic-secret"));QVERIFY(!bytes.contains("synthetic-token"));
  QFile saved(f.settings.path());QVERIFY(saved.open(QIODevice::ReadOnly));QVERIFY(!saved.readAll().contains("synthetic-secret"));
 }
 void credentialRevealRejectsStaleMissingAndNonS3Destinations() {
  Fixture f;QVERIFY(f.saveProfiles());CredentialStore credentials;SetupService setup(f.settings,credentials,{});f.server.setSetupService(&setup);
  Error error;QJsonObject result;
  auto reveal=[&](const QString& id,const QString& revision){
   request(f.server,"setup.revealCredentialSecret",{{"profileId",id},{"expectedRevision",revision}},[&](Error e,QJsonObject value){error=e;result=value;});
   QVERIFY(result.isEmpty());
  };
  reveal("test","stale");QCOMPARE(error.code,QString("config_conflict"));
  reveal("missing",f.settings.revision());QCOMPARE(error.code,QString("profile_not_found"));
  reveal("test",f.settings.revision());QCOMPARE(error.code,QString("setup_unsupported"));
 }
 // #3845: Remove from History only is offered in the Error log only when the record
 // can be forgotten, never touches the remote or local file, and resolves its entry.
 void errorLogRemoveFromHistoryRespectsRetentionAndLeavesFilesAlone() {
  Fixture f;
  const auto provider=std::make_shared<OpaqueProvider>();f.providers.add("opaque",provider);
  QVERIFY(f.saveProfiles());PUTGD_TRY_VERIFY(f.operations.ready());
  ErrorLog errors(f.operations);f.server.setErrorLog(&errors);
  QObject::connect(&f.history,&HistoryService::recordsForgotten,&errors,&ErrorLog::historyForgotten);

  const auto localPath=f.root.filePath("saved-copy.png");
  {QFile local(localPath);QVERIFY(local.open(QIODevice::WriteOnly));local.write("local-copy-bytes");}
  const auto saveUpload=[&](const QString& opId,const QString& historyId,const QString& name){
   Operation op;op.id=opId;op.action="clipboard";op.created="2026-12-24T08:00:00.000Z";
   op.restore(OperationState::Completed);op.settings=f.settings.snapshot();
   OperationItem item;item.artifact.id=historyId;item.artifact.name=name;item.uploadStatus="uploaded";
   item.local.status="saved";item.local.path=localPath;
   item.receipt.destination={"opaque","test","r1",{{"workspace","fixture-workspace"}},{{"mode","session"},{"reference",QJsonValue::Null}}};
   item.receipt.objectReference={{"schemaVersion",1},{"key",name}};item.receipt.publicationId="pub-"+historyId;item.receipt.directUrl="https://example.invalid/"+name;
   op.items={item};
   HistoryStore store(f.operations.databasePath());QVERIFY(!store.saveOperation(op));
  };
  saveUpload("op-free","item-free","free.png");
  saveUpload("op-kept","item-kept","kept.png");
  {
   HistoryStore store(f.operations.databasePath());
   QVERIFY(!store.saveDeletion({{"id","del-1"},{"state","completed"},{"items",QJsonArray{
    QJsonObject{{"historyId","item-free"},{"status","failed"},{"progress",QJsonObject{{"schemaVersion",1},{"target",QJsonObject{}}}}},
    QJsonObject{{"historyId","item-kept"},{"status","failed"},{"progress",QJsonObject{{"schemaVersion",1},{"phase","delete_intent"}}}}
   }}}));
  }
  // Remove the destination from Settings.
  auto doc=f.settings.document();doc["profiles"]=QJsonArray{};QVERIFY(f.settings.save(doc,f.settings.revision()));
  for(const auto* id:{"item-free","item-kept"}){
   ErrorLog::Entry ctx;ctx.subject=QString("deletion:")+id;ctx.historyId=id;ctx.itemId=id;ctx.deletionId="del-1";ctx.profileId="test";ctx.provider="opaque";
   errors.record("deletion",{"destination_removed","This file's destination was removed, so put.gd can't delete it there.",{{"historyId",id}}},ctx);
  }
  QJsonObject freeEntry,keptEntry;bool listing=false;
  PUTGD_TRY_VERIFY([&]{
   if(!listing){listing=true;request(f.server,"errors.list",{},[&](Error,QJsonObject page){
    listing=false;freeEntry={};keptEntry={};
    for(const auto& v:page["entries"].toArray()){
     const auto e=v.toObject();
     if(e["historyId"]=="item-free")freeEntry=e;
     if(e["historyId"]=="item-kept")keptEntry=e;
    }
   });}
   return !freeEntry.isEmpty()&&!keptEntry.isEmpty();
  }());
  QVERIFY(freeEntry["nextSteps"].toArray().contains(QJsonValue("remove_from_history")));
  QVERIFY(!keptEntry["nextSteps"].toArray().contains(QJsonValue("remove_from_history")));

  // Acting on the retained entry refuses remove_from_history.
  Error err;QJsonObject ans;bool done=false;
  request(f.server,"errors.act",{{"id",keptEntry["id"]},{"action","remove_from_history"}},[&](Error e,QJsonObject r){err=e;ans=r;done=true;});
  PUTGD_TRY_VERIFY(done);
  QCOMPARE(err.code,QString("error_action_unavailable"));

  // Acting on the forgettable entry removes only the History record, leaves remote and local files untouched, and resolves the error.
  err={};ans={};done=false;
  request(f.server,"errors.act",{{"id",freeEntry["id"]},{"action","remove_from_history"}},[&](Error e,QJsonObject r){err=e;ans=r;done=true;});
  PUTGD_TRY_VERIFY(done);
  QVERIFY2(!err,qPrintable(err.code+": "+err.message));
  QCOMPARE(provider->deletes.load(),0);
  QVERIFY(QFile::exists(localPath));
  {HistoryStore store(f.operations.databasePath());QVERIFY(store.detail("item-free").isEmpty());QVERIFY(!store.detail("item-kept").isEmpty());}
  PUTGD_TRY_VERIFY([&]{
   if(!listing){listing=true;request(f.server,"errors.inspect",{{"id",freeEntry["id"]}},[&](Error,QJsonObject e){listing=false;freeEntry=e;});}
   return freeEntry["resolved"].toBool();
  }());
  f.operations.shutdown();
 }
};
QTEST_GUILESS_MAIN(UiEndpointsTest)
#include "test_ui_endpoints.moc"

#include "fixtures/U2Fixtures.h"
#include <QSqlQuery>
#include "fixtures/Waits.h"
using namespace putgd;using namespace putgd::test;
class StorageContract:public QObject {
 Q_OBJECT
private slots:
 void acceptedDeletionRestartRequiresExplicitRetry() {
  QTemporaryDir d;ProviderRegistry registry;auto provider=std::make_shared<OpaqueProvider>();registry.add("opaque",provider);SettingsService settings(d.filePath("config.json"),[&](auto id,auto value){return registry.validate(id,value);});QVERIFY(settings.save(configuration(d.path()),{}));Source source;source.payload=textPayload();QString operation,historyId;QJsonObject accepted;
  {OperationService ops(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(ops.ready());ops.invoke("clipboard",[&](Error e,QJsonObject r){QVERIFY(!e);operation=r["operationId"].toString();});PUTGD_TRY_COMPARE(source.copies,1);HistoryStore store(ops.databasePath());auto item=store.operation(operation).items[0];historyId=item.artifact.id;accepted={{"id","accepted-delete"},{"state","accepted"},{"items",QJsonArray{QJsonObject{{"historyId",historyId},{"status","pending"},{"receipt",item.receipt.toJson()},{"progress",QJsonObject{{"schemaVersion",1}}}}}}};QVERIFY(!store.saveDeletion(accepted));}
  OperationService restarted(d.filePath("data"),settings,registry,source);HistoryService history(restarted);PUTGD_TRY_VERIFY(restarted.ready());QCOMPARE(provider->deletes.load(),0);QJsonObject inspected;history.inspectDelete("accepted-delete",[&](Error e,QJsonObject r){QVERIFY(!e);inspected=r;});PUTGD_TRY_VERIFY(!inspected.isEmpty());QCOMPARE(inspected["state"].toString(),QString("interrupted"));QCOMPARE(inspected["items"],accepted["items"]);
  bool replied=false;history.retryDelete("accepted-delete",[&](Error e,QJsonObject){QVERIFY(!e);replied=true;});PUTGD_TRY_VERIFY(replied);HistoryStore store(restarted.databasePath());PUTGD_TRY_COMPARE(store.detail(historyId)["remoteStatus"].toString(),QString("removed"));QCOMPARE(provider->deletes.load(),1);
  QVERIFY(!store.clear());const int copies=source.copies;replied=false;restarted.copyResult(operation,[&](Error,QJsonObject){replied=true;});PUTGD_TRY_VERIFY(replied);QCOMPARE(source.copies,copies);
 }
 void knownRemovedHistoryNeverWritesClipboard() {
  QTemporaryDir d;ProviderRegistry registry;SettingsService settings(d.filePath("config.json"));Source source;
  OperationService ops(d.filePath("data"),settings,registry,source);HistoryService history(ops);PUTGD_TRY_VERIFY(ops.ready());
  HistoryStore store(ops.databasePath());Operation op;op.id="removed-operation";op.created="2026-10-07T00:00:00.000Z";op.settings=settings.snapshot();
  OperationItem item;item.artifact.id="removed-item";item.artifact.name="fixture.txt";item.uploadStatus="uploaded";item.receipt.directUrl="https://example.invalid/original";op.items={item};QVERIFY(!store.saveOperation(op));
  for(const auto& status:QStringList{"removed","already_missing","hidden_version_retained","changed"}) {
   QVERIFY(!store.updateRemote(item.artifact.id,status));bool replied=false;QString code;
   history.copyLink(item.artifact.id,[&](Error e,QJsonObject){code=e.code;replied=true;});PUTGD_TRY_VERIFY(replied);
   QCOMPARE(source.copies,0);QCOMPARE(code,QString("link_unavailable"));QCOMPARE(store.detail(item.artifact.id)["receipt"].toObject()["directUrl"].toString(),item.receipt.directUrl);
   replied=false;ops.copyResult(op.id,[&](Error,QJsonObject){replied=true;});PUTGD_TRY_VERIFY(replied);QCOMPARE(source.copies,0);
  }
 }
 void opaqueReceiptDeletionAndDurableProgress() {
  QTemporaryDir d;ProviderRegistry registry;auto provider=std::make_shared<OpaqueProvider>();registry.add("opaque",provider);SettingsService settings(d.filePath("config.json"),[&](auto id,auto value){return registry.validate(id,value);});QVERIFY(settings.save(configuration(d.path()),{}));Source source;source.payload=textPayload();OperationService ops(d.filePath("data"),settings,registry,source);HistoryService history(ops);PUTGD_TRY_VERIFY(ops.ready());QString operation;ops.invoke("clipboard",[&](Error e,QJsonObject r){QVERIFY(!e);operation=r["operationId"].toString();});PUTGD_TRY_COMPARE(source.copies,1);HistoryStore store(ops.databasePath());const auto uploaded=store.operation(operation);const auto id=uploaded.items[0].artifact.id;auto record=store.detail(id);auto receipt=StorageReceipt::fromJson(record["receipt"].toObject());QVERIFY(receipt.objectReference["fileId"].toString().contains("/%?#"));QVERIFY(!record.contains("bucket"));QVERIFY(!record.contains("key"));
  // #1759: with its destination removed from Destinations nothing is deleted, and the preview offers Remove from History only.
  QVERIFY(settings.save(configuration(d.path(),true),settings.revision()));QJsonObject preview;
  history.prepareDelete({id},[&](Error e,QJsonObject r){QVERIFY(!e);preview=r;});PUTGD_TRY_VERIFY(!preview.isEmpty());
  QVERIFY(preview["targets"].toArray()[0].toObject()["destinationRemoved"].toBool());QVERIFY(preview["targets"].toArray()[0].toObject()["forgettable"].toBool());
  bool refused=false;history.deleteConfirmed({id},preview["acknowledgement"].toString(),[&](Error e,QJsonObject){QCOMPARE(e.code,QString("destination_removed"));refused=true;});PUTGD_TRY_VERIFY(refused);QCOMPARE(provider->deletes.load(),0);
  // Added back for the same place, deletion uses the recorded destination/reference again.
  QVERIFY(settings.save(configuration(d.path()),settings.revision()));preview={};
  history.prepareDelete({id},[&](Error e,QJsonObject r){QVERIFY(!e);preview=r;});PUTGD_TRY_VERIFY(!preview.isEmpty());QVERIFY(!preview["targets"].toArray()[0].toObject().contains("destinationRemoved"));bool denied=false;history.deleteConfirmed({id},"wrong",[&](Error e,QJsonObject){QCOMPARE(e.code,QString("delete_confirmation_changed"));denied=true;});PUTGD_TRY_VERIFY(denied);QCOMPARE(provider->deletes.load(),0);
  std::atomic_bool persisted{false};provider->checkpointObserver=[&](const DeleteRequest& request) {HistoryStore reopened(ops.databasePath());auto journal=reopened.deletion(request.id);persisted=journal["items"].toArray()[0].toObject()["progress"].toObject()["phase"]=="recorded-intent";};QString deletion;history.deleteConfirmed({id},preview["acknowledgement"].toString(),[&](Error e,QJsonObject r){QVERIFY(!e);deletion=r["deleteOperationId"].toString();});PUTGD_TRY_VERIFY(!deletion.isEmpty());PUTGD_TRY_COMPARE(store.detail(id)["remoteStatus"].toString(),QString("removed"));QVERIFY(persisted.load());QCOMPARE(provider->deletes.load(),1);QCOMPARE(provider->uploads.load(),1);QCOMPARE(store.detail(id)["receipt"].toObject(),receipt.toJson());QVERIFY(!store.detail(id).isEmpty());
  // #1763: an earlier deletion that saved progress and didn't finish is retried; a new one would start without it.
  // The finished deletion saves its completed journal after its outcome: wait for it, or it can overwrite this one.
  PUTGD_TRY_COMPARE(store.deletion(deletion)["state"].toString(),QString("completed"));
  QVERIFY(!store.saveDeletion({{"id","earlier"},{"state","completed"},{"items",QJsonArray{QJsonObject{{"historyId",id},{"status","unsupported_safe_removal"},{"progress",QJsonObject{{"schemaVersion",1},{"phase","recorded-intent"}}}}}}},true));
  QString code;history.prepareDelete({id},[&](Error e,QJsonObject){code=e.code;});PUTGD_TRY_COMPARE(code,QString("delete_target_changed"));
 }
 void failedCheckpointDoesNotReplaceAcknowledgedProgress() {
  QTemporaryDir directory;
  ProviderRegistry registry;
  auto provider=std::make_shared<OpaqueProvider>();
  registry.add("opaque",provider);
  SettingsService settings(directory.filePath("config.json"),[&](auto id,auto value) {return registry.validate(id,value);});
  QVERIFY(settings.save(configuration(directory.path()),{}));
  Source source;source.payload=textPayload();
  OperationService operations(directory.filePath("data"),settings,registry,source);
  HistoryService history(operations);
  PUTGD_TRY_VERIFY(operations.ready());
  QString operationId;
  operations.invoke("clipboard",[&](Error error,QJsonObject result) {QVERIFY(!error);operationId=result["operationId"].toString();});
  PUTGD_TRY_COMPARE(source.copies,1);
  HistoryStore store(operations.databasePath());
  const auto item=store.operation(operationId).items[0];
  const auto connection=QString("opaque-checkpoint-failure");
  {
   auto db=QSqlDatabase::addDatabase("QSQLITE",connection);
   db.setDatabaseName(operations.databasePath());QVERIFY(db.open());QSqlQuery query(db);
   QVERIFY(query.exec("CREATE TRIGGER fail_opaque_checkpoint BEFORE INSERT ON deletions "
      "WHEN json_extract(NEW.data,'$.items[0].status')='deleting' "
      "AND json_extract(NEW.data,'$.items[0].progress.phase')='recorded-intent' "
      "BEGIN SELECT RAISE(ABORT,'synthetic checkpoint failure'); END"));
  }
  QSqlDatabase::removeDatabase(connection);
  QJsonObject preview;
  history.prepareDelete({item.artifact.id},[&](Error error,QJsonObject result) {QVERIFY(!error);preview=result;});
  PUTGD_TRY_VERIFY(!preview.isEmpty());
  QString deletionId;
  history.deleteConfirmed({item.artifact.id},preview["acknowledgement"].toString(),[&](Error error,QJsonObject result) {QVERIFY(!error);deletionId=result["deleteOperationId"].toString();});
  PUTGD_TRY_VERIFY(!deletionId.isEmpty());
  PUTGD_TRY_COMPARE(store.deletion(deletionId)["state"].toString(),QString("completed"));
  const auto failed=store.deletion(deletionId)["items"].toArray()[0].toObject();
  QCOMPARE(failed["status"].toString(),QString("failed"));
  QVERIFY(!failed["error"].toObject()["code"].toString().isEmpty());
  QCOMPARE(provider->deletes.load(),0);
  // The provider returns no new progress after the failed acknowledgement.
  // History must retain only its last committed checkpoint.
  QCOMPARE(failed["progress"].toObject(),QJsonObject({{"schemaVersion",1}}));
 }
 void partialDeletionRetainsIdentityAndHistoryClearNeverCallsProvider() {
  QTemporaryDir d;ProviderRegistry registry;auto provider=std::make_shared<OpaqueProvider>();registry.add("opaque",provider);SettingsService settings(d.filePath("config.json"),[&](auto id,auto value){return registry.validate(id,value);});QVERIFY(settings.save(configuration(d.path()),{}));Source source;source.payload.kind="files";source.payload.files={fixture(d.path(),"a.txt","fixture a"),fixture(d.path(),"b.txt","fixture b")};QString deletion,unknownId;QStringList ids;
  {OperationService ops(d.filePath("data"),settings,registry,source);HistoryService history(ops);PUTGD_TRY_VERIFY(ops.ready());QString operation;ops.invoke("clipboard",[&](Error e,QJsonObject r){QVERIFY(!e);operation=r["operationId"].toString();});PUTGD_TRY_COMPARE(source.copies,2);QCOMPARE(source.copied.text.count('\n'),0);PUTGD_TRY_COMPARE(ops.diagnostics()["activeOperations"].toInt(),0);HistoryStore store(ops.databasePath());auto op=store.operation(operation);for(const auto& item:op.items)ids.append(item.artifact.id);unknownId=ids[1];auto fileId=op.items[1].receipt.objectReference["fileId"].toString();provider->deletionResults[fileId]="unknown";QJsonObject preview;history.prepareDelete(ids,[&](Error e,QJsonObject r){QVERIFY(!e);preview=r;});PUTGD_TRY_VERIFY(!preview.isEmpty());history.deleteConfirmed(ids,preview["acknowledgement"].toString(),[&](Error e,QJsonObject r){QVERIFY(!e);deletion=r["deleteOperationId"].toString();});PUTGD_TRY_VERIFY(!deletion.isEmpty());PUTGD_TRY_COMPARE(store.detail(unknownId)["remoteStatus"].toString(),QString("unknown"));QCOMPARE(store.detail(ids[0])["remoteStatus"].toString(),QString("removed"));QVERIFY(!store.clear());QVERIFY(store.detail(ids[0]).isEmpty());QVERIFY(!store.detail(unknownId).isEmpty());QCOMPARE(provider->deletes.load(),2);}
  provider->deletionResults.clear();OperationService restarted(d.filePath("data"),settings,registry,source);HistoryService history(restarted);PUTGD_TRY_VERIFY(restarted.ready());QCOMPARE(provider->deletes.load(),2);bool accepted=false;history.retryDelete(deletion,[&](Error e,QJsonObject){QVERIFY(!e);accepted=true;});PUTGD_TRY_VERIFY(accepted);HistoryStore store(restarted.databasePath());PUTGD_TRY_COMPARE(store.detail(unknownId)["remoteStatus"].toString(),QString("removed"));QCOMPARE(provider->deletes.load(),3);QCOMPARE(provider->uploads.load(),2);
 }
 void wrongStatDestinationNeverAuthorizesDeletion() {
  QTemporaryDir directory;
  ProviderRegistry registry;
  auto provider=std::make_shared<OpaqueProvider>();
  registry.add("opaque",provider);
  SettingsService settings(directory.filePath("config.json"),[&](auto id,auto value) {return registry.validate(id,value);});
  QVERIFY(settings.save(configuration(directory.path()),{}));
  Source source;
  source.payload=textPayload();
  OperationService operations(directory.filePath("data"),settings,registry,source);
  HistoryService history(operations);
  PUTGD_TRY_VERIFY(operations.ready());
  QString operationId;
  operations.invoke("clipboard",[&](Error error,QJsonObject result) {QVERIFY(!error);operationId=result["operationId"].toString();});
  PUTGD_TRY_COMPARE(source.copies,1);
  HistoryStore store(operations.databasePath());
  const auto item=store.operation(operationId).items[0];
  QJsonObject preview;
  history.prepareDelete({item.artifact.id},[&](Error error,QJsonObject result) {QVERIFY(!error);preview=result;});
  PUTGD_TRY_VERIFY(!preview.isEmpty());
  provider->wrongStatDestination=true;
  QString deletionId;
  history.deleteConfirmed({item.artifact.id},preview["acknowledgement"].toString(),[&](Error error,QJsonObject result) {QVERIFY(!error);deletionId=result["deleteOperationId"].toString();});
  PUTGD_TRY_VERIFY(!deletionId.isEmpty());
  PUTGD_TRY_COMPARE(store.detail(item.artifact.id)["remoteStatus"].toString(),QString("changed"));
  QCOMPARE(provider->deletes.load(),0);
 }
};
QTEST_GUILESS_MAIN(StorageContract)
#include "test_storage_contract.moc"

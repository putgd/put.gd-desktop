#include "core/HistoryStore.h"
#include "core/Log.h"
#include <csignal>
#include <sys/resource.h>
#include <unistd.h>
#include "fixtures/U2Fixtures.h"
#include "fixtures/Waits.h"
#include <QTemporaryDir>
#include <QDir>
#include <QSqlQuery>
#include <QJsonDocument>
#include <QTest>
#include <QSet>
#include <QElapsedTimer>
#include <QFile>
#include <QScopeGuard>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>
#include <atomic>
#include <chrono>
#include <future>
#include <optional>
#include <thread>
#include <vector>
using namespace putgd;
namespace {
// Makes the last leaf page of one table unreadable, as a disk read error partway through a scan would:
// SQLite reads the earlier leaves, then fails the step that reaches this one.
bool corruptLastLeaf(const QString& path,const QString& table) {
 int root=0;{const auto name=QUuid::createUuid().toString();{auto db=QSqlDatabase::addDatabase("QSQLITE",name);db.setDatabaseName(path);if(!db.open())return false;QSqlQuery q(db);if(!q.exec("SELECT rootpage FROM sqlite_master WHERE type='table' AND name='"+table+"'")||!q.next())return false;root=q.value(0).toInt();}QSqlDatabase::removeDatabase(name);}
 QFile file(path);if(root<2||!file.open(QIODevice::ReadWrite))return false;
 file.seek(16);const auto sizeBytes=file.read(2);if(sizeBytes.size()!=2)return false;qint64 pageSize=(uchar(sizeBytes[0])<<8)|uchar(sizeBytes[1]);if(pageSize==1)pageSize=65536;
 int page=root,depth=0;
 for(;;){
  if(!file.seek((page-1)*pageSize))return false;const auto header=file.read(12);if(header.size()!=12)return false;
  if(uchar(header[0])==0x0d)break;                    // a table leaf
  if(uchar(header[0])!=0x05)return false;              // not an interior table page
  page=int((uchar(header[8])<<24)|(uchar(header[9])<<16)|(uchar(header[10])<<8)|uchar(header[11]));++depth;
 }
 if(depth==0)return false;                             // one page only: the scan would not read any row first
 file.seek((page-1)*pageSize);return file.write(QByteArray(1,'\0'))==1&&file.flush();
}
// Corrupts the single table B-tree leaf page (page type 0x0d) holding both markers
// and none of the forbidden markers, simulating a single unreadable database page.
bool corruptTableLeafContaining(const QString& path,const QByteArray& markerA,const QByteArray& markerB,const QList<QByteArray>& forbidden={}) {
 QFile file(path);if(!file.open(QIODevice::ReadWrite))return false;
 file.seek(16);const auto sizeBytes=file.read(2);if(sizeBytes.size()!=2)return false;
 qint64 pageSize=(uchar(sizeBytes[0])<<8)|uchar(sizeBytes[1]);if(pageSize==1)pageSize=65536;
 if(pageSize<512||file.size()<pageSize*2)return false;
 const qint64 totalPages=file.size()/pageSize;
 qint64 matchedPage=-1;int matches=0;
 for(qint64 page=1;page<totalPages;++page) {
  if(!file.seek(page*pageSize))return false;
  const auto bytes=file.read(pageSize);if(bytes.size()!=pageSize)return false;
  if(uchar(bytes[0])!=0x0d)continue;
  if(!bytes.contains(markerA)||!bytes.contains(markerB))continue;
  for(const auto& bad:forbidden)if(bytes.contains(bad))return false;
  matchedPage=page;++matches;
 }
 if(matches!=1||matchedPage<1)return false;
 if(!file.seek(matchedPage*pageSize))return false;
 return file.write(QByteArray(1,'\0'))==1&&file.flush();
}
const QStringList kQueryIndexNames{
 QStringLiteral("deletion_targets_active_history"),
 QStringLiteral("history_cat_created"),
 QStringLiteral("history_profile_created"),
 QStringLiteral("history_remote_available"),
 QStringLiteral("history_remote_attention"),
 QStringLiteral("history_text_other"),
 QStringLiteral("history_shortening_url"),
 QStringLiteral("history_mime_pages"),
};
struct ScopedFileSizeLimit {
 rlimit before{};
 void (*prevSig)(int)=SIG_DFL;
 bool active=false;
 bool engage(rlim_t limit) {
  if(getrlimit(RLIMIT_FSIZE,&before)!=0)return false;
  auto capped=before;
  capped.rlim_cur=limit;
  prevSig=std::signal(SIGXFSZ,SIG_IGN);
  if(setrlimit(RLIMIT_FSIZE,&capped)!=0){std::signal(SIGXFSZ,prevSig);return false;}
  active=true;
  return true;
 }
 void release() {
  if(!active)return;
  setrlimit(RLIMIT_FSIZE,&before);
  std::signal(SIGXFSZ,prevSig);
  active=false;
 }
 ~ScopedFileSizeLimit() {release();}
};
bool dropAllQueryIndexes(const QString& path,const QString& connName) {
 bool ok=true;
 {
  auto db=QSqlDatabase::addDatabase("QSQLITE",connName);
  db.setDatabaseName(path);
  if(!db.open())ok=false;
  else {
   QSqlQuery q(db);
   for(const auto& name:kQueryIndexNames)if(!q.exec(QStringLiteral("DROP INDEX IF EXISTS ")+name)){ok=false;break;}
   if(ok&&!q.exec(QStringLiteral("VACUUM")))ok=false;
   db.close();
  }
 }
 QSqlDatabase::removeDatabase(connName);
 return ok;
}
int countQueryIndexes(const QString& path,const QString& connName) {
 int count=-1;
 {
  auto db=QSqlDatabase::addDatabase("QSQLITE",connName);
  db.setDatabaseName(path);
  if(db.open()) {
   QSqlQuery q(db);
   QStringList marks;
   marks.reserve(kQueryIndexNames.size());
   for(qsizetype i=0;i<kQueryIndexNames.size();++i)marks.append(QStringLiteral("?"));
   q.prepare(QStringLiteral("SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name IN (")+marks.join(QLatin1Char(','))+QStringLiteral(")"));
   for(const auto& name:kQueryIndexNames)q.addBindValue(name);
   if(q.exec()&&q.next())count=q.value(0).toInt();
   db.close();
  }
 }
 QSqlDatabase::removeDatabase(connName);
 return count;
}
struct DeletionTablesSnapshot {
 QJsonArray deletions;
 QJsonArray targets;
 QJsonArray itemState;
 QJsonArray history;
};
bool snapshotDeletionTables(const QString& path, const QString& ignoreDeletionId, DeletionTablesSnapshot& out) {
 out = {};
 bool ok = true;
 const QString conn = QStringLiteral("snap-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
 {
  auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
  db.setDatabaseName(path);
  if (!db.open()) ok = false;
  else {
   QSqlQuery q(db);
   if (ignoreDeletionId.isEmpty()) {
    if (!q.exec("SELECT id, data FROM deletions ORDER BY id")) ok = false;
   } else {
    q.prepare("SELECT id, data FROM deletions WHERE id <> ? ORDER BY id");
    q.addBindValue(ignoreDeletionId);
    if (!q.exec()) ok = false;
   }
   while (ok && q.next())
    out.deletions.append(QJsonObject{
        {"id", q.value(0).toString()},
        {"data", QJsonDocument::fromJson(q.value(1).toByteArray()).object()}});

   if (ok) {
    if (ignoreDeletionId.isEmpty()) {
     if (!q.exec("SELECT deletion_id, history_id, active FROM deletion_targets ORDER BY deletion_id, history_id")) ok = false;
    } else {
     q.prepare("SELECT deletion_id, history_id, active FROM deletion_targets WHERE deletion_id <> ? ORDER BY deletion_id, history_id");
     q.addBindValue(ignoreDeletionId);
     if (!q.exec()) ok = false;
    }
    while (ok && q.next())
     out.targets.append(QJsonObject{
         {"deletion_id", q.value(0).toString()},
         {"history_id", q.value(1).toString()},
         {"active", q.value(2).toInt()}});
   }

   if (ok) {
    if (!q.exec("SELECT id, operation_id, remote_status, data, publication_identity, upload_status FROM item_state ORDER BY id")) ok = false;
    while (ok && q.next())
     out.itemState.append(QJsonObject{
         {"id", q.value(0).toString()},
         {"operation_id", q.value(1).toString()},
         {"remote_status", q.value(2).toString()},
         {"data", QJsonDocument::fromJson(q.value(3).toByteArray()).object()},
         {"publication_identity", q.value(4).toString()},
         {"upload_status", q.value(5).toString()}});
   }

   if (ok) {
    if (!q.exec("SELECT id, operation_id, item_id, created, name, mime, category, profile_id, upload_status, local_status, remote_status, data FROM history ORDER BY id")) ok = false;
    while (ok && q.next())
     out.history.append(QJsonObject{
         {"id", q.value(0).toString()},
         {"operation_id", q.value(1).toString()},
         {"item_id", q.value(2).toString()},
         {"created", q.value(3).toString()},
         {"name", q.value(4).toString()},
         {"mime", q.value(5).toString()},
         {"category", q.value(6).toString()},
         {"profile_id", q.value(7).toString()},
         {"upload_status", q.value(8).toString()},
         {"local_status", q.value(9).toString()},
         {"remote_status", q.value(10).toString()},
         {"data", QJsonDocument::fromJson(q.value(11).toByteArray()).object()}});
   }
   db.close();
  }
 }
 QSqlDatabase::removeDatabase(conn);
 return ok;
}
StorageReceipt syntheticReceiptForHistory(const QString& historyId) {
 StorageReceipt r;
 r.destination = {QStringLiteral("s3"), QStringLiteral("prof-1"), QStringLiteral("rev-1"),
                  QJsonObject{{"bucket", "shots"}, {"endpoint", "https://s3.example.invalid"}, {"addressing", "path"}},
                  QJsonObject{{"mode", "keychain"}, {"reference", "ref-1"}}};
 r.objectReference = {{"key", historyId}};
 r.publicationId = QStringLiteral("pub-") + historyId;
 r.concurrencyToken = QStringLiteral("tok-") + historyId;
 r.directUrl = QStringLiteral("https://cdn.example.invalid/") + historyId;
 return r;
}
Error seedUploadedBatch(HistoryStore& store, const Settings& settings, const QStringList& ids) {
 for (qsizetype i = 0; i < ids.size(); ++i) {
  const auto& id = ids[i];
  Operation op;
  op.id = QStringLiteral("op-") + id;
  op.created = QStringLiteral("2026-12-20T00:00:%1.000Z").arg(i % 60, 2, 10, QChar('0'));
  op.restore(OperationState::Completed);
  op.settings = settings;
  op.destination.providerId = QStringLiteral("s3");
  op.destination.profileId = QStringLiteral("prof-1");
  OperationItem item;
  item.artifact.id = id;
  item.artifact.name = id + QStringLiteral(".png");
  item.artifact.mime = QStringLiteral("image/png");
  item.artifact.category = QStringLiteral("images");
  item.uploadStatus = QStringLiteral("uploaded");
  item.remoteStatus = QStringLiteral("present");
  item.receipt = syntheticReceiptForHistory(id);
  op.items = {item};
  if (auto err = store.saveOperation(op)) return err;
 }
 return {};
}
QJsonObject buildPendingDeletionDoc(const QString& deletionId, const QStringList& ids) {
 QJsonArray items;
 for (const auto& id : ids) {
  items.append(QJsonObject{
      {"historyId", id},
      {"status", "pending"},
      {"receipt", syntheticReceiptForHistory(id).toJson()},
      {"progress", QJsonObject{{"schemaVersion", 1}}}});
 }
 return {{"id", deletionId}, {"state", "accepted"}, {"items", items}, {"cancelled", false}};
}
}
class HistoryTest:public QObject {
 Q_OBJECT
private slots:
 void expiredLinkRefreshPreservesIdentityAndSurvivesReopen() {
  QTemporaryDir d;const auto path=d.filePath("history.sqlite");HistoryStore store(path);
  Operation op;op.id="expiring";op.created="2026-11-09T00:00:00.000Z";op.restore(OperationState::Completed);op.settings=Settings::fromValidated(Settings::defaults());
  OperationItem item;item.artifact.id="expired-item";item.artifact.name="synthetic.txt";item.uploadStatus="uploaded";
  auto& receipt=item.receipt;receipt.destination={"opaque","original","original-revision",{{"opaque","saved"}},{{"mode","keychain"},{"reference","original-reference"}}};
  receipt.objectReference={{"schemaVersion",1},{"opaque","object-id"},{"linkExpiresAt","2000-01-01T00:00:00.000Z"}};
  receipt.publicationId="publication";receipt.concurrencyToken="token";receipt.directUrl="https://example.invalid/old?token=synthetic";op.items={item};
  QVERIFY(!store.saveOperation(op));QVERIFY(!store.detail(item.artifact.id)["linkAvailable"].toBool());QVERIFY(store.detail(item.artifact.id)["linkRefreshable"].toBool());
  auto renewed=receipt;renewed.directUrl="https://example.invalid/fresh?token=synthetic";renewed.objectReference["linkExpiresAt"]="2099-01-01T00:00:00.000Z";
  auto wrong=renewed;wrong.destination.profileId="current";QCOMPARE(store.refreshLink(item.artifact.id,receipt,wrong).code,QString("link_identity_changed"));
  QVERIFY(!store.refreshLink(item.artifact.id,receipt,renewed));
  HistoryStore reopened(path);QCOMPARE(reopened.detail(item.artifact.id)["receipt"].toObject(),renewed.toJson());QVERIFY(reopened.detail(item.artifact.id)["linkAvailable"].toBool());QCOMPARE(reopened.operation(op.id).items[0].receipt.toJson(),renewed.toJson());
  QCOMPARE(store.refreshLink(item.artifact.id,receipt,renewed).code,QString("link_changed"));
  QVERIFY(!store.updateRemote(item.artifact.id,"removed"));QVERIFY(!store.detail(item.artifact.id)["linkRefreshable"].toBool());
  item.artifact.id="public-item";item.receipt.objectReference.remove("linkExpiresAt");op.items={item};QVERIFY(!store.saveOperation(op));const auto publicLink=store.detail(item.artifact.id);QVERIFY(publicLink.contains("linkRefreshable"));QCOMPARE(publicLink["linkRefreshable"].toBool(),false);
 }

 void remoteMetadataReplacementDropsStaleNestedFields() {
  QTemporaryDir d;HistoryStore store(d.filePath("history.sqlite"));Operation op;op.id="metadata-operation";OperationItem item;item.artifact.id="metadata-item";item.uploadStatus="uploaded";op.items={item};QVERIFY(!store.saveOperation(op));
  auto deletion=[&](QString id,QString status,QJsonObject error,QJsonObject progress) {return QJsonObject{{"id",id},{"state","completed"},{"items",QJsonArray{QJsonObject{{"historyId",item.artifact.id},{"status",status},{"error",error},{"progress",progress}}}}};};
  QVERIFY(!store.saveDeletion(deletion("failed-delete","failed",Error{"synthetic","Failed",{{"stale","old"}}}.toJson(),{{"oldMarker","old"}}),true));
  QVERIFY(!store.saveDeletion(deletion("successful-delete","removed",Error{}.toJson(),{{"phase","done"}}),true));
  const auto detail=store.detail(item.artifact.id);QCOMPARE(detail["remoteError"].toObject(),Error{}.toJson());QCOMPARE(detail["deleteProgress"].toObject(),QJsonObject({{"phase","done"}}));
  QVERIFY(!store.saveDeletion({{"id","pending-delete"},{"state","accepted"},{"items",QJsonArray{QJsonObject{{"historyId",item.artifact.id},{"status","pending"}}}}},true));QVERIFY(!store.detail(item.artifact.id).contains("remoteError"));QVERIFY(!store.detail(item.artifact.id).contains("deleteProgress"));
 }
 void largeClearedLegacyMigrationExpandsDeletionDocumentsOnce() {
  QTemporaryDir d;const auto path=d.filePath("history.sqlite");Operation op;op.id="bulk-legacy";
  for(int i=0;i<1000;++i){OperationItem item;item.artifact.id=QString("legacy-item-%1").arg(i);item.uploadStatus="uploaded";item.receipt.directUrl="https://example.invalid/deleted";op.items.append(item);}
  {HistoryStore store(path);QVERIFY(!store.saveOperation(op));QVERIFY(!store.clear());}
  const auto connection=QString("large-schema-four");{auto db=QSqlDatabase::addDatabase("QSQLITE",connection);db.setDatabaseName(path);QVERIFY(db.open());QVERIFY(db.transaction());QSqlQuery q(db);QVERIFY(q.exec("DROP TABLE item_state"));QVERIFY(q.exec("PRAGMA user_version=4"));
   for(int doc=0;doc<200;++doc){QJsonArray targets;for(int target=0;target<100;++target){const auto id=doc<10?QString("legacy-item-%1").arg(doc*100+target):QString("other-%1-%2").arg(doc).arg(target);targets.append(QJsonObject{{"historyId",id},{"status","removed"},{"progress",QJsonObject{{"padding",QString(512,'x')}}}});}q.prepare("INSERT INTO deletions VALUES(?,?)");q.addBindValue(QString("legacy-delete-%1").arg(doc));q.addBindValue(QJsonDocument(QJsonObject{{"items",targets}}).toJson(QJsonDocument::Compact));QVERIFY(q.exec());}QVERIFY(db.commit());db.close();}QSqlDatabase::removeDatabase(connection);
  QElapsedTimer timer;timer.start();HistoryStore upgraded(path);QVERIFY(!upgraded.error());const auto elapsed=timer.elapsed();qInfo()<<"Legacy migration: 1000 cleared items, 200 documents, 20000 targets; elapsed ms"<<elapsed;QVERIFY2(elapsed<10000,qPrintable(QString("Legacy migration took %1 ms").arg(elapsed)));
  const auto restored=upgraded.operation(op.id);QCOMPARE(restored.items.size(),1000);for(const auto& item:restored.items){QCOMPARE(item.remoteStatus,QString("removed"));QVERIFY(!item.linkAvailable());}QCOMPARE(upgraded.list({}).total,0);
 }
 void changedItemCheckpointPreservesRemoteStateAndRollsBackAsAUnit() {
  QTemporaryDir d;const auto path=d.filePath("history.sqlite");HistoryStore store(path);Operation op;op.id="checkpoint-operation";op.created="2020-01-01T00:00:00.000Z";
  for(int i=0;i<2;++i){OperationItem item;item.artifact.id=QString("checkpoint-item-%1").arg(i);item.artifact.name=QString("item-%1.txt").arg(i);item.uploadStatus="uploaded";item.receipt.directUrl="https://example.invalid/synthetic";op.items.append(item);}QVERIFY(!store.saveOperation(op));QVERIFY(!store.updateRemote(op.items[0].artifact.id,"removed"));
  op.restore(OperationState::Running);op.items[0].local.status="saved";op.items[1].uploadStatus="failed";QVERIFY(!store.checkpointOperation(op,{op.items[0].artifact.id}));QCOMPARE(store.detail(op.items[0].artifact.id)["remoteStatus"].toString(),QString("removed"));QCOMPARE(store.detail(op.items[1].artifact.id)["uploadStatus"].toString(),QString("uploaded"));QCOMPARE(store.operation(op.id).items[1].uploadStatus,QString("failed"));
  const auto connection=QUuid::createUuid().toString();{
   auto db=QSqlDatabase::addDatabase("QSQLITE",connection);db.setDatabaseName(path);QVERIFY(db.open());QSqlQuery q(db);QVERIFY(q.exec("CREATE TRIGGER refuse_checkpoint BEFORE UPDATE ON history BEGIN SELECT RAISE(ABORT,'synthetic checkpoint failure'); END"));
   op.restore(OperationState::Completed);op.items[1].uploadStatus="local_only";QCOMPARE(store.checkpointOperation(op,{op.items[1].artifact.id}).code,QString("history_io"));QCOMPARE(store.operation(op.id).stateName(),QString("running"));QCOMPARE(store.detail(op.items[1].artifact.id)["uploadStatus"].toString(),QString("uploaded"));db.close();
  }QSqlDatabase::removeDatabase(connection);
 }
 void remoteOutcomesHydrateRecentAndSurviveHistoryCleanup() {
  for(bool expire:{false,true}) {
   QTemporaryDir d;const auto path=d.filePath("history.sqlite");Operation op;op.id="op";op.restore(OperationState::Completed);op.created="2000-01-01T00:00:00.000Z";op.settings=Settings::fromValidated(Settings::defaults());
   OperationItem item;item.artifact.id="item";item.artifact.name="synthetic.txt";item.uploadStatus="uploaded";item.receipt.directUrl="https://example.invalid/removed";op.items={item};
   {HistoryStore store(path);QVERIFY(!store.saveOperation(op));
    QJsonObject deletion{{"id","delete"},{"state","completed"},{"items",QJsonArray{QJsonObject{{"historyId","item"},{"status","removed"},{"progress",QJsonObject{{"phase","done"}}}}}}};
    QVERIFY(!store.saveDeletion(deletion));QCOMPARE(store.operation("op").items[0].remoteStatus,QString("removed"));
    QCOMPARE(store.recent(1)[0].toObject()["items"].toArray()[0].toObject()["remoteStatus"].toString(),QString("removed"));
    QVERIFY(!(expire?store.expireBefore("2026-10-11T00:00:00.000Z"):store.clear()));QCOMPARE(store.list({}).total,0);
    QVERIFY(!store.saveOperation(op));QCOMPARE(store.list({}).total,0);
   }
   HistoryStore reopened(path);QVERIFY(!reopened.error());const auto restored=reopened.operation("op");QCOMPARE(restored.items[0].remoteStatus,QString("removed"));QVERIFY(!restored.items[0].linkAvailable());
  }
 }
 // #1759: Remove from History only and a deletion's retry never overlap. A "target" alone sent
 // nothing; a "phase" may have. A retry leaves out a record already removed and retains the rest.
 void removeFromHistoryOnlyAndRetryNeverOverlap() {
  QTemporaryDir d;HistoryStore store(d.filePath("history.sqlite"));Operation op;op.id="op";op.restore(OperationState::Completed);op.settings=Settings::fromValidated(Settings::defaults());
  for(const auto* id:{"sent-nothing","may-have-sent","unsupported"}){OperationItem item;item.artifact.id=id;item.artifact.name=QString(id)+".png";item.uploadStatus="uploaded";op.items.append(item);}
  QVERIFY(!store.saveOperation(op));
  const auto target=[](const QString& id,const QString& status,const QJsonObject& progress){return QJsonObject{{"historyId",id},{"status",status},{"progress",progress}};};
  QJsonObject doc{{"id","delete"},{"state","completed"},{"items",QJsonArray{target("sent-nothing","failed",{{"schemaVersion",1},{"target",QJsonObject{}}}),target("may-have-sent","unknown",{{"schemaVersion",1},{"phase","delete_intent"}}),target("unsupported","unsupported_safe_removal",{})}}};
  QVERIFY(!store.saveDeletion(doc));
  QCOMPARE(store.forgetBlocker("sent-nothing",{}),QString());QCOMPARE(store.forgetBlocker("may-have-sent",{}),QString("deletion"));
  int removed=-1;QVERIFY(!store.forget({"sent-nothing","may-have-sent"},{},&removed));QCOMPARE(removed,1);
  doc["state"]="running";QVERIFY(!store.startDeletion(doc));
  QCOMPARE(doc["forgotten"].toArray(),QJsonArray{"sent-nothing"});QCOMPARE(doc["items"].toArray().size(),2);
  QCOMPARE(store.forgetBlocker("unsupported",{}),QString("deletion"));
  QVERIFY(!store.forget({"unsupported"},{"delete"},&removed));QCOMPARE(removed,0);
  // #2079: an encrypted page gone, its data file's delete checkpointed and unsettled: the record stays for Retry deletion.
  {OperationItem item;item.artifact.id="encrypted";item.artifact.name="encrypted.png";item.uploadStatus="uploaded";op.items.append(item);QVERIFY(!store.saveOperation(op));
   auto pending=target("encrypted","unknown",{{"schemaVersion",1}});pending["encryptDataProgress"]=QJsonObject{{"schemaVersion",1},{"phase","delete_intent"}};
   QVERIFY(!store.saveDeletion({{"id","encrypted-delete"},{"state","completed"},{"items",QJsonArray{pending}}}));
   QCOMPARE(store.forgetBlocker("encrypted",{}),QString("deletion"));QVERIFY(!store.forget({"encrypted"},{},&removed));QCOMPARE(removed,0);}
 }
 // #1763: a deletion that ends unsupported_safe_removal or version_retained keeps the "phase" checkpoint an
 // interrupted attempt saved: expiry and Clear History keep the record, and a retry keeps the checkpoint.
 // Removing it from History is the way out: the record goes and the next retry drops the target.
 // #1773: of two deletions of a file the newer one (recorded later) holds it. A retried older one keeps an outcome it
 // had recorded and leaves the record's state alone, even when the record still names it (a journal written before
 // this rule); the newer one's retry takes the record back; and while its checkpoint is unsettled, no third deletion
 // takes it over.
 void newerDeletionHoldsItsRecord() {
  QTemporaryDir d;const auto path=d.filePath("history.sqlite");HistoryStore store(path);Operation op;op.id="op";op.restore(OperationState::Completed);op.settings=Settings::fromValidated(Settings::defaults());
  for(const auto* id:{"a","b"}){OperationItem item;item.artifact.id=id;item.artifact.name=QString(id)+".png";item.uploadStatus="uploaded";op.items.append(item);}
  QVERIFY(!store.saveOperation(op));
  const auto target=[](const QString& id,const QString& status,const QJsonObject& progress){return QJsonObject{{"historyId",id},{"status",status},{"progress",progress}};};
  const QJsonObject none{{"schemaVersion",1}},checkpoint{{"schemaVersion",1},{"phase","delete_intent"}};
  QVERIFY(!store.saveDeletion({{"id","old"},{"state","accepted"},{"items",QJsonArray{target("a","pending",none),target("b","pending",none)}}},true));
  QJsonObject old{{"id","old"},{"state","completed"},{"items",QJsonArray{target("a","removed",none),target("b","failed",none)}}};QVERIFY(!store.saveDeletion(old));
  QVERIFY(!store.saveDeletion({{"id","newer"},{"state","accepted"},{"items",QJsonArray{target("a","pending",none)}}},true));
  QJsonObject newer{{"id","newer"},{"state","completed"},{"items",QJsonArray{target("a","unknown",checkpoint)}}};QVERIFY(!store.saveDeletion(newer));
  old["state"]="running";QVERIFY(!store.startDeletion(old));
  QCOMPARE(store.deletion("old")["items"].toArray()[0].toObject()["status"].toString(),QString("removed"));
  QCOMPARE(store.detail("a")["deleteOperationId"].toString(),QString("newer"));QCOMPARE(store.detail("a")["deleteProgress"].toObject(),checkpoint);
  // A journal written before this rule: the older deletion's write named itself on the record.
  {const auto connection=QUuid::createUuid().toString();{auto db=QSqlDatabase::addDatabase("QSQLITE",connection);db.setDatabaseName(path);QVERIFY(db.open());QSqlQuery q(db);
   QVERIFY(q.exec("UPDATE item_state SET data=json_set(data,'$.deleteOperationId','old','$.remoteStatus','removed') WHERE id='a'"));db.close();}QSqlDatabase::removeDatabase(connection);}
  // Retrying the older one first still leaves the record to the newer one, and keeps its own recorded outcome.
  old["state"]="running";QVERIFY(!store.startDeletion(old));
  {const auto kept=store.deletion("old")["items"].toArray()[0].toObject();QCOMPARE(kept["status"].toString(),QString("removed"));QCOMPARE(kept["takenOverBy"].toString(),QString("newer"));}
  newer["state"]="running";QVERIFY(!store.startDeletion(newer));
  QCOMPARE(newer["items"].toArray()[0].toObject()["status"].toString(),QString("unknown"));QCOMPARE(store.detail("a")["deleteOperationId"].toString(),QString("newer"));
  newer["state"]="completed";QVERIFY(!store.saveDeletion(newer));QCOMPARE(store.forgetBlocker("a",{}),QString("deletion"));
  QCOMPARE(store.saveDeletion({{"id","third"},{"state","accepted"},{"items",QJsonArray{target("a","pending",none)}}},true).code,QString("delete_target_changed"));
 }
 void checkpointedTargetStaysUntilFinalOutcome() {
  for(const auto* outcome:{"unsupported_safe_removal","version_retained"}){
   QTemporaryDir d;HistoryStore store(d.filePath("history.sqlite"));Operation op;op.id="op";op.restore(OperationState::Completed);op.created="2000-01-01T00:00:00.000Z";op.settings=Settings::fromValidated(Settings::defaults());
   OperationItem item;item.artifact.id="item";item.artifact.name="item.png";item.uploadStatus="uploaded";op.items.append(item);QVERIFY(!store.saveOperation(op));
   const QJsonObject checkpoint{{"schemaVersion",1},{"phase","delete_intent"}};
   QJsonObject doc{{"id","delete"},{"state","running"},{"items",QJsonArray{QJsonObject{{"historyId","item"},{"status","deleting"},{"progress",checkpoint}}}}};
   QVERIFY(!store.saveDeletion(doc));
   doc["state"]="completed";doc["items"]=QJsonArray{QJsonObject{{"historyId","item"},{"status",outcome},{"progress",checkpoint}}};QVERIFY(!store.saveDeletion(doc));
   QVERIFY(!store.expireBefore("2100-01-01T00:00:00.000Z"));QVERIFY(!store.clear());QVERIFY(!store.detail("item").isEmpty());
   doc["state"]="running";QVERIFY(!store.startDeletion(doc));
   QVERIFY(doc["forgotten"].toArray().isEmpty());QCOMPARE(doc["items"].toArray().first().toObject()["progress"].toObject(),checkpoint);
   doc["state"]="completed";QVERIFY(!store.saveDeletion(doc));
   QCOMPARE(store.forgetBlocker("item",{"delete"}),QString("deletion"));
   int removed=-1;QVERIFY(!store.forget({"item"},{},&removed));QCOMPARE(removed,1);
   doc["state"]="running";QVERIFY(!store.startDeletion(doc));QCOMPARE(doc["forgotten"].toArray(),QJsonArray{"item"});QVERIFY(doc["items"].toArray().isEmpty());
  }
 }
 void knownRemovalSurvivesClearAndExpiry() {
  for(bool expire:{false,true}) {
   QTemporaryDir d;const auto path=d.filePath("history.sqlite");Operation op;op.id="op";op.restore(OperationState::Completed);op.created="2000-01-01T00:00:00.000Z";op.settings=Settings::fromValidated(Settings::defaults());OperationItem item;item.artifact.id="item";item.artifact.name="synthetic.txt";item.uploadStatus="uploaded";item.receipt.directUrl="https://example.invalid/removed";op.items={item};
   {HistoryStore store(path);QVERIFY(!store.saveOperation(op));QVERIFY(!store.updateRemote("item","removed"));QVERIFY(!(expire?store.expireBefore("2026-10-11T00:00:00.000Z"):store.clear()));QVERIFY(!store.saveOperation(op));QCOMPARE(store.list({}).total,0);}
   HistoryStore reopened(path);const auto restored=reopened.operation("op");QCOMPARE(restored.items[0].remoteStatus,QString("removed"));QVERIFY(!restored.items[0].linkAvailable());
  }
 }
 void versionFourMigrationPreservesDeletionState() {
  QTemporaryDir d;const auto path=d.filePath("history.sqlite");Operation op;op.id="op";op.restore(OperationState::Completed);op.settings=Settings::fromValidated(Settings::defaults());OperationItem item;item.artifact.id="item";item.artifact.name="synthetic";item.uploadStatus="uploaded";item.receipt.directUrl="https://example.invalid/original";op.items={item};
  {HistoryStore store(path);QVERIFY(!store.saveOperation(op));QVERIFY(!store.updateRemote("item","removed"));}
  const auto connection=QString("schema-four");{auto db=QSqlDatabase::addDatabase("QSQLITE",connection);db.setDatabaseName(path);QVERIFY(db.open());QSqlQuery q(db);QVERIFY(q.exec("DROP TABLE item_state"));QVERIFY(q.exec("PRAGMA user_version=4"));db.close();}QSqlDatabase::removeDatabase(connection);
  HistoryStore upgraded(path);QVERIFY(!upgraded.error());QVERIFY(!upgraded.clear());QCOMPARE(upgraded.operation("op").items[0].remoteStatus,QString("removed"));QVERIFY(!upgraded.operation("op").items[0].linkAvailable());
 }
 void versionFourClearedDeletionCannotRestoreItsLink() {
  QTemporaryDir d;const auto path=d.filePath("history.sqlite");Operation op;op.id="legacy-cleared";op.restore(OperationState::Completed);OperationItem item;item.artifact.id="legacy-cleared-item";item.uploadStatus="uploaded";item.receipt.directUrl="https://example.invalid/deleted";op.items={item};
  {HistoryStore store(path);QVERIFY(!store.saveOperation(op));QVERIFY(!store.saveDeletion({{"id","legacy-deletion"},{"state","completed"},{"items",QJsonArray{QJsonObject{{"historyId",item.artifact.id},{"status","removed"}}}}}));QVERIFY(!store.clear());}
  const auto connection=QString("cleared-schema-four");{auto db=QSqlDatabase::addDatabase("QSQLITE",connection);db.setDatabaseName(path);QVERIFY(db.open());QSqlQuery q(db);QVERIFY(q.exec("DROP TABLE item_state"));QVERIFY(q.exec("PRAGMA user_version=4"));db.close();}QSqlDatabase::removeDatabase(connection);
  HistoryStore upgraded(path);QVERIFY(!upgraded.error());QCOMPARE(upgraded.operation(op.id).items[0].remoteStatus,QString("removed"));QVERIFY(!upgraded.operation(op.id).items[0].linkAvailable());QVERIFY(!upgraded.saveOperation(op));QCOMPARE(upgraded.list({}).total,0);QVERIFY(!upgraded.operation(op.id).items[0].linkAvailable());
 }
 void acceptedDeletionRecoversWithoutLosingPendingIdentity() {
  QTemporaryDir d;const auto path=d.filePath("history.sqlite");const QJsonObject item{{"historyId","item"},{"status","pending"},{"receipt",QJsonObject{{"opaque","original"}}},{"progress",QJsonObject{{"phase","accepted"}}}};
  {HistoryStore store(path);QVERIFY(!store.saveDeletion({{"id","accepted-delete"},{"state","accepted"},{"items",QJsonArray{item}}}));}
  HistoryStore reopened(path);Error error;reopened.recover(&error);QVERIFY(!error);const auto deletion=reopened.deletion("accepted-delete");QCOMPARE(deletion["state"].toString(),QString("interrupted"));QCOMPARE(deletion["items"].toArray()[0].toObject(),item);
 }
 void schemaThreeBackfillUsesProviderIdentityAcrossProfilesAndPages() {
  QTemporaryDir d;const auto path=d.filePath("history.sqlite");ProviderRegistry registry;registry.add("opaque",std::make_shared<putgd::test::OpaqueProvider>());
  Operation original;original.id="legacy";original.created="2026-10-07T00:00:00.000Z";original.settings=Settings::fromValidated(Settings::defaults());original.destination={"opaque","original-profile","original-revision",{{"workspace","original-space"}}, {}};
  for(int n=0;n<201;++n) {OperationItem ignored;ignored.artifact.id=QString("a%1").arg(n,3,10,QChar('0'));ignored.artifact.name="synthetic";ignored.uploadStatus="uploaded";original.items.append(ignored);}
  OperationItem item;item.artifact.id="z-original";item.artifact.name="synthetic";item.uploadStatus="uploaded";item.receipt.destination=original.destination;item.receipt.publicationId="first";item.receipt.objectReference={{"fileId","opaque-object"},{"revisionId","immutable-first"}};item.receipt.directUrl="https://example.invalid/original";original.items.append(item);
  {HistoryStore store(path);QVERIFY(!store.saveOperation(original));}
  const auto connection=QString("legacy-three");{auto db=QSqlDatabase::addDatabase("QSQLITE",connection);db.setDatabaseName(path);QVERIFY(db.open());QSqlQuery q(db);QVERIFY(q.exec("DROP TABLE item_state"));QVERIFY(q.exec("DROP INDEX history_publication"));QVERIFY(q.exec("ALTER TABLE history DROP COLUMN publication_identity"));QVERIFY(q.exec("PRAGMA user_version=3"));db.close();}QSqlDatabase::removeDatabase(connection);
  HistoryStore upgraded(path);QVERIFY(!upgraded.error());QVERIFY(!upgraded.indexPublications(registry));
  Operation replacement=original;replacement.id="replacement";replacement.destination.profileId="alias-profile";replacement.destination.profileRevision="changed-config";replacement.items={item};auto& next=replacement.items[0];next.artifact.id="z-replacement";next.condition="match";next.receipt.destination=replacement.destination;next.receipt.publicationId="second";next.receipt.objectReference["revisionId"]="immutable-second";QVERIFY(!upgraded.saveOperation(replacement,&registry));
  QCOMPARE(upgraded.detail(item.artifact.id)["remoteStatus"].toString(),QString("superseded"));QCOMPARE(upgraded.detail(item.artifact.id)["receipt"].toObject(),item.receipt.toJson());QCOMPARE(upgraded.detail("a000")["remoteStatus"].toString(),QString("not_requested"));
  Operation other=replacement;other.id="other-workspace";other.items[0].artifact.id="other-item";other.items[0].receipt.destination.settings["workspace"]="another-space";other.items[0].receipt.publicationId="third";QVERIFY(!upgraded.saveOperation(other,&registry));QCOMPARE(upgraded.detail(next.artifact.id)["remoteStatus"].toString(),QString("not_requested"));
 }
 void clearedHistoryStaysClearedAndRemoteErrorsSurviveUpdates() {
  QTemporaryDir d;HistoryStore store(d.filePath("history.sqlite"));Operation op;op.id="operation";op.created="2026-10-07T00:00:00.000Z";op.settings=Settings::fromValidated(Settings::defaults());op.destination.profileId="test";OperationItem item;item.artifact.id="item";item.artifact.name="fixture.txt";item.artifact.mime="text/plain";item.artifact.category="text";item.uploadStatus="uploaded";op.items={item};QVERIFY(!store.saveOperation(op));
  QVERIFY(!store.updateRemote("item","failed",{"permission_denied","Recorded deletion was denied",{}}));op.copyStatus="copied";QVERIFY(!store.saveOperation(op));QCOMPARE(store.detail("item")["remoteError"].toObject()["code"].toString(),QString("permission_denied"));QVERIFY(!store.clear());QCOMPARE(store.list({}).total,0);op.copyStatus="suppressed";QVERIFY(!store.saveOperation(op));QCOMPARE(store.list({}).total,0);
 }
 void expiryIsExplicitAndRecentActivityIsBounded() {
  QTemporaryDir d;HistoryStore store(d.filePath("history.sqlite"));Operation op;op.id="operation";op.created="2000-01-01T00:00:00.000Z";op.settings=Settings::fromValidated(Settings::defaults());op.destination.profileId="test";OperationItem item;item.artifact.id="item";item.artifact.name="fixture.txt";item.artifact.mime="text/plain";item.artifact.category="text";item.uploadStatus="uploaded";op.items={item};QVERIFY(!store.saveOperation(op));QCOMPARE(store.list({}).total,1);QCOMPARE(store.recent(1).size(),1);QVERIFY(!store.expireBefore("2026-10-07T00:00:00.000Z"));QCOMPARE(store.list({}).total,0);QCOMPARE(store.recent(1).size(),1);QVERIFY(!store.saveOperation(op));QCOMPARE(store.list({}).total,0);
 }
 // A text recognition (#1428) found mid-job after a crash is marked interrupted
 // and stays so: nothing reads the screen or runs the helper again on its own.
 void interruptedTextRecognitionIsNeverRerun() {
  QTemporaryDir d;const auto path=d.filePath("history.sqlite");
  {HistoryStore store(path);Operation op;op.id="text-op";op.action="text";op.restore(OperationState::Recognizing);op.phase="recognizing";op.settings=Settings::fromValidated(Settings::defaults());QVERIFY(!store.saveOperation(op));}
  HistoryStore reopened(path);Error error;QCOMPARE(reopened.recover(&error).size(),1);QVERIFY(!error);
  const auto saved=reopened.operation("text-op");QCOMPARE(saved.stateName(),QString("interrupted"));QCOMPARE(saved.error.code,QString("text_interrupted"));QCOMPARE(saved.copyStatus,QString("no_result"));
  QVERIFY(!saved.active());
  reopened.recover(&error);QVERIFY(!error);QCOMPARE(reopened.operation("text-op").toJson(),saved.toJson());
 }
 // The journal and wire strings and the one table of state steps (#1433). A step
 // missing from the table leaves an operation stuck; an extra one lets a finished
 // row be rewritten; a changed string misreads every row another build saved.
 void operationStatesAndStepsMatchTheJournal() {
  using S=OperationState;
  const QList<std::pair<S,QString>> states{{S::Accepted,"accepted"},{S::Acquiring,"acquiring"},{S::Editing,"editing"},{S::Recording,"recording"},{S::Recognizing,"recognizing"},{S::Stored,"stored"},
   {S::Running,"running"},{S::Completed,"completed"},{S::Partial,"partial"},{S::Failed,"failed"},{S::Cancelled,"cancelled"},{S::Interrupted,"interrupted"},{S::Unknown,"unknown"}};
  const QSet<QString> steps{"accepted>acquiring","accepted>recording","accepted>cancelled","accepted>failed","accepted>interrupted",
   "acquiring>editing","acquiring>recognizing","acquiring>stored","acquiring>cancelled","acquiring>failed","acquiring>interrupted",
   "editing>acquiring","editing>cancelled","editing>failed","editing>interrupted","recording>acquiring","recording>cancelled","recording>failed","recording>interrupted",
   "recognizing>completed","recognizing>cancelled","recognizing>failed","recognizing>interrupted","stored>running","stored>completed","stored>cancelled","stored>failed","stored>interrupted",
   "running>completed","running>partial","running>cancelled","running>failed","running>interrupted","running>stored","completed>failed","partial>failed","cancelled>failed",
   "completed>stored","partial>stored","failed>stored","cancelled>stored","interrupted>stored","unknown>stored"};
  for(const auto& [state,name]:states) {
   if(state!=S::Unknown){QCOMPARE(operationStateName(state),name);QCOMPARE(operationState(name),state);}
   for(const auto& [to,toName]:states) {
    const bool allowed=steps.contains(name+">"+toName);
    QVERIFY2(operationStep(state,to)==allowed,qPrintable(name+">"+toName));
    Operation op;op.restore(state);const bool moved=op.advance(to);
    QVERIFY2(moved==(allowed||state==to)&&op.state()==(moved?to:state),qPrintable(name+">"+toName));
   }
  }
  // Older builds never wrote "queued" as a state; a string no build writes stays as it is.
  QCOMPARE(operationState("queued"),S::Unknown);
  const auto newer=Operation::fromJson({{"state","newer-state"}});QCOMPARE(newer.state(),S::Unknown);QCOMPARE(newer.toJson()["state"].toString(),QString("newer-state"));QVERIFY(!newer.active());
 }
 void interruptedStatesNeverPublish() {QTemporaryDir d;HistoryStore store(d.filePath("history.sqlite"));Operation op;op.id="op";op.restore(OperationState::Running);op.phase="uploading";op.settings=Settings::fromValidated(Settings::defaults());OperationItem item;item.artifact.id="item";item.uploadStatus="uploading";item.phase="uploading";item.uploadProgress=UploadProgress{"uploading",1024,{}};item.candidate="fixed";item.publicationId="marker";op.items={item};QVERIFY(!store.saveOperation(op));auto recovered=store.recover();QCOMPARE(recovered.size(),1);auto saved=store.operation("op");QCOMPARE(saved.stateName(),QString("interrupted"));QCOMPARE(saved.phase,QString("interrupted"));QCOMPARE(saved.copyStatus,QString("no_result"));QCOMPARE(saved.items[0].phase,QString("unknown"));QCOMPARE(saved.items[0].uploadProgress->bytesTransferred.value(),1024);QCOMPARE(saved.items[0].uploadStatus,QString("unknown"));QCOMPARE(saved.items[0].candidate,QString("fixed"));QCOMPARE(saved.items[0].publicationId,QString("marker"));}
 void recoveredInterruptedCopiesSettleWithoutChangingConfirmedReceipts_data() {
  QTest::addColumn<QString>("state");QTest::addColumn<QString>("copy");
  for(const auto& state:QStringList{"accepted","acquiring","stored","running","interrupted"})QTest::newRow(qPrintable(state))<<state<<QString("pending");
  QTest::newRow("already-copied")<<QString("interrupted")<<QString("copied");
  QTest::newRow("already-suppressed")<<QString("interrupted")<<QString("suppressed");
 }
 void recoveredInterruptedCopiesSettleWithoutChangingConfirmedReceipts() {
  QFETCH(QString,state);QFETCH(QString,copy);QTemporaryDir d;const auto path=d.filePath("history.sqlite");
  Operation op;op.id="proton-recovery";op.restore(operationState(state));op.copyStatus=copy;op.settings=Settings::fromValidated(Settings::defaults());
  OperationItem item;item.artifact.id="confirmed-item";item.uploadStatus="uploaded";item.shareStatus="shared";item.publicationId="saved-publication";
  item.receipt.destination={"proton-drive","saved-profile","saved-revision",{},{{"mode","keychain"},{"reference","synthetic-reference"}}};
  item.receipt.objectReference={{"nodeUid","synthetic-node"},{"revisionUid","synthetic-revision"}};item.receipt.concurrencyToken="synthetic-revision";item.receipt.publicationId=item.publicationId;item.receipt.directUrl="https://synthetic.invalid/share#capability";op.items={item};
  {HistoryStore store(path);QVERIFY(!store.saveOperation(op));}
  HistoryStore reopened(path);Error error;reopened.recover(&error);QVERIFY(!error);const auto recovered=reopened.operation(op.id);
  QCOMPARE(recovered.stateName(),QString("interrupted"));QCOMPARE(recovered.copyStatus,copy=="pending"?QString("no_result"):copy);
  QCOMPARE(recovered.items.first().receipt.toJson(),item.receipt.toJson());QCOMPARE(recovered.items.first().publicationId,item.publicationId);
  reopened.recover(&error);QVERIFY(!error);QCOMPARE(reopened.operation(op.id).toJson(),recovered.toJson());
 }
 void populatedLegacyMigrationPreservesReceipts() {
  QTemporaryDir d;const auto path=d.filePath("history.sqlite"),connection=QString("legacy-success");QJsonObject row{{"id","item"},{"operationId","operation"},{"itemId","item"},{"created","2026-10-07T00:00:00.000Z"},{"name","fixture.txt"},{"mime","text/plain"},{"category","text"},{"profileId","original"},{"uploadStatus","uploaded"},{"local",QJsonObject{{"status","saved"},{"path",d.filePath("user-copy.txt")}}},{"remoteStatus","failed"},{"receipt",QJsonObject{{"objectReference",QJsonObject{{"opaque","unparsed/%?#"}}},{"directUrl","https://example.invalid/unrelated"}}}};
  {auto db=QSqlDatabase::addDatabase("QSQLITE",connection);db.setDatabaseName(path);QVERIFY(db.open());QSqlQuery q(db);QVERIFY(q.exec("CREATE TABLE history(id TEXT PRIMARY KEY,data BLOB)"));q.prepare("INSERT INTO history VALUES(?,?)");q.addBindValue("item");q.addBindValue(QJsonDocument(row).toJson());QVERIFY(q.exec());QVERIFY(q.exec("PRAGMA user_version=1"));db.close();}QSqlDatabase::removeDatabase(connection);HistoryStore upgraded(path);QVERIFY(!upgraded.error());auto expected=row;expected["linkAvailable"]=true;expected["linkFinishable"]=false;expected["linkRefreshable"]=false;expected["link"]=row["receipt"].toObject()["directUrl"];QCOMPARE(upgraded.detail("item"),expected);QCOMPARE(upgraded.list({}).total,1);
 }
 void migrationIsTransactional() {QTemporaryDir d;const auto path=d.filePath("history.sqlite");const auto connection=QString("legacy");{auto db=QSqlDatabase::addDatabase("QSQLITE",connection);db.setDatabaseName(path);QVERIFY(db.open());QSqlQuery q(db);QVERIFY(q.exec("CREATE TABLE history(id TEXT PRIMARY KEY,data BLOB)"));QVERIFY(q.exec("INSERT INTO history VALUES('preserve','{}')"));QVERIFY(q.exec("PRAGMA user_version=1"));db.close();}QSqlDatabase::removeDatabase(connection);{HistoryStore store(path);QCOMPARE(store.error().code,QString("history_migration"));}{auto db=QSqlDatabase::addDatabase("QSQLITE",connection);db.setDatabaseName(path);QVERIFY(db.open());QSqlQuery q(db);QVERIFY(q.exec("PRAGMA user_version"));QVERIFY(q.next());QCOMPARE(q.value(0).toInt(),1);QVERIFY(q.exec("SELECT id FROM history"));QVERIFY(q.next());QCOMPARE(q.value(0).toString(),QString("preserve"));db.close();}QSqlDatabase::removeDatabase(connection);}
 // A read error partway through recovery's scan ends it like the last row (Qt's SQLite driver). Recovery must fail
 // then, and apply nothing, so the resident retries it instead of running with unrecovered records (#1576).
 void aReadErrorPartwayThroughRecoveryFailsIt() {
  QTemporaryDir d;const auto path=d.filePath("history.sqlite");
  {HistoryStore store(path);QVERIFY(!store.error());for(int n=0;n<200;++n){Operation op;op.id=QString("op-%1").arg(n,3,10,QChar('0'));op.restore(n<199?OperationState::Completed:OperationState::Running);op.phase=op.stateName();op.settings=Settings::fromValidated(Settings::defaults());QVERIFY(!store.saveOperation(op));}}
  // Only the last operation is still running, on the page that cannot be read: before it, the scan finds nothing to recover.
  QVERIFY(!QFile::exists(path+"-wal"));QVERIFY(corruptLastLeaf(path,"operations"));
  HistoryStore reopened(path);QVERIFY(!reopened.error());Error error;const auto recovered=reopened.recover(&error);
  QCOMPARE(error.code,QString("history_io"));QVERIFY(recovered.isEmpty());
 }
 // #3135: a failure that isn't a full disk doesn't ask for disk space, and the log says what SQLite reported.
 void aDatabaseErrorIsNotBlamedOnTheDisk() {
  QTemporaryDir d;const auto path=d.filePath("history.sqlite"),connection=QString("other");HistoryStore store(path);QVERIFY(!store.error());
  {auto db=QSqlDatabase::addDatabase("QSQLITE",connection);db.setDatabaseName(path);QVERIFY(db.open());QVERIFY(QSqlQuery(db).exec("DROP TABLE operations"));db.close();}QSqlDatabase::removeDatabase(connection);
  logging::open(d.filePath("logs"));Error error;store.operation("any",&error);logging::close();
  QCOMPARE(error.code,QString("history_io"));QCOMPARE(error.message,QString("Couldn't read or save History. Try again."));
  QByteArray log;const QDir logs(d.filePath("logs"));for(const auto& name:logs.entryList(QDir::Files)){QFile file(logs.filePath(name));QVERIFY(file.open(QIODevice::ReadOnly));log+=file.readAll();}
  QVERIFY2(log.contains("no such table: operations"),log.constData());
 }
 // The reason survives the rollback after a commit that failed, which fails too.
 void aFailedCommitKeepsItsReason() {
  QTemporaryDir d;const auto path=d.filePath("history.sqlite");HistoryStore store(path);Operation op;op.id="op";op.created="2000-01-01T00:00:00.000Z";op.settings=Settings::fromValidated(Settings::defaults());QVERIFY(!store.saveOperation(op));
  OperationItem item;item.artifact.id="item";item.artifact.path=QString(200000,'x');op.items={item};
  logging::open(d.filePath("logs"));
  rlimit before{};QCOMPARE(getrlimit(RLIMIT_FSIZE,&before),0);auto full=before;full.rlim_cur=rlim_t(QFileInfo(path).size());auto* handler=std::signal(SIGXFSZ,SIG_IGN);
  QCOMPARE(setrlimit(RLIMIT_FSIZE,&full),0);const auto error=store.saveOperation(op);setrlimit(RLIMIT_FSIZE,&before);std::signal(SIGXFSZ,handler);logging::close();
  QCOMPARE(error.code,QString("history_io"));
  QByteArray log;const QDir logs(d.filePath("logs"));for(const auto& name:logs.entryList(QDir::Files)){QFile file(logs.filePath(name));QVERIFY(file.open(QIODevice::ReadOnly));log+=file.readAll();}
  QVERIFY2(log.contains("disk I/O error")&&!log.contains("\"sqliteCode\":\"\""),log.constData());
 }
 // Read-then-write transactions must take BEGIN IMMEDIATE
 // so they wait on SQLite's busy timeout instead of failing immediately with SQLITE_BUSY when another
 // connection holds the write lock (#2368).
 void readThenWriteTransactionsWaitForConcurrentWriter() {
  QTemporaryDir d;const auto path=d.filePath("history.sqlite");
  HistoryStore store(path);QVERIFY(!store.error());
  Operation op;op.id="op-lock";op.created="2026-12-07T00:00:00.000Z";op.restore(OperationState::Completed);op.settings=Settings::fromValidated(Settings::defaults());
  OperationItem item;item.artifact.id="item-lock";item.artifact.name="lock.txt";item.artifact.mime="text/plain";item.artifact.category="text";item.uploadStatus="uploaded";
  item.receipt.destination={"opaque","p1","r1",{{"opaque","saved"}},{{"mode","session"},{"reference",QJsonValue::Null}}};
  item.receipt.objectReference={{"schemaVersion",1},{"opaque","obj-1"},{"linkExpiresAt","2000-01-01T00:00:00.000Z"}};
  item.receipt.publicationId="pub-lock";item.receipt.concurrencyToken="tok-1";item.receipt.directUrl="https://example.invalid/old";
  op.items={item};
  QVERIFY(!store.saveOperation(op));
  QVERIFY(!store.saveError({{"id","err-lock"},{"time","2026-12-07T00:00:00.000Z"},{"kind","upload"},{"subject","sub-lock"},{"resolved",false}},100,{}));

  auto runUnderWriteLock=[&](auto&& action)->Error {
   std::promise<bool> locked;
   auto lockedFuture=locked.get_future();
   std::thread holder([&] {
    const auto conn=QUuid::createUuid().toString();
    {
     auto db=QSqlDatabase::addDatabase("QSQLITE",conn);
     db.setDatabaseName(path);
     const bool ok=db.open()&&QSqlQuery(db).exec("BEGIN IMMEDIATE");
     locked.set_value(ok);
     if(ok) {
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      QSqlQuery(db).exec("ROLLBACK");
     }
     db.close();
    }
    QSqlDatabase::removeDatabase(conn);
   });
   const bool held=lockedFuture.get();
   Error err;
   if(held) err=action();
   holder.join();
   if(!held) return Error{"test_setup","holder failed to acquire BEGIN IMMEDIATE",{}};
   return err;
  };

  QJsonObject shareDoc{{"id","share-lock-1"},{"historyId","item-lock"},{"action","create"},{"state","completed"},{"status","shared"},{"receipt",item.receipt.toJson()},{"progress",QJsonObject{}}};
  const Error shareErr=runUnderWriteLock([&]{return store.saveSharing(shareDoc,true);});
  QVERIFY2(!shareErr,qPrintable(shareErr.code+": "+shareErr.message));
  QCOMPARE(store.detail("item-lock")["shareOperationId"].toString(),QString("share-lock-1"));

  StorageReceipt refreshed=item.receipt;
  refreshed.directUrl="https://example.invalid/new";
  refreshed.objectReference["linkExpiresAt"]="2099-01-01T00:00:00.000Z";
  const Error refreshErr=runUnderWriteLock([&]{return store.refreshLink("item-lock",item.receipt,refreshed);});
  QVERIFY2(!refreshErr,qPrintable(refreshErr.code+": "+refreshErr.message));
  QCOMPARE(store.detail("item-lock")["link"].toString(),refreshed.directUrl);

  QStringList resolvedIds;
  const Error resolveErr=runUnderWriteLock([&]{return store.resolveErrors("sub-lock","2026-12-07T01:00:00.000Z","fixed",&resolvedIds);});
  QVERIFY2(!resolveErr,qPrintable(resolveErr.code+": "+resolveErr.message));
  QCOMPARE(resolvedIds,QStringList{"err-lock"});

  // Clear can overlap the final deletion journal write after the item outcome is visible (#839).
  const Error clearErr=runUnderWriteLock([&]{return store.clear();});
  QVERIFY2(!clearErr,qPrintable(clearErr.code+": "+clearErr.message));
  QVERIFY(store.detail("item-lock").isEmpty());
 }

 // #3259: concurrent in-process writers serialize per DB path without SQLITE_BUSY races,
 // transient external locks within the write retry window recover cleanly, and non-busy errors fail immediately.
 void serializedWritesAndBusyRetrySucceedUnderContention() {
  QTemporaryDir d;const auto path=d.filePath("history.sqlite");
  {HistoryStore init(path);QVERIFY(!init.error());}
  auto restore=qScopeGuard([]{HistoryStore::setBusyHandlingForTesting(-1,-1);});

  // 1) 6 concurrent writer threads saving distinct operations serialize cleanly under the
  // app's real busy/retry waits (15 s / 25 s) with zero history_io errors (#3800).
  constexpr int threads=6,perThread=8;
  std::atomic<int> failures{0};
  std::vector<std::thread> workers;
  for(int t=0;t<threads;++t) {
   workers.emplace_back([&,t]{
    HistoryStore store(path);
    if(store.error()){++failures;return;}
    for(int i=0;i<perThread;++i){
     Operation op;op.id=QStringLiteral("op-%1-%2").arg(t).arg(i);op.action="clipboard";op.created=QStringLiteral("2026-12-23T00:00:%1.%2Z").arg(t,2,10,QChar('0')).arg(i,3,10,QChar('0'));
     op.restore(OperationState::Completed);op.settings=Settings::fromValidated(Settings::defaults());
     OperationItem item;item.artifact.id=QStringLiteral("item-%1-%2").arg(t).arg(i);item.artifact.name=item.artifact.id+".txt";item.artifact.mime="text/plain";item.artifact.category="text";item.uploadStatus="local_only";
     op.items={item};
     if(store.saveOperation(op))++failures;
    }
   });
  }
  for(auto& w:workers)w.join();
  QCOMPARE(failures.load(),0);
  {HistoryStore check(path);QCOMPARE(check.list(HistoryQuery{}).total,qint64(threads*perThread));}

  // 2) An external SQLite lock held longer than one busy_timeout (120 ms) but within the write retry window (900 ms)
  // succeeds on retry instead of failing the upload save with history_io.
  HistoryStore::setBusyHandlingForTesting(120,900);
  std::promise<bool> locked;
  auto lockedFuture=locked.get_future();
  std::thread holder([&]{
   const auto conn=QUuid::createUuid().toString();
   {
    auto db=QSqlDatabase::addDatabase("QSQLITE",conn);
    db.setDatabaseName(path);
    const bool ok=db.open()&&QSqlQuery(db).exec("BEGIN IMMEDIATE");
    locked.set_value(ok);
    if(ok){std::this_thread::sleep_for(std::chrono::milliseconds(320));QSqlQuery(db).exec("ROLLBACK");}
    db.close();
   }
   QSqlDatabase::removeDatabase(conn);
  });
  QVERIFY(lockedFuture.get());
  Operation retriedOp;retriedOp.id="op-retried";retriedOp.action="clipboard";retriedOp.created="2026-12-23T01:00:00.000Z";
  retriedOp.restore(OperationState::Completed);retriedOp.settings=Settings::fromValidated(Settings::defaults());
  {HistoryStore writer(path);const auto err=writer.saveOperation(retriedOp);QVERIFY2(!err,qPrintable(err.code+": "+err.message));}
  holder.join();
  {HistoryStore check(path);QCOMPARE(check.operation("op-retried").stateName(),QString("completed"));}

  // 3) Opening an already-initialized schema-7 DB while an external connection holds BEGIN IMMEDIATE performs no DDL
  // and reads finish promptly without blocking on the writer's RESERVED lock (#3259).
  std::promise<bool> immLocked;
  auto immFuture=immLocked.get_future();
  std::promise<void> releaseImm;
  std::thread immHolder([&]{
   const auto conn=QUuid::createUuid().toString();
   {
    auto db=QSqlDatabase::addDatabase("QSQLITE",conn);
    db.setDatabaseName(path);
    const bool ok=db.open()&&QSqlQuery(db).exec("BEGIN IMMEDIATE");
    immLocked.set_value(ok);
    if(ok)releaseImm.get_future().wait();
    QSqlQuery(db).exec("ROLLBACK");
    db.close();
   }
   QSqlDatabase::removeDatabase(conn);
  });
  QVERIFY(immFuture.get());
  QElapsedTimer readClock;readClock.start();
  {HistoryStore ro(path);QVERIFY2(!ro.error(),qPrintable(ro.error().message));QCOMPARE(ro.list(HistoryQuery{}).total,qint64(threads*perThread));}
  QVERIFY2(readClock.elapsed()<200,qPrintable(QStringLiteral("Read open under BEGIN IMMEDIATE took %1 ms").arg(readClock.elapsed())));
  releaseImm.set_value();
  immHolder.join();

  // 4) Non-busy errors (e.g. SQLITE_READONLY) fail immediately without burning the write retry window.
  HistoryStore::setBusyHandlingForTesting(500,5000);
  QTemporaryDir roDir;const auto roPath=roDir.filePath("readonly.sqlite");
  {HistoryStore initRo(roPath);QVERIFY(!initRo.error());}
  QVERIFY(QFile::setPermissions(roPath,QFile::ReadOwner));
  auto restorePerm=qScopeGuard([&]{QFile::setPermissions(roPath,QFile::ReadOwner|QFile::WriteOwner);});
  QElapsedTimer roClock;roClock.start();
  {HistoryStore roWriter(roPath);
   Operation failOp;failOp.id="op-ro";failOp.action="clipboard";failOp.created="2026-12-23T02:00:00.000Z";
   failOp.restore(OperationState::Completed);failOp.settings=Settings::fromValidated(Settings::defaults());
   const auto err=roWriter.saveOperation(failOp);
   QCOMPARE(err.code,QString("history_io"));
  }
  QVERIFY2(roClock.elapsed()<1000,qPrintable(QStringLiteral("Read-only write took %1 ms instead of failing immediately").arg(roClock.elapsed())));
 }
 // #3749: Clear history removes finished itemless operations (such as failed
 // captures or edits) along with finished history rows, while preserving
 // running captures/uploads and operations with stored items' remote state.
 void clearRemovesFinishedItemlessOperationsAndKeepsActiveWork() {
  QTemporaryDir d;HistoryStore store(d.filePath("history.sqlite"));
  const auto baseSettings=Settings::fromValidated(Settings::defaults());
  auto makeOp=[&](const QString& id,const QString& action,OperationState state,const QString& created){
   Operation op;op.id=id;op.action=action;op.created=created;op.restore(state);op.settings=baseSettings;return op;
  };
  // Finished itemless rows that HistoryModel shows as activity-only rows.
  auto failedEdit=makeOp("failed-edit","edit",OperationState::Failed,"2026-12-24T01:00:00.000Z");
  failedEdit.error={"image_too_large","Too large",{}};
  auto cancelledCapture=makeOp("cancelled-capture","region",OperationState::Cancelled,"2026-12-24T01:01:00.000Z");
  auto interruptedCapture=makeOp("interrupted-capture","region",OperationState::Interrupted,"2026-12-24T01:01:30.000Z");
  // Interrupted itemless op that STILL has a spool file on disk under artifacts/<id>/
  // (e.g. artifact_recovery_failed): Clear history deletes records only, never spool files,
  // so both the file and the row survive until Clear temporary files / expiry.
  const auto interruptedWithSpoolId=QUuid::createUuid().toString(QUuid::WithoutBraces);
  auto interruptedWithSpool=makeOp(interruptedWithSpoolId,"region",OperationState::Interrupted,"2026-12-24T01:02:00.000Z");
  interruptedWithSpool.error={"artifact_recovery_failed","Manifest unreadable",{}};
  const auto spoolDir=d.filePath("artifacts/"+interruptedWithSpoolId);
  QVERIFY(QDir().mkpath(spoolDir));
  const auto spoolFile=spoolDir+"/"+QUuid::createUuid().toString(QUuid::WithoutBraces);
  {QFile f(spoolFile);QVERIFY(f.open(QIODevice::WriteOnly));f.write("synthetic-capture");}
  {QFile f(spoolDir+"/_manifest.json");QVERIFY(f.open(QIODevice::WriteOnly));f.write("{broken");}
  // Itemless operation in a finished state that is still listed in activeOperations (N1).
  auto activeItemlessFinish=makeOp("active-itemless-finish","edit",OperationState::Failed,"2026-12-24T01:02:30.000Z");
  // Finished row with a stored item (must leave history, keep operations row for remote state).
  auto doneUpload=makeOp("done-upload","region",OperationState::Completed,"2026-12-24T01:03:00.000Z");
  OperationItem doneItem;doneItem.artifact.id="done-item";doneItem.artifact.name="done.png";doneItem.uploadStatus="uploaded";doneUpload.items={doneItem};
  // Active capture (itemless) and active edit (itemless): must stay in operations.
  auto activeCapture=makeOp("active-capture","region",OperationState::Acquiring,"2026-12-24T01:04:00.000Z");
  auto activeEdit=makeOp("active-edit","edit",OperationState::Editing,"2026-12-24T01:05:00.000Z");
  // Active upload (has stored item, state=Running): must stay in both history and operations.
  auto activeUpload=makeOp("active-upload","region",OperationState::Running,"2026-12-24T01:06:00.000Z");
  OperationItem liveItem;liveItem.artifact.id="live-item";liveItem.artifact.name="live.png";liveItem.uploadStatus="pending";activeUpload.items={liveItem};
  // Active retry (item failed in DB, but caller marks operation ID active): must stay in history.
  auto retryingUpload=makeOp("retrying-upload","region",OperationState::Failed,"2026-12-24T01:07:00.000Z");
  OperationItem retryItem;retryItem.artifact.id="retry-item";retryItem.artifact.name="retry.png";retryItem.uploadStatus="failed";retryingUpload.items={retryItem};
  for(const auto& op:{failedEdit,cancelledCapture,interruptedCapture,interruptedWithSpool,activeItemlessFinish,doneUpload,activeCapture,activeEdit,activeUpload,retryingUpload})
   QVERIFY(!store.saveOperation(op));
  // Error-log entries pointing to (a) a cleared itemless edit and (b) a surviving item-bearing operation (S1).
  QVERIFY(!store.saveError({
   {"id","err-failed-edit"},{"time","2026-12-24T01:00:01.000Z"},{"kind","upload"},{"code","image_too_large"},
   {"subject","edit:failed-edit"},{"resolved",false},{"operationId","failed-edit"},
   {"nextSteps",QJsonArray{"open_destination","retry","save_diagnostics"}}
  },100,{}));
  QVERIFY(!store.saveError({
   {"id","err-done-upload"},{"time","2026-12-24T01:03:01.000Z"},{"kind","upload"},{"code","network_error"},
   {"subject","upload:done-upload"},{"resolved",false},{"operationId","done-upload"},
   {"nextSteps",QJsonArray{"retry","save_diagnostics"}}
  },100,{}));
  QCOMPARE(store.errorEntry("err-failed-edit")["nextSteps"].toArray(),QJsonArray({"open_destination","retry","save_diagnostics"}));
  QCOMPARE(store.list({}).total,3);
  QCOMPARE(store.recent(20).size(),10);

  QVERIFY(!store.clear({QStringLiteral("retrying-upload"),QStringLiteral("active-itemless-finish")}));
  // Finished itemless rows without spool files must be gone from recent(); active rows,
  // item-bearing operations, and any operation with files still on disk stay.
  QSet<QString> recentIds;
  for(const auto& v:store.recent(20))recentIds.insert(v.toObject()["id"].toString());
  QVERIFY2(!recentIds.contains("failed-edit"),"failed itemless edit survived clear()");
  QVERIFY2(!recentIds.contains("cancelled-capture"),"cancelled itemless capture survived clear()");
  QVERIFY2(!recentIds.contains("interrupted-capture"),"interrupted itemless capture survived clear()");
  QVERIFY2(recentIds.contains(interruptedWithSpoolId),"interrupted operation with spool file on disk was deleted by clear()");
  QVERIFY2(recentIds.contains("active-itemless-finish"),"active itemless operation was deleted by clear()");
  QVERIFY(recentIds.contains("active-capture"));
  QVERIFY(recentIds.contains("active-edit"));
  QVERIFY(recentIds.contains("active-upload"));
  QVERIFY(recentIds.contains("retrying-upload"));
  QVERIFY(recentIds.contains("done-upload"));
  // Spool file and folder on disk must never be deleted by Clear history.
  QVERIFY2(QFile::exists(spoolFile),"spool file was deleted by clear()");
  QVERIFY2(QDir(spoolDir).exists(),"artifact folder was deleted by clear()");
  // Error-log entry for the cleared itemless operation stays, but drops operation-dependent steps (S1).
  const auto clearedEntry=store.errorEntry("err-failed-edit");
  QCOMPARE(clearedEntry["nextSteps"].toArray(),QJsonArray({"open_destination"}));
  const auto listedErrors=store.listErrors({}).value("entries").toArray();
  QCOMPARE(listedErrors.size(),2);
  for(const auto& value:listedErrors){
   const auto entry=value.toObject();
   if(entry["id"]=="err-failed-edit")QCOMPARE(entry["nextSteps"].toArray(),QJsonArray({"open_destination"}));
   else if(entry["id"]=="err-done-upload")QCOMPARE(entry["nextSteps"].toArray(),QJsonArray({"retry","save_diagnostics"}));
  }
  // Finished item left history, while the running upload and active retry stayed in history.
  QVERIFY(store.detail("done-item").isEmpty());
  QVERIFY2(!store.detail("live-item").isEmpty(),"running upload was removed from history by clear()");
  QVERIFY2(!store.detail("retry-item").isEmpty(),"active retry was removed from history by clear()");
  activeUpload.restore(OperationState::Completed);activeUpload.items[0].uploadStatus="uploaded";
  QVERIFY(!store.saveOperation(activeUpload));
  QVERIFY(!store.detail("live-item").isEmpty());
 }
 // #3845: Error log entries for a removed destination only offer remove_from_history
 // while the History record can actually be forgotten; unsettled deletions and share-link
 // changes hide the step until the blocker clears.
 void errorLogHidesRemoveFromHistoryWhileRecordIsRetained() {
  QTemporaryDir d;HistoryStore store(d.filePath("history.sqlite"));
  Operation op;op.id="op";op.restore(OperationState::Completed);op.settings=Settings::fromValidated(Settings::defaults());
  for(const auto* id:{"forgettable","retained-deletion","retained-sharing"}){
   OperationItem item;item.artifact.id=id;item.artifact.name=QString(id)+".png";item.uploadStatus="uploaded";
   item.receipt.destination={"opaque","p1","r1",{{"workspace","w"}},{{"mode","session"},{"reference",QJsonValue::Null}}};
   item.receipt.objectReference={{"schemaVersion",1},{"key",QString(id)+".png"}};
   item.receipt.publicationId=QString("pub-")+id;item.receipt.directUrl="https://example.invalid/"+QString(id)+".png";
   op.items.append(item);
  }
  QVERIFY(!store.saveOperation(op));
  QJsonObject shareDoc{{"id","share-1"},{"historyId","retained-sharing"},{"action","create"},{"state","completed"},{"status","unknown"},{"receipt",op.items[2].receipt.toJson()},{"progress",QJsonObject{}}};
  QVERIFY(!store.saveSharing(shareDoc));
  const auto target=[](const QString& id,const QString& status,const QJsonObject& progress){
   return QJsonObject{{"historyId",id},{"status",status},{"progress",progress}};
  };
  QVERIFY(!store.saveDeletion({{"id","del"},{"state","completed"},{"items",QJsonArray{
   target("forgettable","failed",{{"schemaVersion",1},{"target",QJsonObject{}}}),
   target("retained-deletion","failed",{{"schemaVersion",1},{"phase","delete_intent"}})
  }}}));
  for(const auto* id:{"forgettable","retained-deletion","retained-sharing"}){
   QVERIFY(!store.saveError({
    {"id",QString("err-")+id},{"time","2026-12-24T08:00:00.000Z"},{"kind","deletion"},
    {"code","destination_removed"},{"subject",QString("deletion:")+id},{"resolved",false},
    {"historyId",id},{"nextSteps",QJsonArray{"remove_from_history","show_in_history"}}
   },100,{}));
  }
  QCOMPARE(store.errorEntry("err-forgettable")["nextSteps"].toArray(),QJsonArray({"remove_from_history","show_in_history"}));
  QCOMPARE(store.errorEntry("err-retained-deletion")["nextSteps"].toArray(),QJsonArray({"show_in_history"}));
  QCOMPARE(store.errorEntry("err-retained-sharing")["nextSteps"].toArray(),QJsonArray({"show_in_history"}));
  const auto listed=store.listErrors({}).value("entries").toArray();
  QCOMPARE(listed.size(),3);
  for(const auto& value:listed){
   const auto entry=value.toObject();
   const auto id=entry["id"].toString();
   if(id=="err-forgettable")QCOMPARE(entry["nextSteps"].toArray(),QJsonArray({"remove_from_history","show_in_history"}));
   else QCOMPARE(entry["nextSteps"].toArray(),QJsonArray({"show_in_history"}));
  }
  // Once the share-link change settles, remove_from_history becomes offered again.
  shareDoc["status"]="shared";
  QVERIFY(!store.saveSharing(shareDoc));
  QCOMPARE(store.errorEntry("err-retained-sharing")["nextSteps"].toArray(),QJsonArray({"remove_from_history","show_in_history"}));
 }
 // #4115: recover() marks crashed upload items failed/unknown with the quit reason without affecting
 // local-only saves, and normalizes legacy cancelled operations' unstarted stored/pending items to cancelled.
 void recoverDistinguishesUploadsLocalSavesAndLegacyCancelledItems() {
  QTemporaryDir d;
  const auto path = d.filePath("history.sqlite");
  {
   HistoryStore store(path);
   QVERIFY(!store.error());
   auto makeItem = [](const QString& id, const QString& name, const QString& status) {
    OperationItem item;
    item.artifact.id = id; item.artifact.name = name; item.artifact.mime = "image/png";
    item.artifact.category = "images"; item.uploadStatus = status; item.phase = status;
    return item;
   };
   // 1) Crashed upload batch (Running: 1 uploaded, 1 uploading, 1 stored).
   Operation crashedUpload;
   crashedUpload.id = "crashed-upload"; crashedUpload.restore(OperationState::Running);
   crashedUpload.settings = Settings::fromValidated(Settings::defaults());
   crashedUpload.destination.profileId = "dest-1";
   crashedUpload.items = {makeItem("cu-1", "a.png", "uploaded"), makeItem("cu-2", "b.png", "uploading"), makeItem("cu-3", "c.png", "stored")};
   QVERIFY(!store.saveOperation(crashedUpload));

   // 2) Crashed local-only save (Stored, empty destination.profileId): must NOT become a failed upload.
   Operation crashedLocal;
   crashedLocal.id = "crashed-local"; crashedLocal.restore(OperationState::Stored);
   crashedLocal.settings = Settings::fromValidated(Settings::defaults());
   crashedLocal.items = {makeItem("cl-1", "local.png", "stored")};
   QVERIFY(!store.saveOperation(crashedLocal));

   // 3) Legacy cancelled batch (Cancelled, cancelled=true) with an unstarted 'stored' file and a 'pending' file,
   //    plus a legacy quit-interrupted 'failed' file that must stay failed.
   Operation legacyBatch;
   legacyBatch.id = "legacy-cancelled-batch"; legacyBatch.restore(OperationState::Cancelled);
   legacyBatch.cancelled = true; legacyBatch.settings = Settings::fromValidated(Settings::defaults());
   legacyBatch.destination.profileId = "dest-1";
   legacyBatch.items = {makeItem("lb-1", "done.png", "uploaded"), makeItem("lb-2", "failed.png", "failed"), makeItem("lb-3", "unstarted.png", "stored"), makeItem("lb-4", "queued.png", "pending")};
   QVERIFY(!store.saveOperation(legacyBatch));
  }
  HistoryStore reopened(path);
  Error err;
  reopened.recover(&err);
  QVERIFY(!err);

  const auto cu = reopened.operation("crashed-upload");
  QCOMPARE(cu.stateName(), QString("interrupted"));
  QCOMPARE(cu.error.code, QString("operation_interrupted"));
  QCOMPARE(cu.error.message, QString("put.gd quit during this upload."));
  QCOMPARE(cu.items[0].uploadStatus, QString("uploaded"));
  QCOMPARE(cu.items[1].uploadStatus, QString("unknown"));
  QCOMPARE(cu.items[2].uploadStatus, QString("failed"));
  QCOMPARE(cu.items[2].error.message, QString("put.gd quit during this upload."));

  const auto cl = reopened.operation("crashed-local");
  QCOMPARE(cl.stateName(), QString("interrupted"));
  QVERIFY(!cl.error);
  QCOMPARE(cl.items[0].uploadStatus, QString("stored"));

  const auto lb = reopened.operation("legacy-cancelled-batch");
  QCOMPARE(lb.stateName(), QString("cancelled"));
  QCOMPARE(lb.items[0].uploadStatus, QString("uploaded"));
  QCOMPARE(lb.items[1].uploadStatus, QString("failed"));
  QCOMPARE(lb.items[2].uploadStatus, QString("cancelled"));
  QCOMPARE(lb.items[3].uploadStatus, QString("cancelled"));

  // Idempotent on second recover().
  QVERIFY(reopened.recover(&err).isEmpty());
  QVERIFY(!err);

  // Default hidden query excludes the two normalized cancelled rows and counts failed+unknown accurately.
  HistoryQuery hidden; hidden.includeCancelled = false;
  const auto counts = reopened.counts(hidden, {});
  QCOMPARE(counts["categories"].toObject()["failed"].toInt(), 3); // cu-2 (unknown), cu-3 (failed), lb-2 (failed)
  QCOMPARE(reopened.list(hidden).total, qint64(6)); // 8 items minus lb-3 and lb-4
 }
 // #4221: verify all 5 startup partial indexes exist in sqlite_master after a writable open
 // and EXPLAIN QUERY PLAN selects each partial index for all 5 startup/cleanup queries.
 void startupPartialIndexesExistAndAreUsedByQueryPlans() {
  QTemporaryDir d;
  const auto path = d.filePath("history.sqlite");
  {
   HistoryStore store(path);
   QVERIFY(!store.error());
  }

  const QString conn = QStringLiteral("startup-plan-check");
  {
   auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
   db.setDatabaseName(path);
   QVERIFY(db.open());
   QSqlQuery q(db);
   const QStringList expectedIndexes{
    QStringLiteral("operations_recovery"),
    QStringLiteral("operations_unsafe_key_candidates"),
    QStringLiteral("operations_upload_journal"),
    QStringLiteral("deletions_active"),
    QStringLiteral("item_state_unsafe_share_url"),
   };
   QHash<QString, QString> indexWhere;
   for (const auto& name : expectedIndexes) {
    q.prepare("SELECT sql FROM sqlite_master WHERE type='index' AND name=?");
    q.addBindValue(name);
    QVERIFY2(q.exec() && q.next(), qPrintable("Missing index: " + name));
    const QString ddl = q.value(0).toString();
    const qsizetype pos = ddl.indexOf(QLatin1String(" WHERE "));
    QVERIFY2(pos > 0, qPrintable("Index missing WHERE clause: " + ddl));
    indexWhere.insert(name, ddl.mid(pos + 7));
    q.finish();
   }

   auto assertPlanUses = [&](const QString& label, const QString& sql, const QString& indexName) {
    QVERIFY2(q.exec(QStringLiteral("EXPLAIN QUERY PLAN ") + sql), qPrintable(label + ": " + q.lastError().text()));
    QStringList details;
    while (q.next()) details.append(q.value(3).toString());
    q.finish();
    const QString joined = details.join(QLatin1String(" | "));
    QVERIFY2(joined.contains(QStringLiteral("USING INDEX ") + indexName)
              || joined.contains(QStringLiteral("USING COVERING INDEX ") + indexName),
             qPrintable(label + " did not use " + indexName + ": " + joined));
   };

   assertPlanUses("recover.operations",
    "SELECT data FROM operations WHERE " + indexWhere["operations_recovery"],
    "operations_recovery");
   assertPlanUses("recover.deletions",
    "SELECT data FROM deletions WHERE " + indexWhere["deletions_active"],
    "deletions_active");
   assertPlanUses("journaledOperations",
    "SELECT id FROM operations WHERE " + indexWhere["operations_upload_journal"]
     + " AND EXISTS(SELECT 1 FROM json_each(operations.data,'$.items') AS item WHERE json_extract(item.value,'$.uploadJournal.uploadId') IS NOT NULL OR json_extract(item.value,'$.encrypt.data.uploadJournal.uploadId') IS NOT NULL)",
    "operations_upload_journal");
   assertPlanUses("forgetUnsafeKeys.operations",
    "SELECT o.id,json_extract(item.value,'$.artifact.id'),json_extract(item.value,'$.receipt.directUrl'),json_extract(item.value,'$.encrypt.data.receipt.directUrl'),json_extract(item_state.data,'$.shareReceipt.directUrl') "
    "FROM (SELECT id,data FROM operations WHERE " + indexWhere["operations_unsafe_key_candidates"] + ") AS o,json_each(o.data,'$.items') AS item LEFT JOIN item_state ON item_state.id=json_extract(item.value,'$.artifact.id') "
    "WHERE json_extract(item.value,'$.encrypt.status')='encrypted' AND coalesce(json_extract(item.value,'$.encrypt.key'),'')<>''",
    "operations_unsafe_key_candidates");
   assertPlanUses("forgetUnsafeKeys.item_state",
    "SELECT operations.id,json_extract(item.value,'$.artifact.id'),json_extract(item.value,'$.receipt.directUrl'),json_extract(item.value,'$.encrypt.data.receipt.directUrl'),s.url "
    "FROM (SELECT id,operation_id,json_extract(data,'$.shareReceipt.directUrl') AS url FROM item_state WHERE " + indexWhere["item_state_unsafe_share_url"] + ") AS s "
    "JOIN operations ON operations.id=s.operation_id,json_each(operations.data,'$.items') AS item "
    "WHERE json_extract(item.value,'$.artifact.id')=s.id AND json_extract(item.value,'$.encrypt.status')='encrypted' AND coalesce(json_extract(item.value,'$.encrypt.key'),'')<>''",
    "item_state_unsafe_share_url");
   db.close();
  }
  QSqlDatabase::removeDatabase(conn);
 }

 // #4221 / #2436: exhaustive proof that every address safeUrlSql() skips in SQLite passes
 // OperationItem::safePageLink(), across both operations and item_state partial indexes.
 void safeUrlSqlHasZeroFalseNegativesAgainstSafePageLink() {
  QTemporaryDir d;
  const auto path = d.filePath("history.sqlite");
  {
   HistoryStore init(path);
   QVERIFY(!init.error());
  }

  const QString host63(63, QLatin1Char('a'));
  const QString host64(64, QLatin1Char('a'));
  const QString multiHost63 = QString(31, QLatin1Char('a')) + QLatin1Char('.') + QString(31, QLatin1Char('b'));
  const QString multiHost64 = QString(32, QLatin1Char('a')) + QLatin1Char('.') + QString(31, QLatin1Char('b'));
  const QStringList corpus{
   // Edge hosts & tricky labels
   QStringLiteral("https://ab--cd.example/p"),
   QStringLiteral("https://0xa/p"),
   QStringLiteral("https://1.2.3.4a/p"),
   QStringLiteral("https://1.2.3.4/p"),
   QStringLiteral("https://127.0.0.1/p"),
   QStringLiteral("https://") + host63 + QStringLiteral("/p"),
   QStringLiteral("https://") + host64 + QStringLiteral("/p"),
   QStringLiteral("https://") + multiHost63 + QStringLiteral("/p"),
   QStringLiteral("https://") + multiHost64 + QStringLiteral("/p"),
   QStringLiteral("https://example.com./p"),
   QStringLiteral("https://.example.com/p"),
   QStringLiteral("https://-example.com/p"),
   QStringLiteral("https://example-.com/p"),
   QStringLiteral("https://a..b.example/p"),
   QStringLiteral("https://a.-b.example/p"),
   QStringLiteral("https://a-.b.example/p"),
   // Case, userinfo, ports, IPv6, percent, fragments, IDN/punycode
   QStringLiteral("https://CDN.EXAMPLE.COM/Path/File.html"),
   QStringLiteral("HTTPS://example.com/p"),
   QStringLiteral("https://user@example.com/p"),
   QStringLiteral("https://user:pass@example.com/p"),
   QStringLiteral("https://example.com:8443/p"),
   QStringLiteral("https://example.com:99999/p"),
   QStringLiteral("https://example.com:/p"),
   QStringLiteral("https://[::1]/p"),
   QStringLiteral("http://[::1]/p"),
   QStringLiteral("http://localhost/p"),
   QStringLiteral("http://127.0.0.1:8080/p"),
   QStringLiteral("https://bad%host.invalid/p"),
   QStringLiteral("https://example.com/a%20b"),
   QStringLiteral("https://example.com/%zz"),
   QStringLiteral("https://example.com/p#v1.secret"),
   QStringLiteral("https://example.com/p#section"),
   QStringLiteral("https://xn--bcher-kva.example/p"),
   QStringLiteral("https://XN--test.example/p"),
   QStringLiteral("https://xn--bad---label.example/p"),
   QStringLiteral("https://b\u00fccher.example/p"),
   // Valid https URLs with and without paths/queries
   QStringLiteral("https://cdn.example.invalid/f/1.html"),
   QStringLiteral("https://example.com"),
   QStringLiteral("https://example.com/"),
   QStringLiteral("https://example.com?a=1&b=2"),
   QStringLiteral("https://example.com/a/b?c=1&d=2"),
   QStringLiteral("https://a.b/x_y~z:1@2!$&()*+,;=-"),
   // Insecure http, non-http schemes, empty, whitespace, malformed
   QStringLiteral("http://insecure.example.invalid/p"),
   QStringLiteral("http://localhost.evil.invalid/p"),
   QStringLiteral("javascript:alert(1)"),
   QStringLiteral("data:text/html,hi"),
   QStringLiteral("file:///etc/passwd"),
   QStringLiteral("ftp://example.com/p"),
   QStringLiteral(""),
   QStringLiteral("https://example.com/a b"),
   QStringLiteral("https://example.com/\n"),
   QStringLiteral(" https://example.com/p"),
   QStringLiteral("https://"),
   QStringLiteral("https:///"),
   QStringLiteral("https://a"),
   QStringLiteral("https://a/b"),
   QStringLiteral("not-a-url"),
   QStringLiteral("//example.com/p"),
   QStringLiteral("https://ex\\ample.com/p"),
   QStringLiteral("https://ex\"ample.com/p"),
  };

  // Seed one encrypted operation + item_state row per corpus URL via raw SQL, then evaluate the
  // exact partial index WHERE predicates from sqlite_master directly in SQLite.
  const QString conn = QStringLiteral("safe-url-corpus");
  QSet<QString> opsCandidates, shareCandidates;
  {
   auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
   db.setDatabaseName(path);
   QVERIFY(db.open());
   QSqlQuery q(db);

   auto indexPredicate = [&](const QString& name) -> QString {
    q.prepare("SELECT sql FROM sqlite_master WHERE type='index' AND name=?");
    q.addBindValue(name);
    if (!q.exec() || !q.next()) return {};
    const QString ddl = q.value(0).toString();
    q.finish();
    const qsizetype pos = ddl.indexOf(QLatin1String(" WHERE "));
    return pos > 0 ? ddl.mid(pos + 7) : QString{};
   };
   const QString opsPred = indexPredicate("operations_unsafe_key_candidates");
   const QString sharePred = indexPredicate("item_state_unsafe_share_url");
   QVERIFY(!opsPred.isEmpty());
   QVERIFY(!sharePred.isEmpty());

   QVERIFY(q.exec("BEGIN IMMEDIATE"));
   QSqlQuery insOp(db), insSt(db);
   QVERIFY(insOp.prepare("INSERT INTO operations(id,data) VALUES(?,?)"));
   QVERIFY(insSt.prepare("INSERT INTO item_state(id,operation_id,remote_status,data,publication_identity,upload_status) VALUES(?,?,?,?,?,?)"));
   for (qsizetype i = 0; i < corpus.size(); ++i) {
    const QString oid = QStringLiteral("u-op-%1").arg(i);
    const QString iid = QStringLiteral("u-item-%1").arg(i);
    const QString url = corpus[i];
    const QJsonObject opDoc{
     {"id", oid}, {"state", "completed"}, {"created", "2026-12-20T00:00:00.000Z"},
     {"items", QJsonArray{QJsonObject{
      {"artifact", QJsonObject{{"id", iid}, {"name", "shot.png"}, {"mime", "image/png"}, {"category", "images"}}},
      {"uploadStatus", "uploaded"}, {"remoteStatus", "present"},
      {"receipt", QJsonObject{{"directUrl", url}}},
      {"encrypt", QJsonObject{{"status", "encrypted"}, {"form", "inline"}, {"key", QStringLiteral("v1.CORPUSKEY%1").arg(i, 32, 10, QChar('0'))}}},
     }}},
    };
    const QJsonObject stDoc{{"remoteStatus", "present"}, {"shareReceipt", QJsonObject{{"directUrl", url}}}};
    insOp.addBindValue(oid); insOp.addBindValue(QJsonDocument(opDoc).toJson(QJsonDocument::Compact));
    QVERIFY(insOp.exec());
    insSt.addBindValue(iid); insSt.addBindValue(oid); insSt.addBindValue("present");
    insSt.addBindValue(QJsonDocument(stDoc).toJson(QJsonDocument::Compact));
    insSt.addBindValue(""); insSt.addBindValue("uploaded");
    QVERIFY(insSt.exec());
   }
   QVERIFY(q.exec("COMMIT"));

   QVERIFY(q.exec("SELECT id FROM operations WHERE " + opsPred));
   while (q.next()) opsCandidates.insert(q.value(0).toString());
   q.finish();
   QVERIFY(q.exec("SELECT id FROM item_state WHERE " + sharePred));
   while (q.next()) shareCandidates.insert(q.value(0).toString());
   q.finish();
   db.close();
  }
  QSqlDatabase::removeDatabase(conn);

  // Soundness proof: every URL that SQL skipped (NOT in the partial index) MUST pass safePageLink() (or be empty).
  for (qsizetype i = 0; i < corpus.size(); ++i) {
   const QString& url = corpus[i];
   const bool cppSafe = url.isEmpty() || OperationItem::safePageLink(url);
   const bool inOpsIndex = opsCandidates.contains(QStringLiteral("u-op-%1").arg(i));
   const bool inShareIndex = shareCandidates.contains(QStringLiteral("u-item-%1").arg(i));
   if (!inOpsIndex) {
    QVERIFY2(cppSafe, qPrintable(QStringLiteral("operations_unsafe_key_candidates false negative for URL: ") + url));
   }
   if (!inShareIndex) {
    QVERIFY2(cppSafe, qPrintable(QStringLiteral("item_state_unsafe_share_url false negative for URL: ") + url));
   }
  }
  // Confirm ab--cd.example specifically enters the partial index (not skipped by SQL).
  QVERIFY(opsCandidates.contains(QStringLiteral("u-op-0")));
  QVERIFY(shareCandidates.contains(QStringLiteral("u-item-0")));
  // Confirm a normal https URL is skipped by SQL (fast path works).
  const qsizetype normalIdx = corpus.indexOf(QStringLiteral("https://cdn.example.invalid/f/1.html"));
  QVERIFY(normalIdx >= 0);
  QVERIFY(!opsCandidates.contains(QStringLiteral("u-op-%1").arg(normalIdx)));
  QVERIFY(!shareCandidates.contains(QStringLiteral("u-item-%1").arg(normalIdx)));

  // End-to-end check: forgetUnsafeKeys() must forget EVERY unsafe URL and keep EVERY safe/empty URL.
  HistoryStore store(path);
  QVERIFY(!store.error());
  QVERIFY(!store.forgetUnsafeKeys());
  for (qsizetype i = 0; i < corpus.size(); ++i) {
   const QString& url = corpus[i];
   const bool cppSafe = url.isEmpty() || OperationItem::safePageLink(url);
   const auto op = store.operation(QStringLiteral("u-op-%1").arg(i));
   const bool forgotten = op.items[0].encrypt["keyForgotten"].toBool();
   QCOMPARE(forgotten, !cppSafe);
   QCOMPARE(op.items[0].encrypt["key"].toString().isEmpty(), !cppSafe);
  }
 }

 // #4221 / #2436: startup partial indexes have zero false negatives on forgetUnsafeKeys()
 // (including multi-item \u escapes, unsafe data/share URLs, and raw SQL from older binaries)
 // and scrub keys with secure_delete=ON.
 void startupPartialIndexesCatchEveryUnsafeKeyAndScrubBytes() {
  QTemporaryDir d;
  const auto path = d.filePath("history.sqlite");
  const auto settings = Settings::fromValidated(Settings::defaults());
  const QString kSafe = QStringLiteral("v1.KEEPTHISSAFELINKKEY111111111111111111111");
  const QString kHttp = QStringLiteral("v1.SCRUBUNSAFEHTTPKEY2222222222222222222222");
  const QString kData = QStringLiteral("v1.SCRUBUNSAFEDATAKEY3333333333333333333333");
  const QString kShare = QStringLiteral("v1.SCRUBUNSAFESHAREKEY444444444444444444444");
  const QString kMultiEsc = QStringLiteral("v1.SCRUBMULTIESCAPEDKEY55555555555555555555");
  const QString kBadHost = QStringLiteral("v1.SCRUBBADHOSTKEY6666666666666666666666666");

  {
   HistoryStore store(path);
   QVERIFY(!store.error());
   auto saveEnc = [&](const QString& opId, const QString& itemId, const QString& key) {
    Operation op; op.id = opId; op.created = "2026-12-20T00:00:00.000Z";
    op.restore(OperationState::Completed); op.settings = settings; op.destination.profileId = "prof-1";
    OperationItem it; it.artifact.id = itemId; it.artifact.name = itemId + ".png";
    it.artifact.mime = "image/png"; it.artifact.category = "images"; it.uploadStatus = "uploaded";
    it.receipt.directUrl = QStringLiteral("https://cdn.example.invalid/") + itemId;
    it.encrypt = QJsonObject{
     {"status", "encrypted"}, {"form", "split"}, {"key", key},
     {"data", QJsonObject{{"receipt", QJsonObject{{"directUrl", QStringLiteral("https://cdn.example.invalid/data/") + itemId}}}}}
    };
    op.items = {it};
    QVERIFY(!store.saveOperation(op));
   };
   saveEnc("op-safe", "item-safe", kSafe);
   saveEnc("op-http", "item-http", kHttp);
   saveEnc("op-data", "item-data", kData);
   saveEnc("op-share", "item-share", kShare);
   saveEnc("op-badhost", "item-badhost", kBadHost);

   // Multi-item batch with 2 items so json_array_length > 1 branch is exercised.
   Operation batch; batch.id = "op-multi"; batch.created = "2026-12-20T00:01:00.000Z";
   batch.restore(OperationState::Completed); batch.settings = settings; batch.destination.profileId = "prof-1";
   OperationItem m0; m0.artifact.id = "multi-0"; m0.artifact.name = "m0.png";
   m0.artifact.mime = "image/png"; m0.artifact.category = "images"; m0.uploadStatus = "uploaded";
   m0.receipt.directUrl = "https://cdn.example.invalid/m0";
   OperationItem m1; m1.artifact.id = "multi-1"; m1.artifact.name = "m1.png";
   m1.artifact.mime = "image/png"; m1.artifact.category = "images"; m1.uploadStatus = "uploaded";
   m1.receipt.directUrl = "https://cdn.example.invalid/m1";
   m1.encrypt = QJsonObject{{"status", "encrypted"}, {"form", "inline"}, {"key", kMultiEsc}};
   batch.items = {m0, m1};
   QVERIFY(!store.saveOperation(batch));
  }

  // Raw SQL simulating an older writer introducing unsafe URLs (plain http, unsafe data URL,
  // unsafe renewed shareReceipt, invalid percent-encoded host, and \u-escaped "encrypted" in multi-item JSON).
  const QString conn = QStringLiteral("startup-unsafe-raw");
  {
   auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
   db.setDatabaseName(path);
   QVERIFY(db.open());
   QSqlQuery q(db);
   QVERIFY(q.exec("PRAGMA user_version") && q.next());
   QCOMPARE(q.value(0).toInt(), 7);
   q.finish();
   QVERIFY(q.exec("UPDATE operations SET data=json_set(data,'$.items[0].receipt.directUrl','http://insecure.example.invalid/p') WHERE id='op-http'"));
   QVERIFY(q.exec("UPDATE operations SET data=json_set(data,'$.items[0].encrypt.data.receipt.directUrl','http://insecure.example.invalid/d') WHERE id='op-data'"));
   QVERIFY(q.exec("UPDATE item_state SET data=json_set(data,'$.shareReceipt.directUrl','http://insecure.example.invalid/s') WHERE id='item-share'"));
   QVERIFY(q.exec("UPDATE operations SET data=json_set(data,'$.items[0].receipt.directUrl','https://bad%host.invalid/p') WHERE id='op-badhost'"));
   QVERIFY(q.exec("UPDATE operations SET data=CAST(replace(replace(CAST(data AS TEXT),'\"encrypted\"','\"\\u0065ncrypted\"'),'https://cdn.example.invalid/m1','http://insecure.example.invalid/m1') AS BLOB) WHERE id='op-multi'"));
   db.close();
  }
  QSqlDatabase::removeDatabase(conn);

  {
   HistoryStore reopened(path);
   QVERIFY(!reopened.error());
   QVERIFY(!reopened.forgetUnsafeKeys());
   QCOMPARE(reopened.operation("op-safe").items[0].encrypt["key"].toString(), kSafe);
   for (const auto* id : {"op-http", "op-data", "op-share", "op-badhost"}) {
    const auto item = reopened.operation(QString::fromLatin1(id)).items[0];
    QVERIFY2(item.encrypt["key"].toString().isEmpty(), id);
    QVERIFY2(item.encrypt["keyForgotten"].toBool(), id);
   }
   const auto multi = reopened.operation("op-multi");
   QVERIFY(multi.items[1].encrypt["key"].toString().isEmpty());
   QVERIFY(multi.items[1].encrypt["keyForgotten"].toBool());
  }

  // PRAGMA secure_delete=ON must have scrubbed every forgotten key from raw DB bytes,
  // and journal_mode must remain DELETE (no -wal/-shm sidecars).
  QVERIFY(!QFile::exists(path + "-wal"));
  QVERIFY(!QFile::exists(path + "-shm"));
  QFile rawFile(path);
  QVERIFY(rawFile.open(QIODevice::ReadOnly));
  const QByteArray raw = rawFile.readAll();
  QVERIFY(raw.contains(kSafe.toUtf8()));
  for (const auto& scrubbed : {kHttp, kData, kShare, kMultiEsc, kBadHost}) {
   QVERIFY2(!raw.contains(scrubbed.toUtf8()), scrubbed.toUtf8().constData());
  }
 }

 // #4221: recover() and journaledOperations() return identical branch-complete results with
 // startup partial indexes and when indexes are absent (unindexed legacy v7 fallback), including
 // raw-SQL inserts made after index creation and \u-escaped JSON values.
 void startupRecoveryAndJournaledOperationsMatchWithAndWithoutIndexes() {
  auto runScenario = [&](bool stripIndexesBeforeOpen) {
   QTemporaryDir d;
   const auto path = d.filePath("history.sqlite");
   const auto settings = Settings::fromValidated(Settings::defaults());
   {
    HistoryStore store(path);
    QVERIFY(!store.error());
    auto makeOp = [&](const QString& id, OperationState state) {
     Operation op; op.id = id; op.created = "2026-12-20T00:00:00.000Z";
     op.restore(state); op.settings = settings; op.destination.profileId = "prof-1";
     return op;
    };
    // 1) Control: normal completed op (must NOT be recovered or journaled)
    auto done = makeOp("op-done", OperationState::Completed);
    OperationItem doneItem; doneItem.artifact.id = "i-done"; doneItem.uploadStatus = "uploaded";
    done.items = {doneItem};
    QVERIFY(!store.saveOperation(done));

    // 2) Control: interrupted op with items and no pending copy (must NOT be returned by recover)
    auto intrClean = makeOp("op-intr-clean", OperationState::Interrupted);
    intrClean.copyStatus = "copied";
    OperationItem icItem; icItem.artifact.id = "i-ic"; icItem.uploadStatus = "failed";
    intrClean.items = {icItem};
    QVERIFY(!store.saveOperation(intrClean));

    // 3) Active running op with an uploadJournal (recovered AND journaled)
    auto running = makeOp("op-running", OperationState::Running);
    OperationItem runItem; runItem.artifact.id = "i-run"; runItem.uploadStatus = "uploading";
    runItem.uploadJournal = QJsonObject{{"uploadId", "mpu-1"}};
    running.items = {runItem};
    QVERIFY(!store.saveOperation(running));

    // 4) Completed op with encrypted split data uploadJournal (journaled only)
    auto encJ = makeOp("op-enc-journal", OperationState::Completed);
    OperationItem encItem; encItem.artifact.id = "i-enc"; encItem.uploadStatus = "failed";
    encItem.encrypt = QJsonObject{{"status", "encrypted"}, {"data", QJsonObject{{"uploadJournal", QJsonObject{{"uploadId", "mpu-enc-2"}}}}}};
    encJ.items = {encItem};
    QVERIFY(!store.saveOperation(encJ));

    // 5) Interrupted op with pending copyStatus
    auto pendCopy = makeOp("op-pend-copy", OperationState::Interrupted);
    pendCopy.copyStatus = "pending";
    OperationItem pcItem; pcItem.artifact.id = "i-pc"; pcItem.uploadStatus = "uploaded";
    pendCopy.items = {pcItem};
    QVERIFY(!store.saveOperation(pendCopy));

    // 6) Interrupted itemless op (needs artifact recovery pass)
    auto emptyIntr = makeOp("op-empty-intr", OperationState::Interrupted);
    QVERIFY(!store.saveOperation(emptyIntr));

    // 7) Cancelled op with pending item
    auto canPending = makeOp("op-cancelled-pending", OperationState::Cancelled);
    OperationItem cpItem; cpItem.artifact.id = "i-cp"; cpItem.uploadStatus = "pending";
    canPending.items = {cpItem};
    QVERIFY(!store.saveOperation(canPending));

    // 8) Cancelled op with stored item
    auto canStored = makeOp("op-cancelled-stored", OperationState::Cancelled);
    OperationItem csItem; csItem.artifact.id = "i-cs"; csItem.uploadStatus = "stored";
    canStored.items = {csItem};
    QVERIFY(!store.saveOperation(canStored));

    // 9) Finished (completed) op with cancelled=true and stored item
    auto finCan = makeOp("op-fin-cancelled-flag", OperationState::Completed);
    finCan.cancelled = true;
    OperationItem fcItem; fcItem.artifact.id = "i-fc"; fcItem.uploadStatus = "stored";
    finCan.items = {fcItem};
    QVERIFY(!store.saveOperation(finCan));

    // 10) Interrupted op with cancelled=true, copyStatus=copied, and pending item
    auto intrCan = makeOp("op-intr-cancelled-flag", OperationState::Interrupted);
    intrCan.cancelled = true;
    intrCan.copyStatus = "copied";
    OperationItem intrCanItem; intrCanItem.artifact.id = "i-intr-can"; intrCanItem.uploadStatus = "pending";
    intrCan.items = {intrCanItem};
    QVERIFY(!store.saveOperation(intrCan));

    // 11) Finished (completed) op with an item still uploading
    auto finUp = makeOp("op-fin-uploading", OperationState::Completed);
    OperationItem fuItem; fuItem.artifact.id = "i-fu"; fuItem.uploadStatus = "uploading";
    finUp.items = {fuItem};
    QVERIFY(!store.saveOperation(finUp));

    // 12) Finished op with encrypt.data.uploadStatus == "uploading"
    auto encUp = makeOp("op-enc-data-uploading", OperationState::Completed);
    OperationItem euItem; euItem.artifact.id = "i-eu"; euItem.uploadStatus = "failed";
    euItem.encrypt = QJsonObject{{"status", "encrypted"}, {"data", QJsonObject{{"uploadStatus", "uploading"}}}};
    encUp.items = {euItem};
    QVERIFY(!store.saveOperation(encUp));

    // 13) Active deletion + completed control deletion (distinct historyIds so del-done does not take over del-active)
    QJsonObject del{{"id", "del-active"}, {"state", "running"}, {"items", QJsonArray{QJsonObject{{"historyId", "i-done"}, {"status", "deleting"}}}}};
    QVERIFY(!store.saveDeletion(del));
    QJsonObject delDone{{"id", "del-done"}, {"state", "completed"}, {"items", QJsonArray{QJsonObject{{"historyId", "i-ic"}, {"status", "removed"}}}}};
    QVERIFY(!store.saveDeletion(delDone));
   }

   // Raw SQL simulating an older writer inserting rows AFTER partial indexes exist:
   // - an active running op inserted via raw SQL
   // - an unknown-state op with uploading item (recovered) and an unknown-state clean op (control, NOT recovered)
   // - a \u-escaped "uploading" op and a \u-escaped "uploadId" journaled op
   const QString conn = QStringLiteral("startup-rec-%1").arg(stripIndexesBeforeOpen ? 1 : 0);
   {
    auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
    db.setDatabaseName(path);
    QVERIFY(db.open());
    QSqlQuery q(db);
    QVERIFY(q.exec(
     "INSERT INTO operations(id,data) VALUES('op-raw-active',CAST('{\"id\":\"op-raw-active\",\"state\":\"running\",\"created\":\"2026-12-20T00:00:00.000Z\",\"destination\":{\"profileId\":\"prof-1\"},\"items\":[{\"artifact\":{\"id\":\"i-raw-act\"},\"uploadStatus\":\"uploading\"}]}' AS BLOB))"));
    QVERIFY(q.exec(
     "INSERT INTO operations(id,data) VALUES('op-unknown-uploading',CAST('{\"id\":\"op-unknown-uploading\",\"state\":\"future_state\",\"created\":\"2026-12-20T00:00:00.000Z\",\"items\":[{\"artifact\":{\"id\":\"i-unk-up\"},\"uploadStatus\":\"uploading\"}]}' AS BLOB))"));
    QVERIFY(q.exec(
     "INSERT INTO operations(id,data) VALUES('op-unknown-clean',CAST('{\"id\":\"op-unknown-clean\",\"state\":\"future_state\",\"created\":\"2026-12-20T00:00:00.000Z\",\"items\":[{\"artifact\":{\"id\":\"i-unk-ok\"},\"uploadStatus\":\"uploaded\"}]}' AS BLOB))"));
    QVERIFY(q.exec(
     "INSERT INTO operations(id,data) VALUES('op-u-esc-uploading',CAST('{\"id\":\"op-u-esc-uploading\",\"state\":\"completed\",\"created\":\"2026-12-20T00:00:00.000Z\",\"items\":[{\"artifact\":{\"id\":\"i-u-up\"},\"uploadStatus\":\"\\u0075ploading\"}]}' AS BLOB))"));
    QVERIFY(q.exec(
     "INSERT INTO operations(id,data) VALUES('op-u-esc-journal',CAST('{\"id\":\"op-u-esc-journal\",\"state\":\"completed\",\"created\":\"2026-12-20T00:00:00.000Z\",\"items\":[{\"artifact\":{\"id\":\"i-u-j\"},\"uploadStatus\":\"failed\",\"uploadJournal\":{\"\\u0075ploadId\":\"mpu-u-3\"}}]}' AS BLOB))"));

    if (stripIndexesBeforeOpen) {
     for (const auto* sql : {"DROP INDEX IF EXISTS operations_recovery",
                             "DROP INDEX IF EXISTS operations_unsafe_key_candidates",
                             "DROP INDEX IF EXISTS operations_upload_journal",
                             "DROP INDEX IF EXISTS deletions_active",
                             "DROP INDEX IF EXISTS item_state_unsafe_share_url",
                             "VACUUM"})
      QVERIFY(q.exec(sql));
    }
    db.close();
   }
   QSqlDatabase::removeDatabase(conn);

   const QStringList expectedJournaled{
    QStringLiteral("op-enc-journal"),
    QStringLiteral("op-running"),
    QStringLiteral("op-u-esc-journal"),
   };
   const QStringList expectedRecovered{
    QStringLiteral("op-cancelled-pending"),
    QStringLiteral("op-cancelled-stored"),
    QStringLiteral("op-empty-intr"),
    QStringLiteral("op-enc-data-uploading"),
    QStringLiteral("op-fin-cancelled-flag"),
    QStringLiteral("op-fin-uploading"),
    QStringLiteral("op-intr-cancelled-flag"),
    QStringLiteral("op-pend-copy"),
    QStringLiteral("op-raw-active"),
    QStringLiteral("op-running"),
    QStringLiteral("op-u-esc-uploading"),
    QStringLiteral("op-unknown-uploading"),
   };

   if (stripIndexesBeforeOpen) {
    // Cap file size during open so ensureStartupIndexes() rolls back even when running as root,
    // guaranteeing journaledOperations() executes with zero startup partial indexes present.
    rlimit before{};
    QCOMPARE(getrlimit(RLIMIT_FSIZE, &before), 0);
    auto capped = before;
    capped.rlim_cur = static_cast<rlim_t>(QFileInfo(path).size());
    auto* prevSig = std::signal(SIGXFSZ, SIG_IGN);
    QCOMPARE(setrlimit(RLIMIT_FSIZE, &capped), 0);
    auto restoreLimit = qScopeGuard([&] {
     setrlimit(RLIMIT_FSIZE, &before);
     std::signal(SIGXFSZ, prevSig);
    });
    {
     HistoryStore unindexed(path);
     QVERIFY2(!unindexed.error(), qPrintable(unindexed.error().code + ": " + unindexed.error().message));
     Error err;
     auto j = unindexed.journaledOperations(&err);
     QVERIFY(!err);
     j.sort();
     QCOMPARE(j, expectedJournaled);
    }
    restoreLimit.dismiss();
    setrlimit(RLIMIT_FSIZE, &before);
    std::signal(SIGXFSZ, prevSig);

    // Confirm all 5 startup indexes were indeed absent during the unindexed check.
    const QString chk = QStringLiteral("startup-unindexed-chk");
    {
     auto db = QSqlDatabase::addDatabase("QSQLITE", chk);
     db.setDatabaseName(path);
     QVERIFY(db.open());
     QSqlQuery q(db);
     QVERIFY(q.exec("SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name IN "
                    "('operations_recovery','operations_unsafe_key_candidates','operations_upload_journal',"
                    "'deletions_active','item_state_unsafe_share_url')") && q.next());
     QCOMPARE(q.value(0).toInt(), 0);
     db.close();
    }
    QSqlDatabase::removeDatabase(chk);
   }

   HistoryStore reopened(path);
   QVERIFY(!reopened.error());
   Error err;
   auto journaled = reopened.journaledOperations(&err);
   QVERIFY(!err);
   journaled.sort();
   QCOMPARE(journaled, expectedJournaled);

   const auto recovered = reopened.recover(&err);
   QVERIFY(!err);
   QStringList recIds;
   for (const auto& op : recovered) recIds.append(op.id);
   recIds.sort();
   QCOMPARE(recIds, expectedRecovered);

   QCOMPARE(reopened.operation("op-running").stateName(), QString("interrupted"));
   QCOMPARE(reopened.operation("op-raw-active").stateName(), QString("interrupted"));
   QCOMPARE(reopened.operation("op-pend-copy").copyStatus, QString("no_result"));
   QCOMPARE(reopened.operation("op-cancelled-pending").items[0].uploadStatus, QString("cancelled"));
   QCOMPARE(reopened.operation("op-cancelled-stored").items[0].uploadStatus, QString("cancelled"));
   QCOMPARE(reopened.operation("op-fin-cancelled-flag").items[0].uploadStatus, QString("cancelled"));
   QCOMPARE(reopened.operation("op-intr-cancelled-flag").items[0].uploadStatus, QString("cancelled"));
   QCOMPARE(reopened.operation("op-fin-uploading").items[0].uploadStatus, QString("unknown"));
   QCOMPARE(reopened.operation("op-enc-data-uploading").items[0].encrypt["data"].toObject()["uploadStatus"].toString(), QString("unknown"));
   QCOMPARE(reopened.operation("op-u-esc-uploading").items[0].uploadStatus, QString("unknown"));
   QCOMPARE(reopened.operation("op-unknown-uploading").items[0].uploadStatus, QString("unknown"));
   QCOMPARE(reopened.operation("op-intr-clean").copyStatus, QString("copied"));
   QCOMPARE(reopened.deletion("del-active")["state"].toString(), QString("interrupted"));
   QCOMPARE(reopened.deletion("del-active")["items"].toArray()[0].toObject()["status"].toString(), QString("unknown"));
   QCOMPARE(reopened.deletion("del-done")["state"].toString(), QString("completed"));
  };
  runScenario(false);
  runScenario(true);
 }

 // #4221: Opening a legacy unindexed v7 DB on a read-only filesystem skips index creation
 // cleanly (verified in sqlite_master) and still runs startup queries and listing.
 void startupReadOnlyLegacyV7FallbackSkipsIndexCreation() {
  if (geteuid() == 0) QSKIP("Running as root bypasses POSIX read-only permissions");
  QTemporaryDir d;
  const auto roDir = d.filePath("ro");
  QVERIFY(QDir().mkpath(roDir));
  const auto path = roDir + "/history.sqlite";
  const auto settings = Settings::fromValidated(Settings::defaults());
  {
   HistoryStore init(path);
   QVERIFY(!init.error());
   Operation op; op.id = "ro-op"; op.created = "2026-12-20T00:00:00.000Z";
   op.restore(OperationState::Completed); op.settings = settings; op.destination.profileId = "prof-1";
   OperationItem item; item.artifact.id = "ro-item"; item.artifact.name = "ro.png";
   item.artifact.mime = "image/png"; item.artifact.category = "images"; item.uploadStatus = "uploaded";
   item.uploadJournal = QJsonObject{{"uploadId", "mpu-ro"}};
   op.items = {item};
   QVERIFY(!init.saveOperation(op));
  }
  const QString conn = QStringLiteral("startup-ro-strip");
  {
   auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
   db.setDatabaseName(path);
   QVERIFY(db.open());
   QSqlQuery q(db);
   for (const auto* sql : {"DROP INDEX IF EXISTS operations_recovery",
                           "DROP INDEX IF EXISTS operations_unsafe_key_candidates",
                           "DROP INDEX IF EXISTS operations_upload_journal",
                           "DROP INDEX IF EXISTS deletions_active",
                           "DROP INDEX IF EXISTS item_state_unsafe_share_url",
                           "VACUUM"})
    QVERIFY(q.exec(sql));
   db.close();
  }
  QSqlDatabase::removeDatabase(conn);

  QVERIFY(QFile::setPermissions(path, QFile::ReadOwner));
  QVERIFY(QFile::setPermissions(roDir, QFile::ReadOwner | QFile::ExeOwner));
  auto restorePerms = qScopeGuard([&] {
   QFile::setPermissions(roDir, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
   QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner);
  });

  {
   HistoryStore ro(path);
   QVERIFY2(!ro.error(), qPrintable(ro.error().code + ": " + ro.error().message));
   Error err;
   QCOMPARE(ro.journaledOperations(&err), QStringList{"ro-op"});
   QVERIFY(!err);
   QVERIFY(!ro.forgetUnsafeKeys());
   QVERIFY(ro.recover(&err).isEmpty());
   QVERIFY(!err);
   QCOMPARE(ro.list({}).total, qint64(1));
   Operation wop; wop.id = "ro-write"; wop.restore(OperationState::Completed); wop.settings = settings;
   QCOMPARE(ro.saveOperation(wop).code, QString("history_io"));
  }

  // Assert all 5 startup partial indexes are STILL absent after the read-only open.
  const QString chk = QStringLiteral("startup-ro-chk");
  {
   auto db = QSqlDatabase::addDatabase("QSQLITE", chk);
   db.setDatabaseName(path);
   QVERIFY(db.open());
   QSqlQuery q(db);
   QVERIFY(q.exec("SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name IN "
                  "('operations_recovery','operations_unsafe_key_candidates','operations_upload_journal',"
                  "'deletions_active','item_state_unsafe_share_url')") && q.next());
   QCOMPARE(q.value(0).toInt(), 0);
   db.close();
  }
  QSqlDatabase::removeDatabase(chk);
 }

 // #4221: When optional startup index creation fails on a full disk (RLIMIT_FSIZE),
 // HistoryStore rolls back cleanly and still opens, scans unsafe keys, recovers, and lists.
 void fullDiskDuringStartupIndexSetupOpensRecoversAndListsCleanly() {
  QTemporaryDir d;
  const auto path = d.filePath("history.sqlite");
  {
   HistoryStore init(path);
   QVERIFY(!init.error());
   const auto settings = Settings::fromValidated(Settings::defaults());
   for (int i = 0; i < 40; ++i) {
    Operation op; op.id = QString("enospc-op-%1").arg(i);
    op.created = QString("2026-12-20T00:%1:00.000Z").arg(i, 2, 10, QChar('0'));
    op.restore(OperationState::Completed); op.settings = settings; op.destination.profileId = "prof-1";
    OperationItem item; item.artifact.id = QString("enospc-item-%1").arg(i);
    item.artifact.name = QString("FullDiskShot-%1.png").arg(i);
    item.artifact.mime = "image/png"; item.artifact.category = "images"; item.uploadStatus = "uploaded";
    op.items = {item};
    QVERIFY(!init.saveOperation(op));
   }
  }
  const QString conn = QStringLiteral("enospc-strip-startup");
  {
   auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
   db.setDatabaseName(path);
   QVERIFY(db.open());
   QSqlQuery q(db);
   for (const auto* sql : {"DROP INDEX IF EXISTS operations_recovery",
                           "DROP INDEX IF EXISTS operations_unsafe_key_candidates",
                           "DROP INDEX IF EXISTS operations_upload_journal",
                           "DROP INDEX IF EXISTS deletions_active",
                           "DROP INDEX IF EXISTS item_state_unsafe_share_url",
                           "VACUUM"})
    QVERIFY(q.exec(sql));
   db.close();
  }
  QSqlDatabase::removeDatabase(conn);

  rlimit before{};
  QCOMPARE(getrlimit(RLIMIT_FSIZE, &before), 0);
  auto capped = before;
  capped.rlim_cur = static_cast<rlim_t>(QFileInfo(path).size());
  auto* prevSig = std::signal(SIGXFSZ, SIG_IGN);
  QCOMPARE(setrlimit(RLIMIT_FSIZE, &capped), 0);
  auto restore = qScopeGuard([&] {
   setrlimit(RLIMIT_FSIZE, &before);
   std::signal(SIGXFSZ, prevSig);
  });

  HistoryStore fullStore(path);
  QVERIFY2(!fullStore.error(), qPrintable(fullStore.error().code + ": " + fullStore.error().message));
  QVERIFY(!fullStore.forgetUnsafeKeys());
  Error err;
  fullStore.recover(&err);
  QVERIFY2(!err, qPrintable(err.code + ": " + err.message));
  QVERIFY(fullStore.journaledOperations(&err).isEmpty());
  QVERIFY(!err);
  const auto page = fullStore.list({});
  QVERIFY(!page.error);
  QCOMPARE(page.total, qint64(40));

  // New writes that exceed the disk cap must still fail cleanly with history_io.
  Operation bigOp; bigOp.id = "enospc-big"; bigOp.created = "2026-12-29T00:00:00.000Z";
  bigOp.restore(OperationState::Completed); bigOp.settings = Settings::fromValidated(Settings::defaults());
  OperationItem bigItem; bigItem.artifact.id = "enospc-big-item";
  bigItem.artifact.name = QString(64000, 'x') + ".png";
  bigItem.artifact.mime = "image/png"; bigItem.artifact.category = "images"; bigItem.uploadStatus = "uploaded";
  bigOp.items = {bigItem};
  QCOMPARE(fullStore.saveOperation(bigOp).code, QString("history_io"));

  restore.dismiss();
  setrlimit(RLIMIT_FSIZE, &before);
  std::signal(SIGXFSZ, prevSig);

  // Verify database integrity after the ENOSPC rollback and confirm startup indexes stayed absent.
  const QString chk = QStringLiteral("enospc-check-startup");
  {
   auto db = QSqlDatabase::addDatabase("QSQLITE", chk);
   db.setDatabaseName(path);
   QVERIFY(db.open());
   QSqlQuery q(db);
   QVERIFY(q.exec("PRAGMA integrity_check") && q.next());
   QCOMPARE(q.value(0).toString(), QString("ok"));
   q.finish();
   QVERIFY(q.exec("SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name IN "
                  "('operations_recovery','operations_unsafe_key_candidates','operations_upload_journal',"
                  "'deletions_active','item_state_unsafe_share_url')") && q.next());
   QCOMPARE(q.value(0).toInt(), 0);
   db.close();
  }
  QSqlDatabase::removeDatabase(chk);
 }

 // #4221: A single damaged SQLite B-tree leaf page must fail the read that touches it
 // cleanly with history_io instead of quietly returning a truncated short list.
 void damagedLeafPageReportsErrorInsteadOfQuietTruncation() {
  QTemporaryDir d;
  const auto settings = Settings::fromValidated(Settings::defaults());
  const auto seedPath = d.filePath("seed.sqlite");
  {
   HistoryStore init(seedPath);
   QVERIFY(!init.error());
   for (int i = 0; i < 120; ++i) {
    Operation op;
    op.id = QString("op-dmg-%1").arg(i, 4, 10, QChar('0'));
    op.created = QString("2026-12-%1T%2:00:00.000Z").arg(1 + i / 24, 2, 10, QChar('0')).arg(i % 24, 2, 10, QChar('0'));
    op.restore(OperationState::Completed);
    op.settings = settings;
    op.destination.profileId = "prof-1";
    OperationItem item;
    item.artifact.id = QString("it-dmg-%1").arg(i, 4, 10, QChar('0'));
    item.artifact.name = QString("shot-%1.png").arg(i, 4, 10, QChar('0'));
    item.artifact.mime = "image/png";
    item.artifact.category = "images";
    item.uploadStatus = "uploaded";
    // ~1.8 KiB unindexed payload keeps each history row inline on its own 4 KiB leaf page.
    item.candidate = QString("cand-%1-").arg(i, 4, 10, QChar('0')) + QString(1800, 'p');
    op.items = {item};
    QVERIFY(!init.saveOperation(op));
   }
  }

  // (a) Damaged finished operations leaf page inside the recent(100) window:
  // startup, list, counts, and saving a new capture keep working, while recent()
  // and operationsSince() fail cleanly with history_io instead of truncating.
  const auto opsDamaged = d.filePath("ops-damaged.sqlite");
  QVERIFY(QFile::copy(seedPath, opsDamaged));
  QVERIFY(corruptTableLeafContaining(opsDamaged, "op-dmg-0100", "\"clipboardRevision\"", {"op-dmg-0119"}));
  {
   HistoryStore store(opsDamaged);
   QVERIFY2(!store.error(), qPrintable(store.error().code + ": " + store.error().message));
   QVERIFY(!store.forgetUnsafeKeys());
   Error err;
   QVERIFY(store.recover(&err).isEmpty());
   QVERIFY2(!err, qPrintable(err.code + ": " + err.message));
   QVERIFY(store.journaledOperations(&err).isEmpty());
   QVERIFY2(!err, qPrintable(err.code + ": " + err.message));

   err = {};
   const auto recentOps = store.recent(100, &err);
   QCOMPARE(err.code, QString("history_io"));
   QVERIFY(recentOps.isEmpty());

   err = {};
   const auto sinceOps = store.operationsSince("2026-12-01T00:00:00.000Z", {"completed"}, 100, &err);
   QCOMPARE(err.code, QString("history_io"));
   QVERIFY(sinceOps.isEmpty());

   err = {};
   const auto counts = store.counts({}, {}, &err);
   QVERIFY2(!err, qPrintable(err.code + ": " + err.message));
   QCOMPARE(counts["total"].toInteger(), qint64(120));
   HistoryQuery allQ;
   allQ.limit = 200;
   const auto allPage = store.list(allQ);
   QVERIFY2(!allPage.error, qPrintable(allPage.error.code + ": " + allPage.error.message));
   QCOMPARE(allPage.total, qint64(120));
   QCOMPARE(allPage.records.size(), qsizetype(120));

   // Saving a brand-new capture/operation still succeeds while recent() still reports history_io.
   Operation newOp;
   newOp.id = "op-dmg-new";
   newOp.created = "2026-12-30T00:00:00.000Z";
   newOp.restore(OperationState::Completed);
   newOp.settings = settings;
   newOp.destination.profileId = "prof-1";
   OperationItem newItem;
   newItem.artifact.id = "it-dmg-new";
   newItem.artifact.name = "fresh.png";
   newItem.artifact.mime = "image/png";
   newItem.artifact.category = "images";
   newItem.uploadStatus = "uploaded";
   newOp.items = {newItem};
   QVERIFY2(!store.saveOperation(newOp), "Saving a new operation should still succeed");

   err = {};
   QCOMPARE(store.counts({}, {}, &err)["total"].toInteger(), qint64(121));
   QVERIFY(!err);
   HistoryQuery topQ;
   topQ.limit = 1;
   const auto topPage = store.list(topQ);
   QVERIFY(!topPage.error);
   QCOMPARE(topPage.records.size(), qsizetype(1));
   QCOMPARE(topPage.records[0].toObject()["id"].toString(), QString("it-dmg-new"));

   err = {};
   QVERIFY(store.recent(100, &err).isEmpty());
   QCOMPARE(err.code, QString("history_io"));
  }

  // (b) Damaged history leaf page (row it-dmg-0055 on page 3):
  // only the page touching that leaf fails with history_io; earlier/other pages and counts() still work.
  const auto histDamaged = d.filePath("hist-damaged.sqlite");
  QVERIFY(QFile::copy(seedPath, histDamaged));
  QVERIFY(corruptTableLeafContaining(histDamaged, "\"itemId\":\"it-dmg-0055\"", "cand-0055-",
                                     {"it-dmg-0119", "it-dmg-0070", "it-dmg-0044"}));
  {
   HistoryStore store(histDamaged);
   QVERIFY2(!store.error(), qPrintable(store.error().code + ": " + store.error().message));
   Error err;
   const auto counts = store.counts({}, {}, &err);
   QVERIFY2(!err, qPrintable(err.code + ": " + err.message));
   QCOMPARE(counts["total"].toInteger(), qint64(120));

   HistoryQuery q1; q1.limit = 25; q1.offset = 0;
   const auto page1 = store.list(q1);
   QVERIFY2(!page1.error, qPrintable(page1.error.code + ": " + page1.error.message));
   QCOMPARE(page1.records.size(), qsizetype(25));

   HistoryQuery q1NoCancel = q1; q1NoCancel.includeCancelled = false;
   const auto page1NoCancel = store.list(q1NoCancel);
   QVERIFY2(!page1NoCancel.error, qPrintable(page1NoCancel.error.code + ": " + page1NoCancel.error.message));
   QCOMPARE(page1NoCancel.records.size(), qsizetype(25));

   HistoryQuery q3; q3.limit = 25; q3.offset = 50;
   const auto page3 = store.list(q3);
   QCOMPARE(page3.error.code, QString("history_io"));
   QVERIFY(page3.records.isEmpty());

   HistoryQuery q3NoCancel = q3; q3NoCancel.includeCancelled = false;
   const auto page3NoCancel = store.list(q3NoCancel);
   QCOMPARE(page3NoCancel.error.code, QString("history_io"));
   QVERIFY(page3NoCancel.records.isEmpty());

   HistoryQuery q4; q4.limit = 25; q4.offset = 75;
   const auto page4 = store.list(q4);
   QVERIFY2(!page4.error, qPrintable(page4.error.code + ": " + page4.error.message));
   QCOMPARE(page4.records.size(), qsizetype(25));
  }

  // (c) Damaged operations leaf page on the second journaled operation:
  // journaledOperations() reports history_io instead of quietly returning only the first op.
  const auto journalDamaged = d.filePath("journal-damaged.sqlite");
  {
   HistoryStore init(journalDamaged);
   QVERIFY(!init.error());
   auto makeOp = [&](const QString& id, const QString& uploadId) {
    Operation op;
    op.id = id;
    op.created = "2026-12-20T00:00:00.000Z";
    op.restore(OperationState::Completed);
    op.settings = settings;
    op.destination.profileId = "prof-1";
    OperationItem item;
    item.artifact.id = "it-" + id;
    item.artifact.name = id + ".png";
    item.artifact.mime = "image/png";
    item.artifact.category = "images";
    item.uploadStatus = uploadId.isEmpty() ? "uploaded" : "failed";
    if (!uploadId.isEmpty()) item.uploadJournal = QJsonObject{{"uploadId", uploadId}};
    op.items = {item};
    QVERIFY(!init.saveOperation(op));
   };
   makeOp("op-j-000", "mpu-0");
   for (int i = 0; i < 25; ++i) makeOp(QString("op-fill-%1").arg(i, 2, 10, QChar('0')), {});
   makeOp("op-j-001", "mpu-1");
  }
  QVERIFY(corruptTableLeafContaining(journalDamaged, "op-j-001", "\"clipboardRevision\"", {"op-j-000"}));
  {
   HistoryStore store(journalDamaged);
   QVERIFY2(!store.error(), qPrintable(store.error().code + ": " + store.error().message));
   Error err;
   const auto ids = store.journaledOperations(&err);
   QCOMPARE(err.code, QString("history_io"));
   QVERIFY(ids.isEmpty());
  }
 }

 // #4221: verify HistoryStore::initialize() leaves 0 query indexes (no startup block),
 // ensureQueryIndexes() creates all 8 additive query indexes (zero new operations indexes,
 // zero new tables/triggers, user_version=7, DELETE journal mode), repeat calls are O(1)
 // via the verified-ready cache, and EXPLAIN QUERY PLAN uses all 8 indexes cleanly.
 void queryIndexesExistAndAreUsedByQueryPlans() {
  QTemporaryDir d;
  const auto path = d.filePath("history.sqlite");
  {
   HistoryStore store(path);
   QVERIFY(!store.error());
   // Construction/initialize() must NOT create optional query indexes synchronously.
   QCOMPARE(countQueryIndexes(path, QStringLiteral("init-no-indexes")), 0);
   Error err;
   QVERIFY(store.ensureQueryIndexes(&err));
   QVERIFY2(!err, qPrintable(err.code + ": " + err.message));
   QCOMPARE(countQueryIndexes(path, QStringLiteral("after-ensure")), kQueryIndexNames.size());
  }
  QVERIFY(!QFile::exists(path + "-wal"));
  QVERIFY(!QFile::exists(path + "-shm"));

  // Verified-ready cache makes repeat ensureQueryIndexes() calls O(1) with zero sqlite_master
  // queries: externally dropping one index is not noticed until the test cache is cleared.
  {
   const QString dropConn = QStringLiteral("verified-cache-drop");
   {
    auto db = QSqlDatabase::addDatabase("QSQLITE", dropConn);
    db.setDatabaseName(path);
    QVERIFY(db.open());
    QSqlQuery q(db);
    QVERIFY(q.exec("DROP INDEX history_mime_pages"));
    db.close();
   }
   QSqlDatabase::removeDatabase(dropConn);
   HistoryStore cached(path);
   QVERIFY(!cached.error());
   Error err;
   QVERIFY(cached.ensureQueryIndexes(&err));
   QVERIFY(!err);
   QCOMPARE(countQueryIndexes(path, QStringLiteral("verified-cache-hit")), kQueryIndexNames.size() - 1);
   HistoryStore::clearQueryIndexCacheForTesting(path);
   QVERIFY(cached.ensureQueryIndexes(&err));
   QVERIFY(!err);
   QCOMPARE(countQueryIndexes(path, QStringLiteral("verified-cache-rebuilt")), kQueryIndexNames.size());
  }

  const QString conn = QStringLiteral("query-plan-check");
  {
   auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
   db.setDatabaseName(path);
   QVERIFY(db.open());
   QSqlQuery q(db);

   QVERIFY(q.exec("PRAGMA user_version") && q.next());
   QCOMPARE(q.value(0).toInt(), 7);
   q.finish();

   QVERIFY(q.exec("PRAGMA journal_mode") && q.next());
   QCOMPARE(q.value(0).toString().toLower(), QString("delete"));
   q.finish();

   // Strictly zero new tables and zero triggers (100% downgrade-safe).
   QStringList tables;
   QVERIFY(q.exec("SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%' ORDER BY name"));
   while (q.next()) tables.append(q.value(0).toString());
   q.finish();
   QCOMPARE(tables, QStringList({
    QStringLiteral("cleared_history"),
    QStringLiteral("deletion_targets"),
    QStringLiteral("deletions"),
    QStringLiteral("error_log"),
    QStringLiteral("history"),
    QStringLiteral("item_state"),
    QStringLiteral("operations"),
    QStringLiteral("sharing_operations"),
   }));

   QVERIFY(q.exec("SELECT COUNT(*) FROM sqlite_master WHERE type='trigger'") && q.next());
   QCOMPARE(q.value(0).toInt(), 0);
   q.finish();

   // Strictly zero new query indexes on operations (only schema-7 operations_created
   // and the 3 startup partial indexes from ensureStartupIndexes()).
   QStringList opsIndexes;
   QVERIFY(q.exec("SELECT name FROM sqlite_master WHERE type='index' AND tbl_name='operations' AND name NOT LIKE 'sqlite_%' ORDER BY name"));
   while (q.next()) opsIndexes.append(q.value(0).toString());
   q.finish();
   QCOMPARE(opsIndexes, QStringList({
    QStringLiteral("operations_created"),
    QStringLiteral("operations_recovery"),
    QStringLiteral("operations_unsafe_key_candidates"),
    QStringLiteral("operations_upload_journal"),
   }));

   for (const auto& name : kQueryIndexNames) {
    q.prepare("SELECT sql FROM sqlite_master WHERE type='index' AND name=?");
    q.addBindValue(name);
    QVERIFY2(q.exec() && q.next(), qPrintable("Missing query index: " + name));
    q.finish();
   }

   auto assertPlanUses = [&](const QString& label, const QString& sql, const QStringList& expectedIndexes, bool forbidTempOrder = true) {
    QVERIFY2(q.exec(QStringLiteral("EXPLAIN QUERY PLAN ") + sql), qPrintable(label + ": " + q.lastError().text()));
    QStringList details;
    while (q.next()) details.append(q.value(3).toString());
    q.finish();
    const QString joined = details.join(QLatin1String(" | "));
    for (const auto& idx : expectedIndexes) {
     QVERIFY2(joined.contains(QStringLiteral("USING INDEX ") + idx)
               || joined.contains(QStringLiteral("USING COVERING INDEX ") + idx),
              qPrintable(label + " did not use " + idx + ": " + joined));
    }
    for (const auto& step : details) {
     if (step.startsWith(QLatin1String("SCAN "))) {
      QVERIFY2(step.contains(QLatin1String("USING INDEX ")) || step.contains(QLatin1String("USING COVERING INDEX ")),
               qPrintable(label + " performed bare table SCAN: " + joined));
     }
    }
    if (forbidTempOrder) {
     QVERIFY2(!joined.contains(QLatin1String("USE TEMP B-TREE FOR ORDER BY")),
              qPrintable(label + " used temp B-tree for ORDER BY: " + joined));
    }
   };

   assertPlanUses("forget.checkShare",
    "SELECT 1 FROM item_state WHERE id='it-1' AND json_extract(data,'$.shareStatus') IN ('pending','unknown')",
    {"sqlite_autoindex_item_state_1"});
   assertPlanUses("forget.findRow",
    "SELECT 1 FROM history WHERE id='it-1' "
    "AND NOT EXISTS (SELECT 1 FROM deletion_targets WHERE history_id=history.id AND active=1) "
    "AND NOT EXISTS (SELECT 1 FROM item_state WHERE item_state.id=history.id AND json_extract(item_state.data,'$.shareStatus') IN ('pending','unknown'))",
    {"deletion_targets_active_history", "sqlite_autoindex_item_state_1"});
   assertPlanUses("list.category",
    "SELECT data FROM history WHERE 1=1 AND category='images' AND upload_status<>'cancelled' ORDER BY created DESC,id LIMIT 50 OFFSET 0",
    {"history_cat_created"});
   assertPlanUses("counts.category",
    "SELECT count(*) FROM history WHERE 1=1 AND category='images' AND upload_status<>'cancelled'",
    {"history_cat_created"});
   assertPlanUses("counts.categoryDay",
    "SELECT count(*) FROM history WHERE 1=1 AND category='images' AND upload_status<>'cancelled' "
    "AND created>='2026-12-01T06:00:00.000Z' AND created<='2026-12-02T05:59:59.999Z'",
    {"history_cat_created"});
   assertPlanUses("list.profile",
    "SELECT data FROM history WHERE 1=1 AND profile_id='prof-1' AND upload_status<>'cancelled' ORDER BY created DESC,id LIMIT 50 OFFSET 0",
    {"history_profile_created"});
   assertPlanUses("counts.profile",
    "SELECT count(*) FROM history WHERE 1=1 AND profile_id='prof-1' AND upload_status<>'cancelled'",
    {"history_profile_created"});
   assertPlanUses("counts.profileDay",
    "SELECT count(*) FROM history WHERE 1=1 AND profile_id='prof-1' AND upload_status<>'cancelled' "
    "AND created>='2026-12-01T06:00:00.000Z' AND created<='2026-12-02T05:59:59.999Z'",
    {"history_profile_created"});
   assertPlanUses("list.remoteAvailable",
    "SELECT data FROM history WHERE 1=1 AND upload_status<>'cancelled' "
    "AND ((upload_status='uploaded' OR category='links') AND remote_status IN ('present','not_requested')) IS TRUE "
    "ORDER BY created DESC,id LIMIT 50 OFFSET 0",
    {"history_remote_available"});
   assertPlanUses("counts.remoteAvailable",
    "SELECT count(*) FROM history WHERE 1=1 AND upload_status<>'cancelled' "
    "AND ((upload_status='uploaded' OR category='links') AND remote_status IN ('present','not_requested')) IS TRUE",
    {"history_remote_available"});
   assertPlanUses("counts.remoteAvailableDay",
    "SELECT count(*) FROM history WHERE 1=1 AND upload_status<>'cancelled' "
    "AND ((upload_status='uploaded' OR category='links') AND remote_status IN ('present','not_requested')) IS TRUE "
    "AND created>='2026-12-01T06:00:00.000Z' AND created<='2026-12-02T05:59:59.999Z'",
    {"history_remote_available"});
   assertPlanUses("list.remoteAttention",
    "SELECT data FROM history WHERE 1=1 AND upload_status<>'cancelled' "
    "AND (remote_status NOT IN ('present','not_requested','removed','already_missing')) IS TRUE ORDER BY created DESC,id LIMIT 50 OFFSET 0",
    {"history_remote_attention"});
   assertPlanUses("counts.remoteAttention",
    "SELECT count(*) FROM history WHERE 1=1 AND (remote_status NOT IN ('present','not_requested','removed','already_missing')) IS TRUE",
    {"history_remote_attention"});
   assertPlanUses("list.textOther",
    "SELECT data FROM history WHERE 1=1 AND (category IN ('text','other')) IS TRUE AND upload_status<>'cancelled' ORDER BY created DESC,id LIMIT 50 OFFSET 0",
    {"history_text_other"});
   assertPlanUses("counts.textOther",
    "SELECT count(*) FROM history WHERE 1=1 AND (category IN ('text','other')) IS TRUE AND upload_status<>'cancelled'",
    {"history_text_other"});
   assertPlanUses("list.mimePages",
    "SELECT data FROM history WHERE 1=1 AND (mime='application/vnd.putgd.page') IS TRUE ORDER BY created DESC,id LIMIT 200 OFFSET 0",
    {"history_mime_pages"});
   assertPlanUses("counts.mimePages",
    "SELECT count(*) FROM history WHERE 1=1 AND (mime='application/vnd.putgd.page') IS TRUE",
    {"history_mime_pages"});
   assertPlanUses("counts.mimePagesDay",
    "SELECT count(*) FROM history WHERE 1=1 AND (mime='application/vnd.putgd.page') IS TRUE "
    "AND created>='2026-12-01T06:00:00.000Z' AND created<='2026-12-02T05:59:59.999Z'",
    {"history_mime_pages"});
   assertPlanUses("pagesHolding",
    "SELECT data FROM history WHERE (mime='application/vnd.putgd.page') IS TRUE ORDER BY created DESC,id",
    {"history_mime_pages"});
   assertPlanUses("alreadyShortened",
    "SELECT 1 FROM history WHERE json_extract(data,'$.shortening.url') IS NOT NULL "
    "AND json_extract(data,'$.shortening.url')='https://shrt.example.invalid/abc' "
    "AND json_extract(data,'$.shortening.service')='shlink' LIMIT 1",
    {"history_shortening_url"});
   assertPlanUses("list.keyset",
    "SELECT data FROM history WHERE 1=1 AND created<='2026-12-20T00:00:00.000Z' "
    "AND (created<'2026-12-20T00:00:00.000Z' OR id>'it-1') ORDER BY created DESC,id LIMIT 50 OFFSET 0",
    {"history_created"});
   assertPlanUses("counts.dayAll",
    "SELECT count(*) FROM history WHERE created>='2026-12-01T06:00:00.000Z' AND created<='2026-12-02T05:59:59.999Z'",
    {"history_created"});
   assertPlanUses("counts.dayCancelled",
    "SELECT count(*) FROM history WHERE upload_status='cancelled' "
    "AND created>='2026-12-01T06:00:00.000Z' AND created<='2026-12-02T05:59:59.999Z'",
    {"history_upload"});
   db.close();
  }
  QSqlDatabase::removeDatabase(conn);
 }

 // #4221: verify exact parity of all queries (filters, remoteStatus, keyset tie-breaking,
 // albums/pagesHolding, counts across UTC + local timezones + search, alreadyShortened, previewIds,
 // lastUpload, recent, operationsSince, batched operations(), forget, expireBefore, clear) BOTH
 // before ensureQueryIndexes() (0 query indexes) AND after ensureQueryIndexes() (all 8 indexes).
 void queryIndexesMatchBaselineBehaviorAcrossFiltersAlbumsForgetCountsAndBatching() {
  auto runScenario = [&](bool buildIndexes) {
   QTemporaryDir d;
   const auto path = d.filePath("history.sqlite");
   const auto settings = Settings::fromValidated(Settings::defaults());
   const QString sameTs = QStringLiteral("2026-12-20T12:00:00.000Z");

   {
    HistoryStore store(path);
    QVERIFY(!store.error());
    auto saveSingle = [&](const QString& opId, const QString& id, const QString& created,
                          const QString& name, const QString& cat, const QString& mime,
                          const QString& profile, const QString& status, const QString& remote,
                          OperationState opState = OperationState::Completed) {
     Operation op; op.id = opId; op.created = created; op.restore(opState);
     op.settings = settings; op.destination.profileId = profile;
     OperationItem item; item.artifact.id = id; item.artifact.name = name; item.artifact.category = cat;
     item.artifact.mime = mime; item.uploadStatus = status; item.remoteStatus = remote;
     item.receipt.directUrl = QStringLiteral("https://cdn.example.invalid/") + id;
     op.items = {item};
     QVERIFY2(!store.saveOperation(op), qPrintable(store.error().message));
    };

    // Identical timestamp rows for keyset tie-break on id ASC (id-a before id-b).
    saveSingle("op-a", "id-a", sameTs, "AlphaShot.png", "images", "image/png", "prof-1", "uploaded", "present");
    saveSingle("op-b", "id-b", sameTs, "BetaShot.png", "images", "image/png", "prof-2", "uploaded", "removed");
    saveSingle("op-c", "id-c", "2026-12-21T03:30:00.000Z", "clip.mp4", "videos", "video/mp4", "prof-1", "failed", "not_requested", OperationState::Failed);
    saveSingle("op-d", "id-d", "2026-12-21T15:00:00.000Z", "notes.txt", "text", "text/plain", "prof-1", "cancelled", "not_requested", OperationState::Cancelled);
    saveSingle("op-e", "id-e", "2026-12-22T09:00:00.000Z", "archive.zip", "other", "application/zip", "prof-2", "unknown", "changed", OperationState::Partial);
    saveSingle("op-f", "id-f", "2026-12-22T10:00:00.000Z", "held-share.png", "images", "image/png", "prof-1", "uploaded", "present");
    saveSingle("op-g", "id-g", "2026-12-22T11:00:00.000Z", "held-del.png", "images", "image/png", "prof-1", "uploaded", "present");
    saveSingle("op-h", "id-h", "2026-12-22T12:00:00.000Z", "releasable-del.png", "images", "image/png", "prof-1", "uploaded", "present");

    // Finished itemless op (eligible for clear()) and active op (must be skipped by lastUpload and clear()).
    Operation itemless; itemless.id = "op-itemless-done"; itemless.created = "2026-12-19T00:00:00.000Z";
    itemless.restore(OperationState::Failed); itemless.settings = settings; itemless.destination.profileId = "prof-1";
    QVERIFY(!store.saveOperation(itemless));
    Operation activeOp; activeOp.id = "op-active"; activeOp.created = "2026-12-29T00:00:00.000Z";
    activeOp.restore(OperationState::Running); activeOp.settings = settings; activeOp.destination.profileId = "prof-1";
    QVERIFY(!store.saveOperation(activeOp));

    // Pending share on id-f (retains id-f during forget/expireBefore/clear).
    StorageReceipt rF; rF.destination = {"s3", "prof-1", "r1", {}, {}}; rF.directUrl = "https://cdn.example.invalid/id-f";
    rF.objectReference = {{"key", "id-f"}}; rF.publicationId = "pub-f"; rF.concurrencyToken = "tok-f";
    QVERIFY(!store.saveSharing(QJsonObject{{"id", "sh-f"}, {"historyId", "id-f"}, {"action", "create"}, {"state", "running"}, {"status", "pending"}, {"receipt", rF.toJson()}}));

    // Active deletion holding id-g (has phase checkpoint -> not releasable) and settled deletion on id-h (releasable).
    QJsonObject activeDel{{"id", "del-g"}, {"state", "interrupted"}, {"items", QJsonArray{QJsonObject{{"historyId", "id-g"}, {"status", "unknown"}, {"progress", QJsonObject{{"phase", "sent"}}}}}}};
    QVERIFY(!store.saveDeletion(activeDel));
    QJsonObject settledDel{{"id", "del-h"}, {"state", "failed"}, {"items", QJsonArray{QJsonObject{{"historyId", "id-h"}, {"status", "failed"}, {"progress", QJsonObject{{"schemaVersion", 1}}}}}}};
    QVERIFY(!store.saveDeletion(settledDel));

    // Two albums: page-1 holds id-a and id-b; page-2 holds id-e (and later we insert a \u-escaped album via raw SQL).
    Operation pageOp1; pageOp1.id = "op-page-1"; pageOp1.created = "2026-12-23T10:00:00.000Z";
    pageOp1.restore(OperationState::Completed); pageOp1.settings = settings; pageOp1.destination.profileId = "prof-1";
    OperationItem page1; page1.artifact.id = "page-1"; page1.artifact.name = QStringLiteral("Page \u00b7 2 items");
    page1.artifact.mime = QStringLiteral("application/vnd.putgd.page"); page1.artifact.category = "other";
    page1.uploadStatus = "uploaded"; page1.remoteStatus = "present";
    page1.page = QJsonObject{
     {"manifest", QJsonObject{{"v", 1}, {"title", ""}, {"items", QJsonArray{}}}},
     {"items", QJsonArray{QJsonObject{{"historyId", "id-a"}}, QJsonObject{{"historyId", "id-b"}}}},
     {"built", true}
    };
    pageOp1.items = {page1};
    QVERIFY(!store.saveOperation(pageOp1));

    // Shortened link for alreadyShortened() and category='links' / remoteStatus='available'.
    QJsonObject linkRec{
     {"id", "link-1"}, {"kind", "shortenedLink"}, {"created", "2026-12-24T11:00:00.000Z"},
     {"name", "https://shrt.example.invalid/abc"}, {"category", "links"}, {"mime", "text/uri-list"},
     {"originalUrl", "https://docs.example.invalid/roadmap"},
     {"shortening", QJsonObject{{"id", "s1"}, {"service", "shlink"}, {"baseUrl", "https://shrt.example.invalid"},
                                {"url", "https://shrt.example.invalid/abc"}, {"label", "TeamShort"}}},
     {"remoteStatus", "present"}
    };
    QVERIFY(!store.saveShortenedLink(linkRec));
   }

   // Raw SQL album with \u-escaped historyId ("id-e" -> "\u0069d-e") to verify pagesHolding has zero false negatives.
   {
    const QString conn = QStringLiteral("esc-page-%1").arg(buildIndexes ? 1 : 0);
    {
     auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
     db.setDatabaseName(path);
     QVERIFY(db.open());
     QSqlQuery q(db);
     const QByteArray escJson =
      "{\"id\":\"page-esc\",\"operationId\":\"op-page-esc\",\"itemId\":\"page-esc\","
      "\"created\":\"2026-12-24T12:00:00.000Z\",\"name\":\"Escaped Album\","
      "\"mime\":\"application/vnd.putgd.page\",\"category\":\"other\",\"uploadStatus\":\"uploaded\","
      "\"remoteStatus\":\"present\",\"page\":{\"manifest\":{\"v\":1,\"title\":\"Escaped Album\",\"items\":[]},"
      "\"items\":[{\"historyId\":\"\\u0069d-e\"}],\"built\":true}}";
     q.prepare("INSERT INTO history(id,operation_id,item_id,created,name,mime,category,profile_id,upload_status,local_status,remote_status,data,publication_identity) "
               "VALUES('page-esc','op-page-esc','page-esc','2026-12-24T12:00:00.000Z','Escaped Album','application/vnd.putgd.page','other','prof-1','uploaded','disabled','present',?,'')");
     q.addBindValue(escJson);
     QVERIFY(q.exec());
     db.close();
    }
    QSqlDatabase::removeDatabase(conn);
   }

   HistoryStore store(path);
   QVERIFY2(!store.error(), qPrintable(store.error().code + ": " + store.error().message));
   if (buildIndexes) {
    Error idxErr;
    QVERIFY(store.ensureQueryIndexes(&idxErr));
    QVERIFY2(!idxErr, qPrintable(idxErr.code + ": " + idxErr.message));
    QCOMPARE(countQueryIndexes(path, QStringLiteral("parity-chk-all")), kQueryIndexNames.size());
   } else {
    QCOMPARE(countQueryIndexes(path, QStringLiteral("parity-chk-0")), 0);
   }

   {

    auto idsOf = [&](const HistoryQuery& q) {
     const auto p = store.list(q);
     QStringList out;
     for (const auto& v : p.records) out.append(v.toObject()["id"].toString());
     return std::pair{p.total, out};
    };

    // Filters: category, text+other, profileId, failed+unknown, remoteStatus groups, mime=page, offset>=total.
    HistoryQuery qCat; qCat.category = "images"; qCat.includeCancelled = false;
    QCOMPARE(idsOf(qCat).first, qint64(5));
    HistoryQuery qTextOther; qTextOther.category = "text+other"; qTextOther.includeCancelled = false;
    QCOMPARE(idsOf(qTextOther).second, QStringList({"page-esc", "page-1", "id-e"}));
    HistoryQuery qProf; qProf.profileId = "prof-2"; qProf.includeCancelled = false;
    QCOMPARE(idsOf(qProf).second, QStringList({"id-e", "id-b"}));
    HistoryQuery qFailed; qFailed.uploadStatus = "failed+unknown"; qFailed.includeCancelled = false;
    QCOMPARE(idsOf(qFailed).second, QStringList({"id-e", "id-c"}));
    HistoryQuery qAvail; qAvail.remoteStatus = "available"; qAvail.includeCancelled = false;
    QCOMPARE(idsOf(qAvail).second, QStringList({"page-esc", "link-1", "page-1", "id-f", "id-a"}));
    HistoryQuery qDel; qDel.remoteStatus = "deleted"; qDel.includeCancelled = false;
    QCOMPARE(idsOf(qDel).second, QStringList({"id-b"}));
    HistoryQuery qAttn; qAttn.remoteStatus = "needs_attention"; qAttn.includeCancelled = false;
    QCOMPARE(idsOf(qAttn).second, QStringList({"id-h", "id-g", "id-e"}));
    HistoryQuery qPages; qPages.mime = QStringLiteral("application/vnd.putgd.page");
    QCOMPARE(idsOf(qPages).second, QStringList({"page-esc", "page-1"}));
    HistoryQuery qPastEnd; qPastEnd.offset = 100; qPastEnd.includeCancelled = false;
    const auto pastPage = store.list(qPastEnd);
    QVERIFY(!pastPage.error);
    QCOMPARE(pastPage.total, qint64(10));
    QVERIFY(pastPage.records.isEmpty());

    // Keyset pagination tie-break on identical created timestamp (id-a before id-b).
    HistoryQuery ks; ks.limit = 1; ks.category = "images"; ks.includeCancelled = false;
    ks.to = sameTs;
    const auto p1 = store.list(ks);
    QCOMPARE(p1.total, qint64(2));
    QCOMPARE(p1.records[0].toObject()["id"].toString(), QString("id-a"));
    ks.afterCreated = p1.records[0].toObject()["created"].toString();
    ks.afterId = p1.records[0].toObject()["id"].toString();
    const auto p2 = store.list(ks);
    QCOMPARE(p2.records.size(), 1);
    QCOMPARE(p2.records[0].toObject()["id"].toString(), QString("id-b"));

    // pagesHolding(): single ID, multi-ID deduplication, \u-escaped JSON, and >16 IDs (full-parse path).
    Error err;
    QCOMPARE(store.pagesHolding({"id-a"}, &err).size(), 1); QVERIFY(!err);
    QCOMPARE(store.pagesHolding({"id-a", "id-b"}, &err).size(), 1); QVERIFY(!err);
    QCOMPARE(store.pagesHolding({"id-e"}, &err).size(), 1); QVERIFY(!err);
    QCOMPARE(store.pagesHolding({"id-e"}, &err)[0].toObject()["id"].toString(), QString("page-esc"));
    QStringList manyIds;
    for (int i = 0; i < 20; ++i) manyIds.append(QStringLiteral("missing-%1").arg(i));
    manyIds.append(QStringLiteral("id-a"));
    manyIds.append(QStringLiteral("id-e"));
    const auto manyPages = store.pagesHolding(manyIds, &err);
    QVERIFY(!err);
    QCOMPARE(manyPages.size(), 2);
    QCOMPARE(manyPages[0].toObject()["id"].toString(), QString("page-esc"));
    QCOMPARE(manyPages[1].toObject()["id"].toString(), QString("page-1"));

    // alreadyShortened(): hit and miss.
    QJsonObject shortDef{{"id", "s1"}, {"service", "shlink"}, {"baseUrl", "https://shrt.example.invalid"}};
    QVERIFY(store.alreadyShortened("https://shrt.example.invalid/abc", shortDef, err)); QVERIFY(!err);
    QVERIFY(!store.alreadyShortened("https://shrt.example.invalid/nope", shortDef, err)); QVERIFY(!err);

    // lastUpload(): ignores running/cancelled ops, returns newest finished upload per profile.
    const auto lastP1 = store.lastUpload("prof-1", &err);
    QVERIFY(!err && lastP1.has_value());
    QCOMPARE(lastP1->id, QString("op-page-1"));
    const auto lastP2 = store.lastUpload("prof-2", &err);
    QVERIFY(!err && lastP2.has_value());
    QCOMPARE(lastP2->id, QString("op-e"));
    QVERIFY(!store.lastUpload("prof-missing", &err).has_value()); QVERIFY(!err);

    // recent() and operationsSince(): exact newest-first ordering.
    const auto rec = store.recent(3, &err);
    QVERIFY(!err);
    QCOMPARE(rec.size(), 3);
    QCOMPARE(rec[0].toObject()["id"].toString(), QString("op-active"));
    QCOMPARE(rec[1].toObject()["id"].toString(), QString("op-page-1"));
    QCOMPARE(rec[2].toObject()["id"].toString(), QString("op-h"));
    const auto since = store.operationsSince("2026-12-22T00:00:00.000Z", {"completed", "partial"}, 10, &err);
    QVERIFY(!err);
    QCOMPARE(since.size(), 5);
    QCOMPARE(since[0].id, QString("op-page-1"));

    // Batched operations(): duplicates, missing IDs, includeSettings=false vs true, remote hydration.
    const auto light = store.operations({"op-a", "op-a", "op-f", "op-missing"}, &err, false);
    QVERIFY(!err);
    QCOMPARE(light.size(), 2);
    QVERIFY(light.value("op-a").settings.document.isEmpty());
    QCOMPARE(light.value("op-f").items[0].shareStatus, QString("pending"));
    const auto full = store.operations({"op-a"}, &err, true);
    QVERIFY(!err);
    QVERIFY(!full.value("op-a").settings.document.isEmpty());

    // previewIds(): images+videos and imagesOnly.
    QCOMPARE(store.previewIds("", err, false), QStringList({"id-a", "id-b", "id-c", "id-f", "id-g", "id-h"})); QVERIFY(!err);
    QCOMPARE(store.previewIds("", err, true), QStringList({"id-a", "id-b", "id-f", "id-g", "id-h"})); QVERIFY(!err);

    // counts(): UTC days (unfiltered + category + failed+unknown), non-UTC US Central (-06:00) days,
    // and filtered single-pass counts (profileId / remoteStatus / search).
    HistoryQuery activeQ; activeQ.includeCancelled = false;
    const QList<std::pair<QString, QString>> utcDays{
     {"2026-12-20T00:00:00.000Z", "2026-12-20T23:59:59.999Z"},
     {"2026-12-21T00:00:00.000Z", "2026-12-21T23:59:59.999Z"}, // id-c only (id-d is cancelled!)
     {"2026-12-22T00:00:00.000Z", "2026-12-22T23:59:59.999Z"}, // id-e, id-f, id-g, id-h
     {"2026-12-23T00:00:00.000Z", "2026-12-23T23:59:59.999Z"}, // page-1
     {"2026-12-24T00:00:00.000Z", "2026-12-24T23:59:59.999Z"}, // link-1, page-esc
    };
    const auto utcRes = store.counts(activeQ, utcDays, &err);
    QVERIFY(!err);
    QCOMPARE(utcRes["total"].toInt(), 10);
    QCOMPARE(utcRes["categories"].toObject()["all"].toInt(), 10);
    QCOMPARE(utcRes["categories"].toObject()["images"].toInt(), 5);
    QCOMPARE(utcRes["categories"].toObject()["videos"].toInt(), 1);
    QCOMPARE(utcRes["categories"].toObject()["text+other"].toInt(), 3);
    QCOMPARE(utcRes["categories"].toObject()["failed"].toInt(), 2);
    QCOMPARE(utcRes["categories"].toObject()["links"].toInt(), 1);
    QCOMPARE(utcRes["days"].toArray(), QJsonArray({2.0, 1.0, 4.0, 1.0, 2.0}));

    // Non-UTC US Central (-06:00) day boundaries: id-c (2026-12-21T03:30Z) falls into Dec 20 CST!
    const QList<std::pair<QString, QString>> cstDays{
     {"2026-12-20T06:00:00.000Z", "2026-12-21T05:59:59.999Z"}, // id-a, id-b, id-c
     {"2026-12-21T06:00:00.000Z", "2026-12-22T05:59:59.999Z"}, // 0 active (id-d is cancelled!)
     {"2026-12-22T06:00:00.000Z", "2026-12-23T05:59:59.999Z"}, // id-e, id-f, id-g, id-h
    };
    const auto cstRes = store.counts(activeQ, cstDays, &err);
    QVERIFY(!err);
    QCOMPARE(cstRes["days"].toArray(), QJsonArray({3.0, 0.0, 4.0}));

    // Include cancelled: id-d joins Dec 21 CST.
    HistoryQuery incCancel; incCancel.includeCancelled = true;
    const auto cstAll = store.counts(incCancel, cstDays, &err);
    QVERIFY(!err);
    QCOMPARE(cstAll["total"].toInt(), 11);
    QCOMPARE(cstAll["days"].toArray(), QJsonArray({3.0, 1.0, 4.0}));

    // Filtered sidebar tab (category=images) and non-sidebar filter (profileId=prof-2) counts.
    const auto imgCnt = store.counts(qCat, utcDays, &err);
    QVERIFY(!err);
    QCOMPARE(imgCnt["total"].toInt(), 5);
    QCOMPARE(imgCnt["days"].toArray(), QJsonArray({2.0, 0.0, 3.0, 0.0, 0.0}));

    const auto imgCstCnt = store.counts(qCat, cstDays, &err);
    QVERIFY(!err);
    QCOMPARE(imgCstCnt["total"].toInt(), 5);
    QCOMPARE(imgCstCnt["days"].toArray(), QJsonArray({2.0, 0.0, 3.0}));

    const auto failCnt = store.counts(qFailed, utcDays, &err);
    QVERIFY(!err);
    QCOMPARE(failCnt["total"].toInt(), 2);
    QCOMPARE(failCnt["days"].toArray(), QJsonArray({0.0, 1.0, 1.0, 0.0, 0.0}));

    const auto profCnt = store.counts(qProf, utcDays, &err);
    QVERIFY(!err);
    QCOMPARE(profCnt["total"].toInt(), 2);
    QCOMPARE(profCnt["days"].toArray(), QJsonArray({1.0, 0.0, 1.0, 0.0, 0.0}));

    const auto availCnt = store.counts(qAvail, utcDays, &err);
    QVERIFY(!err);
    QCOMPARE(availCnt["total"].toInt(), 5);
    QCOMPARE(availCnt["days"].toArray(), QJsonArray({1.0, 0.0, 1.0, 1.0, 2.0}));

    const auto availCstCnt = store.counts(qAvail, cstDays, &err);
    QVERIFY(!err);
    QCOMPARE(availCstCnt["total"].toInt(), 5);
    QCOMPARE(availCstCnt["days"].toArray(), QJsonArray({1.0, 0.0, 1.0}));

    // Search text + CST days (disjoint), plus unsorted/overlapping/inverted/null day ranges.
    HistoryQuery qSearch; qSearch.includeCancelled = false; qSearch.search = "Shot";
    const auto searchCst = store.counts(qSearch, cstDays, &err);
    QVERIFY(!err);
    QCOMPARE(searchCst["total"].toInt(), 2);
    QCOMPARE(searchCst["days"].toArray(), QJsonArray({2.0, 0.0, 0.0}));

    HistoryQuery qSearchAll; qSearchAll.includeCancelled = false; qSearchAll.search = ".png";
    const QList<std::pair<QString, QString>> mixedDays{
     {"2026-12-22T06:00:00.000Z", "2026-12-23T05:59:59.999Z"}, // id-f, id-g, id-h (3)
     {"2026-12-20T06:00:00.000Z", "2026-12-22T11:00:00.000Z"}, // overlapping: id-a, id-b, id-f, id-g (4)
     {"2026-12-23T00:00:00.000Z", "2026-12-20T00:00:00.000Z"}, // inverted -> 0
     {QString(), "2026-12-31T23:59:59.999Z"},                  // SQL NULL bound -> 0
    };
    const auto searchMixed = store.counts(qSearchAll, mixedDays, &err);
    QVERIFY(!err);
    QCOMPARE(searchMixed["total"].toInt(), 5);
    QCOMPARE(searchMixed["days"].toArray(), QJsonArray({3.0, 4.0, 0.0, 0.0}));
   }
   // Test write operations (forget, expireBefore, clear) and >200-op batched operations() on the indexed run.
   if (buildIndexes) {
    HistoryStore writeStore(path);
    QVERIFY(!writeStore.error());
    // forget() across 5 IDs in one batch: id-a (ok), id-f (held by pending share), id-g (held by active del),
    // id-h (settled del released -> ok), id-missing (ignored).
    int removed = 0; QStringList removedIds;
    QVERIFY(!writeStore.forget({"id-a", "id-f", "id-g", "id-h", "id-missing"}, {}, &removed, &removedIds));
    QCOMPARE(removed, 2);
    QCOMPARE(removedIds, QStringList({"id-a", "id-h"}));
    QVERIFY(writeStore.detail("id-a").isEmpty());
    QVERIFY(writeStore.detail("id-h").isEmpty());
    QVERIFY(!writeStore.detail("id-f").isEmpty());
    QVERIFY(!writeStore.detail("id-g").isEmpty());

    // expireBefore(): 0-match fast path, then expire id-b (Dec 20) while keeping id-f/id-g.
    QVERIFY(!writeStore.expireBefore("2020-01-01T00:00:00.000Z"));
    QVERIFY(!writeStore.detail("id-b").isEmpty());
    QVERIFY(!writeStore.expireBefore("2026-12-23T00:00:00.000Z"));
    QVERIFY(writeStore.detail("id-b").isEmpty());
    QVERIFY(!writeStore.detail("id-f").isEmpty());
    QVERIFY(!writeStore.detail("id-g").isEmpty());

    // clear(): removes finished itemless op (op-itemless-done), preserves active op (op-active) and retained rows.
    QVERIFY(!writeStore.clear({"op-active"}));
    Error err;
    QVERIFY(writeStore.operation("op-itemless-done", &err).id.isEmpty());
    QCOMPARE(err.code, QString("operation_not_found"));
    err = {};
    QCOMPARE(writeStore.operation("op-active", &err).id, QString("op-active"));
    QVERIFY(!err);
    QVERIFY(!writeStore.detail("id-f").isEmpty());
    QVERIFY(!writeStore.detail("id-g").isEmpty());

    // >200 batched operations() spans multiple 200-ID SQL batches cleanly.
    QStringList bulkOpIds;
    for (int i = 0; i < 205; ++i) {
     Operation op; op.id = QString("bulk-op-%1").arg(i, 3, 10, QChar('0'));
     op.created = "2026-12-25T00:00:00.000Z"; op.restore(OperationState::Completed);
     op.settings = settings; op.destination.profileId = "prof-1";
     OperationItem it; it.artifact.id = QString("bulk-it-%1").arg(i, 3, 10, QChar('0'));
     it.artifact.name = "b.png"; it.artifact.mime = "image/png"; it.artifact.category = "images";
     it.uploadStatus = "uploaded"; op.items = {it};
     QVERIFY(!writeStore.saveOperation(op));
     bulkOpIds.append(op.id);
    }
    const auto bulkFetched = writeStore.operations(bulkOpIds, &err, false);
    QVERIFY(!err);
    QCOMPARE(bulkFetched.size(), 205);
   }
  };
  runScenario(false);
  runScenario(true);
 }

 // #4221: Downgrade safety (user_version=7, raw SQL writes from older binaries), read-only legacy v7
 // fallback, and full-disk (ENOSPC / RLIMIT_FSIZE) rollback during ensureQueryIndexes().
 void queryIndexesDowngradeSafetyReadOnlyAndFullDiskFallback() {
  QTemporaryDir d;
  const auto roDir = d.filePath("ro");
  QVERIFY(QDir().mkpath(roDir));
  const auto path = roDir + "/history.sqlite";
  const auto settings = Settings::fromValidated(Settings::defaults());

  {
   HistoryStore init(path);
   QVERIFY(!init.error());
   for (int i = 0; i < 40; ++i) {
    Operation op; op.id = QString("dg-op-%1").arg(i, 2, 10, QChar('0'));
    op.created = QString("2026-12-20T00:%1:00.000Z").arg(i, 2, 10, QChar('0'));
    op.restore(OperationState::Completed); op.settings = settings; op.destination.profileId = "prof-1";
    OperationItem item; item.artifact.id = QString("dg-it-%1").arg(i, 2, 10, QChar('0'));
    item.artifact.name = QString("DowngradeShot-%1.png").arg(i);
    item.artifact.mime = "image/png"; item.artifact.category = "images"; item.uploadStatus = "uploaded";
    op.items = {item};
    QVERIFY(!init.saveOperation(op));
   }
   Error idxErr;
   QVERIFY(init.ensureQueryIndexes(&idxErr));
   QVERIFY(!idxErr);
  }

  // 1) Simulate a downgraded schema-7 binary performing raw positional INSERTs and UPDATEs.
  {
   const QString conn = QStringLiteral("dg-raw-v7");
   {
    auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
    db.setDatabaseName(path);
    QVERIFY(db.open());
    QSqlQuery q(db);
    QVERIFY(q.exec("PRAGMA user_version") && q.next());
    QCOMPARE(q.value(0).toInt(), 7);
    q.finish();

    Operation rawOp; rawOp.id = "dg-op-raw"; rawOp.created = "2026-12-25T00:00:00.000Z";
    rawOp.restore(OperationState::Completed); rawOp.settings = settings; rawOp.destination.profileId = "prof-raw";
    OperationItem rawItem; rawItem.artifact.id = "dg-it-raw"; rawItem.artifact.name = "FromOldBinary.png";
    rawItem.artifact.mime = "image/png"; rawItem.artifact.category = "images"; rawItem.uploadStatus = "uploaded";
    rawOp.items = {rawItem};
    q.prepare("INSERT INTO operations VALUES(?,?)");
    q.addBindValue(rawOp.id);
    q.addBindValue(QJsonDocument(rawOp.toJson()).toJson(QJsonDocument::Compact));
    QVERIFY(q.exec());

    const QJsonObject rawHist{{"id", "dg-it-raw"}, {"operationId", "dg-op-raw"}, {"itemId", "dg-it-raw"},
                              {"created", "2026-12-25T00:00:00.000Z"}, {"name", "FromOldBinary.png"},
                              {"mime", "image/png"}, {"category", "images"}, {"profileId", "prof-raw"},
                              {"uploadStatus", "uploaded"}, {"remoteStatus", "present"}};
    q.prepare("INSERT INTO history(id,operation_id,item_id,created,name,mime,category,profile_id,upload_status,local_status,remote_status,data,publication_identity) "
              "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)");
    for (const auto& v : QVariantList{QString("dg-it-raw"), QString("dg-op-raw"), QString("dg-it-raw"),
                                      QString("2026-12-25T00:00:00.000Z"), QString("FromOldBinary.png"),
                                      QString("image/png"), QString("images"), QString("prof-raw"),
                                      QString("uploaded"), QString("disabled"), QString("present"),
                                      QJsonDocument(rawHist).toJson(QJsonDocument::Compact), QString("")})
     q.addBindValue(v);
    QVERIFY(q.exec());
    db.close();
   }
   QSqlDatabase::removeDatabase(conn);

   HistoryStore reopened(path);
   QVERIFY(!reopened.error());
   Error err;
   HistoryQuery qProf; qProf.profileId = "prof-raw";
   QCOMPARE(reopened.list(qProf).total, qint64(1));
   const auto lu = reopened.lastUpload("prof-raw", &err);
   QVERIFY(!err && lu.has_value());
   QCOMPARE(lu->id, QString("dg-op-raw"));
   QCOMPARE(reopened.counts({}, {}, &err)["total"].toInt(), 41);
   QVERIFY(!err);
  }

  // Strip all 8 query indexes so the DB looks like an un-upgraded legacy schema-7 DB.
  QVERIFY(dropAllQueryIndexes(path, QStringLiteral("dg-strip")));
  HistoryStore::clearQueryIndexCacheForTesting(path);
  QCOMPARE(countQueryIndexes(path, QStringLiteral("dg-strip-chk")), 0);

  // 2) Full-disk (ENOSPC / RLIMIT_FSIZE) rollback during ensureQueryIndexes().
  {
   const auto cappedSize = static_cast<rlim_t>(QFileInfo(path).size());
   HistoryStore fullStore(path);
   QVERIFY2(!fullStore.error(), qPrintable(fullStore.error().code + ": " + fullStore.error().message));
   Error idxErr;
   {
    ScopedFileSizeLimit limit;
    QVERIFY(limit.engage(cappedSize));
    QVERIFY(fullStore.ensureQueryIndexes(&idxErr));
   }
   QVERIFY2(!idxErr, qPrintable(idxErr.code + ": " + idxErr.message));
   Error err;
   const auto page = fullStore.list({});
   QVERIFY(!page.error);
   QCOMPARE(page.total, qint64(41));
   QCOMPARE(fullStore.counts({}, {}, &err)["total"].toInt(), 41); QVERIFY(!err);
   QVERIFY(fullStore.lastUpload("prof-raw", &err).has_value()); QVERIFY(!err);
   QVERIFY(fullStore.pagesHolding({"dg-it-raw"}, &err).isEmpty()); QVERIFY(!err);

   // Oversized write still fails cleanly with history_io.
   Operation bigOp; bigOp.id = "enospc-big"; bigOp.created = "2026-12-29T00:00:00.000Z";
   bigOp.restore(OperationState::Completed); bigOp.settings = settings;
   OperationItem bigItem; bigItem.artifact.id = "enospc-big-it";
   bigItem.artifact.name = QString(64000, 'x') + ".png";
   bigItem.artifact.mime = "image/png"; bigItem.artifact.category = "images"; bigItem.uploadStatus = "uploaded";
   bigOp.items = {bigItem};
   Error saveErr;
   {
    ScopedFileSizeLimit limit;
    QVERIFY(limit.engage(cappedSize));
    saveErr = fullStore.saveOperation(bigOp);
   }
   QCOMPARE(saveErr.code, QString("history_io"));
  }
  QCOMPARE(countQueryIndexes(path, QStringLiteral("enospc-idx-chk")), 0);
  // Subsequent ensureQueryIndexes() on the same path does not retry the suppressed failed indexes.
  {
   HistoryStore afterFull(path);
   QVERIFY2(!afterFull.error(), qPrintable(afterFull.error().code + ": " + afterFull.error().message));
   Error err;
   QVERIFY(afterFull.ensureQueryIndexes(&err));
   QVERIFY(!err);
  }
  QCOMPARE(countQueryIndexes(path, QStringLiteral("enospc-no-retry-chk")), 0);
  {
   const QString chk = QStringLiteral("enospc-integrity");
   {
    auto db = QSqlDatabase::addDatabase("QSQLITE", chk);
    db.setDatabaseName(path);
    QVERIFY(db.open());
    QSqlQuery q(db);
    QVERIFY(q.exec("PRAGMA integrity_check") && q.next());
    QCOMPARE(q.value(0).toString(), QString("ok"));
    db.close();
   }
   QSqlDatabase::removeDatabase(chk);
  }

  // 3) Read-only filesystem legacy v7 fallback (skipped when running as root).
  if (geteuid() != 0) {
   HistoryStore::clearQueryIndexCacheForTesting(path);
   {
    QVERIFY(QFile::setPermissions(path, QFile::ReadOwner));
    QVERIFY(QFile::setPermissions(roDir, QFile::ReadOwner | QFile::ExeOwner));
    auto restorePerms = qScopeGuard([&] {
     QFile::setPermissions(roDir, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
     QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner);
    });
    {
     HistoryStore ro(path);
     QVERIFY2(!ro.error(), qPrintable(ro.error().code + ": " + ro.error().message));
     Error err;
     QVERIFY(ro.ensureQueryIndexes(&err));
     QVERIFY(!err);
     QCOMPARE(ro.list({}).total, qint64(41));
     QCOMPARE(ro.counts({}, {}, &err)["total"].toInt(), 41); QVERIFY(!err);
     QVERIFY(ro.lastUpload("prof-raw", &err).has_value()); QVERIFY(!err);
     QCOMPARE(ro.operations({"dg-op-raw"}, &err, false).size(), 1); QVERIFY(!err);
     QVERIFY(ro.pagesHolding({"dg-it-raw"}, &err).isEmpty()); QVERIFY(!err);
     Operation wop; wop.id = "ro-write"; wop.restore(OperationState::Completed); wop.settings = settings;
     QCOMPARE(ro.saveOperation(wop).code, QString("history_io"));
    }
    QCOMPARE(countQueryIndexes(path, QStringLiteral("ro-idx-chk")), 0);
   }
   // Read-only failure also suppresses retries on subsequent calls for the same path.
   {
    HistoryStore afterRo(path);
    QVERIFY2(!afterRo.error(), qPrintable(afterRo.error().code + ": " + afterRo.error().message));
    Error err;
    QVERIFY(afterRo.ensureQueryIndexes(&err));
    QVERIFY(!err);
   }
   QCOMPARE(countQueryIndexes(path, QStringLiteral("ro-no-retry-chk")), 0);
  }
 }

 // #4221: A persistent failure on one optional query index (e.g., malformed JSON in history.data
 // breaking history_shortening_url) must still create and keep all other independent indexes and
 // must not retry the failed index on subsequent ensureQueryIndexes() calls for the same path.
 void failedQueryIndexDoesNotDiscardSiblingsOrRetryOnReopen() {
  QTemporaryDir d;
  const auto path = d.filePath("malformed-json.sqlite");
  const auto settings = Settings::fromValidated(Settings::defaults());
  {
   HistoryStore init(path);
   QVERIFY(!init.error());
   Operation op; op.id = "good-op"; op.created = "2026-12-20T00:00:00.000Z";
   op.restore(OperationState::Completed); op.settings = settings; op.destination.profileId = "prof-1";
   OperationItem item; item.artifact.id = "good-it"; item.artifact.name = "good.png";
   item.artifact.mime = "image/png"; item.artifact.category = "images"; item.uploadStatus = "uploaded";
   op.items = {item};
   QVERIFY(!init.saveOperation(op));
  }
  QCOMPARE(countQueryIndexes(path, QStringLiteral("b1-strip-chk")), 0);

  // Inject one row with malformed JSON in history.data so only history_shortening_url fails.
  {
   const QString conn = QStringLiteral("b1-inject");
   {
    auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
    db.setDatabaseName(path);
    QVERIFY(db.open());
    QSqlQuery q(db);
    q.prepare("INSERT INTO history(id,operation_id,item_id,created,name,mime,category,profile_id,upload_status,local_status,remote_status,data,publication_identity) "
              "VALUES('bad-json','op-bad','bad-json','2026-12-20T01:00:00.000Z','bad.png','image/png','images','prof-1','uploaded','disabled','present',?,'')");
    q.addBindValue(QStringLiteral("{malformed json"));
    QVERIFY(q.exec());
    db.close();
   }
   QSqlDatabase::removeDatabase(conn);
  }

  // (a) ensureQueryIndexes() builds and commits all 7 independent sibling indexes (both before
  // and after history_shortening_url) while rolling back only the failing index.
  {
   HistoryStore first(path);
   QVERIFY2(!first.error(), qPrintable(first.error().code + ": " + first.error().message));
   Error err;
   QVERIFY(first.ensureQueryIndexes(&err));
   QVERIFY(!err);
  }
  QCOMPARE(countQueryIndexes(path, QStringLiteral("b1-after-first")), kQueryIndexNames.size() - 1);
  {
   const QString conn = QStringLiteral("b1-inspect");
   {
    auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
    db.setDatabaseName(path);
    QVERIFY(db.open());
    QSqlQuery q(db);
    QVERIFY(q.exec("SELECT 1 FROM sqlite_master WHERE type='index' AND name='history_shortening_url'"));
    QVERIFY(!q.next());
    q.finish();
    QVERIFY(q.exec("SELECT 1 FROM sqlite_master WHERE type='index' AND name='history_mime_pages'"));
    QVERIFY(q.next());
    db.close();
   }
   QSqlDatabase::removeDatabase(conn);
  }

  // (b1) Subsequent ensureQueryIndexes() calls do not retry history_shortening_url or block on the write lock.
  {
   auto restoreBusy = qScopeGuard([] { HistoryStore::setBusyHandlingForTesting(-1, -1); });
   HistoryStore::setBusyHandlingForTesting(50, 200);
   const QString lockConn = QStringLiteral("b1-writer-lock");
   {
    auto db = QSqlDatabase::addDatabase("QSQLITE", lockConn);
    db.setDatabaseName(path);
    QVERIFY(db.open());
    QSqlQuery q(db);
    QVERIFY(q.exec("BEGIN IMMEDIATE"));
    HistoryStore second(path);
    QVERIFY2(!second.error(), qPrintable(second.error().code + ": " + second.error().message));
    Error err;
    QVERIFY(second.ensureQueryIndexes(&err));
    QVERIFY(!err);
    QCOMPARE(second.counts({}, {}, &err)["total"].toInt(), 2);
    QVERIFY(!err);
    QVERIFY(q.exec("ROLLBACK"));
    db.close();
   }
   QSqlDatabase::removeDatabase(lockConn);
  }

  // (b2) Even after repairing the bad row externally, the failed index remains suppressed for
  // this process+path until reset, proving subsequent calls do not re-attempt it.
  {
   const QString conn = QStringLiteral("b1-repair");
   {
    auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
    db.setDatabaseName(path);
    QVERIFY(db.open());
    QSqlQuery q(db);
    q.prepare("UPDATE history SET data=? WHERE id='bad-json'");
    q.addBindValue(QByteArray("{\"id\":\"bad-json\",\"operationId\":\"op-bad\",\"itemId\":\"bad-json\"}"));
    QVERIFY(q.exec());
    db.close();
   }
   QSqlDatabase::removeDatabase(conn);
  }
  {
   HistoryStore third(path);
   QVERIFY2(!third.error(), qPrintable(third.error().code + ": " + third.error().message));
   Error err;
   QVERIFY(third.ensureQueryIndexes(&err));
   QVERIFY(!err);
  }
  QCOMPARE(countQueryIndexes(path, QStringLiteral("b1-still-suppressed")), kQueryIndexNames.size() - 1);

  // Clearing the test cache allows a fresh call to build the remaining index.
  HistoryStore::clearQueryIndexCacheForTesting(path);
  {
   HistoryStore fourth(path);
   QVERIFY2(!fourth.error(), qPrintable(fourth.error().code + ": " + fourth.error().message));
   Error err;
   QVERIFY(fourth.ensureQueryIndexes(&err));
   QVERIFY(!err);
  }
  QCOMPARE(countQueryIndexes(path, QStringLiteral("b1-after-reset")), kQueryIndexNames.size());
 }

 // #4221: When another SQLite connection holds BEGIN IMMEDIATE, ensureQueryIndexes() must defer
 // immediately without blocking active writes and without suppressing indexes, and a cancelled
 // token must defer cleanly; calling again after lock release builds all 8 indexes.
 void busyTimeoutDefersQueryIndexesWithoutMultiplyingOrSuppressing() {
  QTemporaryDir d;
  const auto path = d.filePath("busy-indexes.sqlite");
  const auto settings = Settings::fromValidated(Settings::defaults());
  {
   HistoryStore init(path);
   QVERIFY(!init.error());
   Operation op; op.id = "busy-op"; op.created = "2026-12-20T00:00:00.000Z";
   op.restore(OperationState::Completed); op.settings = settings; op.destination.profileId = "prof-1";
   OperationItem item; item.artifact.id = "busy-it"; item.artifact.name = "busy.png";
   item.artifact.mime = "image/png"; item.artifact.category = "images"; item.uploadStatus = "uploaded";
   op.items = {item};
   QVERIFY(!init.saveOperation(op));
  }
  QCOMPARE(countQueryIndexes(path, QStringLiteral("busy-strip-chk")), 0);

  const QString lockConn = QStringLiteral("busy-ext-writer");
  {
   auto db = QSqlDatabase::addDatabase("QSQLITE", lockConn);
   db.setDatabaseName(path);
   QVERIFY(db.open());
   QSqlQuery q(db);
   QVERIFY(q.exec("BEGIN IMMEDIATE"));

   QElapsedTimer timer;
   timer.start();
   {
    HistoryStore locked(path);
    QVERIFY2(!locked.error(), qPrintable(locked.error().code + ": " + locked.error().message));
    Error err;
    QVERIFY(!locked.ensureQueryIndexes(&err));
    const qint64 elapsedMs = timer.elapsed();
    QVERIFY(!err);
    // BEGIN IMMEDIATE uses busy_timeout=0 so contention defers immediately without blocking.
    QVERIFY2(elapsedMs < 500, qPrintable(QStringLiteral("ensureQueryIndexes waited %1 ms under lock").arg(elapsedMs)));
    QCOMPARE(locked.counts({}, {}, &err)["total"].toInt(), 1);
    QVERIFY(!err);
   }
   QCOMPARE(countQueryIndexes(path, QStringLiteral("busy-while-locked")), 0);

   QVERIFY(q.exec("ROLLBACK"));
   db.close();
  }
  QSqlDatabase::removeDatabase(lockConn);

  // Pre-cancelled token also defers cleanly without caching verified-ready or suppressing.
  {
   HistoryStore store(path);
   QVERIFY(!store.error());
   Error err;
   auto cancel = std::make_shared<std::atomic_bool>(true);
   QVERIFY(!store.ensureQueryIndexes(&err, cancel));
   QVERIFY(!err);
   QCOMPARE(countQueryIndexes(path, QStringLiteral("busy-cancelled")), 0);
  }

  // Without calling clearQueryIndexCacheForTesting(), calling again after the lock clears must
  // retry and build all 8 query indexes.
  {
   HistoryStore reopened(path);
   QVERIFY2(!reopened.error(), qPrintable(reopened.error().code + ": " + reopened.error().message));
   Error err;
   QVERIFY(reopened.ensureQueryIndexes(&err));
   QVERIFY(!err);
  }
  QCOMPARE(countQueryIndexes(path, QStringLiteral("busy-after-release")), kQueryIndexNames.size());
 }

 // #4221: OperationService::recoverJournal() marks ready_ and emits initialized() BEFORE
 // building query indexes (0 ms startup wait), then builds all 8 indexes asynchronously on a
 // low-priority background thread; immediate shutdown inside initialized() exits cleanly.
 void operationServiceBuildsQueryIndexesAsynchronouslyAfterInitialized() {
  QTemporaryDir d;
  const auto dataDir = d.filePath("data");
  const auto dbPath = dataDir + "/history.sqlite";
  const auto settingsDoc = putgd::test::configuration(d.path(), true);
  {
   HistoryStore seed(dbPath);
   QVERIFY(!seed.error());
   Operation op; op.id = "async-op"; op.created = "2026-12-20T00:00:00.000Z";
   op.restore(OperationState::Completed); op.settings = Settings::fromValidated(settingsDoc);
   OperationItem item; item.artifact.id = "async-it"; item.artifact.name = "async.png";
   item.artifact.mime = "image/png"; item.artifact.category = "images"; item.uploadStatus = "uploaded";
   op.items = {item};
   QVERIFY(!seed.saveOperation(op));
  }
  QCOMPARE(countQueryIndexes(dbPath, QStringLiteral("async-before-start")), 0);

  SettingsService settings(d.filePath("config.json"));
  QVERIFY(settings.save(settingsDoc, {}));
  ProviderRegistry registry;
  putgd::test::Source source;
  OperationService operations(dataDir, settings, registry, source);
  bool sawInitialized = false;
  int indexesAtInitialized = -1;
  QObject::connect(&operations, &OperationService::initialized, &operations, [&] {
   sawInitialized = true;
   QVERIFY(operations.ready());
   indexesAtInitialized = countQueryIndexes(dbPath, QStringLiteral("async-at-init"));
  });
  PUTGD_TRY_VERIFY(sawInitialized);
  QCOMPARE(indexesAtInitialized, 0);
  PUTGD_TRY_COMPARE(countQueryIndexes(dbPath, QStringLiteral("async-after-init")), int(kQueryIndexNames.size()));
  operations.shutdown();

  // Immediate shutdown inside initialized() leaves cleanly without hanging or leaking threads.
  const auto dataDir2 = d.filePath("data2");
  const auto dbPath2 = dataDir2 + "/history.sqlite";
  {
   HistoryStore seed2(dbPath2);
   QVERIFY(!seed2.error());
  }
  QCOMPARE(countQueryIndexes(dbPath2, QStringLiteral("async2-before")), 0);
  OperationService operations2(dataDir2, settings, registry, source);
  bool sawInit2 = false;
  QObject::connect(&operations2, &OperationService::initialized, &operations2, [&] {
   sawInit2 = true;
   operations2.shutdown();
  });
  PUTGD_TRY_VERIFY(sawInit2);
  QCOMPARE(countQueryIndexes(dbPath2, QStringLiteral("async2-after-shutdown")), 0);
 }

 // #4221: A single damaged SQLite B-tree leaf page must fail the read that touches it
 // cleanly with history_io instead of quietly returning a truncated short list.
 void damagedLeafPageReportsErrorWithQueryIndexes() {
  QTemporaryDir d;
  const auto settings = Settings::fromValidated(Settings::defaults());
  const auto seedPath = d.filePath("seed.sqlite");
  {
   HistoryStore init(seedPath);
   QVERIFY(!init.error());
   for (int i = 0; i < 120; ++i) {
    Operation op;
    op.id = QString("op-dmg-%1").arg(i, 4, 10, QChar('0'));
    op.created = QString("2026-12-%1T%2:00:00.000Z").arg(1 + i / 24, 2, 10, QChar('0')).arg(i % 24, 2, 10, QChar('0'));
    op.restore(OperationState::Completed);
    op.settings = settings;
    op.destination.profileId = "prof-1";
    OperationItem item;
    item.artifact.id = QString("it-dmg-%1").arg(i, 4, 10, QChar('0'));
    item.artifact.name = QString("shot-%1.png").arg(i, 4, 10, QChar('0'));
    item.artifact.mime = "image/png";
    item.artifact.category = "images";
    item.uploadStatus = "uploaded";
    // ~1.8 KiB unindexed payload keeps each history row inline on its own 4 KiB leaf page.
    item.candidate = QString("cand-%1-").arg(i, 4, 10, QChar('0')) + QString(1800, 'p');
    op.items = {item};
    QVERIFY(!init.saveOperation(op));
   }
   Error idxErr;
   QVERIFY(init.ensureQueryIndexes(&idxErr));
   QVERIFY(!idxErr);
  }

  // (a) Damaged operations leaf page inside the recent(100) / operationsSince / batched operations() window.
  const auto opsDamaged = d.filePath("ops-damaged.sqlite");
  QVERIFY(QFile::copy(seedPath, opsDamaged));
  QVERIFY(corruptTableLeafContaining(opsDamaged, "op-dmg-0100", "\"clipboardRevision\"", {"op-dmg-0000", "op-dmg-0119"}));
  {
   HistoryStore store(opsDamaged);
   QVERIFY2(!store.error(), qPrintable(store.error().code + ": " + store.error().message));
   Error err;
   QVERIFY(store.recent(100, &err).isEmpty());
   QCOMPARE(err.code, QString("history_io"));

   err = {};
   QVERIFY(store.operationsSince("2026-12-01T00:00:00.000Z", {"completed"}, 100, &err).isEmpty());
   QCOMPARE(err.code, QString("history_io"));

   err = {};
   QVERIFY(store.operations({"op-dmg-0000", "op-dmg-0100"}, &err, false).isEmpty());
   QCOMPARE(err.code, QString("history_io"));

   // Unaffected history reads still work.
   err = {};
   QCOMPARE(store.counts({}, {}, &err)["total"].toInteger(), qint64(120));
   QVERIFY(!err);
   HistoryQuery allQ; allQ.limit = 200;
   const auto allPage = store.list(allQ);
   QVERIFY(!allPage.error);
   QCOMPARE(allPage.records.size(), qsizetype(120));
  }

  // (b) Damaged history leaf page (row it-dmg-0055 on page 3):
  // page 3 reports history_io instead of quiet truncation; pages 1 & 4 and counts() still work.
  const auto histDamaged = d.filePath("hist-damaged.sqlite");
  QVERIFY(QFile::copy(seedPath, histDamaged));
  QVERIFY(corruptTableLeafContaining(histDamaged, "\"itemId\":\"it-dmg-0055\"", "cand-0055-",
                                     {"it-dmg-0119", "it-dmg-0070", "it-dmg-0044"}));
  {
   HistoryStore store(histDamaged);
   QVERIFY2(!store.error(), qPrintable(store.error().code + ": " + store.error().message));
   Error err;
   QCOMPARE(store.counts({}, {}, &err)["total"].toInteger(), qint64(120));
   QVERIFY(!err);

   HistoryQuery q1; q1.limit = 25; q1.offset = 0;
   const auto page1 = store.list(q1);
   QVERIFY(!page1.error);
   QCOMPARE(page1.records.size(), qsizetype(25));

   HistoryQuery q3; q3.limit = 25; q3.offset = 50;
   const auto page3 = store.list(q3);
   QCOMPARE(page3.error.code, QString("history_io"));
   QVERIFY(page3.records.isEmpty());

   HistoryQuery q4; q4.limit = 25; q4.offset = 75;
   const auto page4 = store.list(q4);
   QVERIFY(!page4.error);
   QCOMPARE(page4.records.size(), qsizetype(25));
  }

  // (c) Damaged history leaf page on a second album:
  // pagesHolding() reports history_io instead of quietly returning only the first album.
  const auto pageDamaged = d.filePath("page-damaged.sqlite");
  {
   HistoryStore init(pageDamaged);
   QVERIFY(!init.error());
   auto savePage = [&](const QString& id, const QString& created, const QString& pad) {
    Operation op; op.id = "op-" + id; op.created = created;
    op.restore(OperationState::Completed); op.settings = settings; op.destination.profileId = "prof-1";
    OperationItem it; it.artifact.id = id; it.artifact.name = id;
    it.artifact.mime = QStringLiteral("application/vnd.putgd.page"); it.artifact.category = "other";
    it.uploadStatus = "uploaded"; it.remoteStatus = "present";
    it.candidate = pad;
    it.page = QJsonObject{
     {"manifest", QJsonObject{{"v", 1}, {"title", id}, {"items", QJsonArray{}}}},
     {"items", QJsonArray{QJsonObject{{"historyId", "target-item"}}}},
     {"built", true}
    };
    op.items = {it};
    QVERIFY(!init.saveOperation(op));
   };
   savePage("pg-000", "2026-12-20T00:00:00.000Z", "pg0-" + QString(1800, 'a'));
   for (int i = 0; i < 20; ++i) {
    Operation op; op.id = QString("op-pfill-%1").arg(i, 2, 10, QChar('0'));
    op.created = "2026-12-21T00:00:00.000Z"; op.restore(OperationState::Completed);
    op.settings = settings; op.destination.profileId = "prof-1";
    OperationItem it; it.artifact.id = QString("it-pfill-%1").arg(i, 2, 10, QChar('0'));
    it.artifact.name = "fill.png"; it.artifact.mime = "image/png"; it.artifact.category = "images";
    it.uploadStatus = "uploaded"; it.candidate = QString(1800, 'f');
    op.items = {it};
    QVERIFY(!init.saveOperation(op));
   }
   savePage("pg-001", "2026-12-22T00:00:00.000Z", "pg1-" + QString(1800, 'b'));
   Error idxErr;
   QVERIFY(init.ensureQueryIndexes(&idxErr));
   QVERIFY(!idxErr);
  }
  // Corrupt pg-000 (the older/second album in created DESC order) so pagesHolding() reads
  // pg-001 first, then hits the damaged leaf mid-loop and must return history_io + empty.
  QVERIFY(corruptTableLeafContaining(pageDamaged, "\"itemId\":\"pg-000\"", "pg0-", {"pg-001"}));
  {
   HistoryStore store(pageDamaged);
   QVERIFY2(!store.error(), qPrintable(store.error().code + ": " + store.error().message));
   Error err;
   const auto found = store.pagesHolding({"target-item"}, &err);
   QCOMPARE(err.code, QString("history_io"));
   QVERIFY(found.isEmpty());
  }
 }

 // Commit B kill-at-every-checkpoint test: simulate killing and reopening a fresh HistoryStore +
 // recover() after every single checkpoint (accepted, running, deleting, ObjectIntent, Done,
 // removed, completed) across a multi-item batch, verifying all 4 tables and resume semantics.
 void incrementalWriteDeletionSurvivesKillAndRecoveryAtEveryCheckpoint() {
  const auto settings = Settings::fromValidated(Settings::defaults());
  const QStringList ids{"k0", "k1", "k2", "k3"};
  // Total checkpoints: 0=accepted, 1=running, 2..17=(4 phases * 4 items), 18=completed.
  constexpr int totalCheckpoints = 2 + 4 * 4 + 1;

  for (int killAt = 0; killAt < totalCheckpoints; ++killAt) {
   QTemporaryDir d;
   const QString path = d.filePath("history.sqlite");
   QJsonObject expectedDoc;
   {
    HistoryStore store(path);
    QVERIFY(!store.error());
    QVERIFY(!seedUploadedBatch(store, settings, ids));

    QJsonObject doc = buildPendingDeletionDoc("del-kill", ids);
    QVERIFY(!store.saveDeletion(doc, true));
    int step = 0;
    if (step == killAt) { expectedDoc = doc; }
    else {
     doc["state"] = "running";
     QVERIFY(!store.startDeletion(doc));
     if (++step == killAt) { expectedDoc = doc; }
     else {
      bool killed = false;
      for (int i = 0; i < ids.size() && !killed; ++i) {
       auto items = doc["items"].toArray();
       auto item = items[i].toObject();
       // Phase 1: deleting
       item["status"] = "deleting";
       items[i] = item; doc["items"] = items;
       QVERIFY(!store.saveDeletion(doc));
       if (++step == killAt) { expectedDoc = doc; killed = true; break; }
       // Phase 2: ObjectIntent
       item["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "object_intent"}, {"seq", i}};
       items[i] = item; doc["items"] = items;
       QVERIFY(!store.saveDeletion(doc));
       if (++step == killAt) { expectedDoc = doc; killed = true; break; }
       // Phase 3: Done
       item["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "done"}, {"seq", i}};
       items[i] = item; doc["items"] = items;
       QVERIFY(!store.saveDeletion(doc));
       if (++step == killAt) { expectedDoc = doc; killed = true; break; }
       // Phase 4: removed
       item["status"] = "removed";
       items[i] = item; doc["items"] = items;
       QVERIFY(!store.saveDeletion(doc));
       if (++step == killAt) { expectedDoc = doc; killed = true; break; }
      }
      if (!killed) {
       doc["state"] = "completed";
       QVERIFY(!store.saveDeletion(doc));
       ++step;
       expectedDoc = doc;
      }
     }
    }
   }

   // Fresh reopen + recover() after simulated kill at checkpoint `killAt`.
   HistoryStore reopened(path);
   QVERIFY(!reopened.error());
   Error recErr;
   reopened.recover(&recErr);
   QVERIFY2(!recErr, qPrintable(recErr.code + ": " + recErr.message));

   const QJsonObject recovered = reopened.deletion("del-kill", &recErr);
   QVERIFY(!recErr);
   const bool wasCompleted = killAt == totalCheckpoints - 1;
   QCOMPARE(recovered["state"].toString(), wasCompleted ? QString("completed") : QString("interrupted"));

   const auto expItems = expectedDoc["items"].toArray();
   const auto recItems = recovered["items"].toArray();
   QCOMPARE(recItems.size(), expItems.size());

   DeletionTablesSnapshot snap;
   QVERIFY(snapshotDeletionTables(path, QString(), snap));
   QCOMPARE(snap.deletions.size(), qsizetype(1));
   QCOMPARE(snap.targets.size(), ids.size());
   QCOMPARE(snap.itemState.size(), ids.size());
   QCOMPARE(snap.history.size(), ids.size());

   for (int i = 0; i < ids.size(); ++i) {
    const auto exp = expItems[i].toObject();
    const auto rec = recItems[i].toObject();
    const QString expStatus = exp["status"].toString() == "deleting" ? QString("unknown") : exp["status"].toString();
    QCOMPARE(rec["status"].toString(), expStatus);
    QCOMPARE(rec["progress"].toObject(), exp["progress"].toObject());

    const auto detail = reopened.detail(ids[i], &recErr);
    QVERIFY(!recErr);
    QCOMPARE(detail["remoteStatus"].toString(), expStatus);
    QCOMPARE(detail["deleteProgress"].toObject(), exp["progress"].toObject());
    QCOMPARE(detail["deleteOperationId"].toString(), QString("del-kill"));

    const int expectedActive = expStatus == "removed" ? 0 : 1;
    QCOMPARE(snap.targets[i].toObject()["active"].toInt(), expectedActive);
    QCOMPARE(snap.itemState[i].toObject()["remote_status"].toString(), expStatus);
   }

   // Interrupted deletions can resume cleanly via startDeletion() and complete all remaining items.
   if (!wasCompleted) {
    QJsonObject resumed = recovered;
    resumed["state"] = "running";
    QVERIFY(!reopened.startDeletion(resumed));
    auto items = resumed["items"].toArray();
    for (int i = 0; i < items.size(); ++i) {
     auto item = items[i].toObject();
     if (item["status"].toString() == "removed") continue;
     item["status"] = "removed";
     item["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "done"}, {"seq", i}};
     items[i] = item; resumed["items"] = items;
     QVERIFY(!reopened.saveDeletion(resumed));
    }
    resumed["state"] = "completed";
    QVERIFY(!reopened.saveDeletion(resumed));
    for (const auto& id : ids) QCOMPARE(reopened.detail(id)["remoteStatus"].toString(), QString("removed"));
   }
  }
 }

 // Commit B test #1: external mutations between two checkpoints of a running batch
 // (link revoked via saveSharing, removed from History via forget, History cleared via clear,
 // and a second deletion taking over an item via claim=true with rowid > self).
 void incrementalWriteDeletionMatchesFullRewriteAcrossExternalMutations() {
  const auto settings = Settings::fromValidated(Settings::defaults());
  const QStringList ids{"m0", "m1", "m2", "m3"};
  const QString sentinel = QStringLiteral("zzz-ref-newer");

  auto runCase = [&](int mutationKind, bool forceFullRewrite, const QString& dbPath) {
   HistoryStore store(dbPath);
   QVERIFY(!store.error());
   QVERIFY(!seedUploadedBatch(store, settings, ids));

   QJsonObject doc = buildPendingDeletionDoc("del-1", ids);
   QVERIFY(!store.saveDeletion(doc, true));
   if (forceFullRewrite) {
    QJsonObject dummy{{"id", sentinel}, {"state", "completed"}, {"items", QJsonArray{}}};
    QVERIFY(!store.saveDeletion(dummy));
   }

   doc["state"] = "running";
   QVERIFY(!store.startDeletion(doc));

   // Finish m0 -> removed (active=0), start m1 -> deleting (active=1).
   auto setItem = [&](int idx, const QString& status, const QJsonObject& progress) {
    auto items = doc["items"].toArray();
    auto item = items[idx].toObject();
    item["status"] = status;
    item["progress"] = progress;
    items[idx] = item;
    doc["items"] = items;
    QVERIFY(!store.saveDeletion(doc));
   };
   setItem(0, "deleting", {{"schemaVersion", 1}});
   setItem(0, "deleting", {{"schemaVersion", 1}, {"phase", "object_intent"}});
   setItem(0, "removed", {{"schemaVersion", 1}, {"phase", "done"}});
   setItem(1, "deleting", {{"schemaVersion", 1}});

   // Inject external mutation between two checkpoints of m1.
   if (mutationKind == 0) {
    // 1a: Link revoked on m2 via saveSharing.
    auto revokedReceipt = syntheticReceiptForHistory("m2");
    revokedReceipt.directUrl.clear();
    QVERIFY(!store.saveSharing(QJsonObject{
        {"id", "sh-rev"}, {"historyId", "m2"}, {"action", "revoke"},
        {"state", "completed"}, {"status", "revoked"}, {"receipt", revokedReceipt.toJson()},
        {"progress", QJsonObject{{"schemaVersion", 1}}}}));
   } else if (mutationKind == 1) {
    // 1b: Removed from History (forget) on finalized m0.
    int removed = -1;
    QVERIFY(!store.forget({"m0"}, {"del-1"}, &removed));
    QCOMPARE(removed, 1);
   } else if (mutationKind == 2) {
    // 1c: History cleared (clear) -> clears finalized m0, retains unfinished m1..m3.
    QVERIFY(!store.clear());
   } else if (mutationKind == 3) {
    // 1d: Second deletion claims m0 (finalized, active=0) with rowid > self.
    QJsonObject taker = buildPendingDeletionDoc("del-taker", {"m0"});
    QVERIFY(!store.saveDeletion(taker, true));
   }

   // Continue checkpoints on m1, m2, m3 and finish.
   setItem(1, "deleting", {{"schemaVersion", 1}, {"phase", "object_intent"}});
   setItem(1, "removed", {{"schemaVersion", 1}, {"phase", "done"}});
   setItem(2, "deleting", {{"schemaVersion", 1}, {"phase", "object_intent"}});
   setItem(2, "removed", {{"schemaVersion", 1}, {"phase", "done"}});
   setItem(3, "deleting", {{"schemaVersion", 1}, {"phase", "object_intent"}});
   setItem(3, "removed", {{"schemaVersion", 1}, {"phase", "done"}});
   doc["state"] = "completed";
   QVERIFY(!store.saveDeletion(doc));

   if (mutationKind == 0) {
    QCOMPARE(store.detail("m2")["shareStatus"].toString(), QString("revoked"));
    QCOMPARE(store.detail("m2")["remoteStatus"].toString(), QString("removed"));
   } else if (mutationKind == 1) {
    Error missing;
    store.detail("m0", &missing);
    QCOMPARE(missing.code, QString("history_not_found"));
   } else if (mutationKind == 2) {
    Error missing;
    store.detail("m0", &missing);
    QCOMPARE(missing.code, QString("history_not_found"));
    for (const auto& kept : QStringList{"m1", "m2", "m3"})
     QCOMPARE(store.detail(kept)["remoteStatus"].toString(), QString("removed"));
   } else if (mutationKind == 3) {
    QCOMPARE(store.deletion("del-1")["items"].toArray()[0].toObject()["takenOverBy"].toString(), QString("del-taker"));
    QCOMPARE(store.detail("m0")["deleteOperationId"].toString(), QString("del-taker"));
    QCOMPARE(store.detail("m0")["remoteStatus"].toString(), QString("pending"));
   }
  };

  for (int kind = 0; kind < 4; ++kind) {
   QTemporaryDir d;
   const QString incPath = d.filePath(QStringLiteral("inc-%1.sqlite").arg(kind));
   const QString refPath = d.filePath(QStringLiteral("ref-%1.sqlite").arg(kind));
   runCase(kind, false, incPath);
   runCase(kind, true, refPath);
   DeletionTablesSnapshot incSnap, refSnap;
   QVERIFY(snapshotDeletionTables(incPath, sentinel, incSnap));
   QVERIFY(snapshotDeletionTables(refPath, sentinel, refSnap));
   const qsizetype expectedDeletions = kind == 3 ? 2 : 1;
   const qsizetype expectedTargets = kind == 3 ? 5 : 4;
   const qsizetype expectedHistory = (kind == 1 || kind == 2) ? 3 : 4;
   QCOMPARE(incSnap.deletions.size(), expectedDeletions);
   QCOMPARE(refSnap.deletions.size(), expectedDeletions);
   QCOMPARE(incSnap.targets.size(), expectedTargets);
   QCOMPARE(refSnap.targets.size(), expectedTargets);
   QCOMPARE(incSnap.itemState.size(), qsizetype(4));
   QCOMPARE(refSnap.itemState.size(), qsizetype(4));
   QCOMPARE(incSnap.history.size(), expectedHistory);
   QCOMPARE(refSnap.history.size(), expectedHistory);
   QCOMPARE(incSnap.deletions, refSnap.deletions);
   QCOMPARE(incSnap.targets, refSnap.targets);
   QCOMPARE(incSnap.itemState, refSnap.itemState);
   QCOMPARE(incSnap.history, refSnap.history);
  }

  // Also verify mid-batch takeover of an UNFINISHED item after an earlier deletion failed
  // without a phase checkpoint and was later retried: hasNewer disables incremental skip and
  // marks the item taken_over identically to full rewrite.
  {
   QTemporaryDir d;
   const QString incPath = d.filePath("takeover-inc.sqlite");
   const QString refPath = d.filePath("takeover-ref.sqlite");
   auto runTakeover = [&](bool forceFull, const QString& dbPath) {
    HistoryStore store(dbPath);
    QVERIFY(!seedUploadedBatch(store, settings, {"t0", "t1"}));
    QJsonObject oldDoc = buildPendingDeletionDoc("del-old", {"t0", "t1"});
    QVERIFY(!store.saveDeletion(oldDoc, true));
    if (forceFull) {
     QJsonObject dummy{{"id", sentinel}, {"state", "completed"}, {"items", QJsonArray{}}};
     QVERIFY(!store.saveDeletion(dummy));
    }
    auto items = oldDoc["items"].toArray();
    auto i0 = items[0].toObject(); i0["status"] = "failed"; items[0] = i0;
    auto i1 = items[1].toObject(); i1["status"] = "unknown"; i1["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "object_intent"}}; items[1] = i1;
    oldDoc["state"] = "completed"; oldDoc["items"] = items;
    QVERIFY(!store.saveDeletion(oldDoc));

    QJsonObject newerDoc = buildPendingDeletionDoc("del-new", {"t0"});
    QVERIFY(!store.saveDeletion(newerDoc, true));

    oldDoc["state"] = "running";
    QVERIFY(!store.startDeletion(oldDoc));
    QCOMPARE(oldDoc["items"].toArray()[0].toObject()["status"].toString(), QString("taken_over"));
    QCOMPARE(oldDoc["items"].toArray()[0].toObject()["takenOverBy"].toString(), QString("del-new"));
    items = oldDoc["items"].toArray();
    i1 = items[1].toObject(); i1["status"] = "removed"; i1["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "done"}}; items[1] = i1;
    oldDoc["items"] = items;
    QVERIFY(!store.saveDeletion(oldDoc));
    oldDoc["state"] = "completed";
    QVERIFY(!store.saveDeletion(oldDoc));
   };
   runTakeover(false, incPath);
   runTakeover(true, refPath);
   DeletionTablesSnapshot incSnap, refSnap;
   QVERIFY(snapshotDeletionTables(incPath, sentinel, incSnap));
   QVERIFY(snapshotDeletionTables(refPath, sentinel, refSnap));
   QCOMPARE(incSnap.deletions.size(), qsizetype(2));
   QCOMPARE(refSnap.deletions.size(), qsizetype(2));
   QCOMPARE(incSnap.targets.size(), qsizetype(3));
   QCOMPARE(refSnap.targets.size(), qsizetype(3));
   QCOMPARE(incSnap.itemState.size(), qsizetype(2));
   QCOMPARE(refSnap.itemState.size(), qsizetype(2));
   QCOMPARE(incSnap.history.size(), qsizetype(2));
   QCOMPARE(refSnap.history.size(), qsizetype(2));
   QCOMPARE(incSnap.deletions, refSnap.deletions);
   QCOMPARE(incSnap.targets, refSnap.targets);
   QCOMPARE(incSnap.itemState, refSnap.itemState);
   QCOMPARE(incSnap.history, refSnap.history);
  }
 }

 // Commit B test #2: restart in the middle (destroy HistoryStore, reopen fresh, recover(),
 // then startDeletion()) rewrites ALL rows on state transitions even for unchanged items.
 void incrementalWriteDeletionRewritesAllRowsAfterRestartRecovery() {
  QTemporaryDir d;
  const QString path = d.filePath("restart.sqlite");
  const auto settings = Settings::fromValidated(Settings::defaults());
  const QStringList ids{"r0", "r1", "r2", "r3"};

  {
   HistoryStore store(path);
   QVERIFY(!store.error());
   QVERIFY(!seedUploadedBatch(store, settings, ids));
   QJsonObject doc = buildPendingDeletionDoc("del-restart", ids);
   QVERIFY(!store.saveDeletion(doc, true));
   doc["state"] = "running";
   QVERIFY(!store.startDeletion(doc));
   auto items = doc["items"].toArray();
   auto i0 = items[0].toObject(); i0["status"] = "removed"; i0["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "done"}}; items[0] = i0;
   auto i1 = items[1].toObject(); i1["status"] = "deleting"; i1["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "object_intent"}}; items[1] = i1;
   doc["items"] = items;
   QVERIFY(!store.saveDeletion(doc));
  }

  // Introduce synthetic drift on unchanged items r2 and r3 while store is closed to prove
  // recover() ("running" -> "interrupted") performs a full rewrite of every row.
  auto injectDrift = [&](const QString& targetId) {
   const QString conn = QStringLiteral("drift-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
   {
    auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
    db.setDatabaseName(path);
    QVERIFY(db.open());
    QSqlQuery q(db);
    q.prepare("UPDATE deletion_targets SET active=0 WHERE deletion_id='del-restart' AND history_id=?");
    q.addBindValue(targetId);
    QVERIFY(q.exec());
    q.prepare("UPDATE item_state SET remote_status='present', data=json_set(data,'$.remoteStatus','present') WHERE id=?");
    q.addBindValue(targetId);
    QVERIFY(q.exec());
    db.close();
   }
   QSqlDatabase::removeDatabase(conn);
  };
  injectDrift("r2");

  // Reopen a brand-new HistoryStore and run recover().
  {
   HistoryStore reopened(path);
   QVERIFY(!reopened.error());
   Error recErr;
   reopened.recover(&recErr);
   QVERIFY(!recErr);
   const auto recovered = reopened.deletion("del-restart");
   QCOMPARE(recovered["state"].toString(), QString("interrupted"));
   QCOMPARE(recovered["items"].toArray()[1].toObject()["status"].toString(), QString("unknown"));
   // Drift on unchanged r2 was repaired by the full rewrite during recover()
   // (while interrupted with no phase checkpoint, releasable() allows forgetting r2 per #1759,
   // so verify deletion_targets.active == 1 directly).
   QCOMPARE(reopened.detail("r2")["remoteStatus"].toString(), QString("pending"));
   DeletionTablesSnapshot recSnap;
   QVERIFY(snapshotDeletionTables(path, QString(), recSnap));
   QCOMPARE(recSnap.deletions.size(), qsizetype(1));
   QCOMPARE(recSnap.targets.size(), qsizetype(4));
   QCOMPARE(recSnap.itemState.size(), qsizetype(4));
   QCOMPARE(recSnap.history.size(), qsizetype(4));
   QCOMPARE(recSnap.targets[2].toObject()["deletion_id"].toString(), QString("del-restart"));
   QCOMPARE(recSnap.targets[2].toObject()["history_id"].toString(), QString("r2"));
   QCOMPARE(recSnap.targets[2].toObject()["active"].toInt(), 1);
  }

  // Inject drift again on unchanged r3 while interrupted, then verify startDeletion()
  // ("interrupted" -> "running") also rewrites ALL rows and finishes cleanly.
  injectDrift("r3");
  {
   HistoryStore reopened(path);
   QVERIFY(!reopened.error());
   QJsonObject doc = reopened.deletion("del-restart");
   doc["state"] = "running";
   QVERIFY(!reopened.startDeletion(doc));
   QCOMPARE(reopened.detail("r3")["remoteStatus"].toString(), QString("pending"));
   QCOMPARE(reopened.forgetBlocker("r3", {}), QString("deletion"));

   auto items = doc["items"].toArray();
   for (int i = 1; i < ids.size(); ++i) {
    auto item = items[i].toObject();
    item["status"] = "removed";
    item["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "done"}};
    items[i] = item;
    doc["items"] = items;
    QVERIFY(!reopened.saveDeletion(doc));
   }
   doc["state"] = "completed";
   QVERIFY(!reopened.saveDeletion(doc));
   for (const auto& id : ids) QCOMPARE(reopened.detail(id)["remoteStatus"].toString(), QString("removed"));
  }
 }

 // Commit B test #3: mid-batch write failure (exclusive SQLite lock / SQLITE_BUSY and mid-tx
 // rollback) rolls back cleanly and the next checkpoint persists BOTH the previously failed
 // item and the newly updated item across all 4 tables (zero stale in-memory cache).
 void incrementalWriteDeletionRecoversFromMidBatchWriteFailureAndLock() {
  QTemporaryDir d;
  const QString path = d.filePath("locked.sqlite");
  const auto settings = Settings::fromValidated(Settings::defaults());
  const QStringList ids{"f0", "f1", "f2", "f3"};

  HistoryStore::setBusyHandlingForTesting(20, 40);
  QScopeGuard restoreBusy([] { HistoryStore::setBusyHandlingForTesting(-1, -1); });

  HistoryStore store(path);
  QVERIFY(!store.error());
  QVERIFY(!seedUploadedBatch(store, settings, ids));

  QJsonObject doc = buildPendingDeletionDoc("del-lock", ids);
  QVERIFY(!store.saveDeletion(doc, true));
  doc["state"] = "running";
  QVERIFY(!store.startDeletion(doc));

  auto items = doc["items"].toArray();
  auto i0 = items[0].toObject(); i0["status"] = "removed"; i0["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "done"}}; items[0] = i0;
  doc["items"] = items;
  QVERIFY(!store.saveDeletion(doc));

  // (a) Hold an exclusive write lock on a second raw connection so saveDeletion fails with SQLITE_BUSY.
  const QString lockConn = QStringLiteral("excl-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
  {
   auto locker = QSqlDatabase::addDatabase("QSQLITE", lockConn);
   locker.setDatabaseName(path);
   QVERIFY(locker.open());
   QSqlQuery lq(locker);
   QVERIFY(lq.exec("BEGIN EXCLUSIVE"));

   QJsonObject proposed = doc;
   auto pItems = proposed["items"].toArray();
   auto i1 = pItems[1].toObject();
   i1["status"] = "deleting";
   i1["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "object_intent"}};
   pItems[1] = i1;
   proposed["items"] = pItems;

   const Error busyErr = store.saveDeletion(proposed);
   QCOMPARE(busyErr.code, QString("history_io"));
   QVERIFY(lq.exec("ROLLBACK"));
   locker.close();
  }
  QSqlDatabase::removeDatabase(lockConn);

  // Committed DB still shows f1 as pending.
  QCOMPARE(store.detail("f1")["remoteStatus"].toString(), QString("pending"));

  // Next checkpoint carries f1=removed AND f2=deleting+object_intent: both differ from SQLite's
  // committed `before` and must both persist across all 4 tables.
  items = doc["items"].toArray();
  auto i1 = items[1].toObject(); i1["status"] = "removed"; i1["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "done"}}; items[1] = i1;
  auto i2 = items[2].toObject(); i2["status"] = "deleting"; i2["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "object_intent"}}; items[2] = i2;
  doc["items"] = items;
  QVERIFY(!store.saveDeletion(doc));

  QCOMPARE(store.detail("f1")["remoteStatus"].toString(), QString("removed"));
  QCOMPARE(store.detail("f2")["remoteStatus"].toString(), QString("deleting"));
  QCOMPARE(store.detail("f2")["deleteProgress"].toObject()["phase"].toString(), QString("object_intent"));

  // (b) Mid-transaction failure via SQLite trigger on history UPDATE: rolls back deletions,
  // deletion_targets, item_state, and history atomically; once cleared, next write persists all.
  const QString trigConn = QStringLiteral("trig-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
  {
   auto db = QSqlDatabase::addDatabase("QSQLITE", trigConn);
   db.setDatabaseName(path);
   QVERIFY(db.open());
   QSqlQuery tq(db);
   QVERIFY(tq.exec("CREATE TRIGGER fail_del_history BEFORE UPDATE ON history BEGIN SELECT RAISE(ABORT,'synthetic mid-tx fail'); END"));

   QJsonObject proposed = doc;
   auto pItems = proposed["items"].toArray();
   auto f2 = pItems[2].toObject(); f2["status"] = "removed"; f2["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "done"}}; pItems[2] = f2;
   proposed["items"] = pItems;
   QCOMPARE(store.saveDeletion(proposed).code, QString("history_io"));

   // Rolled back completely.
   QCOMPARE(store.detail("f2")["remoteStatus"].toString(), QString("deleting"));
   QVERIFY(tq.exec("DROP TRIGGER fail_del_history"));
   db.close();
  }
  QSqlDatabase::removeDatabase(trigConn);

  // Advance f2=removed and f3=removed together; both persist cleanly.
  items = doc["items"].toArray();
  auto f2 = items[2].toObject(); f2["status"] = "removed"; f2["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "done"}}; items[2] = f2;
  auto f3 = items[3].toObject(); f3["status"] = "removed"; f3["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "done"}}; items[3] = f3;
  doc["items"] = items;
  QVERIFY(!store.saveDeletion(doc));
  doc["state"] = "completed";
  QVERIFY(!store.saveDeletion(doc));

  DeletionTablesSnapshot snap;
  QVERIFY(snapshotDeletionTables(path, QString(), snap));
  QCOMPARE(snap.deletions.size(), qsizetype(1));
  QCOMPARE(snap.targets.size(), qsizetype(4));
  QCOMPARE(snap.itemState.size(), qsizetype(4));
  QCOMPARE(snap.history.size(), qsizetype(4));
  for (int i = 0; i < 4; ++i) {
   QCOMPARE(snap.targets[i].toObject()["active"].toInt(), 0);
   QCOMPARE(snap.itemState[i].toObject()["remote_status"].toString(), QString("removed"));
   QCOMPARE(store.detail(ids[i])["remoteStatus"].toString(), QString("removed"));
  }
 }

 // Commit B test #4: 100-item row-by-row parity vs full-rewrite reference across ALL 4 tables
 // (deletions, deletion_targets, item_state, history), plus SQLite trigger proof that each
 // incremental checkpoint writes 1 item_state row instead of 100.
 void incrementalWriteDeletionMatchesFullRewriteAcross100ItemsAllFourTables() {
  QTemporaryDir d;
  const QString incPath = d.filePath("parity100-inc.sqlite");
  const QString refPath = d.filePath("parity100-ref.sqlite");
  const auto settings = Settings::fromValidated(Settings::defaults());
  const QString sentinel = QStringLiteral("zzz-ref-newer");

  QStringList ids;
  ids.reserve(100);
  for (int i = 0; i < 100; ++i) ids.append(QStringLiteral("item-%1").arg(i, 3, 10, QChar('0')));

  auto installUpdateCounter = [](const QString& dbPath) {
   const QString conn = QStringLiteral("cnt-add-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
   {
    auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
    db.setDatabaseName(dbPath);
    QVERIFY(db.open());
    QSqlQuery q(db);
    QVERIFY(q.exec("CREATE TABLE IF NOT EXISTS _item_state_updates(n INTEGER NOT NULL)"));
    QVERIFY(q.exec("DELETE FROM _item_state_updates"));
    QVERIFY(q.exec("INSERT INTO _item_state_updates VALUES(0)"));
    QVERIFY(q.exec("CREATE TRIGGER _count_item_state_upd AFTER UPDATE ON item_state BEGIN UPDATE _item_state_updates SET n = n + 1; END"));
    db.close();
   }
   QSqlDatabase::removeDatabase(conn);
  };
  auto readAndRemoveUpdateCounter = [](const QString& dbPath) -> int {
   int count = -1;
   const QString conn = QStringLiteral("cnt-read-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
   {
    auto db = QSqlDatabase::addDatabase("QSQLITE", conn);
    db.setDatabaseName(dbPath);
    if (db.open()) {
     QSqlQuery q(db);
     if (q.exec("SELECT n FROM _item_state_updates") && q.next()) count = q.value(0).toInt();
     q.exec("DROP TRIGGER IF EXISTS _count_item_state_upd");
     q.exec("DROP TABLE IF EXISTS _item_state_updates");
     db.close();
    }
   }
   QSqlDatabase::removeDatabase(conn);
   return count;
  };

  int incStepUpdates = -1, refStepUpdates = -1;
  auto run100 = [&](const QString& dbPath, bool forceFullRewrite, int& measuredUpdates, DeletionTablesSnapshot& midSnap) {
   HistoryStore store(dbPath);
   QVERIFY(!store.error());
   QVERIFY(!seedUploadedBatch(store, settings, ids));

   QJsonObject doc = buildPendingDeletionDoc("del-100", ids);
   QVERIFY(!store.saveDeletion(doc, true));
   if (forceFullRewrite) {
    // A separate 0-item deletion with rowid > self makes hasNewer == true, forcing the exact
    // unmodified full rewrite loop on every single one of the 400+ checkpoints.
    QJsonObject dummy{{"id", sentinel}, {"state", "completed"}, {"items", QJsonArray{}}};
    QVERIFY(!store.saveDeletion(dummy));
   }

   doc["state"] = "running";
   QVERIFY(!store.startDeletion(doc));

   for (int i = 0; i < 100; ++i) {
    auto items = doc["items"].toArray();
    auto item = items[i].toObject();
    // Checkpoint 1: deleting
    item["status"] = "deleting";
    items[i] = item; doc["items"] = items;
    QVERIFY(!store.saveDeletion(doc));
    // Checkpoint 2: ObjectIntent (measure item_state row updates on item 50!)
    if (i == 50) installUpdateCounter(dbPath);
    item["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "object_intent"}, {"seq", i}};
    items[i] = item; doc["items"] = items;
    QVERIFY(!store.saveDeletion(doc));
    if (i == 50) measuredUpdates = readAndRemoveUpdateCounter(dbPath);
    // Checkpoint 3: Done (except item 50 stays at object_intent -> unknown)
    if (i != 50) {
     item["progress"] = QJsonObject{{"schemaVersion", 1}, {"phase", "done"}, {"seq", i}};
     items[i] = item; doc["items"] = items;
     QVERIFY(!store.saveDeletion(doc));
    }
    // Checkpoint 4: per-item outcome (mix of removed, already_missing, changed, unknown, failed)
    if (i == 17) {
     item["status"] = "already_missing";
    } else if (i == 33) {
     item["status"] = "changed";
     item["error"] = Error{"delete_target_changed", "Synthetic object changed", {}}.toJson();
    } else if (i == 50) {
     item["status"] = "unknown";
     item["error"] = Error{"s3_transport_unknown", "Synthetic timeout", {}}.toJson();
    } else if (i == 72) {
     item["status"] = "failed";
     item["error"] = Error{"s3_failed", "Synthetic refusal", {}}.toJson();
    } else {
     item["status"] = "removed";
    }
    items[i] = item; doc["items"] = items;
    QVERIFY(!store.saveDeletion(doc));
    if (i == 50) QVERIFY(snapshotDeletionTables(dbPath, sentinel, midSnap));
   }

   doc["state"] = "completed";
   QVERIFY(!store.saveDeletion(doc));
  };

  DeletionTablesSnapshot incMid, refMid;
  run100(incPath, false, incStepUpdates, incMid);
  run100(refPath, true, refStepUpdates, refMid);

  // Proof that incremental mode updated 1 item_state row while full-rewrite updated all 100.
  QCOMPARE(incStepUpdates, 1);
  QCOMPARE(refStepUpdates, 100);

  // Exact mid-batch (item 50) parity across all 4 tables.
  QCOMPARE(incMid.deletions.size(), qsizetype(1));
  QCOMPARE(refMid.deletions.size(), qsizetype(1));
  QCOMPARE(incMid.targets.size(), qsizetype(100));
  QCOMPARE(refMid.targets.size(), qsizetype(100));
  QCOMPARE(incMid.itemState.size(), qsizetype(100));
  QCOMPARE(refMid.itemState.size(), qsizetype(100));
  QCOMPARE(incMid.history.size(), qsizetype(100));
  QCOMPARE(refMid.history.size(), qsizetype(100));
  QCOMPARE(incMid.deletions, refMid.deletions);
  QCOMPARE(incMid.targets, refMid.targets);
  QCOMPARE(incMid.itemState, refMid.itemState);
  QCOMPARE(incMid.history, refMid.history);

  // Exact final (completed, 100 items) parity across all 4 tables.
  DeletionTablesSnapshot incFinal, refFinal;
  QVERIFY(snapshotDeletionTables(incPath, sentinel, incFinal));
  QVERIFY(snapshotDeletionTables(refPath, sentinel, refFinal));
  QCOMPARE(incFinal.deletions.size(), qsizetype(1));
  QCOMPARE(refFinal.deletions.size(), qsizetype(1));
  QCOMPARE(incFinal.targets.size(), qsizetype(100));
  QCOMPARE(refFinal.targets.size(), qsizetype(100));
  QCOMPARE(incFinal.itemState.size(), qsizetype(100));
  QCOMPARE(refFinal.itemState.size(), qsizetype(100));
  QCOMPARE(incFinal.history.size(), qsizetype(100));
  QCOMPARE(refFinal.history.size(), qsizetype(100));
  QCOMPARE(incFinal.deletions, refFinal.deletions);
  QCOMPARE(incFinal.targets, refFinal.targets);
  QCOMPARE(incFinal.itemState, refFinal.itemState);
  QCOMPARE(incFinal.history, refFinal.history);
 }
};
QTEST_GUILESS_MAIN(HistoryTest)
#include "test_history.moc"

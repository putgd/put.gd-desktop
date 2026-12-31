#include "core/ArtifactStore.h"
#include "fixtures/U2Fixtures.h"
#include "fixtures/Waits.h"
#include <QDir>
#include <QDirIterator>
#include <QScopeGuard>
#include <QStorageInfo>
#include <sys/stat.h>
#include <unistd.h>
using namespace putgd;using namespace putgd::test;
// Delete… (#4550): which files go to the trash, and which must never be touched.
class LocalDelete:public QObject {
 Q_OBJECT
 // A resident with its own home, so its trash is under the test's folder.
 struct Desk {
  QTemporaryDir d;ProviderRegistry registry;std::shared_ptr<OpaqueProvider> provider=std::make_shared<OpaqueProvider>();
  std::unique_ptr<SettingsService> settings;Source source;std::unique_ptr<OperationService> ops;std::unique_ptr<HistoryService> history;Error error;bool configured=false;
  Desk() {
   qputenv("HOME",QFile::encodeName(d.path()));qputenv("XDG_DATA_HOME",QFile::encodeName(d.filePath("share")));QDir(d.path()).mkpath("share");QDir(d.path()).mkpath("archive");
   registry.add("opaque",provider);settings=std::make_unique<SettingsService>(d.filePath("config.json"),[this](auto id,auto value){return registry.validate(id,value);});
   auto doc=configuration(d.path(),true);doc["profiles"]=configuration(d.path())["profiles"];configured=bool(settings->save(doc,{}));
   ops=std::make_unique<OperationService>(d.filePath("data"),*settings,registry,source);history=std::make_unique<HistoryService>(*ops);
  }
  bool ready() {return configured&&waitFor([this]{return ops->ready();});}
  QString archive(const QString& name) const {return d.filePath("archive/"+name);}
  static QString write(const QString& path,const QByteArray& bytes) {QFile file(path);return file.open(QIODevice::WriteOnly)&&file.write(bytes)==bytes.size()?path:QString{};}
  static QByteArray read(const QString& path) {QFile file(path);return file.open(QIODevice::ReadOnly)?file.readAll():QByteArray("<none>");}
  static QString hash(const QByteArray& bytes) {return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());}
  static OperationItem item(const QString& path,const QByteArray& bytes) {
   OperationItem item;item.artifact.id=QUuid::createUuid().toString(QUuid::WithoutBraces);item.artifact.name=QFileInfo(path).fileName();item.artifact.mime="image/png";item.artifact.category="images";
   item.artifact.bytes=bytes.size();item.artifact.sha256=hash(bytes);item.uploadStatus="local_only";item.local.status="saved";item.local.path=path;return item;
  }
  // One finished capture whose files were saved at these paths, with put.gd's working copy of each.
  Operation capture(const QList<OperationItem>& items) {
   Operation op;op.id=QUuid::createUuid().toString(QUuid::WithoutBraces);op.action="region";op.created=QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);op.settings=settings->snapshot();op.items=items;op.restore(OperationState::Completed);
   for(const auto& item:items){QDir().mkpath(working(op.id));write(working(op.id)+"/"+item.artifact.id,"working copy");}
   store(op);return op;
  }
  void store(const Operation& op) {error=HistoryStore(ops->databasePath()).saveOperation(op);}
  QString working(const QString& operation) const {return d.filePath("data/artifacts/"+operation);}
  bool listed(const QString& id) const {Error e;HistoryStore(ops->databasePath()).detail(id,&e);return !e;}
  QJsonObject prepare(const QStringList& ids) {return ask([&](JsonReply reply){history->prepareLocalDelete(ids,std::move(reply));});}
  QJsonObject confirm(const QStringList& ids,const QJsonObject& prepared) {return ask([&](JsonReply reply){history->deleteLocalConfirmed(ids,prepared["acknowledgement"].toString(),std::move(reply));});}
  QJsonObject remove(const QStringList& ids) {const auto prepared=prepare(ids);return error?prepared:confirm(ids,prepared);}
  QJsonObject ask(const std::function<void(JsonReply)>& call) {
   bool done=false;QJsonObject answer;error={};call([&](Error e,QJsonObject r){error=e;answer=r;done=true;});
   if(!waitFor([&]{return done;},20000))error={"test_timeout","No answer",{}};
   return answer;
  }
  // What the trash holds, by the place each file goes back to.
  QHash<QString,QByteArray> trash() const {
   QHash<QString,QByteArray> held;const auto root=d.filePath("share/Trash");
   for(const auto& info:QDir(root+"/info").entryInfoList({"*.trashinfo"},QDir::Files|QDir::Hidden)) {
    for(const auto& line:read(info.filePath()).split('\n'))if(line.startsWith("Path="))held.insert(QString::fromUtf8(QByteArray::fromPercentEncoding(line.mid(5))),read(root+"/files/"+info.completeBaseName()));
   }
   return held;
  }
 };
 static QString state(const QJsonObject& prepared,int target=0,int file=0) {return prepared["targets"].toArray()[target].toObject()["files"].toArray()[file].toObject()["state"].toString();}
private slots:
 // The whole path once: a file put.gd saved itself, found in History, deleted, and back from the trash.
 void aSavedItemGoesToTheTrashAndCanComeBack() {
  Desk desk;QVERIFY(desk.ready());desk.source.payload=textPayload();QString operation;
  desk.ops->invoke("clipboard",[&](Error e,QJsonObject r){QVERIFY2(!e,qPrintable(e.message));operation=r["operationId"].toString();});
  QJsonObject record;PUTGD_TRY_VERIFY(([&]{const auto page=HistoryStore(desk.ops->databasePath()).list({});record=page.records.isEmpty()?QJsonObject{}:page.records.first().toObject();return record["uploadStatus"]=="local_only"&&!desk.ops->activeOperationIds().contains(operation);})());
  const auto id=record["id"].toString(),path=record["local"].toObject()["path"].toString();QCOMPARE(desk.read(path),QByteArray("synthetic source content"));
  QJsonObject list;desk.history->list({},[&](Error,QJsonObject r){list=r;});PUTGD_TRY_VERIFY(!list.isEmpty());QVERIFY(list["records"].toArray().first().toObject()["localDeletable"].toBool());
  const auto prepared=desk.prepare({id});QVERIFY2(!desk.error,qPrintable(desk.error.message));QCOMPARE(state(prepared),QString("trash"));
  QVERIFY(!prepared["targets"].toArray().first().toObject()["permanent"].toBool());
  // Asking deletes nothing.
  QVERIFY(QFileInfo::exists(path)&&desk.listed(id));
  const auto result=desk.confirm({id},prepared);QVERIFY2(!desk.error,qPrintable(desk.error.message));QCOMPARE(result["removed"].toInt(),1);
  QVERIFY(!QFileInfo::exists(path));QVERIFY(!desk.listed(id));QVERIFY(!QFileInfo::exists(desk.working(operation)));
  QCOMPARE(desk.trash().value(path),QByteArray("synthetic source content"));
  // It stays gone: the finished operation doesn't bring its line back.
  QVERIFY(HistoryStore(desk.ops->databasePath()).list({}).records.isEmpty());
 }
 void unusualNamesReachTheTrashAsTheyAre_data() {
  QTest::addColumn<QString>("name");
  QTest::newRow("spaces")<<"two  words and a tail .png";QTest::newRow("letters")<<QString::fromUtf8("Größe – 写真 🦊 ñ.png");QTest::newRow("quotes")<<"it's \"quoted\" $(x) `y` & z;.png";
  QTest::newRow("dash")<<"-rf.png";QTest::newRow("hidden")<<".hidden.png";QTest::newRow("newline")<<"a\nb.png";
 }
 void unusualNamesReachTheTrashAsTheyAre() {
  QFETCH(QString,name);Desk desk;QVERIFY(desk.ready());const auto path=desk.write(desk.archive(name),"picture");const auto other=desk.write(desk.archive("other.png"),"other");
  const auto op=desk.capture({Desk::item(path,"picture")});desk.remove({op.items[0].artifact.id});QVERIFY2(!desk.error,qPrintable(desk.error.message));
  QVERIFY(!QFileInfo::exists(path));QCOMPARE(desk.read(other),QByteArray("other"));
  QStringList files;for(QDirIterator held(desk.d.filePath("share/Trash/files"),QDir::Files|QDir::Hidden);held.hasNext();)files<<held.next();
  QCOMPARE(files.size(),1);QCOMPARE(desk.read(files.first()),QByteArray("picture"));QCOMPARE(QFileInfo(files.first()).fileName(),name);
 }
 // Same name, other contents, a link or a folder: not the file put.gd saved, so it stays. The item goes.
 void whatIsNotTheSavedFileStays_data() {
  QTest::addColumn<QString>("kind");QTest::addColumn<QString>("expected");
  QTest::newRow("replaced")<<"replaced"<<"changed";QTest::newRow("same size")<<"same size"<<"changed";QTest::newRow("link to the same contents")<<"link"<<"changed";
  QTest::newRow("dangling link")<<"dangling"<<"changed";QTest::newRow("folder")<<"folder"<<"changed";QTest::newRow("moved")<<"moved"<<"missing";
 }
 void whatIsNotTheSavedFileStays() {
  QFETCH(QString,kind);QFETCH(QString,expected);Desk desk;QVERIFY(desk.ready());const auto path=desk.write(desk.archive("shot.png"),"picture"),moved=desk.d.filePath("moved.png");
  const auto op=desk.capture({Desk::item(path,"picture")});const auto id=op.items[0].artifact.id;QVERIFY(QFile::rename(path,moved));
  if(kind=="replaced")desk.write(path,"someone's other picture");else if(kind=="same size")desk.write(path,"PICTURE");
  else if(kind=="link")QVERIFY(QFile::link(moved,path));else if(kind=="dangling")QVERIFY(QFile::link(desk.d.filePath("nowhere"),path));else if(kind=="folder")QVERIFY(QDir().mkpath(path+"/inside"));
  const auto prepared=desk.prepare({id});QCOMPARE(state(prepared),expected);QCOMPARE(prepared["targets"].toArray()[0].toObject()["files"].toArray()[0].toObject()["path"].toString(),path);
  desk.confirm({id},prepared);QVERIFY2(!desk.error,qPrintable(desk.error.message));
  QVERIFY(!desk.listed(id));QVERIFY(!QFileInfo::exists(desk.working(op.id)));QVERIFY(desk.trash().isEmpty());QCOMPARE(desk.read(moved),QByteArray("picture"));
  const QFileInfo now(path);QCOMPARE(now.exists()||now.isSymLink(),kind!="moved");
  if(kind=="replaced")QCOMPARE(desk.read(path),QByteArray("someone's other picture"));
  if(kind=="folder")QVERIFY(QFileInfo(path+"/inside").isDir());
 }
 // What put.gd may not look at isn't "missing", and nobody is told that no other copy is left.
 void whatCannotBeReadStays_data() {QTest::addColumn<bool>("folder");QTest::newRow("folder")<<true;QTest::newRow("file")<<false;}
 void whatCannotBeReadStays() {
  if(::geteuid()==0)QSKIP("root may read anywhere");
  QFETCH(bool,folder);Desk desk;QVERIFY(desk.ready());const auto closed=desk.d.filePath("archive/closed");QVERIFY(QDir().mkpath(closed));
  const auto path=desk.write(closed+"/shot.png","picture");const auto op=desk.capture({Desk::item(path,"picture")});const auto id=op.items[0].artifact.id;
  const auto locked=QFile::encodeName(folder?closed:path);const auto unlock=qScopeGuard([&]{::chmod(locked.constData(),0700);});QCOMPARE(::chmod(locked.constData(),0),0);
  const auto prepared=desk.prepare({id});QCOMPARE(state(prepared),QString("unchecked"));QVERIFY(!prepared["targets"].toArray()[0].toObject()["permanent"].toBool(true));
  desk.confirm({id},prepared);QVERIFY2(!desk.error,qPrintable(desk.error.message));QVERIFY(!desk.listed(id));QVERIFY(desk.trash().isEmpty());
  ::chmod(locked.constData(),0700);QCOMPARE(desk.read(path),QByteArray("picture"));
 }
 // Between the question and the answer the file changed: nothing happens, whatever was agreed to.
 void aChangeAfterTheQuestionStopsIt() {
  Desk desk;QVERIFY(desk.ready());const auto path=desk.write(desk.archive("shot.png"),"picture");const auto op=desk.capture({Desk::item(path,"picture")});const auto id=op.items[0].artifact.id;
  const auto prepared=desk.prepare({id});desk.write(path,"edited by someone");desk.confirm({id},prepared);
  QCOMPARE(desk.error.code,QString("delete_confirmation_changed"));QCOMPARE(desk.read(path),QByteArray("edited by someone"));QVERIFY(desk.listed(id)&&QFileInfo::exists(desk.working(op.id)));
  desk.confirm({id},QJsonObject{{"acknowledgement",""}});QCOMPARE(desk.error.code,QString("delete_confirmation_changed"));
 }
 // Where the trash can't take the file, nothing is deleted. Qt 6.4 never returns from two of these, and Qt 6.8 calls
 // the read-only folder a success.
 void withoutATrashNothingIsDeleted_data() {QTest::addColumn<QString>("kind");for(const auto* kind:{"read-only folder","trash is a file","trash isn't ours","long name","other disk","info is a file"})QTest::newRow(kind)<<kind;}
 void withoutATrashNothingIsDeleted() {
  QFETCH(QString,kind);Desk desk;QVERIFY(desk.ready());auto folder=desk.d.filePath("archive");const bool permissions=kind=="read-only folder"||kind=="trash isn't ours";
  if(permissions&&::geteuid()==0)QSKIP("root may write anywhere");
  const auto trash=desk.d.filePath("share/Trash");QString blocked,elsewhere;
  const auto cleanup=qScopeGuard([&]{::chmod(QFile::encodeName(folder).constData(),0700);::chmod(QFile::encodeName(trash+"/info").constData(),0700);if(!blocked.isEmpty())QFile::remove(blocked);if(!elsewhere.isEmpty()){QFile::remove(elsewhere+"/shot.png");QDir().rmdir(elsewhere);}});
  if(kind=="other disk") {
   const QStorageInfo shm("/dev/shm");if(!shm.isValid()||shm==QStorageInfo(desk.d.path())||!QFileInfo("/dev/shm").isWritable())QSKIP("No second disk here");
   const auto own=shm.rootPath()+"/.Trash-"+QString::number(::getuid());if(QFileInfo::exists(own))QSKIP("The second disk has a trash");
   blocked=desk.write(own,"");folder=elsewhere="/dev/shm/putgd-"+QUuid::createUuid().toString(QUuid::WithoutBraces);QVERIFY(QDir().mkdir(folder));
  }
  if(kind=="trash is a file")desk.write(trash,"");
  if(kind=="info is a file"){QVERIFY(QDir().mkpath(trash+"/files"));desk.write(trash+"/info","");::chmod(QFile::encodeName(trash+"/info").constData(),0700);}
  if(kind=="trash isn't ours"){QVERIFY(QDir().mkpath(trash+"/info")&&QDir().mkpath(trash+"/files"));::chmod(QFile::encodeName(trash+"/info").constData(),0500);}
  const auto path=desk.write(folder+"/"+(kind=="long name"?QString(246,'n')+".png":QString("shot.png")),"picture");QVERIFY(!path.isEmpty());
  const auto op=desk.capture({Desk::item(path,"picture")});const auto id=op.items[0].artifact.id;if(kind=="read-only folder")::chmod(QFile::encodeName(folder).constData(),0500);
  desk.remove({id});QCOMPARE(desk.error.code,QString("trash_unavailable"));QVERIFY(desk.error.message.contains(QFileInfo(path).fileName())&&desk.error.message.contains(folder));
  QCOMPARE(desk.read(path),QByteArray("picture"));QVERIFY(desk.listed(id));QVERIFY(QFileInfo::exists(desk.working(op.id)+"/"+id));QVERIFY(desk.trash().isEmpty());
 }
 // The original goes first. When the picture can't follow, the answer names both and the item stays for another try.
 void halfwayTheOriginalIsNamedAndTheItemStays() {
  if(::geteuid()==0)QSKIP("root may write anywhere");
  Desk desk;QVERIFY(desk.ready());const auto locked=desk.d.filePath("archive/locked");QVERIFY(QDir().mkpath(locked));
  const auto path=desk.write(locked+"/shot.png","picture"),original=desk.write(desk.archive("shot-original.png"),"bare");
  auto op=desk.capture({Desk::item(path,"picture")});const auto id=op.items[0].artifact.id;
  op.style["original"]=QJsonObject{{"status","saved"},{"paths",QJsonArray{original}},{"files",QJsonArray{QJsonObject{{"itemId",id},{"path",original},{"bytes",4},{"sha256",Desk::hash("bare")}}}}};desk.store(op);
  ::chmod(QFile::encodeName(locked).constData(),0500);const auto unlock=qScopeGuard([&]{::chmod(QFile::encodeName(locked).constData(),0700);});
  desk.remove({id});QCOMPARE(desk.error.code,QString("trash_incomplete"));QVERIFY(desk.error.message.contains("“shot-original.png”")&&desk.error.message.contains("“shot.png”")&&desk.error.message.contains(locked));
  QCOMPARE(desk.trash(),(QHash<QString,QByteArray>{{original,"bare"}}));QCOMPARE(desk.read(path),QByteArray("picture"));QVERIFY(desk.listed(id));
  ::chmod(QFile::encodeName(locked).constData(),0700);desk.remove({id});QVERIFY2(!desk.error,qPrintable(desk.error.message));
  QCOMPARE(desk.trash(),(QHash<QString,QByteArray>{{original,"bare"},{path,"picture"}}));QVERIFY(!desk.listed(id));
 }
 // An original an older put.gd saved has no checksum: it's named before the person agrees, and it stays.
 void anOldOriginalIsNamedAndStays() {
  Desk desk;QVERIFY(desk.ready());const auto path=desk.write(desk.archive("shot.png"),"picture"),original=desk.write(desk.archive("shot-original.png"),"bare");
  auto op=desk.capture({Desk::item(path,"picture")});const auto id=op.items[0].artifact.id;op.sensitive["original"]=QJsonObject{{"status","saved"},{"paths",QJsonArray{original}}};desk.store(op);
  const auto prepared=desk.prepare({id});QCOMPARE(state(prepared,0,0),QString("trash"));QCOMPARE(state(prepared,0,1),QString("unchecked"));QCOMPARE(prepared["targets"].toArray()[0].toObject()["files"].toArray()[1].toObject()["path"].toString(),original);
  desk.confirm({id},prepared);QVERIFY2(!desk.error,qPrintable(desk.error.message));QCOMPARE(desk.read(original),QByteArray("bare"));QCOMPARE(desk.trash(),(QHash<QString,QByteArray>{{path,"picture"}}));
 }
 // Two items, one file: it stays for the other item, and goes once both are deleted, together or one by one.
 void aSharedFileStaysForTheOtherItem() {
  Desk desk;QVERIFY(desk.ready());const auto path=desk.write(desk.archive("shot.png"),"picture");
  const auto first=desk.capture({Desk::item(path,"picture")}).items[0].artifact.id,second=desk.capture({Desk::item(path,"picture")}).items[0].artifact.id,third=desk.capture({Desk::item(path,"picture")}).items[0].artifact.id;
  auto prepared=desk.prepare({first});QCOMPARE(state(prepared),QString("in_use"));desk.confirm({first},prepared);QVERIFY(!desk.error);
  QCOMPARE(desk.read(path),QByteArray("picture"));QVERIFY(!desk.listed(first)&&desk.listed(second));
  const auto result=desk.remove({second,third});QVERIFY2(!desk.error,qPrintable(desk.error.message));QCOMPARE(result["removed"].toInt(),2);QCOMPARE(desk.trash(),(QHash<QString,QByteArray>{{path,"picture"}}));
 }
 // put.gd stopped after the trash and before the line: the item is still there, and deleting it again finishes.
 void stoppedAfterTheTrashItCanBeDeletedAgain() {
  Desk desk;QVERIFY(desk.ready());const auto path=desk.write(desk.archive("shot.png"),"picture");const auto op=desk.capture({Desk::item(path,"picture")});const auto id=op.items[0].artifact.id;
  QVERIFY(QFile::moveToTrash(path));QVERIFY(!ArtifactStore(desk.d.filePath("data/artifacts")).remove(op.id));QVERIFY(desk.listed(id));
  const auto prepared=desk.prepare({id});QCOMPARE(state(prepared),QString("missing"));desk.confirm({id},prepared);QVERIFY2(!desk.error,qPrintable(desk.error.message));
  QVERIFY(!desk.listed(id));QCOMPARE(desk.trash(),(QHash<QString,QByteArray>{{path,"picture"}}));
 }
 // One file of several: the others keep their files, working copies and lines.
 void oneFileOfSeveralLeavesTheOthers() {
  Desk desk;QVERIFY(desk.ready());const auto one=desk.write(desk.archive("one.png"),"one"),two=desk.write(desk.archive("two.png"),"two");
  const auto op=desk.capture({Desk::item(one,"one"),Desk::item(two,"two")});const auto first=op.items[0].artifact.id,second=op.items[1].artifact.id;
  desk.remove({first});QVERIFY2(!desk.error,qPrintable(desk.error.message));QVERIFY(!desk.listed(first)&&desk.listed(second));QCOMPARE(desk.read(two),QByteArray("two"));
  QVERIFY(!QFileInfo::exists(desk.working(op.id)+"/"+first)&&QFileInfo::exists(desk.working(op.id)+"/"+second));
  desk.remove({second});QVERIFY(!desk.error);QVERIFY(!QFileInfo::exists(desk.working(op.id)));QCOMPARE(desk.trash().size(),2);
 }
 void anItemInTheAlbumIsRefusedByName() {
  Desk desk;QVERIFY(desk.ready());const auto path=desk.write(desk.archive("shot.png"),"picture");const auto op=desk.capture({Desk::item(path,"picture")});const auto id=op.items[0].artifact.id;QString title="Kitchen plans";
  desk.history->setDraftHold([&]{return QJsonObject{{"title",title},{"ids",QJsonArray{id}},{"operations",QJsonArray{op.id}}};});
  desk.prepare({id});QCOMPARE(desk.error.code,QString("history_in_album"));QVERIFY(desk.error.message.contains("Kitchen plans"));title.clear();desk.prepare({id});QCOMPARE(desk.error.code,QString("history_in_album"));
  // Added after the question was asked: refused as well.
  bool held=false;desk.history->setDraftHold([&]{return held?QJsonObject{{"ids",QJsonArray{id}}}:QJsonObject{};});const auto prepared=desk.prepare({id});QVERIFY(!desk.error);held=true;desk.confirm({id},prepared);
  QCOMPARE(desk.error.code,QString("history_in_album"));QCOMPARE(desk.read(path),QByteArray("picture"));QVERIFY(desk.listed(id));
 }
 // Which command an item gets: Delete… exactly where nothing of it can be deleted online.
 void onlyWhatCannotBeDeletedOnlineIsOffered_data() {
  QTest::addColumn<QString>("upload");QTest::addColumn<QString>("remote");QTest::addColumn<bool>("hostDeletes");QTest::addColumn<bool>("offered");QTest::addColumn<bool>("onlineStays");
  QTest::newRow("only saved")<<"local_only"<<"not_requested"<<true<<true<<false;QTest::newRow("failed")<<"failed"<<"not_requested"<<true<<true<<false;QTest::newRow("cancelled")<<"cancelled"<<"not_requested"<<true<<true<<false;
  QTest::newRow("skipped")<<"skipped"<<"not_requested"<<true<<true<<false;QTest::newRow("uploaded")<<"uploaded"<<"not_requested"<<true<<false<<false;QTest::newRow("host can't delete")<<"uploaded"<<"not_requested"<<false<<true<<true;
  QTest::newRow("deleted online")<<"uploaded"<<"removed"<<true<<true<<false;QTest::newRow("missing online")<<"uploaded"<<"already_missing"<<true<<true<<false;QTest::newRow("may be online")<<"unknown"<<"not_requested"<<true<<false<<false;
  QTest::newRow("deletion unclear")<<"uploaded"<<"unknown"<<true<<false<<false;QTest::newRow("version kept")<<"uploaded"<<"hidden_version_retained"<<true<<false<<false;
 }
 void onlyWhatCannotBeDeletedOnlineIsOffered() {
  QFETCH(QString,upload);QFETCH(QString,remote);QFETCH(bool,hostDeletes);QFETCH(bool,offered);QFETCH(bool,onlineStays);
  Desk desk;QVERIFY(desk.ready());desk.provider->allowDelete=hostDeletes;const auto path=desk.write(desk.archive("shot.png"),"picture");auto item=Desk::item(path,"picture");item.uploadStatus=upload;item.remoteStatus=remote;
  if(upload=="uploaded"){item.receipt.destination={"opaque","test","revision",QJsonObject{{"workspace","fixture-workspace"}},QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}};item.receipt.objectReference={{"format",1},{"fileId","object"}};item.receipt.publicationId="publication";item.receipt.concurrencyToken="token";item.receipt.directUrl="https://example.invalid/shot";}
  const auto op=desk.capture({item});const auto id=item.artifact.id;const auto record=desk.ask([&](JsonReply reply){desk.history->detail(id,std::move(reply));});QCOMPARE(record["localDeletable"].toBool(),offered);
  const auto prepared=desk.prepare({id});QCOMPARE(desk.error.code,offered?QString{}:QString("delete_target_invalid"));if(!offered){QCOMPARE(desk.read(path),QByteArray("picture"));return;}
  QCOMPARE(prepared["targets"].toArray()[0].toObject()["onlineCopyStays"].toBool(),onlineStays);desk.confirm({id},prepared);QVERIFY2(!desk.error,qPrintable(desk.error.message));
  QCOMPARE(desk.trash().size(),1);QVERIFY(!desk.listed(id));QCOMPARE(desk.provider->deletes.load(),0);
 }
 // An album keeps the working copies of an operation's other items, and one being shared keeps the item itself.
 void whatAnAlbumNeedsStays() {
  Desk desk;QVERIFY(desk.ready());const auto one=desk.write(desk.archive("one.png"),"one"),two=desk.write(desk.archive("two.png"),"two");
  const auto op=desk.capture({Desk::item(one,"one"),Desk::item(two,"two")});const auto first=op.items[0].artifact.id,second=op.items[1].artifact.id;
  desk.history->setDraftHold([&]{return QJsonObject{{"title",""},{"ids",QJsonArray{first}},{"operations",QJsonArray{op.id}}};});desk.ops->pinSources({op.id});
  QVERIFY(!HistoryStore(desk.ops->databasePath()).forget({first},{}));
  desk.ops->pinSources({op.id});desk.prepare({second});QCOMPARE(desk.error.code,QString("history_busy"));desk.ops->unpinSources({op.id});
  desk.remove({second});QVERIFY2(!desk.error,qPrintable(desk.error.message));QVERIFY(!desk.listed(second));
  QVERIFY(!QFileInfo::exists(desk.working(op.id)+"/"+second)&&QFileInfo::exists(desk.working(op.id)+"/"+first));
 }
 // While an operation runs, or its file is open in the editor, its item is refused.
 void aRunningItemIsRefused() {
  Desk desk;QVERIFY(desk.ready());const auto path=desk.write(desk.archive("shot.png"),"picture");const auto op=desk.capture({Desk::item(path,"picture")});const auto id=op.items[0].artifact.id;
  const auto prepared=desk.prepare({id});QVERIFY(!desk.error);QVERIFY(desk.ops->holdOperation(op.id));desk.confirm({id},prepared);QCOMPARE(desk.error.code,QString("history_busy"));
  QCOMPARE(desk.read(path),QByteArray("picture"));QVERIFY(desk.listed(id));desk.ops->releaseOperation(op.id);desk.confirm({id},prepared);QVERIFY2(!desk.error,qPrintable(desk.error.message));
 }
};
QTEST_GUILESS_MAIN(LocalDelete)
#include "test_local_delete.moc"

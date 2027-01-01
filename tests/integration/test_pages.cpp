#include "fixtures/U2Fixtures.h"
#include "fixtures/Waits.h"
#include "app/PageService.h"
#include "core/HistoryStore.h"
#include "encrypt/EncryptPage.h"
#include "encrypt/PageBundle.h"
#include "secrets/CredentialStore.h"
#include "storage/dav/DavProvider.h"
#include "storage/dav/DavCommon.h"
#include "storage/proton/ProtonProvider.h"
#include <QBuffer>
#include <QCryptographicHash>
#include <QDirIterator>
#include <QImage>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QtEndian>
#include <QTemporaryDir>
#include <thread>
using namespace putgd;using namespace putgd::test;
// Share as one page (#2179) through the resident's real pipeline and the real putgd-cli page job. Each test guards
// a failure that would be silent and costly: a page sent with an item the user didn't see, a redaction undone, a
// page that can't open shared anyway, sources cleaned away under a draft, a plain page recorded as encrypted.
namespace {
// A destination that keeps what it was sent, by name.
class KeepingProvider final:public StorageProvider {
public:
 QString linkBase=QStringLiteral("https://files.example.invalid/f/");
 OpaqueProvider storage;mutable QMutex mutex;QHash<QString,QByteArray> files;QString pageUnavailable;int failNext=0;
 ProviderCapabilities capabilities(const Destination& d) const override {auto c=storage.capabilities(d);c.encryptUnavailable.clear();c.encryptSplit=false;c.pageUnavailable=pageUnavailable;return c;}
 QString serializationKey(const Destination& d,const QJsonObject& o,const QString& n) const override {return storage.serializationKey(d,o,n);}
 Error validateSettings(const QJsonObject& s) const override {return storage.validateSettings(s);}
 void checkName(const Destination& d,const QString& n,std::function<void(NameCheck)> cb,std::shared_ptr<std::atomic_bool> c={}) override {storage.checkName(d,n,cb,c);}
 void upload(const UploadRequest& r,std::function<void(UploadResult)> cb) override {
  {QMutexLocker lock(&mutex);if(failNext>0){--failNext;cb({"failed",{},{"fixture_failed","Synthetic failure",{}}});return;}}
  QFile file(r.artifact.path);QByteArray bytes;if(file.open(QIODevice::ReadOnly))bytes=file.readAll();
  storage.upload(r,[this,r,bytes,cb](UploadResult result){if(result.status=="uploaded"){QMutexLocker lock(&mutex);files.insert(r.candidate,bytes);result.receipt.directUrl=linkBase+r.candidate;}cb(result);});
 }
 void stat(const StorageReceipt& r,std::function<void(StatResult)> cb) override {storage.stat(r,cb);}
 void reconcile(const UploadRequest& r,std::function<void(StatResult)> cb) override {storage.reconcile(r,cb);}
 void remove(const DeleteRequest& r,DurableCheckpoint d,std::function<void(DeleteResult)> cb) override {storage.remove(r,d,cb);}
 QByteArray file(const QString& name) const {QMutexLocker lock(&mutex);return files.value(name);}
 int count() const {QMutexLocker lock(&mutex);return int(files.size());}
};
// A small real PNG; each fill gives other bytes of the same size.
QByteArray png(char fill) {QImage image(16,16,QImage::Format_RGB32);image.fill(QColor(uchar(fill),uchar(fill)/2,uchar(fill)/3));QByteArray out;QBuffer buffer(&out);buffer.open(QIODevice::WriteOnly);image.save(&buffer,"PNG");return out;}
QByteArray read(const QString& path) {QFile file(path);return file.open(QIODevice::ReadOnly)?file.readAll():QByteArray();}
void write(const QString& path,const QByteArray& bytes) {QFile file(path);if(file.open(QIODevice::WriteOnly|QIODevice::Truncate))file.write(bytes);}
// The same size, other bytes: what a size check alone can't see.
// Retained artifacts are read-only; the change is made as another program would, and must have happened.
bool change(const QString& path) {
 const auto before=read(path);if(before.isEmpty())return false;auto bytes=before;bytes[bytes.size()/2]=char(bytes[bytes.size()/2]^0x5a);
 const auto permissions=QFile::permissions(path);QFile::setPermissions(path,permissions|QFile::WriteOwner);write(path,bytes);QFile::setPermissions(path,permissions);
 const auto after=read(path);return after.size()==before.size()&&after!=before;
}
struct Fixture {
 QTemporaryDir dir;ProviderRegistry registry;std::shared_ptr<KeepingProvider> provider=std::make_shared<KeepingProvider>();
 std::unique_ptr<SettingsService> settings;Source source;std::unique_ptr<OperationService> operations;std::unique_ptr<PageService> pages;
 explicit Fixture(bool keepLocal=false) {
  registry.add("opaque",provider);
  settings=std::make_unique<SettingsService>(dir.filePath("config.json"),[this](auto id,auto value){return registry.validate(id,value);});
  auto doc=configuration(dir.path());auto archive=doc["archive"].toObject();archive["keepUploads"]=keepLocal;doc["archive"]=archive;
  if(!settings->save(doc,{}))qFatal("settings");
  operations=std::make_unique<OperationService>(dir.filePath("data"),*settings,registry,source);
  operations->setEncryptHelperForTesting(QStringLiteral(PUTGD_CLI_PATH));
  operations->setEncryptHooks([](const QString&,const QJsonObject&){return QJsonObject{{"state","passed"}};},[](const QString&,const QJsonObject&){return QString();});
  pages=std::make_unique<PageService>(*operations);
 }
 Operation wait(const QString& id) {
  HistoryStore journal(operations->databasePath());
  (void)waitFor([&]{return !journal.operation(id).active()&&operations->diagnostics()["activeOperations"].toInt()==0;},120000);
  return journal.operation(id);
 }
 // One uploaded file; answers its History ID.
 QString upload(const QString& name,const QByteArray& bytes) {
  const auto path=fixture(dir.path(),name,bytes);QString id;
  operations->uploadFiles({path},"test",{},[&](Error e,QJsonObject r){id=e?"error:"+e.code:r["operationId"].toString();},"report",{});
  if(!waitFor([&]{return !id.isEmpty();},10000)||id.startsWith("error:"))return {};
  const auto op=wait(id);return op.items.isEmpty()?QString():op.items.first().artifact.id;
 }
 std::pair<Error,QString> share(const QJsonObject& params) {
  Error error;QString id;bool done=false;
  pages->share(params,[&](Error e,QJsonObject r){error=e;id=r.value("operationId").toString();done=true;});
  (void)waitFor([&]{return done;},20000);return {error,id};
 }
 QJsonObject call(const std::function<void(JsonReply)>& method) {QJsonObject out;bool done=false;method([&](Error e,QJsonObject r){out=e?QJsonObject{{"error",e.code}}:r;done=true;});(void)waitFor([&]{return done;},20000);return out;}
 QJsonObject detail(const QString& id) {HistoryStore journal(operations->databasePath());return journal.detail(id);}
 QString artifactPath(const QString& historyId) {
  HistoryStore journal(operations->databasePath());const auto op=journal.operation(journal.detail(historyId).value("operationId").toString());
  for(const auto& item:op.items)if(item.artifact.id==historyId)return item.artifact.path;return {};
 }
};
}
class PagesTest:public QObject {
 Q_OBJECT
private slots:
 void initTestCase() {QVERIFY(QFileInfo(QStringLiteral(PUTGD_CLI_PATH)).isExecutable());}
 // A plain page is one ordinary upload under a random .html name, never recorded as encrypted, and Keep a local
 // copy never archives it (its items have their own local copies).
 void plainPageUploadsOnceUnderARandomNameAndIsNeverArchived() {
  Fixture f(true);PUTGD_TRY_VERIFY(f.operations->ready());
  const auto first=f.upload("one.png",png('a')),second=f.upload("two.png",png('b'));QVERIFY(!first.isEmpty()&&!second.isEmpty());
  QStringList archived;for(QDirIterator it(f.dir.filePath("archive"),QDir::Files,QDirIterator::Subdirectories);it.hasNext();)archived.append(it.next());
  const auto before=f.provider->count();
  const auto [error,id]=f.share({{"items",QJsonArray{QJsonObject{{"historyId",first},{"caption","Open Settings."}},QJsonObject{{"historyId",second}}}},{"title","Reset a destination"},{"encrypt",QJsonObject{{"enabled",false}}}});
  QVERIFY2(!error,qPrintable(error.message));
  const auto op=f.wait(id);QCOMPARE(op.stateName(),QString("completed"));QCOMPARE(op.action,QString("page"));QCOMPARE(op.items.size(),1);
  const auto item=op.items.first();
  QCOMPARE(f.provider->count(),before+1);
  QVERIFY2(QRegularExpression("^[A-Za-z0-9]{12}\\.html$").match(item.candidate).hasMatch(),qPrintable(item.candidate));
  QCOMPARE(f.provider->file(item.candidate),read(item.uploadArtifact().path));
  // What went up shows the title, both items in the order chosen, and the caption: read back from the uploaded page
  // (viewer, plain data: u32 meta length, meta, bundle), as a recipient's browser reads it.
  {encrypt::ParsedPage parsed;QVERIFY(!encrypt::parsePage(f.provider->file(item.candidate),parsed));QCOMPARE(int(parsed.form),int(encrypt::PageForm::Plain));
   const auto plain=QByteArray::fromBase64(parsed.base64);QVERIFY(plain.size()>4);const auto meta=qFromBigEndian<quint32>(plain.constData());
   QBuffer bundle;bundle.setData(plain.mid(4+meta));QVERIFY(bundle.open(QIODevice::ReadOnly));encrypt::PageManifest shown;QVERIFY(!encrypt::readPageBundleHead(bundle,bundle.size(),shown));
   QCOMPARE(shown.title,QString("Reset a destination"));QCOMPARE(shown.items.size(),2);
   QCOMPARE(shown.items[0].name,PageService::pageName(f.detail(first),f.settings->snapshot()));QCOMPARE(shown.items[0].caption,QString("Open Settings."));
   QCOMPARE(shown.items[1].name,PageService::pageName(f.detail(second),f.settings->snapshot()));QCOMPARE(shown.items[1].caption,QString());
   QVERIFY(shown.items[0].name!=shown.items[1].name);}
  const auto record=f.detail(item.artifact.id);
  QCOMPARE(record.value("mime").toString(),QString("application/vnd.putgd.page"));QCOMPARE(record.value("name").toString(),QString("Reset a destination"));
  QVERIFY(!record.value("encrypted").toBool());QVERIFY(!record.contains("encrypt"));QVERIFY(!record.value("page").toObject().value("encrypted").toBool());
  QVERIFY(!record.value("page").toObject().contains("file"));
  QVERIFY(item.local.status!="saved");
  QStringList after;for(QDirIterator it(f.dir.filePath("archive"),QDir::Files,QDirIterator::Subdirectories);it.hasNext();)after.append(it.next());
  QCOMPARE(after,archived);
 }
 // An item that changed after Share (same size, other bytes) uploads nothing, and the failure names it.
 void itemChangedAfterShareUploadsNothing() {
  Fixture f;PUTGD_TRY_VERIFY(f.operations->ready());
  const auto first=f.upload("one.png",png('a')),second=f.upload("clip.png",png('b'));
  QVERIFY(change(f.artifactPath(second)));
  const auto before=f.provider->count();
  const auto [error,id]=f.share({{"items",QJsonArray{QJsonObject{{"historyId",first}},QJsonObject{{"historyId",second}}}}});QVERIFY2(!error,qPrintable(error.message));
  const auto op=f.wait(id);
  QCOMPARE(op.stateName(),QString("failed"));QCOMPARE(op.error.code,QString("page_item_changed"));
  QVERIFY2(op.error.message.contains("Item 2 (clip.png)"),qPrintable(op.error.message));
  const auto recovery=op.error.details.value("recovery").toObject();
  QCOMPARE(recovery.value("reason").toString(),QString("Item 2 (clip.png) changed after you selected Share, so the upload didn't start."));
  QCOMPARE(recovery.value("nextStep").toString(),QString("Select Edit album to fix it."));
  QCOMPARE(op.error.message,recovery.value("reason").toString()+" "+recovery.value("nextStep").toString());
  QCOMPARE(f.provider->count(),before);
 }
 // Retry sends the page that was built, byte for byte, and never builds it again: a source changed since
 // can't change a page that failed to upload.
 void retrySendsTheSamePageBytes() {
  Fixture f;PUTGD_TRY_VERIFY(f.operations->ready());
  const auto first=f.upload("one.png",png('a'));const auto before=f.provider->count();
  f.provider->failNext=1;
  const auto [error,id]=f.share({{"items",QJsonArray{QJsonObject{{"historyId",first},{"caption","Step one."}}}}});QVERIFY2(!error,qPrintable(error.message));
  auto op=f.wait(id);QCOMPARE(op.items.first().uploadStatus,QString("failed"));
  const auto built=op.items.first().uploadArtifact();const auto bytes=read(built.path);QVERIFY(!bytes.isEmpty());
  QVERIFY(change(f.artifactPath(first)));
  Error retried;bool done=false;f.operations->retry(id,[&](Error e,QJsonObject){retried=e;done=true;});PUTGD_TRY_VERIFY(done);QVERIFY2(!retried,qPrintable(retried.message));
  op=f.wait(id);QCOMPARE(op.items.first().uploadStatus,QString("uploaded"));
  QCOMPARE(op.items.first().uploadArtifact().id,built.id);QCOMPARE(f.provider->file(op.items.first().candidate),bytes);QCOMPARE(f.provider->count(),before+1);
 }
 // #2436: an album whose destination answers with a plain http link elsewhere is uploaded but its link isn't given out.
 void albumOnPlainHttpIsNotGivenOut() {
  Fixture f;PUTGD_TRY_VERIFY(f.operations->ready());
  const auto first=f.upload("one.png",png('a'));f.provider->linkBase=QStringLiteral("http://files.example.invalid/f/");
  const auto [error,id]=f.share({{"items",QJsonArray{QJsonObject{{"historyId",first},{"caption","Step one."}}}}});QVERIFY2(!error,qPrintable(error.message));
  const auto op=f.wait(id);const auto item=op.items.first();
  QCOMPARE(item.uploadStatus,QString("uploaded"));QVERIFY(!item.linkAvailable());QVERIFY(item.link().isEmpty());
  QCOMPARE(item.error.code,QString("page_link_insecure"));QVERIFY2(item.error.message.contains("didn't give out this album"),qPrintable(item.error.message));
 }
 // Cleanup can't take a draft's sources, and a pin is not a hold: Retry and Forget key on the source still work.
 void cleanupKeepsTheDraftsSources() {
  Fixture f;PUTGD_TRY_VERIFY(f.operations->ready());
  const auto first=f.upload("one.png",png('a'));const auto path=f.artifactPath(first);QVERIFY(QFileInfo::exists(path));
  const auto sourceOperation=f.detail(first).value("operationId").toString();
  auto added=f.call([&](JsonReply r){f.pages->addToDraft({first},r);});QCOMPARE(added.value("added").toInt(),1);
  // Pinned by the time the add is answered: a cleanup that starts right after can't take it.
  QVERIFY(f.operations->pinnedSources().contains(sourceOperation));
  QVERIFY(!f.call([&](JsonReply r){f.operations->cleanup(r);}).contains("error"));
  QVERIFY(QFileInfo::exists(path));
  QVERIFY(f.operations->holdOperation(sourceOperation));f.operations->releaseOperation(sourceOperation);
  QCOMPARE(f.call([&](JsonReply r){f.operations->retry(sourceOperation,r);}).value("error").toString(),QString());
  (void)f.wait(sourceOperation);
  QVERIFY(!f.call([&](JsonReply r){f.pages->draft("discard",{},r);}).contains("error"));
  PUTGD_TRY_VERIFY(!f.operations->pinnedSources().contains(sourceOperation));
  QVERIFY(!f.call([&](JsonReply r){f.operations->cleanup(r);}).contains("error"));
  QVERIFY(!QFileInfo::exists(path));
 }
 // #2179 round 6: Share and Discard of the draft name the revision the person saw (expectRevision). When another
 // writer moved the draft on, both are refused and nothing is shared or emptied; a caller that names none keeps the old
 // behaviour. Otherwise a page holds, or a discard throws away, content nobody looked at.
 void shareAndDiscardOfAMovedDraftAreRefused() {
  Fixture f;PUTGD_TRY_VERIFY(f.operations->ready());
  const auto first=f.upload("one.png",png('a'));
  const auto get=[&]{return f.call([&](JsonReply r){f.pages->draft("get",{},r);});};
  const auto seen=get().value("revision").toDouble();
  QVERIFY(!f.call([&](JsonReply r){f.pages->draft("set",{{"draft",QJsonObject{{"title","Seen"},{"rows",QJsonArray{QJsonObject{{"historyId",first}}}}}},{"revision",seen}},r);}).contains("error"));
  const auto saw=get().value("revision").toDouble();
  // Another writer moves it on.
  QVERIFY(!f.call([&](JsonReply r){f.pages->draft("set",{{"draft",QJsonObject{{"title","Theirs"},{"rows",QJsonArray{QJsonObject{{"historyId",first}}}}}},{"revision",saw}},r);}).contains("error"));
  const auto before=f.provider->count();
  const auto [error,id]=f.share({{"fromDraft",true},{"expectRevision",saw}});
  QCOMPARE(error.code,QString("page_draft_conflict"));QVERIFY(id.isEmpty());QCOMPARE(f.provider->count(),before);
  QCOMPARE(f.call([&](JsonReply r){f.pages->draft("discard",{{"expectRevision",saw}},r);}).value("error").toString(),QString("page_draft_conflict"));
  QCOMPARE(get().value("draft").toObject().value("title").toString(),QString("Theirs"));
  // At the revision it now is, Discard empties it; and one that names no revision still empties whatever is there.
  const auto now=get().value("revision").toDouble();
  QVERIFY(!f.call([&](JsonReply r){f.pages->draft("discard",{{"expectRevision",now}},r);}).contains("error"));
  QVERIFY(get().value("draft").toObject().value("rows").toArray().isEmpty());
  QVERIFY(!f.call([&](JsonReply r){f.pages->draft("set",{{"draft",QJsonObject{{"title","Again"}}},{"revision",get().value("revision").toDouble()}},r);}).contains("error"));
  QVERIFY(!f.call([&](JsonReply r){f.pages->draft("discard",{},r);}).contains("error"));
  QCOMPARE(get().value("draft").toObject().value("title").toString(),QString());
 }
 // #2179 CodeRabbit: Share names the destination as the window showed it (its fingerprint). One changed before admission
 // (another workspace or bucket) is refused like a changed draft, never sent there; unchanged, the share goes ahead.
 void aShareToAChangedDestinationIsRefused() {
  Fixture f;PUTGD_TRY_VERIFY(f.operations->ready());
  const auto first=f.upload("one.png",png('a'));
  const auto get=[&]{return f.call([&](JsonReply r){f.pages->draft("get",{},r);});};
  QVERIFY(!f.call([&](JsonReply r){f.pages->draft("set",{{"draft",QJsonObject{{"rows",QJsonArray{QJsonObject{{"historyId",first}}}}}},{"revision",get().value("revision").toDouble()}},r);}).contains("error"));
  const auto fingerprintOf=[&]{for(const auto& v:get().value("destinations").toArray())if(v.toObject().value("profileId")=="test")return v.toObject().value("fingerprint").toString();return QString();};
  const auto shown=fingerprintOf();QVERIFY(!shown.isEmpty());
  const auto entered=std::make_shared<std::atomic_bool>(false);const auto released=std::make_shared<std::atomic_bool>(false);
  f.pages->setAdmissionGateForTesting([entered,released]{entered->store(true);for(int i=0;i<2000&&!released->load();++i)std::this_thread::sleep_for(std::chrono::milliseconds(10));});
  auto ungate=qScopeGuard([&]{released->store(true);f.pages->setAdmissionGateForTesting({});});
  const auto before=f.provider->count();
  Error shareError;QString operation;bool done=false;
  f.pages->share({{"fromDraft",true},{"expectRevision",get().value("revision").toDouble()},{"profileId","test"},{"destinationFingerprint",shown}},[&](Error e,QJsonObject r){shareError=e;operation=r.value("operationId").toString();done=true;});
  PUTGD_TRY_VERIFY(entered->load());
  // The destination is edited while the items are checked.
  {auto doc=f.settings->document();auto profiles=doc.value("profiles").toArray();auto profile=profiles[0].toObject();profile["settings"]=QJsonObject{{"workspace","another-workspace"}};profiles[0]=profile;doc["profiles"]=profiles;
   QVERIFY(f.settings->save(doc,f.settings->revision()));}
  QVERIFY(fingerprintOf()!=shown);
  released->store(true);
  PUTGD_TRY_VERIFY(done);QCOMPARE(shareError.code,QString("page_draft_conflict"));QVERIFY(operation.isEmpty());
  PUTGD_COMPARE_STEADY(f.provider->count(),before,300);QCOMPARE(f.operations->diagnostics()["activeOperations"].toInt(),0);
  f.pages->setAdmissionGateForTesting({});
  const auto [error,id]=f.share({{"fromDraft",true},{"expectRevision",get().value("revision").toDouble()},{"profileId","test"},{"destinationFingerprint",fingerprintOf()}});
  QVERIFY2(!error,qPrintable(error.message));QCOMPARE(f.wait(id).stateName(),QString("completed"));
 }
 // Edit as new page of a page that held an item redacted takes that item from the page's own bundle or covered copy,
 // never from the unredacted original, even when only the original is left (then the row has no copy).
 void editAsNewPageNeverBringsBackTheOriginal() {
  Fixture f;PUTGD_TRY_VERIFY(f.operations->ready());
  const auto original=f.upload("secret.png",png('s'));QVERIFY(QFileInfo::exists(f.artifactPath(original)));
  const auto sourceOperation=f.detail(original).value("operationId").toString();
  // A built page that holds the item covered: its retained bundle and its covered copy sit in its own folder.
  Operation page;page.id=QUuid::createUuid().toString(QUuid::WithoutBraces);page.action="page";page.settings=f.settings->snapshot();page.created=QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
  const auto folder=f.dir.filePath("data/artifacts/"+page.id);QVERIFY(QDir().mkpath(folder));
  const auto covered=png('#');const auto coveredPath=folder+"/"+QUuid::createUuid().toString(QUuid::WithoutBraces);write(coveredPath,covered);
  const auto coveredSha=QString::fromLatin1(QCryptographicHash::hash(covered,QCryptographicHash::Sha256).toHex());
  const QJsonObject manifest{{"v",1},{"title",""},{"items",QJsonArray{QJsonObject{{"name","secret.png"},{"type","image/png"},{"size",double(covered.size())},{"caption",""}}}}};
  const auto manifestBytes=OperationService::pageManifestBytes(manifest);
  QByteArray bundle(4,'\0');for(int i=0;i<4;++i)bundle[i]=char((manifestBytes.size()>>(24-8*i))&0xff);bundle+=manifestBytes+covered;
  const auto bundlePath=folder+"/"+QUuid::createUuid().toString(QUuid::WithoutBraces);write(bundlePath,bundle);
  OperationItem item;item.artifact.id=QUuid::createUuid().toString(QUuid::WithoutBraces);item.artifact.name="Page · 1 item";item.artifact.mime="application/vnd.putgd.page";item.artifact.category="other";item.uploadStatus="failed";
  item.artifact.path=bundlePath;item.artifact.bytes=bundle.size();
  item.page={{"manifest",manifest},{"file",QJsonObject{{"id","built"},{"path",folder+"/built"},{"bytes",1.0}}},{"built",true},
   {"items",QJsonArray{QJsonObject{{"historyId",original},{"operationId",sourceOperation},{"sha256",coveredSha},{"bytes",double(covered.size())},{"name","secret.png"},{"type","image/png"},{"covered",true},{"path",coveredPath}}}},{"encrypted",false},{"contentBytes",double(bundle.size())}};
  page.items={item};page.restore(OperationState::Failed);
  {HistoryStore journal(f.operations->databasePath());QVERIFY(!journal.saveOperation(page));}
  const QJsonObject draft{{"title",""},{"rows",QJsonArray{QJsonObject{{"historyId",original},{"caption",""},{"name","secret.png"},{"type","image/png"},{"bytes",double(covered.size())},{"sha256",coveredSha},{"pageSource",item.artifact.id}}}},{"fromPage",item.artifact.id},{"editKind","editAsNew"}};
  const auto setDraft=[&]{const auto revision=f.call([&](JsonReply r){f.pages->draft("get",{},r);}).value("revision").toDouble();
   return f.call([&](JsonReply r){f.pages->draft("set",{{"draft",draft},{"revision",revision}},r);}).value("rows").toArray().first().toObject();};
  // The covered copy is gone, but the page's own bundle still holds the redacted bytes: the row has them, and the
  // new page takes exactly those bytes into its own folder, never the original's.
  QVERIFY(QFile::remove(coveredPath));
  // The original has a preview; a row the page holds redacted never shows it (a redaction undone on screen).
  QVERIFY(QFileInfo::exists(f.detail(original).value("previewPath").toString()));
  {const auto kept=setDraft();QVERIFY(kept.value("available").toBool());QVERIFY(!kept.contains("previewPath"));}
  {
   const auto [error,id]=f.share({{"fromDraft",true}});QVERIFY2(!error,qPrintable(error.message));
   const auto shared=f.wait(id);const auto entry=shared.items.first().page.value("items").toArray().first().toObject();
   QVERIFY(entry.value("covered").toBool());QCOMPARE(entry.value("sha256").toString(),coveredSha);
   QVERIFY(entry.value("path").toString().startsWith(f.dir.filePath("data/artifacts/"+id)));
   QCOMPARE(read(entry.value("path").toString()),covered);
  }
  // With the bundle gone too, the row has no copy, though the unredacted original is still there, and Share refuses it.
  QVERIFY(QFile::remove(bundlePath));
  const auto row=setDraft();
  QVERIFY(!row.value("available").toBool());QCOMPARE(row.value("reason").toString(),QString("covered_gone"));QVERIFY(!row.contains("previewPath"));
  const auto before=f.provider->count();
  const auto [error,id]=f.share({{"fromDraft",true}});
  QCOMPARE(error.code,QString("page_item_unavailable"));QVERIFY(id.isEmpty());QCOMPARE(f.provider->count(),before);
 }
 // A destination type whose links can't open a page refuses before anything is built or sent.
 // Council 2026-12-02, albums from images on this computer. Each image is copied and hashed into put.gd's own private
 // folder; the draft names the copy and its SHA-256, never the file. A copy goes exactly when the saved draft stops
 // naming it (Remove, a set that drops its row, Discard), and a copy a crash left behind goes at startup. Otherwise an
 // album could share bytes the user removed, keep their images forever, or lose an image still on the draft.
 void albumImagesAreCopiedAndTheirCopiesGoWithTheDraft() {
  Fixture f;PUTGD_TRY_VERIFY(f.operations->ready());
  const auto sha=[](const QByteArray& bytes){return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());};
  const auto a=fixture(f.dir.path(),"a.png",png('a')),b=fixture(f.dir.path(),"b.png",png('b')),notes=fixture(f.dir.path(),"notes.txt","plain text, not an image");
  const auto empty=f.dir.filePath("empty.png");write(empty,{});QVERIFY(QFileInfo(empty).isFile());QVERIFY(QDir(f.dir.path()).mkdir("folder"));
  const QDir copies(f.pages->copiesFolder());const auto files=[&]{return copies.entryList(QDir::Files|QDir::Hidden|QDir::System);};
  // The same path twice in one add goes in once; what isn't an image is left out by name.
  auto added=f.call([&](JsonReply r){f.pages->addImages({a,a,b,notes,empty,f.dir.filePath("folder"),f.dir.filePath("missing.png")},r);});
  QVERIFY2(!added.contains("error"),qPrintable(added.value("error").toString()));QCOMPARE(added.value("added").toInt(),2);
  QHash<QString,QString> reasons;for(const auto& v:added.value("leftOut").toArray())reasons.insert(v.toObject().value("name").toString(),v.toObject().value("reason").toString());
  QCOMPARE(reasons,(QHash<QString,QString>{{"notes.txt","not_image"},{"empty.png","empty"},{"folder","folder"},{"missing.png","unreadable"}}));
  auto draft=added.value("draft").toObject();auto rows=draft.value("rows").toArray();QCOMPARE(rows.size(),2);
  QVERIFY(!QJsonDocument(draft).toJson().contains(f.dir.path().toUtf8()));
  for(int i=0;i<2;++i){const auto row=rows[i].toObject();const auto bytes=i?png('b'):png('a');
   QVERIFY(!row.contains("historyId")&&!row.contains("path"));QCOMPARE(row.value("sha256").toString(),sha(bytes));QCOMPARE(read(copies.filePath(row.value("copyId").toString())),bytes);
   QCOMPARE(QFile::permissions(copies.filePath(row.value("copyId").toString()))&(QFile::ReadGroup|QFile::ReadOther|QFile::WriteGroup|QFile::WriteOther),QFile::Permissions());}
  QCOMPARE(files().size(),2);QCOMPARE(QFile::permissions(copies.path())&(QFile::ReadGroup|QFile::ReadOther|QFile::ExeGroup|QFile::ExeOther),QFile::Permissions());
  // Nothing is uploaded and nothing reaches History before Share.
  QCOMPARE(f.provider->count(),0);
  // A later add of the same file is a row of its own, with its own copy.
  added=f.call([&](JsonReply r){f.pages->addImages({a},r);});rows=added.value("draft").toObject().value("rows").toArray();QCOMPARE(rows.size(),3);QCOMPARE(files().size(),3);
  // A set that drops a row deletes exactly that row's copy.
  draft=added.value("draft").toObject();const auto dropped=rows[1].toObject().value("copyId").toString();rows.removeAt(1);draft["rows"]=rows;
  const auto set=f.call([&](JsonReply r){f.pages->draft("set",{{"draft",draft},{"revision",added.value("revision")}},r);});QVERIFY2(!set.contains("error"),qPrintable(set.value("error").toString()));
  QCOMPARE(files().size(),2);QVERIFY(!files().contains(dropped));
  // A copy a crash left behind (made, never in a saved draft) goes when put.gd starts; the saved draft's stay.
  write(copies.filePath(QString(32,'f')),png('z'));QCOMPARE(files().size(),3);
  f.pages.reset();f.pages=std::make_unique<PageService>(*f.operations);
  QCOMPARE(files().size(),2);QVERIFY(!files().contains(QString(32,'f')));
  QVERIFY(f.call([&](JsonReply r){f.pages->draft("get",{},r);}).value("rows").toArray().first().toObject().value("available").toBool());
  // Sol C2: a draft file that can't be read whole (cut short, not an object, too big) sweeps nothing at startup; once
  // it reads again, its copies are still there.
  {const auto path=QFileInfo(f.operations->databasePath()).absolutePath()+"/page-draft.json";const auto saved=read(path);QVERIFY(!saved.isEmpty());
   write(copies.filePath(QString(32,'e')),png('y'));
   for(const auto& damaged:{saved.left(saved.size()/2),QByteArray("[]"),QByteArray("{\"revision\":3,\"draft\":[]}"),saved+QByteArray(4*1024*1024,' ')}){
    write(path,damaged);f.pages.reset();f.pages=std::make_unique<PageService>(*f.operations);QCOMPARE(files().size(),3);}
   write(path,saved);f.pages.reset();f.pages=std::make_unique<PageService>(*f.operations);QCOMPARE(files().size(),2);
   QVERIFY(f.call([&](JsonReply r){f.pages->draft("get",{},r);}).value("rows").toArray().first().toObject().value("available").toBool());}
  // Discard deletes the rest.
  QVERIFY(!f.call([&](JsonReply r){f.pages->draft("discard",{},r);}).contains("error"));QVERIFY(files().isEmpty());
 }
 // Council 2026-12-02: page.draft set is open to agents. A row may name only a copy put.gd made, at the SHA-256 it
 // recorded: never a path, a parent folder, another file or a copy it doesn't have. Otherwise an agent could publish
 // any file the user can read.
 void aDraftSetCanNeverNameAFile() {
  Fixture f;PUTGD_TRY_VERIFY(f.operations->ready());
  const auto a=fixture(f.dir.path(),"a.png",png('a'));const auto secret=fixture(f.dir.path(),"secret.png",png('s'));
  const auto added=f.call([&](JsonReply r){f.pages->addImages({a},r);});const auto row=added.value("draft").toObject().value("rows").toArray().first().toObject();
  const auto revision=added.value("revision");
  const auto setWith=[&](const QJsonObject& changed){return f.call([&](JsonReply r){f.pages->draft("set",{{"draft",QJsonObject{{"rows",QJsonArray{changed}}}},{"revision",revision}},r);});};
  const auto id=row.value("copyId").toString();
  for(const auto& named:{secret,QStringLiteral("../../a.png"),QStringLiteral(".."),QStringLiteral("album-copies/")+id,QStringLiteral("/")+id,id+QStringLiteral("/.."),QString(32,'0'),id.toUpper()}){
   auto changed=row;changed["copyId"]=named;QCOMPARE(setWith(changed).value("error").toString(),QString("invalid_request"));}
  {auto changed=row;changed["sha256"]=QString(64,'0');QCOMPARE(setWith(changed).value("error").toString(),QString("invalid_request"));}
  {auto changed=row;changed["path"]=secret;QCOMPARE(setWith(changed).value("error").toString(),QString("invalid_request"));}
  {auto changed=row;changed["historyId"]="x";QCOMPARE(setWith(changed).value("error").toString(),QString("invalid_request"));}
  // None of them changed the draft; the row as put.gd answered it is taken, with its own size and type.
  QCOMPARE(f.call([&](JsonReply r){f.pages->draft("get",{},r);}).value("revision"),revision);
  {auto changed=row;changed["bytes"]=1;changed["type"]="text/html";const auto set=setWith(changed);QVERIFY2(!set.contains("error"),qPrintable(set.value("error").toString()));
   const auto saved=set.value("draft").toObject().value("rows").toArray().first().toObject();QCOMPARE(saved.value("bytes").toInteger(),qint64(png('a').size()));QCOMPARE(saved.value("type").toString(),QString("image/png"));}
 }
 // Council 2026-12-02: a shared album's images move into the album before the draft empties at admission: the draft's
 // copies go, and the page operation still has every image's bytes, uploaded in the album exactly as added.
 void aSharedAlbumKeepsItsOwnCopyOfEachImage() {
  Fixture f;PUTGD_TRY_VERIFY(f.operations->ready());
  const auto a=fixture(f.dir.path(),"a.png",png('a')),b=fixture(f.dir.path(),"b.png",png('b'));
  QCOMPARE(f.call([&](JsonReply r){f.pages->addImages({a,b},r);}).value("added").toInt(),2);
  const auto [error,id]=f.share({{"fromDraft",true},{"encrypt",QJsonObject{{"enabled",false}}}});QVERIFY2(!error,qPrintable(error.message));
  PUTGD_TRY_VERIFY(QDir(f.pages->copiesFolder()).entryList(QDir::Files).isEmpty());
  QVERIFY(f.call([&](JsonReply r){f.pages->draft("get",{},r);}).value("draft").toObject().value("rows").toArray().isEmpty());
  // The files on disk may change or go now: the album never reads them again.
  QVERIFY(QFile::remove(a)&&QFile::remove(b));
  const auto op=f.wait(id);QCOMPARE(op.stateName(),QString("completed"));
  const auto entries=op.items.first().page.value("items").toArray();QCOMPARE(entries.size(),2);
  for(const auto& v:entries){const auto entry=v.toObject();QVERIFY(entry.value("kept").toBool());QVERIFY(entry.value("path").toString().startsWith(f.dir.filePath("data/artifacts/"+op.id)));QVERIFY(entry.value("historyId").toString().isEmpty());}
  encrypt::ParsedPage parsed;QVERIFY(!encrypt::parsePage(f.provider->file(op.items.first().candidate),parsed));
  const auto plain=QByteArray::fromBase64(parsed.base64);const auto meta=qFromBigEndian<quint32>(plain.constData());
  QBuffer bundle;bundle.setData(plain.mid(4+meta));QVERIFY(bundle.open(QIODevice::ReadOnly));encrypt::PageManifest shown;QVERIFY(!encrypt::readPageBundleHead(bundle,bundle.size(),shown));
  QCOMPARE(shown.items.size(),2);QCOMPARE(bundle.read(shown.items[0].size),png('a'));QCOMPARE(bundle.read(shown.items[1].size),png('b'));
  QCOMPARE(shown.items[0].name,QString("a.png"));QCOMPARE(op.items.first().artifact.name,QString("Album · 2 items"));
 }
 void pagesRefuseWhereTheyCantOpen() {
  // The real providers say so.
  Destination nextcloud{"nextcloud","n",{},{},{}},proton{"proton-drive","p",{},{},{}};CredentialStore credentials;
  QVERIFY(!DavProvider(credentials,dav::nextcloudId).capabilities(nextcloud).pageUnavailable.isEmpty());
  QVERIFY(!ProtonProvider().capabilities(proton).pageUnavailable.isEmpty());
  Fixture f;PUTGD_TRY_VERIFY(f.operations->ready());
  const auto first=f.upload("one.png",png('a'));const auto before=f.provider->count();
  for(const auto& reason:{DavProvider(credentials,dav::nextcloudId).capabilities(nextcloud).pageUnavailable,ProtonProvider().capabilities(proton).pageUnavailable}){
   f.provider->pageUnavailable=reason;
   const auto [error,id]=f.share({{"items",QJsonArray{QJsonObject{{"historyId",first}}}}});
   QCOMPARE(error.code,QString("page_unavailable"));QCOMPARE(error.message,reason);QVERIFY(id.isEmpty());
  }
  QCOMPARE(f.provider->count(),before);
 }
};
QTEST_GUILESS_MAIN(PagesTest)
#include "test_pages.moc"

#include "fixtures/U2Fixtures.h"
#include "core/SanitizedPng.h"
#include <QCryptographicHash>
#include <QDirIterator>
#include <QImageReader>
#include <QRandomGenerator>
#include <QScopeGuard>
#include "core/AllocatorPolicy.h"
#include "fixtures/Waits.h"
using namespace putgd;using namespace putgd::test;

namespace {
const QRect secret(40,30,80,40);
QImage capture(){
 QImage image(320,200,QImage::Format_RGB32);QRandomGenerator random(77);
 for(int y=0;y<200;++y)for(int x=0;x<320;++x)image.setPixel(x,y,random.generate()|0xff000000U);
 // A saturated synthetic secret that never occurs outside the mask.
 for(int y=secret.top();y<=secret.bottom();++y)for(int x=secret.left();x<=secret.right();++x)image.setPixel(x,y,qRgb(255,0,255));
 return image;
}
struct Call {Error error;QJsonObject result;bool done=false;};
Call call(std::function<void(JsonReply)> start){
 Call outcome;start([&](Error e,QJsonObject r){outcome={e,r,true};});
 (void)putgd::test::waitFor([&]{return outcome.done;},15000);
 return outcome;
}
// Commands sent before the window is up report editor_starting; retry until ready.
Call command(OperationService& operations,const QString& id,const QString& name,const QJsonObject& params={}){
 Call outcome;
 for(int attempt=0;attempt<300;++attempt){outcome=call([&](JsonReply r){operations.editorCommand(id,name,params,r);});if(outcome.error.code!="editor_starting")break;putgd::test::settle(50);}
 return outcome;
}
// Every retained raster must show only the redacted result.
void verifyNoSecret(const QString& root){
 QDirIterator it(root,QDir::Files|QDir::Hidden,QDirIterator::Subdirectories);int images=0;
 while(it.hasNext()){
  const auto path=it.next();QImageReader reader(path);if(!reader.canRead())continue;
  const auto image=reader.read().convertToFormat(QImage::Format_RGB32);++images;
  for(int y=0;y<image.height();++y)for(int x=0;x<image.width();++x)QVERIFY2(image.pixel(x,y)!=qRgb(255,0,255),qPrintable(path));
 }
 QVERIFY(images>0);
}
QJsonObject redactSecret(){return {{"commands",QJsonArray{QJsonObject{{"op","add"},{"shape",QJsonObject{{"kind","redact"},{"rect",QJsonArray{secret.x(),secret.y(),secret.width(),secret.height()}}}}}}}};}
struct Fixture {
 QTemporaryDir dir;ProviderRegistry registry;std::shared_ptr<OpaqueProvider> provider=std::make_shared<OpaqueProvider>();
 std::unique_ptr<SettingsService> settings;Source source;std::unique_ptr<OperationService> operations;
 explicit Fixture(bool keepLocal=true,int concurrentUploads=0){
  registry.add("opaque",provider);
  settings=std::make_unique<SettingsService>(dir.filePath("config.json"),[this](auto id,auto value){return registry.validate(id,value);});
  auto doc=configuration(dir.path());auto archive=doc["archive"].toObject();archive["keepUploads"]=keepLocal;doc["archive"]=archive;
  if(concurrentUploads){auto limits=doc["limits"].toObject();limits["concurrentUploads"]=concurrentUploads;doc["limits"]=limits;}
  if(!settings->save(doc,{}))qFatal("fixture configuration rejected");
  source.payload.kind="image";source.payload.image=capture();
  operations=std::make_unique<OperationService>(dir.filePath("data"),*settings,registry,source);
 }
};
}

class EditOperationsTest:public QObject {
 Q_OBJECT
private slots:
 // Like the resident's main(), fix the allocator policy before any work runs.
 void initTestCase(){QVERIFY(applyResidentAllocatorPolicy());}
 void uploadPublishesOnlyTheRedactedResult(){
  Fixture f;PUTGD_TRY_VERIFY(f.operations->ready());
  QVERIFY(f.operations->capabilities()["editor"].toObject()["available"].toBool());
  auto invoked=call([&](JsonReply r){f.operations->invoke("edit",r);});QVERIFY2(!invoked.error,qPrintable(invoked.error.code));
  const auto id=invoked.result["operationId"].toString();QCOMPARE(invoked.result["operation"].toObject()["action"].toString(),QString("edit"));
  HistoryStore journal(f.operations->databasePath());
  auto state=command(*f.operations,id,"inspect");QVERIFY2(!state.error,qPrintable(state.error.code));QCOMPARE(state.result["operationId"].toString(),id);
  QCOMPARE(state.result["destination"].toString(),QString("Upload to Synthetic opaque provider · Shared link"));
  PUTGD_TRY_COMPARE(journal.operation(id).stateName(),QString("editing"));QVERIFY(journal.operation(id).items.isEmpty());QCOMPARE(f.provider->uploads.load(),0);
  // One editor per resident: a second request raises it and names the open edit.
  auto second=call([&](JsonReply r){f.operations->invoke("edit",r);});QCOMPARE(second.error.code,QString("editor_active"));QCOMPARE(second.error.details["operationId"].toString(),id);
  QCOMPARE(command(*f.operations,"another-id","inspect").error.code,QString("editor_unavailable"));
  QVERIFY(!command(*f.operations,id,"apply",redactSecret()).error);
  QVERIFY(!command(*f.operations,id,"submit").error);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).stateName(),QString("completed"),20000);
  PUTGD_TRY_COMPARE(f.operations->editingOperation(),QString());
  const auto op=journal.operation(id);QCOMPARE(op.items.size(),1);QCOMPARE(f.provider->uploads.load(),1);
  const auto item=op.items.first();QCOMPARE(item.artifact.mime,QString("image/png"));QCOMPARE(item.uploadStatus,QString("uploaded"));QCOMPARE(item.local.status,QString("saved"));
  QFile artifact(item.artifact.path);QVERIFY(artifact.open(QIODevice::ReadOnly));const auto bytes=artifact.readAll();QVERIFY(!inspectSanitizedPng(bytes));
  const auto uploaded=QImage::fromData(bytes,"PNG").convertToFormat(QImage::Format_RGB32);QCOMPARE(uploaded.size(),QSize(320,200));
  QCOMPARE(uploaded.pixel(secret.center()),qRgb(0,0,0));QCOMPARE(uploaded.pixel(0,0),capture().pixel(0,0));
  PUTGD_TRY_VERIFY(!journal.operation(id).items.first().artifact.previewPath.isEmpty());
  verifyNoSecret(f.dir.filePath("data"));verifyNoSecret(f.dir.filePath("archive"));
  QCOMPARE(QDir(f.dir.filePath("data/editing")).entryList(QDir::NoDotAndDotDot|QDir::AllEntries).size(),0);
  QCOMPARE(f.source.reads,1);
 }
 // #1362: Copy image reaches the resident's clipboard adapter as the sanitized
 // PNG; it uploads nothing, adds no history item or artifact, and editing goes on.
 void copyImagePutsTheSanitizedPngOnTheClipboardOnly(){
  Fixture f;PUTGD_TRY_VERIFY(f.operations->ready());
  QVERIFY(f.operations->capabilities()["editor"].toObject()["commands"].toArray().contains("copy"));
  const auto id=call([&](JsonReply r){f.operations->invoke("edit",r);}).result["operationId"].toString();QVERIFY(!id.isEmpty());
  HistoryStore journal(f.operations->databasePath());PUTGD_TRY_COMPARE(journal.operation(id).stateName(),QString("editing"));
  QVERIFY(!command(*f.operations,id,"apply",redactSecret()).error);
  const auto before=f.source.copies;
  auto copied=command(*f.operations,id,"copy");QVERIFY2(!copied.error,qPrintable(copied.error.code+": "+copied.error.message));
  QVERIFY(copied.result["copied"].toBool());QCOMPARE(copied.result["operationId"].toString(),id);
  QCOMPARE(f.source.copies,before+1);QCOMPARE(f.source.copied.kind,QString("image"));
  const auto png=f.source.copied.encodedImage;QVERIFY(!inspectSanitizedPng(png));
  QCOMPARE(copied.result["sha256"].toString(),QString::fromLatin1(QCryptographicHash::hash(png,QCryptographicHash::Sha256).toHex()));
  {const auto pasted=QImage::fromData(png,"PNG").convertToFormat(QImage::Format_RGB32);
   for(int y=secret.top();y<=secret.bottom();++y)for(int x=secret.left();x<=secret.right();++x)QCOMPARE(pasted.pixel(x,y),qRgb(0,0,0));}
  // Still editing: no item, no artifact, no upload.
  QCOMPARE(journal.operation(id).stateName(),QString("editing"));QVERIFY(journal.operation(id).items.isEmpty());QCOMPARE(f.provider->uploads.load(),0);
  {QDirIterator it(f.dir.filePath("data/artifacts"),QDir::Files,QDirIterator::Subdirectories);QVERIFY(!it.hasNext());}
  QVERIFY(!command(*f.operations,id,"cancel").error);PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).stateName(),QString("cancelled"),20000);
  QVERIFY(journal.operation(id).items.isEmpty());QCOMPARE(f.provider->uploads.load(),0);
  QCOMPARE(QDir(f.dir.filePath("data/editing")).entryList(QDir::NoDotAndDotDot|QDir::AllEntries).size(),0);
 }
 // #4598: only a copy made after Upload is clicked keeps the link off the clipboard.
 // Anything copied before Upload — in the editor, in another app, or from History — is replaced by the link.
 void editorUploadCopiesLinkAfterEarlierCopies_data(){
  QTest::addColumn<QString>("copy");QTest::addColumn<QString>("elsewhere");QTest::addColumn<QString>("behavior");
  QTest::newRow("no copy")<<""<<""<<"each_link";
  QTest::newRow("no copy, copied elsewhere before upload")<<""<<"another app"<<"each_link";
  QTest::newRow("no copy, copied from History before upload")<<""<<"History"<<"each_link";
  QTest::newRow("no copy, copied elsewhere before upload, list")<<""<<"another app"<<"list";
  for(const QString copy:{"image","path"})for(const QString elsewhere:{"","another app","History"})for(const QString behavior:{"each_link","list"})
   QTest::addRow("%s%s, %s",qPrintable(copy),elsewhere.isEmpty()?"":qPrintable(", then copied in "+elsewhere),qPrintable(behavior))<<copy<<elsewhere<<behavior;
 }
 void editorUploadCopiesLinkAfterEarlierCopies(){
  QFETCH(QString,copy);QFETCH(QString,elsewhere);QFETCH(QString,behavior);
  Fixture f;auto doc=f.settings->document();auto preferences=doc["preferences"].toObject();preferences["uploadClipboardBehavior"]=behavior;doc["preferences"]=preferences;QVERIFY(f.settings->save(doc,f.settings->revision()));
  PUTGD_TRY_VERIFY(f.operations->ready());
  const auto id=call([&](JsonReply r){f.operations->invoke("edit",r);}).result["operationId"].toString();QVERIFY(!id.isEmpty());
  QVERIFY(!command(*f.operations,id,"inspect").error);
  const auto before=f.source.copies;
  if(copy=="image")QVERIFY(!command(*f.operations,id,"copy").error);
  else if(copy=="path"){
   const auto path=f.dir.filePath("saved.png");QVERIFY(!command(*f.operations,id,"saveCopy",{{"path",path}}).error);
   QVERIFY(!command(*f.operations,id,"view",{{"action","copySavedPath"}}).error);PUTGD_TRY_COMPARE(f.source.copied.text,path);
  }
  QCOMPARE(f.source.copies,before+(copy.isEmpty()?0:1));
  if(elsewhere=="another app")++f.source.revision;
  else if(elsewhere=="History")QVERIFY(!call([&](JsonReply r){f.operations->copyHistoryUrl("https://files.example.test/earlier.png",r);}).error);
  const auto copies=f.source.copies;
  QVERIFY(!command(*f.operations,id,"submit").error);
  HistoryStore journal(f.operations->databasePath());PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).stateName(),QString("completed"),20000);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).copyStatus,QString("copied"),10000);
  QCOMPARE(f.source.copies,copies+1);
  QCOMPARE(f.source.copied.text,journal.operation(id).items.first().link());
 }
 // #4598: a copy made after clicking Upload (while the upload runs) still keeps the link off the clipboard.
 void copyDuringUploadSuppressesTheEditorsLink_data(){
  QTest::addColumn<QString>("elsewhere");QTest::addColumn<QString>("behavior");
  for(const QString elsewhere:{"another app","History"})for(const QString behavior:{"each_link","list"})
   QTest::addRow("%s, %s",qPrintable(elsewhere),qPrintable(behavior))<<elsewhere<<behavior;
 }
 void copyDuringUploadSuppressesTheEditorsLink(){
  QFETCH(QString,elsewhere);QFETCH(QString,behavior);
  Fixture f;f.provider->dispatcher=f.operations.get();f.provider->deferUploads=true;
  auto doc=f.settings->document();auto preferences=doc["preferences"].toObject();preferences["uploadClipboardBehavior"]=behavior;doc["preferences"]=preferences;QVERIFY(f.settings->save(doc,f.settings->revision()));
  PUTGD_TRY_VERIFY(f.operations->ready());
  const auto id=call([&](JsonReply r){f.operations->invoke("edit",r);}).result["operationId"].toString();QVERIFY(!id.isEmpty());
  QVERIFY(!command(*f.operations,id,"inspect").error);
  QVERIFY(!command(*f.operations,id,"submit").error);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.provider->completions.size(),1,20000);
  const QString earlier="https://files.example.test/during-upload.png";
  if(elsewhere=="another app")++f.source.revision;
  else QVERIFY(!call([&](JsonReply r){f.operations->copyHistoryUrl(earlier,r);}).error);
  const auto copies=f.source.copies;
  f.provider->completions.takeFirst()();
  HistoryStore journal(f.operations->databasePath());PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).stateName(),QString("completed"),20000);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).copyStatus,QString("suppressed"),10000);
  QCOMPARE(f.source.copies,copies);
  if(elsewhere=="History")QCOMPARE(f.source.copied.text,earlier);
 }
 // #4548, #4598: a picture kept in archive after copies before submit is still copied.
 void keptPictureFollowsTheEditorsOwnCopy_data(){
  QTest::addColumn<QString>("copy");QTest::addColumn<QString>("elsewhere");
  QTest::newRow("no copy")<<""<<"";
  QTest::newRow("no copy, copied elsewhere")<<""<<"another app";
  for(const QString copy:{"image","path"})for(const QString elsewhere:{"","another app","History"})
   QTest::addRow("%s%s",qPrintable(copy),elsewhere.isEmpty()?"":qPrintable(", then copied in "+elsewhere))<<copy<<elsewhere;
 }
 void keptPictureFollowsTheEditorsOwnCopy(){
  QFETCH(QString,copy);QFETCH(QString,elsewhere);
  Fixture f;auto doc=f.settings->document();auto actions=doc["actions"].toObject();auto edit=actions["edit"].toObject();
  edit["destination"]="local";edit["profileId"]=QJsonValue::Null;actions["edit"]=edit;doc["actions"]=actions;QVERIFY(f.settings->save(doc,f.settings->revision()));
  PUTGD_TRY_VERIFY(f.operations->ready());HistoryStore journal(f.operations->databasePath());
  const auto id=call([&](JsonReply r){f.operations->invoke("edit",r);}).result["operationId"].toString();QVERIFY(!id.isEmpty());
  QVERIFY(!command(*f.operations,id,"inspect").error);
  if(copy=="image")QVERIFY(!command(*f.operations,id,"copy").error);
  else if(copy=="path"){
   const auto path=f.dir.filePath("saved.png");QVERIFY(!command(*f.operations,id,"saveCopy",{{"path",path}}).error);
   QVERIFY(!command(*f.operations,id,"view",{{"action","copySavedPath"}}).error);PUTGD_TRY_COMPARE(f.source.copied.text,path);
  }
  if(elsewhere=="another app")++f.source.revision;
  else if(elsewhere=="History")QVERIFY(!call([&](JsonReply r){f.operations->copyHistoryUrl("https://files.example.test/earlier.png",r);}).error);
  const auto copies=f.source.copies;
  QVERIFY(!command(*f.operations,id,"submit").error);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).stateName(),QString("completed"),20000);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).copyStatus,QString("copied"),10000);
  QCOMPARE(f.source.copies,copies+1);QCOMPARE(f.provider->uploads.load(),0);
  QCOMPARE(f.source.copied.kind,QString("image"));
 }
 // #4598: even after a copy from History and a failed Copy image, explicitly clicking Upload still copies the new link.
 void failedEditorCopyThenUploadCopiesTheLink_data(){QTest::addColumn<QString>("behavior");QTest::newRow("each_link")<<"each_link";QTest::newRow("list")<<"list";}
 void failedEditorCopyThenUploadCopiesTheLink(){
  QFETCH(QString,behavior);
  Fixture f;auto doc=f.settings->document();auto preferences=doc["preferences"].toObject();preferences["uploadClipboardBehavior"]=behavior;doc["preferences"]=preferences;QVERIFY(f.settings->save(doc,f.settings->revision()));
  PUTGD_TRY_VERIFY(f.operations->ready());HistoryStore journal(f.operations->databasePath());
  const auto id=call([&](JsonReply r){f.operations->invoke("edit",r);}).result["operationId"].toString();QVERIFY(!id.isEmpty());
  QVERIFY(!command(*f.operations,id,"inspect").error);
  const QString earlier="https://files.example.test/earlier.png";QVERIFY(!call([&](JsonReply r){f.operations->copyHistoryUrl(earlier,r);}).error);
  f.source.copyError={"clipboard_copy_failed","Synthetic refusal.",{}};QVERIFY(command(*f.operations,id,"copy").error);f.source.copyError={};
  QVERIFY(!command(*f.operations,id,"submit").error);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).copyStatus,QString("copied"),20000);
  QCOMPARE(f.source.copied.text,journal.operation(id).items.first().link());
 }
 // #4598: clicking Upload while an editor copy (such as Copy saved path) is still in-flight or queued
 // must neither cancel that copy nor invalidate its ticket; the editor's copy lands first and the link follows it.
 void heldEditorCopyLandsBeforeUploadLink_data(){
  QTest::addColumn<bool>("queuedBehindEarlierCopy");QTest::addColumn<bool>("failUpload");
  QTest::newRow("in-flight copySavedPath, upload succeeds")<<false<<false;
  QTest::newRow("in-flight copySavedPath, upload fails")<<false<<true;
  QTest::newRow("queued copySavedPath behind earlier copy, upload succeeds")<<true<<false;
 }
 void heldEditorCopyLandsBeforeUploadLink(){
  QFETCH(bool,queuedBehindEarlierCopy);QFETCH(bool,failUpload);
  Fixture f;f.provider->failUpload=failUpload;PUTGD_TRY_VERIFY(f.operations->ready());
  HistoryStore journal(f.operations->databasePath());
  const auto id=call([&](JsonReply r){f.operations->invoke("edit",r);}).result["operationId"].toString();QVERIFY(!id.isEmpty());
  QVERIFY(!command(*f.operations,id,"inspect").error);
  const auto path=f.dir.filePath("saved.png");
  QVERIFY(!command(*f.operations,id,"saveCopy",{{"path",path}}).error);
  f.source.deferCopy=true;
  Call earlierCopy;
  if(queuedBehindEarlierCopy){
   f.operations->copyHistoryUrl("https://files.example.test/earlier.png",[&](Error e,QJsonObject r){earlierCopy={e,r,true};});
   PUTGD_TRY_COMPARE(f.source.copyCompletions.size(),1);
  }
  const auto invalidationsAfterEarlier=f.source.copyInvalidations;
  QVERIFY(!command(*f.operations,id,"view",{{"action","copySavedPath"}}).error);
  if(!queuedBehindEarlierCopy)PUTGD_TRY_COMPARE(f.source.copyCompletions.size(),1);
  else PUTGD_TRY_COMPARE(f.source.copyInvalidations,invalidationsAfterEarlier+1);
  const auto invalidationsBeforeSubmit=f.source.copyInvalidations;
  QVERIFY(!command(*f.operations,id,"submit").error);
  // Wait for the editor handoff (and refreshCopyAtSubmission) while the copy is still held.
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.operations->editingOperation(),QString(),20000);
  // Submitting Upload must not invalidate the in-flight or queued editor copy.
  QCOMPARE(f.source.copyInvalidations,invalidationsBeforeSubmit);
  if(queuedBehindEarlierCopy){
   // Fail the earlier copy so revision stays unchanged, proving copySavedPath's ticket was not invalidated by submit.
   f.source.copyError={"clipboard_copy_failed","Synthetic refusal.",{}};
   QVERIFY(!f.source.copyCompletions.isEmpty());
   f.source.copyCompletions.takeFirst()();
   f.source.copyError={};
   PUTGD_TRY_VERIFY(earlierCopy.done);
   PUTGD_TRY_COMPARE(f.source.copyCompletions.size(),1);
  }
  f.source.deferCopy=false;
  QVERIFY(!f.source.copyCompletions.isEmpty());
  f.source.copyCompletions.takeFirst()();
  if(failUpload){
   PUTGD_TRY_VERIFY_WITH_TIMEOUT(QStringList({"failed","partial"}).contains(journal.operation(id).stateName()),20000);
   // When upload fails, the editor's copySavedPath still sits on the clipboard.
   QCOMPARE(f.source.copied.kind,QString("text"));
   QCOMPARE(f.source.copied.text,path);
  }else{
   PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).stateName(),QString("completed"),20000);
   PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).copyStatus,QString("copied"),10000);
   QVERIFY(f.source.copiedTexts.contains(path));
   QCOMPARE(f.source.copied.kind,QString("text"));
   QCOMPARE(f.source.copied.text,journal.operation(id).items.first().link());
  }
 }
 // #4464, #4598: with one list for several uploads, another upload that started before a copy stays off the clipboard,
 // while the editor upload started after that copy still copies its own link.
 void anotherUploadsLinkStaysOffTheClipboardAfterTheEditorsCopy_data(){
  QTest::addColumn<bool>("external");
  QTest::newRow("editor copy")<<false;
  QTest::newRow("external copy")<<true;
 }
 void anotherUploadsLinkStaysOffTheClipboardAfterTheEditorsCopy(){
  QFETCH(bool,external);
  Fixture f;auto doc=f.settings->document();auto preferences=doc["preferences"].toObject();preferences["uploadClipboardBehavior"]="list";doc["preferences"]=preferences;QVERIFY(f.settings->save(doc,f.settings->revision()));
  PUTGD_TRY_VERIFY(f.operations->ready());HistoryStore journal(f.operations->databasePath());
  const auto id=call([&](JsonReply r){f.operations->invoke("edit",r);}).result["operationId"].toString();QVERIFY(!id.isEmpty());
  QVERIFY(!command(*f.operations,id,"inspect").error);
  QString other;f.operations->invoke("region",[&](Error,QJsonObject result){other=result["operationId"].toString();});
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.provider->uploads.load(),1,20000);PUTGD_TRY_VERIFY(!other.isEmpty());PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(other).stateName(),QString("completed"),20000);
  if(external)++f.source.revision;
  else QVERIFY(!command(*f.operations,id,"copy").error);
  QVERIFY(!command(*f.operations,id,"submit").error);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(other).copyStatus,QString("suppressed"),10000);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).copyStatus,QString("copied"),20000);
  QCOMPARE(f.source.copied.text,journal.operation(id).items.first().link());
 }
 // #4598: a copy between a failed upload and clicking Retry is replaced when Retry is clicked,
 // while a copy made during the retried upload is preserved.
 void retryClipboardFollowsTheRetryClick(){
  Fixture f;f.provider->dispatcher=f.operations.get();PUTGD_TRY_VERIFY(f.operations->ready());
  f.provider->failUpload=true;
  const auto id=call([&](JsonReply r){f.operations->invoke("edit",r);}).result["operationId"].toString();QVERIFY(!id.isEmpty());
  HistoryStore journal(f.operations->databasePath());PUTGD_TRY_COMPARE(journal.operation(id).stateName(),QString("editing"));
  QVERIFY(!command(*f.operations,id,"submit").error);
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(QStringList({"failed","partial"}).contains(journal.operation(id).stateName()),20000);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.operations->diagnostics()["activeOperations"].toInt(),0,10000);
  // Copy between failure and retry: clipboard stays untouched until the user clicks Retry.
  const QString between="https://files.example.test/between.png";
  QVERIFY(!call([&](JsonReply r){f.operations->copyHistoryUrl(between,r);}).error);
  QCOMPARE(f.source.copied.text,between);
  f.provider->failUpload=false;
  // Clicking Retry takes the current clipboard state and copies the link when done.
  QVERIFY(!call([&](JsonReply r){f.operations->retry(id,r);}).error);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).stateName(),QString("completed"),20000);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).copyStatus,QString("copied"),10000);
  QCOMPARE(f.source.copied.text,journal.operation(id).items.first().link());
  // Now test a copy made DURING a retried upload: it must stay untouched.
  f.provider->failUpload=true;
  const auto id2=call([&](JsonReply r){f.operations->invoke("edit",r);}).result["operationId"].toString();QVERIFY(!id2.isEmpty());
  PUTGD_TRY_COMPARE(journal.operation(id2).stateName(),QString("editing"));
  QVERIFY(!command(*f.operations,id2,"submit").error);
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(QStringList({"failed","partial"}).contains(journal.operation(id2).stateName()),20000);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.operations->diagnostics()["activeOperations"].toInt(),0,10000);
  f.provider->failUpload=false;f.provider->deferUploads=true;
  QVERIFY(!call([&](JsonReply r){f.operations->retry(id2,r);}).error);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.provider->completions.size(),1,20000);
  const QString duringRetry="https://files.example.test/during-retry.png";
  QVERIFY(!call([&](JsonReply r){f.operations->copyHistoryUrl(duringRetry,r);}).error);
  const auto copies=f.source.copies;
  f.provider->completions.takeFirst()();
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id2).stateName(),QString("completed"),20000);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id2).copyStatus,QString("suppressed"),10000);
  QCOMPARE(f.source.copies,copies);QCOMPARE(f.source.copied.text,duringRetry);
 }
 void failedUploadRetriesTheEditedBytesOnly(){
  // Retry binds to the finalized digest: it never reacquires or reopens the source.
  Fixture f;PUTGD_TRY_VERIFY(f.operations->ready());f.provider->failUpload=true;
  const auto id=call([&](JsonReply r){f.operations->invoke("edit",r);}).result["operationId"].toString();QVERIFY(!id.isEmpty());
  HistoryStore journal(f.operations->databasePath());PUTGD_TRY_COMPARE(journal.operation(id).stateName(),QString("editing"));
  QVERIFY(!command(*f.operations,id,"apply",redactSecret()).error);QVERIFY(!command(*f.operations,id,"submit").error);
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(QStringList({"failed","partial"}).contains(journal.operation(id).stateName()),20000);
  const auto failed=journal.operation(id);QCOMPARE(failed.items.size(),1);QCOMPARE(failed.items.first().uploadStatus,QString("failed"));
  const auto digest=failed.items.first().artifact.sha256;QVERIFY(!digest.isEmpty());QCOMPARE(f.source.reads,1);PUTGD_TRY_COMPARE(f.operations->editingOperation(),QString());
  f.provider->failUpload=false;
  // Retry is offered once the failed operation has finished its follow-up steps.
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.operations->diagnostics()["activeOperations"].toInt(),0,10000);
  auto retried=call([&](JsonReply r){f.operations->retry(id,r);});QVERIFY2(!retried.error,qPrintable(retried.error.code));
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).stateName(),QString("completed"),20000);
  const auto done=journal.operation(id);QCOMPARE(done.items.size(),1);QCOMPARE(done.items.first().uploadStatus,QString("uploaded"));
  QCOMPARE(done.items.first().artifact.sha256,digest);QCOMPARE(f.source.reads,1);QCOMPARE(f.operations->editingOperation(),QString());
  QFile artifact(done.items.first().artifact.path);QVERIFY(artifact.open(QIODevice::ReadOnly));
  const auto uploaded=QImage::fromData(artifact.readAll(),"PNG").convertToFormat(QImage::Format_RGB32);QCOMPARE(uploaded.pixel(secret.center()),qRgb(0,0,0));
  verifyNoSecret(f.dir.filePath("data"));
 }
 void cancellingAnOpenEditStoresAndUploadsNothing(){
  Fixture f;PUTGD_TRY_VERIFY(f.operations->ready());
  const auto id=call([&](JsonReply r){f.operations->invoke("edit",r);}).result["operationId"].toString();QVERIFY(!id.isEmpty());
  QVERIFY(!command(*f.operations,id,"inspect").error);
  QVERIFY(!command(*f.operations,id,"apply",redactSecret()).error);
  QVERIFY(!call([&](JsonReply r){f.operations->cancel(id,r);}).error);
  HistoryStore journal(f.operations->databasePath());PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(id).stateName(),QString("cancelled"),20000);
  QVERIFY(journal.operation(id).items.isEmpty());QCOMPARE(f.provider->uploads.load(),0);
  PUTGD_TRY_COMPARE(f.operations->editingOperation(),QString());
  QVERIFY(!QDir(f.dir.filePath("archive")).exists()||QDir(f.dir.filePath("archive")).isEmpty());
  QDirIterator it(f.dir.filePath("data/artifacts"),QDir::Files,QDirIterator::Subdirectories);QVERIFY(!it.hasNext());
  // The editor's own discard reaches the same outcome.
  const auto next=call([&](JsonReply r){f.operations->invoke("edit",r);}).result["operationId"].toString();QVERIFY(!next.isEmpty());
  QVERIFY(!command(*f.operations,next,"cancel").error);PUTGD_TRY_COMPARE_WITH_TIMEOUT(journal.operation(next).stateName(),QString("cancelled"),20000);
  QCOMPARE(journal.operation(next).error.code,QString("cancelled"));QCOMPARE(f.provider->uploads.load(),0);
 }
 void interruptedEditRecoversWithoutUploading(){
  QTemporaryDir dir;ProviderRegistry registry;auto provider=std::make_shared<OpaqueProvider>();registry.add("opaque",provider);
  SettingsService settings(dir.filePath("config.json"),[&](auto id,auto value){return registry.validate(id,value);});QVERIFY(settings.save(configuration(dir.path()),{}));
  QVERIFY(QDir().mkpath(dir.filePath("data/editing/pge-abcdef")));QFile staged(dir.filePath("data/editing/pge-abcdef/input.png"));QVERIFY(staged.open(QIODevice::WriteOnly));staged.write("synthetic");staged.close();
  {HistoryStore journal(dir.filePath("data/history.sqlite"));Operation op;op.id="interrupted-edit";op.action="edit";op.restore(OperationState::Editing);op.phase="editing";QVERIFY(!journal.saveOperation(op));}
  Source source;OperationService operations(dir.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  HistoryStore journal(operations.databasePath());const auto op=journal.operation("interrupted-edit");
  QCOMPARE(op.stateName(),QString("interrupted"));QCOMPARE(op.error.code,QString("edit_interrupted"));QVERIFY(op.items.isEmpty());
  QVERIFY(!QDir(dir.filePath("data/editing")).exists());QCOMPARE(provider->uploads.load(),0);
  QCOMPARE(call([&](JsonReply r){operations.retry("interrupted-edit",r);}).error.code,QString("artifact_missing"));
 }

};
QTEST_MAIN(EditOperationsTest)
#include "test_edit_operations.moc"

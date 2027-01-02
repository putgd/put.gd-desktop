// #1804: Check captures for sensitive text before uploading, through the
// resident's operation service, the real editor helper and the real putgd-ocr.
// Only test values: Visa's documented test number and AWS's documented example key.
#include "fixtures/U2Fixtures.h"
#include "core/SensitiveText.h"
#include "core/AllocatorPolicy.h"
#include "core/QrImage.h"
#include "core/TextJob.h"
#include "app/OcrModelService.h"
#include "app/PageService.h"
#include <QBuffer>
#include <QDirIterator>
#include <QUuid>
#include "fixtures/Waits.h"
#include <QCoreApplication>
#include <algorithm>
#include <QFileInfo>
#include <QFont>
#include <QFontMetrics>
#include <QPainter>
using namespace putgd;using namespace putgd::test;

namespace {
// Black text on white, large enough to read at once.
QImage page(const QStringList& lines){
 QImage image(900,80+70*int(lines.size()),QImage::Format_RGB32);image.fill(Qt::white);
 QPainter painter(&image);QFont font("DejaVu Sans Mono");font.setPixelSize(40);painter.setFont(font);painter.setPen(Qt::black);
 for(int i=0;i<lines.size();++i)painter.drawText(40,80+70*i,lines[i]);
 return image;
}
struct Call {Error error;QJsonObject result;bool done=false;};
// The answer is kept by the callback itself, so one arriving after the timeout writes nothing of the caller's;
// a call that never answered says so.
Call call(std::function<void(JsonReply)> start){
 auto outcome=std::make_shared<Call>();start([outcome](Error e,QJsonObject r){*outcome={e,r,true};});
 if(!putgd::test::waitFor([&]{return outcome->done;},15000))return {{"test_timeout","No answer within 15 s",{}},{},false};
 return *outcome;
}
struct Fixture {
 QTemporaryDir dir;ProviderRegistry registry;std::shared_ptr<OpaqueProvider> provider=std::make_shared<OpaqueProvider>();
 std::unique_ptr<SettingsService> settings;Source source;std::unique_ptr<OperationService> operations;
 // `check` replaces the sensitiveTextCheck object; `languages` the recognition languages.
 Fixture(QImage image,bool check=true,bool keepLocal=false,QJsonObject checkObject={},QJsonArray languages={"eng"},QJsonArray terms={}){
  registry.add("opaque",provider);
  settings=std::make_unique<SettingsService>(dir.filePath("config.json"),[this](auto id,auto value){return registry.validate(id,value);});
  auto doc=configuration(dir.path());auto archive=doc["archive"].toObject();archive["keepUploads"]=keepLocal;doc["archive"]=archive;
  auto preferences=doc["preferences"].toObject();preferences["sensitiveTextCheck"]=checkObject.isEmpty()?QJsonObject{{"enabled",check},{"categories",QJsonArray{"card","key"}}}:checkObject;preferences["textRecognitionLanguages"]=languages;if(!terms.isEmpty())preferences["quickRedactTerms"]=terms;doc["preferences"]=preferences;
  if(!settings->save(doc,{}))qFatal("fixture configuration rejected");
  source.payload.kind="image";source.payload.image=std::move(image);
  operations=std::make_unique<OperationService>(dir.filePath("data"),*settings,registry,source);
 }
 QJsonObject inspect(const QString& id){return call([&](JsonReply r){operations->inspect(id,r);}).result;}
 // Waits for a phase, and names the error when the operation ended another way.
 bool reaches(const QString& id,const QString& phase,int ms=40000){
  const bool reached=putgd::test::waitFor([&]{const auto op=inspect(id);return op["phase"].toString()==phase||!Operation::activeState(op["state"].toString());},ms)&&inspect(id)["phase"].toString()==phase;
  if(!reached)qWarning().noquote()<<"operation ended"<<inspect(id)["state"].toString()<<QJsonDocument(inspect(id)["error"].toObject()).toJson(QJsonDocument::Compact);
  return reached;
 }
 QString start(const QJsonObject& options={}){return call([&](JsonReply r){operations->invoke("region",r,options);}).result["operationId"].toString();}
};
const QStringList card{"Card 4111 1111 1111 1111"};
const QStringList key{"key AKIAIOSFODNN7EXAMPLE"};
// The kept original as the operation should name it: one PNG saved directly in the fixture's archive image folder,
// named after the capture with -original, and nothing else.
QJsonObject keptOriginal(const Fixture& f,const QJsonObject& sensitive){
 const auto path=sensitive["original"].toObject()["paths"].toArray().first().toString();
 const QFileInfo file(path);
 if(QDir::cleanPath(path)!=path||!file.isFile()||file.canonicalPath()!=QDir(f.dir.filePath("archive/images")).canonicalPath()||!file.fileName().endsWith("-original.png"))return {};
 // #4550: whose original it is and its bytes, so Delete… can tell it from another file.
 QFile kept(path);if(!kept.open(QIODevice::ReadOnly))return {};const auto bytes=kept.readAll();
 const auto item=sensitive["original"].toObject()["files"].toArray().first().toObject()["itemId"].toString();if(QUuid(item).isNull())return {};
 return {{"paths",QJsonArray{path}},{"status","saved"},{"files",QJsonArray{QJsonObject{{"itemId",item},{"path",path},{"bytes",bytes.size()},{"sha256",QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex())}}}}};
}
// The operation's JSON with each value put.gd or the fixture generated for it put aside, at its own place and only
// when it equals what was learned elsewhere: the id from the start call; the artifact and publication ids from the
// journal, the artifact id only as a v4 UUID and the publication id only as the provider issued it; each PNG's size and SHA-256 from disk; the revisions from the settings; the file id, revision id,
// tokens and link from the receipt the fixture's provider issued for a v4 publication id; the file id from the
// fixture's name check of the candidate; and the fixture's folder at the start of each path. They are random hex or numbers and hold 4111 by
// chance (#1889). A value that matches nothing stays, and is scanned with the rest.
// A v4 UUID written the way put.gd writes them (no braces): recognized text can't take this shape.
bool generatedUuid(const QString& value){const auto u=QUuid::fromString(value);return u.version()==QUuid::Random&&u.toString(QUuid::WithoutBraces)==value;}
QString withoutGeneratedValues(Fixture& f,const QString& id,QJsonObject operation){
 const QJsonValue generated(QStringLiteral("(generated)"));
 const auto mask=[&](QJsonObject& o,const QString& key,const QJsonValue& known){
  if(!(known.isString()&&known.toString().isEmpty())&&!known.isUndefined()&&o.contains(key)&&o.value(key)==known)o[key]=generated;};
 const auto maskFile=[&](QJsonObject& o,const QString& path){
  QFile file(path);if(path.isEmpty()||!file.open(QIODevice::ReadOnly))return;
  const auto bytes=file.readAll();if(file.error()!=QFileDevice::NoError)return;
  mask(o,"bytes",double(bytes.size()));mask(o,"sha256",QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex()));
 };
 const auto within=[&](QJsonObject& parent,const QString& key,const std::function<void(QJsonObject&)>& change){
  if(!parent.value(key).isObject())return;auto o=parent.value(key).toObject();change(o);parent[key]=o;};
 const auto root=f.dir.path()+QLatin1Char('/');
 const auto relative=[&](const QJsonValue& path){const auto p=path.toString();return path.isString()&&p.startsWith(root)?QJsonValue(p.mid(root.size()-1)):path;};
 const QJsonValue revision(f.settings->revision());
 mask(operation,"id",id);mask(operation,"settingsRevision",revision);
 within(operation,"destination",[&](QJsonObject& d){mask(d,"profileRevision",revision);});
 const auto record=HistoryStore(f.operations->databasePath()).operation(id);
 auto items=operation.value("items").toArray();
 for(qsizetype i=0;i<items.size()&&i<record.items.size();++i){
  const auto& known=record.items[i];auto item=items[i].toObject();
  StorageReceipt issued;
  {QMutexLocker lock(&f.provider->mutex);for(const auto& r:std::as_const(f.provider->objects))if(generatedUuid(known.publicationId)&&r.publicationId==known.publicationId)issued=r;}
  within(item,"artifact",[&](QJsonObject& a){
   // The journal is what inspect() reads too, so the artifact id must also be the v4 UUID ArtifactStore makes.
   if(generatedUuid(known.artifact.id)){
    mask(a,"id",known.artifact.id);
    // Match exactly what ArtifactStore writes. Cleaning the inspected path could erase leaked text.
    mask(a,"previewPath",f.dir.filePath("data/previews/"+known.artifact.id+".png"));
   }
   maskFile(a,known.artifact.path);
  });
  mask(item,"publicationId",issued.publicationId);mask(item,"concurrencyToken",issued.concurrencyToken);mask(item,"link",issued.directUrl);
  within(item,"objectReference",[&](QJsonObject& r){mask(r,"fileId",OpaqueProvider::fileId(known.candidate));});
  within(item,"receipt",[&](QJsonObject& r){
   mask(r,"publicationId",issued.publicationId);mask(r,"concurrencyToken",issued.concurrencyToken);mask(r,"directUrl",issued.directUrl);
   within(r,"objectReference",[&](QJsonObject& o){mask(o,"fileId",OpaqueProvider::fileId(known.candidate));mask(o,"revisionId",issued.objectReference.value("revisionId"));});
   within(r,"destination",[&](QJsonObject& d){mask(d,"profileRevision",revision);});
  });
  within(item,"local",[&](QJsonObject& l){l["path"]=relative(l.value("path"));});
  items[i]=item;
 }
 if(!items.isEmpty())operation["items"]=items;
 within(operation,"sensitive",[&](QJsonObject& s){within(s,"original",[&](QJsonObject& o){
  auto paths=o.value("paths").toArray();
  auto files=o.value("files").toArray();
  for(qsizetype i=0;i<files.size();++i){
   if(!files[i].isObject())continue;
   auto file=files[i].toObject();
   if(i<record.items.size()&&generatedUuid(record.items[i].artifact.id))mask(file,"itemId",record.items[i].artifact.id);
   const auto path=file.value("path").toString();
   if(i<paths.size()&&paths.at(i)==path&&QFileInfo(path).absolutePath()==f.dir.filePath("archive/images")&&path.endsWith("-original.png")&&!QFileInfo(path).isSymLink())
    maskFile(file,path);
   file["path"]=relative(file.value("path"));files[i]=file;
  }
  if(!files.isEmpty())o["files"]=files;
  for(qsizetype i=0;i<paths.size();++i)paths[i]=relative(paths[i]);
  if(!paths.isEmpty())o["paths"]=paths;
 });});
 return QString::fromUtf8(QJsonDocument(operation).toJson(QJsonDocument::Compact));
}
// The first piece of the fixture's text left in the operation once the generated values are put aside: either digit
// group of the card, alone or in any form, the line's word, or a piece of the example key. Empty when there is none.
QString fixtureTextIn(Fixture& f,const QString& id,const QJsonObject& operation){
 const auto json=withoutGeneratedValues(f,id,operation);
 for(const auto* piece:{"4111","1111","Card","AKIA","IOSFODNN","EXAMPLE"})if(json.contains(QLatin1String(piece)))return QString::fromLatin1(piece);
 return {};
}
// #1820: the check object with each kind set; kinds not named are off.
QJsonObject kinds(const QJsonObject& chosen){QJsonObject all{{"email","off"},{"phone","off"},{"ip","off"},{"card","off"},{"key","off"},{"name","off"},{"list","off"}};for(auto it=chosen.begin();it!=chosen.end();++it)all[it.key()]=it.value();return {{"enabled",true},{"kinds",all}};}
const auto everyKind=kinds({{"email","redact"},{"phone","redact"},{"ip","redact"},{"card","redact"},{"key","redact"},{"name","redact"},{"list","redact"}});
// #2179: a Share as one page fixture over the same resident: uploads made with the check off, then the check turned on
// (every kind on Redact) for the page, which pages must pass like any upload.
struct PageFixture:Fixture {
 std::unique_ptr<PageService> pages;
 explicit PageFixture(QImage image):Fixture(std::move(image),false){
  provider->pageable=true;operations->setEncryptHooks([](const QString&,const QJsonObject&){return QJsonObject{{"state","passed"}};},[](const QString&,const QJsonObject&){return QString();});
  pages=std::make_unique<PageService>(*operations);
 }
 // One file uploaded as it is; answers its History ID.
 QString upload(const QString& path){
  const auto started=call([&](JsonReply r){operations->uploadFiles({path},{},{},r,"report");});if(started.error)return {};
  const auto id=started.result["operationId"].toString();
  if(!putgd::test::waitFor([&]{return !Operation::activeState(inspect(id)["state"].toString())&&operations->diagnostics()["activeOperations"].toInt()==0;},40000))return {};
  return inspect(id)["items"].toArray().first().toObject()["artifact"].toObject()["id"].toString();
 }
 void checkEverything(){check(everyKind);}
 void check(const QJsonObject& kinds){auto doc=settings->document();auto preferences=doc["preferences"].toObject();preferences["sensitiveTextCheck"]=kinds;doc["preferences"]=preferences;QVERIFY(settings->save(doc,settings->revision()));}
 QString artifactPath(const QString& historyId){HistoryStore journal(operations->databasePath());const auto op=journal.operation(journal.detail(historyId).value("operationId").toString());for(const auto& item:op.items)if(item.artifact.id==historyId)return item.artifact.path;return {};}
 Call share(const QJsonObject& params){return call([&](JsonReply r){pages->share(params,r);});}
};
QByteArray pngBytes(const QImage& image){QByteArray out;QBuffer buffer(&out);buffer.open(QIODevice::WriteOnly);image.save(&buffer,"PNG");return out;}
// How much of a band of the uploaded or saved image is black: a cover fills the digits' band, text alone does not.
double blackShare(const QImage& image,const QRect& band){
 int black=0;const auto rgb=image.convertToFormat(QImage::Format_RGB32);
 for(int y=band.top();y<=band.bottom();++y)for(int x=band.left();x<=band.right();++x)black+=qGray(rgb.pixel(x,y))<40;
 return double(black)/(band.width()*band.height());
}
// The digits of page()'s line `row` (40 px monospace from x=40, baseline 80+70*row): after the first word.
QRect digits(int row){return QRect(220,52+70*row,320,24);}
QImage uploaded(OperationService& operations,const QString& id){
 HistoryStore journal(operations.databasePath());const auto item=journal.operation(id).items.first();
 QFile artifact(item.artifact.path);if(!artifact.open(QIODevice::ReadOnly))return {};return QImage::fromData(artifact.readAll(),"PNG");
}
}

class SensitiveCheckTest:public QObject {
 Q_OBJECT
private slots:
 void initTestCase(){
  QVERIFY(applyResidentAllocatorPolicy());
  if(!QFileInfo(QCoreApplication::applicationDirPath()+"/putgd-ocr").isExecutable())QSKIP("putgd-ocr is not built here");
 }
 // Nothing found: the upload goes ahead with no decision and no findings.
 void aCleanCaptureUploadsWithoutAsking(){
  Fixture f(page({"Meeting notes for Tuesday"}));PUTGD_TRY_VERIFY(f.operations->ready());
  const auto id=f.start();QVERIFY(!id.isEmpty());
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.inspect(id)["state"].toString(),QString("completed"),40000);
  QCOMPARE(f.provider->uploads.load(),1);QVERIFY(!f.inspect(id).contains("sensitive"));
 }
 // A card number pauses the upload until operation.decide; Upload anyway sends the original.
 void aCardNumberWaitsAndUploadAnywaySendsTheOriginal(){
  Fixture f(page(card));PUTGD_TRY_VERIFY(f.operations->ready());
  const auto id=f.start();
  QVERIFY(f.reaches(id,"sensitive_text_found"));
  const auto found=f.inspect(id)["sensitive"].toObject();
  QCOMPARE(found["found"].toObject()["card"].toInt(),1);QVERIFY(found["complete"].toBool());QCOMPARE(f.provider->uploads.load(),0);
  // Only the kinds and counts: nothing recognized reaches the operation, in a field of its own or in any other.
  QCOMPARE(f.inspect(id)["sensitive"].toObject(),(QJsonObject{{"found",QJsonObject{{"card",1}}},{"complete",true},{"prompt",1}}));
  {const auto leak=fixtureTextIn(f,id,f.inspect(id));QVERIFY2(leak.isEmpty(),qPrintable(leak));}
  QCOMPARE(call([&](JsonReply r){f.operations->decideSensitive(id,"later",r);}).error.code,QString("invalid_request"));
  const auto decided=call([&](JsonReply r){f.operations->decideSensitive(id,"upload",r);});QVERIFY2(!decided.error,qPrintable(decided.error.code));
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.inspect(id)["state"].toString(),QString("completed"),20000);
  QCOMPARE(f.provider->uploads.load(),1);
  QCOMPARE(call([&](JsonReply r){f.operations->decideSensitive(id,"upload",r);}).error.code,QString("sensitive_decision_unavailable"));
 }
 // Cancel uploads nothing; with Keep a local copy on, the capture stays as a local item.
 void cancelKeepsOnlyALocalCopy(){
  Fixture f(page(key),true,true);PUTGD_TRY_VERIFY(f.operations->ready());
  const auto id=f.start({{"sensitiveText","prompt"}});
  QVERIFY(f.reaches(id,"sensitive_text_found"));
  QCOMPARE(f.inspect(id)["sensitive"].toObject()["found"].toObject()["key"].toInt(),1);
  Call first,second;
  f.operations->decideSensitive(id,"cancel",[&](Error e,QJsonObject r){first={e,r,true};});
  f.operations->decideSensitive(id,"upload",[&](Error e,QJsonObject r){second={e,r,true};});
  PUTGD_TRY_VERIFY(first.done&&second.done);
  QVERIFY2(!first.error,qPrintable(first.error.code));
  QVERIFY2(QStringList({"editor_finalizing","sensitive_decision_unavailable"}).contains(second.error.code),qPrintable(second.error.code));
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.inspect(id)["state"].toString(),QString("completed"),20000);
  QCOMPARE(f.provider->uploads.load(),0);
  const auto items=f.inspect(id)["items"].toArray();QCOMPARE(items.size(),1);QCOMPARE(items.first().toObject()["uploadStatus"].toString(),QString("local_only"));
 }
 // A file from a file manager that changes after its check is never uploaded unchecked.
 void aFileChangedAfterItsCheckIsNotUploaded(){
  Fixture f(page(card));PUTGD_TRY_VERIFY(f.operations->ready());
  const auto path=f.dir.filePath("receipt.png");QVERIFY(page(card).save(path,"PNG"));
  const auto started=call([&](JsonReply r){f.operations->uploadFiles({path},{},{},r,"report");});QVERIFY2(!started.error,qPrintable(started.error.code));
  const auto id=started.result["operationId"].toString();
  QVERIFY(f.reaches(id,"sensitive_text_found"));
  QVERIFY(page({"A different receipt 4111 1111 1111 1111"}).save(path,"PNG"));
  QVERIFY(!call([&](JsonReply r){f.operations->decideSensitive(id,"upload",r);}).error);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.inspect(id)["state"].toString(),QString("failed"),20000);
  QCOMPARE(f.inspect(id)["error"].toObject()["details"].toObject()["cause"].toString(),QString("file_changed"));
  QCOMPARE(f.provider->uploads.load(),0);
 }
 // #1898: Redact and upload covers both auto-redact and warned findings in one step, keeps the uncovered original locally, and leaks nothing.
 void redactAndUploadSendsThePreviewedCoversInOneStep(){
  Fixture f(page({card.first(),key.first()}),true,true,kinds({{"card","redact"},{"key","warn"}}));PUTGD_TRY_VERIFY(f.operations->ready());
  const auto id=f.start();QVERIFY(f.reaches(id,"sensitive_text_found"));
  QCOMPARE(f.inspect(id)["sensitive"].toObject()["found"].toObject(),(QJsonObject{{"key",1}}));
  bool editing=false;
  const auto decided=call([&](JsonReply r){f.operations->decideSensitive(id,"redact_upload",r);});QVERIFY2(!decided.error,qPrintable(decided.error.code));
  QCOMPARE(decided.result["decided"].toString(),QString("redact_upload"));
  QVERIFY(putgd::test::waitFor([&]{const auto op=f.inspect(id);editing=editing||op["phase"]=="editing";return !Operation::activeState(op["state"].toString());},20000));
  QCOMPARE(f.inspect(id)["state"].toString(),QString("completed"));QVERIFY2(!editing,"no editor step");QCOMPARE(f.provider->uploads.load(),1);
  const auto image=uploaded(*f.operations,id);
  QVERIFY2(blackShare(image,digits(0))>0.7,"the card, on Redact automatically, is covered");QVERIFY2(blackShare(image,digits(1))>0.7,"the key, on Warn, is covered too");
  const auto sensitive=f.inspect(id)["sensitive"].toObject();
  QCOMPARE(sensitive["covered"].toObject(),(QJsonObject{{"card",1},{"key",1}}));QVERIFY(sensitive["complete"].toBool());
  const auto original=sensitive["original"].toObject();QCOMPARE(original["status"].toString(),QString("saved"));QCOMPARE(original["paths"].toArray().size(),1);
  const QImage kept(original["paths"].toArray().first().toString());QVERIFY(blackShare(kept,digits(0))<0.4);QVERIFY(blackShare(kept,digits(1))<0.4);
  QCOMPARE(f.inspect(id)["sensitive"].toObject(),(QJsonObject{{"found",QJsonObject{{"key",1}}},{"covered",QJsonObject{{"card",1},{"key",1}}},{"complete",true},{"original",keptOriginal(f,sensitive)}}));
  {const auto leak=fixtureTextIn(f,id,f.inspect(id));QVERIFY2(leak.isEmpty(),qPrintable(leak));}
 }
 // #1820: every kind on Redact automatically: the card is covered and the capture uploads with no decision.
 void everyKindOnRedactUploadsCoveredWithoutAsking(){
  Fixture f(page(card),true,true,everyKind);PUTGD_TRY_VERIFY(f.operations->ready());
  const auto id=f.start();QVERIFY(!id.isEmpty());
  bool asked=false;
  const auto settled=[&]{const auto op=f.inspect(id);asked=asked||op["phase"]=="sensitive_text_found";return !Operation::activeState(op["state"].toString());};
  QVERIFY(putgd::test::waitFor(settled,40000));QCOMPARE(f.inspect(id)["state"].toString(),QString("completed"));
  QVERIFY(!asked);QCOMPARE(f.provider->uploads.load(),1);
  const auto sensitive=f.inspect(id)["sensitive"].toObject();
  QCOMPARE(sensitive["covered"].toObject()["card"].toInt(),1);QVERIFY(sensitive["complete"].toBool());QVERIFY(sensitive["found"].toObject().isEmpty());
  const auto image=uploaded(*f.operations,id);QVERIFY(!image.isNull());QVERIFY2(blackShare(image,digits(0))>0.7,qPrintable(QString::number(blackShare(image,digits(0)))));
  const auto original=sensitive["original"].toObject();QCOMPARE(original["status"].toString(),QString("saved"));QCOMPARE(original["paths"].toArray().size(),1);
  const QImage kept(original["paths"].toArray().first().toString());QVERIFY(!kept.isNull());QVERIFY(blackShare(kept,digits(0))<0.4);
  {const auto leak=fixtureTextIn(f,id,f.inspect(id));QVERIFY2(leak.isEmpty(),qPrintable(leak));}
 }
 // #1941: a QR code holding a 2FA secret is covered solid before upload, unreadable by putgd-ocr,
 // and its secret reaches no record, History, log or file on disk.
 void aSecretQrCodeIsCoveredBeforeUpload(){
  const QByteArray seed=QByteArray("JBSWY3DP")+"EHPK3PXP"+"KZ4TQ7MA";
  const QByteArray content="otpauth://totp/Example:alice@example.com?secret="+seed+"&issuer=Example";
  qr::Matrix matrix;QVERIFY(!qr::encode(content,matrix));
  const int scale=6;const auto code=qr::image(matrix,scale);
  auto capture=page({QStringLiteral("Scan to connect")});
  capture=capture.copy(0,0,capture.width(),capture.height()+code.height()+40);
  {QPainter painter(&capture);painter.fillRect(0,150,capture.width(),capture.height()-150,Qt::white);painter.drawImage(40,150,code);}
  const QRect symbol(40+qr::quietZone*scale,150+qr::quietZone*scale,matrix.size*scale,matrix.size*scale);
  Fixture f(capture,true,true,kinds({{"key","redact"}}));PUTGD_TRY_VERIFY(f.operations->ready());
  const auto id=f.start();QVERIFY(!id.isEmpty());
  bool asked=false;
  QVERIFY(putgd::test::waitFor([&]{const auto op=f.inspect(id);asked=asked||op["phase"]=="sensitive_text_found";return !Operation::activeState(op["state"].toString());},60000));
  QVERIFY(!asked);
  QCOMPARE(f.inspect(id)["state"].toString(),QString("completed"));QCOMPARE(f.provider->uploads.load(),1);
  const auto sensitive=f.inspect(id)["sensitive"].toObject();
  QCOMPARE(sensitive["covered"].toObject(),(QJsonObject{{"key",1}}));
  const auto image=uploaded(*f.operations,id);QVERIFY(!image.isNull());
  QCOMPARE(blackShare(image,symbol.adjusted(-scale,-scale,scale,scale)),1.0);
  TextJob job(QCoreApplication::applicationDirPath()+"/putgd-ocr");
  QStringList data;for(const auto& d:{QStringLiteral("/usr/share/tesseract-ocr/5/tessdata"),QStringLiteral("/usr/share/tesseract/tessdata"),QStringLiteral("/usr/share/tessdata")})if(QFileInfo::exists(d+"/eng.traineddata"))data.append(d);
  if(data.isEmpty())QSKIP("English language data is not installed");
  job.setEngine(QStringLiteral("tesseract"));job.setDataDirectories(data);TextJob::Options options;options.languages={"eng"};
  Error error;const auto before=job.recognize(capture,options,error);QVERIFY2(!error,qPrintable(error.code));QCOMPARE(before.codes.size(),1);QCOMPARE(before.codes.first().text.toUtf8(),content);
  const auto after=job.recognize(image,options,error);QVERIFY2(!error,qPrintable(error.code));QVERIFY(after.codes.isEmpty());
  const auto record=QJsonDocument(f.inspect(id)).toJson();
  for(const QByteArray& part:{seed,QByteArray("otpauth")})QVERIFY2(!record.contains(part),record.constData());
  for(QDirIterator it(f.dir.path(),QDir::Files|QDir::Hidden,QDirIterator::Subdirectories);it.hasNext();){
   QFile file(it.next());if(!file.open(QIODevice::ReadOnly))continue;
   const auto bytes=file.readAll();QVERIFY2(!bytes.contains(seed),qPrintable(it.filePath()));QVERIFY2(!it.fileName().contains(QString::fromLatin1(seed)),qPrintable(it.filePath()));
  }
 }
 // #1820: a check that can't finish asks, even with every kind on Redact automatically; what was found is covered first.
 void anUnfinishedCheckAsksEvenWithEveryKindOnRedact(){
  Fixture f(page(card),true,false,everyKind,QJsonArray{"eng","zzz"});PUTGD_TRY_VERIFY(f.operations->ready());
  const auto id=f.start();
  QVERIFY(f.reaches(id,"sensitive_text_found"));
  const auto sensitive=f.inspect(id)["sensitive"].toObject();
  QVERIFY(!sensitive["complete"].toBool());QCOMPARE(sensitive["reason"].toString(),QString("language_missing"));QCOMPARE(sensitive["covered"].toObject()["card"].toInt(),1);
  QCOMPARE(f.provider->uploads.load(),0);
  QVERIFY(!call([&](JsonReply r){f.operations->decideSensitive(id,"upload",r);}).error);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.inspect(id)["state"].toString(),QString("completed"),20000);
  QVERIFY(blackShare(uploaded(*f.operations,id),digits(0))>0.7);
  QVERIFY(!f.inspect(id)["sensitive"].toObject()["complete"].toBool());
 }
 // #2179: a page item whose bytes changed after Share (same size) is never checked, covered and shared in its new form.
 void aPageItemChangedBeforeItsCheckIsNotCovered(){
  PageFixture f(page({"nothing"}));PUTGD_TRY_VERIFY(f.operations->ready());
  auto first=pngBytes(page(card)),second=pngBytes(page(key));const auto size=std::max(first.size(),second.size());
  first.append(QByteArray(size-first.size(),'\0'));second.append(QByteArray(size-second.size(),'\0'));
  const auto path=f.dir.filePath("receipt.png");{QFile file(path);QVERIFY(file.open(QIODevice::WriteOnly));file.write(first);}
  const auto item=f.upload(path);QVERIFY(!item.isEmpty());const auto uploads=f.provider->uploads.load();
  const auto artifact=f.artifactPath(item);const auto mode=QFile::permissions(artifact);
  QFile::setPermissions(artifact,mode|QFile::WriteOwner);{QFile file(artifact);QVERIFY(file.open(QIODevice::WriteOnly|QIODevice::Truncate));file.write(second);}QFile::setPermissions(artifact,mode);
  f.checkEverything();
  const auto shared=f.share({{"items",QJsonArray{QJsonObject{{"historyId",item}}}},{"sensitiveText","report"}});QVERIFY2(!shared.error,qPrintable(shared.error.message));
  const auto id=shared.result["operationId"].toString();
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.inspect(id)["state"].toString(),QString("failed"),60000);
  QCOMPARE(f.inspect(id)["error"].toObject()["code"].toString(),QString("page_item_changed"));
  QCOMPARE(f.provider->uploads.load(),uploads);
  HistoryStore journal(f.operations->databasePath());QVERIFY(!journal.operation(id).items.first().page.value("items").toArray().first().toObject().value("covered").toBool());
 }
 // #2179: when saving a covered copy fails, the draft never falls back to the unredacted original.
 void aCoverThatCantBeSavedNeverFallsBackToTheOriginal(){
  PageFixture f(page({"nothing"}));PUTGD_TRY_VERIFY(f.operations->ready());
  const auto path=f.dir.filePath("receipt.png");QVERIFY(page(card).save(path,"PNG"));
  const auto item=f.upload(path);QVERIFY(!item.isEmpty());const auto uploads=f.provider->uploads.load();
  QVERIFY(!call([&](JsonReply r){f.pages->addToDraft({item},r);}).error);
  f.checkEverything();f.operations->setStageFailureForTesting(true);
  const auto shared=f.share({{"fromDraft",true},{"sensitiveText","report"}});QVERIFY2(!shared.error,qPrintable(shared.error.message));
  const auto id=shared.result["operationId"].toString();
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.inspect(id)["state"].toString(),QString("failed"),60000);
  QCOMPARE(f.provider->uploads.load(),uploads);f.operations->setStageFailureForTesting(false);
  PUTGD_TRY_VERIFY(!call([&](JsonReply r){f.pages->draft("get",{},r);}).result["draft"].toObject()["rows"].toArray().isEmpty());
  const auto answer=call([&](JsonReply r){f.pages->draft("get",{},r);}).result;const auto row=answer["rows"].toArray().first().toObject();
  QVERIFY(!row.value("available").toBool());QCOMPARE(row.value("reason").toString(),QString("covered_lost"));
  QVERIFY(!row.contains("previewPath"));
  auto off=kinds({});off["enabled"]=false;f.check(off);
  const auto again=f.share({{"fromDraft",true}});
  QCOMPARE(again.error.code,QString("page_item_unavailable"));QCOMPARE(again.error.details.value("reason").toString(),QString("covered_lost"));
  PUTGD_COMPARE_STEADY(f.provider->uploads.load(),uploads,500);
 }
 // #2364: With PaddleOCR selected, a missing model pauses the upload as incomplete, never reporting clean.
 void paddleUnavailableNeverReportsClean(){
  Fixture f(page(card));PUTGD_TRY_VERIFY(f.operations->ready());
  OcrModelService models(*f.settings,QStringLiteral("/bin/false"),{},f.dir.filePath("empty-models"));
  models.setOrtStatusForTesting(true,QStringLiteral("1.21.0"));
  f.operations->setOcrModelService(&models);
  auto doc=f.settings->document();auto prefs=doc["preferences"].toObject();
  prefs["textRecognitionEngine"]="paddle";doc["preferences"]=prefs;
  QVERIFY(f.settings->save(doc,f.settings->revision()));
  const auto id=f.start();QVERIFY(!id.isEmpty());
  QVERIFY(f.reaches(id,"sensitive_text_found"));
  const auto sensitive=f.inspect(id)["sensitive"].toObject();
  QVERIFY(!sensitive["complete"].toBool());
  QCOMPARE(sensitive["reason"].toString(),QString("model_missing"));
  QCOMPARE(f.provider->uploads.load(),0);
  QVERIFY(!call([&](JsonReply r){f.operations->decideSensitive(id,"cancel",r);}).error);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.inspect(id)["state"].toString(),QString("cancelled"),20000);
 }
 // #2851: the only private item on a large capture, on one of its ordinary small lines. They were shrunk away
 // before recognition looked for text, so the check found nothing and uploaded the picture without asking.
 // The helper stops reading after 16 s, which a busy machine needs for a 4K picture, so ctest runs this one alone.
 void oneSmallKeyOnALargeCaptureAsksAndIsCovered(){
  if(qEnvironmentVariableIsSet("PUTGD_SKIP_LARGE_CAPTURE"))QSKIP("runs alone, as sensitive_check_large_capture_integration");
  QImage capture(3840,2160,QImage::Format_RGB32);capture.fill(Qt::white);
  QFont font("DejaVu Sans Mono");font.setPixelSize(13);const QFontMetrics metrics(font);
  const QPoint at(2300,1370);
  {QPainter painter(&capture);painter.setFont(font);painter.setPen(Qt::black);
   for(int row=-8;row<=8;++row)painter.drawText(at+QPoint(0,22*row),row?QStringLiteral("ordinary words fill the lines around it"):key.first());}
  const auto ink=metrics.tightBoundingRect(key.first().mid(4)).translated(at+QPoint(metrics.horizontalAdvance(key.first().left(4)),0));
  Fixture f(capture);PUTGD_TRY_VERIFY(f.operations->ready());
  // The app's own choice of engine: PaddleOCR where its runtime is installed.
  OcrModelService models(*f.settings,QStringLiteral("/bin/false"));f.operations->setOcrModelService(&models);
  const auto id=f.start();QVERIFY(!id.isEmpty());
  QVERIFY(f.reaches(id,"sensitive_text_found"));QCOMPARE(f.provider->uploads.load(),0);
  QCOMPARE(f.inspect(id)["sensitive"].toObject()["found"].toObject(),(QJsonObject{{"key",1}}));
  QVERIFY(!call([&](JsonReply r){f.operations->decideSensitive(id,"redact_upload",r);}).error);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(f.inspect(id)["state"].toString(),QString("completed"),40000);
  const auto image=uploaded(*f.operations,id);QVERIFY(!image.isNull());QCOMPARE(blackShare(image,ink),1.0);
 }
};
QTEST_MAIN(SensitiveCheckTest)
#include "test_sensitive_check.moc"

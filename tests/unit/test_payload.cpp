#include "core/ClipboardPayload.h"
#include "core/ArtifactStore.h"
#include "core/Settings.h"
#include <QBuffer>
#include <QCryptographicHash>
#include <QDir>
#include <QDateTime>
#include <QTemporaryDir>
#include <QMimeData>
#include <QFile>
#include <QFileInfo>
#include <QUuid>
#include <QTest>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include "fixtures/FileSizeLimit.h"
using namespace putgd;
class PayloadTest: public QObject {
 Q_OBJECT
private slots:
 void precedenceAndLimits() {
  QTemporaryDir d; QFile f(d.filePath("fixture.txt")); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("fixture"); f.close();
  QMimeData mime; mime.setText("https://example.invalid"); mime.setUrls({QUrl::fromLocalFile(f.fileName())});
  auto p=ClipboardPayload::fromMime(mime, ResourceLimits{}); QVERIFY(!p.error); QCOMPARE(p.payload.kind,QString("files"));
  mime.setUrls({}); mime.setImageData(QImage(2,2,QImage::Format_RGB32));
  p=ClipboardPayload::fromMime(mime,ResourceLimits{}); QCOMPARE(p.payload.kind,QString("image"));
  QMimeData url;url.setUrls({QUrl("https://example.invalid/no-fetch")});url.setText("https://example.invalid/no-fetch");auto urlResult=ClipboardPayload::fromMime(url,ResourceLimits{});QVERIFY(!urlResult.error);QCOMPARE(urlResult.payload.kind,QString("text"));QCOMPARE(urlResult.payload.bytes,QByteArray("https://example.invalid/no-fetch"));
  QMimeData empty; QVERIFY(ClipboardPayload::fromMime(empty,ResourceLimits{}).error);
  ResourceLimits limits; limits.clipboardTextBytes=3; QMimeData text; text.setText("long"); QCOMPARE(ClipboardPayload::fromMime(text,limits).error.code,QString("input_excessive"));
 }
 void contentRoutingAndBoundedPrivatePreviews() {
  QTemporaryDir d;ArtifactStore store(d.filePath("spool"));ClipboardPayload image;image.kind="image";image.image=QImage(512,512,QImage::Format_RGB32);image.image.fill(Qt::red);auto acquired=store.acquire("image",image,ResourceLimits{});QVERIFY(!acquired.error);auto artifact=acquired.artifacts[0];QCOMPARE(artifact.category,QString("images"));const auto preview=store.preview(artifact,4096,1000000);QVERIFY(!preview.isEmpty());QImage thumbnail(preview);QVERIFY(thumbnail.width()<=256);QVERIFY(thumbnail.height()<=256);QVERIFY(store.preview(artifact,0,1000000).isEmpty());QVERIFY(store.preview(artifact,1,1000000,false,false).isEmpty());
  QFile movie(d.filePath("movie.bin"));QVERIFY(movie.open(QIODevice::WriteOnly));movie.write(QByteArray::fromHex("000000186674797069736f6d0000020069736f6d69736f32"));movie.close();ClipboardPayload files;files.kind="files";files.files={movie.fileName()};auto video=store.acquire("video",files,ResourceLimits{});QVERIFY(!video.error);QVERIFY(video.artifacts[0].mime.startsWith("video/"));QCOMPARE(video.artifacts[0].category,QString("videos"));store.clearPreviews();QVERIFY(QFile::exists(preview));store.clearPreviews(true);QVERIFY(!QFile::exists(preview));QVERIFY(!store.verify(artifact));
 }
 void imageWithItsVerifiedPngIsStoredAsThosePngBytes() {
  // The X11 capture helper's PNG arrives with its decoded pixels; the store keeps those bytes instead of encoding again.
  QTemporaryDir d;ArtifactStore store(d.filePath("spool"));ClipboardPayload image;image.kind="image";image.mime="image/png";
  image.image=QImage(64,32,QImage::Format_RGB32);image.image.fill(Qt::darkCyan);
  QBuffer buffer(&image.encodedPng);buffer.open(QIODevice::WriteOnly);QVERIFY(image.image.save(&buffer,"PNG",0));buffer.close();
  auto acquired=store.acquire("helper",image,ResourceLimits{});QVERIFY2(!acquired.error,qPrintable(acquired.error.code));QCOMPARE(acquired.artifacts.size(),1);
  QFile stored(acquired.artifacts[0].path);QVERIFY(stored.open(QIODevice::ReadOnly));QCOMPARE(stored.readAll(),image.encodedPng);
  QCOMPARE(acquired.artifacts[0].sha256,QString::fromLatin1(QCryptographicHash::hash(image.encodedPng,QCryptographicHash::Sha256).toHex()));
  QCOMPARE(acquired.artifacts[0].mime,QString("image/png"));
 }
 void previewLifetimeAndMigration(){
  QTemporaryDir dir;ArtifactStore store(dir.filePath("artifacts"));
  Artifact a;a.category="images";a.path=dir.filePath("original");
  QImage image(600,400,QImage::Format_RGB32);image.fill(Qt::red);QVERIFY(image.save(a.path,"PNG"));
  QStringList thumbs,details;
  for(int i=0;i<3;++i){
   a.id=QUuid::createUuid().toString(QUuid::WithoutBraces);
   thumbs<<store.preview(a,1000000,240000,true);
   details<<dir.filePath("previews/detail/"+a.id+".png");
   QCOMPARE(QImage(details.last()).size(),image.size());
  }
  QVERIFY(!QImage(details.first()).isNull());
  store.trimPreviews(2*QFileInfo(details.last()).size(),true);
  QVERIFY(!QFileInfo::exists(details.first()));QVERIFY(QFileInfo::exists(details[1]));
  const auto unrelated=dir.filePath("previews/detail/"+a.id+"-backup.png");
  QVERIFY(image.save(unrelated,"PNG"));
  store.clearPreviews();
  QVERIFY(QFileInfo::exists(unrelated));
  for(const auto& path:thumbs)QVERIFY(QFileInfo::exists(path));
  for(const auto& path:details)QVERIFY(!QFileInfo::exists(path));
  QVERIFY(image.save(thumbs.last(),"PNG"));
  QVERIFY(store.adoptPreview(a.id,1000000,true,true));
  QVERIFY(image.save(thumbs[1],"PNG"));
  QFile legacy(thumbs[1]);QVERIFY(legacy.open(QIODevice::ReadWrite));
  const auto old=QDateTime::currentDateTimeUtc().addDays(-7);
  QVERIFY(legacy.setFileTime(old,QFileDevice::FileModificationTime));legacy.close();
  QVERIFY(store.adoptPreview(QFileInfo(thumbs[1]).completeBaseName(),1000000,false,true));
  QCOMPARE(QFileInfo(thumbs[1]).lastModified().toMSecsSinceEpoch(),old.toMSecsSinceEpoch());
  QCOMPARE(QFileInfo(details[1]).lastModified().toMSecsSinceEpoch(),old.toMSecsSinceEpoch());
  QCOMPARE(QImage(thumbs.last()).width(),256);QCOMPARE(QImage(details.last()).width(),600);
  ArtifactStore::setDiskForTesting(1,1000000);
  const auto paused=store.preview(a,1000000,240000,true);
  ArtifactStore::setDiskForTesting(-1,-1);
  QVERIFY(paused.isEmpty());QVERIFY(QFileInfo::exists(thumbs.last()));
  ArtifactStore::removePreviews(dir.path(),{a.id});
  QVERIFY(!QFileInfo::exists(thumbs.last()));QVERIFY(!QFileInfo::exists(details.last()));
  store.trimPreviews(1,false);QVERIFY(!QFileInfo::exists(thumbs.first()));
  QVERIFY(QFileInfo::exists(a.path));
 }
 void trimPreviewsScansOutsideLockAndMergesConcurrentCache(){
  constexpr qint64 oldBytes=2000;
  auto writeOld=[&](const QString& folder,int ageSecs){
   const auto id=QUuid::createUuid().toString(QUuid::WithoutBraces);
   const auto path=folder+"/"+id+".png";
   QFile f(path);if(!f.open(QIODevice::WriteOnly))return QPair<QString,QString>{};
   if(f.write(QByteArray(oldBytes,'p'))!=oldBytes)return QPair<QString,QString>{};
   f.close();
   QFile t(path);
   if(!t.open(QIODevice::ReadWrite)||!t.setFileTime(QDateTime::currentDateTimeUtc().addSecs(-ageSecs),QFileDevice::FileModificationTime))return QPair<QString,QString>{};
   t.close();
   return qMakePair(id,path);
  };
  struct ScanGuard {
   std::mutex& m;std::condition_variable& cv;bool& release;std::thread& worker;
   ~ScanGuard(){
    {std::lock_guard lk(m);release=true;}
    cv.notify_all();
    if(worker.joinable())worker.join();
    ArtifactStore::setPreviewScanHookForTesting({});
   }
  };
  // Verify concurrent cache() and removePreviews() both before and after the directory scan sees disk.
  for(bool pauseAfterScan:{true,false}){
   QTemporaryDir dir;ArtifactStore store(dir.filePath("artifacts"));
   const auto previews=dir.filePath("previews");QVERIFY(QDir().mkpath(previews));
   const auto old0=writeOld(previews,40),old1=writeOld(previews,30),old2=writeOld(previews,20),removed=writeOld(previews,10);
   QVERIFY(!old0.second.isEmpty()&&!old1.second.isEmpty()&&!old2.second.isEmpty()&&!removed.second.isEmpty());
   Artifact fresh;fresh.id=QUuid::createUuid().toString(QUuid::WithoutBraces);fresh.category="images";fresh.path=dir.filePath("fresh.png");
   QImage image(128,128,QImage::Format_RGB32);image.fill(Qt::darkGreen);QVERIFY(image.save(fresh.path,"PNG"));
   std::mutex gateMutex;std::condition_variable gateCv;bool inScan=false,releaseScan=false;
   ArtifactStore::setPreviewScanHookForTesting([&](bool after){
    if(after!=pauseAfterScan)return;
    std::unique_lock lk(gateMutex);inScan=true;gateCv.notify_all();
    gateCv.wait(lk,[&]{return releaseScan;});
   });
   std::thread trimmer([&]{store.trimPreviews(10*1024*1024,false);});
   ScanGuard guard{gateMutex,gateCv,releaseScan,trimmer};
   {std::unique_lock lk(gateMutex);QVERIFY(gateCv.wait_for(lk,std::chrono::seconds(5),[&]{return inScan;}));}
   // cache() and removePreviews() must finish without waiting for trimPreviews()'s scan.
   const auto freshPath=store.preview(fresh,10*1024*1024,256*256,false,false);
   QVERIFY(!freshPath.isEmpty());QVERIFY(QFileInfo::exists(freshPath));
   ArtifactStore::removePreviews(dir.path(),{removed.first});
   QVERIFY(!QFileInfo::exists(removed.second));
   {std::lock_guard lk(gateMutex);releaseScan=true;}
   gateCv.notify_all();trimmer.join();
   ArtifactStore::setPreviewScanHookForTesting({});
   const qint64 freshBytes=QFileInfo(freshPath).size();QVERIFY(freshBytes>0);
   // Exact byte accounting proves fresh is neither lost nor double-counted and removed is not retained.
   store.trimPreviews(3*oldBytes+freshBytes-1,false);
   QVERIFY(!QFileInfo::exists(old0.second));QVERIFY(QFileInfo::exists(old1.second));QVERIFY(QFileInfo::exists(old2.second));QVERIFY(QFileInfo::exists(freshPath));
   store.trimPreviews(2*oldBytes+freshBytes,false);
   QVERIFY(QFileInfo::exists(old1.second));QVERIFY(QFileInfo::exists(old2.second));QVERIFY(QFileInfo::exists(freshPath));
   store.trimPreviews(oldBytes+freshBytes,false);
   QVERIFY(!QFileInfo::exists(old1.second));QVERIFY(QFileInfo::exists(old2.second));QVERIFY(QFileInfo::exists(freshPath));
   store.trimPreviews(freshBytes,false);
   QVERIFY(!QFileInfo::exists(old2.second));QVERIFY(QFileInfo::exists(freshPath));
  }
  // Verify keep=true preserves thumbnails while trimming details in LRU order.
  {
   QTemporaryDir dir;ArtifactStore store(dir.filePath("artifacts"));
   const auto previews=dir.filePath("previews"),details=previews+"/detail";
   QVERIFY(QDir().mkpath(details));
   const auto t0=writeOld(previews,40),t1=writeOld(previews,30),t2=writeOld(previews,20);
   const auto d0=writeOld(details,40),d1=writeOld(details,30),d2=writeOld(details,20);
   QVERIFY(!t0.second.isEmpty()&&!t1.second.isEmpty()&&!t2.second.isEmpty()&&!d0.second.isEmpty()&&!d1.second.isEmpty()&&!d2.second.isEmpty());
   store.trimPreviews(oldBytes,true);
   QVERIFY(!QFileInfo::exists(d0.second));QVERIFY(!QFileInfo::exists(d1.second));QVERIFY(QFileInfo::exists(d2.second));
   QVERIFY(QFileInfo::exists(t0.second));QVERIFY(QFileInfo::exists(t1.second));QVERIFY(QFileInfo::exists(t2.second));
  }
  // Verify a stale scan for an older root never overwrites a newer root's index.
  {
   QTemporaryDir dirA,dirB;ArtifactStore storeA(dirA.filePath("artifacts")),storeB(dirB.filePath("artifacts"));
   QVERIFY(QDir().mkpath(dirA.filePath("previews")));QVERIFY(QDir().mkpath(dirB.filePath("previews")));
   const auto a0=writeOld(dirA.filePath("previews"),40);
   const auto b0=writeOld(dirB.filePath("previews"),30),b1=writeOld(dirB.filePath("previews"),20);
   QVERIFY(!a0.second.isEmpty()&&!b0.second.isEmpty()&&!b1.second.isEmpty());
   std::mutex gateMutex;std::condition_variable gateCv;bool inScan=false,releaseScan=false;
   std::atomic_bool paused{false};
   ArtifactStore::setPreviewScanHookForTesting([&](bool after){
    if(!after||paused.exchange(true))return;
    std::unique_lock lk(gateMutex);inScan=true;gateCv.notify_all();
    gateCv.wait(lk,[&]{return releaseScan;});
   });
   std::thread workerA([&]{storeA.trimPreviews(10*1024*1024,false);});
   ScanGuard guard{gateMutex,gateCv,releaseScan,workerA};
   {std::unique_lock lk(gateMutex);QVERIFY(gateCv.wait_for(lk,std::chrono::seconds(5),[&]{return inScan;}));}
   storeB.trimPreviews(10*1024*1024,false);
   int rescans=0;
   ArtifactStore::setPreviewScanHookForTesting([&](bool after){if(!after)++rescans;});
   {std::lock_guard lk(gateMutex);releaseScan=true;}
   gateCv.notify_all();workerA.join();
   storeB.trimPreviews(oldBytes,false);
   ArtifactStore::setPreviewScanHookForTesting({});
   QCOMPARE(rescans,0);
   QVERIFY(QFileInfo::exists(a0.second));QVERIFY(!QFileInfo::exists(b0.second));QVERIFY(QFileInfo::exists(b1.second));
  }
  // Verify clearPreviews(true) is never cancelled by a concurrent cache(keep=true) during its scan.
  {
   QTemporaryDir dir;ArtifactStore store(dir.filePath("artifacts"));
   const auto previews=dir.filePath("previews"),details=previews+"/detail";
   QVERIFY(QDir().mkpath(details));
   const auto t0=writeOld(previews,40),d0=writeOld(details,40);
   QVERIFY(!t0.second.isEmpty()&&!d0.second.isEmpty());
   Artifact fresh;fresh.id=QUuid::createUuid().toString(QUuid::WithoutBraces);fresh.category="images";fresh.path=dir.filePath("fresh.png");
   QImage image(128,128,QImage::Format_RGB32);image.fill(Qt::darkGreen);QVERIFY(image.save(fresh.path,"PNG"));
   std::mutex gateMutex;std::condition_variable gateCv;bool inScan=false,releaseScan=false;
   ArtifactStore::setPreviewScanHookForTesting([&](bool after){
    if(!after)return;
    std::unique_lock lk(gateMutex);inScan=true;gateCv.notify_all();
    gateCv.wait(lk,[&]{return releaseScan;});
   });
   std::thread clearer([&]{store.clearPreviews(true);});
   ScanGuard guard{gateMutex,gateCv,releaseScan,clearer};
   {std::unique_lock lk(gateMutex);QVERIFY(gateCv.wait_for(lk,std::chrono::seconds(5),[&]{return inScan;}));}
   const auto freshPath=store.preview(fresh,10*1024*1024,256*256,false,true);
   QVERIFY(!freshPath.isEmpty());
   {std::lock_guard lk(gateMutex);releaseScan=true;}
   gateCv.notify_all();clearer.join();
   ArtifactStore::setPreviewScanHookForTesting({});
   QVERIFY(!QFileInfo::exists(t0.second));QVERIFY(!QFileInfo::exists(d0.second));QVERIFY(!QFileInfo::exists(freshPath));
  }
 }
 void highPreviewsRespectBothCodecPathsAndTheCacheLimit() {
  QTemporaryDir dir;ArtifactStore store(dir.filePath("spool"));
  Artifact artifact;artifact.id=QUuid::createUuid().toString(QUuid::WithoutBraces);
  artifact.path=dir.filePath(artifact.id);artifact.category="images";
  // The viewer limit applies to each file, not the whole cache.
  QDir cache(dir.filePath("previews"));QVERIFY(cache.mkpath("."));
  QFile older(cache.filePath(QUuid::createUuid().toString(QUuid::WithoutBraces)+".png"));
  QVERIFY(older.open(QIODevice::WriteOnly));QVERIFY(older.resize(8*1024*1024));older.close();
  for(const auto* format:{"PNG","BMP"}){
   QImage image(1600,900,QImage::Format_RGB32);image.fill(Qt::darkCyan);
   QVERIFY(image.save(artifact.path,format));
   const auto path=store.preview(artifact,16*1024*1024,1600*900,true);
   QVERIFY(older.exists());
   QCOMPARE(QImage(path).size(),QSize(256,144));
   QCOMPARE(QImage(cache.filePath("detail/"+artifact.id+".png")).size(),QSize(1280,720));
   QVERIFY(store.preview(artifact,0,1600*900,true).isEmpty());
   QVERIFY(store.preview(artifact,64,1600*900,true,false).isEmpty());
   QVERIFY(store.preview(artifact,1024*1024,1600*900-1,true).isEmpty());
   QCOMPARE(QImage(path).size(),QSize(256,144));
   QCOMPARE(QImage(cache.filePath("detail/"+artifact.id+".png")).size(),QSize(1280,720));
   auto small=image.copy(0,0,360,640);small.setText("Comment","synthetic source annotation");
   QVERIFY(small.save(artifact.path,format));
   if(QByteArray(format)=="PNG")QVERIFY(!QImage(artifact.path).textKeys().isEmpty());
   QVERIFY(!store.preview(artifact,16*1024*1024,360*640,true).isEmpty());
   const QImage cached(cache.filePath("detail/"+artifact.id+".png"));
   QCOMPARE(cached.size(),QSize(360,640));QVERIFY(cached.textKeys().isEmpty());
   QCOMPARE(cached.pixelColor(0,0),small.pixelColor(0,0));
  }
 }
 void pngPreviewKeepsBoundsAndPixels() {
  QTemporaryDir d;ArtifactStore store(d.filePath("spool"));ClipboardPayload image;image.kind="image";
  image.image=QImage(512,256,QImage::Format_RGB32);image.image.fill(Qt::red);
  auto acquired=store.acquire(QUuid::createUuid().toString(QUuid::WithoutBraces),image,ResourceLimits{});
  QVERIFY(!acquired.error);const auto artifact=acquired.artifacts.constFirst();
  QVERIFY(QFileInfo(artifact.path).suffix().isEmpty());QCOMPARE(artifact.mime,QString("image/png"));
  QVERIFY(store.preview(artifact,4096,512*256-1).isEmpty());
  const auto path=store.preview(artifact,4096,512*256);QVERIFY(!path.isEmpty());
  const QImage preview(path);QCOMPARE(preview.size(),QSize(256,128));
  QCOMPARE(preview.pixelColor(10,10),QColor(Qt::red));QVERIFY(!store.verify(artifact));
 }
 void previewUsesContentWhenMimeIsInaccurate() {
  QTemporaryDir d;ArtifactStore store(d.filePath("spool"));
  const auto input=d.filePath(QUuid::createUuid().toString(QUuid::WithoutBraces));
  QImage image(32,16,QImage::Format_RGB32);image.fill(Qt::blue);QVERIFY(image.save(input,"BMP"));
  Artifact artifact;artifact.id=QUuid::createUuid().toString(QUuid::WithoutBraces);
  artifact.path=input;artifact.category="images";artifact.mime="image/png";
  const auto path=store.preview(artifact,4096,32*16);QVERIFY(!path.isEmpty());
  const QImage preview(path);QCOMPARE(preview.size(),QSize(256,128));
  QCOMPARE(preview.pixelColor(10,10),QColor(Qt::blue));
 }
 void destinationMaximumAndFreeDiskAreCheckedBeforeCopying() {
  QTemporaryDir d;
  auto write=[&](const QString& name,qint64 size){QFile f(d.filePath(name));if(!f.open(QIODevice::WriteOnly))return QString();f.write(QByteArray(size,'s'));return f.fileName();};
  ClipboardPayload p;p.kind="files";p.files={write("small.bin",10),write("large.bin",30)};
  ArtifactStore store(d.filePath("spool"));
  // #2428: in a list of several, the one too large is left out and the rest are stored.
  ArtifactStore side(d.filePath("side"));
  auto result=side.acquire("partial",p,ResourceLimits{},"clipboard",Settings::fromValidated(Settings::defaults()),{},20);
  QVERIFY2(!result.error,qPrintable(result.error.message));QCOMPARE(result.artifacts.size(),1);QCOMPARE(result.artifacts.first().bytes,10);
  QCOMPARE(result.skipped.size(),1);const auto left=result.skipped.first().toObject();
  QCOMPARE(left["index"].toInt(),1);QCOMPARE(left["name"].toString(),QString("large.bin"));QCOMPARE(left["code"].toString(),QString("destination_object_too_large"));
  QCOMPARE(left["bytes"].toDouble(),30.0);QCOMPARE(left["maximumObjectBytes"].toDouble(),20.0);
  // The Largest file limit leaves a file out the same way.
  ResourceLimits tight;tight.maxFileBytes=20;
  result=side.acquire("limit",p,tight,"clipboard",Settings::fromValidated(Settings::defaults()),{},1LL<<40);
  QVERIFY(!result.error);QCOMPARE(result.skipped.first().toObject()["code"].toString(),QString("input_excessive"));
  // A local-only save, with no destination, leaves nothing out: it fails on the file as before.
  QCOMPARE(side.acquire("local",p,tight,"clipboard",Settings::fromValidated(Settings::defaults())).error.code,QString("input_excessive"));
  // Every file too large: nothing is stored and the list fails with the first one's reason, as before.
  const auto both=p.files;p.files={p.files.at(1),write("larger.bin",40)};
  result=store.acquire("operation",p,ResourceLimits{},"clipboard",Settings::fromValidated(Settings::defaults()),{},20);
  QCOMPARE(result.error.code,QString("destination_object_too_large"));QCOMPARE(result.error.details["itemIndex"].toInt(),0);
  QVERIFY(result.error.message.contains("large.bin"));QVERIFY(result.artifacts.isEmpty());QVERIFY(result.skipped.isEmpty());
  QVERIFY(!QFileInfo::exists(d.filePath("spool/operation")));p.files=both;
  // The reserve is min(5%, 4 GB), at least 1 GB (#213).
  constexpr qint64 gib=1LL<<30;
  QCOMPARE(ArtifactStore::reserveFor(100*gib),4*gib);QCOMPARE(ArtifactStore::reserveFor(40*gib),2*gib);QCOMPARE(ArtifactStore::reserveFor(20*gib),gib);
  QCOMPARE(ArtifactStore::reserveFor(4*gib),gib);QCOMPARE(ArtifactStore::reserveFor(-1),gib);
  // Free space must hold the whole batch plus the reserve, in every limit mode.
  ArtifactStore::setDiskForTesting(gib+39,4*gib);
  result=store.acquire("operation",p,ResourceLimits{});
  QCOMPARE(result.error.code,QString("disk_space_insufficient"));QCOMPARE(result.error.details["requiredBytes"].toInteger(),40LL);
  QCOMPARE(result.error.details["reserveBytes"].toInteger(),gib);QVERIFY(result.error.message.contains("kept free for the system"));
  QVERIFY(QDir(d.filePath("spool")).entryList(QDir::AllEntries|QDir::Hidden|QDir::NoDotAndDotDot).isEmpty());
  ArtifactStore::setDiskForTesting(gib+40,4*gib);
  result=store.acquire("operation",p,ResourceLimits{});QVERIFY2(!result.error,qPrintable(result.error.message));QCOMPARE(result.artifacts.size(),2);
  // Bytes held by an import in flight are not free for a concurrent one.
  {ArtifactStore::DiskBudget seen;const auto held=ArtifactStore::reserveDisk(d.filePath("spool"),30,&seen);QVERIFY(held);
   QVERIFY(!ArtifactStore::reserveDisk(d.filePath("spool"),11,&seen));QCOMPARE(seen.reservedBytes,30LL);
   result=store.acquire("concurrent",p,ResourceLimits{});QCOMPARE(result.error.code,QString("disk_space_insufficient"));}
  // No bytes stay reserved once an import has finished.
  QCOMPARE(ArtifactStore::diskBudget(d.filePath("spool")).reservedBytes,0LL);
  QCOMPARE(ArtifactStore::diskBudget(d.filePath("spool")).available(),40LL);
  ArtifactStore::setDiskForTesting(-1,-1);
  const auto real=ArtifactStore::diskBudget(d.filePath("spool"));QVERIFY(real.freeBytes>0&&real.totalBytes>0&&real.reserveBytes>=gib);
  // Each budget names the limit that refused the file (every file over it: one alone would be left out, #2428).
  ResourceLimits small;small.maxFileBytes=5;
  result=store.acquire("other",p,small);QCOMPARE(result.error.code,QString("input_excessive"));QVERIFY(result.error.message.contains("Largest file"));
 }
 void batchAcquisitionIsAtomic() {
  QTemporaryDir d; QFile f(d.filePath("ok.txt")); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("synthetic"); f.close();
  ArtifactStore store(d.filePath("spool")); ClipboardPayload p; p.kind="files"; p.files={f.fileName(),d.filePath("missing.txt")};
  auto result=store.acquire("operation",p,ResourceLimits{}); QCOMPARE(result.error.code,QString("source_missing")); QVERIFY(result.artifacts.isEmpty());
  QVERIFY(!QDir(d.filePath("spool/operation")).exists()); QCOMPARE(result.error.details["itemIndex"].toInt(),1);
 }
 // #2809: a full disk cuts the queued copy short only when its buffer is written, and Qt 6.4 says that
 // save worked. The upload is refused; it never goes out cut short.
 void aCopyCutShortByAFullDiskIsNeverQueued() {
  QTemporaryDir d;ArtifactStore store(d.filePath("spool"));ClipboardPayload p;p.kind="text";p.bytes=QByteArray(8*1024,'x');
  Acquisition result;
  {FileSizeLimit limit(4*1024);QVERIFY(limit.set);result=store.acquire("operation",p,ResourceLimits{});}
  if(!result.error&&!result.artifacts.isEmpty())QCOMPARE(QFileInfo(result.artifacts[0].path).size(),qint64(p.bytes.size()));
  QCOMPARE(result.error.code,QString("artifact_io"));QVERIFY(result.artifacts.isEmpty());
  QVERIFY(!QDir(d.filePath("spool/operation")).exists());
 }
};
QTEST_GUILESS_MAIN(PayloadTest)
#include "test_payload.moc"

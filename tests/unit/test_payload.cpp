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
#include <QScopeGuard>
#include <QUuid>
#include <QTest>
#include <chrono>
#include <thread>
#include "fixtures/FileSizeLimit.h"
using namespace putgd;
namespace {
QString writePatternFile(const QString& path,qint64 bytes) {
 QFile f(path);
 if(!f.open(QIODevice::WriteOnly))return {};
 QByteArray block(1024*1024,Qt::Uninitialized);
 quint32 state=0x13579BDFu;
 qint64 remaining=bytes;
 while(remaining>0) {
  const qint64 n=qMin<qint64>(remaining,block.size());
  auto* out=reinterpret_cast<unsigned char*>(block.data());
  for(qint64 i=0;i<n;++i) {
   state^=state<<13;state^=state>>17;state^=state<<5;
   out[i]=static_cast<unsigned char>(state&0xFFu);
  }
  if(f.write(block.constData(),n)!=n)return {};
  remaining-=n;
 }
 f.close();
 return path;
}
QString independentQtSha256(const QString& path) {
 QFile f(path);
 if(!f.open(QIODevice::ReadOnly))return {};
 QCryptographicHash hash(QCryptographicHash::Sha256);
 if(!hash.addData(&f))return {};
 return QString::fromLatin1(hash.result().toHex());
}
}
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
 void runtimeLibcryptoMatchesQtDigestAcrossSizes() {
  QTemporaryDir d;ArtifactStore store(d.filePath("spool"));
  const auto restore=qScopeGuard([] {ArtifactStore::setFastHashForTesting(ArtifactStore::FastHashMode::Auto);});
  // 0 B via verify(): empty files are rejected by acquire() as source_empty, but verify() hashes 0 B directly.
  const QString emptyPath=writePatternFile(d.filePath("empty.bin"),0);QVERIFY(!emptyPath.isEmpty());
  Artifact emptyArtifact;emptyArtifact.path=emptyPath;emptyArtifact.bytes=0;
  emptyArtifact.sha256=QString::fromLatin1(QCryptographicHash::hash(QByteArray(),QCryptographicHash::Sha256).toHex());
  ArtifactStore::setFastHashForTesting(ArtifactStore::FastHashMode::ForceQt);
  QVERIFY(!store.verify(emptyArtifact));QVERIFY(!ArtifactStore::lastHashUsedLibcryptoForTesting());
  ArtifactStore::setFastHashForTesting(ArtifactStore::FastHashMode::ForceRuntimeLibcrypto);
  QVERIFY(!store.verify(emptyArtifact));
#ifdef Q_OS_LINUX
  QVERIFY(ArtifactStore::lastHashUsedLibcryptoForTesting());
#endif
  // 1 B, 64 KiB, 1 MiB, and 17 MiB (> 16 MiB threshold): bit-exact SHA-256 parity between Qt and runtime libcrypto.
  const QList<qint64> sizes={1,64*1024,1024*1024,17*1024*1024};
  for(int idx=0;idx<sizes.size();++idx) {
   const qint64 sz=sizes[idx];
   const QString src=writePatternFile(d.filePath(QString("src-%1.bin").arg(idx)),sz);QVERIFY(!src.isEmpty());
   const QString expectedHash=independentQtSha256(src);QCOMPARE(expectedHash.size(),64);
   ClipboardPayload p;p.kind="files";p.files={src};
   // Auto mode: < 16 MiB stays on Qt (without loading libcrypto); >= 16 MiB uses runtime libcrypto.
   ArtifactStore::setFastHashForTesting(ArtifactStore::FastHashMode::Auto);
   const QString autoOp=QUuid::createUuid().toString(QUuid::WithoutBraces);
   const auto autoRes=store.acquire(autoOp,p,ResourceLimits{});
   QVERIFY2(!autoRes.error,qPrintable(autoRes.error.message));
   QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),sz>=16*1024*1024?int(sz/(8*1024*1024)):0);
   QCOMPARE(autoRes.artifacts[0].bytes,sz);QCOMPARE(autoRes.artifacts[0].sha256,expectedHash);
#ifdef Q_OS_LINUX
   QCOMPARE(ArtifactStore::lastHashUsedLibcryptoForTesting(),sz>=16*1024*1024);
#endif
   QVERIFY(!store.verify(autoRes.artifacts[0]));
#ifdef Q_OS_LINUX
   QCOMPARE(ArtifactStore::lastHashUsedLibcryptoForTesting(),sz>=16*1024*1024);
#endif
   QVERIFY(!store.remove(autoOp));
   ArtifactStore::setFastHashForTesting(ArtifactStore::FastHashMode::ForceQt);
   const QString qtOp=QUuid::createUuid().toString(QUuid::WithoutBraces);
   const auto qtRes=store.acquire(qtOp,p,ResourceLimits{});
   QVERIFY2(!qtRes.error,qPrintable(qtRes.error.message));QCOMPARE(qtRes.artifacts.size(),1);
   QVERIFY(!ArtifactStore::lastHashUsedLibcryptoForTesting());
   QCOMPARE(qtRes.artifacts[0].bytes,sz);QCOMPARE(qtRes.artifacts[0].sha256,expectedHash);
   QVERIFY(!store.verify(qtRes.artifacts[0]));QVERIFY(!ArtifactStore::lastHashUsedLibcryptoForTesting());
   QVERIFY(!store.remove(qtOp));
   ArtifactStore::setFastHashForTesting(ArtifactStore::FastHashMode::ForceRuntimeLibcrypto);
   const QString fastOp=QUuid::createUuid().toString(QUuid::WithoutBraces);
   const auto fastRes=store.acquire(fastOp,p,ResourceLimits{});
   QVERIFY2(!fastRes.error,qPrintable(fastRes.error.message));QCOMPARE(fastRes.artifacts.size(),1);
#ifdef Q_OS_LINUX
   QVERIFY(ArtifactStore::lastHashUsedLibcryptoForTesting());
#endif
   QCOMPARE(fastRes.artifacts[0].bytes,sz);QCOMPARE(fastRes.artifacts[0].sha256,qtRes.artifacts[0].sha256);
   QVERIFY(!store.verify(fastRes.artifacts[0]));
#ifdef Q_OS_LINUX
   QVERIFY(ArtifactStore::lastHashUsedLibcryptoForTesting());
#endif
   QVERIFY(!store.remove(fastOp));
  }
 }
 void fastHashFallbackOnInitAndUpdateFailure() {
  QTemporaryDir d;ArtifactStore store(d.filePath("spool"));
  const auto restore=qScopeGuard([] {ArtifactStore::setFastHashForTesting(ArtifactStore::FastHashMode::Auto);});
  for(const qint64 sz:{qint64(1024*1024),qint64(17*1024*1024)}) {
   const QString src=writePatternFile(d.filePath(QString("fallback-%1.bin").arg(sz)),sz);QVERIFY(!src.isEmpty());
   const QString expectedHash=independentQtSha256(src);QCOMPARE(expectedHash.size(),64);
   ClipboardPayload p;p.kind="files";p.files={src};
   for(const auto mode:{ArtifactStore::FastHashMode::ForceFailInit,ArtifactStore::FastHashMode::ForceFailUpdate}) {
    ArtifactStore::setFastHashForTesting(mode);
    const QString op=QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto res=store.acquire(op,p,ResourceLimits{});
    QVERIFY2(!res.error,qPrintable(res.error.message));QCOMPARE(res.artifacts.size(),1);
    QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),sz>=16*1024*1024?int(sz/(8*1024*1024)):0);
    QVERIFY(!ArtifactStore::lastHashUsedLibcryptoForTesting());
    QCOMPARE(res.artifacts[0].bytes,sz);QCOMPARE(res.artifacts[0].sha256,expectedHash);
    QCOMPARE(QFileInfo(res.artifacts[0].path).size(),sz);
    QVERIFY(!store.verify(res.artifacts[0]));
    QVERIFY(!ArtifactStore::lastHashUsedLibcryptoForTesting());
    QVERIFY(!store.remove(op));
   }
  }
 }
 void writebackAcquireFailsCleanlyOnDiskFull() {
  QTemporaryDir d;ArtifactStore store(d.filePath("spool"));
  const QString src=writePatternFile(d.filePath("large.bin"),17*1024*1024);QVERIFY(!src.isEmpty());
  ClipboardPayload p;p.kind="files";p.files={src};
  // Case A: disk full before the first 8 MiB writeback kick.
  {
   const QString op=QUuid::createUuid().toString(QUuid::WithoutBraces);
   Acquisition result;
   {FileSizeLimit limit(4*1024*1024);QVERIFY(limit.set);result=store.acquire(op,p,ResourceLimits{});}
   QCOMPARE(result.error.code,QString("artifact_io"));
   QVERIFY(result.artifacts.isEmpty());
   QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),0);
   QVERIFY(QDir(d.filePath("spool")).entryList(QDir::AllEntries|QDir::Hidden|QDir::NoDotAndDotDot).isEmpty());
  }
  // Case B: disk full after the first 8 MiB flush + sync_file_range writeback kick.
  {
   const QString op=QUuid::createUuid().toString(QUuid::WithoutBraces);
   Acquisition result;
   {FileSizeLimit limit(10*1024*1024);QVERIFY(limit.set);result=store.acquire(op,p,ResourceLimits{});}
   QCOMPARE(result.error.code,QString("artifact_io"));
   QVERIFY(result.artifacts.isEmpty());
   QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),1);
   QVERIFY(QDir(d.filePath("spool")).entryList(QDir::AllEntries|QDir::Hidden|QDir::NoDotAndDotDot).isEmpty());
  }
  // Store remains clean and usable after write failure.
  ClipboardPayload small;small.kind="text";small.bytes="after-full";
  const auto follow=store.acquire(QUuid::createUuid().toString(QUuid::WithoutBraces),small,ResourceLimits{});
  QVERIFY2(!follow.error,qPrintable(follow.error.message));
 }
 void writebackAcquireHashesExactStoredBytesWhenSourceShortensOrMutates() {
  QTemporaryDir d;ArtifactStore store(d.filePath("spool"));
  const auto restore=qScopeGuard([] {
   ArtifactStore::setStageReadHookForTesting({});
   ArtifactStore::setWritebackThresholdForTesting(-1);
  });
  // Case A: source shortened mid-read from 17 MiB to 5 MiB.
  const QString shortSrc=writePatternFile(d.filePath("shorten.bin"),17*1024*1024);QVERIFY(!shortSrc.isEmpty());
  bool truncated=false;
  ArtifactStore::setStageReadHookForTesting([&](int chunkIndex,qint64) {
   if(chunkIndex==2&&!truncated) {
    truncated=true;
    return QFile::resize(shortSrc,5*1024*1024);
   }
   return true;
  });
  ClipboardPayload p;p.kind="files";p.files={shortSrc};
  const QString shortOp=QUuid::createUuid().toString(QUuid::WithoutBraces);
  const auto shortRes=store.acquire(shortOp,p,ResourceLimits{});
  QVERIFY2(!shortRes.error,qPrintable(shortRes.error.message));QCOMPARE(shortRes.artifacts.size(),1);
  QVERIFY(truncated);
  QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),0);
  QCOMPARE(shortRes.artifacts[0].bytes,qint64(5*1024*1024));
  QCOMPARE(QFileInfo(shortRes.artifacts[0].path).size(),qint64(5*1024*1024));
  QCOMPARE(shortRes.artifacts[0].sha256,independentQtSha256(shortRes.artifacts[0].path));
  QVERIFY(!store.verify(shortRes.artifacts[0]));
  QVERIFY(!store.remove(shortOp));
  // Case B: source mutated mid-read (both an already-read block and a not-yet-read block).
  const QString mutSrc=writePatternFile(d.filePath("mutate.bin"),17*1024*1024);QVERIFY(!mutSrc.isEmpty());
  QByteArray originalHead;
  {QFile f(mutSrc);QVERIFY(f.open(QIODevice::ReadOnly));originalHead=f.read(64);QCOMPARE(originalHead.size(),64);}
  bool mutated=false;
  ArtifactStore::setStageReadHookForTesting([&](int chunkIndex,qint64) {
   if(chunkIndex==1&&!mutated) {
    mutated=true;
    QFile f(mutSrc);
    if(!f.open(QIODevice::ReadWrite))return false;
    if(!f.seek(0)||f.write(QByteArray(64,'A'))!=64)return false;
    if(!f.seek(4*1024*1024)||f.write(QByteArray(4096,'M'))!=4096)return false;
    return f.flush();
   }
   return true;
  });
  p.files={mutSrc};
  const QString mutOp=QUuid::createUuid().toString(QUuid::WithoutBraces);
  const auto mutRes=store.acquire(mutOp,p,ResourceLimits{});
  QVERIFY2(!mutRes.error,qPrintable(mutRes.error.message));QCOMPARE(mutRes.artifacts.size(),1);
  QVERIFY(mutated);
  QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),2);
  QCOMPARE(mutRes.artifacts[0].bytes,qint64(17*1024*1024));
  QCOMPARE(QFileInfo(mutRes.artifacts[0].path).size(),qint64(17*1024*1024));
  QCOMPARE(mutRes.artifacts[0].sha256,independentQtSha256(mutRes.artifacts[0].path));
  // Block 0 was read once before mutation; block 4 reflects the in-flight mutation and matches the digest.
  {
   QFile stored(mutRes.artifacts[0].path);QVERIFY(stored.open(QIODevice::ReadOnly));
   QCOMPARE(stored.read(64),originalHead);
   QVERIFY(stored.seek(4*1024*1024));
   QCOMPARE(stored.read(4096),QByteArray(4096,'M'));
  }
  QVERIFY(!store.verify(mutRes.artifacts[0]));
  QVERIFY(!store.remove(mutOp));
 }
 void writebackAcquireRespectsThresholdAndSlowSource() {
  QTemporaryDir d;ArtifactStore store(d.filePath("spool"));
  const auto restore=qScopeGuard([] {
   ArtifactStore::setStageReadHookForTesting({});
   ArtifactStore::setWritebackThresholdForTesting(-1);
  });
  // Below the default 16 MiB threshold, periodic writeback stays off; lowering the threshold exercises it directly.
  const QString nineSrc=writePatternFile(d.filePath("nine.bin"),9*1024*1024);QVERIFY(!nineSrc.isEmpty());
  const QString nineHash=independentQtSha256(nineSrc);QCOMPARE(nineHash.size(),64);
  ClipboardPayload ninePayload;ninePayload.kind="files";ninePayload.files={nineSrc};
  const QString belowOp=QUuid::createUuid().toString(QUuid::WithoutBraces);
  const auto belowRes=store.acquire(belowOp,ninePayload,ResourceLimits{});
  QVERIFY2(!belowRes.error,qPrintable(belowRes.error.message));
  QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),0);
  QCOMPARE(belowRes.artifacts[0].sha256,nineHash);
  QVERIFY(!store.verify(belowRes.artifacts[0]));
  QVERIFY(!store.remove(belowOp));
  ArtifactStore::setWritebackThresholdForTesting(8*1024*1024);
  const QString customOp=QUuid::createUuid().toString(QUuid::WithoutBraces);
  const auto customRes=store.acquire(customOp,ninePayload,ResourceLimits{});
  QVERIFY2(!customRes.error,qPrintable(customRes.error.message));
  QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),1);
  QCOMPARE(customRes.artifacts[0].sha256,nineHash);
  QVERIFY(!store.verify(customRes.artifacts[0]));
  QVERIFY(!store.remove(customOp));
  ArtifactStore::setWritebackThresholdForTesting(-1);
  // Fast and simulated slow FUSE sources >= 16 MiB issue periodic 8 MiB writeback kicks with exact SHA-256 parity.
  const QString src=writePatternFile(d.filePath("twenty.bin"),20*1024*1024);QVERIFY(!src.isEmpty());
  const QString expectedHash=independentQtSha256(src);QCOMPARE(expectedHash.size(),64);
  ClipboardPayload p;p.kind="files";p.files={src};
  const QString fastOp=QUuid::createUuid().toString(QUuid::WithoutBraces);
  const auto fastRes=store.acquire(fastOp,p,ResourceLimits{});
  QVERIFY2(!fastRes.error,qPrintable(fastRes.error.message));
  QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),2);
  QCOMPARE(fastRes.artifacts[0].sha256,expectedHash);
  QVERIFY(!store.verify(fastRes.artifacts[0]));
  QVERIFY(!store.remove(fastOp));
  int chunksSeen=0;
  ArtifactStore::setStageReadHookForTesting([&](int,qint64) {
   ++chunksSeen;
   std::this_thread::sleep_for(std::chrono::milliseconds(2));
   return true;
  });
  const QString slowOp=QUuid::createUuid().toString(QUuid::WithoutBraces);
  const auto slowRes=store.acquire(slowOp,p,ResourceLimits{});
  QVERIFY2(!slowRes.error,qPrintable(slowRes.error.message));
  QCOMPARE(chunksSeen,20);
  QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),2);
  QCOMPARE(slowRes.artifacts[0].sha256,expectedHash);
  QVERIFY(!store.verify(slowRes.artifacts[0]));
  QVERIFY(!store.remove(slowOp));
 }
 void writebackAcquireCleansUpOnMidStreamReadError() {
  QTemporaryDir d;ArtifactStore store(d.filePath("spool"));
  const auto restore=qScopeGuard([] {ArtifactStore::setStageReadHookForTesting({});});
  const QString src=writePatternFile(d.filePath("cancel.bin"),17*1024*1024);QVERIFY(!src.isEmpty());
  ClipboardPayload p;p.kind="files";p.files={src};
  // Mid-stream read error before the first writeback kick.
  ArtifactStore::setStageReadHookForTesting([](int chunkIndex,qint64) {return chunkIndex<3;});
  const auto earlyRes=store.acquire(QUuid::createUuid().toString(QUuid::WithoutBraces),p,ResourceLimits{});
  QCOMPARE(earlyRes.error.code,QString("source_unavailable"));
  QVERIFY(earlyRes.artifacts.isEmpty());
  QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),0);
  QVERIFY(QDir(d.filePath("spool")).entryList(QDir::AllEntries|QDir::Hidden|QDir::NoDotAndDotDot).isEmpty());
  // Mid-stream read error after the first 8 MiB writeback kick.
  ArtifactStore::setStageReadHookForTesting([](int chunkIndex,qint64) {return chunkIndex<9;});
  const auto lateRes=store.acquire(QUuid::createUuid().toString(QUuid::WithoutBraces),p,ResourceLimits{});
  QCOMPARE(lateRes.error.code,QString("source_unavailable"));
  QVERIFY(lateRes.artifacts.isEmpty());
  QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),1);
  QVERIFY(QDir(d.filePath("spool")).entryList(QDir::AllEntries|QDir::Hidden|QDir::NoDotAndDotDot).isEmpty());
  // Retry succeeds cleanly.
  ArtifactStore::setStageReadHookForTesting({});
  const QString retryOp=QUuid::createUuid().toString(QUuid::WithoutBraces);
  const auto retry=store.acquire(retryOp,p,ResourceLimits{});
  QVERIFY2(!retry.error,qPrintable(retry.error.message));
  QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),2);
  QVERIFY(!store.verify(retry.artifacts[0]));
  QVERIFY(!store.remove(retryOp));
 }
 void writebackAcquirePreservesSizeLimitsAndSkippedRules() {
  QTemporaryDir d;ArtifactStore store(d.filePath("spool"));
  const auto restore=qScopeGuard([] {ArtifactStore::setStageReadHookForTesting({});});
  const QString fit=writePatternFile(d.filePath("fit.bin"),17*1024*1024);QVERIFY(!fit.isEmpty());
  const QString oversized=writePatternFile(d.filePath("oversized.bin"),18*1024*1024);QVERIFY(!oversized.isEmpty());
  const QString fitHash=independentQtSha256(fit);QCOMPARE(fitHash.size(),64);
  ClipboardPayload p;p.kind="files";p.files={fit,oversized};
  const QString skipOp=QUuid::createUuid().toString(QUuid::WithoutBraces);
  const auto skipRes=store.acquire(skipOp,p,ResourceLimits{},"clipboard",
                                   Settings::fromValidated(Settings::defaults()),{},FileRule(17*1024*1024));
  QVERIFY2(!skipRes.error,qPrintable(skipRes.error.message));
  QCOMPARE(skipRes.artifacts.size(),1);
  QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),2);
  QCOMPARE(skipRes.artifacts[0].bytes,qint64(17*1024*1024));
  QCOMPARE(skipRes.artifacts[0].sha256,fitHash);
  QVERIFY(!store.verify(skipRes.artifacts[0]));
  QCOMPARE(skipRes.skipped.size(),1);
  const auto left=skipRes.skipped.first().toObject();
  QCOMPARE(left["index"].toInt(),1);
  QCOMPARE(left["name"].toString(),QString("oversized.bin"));
  QCOMPARE(left["code"].toString(),QString("destination_object_too_large"));
  QCOMPARE(left["bytes"].toDouble(),double(18*1024*1024));
  QCOMPARE(left["maximumObjectBytes"].toDouble(),double(17*1024*1024));
  QVERIFY(!store.remove(skipOp));
  // Source growing past maxFileBytes mid-read fails cleanly with input_excessive and leaves no staged files.
  const QString growing=writePatternFile(d.filePath("growing.bin"),17*1024*1024);QVERIFY(!growing.isEmpty());
  bool grew=false;
  ArtifactStore::setStageReadHookForTesting([&](int chunkIndex,qint64) {
   if(chunkIndex==1&&!grew) {
    grew=true;
    QFile f(growing);
    if(!f.open(QIODevice::Append))return false;
    return f.write(QByteArray(2*1024*1024,'G'))==2*1024*1024&&f.flush();
   }
   return true;
  });
  ResourceLimits tight;tight.maxFileBytes=17*1024*1024;
  ClipboardPayload growPayload;growPayload.kind="files";growPayload.files={growing};
  const auto growRes=store.acquire(QUuid::createUuid().toString(QUuid::WithoutBraces),growPayload,tight);
  QVERIFY(grew);
  QCOMPARE(growRes.error.code,QString("input_excessive"));
  QVERIFY(growRes.artifacts.isEmpty());
  QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),2);
  QVERIFY(QDir(d.filePath("spool")).entryList(QDir::AllEntries|QDir::Hidden|QDir::NoDotAndDotDot).isEmpty());
  // Source growing past destination maximumObjectBytes mid-read fails cleanly with destination_object_too_large.
  const QString destGrow=writePatternFile(d.filePath("dest-grow.bin"),16*1024*1024);QVERIFY(!destGrow.isEmpty());
  bool grewDest=false;
  ArtifactStore::setStageReadHookForTesting([&](int chunkIndex,qint64) {
   if(chunkIndex==1&&!grewDest) {
    grewDest=true;
    QFile f(destGrow);
    if(!f.open(QIODevice::Append))return false;
    return f.write(QByteArray(2*1024*1024,'D'))==2*1024*1024&&f.flush();
   }
   return true;
  });
  ClipboardPayload destGrowPayload;destGrowPayload.kind="files";destGrowPayload.files={destGrow};
  const auto destGrowRes=store.acquire(QUuid::createUuid().toString(QUuid::WithoutBraces),destGrowPayload,
                                       ResourceLimits{},"clipboard",Settings::fromValidated(Settings::defaults()),
                                       {},FileRule(17*1024*1024));
  QVERIFY(grewDest);
  QCOMPARE(destGrowRes.error.code,QString("destination_object_too_large"));
  QVERIFY(destGrowRes.artifacts.isEmpty());
  QCOMPARE(ArtifactStore::lastStageWritebackKicksForTesting(),2);
  QVERIFY(QDir(d.filePath("spool")).entryList(QDir::AllEntries|QDir::Hidden|QDir::NoDotAndDotDot).isEmpty());
 }
};
QTEST_GUILESS_MAIN(PayloadTest)
#include "test_payload.moc"

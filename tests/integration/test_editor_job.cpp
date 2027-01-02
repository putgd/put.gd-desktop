#include "core/BuildInfo.h"
#include "core/EditorJob.h"
#include "core/HelperFiles.h"
#include "core/SanitizedPng.h"
#include "ipc/UiControl.h"
#include <QCoreApplication>
#include <QDir>
#include <QCryptographicHash>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRandomGenerator>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QScopeGuard>
#include <QTest>
#include <QtEndian>
#include <QUuid>
#include "fixtures/Waits.h"
#include <thread>
#include <mutex>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
using namespace putgd;

namespace {
QImage noise(QSize size,quint32 seed){
 QImage image(size,QImage::Format_RGB32);QRandomGenerator random(seed);
 for(int y=0;y<size.height();++y){auto* line=reinterpret_cast<QRgb*>(image.scanLine(y));for(int x=0;x<size.width();++x)line[x]=random.generate()|0xff000000U;}
 return image;
}
struct Answer {Error error;QJsonObject result;};
// Commands are queued from this thread while the job worker supervises the helper.
// The answer lives with the callback, so one arriving after the timeout writes nothing of the caller's.
Answer ask(EditorSession& session,const QString& command,const QJsonObject& params={}){
 struct Pending {QSemaphore done;std::mutex mutex;Answer answer;};auto pending=std::make_shared<Pending>();
 session.request(command,params,[pending](Error e,QJsonObject r){{std::lock_guard lock(pending->mutex);pending->answer={e,r};}pending->done.release();});
 if(!pending->done.tryAcquire(1,15000))return {{"test_timeout","No editor answer",{}},{}};
 std::lock_guard lock(pending->mutex);return pending->answer;
}
bool waitPhase(EditorSession& session,const QString& phase,int ms=20000){
 for(int waited=0;waited<ms;waited+=20){
  const auto current=session.phase();
  if(current==phase)return true;
  if(phase!="closed"&&current=="closed")return false;
  QTest::qSleep(20);
 }
 return false;
}
// Direct children of this test process with the given executable name.
QList<int> childProcesses(const QByteArray& name){
 QList<int> pids;
 for(const auto& entry:QDir("/proc").entryList(QDir::Dirs|QDir::NoDotAndDotDot)){
  bool numeric=false;const int pid=entry.toInt(&numeric);if(!numeric)continue;
  QFile stat("/proc/"+entry+"/stat");if(!stat.open(QIODevice::ReadOnly))continue;
  const auto line=stat.readAll();const auto open=line.indexOf('('),close=line.lastIndexOf(')');if(open<0||close<0)continue;
  const auto fields=line.mid(close+2).split(' ');
  if(line.mid(open+1,close-open-1).startsWith(name.left(15))&&fields.size()>1&&fields[1].toInt()==int(::getpid()))pids.append(pid);
 }
 return pids;
}
int filesUnder(const QString& root){int count=0;QDirIterator it(root,QDir::Files|QDir::Hidden,QDirIterator::Subdirectories);while(it.hasNext()){it.next();++count;}return count;}
quint32 pngCrc32(const QByteArray& data){
 quint32 crc=0xffffffffU;
 for(unsigned char byte:data){crc^=byte;for(int bit=0;bit<8;++bit)crc=(crc>>1)^(0xedb88320U&(~(crc&1U)+1U));}
 return ~crc;
}
QByteArray pngChunk(const char type[4],const QByteArray& body){
 QByteArray chunk;chunk.reserve(12+body.size());
 char length[4];qToBigEndian(quint32(body.size()),length);
 chunk.append(length,4);chunk.append(type,4);chunk.append(body);
 char crc[4];qToBigEndian(pngCrc32(chunk.mid(4)),crc);
 chunk.append(crc,4);
 return chunk;
}
// Minimal valid static PNG of any bit depth (8 or 16) and color type (0=grey, 2=RGB, 4=grey+alpha, 6=RGBA),
// filled with one repeated pixel sample so large boundary images compress cleanly and quickly.
QByteArray makeSolidPng(int width,int height,int bitDepth,int colorType,const QByteArray& pixel,const QByteArray& trns={}){
 QByteArray ihdr(13,Qt::Uninitialized);
 qToBigEndian(quint32(width),ihdr.data());
 qToBigEndian(quint32(height),ihdr.data()+4);
 ihdr[8]=char(bitDepth);ihdr[9]=char(colorType);ihdr[10]=0;ihdr[11]=0;ihdr[12]=0;
 QByteArray row;row.reserve(1+width*pixel.size());
 row.append('\0');
 for(int x=0;x<width;++x)row.append(pixel);
 QByteArray compressed;
 {
  QByteArray raw;raw.reserve(qint64(row.size())*height);
  for(int y=0;y<height;++y)raw.append(row);
  // qCompress prepends a 4-byte big-endian uncompressed length before the standard zlib stream.
  compressed=qCompress(raw,1).mid(4);
 }
 QByteArray png("\x89PNG\r\n\x1a\n",8);
 png.append(pngChunk("IHDR",ihdr));
 if(!trns.isEmpty())png.append(pngChunk("tRNS",trns));
 png.append(pngChunk("IDAT",compressed));
 png.append(pngChunk("IEND",{}));
 return png;
}
}

class EditorJobTest:public QObject {
 Q_OBJECT
private slots:
 void agentEditsPreviewSaveAndSubmitSanitizedResult(){
  QTemporaryDir root;const auto staging=root.filePath("editing");
  const auto original=noise({320,200},21);const QRect secret(40,30,80,40);
  auto session=std::make_shared<EditorSession>();EditorResult result;
  std::thread worker([&]{auto image=original;result=EditorJob(staging,PUTGD_PRODUCT_UI_PATH).withAppearance("light").run(image,"Upload to synthetic destination",64*1024*1024,session);});
  auto joined=qScopeGuard([&]{session->cancel();if(worker.joinable())worker.join();});
  QVERIFY(waitPhase(*session,"editing"));
  auto state=ask(*session,"inspect");QVERIFY2(!state.error,qPrintable(state.error.code));
  QCOMPARE(state.result["width"].toInt(),320);QCOMPARE(state.result["phase"].toString(),QString("editing"));QCOMPARE(state.result["destination"].toString(),QString("Upload to synthetic destination"));
  const QJsonArray commands{
   QJsonObject{{"op","add"},{"shape",QJsonObject{{"kind","redact"},{"rect",QJsonArray{secret.x(),secret.y(),secret.width(),secret.height()}}}}},
   QJsonObject{{"op","add"},{"shape",QJsonObject{{"kind","blur"},{"rect",QJsonArray{150,30,60,60}},{"strength",24}}}},
   QJsonObject{{"op","add"},{"shape",QJsonObject{{"kind","arrow"},{"from",QJsonArray{300,190}},{"to",QJsonArray{220,120}}}}},
   QJsonObject{{"op","add"},{"shape",QJsonObject{{"kind","text"},{"at",QJsonArray{10,170}},{"text","synthetic"}}}},
   QJsonObject{{"op","add"},{"shape",QJsonObject{{"kind","highlight"},{"rect",QJsonArray{230,10,60,20}}}}},
   QJsonObject{{"op","add"},{"shape",QJsonObject{{"kind","rectangle"},{"rect",QJsonArray{20,20,120,60}}}}},
   QJsonObject{{"op","crop"},{"rect",QJsonArray{10,10,300,180}}}};
  auto applied=ask(*session,"apply",{{"commands",commands}});QVERIFY2(!applied.error,qPrintable(applied.error.message));
  QCOMPARE(applied.result["created"].toArray().size(),6);QCOMPARE(applied.result["state"].toObject()["shapes"].toArray().size(),6);
  auto bad=ask(*session,"apply",{{"commands",QJsonArray{QJsonObject{{"op","remove"},{"shapeId",999}}}}});QCOMPARE(bad.error.code,QString("edit_shape_missing"));
  QCOMPARE(ask(*session,"inspect").result["shapes"].toArray().size(),6);
  auto undo=ask(*session,"apply",{{"commands",QJsonArray{QJsonObject{{"op","undo"}},QJsonObject{{"op","redo"}}}}});QVERIFY(!undo.error);
  // editor.view drives the window's own tool, zoom and crop controls; inspect reports them.
  auto view=ask(*session,"view",{{"action","tool"},{"tool","crop"}});QVERIFY2(!view.error,qPrintable(view.error.message));
  QCOMPARE(view.result["tool"].toString(),QString("crop"));QVERIFY(view.result["cropPending"].toBool());QCOMPARE(view.result["geometry"].toArray(),QJsonArray({10,10,300,180}));
  QVERIFY(!ask(*session,"view",{{"action","cancelCrop"}}).error);
  auto zoomed=ask(*session,"view",{{"action","zoom"},{"percent",200}});QVERIFY(!zoomed.error);QCOMPARE(zoomed.result["zoomPercent"].toDouble(),200.0);
  QCOMPARE(ask(*session,"inspect").result["view"].toObject()["zoomPercent"].toDouble(),200.0);
  QCOMPARE(ask(*session,"view",{{"action","explode"}}).error.code,QString("invalid_request"));
  QCOMPARE(ask(*session,"view",{{"action","select"},{"shapeId",999}}).error.code,QString("edit_shape_missing"));
  // A clipboard read takes the resident adapter path even with an unfocused helper.
  session->setPasteHandler([](auto deliver){
   ClipboardPayload data;data.kind="image";data.image=QImage(4,4,QImage::Format_RGB32);data.image.fill(Qt::cyan);
   deliver({std::move(data),{}});
  });
  const QJsonObject paste{{"op","insertImage"},{"source","clipboard"}};
  auto pasted=ask(*session,"apply",{{"commands",QJsonArray{paste}}});
  QVERIFY2(!pasted.error,qPrintable(pasted.error.message));
  QCOMPARE(pasted.result["state"].toObject()["shapes"].toArray().last().toObject()["kind"].toString(),QString("image"));
  QVERIFY(!ask(*session,"apply",{{"commands",QJsonArray{QJsonObject{{"op","undo"}}}}}).error);
  // The same redaction also covers an image inserted later, after the file goes away.
  const auto path=root.filePath("layer.png");
  QImage sticker(12,8,QImage::Format_RGB32);sticker.fill(Qt::green);sticker.setText("Camera","Synthetic");
  QVERIFY(sticker.save(path));
  const QJsonObject insert{{"op","insertImage"},{"source","file"},{"path",path}};
  auto added=ask(*session,"apply",{{"commands",QJsonArray{insert}}});
  QVERIFY2(!added.error,qPrintable(added.error.message));
  QVERIFY(QFile::remove(path));
  const auto id=added.result["created"].toArray().first();
  const QJsonObject move{{"op","update"},{"shapeId",id},{"shape",QJsonObject{{"rect",QJsonArray{35,40,40,20}}}}};
  QVERIFY(!ask(*session,"apply",{{"commands",QJsonArray{move}}}).error);
  QCOMPARE(ask(*session,"apply",{{"commands",QJsonArray{insert}}}).error.code,QString("source_unsupported"));
  // A failed copy names its reason and the window offers another location; the draft stays.
  auto refused=ask(*session,"saveCopy",{{"path",root.filePath("missing-folder/copy.png")}});QCOMPARE(refused.error.code,QString("save_failed"));
  QCOMPARE(ask(*session,"view").result["lastSave"].toObject()["status"].toString(),QString("failed"));
  auto preview=ask(*session,"preview",{{"maxEdge",150}});QVERIFY2(!preview.error,qPrintable(preview.error.code));
  const auto previewImage=QImage::fromData(QByteArray::fromBase64(preview.result["png"].toString().toLatin1()),"PNG");
  QCOMPARE(previewImage.width(),150);QCOMPARE(preview.result["sourceWidth"].toInt(),300);
  QCOMPARE(ask(*session,"preview",{{"maxEdge",10}}).error.code,QString("invalid_request"));
  const auto copy=root.filePath("copy.png");
  auto saved=ask(*session,"saveCopy",{{"path",copy}});QVERIFY2(!saved.error,qPrintable(saved.error.message));
  QCOMPARE(ask(*session,"view").result["lastSave"].toObject()["path"].toString(),QFileInfo(copy).absoluteFilePath());
  QCOMPARE(ask(*session,"saveCopy",{{"path",copy}}).error.code,QString("file_exists"));
  QCOMPARE(ask(*session,"saveCopy",{{"path","relative.png"}}).error.code,QString("invalid_request"));
  QCOMPARE(ask(*session,"shell").error.code,QString("invalid_request"));
  QVERIFY(!ask(*session,"raise").error);
  // View-only work must not change another copy or the bytes handed to Upload.
  QVERIFY(!ask(*session,"view",{{"action","zoom"},{"percent",125}}).error);
  QVERIFY(!ask(*session,"preview",{{"maxEdge",128}}).error);
  const auto repeated=ask(*session,"saveCopy",{{"path",root.filePath("copy-after-preview.png")}});
  QVERIFY2(!repeated.error,qPrintable(repeated.error.message));QCOMPARE(repeated.result["sha256"],saved.result["sha256"]);
  QVERIFY(!ask(*session,"submit").error);
  if(worker.joinable())worker.join();
  QVERIFY2(!result.error,qPrintable(result.error.code+": "+result.error.message));
  QVERIFY(!inspectSanitizedPng(result.png));QCOMPARE(QSize(result.width,result.height),QSize(300,180));
  const auto uploaded=QImage::fromData(result.png,"PNG").convertToFormat(QImage::Format_RGB32);
  // Crop moved the origin by (10,10); every covered source pixel is black.
  for(int y=secret.top();y<=secret.bottom();++y)for(int x=secret.left();x<=secret.right();++x)QCOMPARE(uploaded.pixel(x-10,y-10),qRgb(0,0,0));
  QCOMPARE(uploaded.pixel(26,35),qRgb(0,255,0));
  QCOMPARE(uploaded.pixel(0,0),original.pixel(10,10));
  QFile copyFile(copy);QVERIFY(copyFile.open(QIODevice::ReadOnly));QCOMPARE(copyFile.readAll(),result.png);
  QCOMPARE(filesUnder(staging),0);QCOMPARE(session->phase(),QString("closed"));
  QCOMPARE(ask(*session,"inspect").error.code,QString("editor_finalizing"));
 }

 void helperCrashWhileEditingFailsClosed(){
  QTemporaryDir root;const auto staging=root.filePath("editing");auto session=std::make_shared<EditorSession>();EditorResult result;
  std::thread worker([&]{auto image=noise({64,64},4);result=EditorJob(staging,PUTGD_PRODUCT_UI_PATH).run(image,"Upload",1024*1024,session);});
  auto joined=qScopeGuard([&]{session->cancel();if(worker.joinable())worker.join();});
  QVERIFY(waitPhase(*session,"editing"));
  const auto helpers=childProcesses("putgd-ui");QCOMPARE(helpers.size(),1);QCOMPARE(::kill(helpers.first(),SIGKILL),0);
  if(worker.joinable())worker.join();
  QCOMPARE(result.error.code,QString("editor_exit"));QVERIFY(result.png.isEmpty());QCOMPARE(filesUnder(staging),0);QCOMPARE(session->phase(),QString("closed"));
 }
 // #2011: a helper that handed off its image and then doesn't close is stopped, and the
 // image it handed off still goes on: the edit is not failed with editor_exit.
 // An untrusted helper's bad output never becomes the image. Only the timeout row has
 // short deadlines; the others get ones a slow machine cannot reach first.
 void misbehavingHelpersNeverHandOffAnImage_data(){
  QTest::addColumn<QString>("mode");QTest::addColumn<QString>("code");QTest::addColumn<int>("deadlineMs");
  QTest::newRow("output is not a PNG")<<"bad-png"<<"edit_output_invalid"<<60000;
  QTest::newRow("output digest mismatch")<<"wrong-digest"<<"editor_io"<<60000;
 }
 void misbehavingHelpersNeverHandOffAnImage(){
  QFETCH(QString,mode);QFETCH(QString,code);QFETCH(int,deadlineMs);
  qputenv("PUTGD_TEST_EDITOR_MODE",mode.toUtf8());auto restore=qScopeGuard([]{qunsetenv("PUTGD_TEST_EDITOR_MODE");});
  QTemporaryDir root;const auto staging=root.filePath("editing");auto session=std::make_shared<EditorSession>();
  auto image=noise({32,32},6);
  const auto result=EditorJob(staging,PUTGD_EDITOR_FIXTURE,deadlineMs,deadlineMs,deadlineMs).run(image,"Upload",1024*1024,session);
  QCOMPARE(result.error.code,code);QVERIFY(result.png.isEmpty());QCOMPARE(filesUnder(staging),0);QCOMPARE(session->phase(),QString("closed"));
  QVERIFY(childProcesses("test_editor_hel").isEmpty());
 }
 // #3746: static 8-bit and 16-bit PNGs (RGB, RGBA, greyscale, with and without transparency) open up to
 // the 24-megapixel admission and convert to sanitized 8-bit sRGB on export; files over the limit fail with
 // edit_input_too_large rather than source_unsupported.
 void staticPngFormatsOpenUpToTheAdmissionLimit_data(){
  QTest::addColumn<int>("width");QTest::addColumn<int>("height");
  QTest::addColumn<int>("bitDepth");QTest::addColumn<int>("colorType");
  QTest::addColumn<QByteArray>("pixel");QTest::addColumn<QByteArray>("trns");
  QTest::addColumn<bool>("expectOpen");QTest::addColumn<bool>("checkExport");
  const QByteArray rgba8("\x20\x60\xa0\x80",4);
  const QByteArray rgba16("\x20\x20\x60\x60\xa0\xa0\x80\x80",8);
  QTest::newRow("16-bit RGBA 1000x700")<<1000<<700<<16<<6<<rgba16<<QByteArray()<<true<<true;
  QTest::newRow("8-bit RGBA at 24MP")<<6000<<4000<<8<<6<<rgba8<<QByteArray()<<true<<false;
  QTest::newRow("8-bit RGBA over 24MP")<<6000<<4001<<8<<6<<rgba8<<QByteArray()<<false<<false;
 }
 void staticPngFormatsOpenUpToTheAdmissionLimit(){
  QFETCH(int,width);QFETCH(int,height);QFETCH(int,bitDepth);QFETCH(int,colorType);
  QFETCH(QByteArray,pixel);QFETCH(QByteArray,trns);QFETCH(bool,expectOpen);QFETCH(bool,checkExport);
  QTemporaryDir root;const auto staging=root.filePath("editing");const auto path=root.filePath("input.png");
  {
   QFile file(path);QVERIFY(file.open(QIODevice::WriteOnly));
   const auto png=makeSolidPng(width,height,bitDepth,colorType,pixel,trns);
   QCOMPARE(file.write(png),png.size());
  }
  auto session=std::make_shared<EditorSession>();EditorResult result;
  std::thread worker([&]{result=EditorJob(staging,PUTGD_PRODUCT_UI_PATH).runFile(path,256*1024*1024,"Upload",64*1024*1024,session);});
  auto joined=qScopeGuard([&]{session->cancel();if(worker.joinable())worker.join();});
  if(!expectOpen){
   if(worker.joinable())worker.join();
   QCOMPARE(result.error.code,QString("edit_input_too_large"));
   QVERIFY2(result.error.message.contains("too large"),qPrintable(result.error.message));
   QCOMPARE(filesUnder(staging),0);
   return;
  }
  if(!waitPhase(*session,"editing")){
   session->cancel();if(worker.joinable())worker.join();
   QFAIL(qPrintable(result.error.code+": "+result.error.message));
  }
  const auto state=ask(*session,"inspect");QVERIFY2(!state.error,qPrintable(state.error.code));
  QCOMPARE(state.result["width"].toInt(),width);QCOMPARE(state.result["height"].toInt(),height);
  if(checkExport){
   QVERIFY(!ask(*session,"submit").error);
   if(worker.joinable())worker.join();
   QVERIFY2(!result.error,qPrintable(result.error.code+": "+result.error.message));
   QVERIFY(!inspectSanitizedPng(result.png));
   QCOMPARE(QSize(result.width,result.height),QSize(width,height));
   const auto exported=QImage::fromData(result.png,"PNG").convertToFormat(QImage::Format_ARGB32);
   QCOMPARE(exported.size(),QSize(width,height));
   QCOMPARE(exported.pixel(0,0),qRgba(0x20,0x60,0xa0,0x80));
   return;
  }
  QVERIFY(!ask(*session,"cancel").error);
  if(worker.joinable())worker.join();
  QCOMPARE(result.error.code,QString("cancelled"));
  QCOMPARE(filesUnder(staging),0);
 }
 // Verifies StagedFiles::open() rejects in-place tampering between ready and activate
 // even when size, mode, inode, and mtime are all preserved.
 void tamperedInputImgIsRejectedByRealHelper(){
  const bool tamperAfterReady=true;
  QTemporaryDir root;QVERIFY(root.isValid());
  QCOMPARE(::chmod(QFile::encodeName(root.path()).constData(),0700),0);
  const QString stagePath=root.filePath("pge-Ab12Cd");QVERIFY(QDir().mkdir(stagePath));
  QCOMPARE(::chmod(QFile::encodeName(stagePath).constData(),0700),0);
  const QString inputPath=stagePath+"/input.img";
  const QString outputPath=stagePath+"/output.png";
  const QByteArray png=makeSolidPng(32,24,8,2,QByteArray("\x30\x60\x90",3));
  {
   QFile in(inputPath);QVERIFY(in.open(QIODevice::WriteOnly));
   QCOMPARE(in.write(png),qint64(png.size()));
   QVERIFY(in.flush());
  }
  QCOMPARE(::chmod(QFile::encodeName(inputPath).constData(),0400),0);
  {
   QFile out(outputPath);QVERIFY(out.open(QIODevice::WriteOnly));
  }
  QCOMPARE(::chmod(QFile::encodeName(outputPath).constData(),0600),0);
  struct stat inStat{},outStat{};
  QCOMPARE(::lstat(QFile::encodeName(inputPath).constData(),&inStat),0);
  QCOMPARE(::lstat(QFile::encodeName(outputPath).constData(),&outStat),0);
  QString announcedHash=QString::fromLatin1(QCryptographicHash::hash(png,QCryptographicHash::Sha256).toHex());
  if(!tamperAfterReady){
   announcedHash[0]=(announcedHash[0]=='0')?QChar('1'):QChar('0');
  }
  const QString nonce=QUuid::createUuid().toString(QUuid::WithoutBraces);
  const QJsonObject build=QJsonDocument::fromJson(buildManifestJson()).object();
  QJsonObject bootstrap{
   {"role","image-edit"},{"nonce",nonce},{"generation","1"},{"build",build},
   {"input",helperfiles::descriptor(inputPath,inStat,announcedHash)},
   {"output",helperfiles::descriptor(outputPath,outStat,{})},
   {"limits",QJsonObject{{"imagePixels","24000000"},{"outputBytes","67108864"}}},
   {"destination","Upload"},{"recentColors",QJsonArray{}},
   {"appearance","dark"},{"textLanguages",QJsonArray{}},
  };
  QProcess process;
  process.setProcessChannelMode(QProcess::SeparateChannels);
  process.setReadChannel(QProcess::StandardOutput);
  UiControl control(process);
  auto cleanup=qScopeGuard([&]{
   control.stop();
   if(process.state()!=QProcess::NotRunning){process.kill();process.waitForFinished(2000);}
  });
  bool gotReady=false,gotEditing=false,gotCheckpoint=false,protocolFailed=false;
  QJsonObject checkpointPayload;
  QObject::connect(&control,&UiControl::failed,&process,[&](Error){protocolFailed=true;});
  QObject::connect(&control,&UiControl::frame,&process,[&](const QString& type,const QString&,const QJsonObject& payload){
   if(type=="ready"){
    gotReady=true;
    if(tamperAfterReady){
     // Mutate one byte in place while keeping identical inode, size, mode 0400, and mtime.
     QCOMPARE(::chmod(QFile::encodeName(inputPath).constData(),0600),0);
     QFile mutate(inputPath);QVERIFY(mutate.open(QIODevice::ReadWrite));
     QVERIFY(mutate.seek(png.size()-16));
     char byte=0;QCOMPARE(mutate.read(&byte,1),qint64(1));
     byte=char(byte^0x01);
     QVERIFY(mutate.seek(png.size()-16));
     QCOMPARE(mutate.write(&byte,1),qint64(1));
     QVERIFY(mutate.flush());
     mutate.close();
     struct timespec times[2]={inStat.st_atim,inStat.st_mtim};
     QCOMPARE(::utimensat(AT_FDCWD,QFile::encodeName(inputPath).constData(),times,0),0);
     QCOMPARE(::chmod(QFile::encodeName(inputPath).constData(),0400),0);
     struct stat afterStat{};
     QCOMPARE(::lstat(QFile::encodeName(inputPath).constData(),&afterStat),0);
     QCOMPARE(afterStat.st_ino,inStat.st_ino);
     QCOMPARE(afterStat.st_size,inStat.st_size);
     QCOMPARE(afterStat.st_mtim.tv_sec,inStat.st_mtim.tv_sec);
     QCOMPARE(afterStat.st_mtim.tv_nsec,inStat.st_mtim.tv_nsec);
    }
    QVERIFY(!control.send("activate",{{"role","image-edit"},{"nonce",nonce},{"generation","1"}}).isEmpty());
   }else if(type=="editing"){
    gotEditing=true;
   }else if(type=="checkpoint"){
    gotCheckpoint=true;checkpointPayload=payload;
    QVERIFY(!control.send("checkpointAccepted",{{"role","image-edit"},{"nonce",nonce},{"generation","1"}}).isEmpty());
   }
  });
  auto env=QProcessEnvironment::systemEnvironment();
  env.insert("QT_QPA_PLATFORM","offscreen");
  process.setProcessEnvironment(env);
  process.start(PUTGD_PRODUCT_UI_PATH,{"--edit-image"});
  QVERIFY(process.waitForStarted(5000));
  QVERIFY(!control.send("bootstrap",bootstrap).isEmpty());
  QElapsedTimer timer;timer.start();
  while(timer.elapsed()<15000&&!protocolFailed&&!QTest::currentTestFailed()&&process.state()!=QProcess::NotRunning){
   process.waitForReadyRead(50);
   QCoreApplication::processEvents();
  }
  QVERIFY2(!protocolFailed,"unexpected protocol failure");
  QVERIFY(gotReady);
  QVERIFY2(!gotEditing,"tampered input.img must never enter editing phase");
  QVERIFY2(gotCheckpoint,"expected checkpoint refusal for tampered input.img");
  QCOMPARE(checkpointPayload["ok"].toBool(),false);
  QCOMPARE(checkpointPayload["code"].toString(),QString("image_job_io"));
  QVERIFY(process.state()==QProcess::NotRunning||process.waitForFinished(5000));
  QCOMPARE(process.state(),QProcess::NotRunning);
  QCOMPARE(process.exitStatus(),QProcess::NormalExit);
  QCOMPARE(process.exitCode(),0);
 }
};
QTEST_GUILESS_MAIN(EditorJobTest)
#include "test_editor_job.moc"

#include "platform/kde/KWinTransfer.h"
#include "platform/wayland/CaptureSequence.h"
#include <QTest>
#include <QSignalSpy>
#include <unistd.h>
#include <cstring>
#include "fixtures/Waits.h"
using namespace putgd;
namespace {
// Two or more monitors whose pictures arrive when the test says so.
struct Monitors:QObject,ScreenGate {
 quint64 generation_=1;bool same=true;
 QList<CaptureSequence::FrameReply> asked;QStringList names;
 int answers=0;QList<CaptureFrame> frames;Error error;
 bool unchanged(const QList<CaptureFrame>&,quint64)const{return same;}
 void read(int count,ResourceLimits limits={},Error atOnce={}){
  QList<CaptureFrame> layout;for(int i=0;i<count;++i){CaptureFrame frame;frame.identity=QString::number(i);layout.append(frame);}
  CaptureSequence::readFrames(QPointer<Monitors>(this),layout,layout,1,limits,
   [this,atOnce](const CaptureFrame& frame,const ResourceLimits&,CaptureSequence::FrameReply reply){names.append(frame.identity);if(atOnce)reply({},{},atOnce);else asked.append(std::move(reply));},
   [](CaptureFrame& frame,QImage image,const QVariantMap&,const ResourceLimits& remaining)->Error{
    if(qint64(image.width())*image.height()>remaining.imagePixels||image.sizeInBytes()>remaining.imageBytes)return {"input_excessive","",{}};
    frame.pixels=std::move(image);return {};
   },[this](QList<CaptureFrame> read,Error failure){++answers;frames=std::move(read);error=std::move(failure);});
 }
 void answer(int index,int width){asked[index](QImage(width,1,QImage::Format_RGB32),{},{});}
};
}
class KWinTransferTest:public QObject {
 Q_OBJECT
private slots:
 void metadataRejectsInvalidAndExcessive(){
  ResourceLimits limits;limits.imagePixels=16;limits.imageBytes=64;
  QVariantMap m{{"type","raw"},{"width",uint(2)},{"height",uint(2)},{"stride",uint(8)},{"format",uint(QImage::Format_ARGB32)},{"scale",1.0}};
  Error error;QVERIFY(!decodeKWinImage(m,QByteArray(16,'\0'),limits,error).isNull());QVERIFY(!error);
  m["stride"]=uint(7);QVERIFY(decodeKWinImage(m,QByteArray(16,'\0'),limits,error).isNull());QCOMPARE(error.code,QString("capture_metadata"));
  m["stride"]=uint(8);m["width"]=uint(1000000000);QVERIFY(decodeKWinImage(m,{},limits,error).isNull());QCOMPARE(error.code,QString("input_excessive"));
  m["width"]=uint(2);m["format"]=uint(99999);QVERIFY(decodeKWinImage(m,{},limits,error).isNull());QCOMPARE(error.code,QString("capture_metadata"));
  m["format"]=uint(QImage::Format_RGBA64);m["stride"]=uint(20);QVERIFY(decodeKWinImage(m,QByteArray(40,'\0'),limits,error).isNull());QCOMPARE(error.code,QString("capture_metadata"));
  m["stride"]=uint(8);m["format"]=uint(QImage::Format_ARGB32);m["scale"]=0.0;QVERIFY(decodeKWinImage(m,QByteArray(16,'\0'),limits,error).isNull());
 }
 void paddedRowsDetachNativeBytes(){ResourceLimits l;QVariantMap m{{"type","raw"},{"width",uint(2)},{"height",uint(2)},{"stride",uint(12)},{"format",uint(QImage::Format_ARGB32)},{"scale",1.25}};QByteArray b(24,'\0');QRgb red=qRgb(255,0,0);memcpy(b.data(),&red,sizeof red);Error e;auto image=decodeKWinImage(m,b,l,e);QVERIFY(!e);QCOMPARE(image.pixel(0,0),red);QCOMPARE(image.devicePixelRatio(),1.25);b.fill('\0');QCOMPARE(image.pixel(0,0),red);}
 void truncatedAndSurplusFail(){ResourceLimits l;QVariantMap m{{"type","raw"},{"width",uint(2)},{"height",uint(2)},{"stride",uint(8)},{"format",uint(QImage::Format_ARGB32)},{"scale",1.0}};for(int size:{15,17}){Error e;QVERIFY(decodeKWinImage(m,QByteArray(size,'\0'),l,e).isNull());QCOMPARE(e.code,QString("capture_transfer"));}}
 void excessiveTransferIsBounded(){int p[2];QVERIFY(pipe(p)==0);AsyncFdReader reader;bool done=false;Error error;reader.start(p[0],4,1000,[&](QByteArray b,Error e){QVERIFY(b.isEmpty());error=e;done=true;});QCOMPARE(write(p[1],"12345",5),ssize_t(5));close(p[1]);PUTGD_TRY_VERIFY(done);QCOMPARE(error.code,QString("input_excessive"));}
 // #3349: the second monitor's picture is asked for at once, not after the first one's arrived.
 void allMonitorsAreAskedAtOnce(){
  Monitors two;two.read(2);QCOMPARE(two.names,QStringList({"0","1"}));QCOMPARE(two.answers,0);
  two.answer(1,20);QCOMPARE(two.answers,0);two.answer(0,10);QCOMPARE(two.answers,1);QVERIFY(!two.error);
  QCOMPARE(two.frames.size(),2);QCOMPARE(two.frames[0].pixels.width(),10);QCOMPARE(two.frames[1].pixels.width(),20);
  Monitors none;none.read(0);QCOMPARE(none.answers,1);QVERIFY(!none.error);
 }
 void allPicturesShareOneBudget(){
  ResourceLimits limits;limits.imagePixels=25;Monitors two;two.read(2,limits);two.answer(1,20);two.answer(0,10);
  QCOMPARE(two.answers,1);QCOMPARE(two.error.code,QString("input_excessive"));QVERIFY(two.frames.isEmpty());
  limits.imagePixels=30;Monitors fits;fits.read(2,limits);fits.answer(1,20);fits.answer(0,10);QVERIFY(!fits.error);QCOMPARE(fits.frames.size(),2);
 }
 void theFirstRefusalAnswersForAll(){
  Monitors late;late.read(2);late.asked[1]({},{},{"capture_failed","",{}});QCOMPARE(late.error.code,QString("capture_failed"));late.answer(0,10);QCOMPARE(late.answers,1);
  Monitors atOnce;atOnce.read(2,{},{"capture_permission","",{}});QCOMPARE(atOnce.answers,1);QCOMPARE(atOnce.names.size(),1);
  Monitors moved;moved.read(2);moved.answer(0,10);moved.same=false;moved.answer(1,10);QCOMPARE(moved.answers,1);QCOMPARE(moved.error.code,QString("display_changed"));
  Monitors ended;ended.read(2);++ended.generation_;ended.answer(0,10);QCOMPARE(ended.answers,1);QCOMPARE(ended.error.code,QString("cancelled"));
 }
 // #4497: during a recording nothing is read before its frame and controls are off the screen, and they come back once
 // the last picture is in, before the capture goes on.
 void aRecordingsFrameIsOffTheScreenWhileItIsRead(){
  struct Recorder {std::function<void()> cleared;int clears=0,restores=0;};
  const auto during=[](Monitors& monitors,Recorder& recorder){monitors.setScreenClearing({[]{return true;},[&recorder](std::function<void()> read){++recorder.clears;recorder.cleared=std::move(read);},[&recorder]{return [&recorder]{++recorder.restores;};}});};
  const auto cleared=[](Recorder& recorder){std::exchange(recorder.cleared,{})();};
  Recorder recorder;Monitors two;during(two,recorder);
  two.read(2);QCOMPARE(recorder.clears,1);QVERIFY(two.names.isEmpty());
  cleared(recorder);QCOMPARE(two.names.size(),2);two.answer(0,10);QCOMPARE(recorder.restores,0);
  two.answer(1,20);QCOMPARE(two.answers,1);QVERIFY(!two.error);QCOMPARE(recorder.restores,1);
  Recorder refusing;Monitors refused;during(refused,refusing);refused.read(2);cleared(refusing);refused.asked[0]({},{},{"capture_failed","",{}});
  QCOMPARE(refused.error.code,QString("capture_failed"));refused.asked.clear();QCOMPARE(refusing.restores,1);
  Recorder ending;Monitors ended;during(ended,ending);ended.read(2);++ended.generation_;cleared(ending);
  QCOMPARE(ended.error.code,QString("cancelled"));QVERIFY(ended.names.isEmpty());QCOMPARE(ending.restores,1);
 }
};
QTEST_GUILESS_MAIN(KWinTransferTest)
#include "test_kwin_transfer.moc"

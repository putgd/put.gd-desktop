// The editor's Copy text (#1428): what recognition returns can never carry a
// word or code that a Redact mark covers, and a result for an old recognition
// revision is never accepted. EditorTextRecognition runs a fake in place of
// the putgd-ocr helper, on its real worker thread.
#include "fixtures/Waits.h"
#include "editor/EditorCommands.h"
#include "ui/EditorWindow.h"
#include "ui/QuickRedactRunner.h"
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QTest>
#include <QThread>
#include <atomic>
using namespace putgd;
namespace {
using editor::Shape;
TextResult found() {
 TextResult result;result.text="public secret";result.lineTops={10};
 result.words={{"public",QRect(10,10,60,20),95},{"secret",QRect(200,10,60,20),95}};result.candidates=result.words;
 TextCode code;code.format="QRCode";code.text="https://example.com/secret";code.length=code.text.size();code.quad={QPoint(300,100),QPoint(340,100),QPoint(340,140),QPoint(300,140)};
 result.codes={code};return result;
}
QImage capture() {QImage image(400,200,QImage::Format_ARGB32);image.fill(Qt::white);return image;}
Shape redaction(const QRect& rect) {Shape shape;shape.kind=Shape::Kind::Redact;shape.rect=rect;return shape;}
bool done(const EditorTextRecognition& text) {return text.state()=="completed";}
void verifyCovered(EditorTextRecognition& text) {
 text.layer().selectAll();
 const auto inspected=QString::fromUtf8(QJsonDocument(text.inspect()).toJson());
 for(const auto& visible:{text.layer().selectedText(),text.allText(),inspected})QVERIFY2(!visible.contains("secret"),qPrintable(visible));
 for(const auto& word:text.candidates())QVERIFY(word.text!="secret");
 QVERIFY(text.layer().codes().isEmpty());
 QVERIFY(text.layer().selectedText().contains("public"));
}
}
class EditorTextTest final:public QObject {
 Q_OBJECT
private slots:
 void initTestCase() {ui::setQuickRedactMatcherProgram(QStringLiteral(PUTGD_UI_BINARY));}
 static QJsonObject run(EditorWindow& window,const QStringList& categories,QStringList terms={},QStringList patterns={},QStringList first={}) {
  Error error;QJsonObject result;bool answered=false;
  window.quickRedact(categories,[&](Error e,QJsonObject r){error=e;result=r;answered=true;},terms,patterns,first);
  if(!QTest::qVerify(putgd::test::waitFor([&]{return answered;}),"answered","Quick redact did not answer",__FILE__,__LINE__))return {};
  if(!QTest::qVerify(!error,"!error",qPrintable(error.code+": "+error.message),__FILE__,__LINE__))return {};
  return result;
 }
 // #1941: a decoded QR code holding a 2FA secret is withheld from agents and covered by Keys and tokens
 // without leaking its seed into result, document state, or UI labels.
 void secretCodesAreCoveredWithKeys() {
  const auto seed=QString("JBSWY3DP")+"EHPK3PXP";
  editor::EditDocument doc(capture());EditorWindow window(doc);
  window.text().setRunner([seed](const QImage&,const textjob::Options&,Error&,TextJob::Cancel){
   auto result=found();
   TextCode otp;otp.format="QRCode";otp.text="otpauth://totp/Example:alice?secret="+seed;otp.length=otp.text.size();otp.quad={QPoint(300,100),QPoint(350,100),QPoint(350,150),QPoint(300,150)};
   TextCode menu;menu.format="QRCode";menu.text="https://example.com/menu";menu.length=menu.text.size();menu.quad={QPoint(20,120),QPoint(60,120),QPoint(60,160),QPoint(20,160)};
   result.codes={otp,menu};result.candidates={};return result;
  });
  const auto none=run(window,{"email"});QCOMPARE(none["created"].toArray().size(),0);QVERIFY(!none.contains("codes"));
  {const auto inspected=window.text().inspect();const auto json=QJsonDocument(inspected).toJson();
   QVERIFY2(!json.contains(seed.toLatin1())&&!json.contains("otpauth"),json.constData());QVERIFY(json.contains("https://example.com/menu"));
   bool withheld=false;for(const auto& code:inspected["codes"].toArray())withheld=withheld||(code.toObject()["withheld"].toString()=="otp"&&!code.toObject().contains("text"));
   QVERIFY(withheld);
   QVERIFY(!window.text().allText(true).contains(seed));QVERIFY(window.text().allText(true).contains("[2FA QR code withheld]"));
   QVERIFY(window.text().allText(false).contains(seed));
   int secretIndex=-1;for(int i=0;i<window.text().layer().codes().size();++i)if(!window.text().layer().codes().at(i).secret.isEmpty())secretIndex=i;
   QVERIFY(secretIndex>=0);Error refused;bool answered=false;
   window.copyCode(secretIndex,[&](Error e,QJsonObject){refused=e;answered=true;},true);
   QVERIFY(answered);QCOMPARE(refused.code,QString("code_withheld"));}
  const auto result=run(window,{"key"});
  QCOMPARE(result["created"].toArray().size(),1);QCOMPARE(result["counts"].toObject()["key"].toInt(),1);QCOMPARE(result["codes"].toObject(),(QJsonObject{{"otp",1}}));
  const auto* mark=doc.find(quint64(result["created"].toArray().first().toDouble()));QVERIFY(mark);
  QCOMPARE(mark->kind,Shape::Kind::Redact);QCOMPARE(mark->suggested,QString("key"));
  QVERIFY(mark->rect.contains(QRect(290,90,70,70)));
  for(const auto& text:{QString::fromUtf8(QJsonDocument(result).toJson()),QString::fromUtf8(QJsonDocument(editor::Commands::state(doc)).toJson()),window.findChild<QLabel*>("quickRedactResult")->text()})
   QVERIFY2(!text.contains(seed)&&!text.contains("otpauth"),qPrintable(text));
 }
 // Covered words and QR codes under a Redact mark are dropped, and the helper only sees black pixels there.
 void wordUnderRedactMarkIsNeverReturned() {
  editor::EditDocument doc(capture());EditorTextRecognition text(doc);QImage input;
  text.setRunner([&input](const QImage& grey,const textjob::Options&,Error&,TextJob::Cancel){input=grey;return found();});
  text.documentChanged();text.start();PUTGD_TRY_VERIFY(done(text));
  QVERIFY(text.layer().words().size()==2);
  const auto before=text.identity();
  doc.add(redaction(QRect(195,5,140,140)));
  text.documentChanged();
  QCOMPARE(text.identity(),quint64(0));QVERIFY(text.layer().words().isEmpty());QVERIFY(text.layer().codes().isEmpty());
  text.start();PUTGD_TRY_VERIFY(done(text));
  QVERIFY(text.identity()!=before);
  verifyCovered(text);
  QCOMPARE(qGray(input.pixel(230,20)),0);QCOMPARE(qGray(input.pixel(20,20)),255);
 }
 // A job that ends after a Redact mark changed is discarded with everything it found.
 void lateResultForOldRevisionIsRejected() {
  editor::EditDocument doc(capture());EditorTextRecognition text(doc);
  std::atomic_bool release{false},started{false},returned{false};
  text.setRunner([&](const QImage&,const textjob::Options&,Error&,TextJob::Cancel){
   started=true;while(!release.load())QThread::msleep(2);
   returned=true;return found();
  });
  Error waited{"pending","",{}};text.whenRecognized([&waited](Error error){waited=error;});
  PUTGD_TRY_VERIFY(started.load());
  doc.add(redaction(QRect(300,180,10,10)));text.documentChanged();
  QCOMPARE(waited.code,QString("edit_stale"));
  release=true;PUTGD_TRY_VERIFY(returned.load());
  PUTGD_COMPARE_STEADY(text.layer().words().size(),qsizetype(0),200);
  QCOMPARE(text.identity(),quint64(0));QVERIFY(text.state()!="completed");QVERIFY(text.candidates().isEmpty());
 }
};
QTEST_MAIN(EditorTextTest)
#include "test_editor_text.moc"

// Quick redact keeps other matches when the pattern helper fails or times out.
#include "ui/QuickRedactRunner.h"
#include "fixtures/Waits.h"
#include <QTemporaryDir>
#include <QFile>
#include <QThread>
#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QTest>
#include <atomic>
#include <memory>
#include <optional>
using namespace putgd;
using namespace putgd::editor;
namespace {
QList<RecognizedWord> words(const QString& page) {
 QList<RecognizedWord> out;int line=0,x=0;
 for(const auto& token:page.split(' ',Qt::SkipEmptyParts)){
  if(token=="|"){++line;x=0;continue;}
  out.append({token,QRect(x,line*30,int(token.size())*8,20),90,line});x+=int(token.size())*8+8;
 }
 return out;
}
QStringList found(const QList<RecognizedWord>& candidates,const quickRedact::Result& result) {
 QStringList out;
 for(const auto& match:result.matches){QStringList text;for(const int w:match.words)text.append(candidates.at(w).text);out.append(match.category+": "+text.join(' '));}
 return out;
}
// Round 3's measured runaways: lookarounds PCRE2 does not count toward its
// limit (seconds a search on m74), and the classic nested repeat.
const QStringList runaways{R"((?:(?=.*+)){3000}\w{12})",R"((?:(?=.*+).)+\d)","(a+)+$"};
QString longLine() {QStringList filler;for(int i=0;i<120;++i)filler.append(QStringLiteral("aaaaaaa"));return filler.join(' ');}
}
// CodeRabbit 4613753658: a test that replaces the matcher program or the
// account lookup restores both however it ends, so a failed assertion cannot
// leave later tests on a deleted script.
struct Restore {~Restore(){ui::setQuickRedactMatcherProgram(QStringLiteral(PUTGD_UI_BINARY));ui::setQuickRedactAccountLookup({});}};
class QuickRedactRunnerTest final:public QObject {
 Q_OBJECT
private slots:
 void initTestCase() {ui::setQuickRedactMatcherProgram(QStringLiteral(PUTGD_UI_BINARY));}
 void deliversOnTheInterfaceThread() {
  const auto candidates=words("Hammond filed JIRA-9");
  quickRedact::Sources sources;sources.terms={"Hammond"};sources.patterns={R"(JIRA-\d)"};
  std::optional<quickRedact::Result> result;QThread* thread=nullptr;
  ui::runQuickRedact(this,candidates,{"list"},sources,[&](quickRedact::Result r){result=std::move(r);thread=QThread::currentThread();});
  PUTGD_TRY_VERIFY(result.has_value());
  QCOMPARE(thread,QThread::currentThread());
  QCOMPARE(found(candidates,*result),(QStringList{"list: Hammond","list: JIRA-9"}));
  QVERIFY(ui::stopQuickRedactWorkers(QDeadlineTimer(5000)));
 }
 // A missing matcher program skips the patterns and nothing else.
 void aMissingMatcherSkipsOnlyPatterns() {
  Restore restore;ui::setQuickRedactMatcherProgram(QStringLiteral("/nonexistent/putgd-ui"));
  const auto candidates=words("Hammond filed JIRA-9");
  std::optional<quickRedact::Result> result;
  ui::runQuickRedact(this,candidates,{"list"},quickRedact::Sources{{},{},{"Hammond"},{R"(JIRA-\d)"}},[&](quickRedact::Result r){result=std::move(r);});
  PUTGD_TRY_VERIFY(result.has_value());
  QCOMPARE(found(candidates,*result),QStringList{"list: Hammond"});QCOMPARE(result->skippedPatterns,QList<int>{0});
 }
 // Round 4 (S1): every outcome line is checked whole. A finished pattern with
 // no hit list, a second outcome for one pattern, a range past its subject (or
 // one whose start plus length would overflow) and a line cut short each leave
 // that pattern skipped; a well-formed outcome lands.
 void malformedOutcomesSkipTheirPattern() {
  QTemporaryDir dir;QVERIFY(dir.isValid());
  QFile script(dir.filePath("matcher"));QVERIFY(script.open(QIODevice::WriteOnly));
  script.write("#!/bin/sh\n/bin/cat >/dev/null\n"
   "printf '%s\\n' '{\"p\":0,\"f\":true}'\n"
   "printf '%s\\n' '{\"p\":1,\"f\":true,\"h\":[[0,0,5]]}' '{\"p\":1,\"f\":true,\"h\":[[0,0,5]]}'\n"
   "printf '%s\\n' '{\"p\":2,\"f\":true,\"h\":[[0,9223372036854775807,9223372036854775807]]}'\n"
   "printf '%s\\n' '{\"p\":3,\"f\":true,\"h\":[[0,0,3]],\"x\":1}'\n"
   "printf '%s\\n' '{\"p\":4,\"f\":true,\"h\":[[0,14,6]]}'\n"
   "printf '%s' '{\"p\":5,\"f\":true,\"h\":[[0,0'\n");
  script.close();QVERIFY(script.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
  Restore restore;ui::setQuickRedactMatcherProgram(script.fileName());
  const auto candidates=words("Hammond filed JIRA-9");
  std::optional<quickRedact::Result> result;
  ui::runQuickRedact(this,candidates,{"list"},quickRedact::Sources{{},{},{},{"a","b","c","d","e","f"}},[&](quickRedact::Result r){result=std::move(r);},1500);
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(result.has_value(),5000);
  QCOMPARE(found(candidates,*result),QStringList{"list: JIRA-9"});
  QCOMPARE(result->skippedPatterns,(QList<int>{0,1,2,3,5}));
 }
 // Round 5 (S1): a malformed line still names its pattern. With a valid line
 // for the same pattern before or after it, the pattern is skipped all the same.
 void aMalformedLineSkipsItsPatternWhateverElseArrives() {
  QTemporaryDir dir;QVERIFY(dir.isValid());
  QFile script(dir.filePath("matcher"));QVERIFY(script.open(QIODevice::WriteOnly));
  script.write("#!/bin/sh\n/bin/cat >/dev/null\n"
   "printf '%s\\n' '{\"p\":0,\"f\":true}' '{\"p\":0,\"f\":true,\"h\":[[0,14,6]]}'\n"
   "printf '%s\\n' '{\"p\":1,\"f\":true,\"h\":[[0,14,6]]}' '{\"p\":1,\"f\":true,\"h\":[[0,99,1]]}'\n"
   "printf '%s\\n' '{\"p\":2,\"f\":true,\"h\":[[0,14,6]]}'\n");
  script.close();QVERIFY(script.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
  Restore restore;ui::setQuickRedactMatcherProgram(script.fileName());
  const auto candidates=words("Hammond filed JIRA-9");
  std::optional<quickRedact::Result> result;
  ui::runQuickRedact(this,candidates,{"list"},quickRedact::Sources{{},{},{},{"a","b","c"}},[&](quickRedact::Result r){result=std::move(r);},1500);
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(result.has_value(),5000);
  QCOMPARE(found(candidates,*result),QStringList{"list: JIRA-9"});
  QCOMPARE(result->skippedPatterns,(QList<int>{0,1}));
 }
 // #3777 (Opus S1): a 2FA, Wi-Fi or contact QR code is classified before account lookup and slow
 // matching start, so a runaway pattern or delivery timeout never leaves those QR codes uncovered.
 void qrCodesSurviveRunawayPatternAndTimeout() {
  Restore restore;
  const QString otp=QStringLiteral("otpauth://totp/Example:maren?secret=")+QStringLiteral("JBSWY3DP")+QStringLiteral("EHPK3PXP");
  const QString vcard=QStringLiteral("BEGIN:VCARD\nVERSION:3.0\nEMAIL:maren@northwind.example\nEND:VCARD");
  // 1. Runaway pattern killed at deadline still delivers QR code matches.
  {std::optional<quickRedact::Result> result;
   ui::runQuickRedact(this,words(longLine()+" 7"),{"key","email","list"},
    quickRedact::Sources{{},{},{},runaways},
    [&](quickRedact::Result r){result=std::move(r);},
    test::scaled(250),{otp,vcard});
   PUTGD_TRY_VERIFY_WITH_TIMEOUT(result.has_value(),5000);
   QCOMPARE(result->codeMatches.size(),2);
   QCOMPARE(result->codeMatches.at(0),(quickRedact::CodeMatch{0,"key","otp"}));
   QCOMPARE(result->codeMatches.at(1),(quickRedact::CodeMatch{1,"email","email"}));
   QVERIFY(!result->skippedPatterns.isEmpty());}
  // 2. Delivery timer firing before the worker finishes (result.unfinished == true) still carries
  // the early QR code matches rather than dropping them.
  {struct Stall {std::atomic_bool release{false};};
   const auto stall=std::make_shared<Stall>();
   struct Release {std::shared_ptr<Stall> stall;~Release(){
    stall->release=true;
    const bool stopped=ui::stopQuickRedactWorkers(QDeadlineTimer(test::scaled(5000)));
    const bool idle=test::waitFor([]{return !ui::quickRedactAccountLookupRunning();});
    if(!stopped||!idle)QTest::qFail("the stalled lookup or a worker did not end",__FILE__,__LINE__);
   }} releaseAtEnd{stall};
   ui::setQuickRedactAccountLookup([stall](const std::function<bool()>&){while(!stall->release.load())QThread::msleep(5);return ui::Account{QStringLiteral("someone"),{}};});
   std::optional<quickRedact::Result> result;
   ui::runQuickRedact(this,words("plain text"),{"key","email","name"},{},
    [&](quickRedact::Result r){result=std::move(r);},
    -500,{otp,vcard});
   PUTGD_TRY_VERIFY_WITH_TIMEOUT(result.has_value(),5000);
   QVERIFY(result->unfinished);
   QCOMPARE(result->codeMatches.size(),2);
   QCOMPARE(result->codeMatches.at(0),(quickRedact::CodeMatch{0,"key","otp"}));
   QCOMPARE(result->codeMatches.at(1),(quickRedact::CodeMatch{1,"email","email"}));
   stall->release=true;
   PUTGD_TRY_VERIFY_WITH_TIMEOUT(!ui::quickRedactAccountLookupRunning(),5000);}
 }
};
int main(int argc,char** argv) {
 QCoreApplication app(argc,argv);
 QuickRedactRunnerTest test;
 return QTest::qExec(&test,argc,argv);
}
#include "test_quick_redact_runner.moc"

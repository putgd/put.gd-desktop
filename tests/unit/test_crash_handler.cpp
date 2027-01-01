#include "core/CrashHandler.h"
#include "core/CrashRecord.h"
#include "core/Log.h"
#include "core/RunMarker.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTest>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
using namespace putgd;
// The built-in crash handler (#124). The test runs itself as a child that
// crashes on purpose, then checks the record, the exit and the frames.
namespace {
volatile std::uintptr_t nowhere=0;
[[gnu::noinline]] void crashSite() {*reinterpret_cast<volatile int*>(nowhere)=7;asm volatile("");}
[[gnu::noinline]] void callerTwo(const char* kind) {
 if(std::strcmp(kind,"abort")==0)std::abort();
 crashSite();asm volatile("");
}
[[gnu::noinline]] void callerOne(const char* kind) {callerTwo(kind);asm volatile("");}
int child(int argc,char** argv) {
 const char* kind=argv[2];
 if(argc>3) {const int fd=::open(argv[3],O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0600);if(fd<0)return 4;crash::setOutput(fd);}
 callerOne(kind);
 return 0;
}
struct Run {QProcess::ExitStatus status;int code;QByteArray stdoutText,stderrText;};
Run runChild(const QStringList& arguments,const QProcessEnvironment& environment=QProcessEnvironment::systemEnvironment()) {
 QProcess process;process.setProcessEnvironment(environment);
 process.start(QCoreApplication::applicationFilePath(),QStringList{"--crash-child"}+arguments);
 if(!process.waitForFinished(30000)){process.kill();process.waitForFinished();}
 return {process.exitStatus(),process.exitCode(),process.readAllStandardOutput(),process.readAllStandardError()};
}
QJsonObject moduleOf(const QJsonObject& record,const QJsonObject& frame) {
 for(const auto& value:record["modules"].toArray())if(value.toObject()["index"]==frame["module"])return value.toObject();
 return {};
}
}
class CrashHandlerTest final:public QObject {
 Q_OBJECT
private slots:
 void initTestCase() {
#if defined(__SANITIZE_ADDRESS__)||defined(__SANITIZE_THREAD__)||defined(PUTGD_CRASH_SANITIZED)
  QSKIP("The crash handler is disabled under the sanitizers");
#endif
  QVERIFY(crash::installed());
 }
 // A segfault writes a complete record to the pre-opened file and the process
 // still dies by SIGSEGV, so systemd-coredump and earlier handlers see it.
 void segfaultRecordToFile() {
  QTemporaryDir directory;QVERIFY(directory.isValid());
  const auto path=directory.filePath("running.crash");
  const auto run=runChild({"segv",path});
  QCOMPARE(run.status,QProcess::CrashExit);QCOMPARE(run.code,SIGSEGV);
  QFile file(path);QVERIFY(file.open(QIODevice::ReadOnly));const auto text=file.readAll();
  const auto record=crash::parseRecord(text);
  QVERIFY2(!record.isEmpty(),text.constData());
  QCOMPARE(record["recordVersion"].toInt(),crash::recordVersion);
  QCOMPARE(record["process"].toString(),QFileInfo(QCoreApplication::applicationFilePath()).fileName());
  QCOMPARE(record["signal"].toInt(),SIGSEGV);QCOMPARE(record["signalName"].toString(),QString("SIGSEGV"));
  QCOMPARE(record["faultAddress"].toString(),QString("0x0"));
  QVERIFY(record["complete"].toBool());
  const auto frames=record["frames"].toArray();
  QVERIFY2(frames.size()>=4,text.constData());
  // Frame 0 is the faulting instruction in this executable, with its build ID.
  const auto top=frames[0].toObject();
  QCOMPARE(top["address"].toString(),record["pc"].toString());
  const auto module=moduleOf(record,top);
  QCOMPARE(QFileInfo(module["file"].toString()).canonicalFilePath(),QFileInfo(QCoreApplication::applicationFilePath()).canonicalFilePath());
  QVERIFY2(QRegularExpression("^[0-9a-f]{40}$").match(module["buildId"].toString()).hasMatch(),qPrintable(module["buildId"].toString()));
  // Every frame names its module: nothing here is outside a mapped object.
  for(const auto& value:frames)QVERIFY2(value.toObject().contains("module"),text.constData());
 }
 // Helpers have no file: abort() writes the record to stderr.
 void abortRecordToStderr() {
  const auto run=runChild({"abort"});
  QCOMPARE(run.status,QProcess::CrashExit);QCOMPARE(run.code,SIGABRT);
  const auto record=crash::parseRecord(run.stderrText);
  QVERIFY2(!record.isEmpty(),run.stderrText.constData());
  QCOMPARE(record["signal"].toInt(),SIGABRT);QVERIFY(record["complete"].toBool());
  QVERIFY(record["frames"].toArray().size()>=3);
  for(const auto& line:run.stderrText.split('\n'))if(!line.isEmpty())QVERIFY2(crash::isRecordLine(line)||!line.startsWith("putgd"),line.constData());
 }
 void parserKeepsOnlyRecordLines() {
  const QByteArray text="Qt warning\nputgd-crash\tbegin\t1\tputgd-ui\t41\t42\nputgd-crash\tversion\t0.1.1-dev.5+gabc\n"
   "putgd-crash\tsignal\t11\tSIGSEGV\t1\t0x10\nputgd-crash\ttime\t1760000000\nputgd-crash\tpc\t0x55d0\n"
   "putgd-crash\tframe\t0\t0x55d0\t0\t0x1d0\nputgd-crash\tframe\t1\t0xdeadzzz\t-\t-\n"
   "putgd-crash\tmodule\t0\t0x5400\t0123456789abcdef0123456789abcdef01234567\t/usr/bin/putgd-ui\n";
  auto record=crash::parseRecord(text);
  QCOMPARE(record["process"].toString(),QString("putgd-ui"));QCOMPARE(record["pid"].toInteger(),41);
  QCOMPARE(record["time"].toString(),QString("2025-10-09T08:53:20Z"));
  QCOMPARE(record["faultAddress"].toString(),QString("0x10"));
  QCOMPARE(record["frames"].toArray().size(),2);
  QCOMPARE(record["frames"][1].toObject()["address"].toString(),QString()); // not hex
  QVERIFY(!record["frames"][1].toObject().contains("module"));
  QCOMPARE(record["modules"][0].toObject()["file"].toString(),QString("/usr/bin/putgd-ui"));
  QVERIFY(!record["complete"].toBool());
  QVERIFY(crash::parseRecord(text+"putgd-crash\tend\t2\n")["complete"].toBool());
  QVERIFY(crash::parseRecord("putgd-crash\tframe\t0\t0x1\t-\t-\n").isEmpty());
 }
 // Helper stderr: the record becomes one log record, even after the
 // generation's ordinary output bound is used up.
 void helperRecordIsLogged() {
  QTemporaryDir directory;QVERIFY(directory.isValid());
  logging::open(directory.filePath("logs"),{},"putgd");
  HelperOutput output("putgd-ui",logUi());output.started(4242);
  output.append(QByteArray(HelperOutput::generationBytes+10,'x')+"\n");
  output.append("putgd-crash\tbegin\t1\tputgd-ui\t4242\t4242\nputgd-crash\tsignal\t6\tSIGABRT\t-6\t0x0\n");
  output.append("putgd-crash\tframe\t0\t0x10\t0\t0x10\nputgd-crash\tmodule\t0\t0x0\t-\t/usr/bin/putgd-ui\nputgd-crash\tend\t1\n");
  output.finished(SIGABRT,QProcess::CrashExit);
  logging::flush();
  QByteArray bytes;const QDir logs(directory.filePath("logs"));
  for(const auto& name:logs.entryList({"putgd-*.jsonl"},QDir::Files,QDir::Name)){QFile file(logs.filePath(name));if(file.open(QIODevice::ReadOnly))bytes+=file.readAll();}
  logging::close();
  QJsonObject found;
  for(const auto& line:bytes.split('\n')){const auto object=QJsonDocument::fromJson(line).object();if(object["message"]=="Helper crash record")found=object;}
  QVERIFY2(!found.isEmpty(),bytes.right(2000).constData());
  QCOMPARE(found["process"].toString(),QString("putgd-ui"));QCOMPARE(found["level"].toString(),QString("error"));
  const auto crash=found["fields"].toObject()["crash"].toObject();
  QCOMPARE(crash["signal"].toInt(),SIGABRT);
  QCOMPARE(crash["frames"].toArray().size(),1);
  QVERIFY(!bytes.contains("putgd-crash\\t"));
 }
 // The resident's record in running.crash makes the next start's unclean-exit
 // record a crash, with the frames.
 void residentRecordOnNextStart() {
  QTemporaryDir directory;QVERIFY(directory.isValid());
  const auto root=directory.filePath("state");QVERIFY(QDir().mkpath(root));
  // A pid no putgd resident has: an exited child's.
  const qint64 pid=999999; // /proc/999999/comm is never "putgd" here
  QFile marker(root+"/running.json");QVERIFY(marker.open(QIODevice::WriteOnly));
  marker.write(QJsonDocument(QJsonObject{{"pid",pid},{"started","2026-10-19T10:00:00.000Z"},{"version","0.1.1"},{"bootId","x"}}).toJson());marker.close();
  QFile note(root+"/running.crash");QVERIFY(note.open(QIODevice::WriteOnly));
  note.write(QStringLiteral("putgd-crash\tbegin\t1\tputgd\t%1\t%1\nputgd-crash\tsignal\t11\tSIGSEGV\t1\t0x0\nputgd-crash\tframe\t0\t0x10\t0\t0x10\n"
   "putgd-crash\tmodule\t0\t0x0\t0123456789abcdef0123456789abcdef01234567\t/usr/bin/putgd\nputgd-crash\tend\t1\n").arg(pid).toUtf8());note.close();
  RunMarker::begin(root,"0.1.2");
  const auto report=RunMarker::report();
  QVERIFY(report["detected"].toBool());
  const auto last=report["last"].toObject();
  QCOMPARE(last["cause"].toString(),QString("crash"));QCOMPARE(last["signal"].toInt(),SIGSEGV);
  QCOMPARE(last["crash"]["modules"][0].toObject()["buildId"].toString(),QString("0123456789abcdef0123456789abcdef01234567"));
  // This run's file is new and empty, and open for the handler.
  QVERIFY(RunMarker::crashOutput()>=0);
  QCOMPARE(QFileInfo(root+"/running.crash").size(),0);
  QCOMPARE(QFileInfo(root+"/running.crash").permissions()&(QFile::ReadGroup|QFile::ReadOther),QFileDevice::Permissions{});
  RunMarker::end();
  QVERIFY(!QFileInfo::exists(root+"/running.crash"));
 }
};
int main(int argc,char** argv) {
 if(argc>=3&&std::strcmp(argv[1],"--crash-child")==0)return child(argc,argv);
 QCoreApplication app(argc,argv);
 CrashHandlerTest test;
 return QTest::qExec(&test,argc,argv);
}
#include "test_crash_handler.moc"

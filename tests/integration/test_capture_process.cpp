#include "platform/x11/CaptureProcessController.h"
#include "platform/x11/CaptureArtifactLease.h"
#include "fixtures/Waits.h"
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QTemporaryDir>
#include <memory>
#include <sys/stat.h>

QJsonObject snapshot(){return {{"schemaVersion",1},{"action","desktop"},{"window","0"},{"windowRect",QJsonArray{}},{"area",QJsonArray{}},{"selection",QJsonArray{}},{"selectionLayout",QJsonArray{}},{"layout",QJsonObject{{"outputs",QJsonArray{QJsonObject{{"identity","monitor"},{"native",QJsonArray{0,0,640,480}},{"rotation",1}}}},{"configuration","1"},{"root",QJsonArray{0,0,640,480}},{"scale",QString(64,'a')}}}};}
class CaptureProcessTests final:public QObject {
 Q_OBJECT
private slots:
 void successfulCallbackCanDestroyController(){
  auto controller=std::make_unique<putgd::CaptureProcessController>(PUTGD_CAPTURE_FIXTURE);
  int count=0;
  controller->start(snapshot(),{},[&](putgd::PayloadResult result){
   QVERIFY(!result.error);
   QCOMPARE(result.payload.image.size(),QSize(3,2));
   ++count;
   controller.reset();
  });
  PUTGD_TRY_COMPARE(count,1);
  QVERIFY(!controller);
  putgd::test::settle(30);
  PUTGD_TRY_COMPARE(count,1);
 }
 void artifactCleanupPreservesReplacementFile(){
  QTemporaryDir directory("/tmp/putgd-capture-XXXXXX");QVERIFY(directory.isValid());const auto path=directory.filePath("result.png");
  QFile original(path);QVERIFY(original.open(QIODevice::ReadWrite));QVERIFY(original.setPermissions(QFile::ReadOwner|QFile::WriteOwner));struct stat st{};QVERIFY(!::lstat(QFile::encodeName(path).constData(),&st));
  putgd::CaptureArtifactLease artifact;QVERIFY(artifact.acquire(path,QString::number(qulonglong(st.st_dev)),QString::number(qulonglong(st.st_ino))));
  QVERIFY(QFile::remove(path));QFile replacement(path);QVERIFY(replacement.open(QIODevice::WriteOnly));QVERIFY(replacement.setPermissions(QFile::ReadOwner|QFile::WriteOwner));QCOMPARE(replacement.write("replacement"),qint64(11));replacement.close();
  artifact.cleanup();QVERIFY(QFile::exists(path));QVERIFY(replacement.open(QIODevice::ReadOnly));QCOMPARE(replacement.readAll(),QByteArray("replacement"));
 }
 void artifactCleanupPreservesReplacementDirectory(){
  QTemporaryDir directory("/tmp/putgd-capture-XXXXXX");QVERIFY(directory.isValid());const auto oldPath=directory.path();const auto moved=oldPath+"-moved";const auto path=directory.filePath("result.png");
  QFile file(path);QVERIFY(file.open(QIODevice::WriteOnly));QVERIFY(file.setPermissions(QFile::ReadOwner|QFile::WriteOwner));file.close();struct stat st{};QVERIFY(!::lstat(QFile::encodeName(path).constData(),&st));
  putgd::CaptureArtifactLease artifact;QVERIFY(artifact.acquire(path,QString::number(qulonglong(st.st_dev)),QString::number(qulonglong(st.st_ino))));
  QVERIFY(QDir().rename(oldPath,moved));QVERIFY(QDir().mkdir(oldPath));QVERIFY(QFile::setPermissions(oldPath,QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
  artifact.cleanup();QVERIFY(QDir(oldPath).exists());QVERIFY(QFile::exists(moved+"/result.png"));QVERIFY(QDir(moved).removeRecursively());
 }
};
QTEST_GUILESS_MAIN(CaptureProcessTests)
#include "test_capture_process.moc"

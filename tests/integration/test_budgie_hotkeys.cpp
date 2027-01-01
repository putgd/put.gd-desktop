// Budgie hotkeys while Settings waits for a chord. The gsettings stand-in also writes labwc rc.xml.
#include "platform/budgie/LabwcBridgeBackend.h"
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>
#include <memory>
#include "fixtures/Waits.h"

using namespace putgd;
class BudgieHotkeysTest:public QObject {
 Q_OBJECT
 std::unique_ptr<QTemporaryDir> dir_;QString rcPath_;const QByteArray path_=qgetenv("PATH");
 static QString shown(const LabwcBridgeBackend& backend,const QString& action){const auto entry=backend.status()[action].toObject();return entry["state"].toString()+' '+entry["actual"].toArray().first().toString();}
 // While a field waits, no key of put.gd's may be left in rc.xml, or it wouldn't reach the field.
 bool noKeyLeft()const{for(const auto& keybind:LabwcBridgeBackend::readKeybinds(rcPath_))if(keybind.key!="undefined")return false;return true;}
private slots:
 void init(){
  dir_=std::make_unique<QTemporaryDir>();QVERIFY(dir_->isValid());
  QVERIFY(QDir().mkpath(dir_->filePath("budgie-desktop/labwc"))&&QDir().mkpath(dir_->filePath("bin")));
  QVERIFY(QFile::copy(PUTGD_BUDGIE_GSETTINGS,dir_->filePath("bin/gsettings")));
  QVERIFY(QFile::setPermissions(dir_->filePath("bin/gsettings"),QFileDevice::ReadOwner|QFileDevice::WriteOwner|QFileDevice::ExeOwner));
  rcPath_=dir_->filePath("budgie-desktop/labwc/rc.xml");
  QFile rc(rcPath_);QVERIFY(rc.open(QIODevice::WriteOnly));rc.write("<labwc_config/>");
  qputenv("PATH",dir_->filePath("bin").toUtf8()+':'+path_);
  qputenv("FAKE_GSETTINGS_STORE",dir_->filePath("store").toUtf8());qputenv("FAKE_RC",rcPath_.toUtf8());
 }
 void cleanup(){qputenv("PATH",path_);qunsetenv("FAKE_GSETTINGS_DELAY");}
 // Someone who sets one hotkey after the other clicks the next field while the last one is still being written.
 void aFieldClickedWhileHotkeysAreWrittenLosesNone(){
  qputenv("FAKE_GSETTINGS_DELAY","0.05");
  LabwcBridgeBackend backend(nullptr,dir_->path());
  backend.bind({{"region","Ctrl+Alt+Shift+F2"},{"window","Ctrl+Alt+Shift+F3"}});
  // The first key is written; the second one and the list of both, which brings them into rc.xml, are still to come.
  const auto firstWritten=[&]{QFile store(dir_->filePath("store"));return store.open(QIODevice::ReadOnly)&&store.readAll().contains("F2");};
  PUTGD_TRY_VERIFY(firstWritten());
  backend.setPaused(true,{});
  PUTGD_TRY_VERIFY(!backend.busy());
  QVERIFY(noKeyLeft());
  backend.setPaused(false,{});
  PUTGD_TRY_COMPARE(shown(backend,"region"),QString("bound Ctrl+Alt+Shift+F2"));
  PUTGD_TRY_COMPARE(shown(backend,"window"),QString("bound Ctrl+Alt+Shift+F3"));
 }
};
QTEST_GUILESS_MAIN(BudgieHotkeysTest)
#include "test_budgie_hotkeys.moc"

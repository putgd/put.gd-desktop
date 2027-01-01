#include "app/UpdateService.h"
#include "core/AppImageInstall.h"
#include "core/Log.h"
#include "core/SystemUpdates.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include "fixtures/Waits.h"
using namespace putgd;
// Records its arguments, prints the canned reply and exits with the canned code.
constexpr auto fakeScript=R"sh(printf '%s\n' "$*" >> "$0.calls"; cat "$0.out"; exit "$(cat "$0.code")")sh";
// AppImage install confirmation, channel switches and saved update state.
class UpdateServiceTest:public QObject {
 Q_OBJECT
 QTemporaryDir dir;
 QByteArray oldSystemRoot;
 bool hadSystemRoot=false;
 QDateTime now=QDateTime::fromString("2026-10-20T12:00:00Z",Qt::ISODate);
 static update::Build build(const QString& version,const QString& target="appimage"){
  return update::build(QJsonObject{{"version",version},{"gitCommit","528fe444b0cb0123456789abcdef0123456789ab"},{"dirty",false},{"sourceProvenance","git"}},target,true);
 }
 QString fake() const {return dir.filePath("fake");}
 // The child's reply line, exit code and the arguments of every call.
 void answer(const QJsonObject& reply,int code=0){
  QFile out(fake()+".out");QVERIFY(out.open(QIODevice::WriteOnly));out.write(QJsonDocument(reply).toJson(QJsonDocument::Compact)+"\n");out.close();
  QFile exit(fake()+".code");QVERIFY(exit.open(QIODevice::WriteOnly));exit.write(QByteArray::number(code));
 }
 // Several reply lines: the install child's progress events, then its result.
 void answerLines(const QList<QJsonObject>& lines,int code=0){
  QFile out(fake()+".out");QVERIFY(out.open(QIODevice::WriteOnly));for(const auto& line:lines)out.write(QJsonDocument(line).toJson(QJsonDocument::Compact)+"\n");out.close();
  QFile exit(fake()+".code");QVERIFY(exit.open(QIODevice::WriteOnly));exit.write(QByteArray::number(code));
 }
 QStringList calls() const {QFile file(fake()+".calls");if(!file.open(QIODevice::ReadOnly))return {};return QString::fromUtf8(file.readAll()).split('\n',Qt::SkipEmptyParts);}
 static QJsonObject available(const QString& channel,const QString& latest){
  return {{"schemaVersion",1},{"ok",true},{"error",QJsonObject{}},{"result",QJsonObject{{"channel",channel},{"current","0.1.0"},{"latest",latest},{"updateAvailable",true},
   {"notesUrl","https://github.com/patrick-hudson/put.gd-desktop/releases/tag/v"+latest},{"downloadUrl","https://app.put.gd/dl/"+channel+"/appimage"},{"checkedAt","2026-10-20T12:00:00Z"}}}};
 }
 // Startup delay 0 so a scheduled check runs at once; no jitter.
 std::unique_ptr<UpdateService> service(SettingsService& settings,const update::Build& b){
  auto result=std::make_unique<UpdateService>(settings,dir.path(),"/bin/sh");
  result->setProgram("/bin/sh",{"-c",fakeScript,fake()});
  result->setBuild(b);result->setClock([this]{return now;});
  result->setRandom([](qint64,qint64){return qint64(0);});
  return result;
 }
 void configure(SettingsService& settings,const QJsonObject& updates={},bool notifications=true){
  auto document=Settings::defaults();auto preferences=document["preferences"].toObject();
  preferences["notifications"]=notifications;if(!updates.isEmpty())preferences["updates"]=updates;document["preferences"]=preferences;
  QVERIFY(settings.save(document,settings.revision()));
 }
 // #344: what the last check of the other channel found decides the switch.
 static QJsonObject found(const QString& channel,const QString& current,const QJsonValue& latest,bool newer){
  return {{"schemaVersion",1},{"ok",true},{"error",QJsonObject{}},{"result",QJsonObject{{"channel",channel},{"current",current},{"latest",latest},{"updateAvailable",newer},
   {"tag",latest.isString()?QJsonValue("v"+latest.toString()):QJsonValue()},{"asset",QJsonValue()}}}};
 }
private slots:
 void init(){
  QVERIFY(dir.isValid());for(const auto& name:QDir(dir.path()).entryList(QDir::Files))QFile::remove(dir.filePath(name));
  QDir(dir.path()+"/system").removeRecursively();
  hadSystemRoot=qEnvironmentVariableIsSet("PUTGD_UPDATE_SYSTEM_ROOT");oldSystemRoot=qgetenv("PUTGD_UPDATE_SYSTEM_ROOT");
  qputenv("PUTGD_UPDATE_SYSTEM_ROOT",(dir.path()+"/system").toUtf8());
 }
 void cleanup(){if(hadSystemRoot)qputenv("PUTGD_UPDATE_SYSTEM_ROOT",oldSystemRoot);else qunsetenv("PUTGD_UPDATE_SYSTEM_ROOT");}
 void restartScriptClosesHighDescriptorsAndWaitsForResident(){
  QFile directory;
  QVERIFY(directory.open(::open(QFile::encodeName(dir.path()).constData(),O_RDONLY|O_DIRECTORY),QIODevice::ReadOnly,QFileDevice::AutoCloseHandle));
  QFile high;
  QVERIFY(high.open(::fcntl(directory.handle(),F_DUPFD,1023),QIODevice::ReadOnly,QFileDevice::AutoCloseHandle));
  const auto image=dir.filePath("new image ' quoted.AppImage"),receipt=image+".fds";
  QFile target(image);QVERIFY(target.open(QIODevice::WriteOnly));
  target.write("#!/bin/bash\nfor f in /proc/self/fd/*; do readlink \"$f\"; done > \"$0.fds\"\ntrue\n");target.close();
  QVERIFY(target.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
  QProcess resident;resident.start("/bin/sleep",{"30"});QVERIFY(resident.waitForStarted());
  QProcess restart;
  // Deliberately bypass host::startDetached: test the script's independent
  // defense and prove that a high descriptor really reached the shell.
  restart.start("/bin/bash",{"-c",QStringLiteral("[ -e /proc/self/fd/\"$3\" ] || exit 45; ")+UpdateService::restartScript(),
   "putgd-restart",QString::number(resident.processId()),image,QString::number(high.handle())});
  QVERIFY(restart.waitForStarted());
  PUTGD_VERIFY_STEADY(!QFile::exists(receipt),300);QCOMPARE(restart.state(),QProcess::Running);
  resident.kill();QVERIFY(resident.waitForFinished());
  QVERIFY(restart.waitForFinished(5000));QCOMPARE(restart.exitStatus(),QProcess::NormalExit);QCOMPARE(restart.exitCode(),0);
  QFile recorded(receipt);QVERIFY(recorded.open(QIODevice::ReadOnly));
  QVERIFY(!recorded.readAll().split('\n').contains(dir.path().toUtf8()));
  QVERIFY(::fcntl(high.handle(),F_GETFD)>=0);
 }
 // The in-app AppImage update (#293 phase 3): only with confirm, never while
 // busy, progress from the child, then a restart into the new version.
 void installNeedsConfirmAndReportsTheChildsProgress(){
  SettingsService settings(dir.filePath("config.json"));configure(settings);
  auto updates=service(settings,build("0.1.0"));const auto image=dir.filePath("putgd.AppImage");updates->setImage(image);updates->start();
  QCOMPARE(updates->status()["install"].toObject()["available"].toBool(),true);
  Error error;updates->install({},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("update_confirm_required"));
  error={};updates->install({{"confirm",false}},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("update_confirm_required"));
  error={};updates->install({{"confirm",true},{"method","torrent"}},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("invalid_request"));
  error={};updates->install({{"confirm",true},{"image","/tmp/other"}},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("invalid_request"));
  updates->setBusy([](UpdateService::BusyAction action){return action==UpdateService::BusyAction::Restart?QString("Restart busy"):QString("Install busy");});
  error={};updates->install({{"confirm",true}},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("update_install_busy"));
  QVERIFY(calls().isEmpty());
  updates->setBusy({});
  answerLines({{{"event","progress"},{"phase","download"},{"method","release"},{"bytes",40},{"total",100}},
   {{"schemaVersion",1},{"ok",true},{"error",QJsonObject{}},{"result",QJsonObject{{"installed",true},{"version","0.1.1"},{"method","download"}}}}});
  bool replied=false;QJsonObject status;updates->install({{"confirm",true}},[&](Error e,QJsonObject r){QVERIFY(!e);status=r;replied=true;});
  QVERIFY(replied);QCOMPARE(status["install"].toObject()["state"].toString(),QString("running"));QCOMPARE(status["install"].toObject()["running"].toBool(),true);
  // A second request while it runs is refused.
  error={};updates->install({{"confirm",true}},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("update_install_busy"));
  // What the child records on success.
  QVERIFY(appimage::writeState(dir.path(),{{"installed",QJsonObject{{"image",image},{"version","0.1.1"},{"method","download"}}},{"backup",QJsonObject{{"path",dir.filePath(".putgd-update-backup-0.1.0.AppImage")}}}}));
  PUTGD_TRY_COMPARE(updates->status()["install"].toObject()["state"].toString(),QString("installed"));
  // (The daily check that started with the service runs too.)
  QVERIFY(calls().contains("--install-update stable --method auto --state "+dir.path()));
  const auto install=updates->status()["install"].toObject();
  QCOMPARE(install["bytes"].toInteger(),40);QCOMPARE(install["method"].toString(),QString("release"));QCOMPARE(install["result"].toObject()["version"].toString(),QString("0.1.1"));
  QCOMPARE(install["restartRequired"].toBool(),true);QCOMPARE(install["backup"].toString(),dir.filePath(".putgd-update-backup-0.1.0.AppImage"));
  // Installed and waiting: no second install, and a restart starts the image from the host, then quits.
  error={};updates->install({{"confirm",true}},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("update_restart_required"));
  qint64 pid=0;QString started;bool quit=false;
  updates->setRestarter([&](qint64 p,const QString& i){pid=p;started=i;return true;});updates->setQuit([&]{quit=true;});
  updates->setBusy([](UpdateService::BusyAction action){return action==UpdateService::BusyAction::Restart?QString("Restart busy"):QString("Install busy");});
  error={};updates->restart({{"confirm",true}},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("update_install_busy"));QVERIFY(!quit);
  updates->setBusy({});
  error={};updates->restart({},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("update_confirm_required"));QVERIFY(!quit);
  QJsonObject restarting;updates->restart({{"confirm",true}},[&](Error e,QJsonObject r){QVERIFY(!e);restarting=r;});
  QCOMPARE(restarting["version"].toString(),QString("0.1.1"));QCOMPARE(pid,QCoreApplication::applicationPid());QCOMPARE(started,image);
  PUTGD_TRY_VERIFY(quit);
 }
 void aFailedInstallKeepsItsReasonAndNothingWaits(){
  SettingsService settings(dir.filePath("config.json"));configure(settings);
  auto updates=service(settings,build("0.1.0"));updates->setImage(dir.filePath("putgd.AppImage"));updates->start();
  answerLines({{{"schemaVersion",1},{"ok",false},{"result",QJsonObject{}},{"error",QJsonObject{{"code","update_verification_failed"},{"message","The download doesn't match the release's SHA256SUMS. Your current AppImage wasn't changed."},{"details",QJsonObject{{"check","sha256"}}}}}}},1);
  updates->install({{"confirm",true},{"method","download"}},[](Error,QJsonObject){});
  PUTGD_TRY_COMPARE(updates->status()["install"].toObject()["state"].toString(),QString("failed"));
  const auto install=updates->status()["install"].toObject();
  QCOMPARE(install["error"].toObject()["code"].toString(),QString("update_verification_failed"));QCOMPARE(install["restartRequired"].toBool(),false);
  Error error;updates->restart({{"confirm",true}},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("update_restart_unavailable"));
  // A child that dies without a result is a failure too, and its staging
  // folder (a partly assembled image) goes with it.
  const auto staging=dir.filePath(".putgd-update-Ab12Cd");QVERIFY(QDir().mkpath(staging));
  {QFile part(staging+"/putgd.AppImage");QVERIFY(part.open(QIODevice::WriteOnly));part.write("partial");}
  QVERIFY(appimage::writeState(dir.path(),{{"staging",staging}}));
  answerLines({},9);updates->install({{"confirm",true}},[](Error,QJsonObject){});
  PUTGD_TRY_COMPARE(updates->status()["install"].toObject()["error"].toObject()["code"].toString(),QString("update_install_failed"));
  QVERIFY(!QFileInfo::exists(staging));QVERIFY(appimage::readState(dir.path())["staging"].isNull());
 }
 void onlyAnAppImageOnItsOwnChannelInstalls(){
  SettingsService settings(dir.filePath("config.json"));configure(settings);
  auto deb=service(settings,build("0.1.0","debian13"));deb->setImage({});deb->start();
  QCOMPARE(deb->status()["install"].toObject()["reason"].toString(),QString("not_appimage"));
  Error error;deb->install({{"confirm",true}},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("update_install_unavailable"));
  auto unpacked=service(settings,build("0.1.0"));unpacked->setImage({});unpacked->start();
  QCOMPARE(unpacked->status()["install"].toObject()["reason"].toString(),QString("not_running_from_appimage"));
  // A stable image watching nightly switches (#344), but only to a release a check found.
  configure(settings,{{"channel","nightly"}});
  auto other=service(settings,build("0.1.0"));other->setImage(dir.filePath("putgd.AppImage"));other->start();
  QCOMPARE(other->status()["install"].toObject()["reason"].toString(),QString("not_checked"));QCOMPARE(other->status()["install"].toObject()["kind"].toString(),QString("switch"));
  error={};other->install({{"confirm",true},{"channel","nightly"}},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("update_install_unavailable"));QCOMPARE(error.details["reason"].toString(),QString("not_checked"));
  QVERIFY(calls().isEmpty());
 }
 void theFirstStartOfTheNewVersionRemovesTheBackup(){
  SettingsService settings(dir.filePath("config.json"));configure(settings);
  const auto image=dir.filePath("putgd.AppImage"),backup=dir.filePath(".putgd-update-backup-0.1.0.AppImage");
  {QFile file(backup);QVERIFY(file.open(QIODevice::WriteOnly));file.write("old image");}
  struct stat kept{};QCOMPARE(::stat(QFile::encodeName(backup).constData(),&kept),0);
  QVERIFY(appimage::writeState(dir.path(),{{"installed",QJsonObject{{"image",image},{"version","0.1.1"}}},
   {"backup",QJsonObject{{"path",backup},{"device",QString::number(quint64(kept.st_dev))},{"inode",QString::number(quint64(kept.st_ino))},{"size",qint64(kept.st_size)},{"mtime",qint64(kept.st_mtim.tv_sec)}}}}));
  // Still the old version: kept, and a restart is due.
  auto old=service(settings,build("0.1.0"));old->setImage(image);old->start();
  QVERIFY(QFileInfo::exists(backup));QCOMPARE(old->status()["install"].toObject()["restartRequired"].toBool(),true);
  auto updated=service(settings,build("0.1.1"));updated->setImage(image);updated->start();
  QVERIFY(!QFileInfo::exists(backup));
  const auto install=updated->status()["install"].toObject();
  QCOMPARE(install["restartRequired"].toBool(),false);QVERIFY(install["backup"].isNull());QCOMPARE(install["installed"].toObject()["backupRemoved"].toBool(),true);
 }
 // #412: the backup moved back over an update that didn't start ends the
 // wait for a restart, so Settings offers the update again.
 void aBackupMovedBackEndsTheWaitForARestart(){
  SettingsService settings(dir.filePath("config.json"));configure(settings);
  const auto image=dir.filePath("putgd.AppImage"),backup=dir.filePath(".putgd-update-backup-0.1.0.AppImage");
  {QFile file(image);QVERIFY(file.open(QIODevice::WriteOnly));file.write("new image");}
  {QFile file(backup);QVERIFY(file.open(QIODevice::WriteOnly));file.write("old image");}
  struct stat kept{};QCOMPARE(::stat(QFile::encodeName(backup).constData(),&kept),0);
  QVERIFY(appimage::writeState(dir.path(),{{"installed",QJsonObject{{"image",image},{"version","0.1.1"},{"previousVersion","0.1.0"}}},
   {"backup",QJsonObject{{"path",backup},{"device",QString::number(quint64(kept.st_dev))},{"inode",QString::number(quint64(kept.st_ino))},{"size",qint64(kept.st_size)},{"mtime",qint64(kept.st_mtim.tv_sec)}}}}));
  auto waiting=service(settings,build("0.1.0"));waiting->setImage(image);waiting->start();
  QCOMPARE(waiting->status()["install"].toObject()["restartRequired"].toBool(),true);
  Error error;waiting->install({{"confirm",true}},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("update_restart_required"));
  QCOMPARE(::rename(QFile::encodeName(backup).constData(),QFile::encodeName(image).constData()),0);
  auto restored=service(settings,build("0.1.0"));restored->setImage(image);restored->start();
  const auto install=restored->status()["install"].toObject();
  QCOMPARE(install["restartRequired"].toBool(),false);QVERIFY(install["backup"].isNull());QVERIFY(install["installed"].isNull()||install["installed"].toObject().isEmpty());
  QCOMPARE(install["available"].toBool(),true);QCOMPARE(appimage::readState(dir.path())["restored"].toObject()["version"].toString(),QString("0.1.1"));
 }
 void aSwitchNamesItsChannelAndAnOlderOneMustBeAllowed(){
  SettingsService settings(dir.filePath("config.json"));configure(settings,{{"channel","nightly"}});
  // Stable 0.1.1 watching nightly, whose newest is still 0.1.1-nightly.900: older.
  answer(found("nightly","0.1.1","0.1.1-nightly.900",false));
  auto updates=service(settings,build("0.1.1"));const auto image=dir.filePath("putgd.AppImage");updates->setImage(image);
  QSignalSpy replaced(updates.get(),&UpdateService::imageReplaced);updates->start();
  PUTGD_TRY_COMPARE(calls().size(),1);PUTGD_TRY_VERIFY(!updates->status()["checking"].toBool());
  auto install=updates->status()["install"].toObject();
  QCOMPARE(install["kind"].toString(),QString("switch"));QCOMPARE(install["available"].toBool(),true);
  const auto offer=install["switch"].toObject();
  QCOMPARE(offer["from"].toString(),QString("stable"));QCOMPARE(offer["to"].toString(),QString("nightly"));QCOMPARE(offer["version"].toString(),QString("0.1.1-nightly.900"));
  QCOMPARE(offer["tag"].toString(),QString("v0.1.1-nightly.900"));QCOMPARE(offer["older"].toBool(),true);
  // Confirm alone is not enough: the switch must name where it goes, and allow the older version.
  Error error;updates->install({{"confirm",true}},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("update_switch_confirm_required"));
  error={};updates->install({{"confirm",true},{"channel","stable"}},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("update_switch_confirm_required"));
  error={};updates->install({{"confirm",true},{"channel","nightly"}},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("update_switch_older"));
  error={};updates->install({{"confirm",true},{"channel","nightly"},{"allowOlder","yes"}},[&](Error e,QJsonObject){error=e;});QCOMPARE(error.code,QString("invalid_request"));
  QCOMPARE(calls().size(),1);
  answerLines({{{"schemaVersion",1},{"ok",true},{"error",QJsonObject{}},{"result",QJsonObject{{"installed",true},{"version","0.1.1-nightly.900"},{"channel","nightly"},{"previousChannel","stable"},{"switched",true},{"method","zsync"}}}}});
  // #2803: the older version may save its defaults over these settings, so a copy comes first.
  const auto copies=[&]{return QDir(dir.path()).entryInfoList({"config.before-older-version-*.json"},QDir::Files);};
  const auto contents=[](const QString& path){QFile f(path);return f.open(QIODevice::ReadOnly)?f.readAll():QByteArray();};
  const auto before=contents(settings.path());QVERIFY(!before.isEmpty()&&copies().isEmpty());
  // No copy, no switch: the configuration can't be locked or copied without its folder.
  QVERIFY(QFile::setPermissions(dir.path(),QFile::ReadOwner|QFile::ExeOwner));
  error={};updates->install({{"confirm",true},{"channel","nightly"},{"allowOlder",true}},[&](Error e,QJsonObject){error=e;});
  QVERIFY(QFile::setPermissions(dir.path(),QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
  if(geteuid()!=0){QCOMPARE(error.code,QString("config_copy_failed"));QCOMPARE(calls().size(),1);QVERIFY(copies().isEmpty());QVERIFY(!updates->status()["install"].toObject()["running"].toBool());}
  bool replied=false;updates->install({{"confirm",true},{"channel","nightly"},{"allowOlder",true}},[&](Error e,QJsonObject){QVERIFY(!e);replied=true;});QVERIFY(replied);
  QVERIFY(appimage::writeState(dir.path(),{{"installed",QJsonObject{{"image",image},{"version","0.1.1-nightly.900"},{"channel","nightly"},{"previousChannel","stable"},{"method","zsync"}}}}));
  PUTGD_TRY_COMPARE(updates->status()["install"].toObject()["state"].toString(),QString("installed"));
  QCOMPARE(calls().last(),"--install-update nightly --method auto --state "+dir.path()+" --switch --allow-older");
  QCOMPARE(copies().size(),1);QCOMPARE(contents(copies().first().filePath()),before);
  QVERIFY(!(QFile::permissions(copies().first().filePath())&(QFile::ReadGroup|QFile::WriteGroup|QFile::ReadOther|QFile::WriteOther)));
  QCOMPARE(settings.metadata()["olderVersionCopy"].toString(),copies().first().filePath());
  // The login script is written again from the new image, and the version switched to counts as seen.
  QCOMPARE(replaced.size(),1);QCOMPARE(updates->status()["install"].toObject()["restartRequired"].toBool(),true);
  const auto saved=QJsonDocument::fromJson([&]{QFile f(dir.filePath("update-check.json"));return f.open(QIODevice::ReadOnly)?f.readAll():QByteArray();}()).object();
  QCOMPARE(saved["notifiedVersions"].toObject()["nightly"].toString(),QString("0.1.1-nightly.900"));
 }
 // A state file from before #344 kept one version; it counts for its own channel.
 void theOldSingleNotifiedVersionCountsForItsChannel(){
  SettingsService settings(dir.filePath("config.json"));configure(settings);
  QFile state(dir.filePath("update-check.json"));QVERIFY(state.open(QIODevice::WriteOnly));
  state.write(QJsonDocument(QJsonObject{{"schemaVersion",1},{"attemptedAt",now.addDays(-2).toString(Qt::ISODate)},{"attemptedChannel","stable"},{"notifiedVersion","0.1.1"},
   {"result",QJsonObject{{"channel","stable"},{"current","0.1.0"},{"latest","0.1.1"},{"updateAvailable",true}}}}).toJson());state.close();
  answer(found("stable","0.1.0","0.1.1",true));
  auto updates=service(settings,build("0.1.0"));QSignalSpy announced(updates.get(),&UpdateService::updateAvailable);updates->start();
  PUTGD_TRY_COMPARE(calls().size(),1);PUTGD_TRY_VERIFY(!updates->status()["checking"].toBool());QCOMPARE(announced.size(),0);
 }
};
QTEST_GUILESS_MAIN(UpdateServiceTest)
#include "test_update_service.moc"

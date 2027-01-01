#include "PackageUpdate.h"
#include "LocalServer.h"
#include "client/SessionProtocol.h"
#include "core/BuildInfo.h"
#include "core/HostEnvironment.h"
#include "core/NativeUpgrade.h"
#include "core/NotificationServer.h"
#include "core/Update.h"
#include "putgd/strings/core.h"
#include "putgd/strings/resident.h"
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QFile>
#include <QJsonObject>
#include <QTimer>
#include <QUuid>
#include <cstdio>
#include <utility>

namespace putgd::packageUpdate {
namespace {
const QString service=QStringLiteral("org.freedesktop.Notifications"),objectPath=QStringLiteral("/org/freedesktop/Notifications");

class Notice final:public QObject {
 Q_OBJECT
public:
 explicit Notice(const LocalPeer& resident):resident_(resident) {}
 bool show() {
  auto bus=QDBusConnection::sessionBus();
  if(!bus.isConnected())return false;
  auto hints=notifications::noticeHints(false);
  hints.insert("desktop-entry",notifications::desktopEntry());
  // Cinnamon otherwise removes put.gd's notices at once while a put.gd window has focus.
  hints.insert("resident",true);
  auto call=QDBusMessage::createMethodCall(service,objectPath,service,"Notify");
  call.setArguments({QStringLiteral("put.gd"),uint(0),notifications::appIcon(),strings::resident::handover::updated(),
                     strings::resident::handover::updated_notice(),
                     QStringList{"default",strings::resident::handover::restart(),"restart",strings::resident::handover::restart()},hints,0});
  // Subscribed before Notify: a close that comes at once is delivered once the loop runs.
  bus.connect(service,objectPath,service,"NotificationClosed",this,SLOT(closed(uint,uint)));
  bus.connect(service,objectPath,service,"ActionInvoked",this,SLOT(invoked(uint,QString)));
  const auto reply=bus.call(call,QDBus::Block,5000);
  if(reply.type()!=QDBusMessage::ReplyMessage||reply.arguments().isEmpty())return false;
  id_=reply.arguments().first().toUInt();
  return id_!=0;
 }
 void close() {
  if(!id_)return;
  auto call=QDBusMessage::createMethodCall(service,objectPath,service,"CloseNotification");
  call.setArguments({std::exchange(id_,0U)});
  QDBusConnection::sessionBus().call(call,QDBus::Block,1000);
 }
public Q_SLOTS:
 void closed(uint id,uint reason) {
  if(!id_||id!=id_)return;
  id_=0;
  if(reason==2)setMark(resident_,Mark::Declined); // Dismissed by the person, not expired.
  QCoreApplication::quit();
 }
 void invoked(uint id,const QString& action) {
  if(!id_||id!=id_)return;
  // The button restarts. A click on the notice itself may be a stray one, so it asks first.
  if(action=="restart")restart();else nativeUpgrade::askToRestart();
  close();
  QCoreApplication::quit();
 }
private:
 uint id_=0;LocalPeer resident_;
};
QString markPath(const LocalPeer& resident,Mark mark) {
 return LocalServer::defaultSocketPath()+QStringLiteral(".%1-%2-%3").arg(mark==Mark::Shown?QStringLiteral("updated"):QStringLiteral("declined")).arg(resident.pid).arg(resident.start);
}
// The version the running put.gd reports; empty when it doesn't answer.
QString runningVersion(const LocalPeer& resident) {
 const auto path=LocalServer::defaultSocketPath(),id=QUuid::createUuid().toString(QUuid::WithoutBraces);
 const auto reply=exchangeLocalSession(path,SessionProtocol::encodeRequest(id,path,QStringLiteral("update.status"),{}),1000,SessionProtocol::maximumResponse,
  [&](const LocalPeer& peer){return peer.pid==resident.pid&&peer.start==resident.start;});
 Error error;QJsonObject result;
 if(!reply.errorCode.isEmpty()||!SessionProtocol::decodeReply(reply.response,id,error,result)||error)return {};
 return result["build"].toObject()["version"].toString();
}
}

bool marked(const LocalPeer& resident,Mark mark) {return QFile::exists(markPath(resident,mark));}
bool setMark(const LocalPeer& resident,Mark mark) {
 QFile file(markPath(resident,mark));
 return file.open(QIODevice::WriteOnly|QIODevice::NewOnly);
}
bool isDowngrade(const QString& running,const QString& installed) {
 const auto order=update::compareVersions(installed,running);
 return order&&*order<0;
}

LocalPeer replacedResident() {
 LocalPeer resident;
 // Refused at once: nothing is sent to it.
 activateLocalSession(LocalServer::defaultSocketPath(),{},[&](const LocalPeer& peer){resident=peer;return false;});
 return resident.start&&nativeUpgrade::replaced(resident.pid)?resident:LocalPeer{};
}

QList<QPair<QByteArray,QByteArray>> sessionEnvironment(const QByteArray& block) {
 // What systemd or the desktop gave that one start; a second process must not use it again.
 static const QList<QByteArray> own{"INVOCATION_ID","JOURNAL_STREAM","MANAGERPID","MANAGERPIDFDID","SYSTEMD_EXEC_PID",
  "NOTIFY_SOCKET","LISTEN_PID","LISTEN_FDS","LISTEN_FDNAMES","MEMORY_PRESSURE_WATCH","MEMORY_PRESSURE_WRITE",
  "XDG_ACTIVATION_TOKEN","DESKTOP_STARTUP_ID","DESKTOP_AUTOSTART_ID",restartChosen};
 QList<QPair<QByteArray,QByteArray>> result;
 for(const auto& entry:block.split('\0')) {
  const auto equals=entry.indexOf('=');
  if(equals>0&&!own.contains(entry.left(equals)))result.append({entry.left(equals),entry.mid(equals+1)});
 }
 return result;
}

void adoptEnvironment(qint64 pid) {
 QFile file(QStringLiteral("/proc/%1/environ").arg(pid));
 if(!file.open(QIODevice::ReadOnly))return;
 for(const auto& [name,value]:sessionEnvironment(file.readAll()))qputenv(name.constData(),value);
}

bool restart() {
 qputenv(restartChosen,"1");
 const bool started=host::startDetached("/usr/bin/putgd-launcher",{});
 qunsetenv(restartChosen);
 return started;
}

int runNotice(int argc,char** argv) {
 const auto resident=replacedResident();
 if(!resident.pid)return 0;
 adoptEnvironment(resident.pid);
 QCoreApplication app(argc,argv);
 if(isDowngrade(runningVersion(resident),QString::fromLatin1(buildVersion())))return 0;
 // The package's script and the running put.gd can both ask for it.
 if(marked(resident,Mark::Declined)||!setMark(resident,Mark::Shown))return 0;
 Notice notice(resident);
 if(!notice.show()) {
  QFile::remove(markPath(resident,Mark::Shown)); // Nobody saw it, so whoever notices next may try again.
  std::fprintf(stderr,"%s\n",qUtf8Printable(strings::resident::handover::updated_notice()));
  return 1;
 }
 QTimer gone;
 QObject::connect(&gone,&QTimer::timeout,&app,[&]{
  if(nativeUpgrade::replaced(resident.pid)&&processStartTime(resident.pid)==resident.start&&!marked(resident,Mark::Declined))return;
  notice.close();app.quit();
 });
 gone.start(2000);
 return app.exec();
}
}
#include "PackageUpdate.moc"

#include "PortalSettings.h"
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusPendingCallWatcher>
#include <QDBusServiceWatcher>
#include <QDBusVariant>
#include <utility>

namespace putgd {
namespace {
const auto service=QStringLiteral("org.freedesktop.portal.Desktop");
const auto path=QStringLiteral("/org/freedesktop/portal/desktop");
const auto settings=QStringLiteral("org.freedesktop.portal.Settings");
const QStringList& groups() {static const QStringList value{"org.freedesktop.appearance","org.gnome.desktop.interface"};return value;}
QVariant plain(QVariant value){while(value.canConvert<QDBusVariant>()&&value.metaType()==QMetaType::fromType<QDBusVariant>())value=value.value<QDBusVariant>().variant();return value;}
QDBusMessage readAll(){
 auto call=QDBusMessage::createMethodCall(service,path,settings,"ReadAll");
 call<<groups();
 return call;
}
}
PortalSettings::PortalSettings(bool forFirstWindow,QObject* parent):QObject(parent){
 auto bus=QDBusConnection::sessionBus();if(!bus.isConnected())return;
 // Receive QDBusMessage rather than QDBusVariant: Qt 6.4.2 rejects QDBusVariant
 // in a D-Bus signal slot signature and silently drops SettingChanged.
 bus.connect(service,path,settings,"SettingChanged",this,SLOT(settingChanged(QDBusMessage)));
 auto* owner=new QDBusServiceWatcher(service,bus,QDBusServiceWatcher::WatchForOwnerChange,this);
 connect(owner,&QDBusServiceWatcher::serviceOwnerChanged,this,[this](const QString&,const QString&,const QString& newOwner){
  if(pendingRead_)pendingRead_->deleteLater();
  pendingRead_=nullptr;
  // Keep the current colours through a portal restart.
  if(!newOwner.isEmpty())readAsync();
 });
 // Keep the first window's existing budget for painting in the right colours.
 // The background process can start listening for requests immediately.
 if(!forFirstWindow||!applySnapshot(bus.call(readAll(),QDBus::Block,300)))readAsync();
}
void PortalSettings::readAsync(){
 changedDuringRead_.clear();
 pendingRead_=new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(readAll()),this);
 connect(pendingRead_,&QDBusPendingCallWatcher::finished,this,[this](QDBusPendingCallWatcher* read){
  if(read!=pendingRead_)return;
  pendingRead_=nullptr;
  read->deleteLater();
  applySnapshot(read->reply());
 });
}
bool PortalSettings::applySnapshot(const QDBusMessage& reply){
 if(reply.type()!=QDBusMessage::ReplyMessage||reply.signature()!="a{sa{sv}}")return false;
 QHash<QString,QVariant> next;
 const auto argument=reply.arguments().first().value<QDBusArgument>();
 argument.beginMap();
 while(!argument.atEnd()){
  QString group;QVariantMap entries;argument.beginMapEntry();argument>>group>>entries;argument.endMapEntry();
  if(!groups().contains(group))continue;
  for(auto it=entries.cbegin();it!=entries.cend();++it)next.insert(group+'\n'+it.key(),plain(it.value()));
 }
 argument.endMap();
 // A live update received while the snapshot was in flight takes precedence.
 for(const auto& key:std::as_const(changedDuringRead_))next.insert(key,values_.value(key));
 if(next!=values_){values_.swap(next);emit changed();}
 return true;
}
void PortalSettings::settingChanged(const QDBusMessage& message){
 const auto args=message.arguments();if(args.size()<3)return;
 const auto group=args[0].toString(),key=args[1].toString();
 if(!groups().contains(group))return;
 const auto id=group+'\n'+key;
 if(pendingRead_)changedDuringRead_.insert(id);
 const auto value=plain(args[2]);
 if(values_.value(id)!=value){values_.insert(id,value);emit changed();}
}
}

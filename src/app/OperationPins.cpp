#include "core/PinGeometry.h"
#include "OperationService.h"
#include "core/Log.h"
#include "putgd/strings/core.h"
#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QProcess>
#include <QUuid>

namespace putgd {
namespace {
namespace label = strings::core::pins;
Error missingPin() {return {"pin_closed",label::missing(),{}};}
Error invalidPin() {return {"invalid_request",label::invalid(),{}};}
Error pinFailed() {return {"pin_failed",label::failed(),{}};}
QByteArray line(const QJsonObject& object) {return QJsonDocument(object).toJson(QJsonDocument::Compact)+'\n';}
}

// Each helper has its own lifetime and keyboard focus. Only compressed originals
// stay here for explicit clipboard copies. Never accept pixel data from the UI.
struct OperationService::Pin {
 QProcess* process=nullptr;
 QByteArray png;
 QJsonObject state;
 JsonReply pending;
 bool gnome=false,layer=false;
 quint64 change=0;
 QRect place;
 int reopened=0;
};

void OperationService::setPinHandler(const std::shared_ptr<EditorSession>& session) {
 session->setPinHandler([owner=QPointer<OperationService>(this)](QByteArray png,std::function<void(Error,QString)> done){
  QMetaObject::invokeMethod(QCoreApplication::instance(),[owner,png=std::move(png),done=std::move(done)]() mutable {
   if(!owner||owner->stopping_){done(pinFailed(),{});return;}
   owner->showPin(std::move(png),{},[done](Error e,QJsonObject result){done(e,result["id"].toString());});
  },Qt::QueuedConnection);
 });
}

void OperationService::showPin(QByteArray png,QRect rect,JsonReply reply) {
 if(stopping_||png.isEmpty()){reply(pinFailed(),{});return;}
 const auto adapter=source_.capabilities()["adapter"].toString();
 const auto backend=pinBackend(adapter);
 const bool layer=backend==PinBackend::LayerShell;
 const bool gnome=backend==PinBackend::Gnome;
 if(backend==PinBackend::Unsupported){
  reply({"pin_unsupported",label::unsupported(),{}},{});return;
 }
 qsizetype total=png.size();
 for(const auto& pin:std::as_const(screenPins_))total+=pin->png.size();
 if(screenPins_.size()>=12||total>128*1024*1024){reply({"pin_limit",label::limit(),{}},{});return;}
 auto pin=std::make_shared<Pin>();
 pin->gnome=gnome;pin->layer=layer;pin->png=std::move(png);pin->pending=std::move(reply);
 startPin(QUuid::createUuid().toString(QUuid::WithoutBraces),pin,rect);
}

void OperationService::startPin(const QString& id,const std::shared_ptr<Pin>& pin,QRect rect) {
 auto* process=new QProcess(this);
 pin->process=process;
 screenPins_.insert(id,pin);
 process->setStandardErrorFile(QProcess::nullDevice());
 connect(process,&QProcess::readyReadStandardOutput,this,[this,id]{readPin(id);});
 // A pin that a person closes ends without an error.
 connect(process,&QProcess::finished,this,[this,id](int code,QProcess::ExitStatus status){
  if(code==0&&status==QProcess::NormalExit)closePin(id);else reopenPin(id);
 });
 connect(process,&QProcess::errorOccurred,this,[this,id](QProcess::ProcessError error){if(error==QProcess::FailedToStart)closePin(id);});
 QTimer::singleShot(8000,process,[this,id,process]{if(auto p=screenPins_.value(id);p&&p->state.isEmpty()&&process->state()!=QProcess::NotRunning)closePin(id);});
 process->start(QCoreApplication::applicationDirPath()+"/putgd-ui",{"--pin"});
 process->write(line({{"id",id},{"bytes",double(pin->png.size())},{"layer",pin->layer},{"gnome",pin->gnome},{"appearance",editorAppearance_},
                      {"focusOnPress",source_.capabilities()["adapter"].toString()=="kde-wayland"},
                      {"x",rect.x()},{"y",rect.y()},{"width",rect.width()},{"height",rect.height()}}));
 process->write(pin->png);
}

// The desktop or a fault ended the pin. Its picture may be nowhere else, so it comes back at its place.
void OperationService::reopenPin(const QString& id) {
 const auto pin=screenPins_.value(id);
 if(!pin)return;
 if(!pin->state.isEmpty())
  pin->place={pin->state["x"].toInt(),pin->state["y"].toInt(),pin->state["width"].toInt(),pin->state["height"].toInt()};
 if(stopping_||pin->place.isEmpty()||pin->reopened>=5){closePin(id);return;}
 ++pin->reopened;
 logging::warning(logOperation(),"Pin ended by itself",{{"pinId",id},{"reopened",pin->reopened}});
 const int opacity=pin->state["opacity"].toInt(100);
 pin->state={};
 if(pin->pending)std::exchange(pin->pending,{})(pinFailed(),{});
 QTimer::singleShot(pin->reopened*300,pin->process,[this,id,pin,opacity]{
  if(screenPins_.value(id)!=pin)return;
  pin->process->disconnect(this);pin->process->deleteLater();
  startPin(id,pin,pin->place);
  if(opacity<100)pin->process->write(line({{"opacity",opacity}}));
 });
}

void OperationService::readPin(const QString& id) {
 const auto pin=screenPins_.value(id);
 if(!pin)return;
 auto* process=pin->process;
 while(screenPins_.contains(id)&&process->canReadLine()){
  const auto msg=QJsonDocument::fromJson(process->readLine(4096)).object();
  if(msg["event"]=="place"&&pin->gnome){
   auto request=msg;
   request["pid"]=double(process->processId());
   request["marker"]=strings::core::window::title(label::title());
   request["opening"]=pin->state.isEmpty();
   source_.placePin(request,[guard=QPointer<OperationService>(this),id](Error e,QJsonObject result){
    if(!guard)return;
    const auto p=guard->screenPins_.value(id);if(!p)return;
    if(e||!result["placed"].toBool()){
     auto done=std::exchange(p->pending,{});
     guard->closePin(id);
     if(done)done(e?e:pinFailed(),{});
     return;
    }
    p->process->write(line(result));
   });
   continue;
  }
  if(msg["event"]=="copy"){
   pinCommand("copy",{{"id",id}},[guard=QPointer<OperationService>(this),id](Error e,QJsonObject){
    if(!guard)return;
    if(auto p=guard->screenPins_.value(id))p->process->write(line({{"copied",!e}}));
   });
   continue;
  }
  if(msg["event"]!="state"||msg["width"].toInt()<=0||msg["height"].toInt()<=0){closePin(id);return;}
  const bool opening=pin->state.isEmpty();
  pin->state=msg;pin->state.remove("event");pin->state.remove("applied");pin->state["id"]=id;
  if((opening||msg["applied"].toBool())&&pin->pending)std::exchange(pin->pending,{})({},pin->state);
 }
 if(process->bytesAvailable()>4096)closePin(id);
}

void OperationService::closePin(const QString& id) {
 auto pin=screenPins_.take(id);if(!pin)return;
 auto* process=pin->process;
 process->disconnect(this);
 process->closeWriteChannel();
 if(process->state()==QProcess::NotRunning)process->deleteLater();
 else {
  connect(process,&QProcess::finished,process,&QObject::deleteLater);
  QTimer::singleShot(1000,process,[process]{if(process->state()!=QProcess::NotRunning)process->kill();});
 }
 if(pin->pending&&!stopping_)pin->pending(pinFailed(),{});
}

void OperationService::updatePinAppearance(){
 for(const auto& pin:std::as_const(screenPins_))
  pin->process->write(line({{"appearance",editorAppearance_}}));
}

void OperationService::closePins() {
 const auto ids=screenPins_.keys();
 for(const auto& id:ids)closePin(id);
}

void OperationService::pinCommand(const QString& command,const QJsonObject& params,JsonReply reply) {
 if(command=="list"&&params.isEmpty()){
  QJsonArray list;
  for(const auto& pin:std::as_const(screenPins_))if(!pin->state.isEmpty())list.append(pin->state);
  reply({},{{"pins",list}});return;
 }
 if(command=="closeAll"&&params.isEmpty()){
  const auto count=screenPins_.size();closePins();reply({},{{"closed",double(count)}});return;
 }
 const auto id=params["id"].toString();
 if(id.isEmpty()||(!QStringList{"copy","close","set"}.contains(command))||(command!="set"&&params.size()!=1)){
  reply(invalidPin(),{});return;
 }
 auto pin=screenPins_.value(id);
 if(!pin||pin->state.isEmpty()){reply(missingPin(),{});return;}
 if(command=="close"){closePin(id);reply({},{{"closed",true}});return;}
 if(command=="copy"){
  const auto ticket=invalidateCopyEligibility();
  CopyPayload payload;payload.kind="image";payload.encodedImage=pin->png;
  deliverCopy(payload,[reply](Error e){reply(e,{{"copied",!e}});},[this,ticket]{return ticket==invocation_;});
  return;
 }
 auto change=params;change.remove("id");
 const auto take=[&change](const QString& key,int min,int max){
  const auto v=change.take(key);
  return v.isUndefined()||(v.isDouble()&&v.toDouble()==v.toInt()&&v.toInt()>=min&&v.toInt()<=max);
 };
 if(change.isEmpty()||change.contains("x")!=change.contains("y")||!take("x",-100000,100000)||!take("y",-100000,100000)
    ||!take("zoom",10,800)||!take("opacity",10,100)||!change.isEmpty()){reply(invalidPin(),{});return;}
 if(pin->pending){reply({"pin_busy",label::updating(),{}},{});return;}
 pin->pending=std::move(reply);
 const auto changeId=++pin->change;
 QTimer::singleShot(5000,pin->process,[this,id,changeId]{
  if(auto p=screenPins_.value(id);p&&p->change==changeId&&p->pending)closePin(id);
 });
 pin->process->write(line(params));
}
}

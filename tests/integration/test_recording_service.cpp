#include "fixtures/U2Fixtures.h"
#include "app/ErrorLog.h"
#include "app/LocalServer.h"
#include "app/RecordingHelperBackend.h"
#include "app/ScrollHelperBackend.h"
#include "putgd/strings/resident.h"
#include "fixtures/FakeRecordingBackend.h"
#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSignalSpy>
#include <QThread>
#include <atomic>
#include <chrono>
#include <optional>
#include <signal.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include "fixtures/FileSizeLimit.h"
#include "fixtures/Waits.h"
using namespace putgd;using namespace putgd::test;

namespace {
struct Call {Error error;QJsonObject result;bool done=false;};
Call call(LocalServer& server,const QString& method,const QJsonObject& params){
 Call outcome;server.dispatch({{"schemaVersion",1},{"requestId",method},{"session",server.socketPath()},{"method",method},{"params",params}},[&](Error e,QJsonObject r){outcome={e,r,true};});
 (void)putgd::test::waitFor([&]{return outcome.done;});
 return outcome;
}
QJsonObject region(){return {{"kind","region"},{"rect",QJsonArray{100,100,1280,720}}};}
struct Harness {
 QTemporaryDir dir;ProviderRegistry registry;std::shared_ptr<OpaqueProvider> provider=std::make_shared<OpaqueProvider>();SettingsService settings;Source source;std::unique_ptr<OperationService> operations;std::unique_ptr<HistoryService> history;std::unique_ptr<LocalServer> server;FakeRecordingBackend* backend=nullptr;
 explicit Harness(bool local=true):settings(dir.filePath("config.json"),[this](auto id,auto value){return registry.validate(id,value);}){
  registry.add("opaque",provider);
  auto doc=configuration(dir.path(),local);if(!local){auto archive=doc["archive"].toObject();archive["keepUploads"]=true;doc["archive"]=archive;}
  if(!settings.save(doc,{}))qFatal("configuration rejected");
  open();
 }
 void open(){operations=std::make_unique<OperationService>(dir.filePath("data"),settings,registry,source);auto fake=std::make_unique<FakeRecordingBackend>();backend=fake.get();operations->setRecordingBackend(std::move(fake));history=std::make_unique<HistoryService>(*operations);server=std::make_unique<LocalServer>(settings,*operations,*history);}
 Call rec(const QString& command,const QJsonObject& params={}){return call(*server,"recording."+command,params);}
 QString state(const QString& id){return rec("inspect",{{"id",id}}).result["state"].toString();}
 QString prepareReady(const QJsonObject& extra={}){
  QJsonObject params{{"target",region()},{"format","mp4"}};for(auto it=extra.begin();it!=extra.end();++it)params[it.key()]=it.value();
  const auto prepared=rec("prepare",params);if(prepared.error)return {};
  const auto id=prepared.result["recordingId"].toString();
  (void)putgd::test::waitFor([&]{return rec("inspect",{{"id",id}}).result["state"]=="ready";},3000);
  return id;
 }
};
}

// Recordings upload to the test destination, with its Encrypted links setting and label as given.
void uploadRecordings(Harness& h,const QJsonObject& encrypt,const QString& label={}){
 auto doc=h.settings.snapshot().document;auto actions=doc["actions"].toObject();auto route=actions["region"].toObject();route["shortcut"]="";actions["record"]=route;doc["actions"]=actions;
 auto profiles=doc["profiles"].toArray();auto profile=profiles[0].toObject();if(!encrypt.isEmpty())profile["encrypt"]=encrypt;if(!label.isEmpty())profile["label"]=label;profiles[0]=profile;doc["profiles"]=profiles;
 if(!h.settings.save(doc,h.settings.revision()))qFatal("configuration rejected");
}
// The test destination can encrypt and passed its check, with this build's putgd-cli doing it.
void encryptable(Harness& h){
 h.provider->encryptable=true;h.operations->setEncryptHelperForTesting(QStringLiteral(PUTGD_CLI_PATH));
 h.operations->setEncryptHooks([](const QString&,const QJsonObject&){return QJsonObject{{"state","passed"}};},[](const QString&,const QJsonObject&){return QString();});
}
// A recording stopped and in review at revision 1.
QString reviewing(Harness& h){
 const auto id=h.prepareReady();if(id.isEmpty()||h.rec("start",{{"id",id}}).error)return {};
 return h.rec("stop",{{"id",id}}).result["state"]=="reviewing"?id:QString();
}
// The recording's operation once its upload has finished (recording.upload answers when the export starts).
// False when it hasn't finished in time; callers QVERIFY it.
bool settled(Harness& h,const QString& id,Operation& op){
 HistoryStore journal(h.operations->databasePath());
 const bool done=putgd::test::waitFor([&]{const auto now=journal.operation(id);return QStringList{"completed","partial","failed","cancelled"}.contains(now.stateName())&&!now.items.isEmpty()&&h.operations->diagnostics()["activeOperations"].toInt()==0;},20000);
 op=journal.operation(id);return done;
}
// The window's own Upload or Try again, as its buttons send them: no encrypt of their own.
void windowUpload(Harness& h,const QString& id,const char* event="uploadRequested"){h.backend->sink({{"id",id},{"event",event},{"revision",1}});}
// The window's Upload was refused before any export: the window is raised with the reason
// (containing `reason`), and offers no Try again, since there is no failed export to retry.
bool refusedBeforeExport(Harness& h,const QString& id,const QString& reason){
 if(!putgd::test::waitFor([&]{return h.backend->log.contains("raise");}))return false;
 const auto raised=h.backend->lastControlParams;
 return raised["error"].toString().contains(reason)&&!raised["retry"].toBool(true)&&h.backend->exports==0&&h.provider->uploads.load()==0&&h.state(id)=="reviewing";
}
// No review command set the window's Encrypt toggle.
bool noToggleCommands(const Harness& h){for(const auto& call:h.backend->reviewCalls)if(call["action"]=="encrypt")return false;return true;}
class RecordingServiceContract:public QObject {
 Q_OBJECT
private slots:
 // #4589: a capture that failed keeps its clip, and the review, the notification and inspect say why it ended.
 void failedCaptureSaysWhy_data(){
  QTest::addColumn<QString>("code");QTest::addColumn<QString>("element");QTest::addColumn<QString>("reason");QTest::addColumn<QString>("message");
  namespace label=putgd::strings::resident::recording_service;
  QTest::newRow("encoder")<<"recording_failed"<<"venc"<<"encoder_failed"<<label::stopped_encoder_failed("0:12");
  QTest::newRow("source")<<"recording_failed"<<"src"<<"source_failed"<<label::stopped_source_failed("0:12");
  QTest::newRow("disk")<<"recording_disk_full"<<"sink"<<"disk_space"<<label::stopped_disk_full("0:12");
  QTest::newRow("other")<<"recording_failed"<<"mux"<<"capture_failed"<<label::stopped_capture_failed("0:12","Synthetic failure.");
 }
 void failedCaptureSaysWhy(){
  QFETCH(QString,code);QFETCH(QString,element);QFETCH(QString,reason);QFETCH(QString,message);
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());const auto id=h.prepareReady();QVERIFY(!id.isEmpty());
  QVERIFY(!h.rec("start",{{"id",id}}).error);
  QSignalSpy early(&h.operations->recording(),&RecordingService::stoppedEarly);
  const Error cause{code,"Synthetic failure.",{{"element",element}}};
  h.backend->sink({{"id",id},{"event","stopping"}});
  h.backend->sink({{"id",id},{"event","stopped"},{"reason","error"},{"durationUs",12000000},{"stopDetails",QJsonObject{{"cause",cause.toJson()}}}});
  PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  const auto now=h.rec("inspect",{{"id",id}}).result;
  QCOMPARE(now["stopReason"].toString(),QString("error"));
  const auto details=now["stopDetails"].toObject();
  QCOMPARE(details["reason"].toString(),reason);QCOMPARE(details["message"].toString(),message);QCOMPARE(details["cause"].toObject(),cause.toJson());
  QCOMPARE(h.backend->log.last(),QString("notice"));QCOMPARE(h.backend->lastControlParams["text"].toString(),message);
  QCOMPARE(early.count(),1);QCOMPARE(early[0][1].toString(),QString("recording_stopped_early"));
  QCOMPARE(h.backend->discards,0);QVERIFY(QFileInfo(h.backend->staging).isDir());
 }
 // #4604: the display went off, and a clip that was too short opened without a word about why.
 void lostSourceSaysWhy_data(){
  QTest::addColumn<QString>("kind");QTest::addColumn<QString>("ended");QTest::addColumn<QString>("reason");QTest::addColumn<QString>("message");
  namespace label=putgd::strings::resident::recording_service;
  QTest::newRow("display off")<<"region"<<"target_closed"<<"display_gone"<<label::stopped_display_gone("0:12");
  QTest::newRow("output gone")<<"region"<<"source_lost"<<"display_gone"<<label::stopped_display_gone("0:12");
  QTest::newRow("window stream lost")<<"window"<<"source_lost"<<"source_failed"<<label::stopped_source_failed("0:12");
  QTest::newRow("window closed")<<"window"<<"target_closed"<<QString()<<QString();
 }
 void lostSourceSaysWhy(){
  QFETCH(QString,kind);QFETCH(QString,ended);QFETCH(QString,reason);QFETCH(QString,message);
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());const auto id=h.prepareReady(kind=="window"?QJsonObject{{"target",QJsonObject{{"kind",kind}}}}:QJsonObject{});QVERIFY(!id.isEmpty());
  QVERIFY(!h.rec("start",{{"id",id}}).error);
  QSignalSpy early(&h.operations->recording(),&RecordingService::stoppedEarly);
  h.backend->sink({{"id",id},{"event","stopped"},{"reason",ended},{"durationUs",12000000}});
  PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  const auto now=h.rec("inspect",{{"id",id}}).result,details=now["stopDetails"].toObject();
  QCOMPARE(now["stopReason"].toString(),ended);QCOMPARE(details["reason"].toString(),reason);QCOMPARE(details["message"].toString(),message);
  QCOMPARE(early.count(),message.isEmpty()?0:1);QCOMPARE(h.backend->log.contains("notice"),!message.isEmpty());
  if(!message.isEmpty())QCOMPARE(h.backend->lastControlParams["text"].toString(),message);
 }
 void incompatibleWindowListDoesNotOpenPortal(){
  struct Windows final:RecordingWindows {
   Error windowListError()const override{return {"helper_incompatible","unsupported protocol",{}};}
   void listWindows(Reply reply)override{reply(windowListError(),{});}
  } windows;
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
  h.operations->recording().setWindows(&windows);
  const auto caps=h.rec("capabilities").result;
  QVERIFY(!caps["windowList"].toBool());
  QCOMPARE(caps["windowListError"].toObject(),windows.windowListError().toJson());
  QCOMPARE(h.rec("windows").error.code,QString("helper_incompatible"));
  const auto prepared=h.rec("prepare",{{"target",QJsonObject{{"kind","window"}}},{"format","mp4"}});
  QVERIFY2(!prepared.error,qPrintable(prepared.error.code));
  const auto id=prepared.result["recordingId"].toString();
  HistoryStore journal(h.operations->databasePath());
  PUTGD_TRY_COMPARE(journal.operation(id).stateName(),QString("failed"));
  QCOMPARE(journal.operation(id).error.code,QString("helper_incompatible"));
  QVERIFY(!h.backend->log.contains("prepare"));
 }
 void reviewDestinationUsesTheAcceptedSnapshot_data(){
  QTest::addColumn<QString>("mode");
  for(const auto* mode:{"private","local"})QTest::newRow(mode)<<QString(mode);
 }
 void reviewDestinationUsesTheAcceptedSnapshot(){
  QFETCH(QString,mode);Harness h(mode=="local");PUTGD_TRY_VERIFY(h.operations->ready());
  if(mode!="local"){
   auto doc=h.settings.snapshot().document;auto actions=doc["actions"].toObject();auto route=actions["region"].toObject();route["publicationMode"]=mode;route["shortcut"]="";actions["record"]=route;doc["actions"]=actions;
   QVERIFY(h.settings.save(doc,h.settings.revision()));
  }
  h.backend->deferPrepare=true;
  const auto prepared=h.rec("prepare",{{"target",region()},{"format","mp4"}});QVERIFY(!prepared.error);
  PUTGD_TRY_VERIFY(bool(h.backend->pendingPrepare));
  const auto snapshot=h.backend->lastReviewOptions;
  QCOMPARE(snapshot["sharingMode"].toString(),mode=="default"?QString("share"):mode);
  if(mode=="local")QCOMPARE(snapshot["summary"].toString(),QString("Save to the local archive"));
  else {
   QCOMPARE(snapshot["destination"].toString(),QString("Synthetic opaque provider"));
   QVERIFY(snapshot["summary"].toString().contains(mode=="private"?"Private upload to":"Shared link"));
   auto doc=h.settings.snapshot().document;auto profiles=doc["profiles"].toArray();auto profile=profiles[0].toObject();profile["label"]="Changed after acceptance";profiles[0]=profile;doc["profiles"]=profiles;QVERIFY(h.settings.save(doc,h.settings.revision()));
  }
  auto ready=std::move(h.backend->pendingPrepare);ready({},{});
  const auto id=prepared.result["recordingId"].toString();PUTGD_TRY_COMPARE(h.state(id),QString("ready"));
  QCOMPARE(h.backend->lastReviewOptions,snapshot);
  QVERIFY(!h.rec("cancel",{{"id",id}}).error);
 }
 // #3085: the review knows the GIF and WebP limits when it opens, not only once an edit is answered.
 void theReviewGetsTheAnimationLimitsFromTheStart(){
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
  auto doc=h.settings.snapshot().document;auto limits=doc["limits"].toObject();limits["recordingAnimationSeconds"]=4;limits["recordingAnimationEdge"]=640;doc["limits"]=limits;
  QVERIFY(h.settings.save(doc,h.settings.revision()));
  const auto prepared=h.rec("prepare",{{"target",region()},{"format","mp4"}});QVERIFY(!prepared.error);
  PUTGD_TRY_VERIFY(h.backend->log.contains("prepare"));
  QCOMPARE(h.backend->lastReviewOptions["limits"].toObject(),(QJsonObject{{"animationSeconds",4},{"animationEdge",640}}));
  QVERIFY(!h.rec("cancel",{{"id",prepared.result["recordingId"].toString()}}).error);
 }
 // #4497: a screenshot asks the recorder to empty its frame and controls, reads once it has, and gives them back.
 void aScreenshotEmptiesTheRecordingsFrameFirst(){
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
  int reads=0;ScreenGate::ClearScreen held;const auto read=[&](ScreenGate::ClearScreen clear){++reads;held=std::move(clear);};
  h.source.clearScreen(read);QCOMPARE(reads,1);QVERIFY(!held);QVERIFY(!h.backend->log.contains("overlay"));
  const auto id=h.prepareReady();QVERIFY(!id.isEmpty());h.backend->deferOverlay=true;
  for(const bool started:{false,true}){
   if(started)QVERIFY(!h.rec("start",{{"id",id}}).error);
   reads=0;QVERIFY(h.source.screenNeedsClearing());
   h.source.clearScreen(read);QCOMPARE(h.backend->lastControlParams.value("clear"),QJsonValue(true));QCOMPARE(reads,0);
   h.backend->pendingOverlays.takeFirst()({},{});PUTGD_TRY_COMPARE(reads,1);QCOMPARE(h.backend->lastControlParams.value("clear"),QJsonValue(true));
   held.reset();QCOMPARE(h.backend->lastControlParams.value("clear"),QJsonValue(false));h.backend->pendingOverlays.clear();
  }
  QCOMPARE(h.state(id),QString("recording"));
  // Two at a time: the frame comes back after the last.
  ScreenGate::ClearScreen first,second;h.source.clearScreen([&](auto clear){first=std::move(clear);});h.source.clearScreen([&](auto clear){second=std::move(clear);});
  for(auto& answer:h.backend->pendingOverlays)answer({},{});PUTGD_TRY_VERIFY(first&&second);
  first.reset();QCOMPARE(h.backend->lastControlParams.value("clear"),QJsonValue(true));second.reset();QCOMPARE(h.backend->lastControlParams.value("clear"),QJsonValue(false));
  // Once it is over, nothing is in the way.
  h.source.clearScreen([&](auto clear){first=std::move(clear);});h.backend->pendingOverlays.takeLast()({},{});PUTGD_TRY_VERIFY(first);
  QVERIFY(!h.rec("stop",{{"id",id}}).error);QVERIFY(!h.source.screenNeedsClearing());
  // A screenshot that outlives its recording leaves the next one alone.
  QVERIFY(!h.rec("cancel",{{"id",id}}).error);PUTGD_TRY_VERIFY(h.rec("capabilities").result["active"].toString().isEmpty());
  const auto next=h.prepareReady();QVERIFY(!next.isEmpty());h.source.clearScreen([&](auto clear){second=std::move(clear);});h.backend->pendingOverlays.takeLast()({},{});PUTGD_TRY_VERIFY(second);
  first.reset();QCOMPARE(h.backend->lastControlParams.value("clear"),QJsonValue(true));second.reset();QCOMPARE(h.backend->lastControlParams.value("clear"),QJsonValue(false));
 }
 // A recorder that doesn't answer costs a screenshot a moment, never the picture.
 void aScreenshotNeverWaitsForAStuckRecorder(){
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());const auto id=h.prepareReady();QVERIFY(!id.isEmpty());QVERIFY(!h.rec("start",{{"id",id}}).error);
  h.backend->deferOverlay=true;int reads=0;QElapsedTimer waited;waited.start();
  h.source.clearScreen([&](auto){++reads;});QCOMPARE(reads,0);PUTGD_TRY_COMPARE(reads,1);QVERIFY(waited.elapsed()>=RecordingService::screenClearMs-20);
  QCOMPARE(h.backend->lastControlParams.value("clear"),QJsonValue(false));
  // The late answer takes no second picture.
  h.backend->pendingOverlays.takeFirst()({},{});QCoreApplication::processEvents();QCOMPARE(reads,1);
  QCOMPARE(h.state(id),QString("recording"));
 }
 // #4564: on GNOME Wayland the shell draws the frame and dimming while the helper draws the bar.
 // Both empty before a screenshot reads, both come back when the last screenshot ends, and a stuck shell never stalls past screenClearMs.
 void aScreenshotClearsTheShellRecordingFrameToo(){
  struct Shell final:RecordingShell {
   bool deferClear=false;QList<bool> clearCalls;QList<Reply> pendingClears;int hides=0;
   bool selectsRegions()const override{return true;}
   void selectRegion(Reply reply)override{reply({},{{"rect",QJsonArray{100,100,1280,720}}});}
   void cancelSelection()override{}
   void showFrame(const QJsonObject&,Reply reply)override{reply({},{{"bar",QJsonObject{{"placed",true},{"outside",true},{"rect",QJsonArray{100,830,300,60}}}}});}
   void hideFrame()override{++hides;}
   void clearFrame(bool clear,Reply reply)override{
    clearCalls.append(clear);
    if(clear&&deferClear){pendingClears.append(std::move(reply));return;}
    reply({},{{"clear",clear}});
   }
  } shell;
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
  h.operations->recording().setShell(&shell);
  h.backend->overlayPlacement="compositor";h.backend->pid=4242;
  const auto id=h.prepareReady();QVERIFY(!id.isEmpty());QVERIFY(!h.rec("start",{{"id",id}}).error);
  QVERIFY(h.source.screenNeedsClearing());
  h.backend->deferOverlay=true;shell.deferClear=true;
  int reads=0;ScreenGate::ClearScreen held;
  h.source.clearScreen([&](ScreenGate::ClearScreen clear){++reads;held=std::move(clear);});
  QCOMPARE(reads,0);QCOMPARE(h.backend->lastControlParams.value("clear"),QJsonValue(true));QCOMPARE(shell.clearCalls,QList<bool>{true});
  // Helper alone isn't enough while the shell frame is still up.
  h.backend->pendingOverlays.takeFirst()({},{});QCoreApplication::processEvents();QCOMPARE(reads,0);
  // Once the shell clears too, the screenshot proceeds.
  shell.pendingClears.takeFirst()({},{});PUTGD_TRY_COMPARE(reads,1);QVERIFY(held);
  // Two screenshots at once: both bar and shell frame come back only after the last ends.
  ScreenGate::ClearScreen second;
  h.source.clearScreen([&](ScreenGate::ClearScreen clear){second=std::move(clear);});
  h.backend->pendingOverlays.takeFirst()({},{});shell.pendingClears.takeFirst()({},{});PUTGD_TRY_VERIFY(second);
  held.reset();QCOMPARE(h.backend->lastControlParams.value("clear"),QJsonValue(true));QCOMPARE(shell.clearCalls.last(),true);
  second.reset();QCOMPARE(h.backend->lastControlParams.value("clear"),QJsonValue(false));QCOMPARE(shell.clearCalls.last(),false);
  // A stuck shell never stalls a screenshot past screenClearMs or triggers a second read.
  h.backend->deferOverlay=false;reads=0;QElapsedTimer waited;waited.start();
  h.source.clearScreen([&](ScreenGate::ClearScreen){++reads;});
  QCOMPARE(reads,0);PUTGD_TRY_COMPARE(reads,1);QVERIFY(waited.elapsed()>=RecordingService::screenClearMs-20);
  QCOMPARE(h.backend->lastControlParams.value("clear"),QJsonValue(false));QCOMPARE(shell.clearCalls.last(),false);
  shell.pendingClears.takeFirst()({},{});QCoreApplication::processEvents();QCOMPARE(reads,1);
  // Stopping ends the shell frame; a later clearScreen needs nothing.
  QVERIFY(!h.rec("stop",{{"id",id}}).error);QVERIFY(!h.source.screenNeedsClearing());QVERIFY(shell.hides>=1);
  QVERIFY(!h.rec("cancel",{{"id",id}}).error);
 }
 // #4597: when GNOME's extension returns after a disable/reload or unlock, restore the recording frame
 // and click watching across Ready, Recording, and Paused — never while cleared for a screenshot or in Review.
 void shellRecoveryRestoresFrameAndClicks(){
  struct Shell final:RecordingShell {
   QStringList shownStates;
   bool selectsRegions()const override{return true;}
   void selectRegion(Reply reply)override{reply({},{{"rect",QJsonArray{100,100,1280,720}}});}
   void cancelSelection()override{}
   void showFrame(const QJsonObject& frame,Reply reply)override{shownStates.append(frame["state"].toString());reply({},{{"bar",QJsonObject{{"placed",true},{"outside",true},{"rect",QJsonArray{100,830,300,60}}}}});}
   void hideFrame()override{}
  } shell;
  struct Clicks final:RecordingClicks {
   int watches=0,unwatches=0;
   QJsonObject clickCapability()const override{return {{"available",true},{"route","gnome-shell-extension"},{"drawnBy","recorder"},{"targets",QJsonArray{"region"}}};}
   void watchClicks(const QJsonObject&,Sink,Reply reply)override{++watches;reply({},{});}
   void unwatchClicks()override{++unwatches;}
  } clicks;
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
  h.operations->recording().setShell(&shell);
  h.operations->recording().setClicks(&clicks);
  h.backend->overlayPlacement="compositor";h.backend->pid=4242;
  // Ready: restores frame, does not watch clicks yet.
  const auto id=h.prepareReady({{"clickHighlights",true}});QVERIFY(!id.isEmpty());
  QCOMPARE(shell.shownStates,(QStringList{"ready"}));QCOMPARE(clicks.watches,0);
  h.operations->recording().restoreShell();
  QCOMPARE(shell.shownStates,(QStringList{"ready","ready"}));QCOMPARE(clicks.watches,0);
  // Recording: restores frame and re-watches clicks.
  QVERIFY(!h.rec("start",{{"id",id}}).error);
  QCOMPARE(shell.shownStates.last(),QString("recording"));QCOMPARE(clicks.watches,1);
  h.operations->recording().restoreShell();
  QCOMPARE(shell.shownStates.count("recording"),2);QCOMPARE(clicks.watches,2);
  // While cleared for a screenshot (#4564), restoreShell does not redraw the frame over the capture.
  auto held=h.operations->recording().holdScreen();
  const int beforeCleared=shell.shownStates.size();
  h.operations->recording().restoreShell();
  QCOMPARE(shell.shownStates.size(),beforeCleared);
  held();
  // Paused: restores paused frame and re-watches clicks.
  QVERIFY(!h.rec("pause",{{"id",id}}).error);
  QCOMPARE(shell.shownStates.last(),QString("paused"));
  const int watchesBeforePauseRecovery=clicks.watches;
  h.operations->recording().restoreShell();
  QCOMPARE(shell.shownStates.count("paused"),2);QCOMPARE(clicks.watches,watchesBeforePauseRecovery+1);
  // Reviewing: restoreShell does nothing.
  QVERIFY(!h.rec("stop",{{"id",id}}).error);
  const int shownAtReview=shell.shownStates.size(),watchesAtReview=clicks.watches;
  h.operations->recording().restoreShell();
  QCOMPARE(shell.shownStates.size(),shownAtReview);QCOMPARE(clicks.watches,watchesAtReview);
  QVERIFY(!h.rec("cancel",{{"id",id}}).error);
 }
 void lifecycleAdmitsOnlyTheExplicitUploadExport(){
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
  const auto prepared=h.rec("prepare",{{"target",region()},{"format","mp4"},{"audio",QJsonObject{{"system",true}}},{"fps",24}});
  QVERIFY2(!prepared.error,qPrintable(prepared.error.message));const auto id=prepared.result["recordingId"].toString();QVERIFY(!id.isEmpty());QCOMPARE(prepared.result["operationId"].toString(),id);
  QCOMPARE(prepared.result["state"].toString(),QString("preparing"));
  PUTGD_TRY_COMPARE(h.rec("inspect",{{"id",id}}).result["state"].toString(),QString("ready"));
  QCOMPARE(h.rec("inspect",{{"id",id}}).result["canvas"].toArray(),QJsonArray({1280,720}));
  QCOMPARE(h.rec("capabilities").result["active"].toString(),id);
  // Durable intent exists before any capture; its journal state is `recording`.
  {HistoryStore journal(h.operations->databasePath());const auto op=journal.operation(id);QCOMPARE(op.stateName(),QString("recording"));QCOMPARE(op.action,QString("record"));}
  QCOMPARE(h.rec("prepare",{{"target",region()},{"format","mp4"}}).error.code,QString("recording_active"));
  QCOMPARE(h.rec("upload",{{"id",id},{"revision",1}}).error.code,QString("recording_state"));
  QCOMPARE(h.rec("pause",{{"id",id}}).error.code,QString("recording_state"));
  QCOMPARE(h.rec("start",{{"id",id}}).result["state"].toString(),QString("recording"));
  QCOMPARE(h.rec("start",{{"id",id}}).error.code,QString("recording_state"));
  QCOMPARE(h.rec("pause",{{"id",id}}).result["state"].toString(),QString("paused"));
  QCOMPARE(h.rec("resume",{{"id",id}}).result["state"].toString(),QString("recording"));
  QCOMPARE(h.rec("overlay",{{"id",id},{"visible",false}}).result["state"].toString(),QString("recording"));
  QCOMPARE(h.rec("pause",{{"id",id}}).result["state"].toString(),QString("paused"));
  // Stop while paused goes straight to private review.
  const auto stopped=h.rec("stop",{{"id",id}});QVERIFY(!stopped.error);QCOMPARE(stopped.result["state"].toString(),QString("reviewing"));QCOMPARE(stopped.result["durationUs"].toDouble(),12000000.0);QCOMPARE(stopped.result["edit"].toObject()["revision"].toDouble(),1.0);
  QCOMPARE(stopped.result["stopReason"].toString(),QString("user"));QCOMPARE(h.rec("inspect",{{"id",id}}).result,stopped.result);
  QCOMPARE(h.backend->exports,0);
  const auto preview=h.rec("preview",{{"id",id},{"time",4000000},{"maxEdge",640}});QVERIFY(!preview.error);QVERIFY(preview.result["png"].isString());QVERIFY(preview.result["retained"].toBool());QCOMPARE(preview.result["outputTimeUs"].toDouble(),4000000.0);QCOMPARE(h.backend->lastPreviewTime,qint64(4000000));
  QCOMPARE(h.rec("preview",{{"id",id},{"time",12000000}}).error.code,QString("invalid_request"));
  QCOMPARE(h.rec("edit",{{"id",id},{"revision",7},{"commands",QJsonArray{QJsonObject{{"op","resetTrim"}}}}}).error.code,QString("recording_stale"));
  const auto edited=h.rec("edit",{{"id",id},{"revision",1},{"commands",QJsonArray{QJsonObject{{"op","setTrim"},{"start",2000000},{"end",8000000}},QJsonObject{{"op","addMask"},{"mask",QJsonObject{{"kind","blur"},{"rect",QJsonArray{10,10,100,50}},{"start",3000000},{"end",5000000}}}}}}});
  QVERIFY2(!edited.error,qPrintable(edited.error.message));QCOMPARE(edited.result["edit"].toObject()["revision"].toDouble(),2.0);QCOMPARE(edited.result["retainedUs"].toDouble(),6000000.0);QCOMPARE(edited.result["edit"].toObject()["masks"].toArray().size(),1);
  // A trimmed-out frame previews but is flagged as not retained.
  const auto outside=h.rec("preview",{{"id",id},{"time",1000000}});QVERIFY(!outside.error);QVERIFY(!outside.result["retained"].toBool());QVERIFY(outside.result["outputTimeUs"].isNull());
  // Local copies export without uploading and keep the review open.
  const auto copyPath=h.dir.filePath("copy.mp4");
  QCOMPARE(h.rec("saveCopy",{{"id",id},{"path",h.dir.filePath("copy.mkv")}}).error.code,QString("invalid_request"));
  const auto saved=h.rec("saveCopy",{{"id",id},{"path",copyPath}});QVERIFY2(!saved.error,qPrintable(saved.error.message));QCOMPARE(saved.result["state"].toString(),QString("exporting"));QCOMPARE(saved.result["pending"].toString(),QString("saveCopy"));
  PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  {const auto last=h.rec("inspect",{{"id",id}}).result["lastExport"].toObject();QCOMPARE(last["command"].toString(),QString("saveCopy"));QCOMPARE(last["status"].toString(),QString("saved"));QCOMPARE(last["path"].toString(),copyPath);
   QCOMPARE(last["revision"].toDouble(),2.0);QCOMPARE(last["bytes"].toDouble(),double(h.backend->exportBytes.size()));QCOMPARE(last["durationUs"].toDouble(),6000000.0);}
  {QFile copy(copyPath);QVERIFY(copy.open(QIODevice::ReadOnly));QCOMPARE(copy.readAll(),h.backend->exportBytes);}
  QVERIFY(h.backend->log.contains("savedCopy"));QCOMPARE(h.backend->lastControlParams["path"].toString(),copyPath);QCOMPARE(h.backend->lastControlParams["revision"].toDouble(),2.0);
  QCOMPARE(h.backend->exports,1);QCOMPARE(h.backend->lastEdit.trimStart,qint64(2000000));QCOMPARE(*h.backend->lastEdit.trimEnd,qint64(8000000));QCOMPARE(h.backend->lastEdit.masks.size(),1);QVERIFY(h.backend->lastConfig.audio.system);QCOMPARE(h.backend->lastConfig.fps,24);
  QCOMPARE(h.rec("saveCopy",{{"id",id},{"path",copyPath}}).error.code,QString("file_exists"));
  QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",copyPath},{"overwrite",true}}).error);
  // Export acceptance precedes its queued completion. Check stale revisions
  // once the overwrite has actually returned the session to private review.
  PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("saved"));
  {HistoryStore journal(h.operations->databasePath());QCOMPARE(journal.operation(id).stateName(),QString("recording"));QCOMPARE(journal.operation(id).items.size(),0);}
  // Only Upload at the reviewed revision admits bytes.
  QCOMPARE(h.rec("upload",{{"id",id},{"revision",1}}).error.code,QString("recording_stale"));
  const auto uploaded=h.rec("upload",{{"id",id},{"revision",2}});QVERIFY2(!uploaded.error,qPrintable(uploaded.error.message));QCOMPARE(uploaded.result["state"].toString(),QString("exporting"));QCOMPARE(uploaded.result["pending"].toString(),QString("upload"));QCOMPARE(uploaded.result["operationId"].toString(),id);
  PUTGD_TRY_COMPARE(h.backend->discards,1);QCOMPARE(h.backend->exports,3);
  QCOMPARE(h.rec("inspect",{{"id",id}}).error.code,QString("recording_unavailable"));
  HistoryStore journal(h.operations->databasePath());PUTGD_TRY_COMPARE(journal.operation(id).stateName(),QString("completed"));PUTGD_TRY_COMPARE(h.operations->diagnostics()["activeOperations"].toInt(),0);
  const auto op=journal.operation(id);QCOMPARE(op.items.size(),1);const auto item=op.items.first();
  QCOMPARE(item.artifact.mime,QString("video/mp4"));QCOMPARE(item.artifact.category,QString("videos"));QVERIFY(!item.artifact.originalFile);QVERIFY2(item.artifact.name.startsWith("Screen-Recording-")&&item.artifact.name.endsWith(".mp4"),qPrintable(item.artifact.name));
  QCOMPARE(item.uploadStatus,QString("local_only"));QCOMPARE(item.local.status,QString("saved"));
  {QFile archived(item.local.path);QVERIFY(archived.open(QIODevice::ReadOnly));QCOMPARE(archived.readAll(),h.backend->exportBytes);}
  ArtifactStore artifacts(h.dir.filePath("data/artifacts"));QVERIFY(!artifacts.verify(item.artifact));
  PUTGD_TRY_VERIFY(!QDir(h.backend->staging).exists());
  QCOMPARE(h.provider->uploads.load(),0);QCOMPARE(h.source.reads,0);
  QVERIFY(h.rec("capabilities").result["active"].isNull());
 }
 void diagnosticClipSurvivesClosingReview_data(){
  QTest::addColumn<QString>("path");
  QTest::newRow("duplicate-cli-stop")<<QString("cli");
  QTest::newRow("discard-after-bar-stop")<<QString("bar");
  QTest::newRow("shutdown-before-completion-delivery")<<QString("shutdown");
 }
 void diagnosticClipSurvivesClosingReview(){
  QFETCH(QString,path);
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
  const auto id=h.prepareReady();QVERIFY(!id.isEmpty());
  QVERIFY(!h.rec("start",{{"id",id}}).error);
  QTemporaryDir diagnostics;QVERIFY(diagnostics.isValid());
  const auto previous=qgetenv("PUTGD_RECORD_KEEP_WORKING");
  const auto restore=qScopeGuard([&]{
   if(previous.isNull())qunsetenv("PUTGD_RECORD_KEEP_WORKING");
   else qputenv("PUTGD_RECORD_KEEP_WORKING",previous);
  });
  QVERIFY(qputenv("PUTGD_RECORD_KEEP_WORKING",QFile::encodeName(diagnostics.path())));
  const QByteArray contents("synthetic finalized recording");
  QFile working(h.backend->staging+"/working.mkv");
  QVERIFY(working.open(QIODevice::WriteOnly));
  QCOMPARE(working.write(contents),qint64(contents.size()));
  working.close();
  QVERIFY(working.setPermissions(QFileDevice::ReadOwner));
  QFile kept(diagnostics.filePath(id+".mkv"));
  auto& recording=h.operations->recording();
  auto* pool=recording.findChild<QThreadPool*>();
  QVERIFY(pool);
  Call first, duplicate;
  QSemaphore allowCopy;
  bool released=false;
  const auto unblock=qScopeGuard([&]{
   if(!released)allowCopy.release();
   pool->waitForDone();
  });
  pool->start([&]{allowCopy.acquire();});
  const auto stop=[&](Call& outcome){
   recording.command("stop",{{"id",id}},[&outcome](Error error,QJsonObject result){outcome={error,result,true};});
  };
  if(path=="bar"){
   h.backend->sink({{"id",id},{"event","stopped"},{"reason","user"},{"durationUs",12000000}});
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  }
  stop(first);
  PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  stop(duplicate);
  QVERIFY(!first.done && !duplicate.done);
  QVERIFY(!kept.exists());
  if(path=="bar"){
   QVERIFY(!h.rec("cancel",{{"id",id}}).error);
   QVERIFY(!working.exists());
  }
  released=true;
  allowCopy.release();
  QVERIFY(pool->waitForDone(10000));
  if(path=="shutdown"){
   recording.shutdown();
   QCoreApplication::sendPostedEvents(&recording,QEvent::MetaCall);
   QVERIFY(!first.done && !duplicate.done);
  }else{
   PUTGD_TRY_VERIFY(first.done && duplicate.done);
   QVERIFY(!first.error && !duplicate.error);
   QCOMPARE(first.result["state"].toString(),QString("reviewing"));
   QCOMPARE(duplicate.result["state"].toString(),QString("reviewing"));
  }
  QVERIFY(kept.open(QIODevice::ReadOnly));
  QCOMPARE(kept.readAll(),contents);
 }
 // #1613: preview reports a cut as not kept and maps output time through the cuts.
 void cancelAndFailureNeverAdmitBytes(){
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
  auto id=h.prepareReady();QVERIFY(!id.isEmpty());
  QCOMPARE(h.rec("start",{{"id",id}}).result["state"].toString(),QString("recording"));
  const auto cancelled=h.rec("cancel",{{"id",id}});QVERIFY(!cancelled.error);QCOMPARE(cancelled.result["state"].toString(),QString("cancelled"));
  QCOMPARE(h.backend->cancels,1);QCOMPARE(h.backend->discards,1);QCOMPARE(h.backend->exports,0);
  HistoryStore journal(h.operations->databasePath());PUTGD_TRY_COMPARE(journal.operation(id).stateName(),QString("cancelled"));QVERIFY(journal.operation(id).cancelled);QVERIFY(journal.operation(id).items.isEmpty());
  PUTGD_TRY_VERIFY(!QDir(h.backend->staging).exists());PUTGD_TRY_COMPARE(h.operations->diagnostics()["activeOperations"].toInt(),0);
  QCOMPARE(h.rec("cancel",{{"id",id}}).error.code,QString("recording_unavailable"));
  // A backend failure at start fails the operation; nothing is retried or uploaded.
  h.backend->failStart=true;id=h.prepareReady();QVERIFY(!id.isEmpty());
  QCOMPARE(h.rec("start",{{"id",id}}).error.code,QString("recording_start_failed"));
  PUTGD_TRY_COMPARE(journal.operation(id).stateName(),QString("failed"));QCOMPARE(journal.operation(id).error.code,QString("recording_start_failed"));PUTGD_TRY_COMPARE(h.operations->diagnostics()["activeOperations"].toInt(),0);
  // An export failure keeps the review open and the original unpublished.
  h.backend->failStart=false;h.backend->failExport=true;id=h.prepareReady();QVERIFY(!id.isEmpty());
  QVERIFY(!h.rec("start",{{"id",id}}).error);QCOMPARE(h.rec("stop",{{"id",id}}).result["state"].toString(),QString("reviewing"));
  QVERIFY(!h.rec("upload",{{"id",id},{"revision",1}}).error);
  PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  {const auto last=h.rec("inspect",{{"id",id}}).result["lastExport"].toObject();QCOMPARE(last["command"].toString(),QString("upload"));QCOMPARE(last["status"].toString(),QString("failed"));QCOMPARE(last["error"].toObject()["code"].toString(),QString("recording_export_failed"));}QCOMPARE(journal.operation(id).stateName(),QString("recording"));QVERIFY(journal.operation(id).items.isEmpty());
  h.backend->failExport=false;QVERIFY(!h.rec("upload",{{"id",id},{"revision",1}}).error);PUTGD_TRY_COMPARE(journal.operation(id).stateName(),QString("completed"));
  QCOMPARE(h.provider->uploads.load(),0);
 }
 void diskFinalizationFailureDoesNotClaimReviewOrUpload(){
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());const auto id=h.prepareReady();QVERIFY(!id.isEmpty());QVERIFY(!h.rec("start",{{"id",id}}).error);
  const Error failure{"recording_disk_full","Couldn't finish saving the recording.",{{"reason","disk_space"},{"freeBytes",0},{"finalized",false}}};
  h.backend->sink({{"id",id},{"event","failed"},{"error",failure.toJson()}});
  HistoryStore journal(h.operations->databasePath());PUTGD_TRY_COMPARE(journal.operation(id).stateName(),QString("failed"));
  QCOMPARE(journal.operation(id).error.code,failure.code);
  for(auto it=failure.details.begin();it!=failure.details.end();++it)QCOMPARE(journal.operation(id).error.details[it.key()],it.value());
  QCOMPARE(h.rec("inspect",{{"id",id}}).error.code,QString("recording_unavailable"));QVERIFY(journal.operation(id).items.isEmpty());QCOMPARE(h.backend->exports,0);QCOMPARE(h.provider->uploads.load(),0);
 }
 // U1: every review-window proposal is answered by its number; a refused one
 // carries its code, message and the revision it was proposed at, and a
 // recording.review action whose own proposal was refused returns that refusal.
 // U3/U19/U27: recording.review retryExport asks the window's Try again guard
 // first (its refusal, or a window that can't be asked, is the error), then
 // replies with the resident's own answer to this request: the export-start
 // state, or the resident's refusal.
 // U28: an action's proposal outcomes are read when its reply arrives, so 128
 // newer proposals answered before the follow-up inspect can't make a committed
 // edit look unanswered.
 // The upload rule, checked again in the resident: an upload at a revision
 // that isn't the current one, or while an export runs, is refused with the
 // reason (the window reopens with it) and never exported.
 void anUploadOnlyExportsItsOwnRevision(){
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
  const auto id=h.prepareReady();QVERIFY(!id.isEmpty());QVERIFY(!h.rec("start",{{"id",id}}).error);QVERIFY(!h.rec("stop",{{"id",id}}).error);
  QVERIFY(!h.rec("edit",{{"id",id},{"revision",1},{"commands",QJsonArray{QJsonObject{{"op","addCut"},{"start",2000000},{"end",3000000}}}}}).error);
  h.backend->log.clear();
  h.backend->sink({{"id",id},{"event","uploadRequested"},{"revision",1}});
  PUTGD_TRY_VERIFY(h.backend->log.contains("raise"));
  QVERIFY(h.backend->lastControlParams["error"].toString().contains("the upload didn't start"));
  QVERIFY(!h.backend->lastControlParams["retry"].toBool(true));  // U35: no Try again
  QCOMPARE(h.backend->exports,0);QCOMPARE(h.state(id),QString("reviewing"));
  // During an export (a copy being saved), an upload is refused out loud.
  h.backend->deferExports=true;
  QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",h.dir.filePath("copy.mp4")}}).error);
  QCOMPARE(h.state(id),QString("exporting"));
  h.backend->log.clear();
  h.backend->sink({{"id",id},{"event","uploadRequested"},{"revision",2}});
  PUTGD_TRY_VERIFY(h.backend->log.contains("raise"));
  QVERIFY(h.backend->lastControlParams["error"].toString().contains("Another export is running"));
  QVERIFY(!h.backend->lastControlParams["retry"].toBool(true));
  // U34: a proposal answered during the export reaches the window once review resumes.
  const auto before=h.backend->answers.size();
  h.backend->sink({{"id",id},{"event","edit"},{"revision",2},{"proposal",7},{"commands",QJsonArray{QJsonObject{{"op","resetTrim"}}}}});
  PUTGD_COMPARE_STEADY(h.backend->answers.size(),before,200);
  QCOMPARE(h.backend->exports,1);
  h.backend->pendingExports.takeFirst()();
  PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  QCOMPARE(h.backend->exports,1);
  PUTGD_TRY_COMPARE(h.backend->answers.size(),before+1);
  QCOMPARE(h.backend->answers.last()["proposal"].toDouble(),7.0);
  QCOMPARE(h.backend->answers.last()["refused"].toObject()["code"].toString(),QString("recording_state"));
 }
 // U31: Try again after a failed Upload retries that Upload's revision; once
 // the edit changed it is refused (press Upload), never uploaded at the new one.
 // U32: the upload carries the output the window shows; any other is refused.
 // Pushes name the window's latest output choice the resident applied.
 void anUploadMustCarryTheShownOutput(){
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
  const auto id=h.prepareReady();QVERIFY(!id.isEmpty());QVERIFY(!h.rec("start",{{"id",id}}).error);QVERIFY(!h.rec("stop",{{"id",id}}).error);
  h.backend->sink({{"id",id},{"event","configChanged"},{"seq",3},{"config",QJsonObject{{"format","webm"},{"codec","vp9"}}}});
  PUTGD_TRY_COMPARE(h.rec("inspect",{{"id",id}}).result["config"].toObject()["format"].toString(),QString("webm"));
  h.backend->sink({{"id",id},{"event","edit"},{"revision",1},{"proposal",1},{"commands",QJsonArray{QJsonObject{{"op","addCut"},{"start",2000000},{"end",3000000}}}}});
  PUTGD_TRY_COMPARE(h.backend->answers.size(),1);
  QCOMPARE(h.backend->lastPush["configSeq"].toDouble(),3.0);
  h.backend->log.clear();
  auto mp4=h.rec("inspect",{{"id",id}}).result["config"].toObject();mp4["format"]="mp4";mp4["codec"]="h264";
  h.backend->sink({{"id",id},{"event","uploadRequested"},{"revision",2},{"config",mp4}});
  PUTGD_TRY_VERIFY(h.backend->log.contains("raise"));
  QVERIFY(h.backend->lastControlParams["error"].toString().contains("ormat or audio changed"));QVERIFY(!h.backend->lastControlParams["retry"].toBool(true));
  QCOMPARE(h.backend->exports,0);
  h.backend->sink({{"id",id},{"event","uploadRequested"},{"revision",2},{"config",h.rec("inspect",{{"id",id}}).result["config"]}});
  PUTGD_TRY_COMPARE(h.backend->exports,1);
 }
 // D16: the review's Format menu can leave captured sound out of the export,
 // but never adds a source that wasn't captured.
 void reviewAudioChoiceNeverExceedsTheCapture(){
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
  h.backend->stopAudioSources={{"system",true},{"microphone",true}};
  const auto id=h.prepareReady({{"audio",QJsonObject{{"system",true}}}});QVERIFY(!id.isEmpty());QVERIFY(!h.rec("start",{{"id",id}}).error);QVERIFY(!h.rec("stop",{{"id",id}}).error);
  const auto audio=[&]{return h.rec("inspect",{{"id",id}}).result["config"].toObject()["audio"].toObject();};
  QVERIFY(audio()["system"].toBool()&&audio()["microphone"].toBool());
  const auto choose=[&](bool system,bool microphone){h.backend->sink({{"id",id},{"event","configChanged"},{"config",QJsonObject{{"format","mp4"},{"codec","h264"},{"audio",QJsonObject{{"system",system},{"microphone",microphone}}}}}});};
  choose(false,false);
  PUTGD_TRY_VERIFY(!audio()["system"].toBool()&&!audio()["microphone"].toBool());
  QVERIFY(!h.rec("upload",{{"id",id},{"revision",1}}).error);
  PUTGD_TRY_COMPARE(h.backend->exports,1);
  QVERIFY(!h.backend->lastConfig.audio.system);QVERIFY(!h.backend->lastConfig.audio.microphone);
 }
 // U42: a format choice made while an export runs is applied when review
 // resumes, and the next push names it, so window and resident agree.
 // U43: past the export's deadline the helper still exports and takes no edit:
 // answers wait until its late result, not until the resident's timeout.
 // V2: past an export's deadline the helper still exports: a second Upload or
 // Save a copy is refused (recording_state) until its late result, so nothing is
 // sent to the busy helper and the held answers stay held.
 // D32: Try again exports exactly the output of the failed press; once the
 // output changed it is refused (press Upload again), never exported with either.
 // #2079: recording.upload's encrypt decides that upload alone. The review's Encrypt toggle is never
 // driven by it: no review command is sent, and an upload started later from the window still
 // follows the toggle as the user set it.
 void uploadRequestsEncryptWithoutTouchingTheToggle_data(){
  QTest::addColumn<bool>("toggle");QTest::addColumn<bool>("request");
  QTest::newRow("encrypt with the toggle off")<<false<<true;QTest::newRow("plain with the toggle on")<<true<<false;
 }
 void uploadRequestsEncryptWithoutTouchingTheToggle(){
  QFETCH(bool,toggle);QFETCH(bool,request);
  Harness h(false);uploadRecordings(h,QJsonObject{{"mode",toggle?"on":"off"}});encryptable(h);PUTGD_TRY_VERIFY(h.operations->ready());
  const auto id=reviewing(h);QVERIFY(!id.isEmpty());
  // The user set the toggle (the window's encrypt event, as a click sends).
  h.backend->sink({{"id",id},{"event","encrypt"},{"on",toggle}});
  const auto uploaded=h.rec("upload",{{"id",id},{"revision",1},{"encrypt",request}});QVERIFY2(!uploaded.error,qPrintable(uploaded.error.message));
  QVERIFY(noToggleCommands(h));
  Operation op;QVERIFY(settled(h,id,op));QCOMPARE(op.stateName(),QString("completed"));
  const auto item=op.items.value(0);QCOMPARE(item.uploadStatus,QString("uploaded"));QCOMPARE(item.encrypted(),request);QCOMPARE(h.provider->uploads.load(),1);
 }
 // #4464, #4598: copies made before clicking Upload in Review (Copy path, during recording, or in another app while reviewing)
 // still allow the uploaded recording's link to be copied.
 void linkFollowsTheReviewsCopyPath_data(){
  QTest::addColumn<QString>("when");
  QTest::newRow("copy path")<<"copy_path";
  QTest::newRow("copy path, then copied elsewhere before upload")<<"during_review";
  QTest::newRow("copied elsewhere during recording")<<"during_recording";
 }
 void linkFollowsTheReviewsCopyPath(){
  QFETCH(QString,when);
  Harness h(false);uploadRecordings(h,{});PUTGD_TRY_VERIFY(h.operations->ready());
  QString id;
  if(when=="during_recording"){
   id=h.prepareReady();QVERIFY(!id.isEmpty());
   QVERIFY(!h.rec("start",{{"id",id}}).error);
   ++h.source.revision;
   QCOMPARE(h.rec("stop",{{"id",id}}).result["state"].toString(),QString("reviewing"));
  }else{
   id=reviewing(h);QVERIFY(!id.isEmpty());
   // Nothing saved yet: nothing to copy.
   h.backend->sink({{"id",id},{"event","copyPathRequested"}});QCOMPARE(h.source.copies,0);
   const auto path=h.dir.filePath("copy.mp4");QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",path}}).error);PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   h.backend->sink({{"id",id},{"event","copyPathRequested"}});PUTGD_TRY_COMPARE(h.source.copied.text,path);putgd::test::settle(50);
   if(when=="during_review")++h.source.revision;
  }
  windowUpload(h,id);
  Operation op;QVERIFY(settled(h,id,op));QCOMPARE(op.stateName(),QString("completed"));QCOMPARE(op.copyStatus,QString("copied"));
  QCOMPARE(h.source.copied.text,op.items.first().link());
 }
 // #4598: a copy made after clicking Upload in Review (during export or during upload) keeps the link off the clipboard.
 void copyAfterReviewUploadSuppressesTheLink_data(){
  QTest::addColumn<QString>("phase");
  QTest::newRow("during export")<<"export";
  QTest::newRow("during upload")<<"upload";
 }
 void copyAfterReviewUploadSuppressesTheLink(){
  QFETCH(QString,phase);
  Harness h(false);uploadRecordings(h,{});h.provider->dispatcher=h.operations.get();PUTGD_TRY_VERIFY(h.operations->ready());
  const auto id=reviewing(h);QVERIFY(!id.isEmpty());
  if(phase=="export")h.backend->deferExports=true;
  else h.provider->deferUploads=true;
  windowUpload(h,id);
  if(phase=="export"){
   PUTGD_TRY_COMPARE(h.backend->pendingExports.size(),1);
   ++h.source.revision;
   h.backend->pendingExports.takeFirst()();
  }else{
   PUTGD_TRY_COMPARE_WITH_TIMEOUT(h.provider->completions.size(),1,20000);
   ++h.source.revision;
   h.provider->completions.takeFirst()();
  }
  Operation op;QVERIFY(settled(h,id,op));QCOMPARE(op.stateName(),QString("completed"));QCOMPARE(op.copyStatus,QString("suppressed"));
  QCOMPARE(h.source.copies,0);
 }
 // The review's window writes the clipboard itself only where put.gd can't. Another refusal can mean something was just copied elsewhere.
 void reviewCopiesThePathItselfOnlyWithoutAClipboard_data(){QTest::addColumn<QString>("code");QTest::addColumn<bool>("inWindow");
  QTest::newRow("no clipboard")<<"clipboard_unavailable"<<true;QTest::newRow("clipboard changed")<<"copy_suppressed"<<false;QTest::newRow("another app was first")<<"clipboard_copy_failed"<<false;}
 void reviewCopiesThePathItselfOnlyWithoutAClipboard(){
  QFETCH(QString,code);QFETCH(bool,inWindow);
  Harness h(false);uploadRecordings(h,{});PUTGD_TRY_VERIFY(h.operations->ready());const auto id=reviewing(h);QVERIFY(!id.isEmpty());
  QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",h.dir.filePath("copy.mp4")}}).error);PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  h.source.copyError={code,"Synthetic refusal.",{}};h.backend->sink({{"id",id},{"event","copyPathRequested"}});
  if(inWindow){PUTGD_TRY_VERIFY(h.backend->log.contains("copyPath"));}else{PUTGD_VERIFY_STEADY(!h.backend->log.contains("copyPath"),200);}
 }
 // Asked for where it can't happen, or at a stale revision, it is refused before anything is
 // exported or sent, and it leaves the toggle as it was: a later upload from the window follows it.
 void refusedEncryptRequestsChangeNothing_data(){
  QTest::addColumn<bool>("canEncrypt");QTest::addColumn<int>("revision");QTest::addColumn<QString>("code");QTest::addColumn<bool>("checked");
  QTest::newRow("destination can't encrypt")<<false<<1<<"encrypt_unavailable"<<true;QTest::newRow("stale revision")<<true<<7<<"recording_stale"<<true;
  // #2118: only the encrypted-page check missing is said as on every other path.
  QTest::newRow("destination not checked")<<true<<1<<"encrypt_check_required"<<false;
 }
 void refusedEncryptRequestsChangeNothing(){
  QFETCH(bool,canEncrypt);QFETCH(int,revision);QFETCH(QString,code);QFETCH(bool,checked);
  Harness h(false);uploadRecordings(h,QJsonObject{{"mode","off"}});if(canEncrypt)encryptable(h);
  if(!checked)h.operations->setEncryptHooks([](const QString&,const QJsonObject&){return QJsonObject{{"state","untested"}};},[](const QString&,const QJsonObject&){return QString();});
  PUTGD_TRY_VERIFY(h.operations->ready());
  const auto id=reviewing(h);QVERIFY(!id.isEmpty());
  QCOMPARE(h.rec("upload",{{"id",id},{"revision",revision},{"encrypt",true}}).error.code,code);
  QCOMPARE(h.backend->exports,0);QCOMPARE(h.state(id),QString("reviewing"));QVERIFY(noToggleCommands(h));
  // The window's own Upload (no encrypt) follows the toggle, still off: a plain upload.
  QVERIFY2(!h.rec("upload",{{"id",id},{"revision",1}}).error,"plain upload");
  Operation op;QVERIFY(settled(h,id,op));QCOMPARE(op.stateName(),QString("completed"));
  const auto item=op.items.value(0);QCOMPARE(item.uploadStatus,QString("uploaded"));QVERIFY(!item.encrypted());QCOMPARE(h.provider->uploads.load(),1);
 }
 // Encrypt on but unavailable (the destination type can't encrypt), a refused plain request, then the
 // window's Upload: it still asks for encryption, as the window shows, so nothing goes out in plaintext.
 // A toggle change the window sends while an export runs is kept: the export in flight keeps the
 // choice it was admitted with, and the window's next Upload uses the toggle as the window shows it.
 // encrypt true with a saved passphrase that isn't loaded is refused before the export, as the upload
 // would refuse it after; nothing is exported.
 void encryptRequestWithALockedPassphraseExportsNothing(){
  Harness h(false);uploadRecordings(h,QJsonObject{{"mode","passphrase"},{"passphraseCredentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}});encryptable(h);PUTGD_TRY_VERIFY(h.operations->ready());
  const auto id=reviewing(h);QVERIFY(!id.isEmpty());
  QCOMPARE(h.rec("upload",{{"id",id},{"revision",1},{"encrypt",true}}).error.code,QString("encrypt_passphrase_locked"));
  QCOMPARE(h.backend->exports,0);QCOMPARE(h.state(id),QString("reviewing"));
  // The window's Upload, with the toggle on (the destination's setting), is refused the same way.
  windowUpload(h,id);QVERIFY(refusedBeforeExport(h,id,"passphrase isn't loaded"));
  QVERIFY(!h.rec("cancel",{{"id",id}}).error);
 }
 // The export in flight keeps the choice it was admitted with: Encrypt turned on during a plain
 // upload's export doesn't encrypt that upload.
 void inFlightUploadKeepsItsAdmittedChoice(){
  Harness h(false);uploadRecordings(h,QJsonObject{{"mode","off"}});encryptable(h);PUTGD_TRY_VERIFY(h.operations->ready());
  const auto id=reviewing(h);QVERIFY(!id.isEmpty());
  h.backend->deferExports=true;windowUpload(h,id);PUTGD_TRY_COMPARE(h.state(id),QString("exporting"));
  h.backend->sink({{"id",id},{"event","encrypt"},{"on",true}});
  PUTGD_TRY_COMPARE(h.backend->pendingExports.size(),1);h.backend->pendingExports.takeFirst()();
  Operation op;QVERIFY(settled(h,id,op));QCOMPARE(op.stateName(),QString("completed"));QVERIFY(!op.items.value(0).encrypted());QCOMPARE(h.provider->uploads.load(),1);
 }
 // Try again keeps the choice the failed upload was admitted with, from the toggle too: encrypted
 // by the toggle, failed, toggle turned off, Try again uploads encrypted.
 // Try again after a failed recording.upload with encrypt true uploads encrypted, the toggle off.
 void retryOfAnEncryptRequestStaysEncrypted(){
  Harness h(false);uploadRecordings(h,QJsonObject{{"mode","off"}});encryptable(h);PUTGD_TRY_VERIFY(h.operations->ready());
  const auto id=reviewing(h);QVERIFY(!id.isEmpty());
  h.backend->failExport=true;QVERIFY(!h.rec("upload",{{"id",id},{"revision",1},{"encrypt",true}}).error);
  PUTGD_TRY_COMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("failed"));QCOMPARE(h.state(id),QString("reviewing"));
  h.backend->failExport=false;windowUpload(h,id,"retryExportRequested");
  Operation op;QVERIFY(settled(h,id,op));QCOMPARE(op.stateName(),QString("completed"));QVERIFY(op.items.value(0).encrypted());QCOMPARE(h.provider->uploads.load(),1);QVERIFY(noToggleCommands(h));
 }
 // The review's Encrypt toggle comes with any upload route, even to a destination called "local".
 // The recording's destination takes files up to 1 000 bytes and the export is larger. The review is told the
 // limit and the other saved destination before Upload; after the export the exact file is checked before
 // anything is sent: refused, it names the size, the limit and Roomy, and keeps the export; Upload to Roomy
 // then sends that export (no second one), and the operation, its route and History move there.
 // Sol A27 (security): an encrypted recording on an image host that needs a passphrase follows its Other uploads link
 // only with that rule. The link encrypts with a key only, so recording.upload is refused before any export.
 void encryptedRecordingFollowingTheLinkKeepsThePassphraseRule(){
  Harness h(false);encryptable(h);PUTGD_TRY_VERIFY(h.operations->ready());
  auto host=std::make_shared<OpaqueProvider>();host->acceptedTypes={"png","gif"};h.registry.add("imghost",host);
  auto doc=h.settings.snapshot().document;auto profiles=doc["profiles"].toArray();
  auto files=profiles[0].toObject();files["encrypt"]=QJsonObject{{"mode","on"}};profiles[0]=files;
  auto pics=files;pics["id"]="pics";pics["label"]="Pics";pics["provider"]="imghost";pics["otherUploads"]="test";
  pics["encrypt"]=QJsonObject{{"mode","passphrase"},{"passphraseCredentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}};
  profiles.append(pics);doc["profiles"]=profiles;
  auto actions=doc["actions"].toObject();auto route=actions["region"].toObject();route["shortcut"]="";route["destination"]="upload";route["profileId"]="pics";actions["record"]=route;doc["actions"]=actions;
  QVERIFY(h.settings.save(doc,h.settings.revision()));
  const auto id=reviewing(h);QVERIFY(!id.isEmpty());
  const auto refused=h.rec("upload",{{"id",id},{"revision",1},{"encrypt",true}});
  QCOMPARE(refused.error.code,QString("encrypt_passphrase_required"));
  QCOMPARE(h.backend->exports,0);QCOMPARE(h.provider->uploads.load(),0);QCOMPARE(host->uploads.load(),0);QCOMPARE(h.state(id),QString("reviewing"));
  // The review's own Upload with the destination's default Encrypt is refused the same way, with the reason shown.
  windowUpload(h,id);QVERIFY(refusedBeforeExport(h,id,QStringLiteral("encrypts with a passphrase")));
 }
 // CodeRabbit: whether the image host can encrypt is read from the destination the recording accepted, as the rest of
 // the route. A destination edited during review to one that can encrypt doesn't drop the link: the clip still goes,
 // encrypted, to the linked destination, not refused and never to the image host.
 void encryptedRecordingFollowsTheAcceptedDestinationsLink(){
  Harness h(false);encryptable(h);PUTGD_TRY_VERIFY(h.operations->ready());
  auto host=std::make_shared<OpaqueProvider>();host->acceptedTypes={"png","mp4"};h.registry.add("imghost",host);
  auto doc=h.settings.snapshot().document;auto profiles=doc["profiles"].toArray();
  auto files=profiles[0].toObject();files["encrypt"]=QJsonObject{{"mode","on"}};profiles[0]=files;
  auto pics=files;pics["id"]="pics";pics["label"]="Pics";pics["provider"]="imghost";pics["otherUploads"]="test";pics.remove("encrypt");
  profiles.append(pics);doc["profiles"]=profiles;
  auto actions=doc["actions"].toObject();auto route=actions["region"].toObject();route["shortcut"]="";route["destination"]="upload";route["profileId"]="pics";actions["record"]=route;doc["actions"]=actions;
  QVERIFY(h.settings.save(doc,h.settings.revision()));
  const auto id=reviewing(h);QVERIFY(!id.isEmpty());
  // During review, Pics becomes a destination of a type that can encrypt and takes every file.
  doc=h.settings.snapshot().document;profiles=doc["profiles"].toArray();
  for(int i=0;i<profiles.size();++i)if(profiles[i].toObject()["id"]=="pics"){auto edited=profiles[i].toObject();edited["provider"]=profiles[0].toObject()["provider"];edited.remove("otherUploads");profiles[i]=edited;}
  doc["profiles"]=profiles;const auto edited=h.settings.save(doc,h.settings.revision());QVERIFY2(!edited.error,qPrintable(edited.error.message));
  const auto uploaded=h.rec("upload",{{"id",id},{"revision",1},{"encrypt",true}});QVERIFY2(!uploaded.error,qPrintable(uploaded.error.message));
  Operation op;QVERIFY(settled(h,id,op));QCOMPARE(op.stateName(),QString("completed"));
  QCOMPARE(op.destination.profileId,QString("test"));QVERIFY(op.items.value(0).encrypted());
  QCOMPARE(h.provider->uploads.load(),1);QCOMPARE(host->uploads.load(),0);
 }
 // #4297: encrypted over the inline limit, a clip goes out as a page with a data file beside it. A destination whose
 // links can't serve the two refuses it once the exported size is known, before anything is admitted: the review comes
 // back with the reason and the destination that can, and an Upload there sends the kept export.
 void encryptedClipItsDestinationCantServeKeepsTheReview(){
  Harness h(false);uploadRecordings(h,QJsonObject{{"mode","on"}});encryptable(h);h.operations->setEncryptLimitsForTesting(1024,1LL<<30);PUTGD_TRY_VERIFY(h.operations->ready());
  auto roomy=std::make_shared<OpaqueProvider>();roomy->encryptable=true;roomy->encryptSplit=true;h.registry.add("roomyhost",roomy);
  auto doc=h.settings.snapshot().document;auto profiles=doc["profiles"].toArray();
  auto other=profiles[0].toObject();other["id"]="roomy";other["label"]="Roomy";other["provider"]="roomyhost";profiles.append(other);doc["profiles"]=profiles;
  QVERIFY(h.settings.save(doc,h.settings.revision()));
  const auto id=reviewing(h);QVERIFY(!id.isEmpty());QVERIFY(h.backend->exportBytes.size()>1024);
  windowUpload(h,id);
  PUTGD_TRY_COMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("failed"));
  QCOMPARE(h.state(id),QString("reviewing"));PUTGD_TRY_VERIFY(h.backend->log.contains("raise"));
  const auto raised=h.backend->lastControlParams;
  QCOMPARE(raised["code"].toString(),QString("encrypt_split_unavailable"));QVERIFY(!raised["retry"].toBool(true));
  QVERIFY2(raised["error"].toString().endsWith("You can upload it to Roomy instead."),qPrintable(raised["error"].toString()));
  QCOMPARE(raised["export"].toObject()["bytes"].toInt(),int(h.backend->exportBytes.size()));
  QCOMPARE(h.provider->uploads.load(),0);
  // The destination chosen in the review gets the same export, encrypted.
  h.backend->sink({{"id",id},{"event","uploadRequested"},{"revision",1},{"profileId","roomy"}});
  Operation op;QVERIFY(settled(h,id,op));QCOMPARE(op.stateName(),QString("completed"));
  QCOMPARE(op.destination.profileId,QString("roomy"));QVERIFY(op.items.value(0).encrypted());
  QCOMPARE(h.backend->exports,1);QCOMPARE(roomy->uploads.load(),2);QCOMPARE(h.provider->uploads.load(),0);
 }
 // #3607: a slow first capability probe gets its own longer deadline, reports
 // an honest timeout/failure message instead of "not available on this
 // installation", skips redundant microphone probing on probe failure, and
 // retries immediately on the next explicit request while keeping definitive
 // unavailability and passive scroll capability polls cached.
 void capabilityProbeTimeoutIsHonestAndRetriesImmediately(){
  QVERIFY(recording::helperProbeMs>recording::helperStartupMs);
  QVERIFY(scroll::helperProbeMs>scroll::helperStartupMs);
  QVERIFY(LocalServer::replyDeadlineMs("recording.prepare")>=recording::helperProbeMs+recording::helperStartupMs+15000);
  QVERIFY(LocalServer::replyDeadlineMs("recording.capabilities")>=recording::helperProbeMs+recording::helperStartupMs+15000);
  QVERIFY(LocalServer::replyDeadlineMs("recording.microphones")>=recording::helperProbeMs+recording::helperStartupMs+15000);
  QVERIFY(LocalServer::replyDeadlineMs("action.invoke")>=scroll::helperProbeMs+scroll::helperStartupMs+scroll::helperCommandMs+15000);
  QVERIFY(LocalServer::replyDeadlineMs("scroll.prepare")>=scroll::helperProbeMs+scroll::helperStartupMs+scroll::helperCommandMs+15000);
  QVERIFY(LocalServer::replyDeadlineMs("scroll.capabilities")>=scroll::helperProbeMs+15000);

  auto writeScript=[](const QString& path,const QByteArray& body){
   QFile f(path);if(!f.open(QIODevice::WriteOnly|QIODevice::Truncate))return false;
   if(f.write(body)!=body.size())return false;
   f.close();
   return f.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner);
  };
  const QByteArray okCaps=R"({"available":true,"targets":["region","monitor"],"formats":["mp4"],"codecs":{"mp4":["h264"]},"audio":{"system":true,"microphone":true},"overlayExclusion":{}})";
  const QByteArray noEncCaps=R"({"available":false,"reason":"h264_encoder_unusable","message":"No H.264 encoder works.","targets":[],"formats":[],"codecs":{},"audio":{"system":false,"microphone":false},"overlayExclusion":{}})";
  const QByteArray okScroll=R"({"available":true,"injector":"xtest","frames":"ximagesrc","selection":"helper","maxHeight":60000})";
  const QString recTimedOut=putgd::strings::resident::recording_helper_backend::probe_timed_out();
  const QString recFailed=putgd::strings::resident::recording_helper_backend::probe_failed();
  const QString scrollTimedOut=putgd::strings::resident::scroll_helper_backend::probe_timed_out();

  // 1. Slow first probe (> startupMs, < probeMs) succeeds on the first try.
  {
   Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
   const QString script=h.dir.filePath("slow-ok-probe.sh");
   QVERIFY(writeScript(script,"#!/bin/sh\nsleep 0.25\nprintf '%s\\n' '"+okCaps+"'\n"));
   auto realBackend=std::make_unique<RecordingHelperBackend>(script);
   realBackend->setTimeouts(100,putgd::test::scaled(1000),putgd::test::scaled(1000),putgd::test::scaled(1000));
   realBackend->setProbeMs(putgd::test::scaled(3000));
   h.operations->setRecordingBackend(std::move(realBackend));
   const auto caps=h.rec("capabilities");
   QVERIFY2(!caps.error,qPrintable(caps.error.message));
   QVERIFY(caps.result["available"].toBool());
  }

  // 2. Timed-out probe reports honest message/reason (including capabilities & microphones), skips --microphones, and retries immediately.
  {
   Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
   const QString script=h.dir.filePath("timeout-then-ok.sh");
   const QString log=h.dir.filePath("calls.log");
   const QString countFile=h.dir.filePath("count");
   const QByteArray body="#!/bin/sh\nprintf '%s\\n' \"${1:-session}\" >> '"+log.toUtf8()+"'\n"
    "if [ \"$1\" = \"--capabilities\" ]; then\n"
    "  n=$(cat '"+countFile.toUtf8()+"' 2>/dev/null || echo 0)\n"
    "  n=$((n+1)); printf '%s' \"$n\" > '"+countFile.toUtf8()+"'\n"
    "  if [ \"$n\" -le 3 ]; then exec sleep 30; fi\n"
    "  printf '%s\\n' '"+okCaps+"'\n"
    "  exit 0\n"
    "fi\n"
    "exit 0\n";
   QVERIFY(writeScript(script,body));
   auto realBackend=std::make_unique<RecordingHelperBackend>(script);
   realBackend->setTimeouts(putgd::test::scaled(1000),putgd::test::scaled(1000),putgd::test::scaled(1000),putgd::test::scaled(1000));
   realBackend->setProbeMs(putgd::test::scaled(500));
   h.operations->setRecordingBackend(std::move(realBackend));

   const auto first=h.rec("prepare",{{"target",region()},{"format","mp4"},{"audio",QJsonObject{{"microphone",true}}}});
   QCOMPARE(first.error.code,QString("recording_unavailable"));
   QCOMPARE(first.error.details["reason"].toString(),QString("recording_probe_timeout"));
   QCOMPARE(first.error.message,recTimedOut);
   QVERIFY(!first.error.message.contains("not available on this installation"));

   const auto caps=h.rec("capabilities");
   QVERIFY2(!caps.error,qPrintable(caps.error.message));
   QCOMPARE(caps.result["reason"].toString(),QString("recording_probe_timeout"));
   QCOMPARE(caps.result["audio"].toObject()["microphoneReason"].toString(),QString("recording_probe_timeout"));
   QCOMPARE(caps.result["audio"].toObject()["microphoneMessage"].toString(),recTimedOut);

   const auto mics=h.rec("microphones");
   QVERIFY2(!mics.error,qPrintable(mics.error.message));
   QVERIFY(!mics.result["available"].toBool());
   QCOMPARE(mics.result["reason"].toString(),QString("recording_probe_timeout"));
   QCOMPARE(mics.result["message"].toString(),recTimedOut);
   {QFile f(log);QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(QString::fromUtf8(f.readAll()).trimmed(),QString("--capabilities\n--capabilities\n--capabilities"));}

   // Immediate retry does not serve the timed-out result from cache.
   const auto second=h.rec("prepare",{{"target",region()},{"format","mp4"}});
   QVERIFY2(!second.error,qPrintable(second.error.message));
   const auto id=second.result["recordingId"].toString();
   QVERIFY(!id.isEmpty());
   (void)h.rec("cancel",{{"id",id}});
   PUTGD_TRY_COMPARE(h.operations->diagnostics()["activeOperations"].toInt(),0);
  }

  // 3. Crashed probe reports honest message and retries; definitive unavailability stays cached.
  {
   Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
   const QString script=h.dir.filePath("fail-then-unavail.sh");
   const QString countFile=h.dir.filePath("count2");
   const QByteArray body="#!/bin/sh\n"
    "n=$(cat '"+countFile.toUtf8()+"' 2>/dev/null || echo 0)\n"
    "n=$((n+1)); printf '%s' \"$n\" > '"+countFile.toUtf8()+"'\n"
    "if [ \"$n\" -eq 1 ]; then exit 1; fi\n"
    "printf '%s\\n' '"+noEncCaps+"'\n";
   QVERIFY(writeScript(script,body));
   auto realBackend=std::make_unique<RecordingHelperBackend>(script);
   realBackend->setProbeMs(putgd::test::scaled(2000));
   h.operations->setRecordingBackend(std::move(realBackend));

   const auto first=h.rec("prepare",{{"target",region()},{"format","mp4"}});
   QCOMPARE(first.error.code,QString("recording_unavailable"));
   QCOMPARE(first.error.details["reason"].toString(),QString("recording_probe_failed"));
   QCOMPARE(first.error.message,recFailed);

   const auto second=h.rec("prepare",{{"target",region()},{"format","mp4"}});
   QCOMPARE(second.error.code,QString("recording_unavailable"));
   QCOMPARE(second.error.details["reason"].toString(),QString("h264_encoder_unusable"));
   QCOMPARE(second.error.message,QString("No H.264 encoder works."));

   // Definitive unavailability stays cached for failedProbeCacheMs (no third spawn).
   const auto third=h.rec("prepare",{{"target",region()},{"format","mp4"}});
   QCOMPARE(third.error.details["reason"].toString(),QString("h264_encoder_unusable"));
   {QFile f(countFile);QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(f.readAll().trimmed(),QByteArray("2"));}
  }

  // 4. Scroll probe timeout reports honest message, doesn't loop on passive capabilities, retries on explicit command.
  {
   Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
   const QString script=h.dir.filePath("scroll-timeout-then-ok.sh");
   const QString countFile=h.dir.filePath("scroll-count");
   const QByteArray body="#!/bin/sh\n"
    "n=$(cat '"+countFile.toUtf8()+"' 2>/dev/null || echo 0)\n"
    "n=$((n+1)); printf '%s' \"$n\" > '"+countFile.toUtf8()+"'\n"
    "if [ \"$n\" -eq 1 ]; then exec sleep 30; fi\n"
    "printf '%s\\n' '"+okScroll+"'\n";
   QVERIFY(writeScript(script,body));
   auto scrollBackend=std::make_unique<ScrollHelperBackend>(script);
   scrollBackend->setProbeMs(putgd::test::scaled(500));
   h.operations->setScrollBackend(std::move(scrollBackend));

   const auto first=call(*h.server,"scroll.prepare",{{"rect",QJsonArray{0,0,200,200}}});
   QCOMPARE(first.error.code,QString("scroll_unavailable"));
   QCOMPARE(first.error.details["reason"].toString(),QString("scroll_probe_timeout"));
   QCOMPARE(first.error.message,scrollTimedOut);

   // Passive capabilities() must respect failedProbeCacheMs and not respawn the probe.
   auto readCount=[&]{QFile f(countFile);return f.open(QIODevice::ReadOnly)?f.readAll().trimmed():QByteArray();};
   QCOMPARE(h.operations->scroll().capabilities()["reason"].toString(),QString("scroll_probe_timeout"));
   PUTGD_COMPARE_STEADY(readCount(),QByteArray("1"),50);

   // Explicit scroll.capabilities retries immediately and succeeds.
   const auto second=call(*h.server,"scroll.capabilities",{});
   QVERIFY2(!second.error,qPrintable(second.error.message));
   QVERIFY(second.result["available"].toBool());
   QCOMPARE(readCount(),QByteArray("2"));
  }
 }
 // Another destination that can't take this upload is refused before the export, with the reason, and
 // the operation stays bound to its own destination.
 // Sol R1 S2/S3: cancelling an in-progress saveCopy through recording.review cancelExport
 // is allowed while exporting and returns the recording cleanly to review without a failure
 // or retry banner.
 // Save a copy over an existing file, when the new one can't be written whole: the old file stays as it was.
 void failedCopyKeepsTheFileItWouldReplace(){
  Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());const auto id=reviewing(h);QVERIFY(!id.isEmpty());
  const auto folder=h.dir.filePath("clips"),target=folder+"/holiday.mp4";QVERIFY(QDir().mkpath(folder));
  const QByteArray old="the clip that was here before";{QFile f(target);QVERIFY(f.open(QIODevice::WriteOnly));QCOMPARE(f.write(old),old.size());}
  // Same-filesystem saves rename atomically without writing bytes; force the cross-filesystem
  // copy path so the file-size limit exercises a full destination disk mid-copy.
  h.operations->recording().setSaveCopyHooksForTesting([](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;});
  // Files stop growing at half the clip's size, as they do on a full disk.
  h.backend->exportBytes=QByteArray(4<<20,'r');std::optional<FileSizeLimit> full;h.backend->onExported=[&]{full.emplace(2<<20);};
  QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",target},{"overwrite",true}}).error);PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  QVERIFY(full&&full->set);full.reset();
  QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("failed"));
  {QFile f(target);QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(f.readAll(),old);}
  QCOMPARE(QDir(folder).entryList(QDir::Files|QDir::Hidden),QStringList{"holiday.mp4"});
  // With room again the same request replaces it, and saving to a fresh path also works.
  h.backend->onExported={};
  const QString freshCopy=folder+"/fresh.mp4";
  QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",freshCopy}}).error);PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  {QFile f(freshCopy);QVERIFY(f.open(QIODevice::ReadOnly));QVERIFY(f.readAll()==h.backend->exportBytes);}
  QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",target},{"overwrite",true}}).error);PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  {QFile f(target);QVERIFY(f.open(QIODevice::ReadOnly));QVERIFY(f.readAll()==h.backend->exportBytes);}
  struct stat replacedSt{};
  QCOMPARE(::stat(QFile::encodeName(target).constData(),&replacedSt),0);
  QCOMPARE(replacedSt.st_mode&mode_t(0777),mode_t(0600));
  QCOMPARE(QDir(folder).entryList(QDir::Files|QDir::Hidden),QStringList({"fresh.mp4","holiday.mp4"}));
  QVERIFY(QDir(h.backend->staging).entryList(QStringList{"export-*.mp4"},QDir::Files).isEmpty());
 }
 // #3749: Clear history never deletes files on disk or breaks access to an active
 // recording in review (including after failed saveCopy/export) or a recording/screenshot
 // whose local save failed with its only copy still in artifacts/<opId>/.
 void clearHistoryPreservesActiveRecordingAndUnsavedLocalCopies(){
  Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
  ErrorLog errors(*h.operations);h.server->setErrorLog(&errors);
  // 1. Recording stopped in review whose saveCopy fails (unwritable path) and whose
  // staged clip lives under data/recording/<id>/.
  const auto reviewId=reviewing(h);QVERIFY(!reviewId.isEmpty());
  const QString stagedClip=h.dir.filePath("data/recording/"+reviewId+"/clip.mkv");
  QVERIFY(QDir().mkpath(QFileInfo(stagedClip).absolutePath()));
  const QByteArray rawClip="synthetic-raw-recording-bytes";
  {QFile f(stagedClip);QVERIFY(f.open(QIODevice::WriteOnly));QCOMPARE(f.write(rawClip),rawClip.size());}
  const QString blockedFile=h.dir.filePath("blocked-save-target");
  {QFile f(blockedFile);QVERIFY(f.open(QIODevice::WriteOnly));f.write("blocker");}
  QVERIFY(!h.rec("saveCopy",{{"id",reviewId},{"path",blockedFile+"/out.mp4"}}).error);
  PUTGD_TRY_COMPARE(h.state(reviewId),QString("reviewing"));
  QCOMPARE(h.rec("inspect",{{"id",reviewId}}).result["lastExport"].toObject()["status"].toString(),QString("failed"));
  // Clear history while the failed-saveCopy recording is still in review.
  QVERIFY(!call(*h.server,"history.clear",{}).error);
  // (a) Staged clip is untouched on disk.
  {QFile f(stagedClip);QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(f.readAll(),rawClip);}
  // (b) Recording stays in review, its operation row stays, and Save Copy still works.
  QCOMPARE(h.state(reviewId),QString("reviewing"));
  {HistoryStore journal(h.operations->databasePath());QCOMPARE(journal.operation(reviewId).stateName(),QString("recording"));}
  const QString goodCopy=h.dir.filePath("saved-after-clear.mp4");
  QVERIFY(!h.rec("saveCopy",{{"id",reviewId},{"path",goodCopy}}).error);
  PUTGD_TRY_COMPARE(h.state(reviewId),QString("reviewing"));
  {QFile f(goodCopy);QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(f.readAll(),h.backend->exportBytes);}

  // Finish the first review cleanly before starting a second recording against a blocked archive.
  QVERIFY(!h.rec("cancel",{{"id",reviewId}}).error);
  PUTGD_TRY_COMPARE(h.operations->diagnostics()["activeOperations"].toInt(),0);

  // 2. Recording submitted via Upload in local-only mode whose LocalArchive::save fails
  // (archive root replaced by a regular file): artifacts/<id>/<artifactId> is its only copy.
  const QString archivePath=h.dir.filePath("archive");
  QDir(archivePath).removeRecursively();
  {QFile f(archivePath);QVERIFY(f.open(QIODevice::WriteOnly));f.write("not-a-directory");}
  const auto failedRecId=reviewing(h);QVERIFY(!failedRecId.isEmpty());
  QVERIFY(!h.rec("upload",{{"id",failedRecId},{"revision",1}}).error);
  Operation failedRecOp;QVERIFY(settled(h,failedRecId,failedRecOp));
  QCOMPARE(failedRecOp.stateName(),QString("failed"));
  QCOMPARE(failedRecOp.items.size(),1);
  QCOMPARE(failedRecOp.items[0].local.status,QString("failed"));
  const QString recSpoolPath=failedRecOp.items[0].artifact.path;
  QVERIFY(QFile::exists(recSpoolPath));

  // 3. Screenshot captured in local-only mode whose LocalArchive::save also fails:
  // artifacts/<id>/<artifactId> is its only copy on the computer.
  QImage shot(64,48,QImage::Format_RGB32);shot.fill(QColor(12,120,210));
  h.source.payload={};h.source.payload.kind="image";h.source.payload.image=shot;
  const auto shotInvoked=call(*h.server,"action.invoke",{{"action","region"}});
  QVERIFY2(!shotInvoked.error,qPrintable(shotInvoked.error.message));
  const auto failedShotId=shotInvoked.result["operationId"].toString();
  Operation failedShotOp;QVERIFY(settled(h,failedShotId,failedShotOp));
  QCOMPARE(failedShotOp.stateName(),QString("failed"));
  QCOMPARE(failedShotOp.items.size(),1);
  QCOMPARE(failedShotOp.items[0].local.status,QString("failed"));
  const QString shotSpoolPath=failedShotOp.items[0].artifact.path;
  QVERIFY(QFile::exists(shotSpoolPath));

  // Wait for both local_save errors to land in Error log before clearing history.
  auto findError=[&](const QString& opId){
   const auto page=call(*h.server,"errors.list",{{"operationId",opId}}).result;
   const auto entries=page["entries"].toArray();
   return entries.isEmpty()?QJsonObject{}:entries.first().toObject();
  };
  PUTGD_TRY_VERIFY(!findError(failedRecId).isEmpty());
  PUTGD_TRY_VERIFY(!findError(failedShotId).isEmpty());

  // Clear history now.
  QVERIFY(!call(*h.server,"history.clear",{}).error);

  // (a) Both spool files are still intact on disk with exact bytes.
  {QFile f(recSpoolPath);QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(f.readAll(),h.backend->exportBytes);}
  QVERIFY(QFile::exists(shotSpoolPath));
  // (b) Both operations rows survive and Error log still offers Retry, which saves both files
  // once the archive folder is writable again.
  QVERIFY(QFile::remove(archivePath));
  QVERIFY(QDir().mkpath(archivePath));
  for(const QString& opId:{failedRecId,failedShotId}){
   const auto entry=findError(opId);
   QVERIFY(!entry.isEmpty());
   QVERIFY2(entry["nextSteps"].toArray().contains(QJsonValue(QString("retry"))),qPrintable(opId));
   QVERIFY2(entry["nextSteps"].toArray().contains(QJsonValue(QString("save_diagnostics"))),qPrintable(opId));
   const auto retried=call(*h.server,"errors.act",{{"id",entry["id"]},{"action","retry"}});
   QVERIFY2(!retried.error,qPrintable(retried.error.message));
   HistoryStore journal(h.operations->databasePath());
   PUTGD_TRY_COMPARE(journal.operation(opId).items[0].local.status,QString("saved"));
   QVERIFY(QFile::exists(journal.operation(opId).items[0].local.path));
  }
 }
 // #3981: an export that advances exportFraction is never cut off by the stall
 // limit; an export with no or frozen progress times out, keeps the clip, holds
 // new exports until lateResult arrives, cancel still works mid-export, and
 // ordinary commands (stop) keep their fixed deadlines.
 void exportStallLimitFollowsProgress(){
  QCOMPARE(recording::helperExportMs,300000);
  Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
  const QString script=h.dir.filePath("fake-export-helper.py");
  const QString modeFile=h.dir.filePath("mode.txt");
  const QString releaseFile=h.dir.filePath("release.txt");
  const int stallMs=putgd::test::scaled(800);
  const double stepSec=double(stallMs)/10000.0;
  const QByteArray py=R"PY(#!/usr/bin/env python3
import json, os, sys, threading, time
MODE_FILE = sys.argv[1]
RELEASE_FILE = sys.argv[2]
STEP_SEC = float(sys.argv[3])
if len(sys.argv) > 4 and sys.argv[4] == "--capabilities":
    print(json.dumps({"available": True, "targets": ["region"], "formats": ["mp4"], "codecs": {"mp4": ["h264"]}, "audio": {"system": False, "microphone": False}, "overlayExclusion": {}}), flush=True)
    sys.exit(0)
seq = 0
lock = threading.Lock()
env = {}
def send(kind, payload):
    global seq
    with lock:
        seq += 1
        frame = {"version": 1, "type": kind, "sequence": str(seq), "payload": payload}
        sys.stdout.write(json.dumps(frame, separators=(",", ":")) + "\n")
        sys.stdout.flush()
def ok(req_id, res):
    send("commandResult", {**env, "requestId": req_id, "ok": True, "result": res})
def progress(frac):
    send("event", {**env, "event": "progress", "exportFraction": frac})
def read_mode():
    try:
        return open(MODE_FILE, "r", encoding="utf-8").read().strip()
    except OSError:
        return "progress"
cancel_ev = threading.Event()
def run_export(req_id, out_path):
    mode = read_mode()
    if mode == "progress":
        for i in range(1, 16):
            if cancel_ev.is_set():
                return
            time.sleep(STEP_SEC)
            progress(i / 15.0)
        with open(out_path, "wb") as f:
            f.write(b"long-export-ok")
        ok(req_id, {"bytes": 14, "durationUs": 6000000})
    elif mode == "stall_silent":
        while not cancel_ev.is_set() and not os.path.exists(RELEASE_FILE):
            time.sleep(0.02)
        if not cancel_ev.is_set():
            ok(req_id, {"bytes": 0, "durationUs": 6000000})
    elif mode == "stall_frozen":
        progress(0.42)
        toggle = False
        while not cancel_ev.is_set() and not os.path.exists(RELEASE_FILE):
            time.sleep(STEP_SEC)
            progress(0.41 if toggle else 0.42)
            toggle = not toggle
        if not cancel_ev.is_set():
            ok(req_id, {"bytes": 0, "durationUs": 6000000})
    elif mode == "cancel_forever":
        i = 1
        while not cancel_ev.is_set():
            time.sleep(STEP_SEC)
            progress(min(0.99, i * 0.05))
            i += 1
for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    p = msg["payload"]
    if kind == "bootstrap":
        env = {"role": p["role"], "nonce": p["nonce"], "generation": p["generation"]}
        send("ready", {**env, "build": p["build"]})
    elif kind == "shutdown":
        cancel_ev.set()
        sys.exit(0)
    elif kind == "command":
        cmd = p["command"]
        rid = p["requestId"]
        params = p["params"]
        if cmd == "prepare":
            ok(rid, {"canvas": [1280, 720]})
        elif cmd == "start":
            ok(rid, {"encoder": "fake", "audioEncoder": ""})
        elif cmd == "stop":
            if read_mode() == "stop_with_progress":
                def spam():
                    i = 1
                    while not cancel_ev.is_set():
                        time.sleep(STEP_SEC)
                        progress(min(0.99, i * 0.05))
                        i += 1
                threading.Thread(target=spam, daemon=True).start()
            else:
                ok(rid, {"durationUs": 6000000, "canvas": [1280, 720], "audioSources": {"system": False, "microphone": False}})
        elif cmd == "export":
            threading.Thread(target=run_export, args=(rid, params["output"]), daemon=True).start()
        elif cmd == "cancel":
            cancel_ev.set()
            ok(rid, {})
        else:
            ok(rid, {})
)PY";
  const QString wrapper=h.dir.filePath("fake-export-helper.sh");
  {QFile f(script);QVERIFY(f.open(QIODevice::WriteOnly|QIODevice::Truncate));QCOMPARE(f.write(py),py.size());}
  const QByteArray sh="#!/bin/sh\nexec python3 '"+script.toUtf8()+"' '"+modeFile.toUtf8()+"' '"+releaseFile.toUtf8()+"' '"+QByteArray::number(stepSec,'f',4)+"' \"$@\"\n";
  {QFile f(wrapper);QVERIFY(f.open(QIODevice::WriteOnly|QIODevice::Truncate));QCOMPARE(f.write(sh),sh.size());QVERIFY(f.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));}
  auto writeText=[](const QString& path,const QByteArray& text){QFile f(path);return f.open(QIODevice::WriteOnly|QIODevice::Truncate)&&f.write(text)==text.size();};

  auto realBackend=std::make_unique<RecordingHelperBackend>(wrapper);
  realBackend->setTimeouts(putgd::test::scaled(3000),stallMs,putgd::test::scaled(3000),stallMs);
  realBackend->setProbeMs(putgd::test::scaled(3000));
  h.operations->setRecordingBackend(std::move(realBackend));

  // Prepare -> start -> stop into reviewing.
  QVERIFY(writeText(modeFile,"progress"));
  const auto id=h.prepareReady();QVERIFY(!id.isEmpty());
  QVERIFY(!h.rec("start",{{"id",id}}).error);
  QCOMPARE(h.rec("stop",{{"id",id}}).result["state"].toString(),QString("reviewing"));

  // 1. Progress beyond stallMs (~1.5 * stallMs total) succeeds.
  const QString okCopy=h.dir.filePath("long-ok.mp4");
  QVERIFY2(!h.rec("saveCopy",{{"id",id},{"path",okCopy}}).error,"progressing export starts");
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(h.state(id),QString("reviewing"),10000);
  {
   const auto last=h.rec("inspect",{{"id",id}}).result["lastExport"].toObject();
   QVERIFY2(last["status"].toString()=="saved",qPrintable(QJsonDocument(last).toJson(QJsonDocument::Compact)));
  }
  {QFile f(okCopy);QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(f.readAll(),QByteArray("long-export-ok"));}

  // 2. No progress times out with recording_helper_timeout; second export refused until lateResult arrives.
  QFile::remove(releaseFile);
  QVERIFY(writeText(modeFile,"stall_silent"));
  const QString stallCopy=h.dir.filePath("stall.mp4");
  QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",stallCopy}}).error);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(h.state(id),QString("reviewing"),10000);
  {
   const auto last=h.rec("inspect",{{"id",id}}).result["lastExport"].toObject();
   QCOMPARE(last["status"].toString(),QString("failed"));
   QCOMPARE(last["error"].toObject()["code"].toString(),QString("recording_helper_timeout"));
  }
  QCOMPARE(h.rec("saveCopy",{{"id",id},{"path",h.dir.filePath("blocked.mp4")}}).error.code,QString("recording_state"));
  // Let the helper emit its late commandResult; RecordingService clears helperExporting.
  QVERIFY(writeText(releaseFile,"go"));
  QVERIFY(writeText(modeFile,"progress"));
  QVERIFY(putgd::test::waitFor([&]{return !h.rec("saveCopy",{{"id",id},{"path",h.dir.filePath("after-late.mp4")}}).error;},10000));
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(h.state(id),QString("reviewing"),10000);
  {
   const auto last=h.rec("inspect",{{"id",id}}).result["lastExport"].toObject();
   QVERIFY2(last["status"].toString()=="saved",qPrintable(QJsonDocument(last).toJson(QJsonDocument::Compact)));
  }

  // 3. Frozen / non-increasing exportFraction (0.42, 0.41, 0.42...) still times out.
  QFile::remove(releaseFile);
  QVERIFY(writeText(modeFile,"stall_frozen"));
  QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",h.dir.filePath("frozen.mp4")}}).error);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(h.state(id),QString("reviewing"),10000);
  {
   const auto last=h.rec("inspect",{{"id",id}}).result["lastExport"].toObject();
   QCOMPARE(last["status"].toString(),QString("failed"));
   QCOMPARE(last["error"].toObject()["code"].toString(),QString("recording_helper_timeout"));
  }
  QVERIFY(writeText(releaseFile,"go"));
  QVERIFY(writeText(modeFile,"cancel_forever"));
  QVERIFY(putgd::test::waitFor([&]{return !h.rec("saveCopy",{{"id",id},{"path",h.dir.filePath("cancel-me.mp4")}}).error;},10000));

  // 4. Cancel works cleanly during a long progressing export past stallMs.
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(h.rec("inspect",{{"id",id}}).result["progress"].toObject()["exportFraction"].toDouble()>=0.60,10000);
  const auto cancelled=h.rec("cancel",{{"id",id}});
  QVERIFY2(!cancelled.error,qPrintable(cancelled.error.message));
  QCOMPARE(cancelled.result["state"].toString(),QString("cancelled"));
  PUTGD_TRY_COMPARE(h.operations->diagnostics()["activeOperations"].toInt(),0);

  // 5. Ordinary commands (stop) keep their fixed deadline even if progress events arrive.
  QVERIFY(writeText(modeFile,"stop_with_progress"));
  const auto id2=h.prepareReady();QVERIFY(!id2.isEmpty());
  QVERIFY(!h.rec("start",{{"id",id2}}).error);
  const auto stopped=h.rec("stop",{{"id",id2}});
  QCOMPARE(stopped.error.code,QString("recording_helper_timeout"));
  PUTGD_TRY_COMPARE(h.operations->diagnostics()["activeOperations"].toInt(),0);
 }
 // Same-filesystem saveCopy renames in O(1) (preserving the inode), enforces
 // replace=false without touching an existing destination or deleting source,
 // atomically replaces on replace=true, and sets 0600 permissions.
 void sameFsPlaceCopySemantics(){
  QTemporaryDir temp;QVERIFY(temp.isValid());
  auto writeFile=[](const QString& path,const QByteArray& data,QFileDevice::Permissions perms){
   QFile f(path);
   if(!f.open(QIODevice::WriteOnly|QIODevice::Truncate))return false;
   if(f.write(data)!=data.size())return false;
   f.close();
   return f.setPermissions(perms);
  };
  auto readFile=[](const QString& path){
   QFile f(path);
   return f.open(QIODevice::ReadOnly)?f.readAll():QByteArray();
  };
  const auto perms640=QFile::ReadOwner|QFile::WriteOwner|QFile::ReadGroup;

  // 1. Direct helper: replace=false into new destination preserves inode & permissions and removes source.
  {
   const QString src=temp.filePath("src-new.mp4"),dst=temp.filePath("dst-new.mp4");
   const QByteArray payload("same-fs-new-destination");
   QVERIFY(writeFile(src,payload,perms640));
   struct stat srcSt{},dstSt{};
   QCOMPARE(::stat(QFile::encodeName(src).constData(),&srcSt),0);
   QCOMPARE(RecordingService::tryPlaceSameFsForTesting(src,dst,false),RecordingService::CopyPlacement::Moved);
   QVERIFY(!QFileInfo::exists(src));
   QCOMPARE(::stat(QFile::encodeName(dst).constData(),&dstSt),0);
   QCOMPARE(dstSt.st_ino,srcSt.st_ino);
   QCOMPARE(dstSt.st_mode&mode_t(0777),srcSt.st_mode&mode_t(0777));
   QCOMPARE(readFile(dst),payload);
  }

  // 2. Direct helper: replace=false refuses existing regular file, symlink, broken symlink, and directory without deleting source.
  {
   const QString src=temp.filePath("src-noreplace.mp4");
   const QByteArray srcData("source-stays-intact");
   QVERIFY(writeFile(src,srcData,perms640));
   struct stat srcStBefore{},srcStAfter{};
   QCOMPARE(::stat(QFile::encodeName(src).constData(),&srcStBefore),0);

   // Existing regular file
   const QString existingFile=temp.filePath("existing.mp4");
   const QByteArray existingData("original-target");
   QVERIFY(writeFile(existingFile,existingData,QFile::ReadOwner|QFile::WriteOwner));
   struct stat dstStBefore{},dstStAfter{};
   QCOMPARE(::stat(QFile::encodeName(existingFile).constData(),&dstStBefore),0);
   QCOMPARE(RecordingService::tryPlaceSameFsForTesting(src,existingFile,false),RecordingService::CopyPlacement::Failed);
   QCOMPARE(::stat(QFile::encodeName(existingFile).constData(),&dstStAfter),0);
   QCOMPARE(dstStAfter.st_ino,dstStBefore.st_ino);
   QCOMPARE(readFile(existingFile),existingData);
   QCOMPARE(::stat(QFile::encodeName(src).constData(),&srcStAfter),0);
   QCOMPARE(srcStAfter.st_ino,srcStBefore.st_ino);
   QCOMPARE(readFile(src),srcData);

   // Existing valid symlink
   const QString validLink=temp.filePath("valid-link.mp4");
   QCOMPARE(::symlink(QFile::encodeName(existingFile).constData(),QFile::encodeName(validLink).constData()),0);
   QCOMPARE(RecordingService::tryPlaceSameFsForTesting(src,validLink,false),RecordingService::CopyPlacement::Failed);
   QVERIFY(QFileInfo(validLink).isSymLink());
   QCOMPARE(QFileInfo(validLink).symLinkTarget(),existingFile);
   QCOMPARE(readFile(src),srcData);

   // Existing broken symlink
   const QString brokenLink=temp.filePath("broken-link.mp4");
   QCOMPARE(::symlink("/nonexistent-putgd-symlink-target",QFile::encodeName(brokenLink).constData()),0);
   QCOMPARE(RecordingService::tryPlaceSameFsForTesting(src,brokenLink,false),RecordingService::CopyPlacement::Failed);
   QVERIFY(QFileInfo(brokenLink).isSymLink());
   QCOMPARE(readFile(src),srcData);

   // Existing directory
   const QString existingDir=temp.filePath("existing-dir.mp4");
   QVERIFY(QDir().mkpath(existingDir));
   QCOMPARE(RecordingService::tryPlaceSameFsForTesting(src,existingDir,false),RecordingService::CopyPlacement::Failed);
   QVERIFY(QFileInfo(existingDir).isDir());
   QCOMPARE(readFile(src),srcData);

   // 3. Direct helper: replace=true fails cleanly on directory without deleting source.
   QCOMPARE(RecordingService::tryPlaceSameFsForTesting(src,existingDir,true),RecordingService::CopyPlacement::Failed);
   QVERIFY(QFileInfo(existingDir).isDir());
   QCOMPARE(readFile(src),srcData);

   // 4. Direct helper: replace=true atomically replaces an existing regular file and preserves source inode & permissions.
   QCOMPARE(RecordingService::tryPlaceSameFsForTesting(src,existingFile,true),RecordingService::CopyPlacement::Moved);
   QVERIFY(!QFileInfo::exists(src));
   struct stat replacedSt{};
   QCOMPARE(::stat(QFile::encodeName(existingFile).constData(),&replacedSt),0);
   QCOMPARE(replacedSt.st_ino,srcStBefore.st_ino);
   QCOMPARE(replacedSt.st_mode&mode_t(0777),srcStBefore.st_mode&mode_t(0777));
   QCOMPARE(readFile(existingFile),srcData);
  }

  // 5. End-to-end through RecordingService on same FS: inode preserved, 0600 permissions, race protection, overwrite.
  Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
  const auto id=reviewing(h);QVERIFY(!id.isEmpty());
  const QString outDir=h.dir.filePath("same-fs-out");QVERIFY(QDir().mkpath(outDir));

  // (a) overwrite=false into new destination -> O(1) rename preserves export inode and sets 0600.
  ino_t exportIno1=0;
  QString staged1;
  h.backend->onExported=[&]{
   staged1=h.backend->staging+QStringLiteral("/export-%1.mp4").arg(h.backend->exports);
   struct stat st{};
   if(::stat(QFile::encodeName(staged1).constData(),&st)==0)exportIno1=st.st_ino;
  };
  const QString dst1=outDir+"/first.mp4";
  QVERIFY2(!h.rec("saveCopy",{{"id",id},{"path",dst1}}).error,"first saveCopy starts");
  PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("saved"));
  QVERIFY(exportIno1!=0);
  struct stat dst1St{};
  QCOMPARE(::stat(QFile::encodeName(dst1).constData(),&dst1St),0);
  QCOMPARE(dst1St.st_ino,exportIno1);
  QCOMPARE(dst1St.st_mode&mode_t(0777),mode_t(0600));
  QCOMPARE(readFile(dst1),h.backend->exportBytes);
  QVERIFY(!QFileInfo::exists(staged1));

  // (b) overwrite=false when destination appears mid-export -> fails without clobbering destination and cleans staging.
  const QString dstRace=outDir+"/race.mp4";
  const QByteArray raceKeeper("created-while-exporting");
  QString staged2;
  h.backend->onExported=[&]{
   staged2=h.backend->staging+QStringLiteral("/export-%1.mp4").arg(h.backend->exports);
   QFile f(dstRace);
   if(f.open(QIODevice::WriteOnly|QIODevice::Truncate))f.write(raceKeeper);
  };
  QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",dstRace}}).error);
  PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  {
   const auto last=h.rec("inspect",{{"id",id}}).result["lastExport"].toObject();
   QCOMPARE(last["status"].toString(),QString("failed"));
   QCOMPARE(last["error"].toObject()["code"].toString(),QString("local_save_failed"));
  }
  QCOMPARE(readFile(dstRace),raceKeeper);
  QVERIFY(!QFileInfo::exists(staged2));

  // (c) overwrite=true replaces existing destination via O(1) rename with 0600 permissions.
  ino_t exportIno3=0;
  QString staged3;
  h.backend->onExported=[&]{
   staged3=h.backend->staging+QStringLiteral("/export-%1.mp4").arg(h.backend->exports);
   struct stat st{};
   if(::stat(QFile::encodeName(staged3).constData(),&st)==0)exportIno3=st.st_ino;
  };
  QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",dstRace},{"overwrite",true}}).error);
  PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("saved"));
  QVERIFY(exportIno3!=0);
  struct stat dstRaceSt{};
  QCOMPARE(::stat(QFile::encodeName(dstRace).constData(),&dstRaceSt),0);
  QCOMPARE(dstRaceSt.st_ino,exportIno3);
  QCOMPARE(dstRaceSt.st_mode&mode_t(0777),mode_t(0600));
  QCOMPARE(readFile(dstRace),h.backend->exportBytes);
  QVERIFY(!QFileInfo::exists(staged3));

  // (d) overwrite=false refuses a pre-existing broken symlink before exporting, and a subsequent free path still saves.
  const QString brokenDst=outDir+"/broken.mp4";
  QCOMPARE(::symlink("/nonexistent-putgd-copy-target",QFile::encodeName(brokenDst).constData()),0);
  const int exportsBefore=h.backend->exports;
  QCOMPARE(h.rec("saveCopy",{{"id",id},{"path",brokenDst}}).error.code,QString("file_exists"));
  QCOMPARE(h.backend->exports,exportsBefore);
  QVERIFY(QFileInfo(brokenDst).isSymLink());
  h.backend->onExported={};
  const QString afterRefusal=outDir+"/after-refusal.mp4";
  QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",afterRefusal}}).error);
  PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
  QCOMPARE(readFile(afterRefusal),h.backend->exportBytes);
  QVERIFY(!h.rec("cancel",{{"id",id}}).error);
 }
 // Symlink target semantics across same-FS and cross-FS: valid & broken symlinks with
 // overwrite=false (never clobbered, recording stays intact) and overwrite=true (replaces
 // the symlink entry itself, never following or modifying the symlink's target file).
 void saveCopySymlinkSemantics(){
  auto readFile=[](const QString& path){
   QFile f(path);
   return f.open(QIODevice::ReadOnly)?f.readAll():QByteArray();
  };
  const auto noPartFiles=[](const QString& dir){
   for(const auto& name:QDir(dir).entryList(QDir::Files|QDir::Hidden))
    if(name.endsWith(QStringLiteral(".part")))return false;
   return true;
  };
  for(const bool crossFs:{false,true}){
   Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
   const auto id=reviewing(h);QVERIFY(!id.isEmpty());
   if(crossFs){
    h.operations->recording().setSaveCopyHooksForTesting([](const QString&,const QString&,bool){
     return RecordingService::CopyPlacement::CrossDevice;
    });
   }
   const QString outDir=h.dir.filePath(crossFs?"sym-cross":"sym-same");
   QVERIFY(QDir().mkpath(outDir));

   // Original target file that valid symlinks point to: MUST stay 100% untouched in every case.
   const QString backingFile=outDir+"/backing-target.mp4";
   const QByteArray backingBytes("do-not-follow-symlink-target");
   {QFile f(backingFile);QVERIFY(f.open(QIODevice::WriteOnly|QIODevice::Truncate));QCOMPARE(f.write(backingBytes),backingBytes.size());}
   struct stat backingBefore{};
   QCOMPARE(::stat(QFile::encodeName(backingFile).constData(),&backingBefore),0);

   // 1. Valid symlink with overwrite=false (mid-export race): fails cleanly, symlink & target untouched.
   const QString validLink=outDir+"/valid-link.mp4";
   h.backend->onExported=[&]{
    if(::symlink(QFile::encodeName(backingFile).constData(),QFile::encodeName(validLink).constData())!=0){}
   };
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",validLink}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["error"].toObject()["code"].toString(),QString("local_save_failed"));
   QVERIFY(QFileInfo(validLink).isSymLink());
   QCOMPARE(QFileInfo(validLink).symLinkTarget(),backingFile);
   QCOMPARE(readFile(backingFile),backingBytes);
   QVERIFY(noPartFiles(outDir));

   // 2. Broken symlink with overwrite=false (mid-export race): fails cleanly, broken symlink untouched.
   const QString brokenTarget=outDir+"/does-not-exist.mp4";
   const QString brokenLink=outDir+"/broken-link.mp4";
   h.backend->onExported=[&]{
    if(::symlink(QFile::encodeName(brokenTarget).constData(),QFile::encodeName(brokenLink).constData())!=0){}
   };
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",brokenLink}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["error"].toObject()["code"].toString(),QString("local_save_failed"));
   QVERIFY(QFileInfo(brokenLink).isSymLink());
   QVERIFY(!QFileInfo::exists(brokenTarget));
   QVERIFY(noPartFiles(outDir));

   // Recording stays intact in Reviewing after symlink refusals: a free path succeeds.
   h.backend->onExported={};
   const QString freePath=outDir+"/free-after-symlink.mp4";
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",freePath}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   QCOMPARE(readFile(freePath),h.backend->exportBytes);

   // 3. Valid symlink with overwrite=true: replaces the symlink entry itself; backing target file is untouched.
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",validLink},{"overwrite",true}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("saved"));
   QVERIFY(!QFileInfo(validLink).isSymLink());
   QCOMPARE(readFile(validLink),h.backend->exportBytes);
   struct stat validSt{},backingAfter{};
   QCOMPARE(::lstat(QFile::encodeName(validLink).constData(),&validSt),0);
   QVERIFY(S_ISREG(validSt.st_mode));
   QCOMPARE(validSt.st_mode&mode_t(0777),mode_t(0600));
   QCOMPARE(::stat(QFile::encodeName(backingFile).constData(),&backingAfter),0);
   QCOMPARE(backingAfter.st_ino,backingBefore.st_ino);
   QCOMPARE(readFile(backingFile),backingBytes);
   QVERIFY(noPartFiles(outDir));

   // 4. Broken symlink with overwrite=true: replaces the broken symlink entry itself; dangling target is never created.
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",brokenLink},{"overwrite",true}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("saved"));
   QVERIFY(!QFileInfo(brokenLink).isSymLink());
   QCOMPARE(readFile(brokenLink),h.backend->exportBytes);
   struct stat brokenSt{};
   QCOMPARE(::lstat(QFile::encodeName(brokenLink).constData(),&brokenSt),0);
   QVERIFY(S_ISREG(brokenSt.st_mode));
   QCOMPARE(brokenSt.st_mode&mode_t(0777),mode_t(0600));
   QVERIFY(!QFileInfo::exists(brokenTarget));
   QVERIFY(noPartFiles(outDir));
   QVERIFY(QDir(h.backend->staging).entryList(QStringList{"export-*.mp4"},QDir::Files).isEmpty());
   QVERIFY(!h.rec("cancel",{{"id",id}}).error);
  }
 }
 // Unwritable destination folders (ENOTDIR root-proof + chmod 0500 when non-root) fail
 // cleanly on both same-FS and cross-FS, leave no .part files, and keep the recording
 // intact in Reviewing so saving to a writable folder succeeds.
 void saveCopyUnwritableFolderKeepsRecordingIntact(){
  auto readFile=[](const QString& path){
   QFile f(path);
   return f.open(QIODevice::ReadOnly)?f.readAll():QByteArray();
  };
  for(const bool crossFs:{false,true}){
   Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
   const auto id=reviewing(h);QVERIFY(!id.isEmpty());
   if(crossFs){
    h.operations->recording().setSaveCopyHooksForTesting([](const QString&,const QString&,bool){
     return RecordingService::CopyPlacement::CrossDevice;
    });
   }
   // (a) Root-proof unwritable parent (regular file as parent -> ENOTDIR).
   const QString blocker=h.dir.filePath(crossFs?"blocker-cross":"blocker-same");
   {QFile f(blocker);QVERIFY(f.open(QIODevice::WriteOnly));f.write("not-a-dir");}
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",blocker+"/out.mp4"}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   {
    const auto last=h.rec("inspect",{{"id",id}}).result["lastExport"].toObject();
    QCOMPARE(last["status"].toString(),QString("failed"));
    QCOMPARE(last["error"].toObject()["code"].toString(),QString("local_save_failed"));
   }
   QVERIFY(QDir(h.backend->staging).entryList(QStringList{"export-*.mp4"},QDir::Files).isEmpty());

   // (b) Read-only directory (chmod 0500) when running as non-root.
   if(::geteuid()!=0){
    const QString roDir=h.dir.filePath(crossFs?"ro-cross":"ro-same");
    QVERIFY(QDir().mkpath(roDir));
    QCOMPARE(::chmod(QFile::encodeName(roDir).constData(),0500),0);
    const auto restorePerm=qScopeGuard([&]{if(::chmod(QFile::encodeName(roDir).constData(),0700)!=0){}});
    QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",roDir+"/denied.mp4"}}).error);
    PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
    {
     const auto last=h.rec("inspect",{{"id",id}}).result["lastExport"].toObject();
     QCOMPARE(last["status"].toString(),QString("failed"));
     QCOMPARE(last["error"].toObject()["code"].toString(),QString("local_save_failed"));
    }
    QVERIFY(QDir(roDir).entryList(QDir::Files|QDir::Hidden).isEmpty());
    QVERIFY(QDir(h.backend->staging).entryList(QStringList{"export-*.mp4"},QDir::Files).isEmpty());
   }

   // Retrying to a writable folder succeeds with exact bytes and 0600 permissions.
   const QString goodDir=h.dir.filePath(crossFs?"writable-cross":"writable-same");
   QVERIFY(QDir().mkpath(goodDir));
   const QString goodPath=goodDir+"/recovered.mp4";
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",goodPath}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("saved"));
   struct stat st{};
   QCOMPARE(::stat(QFile::encodeName(goodPath).constData(),&st),0);
   QCOMPARE(st.st_mode&mode_t(0777),mode_t(0600));
   QCOMPARE(readFile(goodPath),h.backend->exportBytes);
   QVERIFY(!h.rec("cancel",{{"id",id}}).error);
  }
 }
 // Network / FUSE filesystems where RENAME_NOREPLACE (and optionally link()) are unsupported
 // fall back cleanly through link+unlink and lstat+rename without clobbering existing targets.
 void noReplaceFallbackHandlesFuseAndNetworkFilesystems(){
  auto writeFile=[](const QString& path,const QByteArray& data,QFileDevice::Permissions perms){
   QFile f(path);
   if(!f.open(QIODevice::WriteOnly|QIODevice::Truncate))return false;
   if(f.write(data)!=data.size())return false;
   f.close();
   return f.setPermissions(perms);
  };
  auto readFile=[](const QString& path){
   QFile f(path);
   return f.open(QIODevice::ReadOnly)?f.readAll():QByteArray();
  };
  const auto noPartFiles=[](const QString& dir){
   for(const auto& name:QDir(dir).entryList(QDir::Files|QDir::Hidden))
    if(name.endsWith(QStringLiteral(".part")))return false;
   return true;
  };
  const auto perms640=QFile::ReadOwner|QFile::WriteOwner|QFile::ReadGroup;

  for(const auto mode:{RecordingService::NoReplaceFallbackMode::NoRenameat2,
                       RecordingService::NoReplaceFallbackMode::NoRenameat2OrLink}){
   // 1. Direct helper tests for missing target, existing file, valid symlink, broken symlink, and directory.
   QTemporaryDir temp;QVERIFY(temp.isValid());
   {
    const QString src=temp.filePath("src-move.mp4"),dst=temp.filePath("dst-move.mp4");
    const QByteArray payload("fallback-move-bytes");
    QVERIFY(writeFile(src,payload,perms640));
    struct stat srcSt{},dstSt{};
    QCOMPARE(::stat(QFile::encodeName(src).constData(),&srcSt),0);
    QCOMPARE(RecordingService::tryPlaceSameFsForTesting(src,dst,false,mode),RecordingService::CopyPlacement::Moved);
    QVERIFY(!QFileInfo::exists(src));
    QCOMPARE(::stat(QFile::encodeName(dst).constData(),&dstSt),0);
    QCOMPARE(dstSt.st_ino,srcSt.st_ino);
    QCOMPARE(dstSt.st_mode&mode_t(0777),srcSt.st_mode&mode_t(0777));
    QCOMPARE(readFile(dst),payload);
   }
   {
    const QString src=temp.filePath("src-keep.mp4");
    const QByteArray srcData("fallback-source-intact");
    QVERIFY(writeFile(src,srcData,perms640));
    struct stat srcSt{};
    QCOMPARE(::stat(QFile::encodeName(src).constData(),&srcSt),0);

    const QString existingFile=temp.filePath("existing.mp4");
    const QByteArray existingData("fallback-existing-target");
    QVERIFY(writeFile(existingFile,existingData,QFile::ReadOwner|QFile::WriteOwner));
    struct stat dstBefore{},dstAfter{};
    QCOMPARE(::stat(QFile::encodeName(existingFile).constData(),&dstBefore),0);
    QCOMPARE(RecordingService::tryPlaceSameFsForTesting(src,existingFile,false,mode),RecordingService::CopyPlacement::Failed);
    QCOMPARE(::stat(QFile::encodeName(existingFile).constData(),&dstAfter),0);
    QCOMPARE(dstAfter.st_ino,dstBefore.st_ino);
    QCOMPARE(readFile(existingFile),existingData);
    QCOMPARE(readFile(src),srcData);

    const QString validLink=temp.filePath("valid-link.mp4");
    QCOMPARE(::symlink(QFile::encodeName(existingFile).constData(),QFile::encodeName(validLink).constData()),0);
    QCOMPARE(RecordingService::tryPlaceSameFsForTesting(src,validLink,false,mode),RecordingService::CopyPlacement::Failed);
    QVERIFY(QFileInfo(validLink).isSymLink());
    QCOMPARE(readFile(existingFile),existingData);
    QCOMPARE(readFile(src),srcData);

    const QString brokenLink=temp.filePath("broken-link.mp4");
    QCOMPARE(::symlink("/nonexistent-putgd-fuse-target",QFile::encodeName(brokenLink).constData()),0);
    QCOMPARE(RecordingService::tryPlaceSameFsForTesting(src,brokenLink,false,mode),RecordingService::CopyPlacement::Failed);
    QVERIFY(QFileInfo(brokenLink).isSymLink());
    QCOMPARE(readFile(src),srcData);

    const QString existingDir=temp.filePath("dir.mp4");
    QVERIFY(QDir().mkpath(existingDir));
    QCOMPARE(RecordingService::tryPlaceSameFsForTesting(src,existingDir,false,mode),RecordingService::CopyPlacement::Failed);
    QVERIFY(QFileInfo(existingDir).isDir());
    QCOMPARE(readFile(src),srcData);
   }

   // 2. End-to-end cross-FS copy committing .part -> to under this fallback mode (success + commit-time races).
   Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
   const auto id=reviewing(h);QVERIFY(!id.isEmpty());
   const QString outDir=h.dir.filePath("fuse-cross-out");QVERIFY(QDir().mkpath(outDir));
   auto forceExdev=[](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;};
   h.operations->recording().setNoReplaceFallbackForTesting(mode);
   h.operations->recording().setSaveCopyHooksForTesting(forceExdev);

   // (a) Missing destination succeeds with 0600 and cleans .part and staging.
   const QString dstOk=outDir+"/ok.mp4";
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",dstOk}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("saved"));
   struct stat okSt{};
   QCOMPARE(::stat(QFile::encodeName(dstOk).constData(),&okSt),0);
   QCOMPARE(okSt.st_mode&mode_t(0777),mode_t(0600));
   QCOMPARE(readFile(dstOk),h.backend->exportBytes);
   QVERIFY(noPartFiles(outDir));

   // (b) Commit-time race: regular file created AFTER copy begins (inside chunkHook), BEFORE .part -> to commit.
   const QString dstCommitRace=outDir+"/commit-race.mp4";
   const QByteArray raceBytes("appeared-during-copy");
   h.operations->recording().setSaveCopyHooksForTesting(forceExdev,{},[dstCommitRace,raceBytes](const QString&,qint64){
    QFile f(dstCommitRace);
    if(!f.exists()&&f.open(QIODevice::WriteOnly|QIODevice::Truncate))f.write(raceBytes);
   });
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",dstCommitRace}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["error"].toObject()["code"].toString(),QString("local_save_failed"));
   QCOMPARE(readFile(dstCommitRace),raceBytes);
   QVERIFY(noPartFiles(outDir));

   // (c) Commit-time race: broken symlink created AFTER copy begins, BEFORE .part -> to commit.
   const QString dstSymRace=outDir+"/commit-sym-race.mp4";
   h.operations->recording().setSaveCopyHooksForTesting(forceExdev,{},[dstSymRace](const QString&,qint64){
    if(::symlink("/nonexistent-putgd-commit-race",QFile::encodeName(dstSymRace).constData())!=0){}
   });
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",dstSymRace}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["error"].toObject()["code"].toString(),QString("local_save_failed"));
   QVERIFY(QFileInfo(dstSymRace).isSymLink());
   QVERIFY(noPartFiles(outDir));
   QVERIFY(QDir(h.backend->staging).entryList(QStringList{"export-*.mp4"},QDir::Files).isEmpty());
   QVERIFY(!h.rec("cancel",{{"id",id}}).error);
  }
 }
 // Real SIGKILL mid-copy: when put.gd is killed after writing partial bytes into .part,
 // any pre-existing destination file stays untouched AND the durable pending-copies/
 // handoff survives on disk so the next OperationService startup recovers the full
 // recording into recovered-recordings/ (0600) and announces it once (never again).
 void crossFsSaveCopyKilledBySigkillPreservesRecording(){
  const QByteArray payload(2<<20,'X');
  const QByteArray rawWorking("raw-working-clip-bytes");
  if(!qEnvironmentVariableIsEmpty("PUTGD_TEST_SIGKILL_CHILD_DIR")){
   const QString workDir=qEnvironmentVariable("PUTGD_TEST_SIGKILL_CHILD_DIR");
   Harness h(true);
   if(!putgd::test::waitFor([&]{return h.operations->ready();}))return;
   const auto id=reviewing(h);
   if(id.isEmpty())return;
   const QString dataRoot=h.dir.filePath("data");
   const QString staging=h.backend->staging;
   const QString workingPath=staging+QStringLiteral("/working.mkv");
   {
    QFile f(workingPath);
    if(!f.open(QIODevice::WriteOnly|QIODevice::Truncate)||f.write(rawWorking)!=rawWorking.size())return;
   }
   h.backend->exportBytes=payload;
   const QString metaPath=workDir+QStringLiteral("/meta.json");
   const QString metaTmp=workDir+QStringLiteral("/meta.json.tmp");
   h.operations->recording().setSaveCopyHooksForTesting(
    [](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;},
    {},
    [metaPath,metaTmp,dataRoot,staging,workingPath](const QString& partPath,qint64 bytesWritten){
     if(bytesWritten<1024*1024)return;
     QJsonObject meta{{"part",partPath},{"dataRoot",dataRoot},{"staging",staging},{"working",workingPath},{"bytesWritten",double(bytesWritten)}};
     QFile f(metaTmp);
     if(f.open(QIODevice::WriteOnly|QIODevice::Truncate)){
      f.write(QJsonDocument(meta).toJson(QJsonDocument::Compact));
      f.flush();
      f.close();
      if(::rename(QFile::encodeName(metaTmp).constData(),QFile::encodeName(metaPath).constData())!=0)return;
     }
     for(;;)std::this_thread::sleep_for(std::chrono::milliseconds(50));
    });
   const QString target=workDir+QStringLiteral("/existing.mp4");
   (void)h.rec("saveCopy",{{"id",id},{"path",target},{"overwrite",true}});
   for(;;){
    QCoreApplication::processEvents(QEventLoop::AllEvents,50);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
   }
  }

  QTemporaryDir workDir;QVERIFY(workDir.isValid());
  const QString childTmp=workDir.filePath("t");QVERIFY(QDir().mkpath(childTmp));
  const QString target=workDir.filePath("existing.mp4");
  const QByteArray originalTarget("original-existing-video-bytes");
  {QFile f(target);QVERIFY(f.open(QIODevice::WriteOnly|QIODevice::Truncate));QCOMPARE(f.write(originalTarget),originalTarget.size());}
  const QString metaPath=workDir.filePath("meta.json");

  QProcess child;
  QProcessEnvironment env=QProcessEnvironment::systemEnvironment();
  env.insert(QStringLiteral("PUTGD_TEST_SIGKILL_CHILD_DIR"),workDir.path());
  env.insert(QStringLiteral("TMPDIR"),childTmp);
  child.setProcessEnvironment(env);
  const auto ensureDead=qScopeGuard([&]{
   if(child.state()!=QProcess::NotRunning){
    if(child.processId()>0)::kill(static_cast<pid_t>(child.processId()),SIGKILL);
    child.waitForFinished(5000);
   }
  });
  child.start(QCoreApplication::applicationFilePath(),{QStringLiteral("crossFsSaveCopyKilledBySigkillPreservesRecording")});
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(metaPath),15000);

  QJsonObject meta;
  {
   QFile f(metaPath);QVERIFY(f.open(QIODevice::ReadOnly));
   meta=QJsonDocument::fromJson(f.readAll()).object();
  }
  const QString partPath=meta["part"].toString();
  const QString dataRoot=meta["dataRoot"].toString();
  const QString staging=meta["staging"].toString();
  const QString workingPath=meta["working"].toString();
  QVERIFY(!partPath.isEmpty()&&QFileInfo::exists(partPath));
  QCOMPARE(QFileInfo(partPath).size(),qint64(1024*1024));
  const QString pendingDir=dataRoot+QStringLiteral("/recording/pending-copies");
  QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.json"},QDir::Files).size(),1);
  QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.mp4"},QDir::Files).size(),1);

  const qint64 pid=child.processId();
  QVERIFY(pid>0);
  QCOMPARE(::kill(static_cast<pid_t>(pid),SIGKILL),0);
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(child.state()==QProcess::NotRunning,10000);
  QCOMPARE(child.exitStatus(),QProcess::CrashExit);

  // Pre-existing destination is untouched and pending-copies/ + raw clip stay intact on disk.
  {QFile f(target);QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(f.readAll(),originalTarget);}
  {QFile f(workingPath);QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(f.readAll(),rawWorking);}
  const QStringList pendingMp4=QDir(pendingDir).entryList(QStringList{"*.mp4"},QDir::Files);
  QCOMPARE(pendingMp4.size(),1);
  {QFile f(QDir(pendingDir).filePath(pendingMp4.first()));QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(f.readAll(),payload);}

  // Next startup on the surviving dataRoot recovers the full recording once and clears pending-copies/.
  const QString cfgPath=workDir.filePath("restart-config.json");
  ProviderRegistry registry;
  SettingsService settings(cfgPath,[&registry](auto id,auto value){return registry.validate(id,value);});
  QVERIFY(settings.save(configuration(workDir.path(),true),{}));
  Source source;
  {
   OperationService restarted(dataRoot,settings,registry,source);
   QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
   PUTGD_TRY_VERIFY(restarted.ready());
   QCOMPARE(recoveredSpy.count(),1);
   const QJsonArray copies=recoveredSpy.at(0).at(0).toJsonArray();
   QCOMPARE(copies.size(),1);
   QCOMPARE(restarted.takeRecoveredRecordingCopies(),copies);
   QVERIFY(restarted.takeRecoveredRecordingCopies().isEmpty());
   const QJsonObject item=copies.first().toObject();
   const QString recoveredPath=item["path"].toString();
   QCOMPARE(item["fileName"].toString(),QString("existing.mp4"));
   QCOMPARE(item["bytes"].toDouble(),double(payload.size()));
   QCOMPARE(recoveredPath,dataRoot+QStringLiteral("/recovered-recordings/existing.mp4"));
   struct stat recSt{};
   QCOMPARE(::lstat(QFile::encodeName(recoveredPath).constData(),&recSt),0);
   QVERIFY(S_ISREG(recSt.st_mode));
   QCOMPARE(recSt.st_mode&mode_t(0777),mode_t(0600));
   {QFile f(recoveredPath);QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(f.readAll(),payload);}
   QVERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());
   QVERIFY(!QDir(staging).exists());
   restarted.shutdown();
  }
  // A second restart must NOT re-offer the already recovered recording.
  {
   OperationService restarted2(dataRoot,settings,registry,source);
   QSignalSpy recoveredSpy2(&restarted2,&OperationService::recordingCopiesRecovered);
   PUTGD_TRY_VERIFY(restarted2.ready());
   QCOMPARE(recoveredSpy2.count(),0);
   QVERIFY(restarted2.takeRecoveredRecordingCopies().isEmpty());
   restarted2.shutdown();
  }
 }
 // Cross-filesystem (EXDEV) saveCopy executes off the main thread, keeps the main
 // thread responsive and staging intact until done, preserves overwrite/0600/failure
 // semantics, and handles review cancelExport, session cancel, and shutdown cleanly.
 void crossFsSaveCopyRunsOffMainThreadAndHandlesLifecycle(){
  auto readFile=[](const QString& path){
   QFile f(path);
   return f.open(QIODevice::ReadOnly)?f.readAll():QByteArray();
  };
  const auto noPartFiles=[](const QString& dir){
   for(const auto& name:QDir(dir).entryList(QDir::Files|QDir::Hidden))
    if(name.endsWith(QStringLiteral(".part")))return false;
   return true;
  };
  QThread* const mainThread=QThread::currentThread();
  struct Gate {
   std::atomic<QThread*> workerThread{nullptr};
   std::atomic_bool entered{false};
   QSemaphore allowCopy;
  };

  // 1-5: save, race-failure, overwrite, review cancelExport, and session cancel.
  {
   Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
   const auto id=reviewing(h);QVERIFY(!id.isEmpty());
   const QString outDir=h.dir.filePath("cross-fs-out");QVERIFY(QDir().mkpath(outDir));
   auto forceExdev=[](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;};

   // 1. overwrite=false into new destination runs off main thread, preserves staging until done, sets 0600, then cleans staging.
   {
    auto gate=std::make_shared<Gate>();
    bool released=false;
    const auto unblock=qScopeGuard([&]{if(!released)gate->allowCopy.release();});
    h.operations->recording().setSaveCopyHooksForTesting(forceExdev,[gate](QThread* thread,const std::atomic_bool&){
     gate->workerThread.store(thread);
     gate->entered.store(true);
     gate->allowCopy.acquire();
    });
    ino_t exportIno=0;
    QString stagedPath;
    h.backend->onExported=[&]{
     stagedPath=h.backend->staging+QStringLiteral("/export-%1.mp4").arg(h.backend->exports);
     struct stat st{};
     if(::stat(QFile::encodeName(stagedPath).constData(),&st)==0)exportIno=st.st_ino;
    };
    const QString dst=outDir+"/cross-new.mp4";
    h.backend->log.clear();
    QVERIFY2(!h.rec("saveCopy",{{"id",id},{"path",dst}}).error,"cross-fs saveCopy starts");
    PUTGD_TRY_VERIFY(gate->entered.load());
    // Main thread remains responsive while the background copy is blocked, and the
    // staged export has been atomically handed off into pending-copies/ with the same inode.
    QCOMPARE(h.state(id),QString("exporting"));
    QVERIFY(gate->workerThread.load()!=nullptr && gate->workerThread.load()!=mainThread);
    QVERIFY(!QFileInfo::exists(stagedPath));
    const QString pendingDir=h.dir.filePath("data/recording/pending-copies");
    const QStringList pendingData=QDir(pendingDir).entryList(QStringList{"*.mp4"},QDir::Files);
    QCOMPARE(pendingData.size(),1);
    QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.json"},QDir::Files).size(),1);
    {
     struct stat pendingSt{};
     QCOMPARE(::stat(QFile::encodeName(QDir(pendingDir).filePath(pendingData.first())).constData(),&pendingSt),0);
     QCOMPARE(pendingSt.st_ino,exportIno);
    }
    released=true;
    gate->allowCopy.release();
    PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
    const auto last=h.rec("inspect",{{"id",id}}).result["lastExport"].toObject();
    QCOMPARE(last["status"].toString(),QString("saved"));
    QCOMPARE(last["bytes"].toDouble(),double(h.backend->exportBytes.size()));
    QVERIFY(h.backend->log.contains("savedCopy"));
    struct stat dstSt{};
    QCOMPARE(::stat(QFile::encodeName(dst).constData(),&dstSt),0);
    QVERIFY(exportIno!=0 && dstSt.st_ino!=exportIno);
    QCOMPARE(dstSt.st_mode&mode_t(0777),mode_t(0600));
    QCOMPARE(readFile(dst),h.backend->exportBytes);
    QVERIFY(!QFileInfo::exists(stagedPath));
    QVERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());
    QVERIFY(noPartFiles(outDir));
   }

   // 2. overwrite=false when destination appears mid-export fails cleanly off main thread without clobbering destination,
   //    and keeps the recording intact in Reviewing so saving to a free path succeeds.
   {
    auto gate=std::make_shared<Gate>();
    h.operations->recording().setSaveCopyHooksForTesting(forceExdev,[gate](QThread* thread,const std::atomic_bool&){
     gate->workerThread.store(thread);
    });
    const QString dstRace=outDir+"/cross-race.mp4";
    const QByteArray keeper("keep-cross-fs-existing");
    QString stagedPath;
    h.backend->onExported=[&]{
     stagedPath=h.backend->staging+QStringLiteral("/export-%1.mp4").arg(h.backend->exports);
     QFile f(dstRace);
     if(f.open(QIODevice::WriteOnly|QIODevice::Truncate))f.write(keeper);
    };
    QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",dstRace}}).error);
    PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
    QVERIFY(gate->workerThread.load()!=nullptr && gate->workerThread.load()!=mainThread);
    const auto last=h.rec("inspect",{{"id",id}}).result["lastExport"].toObject();
    QCOMPARE(last["status"].toString(),QString("failed"));
    QCOMPARE(last["error"].toObject()["code"].toString(),QString("local_save_failed"));
    QCOMPARE(readFile(dstRace),keeper);
    QVERIFY(!QFileInfo::exists(stagedPath));
    const QString pendingDir=h.dir.filePath("data/recording/pending-copies");
    QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.mp4"},QDir::Files).size(),1);
    QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.json"},QDir::Files).size(),1);
    QVERIFY(noPartFiles(outDir));
    h.backend->onExported={};
    const QString freeAfterRace=outDir+"/cross-free-after-race.mp4";
    QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",freeAfterRace}}).error);
    PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
    QCOMPARE(readFile(freeAfterRace),h.backend->exportBytes);
    QVERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());
   }

   // 3. overwrite=true replaces existing destination off main thread with 0600 permissions.
   {
    auto gate=std::make_shared<Gate>();
    h.operations->recording().setSaveCopyHooksForTesting(forceExdev,[gate](QThread* thread,const std::atomic_bool&){
     gate->workerThread.store(thread);
    });
    h.backend->onExported={};
    const QString dstOverwrite=outDir+"/cross-race.mp4";
    QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",dstOverwrite},{"overwrite",true}}).error);
    PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
    QVERIFY(gate->workerThread.load()!=nullptr && gate->workerThread.load()!=mainThread);
    QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("saved"));
    struct stat dstSt{};
    QCOMPARE(::stat(QFile::encodeName(dstOverwrite).constData(),&dstSt),0);
    QCOMPARE(dstSt.st_mode&mode_t(0777),mode_t(0600));
    QCOMPARE(readFile(dstOverwrite),h.backend->exportBytes);
    QVERIFY(QDir(h.backend->staging).entryList(QStringList{"export-*.mp4"},QDir::Files).isEmpty());
    QVERIFY(noPartFiles(outDir));
   }

   // 4. review cancelExport during an in-flight cross-FS copy cancels cleanly without writing destination.
   {
    auto gate=std::make_shared<Gate>();
    bool released=false;
    const auto unblock=qScopeGuard([&]{if(!released)gate->allowCopy.release();});
    h.operations->recording().setSaveCopyHooksForTesting(forceExdev,[gate](QThread*,const std::atomic_bool&){
     gate->entered.store(true);
     gate->allowCopy.acquire();
    });
    const QString dstCancel=outDir+"/cross-cancel-export.mp4";
    QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",dstCancel}}).error);
    PUTGD_TRY_VERIFY(gate->entered.load());
    const auto cancelReply=h.rec("review",{{"id",id},{"action","cancelExport"}});
    QVERIFY2(!cancelReply.error,qPrintable(cancelReply.error.message));
    released=true;
    gate->allowCopy.release();
    PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
    const auto last=h.rec("inspect",{{"id",id}}).result["lastExport"].toObject();
    QCOMPARE(last["status"].toString(),QString("cancelled"));
    QVERIFY(!last.contains("error"));
    QVERIFY(!QFileInfo::exists(dstCancel));
    QVERIFY(QDir(h.backend->staging).entryList(QStringList{"export-*.mp4"},QDir::Files).isEmpty());
    QVERIFY(QDir(h.dir.filePath("data/recording/pending-copies")).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());
    QVERIFY(noPartFiles(outDir));
   }

   // 5. recording.cancel during an in-flight cross-FS copy removes staging and pending-copies/ without writing destination.
   {
    auto gate=std::make_shared<Gate>();
    bool released=false;
    const auto unblock=qScopeGuard([&]{if(!released)gate->allowCopy.release();});
    h.operations->recording().setSaveCopyHooksForTesting(forceExdev,[gate](QThread*,const std::atomic_bool&){
     gate->entered.store(true);
     gate->allowCopy.acquire();
    });
    const QString staging=h.backend->staging;
    const QString dstCancel=outDir+"/cross-session-cancel.mp4";
    QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",dstCancel}}).error);
    PUTGD_TRY_VERIFY(gate->entered.load());
    const auto cancelled=h.rec("cancel",{{"id",id}});
    QVERIFY2(!cancelled.error,qPrintable(cancelled.error.message));
    QCOMPARE(cancelled.result["state"].toString(),QString("cancelled"));
    QVERIFY(!QDir(staging).exists());
    QVERIFY(QDir(h.dir.filePath("data/recording/pending-copies")).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());
    released=true;
    gate->allowCopy.release();
    h.operations->shutdown();
    QVERIFY(!QFileInfo::exists(dstCancel));
    QVERIFY(noPartFiles(outDir));

    // Normal completion + live failure + cancelExport + recording.cancel must NEVER be offered on next start.
    const QString dataRoot=h.dir.filePath("data");
    h.server.reset();h.history.reset();h.operations.reset();
    OperationService restarted(dataRoot,h.settings,h.registry,h.source);
    QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
    PUTGD_TRY_VERIFY(restarted.ready());
    QCOMPARE(recoveredSpy.count(),0);
    QVERIFY(restarted.takeRecoveredRecordingCopies().isEmpty());
    QVERIFY(!QDir(dataRoot+QStringLiteral("/recovered-recordings")).exists());
    restarted.shutdown();
   }
  }

  // 6. RecordingService::shutdown() during an in-flight cross-FS copy drains it within the grace window
  //    so the destination receives the full 0600 file, pending-copies/ is cleared, and next start offers nothing.
  {
   auto gate=std::make_shared<Gate>();
   Harness h2(true);PUTGD_TRY_VERIFY(h2.operations->ready());
   const auto id2=reviewing(h2);QVERIFY(!id2.isEmpty());
   const QString outDir2=h2.dir.filePath("cross-fs-shutdown-ok");QVERIFY(QDir().mkpath(outDir2));
   bool released=false;
   const auto unblock=qScopeGuard([&]{if(!released)gate->allowCopy.release();});
   QString stagedPath;
   h2.backend->onExported=[&]{
    stagedPath=h2.backend->staging+QStringLiteral("/export-%1.mp4").arg(h2.backend->exports);
   };
   h2.operations->recording().setSaveCopyHooksForTesting(
    [](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;},
    [gate](QThread*,const std::atomic_bool&){
     gate->entered.store(true);
     gate->allowCopy.acquire();
    });
   const QString dstShutdown=outDir2+"/cross-shutdown.mp4";
   QVERIFY(!h2.rec("saveCopy",{{"id",id2},{"path",dstShutdown}}).error);
   PUTGD_TRY_VERIFY(gate->entered.load());
   QVERIFY(!QFileInfo::exists(dstShutdown));
   released=true;
   std::thread releaser([gate]{
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    gate->allowCopy.release();
   });
   const auto joinReleaser=qScopeGuard([&]{if(releaser.joinable())releaser.join();});
   h2.operations->shutdown();
   releaser.join();
   QVERIFY(QFileInfo::exists(dstShutdown));
   struct stat dstSt{};
   QCOMPARE(::stat(QFile::encodeName(dstShutdown).constData(),&dstSt),0);
   QCOMPARE(dstSt.st_mode&mode_t(0777),mode_t(0600));
   QCOMPARE(readFile(dstShutdown),h2.backend->exportBytes);
   QVERIFY(!QFileInfo::exists(stagedPath));
   const QString dataRoot2=h2.dir.filePath("data");
   QVERIFY(QDir(dataRoot2+QStringLiteral("/recording/pending-copies")).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());
   QVERIFY(noPartFiles(outDir2));
   h2.server.reset();h2.history.reset();h2.operations.reset();
   OperationService restarted2(dataRoot2,h2.settings,h2.registry,h2.source);
   QSignalSpy recoveredSpy2(&restarted2,&OperationService::recordingCopiesRecovered);
   PUTGD_TRY_VERIFY(restarted2.ready());
   QCOMPARE(recoveredSpy2.count(),0);
   QVERIFY(restarted2.takeRecoveredRecordingCopies().isEmpty());
   restarted2.shutdown();
  }

  // 7. Quit + folder gone: RecordingService::shutdown() during a FAILING cross-FS copy preserves
  //    pending-copies/<id>.{mp4,json} (even with PUTGD_RECORD_KEEP_WORKING set) so next startup
  //    recovers the byte-identical 0600 file to recovered-recordings/ once and clears pending-copies/.
  {
   const auto prevKeep=qgetenv("PUTGD_RECORD_KEEP_WORKING");
   const auto restoreKeep=qScopeGuard([&]{
    if(prevKeep.isNull())qunsetenv("PUTGD_RECORD_KEEP_WORKING");
    else qputenv("PUTGD_RECORD_KEEP_WORKING",prevKeep);
   });
   QTemporaryDir keepDir;QVERIFY(keepDir.isValid());
   QVERIFY(qputenv("PUTGD_RECORD_KEEP_WORKING",QFile::encodeName(keepDir.path())));
   auto gate=std::make_shared<Gate>();
   Harness h3(true);PUTGD_TRY_VERIFY(h3.operations->ready());
   const auto id3=reviewing(h3);QVERIFY(!id3.isEmpty());
   const QByteArray expectedBytes=h3.backend->exportBytes;
   const QString blocker=h3.dir.filePath("shutdown-blocker");
   {QFile f(blocker);QVERIFY(f.open(QIODevice::WriteOnly));f.write("not-a-dir");}
   bool released=false;
   const auto unblock=qScopeGuard([&]{if(!released)gate->allowCopy.release();});
   h3.operations->recording().setSaveCopyHooksForTesting(
    [](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;},
    [gate](QThread*,const std::atomic_bool&){
     gate->entered.store(true);
     gate->allowCopy.acquire();
    });
   QVERIFY(!h3.rec("saveCopy",{{"id",id3},{"path",blocker+"/cannot-write.mp4"}}).error);
   PUTGD_TRY_VERIFY(gate->entered.load());
   released=true;
   std::thread releaser([gate]{
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    gate->allowCopy.release();
   });
   const auto joinReleaser=qScopeGuard([&]{if(releaser.joinable())releaser.join();});
   h3.operations->shutdown();
   releaser.join();
   const QString dataRoot3=h3.dir.filePath("data");
   const QString pendingDir3=dataRoot3+QStringLiteral("/recording/pending-copies");
   QCOMPARE(QDir(pendingDir3).entryList(QStringList{"*.json"},QDir::Files).size(),1);
   const QStringList pendingData3=QDir(pendingDir3).entryList(QStringList{"*.mp4"},QDir::Files);
   QCOMPARE(pendingData3.size(),1);
   QCOMPARE(readFile(QDir(pendingDir3).filePath(pendingData3.first())),expectedBytes);

   h3.server.reset();h3.history.reset();h3.operations.reset();
   {
    OperationService restarted3(dataRoot3,h3.settings,h3.registry,h3.source);
    QSignalSpy recoveredSpy3(&restarted3,&OperationService::recordingCopiesRecovered);
    PUTGD_TRY_VERIFY(restarted3.ready());
    QCOMPARE(recoveredSpy3.count(),1);
    const QJsonArray copies=recoveredSpy3.at(0).at(0).toJsonArray();
    QCOMPARE(copies.size(),1);
    QCOMPARE(restarted3.takeRecoveredRecordingCopies(),copies);
    QVERIFY(restarted3.takeRecoveredRecordingCopies().isEmpty());
    const QJsonObject item=copies.first().toObject();
    const QString recoveredPath=item["path"].toString();
    QCOMPARE(item["fileName"].toString(),QString("cannot-write.mp4"));
    QCOMPARE(recoveredPath,dataRoot3+QStringLiteral("/recovered-recordings/cannot-write.mp4"));
    struct stat recSt{};
    QCOMPARE(::lstat(QFile::encodeName(recoveredPath).constData(),&recSt),0);
    QVERIFY(S_ISREG(recSt.st_mode));
    QCOMPARE(recSt.st_mode&mode_t(0777),mode_t(0600));
    QCOMPARE(readFile(recoveredPath),expectedBytes);
    QVERIFY(QDir(pendingDir3).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());
    restarted3.shutdown();
   }
   {
    OperationService restartedAgain(dataRoot3,h3.settings,h3.registry,h3.source);
    QSignalSpy recoveredSpyAgain(&restartedAgain,&OperationService::recordingCopiesRecovered);
    PUTGD_TRY_VERIFY(restartedAgain.ready());
    QCOMPARE(recoveredSpyAgain.count(),0);
    QVERIFY(restartedAgain.takeRecoveredRecordingCopies().isEmpty());
    restartedAgain.shutdown();
   }
  }
 }
 // Hanging network/FUSE folder: shutdown() AND ~RecordingService() return promptly within the
 // stall timeout without hanging, remove put.gd's .part file when the folder is reachable (and
 // bound the unlink attempt when the folder itself hangs on unlink), preserve pending-copies/
 // with destination untouched, unwind detached workers cleanly (ASan/LSan safe), and recover the
 // full recording on next start.
 void crossFsSaveCopyHangingFolderShutdownBoundsAndRecovers(){
  auto readFile=[](const QString& path){
   QFile f(path);
   return f.open(QIODevice::ReadOnly)?f.readAll():QByteArray();
  };
  const auto noPartFiles=[](const QString& dir){
   for(const auto& name:QDir(dir).entryList(QDir::Files|QDir::Hidden))
    if(name.endsWith(QStringLiteral(".part")))return false;
   return true;
  };
  constexpr qint64 chunkSize=128*1024;
  QByteArray expectedBytes;
  expectedBytes.reserve(int(2*chunkSize));
  expectedBytes.append(int(chunkSize),'F');
  expectedBytes.append(int(chunkSize),'G');

  // 1. Write-phase stall on a still-reachable folder: shutdown() detaches within the stall limit
  //    AND removes put.gd's .part file BEFORE the hung worker ever unblocks.
  {
   struct Gate {
    std::atomic_bool entered{false};
    std::atomic_bool exited{false};
    QSemaphore allowCopy;
   };
   auto gate=std::make_shared<Gate>();
   bool released=false;
   Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
   const auto unblock=qScopeGuard([&]{if(!released)gate->allowCopy.release();});
   const auto id=reviewing(h);QVERIFY(!id.isEmpty());
   h.backend->exportBytes=expectedBytes;
   const QString dataRoot=h.dir.filePath("data");
   const QString outDir=h.dir.filePath("hung-folder");QVERIFY(QDir().mkpath(outDir));
   const QString dstHung=outDir+"/hung-clip.mp4";
   h.operations->recording().setSaveCopyShutdownStallTimeoutForTesting(50);
   h.operations->recording().setSaveCopyWorkerExitHookForTesting([gate]{gate->exited.store(true,std::memory_order_release);});
   h.operations->recording().setSaveCopyHooksForTesting(
    [](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;},
    {},
    [gate](const QString&,qint64){
     if(!gate->entered.exchange(true,std::memory_order_acq_rel)){
      gate->allowCopy.acquire();
     }
    });
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",dstHung}}).error);
   PUTGD_TRY_VERIFY(gate->entered.load(std::memory_order_acquire));
   QVERIFY(!noPartFiles(outDir));

   QElapsedTimer elapsed;
   elapsed.start();
   h.operations->shutdown();
   h.server.reset();
   h.history.reset();
   h.operations.reset();
   const qint64 shutdownMs=elapsed.elapsed();
   QVERIFY2(shutdownMs<500,qPrintable(QStringLiteral("shutdown + ~RecordingService took %1 ms").arg(shutdownMs)));
   QVERIFY(!QFileInfo::exists(dstHung));
   QVERIFY2(noPartFiles(outDir),"shutdown() must remove .part on detach before the hung worker unblocks");
   const QString pendingDir=dataRoot+QStringLiteral("/recording/pending-copies");
   QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.json"},QDir::Files).size(),1);
   QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.mp4"},QDir::Files).size(),1);

   // Release the hung worker and wait for it to unwind cleanly for ASan/LSan hygiene.
   released=true;
   gate->allowCopy.release();
   PUTGD_TRY_VERIFY(gate->exited.load(std::memory_order_acquire));
   QVERIFY(!QFileInfo::exists(dstHung));
   QVERIFY(noPartFiles(outDir));

   // Next startup recovers the full recording once.
   {
    OperationService restarted(dataRoot,h.settings,h.registry,h.source);
    QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
    PUTGD_TRY_VERIFY(restarted.ready());
    QCOMPARE(recoveredSpy.count(),1);
    const QJsonArray copies=recoveredSpy.at(0).at(0).toJsonArray();
    QCOMPARE(copies.size(),1);
    const QString recoveredPath=copies.first().toObject()["path"].toString();
    QCOMPARE(recoveredPath,dataRoot+QStringLiteral("/recovered-recordings/hung-clip.mp4"));
    struct stat recSt{};
    QCOMPARE(::lstat(QFile::encodeName(recoveredPath).constData(),&recSt),0);
    QVERIFY(S_ISREG(recSt.st_mode));
    QCOMPARE(recSt.st_mode&mode_t(0777),mode_t(0600));
    QCOMPARE(readFile(recoveredPath),expectedBytes);
    QVERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());
    restarted.shutdown();
   }
   {
    OperationService restarted2(dataRoot,h.settings,h.registry,h.source);
    QSignalSpy recoveredSpy2(&restarted2,&OperationService::recordingCopiesRecovered);
    PUTGD_TRY_VERIFY(restarted2.ready());
    QCOMPARE(recoveredSpy2.count(),0);
    restarted2.shutdown();
   }
  }

  // 2. Dead/hung folder where ::unlink itself blocks: shutdown() bounds the unlink helper (~500 ms)
  //    so Quit never hangs, preserves pending-copies/, and recovers cleanly on next start.
  {
   struct Gate {
    std::atomic_bool entered{false};
    std::atomic_bool exited{false};
    std::atomic_bool unlinkEntered{false};
    std::atomic_bool unlinkExited{false};
    QSemaphore allowCopy;
    QSemaphore allowUnlink;
   };
   auto gate=std::make_shared<Gate>();
   bool releasedCopy=false;
   bool releasedUnlink=false;
   Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
   const auto unblock=qScopeGuard([&]{
    if(!releasedUnlink)gate->allowUnlink.release();
    if(!releasedCopy)gate->allowCopy.release();
   });
   const auto id=reviewing(h);QVERIFY(!id.isEmpty());
   h.backend->exportBytes=expectedBytes;
   const QString dataRoot=h.dir.filePath("data");
   const QString outDir=h.dir.filePath("dead-unlink-folder");QVERIFY(QDir().mkpath(outDir));
   const QString dstDead=outDir+"/dead-unlink.mp4";
   h.operations->recording().setSaveCopyShutdownStallTimeoutForTesting(50);
   h.operations->recording().setSaveCopyWorkerExitHookForTesting([gate]{gate->exited.store(true,std::memory_order_release);});
   h.operations->recording().setSaveCopyUnlinkHookForTesting([gate](const QString&,std::function<void()> doUnlink){
    gate->unlinkEntered.store(true,std::memory_order_release);
    gate->allowUnlink.acquire();
    doUnlink();
    gate->unlinkExited.store(true,std::memory_order_release);
   });
   h.operations->recording().setSaveCopyHooksForTesting(
    [](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;},
    {},
    [gate](const QString&,qint64){
     if(!gate->entered.exchange(true,std::memory_order_acq_rel)){
      gate->allowCopy.acquire();
     }
    });
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",dstDead}}).error);
   PUTGD_TRY_VERIFY(gate->entered.load(std::memory_order_acquire));
   QVERIFY(!noPartFiles(outDir));

   QElapsedTimer elapsed;
   elapsed.start();
   h.operations->shutdown();
   h.server.reset();
   h.history.reset();
   h.operations.reset();
   const qint64 shutdownMs=elapsed.elapsed();
   const qint64 maxAllowedMs=550+putgd::test::scaled(1500);
   QVERIFY2(shutdownMs>=450&&shutdownMs<maxAllowedMs,
    qPrintable(QStringLiteral("expected bounded unlink wait (450..%1 ms), took %2 ms").arg(maxAllowedMs).arg(shutdownMs)));
   QVERIFY(gate->unlinkEntered.load(std::memory_order_acquire));
   QVERIFY(!QFileInfo::exists(dstDead));
   const QString pendingDir=dataRoot+QStringLiteral("/recording/pending-copies");
   QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.json"},QDir::Files).size(),1);
   QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.mp4"},QDir::Files).size(),1);

   // Release both detached threads cleanly for ASan/LSan hygiene.
   releasedUnlink=true;
   gate->allowUnlink.release();
   releasedCopy=true;
   gate->allowCopy.release();
   PUTGD_TRY_VERIFY(gate->unlinkExited.load(std::memory_order_acquire));
   PUTGD_TRY_VERIFY(gate->exited.load(std::memory_order_acquire));
   QVERIFY(!QFileInfo::exists(dstDead));
   QVERIFY(noPartFiles(outDir));

   OperationService restarted(dataRoot,h.settings,h.registry,h.source);
   QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
   PUTGD_TRY_VERIFY(restarted.ready());
   QCOMPARE(recoveredSpy.count(),1);
   const QJsonArray copies=recoveredSpy.at(0).at(0).toJsonArray();
   QCOMPARE(copies.size(),1);
   const QString recoveredPath=copies.first().toObject()["path"].toString();
   QCOMPARE(recoveredPath,dataRoot+QStringLiteral("/recovered-recordings/dead-unlink.mp4"));
   QCOMPARE(readFile(recoveredPath),expectedBytes);
   QVERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());
   restarted.shutdown();
  }
 }
 // Logout signals (SIGTERM / SIGHUP) during an in-flight cross-FS copy preserve pending-copies/
 // on disk and recover on next startup; deduplication, name sanitization, and corrupt/orphan
 // cleanup in recoverPendingCopies() work safely without clobbering existing files.
 void crossFsSaveCopyLogoutSignalAndRecoveryEdgeCases(){
  const QByteArray payload(1<<20,'L');
  if(!qEnvironmentVariableIsEmpty("PUTGD_TEST_LOGOUT_CHILD_DIR")){
   ::signal(SIGTERM,SIG_DFL);
   ::signal(SIGHUP,SIG_DFL);
   const QString workDir=qEnvironmentVariable("PUTGD_TEST_LOGOUT_CHILD_DIR");
   Harness h(true);
   if(!putgd::test::waitFor([&]{return h.operations->ready();}))return;
   const auto id=reviewing(h);
   if(id.isEmpty())return;
   h.backend->exportBytes=payload;
   const QString dataRoot=h.dir.filePath("data");
   const QString metaPath=workDir+QStringLiteral("/meta.json");
   const QString metaTmp=workDir+QStringLiteral("/meta.json.tmp");
   h.operations->recording().setSaveCopyHooksForTesting(
    [](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;},
    [metaPath,metaTmp,dataRoot](QThread*,const std::atomic_bool&){
     QJsonObject meta{{"dataRoot",dataRoot}};
     QFile f(metaTmp);
     if(f.open(QIODevice::WriteOnly|QIODevice::Truncate)){
      f.write(QJsonDocument(meta).toJson(QJsonDocument::Compact));
      f.flush();
      f.close();
      if(::rename(QFile::encodeName(metaTmp).constData(),QFile::encodeName(metaPath).constData())!=0)return;
     }
     for(;;)std::this_thread::sleep_for(std::chrono::milliseconds(50));
    });
   (void)h.rec("saveCopy",{{"id",id},{"path",workDir+QStringLiteral("/logout-clip.mp4")}});
   for(;;){
    QCoreApplication::processEvents(QEventLoop::AllEvents,50);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
   }
  }

  // 1. Abrupt logout signals (SIGTERM, SIGHUP): pending-copies/ survives and recovers once on next start.
  for(const int sig:{SIGTERM,SIGHUP}){
   QTemporaryDir workDir;QVERIFY(workDir.isValid());
   const QString childTmp=workDir.filePath("t");QVERIFY(QDir().mkpath(childTmp));
   const QString metaPath=workDir.filePath("meta.json");
   QProcess child;
   QProcessEnvironment env=QProcessEnvironment::systemEnvironment();
   env.insert(QStringLiteral("PUTGD_TEST_LOGOUT_CHILD_DIR"),workDir.path());
   env.insert(QStringLiteral("TMPDIR"),childTmp);
   child.setProcessEnvironment(env);
   const auto ensureDead=qScopeGuard([&]{
    if(child.state()!=QProcess::NotRunning){
     if(child.processId()>0)::kill(static_cast<pid_t>(child.processId()),SIGKILL);
     child.waitForFinished(5000);
    }
   });
   child.start(QCoreApplication::applicationFilePath(),{QStringLiteral("crossFsSaveCopyLogoutSignalAndRecoveryEdgeCases")});
   PUTGD_TRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(metaPath),15000);
   QJsonObject meta;
   {QFile f(metaPath);QVERIFY(f.open(QIODevice::ReadOnly));meta=QJsonDocument::fromJson(f.readAll()).object();}
   const QString dataRoot=meta["dataRoot"].toString();
   QVERIFY(!dataRoot.isEmpty());
   const qint64 pid=child.processId();QVERIFY(pid>0);
   QCOMPARE(::kill(static_cast<pid_t>(pid),sig),0);
   PUTGD_TRY_VERIFY_WITH_TIMEOUT(child.state()==QProcess::NotRunning,10000);

   ProviderRegistry registry;
   SettingsService settings(workDir.filePath("cfg.json"),[&registry](auto id,auto value){return registry.validate(id,value);});
   QVERIFY(settings.save(configuration(workDir.path(),true),{}));
   Source source;
   OperationService restarted(dataRoot,settings,registry,source);
   QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
   PUTGD_TRY_VERIFY(restarted.ready());
   QCOMPARE(recoveredSpy.count(),1);
   const QJsonArray copies=recoveredSpy.at(0).at(0).toJsonArray();
   QCOMPARE(copies.size(),1);
   const QString recoveredPath=copies.first().toObject()["path"].toString();
   QCOMPARE(recoveredPath,dataRoot+QStringLiteral("/recovered-recordings/logout-clip.mp4"));
   {QFile f(recoveredPath);QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(f.readAll(),payload);}
   restarted.shutdown();
  }

  // 2. recoverPendingCopies() deduplicates existing names (-2, -3), sanitizes traversal names,
  //    enforces 0700/0600 permissions, and cleans corrupt/missing/empty/symlink/orphan entries.
  {
   QTemporaryDir dir;QVERIFY(dir.isValid());
   const QString stagingRoot=dir.filePath("recording");
   const QString pendingDir=stagingRoot+QStringLiteral("/pending-copies");
   const QString recoveredRoot=dir.filePath("recovered-recordings");
   QVERIFY(QDir().mkpath(pendingDir));
   auto writeRaw=[](const QString& path,const QByteArray& bytes){
    QFile f(path);
    return f.open(QIODevice::WriteOnly|QIODevice::Truncate)&&f.write(bytes)==bytes.size();
   };
   // Two valid copies with the same fileName -> demo.mp4 and demo-2.mp4.
   QVERIFY(writeRaw(pendingDir+"/01.mp4","first-video-bytes"));
   QVERIFY(writeRaw(pendingDir+"/01.json",QJsonDocument(QJsonObject{{"id","01"},{"file","01.mp4"},{"destination","/mnt/a/demo.mp4"},{"fileName","demo.mp4"},{"bytes",17},{"created","2026-12-31T00:00:00.000Z"}}).toJson(QJsonDocument::Compact)));
   QVERIFY(writeRaw(pendingDir+"/02.mp4","second-video-bytes"));
   QVERIFY(writeRaw(pendingDir+"/02.json",QJsonDocument(QJsonObject{{"id","02"},{"file","02.mp4"},{"destination","/mnt/a/demo.mp4"},{"fileName","demo.mp4"},{"bytes",18},{"created","2026-12-31T00:00:01.000Z"}}).toJson(QJsonDocument::Compact)));
   // Path traversal in fileName -> sanitized to recording.webm inside recoveredRoot.
   QVERIFY(writeRaw(pendingDir+"/03.webm","third-video-bytes"));
   QVERIFY(writeRaw(pendingDir+"/03.json",QJsonDocument(QJsonObject{{"id","03"},{"file","03.webm"},{"destination","/mnt/a/x.webm"},{"fileName","../../evil.webm"},{"bytes",17},{"created","2026-12-31T00:00:02.000Z"}}).toJson(QJsonDocument::Compact)));
   // Corrupt JSON, missing data file, empty data file, symlink data file, and orphan data file.
   QVERIFY(writeRaw(pendingDir+"/04.json","{not-valid-json"));
   QVERIFY(writeRaw(pendingDir+"/05.json",QJsonDocument(QJsonObject{{"id","05"},{"file","missing.mp4"},{"fileName","missing.mp4"}}).toJson(QJsonDocument::Compact)));
   QVERIFY(writeRaw(pendingDir+"/06.mp4",""));
   QVERIFY(writeRaw(pendingDir+"/06.json",QJsonDocument(QJsonObject{{"id","06"},{"file","06.mp4"},{"fileName","empty.mp4"}}).toJson(QJsonDocument::Compact)));
   const QString outsideTarget=dir.filePath("outside.mp4");
   QVERIFY(writeRaw(outsideTarget,"must-stay-untouched"));
   QCOMPARE(::symlink(QFile::encodeName(outsideTarget).constData(),QFile::encodeName(pendingDir+"/07.mp4").constData()),0);
   QVERIFY(writeRaw(pendingDir+"/07.json",QJsonDocument(QJsonObject{{"id","07"},{"file","07.mp4"},{"fileName","sym.mp4"}}).toJson(QJsonDocument::Compact)));
   QVERIFY(writeRaw(pendingDir+"/08-orphan.mp4","orphan-bytes"));

   const QJsonArray recovered=RecordingService::recoverPendingCopies(stagingRoot,recoveredRoot);
   QCOMPARE(recovered.size(),3);
   QCOMPARE(recovered[0].toObject()["fileName"].toString(),QString("demo.mp4"));
   QCOMPARE(recovered[1].toObject()["fileName"].toString(),QString("demo-2.mp4"));
   QCOMPARE(recovered[2].toObject()["fileName"].toString(),QString("recording.webm"));
   struct stat dirSt{};
   QCOMPARE(::lstat(QFile::encodeName(recoveredRoot).constData(),&dirSt),0);
   QCOMPARE(dirSt.st_mode&mode_t(0777),mode_t(0700));
   for(const auto& v:recovered){
    struct stat st{};
    const QString p=v.toObject()["path"].toString();
    QVERIFY(p.startsWith(recoveredRoot+QLatin1Char('/')));
    QCOMPARE(::lstat(QFile::encodeName(p).constData(),&st),0);
    QVERIFY(S_ISREG(st.st_mode));
    QCOMPARE(st.st_mode&mode_t(0777),mode_t(0600));
   }
   QVERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());
   {QFile f(outsideTarget);QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(f.readAll(),QByteArray("must-stay-untouched"));}
   QVERIFY(RecordingService::recoverPendingCopies(stagingRoot,recoveredRoot).isEmpty());
  }
 }
 // A failed Save a copy keeps its pending-copies/ handoff after returning to Reviewing so
 // quitting shortly after (~0.3 s) or 10 s later still recovers the intact recording once.
 void failedSaveCopySurvivesQuitBeforeAndTenSecondsAfter(){
  auto readFile=[](const QString& path){
   QFile f(path);
   return f.open(QIODevice::ReadOnly)?f.readAll():QByteArray();
  };
  auto forceExdev=[](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;};

  // Order 1 (cross-FS & same-FS): failure completes BEFORE Quit (~0.3 s later) -> recovers once.
  for(const bool crossFs:{true,false}){
   Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
   const auto id=reviewing(h);QVERIFY(!id.isEmpty());
   const QByteArray expectedBytes=h.backend->exportBytes;
   const QString dataRoot=h.dir.filePath("data");
   const QString pendingDir=dataRoot+QStringLiteral("/recording/pending-copies");
   if(crossFs)h.operations->recording().setSaveCopyHooksForTesting(forceExdev);
   const QString blocker=h.dir.filePath(crossFs?"lost-share-cross":"lost-share-same");
   {QFile f(blocker);QVERIFY(f.open(QIODevice::WriteOnly));f.write("not-a-dir");}
   const QString fileName=crossFs?QStringLiteral("lost-share.mp4"):QStringLiteral("same-fs-lost.mp4");
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",blocker+QLatin1Char('/')+fileName}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   {
    const auto last=h.rec("inspect",{{"id",id}}).result["lastExport"].toObject();
    QCOMPARE(last["status"].toString(),QString("failed"));
    QCOMPARE(last["error"].toObject()["code"].toString(),QString("local_save_failed"));
   }
   PUTGD_COMPARE_STEADY(QDir(pendingDir).entryList(QStringList{"*.mp4"},QDir::Files).size(),1,300);
   QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.json"},QDir::Files).size(),1);

   h.operations->shutdown();
   h.server.reset();h.history.reset();h.operations.reset();

   {
    OperationService restarted(dataRoot,h.settings,h.registry,h.source);
    QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
    PUTGD_TRY_VERIFY(restarted.ready());
    QCOMPARE(recoveredSpy.count(),1);
    const QJsonArray copies=recoveredSpy.at(0).at(0).toJsonArray();
    QCOMPARE(copies.size(),1);
    QCOMPARE(restarted.takeRecoveredRecordingCopies(),copies);
    QVERIFY(restarted.takeRecoveredRecordingCopies().isEmpty());
    const QJsonObject item=copies.first().toObject();
    const QString recoveredPath=item["path"].toString();
    QCOMPARE(item["fileName"].toString(),fileName);
    QCOMPARE(recoveredPath,dataRoot+QStringLiteral("/recovered-recordings/")+fileName);
    struct stat recSt{};
    QCOMPARE(::lstat(QFile::encodeName(recoveredPath).constData(),&recSt),0);
    QVERIFY(S_ISREG(recSt.st_mode));
    QCOMPARE(recSt.st_mode&mode_t(0777),mode_t(0600));
    QCOMPARE(readFile(recoveredPath),expectedBytes);
    QVERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());
    restarted.shutdown();
   }
   {
    OperationService restartedAgain(dataRoot,h.settings,h.registry,h.source);
    QSignalSpy recoveredSpyAgain(&restartedAgain,&OperationService::recordingCopiesRecovered);
    PUTGD_TRY_VERIFY(restartedAgain.ready());
    QCOMPARE(recoveredSpyAgain.count(),0);
    QVERIFY(restartedAgain.takeRecoveredRecordingCopies().isEmpty());
    restartedAgain.shutdown();
   }
  }

  // Order 3: Quit 10 seconds AFTER the failure -> kept file stays across 10 s of live event loop
  // and recovers once on next startup.
  {
   Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
   const auto id=reviewing(h);QVERIFY(!id.isEmpty());
   const QByteArray expectedBytes=h.backend->exportBytes;
   const QString dataRoot=h.dir.filePath("data");
   const QString pendingDir=dataRoot+QStringLiteral("/recording/pending-copies");
   h.operations->recording().setSaveCopyHooksForTesting(forceExdev);
   const QString blocker=h.dir.filePath("lost-share-ten-sec");
   {QFile f(blocker);QVERIFY(f.open(QIODevice::WriteOnly));f.write("not-a-dir");}
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",blocker+"/after-ten-seconds.mp4"}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("failed"));

   QElapsedTimer waited;
   waited.start();
   PUTGD_COMPARE_STEADY(QDir(pendingDir).entryList(QStringList{"*.mp4"},QDir::Files).size(),1,10050);
   QVERIFY2(waited.elapsed()>=10000,qPrintable(QStringLiteral("waited only %1 ms").arg(waited.elapsed())));
   QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.json"},QDir::Files).size(),1);

   h.operations->shutdown();
   h.server.reset();h.history.reset();h.operations.reset();

   {
    OperationService restarted(dataRoot,h.settings,h.registry,h.source);
    QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
    PUTGD_TRY_VERIFY(restarted.ready());
    QCOMPARE(recoveredSpy.count(),1);
    const QJsonArray copies=recoveredSpy.at(0).at(0).toJsonArray();
    QCOMPARE(copies.size(),1);
    const QString recoveredPath=copies.first().toObject()["path"].toString();
    QCOMPARE(recoveredPath,dataRoot+QStringLiteral("/recovered-recordings/after-ten-seconds.mp4"));
    struct stat recSt{};
    QCOMPARE(::lstat(QFile::encodeName(recoveredPath).constData(),&recSt),0);
    QVERIFY(S_ISREG(recSt.st_mode));
    QCOMPARE(recSt.st_mode&mode_t(0777),mode_t(0600));
    QCOMPARE(readFile(recoveredPath),expectedBytes);
    QVERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());
    restarted.shutdown();
   }
   {
    OperationService restartedAgain(dataRoot,h.settings,h.registry,h.source);
    QSignalSpy recoveredSpyAgain(&restartedAgain,&OperationService::recordingCopiesRecovered);
    PUTGD_TRY_VERIFY(restartedAgain.ready());
    QCOMPARE(recoveredSpyAgain.count(),0);
    restartedAgain.shutdown();
   }
  }
 }
 // After a failed Save a copy, saving again (cross-FS or same-FS), uploading, or discarding
 // removes the kept pending-copies/ handoff so next start offers nothing; consecutive failures
 // keep exactly one data file and one sidecar in pending-copies/.
 void failedSaveCopyCleanupOnSaveUploadMultipleFailuresAndDiscard(){
  auto readFile=[](const QString& path){
   QFile f(path);
   return f.open(QIODevice::ReadOnly)?f.readAll():QByteArray();
  };
  auto forceExdev=[](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;};

  // 1. Save again after failure (both cross-FS retry and same-FS retry): succeeds, removes
  //    pending-copies/, and next start recovers nothing and emits no notice.
  for(const bool retryCrossFs:{true,false}){
   Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
   const auto id=reviewing(h);QVERIFY(!id.isEmpty());
   const QString dataRoot=h.dir.filePath("data");
   const QString pendingDir=dataRoot+QStringLiteral("/recording/pending-copies");
   h.operations->recording().setSaveCopyHooksForTesting(forceExdev);
   const QString blocker=h.dir.filePath(retryCrossFs?"blocker-retry-cross":"blocker-retry-same");
   {QFile f(blocker);QVERIFY(f.open(QIODevice::WriteOnly));f.write("not-a-dir");}
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",blocker+"/failed-first.mp4"}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("failed"));
   QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.mp4"},QDir::Files).size(),1);
   QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.json"},QDir::Files).size(),1);

   if(!retryCrossFs)h.operations->recording().setSaveCopyHooksForTesting({});
   const QString okDir=h.dir.filePath(retryCrossFs?"ok-retry-cross":"ok-retry-same");
   QVERIFY(QDir().mkpath(okDir));
   const QString okPath=okDir+"/saved-retry.mp4";
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",okPath}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("saved"));
   QCOMPARE(readFile(okPath),h.backend->exportBytes);
   QVERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());

   h.operations->shutdown();
   h.server.reset();h.history.reset();h.operations.reset();
   OperationService restarted(dataRoot,h.settings,h.registry,h.source);
   QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
   PUTGD_TRY_VERIFY(restarted.ready());
   QCOMPARE(recoveredSpy.count(),0);
   QVERIFY(restarted.takeRecoveredRecordingCopies().isEmpty());
   QVERIFY(!QDir(dataRoot+QStringLiteral("/recovered-recordings")).exists());
   restarted.shutdown();
  }

  // 2. Upload after failure: succeeds, removes pending-copies/, and next start offers nothing.
  {
   Harness h(false);uploadRecordings(h,{});PUTGD_TRY_VERIFY(h.operations->ready());
   const auto id=reviewing(h);QVERIFY(!id.isEmpty());
   const QString dataRoot=h.dir.filePath("data");
   const QString pendingDir=dataRoot+QStringLiteral("/recording/pending-copies");
   h.operations->recording().setSaveCopyHooksForTesting(forceExdev);
   const QString blocker=h.dir.filePath("blocker-upload");
   {QFile f(blocker);QVERIFY(f.open(QIODevice::WriteOnly));f.write("not-a-dir");}
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",blocker+"/before-upload.mp4"}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("failed"));
   QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.mp4"},QDir::Files).size(),1);
   QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.json"},QDir::Files).size(),1);

   const auto uploaded=h.rec("upload",{{"id",id},{"revision",1}});
   QVERIFY2(!uploaded.error,qPrintable(uploaded.error.message));
   Operation op;QVERIFY(settled(h,id,op));
   QCOMPARE(op.stateName(),QString("completed"));
   QCOMPARE(op.items.value(0).uploadStatus,QString("uploaded"));
   QCOMPARE(h.provider->uploads.load(),1);
   PUTGD_TRY_VERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());

   h.operations->shutdown();
   h.server.reset();h.history.reset();h.operations.reset();
   OperationService restarted(dataRoot,h.settings,h.registry,h.source);
   QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
   PUTGD_TRY_VERIFY(restarted.ready());
   QCOMPARE(recoveredSpy.count(),0);
   QVERIFY(restarted.takeRecoveredRecordingCopies().isEmpty());
   QVERIFY(!QDir(dataRoot+QStringLiteral("/recovered-recordings")).exists());
   restarted.shutdown();
  }

  // 3. Several failures in a row (3 consecutive failures): leaves exactly 1 data file and
  //    1 sidecar in pending-copies/, and Quit -> next start recovers exactly 1 file.
  {
   Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
   const auto id=reviewing(h);QVERIFY(!id.isEmpty());
   const QByteArray expectedBytes=h.backend->exportBytes;
   const QString dataRoot=h.dir.filePath("data");
   const QString pendingDir=dataRoot+QStringLiteral("/recording/pending-copies");
   h.operations->recording().setSaveCopyHooksForTesting(forceExdev);
   const QString blocker=h.dir.filePath("blocker-multi");
   {QFile f(blocker);QVERIFY(f.open(QIODevice::WriteOnly));f.write("not-a-dir");}

   for(const QString& name:{QStringLiteral("try-1.mp4"),QStringLiteral("try-2.mp4"),QStringLiteral("try-3.mp4")}){
    QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",blocker+QLatin1Char('/')+name}}).error);
    PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
    QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("failed"));
    QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.mp4"},QDir::Files).size(),1);
    QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.json"},QDir::Files).size(),1);
   }

   h.operations->shutdown();
   h.server.reset();h.history.reset();h.operations.reset();
   OperationService restarted(dataRoot,h.settings,h.registry,h.source);
   QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
   PUTGD_TRY_VERIFY(restarted.ready());
   QCOMPARE(recoveredSpy.count(),1);
   const QJsonArray copies=recoveredSpy.at(0).at(0).toJsonArray();
   QCOMPARE(copies.size(),1);
   const QJsonObject item=copies.first().toObject();
   QCOMPARE(item["fileName"].toString(),QString("try-3.mp4"));
   const QString recoveredPath=item["path"].toString();
   QCOMPARE(recoveredPath,dataRoot+QStringLiteral("/recovered-recordings/try-3.mp4"));
   struct stat recSt{};
   QCOMPARE(::lstat(QFile::encodeName(recoveredPath).constData(),&recSt),0);
   QVERIFY(S_ISREG(recSt.st_mode));
   QCOMPARE(recSt.st_mode&mode_t(0777),mode_t(0600));
   QCOMPARE(readFile(recoveredPath),expectedBytes);
   QVERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());
   restarted.shutdown();
  }

  // 4. Discard after failure: removes pending-copies/ immediately, and Quit -> next start offers nothing.
  {
   Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
   const auto id=reviewing(h);QVERIFY(!id.isEmpty());
   const QString dataRoot=h.dir.filePath("data");
   const QString pendingDir=dataRoot+QStringLiteral("/recording/pending-copies");
   h.operations->recording().setSaveCopyHooksForTesting(forceExdev);
   const QString blocker=h.dir.filePath("blocker-discard");
   {QFile f(blocker);QVERIFY(f.open(QIODevice::WriteOnly));f.write("not-a-dir");}
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",blocker+"/discard-me.mp4"}}).error);
   PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("failed"));
   QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.mp4"},QDir::Files).size(),1);
   QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.json"},QDir::Files).size(),1);

   const auto discarded=h.rec("cancel",{{"id",id}});
   QVERIFY2(!discarded.error,qPrintable(discarded.error.message));
   QCOMPARE(discarded.result["state"].toString(),QString("cancelled"));
   QVERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());

   h.operations->shutdown();
   h.server.reset();h.history.reset();h.operations.reset();
   OperationService restarted(dataRoot,h.settings,h.registry,h.source);
   QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
   PUTGD_TRY_VERIFY(restarted.ready());
   QCOMPARE(recoveredSpy.count(),0);
   QVERIFY(restarted.takeRecoveredRecordingCopies().isEmpty());
   QVERIFY(!QDir(dataRoot+QStringLiteral("/recovered-recordings")).exists());
   restarted.shutdown();
  }
 }
 // #4568: a recording nobody saved, uploaded or discarded is kept, whatever ended it, and everything else leaves nothing.
 void unsavedRecordingIsKept_data(){
  QTest::addColumn<QString>("ending");QTest::addColumn<QString>("kept");  // "" nothing, "now" while put.gd runs, "next" at its next start
  for(const auto* row:{"quit in the review","quit while recording","quit while exporting","copy cancelled, then quit","put.gd crashes in the review","put.gd crashes while recording"})QTest::newRow(row)<<QString(row)<<QString("next");
  for(const auto* row:{"helper stops in the review","helper stops while recording","helper stops while exporting","copy cancelled, then helper stops","session ends, helper stops while recording","upload not stored"})QTest::newRow(row)<<QString(row)<<QString("now");
  for(const auto* row:{"discard","discard while recording","discard in the window","cancel before recording","no picture yet","saved, then quit","saved, then helper stops","saved, then put.gd crashes","uploaded"})QTest::newRow(row)<<QString(row)<<QString();
 }
 void unsavedRecordingIsKept(){
  QFETCH(QString,ending);QFETCH(QString,kept);
  const auto files=[](const QString& root){QStringList out;QDirIterator it(root,QDir::Files|QDir::Hidden,QDirIterator::Subdirectories);while(it.hasNext())out.append(it.next());return out;};
  Harness h(!ending.contains("upload"));if(ending.contains("upload"))uploadRecordings(h,{});PUTGD_TRY_VERIFY(h.operations->ready());
  const QString dataRoot=h.dir.filePath("data"),staged=dataRoot+"/recording",folder=dataRoot+"/recovered-recordings";
  if(ending=="no picture yet")h.backend->clip="\x1a\x45\xdf\xa3 headers only";
  const QByteArray clip=h.backend->clip;
  const auto id=ending.contains("recording")||ending=="no picture yet"?h.prepareReady():reviewing(h);QVERIFY(!id.isEmpty());
  if(ending.endsWith("while recording")||ending=="no picture yet")QCOMPARE(h.rec("start",{{"id",id}}).result["state"].toString(),QString("recording"));
  const QString own=h.backend->staging;
  if(ending.startsWith("saved")){
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",h.dir.filePath("mine.mp4")}}).error);PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));
   QCOMPARE(h.rec("inspect",{{"id",id}}).result["lastExport"].toObject()["status"].toString(),QString("saved"));
  }
  if(ending.endsWith("while exporting")){h.backend->deferExports=true;QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",h.dir.filePath("never.mp4")}}).error);QCOMPARE(h.state(id),QString("exporting"));}
  if(ending.startsWith("copy cancelled")){
   // A copy to another file system, cancelled halfway: nothing is saved, so the recording still counts as unsaved.
   h.operations->recording().setSaveCopyHooksForTesting([](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;},
    [](QThread*,const std::atomic_bool& cancel){const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(10);while(!cancel.load()&&std::chrono::steady_clock::now()<end)std::this_thread::sleep_for(std::chrono::milliseconds(5));});
   QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",h.dir.filePath("never.mp4")}}).error);PUTGD_TRY_VERIFY(QFileInfo::exists(own+"/copy-kept"));
   QVERIFY(!h.rec("review",{{"id",id},{"action","cancelExport"}}).error);PUTGD_TRY_COMPARE(h.state(id),QString("reviewing"));QVERIFY(!QFileInfo::exists(h.dir.filePath("never.mp4")));
  }
  // The recorder went first as the session ended: nobody saw that notice, so the next start says it again.
  const bool unseen=ending.startsWith("session ends");if(!unseen)h.operations->recording().setNoticeSeenForTesting(0);
  QSignalSpy now(h.operations.get(),&OperationService::recordingCopiesRecovered);
  const QString crash=h.dir.filePath("crash");
  if(ending.contains("helper stops")||ending=="no picture yet")h.backend->sink({{"id",id},{"event","failed"},{"error",Error{"recording_helper_crashed","The recording helper stopped",{}}.toJson()}});
  else if(ending.startsWith("discard in"))h.backend->sink({{"id",id},{"event","cancelled"}});
  else if(ending.startsWith("discard")||ending.startsWith("cancel"))QVERIFY(!h.rec("cancel",{{"id",id}}).error);
  else if(ending=="uploaded"){QVERIFY(!h.rec("upload",{{"id",id},{"revision",1}}).error);Operation op;QVERIFY(settled(h,id,op));QCOMPARE(op.stateName(),QString("completed"));}
  else if(ending=="upload not stored"){
   // Nothing can be stored: put.gd never gets a copy of its own, so there is nothing to retry from either.
   QVERIFY(QDir().rename(dataRoot+"/artifacts",dataRoot+"/artifacts-away"));{QFile block(dataRoot+"/artifacts");QVERIFY(block.open(QIODevice::WriteOnly));}
   QVERIFY(!h.rec("upload",{{"id",id},{"revision",1}}).error);
   HistoryStore journal(h.operations->databasePath());PUTGD_TRY_COMPARE(journal.operation(id).stateName(),QString("failed"));
  }
  const auto checkEntry=[&](const QJsonObject& entry){
   QCOMPARE(entry["id"].toString(),id);QVERIFY(entry["original"].toBool());QVERIFY(entry["moved"].toBool());
   const QFileInfo file(entry["path"].toString());QCOMPARE(file.absolutePath(),folder);QVERIFY2(QRegularExpression("^recording-\\d{4}-\\d\\d-\\d\\d-\\d{6}\\.mkv$").match(file.fileName()).hasMatch(),qPrintable(file.fileName()));
   QFile bytes(file.filePath());QVERIFY(bytes.open(QIODevice::ReadOnly));QCOMPARE(bytes.readAll(),clip);
   struct stat st{};QCOMPARE(::stat(QFile::encodeName(file.filePath()).constData(),&st),0);QCOMPARE(st.st_mode&mode_t(0777),mode_t(0600));
   QCOMPARE(::stat(QFile::encodeName(folder).constData(),&st),0);QCOMPARE(st.st_mode&mode_t(0777),mode_t(0700));
  };
  if(kept=="now"){
   PUTGD_TRY_COMPARE(now.count(),1);const auto entry=now[0][0].toJsonArray().first().toObject();checkEntry(entry);if(QTest::currentTestFailed())return;
   PUTGD_TRY_VERIFY(!QDir(own).exists());PUTGD_TRY_COMPARE(files(staged).size(),unseen?1:0);
   // An agent hears the same as the notice says, and the failed recording names the file too.
   const auto answer=h.rec("recovered").result;
   QCOMPARE(answer["folder"].toString(),folder);QCOMPARE(answer["files"].toInt(),1);QCOMPARE(answer["recordings"].toArray(),QJsonArray{entry});QCOMPARE(answer["message"].toString(),RecordingService::keptMessage({entry}));
   QVERIFY(answer["message"].toString().contains("aren't in it"));QVERIFY(answer["message"].toString().contains(entry["fileName"].toString()));
   if(ending.contains("helper")){HistoryStore journal(h.operations->databasePath());PUTGD_TRY_COMPARE(journal.operation(id).stateName(),QString("failed"));QCOMPARE(journal.operation(id).error.details["recovered"].toObject()["path"],entry["path"]);}
  } else if(!ending.contains("then")&&kept.isEmpty())PUTGD_TRY_VERIFY(!QDir(own).exists());
  if(ending.contains("crashes"))QVERIFY(QProcess::execute("cp",{"-a",staged,crash})==0);
  h.operations->shutdown();h.server.reset();h.history.reset();h.operations.reset();
  // The recording without its covers doesn't lie around until the next start.
  if(ending=="saved, then quit")QVERIFY(!QDir(own).exists());
  if(ending=="upload not stored"){QVERIFY(QFile::remove(dataRoot+"/artifacts"));QVERIFY(QDir().rename(dataRoot+"/artifacts-away",dataRoot+"/artifacts"));}
  if(ending.contains("crashes")){QVERIFY(QDir(staged).removeRecursively());QVERIFY(QDir().rename(crash,staged));}
  // Twice: what the first start said, the second doesn't repeat.
  for(int start=0;start<2;++start){
   OperationService restarted(dataRoot,h.settings,h.registry,h.source);QSignalSpy next(&restarted,&OperationService::recordingCopiesRecovered);
   PUTGD_TRY_VERIFY(restarted.ready());QCoreApplication::processEvents();
   QCOMPARE(next.count(),(kept=="next"||unseen)&&start==0?1:0);
   if(next.count()){checkEntry(next[0][0].toJsonArray().first().toObject());if(QTest::currentTestFailed())return;}
   restarted.shutdown();
  }
  QCOMPARE(files(folder).size(),kept.isEmpty()?0:1);QCOMPARE(files(staged),QStringList{});
 }
 // The recovered recordings folder can't be written: the recording stays where it is, put.gd says so at every
 // start, and moves it once it can.
 void unsavedRecordingStaysWhenItCannotBeMoved(){
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());const QString dataRoot=h.dir.filePath("data"),folder=dataRoot+"/recovered-recordings";
  {QFile block(folder);QVERIFY(block.open(QIODevice::WriteOnly));}
  const auto id=reviewing(h);QVERIFY(!id.isEmpty());const auto clip=h.backend->clip;const QString stays=h.backend->staging+"/recording.mkv";
  QSignalSpy now(h.operations.get(),&OperationService::recordingCopiesRecovered);
  h.backend->sink({{"id",id},{"event","failed"},{"error",Error{"recording_helper_crashed","The recording helper stopped",{}}.toJson()}});
  PUTGD_TRY_COMPARE(now.count(),1);
  const auto check=[&](const QJsonArray& items,const QString& path,bool moved){
   QCOMPARE(items.size(),1);const auto entry=items.first().toObject();QCOMPARE(entry["path"].toString(),path);QCOMPARE(entry["moved"].toBool(),moved);
   const auto said=RecordingService::keptMessage(items);QVERIFY2(said.contains("couldn't move it")==!moved&&said.contains(QFileInfo(path).fileName()),qPrintable(said));
   QFile file(path);QVERIFY(file.open(QIODevice::ReadOnly));QCOMPARE(file.readAll(),clip);
  };
  check(now[0][0].toJsonArray(),stays,false);if(QTest::currentTestFailed())return;
  // One that was moved beside one that wasn't: the message says both.
  const QJsonArray left=now[0][0].toJsonArray(),moved{QJsonObject{{"path",folder+"/recording-1.mkv"},{"moved",true}}};
  QCOMPARE(RecordingService::keptMessage({left[0],moved[0]}),RecordingService::keptMessage(moved)+"\n"+RecordingService::keptMessage(left));
  h.operations->shutdown();h.server.reset();h.history.reset();h.operations.reset();
  for(const bool blocked:{true,false}){
   if(!blocked)QVERIFY(QFile::remove(folder));
   OperationService restarted(dataRoot,h.settings,h.registry,h.source);QSignalSpy next(&restarted,&OperationService::recordingCopiesRecovered);
   PUTGD_TRY_COMPARE(next.count(),1);const auto items=next[0][0].toJsonArray();
   check(items,blocked?stays:items.first().toObject()["path"].toString(),!blocked);if(QTest::currentTestFailed())return;
   if(!blocked)QVERIFY(items.first().toObject()["path"].toString().startsWith(folder));
   restarted.shutdown();
  }
  QVERIFY(!QFileInfo::exists(stays));
 }
 // Slow cross-FS copy that streams steady progress for > 15 s during shutdown() finishes
 // completely under the real default 10 s stall timeout (no total cap while progressing)
 // and lands intact (0600, no .part, empty pending-copies/, no next-start recovery notice).
 void crossFsSaveCopySlowProgressExceedsFifteenSecondsDuringShutdown(){
  auto readFile=[](const QString& path){
   QFile f(path);
   return f.open(QIODevice::ReadOnly)?f.readAll():QByteArray();
  };
  const auto noPartFiles=[](const QString& dir){
   for(const auto& name:QDir(dir).entryList(QDir::Files|QDir::Hidden))
    if(name.endsWith(QStringLiteral(".part")))return false;
   return true;
  };
  constexpr qint64 chunkSize=128*1024;
  constexpr int chunkCount=17;
  QByteArray payload;
  payload.reserve(int(chunkCount*chunkSize));
  for(int i=0;i<chunkCount;++i)payload.append(int(chunkSize),char('A'+(i%26)));
  const qint64 totalBytes=payload.size();

  struct Gate {
   std::atomic_bool entered{false};
   std::atomic_bool exited{false};
   std::atomic_bool abort{false};
   std::atomic<const std::atomic_bool*> cancel{nullptr};
   QSemaphore allowStream;
  };
  auto gate=std::make_shared<Gate>();
  bool released=false;
  Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
  const auto unblock=qScopeGuard([&]{
   gate->abort.store(true,std::memory_order_release);
   if(!released)gate->allowStream.release();
  });
  const auto id=reviewing(h);QVERIFY(!id.isEmpty());
  h.backend->exportBytes=payload;
  const QString dataRoot=h.dir.filePath("data");
  const QString pendingDir=dataRoot+QStringLiteral("/recording/pending-copies");
  const QString outDir=h.dir.filePath("slow-progress-out");QVERIFY(QDir().mkpath(outDir));
  const QString dst=outDir+"/slow-progress.mp4";
  h.operations->recording().setSaveCopyWorkerExitHookForTesting([gate]{
   gate->exited.store(true,std::memory_order_release);
  });
  h.operations->recording().setSaveCopyHooksForTesting(
   [](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;},
   [gate](QThread*,const std::atomic_bool& cancel){
    gate->cancel.store(&cancel,std::memory_order_release);
   },
   [gate,totalBytes](const QString&,qint64 bytesWritten){
    if(!gate->entered.exchange(true,std::memory_order_acq_rel)){
     gate->allowStream.acquire();
    }
    if(bytesWritten>=totalBytes)return;
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(1000);
    while(std::chrono::steady_clock::now()<deadline){
     const auto* cancel=gate->cancel.load(std::memory_order_acquire);
     if(gate->abort.load(std::memory_order_acquire)||(cancel&&cancel->load()))return;
     std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
   });
  QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",dst}}).error);
  PUTGD_TRY_VERIFY(gate->entered.load(std::memory_order_acquire));

  QElapsedTimer elapsed;
  elapsed.start();
  released=true;
  gate->allowStream.release();
  h.operations->shutdown();
  const qint64 shutdownMs=elapsed.elapsed();
  QVERIFY2(shutdownMs>=15500,qPrintable(QStringLiteral("expected > 15 s slow copy during shutdown, took %1 ms").arg(shutdownMs)));
  QVERIFY(gate->exited.load(std::memory_order_acquire));
  QVERIFY(QFileInfo::exists(dst));
  struct stat dstSt{};
  QCOMPARE(::lstat(QFile::encodeName(dst).constData(),&dstSt),0);
  QVERIFY(S_ISREG(dstSt.st_mode));
  QCOMPARE(dstSt.st_mode&mode_t(0777),mode_t(0600));
  QCOMPARE(readFile(dst),payload);
  QVERIFY(noPartFiles(outDir));
  QVERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());

  h.server.reset();h.history.reset();h.operations.reset();
  OperationService restarted(dataRoot,h.settings,h.registry,h.source);
  QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
  PUTGD_TRY_VERIFY(restarted.ready());
  QCOMPARE(recoveredSpy.count(),0);
  QVERIFY(restarted.takeRecoveredRecordingCopies().isEmpty());
  QVERIFY(!QDir(dataRoot+QStringLiteral("/recovered-recordings")).exists());
  restarted.shutdown();
 }
 // A 5-second zero-progress pause mid-copy during shutdown() stays under the default 10 s
 // stall timeout, resumes cleanly, and lands intact at the chosen destination.
 void crossFsSaveCopyFiveSecondPauseDuringShutdownCompletes(){
  auto readFile=[](const QString& path){
   QFile f(path);
   return f.open(QIODevice::ReadOnly)?f.readAll():QByteArray();
  };
  const auto noPartFiles=[](const QString& dir){
   for(const auto& name:QDir(dir).entryList(QDir::Files|QDir::Hidden))
    if(name.endsWith(QStringLiteral(".part")))return false;
   return true;
  };
  constexpr qint64 chunkSize=128*1024;
  constexpr int chunkCount=4;
  QByteArray payload;
  payload.reserve(int(chunkCount*chunkSize));
  for(int i=0;i<chunkCount;++i)payload.append(int(chunkSize),char('a'+(i%26)));

  struct Gate {
   std::atomic_bool entered{false};
   std::atomic_bool exited{false};
   std::atomic_bool abort{false};
   std::atomic<const std::atomic_bool*> cancel{nullptr};
   QSemaphore allowStream;
  };
  auto gate=std::make_shared<Gate>();
  bool released=false;
  Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
  const auto unblock=qScopeGuard([&]{
   gate->abort.store(true,std::memory_order_release);
   if(!released)gate->allowStream.release();
  });
  const auto id=reviewing(h);QVERIFY(!id.isEmpty());
  h.backend->exportBytes=payload;
  const QString dataRoot=h.dir.filePath("data");
  const QString pendingDir=dataRoot+QStringLiteral("/recording/pending-copies");
  const QString outDir=h.dir.filePath("mid-pause-out");QVERIFY(QDir().mkpath(outDir));
  const QString dst=outDir+"/mid-pause.mp4";
  h.operations->recording().setSaveCopyWorkerExitHookForTesting([gate]{
   gate->exited.store(true,std::memory_order_release);
  });
  h.operations->recording().setSaveCopyHooksForTesting(
   [](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;},
   [gate](QThread*,const std::atomic_bool& cancel){
    gate->cancel.store(&cancel,std::memory_order_release);
   },
   [gate](const QString&,qint64){
    if(gate->entered.exchange(true,std::memory_order_acq_rel))return;
    gate->allowStream.acquire();
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(5100);
    while(std::chrono::steady_clock::now()<deadline){
     const auto* cancel=gate->cancel.load(std::memory_order_acquire);
     if(gate->abort.load(std::memory_order_acquire)||(cancel&&cancel->load()))return;
     std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
   });
  QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",dst}}).error);
  PUTGD_TRY_VERIFY(gate->entered.load(std::memory_order_acquire));

  QElapsedTimer elapsed;
  elapsed.start();
  released=true;
  gate->allowStream.release();
  h.operations->shutdown();
  const qint64 shutdownMs=elapsed.elapsed();
  QVERIFY2(shutdownMs>=5000,qPrintable(QStringLiteral("expected >= 5 s pause during shutdown, took %1 ms").arg(shutdownMs)));
  QVERIFY(gate->exited.load(std::memory_order_acquire));
  QVERIFY(QFileInfo::exists(dst));
  struct stat dstSt{};
  QCOMPARE(::lstat(QFile::encodeName(dst).constData(),&dstSt),0);
  QVERIFY(S_ISREG(dstSt.st_mode));
  QCOMPARE(dstSt.st_mode&mode_t(0777),mode_t(0600));
  QCOMPARE(readFile(dst),payload);
  QVERIFY(noPartFiles(outDir));
  QVERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());

  h.server.reset();h.history.reset();h.operations.reset();
  OperationService restarted(dataRoot,h.settings,h.registry,h.source);
  QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
  PUTGD_TRY_VERIFY(restarted.ready());
  QCOMPARE(recoveredSpy.count(),0);
  QVERIFY(restarted.takeRecoveredRecordingCopies().isEmpty());
  QVERIFY(!QDir(dataRoot+QStringLiteral("/recovered-recordings")).exists());
  restarted.shutdown();
 }
 // A permanently hung write (zero progress) during shutdown() returns after the real default
 // ~10 s stall timeout, detaches the worker safely, and recovers the intact copy on next start.
 void crossFsSaveCopyPermanentHangDetachesAfterTenSecondsAndRecovers(){
  auto readFile=[](const QString& path){
   QFile f(path);
   return f.open(QIODevice::ReadOnly)?f.readAll():QByteArray();
  };
  const auto noPartFiles=[](const QString& dir){
   for(const auto& name:QDir(dir).entryList(QDir::Files|QDir::Hidden))
    if(name.endsWith(QStringLiteral(".part")))return false;
   return true;
  };
  constexpr qint64 chunkSize=128*1024;
  QByteArray payload;
  payload.reserve(int(2*chunkSize));
  payload.append(int(chunkSize),'H');
  payload.append(int(chunkSize),'Z');

  struct Gate {
   std::atomic_bool entered{false};
   std::atomic_bool exited{false};
   QSemaphore allowUnblock;
  };
  auto gate=std::make_shared<Gate>();
  bool released=false;
  Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
  const auto unblock=qScopeGuard([&]{if(!released)gate->allowUnblock.release();});
  const auto id=reviewing(h);QVERIFY(!id.isEmpty());
  h.backend->exportBytes=payload;
  const QString dataRoot=h.dir.filePath("data");
  const QString pendingDir=dataRoot+QStringLiteral("/recording/pending-copies");
  const QString outDir=h.dir.filePath("perm-hang-out");QVERIFY(QDir().mkpath(outDir));
  const QString dstHung=outDir+"/hung-ten-sec.mp4";
  h.operations->recording().setSaveCopyWorkerExitHookForTesting([gate]{
   gate->exited.store(true,std::memory_order_release);
  });
  h.operations->recording().setSaveCopyHooksForTesting(
   [](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;},
   {},
   [gate](const QString&,qint64){
    if(!gate->entered.exchange(true,std::memory_order_acq_rel)){
     gate->allowUnblock.acquire();
    }
   });
  QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",dstHung}}).error);
  PUTGD_TRY_VERIFY(gate->entered.load(std::memory_order_acquire));
  QVERIFY(!noPartFiles(outDir));

  QElapsedTimer elapsed;
  elapsed.start();
  h.operations->shutdown();
  h.server.reset();
  h.history.reset();
  h.operations.reset();
  const qint64 shutdownMs=elapsed.elapsed();
  const qint64 maxAllowedMs=10000+putgd::test::scaled(3000);
  QVERIFY2(shutdownMs>=9500&&shutdownMs<maxAllowedMs,
   qPrintable(QStringLiteral("expected ~10 s stall timeout (9500..%1 ms), took %2 ms").arg(maxAllowedMs).arg(shutdownMs)));
  QVERIFY(!QFileInfo::exists(dstHung));
  QVERIFY2(noPartFiles(outDir),"shutdown() must remove .part on detach before the hung worker unblocks");
  QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.json"},QDir::Files).size(),1);
  QCOMPARE(QDir(pendingDir).entryList(QStringList{"*.mp4"},QDir::Files).size(),1);

  // Release the hung worker and wait for it to unwind cleanly for ASan/LSan hygiene.
  released=true;
  gate->allowUnblock.release();
  PUTGD_TRY_VERIFY(gate->exited.load(std::memory_order_acquire));
  QVERIFY(!QFileInfo::exists(dstHung));
  QVERIFY(noPartFiles(outDir));

  // Next startup recovers the full recording once.
  {
   OperationService restarted(dataRoot,h.settings,h.registry,h.source);
   QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
   PUTGD_TRY_VERIFY(restarted.ready());
   QCOMPARE(recoveredSpy.count(),1);
   const QJsonArray copies=recoveredSpy.at(0).at(0).toJsonArray();
   QCOMPARE(copies.size(),1);
   const QString recoveredPath=copies.first().toObject()["path"].toString();
   QCOMPARE(recoveredPath,dataRoot+QStringLiteral("/recovered-recordings/hung-ten-sec.mp4"));
   struct stat recSt{};
   QCOMPARE(::lstat(QFile::encodeName(recoveredPath).constData(),&recSt),0);
   QVERIFY(S_ISREG(recSt.st_mode));
   QCOMPARE(recSt.st_mode&mode_t(0777),mode_t(0600));
   QCOMPARE(readFile(recoveredPath),payload);
   QVERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());
   restarted.shutdown();
  }
  {
   OperationService restarted2(dataRoot,h.settings,h.registry,h.source);
   QSignalSpy recoveredSpy2(&restarted2,&OperationService::recordingCopiesRecovered);
   PUTGD_TRY_VERIFY(restarted2.ready());
   QCOMPARE(recoveredSpy2.count(),0);
   QVERIFY(restarted2.takeRecoveredRecordingCopies().isEmpty());
   restarted2.shutdown();
  }
 }
 // Once all bytes are written, the 10-second write-stall limit no longer applies: a slow remote
 // close() exceeding 10 s during shutdown() completes into the destination (0600, exact bytes,
 // zero .part files, empty pending-copies/, and zero next-start recovery notices).
 void crossFsSaveCopySlowCloseExceedsTenSecondsDuringShutdown(){
  auto readFile=[](const QString& path){
   QFile f(path);
   return f.open(QIODevice::ReadOnly)?f.readAll():QByteArray();
  };
  const auto noPartFiles=[](const QString& dir){
   for(const auto& name:QDir(dir).entryList(QDir::Files|QDir::Hidden))
    if(name.endsWith(QStringLiteral(".part")))return false;
   return true;
  };
  constexpr qint64 chunkSize=128*1024;
  QByteArray payload;
  payload.reserve(int(2*chunkSize));
  payload.append(int(chunkSize),'C');
  payload.append(int(chunkSize),'D');

  struct Gate {
   std::atomic_bool enteredWrite{false};
   std::atomic_bool enteredClose{false};
   std::atomic_bool exited{false};
   std::atomic_bool abort{false};
   std::atomic_bool sawCancel{false};
   std::atomic_bool partExistedDuringClose{false};
   std::atomic_bool dstExistedDuringClose{true};
   std::atomic_int pendingJsonDuringClose{0};
   std::atomic_int pendingMp4DuringClose{0};
   std::atomic<const std::atomic_bool*> cancel{nullptr};
   QSemaphore allowWrite;
  };
  auto gate=std::make_shared<Gate>();
  bool released=false;
  Harness h(true);PUTGD_TRY_VERIFY(h.operations->ready());
  const auto unblock=qScopeGuard([&]{
   gate->abort.store(true,std::memory_order_release);
   if(!released)gate->allowWrite.release();
  });
  const auto id=reviewing(h);QVERIFY(!id.isEmpty());
  h.backend->exportBytes=payload;
  const QString dataRoot=h.dir.filePath("data");
  const QString pendingDir=dataRoot+QStringLiteral("/recording/pending-copies");
  const QString outDir=h.dir.filePath("slow-close-out");QVERIFY(QDir().mkpath(outDir));
  const QString dst=outDir+"/slow-close.mp4";
  h.operations->recording().setSaveCopyWorkerExitHookForTesting([gate]{
   gate->exited.store(true,std::memory_order_release);
  });
  h.operations->recording().setSaveCopyHooksForTesting(
   [](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;},
   [gate](QThread*,const std::atomic_bool& cancel){
    gate->cancel.store(&cancel,std::memory_order_release);
   },
   [gate](const QString&,qint64){
    if(!gate->enteredWrite.exchange(true,std::memory_order_acq_rel)){
     gate->allowWrite.acquire();
    }
   },
   [gate,pendingDir,dst](const QString& partPath,qint64){
    gate->enteredClose.store(true,std::memory_order_release);
    gate->partExistedDuringClose.store(QFileInfo::exists(partPath),std::memory_order_release);
    gate->dstExistedDuringClose.store(QFileInfo::exists(dst),std::memory_order_release);
    gate->pendingJsonDuringClose.store(QDir(pendingDir).entryList(QStringList{"*.json"},QDir::Files).size(),std::memory_order_release);
    gate->pendingMp4DuringClose.store(QDir(pendingDir).entryList(QStringList{"*.mp4"},QDir::Files).size(),std::memory_order_release);
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(11100);
    while(std::chrono::steady_clock::now()<deadline){
     const auto* cancel=gate->cancel.load(std::memory_order_acquire);
     if(cancel&&cancel->load())gate->sawCancel.store(true,std::memory_order_release);
     if(gate->abort.load(std::memory_order_acquire))return;
     std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    const auto* cancel=gate->cancel.load(std::memory_order_acquire);
    if(cancel&&cancel->load())gate->sawCancel.store(true,std::memory_order_release);
   });
  QVERIFY(!h.rec("saveCopy",{{"id",id},{"path",dst}}).error);
  PUTGD_TRY_VERIFY(gate->enteredWrite.load(std::memory_order_acquire));

  // Release the second chunk shortly after shutdown() enters its write-stall wait so shutdown()
  // transitions live from the 10 s write-stall bound into an unbounded wait for close() + rename().
  released=true;
  std::thread releaser([gate]{
   std::this_thread::sleep_for(std::chrono::milliseconds(50));
   gate->allowWrite.release();
  });
  const auto joinReleaser=qScopeGuard([&]{if(releaser.joinable())releaser.join();});

  QElapsedTimer elapsed;
  elapsed.start();
  h.operations->shutdown();
  releaser.join();
  const qint64 shutdownMs=elapsed.elapsed();
  QVERIFY2(shutdownMs>=11000,qPrintable(QStringLiteral("expected > 10 s slow close during shutdown, took %1 ms").arg(shutdownMs)));
  QVERIFY(gate->enteredClose.load(std::memory_order_acquire));
  QVERIFY(gate->exited.load(std::memory_order_acquire));
  QVERIFY(!gate->sawCancel.load(std::memory_order_acquire));
  QVERIFY(gate->partExistedDuringClose.load(std::memory_order_acquire));
  QVERIFY(!gate->dstExistedDuringClose.load(std::memory_order_acquire));
  QCOMPARE(gate->pendingJsonDuringClose.load(std::memory_order_acquire),1);
  QCOMPARE(gate->pendingMp4DuringClose.load(std::memory_order_acquire),1);

  QVERIFY(QFileInfo::exists(dst));
  struct stat dstSt{};
  QCOMPARE(::lstat(QFile::encodeName(dst).constData(),&dstSt),0);
  QVERIFY(S_ISREG(dstSt.st_mode));
  QCOMPARE(dstSt.st_mode&mode_t(0777),mode_t(0600));
  QCOMPARE(readFile(dst),payload);
  QVERIFY(noPartFiles(outDir));
  QVERIFY(QDir(pendingDir).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());

  h.server.reset();h.history.reset();h.operations.reset();
  OperationService restarted(dataRoot,h.settings,h.registry,h.source);
  QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
  PUTGD_TRY_VERIFY(restarted.ready());
  QCOMPARE(recoveredSpy.count(),0);
  QVERIFY(restarted.takeRecoveredRecordingCopies().isEmpty());
  QVERIFY(!QDir(dataRoot+QStringLiteral("/recovered-recordings")).exists());
  restarted.shutdown();
 }
 // SIGKILL while waiting inside a slow remote close() (after all bytes are written, before rename)
 // leaves pending-copies/ intact so next startup recovers the full 0600 recording once.
 void crossFsSaveCopyKilledBySigkillDuringSlowCloseRecovers(){
  const QByteArray payload(512*1024,'K');
  if(!qEnvironmentVariableIsEmpty("PUTGD_TEST_SIGKILL_CLOSE_CHILD_DIR")){
   const QString workDir=qEnvironmentVariable("PUTGD_TEST_SIGKILL_CLOSE_CHILD_DIR");
   Harness h(true);
   if(!putgd::test::waitFor([&]{return h.operations->ready();}))return;
   const auto id=reviewing(h);
   if(id.isEmpty())return;
   h.backend->exportBytes=payload;
   const QString dataRoot=h.dir.filePath("data");
   const QString outDir=workDir+QStringLiteral("/out");
   if(!QDir().mkpath(outDir))return;
   const QString dst=outDir+QStringLiteral("/sigkill-close.mp4");
   const QString metaPath=workDir+QStringLiteral("/meta.json");
   const QString metaTmp=workDir+QStringLiteral("/meta.json.tmp");
   h.operations->recording().setSaveCopyHooksForTesting(
    [](const QString&,const QString&,bool){return RecordingService::CopyPlacement::CrossDevice;},
    {},
    {},
    [metaPath,metaTmp,dataRoot,dst](const QString& partPath,qint64 bytesWritten){
     QJsonObject meta{
      {"dataRoot",dataRoot},
      {"partPath",partPath},
      {"dst",dst},
      {"bytesWritten",double(bytesWritten)},
     };
     QFile f(metaTmp);
     if(f.open(QIODevice::WriteOnly|QIODevice::Truncate)){
      f.write(QJsonDocument(meta).toJson(QJsonDocument::Compact));
      f.flush();
      f.close();
      if(::rename(QFile::encodeName(metaTmp).constData(),QFile::encodeName(metaPath).constData())!=0)return;
     }
     for(;;)std::this_thread::sleep_for(std::chrono::milliseconds(50));
    });
   (void)h.rec("saveCopy",{{"id",id},{"path",dst}});
   for(;;){
    QCoreApplication::processEvents(QEventLoop::AllEvents,50);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
   }
  }

  QTemporaryDir workDir;QVERIFY(workDir.isValid());
  const QString childTmp=workDir.filePath("t");QVERIFY(QDir().mkpath(childTmp));
  const QString metaPath=workDir.filePath("meta.json");
  QProcess child;
  QProcessEnvironment env=QProcessEnvironment::systemEnvironment();
  env.insert(QStringLiteral("PUTGD_TEST_SIGKILL_CLOSE_CHILD_DIR"),workDir.path());
  env.insert(QStringLiteral("TMPDIR"),childTmp);
  child.setProcessEnvironment(env);
  const auto ensureDead=qScopeGuard([&]{
   if(child.state()!=QProcess::NotRunning){
    if(child.processId()>0)::kill(static_cast<pid_t>(child.processId()),SIGKILL);
    child.waitForFinished(5000);
   }
  });
  child.start(QCoreApplication::applicationFilePath(),{QStringLiteral("crossFsSaveCopyKilledBySigkillDuringSlowCloseRecovers")});
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(metaPath),15000);
  QJsonObject meta;
  {QFile f(metaPath);QVERIFY(f.open(QIODevice::ReadOnly));meta=QJsonDocument::fromJson(f.readAll()).object();}
  const QString dataRoot=meta["dataRoot"].toString();
  const QString partPath=meta["partPath"].toString();
  const QString dst=meta["dst"].toString();
  QVERIFY(!dataRoot.isEmpty());
  QCOMPARE(qint64(meta["bytesWritten"].toDouble()),qint64(payload.size()));
  QVERIFY(QFileInfo::exists(partPath));
  QVERIFY(!QFileInfo::exists(dst));

  const qint64 pid=child.processId();QVERIFY(pid>0);
  QCOMPARE(::kill(static_cast<pid_t>(pid),SIGKILL),0);
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(child.state()==QProcess::NotRunning,10000);
  QVERIFY(!QFileInfo::exists(dst));

  ProviderRegistry registry;
  SettingsService settings(workDir.filePath("cfg.json"),[&registry](auto id,auto value){return registry.validate(id,value);});
  QVERIFY(settings.save(configuration(workDir.path(),true),{}));
  Source source;
  {
   OperationService restarted(dataRoot,settings,registry,source);
   QSignalSpy recoveredSpy(&restarted,&OperationService::recordingCopiesRecovered);
   PUTGD_TRY_VERIFY(restarted.ready());
   QCOMPARE(recoveredSpy.count(),1);
   const QJsonArray copies=recoveredSpy.at(0).at(0).toJsonArray();
   QCOMPARE(copies.size(),1);
   const QJsonObject item=copies.first().toObject();
   QCOMPARE(item["fileName"].toString(),QString("sigkill-close.mp4"));
   const QString recoveredPath=item["path"].toString();
   QCOMPARE(recoveredPath,dataRoot+QStringLiteral("/recovered-recordings/sigkill-close.mp4"));
   struct stat recSt{};
   QCOMPARE(::lstat(QFile::encodeName(recoveredPath).constData(),&recSt),0);
   QVERIFY(S_ISREG(recSt.st_mode));
   QCOMPARE(recSt.st_mode&mode_t(0777),mode_t(0600));
   {QFile f(recoveredPath);QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(f.readAll(),payload);}
   QVERIFY(QDir(dataRoot+QStringLiteral("/recording/pending-copies")).entryList(QDir::Files|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot).isEmpty());
   restarted.shutdown();
  }
  {
   OperationService restarted2(dataRoot,settings,registry,source);
   QSignalSpy recoveredSpy2(&restarted2,&OperationService::recordingCopiesRecovered);
   PUTGD_TRY_VERIFY(restarted2.ready());
   QCOMPARE(recoveredSpy2.count(),0);
   QVERIFY(restarted2.takeRecoveredRecordingCopies().isEmpty());
   restarted2.shutdown();
  }
 }
 void recordingKeepsScreenAwakeOnlyWhileCapturing(){
  struct FakeInhibit final:RecordingInhibit {
   int acquires=0,releases=0;bool active=false;QString lastReason;
   void acquire(const QString& reason)override{++acquires;active=true;lastReason=reason;}
   void release()override{++releases;active=false;}
  } inhibit;
  Harness h;PUTGD_TRY_VERIFY(h.operations->ready());
  h.operations->recording().setInhibit(&inhibit);

  // Ready and cancelled before recording: never inhibited.
  const auto early=h.prepareReady();QVERIFY(!early.isEmpty());
  QCOMPARE(inhibit.acquires,0);QVERIFY(!inhibit.active);
  QVERIFY(!h.rec("cancel",{{"id",early}}).error);
  QCOMPARE(inhibit.acquires,0);QCOMPARE(inhibit.releases,0);

  // Recording -> paused -> resumed -> stopped -> reviewing: held once, kept across pause, released on stop.
  const auto id=h.prepareReady();QVERIFY(!id.isEmpty());
  QVERIFY(!h.rec("start",{{"id",id}}).error);
  QCOMPARE(inhibit.acquires,1);QCOMPARE(inhibit.releases,0);QVERIFY(inhibit.active);
  QCOMPARE(inhibit.lastReason,putgd::strings::resident::recording_service::stay_awake_reason());
  QVERIFY(!h.rec("pause",{{"id",id}}).error);
  QCOMPARE(inhibit.acquires,1);QCOMPARE(inhibit.releases,0);QVERIFY(inhibit.active);
  QVERIFY(!h.rec("resume",{{"id",id}}).error);
  QCOMPARE(inhibit.acquires,1);QCOMPARE(inhibit.releases,0);QVERIFY(inhibit.active);
  QVERIFY(!h.rec("stop",{{"id",id}}).error);
  QCOMPARE(inhibit.releases,1);QVERIFY(!inhibit.active);
  QVERIFY(!h.rec("cancel",{{"id",id}}).error);
  QCOMPARE(inhibit.releases,1);

  // Helper failure while recording releases.
  const auto failedId=h.prepareReady();QVERIFY(!failedId.isEmpty());
  QVERIFY(!h.rec("start",{{"id",failedId}}).error);
  QCOMPARE(inhibit.acquires,2);QVERIFY(inhibit.active);
  h.backend->sink({{"id",failedId},{"event","failed"},{"error",QJsonObject{{"code","recording_failed"},{"message","boom"}}}});
  PUTGD_TRY_VERIFY(!inhibit.active);
  QCOMPARE(inhibit.releases,2);

  // Cancel while recording releases.
  const auto cancelId=h.prepareReady();QVERIFY(!cancelId.isEmpty());
  QVERIFY(!h.rec("start",{{"id",cancelId}}).error);
  QCOMPARE(inhibit.acquires,3);QVERIFY(inhibit.active);
  QVERIFY(!h.rec("cancel",{{"id",cancelId}}).error);
  QCOMPARE(inhibit.releases,3);QVERIFY(!inhibit.active);

  // Quit (shutdown) while paused releases.
  const auto quitId=h.prepareReady();QVERIFY(!quitId.isEmpty());
  QVERIFY(!h.rec("start",{{"id",quitId}}).error);
  QVERIFY(!h.rec("pause",{{"id",quitId}}).error);
  QCOMPARE(inhibit.acquires,4);QVERIFY(inhibit.active);
  h.operations->shutdown();
  QCOMPARE(inhibit.releases,4);QVERIFY(!inhibit.active);
 }
};

QTEST_GUILESS_MAIN(RecordingServiceContract)
#include "test_recording_service.moc"

#pragma once
#include "app/RecordingBackend.h"
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <functional>

namespace putgd::test {
// A synchronous stand-in for the recording helper supervisor: it never touches
// media, writes a synthetic export file and records every command it saw.
class FakeRecordingBackend final:public RecordingBackend {
public:
 Event sink;QStringList log;QString staging;bool failStart=false,failExport=false,available=true,deferExports=false;QList<std::function<void()>> pendingExports;int exports=0,previews=0,discards=0,cancels=0;qint64 durationUs=12000000;
 QByteArray exportBytes=QByteArray("\0\0\0\x18" "ftypisom",12)+QByteArray(4096,'r');RecordingEdit lastEdit;RecordingConfig lastConfig;qint64 lastPreviewTime=-1;
 // The clip the helper writes from Start on and deletes when it is told to cancel; its picture group's ID is in it.
 QByteArray clip="\x1a\x45\xdf\xa3 headers \x1f\x43\xb6\x75 pictures";
 QJsonObject lastReviewOptions,lastControlParams;
 QString overlayPlacement;
 qint64 pid=0;
 QList<QJsonObject> reviewCalls;  // every review command's parameters, in order
 std::function<void()> onExported;  // the clip is written, the service hasn't heard of it yet
 QJsonObject stopAudioSources;  // stop's audioSources {system, microphone}, when set
 QJsonObject capabilities() const override {return {{"available",available},{"reason",available?QString():QString("fake_off")},{"targets",QJsonArray{"monitor","desktop","region","window"}},{"formats",QJsonArray{"mp4","webm","gif","webp"}},{"codecs",QJsonObject{{"mp4",QJsonArray{"h264","h265"}},{"webm",QJsonArray{"vp9"}}}},{"audio",QJsonObject{{"system",true},{"microphone",false}}},{"overlayExclusion",QJsonObject{{"region",true}}}};}
 void setEventSink(Event e) override {sink=std::move(e);}
 void microphones(const QString&,Reply reply) override {reply({},{{"available",false},{"reason","no_microphone"},{"message","No microphone is connected."},{"devices",QJsonArray{}},{"defaultIsMonitor",false}});}
 // deferPrepare keeps the reply for the test.
 bool deferPrepare=false;Reply pendingPrepare;
 void prepare(const QString&,const RecordingTarget& target,const RecordingConfig& config,const QString& dir,Reply reply,const QJsonObject& reviewOptions = {}) override {
  lastReviewOptions=reviewOptions;log<<"prepare";staging=dir;lastConfig=config;
  QJsonObject result{{"canvas",QJsonArray{1280,720}},{"rect",target.rect.isEmpty()?QJsonArray{300,250,1280,720}:QJsonArray{target.rect.x(),target.rect.y(),target.rect.width(),target.rect.height()}},{"overlayExcluded",true}};
  if(!overlayPlacement.isEmpty())result["overlayPlacement"]=overlayPlacement;
  if(deferPrepare){pendingPrepare=[reply,result](Error error,QJsonObject){reply(error,error?QJsonObject{}:result);};return;}
  reply({},result);
 }
 qint64 processId(const QString&) const override {return pid;}
 // deferOverlay keeps the overlay answers for the test, as a helper that is slow or stuck.
 bool deferOverlay=false;QList<Reply> pendingOverlays;
 void control(const QString&,const QString& command,const QJsonObject& params,Reply reply) override {
  log<<command;lastControlParams=params;
  if(command=="review"){reviewCalls.append(params);reply({},{{"action",params["action"]},{"playheadUs",3000000.0},{"visible",true}});return;}
  if(command=="overlay"&&deferOverlay){pendingOverlays.append(std::move(reply));return;}
  if(command=="cancel"){++cancels;QFile::remove(QDir(staging).filePath("working.mkv"));reply({},{});return;}
  if(command=="start"&&failStart){reply({"recording_start_failed","Synthetic source refused",{}},{});return;}
  if(command=="start"){
   if(!clip.isEmpty()){QFile file(QDir(staging).filePath("working.mkv"));if(!file.open(QIODevice::WriteOnly)||file.write(clip)!=clip.size()){reply({"recording_io","cannot write",{}},{});return;}}
   reply({},{{"audioEncoder",lastConfig.audio.system?QString("synthetic-aac"):QString()}});return;
  }
  if(command=="stop"){
   QJsonObject stopped{{"durationUs",double(durationUs)},{"canvas",QJsonArray{1280,720}},{"audioEncoder",lastConfig.audio.system||!stopAudioSources.isEmpty()?QString("synthetic-aac"):QString()}};
   if(!stopAudioSources.isEmpty())stopped["audioSources"]=stopAudioSources;
   reply({},stopped);return;
  }
  reply({},{});
 }
 void preview(const QString&,const RecordingEdit& edit,const RecordingConfig&,qint64 time,int,Reply reply) override {++previews;lastEdit=edit;lastPreviewTime=time;reply({},{{"png",QString::fromLatin1(QByteArray("\x89PNG\r\n\x1a\n",8).toBase64())}});}
 void exportClip(const QString&,const RecordingEdit& edit,const RecordingConfig& config,const QString& output,Reply reply) override {
  ++exports;lastEdit=edit;lastConfig=config;log<<"export";
  auto finish=[this,edit,output,reply]{
   if(failExport){reply({"recording_export_failed","Synthetic export failure",{}},{});return;}
   QFile file(output);if(!file.open(QIODevice::WriteOnly)){reply({"recording_io","cannot write",{}},{});return;}file.write(exportBytes);file.close();if(onExported)onExported();
   reply({},{{"bytes",double(exportBytes.size())},{"durationUs",double(edit.exportDuration(durationUs))}});
  };
  if(deferExports)pendingExports.append(std::move(finish));else finish();
 }
 // As the real helper: whatever it still knows by its working name goes with it.
 void discard(const QString&) override {++discards;if(!staging.isEmpty())QFile::remove(QDir(staging).filePath("working.mkv"));}
 // Every answer the resident gave a window proposal, in order, and the last push of any kind.
 QList<QJsonObject> answers;QJsonObject lastPush;int pushes=0;
 void setEdit(const QString&,const RecordingEdit&,const RecordingConfig&,const QJsonObject&,const QJsonObject& answer={}) override {++pushes;lastPush=answer;if(answer.contains("proposal"))answers.append(answer);}
};
}

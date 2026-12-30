#pragma once
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <functional>

namespace putgd {
// A single JSON reply, optionally preceded by newline-delimited progress.
// Limit each frame before parsing it, including a final unterminated line.
// These helpers report errors in their reply. Never buffer their stderr.
class OneShotProcess final : public QProcess {
public:
 using Progress=std::function<void(const QByteArray&)>;
 OneShotProcess(QObject* parent,qsizetype limit,Progress progress={})
  :QProcess(parent),limit_(limit),progress_(std::move(progress)) {
  setStandardErrorFile(nullDevice());
  connect(this,&QProcess::readyReadStandardOutput,this,&OneShotProcess::drain);
 }
 ~OneShotProcess() override {
  // The owner may already be in its destructor. Do not deliver a late result.
  disconnect();
  if(state()!=NotRunning){kill();waitForFinished(1000);}
 }
 QByteArray reply() {
  drain();
  if(overflow_||exitStatus()!=NormalExit)return {};
  if(!progress_)return buffer_;
  if(QJsonDocument::fromJson(buffer_).object().contains("schemaVersion"))return buffer_;
  return last_;
 }
private:
 void drain() {
  const auto chunk=readAllStandardOutput();
  if(overflow_)return;
  for(qsizetype at=0;at<chunk.size();){
   const auto end=progress_?chunk.indexOf('\n',at):-1;
   const auto length=(end<0?chunk.size():end)-at;
   if(length>limit_-buffer_.size()){overflow_=true;kill();return;}
   buffer_.append(chunk.constData()+at,length);
   if(end<0)return;
   const auto line=buffer_.trimmed();buffer_.clear();
   if(QJsonDocument::fromJson(line).object().contains("schemaVersion"))last_=line;
   else progress_(line);
   at=end+1;
  }
 }
 const qsizetype limit_;
 Progress progress_;
 QByteArray buffer_,last_;
 bool overflow_=false;
};
}

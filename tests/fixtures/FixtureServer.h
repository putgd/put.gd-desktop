#pragma once
#include "fixtures/Waits.h"
#include <QByteArray>
#include <QDeadlineTimer>
#include <QProcess>
#include <QStringList>
namespace putgd::test {
// Starts a Python fixture server and answers its whole start line, or nothing when it does not
// write one in time. The line can arrive in pieces, so one waitForReadyRead() is not enough.
inline QByteArray startFixtureServer(QProcess& process,const QStringList& arguments) {
 process.start("python3",arguments);
 if(!process.waitForStarted(scaled(10000)))return {};
 QDeadlineTimer deadline(scaled(10000));
 while(!process.canReadLine())
  if(!process.waitForReadyRead(int(deadline.remainingTime())))break;
 return process.canReadLine()?process.readLine().trimmed():QByteArray{};
}
// Ends it, by force when it ignores the request to stop.
inline void stopFixtureServer(QProcess& process) {
 if(process.state()==QProcess::NotRunning)return;
 process.terminate();
 if(process.waitForFinished(scaled(3000)))return;
 process.kill();
 process.waitForFinished(scaled(3000));
}
}

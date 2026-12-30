#pragma once
#include "fixtures/Waits.h"
#include <QByteArray>
#include <QDeadlineTimer>
#include <QProcess>
#include <QStringList>
namespace putgd::test {
// Ends a Python fixture server, by force when it ignores the request to stop.
inline void stopFixtureServer(QProcess& process) {
 if(process.state()==QProcess::NotRunning)return;
 process.terminate();
 if(process.waitForFinished(scaled(3000)))return;
 process.kill();
 process.waitForFinished(scaled(3000));
}
// Starts one and answers its whole start line, or ends it and answers nothing when it does not
// write one in time. The line can arrive in pieces, so one waitForReadyRead() is not enough.
inline QByteArray startFixtureServer(QProcess& process,const QStringList& arguments) {
 process.start("python3",arguments);
 QDeadlineTimer deadline(scaled(10000));
 while(!process.canReadLine()&&!deadline.hasExpired()&&process.waitForReadyRead(int(deadline.remainingTime()))) {}
 const auto line=process.canReadLine()?process.readLine().trimmed():QByteArray{};
 if(line.isEmpty())stopFixtureServer(process);
 return line;
}
}

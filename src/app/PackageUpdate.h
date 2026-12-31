#pragma once
#include "LocalIpc.h"
#include <QByteArray>
#include <QList>
#include <QPair>
// #4571: a package update replaces put.gd's files while the old version keeps running. From then on
// KWin refuses its screenshots and its new helpers refuse its recordings. These run in a process of
// the new version, started by the package's own script (packaging/linux/package-updated.sh), by a
// helper the old version just started, or by a running put.gd that sees its executable replaced.
namespace putgd::packageUpdate {
// The running put.gd whose package was replaced; pid 0 when there is none.
LocalPeer replacedResident();
// The variables of a /proc/PID/environ block that belong to the session rather than to that one
// process, so that put.gd starts again exactly as it was started before.
QList<QPair<QByteArray,QByteArray>> sessionEnvironment(const QByteArray& block);
// Takes them over from that process. Before any Qt application object exists.
void adoptEnvironment(qint64 pid);
// One question per replaced put.gd, whoever notices the update first and however many follow before the
// restart. Shown: the notice was up. Declined: it was dismissed, or the question was answered Not now;
// from then on only the messages of what fails say why. Both files go with the runtime directory.
enum class Mark { Shown, Declined };
bool marked(const LocalPeer& resident,Mark mark);
// False when it was set before.
bool setMark(const LocalPeer& resident,Mark mark);
// Going back to an older version is no update; an unreadable version counts as one.
bool isDowngrade(const QString& runningVersion,const QString& installedVersion);
// Set for the launcher once the person has chosen Restart, so it doesn't ask again.
inline constexpr const char* restartChosen="PUTGD_RESTART_CHOSEN";
// Starts the new version, which takes over from the old one as soon as that is idle.
bool restart();
// `putgd --package-updated`: keeps the one notice with Restart put.gd until it is used or closed, the
// question was declined elsewhere, or the old version is gone.
int runNotice(int argc,char** argv);
}

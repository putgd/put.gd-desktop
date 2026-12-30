#pragma once
#include "HostEnvironment.h"
#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <unistd.h>

namespace putgd::nativeUpgrade {
// A distro package replaces this exact executable. A different install, an
// AppImage or a launcher from a build tree must never retire its resident.
inline const QString executable = QStringLiteral("/usr/bin/putgd");
inline bool replaced(qint64 pid) {
 return pid > 0 && QFile::symLinkTarget(QStringLiteral("/proc/%1/exe").arg(pid)) ==
                       QStringLiteral("/usr/bin/putgd (deleted)") &&
        QFileInfo(executable).isExecutable();
}
// Old residents start the installed helper directly for the tray and for
// Cinnamon captures. They will reap it on a mismatch. Leave the confirmation
// to the launcher, without accepting any incompatible protocol frames.
inline void offerRestart(const QJsonObject& bootstrap, const QJsonObject& build) {
 if (bootstrap["build"].isObject() && bootstrap["build"].toObject() != build &&
     QCoreApplication::applicationDirPath() == "/usr/bin" && replaced(::getppid()))
  host::startDetached("/usr/bin/putgd-launcher", {});
}
} // namespace putgd::nativeUpgrade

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
// Asks the person whether put.gd may restart now (main.cpp, askPackageRestart).
// Nothing restarts without that answer.
inline void askToRestart() {
 host::startDetached("/usr/bin/putgd-launcher", {"--package-updated", "ask"});
}
// Old residents start the installed helper directly: for the tray, a recording,
// the image editor and a screenshot. They will reap it on a mismatch. The text
// helper is confined and can't ask; its resident does (OperationService). Ask in a process of its own, without accepting any
// incompatible protocol frames.
inline void offerRestart(const QJsonObject& bootstrap, const QJsonObject& build) {
 if (bootstrap["build"].isObject() && bootstrap["build"].toObject() != build &&
     QCoreApplication::applicationDirPath() == "/usr/bin" && replaced(::getppid()))
  askToRestart();
}
} // namespace putgd::nativeUpgrade

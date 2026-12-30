#pragma once
#include <QFile>
#include <QFileInfo>

namespace putgd::nativeUpgrade {
// A distro package replaces this exact executable. A different install, an
// AppImage or a launcher from a build tree must never retire its resident.
inline const QString executable = QStringLiteral("/usr/bin/putgd");
inline bool replaced(qint64 pid) {
 return pid > 0 && QFile::symLinkTarget(QStringLiteral("/proc/%1/exe").arg(pid)) ==
                       QStringLiteral("/usr/bin/putgd (deleted)") &&
        QFileInfo(executable).isExecutable();
}
} // namespace putgd::nativeUpgrade

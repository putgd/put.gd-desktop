#include "QuickBackend.h"
#include <QDir>
#include <QList>
#include <QString>
namespace putgd {
bool plasmaThemeExpected(const QByteArray& platformTheme, const QByteArray& currentDesktop) {
 if (!platformTheme.isEmpty()) return platformTheme.toLower() == "kde";
 for (const auto& entry : currentDesktop.toUpper().split(':')) if (entry == "KDE") return true;
 return false;
}
bool plasmaThemeInstalled(const QStringList& libraryPaths) {
 for (const auto& path : libraryPaths) {
  const QDir themes(path + QStringLiteral("/platformthemes"));
  if (!themes.entryList({QStringLiteral("KDEPlasmaPlatformTheme*")}, QDir::Files).isEmpty()) return true;
 }
 return false;
}
}

#pragma once
#include <QByteArray>
#include <QStringList>
namespace putgd {
// Whether Qt will load Plasma's platform theme for this process: the theme
// named by QT_QPA_PLATFORMTHEME, else a KDE entry in XDG_CURRENT_DESKTOP.
bool plasmaThemeExpected(const QByteArray& platformTheme, const QByteArray& currentDesktop);
// Whether Plasma's platform theme plugin is on this process's plugin path
// (QCoreApplication::libraryPaths()). The AppImage bundles neither that plugin
// nor Qt Quick, so on a Plasma desktop it runs no probe and must not resolve
// the host's Qt Quick into its bundled Qt.
bool plasmaThemeInstalled(const QStringList& libraryPaths);
}

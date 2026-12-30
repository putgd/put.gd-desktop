#include "ui/QuickBackend.h"
#include <QDir>
#include <QFile>
#include <QTest>
#include <QTemporaryDir>
using namespace putgd;
class QuickBackendContract : public QObject {
 Q_OBJECT
private slots:
 void onlyPlasmaIsExpected() {
  QVERIFY(plasmaThemeExpected("kde", ""));
  QVERIFY(plasmaThemeExpected("KDE", "GNOME"));
  QVERIFY(plasmaThemeExpected("", "KDE"));
  QVERIFY(plasmaThemeExpected("", "plasma:KDE"));
  QVERIFY(!plasmaThemeExpected("gtk3", "KDE"));
  QVERIFY(!plasmaThemeExpected("", "ubuntu:GNOME"));
  QVERIFY(!plasmaThemeExpected("", ""));
 }
 void onlyAnInstalledThemePluginCounts() {
  QTemporaryDir plugins;
  QVERIFY(plugins.isValid());
  QVERIFY(!plasmaThemeInstalled({plugins.path()}));
  QVERIFY(QDir(plugins.path()).mkpath("platformthemes"));
  QFile other(plugins.filePath("platformthemes/libqgtk3.so"));
  QVERIFY(other.open(QIODevice::WriteOnly));
  other.close();
  QVERIFY(!plasmaThemeInstalled({plugins.path()}));
  QFile kde(plugins.filePath("platformthemes/KDEPlasmaPlatformTheme6.so"));
  QVERIFY(kde.open(QIODevice::WriteOnly));
  kde.close();
  QVERIFY(plasmaThemeInstalled({QDir::tempPath(), plugins.path()}));
 }
};
QTEST_GUILESS_MAIN(QuickBackendContract)
#include "test_quick_backend.moc"

#include "core/HostEnvironment.h"
#include "fixtures/Waits.h"
#include "ui/WindowButtons.h"

#include <QFile>
#include <QTemporaryDir>
#include <QTest>

using putgd::WindowButtonLayout;
using putgd::WindowButtons;

class WindowButtonsTest final : public QObject {
    Q_OBJECT

private slots:
    void appImageUsesHostSettingsForReadAndMonitor()
    {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        QFile gsettings(fixture.filePath("gsettings"));
        QVERIFY(gsettings.open(QIODevice::WriteOnly));
        constexpr auto script = R"SH(#!/bin/sh
set -eu
test "$LD_LIBRARY_PATH" = /host/lib
test "${QT_PLUGIN_PATH+x}" != x
test "$XDG_CONFIG_HOME" = /desktop/config
test "$2" = org.gnome.desktop.wm.preferences
test "$3" = button-layout
case "$1" in
    get) printf "'%s'\n" ':minimize' ;;
    monitor)
        while [ ! -e "$PUTGD_BUTTONS_FIXTURE/changed" ]; do sleep 0.02; done
        printf "button-layout: '%s'\n" 'close,minimize,maximize:'
        ;;
    *) exit 1 ;;
esac
)SH";
        QVERIFY(gsettings.write(script) > 0);
        QVERIFY(gsettings.flush());
        gsettings.close();
        QVERIFY(gsettings.setPermissions(QFileDevice::ReadOwner | QFileDevice::ExeOwner));

        qputenv("PUTGD_BUTTONS_FIXTURE", fixture.path().toLocal8Bit());
        qputenv("PATH", fixture.path().toLocal8Bit() + ':' + qgetenv("PATH"));
        qputenv("APPDIR", "/appimage");
        qputenv("PUTGD_HOST_ENVIRONMENT", "LD_LIBRARY_PATH QT_PLUGIN_PATH");
        qputenv("PUTGD_HOST_LD_LIBRARY_PATH", "/host/lib");
        qunsetenv("PUTGD_HOST_QT_PLUGIN_PATH");
        qputenv("LD_LIBRARY_PATH", "/appimage/usr/lib:/host/lib");
        qputenv("QT_PLUGIN_PATH", "/appimage/usr/plugins");
        qputenv("XDG_CONFIG_HOME", "/desktop/config");

        WindowButtons buttons("GNOME", fixture.path());
        const WindowButtonLayout startup{{}, {"minimize"}};
        PUTGD_TRY_COMPARE(buttons.layout(), startup);

        QFile changed(fixture.filePath("changed"));
        QVERIFY(changed.open(QIODevice::WriteOnly));
        changed.close();
        const WindowButtonLayout live{{"close", "minimize", "maximize"}, {}};
        PUTGD_TRY_COMPARE(buttons.layout(), live);
    }

    // #4306: putgd-ui --edit-image clears XDG_CURRENT_DESKTOP after host::keep().
    void editorFollowsTheDesktopItCleared()
    {
        QTemporaryDir fixture;
        QVERIFY(fixture.isValid());
        QFile gsettings(fixture.filePath("gsettings"));
        QVERIFY(gsettings.open(QIODevice::WriteOnly));
        constexpr auto script = R"SH(#!/bin/sh
set -eu
test "$2" = org.gnome.desktop.wm.preferences
test "$3" = button-layout
case "$1" in
    get) printf "'%s'\n" 'appmenu:close' ;;
    monitor)
        while [ ! -e "$PUTGD_BUTTONS_FIXTURE/changed" ]; do sleep 0.02; done
        printf "button-layout: '%s'\n" 'close,minimize,maximize:'
        ;;
    *) exit 1 ;;
esac
)SH";
        QVERIFY(gsettings.write(script) > 0);
        QVERIFY(gsettings.flush());
        gsettings.close();
        QVERIFY(gsettings.setPermissions(QFileDevice::ReadOwner | QFileDevice::ExeOwner));

        qputenv("PUTGD_BUTTONS_FIXTURE", fixture.path().toLocal8Bit());
        qputenv("PATH", fixture.path().toLocal8Bit() + ':' + qgetenv("PATH"));
        qputenv("XDG_CURRENT_DESKTOP", "ubuntu:GNOME");
        putgd::host::keep("XDG_CURRENT_DESKTOP");
        qunsetenv("XDG_CURRENT_DESKTOP");

        auto& buttons = WindowButtons::instance();
        const WindowButtonLayout startup{{}, {"close"}};
        PUTGD_TRY_COMPARE(buttons.layout(), startup);

        QFile changed(fixture.filePath("changed"));
        QVERIFY(changed.open(QIODevice::WriteOnly));
        changed.close();
        const WindowButtonLayout live{{"close", "minimize", "maximize"}, {}};
        PUTGD_TRY_COMPARE(buttons.layout(), live);
    }
};

QTEST_GUILESS_MAIN(WindowButtonsTest)
#include "test_window_buttons.moc"

#include "ui/NativeTray.h"
#include "ui/TrayController.h"
#include "record/RaiseWatch.h"
#include "platform/HostOpen.h"
#include "ui/Theme.h"
#include "fixtures/U2Fixtures.h"
#include "fixtures/Waits.h"
#include <QAction>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusVirtualObject>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <QMenu>
#include <QScopeGuard>
#include <QSystemTrayIcon>
#include <QTemporaryDir>
#include <QTest>
#include <QWindow>
using namespace putgd;
using namespace putgd::test;
// The desktop's notification server and its portal, on the test's own bus.
class DesktopFixture : public QDBusVirtualObject {
public:
    QString server = "fixture";
    QString appName, appIcon, title, body;
    QStringList actions;
    QVariantMap hints;
    int timeout = -1;
    QString opened;
    QVariantMap options;
    uint nextId = 7;
    bool holdNotifyReply = false;
    bool dropCloseNotification = false;
    bool failMakoDismiss = false;
    QList<QDBusMessage> heldNotifyCalls;
    QList<uint> closedIds;
    QList<QVariantMap> makoDismissCalls;
    QString introspect(const QString&) const override { return {}; }
    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override {
        const auto args = message.arguments();
        if (message.member() == "GetServerInformation") return connection.send(message.createReply(QVariantList{server, "", "", ""}));
        if (message.member() == "GetCapabilities") return connection.send(message.createReply(QVariantList{QStringList{"actions", "body"}}));
        if (message.member() == "Notify") {
            appName = args.value(0).toString();
            appIcon = args.value(2).toString();
            title = args.value(3).toString();
            body = args.value(4).toString();
            actions = args.value(5).toStringList();
            hints = qdbus_cast<QVariantMap>(args.value(6).value<QDBusArgument>());
            timeout = args.value(7).toInt();
            if (holdNotifyReply) { heldNotifyCalls.append(message); return true; }
            return connection.send(message.createReply(QVariantList{nextId++}));
        }
        if (message.member() == "DismissNotifications" && message.interface() == "fr.emersion.Mako") {
            const auto params = qdbus_cast<QVariantMap>(args.value(0).value<QDBusArgument>());
            makoDismissCalls.append(params);
            if (failMakoDismiss) return connection.send(message.createErrorReply(QDBusError::UnknownMethod, "unsupported"));
            return connection.send(message.createReply());
        }
        if (message.member() == "CloseNotification") {
            const uint id = args.value(0).toUInt();
            closedIds.append(id);
            if (dropCloseNotification) return true;
            connection.send(message.createReply());
            auto sig = QDBusMessage::createSignal("/org/freedesktop/Notifications", "org.freedesktop.Notifications", "NotificationClosed");
            sig << id << 3u;
            return connection.send(sig);
        }
        if (message.member() == "OpenURI") {
            opened = args.value(1).toString();
            options = qdbus_cast<QVariantMap>(args.value(2).value<QDBusArgument>());
            const auto handle = "/org/freedesktop/portal/desktop/request/" + message.service().mid(1).replace('.', '_') + '/' + options.value("handle_token").toString();
            connection.send(message.createReply(QVariantList{QVariant::fromValue(QDBusObjectPath(handle))}));
            auto response = QDBusMessage::createSignal(handle, "org.freedesktop.portal.Request", "Response");
            response << 0u << QVariantMap();
            return connection.send(response);
        }
        return false;
    }
};
class NotificationLinkTest : public QObject {
    Q_OBJECT
private slots:
    // #3156: the recording helper says a window it raised stayed behind, then that it came forward; one that is in front says nothing.
    void aRaisedWindowThatStaysBehindIsReported() {
        QList<bool> said;
        record::RaiseWatch watch([&said](bool behind) { said << behind; }, 50);
        watch.watch();
        PUTGD_TRY_COMPARE(said, QList<bool>{true});
        QList<bool> early;
        record::RaiseWatch inTime([&early](bool behind) { early << behind; }, 2000);
        inTime.watch();
        QWindow window;
        window.show();
        window.requestActivate();
        PUTGD_TRY_COMPARE(said, (QList<bool>{true, false}));
        watch.watch();
        PUTGD_COMPARE_STEADY(said.size(), 2, 2200);
        QVERIFY(early.isEmpty());
    }
    // #3384: Cinnamon holds every program's later notifications behind a critical one until the person closes it.
    void aWarningIsNotCritical() {
        auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "desktop");
        DesktopFixture desktop;
        // The one server put.gd used to send warnings to as critical and gone for good once closed.
        desktop.server = "quickshell";
        const auto leave = qScopeGuard([&bus] {
            bus.unregisterService("org.freedesktop.Notifications");
            bus.unregisterObject("/org/freedesktop/Notifications");
            QDBusConnection::disconnectFromBus("desktop");
        });
        QVERIFY(bus.registerVirtualObject("/org/freedesktop/Notifications", &desktop) && bus.registerService("org.freedesktop.Notifications"));
        NativeTray tray(QDBusConnection::sessionBus());
        PUTGD_TRY_COMPARE(tray.notificationServer(), QStringLiteral("quickshell"));
        for (const bool warning : {false, true}) {
            desktop.hints.clear();
            tray.notify("Scrolling capture stopped", "Stopped at 2,500 px.", warning);
            PUTGD_TRY_VERIFY(!desktop.hints.isEmpty());
            // GNOME Shell shows no banner for an int or for 0 (#1105).
            QCOMPARE(desktop.hints["urgency"].metaType(), QMetaType::fromType<uchar>());
            QCOMPARE(desktop.hints["urgency"].toInt(), 1);
            QVERIFY(!desktop.hints.contains("transient"));
            QCOMPARE(desktop.hints.contains("x-putgd-warning"), warning);
            QCOMPARE(desktop.hints["desktop-entry"].toString(), QStringLiteral("putgd"));
        }
        // #3941: when running inside an AppImage with putgd-ui.desktop registered, Notify names putgd-ui.
        QTemporaryDir xdg;
        QVERIFY(xdg.isValid());
        const auto savedAppDir = qEnvironmentVariable("APPDIR");
        const bool hadAppDir = qEnvironmentVariableIsSet("APPDIR");
        const auto savedDataHome = qEnvironmentVariable("XDG_DATA_HOME");
        const bool hadDataHome = qEnvironmentVariableIsSet("XDG_DATA_HOME");
        const auto savedDataDirs = qEnvironmentVariable("XDG_DATA_DIRS");
        const bool hadDataDirs = qEnvironmentVariableIsSet("XDG_DATA_DIRS");
        const auto savedCacheHome = qEnvironmentVariable("XDG_CACHE_HOME");
        const bool hadCacheHome = qEnvironmentVariableIsSet("XDG_CACHE_HOME");
        const auto restoreEnv = qScopeGuard([&] {
            if (hadAppDir) qputenv("APPDIR", savedAppDir.toUtf8()); else qunsetenv("APPDIR");
            if (hadDataHome) qputenv("XDG_DATA_HOME", savedDataHome.toUtf8()); else qunsetenv("XDG_DATA_HOME");
            if (hadDataDirs) qputenv("XDG_DATA_DIRS", savedDataDirs.toUtf8()); else qunsetenv("XDG_DATA_DIRS");
            if (hadCacheHome) qputenv("XDG_CACHE_HOME", savedCacheHome.toUtf8()); else qunsetenv("XDG_CACHE_HOME");
        });
        const auto exeDir = QFileInfo(QFileInfo(QStringLiteral("/proc/self/exe")).canonicalFilePath()).absolutePath();
        qputenv("APPDIR", exeDir.toUtf8());
        qputenv("XDG_DATA_HOME", xdg.path().toUtf8());
        qputenv("XDG_DATA_DIRS", xdg.filePath("empty-sys").toUtf8());
        qputenv("XDG_CACHE_HOME", xdg.filePath("cache").toUtf8());
        desktop.hints.clear();
        tray.notify("Local save failed", "No putgd-ui.desktop yet.", true);
        PUTGD_TRY_VERIFY(!desktop.hints.isEmpty());
        QCOMPARE(desktop.hints["desktop-entry"].toString(), QStringLiteral("putgd"));
        QCOMPARE(desktop.appIcon, QStringLiteral("putgd"));
        QVERIFY(!desktop.hints.contains("image-path"));
        QVERIFY(QDir().mkpath(xdg.filePath("applications")));
        { QFile entry(xdg.filePath("applications/putgd-ui.desktop")); QVERIFY(entry.open(QIODevice::WriteOnly)); }
        QVERIFY(QDir().mkpath(xdg.filePath("cache/putgd")));
        const auto cachedSvg = xdg.filePath("cache/putgd/putgd.svg");
        { QFile svg(cachedSvg); QVERIFY(svg.open(QIODevice::WriteOnly)); }
        desktop.hints.clear();
        tray.notify("Local save failed", "AppImage entry present.", true);
        PUTGD_TRY_VERIFY(!desktop.hints.isEmpty());
        QCOMPARE(desktop.hints["desktop-entry"].toString(), QStringLiteral("putgd-ui"));
        // #4549: Omarchy draws the AppImage's logo only as the notice's picture, and in its list by the entry's name. Plasma would draw it twice.
        QCOMPARE(desktop.appIcon, QStringLiteral("putgd-ui"));
        QCOMPARE(desktop.hints["image-path"].toString(), cachedSvg);
        const auto plasma = NativeTray::notice("Plasma", "Saved locally", "Synthetic.", false, {}, {}).call.arguments();
        QCOMPARE(plasma.value(2).toString(), cachedSvg);
        QVERIFY(!plasma.value(6).toMap().contains("image-path"));
    }
    // #3109: a click on a notification with a link hands the desktop's permission on, so a hidden browser comes forward.
    void clickBringsTheBrowserForward() {
        // A connection of its own, as on a real desktop: its answer to a notification then always arrives before the click.
        auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "desktop");
        DesktopFixture desktop;
        QVERIFY(bus.registerVirtualObject("/org/freedesktop/Notifications", &desktop));
        QVERIFY(bus.registerVirtualObject("/org/freedesktop/portal/desktop", &desktop));
        QVERIFY(bus.registerService("org.freedesktop.Notifications") && bus.registerService("org.freedesktop.portal.Desktop"));
        NativeTray tray(QDBusConnection::sessionBus());
        QJsonObject answer;
        connect(&tray, &NativeTray::notificationActivated, this, [&answer](const QUrl& link, const QString& token) {
            host::openLink(link, [&answer](const QJsonObject& result) { answer = result; }, token);
        });
        tray.notify("Upload complete", "Click to open in browser.", false, QUrl("https://example.com/a.png"));
        PUTGD_TRY_VERIFY(desktop.actions.contains("default"));
        const auto signal = [&](const char* name, const QString& value) {
            auto message = QDBusMessage::createSignal("/org/freedesktop/Notifications", "org.freedesktop.Notifications", name);
            message << 7u << value;
            return bus.send(message);
        };
        QVERIFY(signal("ActivationToken", "synthetic-token") && signal("ActionInvoked", "default"));
        PUTGD_TRY_VERIFY(answer["opened"].toBool());
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCOMPARE(answer["route"].toString(), QString("portal"));
        QCOMPARE(desktop.opened, QString("https://example.com/a.png"));
        QCOMPARE(desktop.options.value("activation_token").toString(), QString("synthetic-token"));
        bus.unregisterObject("/org/freedesktop/Notifications");
        bus.unregisterObject("/org/freedesktop/portal/desktop");
        QDBusConnection::disconnectFromBus("desktop");
    }
    // For a click on a notification that offers no click of its own Omarchy opened the website put.gd (#4457), Budgie
    // put.gd's Settings, and Plasma nothing (#4528).
    void aClickOpensHistoryOnEveryDesktop() {
        auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "desktop");
        DesktopFixture desktop;
        const auto leave = qScopeGuard([&bus] {
            bus.unregisterService("org.freedesktop.Notifications");
            bus.unregisterObject("/org/freedesktop/Notifications");
            QDBusConnection::disconnectFromBus("desktop");
        });
        QVERIFY(bus.registerVirtualObject("/org/freedesktop/Notifications", &desktop) && bus.registerService("org.freedesktop.Notifications"));
        const QList<NotificationAction> save{{"save-diagnostics", "Save diagnostics", "op-1"}};
        const QStringList saves{"save-diagnostics", "Save diagnostics"}, opens{"default", "Open put.gd"};
        for (const QString server : {"quickshell", "gnome-shell", "Plasma", "cinnamon", "Budgie Notification Server", "mako"}) {
            desktop.server = server;
            NativeTray tray(QDBusConnection::sessionBus());
            PUTGD_TRY_COMPARE(tray.notificationServer(), server);
            QStringList clicks;
            connect(&tray, &NativeTray::notificationAction, this, [&clicks](const QString& key, const QString& value, const QString& token) { clicks << key << value << token; });
            const auto sent = [&](const QUrl& link, const QList<NotificationAction>& actions) {
                desktop.hints.clear();
                tray.notify("Finished", "Synthetic notice.", false, link, actions);
                return waitFor([&] { return !desktop.hints.isEmpty(); });
            };
            QVERIFY(sent({}, {}));
            QCOMPARE(desktop.actions, opens);
            // The notification stays no longer than one without a click.
            QCOMPARE(desktop.timeout, 10000);
            QVERIFY(!desktop.hints.contains("resident"));
            const uint id = desktop.nextId - 1;
            PUTGD_TRY_VERIFY(tray.openNotificationIds().contains(id));
            for (const auto& [name, value] : {std::pair{"ActivationToken", "synthetic-token"}, std::pair{"ActionInvoked", "default"}}) {
                auto message = QDBusMessage::createSignal("/org/freedesktop/Notifications", "org.freedesktop.Notifications", name);
                message << id << QString(value);
                QVERIFY(bus.send(message));
            }
            PUTGD_TRY_COMPARE(clicks, (QStringList{NativeTray::openWindowKey, "", "synthetic-token"}));
            // A notice about an item in History says which. It has no button more and stays no longer.
            const NotificationAction item{NativeTray::openWindowKey, "Open put.gd", "item-1"};
            QVERIFY(sent({}, {item}));
            QCOMPARE(desktop.actions, opens);
            QCOMPARE(desktop.timeout, 10000);
            QVERIFY(!desktop.hints.contains("resident"));
            const uint about = desktop.nextId - 1;
            PUTGD_TRY_VERIFY(tray.openNotificationIds().contains(about));
            auto click = QDBusMessage::createSignal("/org/freedesktop/Notifications", "org.freedesktop.Notifications", "ActionInvoked");
            click << about << QStringLiteral("default");
            clicks.clear();
            QVERIFY(bus.send(click));
            PUTGD_TRY_COMPARE(clicks, (QStringList{NativeTray::openWindowKey, "item-1", ""}));
            QVERIFY(sent(QUrl("https://example.com/a.png"), {item}));
            QCOMPARE(desktop.actions, (QStringList{"default", "Open in browser"}));
            // A click could take a button away, so the notice offers one only where it says what for, or as Omarchy needs it.
            QVERIFY(sent({}, save));
            QCOMPARE(desktop.actions, server == "quickshell" ? saves + opens : saves);
            QVERIFY(sent({}, save + QList<NotificationAction>{item}));
            QCOMPARE(desktop.actions, saves + opens);
            // A link, or a button that is also the click, keeps its own.
            QVERIFY(sent(QUrl("https://example.com/a.png"), {}));
            QCOMPARE(desktop.actions, (QStringList{"default", "Open in browser"}));
            QVERIFY(sent({}, {{"show-sensitive", "Show", "op-2", true}}));
            QCOMPARE(desktop.actions, (QStringList{"show-sensitive", "Show", "default", "Show"}));
        }
    }
    // #3763: closeRecentBanners closes only recent routine notices, never warnings or notices with buttons,
    // and does zero work when none is open or recent.
    void closeRecentBannersOnlyClosesRecentRoutineNotices() {
        auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "desktop");
        DesktopFixture desktop;
        desktop.server = "gnome-shell";
        const auto leave = qScopeGuard([&bus] {
            bus.unregisterService("org.freedesktop.Notifications");
            bus.unregisterObject("/org/freedesktop/Notifications");
            QDBusConnection::disconnectFromBus("desktop");
        });
        QVERIFY(bus.registerVirtualObject("/org/freedesktop/Notifications", &desktop) && bus.registerService("org.freedesktop.Notifications"));
        NativeTray tray(QDBusConnection::sessionBus());

        // 1. Nothing open -> returns 0 immediately, callback not called.
        int goneCount = 0;
        QCOMPARE(tray.closeRecentBanners([&] { ++goneCount; }), 0);
        QVERIFY(desktop.closedIds.isEmpty());
        QCOMPARE(goneCount, 0);

        // 2. Warning and action-button notices (e.g. private-text prompt, error with Save diagnostics) are never closed.
        tray.notify("Review before uploading", "Found private text.", false, {}, {{"show-sensitive", "Show", "op-1", true}});
        tray.notify("Upload failed", "Could not reach server.", true, {}, {{"save-diagnostics", "Save diagnostics", "op-2"}});
        tray.notify("Action failed", "Something failed.", true, {}, {});
        PUTGD_TRY_COMPARE(tray.openNotificationIds().size(), 3);
        QCOMPARE(tray.closeRecentBanners([&] { ++goneCount; }), 0);
        QVERIFY(desktop.closedIds.isEmpty());
        QCOMPARE(goneCount, 0);

        // 3. Routine notice ("Saved locally") IS closed, leaving the 3 important notices intact.
        tray.notify("Saved locally", "Saved locally and copied to clipboard.", false, {}, {});
        PUTGD_TRY_COMPARE(tray.openNotificationIds().size(), 4);
        // Zero maxAgeMs treats it as already faded -> zero D-Bus calls.
        QCOMPARE(tray.closeRecentBanners([&] { ++goneCount; }, 0), 0);
        QVERIFY(desktop.closedIds.isEmpty());
        // Normal window -> closes only the routine notice (id 10) and signals gone on NotificationClosed.
        QCOMPARE(tray.closeRecentBanners([&] { ++goneCount; }, 8000), 1);
        PUTGD_TRY_COMPARE(goneCount, 1);
        QCOMPARE(desktop.closedIds, QList<uint>{10u});
        QCOMPARE(tray.openNotificationIds().size(), 3);

        // 4. In-flight routine Notify is closed as soon as its reply arrives.
        desktop.closedIds.clear();
        desktop.holdNotifyReply = true;
        tray.notify("Saved locally", "Second capture.", false, {}, {});
        PUTGD_TRY_COMPARE(desktop.heldNotifyCalls.size(), 1);
        QCOMPARE(tray.closeRecentBanners([&] { ++goneCount; }, 8000), 1);
        QCOMPARE(goneCount, 1);
        const auto held = desktop.heldNotifyCalls.takeFirst();
        QVERIFY(bus.send(held.createReply(QVariantList{desktop.nextId++})));
        PUTGD_TRY_COMPARE(goneCount, 2);
        QCOMPARE(desktop.closedIds, QList<uint>{11u});
        QCOMPARE(tray.openNotificationIds().size(), 3);
    }
    void cinnamonClosesRoutineBannersAndKeepsWarningsAndLinks() {
        const QList<QByteArray> variables{"XDG_CURRENT_DESKTOP", "XDG_SESSION_TYPE", "DISPLAY",
                                          "WAYLAND_DISPLAY", "QT_QPA_PLATFORM"};
        QHash<QByteArray, QByteArray> saved;
        for (const auto& name : variables) saved.insert(name, qgetenv(name.constData()));
        const auto restoreEnvironment = qScopeGuard([&] {
            for (auto it = saved.cbegin(); it != saved.cend(); ++it) {
                if (it.value().isNull()) qunsetenv(it.key().constData());
                else qputenv(it.key().constData(), it.value());
            }
        });
        qputenv("XDG_CURRENT_DESKTOP", "X-Cinnamon");
        qputenv("XDG_SESSION_TYPE", "x11");
        qputenv("DISPLAY", ":99");
        qunsetenv("WAYLAND_DISPLAY");
        qunsetenv("QT_QPA_PLATFORM");

        auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "desktop");
        DesktopFixture desktop;
        desktop.server = "cinnamon";
        const auto leave = qScopeGuard([&bus] {
            bus.unregisterService("org.freedesktop.Notifications");
            bus.unregisterObject("/org/freedesktop/Notifications");
            QDBusConnection::disconnectFromBus("desktop");
        });
        QVERIFY(bus.registerVirtualObject("/org/freedesktop/Notifications", &desktop));
        QVERIFY(bus.registerService("org.freedesktop.Notifications"));
        NativeTray tray(QDBusConnection::sessionBus());
        PUTGD_TRY_COMPARE(tray.notificationServer(), QString("cinnamon"));

        tray.notify("Action failed", "Something failed.", true);
        PUTGD_TRY_COMPARE(tray.openNotificationIds().size(), 1);
        QVERIFY(!desktop.hints.contains("transient"));
        tray.notify("Upload complete", "Click to open in browser.", false, QUrl("https://example.com/a.png"));
        PUTGD_TRY_COMPARE(tray.openNotificationIds().size(), 2);
        QVERIFY(!desktop.hints.contains("transient"));
        QCOMPARE(tray.closeRecentBanners(), 0);
        tray.notify("Saved locally", "The screenshot is ready.", false);
        PUTGD_TRY_COMPARE(tray.openNotificationIds().size(), 3);
        QCOMPARE(desktop.hints.value("transient").toBool(), true);
        QCOMPARE(tray.closeRecentBanners(), 1);
        PUTGD_TRY_COMPARE(desktop.closedIds, QList<uint>{9u});
        PUTGD_TRY_COMPARE(tray.openNotificationIds().size(), 2);
    }
    // #3857: on mako, closeRecentBanners dismisses only put.gd's exact id via fr.emersion.Mako.DismissNotifications
    // so it stays in mako's history, falls back to CloseNotification on error, and never blocks forever if unanswered.
    void makoDismissesByIdIntoHistoryAndSilentServerStillCompletes() {
        auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "desktop");
        DesktopFixture desktop;
        desktop.server = "mako";
        const auto leave = qScopeGuard([&bus] {
            bus.unregisterService("org.freedesktop.Notifications");
            bus.unregisterObject("/org/freedesktop/Notifications");
            bus.unregisterObject("/fr/emersion/Mako");
            QDBusConnection::disconnectFromBus("desktop");
        });
        QVERIFY(bus.registerVirtualObject("/org/freedesktop/Notifications", &desktop));
        QVERIFY(bus.registerVirtualObject("/fr/emersion/Mako", &desktop));
        QVERIFY(bus.registerService("org.freedesktop.Notifications"));
        NativeTray tray(QDBusConnection::sessionBus());
        PUTGD_TRY_COMPARE(tray.notificationServer(), QString("mako"));

        // 1. DismissNotifications is called with only put.gd's id (never "all"), no CloseNotification needed.
        tray.notify("Saved locally", "Saved locally and copied to clipboard.", false, {}, {});
        PUTGD_TRY_COMPARE(tray.openNotificationIds(), QList<uint>{7u});
        int goneCount = 0;
        QCOMPARE(tray.closeRecentBanners([&] { ++goneCount; }, 8000), 1);
        PUTGD_TRY_COMPARE(goneCount, 1);
        QCOMPARE(desktop.makoDismissCalls.size(), 1);
        QCOMPARE(desktop.makoDismissCalls.first().value("id").toUInt(), 7u);
        QVERIFY(!desktop.makoDismissCalls.first().contains("all"));
        QVERIFY(desktop.closedIds.isEmpty());

        // 2. Older mako without DismissNotifications(a{sv}) falls back cleanly to CloseNotification(id).
        desktop.makoDismissCalls.clear();
        desktop.failMakoDismiss = true;
        tray.notify("Saved locally", "Fallback test.", false, {}, {});
        PUTGD_TRY_COMPARE(tray.openNotificationIds(), QList<uint>{8u});
        QCOMPARE(tray.closeRecentBanners([&] { ++goneCount; }, 8000), 1);
        PUTGD_TRY_COMPARE(goneCount, 2);
        QCOMPARE(desktop.makoDismissCalls.size(), 1);
        QCOMPARE(desktop.closedIds, QList<uint>{8u});

        // 3. Notification server that never answers still fires the completion callback at the bounded deadline.
        desktop.closedIds.clear();
        desktop.dropCloseNotification = true;
        tray.notify("Saved locally", "Unanswered server.", false, {}, {});
        PUTGD_TRY_COMPARE(tray.openNotificationIds(), QList<uint>{9u});
        QElapsedTimer elapsed; elapsed.start();
        QCOMPARE(tray.closeRecentBanners([&] { ++goneCount; }, 8000), 1);
        PUTGD_TRY_COMPARE(goneCount, 3);
        QVERIFY2(elapsed.elapsed() >= NativeTray::recentCloseConfirmMs - 50 && elapsed.elapsed() < 2000,
                 qPrintable(QString::number(elapsed.elapsed())));
    }
    // #3828: QApplication fallback tray path also offers default for show-sensitive and consumes each id once.
    void fallbackTraySensitivePromptOffersDefaultAndConsumesOnce() {
        auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "desktop-fallback");
        DesktopFixture desktop;
        desktop.server = "mako";
        const auto leave = qScopeGuard([&bus] {
            bus.unregisterService("org.freedesktop.Notifications");
            bus.unregisterObject("/org/freedesktop/Notifications");
            QDBusConnection::disconnectFromBus("desktop-fallback");
        });
        QVERIFY(bus.registerVirtualObject("/org/freedesktop/Notifications", &desktop) && bus.registerService("org.freedesktop.Notifications"));
        QTemporaryDir dir;
        ProviderRegistry registry;
        SettingsService settings(dir.filePath("config.json"), [&registry](auto id, auto value) { return registry.validate(id, value); });
        Source source;
        QVERIFY(settings.save(configuration(dir.path(), true), {}));
        OperationService operations(dir.filePath("data"), settings, registry, source);
        TrayController tray(operations, [](const QString&, const QString&) {}, [] {});
        PUTGD_TRY_VERIFY(operations.ready());
        const auto send = [&](uint id, const QString& key) {
            auto signal = QDBusMessage::createSignal("/org/freedesktop/Notifications", "org.freedesktop.Notifications", "ActionInvoked");
            signal << id << key;
            return bus.send(signal);
        };

        emit operations.sensitivePromptShown("op-fallback-1");
        PUTGD_TRY_COMPARE(desktop.actions, (QStringList{"show-sensitive", "Show", "default", "Show"}));
        PUTGD_TRY_VERIFY(tray.openNotificationIds().contains(7u));
        QVERIFY(send(7u, "default") && send(7u, "show-sensitive"));
        PUTGD_TRY_COMPARE(desktop.closedIds, QList<uint>{7u});
        PUTGD_COMPARE_STEADY(desktop.closedIds.size(), 1, 150);

        desktop.actions.clear();
        emit operations.sensitivePromptShown("op-fallback-2");
        PUTGD_TRY_COMPARE(desktop.actions, (QStringList{"show-sensitive", "Show", "default", "Show"}));
        PUTGD_TRY_VERIFY(tray.openNotificationIds().contains(8u));
        QVERIFY(send(8u, "show-sensitive") && send(8u, "default"));
        PUTGD_TRY_COMPARE(desktop.closedIds, (QList<uint>{7u, 8u}));
        PUTGD_COMPARE_STEADY(desktop.closedIds.size(), 2, 150);
        operations.shutdown();
    }
    // #4452: the desktop draws this menu, often light over a dark panel, and tells no one its colour.
    void fallbackTrayMenuIconsReadOnLightAndDarkMenus() {
        const auto grey = Theme::trayMenuIcon(true);
        // White, Kubuntu's menu, GNOME's dark one, Breeze Dark's and a nearly black one.
        for (const auto menu : {0xffffff, 0xf4f5f5, 0x383838, 0x2a2e32, 0x141414})
            QVERIFY2(Theme::contrast(grey, QColor(menu)) >= 3.0, qPrintable(QColor(menu).name()));

        // This destination has no album pages, so the two album rows are off.
        QTemporaryDir dir;
        ProviderRegistry registry;
        registry.add("opaque", std::make_shared<OpaqueProvider>());
        SettingsService settings(dir.filePath("config.json"), [&registry](auto id, auto value) { return registry.validate(id, value); });
        Source source;
        QVERIFY(settings.save(configuration(dir.path()), {}));
        OperationService operations(dir.filePath("data"), settings, registry, source);
        TrayController tray(operations, [](const QString&, const QString&) {}, [] {});
        PUTGD_TRY_VERIFY(operations.ready());
        const auto* icon = tray.findChild<QSystemTrayIcon*>();
        QVERIFY(icon && icon->contextMenu());
        int on = 0, off = 0;
        for (const auto* action : icon->contextMenu()->findChildren<QAction*>()) {
            if (action->icon().isNull() || !action->isVisible()) continue;
            const auto image = action->icon().pixmap(72, 72).toImage().convertToFormat(QImage::Format_ARGB32);
            QColor strongest(Qt::transparent);
            for (int y = 0; y < image.height(); ++y)
                for (int x = 0; x < image.width(); ++x)
                    if (const auto pixel = image.pixelColor(x, y); pixel.alpha() > strongest.alpha()) strongest = pixel;
            if (action->isEnabled()) QCOMPARE(strongest, grey);
            else QVERIFY2(strongest.alpha() > 0 && strongest.alpha() < 255, qPrintable(action->text()));
            ++(action->isEnabled() ? on : off);
        }
        QVERIFY(on > 10);
        QCOMPARE(off, 2);
        operations.shutdown();
    }
    // #4438: on X11 put.gd uses Qt's tray icon, and a failed save's notice came without its Save diagnostics button.
    void fallbackTrayFailureOffersDiagnosticsAndTheSavedPackageItsFolder() {
        auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "desktop-failure");
        DesktopFixture desktop;
        desktop.server = "Plasma";
        const auto leave = qScopeGuard([&bus] {
            bus.unregisterService("org.freedesktop.Notifications");
            bus.unregisterObject("/org/freedesktop/Notifications");
            QDBusConnection::disconnectFromBus("desktop-failure");
        });
        QVERIFY(bus.registerVirtualObject("/org/freedesktop/Notifications", &desktop) && bus.registerService("org.freedesktop.Notifications"));
        QTemporaryDir dir;
        // A file stands where the local copies' folder should be.
        { QFile blocked(dir.filePath("archive")); QVERIFY(blocked.open(QIODevice::WriteOnly)); }
        ProviderRegistry registry;
        SettingsService settings(dir.filePath("config.json"), [&registry](auto id, auto value) { return registry.validate(id, value); });
        Source source;
        source.payload.kind = "files";
        source.payload.files = {fixture(dir.path(), "made-up.txt", "synthetic")};
        QVERIFY(settings.save(configuration(dir.path(), true), {}));
        OperationService operations(dir.filePath("data"), settings, registry, source);
        QStringList saved;
        {
            TrayController tray(operations, [](const QString&, const QString&) {}, [] {});
            tray.setDiagnosticsSaver([&saved](const QString& id, JsonReply reply) {
                saved << id;
                reply({}, {{"path", "/made-up/putgd-diagnostics-20261231-080000Z.zip"}, {"bytes", 1000}});
            });
            PUTGD_TRY_VERIFY(operations.ready());
            const auto press = [&](uint id, const QString& key) {
                auto signal = QDBusMessage::createSignal("/org/freedesktop/Notifications", "org.freedesktop.Notifications", "ActionInvoked");
                signal << id << key;
                return bus.send(signal);
            };

            QString operation;
            operations.invoke("clipboard", [&](Error error, QJsonObject result) { QVERIFY(!error); operation = result["operationId"].toString(); });
            PUTGD_TRY_COMPARE(desktop.actions, (QStringList{"save-diagnostics", "Save diagnostics for this upload", "default", "Open put.gd"}));
            // #4510: Plasma lists only the notices of a program whose desktop entry it finds, and heads them with that name and logo.
            QCOMPARE(desktop.appName, QStringLiteral("put.gd"));
            QCOMPARE(desktop.appIcon, QStringLiteral("putgd"));
            QCOMPARE(desktop.hints["desktop-entry"].toString(), QStringLiteral("putgd"));
            // #4511: the text goes on where the title stops, and names the place of the button.
            QCOMPARE(desktop.title, QStringLiteral("Local save failed"));
            QCOMPARE(desktop.body, QStringLiteral("Check the folder, then select Retry local save in History."));
            // As NativeTray's on Plasma: off the screen after 10 s, and the button stays in Plasma's list.
            QCOMPARE(desktop.timeout, 10000);
            QVERIFY(desktop.hints["resident"].toBool());
            PUTGD_TRY_VERIFY(tray.openNotificationIds().contains(7u));
            QVERIFY(press(7u, "save-diagnostics"));
            PUTGD_TRY_COMPARE(saved, QStringList{operation});
            PUTGD_TRY_COMPARE(desktop.actions, (QStringList{"show-in-folder", "Show in folder"}));
            PUTGD_TRY_VERIFY(tray.openNotificationIds().contains(8u));
            QCOMPARE(desktop.closedIds, QList<uint>{7u});
            // Another server took over: the old numbers are no longer put.gd's to close.
            QVERIFY(bus.unregisterService("org.freedesktop.Notifications"));
            PUTGD_TRY_VERIFY(tray.openNotificationIds().isEmpty());
            QVERIFY(bus.registerService("org.freedesktop.Notifications"));
            operations.invoke("clipboard", [&](Error error, QJsonObject result) { QVERIFY(!error); operation = result["operationId"].toString(); });
            PUTGD_TRY_VERIFY(tray.openNotificationIds().contains(9u));
            // GNOME Shell keeps them in its list without that hint.
            desktop.server = "gnome-shell";
            desktop.hints.clear();
            operations.invoke("clipboard", [&](Error error, QJsonObject result) { QVERIFY(!error); operation = result["operationId"].toString(); });
            PUTGD_TRY_VERIFY(tray.openNotificationIds().contains(10u));
            QCOMPARE(desktop.timeout, 10000);
            QVERIFY(!desktop.hints.contains("resident"));
            // Budgie shows it for 6 to 12 s whatever is asked, and drops the buttons in its list.
            desktop.server = "Budgie Notification Server";
            operations.invoke("clipboard", [&](Error error, QJsonObject result) { QVERIFY(!error); operation = result["operationId"].toString(); });
            PUTGD_TRY_VERIFY(tray.openNotificationIds().contains(11u));
            QCOMPARE(desktop.timeout, 12000);
            desktop.server = "Plasma";
            operations.invoke("clipboard", [&](Error error, QJsonObject result) { QVERIFY(!error); operation = result["operationId"].toString(); });
            PUTGD_TRY_VERIFY(tray.openNotificationIds().contains(12u));
            operations.shutdown();
        }
        // Not used when put.gd quits: no dead button stays in Plasma's list.
        PUTGD_TRY_COMPARE(desktop.closedIds.size(), 5);
        QVERIFY(!desktop.closedIds.contains(8u));
    }
    // #4510: the server is asked for before the first notice, with or without a button, and again once another took over.
    void fallbackTrayNoticesFollowTheServer() {
        auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "desktop-server");
        DesktopFixture desktop;
        desktop.server = "quickshell";
        const auto leave = qScopeGuard([&bus] {
            bus.unregisterService("org.freedesktop.Notifications");
            bus.unregisterObject("/org/freedesktop/Notifications");
            QDBusConnection::disconnectFromBus("desktop-server");
        });
        QVERIFY(bus.registerVirtualObject("/org/freedesktop/Notifications", &desktop) && bus.registerService("org.freedesktop.Notifications"));
        QTemporaryDir dir;
        ProviderRegistry registry;
        SettingsService settings(dir.filePath("config.json"), [&registry](auto id, auto value) { return registry.validate(id, value); });
        Source source;
        QVERIFY(settings.save(configuration(dir.path(), true), {}));
        OperationService operations(dir.filePath("data"), settings, registry, source);
        QStringList views;
        TrayController tray(operations, [&views](const QString& view, const QString&) { views << view; }, [] {});
        PUTGD_TRY_VERIFY(operations.ready());
        const auto takeOver = [&](const QString& server, uint nextId) {
            const bool left = bus.unregisterService("org.freedesktop.Notifications");
            const bool forgotten = waitFor([&] { return tray.openNotificationIds().isEmpty(); });
            desktop.server = server;
            desktop.nextId = nextId;
            return left && forgotten && bus.registerService("org.freedesktop.Notifications");
        };

        // #4457, #4528: even the first notice, without a button, says what a click on it does.
        tray.notifyNoTrayRunning();
        PUTGD_TRY_COMPARE(tray.openNotificationIds(), QList<uint>{7u});
        QCOMPARE(desktop.actions, (QStringList{"default", "Open put.gd"}));
        QCOMPARE(desktop.appName, QStringLiteral("put.gd"));
        QCOMPARE(desktop.appIcon, QStringLiteral("putgd"));
        QCOMPARE(desktop.hints["desktop-entry"].toString(), QStringLiteral("putgd"));

        QVERIFY(takeOver("Plasma", 7));
        tray.notifyNoTrayRunning();
        PUTGD_TRY_COMPARE(tray.openNotificationIds(), QList<uint>{7u});
        QCOMPARE(desktop.actions, (QStringList{"default", "Open put.gd"}));
        emit operations.sensitivePromptShown("op-listed");
        PUTGD_TRY_COMPARE(tray.openNotificationIds(), (QList<uint>{7u, 8u}));
        // Once the popups are gone, a scrolling capture leaves the one with a button in Plasma's list (#3960).
        QCOMPARE(tray.closeOwnNotifications({}, 0), 1);
        PUTGD_TRY_COMPARE(desktop.closedIds, QList<uint>{7u});
        QCOMPARE(tray.openNotificationIds(), QList<uint>{8u});
        // While its popup can still be on the screen, the capture closes it.
        QVERIFY(tray.closeOwnNotifications({}, 60000) > 0);
        PUTGD_TRY_COMPARE(desktop.closedIds, (QList<uint>{7u, 8u}));

        // The next server uses the same number again, for a notice that isn't in Plasma's list.
        emit operations.sensitivePromptShown("op-before");
        PUTGD_TRY_COMPARE(tray.openNotificationIds(), QList<uint>{9u});
        QVERIFY(takeOver("gnome-shell", 9));
        tray.notifyNoTrayRunning();
        PUTGD_TRY_COMPARE(tray.openNotificationIds(), QList<uint>{9u});
        QCOMPARE(tray.closeOwnNotifications({}, 0), 1);
        PUTGD_TRY_COMPARE(desktop.closedIds, (QList<uint>{7u, 8u, 9u}));
        // #4528: a click opens History, at the capture if the notice is about one.
        const auto click = [&](uint id) {
            auto message = QDBusMessage::createSignal("/org/freedesktop/Notifications", "org.freedesktop.Notifications", "ActionInvoked");
            message << id << QStringLiteral("default");
            return bus.send(message);
        };
        tray.notifyNoTrayRunning();
        PUTGD_TRY_COMPARE(tray.openNotificationIds(), QList<uint>{10u});
        QVERIFY(click(10));
        PUTGD_TRY_COMPARE(views, QStringList{"history"});
        QString operation, item;
        source.payload = textPayload();
        operations.invoke("clipboard", [&](Error error, QJsonObject result) { QVERIFY(!error); operation = result["operationId"].toString(); });
        PUTGD_TRY_VERIFY(tray.openNotificationIds().contains(11u));
        operations.inspect(operation, [&](Error error, QJsonObject result) { QVERIFY(!error); item = TrayController::firstHistoryItem({result}); });
        PUTGD_TRY_VERIFY(!item.isEmpty());
        QVERIFY(click(11));
        PUTGD_TRY_COMPARE(views, (QStringList{"history", "history:" + item}));
        operations.shutdown();
    }
    // #4528: Xfce would draw a button for the click, and a server without actions, like notify-osd, a dialog.
    void aServerWithoutClicksGetsNone() {
        const auto actions = [](const QString& server, bool takesActions) {
            return NativeTray::notice(server, "Saved locally", "Synthetic.", false, {}, {{NativeTray::openWindowKey, "Open put.gd", "item-1"}}, takesActions).call.arguments().value(5).toStringList();
        };
        QCOMPARE(actions("gnome-shell", true), (QStringList{"default", "Open put.gd"}));
        QCOMPARE(actions("Xfce Notify Daemon", true), QStringList{});
        QCOMPARE(actions("notify-osd", false), QStringList{});
    }
    // #3960, #4528: at quit put.gd takes back its buttons from Plasma's list, not a notice that offers only a click.
    void quittingOnPlasmaLeavesPlainNotices() {
        auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "desktop-quit");
        DesktopFixture desktop;
        desktop.server = "Plasma";
        const auto leave = qScopeGuard([&bus] {
            bus.unregisterService("org.freedesktop.Notifications");
            bus.unregisterObject("/org/freedesktop/Notifications");
            QDBusConnection::disconnectFromBus("desktop-quit");
        });
        QVERIFY(bus.registerVirtualObject("/org/freedesktop/Notifications", &desktop) && bus.registerService("org.freedesktop.Notifications"));
        QTemporaryDir dir;
        ProviderRegistry registry;
        SettingsService settings(dir.filePath("config.json"));
        Source source;
        QVERIFY(settings.save(configuration(dir.path(), true), {}));
        OperationService operations(dir.filePath("data"), settings, registry, source);
        PUTGD_TRY_VERIFY(operations.ready());
        {
            TrayController tray(operations, [](const QString&, const QString&) {}, [] {});
            tray.notifyNoTrayRunning();
            PUTGD_TRY_COMPARE(tray.openNotificationIds(), QList<uint>{7u});
            emit operations.sensitivePromptShown("op-quit");
            PUTGD_TRY_COMPARE(tray.openNotificationIds(), (QList<uint>{7u, 8u}));
        }
        PUTGD_TRY_COMPARE(desktop.closedIds, QList<uint>{8u});
        operations.shutdown();
    }
    // Budgie shows a notification for 6 to 12 s whatever is asked, and drops the buttons in its list.
    void budgieGetsItsLongestTimeForAButton() {
        const auto arguments = [](const QList<NotificationAction>& actions) {
            const auto notice = NativeTray::notice("Budgie Notification Server", "Local save failed", "Synthetic.", true, {}, actions);
            return std::pair(notice.call.arguments().value(7).toInt(), notice.resident);
        };
        QCOMPARE(arguments({{"save-diagnostics", "Save diagnostics for this upload", "op-budgie"}}), std::pair(12000, false));
        QCOMPARE(arguments({}), std::pair(10000, false));
    }
    // #3960: Plasma 6.3 strips an expired notification's buttons unless it is resident.
    // Send resident with the 10 s timeout for notifications with buttons on Plasma, and
    // close them once a button is clicked; leave buttonless notices and other servers unchanged.
    void plasmaActionNotificationsAreResidentWithTenSecondTimeout() {
        auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "desktop-plasma");
        DesktopFixture desktop;
        desktop.server = "Plasma";
        const auto leave = qScopeGuard([&bus] {
            bus.unregisterService("org.freedesktop.Notifications");
            bus.unregisterObject("/org/freedesktop/Notifications");
            QDBusConnection::disconnectFromBus("desktop-plasma");
        });
        QVERIFY(bus.registerVirtualObject("/org/freedesktop/Notifications", &desktop) && bus.registerService("org.freedesktop.Notifications"));

        {
            NativeTray tray(QDBusConnection::sessionBus());
            PUTGD_TRY_COMPARE(tray.notificationServer(), QString("Plasma"));

            QString invokedKey, invokedValue, invokedToken;
            connect(&tray, &NativeTray::notificationAction, this, [&](const QString& key, const QString& value, const QString& token) {
                invokedKey = key; invokedValue = value; invokedToken = token;
            });

            // Notification with buttons on Plasma: 10 s timeout + resident hint.
            desktop.hints.clear(); desktop.timeout = -1;
            tray.notify("Local save failed", "Could not save locally.", true, {},
                        {{"save-diagnostics", "Save diagnostics for this upload", "op-3960"}});
            PUTGD_TRY_VERIFY(!desktop.hints.isEmpty());
            PUTGD_TRY_COMPARE(tray.openNotificationIds(), QList<uint>{7u});
            QCOMPARE(desktop.timeout, 10000);
            QVERIFY(desktop.hints.value("resident").toBool());

            // A later ordinary capture's closeRecentBanners() leaves the warning/button entry intact.
            QCOMPARE(tray.closeRecentBanners({}, 11000), 0);
            QVERIFY(desktop.closedIds.isEmpty());

            // A scroll capture's closeNotifications() also skips a Plasma resident entry once its
            // popup has already left the screen, keeping the entry and button clickable in the list.
            int goneCount = 0;
            QCOMPARE(tray.closeNotifications([&] { ++goneCount; }, 0), 0);
            QVERIFY(desktop.closedIds.isEmpty());
            QCOMPARE(goneCount, 0);
            QCOMPARE(tray.openNotificationIds(), QList<uint>{7u});

            // Clicking the button later from Plasma's list invokes the action and closes the resident entry.
            const auto sendSignal = [&](const char* name, uint id, const QString& value) {
                auto msg = QDBusMessage::createSignal("/org/freedesktop/Notifications", "org.freedesktop.Notifications", name);
                msg << id << value;
                return bus.send(msg);
            };
            QVERIFY(sendSignal("ActivationToken", 7u, "list-token") && sendSignal("ActionInvoked", 7u, "save-diagnostics"));
            PUTGD_TRY_COMPARE(invokedKey, QString("save-diagnostics"));
            QCOMPARE(invokedValue, QString("op-3960"));
            QCOMPARE(invokedToken, QString("list-token"));
            PUTGD_TRY_COMPARE(desktop.closedIds, QList<uint>{7u});
            PUTGD_TRY_VERIFY(tray.openNotificationIds().isEmpty());

            // While a Plasma resident notice's popup is still on screen (< 11 s), closeNotifications() closes it.
            desktop.closedIds.clear();
            tray.notify("Local save failed", "Still on screen.", true, {},
                        {{"save-diagnostics", "Save diagnostics for this upload", "op-onscreen"}});
            PUTGD_TRY_COMPARE(tray.openNotificationIds(), QList<uint>{8u});
            QCOMPARE(tray.closeNotifications([&] { ++goneCount; }), 1);
            PUTGD_TRY_COMPARE(goneCount, 1);
            QCOMPARE(desktop.closedIds, QList<uint>{8u});
            PUTGD_TRY_VERIFY(tray.openNotificationIds().isEmpty());

            // Notifications without buttons or links on Plasma stay non-resident with a 10 s timeout.
            for (const bool warning : {false, true}) {
                desktop.hints.clear(); desktop.timeout = -1;
                tray.notify("Notice", "No buttons.", warning);
                PUTGD_TRY_VERIFY(!desktop.hints.isEmpty());
                QCOMPARE(desktop.timeout, 10000);
                QVERIFY(!desktop.hints.contains("resident"));
            }
            desktop.hints.clear(); desktop.timeout = -1;
            tray.notify("Upload complete", "Click to open in browser.", false, QUrl("https://example.com/a.png"));
            PUTGD_TRY_VERIFY(!desktop.hints.isEmpty());
            QCOMPARE(desktop.timeout, 10000);
            QVERIFY(desktop.hints.value("resident").toBool());
            PUTGD_TRY_VERIFY(tray.openNotificationIds().contains(11u));
            int opened = 0;
            connect(&tray, &NativeTray::notificationActivated, this, [&] { ++opened; });
            desktop.closedIds.clear();
            QVERIFY(sendSignal("ActionInvoked", 11u, "default") && sendSignal("ActionInvoked", 11u, "default"));
            PUTGD_TRY_COMPARE(opened, 1);
            QVERIFY(desktop.closedIds.isEmpty());

            // An unused resident notification on Plasma is closed when NativeTray exits so no dead button stays behind.
            desktop.closedIds.clear();
            tray.notify("Local save failed", "Left open until quit.", true, {},
                        {{"save-diagnostics", "Save diagnostics for this upload", "op-quit"}});
            PUTGD_TRY_VERIFY(tray.openNotificationIds().contains(12u));
        }
        PUTGD_TRY_COMPARE(desktop.closedIds.size(), 2);
        QVERIFY(desktop.closedIds.contains(11u) && desktop.closedIds.contains(12u));

        // If the Plasma notification server restarts, stale resident ids are cleared so quit never
        // closes another app's renumbered notification on the new server.
        desktop.closedIds.clear();
        {
            NativeTray tray(QDBusConnection::sessionBus());
            PUTGD_TRY_COMPARE(tray.notificationServer(), QString("Plasma"));
            tray.notify("Local save failed", "Before server restart.", true, {},
                        {{"save-diagnostics", "Save diagnostics for this upload", "op-restart"}});
            PUTGD_TRY_COMPARE(tray.openNotificationIds(), QList<uint>{13u});
            QVERIFY(bus.unregisterService("org.freedesktop.Notifications"));
            PUTGD_TRY_VERIFY(tray.openNotificationIds().isEmpty());
            QVERIFY(bus.registerService("org.freedesktop.Notifications"));
            PUTGD_TRY_COMPARE(tray.notificationServer(), QString("Plasma"));
        }
        PUTGD_COMPARE_STEADY(desktop.closedIds.size(), 0, 150);

        // GNOME Shell keeps its non-resident 10 s behavior for notifications with buttons.
        desktop.server = "gnome-shell";
        {
            NativeTray tray(QDBusConnection::sessionBus());
            PUTGD_TRY_COMPARE(tray.notificationServer(), QString("gnome-shell"));
            desktop.hints.clear(); desktop.timeout = -1;
            tray.notify("Local save failed", "Could not save locally.", true, {},
                        {{"save-diagnostics", "Save diagnostics for this upload", "op-gnome"}});
            PUTGD_TRY_VERIFY(!desktop.hints.isEmpty());
            QCOMPARE(desktop.timeout, 10000);
            QVERIFY(!desktop.hints.contains("resident"));
        }

        // Cinnamon keeps timeout 0 + resident, and NativeTray exit leaves non-Plasma servers unchanged.
        desktop.server = "Cinnamon";
        desktop.closedIds.clear();
        {
            NativeTray tray(QDBusConnection::sessionBus());
            PUTGD_TRY_COMPARE(tray.notificationServer(), QString("Cinnamon"));
            desktop.hints.clear(); desktop.timeout = -1;
            tray.notify("Local save failed", "Could not save locally.", true, {},
                        {{"save-diagnostics", "Save diagnostics for this upload", "op-cinnamon"}});
            PUTGD_TRY_VERIFY(!desktop.hints.isEmpty());
            PUTGD_TRY_COMPARE(tray.openNotificationIds(), QList<uint>{15u});
            QCOMPARE(desktop.timeout, 0);
            QVERIFY(desktop.hints.value("resident").toBool());
        }
        PUTGD_COMPARE_STEADY(desktop.closedIds.size(), 0, 150);
    }
};
QTEST_MAIN(NotificationLinkTest)
#include "test_notification_link.moc"

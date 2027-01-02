#include "ui/NativeTray.h"
#include "fixtures/Waits.h"
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusVirtualObject>
#include <QScopeGuard>
#include <QTest>
#include <QUrl>

using namespace putgd;
using namespace putgd::test;

namespace {
class PlasmaNotificationsFixture : public QDBusVirtualObject {
public:
    QVariantMap hints;
    int timeout = -1;
    uint nextId = 7;
    QList<uint> closedIds;

    QString introspect(const QString&) const override { return {}; }
    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override {
        const auto args = message.arguments();
        if (message.member() == "GetServerInformation") {
            return connection.send(message.createReply(QVariantList{QString("Plasma"), "", "", ""}));
        }
        if (message.member() == "GetCapabilities") {
            return connection.send(message.createReply(QVariantList{QStringList{"actions", "body"}}));
        }
        if (message.member() == "Notify") {
            hints = qdbus_cast<QVariantMap>(args.value(6).value<QDBusArgument>());
            timeout = args.value(7).toInt();
            return connection.send(message.createReply(QVariantList{nextId++}));
        }
        if (message.member() == "CloseNotification") {
            const uint id = args.value(0).toUInt();
            closedIds.append(id);
            connection.send(message.createReply());
            auto sig = QDBusMessage::createSignal("/org/freedesktop/Notifications", "org.freedesktop.Notifications", "NotificationClosed");
            sig << id << 3u;
            return connection.send(sig);
        }
        return false;
    }
};
}

class NotificationLinkTest : public QObject {
    Q_OBJECT
private slots:
    // #3692: on Plasma, a clicked upload notification opens its link once and stays open until later.
    void plasmaClickedUploadNotificationOpensOnceAndClosesLater() {
        auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "desktop-plasma");
        PlasmaNotificationsFixture desktop;
        const auto leave = qScopeGuard([&bus] {
            bus.unregisterService("org.freedesktop.Notifications");
            bus.unregisterObject("/org/freedesktop/Notifications");
            QDBusConnection::disconnectFromBus("desktop-plasma");
        });
        QVERIFY(bus.registerVirtualObject("/org/freedesktop/Notifications", &desktop)
                && bus.registerService("org.freedesktop.Notifications"));

        const auto sendSignal = [&](const char* name, uint id, const QString& value) {
            auto msg = QDBusMessage::createSignal("/org/freedesktop/Notifications", "org.freedesktop.Notifications", name);
            msg << id << value;
            return bus.send(msg);
        };

        {
            NativeTray tray(QDBusConnection::sessionBus());
            PUTGD_TRY_COMPARE(tray.notificationServer(), QString("Plasma"));

            tray.notify("Upload complete", "Click to open in browser.", false, QUrl("https://example.com/a.png"));
            PUTGD_TRY_VERIFY(!desktop.hints.isEmpty());
            QCOMPARE(desktop.timeout, 10000);
            QVERIFY(desktop.hints.value("resident").toBool());
            PUTGD_TRY_VERIFY(tray.openNotificationIds().contains(7u));

            int opened = 0;
            QUrl openedLink;
            connect(&tray, &NativeTray::notificationActivated, this, [&](const QUrl& link) {
                ++opened;
                openedLink = link;
            });
            desktop.closedIds.clear();
            QVERIFY(sendSignal("ActionInvoked", 7u, "default") && sendSignal("ActionInvoked", 7u, "default"));
            PUTGD_TRY_COMPARE(opened, 1);
            QCOMPARE(openedLink, QUrl("https://example.com/a.png"));
            QVERIFY(desktop.closedIds.isEmpty());
        }
        PUTGD_TRY_COMPARE(desktop.closedIds, QList<uint>{7u});
    }
};

QTEST_MAIN(NotificationLinkTest)
#include "test_notification_link.moc"

#include "platform/DbusRecordingInhibit.h"
#include "fixtures/Waits.h"
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusVirtualObject>
#include <QMutex>
#include <QTest>
#include <QThread>

using putgd::DbusRecordingInhibit;

namespace {
class FakeInhibitBus final : public QDBusVirtualObject {
public:
    QMutex mutex;
    QStringList calls;
    QVariantList lastArgs;
    QList<quint32> activeCookies;
    quint32 nextCookie = 1;
    bool gnomeFails = false;
    bool screenSaverFails = false;
    bool received = false;
    int delayMs = 0;

    void reset() {
        QMutexLocker lock(&mutex);
        calls.clear(); lastArgs.clear(); activeCookies.clear();
        nextCookie = 1; gnomeFails = false; screenSaverFails = false; received = false; delayMs = 0;
    }
    QString introspect(const QString&) const override { return {}; }
    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override {
        int delay = 0;
        { QMutexLocker lock(&mutex); received = true; delay = delayMs; }
        if (delay > 0) QThread::msleep(delay);
        QMutexLocker lock(&mutex);
        const QString iface = message.interface();
        const QString member = message.member();
        calls.append(iface + QLatin1Char('.') + member);
        lastArgs = message.arguments();
        if (iface == QLatin1String("org.gnome.SessionManager")) {
            if (member == QLatin1String("Inhibit")) {
                if (gnomeFails) return connection.send(message.createErrorReply(QDBusError::UnknownMethod, "nope"));
                const quint32 c = nextCookie++;
                activeCookies.append(c);
                return connection.send(message.createReply(QVariantList{c}));
            }
            if (member == QLatin1String("Uninhibit") && !message.arguments().isEmpty()) {
                activeCookies.removeAll(message.arguments().first().toUInt());
                return message.isReplyRequired() ? connection.send(message.createReply()) : true;
            }
        } else if (iface == QLatin1String("org.freedesktop.ScreenSaver")) {
            if (member == QLatin1String("Inhibit")) {
                if (screenSaverFails) return connection.send(message.createErrorReply(QDBusError::UnknownMethod, "nope"));
                const quint32 c = nextCookie++;
                activeCookies.append(c);
                return connection.send(message.createReply(QVariantList{c}));
            }
            if (member == QLatin1String("UnInhibit") && !message.arguments().isEmpty()) {
                activeCookies.removeAll(message.arguments().first().toUInt());
                return message.isReplyRequired() ? connection.send(message.createReply()) : true;
            }
        }
        return connection.send(message.createErrorReply(QDBusError::UnknownMethod, "unexpected"));
    }
};
}

class RecordingInhibitTest : public QObject {
    Q_OBJECT
    QThread thread_;
    FakeInhibitBus* fake_ = nullptr;
    QDBusConnection serverBus() const { return QDBusConnection(QStringLiteral("inhibit-server")); }
    QStringList calls() const { QMutexLocker lock(&fake_->mutex); return fake_->calls; }
    QList<quint32> activeCookies() const { QMutexLocker lock(&fake_->mutex); return fake_->activeCookies; }
    void unregisterAll() {
        auto bus = serverBus();
        bus.unregisterService(QStringLiteral("org.gnome.SessionManager"));
        bus.unregisterService(QStringLiteral("org.freedesktop.ScreenSaver"));
    }
private slots:
    void initTestCase() {
        fake_ = new FakeInhibitBus;
        auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("inhibit-server"));
        QVERIFY2(bus.isConnected(), "This test needs an isolated session bus.");
        QVERIFY(bus.registerVirtualObject(QStringLiteral("/org/gnome/SessionManager"), fake_, QDBusConnection::SubPath));
        QVERIFY(bus.registerVirtualObject(QStringLiteral("/org/freedesktop/ScreenSaver"), fake_, QDBusConnection::SubPath));
        fake_->moveToThread(&thread_);
        connect(&thread_, &QThread::finished, fake_, &QObject::deleteLater);
        thread_.start();
    }
    void init() { unregisterAll(); fake_->reset(); }
    void cleanupTestCase() { unregisterAll(); QDBusConnection::disconnectFromBus(QStringLiteral("inhibit-server")); thread_.quit(); thread_.wait(); }

    void prefersGnomeSessionManagerWhenPresent() {
        auto bus = serverBus();
        QVERIFY(bus.registerService(QStringLiteral("org.gnome.SessionManager")));
        QVERIFY(bus.registerService(QStringLiteral("org.freedesktop.ScreenSaver")));
        DbusRecordingInhibit inhibit;
        inhibit.acquire(QStringLiteral("Recording the screen"));
        PUTGD_TRY_VERIFY(activeCookies() == QList<quint32>{1});
        // Repeated acquire while held (pause/resume) is a no-op.
        inhibit.acquire(QStringLiteral("Recording the screen"));
        PUTGD_COMPARE_STEADY(calls(), QStringList{QStringLiteral("org.gnome.SessionManager.Inhibit")}, 50);
        {
            QMutexLocker lock(&fake_->mutex);
            QCOMPARE(fake_->lastArgs.at(0).toString(), QStringLiteral("putgd.desktop"));
            QCOMPARE(fake_->lastArgs.at(1).toUInt(), 0u);
            QCOMPARE(fake_->lastArgs.at(2).toString(), QStringLiteral("Recording the screen"));
            QCOMPARE(fake_->lastArgs.at(3).toUInt(), 8u);
        }
        inhibit.release();
        PUTGD_TRY_VERIFY(activeCookies().isEmpty());
        QCOMPARE(calls(), (QStringList{QStringLiteral("org.gnome.SessionManager.Inhibit"), QStringLiteral("org.gnome.SessionManager.Uninhibit")}));
    }

    void fallsBackToScreenSaverAndAcceptsZeroCookie() {
        auto bus = serverBus();
        fake_->nextCookie = 0;
        QVERIFY(bus.registerService(QStringLiteral("org.freedesktop.ScreenSaver")));
        DbusRecordingInhibit inhibit;
        inhibit.acquire(QStringLiteral("Recording the screen"));
        PUTGD_TRY_VERIFY(activeCookies() == QList<quint32>{0});
        QCOMPARE(calls(), QStringList{QStringLiteral("org.freedesktop.ScreenSaver.Inhibit")});
        inhibit.release();
        PUTGD_TRY_VERIFY(activeCookies().isEmpty());
        QCOMPARE(calls(), (QStringList{QStringLiteral("org.freedesktop.ScreenSaver.Inhibit"), QStringLiteral("org.freedesktop.ScreenSaver.UnInhibit")}));
    }

    void fallsBackWhenSessionManagerRejects() {
        auto bus = serverBus();
        fake_->gnomeFails = true;
        QVERIFY(bus.registerService(QStringLiteral("org.gnome.SessionManager")));
        QVERIFY(bus.registerService(QStringLiteral("org.freedesktop.ScreenSaver")));
        DbusRecordingInhibit inhibit;
        inhibit.acquire(QStringLiteral("Recording the screen"));
        PUTGD_TRY_VERIFY(activeCookies() == QList<quint32>{1});
        QCOMPARE(calls(), (QStringList{QStringLiteral("org.gnome.SessionManager.Inhibit"), QStringLiteral("org.freedesktop.ScreenSaver.Inhibit")}));
        inhibit.release();
        PUTGD_TRY_VERIFY(activeCookies().isEmpty());
    }

    void releaseDuringInFlightCallUninhibitsLateReply() {
        auto bus = serverBus();
        fake_->delayMs = 150;
        QVERIFY(bus.registerService(QStringLiteral("org.freedesktop.ScreenSaver")));
        DbusRecordingInhibit inhibit;
        inhibit.acquire(QStringLiteral("Recording the screen"));
        PUTGD_TRY_VERIFY([&] { QMutexLocker lock(&fake_->mutex); return fake_->received; }());
        inhibit.release();
        PUTGD_TRY_VERIFY(calls().contains(QStringLiteral("org.freedesktop.ScreenSaver.UnInhibit")));
        QVERIFY(activeCookies().isEmpty());
    }

    void noServiceAvailableDoesNotBlockLaterRecording() {
        DbusRecordingInhibit inhibit;
        inhibit.acquire(QStringLiteral("Recording the screen"));
        putgd::test::settle(80);
        inhibit.release();
        auto bus = serverBus();
        QVERIFY(bus.registerService(QStringLiteral("org.freedesktop.ScreenSaver")));
        inhibit.acquire(QStringLiteral("Recording the screen"));
        PUTGD_TRY_VERIFY(activeCookies() == QList<quint32>{1});
        inhibit.release();
        PUTGD_TRY_VERIFY(activeCookies().isEmpty());
    }
};

QTEST_GUILESS_MAIN(RecordingInhibitTest)
#include "test_recording_inhibit.moc"

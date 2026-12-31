#include "record/MutterDisplays.h"
#include "record/MutterScreenCast.h"
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusVirtualObject>
#include <QTest>
#include <QThread>
#include "fixtures/Waits.h"
#include <atomic>
using putgd::Error;
using putgd::record::MutterDisplay;
using putgd::record::MutterScreenCast;
using putgd::record::mutterDisplay;
using putgd::record::mutterStreamSize;

// What GetCurrentState answers with, as Mutter 46 to 50 sends it: ua((ssss)a(siiddada{sv})a{sv})a(iiduba(ssss)a{sv})a{sv}
struct Id { QString connector, vendor, product, serial; };
struct Mode { QString id; int width = 0, height = 0; double refresh = 60, preferred = 1; QList<double> scales; QVariantMap properties; };
struct Monitor { Id id; QList<Mode> modes; QVariantMap properties; };
struct Logical { int x = 0, y = 0; double scale = 1; uint transform = 0; bool primary = false; QList<Id> monitors; QVariantMap properties; };
Q_DECLARE_METATYPE(Id)
Q_DECLARE_METATYPE(Mode)
Q_DECLARE_METATYPE(Monitor)
Q_DECLARE_METATYPE(Logical)
QDBusArgument& operator<<(QDBusArgument& to, const Id& v) { to.beginStructure(); to << v.connector << v.vendor << v.product << v.serial; to.endStructure(); return to; }
QDBusArgument& operator<<(QDBusArgument& to, const Mode& v) { to.beginStructure(); to << v.id << v.width << v.height << v.refresh << v.preferred << v.scales << v.properties; to.endStructure(); return to; }
QDBusArgument& operator<<(QDBusArgument& to, const Monitor& v) { to.beginStructure(); to << v.id << v.modes << v.properties; to.endStructure(); return to; }
QDBusArgument& operator<<(QDBusArgument& to, const Logical& v) { to.beginStructure(); to << v.x << v.y << v.scale << v.transform << v.primary << v.monitors << v.properties; to.endStructure(); return to; }
// Registering a type asks for both directions; the test only sends.
template <class T> const QDBusArgument& ignored(const QDBusArgument& from, T&) { return from; }
const QDBusArgument& operator>>(const QDBusArgument& from, Id& v) { return ignored(from, v); }
const QDBusArgument& operator>>(const QDBusArgument& from, Mode& v) { return ignored(from, v); }
const QDBusArgument& operator>>(const QDBusArgument& from, Monitor& v) { return ignored(from, v); }
const QDBusArgument& operator>>(const QDBusArgument& from, Logical& v) { return ignored(from, v); }

namespace {
Monitor monitor(const QString& connector, QSize mode) {
    // The current mode is not the first one.
    return {{connector, "Lab", "Screen", "1"}, {{"640x480@60", 640, 480, 60, 1, {1}, {}}, {"now", mode.width(), mode.height(), 60, 1, {1, 1.5, 2}, {{"is-current", true}}}}, {}};
}
Logical at(int x, double scale, const QString& connector, uint transform = 0) { return {x, 0, scale, transform, x == 0, {{connector, "Lab", "Screen", "1"}}, {}}; }

// A stand-in for Mutter with its own bus connection, on its own thread: the class under test blocks while it calls.
class Mutter final : public QDBusVirtualObject {
public:
    QList<Monitor> monitors;
    QList<Logical> logicals;
    uint layoutMode = 1;
    bool listsDisplays = true;
    QString introspect(const QString&) const override { return {}; }
    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override {
        const QString member = message.member();
        QVariantList answer;
        if (member == "GetCurrentState") {
            if (!listsDisplays) return connection.send(message.createErrorReply(QDBusError::AccessDenied, "refused"));
            answer = {1U, QVariant::fromValue(monitors), QVariant::fromValue(logicals), QVariantMap{{"layout-mode", layoutMode}}};
        } else if (member == "CreateSession") answer = {QVariant::fromValue(QDBusObjectPath("/org/gnome/Mutter/ScreenCast/Session/u1"))};
        else if (member.startsWith("Record")) answer = {QVariant::fromValue(QDBusObjectPath("/org/gnome/Mutter/ScreenCast/Stream/u1"))};
        else if (member == "Start") {
            auto added = QDBusMessage::createSignal("/org/gnome/Mutter/ScreenCast/Stream/u1", "org.gnome.Mutter.ScreenCast.Stream", "PipeWireStreamAdded");
            added << 42U;
            connection.send(added);
        }
        return connection.send(message.createReply(answer));
    }
};
}

class MutterScreenCastTest : public QObject {
    Q_OBJECT
    QThread thread_;
    Mutter* mutter_ = nullptr;
    MutterScreenCast::Stream recorded(const std::function<void(MutterScreenCast&, MutterScreenCast::Done)>& record) {
        MutterScreenCast cast;
        bool answered = false;
        Error error;
        MutterScreenCast::Stream stream;
        record(cast, [&](Error e, MutterScreenCast::Stream s) { answered = true; error = e; stream = s; });
        [&] { PUTGD_TRY_VERIFY(answered); }();
        if (error) QTest::qFail(qPrintable(error.message), __FILE__, __LINE__);
        return stream;
    }
    MutterScreenCast::Stream area(const QRect& rect) { return recorded([&](auto& cast, auto done) { cast.recordArea(rect, done); }); }
    MutterScreenCast::Stream whole(const QString& connector) { return recorded([&](auto& cast, auto done) { cast.recordMonitor(connector, QRect(0, 0, 1280, 720), done); }); }
private slots:
    void initTestCase() {
        qDBusRegisterMetaType<Id>(); qDBusRegisterMetaType<QList<Id>>(); qDBusRegisterMetaType<Mode>(); qDBusRegisterMetaType<QList<Mode>>();
        qDBusRegisterMetaType<Monitor>(); qDBusRegisterMetaType<QList<Monitor>>(); qDBusRegisterMetaType<Logical>(); qDBusRegisterMetaType<QList<Logical>>();
        qDBusRegisterMetaType<QList<double>>();
        mutter_ = new Mutter;
        mutter_->moveToThread(&thread_);
        connect(&thread_, &QThread::finished, mutter_, &QObject::deleteLater);
        thread_.start();
        auto bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "mutter");
        QVERIFY2(bus.isConnected(), "This test needs its own session bus.");
        QVERIFY(bus.registerVirtualObject("/org/gnome/Mutter", mutter_, QDBusConnection::SubPath));
        QVERIFY(bus.registerService("org.gnome.Mutter.ScreenCast"));
        QVERIFY(bus.registerService("org.gnome.Mutter.DisplayConfig"));
    }
    void init() {
        mutter_->monitors = {monitor("eDP-1", {1920, 1080}), monitor("HDMI-1", {1920, 1080})};
        mutter_->logicals = {at(0, 1.5, "eDP-1"), at(1280, 1, "HDMI-1")};
        mutter_->layoutMode = 1;
        mutter_->listsDisplays = true;
    }
    void cleanupTestCase() {
        // Qt keeps what is registered beyond the end of the connection, and the leak check of the nightly finds it.
        QDBusConnection("mutter").unregisterObject("/org/gnome/Mutter", QDBusConnection::UnregisterTree);
        QDBusConnection::disconnectFromBus("mutter");
        thread_.quit();
        thread_.wait();
    }

    // #4553: the recording took the area's desktop units for the size of the frames, and nothing could be exported.
    void areaOnAScaledDisplayIsInPixels() {
        const auto stream = area({167, 133, 780, 420});
        QCOMPARE(stream.node, 42U);
        QCOMPARE(stream.logical, QRect(167, 133, 780, 420));
        QCOMPARE(stream.size, QSize(1170, 630));
    }
    void areaOnTheUnscaledDisplayKeepsItsSize() { QCOMPARE(area({1500, 200, 780, 420}).size, QSize(780, 420)); }
    void areaAcrossBothTakesTheHigherScale() { QCOMPARE(area({1000, 200, 600, 400}).size, QSize(900, 600)); }
    void monitorIsItsOwnPixels() {
        QCOMPARE(whole("eDP-1").size, QSize(1920, 1080));
        QCOMPARE(whole("HDMI-1").size, QSize(1920, 1080));
    }
    void turnedMonitorIsTurnedToo() {
        mutter_->logicals = {at(0, 1.5, "eDP-1", 1)};
        QCOMPARE(whole("eDP-1").size, QSize(1080, 1920));
        QCOMPARE(area({0, 1000, 700, 200}).size, QSize(1050, 300));
    }
    // Older GNOME at 200 % without fractional scaling lays the desktop out in pixels.
    void physicalLayoutIsNotScaledAgain() {
        mutter_->layoutMode = 2;
        mutter_->logicals = {at(0, 2, "eDP-1")};
        QCOMPARE(whole("eDP-1").size, QSize(1920, 1080));
        QCOMPARE(area({100, 100, 600, 400}).size, QSize(600, 400));
    }
    void withoutAListOfDisplaysTheSizeStaysOpen() {
        mutter_->listsDisplays = false;
        QVERIFY(!area({167, 133, 780, 420}).size.isValid());
        QVERIFY(!whole("eDP-1").size.isValid());
    }
    void everyScaleRoundsAsMutterDoes() {
        const QSize mode(1920, 1080);
        for (const double scale : {1.0, 1.25, 1.3333333730697632, 1.5, 1.6666666269302368, 1.75, 2.0}) {
            const auto display = mutterDisplay({0, 0}, mode, scale, false, false, {"eDP-1"});
            QCOMPARE(mutterStreamSize("eDP-1", {display}), mode);
            for (int width = 2; width < display.area.width(); width += 2)
                QCOMPARE(mutterStreamSize(QRect(0, 0, width, 100), {display}).width(), int(roundf(float(width) * float(scale))));
        }
        QVERIFY(!mutterStreamSize(QRect(5000, 0, 10, 10), {mutterDisplay({0, 0}, mode, 1.5, false, false, {"eDP-1"})}).isValid());
        QVERIFY(!mutterStreamSize("DP-9", {mutterDisplay({0, 0}, mode, 1.5, false, false, {"eDP-1"})}).isValid());
    }
};
QTEST_GUILESS_MAIN(MutterScreenCastTest)
#include "test_mutter_screencast.moc"

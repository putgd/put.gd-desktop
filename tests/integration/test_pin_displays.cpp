// A pin on a desktop where it is a layer (KDE, Hyprland and Budgie on Wayland) stays when a display is switched off,
// comes back or gets another scale (#4554), on a real headless labwc: WLR_BACKENDS=headless WLR_RENDERER=pixman.
// The pin tells its place only while the desktop shows it. Skips when labwc, wlr-randr or Qt's Wayland plugin is not installed.
#include <QBuffer>
#include <QDir>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLibraryInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRect>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include "fixtures/Waits.h"

using namespace putgd;
namespace {
// Two displays of 1280x720 beside each other.
constexpr auto first = "HEADLESS-1", second = "HEADLESS-2";

QString missing()
{
    for (const auto* program : {"labwc", "wlr-randr"})
        if (QStandardPaths::findExecutable(program).isEmpty()) return QString("%1 is not installed").arg(program);
    const QDir plugins(QLibraryInfo::path(QLibraryInfo::PluginsPath) + "/platforms");
    return plugins.entryList({"libqwayland*"}, QDir::Files).isEmpty() ? "Qt's Wayland plugin is not installed" : QString();
}
}

class PinDisplaysTest : public QObject {
    Q_OBJECT
    QTemporaryDir runtime_{"/tmp/pgp-XXXXXX"}; // mode 0700
    QProcessEnvironment environment_ = QProcessEnvironment::systemEnvironment();
    QProcess labwc_, pin_;
    int told_ = 0; // how often the pin said where it is
    QRect place_;

    void displays(const QStringList& arguments)
    {
        QProcess randr;
        randr.setProcessEnvironment(environment_);
        randr.setProcessChannelMode(QProcess::MergedChannels);
        randr.start("wlr-randr", arguments);
        QVERIFY(randr.waitForFinished(test::scaled(5000)));
        QVERIFY2(randr.exitCode() == 0, randr.readAll().constData());
    }
    void open(const QRect& rect)
    {
        QByteArray png;
        QBuffer buffer(&png);
        buffer.open(QIODevice::WriteOnly);
        QImage image(rect.size(), QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(&buffer, "PNG"));
        told_ = 0;
        pin_.start(PUTGD_PRODUCT_UI_PATH, {"--pin"});
        const QJsonObject header{{"bytes", png.size()}, {"layer", true}, {"gnome", false}, {"appearance", "dark"}, {"focusOnPress", false},
                                 {"x", rect.x()}, {"y", rect.y()}, {"width", rect.width()}, {"height", rect.height()}};
        pin_.write(QJsonDocument(header).toJson(QJsonDocument::Compact) + '\n' + png);
        PUTGD_TRY_COMPARE(told_, 1);
        QCOMPARE(place_, rect);
    }
    // CHANGE the displays and wait until the pin is shown again.
    void after(const QStringList& change)
    {
        const int before = told_;
        displays(change);
        PUTGD_TRY_VERIFY(told_ > before || pin_.state() != QProcess::Running);
        QVERIFY2(pin_.state() == QProcess::Running, "the pin is gone");
        test::settle(400); // a second report, had the displays changed in two steps
    }
private slots:
    void initTestCase()
    {
        QVERIFY(runtime_.isValid());
        for (const auto* name : {"WAYLAND_DISPLAY", "DISPLAY", "QT_QPA_PLATFORM"}) environment_.remove(name);
        environment_.insert("XDG_RUNTIME_DIR", runtime_.path());
        environment_.insert("WLR_BACKENDS", "headless");
        environment_.insert("WLR_RENDERER", "pixman");
        environment_.insert("WLR_HEADLESS_OUTPUTS", "2");
        environment_.insert("WLR_LIBINPUT_NO_DEVICES", "1");
        labwc_.setProcessEnvironment(environment_);
        labwc_.setProcessChannelMode(QProcess::MergedChannels);
        labwc_.start("labwc", {"-C", runtime_.path()});
        QVERIFY(test::waitFor([&] { return !QDir(runtime_.path()).entryList({"wayland-?"}, QDir::System).isEmpty(); }));
        environment_.insert("WAYLAND_DISPLAY", QDir(runtime_.path()).entryList({"wayland-?"}, QDir::System).first());
        environment_.insert("QT_QPA_PLATFORM", "wayland");
        environment_.insert("XDG_SESSION_TYPE", "wayland");
        pin_.setProcessEnvironment(environment_);
        pin_.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        connect(&pin_, &QProcess::readyReadStandardOutput, this, [this] {
            while (pin_.canReadLine()) {
                const auto said = QJsonDocument::fromJson(pin_.readLine()).object();
                if (said["event"] != "state") continue;
                place_ = {said["x"].toInt(), said["y"].toInt(), said["width"].toInt(), said["height"].toInt()};
                ++told_;
            }
        });
    }
    void init()
    {
        displays({"--output", first, "--on", "--custom-mode", "1280x720", "--pos", "0,0", "--scale", "1",
                  "--output", second, "--on", "--custom-mode", "1280x720", "--pos", "1280,0", "--scale", "1"});
    }
    void cleanup()
    {
        if (pin_.state() != QProcess::NotRunning) {
            pin_.closeWriteChannel();
            const bool exited = pin_.waitForFinished(test::scaled(3000));
            if (!exited) {
                pin_.kill();
                pin_.waitForFinished(1000);
            }
            QVERIFY2(exited, "the layer pin did not exit cleanly on close");
            QCOMPARE(pin_.exitStatus(), QProcess::NormalExit);
            QCOMPARE(pin_.exitCode(), 0);
        }
    }
    void cleanupTestCase()
    {
        labwc_.terminate();
        if (!labwc_.waitForFinished(3000)) labwc_.kill();
        labwc_.waitForFinished(1000);
    }

    void itsDisplayIsSwitchedOffAndOnAgain()
    {
        const QRect there(1400, 100, 200, 100);
        open(there);
        after({"--output", second, "--off"});
        QVERIFY(QRect(0, 0, 1280, 720).contains(place_));
        after({"--output", second, "--on", "--pos", "1280,0"});
        QCOMPARE(place_, there);
    }
    void theOtherDisplayIsSwitchedOff()
    {
        const QRect there(100, 100, 200, 100);
        open(there);
        after({"--output", second, "--off"});
        QCOMPARE(place_, there);
    }
    void aDisplayGetsAnotherScale()
    {
        open({1400, 100, 200, 100});
        after({"--output", first, "--scale", "2", "--output", second, "--pos", "640,0"});
        QCOMPARE(place_, QRect(760, 100, 200, 100));
    }
    void itsOwnDisplayGetsAnotherScale()
    {
        // Pin sits on the right side of HEADLESS-1 (1280x720); scaling HEADLESS-1 to 2
        // shrinks it to 640x360 and moves HEADLESS-2 to x=640. The pin must stay on HEADLESS-1.
        open({1000, 100, 200, 100});
        after({"--output", first, "--scale", "2", "--output", second, "--pos", "640,0"});
        QVERIFY2(QRect(0, 0, 640, 360).contains(place_), qPrintable(QString("pin spilled off HEADLESS-1: %1,%2 %3x%4").arg(place_.x()).arg(place_.y()).arg(place_.width()).arg(place_.height())));
    }
    void bothDisplaysAreSwitchedOffAndOnAgain()
    {
        const QRect there(1400, 100, 200, 100);
        open(there);
        displays({"--output", first, "--off", "--output", second, "--off"});
        PUTGD_COMPARE_STEADY(pin_.state(), QProcess::Running, 800);
        after({"--output", first, "--on", "--pos", "0,0", "--output", second, "--on", "--pos", "1280,0"});
        QCOMPARE(place_, there);
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen"); // for the test itself; the pin gets the compositor
    QGuiApplication app(argc, argv);
    if (const auto reason = missing(); !reason.isEmpty()) {
        qInfo("SKIP: %s", qPrintable(reason));
        return 0;
    }
    PinDisplaysTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_pin_displays.moc"

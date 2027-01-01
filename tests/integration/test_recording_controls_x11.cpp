#include "record/Overlays.h"
#include "fixtures/Waits.h"
#include "fixtures/X11DesktopFixture.h"
#include <QApplication>
#include <QJsonArray>
#include <QPushButton>
#include <QSignalSpy>
#include <QTest>

using namespace putgd;
using namespace putgd::record;

// The recording controls bypass the window manager, so another program's window keeps the
// keyboard while they show. Real key presses on a private Xvfb display; not desktop proof.
class RecordingControlsX11Test : public QObject {
    Q_OBJECT
    static ControlBar::Options options() {
        ControlBar::Options o;
        o.targetLabel = "Region";
        o.formats = {"mp4", "webm"};
        o.codecs = {{"mp4", QJsonArray{"h264"}}, {"webm", QJsonArray{"vp9"}}};
        return o;
    }
    static void escape(X11DesktopFixture& other) {
        other.key(0xff1b, true);
        other.key(0xff1b, false);
        other.inputFocus();
    }
private slots:
    void escapeCancelsBeforeRecording() {
        ControlBar bar(options(), RecordingConfig{});
        bar.show();
        QVERIFY(putgd::test::waitForWindowExposed(&bar));
        X11DesktopFixture other;
        QCOMPARE(other.inputFocus(), other.window);
        QSignalSpy cancelled(&bar, &ControlBar::cancelRequested);
        escape(other);
        PUTGD_TRY_COMPARE(cancelled.size(), 1);
    }
    void escapeKeepsTheRecordingAtTheQuestionOnly() {
        ControlBar bar(options(), RecordingConfig{});
        bar.show();
        QVERIFY(putgd::test::waitForWindowExposed(&bar));
        X11DesktopFixture other;
        QSignalSpy cancelled(&bar, &ControlBar::cancelRequested);
        for (const QString state : {"recording", "paused"}) {
            bar.setState(state);
            escape(other);
            PUTGD_VERIFY_STEADY(!bar.confirming(), 150);
            bar.findChild<QPushButton*>("cancel")->click();
            QVERIFY(bar.confirming());
            escape(other);
            PUTGD_TRY_VERIFY(!bar.confirming());
        }
        QCOMPARE(cancelled.size(), 0);
    }
};
QTEST_MAIN(RecordingControlsX11Test)
#include "test_recording_controls_x11.moc"

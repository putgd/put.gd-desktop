#include "record/Overlays.h"
#include "fixtures/Waits.h"
#include "fixtures/X11DesktopFixture.h"
#include "platform/x11/X11Reply.h"
#include <QApplication>
#include <QComboBox>
#include <QImage>
#include <QJsonArray>
#include <QPushButton>
#include <QSignalSpy>
#include <QTest>
#include <algorithm>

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
    void hiddenControlsLeaveEscapeAlone() {
        ControlBar bar(options(), RecordingConfig{});
        bar.show();
        QVERIFY(putgd::test::waitForWindowExposed(&bar));
        bar.hide();
        X11DesktopFixture other;
        QSignalSpy cancelled(&bar, &ControlBar::cancelRequested);
        escape(other);
        PUTGD_COMPARE_STEADY(cancelled.size(), 0, 150);
    }
    // The key also arrives as an ordinary event when the controls do have the keyboard: one press, one answer.
    void focusedControlsAnswerOnce() {
        ControlBar bar(options(), RecordingConfig{});
        bar.show();
        QVERIFY(putgd::test::waitForWindowExposed(&bar));
        X11DesktopFixture other;
        xcb_set_input_focus(other.connection, XCB_INPUT_FOCUS_POINTER_ROOT, xcb_window_t(bar.winId()), XCB_CURRENT_TIME);
        QCOMPARE(other.inputFocus(), xcb_window_t(bar.winId()));
        putgd::test::settle(100);
        QSignalSpy cancelled(&bar, &ControlBar::cancelRequested);
        escape(other);
        PUTGD_TRY_COMPARE(cancelled.size(), 1);
        PUTGD_COMPARE_STEADY(cancelled.size(), 1, 150);
    }
    // #4497: for a screenshot the frame, the dimming and the controls are drawn empty. They stay open where they are.
    void aScreenshotFindsTheFrameAndControlsEmpty() {
        ControlBar bar(options(), RecordingConfig{});
        BoundsOverlay bounds;
        const QRect area(300, 300, 400, 300);
        bounds.showBounds(area, true);
        bar.show();
        QVERIFY(putgd::test::waitForWindowExposed(&bar));
        auto windows = bounds.windows();
        QVERIFY(!windows.isEmpty());
        windows.append(&bar);
        // Drawn over `before`, as over the picture a buffer still holds on Wayland.
        const auto drawnOver = [](QWidget* window, const QColor& before) {
            QImage image(window->size(), QImage::Format_ARGB32_Premultiplied);
            image.fill(before);
            window->render(&image, {}, {}, QWidget::DrawChildren);
            QImage empty(image.size(), image.format());
            empty.fill(Qt::transparent);
            return image != empty;
        };
        const auto drawn = [&](QWidget* window) { return drawnOver(window, Qt::transparent); };
        const auto allDrawn = [&] { return std::all_of(windows.begin(), windows.end(), drawn); };
        const auto noneDrawn = [&] { return std::none_of(windows.begin(), windows.end(), [&](QWidget* window) { return drawnOver(window, Qt::red); }); };
        PUTGD_TRY_VERIFY(allDrawn());
        EmptyDrawing emptyDrawing;
        int shown = 0;
        emptyDrawing.start(windows, [&] { ++shown; });
        QVERIFY(noneDrawn());
        QCOMPARE(shown, 0);
        PUTGD_TRY_COMPARE(shown, 1);
        QVERIFY(emptyDrawing.active() && noneDrawn());
        for (auto* window : std::as_const(windows)) QVERIFY(window->isVisible());
        emptyDrawing.stop();
        QVERIFY(allDrawn());
        // The bar no longer among them: it comes back while the others stay empty.
        emptyDrawing.start(windows, [] {});
        emptyDrawing.start(bounds.windows(), [] {});
        QVERIFY(drawn(&bar));
        emptyDrawing.stop();
        // put.gd ended in the middle: they come back without being asked for.
        emptyDrawing.start(windows, [] {});
        QVERIFY(noneDrawn());
        PUTGD_TRY_VERIFY(!emptyDrawing.active());
        QVERIFY(allDrawn());
        // Nothing open, nothing to wait for.
        bounds.hideAll();
        bar.hide();
        emptyDrawing.start({&bar}, [&] { ++shown; });
        QCOMPARE(shown, 2);
        QVERIFY(!emptyDrawing.active());
    }
    void escapeInTheFormatListOnlyClosesIt() {
        ControlBar bar(options(), RecordingConfig{});
        bar.show();
        QVERIFY(putgd::test::waitForWindowExposed(&bar));
        X11DesktopFixture other;
        QSignalSpy cancelled(&bar, &ControlBar::cancelRequested);
        bar.findChild<QComboBox*>("format")->showPopup();
        PUTGD_TRY_VERIFY(QApplication::activePopupWidget());
        putgd::test::settle(100);
        escape(other);
        PUTGD_TRY_VERIFY(!QApplication::activePopupWidget());
        PUTGD_COMPARE_STEADY(cancelled.size(), 0, 150);
        escape(other);
        PUTGD_TRY_COMPARE(cancelled.size(), 1);
    }
    void theSelectionTakesTheMouseOverADesktopPanel_data() {
        QTest::addColumn<QString>("how");
        QTest::newRow("a drag selects") << "drag";
        QTest::newRow("a right click cancels") << "right click";
        QTest::newRow("Esc cancels") << "Esc";
    }
    // GNOME keeps its top bar and its dock above the selection, as this other window is.
    void theSelectionTakesTheMouseOverADesktopPanel() {
        QFETCH(QString, how);
        X11DesktopFixture panel;
        auto* c = panel.connection;
        const auto root = xcb_setup_roots_iterator(xcb_get_setup(c)).data->root;
        const auto send = [&](uint8_t type, uint8_t detail, int16_t x, int16_t y) {
            xcb_test_fake_input(c, type, detail, 0, root, x, y, 0);
            xcb_flush(c);
            putgd::test::settle(50);
        };
        QRect chosen;
        SelectionOverlay selection;
        connect(&selection, &SelectionOverlay::selected, this, [&](const QRect& area) { chosen = area; });
        QSignalSpy cancelled(&selection, &SelectionOverlay::cancelled);
        selection.start();
        putgd::test::settle(100);
        const uint32_t above = XCB_STACK_MODE_ABOVE;
        xcb_configure_window(c, panel.window, XCB_CONFIG_WINDOW_STACK_MODE, &above);
        send(XCB_MOTION_NOTIFY, 0, 40, 40);
        auto pointer = x11::reply(xcb_query_pointer_reply(c, xcb_query_pointer(c, root), nullptr));
        QVERIFY(pointer);
        QCOMPARE(pointer->child, panel.window);
        if (how == "Esc") {
            escape(panel);
        } else if (how == "right click") {
            send(XCB_BUTTON_PRESS, 3, 0, 0);
            send(XCB_BUTTON_RELEASE, 3, 0, 0);
        } else {
            send(XCB_BUTTON_PRESS, 1, 0, 0);
            send(XCB_MOTION_NOTIFY, 0, 100, 80);
            send(XCB_MOTION_NOTIFY, 0, 140, 120);
            send(XCB_BUTTON_RELEASE, 1, 0, 0);
        }
        PUTGD_TRY_COMPARE(chosen, how == "drag" ? QRect(40, 40, 100, 80) : QRect());
        PUTGD_TRY_COMPARE(cancelled.size(), how == "drag" ? 0 : 1);
        // Other programs can have the mouse and the keyboard again.
        PUTGD_TRY_VERIFY(X11GrabbingClient(true).grabbed);
    }
};
QTEST_MAIN(RecordingControlsX11Test)
#include "test_recording_controls_x11.moc"

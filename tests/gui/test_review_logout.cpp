// #4609: Plasma asks every window to close at a logout and waits two minutes for one that asks back.
#include "fixtures/Waits.h"
#include "record/ReviewWindow.h"
#include "ui/Fonts.h"
#include "ui/Ui.h"
#include <QApplication>
#include <QDBusConnection>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalSpy>
#include <QtTest>

using namespace putgd;
using namespace putgd::record;

namespace {
const auto logoutService = QStringLiteral("org.kde.Shutdown");
// Plasma's side: its own connection to the test's bus.
struct Plasma {
    QDBusConnection bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, "plasma");
    ~Plasma() { bus.unregisterService(logoutService); QDBusConnection::disconnectFromBus("plasma"); }
};
ReviewWindow::Options options() {
    ReviewWindow::Options o;
    o.workingClip = QStringLiteral("/nonexistent/putgd-review-logout.mkv");
    o.durationUs = 12000000;
    o.canvas = QSize(1280, 720);
    o.formats = QStringList{"mp4"};
    o.codecs = QJsonObject{{"mp4", QJsonArray{"h264"}}};
    return o;
}
RecordingConfig config() { RecordingConfig c; c.format = "mp4"; c.codec = "h264"; c.fps = 30; return c; }
bool asks(const ReviewWindow& window) { return window.inspect()["discardConfirmation"].toObject()["open"].toBool(); }
}

class ReviewLogoutTest : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { Fonts::load(); Ui::install(*qApp); }
    void aLogoutClosesTheReviewWithoutAsking() {
        Plasma plasma;
        QVERIFY(plasma.bus.isConnected());
        ReviewWindow window(options(), config());
        QSignalSpy cancelled(&window, &ReviewWindow::cancelRequested);
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        QVERIFY(plasma.bus.registerService(logoutService));
        QVERIFY(window.close());
        QVERIFY(!window.isVisible());
        QVERIFY(!asks(window));
        // Nothing was discarded: that is what the recorder's side deletes the clip on.
        QCOMPARE(cancelled.size(), 0);
    }
    void aLogoutCalledOffBringsTheReviewBack() {
        Plasma plasma;
        ReviewWindow window(options(), config());
        QSignalSpy cancelled(&window, &ReviewWindow::cancelRequested);
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        QVERIFY(plasma.bus.registerService(logoutService));
        QVERIFY(window.close());
        QVERIFY(plasma.bus.unregisterService(logoutService));
        PUTGD_TRY_VERIFY(window.isVisible());
        // From here on the close button asks again.
        QVERIFY(!window.close());
        QVERIFY(window.isVisible());
        QVERIFY(asks(window));
        QCOMPARE(cancelled.size(), 0);
    }
    // #4640: the question blocks the review, so Plasma's request to close reaches only the question.
    void aLogoutClosesTheReviewWithItsQuestionOpen() {
        Plasma plasma;
        ReviewWindow window(options(), config());
        QSignalSpy cancelled(&window, &ReviewWindow::cancelRequested);
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        QVERIFY(!window.close());
        auto* question = window.findChild<QMessageBox*>();
        QVERIFY(question);
        QVERIFY(plasma.bus.registerService(logoutService));
        QVERIFY(question->close());
        PUTGD_TRY_VERIFY(!window.isVisible());
        QCOMPARE(cancelled.size(), 0);
        QVERIFY(plasma.bus.unregisterService(logoutService));
        PUTGD_TRY_VERIFY(window.isVisible());
        QVERIFY(!asks(window));
    }
    void aLogoutCalledOffAsTheQuestionClosesLeavesTheReviewOpen() {
        Plasma plasma;
        ReviewWindow window(options(), config());
        QSignalSpy cancelled(&window, &ReviewWindow::cancelRequested);
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        QVERIFY(!window.close());
        auto* question = window.findChild<QMessageBox*>();
        QVERIFY(question);
        QVERIFY(plasma.bus.registerService(logoutService));
        QVERIFY(question->close());
        QVERIFY(plasma.bus.unregisterService(logoutService));
        PUTGD_VERIFY_STEADY(window.isVisible() && !asks(window), 1500);
        QCOMPARE(cancelled.size(), 0);
    }
    void discardPressedDuringALogoutStillDiscards() {
        Plasma plasma;
        ReviewWindow window(options(), config());
        QSignalSpy cancelled(&window, &ReviewWindow::cancelRequested);
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        QVERIFY(!window.close());
        auto* discard = window.findChild<QPushButton*>("confirmDiscard");
        QVERIFY(discard);
        QVERIFY(plasma.bus.registerService(logoutService));
        discard->click();
        QCOMPARE(cancelled.size(), 1);
    }
    void keepReviewingWithoutALogoutLeavesTheReviewOpen() {
        ReviewWindow window(options(), config());
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        QVERIFY(!window.close());
        auto* question = window.findChild<QMessageBox*>();
        QVERIFY(question);
        QVERIFY(question->close());
        PUTGD_VERIFY_STEADY(window.isVisible(), 300);
    }
    void aSecondLogoutKeepsTheReviewClosed() {
        Plasma plasma;
        ReviewWindow window(options(), config());
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        QVERIFY(plasma.bus.registerService(logoutService));
        QVERIFY(window.close());
        // Called off and asked for again at once: nobody asks the closed review a second time.
        QVERIFY(plasma.bus.unregisterService(logoutService));
        QVERIFY(plasma.bus.registerService(logoutService));
        PUTGD_VERIFY_STEADY(!window.isVisible(), 2500);
        QVERIFY(plasma.bus.unregisterService(logoutService));
        PUTGD_TRY_VERIFY(window.isVisible());
    }
    void aLogoutCalledOffDuringASaveBringsTheReviewBack() {
        Plasma plasma;
        ReviewWindow window(options(), config());
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        window.setExporting(true, "Saving");
        QVERIFY(plasma.bus.registerService(logoutService));
        QVERIFY(window.close());
        QVERIFY(plasma.bus.unregisterService(logoutService));
        PUTGD_TRY_VERIFY(window.isVisible());
    }
};

QTEST_MAIN(ReviewLogoutTest)
#include "test_review_logout.moc"

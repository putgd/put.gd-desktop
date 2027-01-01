#include "fixtures/GopClip.h"
#include "record/ReviewPanel.h"
#include "ui/Ui.h"
#include "ui/FileDialog.h"
#include "record/Filmstrip.h"
#include "record/FilmstripTimeline.h"
#include "record/Overlays.h"
#include "record/ReviewWindow.h"
#include "record/ScrollBar.h"
#include "ui/Fonts.h"
#include "ui/Theme.h"
#include "fixtures/Waits.h"
#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QFileDialog>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPushButton>
#include <QShortcut>
#include <QTemporaryDir>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QToolButton>
#include <optional>

using namespace putgd;
using namespace putgd::record;

namespace {
constexpr qint64 duration = 12000000;
ReviewWindow::Options options() {
    ReviewWindow::Options o;
    o.workingClip = QStringLiteral("/nonexistent/putgd-review-test.mkv");
    o.durationUs = duration;
    o.destination = "Project archive";
    o.sharingMode = "share";
    o.links = true;
    o.uploadSummary = "Upload to Project archive · Shared link";
    o.canvas = QSize(1280, 720);
    o.formats = QStringList{"mp4", "webm", "gif"};
    o.codecs = QJsonObject{{"mp4", QJsonArray{"h264", "h265"}}, {"webm", QJsonArray{"vp9"}}};
    return o;
}
RecordingConfig config() { RecordingConfig c; c.format = "mp4"; c.codec = "h264"; c.fps = 30; return c; }
RecordingMask mask(const QString& id, const QString& kind, qint64 start, qint64 end) {
    RecordingMask m;
    m.id = id;
    m.kind = kind;
    m.rect = QRect(100, 80, 320, 120);
    m.start = start;
    m.end = end;
    return m;
}
RecordingEdit twoMasks(quint64 revision = 3) {
    RecordingEdit e;
    e.revision = revision;
    e.masks = {mask("m-blur", "blur", 1000000, 6000000), mask("m-solid", "solid", 4000000, 10000000)};
    return e;
}
// The last proposal's single command.
QJsonObject proposed(const QSignalSpy& spy) { return spy.last().at(1).toJsonArray().first().toObject(); }
void ctrlEnter(ReviewWindow& window) {
    for (auto* shortcut : window.findChildren<QShortcut*>())
        if (shortcut->key() == QKeySequence(Qt::CTRL | Qt::Key_Return)) { emit shortcut->activated(); return; }
    QFAIL("no Ctrl+Enter shortcut");
}
// A left release delivered at once (no event-loop turn), inside the button or at `at`.
void releaseNow(QWidget* button, std::optional<QPoint> at = std::nullopt) {
    const QPointF p = at ? QPointF(*at) : button->rect().center();
    QMouseEvent release(QEvent::MouseButtonRelease, p, button->mapToGlobal(p), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(button, &release);
}
// A right press and release on the button while the left button is held (U4).
void rightClickWhileHeld(QWidget* button) {
    const QPointF at = button->rect().center();
    QMouseEvent press(QEvent::MouseButtonPress, at, button->mapToGlobal(at), Qt::RightButton, Qt::LeftButton | Qt::RightButton, Qt::NoModifier);
    QApplication::sendEvent(button, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, at, button->mapToGlobal(at), Qt::RightButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(button, &release);
}
void doubleClickTail(QWidget* button) {
    const QPointF at = button->rect().center();
    QMouseEvent second(QEvent::MouseButtonDblClick, at, button->mapToGlobal(at), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(button, &second);
    // Whatever the first release queued runs before the second release.
    QCoreApplication::processEvents();
    releaseNow(button);
}
QJsonObject answer(quint64 proposal, const QString& refusedCode = {}) {
    QJsonObject a{{"proposal", double(proposal)}};
    if (!refusedCode.isEmpty()) a["refused"] = QJsonObject{{"code", refusedCode}, {"message", "You can add at most 64 covers"}, {"revision", 2}};
    return a;
}
}

class ReviewWindowTest : public QObject {
    Q_OBJECT
    QFont baselineFont_;
    Theme::Scheme baselineScheme_;
    static FilmstripTimeline* timeline(ReviewWindow& w) { return w.findChild<FilmstripTimeline*>("timeline"); }
private slots:
    void initTestCase() {
        // A case must never restore Qt's pre-install font after the app style's lazy
        // install: later data rows would then measure smaller text.
        Fonts::load();
        Ui::install(*qApp);
        baselineFont_ = QApplication::font();
        baselineScheme_ = Theme::scheme();
    }
    void init() {
        QApplication::setFont(baselineFont_);
        Theme::setScheme(baselineScheme_);
        Ui::WindowHeader::setCustomFrameOverride(1);
    }
    void cleanup() {
        QApplication::setFont(baselineFont_);
        Theme::setScheme(baselineScheme_);
        Ui::WindowHeader::setCustomFrameOverride(1);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
    void cleanupTestCase() { Ui::WindowHeader::setCustomFrameOverride(0); }

    // Discarding a recording is irreversible: it happens only after the explicit
    // confirmation, never from the first click, Escape or the window's close button.
    void discardAsksBeforeTheRecordingGoes() {
        ReviewWindow window(options(), config());
        QSignalSpy cancelled(&window, &ReviewWindow::cancelRequested);
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        auto* discard = window.findChild<QPushButton*>("discard");
        QVERIFY(discard);
        discard->click();
        QMessageBox* box = nullptr;
        PUTGD_TRY_VERIFY((box = window.findChild<QMessageBox*>("confirmAction")) && box->isVisible());
        QCOMPARE(cancelled.size(), 0);
        QTest::keyClick(box, Qt::Key_Escape);
        PUTGD_TRY_VERIFY(!window.inspect()["discardConfirmation"].toObject()["open"].toBool());
        QCOMPARE(cancelled.size(), 0);
        QVERIFY(window.isVisible());
        window.close();
        QVERIFY(window.isVisible());
        QVERIFY(window.drive({{"action", "keepReviewing"}}).code.isEmpty());
        QCOMPARE(cancelled.size(), 0);
        QCOMPARE(window.drive({{"action", "confirmDiscard"}}).code, QString("recording_state"));
        QVERIFY(window.drive({{"action", "discard"}}).state["discardConfirmation"].toObject()["open"].toBool());
        QVERIFY(window.drive({{"action", "confirmDiscard"}}).code.isEmpty());
        QCOMPARE(cancelled.size(), 1);
    }
    // Upload must wait for the resident to accept the pending change.
    void uploadWaitsForTheChangeToBeAccepted() {
        ReviewWindow window(options(), config());
        QSignalSpy proposals(&window, &ReviewWindow::editProposed), uploads(&window, &ReviewWindow::uploadRequested);
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        RecordingEdit edit;
        edit.revision = 2;
        window.setEdit(edit);
        window.drive({{"action", "selectRange"}, {"start", 4000000}, {"end", 6000000}});
        QVERIFY(window.drive({{"action", "cut"}}).state["proposals"].toArray() == QJsonArray{1});
        QCOMPARE(proposals.last().at(2).toULongLong(), 1ull);
        ctrlEnter(window);
        QCOMPARE(uploads.size(), 0);
        QVERIFY(window.inspect()["uploadWaiting"].toBool());
        window.setEdit(edit, answer(1, "invalid_request"));
        QCOMPARE(uploads.size(), 0);
        QVERIFY(window.isVisible());
        auto state = window.inspect();
        QCOMPARE(state["lastRefusal"].toObject()["proposal"].toDouble(), 1.0);
        QCOMPARE(state["lastRefusal"].toObject()["code"].toString(), QString("invalid_request"));
        QVERIFY(!state["uploadWaiting"].toBool());
        // Accepted: the upload goes ahead at the revision that holds the change.
        window.drive({{"action", "selectRange"}, {"start", 4000000}, {"end", 6000000}});
        window.drive({{"action", "cut"}});
        ctrlEnter(window);
        auto cut = edit;
        cut.revision = 3;
        cut.cuts = {RecordingCut{"c1", 4000000, 6000000}};
        window.setEdit(cut, answer(2));
        QCOMPARE(uploads.size(), 1);
        QCOMPARE(uploads[0][0].toULongLong(), 3ull);
    }
    // E3 (safety): a plain Enter with the timeline, the viewer or the panel
    // focused never uploads, whatever is selected.
    void plainEnterNeverUploads() {
        ReviewWindow window(options(), config());
        QSignalSpy uploads(&window, &ReviewWindow::uploadRequested);
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        window.activateWindow();
        RecordingEdit edit = twoMasks(2);
        edit.cuts = {RecordingCut{"c1", 11000000, 11500000}};
        window.setEdit(edit);
        auto* panel = window.findChild<ReviewPanel*>();
        const QList<QJsonObject> selections{{{"action", "clearSelection"}}, {{"action", "selectMask"}, {"maskId", "m-blur"}}, {{"action", "selectRange"}, {"start", 1000000}, {"end", 2000000}}};
        for (const auto& select : selections) {
            window.drive(select);
            for (QWidget* focus : {static_cast<QWidget*>(timeline(window)), static_cast<QWidget*>(window.findChild<FrameView*>("frame"))}) {
                focus->setFocus();
                QTest::keyClick(focus, Qt::Key_Return);
                QTest::keyClick(focus, Qt::Key_Enter);
            }
            // A row of Edits: Enter selects it (the panel then rebuilds).
            auto* row = panel->rowFor("cover", "m-solid");
            QVERIFY(row);
            row->setFocus();
            QTest::keyClick(row, Qt::Key_Return);
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        }
        QCOMPARE(uploads.size(), 0);
        QVERIFY(window.isVisible());
    }
    void changingTheOutputCancelsAWaitingUpload_data() {
        QTest::addColumn<QString>("trigger");
        for (const char* row : {"agent edit", "format change", "audio change"})
            QTest::newRow(row) << QString::fromLatin1(row);
    }
    void changingTheOutputCancelsAWaitingUpload() {
        QFETCH(QString, trigger);
        // System audio was recorded, so the audio row changes what would export.
        auto o = options();
        o.audioRecorded = o.systemRecorded = true;
        auto c = config();
        c.audio.system = true;
        ReviewWindow window(o, c);
        QSignalSpy uploads(&window, &ReviewWindow::uploadRequested), saves(&window, &ReviewWindow::saveCopyRequested), retries(&window, &ReviewWindow::retryExportRequested), configs(&window, &ReviewWindow::configChanged);
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        RecordingEdit edit;
        edit.revision = 2;
        edit.canUndo = edit.canRedo = true;
        window.setEdit(edit);
        window.drive({{"action", "resetTrim"}});
        ctrlEnter(window);
        QVERIFY(window.inspect()["uploadWaiting"].toBool());
        if (trigger == "agent edit") { auto other = edit; other.revision = 3; window.setEdit(other); }
        else if (trigger == "format change") { for (auto* action : window.findChild<QMenu*>("formatMenu")->actions()) if (action->data().toStringList().value(0) == "webm") action->trigger(); }
        else if (trigger == "audio change") {
            QVERIFY(window.inspect()["audioEffective"].toBool());
            window.findChild<QAction*>("includeAudio")->toggle();
            QCOMPARE(configs.size(), 1);
            QVERIFY(!configs.last().at(0).value<RecordingConfig>().audio.system);
        }
        else QFAIL("unknown trigger");
        auto accepted = edit;
        accepted.revision = 3;
        window.setEdit(accepted, answer(1));
        QCOMPARE(uploads.size(), 0);
        QCOMPARE(saves.size(), 0);
        QCOMPARE(retries.size(), 0);
    }
    // U44 on a real clip: the decoded frame's own time decides, so the cover set
    // to the playhead covers the frame on screen.
    void aCoverSetToThePlayheadCoversTheFrameOnScreen() {
        QTemporaryDir dir;
        const QString clip = dir.filePath("gops.mkv");
        QVERIFY(test::gopclip::write(clip, 1, 320, 180));
        auto o = options();
        o.workingClip = clip;
        o.durationUs = 1000000;
        o.canvas = QSize(320, 180);
        ReviewWindow window(o, config());
        QSignalSpy proposals(&window, &ReviewWindow::editProposed);
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        RecordingEdit edit;
        edit.revision = 2;
        edit.masks = {mask("m1", "solid", 0, 1000000)};
        edit.masks[0].rect = QRect(10, 10, 100, 60);
        window.setEdit(edit);
        window.drive({{"action", "selectMask"}, {"maskId", "m1"}});
        window.drive({{"action", "seek"}, {"time", 40000}});
        PUTGD_TRY_VERIFY(!window.inspect()["preview"].toObject()["shownUs"].isNull());
        const double shown = window.inspect()["preview"].toObject()["shownUs"].toDouble();
        QVERIFY2(shown >= 40000, qPrintable(QString::number(shown)));
        QVERIFY(window.drive({{"action", "setCoverEdgeToPlayhead"}, {"edge", "end"}}).code.isEmpty());
        const double end = proposed(proposals)["mask"].toObject()["end"].toDouble();
        QVERIFY2(end > shown, qPrintable(QStringLiteral("cover ends at %1, the frame shown is at %2").arg(end).arg(shown)));
    }
    // U18: a held Enter (auto-repeat) never reaches Upload; Ctrl+Enter does not repeat.
    void aHeldEnterNeverUploads() {
        ReviewWindow window(options(), config());
        QSignalSpy proposals(&window, &ReviewWindow::editProposed), uploads(&window, &ReviewWindow::uploadRequested);
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        RecordingEdit edit;
        edit.revision = 2;
        edit.cuts = {RecordingCut{"c1", 1000000, 2000000}};
        window.setEdit(edit);
        int found = 0;
        for (auto* shortcut : window.findChildren<QShortcut*>())
            if (shortcut->key() == QKeySequence(Qt::CTRL | Qt::Key_Return) || shortcut->key() == QKeySequence(Qt::CTRL | Qt::Key_Enter)) { ++found; QVERIFY(!shortcut->autoRepeat()); }
        QCOMPARE(found, 2);
        timeline(window)->setFocus();
        const auto repeat = [&] { QKeyEvent held(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier, QString(), true); QApplication::sendEvent(&window, &held); };
        window.drive({{"action", "selectCut"}, {"cutId", "c1"}});
        repeat();
        QCOMPARE(proposals.size(), 0);
        window.drive({{"action", "clearSelection"}});
        repeat();
        QCOMPARE(uploads.size(), 0);
        QVERIFY(window.isVisible());
    }
    // P9 (real bug): a Shows from time typed but not committed is committed
    // before Upload acts; the upload waits for that edit and sends its answer.
    void typedTimesAreCommittedBeforeUpload() {
        ReviewWindow window(options(), config());
        QSignalSpy proposals(&window, &ReviewWindow::editProposed), uploads(&window, &ReviewWindow::uploadRequested);
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        window.activateWindow();
        RecordingEdit edit;
        edit.revision = 2;
        edit.masks = {mask("m1", "solid", 6000000, 8000000)};
        window.setEdit(edit);
        window.drive({{"action", "selectMask"}, {"maskId", "m1"}});
        auto* field = window.findChild<QLineEdit*>("reviewPanelShowsFromTime");
        QVERIFY(field);
        field->setFocus();
        field->selectAll();
        QTest::keyClicks(field, "0:05.0");
        QCOMPARE(proposals.size(), 0);
        QTest::mouseClick(window.findChild<QPushButton*>("upload"), Qt::LeftButton);
        QCOMPARE(proposals.size(), 1);
        QCOMPARE(proposed(proposals)["mask"].toObject()["start"].toDouble(), 5000000.0);
        QCOMPARE(uploads.size(), 0);  // waits for the edit's answer
        auto typed = edit;
        typed.revision = 3;
        typed.masks[0].start = 5000000;
        window.setEdit(typed, answer(1));
        QCOMPARE(uploads.size(), 1);
        QCOMPARE(uploads[0][0].toULongLong(), 3ull);
    }
    // W5 (real bug): Save a copy after a typed change waits for its answer;
    // refused, no copy is saved (never the earlier edit); accepted, the copy
    // is saved at the new revision.
    void saveACopyWaitsForTypedChanges() {
        qputenv("PUTGD_FILE_DIALOG", "fallback");
        const auto restore = qScopeGuard([] { qunsetenv("PUTGD_FILE_DIALOG"); });
        QTemporaryDir dir;
        ReviewWindow window(options(), config());
        QSignalSpy proposals(&window, &ReviewWindow::editProposed), saves(&window, &ReviewWindow::saveCopyRequested);
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        window.activateWindow();
        RecordingEdit edit;
        edit.revision = 2;
        edit.masks = {mask("m1", "solid", 6000000, 8000000)};
        window.setEdit(edit);
        window.drive({{"action", "selectMask"}, {"maskId", "m1"}});
        auto* field = window.findChild<QLineEdit*>("reviewPanelShowsFromTime");
        const auto chooseFile = [&](const QString& name) {
            QFileDialog* chooser = nullptr;
            PUTGD_TRY_VERIFY((chooser = window.findChild<FileDialog*>()->fallbackDialog()) && chooser->isVisible());
            chooser->selectFile(dir.filePath(name));
            QMetaObject::invokeMethod(chooser, "accept");
        };
        for (const bool refused : {true, false}) {
            field->setFocus();
            field->selectAll();
            QTest::keyClicks(field, refused ? "0:05.0" : "0:04.0");
            const auto before = proposals.size();
            QVERIFY(window.drive({{"action", "saveCopyDialog"}}).code.isEmpty());
            QCOMPARE(proposals.size(), before + 1);
            chooseFile(refused ? "refused" : "accepted");
            QCOMPARE(saves.size(), 0);  // waits for the typed change's answer
            const auto seq = proposals.last().at(2).toULongLong();
            if (refused) {
                // Sol r2 R2: while the chosen copy waits, Save a copy can't open again.
                QCOMPARE(window.drive({{"action", "saveCopyDialog"}}).code, QString("recording_state"));
                window.setEdit(edit, answer(seq, "invalid_request"));
                QCOMPARE(saves.size(), 0);
            } else {
                auto typed = edit;
                typed.revision = 3;
                typed.masks[0].start = 4000000;
                window.setEdit(typed, answer(seq));
                QCOMPARE(saves.size(), 1);
                QCOMPARE(saves[0][1].toULongLong(), 3ull);
                edit = typed;
            }
        }
        // The acceptance run (Plasma, recording_cut_empty): a typed cut Ends
        // is committed by the press on Save, and its refusal comes back before
        // the release clicks Save. No dialog opens and no copy is saved.
        edit.revision = 4;
        edit.cuts = {RecordingCut{"c1", 3000000, 4000000}};
        window.setEdit(edit);
        window.drive({{"action", "selectCut"}, {"cutId", "c1"}});
        auto* ends = window.findChild<QLineEdit*>("reviewPanelCutEndsTime");
        QVERIFY(ends);
        ends->setFocus();
        ends->selectAll();
        QTest::keyClicks(ends, "0:32.0");
        auto* save = window.findChild<QPushButton*>("saveCopy");
        const auto before = proposals.size();
        QTest::mousePress(save, Qt::LeftButton);
        QCOMPARE(proposals.size(), before + 1);
        window.setEdit(edit, answer(proposals.last().at(2).toULongLong(), "recording_cut_empty"));
        rightClickWhileHeld(save);  // U4
        releaseNow(save);
        QVERIFY(!window.inspect()["fileDialog"].toObject()["open"].toBool());
        // U1: a double-click's second press and release open nothing either.
        doubleClickTail(save);
        QVERIFY(!window.inspect()["fileDialog"].toObject()["open"].toBool());
        QCOMPARE(saves.size(), 1);
    }
    // While recording, Stop keeps the clip and Discard only asks.
    void stoppingKeepsTheClipAndDiscardStillAsks() {
        ControlBar::Options o;
        o.targetLabel = "Region"; o.formats = {"mp4"}; o.codecs = {{"mp4", QJsonArray{"h264"}}};
        ControlBar bar(o, config());
        bar.setState("recording"); bar.show();
        auto* stop = bar.findChild<QPushButton*>("stop");
        auto* discard = bar.findChild<QPushButton*>("cancel");
        QVERIFY(stop && discard);
        QSignalSpy stopped(&bar, &ControlBar::stopRequested), cancelled(&bar, &ControlBar::cancelRequested);
        stop->click(); QCOMPARE(stopped.size(), 1); QCOMPARE(cancelled.size(), 0);
        discard->click(); QVERIFY(bar.confirming()); QCOMPARE(cancelled.size(), 0);
        bar.findChild<QPushButton*>("keepRecording")->click(); QVERIFY(!bar.confirming()); QCOMPARE(cancelled.size(), 0);
    }
    void imageHostSendsVideoToItsLinkedDestination() {
        auto o = options();
        o.destination = "Pics";
        o.uploadSummary = "Upload to Pics · Shared link";
        o.upload = QJsonObject{{"profileId", "pics"}, {"label", "Pics"}, {"fileRules", QJsonObject{{"acceptedTypes", QJsonArray{"png", "gif", "webp"}}}}, {"otherUploads", "r2"},
            {"alternatives", QJsonArray{QJsonObject{{"profileId", "r2"}, {"label", "R2"}, {"fileRules", QJsonObject{}}, {"summary", "Upload to R2 · Shared link"}, {"sharingMode", "share"}, {"links", true}}}}};
        ReviewWindow window(o, config());
        QSignalSpy uploads(&window, &ReviewWindow::uploadRequested);
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        RecordingEdit edit;
        edit.revision = 1;
        window.setEdit(edit);
        auto state = window.inspect()["upload"].toObject();
        QCOMPARE(state["profileId"].toString(), QString("r2"));
        QVERIFY(state["followed"].toBool());
        QVERIFY(!state["chosen"].toBool());
        QVERIFY(state["warning"].isNull());
        QVERIFY(!state["blocked"].toBool());
        QVERIFY(!state["switcherShown"].toBool());
        auto* menu = window.findChild<QToolButton*>("uploadDestinationMenu");
        QVERIFY(menu && menu->isVisible());
        // A GIF is the image host's own.
        for (auto* action : window.findChild<QMenu*>("formatMenu")->actions()) if (action->data().toStringList().value(0) == "gif") action->trigger();
        state = window.inspect()["upload"].toObject();
        QCOMPARE(state["profileId"].toString(), QString("pics"));
        QVERIFY(!state["followed"].toBool());
        // Back to MP4: Upload sends no destination of its own, and the resident sends it where the link says.
        for (auto* action : window.findChild<QMenu*>("formatMenu")->actions()) if (action->data().toStringList().value(0) == "mp4") action->trigger();
        QVERIFY(window.findChild<QPushButton*>("upload")->isEnabled());
        window.findChild<QPushButton*>("upload")->click();
        QCOMPARE(uploads.size(), 1);
        QVERIFY(uploads[0][2].toString().isEmpty());
    }
    // #4297: encrypted over the inline limit, a clip goes out as a page with a data file beside it. Where the
    // destination's links can't serve the two, the reopened review says so, keeps Upload to it off and offers the
    // destinations that can; turning Encrypt off uploads the clip as it is.
    void encryptedClipItsDestinationCantServeOffersAnother() {
        constexpr double mib = 1024 * 1024;
        auto o = options();
        o.destination = "Expiring";
        o.uploadSummary = "Upload to Expiring · Shared link";
        o.encrypt = QJsonObject{{"available", true}, {"on", true}};
        o.workingBytes = qint64(10 * mib);
        const auto other = [](const QString& id, const QString& label, bool split) {
            return QJsonObject{{"profileId", id}, {"label", label}, {"fileRules", QJsonObject{{"encryptSplit", split}}}, {"summary", "Upload to " + label + " · Shared link"}, {"sharingMode", "share"}, {"links", true}, {"encrypt", true}};
        };
        o.upload = QJsonObject{{"profileId", "expiring"}, {"label", "Expiring"}, {"fileRules", QJsonObject{{"encryptSplit", false}}},
            {"encryptedForms", QJsonObject{{"inlineFrame", 1000}, {"splitFrame", 1000}, {"inlineLimit", 64 * mib}}},
            {"alternatives", QJsonArray{other("alsoexpiring", "Also expiring", false), other("public", "Public", true)}}};
        ReviewWindow window(o, config());
        QSignalSpy uploads(&window, &ReviewWindow::uploadRequested);
        window.show();
        QVERIFY(putgd::test::waitForWindowExposed(&window));
        RecordingEdit edit;
        edit.revision = 1;
        window.setEdit(edit);
        auto state = window.inspect()["upload"].toObject();
        QVERIFY(state["warning"].isNull());
        QVERIFY(state["uploadEnabled"].toBool());
        window.reopen("Refused by the resident", false, QJsonObject{{"bytes", 70 * mib}, {"revision", 1}, {"config", config().toJson()}, {"encrypt", true}}, "encrypt_split_unavailable");
        state = window.inspect()["upload"].toObject();
        QCOMPARE(state["code"].toString(), QString("encrypt_split_unavailable"));
        QVERIFY(state["blocked"].toBool());
        QVERIFY(!state["uploadEnabled"].toBool());
        QVERIFY(state["switcherShown"].toBool());
        auto* choice = window.findChild<QComboBox*>("uploadDestinationChoice");
        QVERIFY(choice);
        QCOMPARE(choice->findData("alsoexpiring"), -1);
        QVERIFY(choice->findData("public") >= 0);
        // Encrypt off: the clip itself goes out, which the destination takes.
        auto* encrypt = window.findChild<QPushButton*>("reviewEncrypt");
        QVERIFY(encrypt);
        encrypt->setChecked(false);
        state = window.inspect()["upload"].toObject();
        QVERIFY(state["warning"].isNull());
        QVERIFY(state["uploadEnabled"].toBool());
        encrypt->setChecked(true);
        QVERIFY(!window.inspect()["upload"].toObject()["uploadEnabled"].toBool());
        // The other destination takes it.
        choice->setCurrentIndex(choice->findData("public"));
        emit choice->activated(choice->currentIndex());
        state = window.inspect()["upload"].toObject();
        QCOMPARE(state["profileId"].toString(), QString("public"));
        QVERIFY(state["uploadEnabled"].toBool());
        window.findChild<QPushButton*>("upload")->click();
        QCOMPARE(uploads.size(), 1);
        QCOMPARE(uploads[0][2].toString(), QString("public"));
    }
    // #2937: the way to the pause sign moves the mouse, which has paused
    // auto-scroll before the click lands. The click does what the sign said.
    void clickOnThePauseSignStaysOff() {
        ScrollBar bar;
        bar.setPicture(true);
        bar.show();
        QVERIFY(putgd::test::waitForWindowExposed(&bar));
        auto* button = bar.findChild<QPushButton*>(QStringLiteral("autoScroll"));
        QVERIFY(button);
        const auto enter = [&] { QEnterEvent e(QPointF(5, 5), QPointF(5, 5), QPointF(5, 5)); QApplication::sendEvent(button, &e); };
        const auto leave = [&] { QEvent e(QEvent::Leave); QApplication::sendEvent(button, &e); };
        const auto pause = [&](const QString& by, bool onButton = false) {
            if (onButton) enter(); else leave();
            bar.setAutoScroll(true);
            bar.setState(QStringLiteral("autoScrolling"));
            QVERIFY(button->isChecked());
            bar.setAutoScroll(false);
            bar.setPaused(by);
        };
        QSignalSpy asked(&bar, &ScrollBar::autoScrollRequested);
        const auto click = [&] { asked.clear(); button->click(); return asked.size() == 1 && asked[0][0].toBool(); };
        const QString pointer = QStringLiteral("pointer");
        // On the button within the second: the sign stays, and so does what it does.
        pause(pointer);
        enter();
        QVERIFY(button->isChecked());
        QCOMPARE(click(), false);
        QVERIFY(!button->isChecked());
        QCOMPARE(click(), true);
    }
};

QTEST_MAIN(ReviewWindowTest)
#include "test_review_window_actions.moc"

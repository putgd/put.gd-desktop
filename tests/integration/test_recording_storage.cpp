#include "record/RecordSession.h"
#include "record/ClipExporter.h"
#include "record/Overlays.h"
#include "fixtures/Waits.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QJsonObject>
#include <QScopeGuard>
#include <QTest>
#include <QTimer>
#include <algorithm>
#include <cstdlib>
#include <poll.h>
#include <unistd.h>

namespace putgd::record {
// Only storage values and prepared target metadata are injected. The production
// start, QTimer poll, budget signal, EOS threads, preview decode and review run.
// A private Xvfb root is the real ximagesrc input; this is not desktop evidence.
class RecordingStorageContract : public QObject {
    Q_OBJECT
    QProcess display_;
    GstElement* pattern_ = nullptr;
    static constexpr qint64 MiB = 1LL << 20;
    static RecordingStorage healthy() { return {1536 * MiB, 1536 * MiB, 1234}; }
    static RecordingStorage low() { return {1180 * MiB, 1536 * MiB, 2345}; }
    // A pipe's write end reports POLLERR once its read end is really closed.
    static bool readerClosed(int writeEnd) { pollfd end{writeEnd, 0, 0}; return ::poll(&end, 1, 0) == 1 && (end.revents & POLLERR); }
    void setup(RecordSession& session, const QTemporaryDir& dir) {
        session.workingClip_ = dir.filePath("working.mkv");
        session.resolved_.rect = QRect(0, 0, 320, 240);
        session.resolved_.canvas = QSize(320, 240);
        session.config_.fps = 15;
        session.config_.format = "mp4";
        session.barHidden_ = true;
    }
    Error start(RecordSession& session) {
        Error result;
        session.begin([&](Error error, QJsonObject) { result = error; });
        return result;
    }
    static QJsonObject terminal(const QSignalSpy& events) {
        for (const auto& args : events) {
            const auto event = args[0].toJsonObject();
            if (event["event"] == "stopped" || event["event"] == "failed") return event;
        }
        return {};
    }
private slots:
    void initTestCase() {
        gst_init(nullptr, nullptr);
        // Xvfb's dynamically allocated /tmp/.X11-unix/X<n> socket is short;
        // this test never opens a putgd session socket or the user's display.
        display_.start("Xvfb", {"-displayfd", "1", "-screen", "0", "640x480x24", "-nolisten", "tcp", "-ac"});
        QVERIFY2(display_.waitForStarted(), qPrintable(display_.errorString()));
        QVERIFY(display_.waitForReadyRead(5000));
        const auto number = display_.readAllStandardOutput().trimmed();
        bool numeric = false; number.toUInt(&numeric); QVERIFY(numeric);
        qputenv("DISPLAY", ":" + number);
        GError* error = nullptr;
        pattern_ = gst_parse_launch("videotestsrc is-live=true pattern=snow ! video/x-raw,width=320,height=240,framerate=15/1 ! videoconvert ! ximagesink", &error);
        QVERIFY2(!error, error ? error->message : "");
        QVERIFY(pattern_);
        QVERIFY(gst_element_set_state(pattern_, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE);
    }
    void cleanupTestCase() {
        if (pattern_) { gst_element_set_state(pattern_, GST_STATE_NULL); gst_object_unref(pattern_); }
        display_.terminate();
        if (!display_.waitForFinished(3000)) { display_.kill(); display_.waitForFinished(); }
    }
    void pipelineFailureEndsTheShare() {
        QTemporaryDir dir; RecordSession session; setup(session, dir);
        auto& pipeline = session.pipeline_;
        pipeline.storageProbe_ = [] { return healthy(); };
        int share[2]; QCOMPARE(::pipe(share), 0); session.portalFd_ = share[0];
        auto keepWriteEnd = qScopeGuard([&] { ::close(share[1]); });
        QSignalSpy events(&session, &RecordSession::event);
        const auto started = start(session); QVERIFY2(!started, qPrintable(started.message));
        QVERIFY(!readerClosed(share[1]));
        GError* error = g_error_new_literal(GST_STREAM_ERROR, GST_STREAM_ERROR_FAILED, "synthetic media failure");
        gst_element_post_message(pipeline.pipeline_, gst_message_new_error(GST_OBJECT(pipeline.pipeline_), error, "synthetic"));
        g_error_free(error);
        PUTGD_TRY_VERIFY(!terminal(events).isEmpty());
        QVERIFY(!pipeline.running()); QCOMPARE(session.portalFd_, -1); QVERIFY(readerClosed(share[1]));
    }
    // #4568: put.gd crashed or was killed during a recording, or the desktop session closed and Qt ended the helper.
    // The clip stays, playable; only a cancel deletes it.
    void clipSurvivesItsHelper_data() {
        QTest::addColumn<bool>("cancelled");
        QTest::newRow("helper ends") << false;
        QTest::newRow("cancelled") << true;
    }
    void clipSurvivesItsHelper() {
        QFETCH(bool, cancelled);
        QTemporaryDir dir; QVERIFY(dir.isValid());
        const QString clip = dir.filePath("working.mkv");
        RecordingConfig config; QSize canvas;
        {
            RecordSession session; setup(session, dir);
            session.pipeline_.storageProbe_ = [] { return healthy(); };
            const auto started = start(session); QVERIFY2(!started, qPrintable(started.message));
            PUTGD_TRY_VERIFY_WITH_TIMEOUT(session.pipeline_.retainedUs() > 2500000, 15000);
            config = session.config_; canvas = session.resolved_.canvas;
            // As on Budgie, where the pictures come from a source the session owns: the capture has to end before that goes.
            session.imageCopy_ = std::make_unique<ImageCopySource>();
            session.pipeline_.options_.imageCopy = session.imageCopy_.get();
            if (cancelled) session.command("cancel", {}, [](Error, QJsonObject) {});
        }
        QCOMPARE(QFileInfo::exists(clip), !cancelled);
        if (cancelled) return;
        QImage frame;
        const auto error = previewFrame(clip, {}, config, 1000000, 64, canvas, frame);
        QVERIFY2(!error, qPrintable(error.message));
        QVERIFY(!frame.isNull());
    }
    // #4589: an encoder that gave back an empty picture ended the recording, and everything recorded until then was
    // deleted. Whatever fails in the middle, what can be played opens in review, with the failure beside it.
    void failureKeepsWhatWasRecorded_data() {
        QTest::addColumn<QString>("element");
        QTest::addColumn<bool>("closed");
        QTest::newRow("encoder") << QStringLiteral("venc") << true;
        QTest::newRow("source") << QStringLiteral("src") << true;
        QTest::newRow("stream size") << QStringLiteral("vconv") << true;
        QTest::newRow("window closed meanwhile") << QStringLiteral("vconv") << true;
        QTest::newRow("file") << QStringLiteral("sink") << false;
    }
    void failureKeepsWhatWasRecorded() {
        QFETCH(QString, element); QFETCH(bool, closed);
        QTemporaryDir dir; QVERIFY(dir.isValid());
        RecordSession session; setup(session, dir);
        auto& pipeline = session.pipeline_;
        pipeline.storageProbe_ = [] { return healthy(); };
        QSignalSpy events(&session, &RecordSession::event);
        const auto started = start(session); QVERIFY2(!started, qPrintable(started.message));
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(pipeline.retainedUs() > 3000000 && pipeline.fileBytes() > 0, 8000);
        const auto recorded = pipeline.retainedUs();
        GstElement* failing = gst_bin_get_by_name(GST_BIN(pipeline.pipeline_), qPrintable(element)); QVERIFY(failing);
        const auto release = qScopeGuard([&] { gst_object_unref(failing); });
        const QByteArray row = QTest::currentDataTag();
        if (row == "stream size") pipeline.streamSizeMismatch_.store(true);
        if (row == "window closed meanwhile") connect(&pipeline, &RecordingPipeline::finishing, &session, [&] { session.targetLost(); });
        if (element == "venc") {
            // As vah264enc does it: the picture is lost, the element reports an error and refuses all that follows.
            GstPad* pad = gst_element_get_static_pad(failing, "src");
            gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, +[](GstPad* at, GstPadProbeInfo* info, gpointer) {
                GstElement* encoder = GST_PAD_PARENT(at);
                gst_buffer_unref(GST_PAD_PROBE_INFO_BUFFER(info));
                GST_PAD_PROBE_INFO_DATA(info) = nullptr;
                GST_PAD_PROBE_INFO_FLOW_RETURN(info) = GST_FLOW_ERROR;
                GST_ELEMENT_ERROR(encoder, STREAM, ENCODE, ("Failed to push one frame."), (nullptr));
                return GST_PAD_PROBE_HANDLED;
            }, nullptr, nullptr);
            gst_object_unref(pad);
        } else GST_ELEMENT_ERROR(failing, STREAM, FAILED, ("synthetic failure"), (nullptr));
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(!terminal(events).isEmpty(), 5000);
        const auto stopped = terminal(events);
        QVERIFY2(stopped["event"] == "stopped", QJsonDocument(stopped).toJson());
        QCOMPARE(stopped["reason"].toString(), QString("error"));
        const auto cause = stopped["stopDetails"].toObject()["cause"].toObject();
        QCOMPARE(cause["details"].toObject()["element"].toString(), element);
        QCOMPARE(cause["details"].toObject()["reason"].toString(), QString(row == "stream size" ? "stream_size_mismatch" : ""));
        QVERIFY(!cause["message"].toString().isEmpty());
        QVERIFY(!pipeline.running());
        QVERIFY(session.phase_ == HelperPhase::Recorded); QVERIFY(session.review_); QVERIFY(session.review_->isVisible());
        // The whole clip plays, up to its end, and a file that could still be written to knows its length.
        const auto durationUs = qint64(stopped["durationUs"].toDouble());
        // The software encoder looks ahead: at 15 frames a second, more than a second is still inside it, and is lost when it
        // or the parser behind it fails.
        QVERIFY2(durationUs > recorded - (element == "venc" || element == "h264p" ? 2000000 : 200000), qPrintable(QStringLiteral("%1 of %2").arg(durationUs).arg(recorded)));
        qint64 written = 0; QSize size;
        QVERIFY(!probeClip(session.workingClip_, written, size));
        QCOMPARE(size, QSize(320, 240));
        if (closed) QVERIFY2(std::abs(written - durationUs) < 100000, qPrintable(QStringLiteral("%1 in the file, %2 in review").arg(written).arg(durationUs)));
        QImage frame; qint64 at = -1;
        QVERIFY(!previewFrame(session.workingClip_, {}, session.config_, closed ? durationUs - 100000 : 800000, 64, session.resolved_.canvas, frame, &at));
        QVERIFY(!frame.isNull());
        QVERIFY2(at > 700000, qPrintable(QString::number(at)));
        const auto ends = std::count_if(events.begin(), events.end(), [](const QList<QVariant>& args) { const auto kind = args[0].toJsonObject()["event"].toString(); return kind == "stopped" || kind == "failed"; });
        QCOMPARE(ends, 1);
    }
    // Without anything to play it stays a failure.
    void failureWithoutAClipIsAFailure() {
        QTemporaryDir dir; QVERIFY(dir.isValid());
        RecordSession session; setup(session, dir);
        auto& pipeline = session.pipeline_;
        pipeline.storageProbe_ = [] { return healthy(); };
        QSignalSpy events(&session, &RecordSession::event);
        const auto started = start(session); QVERIFY2(!started, qPrintable(started.message));
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(pipeline.retainedUs() > 300000, 8000);
        session.workingClip_ = dir.filePath("nothing.mkv");
        GstElement* file = gst_bin_get_by_name(GST_BIN(pipeline.pipeline_), "sink"); QVERIFY(file);
        GST_ELEMENT_ERROR(file, RESOURCE, WRITE, ("synthetic failure"), (nullptr));
        gst_object_unref(file);
        PUTGD_TRY_COMPARE(terminal(events)["event"].toString(), QString("failed"));
        QVERIFY(session.phase_ == HelperPhase::Failed); QVERIFY(!session.review_);
    }
    void discardLeavesTheFinalizedDiagnosticSourceForTheResident() {
        QTemporaryDir dir; QVERIFY(dir.isValid());
        const auto previous = qgetenv("PUTGD_RECORD_KEEP_WORKING");
        const auto restore = qScopeGuard([&] {
            if (previous.isNull()) qunsetenv("PUTGD_RECORD_KEEP_WORKING");
            else qputenv("PUTGD_RECORD_KEEP_WORKING", previous);
        });
        QVERIFY(qputenv("PUTGD_RECORD_KEEP_WORKING", QFile::encodeName(dir.path())));
        {
            RecordSession session; setup(session, dir);
            session.pipeline_.storageProbe_ = [] { return healthy(); };
            const auto started = start(session); QVERIFY2(!started, qPrintable(started.message));
            PUTGD_TRY_VERIFY(session.pipeline_.retainedUs() > 100000);
            bool stopped = false;
            session.stop([&](Error error, QJsonObject) {
                QVERIFY2(!error, qPrintable(error.message));
                stopped = true;
            });
            PUTGD_TRY_VERIFY(stopped);
            session.cancelLocal();
            QVERIFY(QFileInfo::exists(session.workingClip_));
        }
        QVERIFY(QFileInfo::exists(dir.filePath("working.mkv")));
    }
    void automaticStop_data() {
        QTest::addColumn<bool>("paused");
        QTest::newRow("recording-disk") << false;
        QTest::newRow("paused-disk") << true;
    }
    void automaticStop() {
        QFETCH(bool, paused);
        QTemporaryDir dir; QVERIFY(dir.isValid());
        RecordSession session; setup(session, dir);
        session.capabilities_ = {{"formats", QJsonArray{"mp4", "gif"}}, {"codecs", QJsonObject{{"mp4", QJsonArray{"h264"}}}}};
        session.config_.format = "gif";
        session.config_.codec.clear();
        session.reviewOptions_ = {{"limits", QJsonObject{{"animationSeconds", 1}, {"animationEdge", 160}}}};
        auto& pipeline = session.pipeline_;
        RecordingStorage sample = healthy();
        int samples = 0;
        pipeline.storageProbe_ = [&] { ++samples; return sample; };
        QSignalSpy events(&session, &RecordSession::event);
        QSignalSpy budgets(&pipeline, &RecordingPipeline::budgetReached);
        const auto error = start(session); QVERIFY2(!error, qPrintable(error.message));
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(pipeline.retainedUs() > 1200000 && pipeline.fileBytes() > 0 && samples >= 2, 8000);
        QVERIFY(terminal(events).isEmpty());
        if (paused) { QVERIFY(!pipeline.pause()); QVERIFY(pipeline.paused()); }
        // Healthy/recovered space must not stop a recording before the next low
        // sample. This happens through the real timer, not a direct poll call.
        const int before = samples;
        sample.freeBytes = 1200 * MiB;
        PUTGD_TRY_VERIFY(samples > before);
        sample = healthy();
        const int recovered = samples;
        PUTGD_TRY_VERIFY(samples > recovered);
        QVERIFY(terminal(events).isEmpty());
        auto expected = low().toJson(); expected["reason"] = "disk_space";
        // Recover as soon as the budget signal is emitted. Review must retain
        // the triggering numbers, not the later healthy sample.
        connect(&pipeline, &RecordingPipeline::budgetReached, this, [&](const QJsonObject&) { sample = healthy(); });
        sample = low();
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(!terminal(events).isEmpty(), 8000);
        const auto stopped = terminal(events);
        QCOMPARE(stopped["event"].toString(), QString("stopped"));
        QCOMPARE(stopped["reason"].toString(), QString("budget"));
        QCOMPARE(stopped["stopDetails"].toObject(), expected);
        QCOMPARE(budgets.count(), 1);
        QVERIFY(!pipeline.running()); QVERIFY(!pipeline.bus_.isActive());
        QVERIFY(session.phase_ == HelperPhase::Recorded); QVERIFY(session.review_); QVERIFY(session.review_->isVisible());
        QVERIFY(QFileInfo(session.workingClip_).size() > 0);
        QImage frame;
        QVERIFY(!previewFrame(session.workingClip_, {}, session.config_, 0, 64, session.resolved_.canvas, frame));
        QVERIFY(!frame.isNull());
    }
    // #4097: ending the stream from the desktop's own indicator stops region and
    // desktop recordings cleanly into Review (including while paused and when the
    // source posts a stream error right beside the session Closed notice).
    void desktopIndicatorStopEntersReview_data() {
        QTest::addColumn<QString>("kind");
        QTest::addColumn<bool>("paused");
        QTest::addColumn<bool>("sourceErrorsFirst");
        QTest::newRow("region-paused") << QStringLiteral("region") << true << true;
    }
    void desktopIndicatorStopEntersReview() {
        QFETCH(QString, kind);
        QFETCH(bool, paused);
        QFETCH(bool, sourceErrorsFirst);
        QTemporaryDir dir; QVERIFY(dir.isValid());
        RecordSession session; setup(session, dir);
        session.target_.kind = kind;
        auto& pipeline = session.pipeline_;
        pipeline.storageProbe_ = [] { return healthy(); };
        QSignalSpy events(&session, &RecordSession::event);
        const auto started = start(session); QVERIFY2(!started, qPrintable(started.message));
        // Simulate a PipeWire stream source so source errors defer for the compositor notice.
        pipeline.options_.pipewireNode = 42;
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(pipeline.retainedUs() > 400000 && pipeline.fileBytes() > 0, 8000);
        if (paused) { QVERIFY(!pipeline.pause()); QVERIFY(pipeline.paused()); }
        auto postSrcError = [&] {
            if (GstElement* src = gst_bin_get_by_name(GST_BIN(pipeline.pipeline_), "src")) {
                GError* err = g_error_new_literal(GST_STREAM_ERROR, GST_STREAM_ERROR_FAILED, "Internal data stream error.");
                gst_element_post_message(src, gst_message_new_error(GST_OBJECT(src), err, "streaming stopped, reason not-negotiated (-4)"));
                g_error_free(err);
                gst_object_unref(src);
            }
        };
        if (sourceErrorsFirst) {
            postSrcError();
            QTimer::singleShot(40, &session, [&session] { session.targetLost(); });
        } else {
            session.targetLost();
            postSrcError();
        }
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(!terminal(events).isEmpty(), 8000);
        const auto stopped = terminal(events);
        QCOMPARE(stopped["event"].toString(), QString("stopped"));
        QCOMPARE(stopped["reason"].toString(), QString("target_closed"));
        QVERIFY(stopped["durationUs"].toDouble() > 300000);
        QVERIFY(session.phase_ == HelperPhase::Recorded);
        QVERIFY(session.review_);
        QVERIFY(session.review_->isVisible());
        QImage frame;
        QVERIFY(!previewFrame(session.workingClip_, {}, session.config_, 0, 64, session.resolved_.canvas, frame));
        QVERIFY(!frame.isNull());
    }
    // #4097: stopping from the desktop indicator before recording starts yields a
    // plain message with no internal error code, and a real PipeWire source error
    // without a compositor close ends with that error and keeps the clip (#4589).
    void desktopIndicatorReadyAndRealSourceError() {
        {
            QTemporaryDir dir; QVERIFY(dir.isValid());
            RecordSession session; setup(session, dir);
            session.target_.kind = QStringLiteral("region");
            session.enterPhase(HelperPhase::Ready);
            QSignalSpy events(&session, &RecordSession::event);
            session.targetLost();
            const auto ev = terminal(events);
            QCOMPARE(ev["event"].toString(), QString("failed"));
            const auto err = ev["error"].toObject();
            QCOMPARE(err["code"].toString(), QString("recording_target_closed"));
            QVERIFY2(!err["message"].toString().contains("recording_"), qPrintable(err["message"].toString()));
            QVERIFY2(err["message"].toString().contains("Screen sharing stopped"), qPrintable(err["message"].toString()));
        }
        {
            QTemporaryDir dir; QVERIFY(dir.isValid());
            RecordSession session; setup(session, dir);
            session.target_.kind = QStringLiteral("region");
            auto& pipeline = session.pipeline_;
            pipeline.storageProbe_ = [] { return healthy(); };
            QSignalSpy events(&session, &RecordSession::event);
            const auto started = start(session); QVERIFY2(!started, qPrintable(started.message));
            pipeline.options_.pipewireNode = 42;
            PUTGD_TRY_VERIFY_WITH_TIMEOUT(pipeline.retainedUs() > 200000, 8000);
            if (GstElement* src = gst_bin_get_by_name(GST_BIN(pipeline.pipeline_), "src")) {
                GError* err = g_error_new_literal(GST_STREAM_ERROR, GST_STREAM_ERROR_FAILED, "real source error");
                gst_element_post_message(src, gst_message_new_error(GST_OBJECT(src), err, "real failure"));
                g_error_free(err);
                gst_object_unref(src);
            }
            PUTGD_TRY_VERIFY_WITH_TIMEOUT(!terminal(events).isEmpty(), 5000);
            const auto ev = terminal(events);
            QCOMPARE(ev["event"].toString(), QString("stopped"));
            QCOMPARE(ev["reason"].toString(), QString("error"));
            QVERIFY(ev["stopDetails"].toObject()["cause"].toObject()["message"].toString().contains("real source error"));
            QVERIFY(session.review_);
            QVERIFY(!pipeline.running());
        }
    }
};
}
QTEST_MAIN(putgd::record::RecordingStorageContract)
#include "test_recording_storage.moc"

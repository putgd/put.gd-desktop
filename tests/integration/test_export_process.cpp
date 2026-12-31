#include "record/AvSync.h"
#include "record/ExportProcess.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>
#include <cerrno>
#include <csignal>
extern "C" {
#include <libavformat/avformat.h>
}

// #4590: the review's exports run in a process of their own. The real helper is started here.
using namespace putgd;
using namespace putgd::record;

namespace {
struct Media {
    QStringList streams;
    QList<QByteArray> packets;  // the time and the contents of each one
};
Media media(const QString& path) {
    Media out;
    AVFormatContext* file = nullptr;
    if (avformat_open_input(&file, QFile::encodeName(path).constData(), nullptr, nullptr) < 0) return out;
    avformat_find_stream_info(file, nullptr);
    for (unsigned i = 0; i < file->nb_streams; ++i) {
        const auto* p = file->streams[i]->codecpar;
        out.streams.append(QStringLiteral("%1 %2x%3 %4").arg(avcodec_get_name(p->codec_id)).arg(p->width).arg(p->height).arg(p->sample_rate));
    }
    AVPacket* packet = av_packet_alloc();
    while (av_read_frame(file, packet) >= 0) {
        out.packets.append(QByteArray::number(packet->stream_index) + ' ' + QByteArray::number(qint64(packet->pts)) + ' ' + QByteArray(reinterpret_cast<const char*>(packet->data), packet->size));
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&file);
    return out;
}
}

class ExportProcess : public QObject {
    Q_OBJECT
    QTemporaryDir dir_;
    const std::atomic_bool never_{false};
    const QString helper_ = QStringLiteral(PUTGD_RECORD_HELPER);
    QString path(const QString& name) const { return dir_.filePath(name); }
    ExportRequest request(const QString& output) const {
        ExportRequest r;
        r.input = path("clip.mkv");
        r.output = path(output);
        r.durationUs = 2'000'000;
        r.canvas = QSize(1280, 720);
        r.config.audio.system = true;
        return r;
    }
    // A stand-in for the helper: a script that is started the same way.
    QString program(const QString& name, const QByteArray& script) const {
        QFile file(path(name));
        if (!file.open(QIODevice::WriteOnly) || file.write("#!/bin/sh\n" + script) < 0) return {};
        file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        return file.fileName();
    }
private slots:
    void initTestCase() {
        QVERIFY(dir_.isValid());
        const auto error = writeAvMarker(path("clip.mkv"), 2, 0, -1, 0, true);
        QVERIFY2(!error, qPrintable(error.message));
    }
    void theFileIsTheSame_data() {
        QTest::addColumn<QString>("format"); QTest::addColumn<QString>("codec"); QTest::addColumn<bool>("edited");
        QTest::newRow("MP4") << "mp4" << "h264" << false;
        QTest::newRow("MP4 with covers, drawings, cuts and a smaller size") << "mp4" << "h264" << true;
        QTest::newRow("H.265") << "mp4" << "h265" << true;
        QTest::newRow("WebM") << "webm" << "vp9" << true;
        QTest::newRow("GIF") << "gif" << "" << true;
        QTest::newRow("WebP") << "webp" << "" << true;
    }
    void theFileIsTheSame() {
        QFETCH(QString, format);
        QFETCH(QString, codec);
        QFETCH(bool, edited);
        auto here = request("here." + format);
        here.softwareOnly = true;  // a card's encoder need not give the same bytes twice
        here.config.format = format;
        here.config.codec = codec;
        if (here.config.silent()) here.config.audio = {};
        if (edited) {
            here.edit.trimStart = 200'000;
            here.edit.trimEnd = 1'800'000;
            here.edit.cuts = {{"c1", 600'000, 900'000}};
            here.edit.masks = {{"m1", "blur", QRect(0, 0, 200, 200), 0, 2'000'000, 24}, {"m2", "solid", QRect(300, 100, 64, 64), 300'000, 1'000'000},
                               {"m3", "arrow", QRect(QPoint(400, 400), QPoint(600, 500)), 0, 2'000'000, 16, {"#dc2626", 6, 0, {}, {{400, 400}, {600, 500}}}},
                               {"m4", "text", QRect(700, 300, 200, 60), 0, 2'000'000, 16, {"#22c55e", 28, 0, "Example", {}}}};
            // An outline and a picture with translucent pixels, as a label with an emoji has them.
            editor::TextGraphic label;
            label.outline.addEllipse(QRectF(710.25, 310.5, 90, 40));
            label.picture = QImage(160, 160, QImage::Format_ARGB32_Premultiplied);  // more than a pipe holds at once
            label.picture.fill(QColor(200, 77, 31, 101));
            label.pictureAt = QPointF(820.5, 310);
            here.labels.insert(3, label);
            here.config.maxEdge = 640;
        }
        auto there = here;
        there.output = path("there." + format);
        ExportResult inside, outside;
        const auto expected = exportClip(here, inside, never_);
        if (expected && expected.code == "recording_unsupported") QSKIP("no software encoder for this format here");
        QVERIFY2(!expected, qPrintable(expected.message));
        QList<double> progress;
        const auto error = exportInProcess(there, outside, never_, [&](double fraction) { progress.append(fraction); }, helper_);
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(resultJson(outside).value("videoEncoder"), resultJson(inside).value("videoEncoder"));
        QCOMPARE(outside.audioEncoder, inside.audioEncoder);
        QCOMPARE(outside.frames, inside.frames);
        QCOMPARE(outside.durationUs, inside.durationUs);
        QCOMPARE(outside.size, inside.size);
        QCOMPARE(outside.bytes, QFileInfo(there.output).size());
        QVERIFY(!progress.isEmpty());
        QVERIFY(std::is_sorted(progress.begin(), progress.end()));
        QCOMPARE(progress.last(), 1.0);
        const auto a = media(here.output), b = media(there.output);
        QVERIFY(!a.packets.isEmpty());
        QCOMPARE(b.streams, a.streams);
        QCOMPARE(b.packets.size(), a.packets.size());
        QVERIFY(b.packets == a.packets);
    }
    void aProcessThatDiesIsFollowedByOneInSoftware() {
        const auto r = request("second.mp4");
        // The first one leaves half a file and ends the way AMD's driver ends it.
        const auto script = program("dies-once", "if [ -e \"$0.once\" ]; then tee \"$0.request\" | exec '" + helper_.toUtf8() + "' \"$@\"; exit; fi\n"
            "touch \"$0.once\"; cat >/dev/null; echo '{\"progress\":0.5}'; echo half >'" + r.output.toUtf8() + "'; kill -ABRT $$\n");
        ExportResult result;
        QList<double> progress;
        const auto error = exportInProcess(r, result, never_, [&](double fraction) { progress.append(fraction); }, script);
        QVERIFY2(!error, qPrintable(error.message));
        QFile sent(script + ".request");
        QVERIFY(sent.open(QIODevice::ReadOnly));
        QVERIFY(sent.readAll().contains("\"softwareOnly\":true"));
        QCOMPARE(media(r.output).streams.size(), 2);
        QCOMPARE(progress.first(), 0.5);
        QVERIFY(std::is_sorted(progress.begin(), progress.end()));
        QCOMPARE(progress.last(), 1.0);
        QVERIFY(QFileInfo::exists(r.input));
    }
    void aSecondDeathIsAnErrorWithoutAFile() {
        const auto r = request("none.mp4");
        const auto script = program("dies", "cat >/dev/null; echo x >>\"$0.count\"; echo half >'" + r.output.toUtf8() + "'; kill -ABRT $$\n");
        ExportResult result;
        QCOMPARE(exportInProcess(r, result, never_, {}, script).code, QStringLiteral("recording_export_failed"));
        QFile count(script + ".count");
        QVERIFY(count.open(QIODevice::ReadOnly));
        QCOMPARE(count.readAll().count('x'), 2);
        QVERIFY(!QFileInfo::exists(r.output));
        QVERIFY(QFileInfo::exists(r.input));
    }
    // An export that says why it failed isn't tried again.
    void anAnswerIsFinal() {
        auto r = request("missing/out.mp4");
        ExportResult result;
        const auto expected = exportClip(r, result, never_);
        QVERIFY(bool(expected));
        const auto script = program("answers", "echo x >>\"$0.count\"; exec '" + helper_.toUtf8() + "' \"$@\"\n");
        const auto error = exportInProcess(r, result, never_, {}, script);
        QCOMPARE(error.code, expected.code);
        QCOMPARE(error.message, expected.message);
        QFile count(script + ".count");
        QVERIFY(count.open(QIODevice::ReadOnly));
        QCOMPARE(count.readAll().count('x'), 1);
    }
    // The card's encoder died and there is no other one for the format: the format isn't the reason.
    void withoutASoftwareEncoderTheFirstErrorStays() {
        const auto r = request("unsupported.mp4");
        const auto script = program("no-software", "cat >/dev/null; if [ -e \"$0.once\" ]; then echo '{\"error\":{\"code\":\"recording_unsupported\",\"message\":\"No encoder\"}}'; exit 1; fi\n"
            "touch \"$0.once\"; kill -ABRT $$\n");
        ExportResult result;
        const auto error = exportInProcess(r, result, never_, {}, script);
        QVERIFY(QFileInfo::exists(script + ".once"));
        QCOMPARE(error.code, QStringLiteral("recording_export_failed"));
        QVERIFY(error.message != QStringLiteral("No encoder"));
    }
    // A driver's own words on the same channel, without an end of line, don't hide the answer.
    void otherOutputDoesNotHideTheAnswer() {
        const auto r = request("noise.mp4");
        const auto script = program("noise", "printf 'libva info: opened'; exec '" + helper_.toUtf8() + "' \"$@\"\n");
        ExportResult result;
        auto software = r;
        software.softwareOnly = true;
        const auto error = exportInProcess(software, result, never_, {}, script);
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(result.bytes, QFileInfo(r.output).size());
    }
    void aCancelEndsTheProcess() {
        const auto r = request("cancelled.mp4");
        const auto script = program("waits", "echo $$ >\"$0.pid\"; echo half >'" + r.output.toUtf8() + "'; echo '{\"progress\":0.5}'; exec sleep 60\n");
        std::atomic_bool cancelled{false};
        ExportResult result;
        QCOMPARE(exportInProcess(r, result, cancelled, [&](double) { cancelled = true; }, script).code, QStringLiteral("cancelled"));
        QFile pid(script + ".pid");
        QVERIFY(pid.open(QIODevice::ReadOnly));
        const int process = pid.readAll().trimmed().toInt();
        QVERIFY(process > 0);
        QVERIFY(::kill(process, 0) < 0 && errno == ESRCH);
        QVERIFY(!QFileInfo::exists(r.output));
    }
};
QTEST_MAIN(ExportProcess)
#include "test_export_process.moc"

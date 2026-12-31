#include "ExportProcess.h"
#include "DebugLog.h"
#include "core/ParentDeath.h"
#include "RecordSession.h"
#include <QDataStream>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <csignal>
#include <cstdio>
#include <sys/prctl.h>
#include <unistd.h>
#include "putgd/strings/record.h"

namespace putgd::record {
namespace {
// The text outlines are made on the helper's GUI thread, with its fonts, so
// they cross as they are. A picture crosses as raw pixels: a PNG would round
// its premultiplied colors.
QByteArray packed(const ExportRequest& request) {
    auto config = request.config.toJson();
    for (const auto* key : {"mime", "budgetBytes"}) config.remove(key);
    const QJsonObject fields{{"input", request.input}, {"output", request.output}, {"edit", request.edit.toJson()}, {"config", config},
        {"durationUs", double(request.durationUs)}, {"canvas", QJsonArray{request.canvas.width(), request.canvas.height()}}, {"softwareOnly", request.softwareOnly}};
    QByteArray bytes;
    QDataStream out(&bytes, QIODevice::WriteOnly);
    out << QJsonDocument(fields).toJson(QJsonDocument::Compact) << quint32(request.labels.size());
    for (auto it = request.labels.begin(); it != request.labels.end(); ++it) {
        const auto& picture = it->picture;
        out << qint64(it.key()) << it->outline << it->pictureAt << picture.size() << qint32(picture.format()) << picture.devicePixelRatio()
            << QByteArray::fromRawData(reinterpret_cast<const char*>(picture.constBits()), picture.sizeInBytes());
    }
    return bytes;
}
bool unpack(const QByteArray& bytes, ExportRequest& request) {
    QDataStream in(bytes);
    QByteArray json;
    quint32 labels = 0;
    in >> json >> labels;
    const auto fields = QJsonDocument::fromJson(json).object();
    const auto canvas = fields["canvas"].toArray();
    request.input = fields["input"].toString();
    request.output = fields["output"].toString();
    request.durationUs = qint64(fields["durationUs"].toDouble());
    request.canvas = QSize(canvas.at(0).toInt(), canvas.at(1).toInt());
    request.softwareOnly = fields["softwareOnly"].toBool();
    for (quint32 i = 0; i < labels && in.status() == QDataStream::Ok; ++i) {
        qint64 mask = 0;
        editor::TextGraphic label;
        QSize size;
        qint32 format = 0;
        qreal ratio = 1;
        QByteArray pixels;
        in >> mask >> label.outline >> label.pictureAt >> size >> format >> ratio >> pixels;
        if (!size.isEmpty() && format > QImage::Format_Invalid && format < QImage::NImageFormats) {
            label.picture = QImage(size, QImage::Format(format));
            if (label.picture.sizeInBytes() != pixels.size()) return false;
            std::copy(pixels.begin(), pixels.end(), label.picture.bits());
            label.picture.setDevicePixelRatio(ratio);
        }
        request.labels.insert(qsizetype(mask), label);
    }
    return in.status() == QDataStream::Ok && !request.input.isEmpty() && !request.output.isEmpty()
        && RecordSession::parseEdit(fields["edit"].toObject(), request.durationUs, request.canvas, request.edit)
        && !recording::parseConfig(fields["config"].toObject(), request.config);
}
// Starts on a new line: a driver can have written half a one before.
void say(const QJsonObject& line) {
    std::printf("\n%s\n", QJsonDocument(line).toJson(QJsonDocument::Compact).constData());
    std::fflush(stdout);
}
// One process for one export. `answered` is false when it ended without saying how it went.
Error runProcess(const ExportRequest& request, ExportResult& result, const std::atomic_bool& cancelled, const std::function<void(double)>& progress, const QString& program, bool& answered) {
    Error error{"recording_export_failed", putgd::strings::record::clip_exporter::encoding_failed(), {}};
    answered = false;
    QProcess process;
    process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    // The export never outlives the helper, however that ends.
    process.setChildProcessModifier([helper = ::getpid()] {
        if (!dieWithParent(helper, SIGKILL)) ::_exit(1);
    });
    process.start(program, {"--export", "-"});
    process.write(packed(request));
    process.closeWriteChannel();
    while (!cancelled.load()) {
        process.waitForReadyRead(50);
        const bool ended = process.state() == QProcess::NotRunning;
        while (process.canReadLine()) {
            const auto line = QJsonDocument::fromJson(process.readLine()).object();
            if (line.contains("progress")) {
                if (progress) progress(line["progress"].toDouble());
            } else if (line.contains("error")) {
                const auto failure = line["error"].toObject();
                error = {failure["code"].toString(), failure["message"].toString(), failure["details"].toObject()};
                answered = true;
            } else if (line.contains("result")) {
                const auto done = line["result"].toObject();
                const auto size = done["size"].toArray();
                result = {qint64(done["bytes"].toDouble()), qint64(done["durationUs"].toDouble()), done["frames"].toInt(),
                          done["videoEncoder"].toString(), done["audioEncoder"].toString(), QSize(size.at(0).toInt(), size.at(1).toInt())};
                error = {};
                answered = true;
            }
        }
        if (ended) break;
    }
    if (process.state() != QProcess::NotRunning) {
        process.kill();
        process.waitForFinished(5000);
    }
    if (cancelled.load()) error = {"cancelled", putgd::strings::record::failure::export_cancelled(), {}};
    else if (!answered) debugLog(QStringLiteral("export process ended without an answer: %1, code %2").arg(process.errorString()).arg(process.exitCode()));
    if (error) QFile::remove(request.output);
    return error;
}
}

QJsonObject resultJson(const ExportResult& result) {
    return {{"bytes", double(result.bytes)}, {"durationUs", double(result.durationUs)}, {"frames", result.frames},
            {"videoEncoder", result.videoEncoder}, {"audioEncoder", result.audioEncoder}, {"size", QJsonArray{result.size.width(), result.size.height()}}};
}

Error exportInProcess(const ExportRequest& request, ExportResult& result, const std::atomic_bool& cancelled, const std::function<void(double)>& progress, const QString& program) {
    // The second process goes on from the progress of the first.
    double reported = -1.0;
    const auto forward = [&](double fraction) {
        if (!progress || fraction <= reported) return;
        reported = fraction;
        progress(fraction);
    };
    bool answered = false;
    const auto error = runProcess(request, result, cancelled, forward, program, answered);
    if (answered || cancelled.load() || request.softwareOnly) return error;
    auto software = request;
    software.softwareOnly = true;
    const auto second = runProcess(software, result, cancelled, forward, program, answered);
    // Without a software encoder for the format, "Encoding failed" is what happened.
    return second.code == "recording_unsupported" ? error : second;
}

int serveExport() {
    // The kernel names a process after the path it was started by, here "exe".
    ::prctl(PR_SET_NAME, "putgd-record", 0L, 0L, 0L);
    installCrashLog();
    QFile input;
    ExportRequest request;
    if (!input.open(stdin, QIODevice::ReadOnly) || !unpack(input.readAll(), request)) return 2;
    ExportResult result;
    const std::atomic_bool cancelled{false};
    QElapsedTimer sinceReport;
    const auto error = exportClip(request, result, cancelled, [&](double fraction) {
        if (sinceReport.isValid() && sinceReport.elapsed() < 50 && fraction < 1.0) return;
        sinceReport.start();
        say({{"progress", fraction}});
    });
    if (error) say({{"error", error.toJson()}});
    else say({{"result", resultJson(result)}});
    return error ? 1 : 0;
}
}

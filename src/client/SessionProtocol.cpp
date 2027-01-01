#include "SessionProtocol.h"
#include <QDir>
#include <QStandardPaths>
#include <QJsonDocument>
#include <QJsonParseError>
#include "putgd/strings/cli.h"

namespace putgd::SessionProtocol {
QString defaultRuntimeDirectory() {
    const auto runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    return runtime.isEmpty() ? QString{} : QDir(runtime).filePath("putgd");
}

QString defaultSocketPath() {
    return QDir(defaultRuntimeDirectory()).filePath("session.sock");
}

QJsonObject response(const QString& requestId, const Error& error, const QJsonObject& result) {
    return {{"schemaVersion", 1}, {"requestId", requestId}, {"ok", !error},
            {"result", error ? QJsonObject{} : result}, {"error", error.toJson()}};
}

QByteArray encodeRequest(const QString& wireId, const QString& session, const QString& method,
                         const QJsonObject& params) {
    return QJsonDocument(QJsonObject{{"schemaVersion", 1}, {"requestId", wireId}, {"session", session},
                                     {"method", method}, {"params", params}})
               .toJson(QJsonDocument::Compact) + '\n';
}

int deadlineMs(const QString& method, Client client) {
    // The CLI starts its reply timer after writing. Windows and --upload
    // include transport in the same budget. Probes and stops include the
    // margin for both clients.
    constexpr int transportMarginMs = 15000;
    const int margin = client == Client::Cli ? 0 : transportMarginMs;
    if (method == "diagnostics.bundle") return diagnosticsBundleReplyMs + margin;
    if (method == "diagnostics.uploadTarget") return diagnosticsUploadTargetReplyMs + margin;
    if (method == "history.preview") return historyPreviewReplyMs + margin;
    if (method == "desktop.setup.recheck") return desktopSetupRecheckReplyMs + margin;
    if (method == "upload.files") return uploadFilesReplyMs + margin;
    if (method == "page.share" || method == "page.addToDraft" || method == "page.draft") return pageShareReplyMs + margin;
    if (method == "settings.importUploader") return uploaderImportReplyMs + margin;
    if (method == "operation.reportFalseAlarm") return falseAlarmReplyMs + margin;
    if (method == "action.invoke" || method == "scroll.prepare") return scrollPrepareReplyMs + transportMarginMs;
    if (method == "recording.capabilities" || method == "recording.microphones" || method == "recording.prepare") return recordingProbeReplyMs + transportMarginMs;
    if (method == "scroll.capabilities") return scrollProbeReplyMs + transportMarginMs;
    if (method == "recording.stop" || method == "scroll.stop") return recordingStopReplyMs + transportMarginMs;
    if (method == "history.copyLink" || method == "history.copyLinks" || method == "history.qr") return linkRefreshReplyMs + margin;
    // They read every saved file whole, a long recording's too (#4550).
    if (method == "history.prepareDelete" || method == "history.confirmDelete") return linkRefreshReplyMs + margin;
    if (method == "history.unlockCredentials" || method == "history.unlockLinkCredentials" || method == "errors.act") return keyringUnlockReplyMs + margin;
    if (method == "text.cancel" || method == "editor.apply") return textJobReplyMs + margin;
    if (method == "editor.saveCopy") return editorCopyReplyMs + margin;
    if (method == "update.check") return updateCheckReplyMs + margin;
    if (method == "text.status" || method == "text.downloadModel" || method == "text.cancelModelDownload" || method == "text.deleteModel") return textModelReplyMs + margin;
    if (method.startsWith("scroll.")) return scrollCommandReplyMs + margin;
    if (method.startsWith("recording.")) {
        // The CLI waits for a helper command only on these methods. For
        // instance an export answers as soon as it starts.
        if (client != Client::Cli || method == "recording.select" || method == "recording.start" ||
            method == "recording.pause" || method == "recording.resume" || method == "recording.raise" ||
            method == "recording.overlay" || method == "recording.audio" || method == "recording.preview" ||
            method == "recording.review") return recordingCommandReplyMs + margin;
    }
    if (client == Client::Cli && method == "app.handover") return 10000;
    return defaultDeadlineMs;
}

bool decodeReply(const QByteArray& frame, const QString& wireId, Error& error, QJsonObject& result) {
    if (frame.size() > maximumResponse || !frame.endsWith('\n') || frame.indexOf('\n') != frame.size() - 1) return false;
    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(frame, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) return false;
    const auto envelope = document.object();
    const auto reported = envelope["error"].toObject();
    if (!envelope["schemaVersion"].isDouble() || envelope["schemaVersion"].toDouble() != 1 ||
        !envelope["requestId"].isString() || envelope["requestId"].toString() != wireId ||
        !envelope["ok"].isBool() || !envelope["result"].isObject() ||
        !envelope["error"].isObject() || !reported["code"].isString() ||
        !reported["message"].isString() || !reported["details"].isObject() ||
        envelope["ok"].toBool() != reported["code"].toString().isEmpty()) return false;
    error = {reported["code"].toString(), reported["message"].toString(), reported["details"].toObject()};
    result = envelope["result"].toObject();
    return true;
}

Error invalidResponse(bool submitted) {
    return {"invalid_response", putgd::strings::cli::session_protocol::received_an_invalid_response_from(),
            submitted ? QJsonObject{{"outcomeUnknown", true}} : QJsonObject{}};
}
}

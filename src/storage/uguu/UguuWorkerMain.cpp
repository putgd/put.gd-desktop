#include "core/Recovery.h"
// putgd-uguu-worker: one Uguu request per process.
//
// The resident writes one request line on stdin: {schemaVersion:1, method, destination, ...}.
// Uguu takes no credentials, so none is ever sent here. Later stdin lines are {"cancel":true};
// a closed stdin cancels. The worker writes newline JSON on stdout: {"event":"progress",...}
// and one final {"ok":true,"result":{...}} or {"ok":false,"error":{...},"uncertain":bool}.
// All HTTP happens here (Qt Network); the resident links none of it.
#include "UguuCommon.h"
#include "core/BuildInfo.h"
#include "core/CaBundle.h"
#include "core/StorageProvider.h"
#include "storage/worker/WorkerHttpClient.h"
#include "storage/worker/WorkerStdio.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonDocument>
#include <QUrl>
#include <QUuid>
#include "putgd/strings/storage.h"
namespace putgd::uguu {
namespace {
constexpr qint64 maximumLine = 64 * 1024;
worker::Stdio stdio{maximumLine, "uguu"};
auto& cancelled = stdio.cancelled;
Error stoppedError() { return {"cancelled", putgd::strings::storage::common::upload_cancelled(), {}}; }

using worker::OneShotBody;
using worker::HttpReply;
using worker::WorkerHttpClient;

// A multipart/form-data body around Uguu's one file field, files[].
struct Form {
    QByteArray boundary = "putgd-" + QUuid::createUuid().toString(QUuid::Id128).toLatin1();
    QByteArray before, after;
    void file(const QByteArray& name, const QByteArray& fileName, const QByteArray& mime) {
        before += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + name + "\"; filename=\"" + fileName + "\"\r\nContent-Type: " + mime + "\r\n\r\n";
        after = "\r\n--" + boundary + "--\r\n";
    }
    QByteArray contentType() const { return "multipart/form-data; boundary=" + boundary; }
};
// The file name sent with the upload: Uguu keeps only its extension, so anything that is not
// a plain letter, digit, dot, dash or underscore is replaced; the extension is kept as is.
QByteArray formFileName(const QString& name) {
    QByteArray out;
    for (const auto c : name) out.append(c.unicode() < 0x80 && (c.isLetterOrNumber() || c == '.' || c == '-' || c == '_') ? char(c.unicode()) : '_');
    // A long name is shortened before its extension, which decides what the server accepts.
    if (out.size() > 200) {
        const auto dot = out.lastIndexOf('.');
        const auto extension = dot > 0 && out.size() - dot <= 33 ? out.mid(dot) : QByteArray();
        out = out.left(200 - extension.size()) + extension;
    }
    return out.isEmpty() ? QByteArray("upload") : out;
}
QByteArray safeMime(const QString& mime) {
    for (const auto c : mime) if (c.unicode() <= 0x20 || c.unicode() >= 0x7f || c == '"' || c == ';') return "application/octet-stream";
    return mime.isEmpty() ? QByteArray("application/octet-stream") : mime.toLatin1();
}

class Worker {
public:
    explicit Worker(const QJsonObject& request) : request_(request), destination_(Destination::fromJson(request["destination"].toObject())),
          client_(destination_.settings.value("connectTimeoutMs").toInt(10000), destination_.settings.value("requestTimeoutMs").toInt(600000),
                  cancelled, {.accept = "application/json", .errorStatus = 300}) {}
    QJsonObject run(Error& error, bool& uncertain) {
        const auto method = request_.value("method").toString();
        if (destination_.providerId != providerId) { error = {"uguu_protocol", putgd::strings::storage::uguu_worker_main::request_is_not_an_uguu(), {}}; return {}; }
        if (auto e = validateSettings(destination_.settings)) { error = e; return {}; }
        if (destination_.settings.value("server").toString().isEmpty()) { error = {"uguu_settings_invalid", putgd::strings::storage::uguu_worker_main::enter_your_uguu_servers_address(), {{"field", "server"}}}; return {}; }
        if (method == "upload") return upload(error, uncertain);
        if (method == "testDestination") return testDestination(error);
        error = {"uguu_protocol", putgd::strings::storage::common::unsupported_worker_method(), {}};
        return {};
    }
private:
    QString server() const { return serverLabel(destination_.settings); }
    // A refusal the server answered with, quoting what it said where that is short, plain text.
    Error refusal(const HttpReply& r, const QString& stage) const {
        const auto said = replyDescription(r.body);
        const QJsonObject details{{"requestStage", stage}, {"httpStatus", r.status}};
        // The server's words, quoted when there are any, end with one period whether or not it wrote one.
        const bool quoted = !said.isEmpty();
        const auto words = said.endsWith('.') ? said.chopped(1) : said;
        if (r.status == 413)
            return {"uguu_too_large", quoted ? putgd::strings::storage::uguu_worker_main::too_large_said(server(), words)
                                             : putgd::strings::storage::uguu_worker_main::too_large(server()), details};
        if (r.status == 415)
            return {"uguu_type_refused", quoted ? putgd::strings::storage::uguu_worker_main::type_refused_said(server(), words)
                                                : putgd::strings::storage::uguu_worker_main::type_refused(server()), details};
        if (r.status == 429 || said.startsWith(QLatin1String("Rate limit"), Qt::CaseInsensitive))
            return {"uguu_rate_limited", quoted ? putgd::strings::storage::uguu_worker_main::rate_limited_said(server(), r.status, words)
                                                : putgd::strings::storage::uguu_worker_main::rate_limited(server(), r.status), details};
        if (r.status >= 500)
            return {"uguu_server_error", quoted ? putgd::strings::storage::uguu_worker_main::server_error_said(server(), r.status, words)
                                                : putgd::strings::storage::uguu_worker_main::server_error(server(), r.status), details};
        return {"uguu_request_refused", quoted ? putgd::strings::storage::uguu_worker_main::refused_said(server(), r.status, words)
                                               : putgd::strings::storage::uguu_worker_main::refused(server(), r.status), details};
    }
    QJsonObject upload(Error& error, bool& uncertain) {
        const auto artifact = Artifact::fromJson(request_.value("artifact").toObject());
        const auto reference = request_.value("objectReference").toObject();
        const auto fileName = request_.value("candidate").toString();
        if (reference.value("nonce").toString().isEmpty() || fileName.isEmpty()) { error = {"uguu_protocol", putgd::strings::storage::common::the_upload_request_is_incomplete(), {}}; return {}; }
        stdio.progress("preparing", 0, artifact.bytes);
        // The saved copy is checked before it goes out: a changed file is never uploaded.
        {
            QFile file(artifact.path);
            QCryptographicHash hash(QCryptographicHash::Sha256);
            if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file)) {
                error = {"artifact_invalid", putgd::strings::storage::common::the_temporary_file_upload_is(), {}};
                return {{"status", "failed"}};
            }
            if (file.size() != artifact.bytes || QString::fromLatin1(hash.result().toHex()) != artifact.sha256) {
                error = {"artifact_changed", putgd::strings::storage::common::the_temporary_file_changed_before(), {}};
                return {{"status", "failed"}};
            }
        }
        if (cancelled.load()) { error = stoppedError(); return {{"status", "failed"}}; }
        Form form;
        form.file("files[]", formFileName(fileName), safeMime(artifact.mime));
        OneShotBody body(form.before, artifact.path, artifact.bytes, form.after);
        if (!body.open(QIODevice::ReadOnly)) { error = {"artifact_invalid", putgd::strings::storage::common::couldnt_read_the_temporary_upload(), {}}; return {{"status", "failed"}}; }
        const auto sent = [&](qint64 bytes) { stdio.progress("uploading", qBound<qint64>(0, bytes - body.before(), artifact.bytes), artifact.bytes); };
        const auto r = client_.send("POST", uploadUrl(destination_.settings), form.contentType(), &body, sent);
        const auto resend = [](const QString& message) {
            return putgd::strings::storage::common::two_sentences(message, putgd::strings::storage::uguu_worker_main::resend());
        };
        if (r.status == 0) {
            const QJsonObject details{{"requestStage", "upload"}, {"transport", r.detail}};
            if (!r.reached) {
                if (r.stopped) { error = stoppedError(); return {{"status", "failed"}}; }
                error = r.connected
                    ? recoveryError("uguu_upload_interrupted", strings::storage::uguu_worker_main::upload_interrupted(r.detail),
                                    strings::storage::recovery::retry_uguu(server()), details)
                    : Error{"uguu_connect_failed", putgd::strings::storage::uguu_worker_main::upload_unreachable(server(), r.detail), details};
                return {{"status", "failed"}};
            }
            uncertain = true;
            error = {"uguu_outcome_unknown", resend(putgd::strings::storage::common::upload_no_reply(r.detail)), details};
            return {{"status", "unknown"}};
        }
        if (r.status >= 300 && r.status < 400) {
            // put.gd never follows a redirect. One that came before the whole file was sent
            // stored nothing; one after it says nothing about what the server kept.
            error = {"uguu_redirected", putgd::strings::storage::uguu_worker_main::upload_redirect(server(), r.status), {{"requestStage", "upload"}, {"httpStatus", r.status}}};
            if (r.reached) {
                uncertain = true;
                error.message = resend(error.message);
                return {{"status", "unknown"}};
            }
            return {{"status", "failed"}};
        }
        if (r.status < 200 || r.status >= 300) {
            error = refusal(r, "upload");
            // A gateway that gave up, or a server error once it had the whole request, doesn't
            // say what was stored: Uguu answers some failures after it stored the file ("Failed
            // to change file permissions", HTTP 500) in the same JSON as refusals before it. Only
            // its rate limit, checked before anything is stored, is a refusal among them.
            const bool rateLimited = error.code == QLatin1String("uguu_rate_limited") && isUguuRefusal(r.body);
            if (!rateLimited && (r.status == 408 || r.status == 502 || r.status == 504 || (r.status >= 500 && r.reached))) {
                uncertain = true;
                error.code = "uguu_outcome_unknown";
                error.message = resend(error.message);
                return {{"status", "unknown"}};
            }
            return {{"status", "failed"}};
        }
        if (r.cut) {
            uncertain = true;
            error = {"uguu_outcome_unknown", resend(putgd::strings::storage::uguu_worker_main::reply_cut(r.status, r.detail)),
                     {{"requestStage", "response"}, {"httpStatus", r.status}, {"transport", r.detail}}};
            return {{"status", "unknown"}};
        }
        if (isUguuRefusal(r.body)) {
            // A 200 that still says success:false: refused, nothing stored.
            error = refusal(r, "upload");
            error.code = "uguu_request_refused";
            return {{"status", "failed"}};
        }
        stdio.progress("finalizing", artifact.bytes, artifact.bytes);
        QString why;
        const auto link = acceptedLink(destination_.settings, r.body, artifact.bytes, &why);
        if (link.isEmpty()) {
            // The server answered with something other than a link put.gd trusts: the file may
            // be stored, but nothing from that reply is recorded, copied or shown as a link.
            uncertain = true;
            error = {"uguu_response_unusable", resend(putgd::strings::storage::uguu_worker_main::link_untrusted(server(), r.status, why)),
                     {{"requestStage", "response"}, {"httpStatus", r.status}, {"replyBytes", double(r.body.size())}}};
            return {{"status", "unknown"}};
        }
        StorageReceipt receipt;
        receipt.destination = destination_;
        receipt.directUrl = link;
        receipt.publicationId = request_.value("publicationId").toString();
        receipt.concurrencyToken = reference.value("nonce").toString();
        receipt.objectReference = {{"schemaVersion", 1}, {"nonce", reference["nonce"]}, {"url", link}, {"sha256", artifact.sha256}, {"bytes", double(artifact.bytes)}};
        return {{"status", "uploaded"}, {"receipt", receipt.toJson()}};
    }
    // Uploads nothing: a GET of upload.php, which an Uguu server answers with its own
    // JSON refusal ("No input file(s)", HTTP 400). That answer says the address is an Uguu
    // install; anything else says it isn't, or that something in front of it changed the reply.
    QJsonObject testDestination(Error& error) {
        const auto url = uploadUrl(destination_.settings);
        const auto r = client_.send("GET", url, {}, nullptr);
        QJsonObject result{{"service", serviceName()}, {"server", server()}, {"uploaded", false}};
        if (r.status == 0) {
            result["reachable"] = false;
            error = {"uguu_connect_failed", putgd::strings::storage::uguu_worker_main::test_unreachable(server(), r.detail), {{"transport", r.detail}}};
            return result;
        }
        result["reachable"] = true;
        result["httpStatus"] = r.status;
        const bool uguu = r.status == 400 && isNoFileRefusal(r.body);
        result["uguu"] = uguu;
        if (uguu) return result;
        if (r.status >= 300 && r.status < 400) {
            const bool https = r.location.scheme() == QLatin1String("https") && url.scheme() == QLatin1String("http");
            error = {"uguu_redirected", https ? putgd::strings::storage::uguu_worker_main::test_redirect_https(server(), r.status)
                                       : putgd::strings::storage::uguu_worker_main::test_redirect(server(), r.status), {{"httpStatus", r.status}}};
            return result;
        }
        if (r.status >= 500) { error = {"uguu_server_error", putgd::strings::storage::uguu_worker_main::upload_server_error(server(), r.status), {{"httpStatus", r.status}}}; return result; }
        error = {"uguu_not_detected", putgd::strings::storage::uguu_worker_main::not_uguu(server(), r.status), {{"httpStatus", r.status}}};
        return result;
    }
    QJsonObject request_;
    Destination destination_;
    WorkerHttpClient client_;
};
}
}

int main(int argc, char** argv) {
    return putgd::uguu::stdio.run(argc, argv, "putgd-uguu-worker", putgd::buildManifestJson(), putgd::useHostCaBundle,
        [](QJsonObject& request, putgd::Error& error, bool& uncertain) {
            putgd::uguu::Worker worker(request);
            request = {};
            return worker.run(error, uncertain);
        });
}

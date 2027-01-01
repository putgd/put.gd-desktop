#include "core/Recovery.h"
// putgd-catbox-worker: one Catbox or Litterbox request per process.
//
// The resident writes one request line on stdin: {schemaVersion:1, method, destination,
// secrets:{userhash}, ...}. The userhash arrives only there, never in argv or the environment,
// and is never echoed. Later stdin lines are {"ack":true} or {"ack":false,"error":{...}} for a
// checkpoint, and {"cancel":true}; a closed stdin cancels. The worker writes newline JSON on
// stdout: {"event":"progress",...}, {"event":"checkpoint","journal":{...}} (it then waits for
// the ack), and one final {"ok":true,"result":{...}} or {"ok":false,"error":{...},"uncertain":bool}.
// All HTTP happens here (Qt Network); the resident links none of it.
#include "CatboxCommon.h"
#include "core/BuildInfo.h"
#include "core/CaBundle.h"
#include "core/StorageProvider.h"
#include "storage/worker/WorkerHttpClient.h"
#include "storage/worker/WorkerStdio.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QUrl>
#include <QUuid>
#include <memory>
#include "putgd/strings/storage.h"
namespace putgd::catbox {
namespace {
constexpr qint64 maximumLine = 64 * 1024;
worker::Stdio stdio{maximumLine, "catbox"};
auto& cancelled = stdio.cancelled;
Error stoppedError() { return {"cancelled", putgd::strings::storage::common::upload_cancelled(), {}}; }

using worker::OneShotBody;
using worker::HttpReply;
using worker::WorkerHttpClient;

// A multipart/form-data body around one optional file part.
struct Form {
    QByteArray boundary = "putgd-" + QUuid::createUuid().toString(QUuid::Id128).toLatin1();
    QByteArray before, after;
    void field(const QByteArray& name, const QByteArray& value) {
        before += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + name + "\"\r\n\r\n" + value + "\r\n";
    }
    void file(const QByteArray& name, const QByteArray& fileName, const QByteArray& mime) {
        before += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + name + "\"; filename=\"" + fileName + "\"\r\nContent-Type: " + mime + "\r\n\r\n";
        after = "\r\n--" + boundary + "--\r\n";
    }
    void finish() { if (after.isEmpty()) after = "--" + boundary + "--\r\n"; }
    QByteArray contentType() const { return "multipart/form-data; boundary=" + boundary; }
};
// The file name sent with the upload: the host keeps only its extension, so anything that is
// not a plain letter, digit, dot, dash or underscore is replaced; the extension is kept as is.
QByteArray formFileName(const QString& name) {
    // A long name is shortened in its stem, so the extension the host keeps is the one checked.
    const auto dot = name.lastIndexOf('.');
    auto stem = dot > 0 ? name.left(dot) : name;
    auto extension = dot > 0 ? name.mid(dot) : QString();
    // The extension is kept whole, however long: it is what the host stores and what was checked.
    const auto shortened = stem.left(qMax<qsizetype>(1, 200 - extension.size())) + extension;
    QByteArray out;
    for (const auto c : shortened) out.append(c.unicode() < 0x80 && (c.isLetterOrNumber() || c == '.' || c == '-' || c == '_') ? char(c.unicode()) : '_');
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
                  cancelled, {.accept = {}, .errorStatus = 400}) {
        userhash_ = request_.take("secrets").toObject().value(userhashKey()).toString();
    }
    ~Worker() { userhash_.fill(QChar('\0')); }
    QJsonObject run(Error& error, bool& uncertain) {
        const auto method = request_.value("method").toString();
        provider_ = destination_.providerId;
        if (!isCatboxFamily(provider_)) { error = {"catbox_protocol", putgd::strings::storage::catbox_worker_main::request_is_not_a_catbox(), {}}; return {}; }
        if (auto e = validateSettings(provider_, destination_.settings)) { error = e; return {}; }
        if (!userhash_.isEmpty() && (provider_ != catboxId || !validUserhash(userhash_))) { error = {"catbox_protocol", putgd::strings::storage::catbox_worker_main::the_request_carried_an_unusable(), {}}; return {}; }
        if (method == "upload") return upload(error, uncertain);
        if (method == "remove") return remove(error, uncertain);
        if (method == "testDestination") return testDestination(error);
        error = {"catbox_protocol", putgd::strings::storage::common::unsupported_worker_method(), {}};
        return {};
    }
private:
    QString service() const { return serviceName(provider_); }
    // Reply text a message may quote. A host that repeats the userhash it was sent never gets
    // it into a message, History or a log: it is replaced before the text is shortened.
    QString said(const HttpReply& r) const {
        auto text = r.text();
        if (!userhash_.isEmpty()) text.replace(userhash_, QStringLiteral("[userhash]"), Qt::CaseInsensitive);
        return quotable(text);
    }
    QUrl api() const { return QUrl(destination_.settings.value("apiUrl").toString(), QUrl::StrictMode); }
    // A refusal the host answered with, quoting what it said where that is short, plain text.
    Error refusal(const HttpReply& r, const QString& stage) const {
        const auto said = this->said(r);
        const QJsonObject details{{"requestStage", stage}, {"httpStatus", r.status}};
        // The host's own words, when there are any, follow a colon as it wrote them.
        const bool quoted = !said.isEmpty();
        if (r.status == 413)
            return {"catbox_too_large", quoted ? putgd::strings::storage::catbox_worker_main::too_large_said(service(), said)
                                               : putgd::strings::storage::catbox_worker_main::too_large(service()), details};
        if (r.status == 429)
            return {"catbox_rate_limited", quoted ? putgd::strings::storage::catbox_worker_main::rate_limited_said(service(), said)
                                                  : putgd::strings::storage::catbox_worker_main::rate_limited(service()), details};
        if (r.status >= 500)
            return {"catbox_server_error", quoted ? putgd::strings::storage::catbox_worker_main::server_error_said(service(), r.status, said)
                                                  : putgd::strings::storage::catbox_worker_main::server_error(service(), r.status), details};
        return {"catbox_request_refused", quoted ? putgd::strings::storage::catbox_worker_main::refused_said(service(), r.status, said)
                                                 : putgd::strings::storage::catbox_worker_main::refused(service(), r.status), details};
    }
    QJsonObject upload(Error& error, bool& uncertain) {
        const auto artifact = Artifact::fromJson(request_.value("artifact").toObject());
        const auto reference = request_.value("objectReference").toObject();
        const auto fileName = request_.value("candidate").toString();
        if (reference.value("nonce").toString().isEmpty() || fileName.isEmpty()) { error = {"catbox_protocol", putgd::strings::storage::common::the_upload_request_is_incomplete(), {}}; return {}; }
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
        form.field("reqtype", "fileupload");
        if (provider_ == catboxId && !userhash_.isEmpty()) form.field("userhash", userhash_.toLatin1());
        const auto expiry = destination_.settings.value("expiry").toString(QStringLiteral("24h"));
        if (provider_ == litterboxId) form.field("time", expiry.toLatin1());
        form.file("fileToUpload", formFileName(fileName), safeMime(artifact.mime));
        OneShotBody body(form.before, artifact.path, artifact.bytes, form.after);
        form.before.fill('\0');
        if (!body.open(QIODevice::ReadOnly)) { error = {"artifact_invalid", putgd::strings::storage::common::couldnt_read_the_temporary_upload(), {}}; return {{"status", "failed"}}; }
        const auto sent = [&](qint64 bytes) { stdio.progress("uploading", qBound<qint64>(0, bytes - body.before(), artifact.bytes), artifact.bytes); };
        const auto r = client_.send("POST", api(), form.contentType(), &body, sent);
        const auto resend = [](const QString& message) {
            return putgd::strings::storage::common::two_sentences(message, putgd::strings::storage::catbox_worker_main::resend());
        };
        if (r.status == 0) {
            const QJsonObject details{{"requestStage", "upload"}, {"transport", r.detail}};
            if (!r.reached) {
                if (r.stopped) { error = stoppedError(); return {{"status", "failed"}}; }
                error = r.connected
                    ? recoveryError("catbox_upload_interrupted", strings::storage::catbox_worker_main::upload_interrupted(r.detail),
                                    strings::storage::recovery::retry_service(service()), details)
                    : Error{"catbox_connect_failed", putgd::strings::storage::catbox_worker_main::upload_unreachable(service(), r.detail), details};
                return {{"status", "failed"}};
            }
            uncertain = true;
            error = {"catbox_outcome_unknown", resend(putgd::strings::storage::common::upload_no_reply(r.detail)), details};
            return {{"status", "unknown"}};
        }
        if (r.status < 200 || r.status >= 300) {
            error = refusal(r, "upload");
            // A gateway that gave up, a redirect, or a server that failed once it had the
            // whole request doesn't say what was stored; a 4xx is a refusal.
            if (r.status == 408 || r.status == 502 || r.status == 504 || (r.status >= 300 && r.status < 400) || (r.status >= 500 && r.reached)) {
                uncertain = true;
                error.code = "catbox_outcome_unknown";
                error.message = resend(error.message);
                return {{"status", "unknown"}};
            }
            return {{"status", "failed"}};
        }
        if (r.cut) {
            uncertain = true;
            error = {"catbox_outcome_unknown", resend(putgd::strings::storage::catbox_worker_main::reply_cut(service(), r.status, r.detail)),
                     {{"requestStage", "response"}, {"httpStatus", r.status}, {"transport", r.detail}}};
            return {{"status", "unknown"}};
        }
        stdio.progress("finalizing", artifact.bytes, artifact.bytes);
        QString why;
        // Only a whole reply is read as a link: a long one cut to what put.gd keeps is not one.
        auto link = r.overflow ? QString() : acceptedLink(provider_, destination_.settings, r.text(), &why);
        if (r.overflow) why = putgd::strings::storage::catbox::the_reply_was_too_to();
        // A link that repeats the userhash would carry it wherever the link goes.
        if (!link.isEmpty() && !userhash_.isEmpty() && link.contains(userhash_, Qt::CaseInsensitive)) {
            link.clear();
            why = putgd::strings::storage::catbox_worker_main::the_link_repeated_the_userhash();
        }
        if (link.isEmpty()) {
            // The host answered with something other than a link put.gd trusts: the file may be
            // stored, but nothing from that reply is recorded, copied or shown as a link.
            uncertain = true;
            const auto said = this->said(r);
            error = {"catbox_response_unusable", resend(said.isEmpty() ? putgd::strings::storage::catbox_worker_main::link_untrusted(service(), r.status, why)
                                                          : putgd::strings::storage::catbox_worker_main::link_untrusted_said(service(), r.status, why, said)),
                     {{"requestStage", "response"}, {"httpStatus", r.status}, {"replyBytes", double(r.body.size())}}};
            return {{"status", "unknown"}};
        }
        StorageReceipt receipt;
        receipt.destination = destination_;
        receipt.directUrl = link;
        receipt.publicationId = request_.value("publicationId").toString();
        receipt.concurrencyToken = reference.value("nonce").toString();
        receipt.objectReference = {{"schemaVersion", 1}, {"nonce", reference["nonce"]}, {"url", link}, {"sha256", artifact.sha256}, {"bytes", double(artifact.bytes)}};
        if (provider_ == catboxId) receipt.objectReference["userhash"] = !userhash_.isEmpty();
        if (provider_ == litterboxId) {
            // The expiry this upload asked for (1h, 12h, 24h or 72h).
            receipt.objectReference["expiry"] = expiry;
            // Measured from the reply: Litterbox stored the file before it answered, so the link is gone
            // by then at the latest. History shows it as the link's expiry, which can't be renewed.
            receipt.objectReference["linkExpiresAt"] = QDateTime::currentDateTimeUtc().addSecs(expirySeconds(expiry)).toString(Qt::ISODateWithMs);
            receipt.objectReference["linkRenewable"] = false;
        }
        return {{"status", "uploaded"}, {"receipt", receipt.toJson()}};
    }
    // One deletefiles request with the userhash, after its intent is journaled.
    QJsonObject remove(Error& error, bool& uncertain) {
        const auto expected = StorageReceipt::fromJson(request_.value("receipt").toObject());
        auto progress = request_.value("progress").toObject();
        const auto target = expected.toJson();
        if (progress.contains("target") && progress["target"].toObject() != target) return {{"status", "changed"}, {"progress", progress}};
        progress["schemaVersion"] = 1;
        progress["target"] = target;
        const auto previousPhase = progress.value("phase");
        if (previousPhase.toString() == "done") return {{"status", "removed"}, {"progress", progress}};
        const auto name = fileNameOfLink(expected.objectReference.value("url").toString());
        if (provider_ != catboxId || !expected.objectReference.value("userhash").toBool() || name.isEmpty()) {
            error = {"delete_unsupported", putgd::strings::storage::catbox_worker_main::file_wasnt_uploaded_to_catbox(), {}};
            return {{"status", "unsupported_safe_removal"}, {"progress", progress}};
        }
        if (userhash_.isEmpty()) {
            error = {"credential_setup_required", putgd::strings::storage::catbox_worker_main::deleting_catbox_file_needs_the(), {}};
            return {{"status", "failed"}, {"progress", progress}};
        }
        if (cancelled.load()) { error = stoppedError(); return {{"status", "failed"}, {"progress", progress}}; }
        progress["phase"] = "delete_intent";
        if (auto e = stdio.checkpoint(progress)) { error = e; progress["phase"] = previousPhase; return {{"status", "failed"}, {"progress", progress}}; }
        Form form;
        form.field("reqtype", "deletefiles");
        form.field("userhash", userhash_.toLatin1());
        form.field("files", name.toLatin1());
        form.finish();
        OneShotBody body(form.before, {}, 0, form.after);
        form.before.fill('\0');
        body.open(QIODevice::ReadOnly);
        const auto r = client_.send("POST", api(), form.contentType(), &body);
        const QJsonObject details{{"requestStage", "delete"}, {"httpStatus", r.status}};
        if (r.status == 0) {
            if (!r.reached) {
                if (r.stopped) { error = stoppedError(); return {{"status", "failed"}, {"progress", progress}}; }
                error = {"catbox_connect_failed", putgd::strings::storage::catbox_worker_main::delete_unreachable(r.detail), details};
                return {{"status", "failed"}, {"progress", progress}};
            }
            uncertain = true;
            error = {"catbox_outcome_unknown", putgd::strings::storage::catbox_worker_main::delete_no_reply(r.detail), details};
            return {{"status", "unknown"}, {"progress", progress}};
        }
        if (r.cut || (r.status >= 500 && r.reached) || (r.status >= 300 && r.status < 400)) {
            uncertain = true;
            error = {"catbox_outcome_unknown", putgd::strings::storage::catbox_worker_main::catbox_didnt_confirm_the_deletion(r.status), details};
            return {{"status", "unknown"}, {"progress", progress}};
        }
        if (r.status < 200 || r.status >= 300) {
            error = refusal(r, "delete");
            if (r.status == 401 || r.status == 403 || r.status == 412)
                error.message = putgd::strings::storage::common::two_sentences(error.message, putgd::strings::storage::catbox_worker_main::check_userhash());
            return {{"status", "failed"}, {"progress", progress}};
        }
        // Only Catbox's own confirmation says the file went; any other 2xx reply leaves it unknown.
        if (r.overflow || r.text().trimmed().compare(QStringLiteral("Files successfully deleted."), Qt::CaseInsensitive) != 0) {
            uncertain = true;
            error = {"catbox_outcome_unknown", putgd::strings::storage::catbox_worker_main::catbox_answered_the_deletion_http(r.status), details};
            return {{"status", "unknown"}, {"progress", progress}};
        }
        progress["phase"] = "done";
        if (auto e = stdio.checkpoint(progress)) { error = e; return {{"status", "unknown"}, {"progress", progress}}; }
        return {{"status", "removed"}, {"progress", progress}};
    }
    // Uploads nothing: a GET of the service's site says whether it answers, and the stored
    // userhash's shape is checked. Catbox has no request that checks a userhash without
    // uploading or deleting, so the test says so instead of claiming more.
    QJsonObject testDestination(Error& error) {
        QUrl site = api();
        site.setPath(QStringLiteral("/"));
        site.setQuery(QString());
        const auto r = client_.send("GET", site, {}, nullptr);
        QJsonObject result{{"service", service()}, {"uploaded", false}};
        if (provider_ == catboxId)
            result["userhash"] = destination_.settings.value("useUserhash").toBool() ? (userhash_.isEmpty() ? QStringLiteral("missing") : QStringLiteral("format_ok")) : QStringLiteral("anonymous");
        if (provider_ == litterboxId) result["expiry"] = destination_.settings.value("expiry").toString(QStringLiteral("24h"));
        if (r.status == 0) {
            result["reachable"] = false;
            error = {"catbox_connect_failed", putgd::strings::storage::catbox_worker_main::test_unreachable(service(), r.detail), {{"transport", r.detail}}};
            return result;
        }
        result["reachable"] = r.status < 500;
        result["httpStatus"] = r.status;
        if (r.status >= 500) { error = {"catbox_server_error", putgd::strings::storage::catbox_worker_main::service_answered_with_a_server(service(), r.status), {{"httpStatus", r.status}}}; return result; }
        if (result["userhash"] == QStringLiteral("missing"))
            error = {"credential_setup_required", putgd::strings::storage::catbox_worker_main::catbox_answered_but_no_userhash(), {}};
        return result;
    }
    QJsonObject request_;
    Destination destination_;
    WorkerHttpClient client_;
    QString provider_, userhash_;
};
}
}

int main(int argc, char** argv) {
    return putgd::catbox::stdio.run(argc, argv, "putgd-catbox-worker", putgd::buildManifestJson(), putgd::useHostCaBundle,
        [](QJsonObject& request, putgd::Error& error, bool& uncertain) {
            putgd::catbox::Worker worker(request);
            request = {};
            return worker.run(error, uncertain);
        });
}

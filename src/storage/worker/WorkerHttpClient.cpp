#include "WorkerHttpClient.h"
#include "core/BuildInfo.h"
#include "putgd/strings/storage.h"
#include <QElapsedTimer>
#include <QEventLoop>
#include <QJsonDocument>
#include <QTimer>
#include <QRegularExpression>

namespace putgd::worker {
RangeParseStatus parseConfirmedOffset(const QString& rangeHeader, qint64 maxConfirmed, qint64& outOffset,
                                      Qt::CaseSensitivity sensitivity) {
    const auto trimmed = rangeHeader.trimmed();
    if (trimmed.isEmpty()) {
        outOffset = 0;
        return RangeParseStatus::Empty;
    }
    static const QRegularExpression pattern(QStringLiteral("\\Abytes=0-(\\d+)\\z"));
    static const QRegularExpression folded(pattern.pattern(), QRegularExpression::CaseInsensitiveOption);
    const auto match = (sensitivity == Qt::CaseSensitive ? pattern : folded).match(trimmed);
    if (!match.hasMatch()) return RangeParseStatus::Malformed;
    bool ok = false;
    const auto end = match.captured(1).toLongLong(&ok);
    if (!ok || end < 0) return RangeParseStatus::Malformed;
    // Check before incrementing so the offset cannot overflow.
    if (end >= maxConfirmed) return RangeParseStatus::OutOfRange;
    outOffset = end + 1;
    return RangeParseStatus::Valid;
}

QString transportReason(QNetworkReply::NetworkError error) {
    switch (error) {
    case QNetworkReply::ConnectionRefusedError: return putgd::strings::storage::transport::connection_refused();
    case QNetworkReply::RemoteHostClosedError: return putgd::strings::storage::transport::the_server_closed_the_connection();
    case QNetworkReply::HostNotFoundError: return putgd::strings::storage::transport::host_not_found();
    case QNetworkReply::TimeoutError: return putgd::strings::storage::transport::timed_out();
    case QNetworkReply::SslHandshakeFailedError: return putgd::strings::storage::transport::the_tls_handshake_failed_the();
    case QNetworkReply::TemporaryNetworkFailureError:
    case QNetworkReply::NetworkSessionFailedError: return putgd::strings::storage::transport::the_network_is_unavailable();
    case QNetworkReply::ContentReSendError: return putgd::strings::storage::transport::the_connection_closed_before_the();
    case QNetworkReply::OperationCanceledError: return putgd::strings::storage::transport::stopped();
    default: return putgd::strings::storage::transport::network_error_error(int(error));
    }
}

WorkerHttpClient::WorkerHttpClient(int connectMs, int requestMs, const std::atomic_bool& cancelled, Options options)
    : connectMs_(connectMs), requestMs_(requestMs), cancelled_(cancelled), options_(std::move(options)) {}

HttpReply WorkerHttpClient::send(const QByteArray& verb, const QUrl& url, const QByteArray& contentType,
                                 OneShotBody* body, const std::function<void(qint64)>& sent) {
    constexpr qsizetype maximumReplyBytes = 64 * 1024;
    HttpReply out;
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    // HTTP/1.1: one request on one connection, so "was it sent" has a plain answer.
    request.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
    request.setRawHeader("User-Agent", QByteArray("put.gd/") + buildVersion());
    if (!options_.accept.isEmpty()) request.setRawHeader("Accept", options_.accept);
    request.setRawHeader("Accept-Encoding", "identity");
    if (!contentType.isEmpty()) request.setRawHeader("Content-Type", contentType);
    QNetworkReply* reply = nullptr;
    if (body) {
        request.setHeader(QNetworkRequest::ContentLengthHeader, body->total());
        request.setAttribute(QNetworkRequest::DoNotBufferUploadDataAttribute, true);
        reply = nam_.sendCustomRequest(request, verb, body);
    } else reply = nam_.sendCustomRequest(request, verb);
    QEventLoop loop;
    bool requestSent = false;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QObject::connect(reply, &QNetworkReply::requestSent, &loop, [&] { requestSent = true; out.connected = true; });
    QObject::connect(reply, &QNetworkReply::encrypted, &loop, [&] { out.connected = true; });
    QObject::connect(reply, &QNetworkReply::metaDataChanged, &loop, [&] { out.connected = true; });
    QObject::connect(reply, &QNetworkReply::uploadProgress, &loop, [&](qint64 bytes, qint64) {
        if (bytes > 0) out.connected = true;
        if (sent) sent(bytes);
    });
    const auto take = [&](const QByteArray& chunk) {
        if (out.body.size() + chunk.size() > maximumReplyBytes) out.overflow = true;
        if (out.body.size() < maximumReplyBytes) out.body.append(chunk.left(maximumReplyBytes - out.body.size()));
    };
    QObject::connect(reply, &QNetworkReply::readyRead, &loop, [&] { take(reply->readAll()); });
    QTimer poll;
    poll.setInterval(50);
    QElapsedTimer clock;
    clock.start();
    QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
        if (out.stopped || out.deadline) return;
        if (cancelled_.load()) { out.stopped = true; reply->abort(); }
        else if (clock.elapsed() > requestMs_ || (!out.connected && clock.elapsed() > connectMs_)) { out.deadline = true; reply->abort(); }
    });
    poll.start();
    if (!reply->isFinished()) loop.exec();
    poll.stop();
    out.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    out.location = reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl();
    take(reply->readAll());
    out.reached = body ? body->consumed() : requestSent;
    const auto failure = reply->error();
    if (out.status == 0 || out.stopped || out.deadline) {
        if (out.stopped || out.deadline) out.status = 0;
        out.detail = out.stopped ? QStringLiteral("cancelled")
                   : out.deadline ? (out.connected ? putgd::strings::storage::transport::no_reply_within_the_request() : putgd::strings::storage::transport::could_not_connect_within_the())
                                  : transportReason(failure);
    } else if (failure != QNetworkReply::NoError && !(out.status >= options_.errorStatus && int(failure) > 200 && failure != QNetworkReply::ContentReSendError &&
                                                     failure != QNetworkReply::ProtocolUnknownError && failure != QNetworkReply::ProtocolFailure)) {
        // A status that is not itself an error, ended by a transport error: not a whole reply.
        out.cut = true;
        out.detail = failure == QNetworkReply::ContentReSendError ? putgd::strings::storage::transport::incomplete_reply() : transportReason(failure);
    }
    reply->deleteLater();
    return out;
}

JsonReply sendJsonRequest(QNetworkAccessManager& nam, const QByteArray& verb, const QUrl& url,
                          const QList<QPair<QByteArray, QByteArray>>& headers, QIODevice* bodyDevice,
                          qint64 contentLength, int timeoutMs, bool (*isCancelled)(),
                          const std::function<void(qint64, qint64)>& uploadProgress, bool allowSafeRedirects) {
    constexpr qint64 maximumResponseBytes = 8 * 1024 * 1024;
    JsonReply out;
    if (isCancelled()) { out.aborted = true; return out; }

    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     allowSafeRedirects ? QNetworkRequest::NoLessSafeRedirectPolicy : QNetworkRequest::ManualRedirectPolicy);
    req.setAttribute(QNetworkRequest::Http2AllowedAttribute, true);
    req.setHeader(QNetworkRequest::UserAgentHeader, QByteArray("put.gd/") + QByteArray(putgd::buildVersion()));
    for (const auto& [k, v] : headers) req.setRawHeader(k, v);
    if (contentLength >= 0) {
        req.setHeader(QNetworkRequest::ContentLengthHeader, contentLength);
        if (bodyDevice && bodyDevice->isSequential())
            req.setAttribute(QNetworkRequest::DoNotBufferUploadDataAttribute, true);
    }

    QNetworkReply* reply = nullptr;
    if (verb == "GET") reply = nam.get(req);
    else if (verb == "POST") reply = bodyDevice ? nam.post(req, bodyDevice) : nam.post(req, QByteArray());
    else if (verb == "PUT") reply = bodyDevice ? nam.put(req, bodyDevice) : nam.put(req, QByteArray());
    else if (verb == "DELETE") reply = nam.deleteResource(req);
    else reply = nam.sendCustomRequest(req, verb, bodyDevice);

    QEventLoop loop;
    QTimer deadline;
    deadline.setSingleShot(true);
    QTimer poll;
    poll.setInterval(50);

    bool timedOut = false;
    bool overflow = false;
    QByteArray responseBody;

    QObject::connect(reply, &QNetworkReply::readyRead, &loop, [&] {
        const QByteArray chunk = reply->readAll();
        if (responseBody.size() + chunk.size() > maximumResponseBytes) {
            overflow = true;
            reply->abort();
            return;
        }
        responseBody.append(chunk);
    });
    if (uploadProgress) {
        QObject::connect(reply, &QNetworkReply::uploadProgress, &loop, [&](qint64 sent, qint64 total) {
            deadline.start(qMax(15000, timeoutMs));
            uploadProgress(sent, total);
        });
    }
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QObject::connect(&deadline, &QTimer::timeout, &loop, [&] {
        timedOut = true;
        reply->abort();
    });
    QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
        if (isCancelled()) {
            out.aborted = true;
            reply->abort();
        }
    });

    deadline.start(qMax(5000, timeoutMs));
    poll.start();
    if (!reply->isFinished()) loop.exec();
    poll.stop();
    deadline.stop();

    if (!overflow) responseBody.append(reply->readAll());
    out.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    out.location = QString::fromUtf8(reply->rawHeader("Location"));
    out.range = QString::fromUtf8(reply->rawHeader("Range"));
    out.retryAfter = QString::fromUtf8(reply->rawHeader("Retry-After")).trimmed();
    out.finalUrl = reply->url();
    out.body = responseBody;

    if (overflow) {
        out.transport = true;
        out.detail = putgd::strings::storage::common::response_exceeded_size_limit();
    } else if (out.aborted) {
        out.detail = putgd::strings::storage::common::cancelled();
    } else if (timedOut) {
        out.transport = true;
        out.detail = putgd::strings::storage::common::request_timed_out();
    } else if (out.status == 0) {
        out.transport = true;
        out.detail = transportReason(reply->error());
    }

    if (!out.body.isEmpty() && out.body.trimmed().startsWith('{')) {
        QJsonParseError pe;
        const auto doc = QJsonDocument::fromJson(out.body, &pe);
        if (pe.error == QJsonParseError::NoError && doc.isObject()) out.json = doc.object();
    }
    reply->deleteLater();
    return out;
}
}

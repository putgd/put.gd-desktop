#include "OAuthLoopback.h"
#include "putgd/strings/storage.h"
#include <QElapsedTimer>
#include <QHostAddress>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrl>
#include <QUrlQuery>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <memory>

namespace putgd::worker::oauth {
void cleanse(QString& s) {
    if (!s.isEmpty()) {
        OPENSSL_cleanse(s.data(), size_t(s.size()) * sizeof(QChar));
        s.clear();
    }
}

void cleanse(QByteArray& b) {
    if (!b.isEmpty()) {
        OPENSSL_cleanse(b.data(), size_t(b.size()));
        b.clear();
    }
}

std::optional<QString> randomBase64Url(int byteCount) {
    QByteArray buf(byteCount, Qt::Uninitialized);
    if (RAND_bytes(reinterpret_cast<unsigned char*>(buf.data()), byteCount) != 1) {
        cleanse(buf);
        return std::nullopt;
    }
    QString encoded = QString::fromLatin1(buf.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
    cleanse(buf);
    return encoded;
}

QByteArray formEncode(const QList<QPair<QString, QString>>& fields) {
    QByteArray out;
    for (int i = 0; i < fields.size(); ++i) {
        if (i > 0) out.append('&');
        out.append(QUrl::toPercentEncoding(fields[i].first));
        out.append('=');
        out.append(QUrl::toPercentEncoding(fields[i].second));
    }
    return out;
}

namespace {
constexpr int maxLoopbackRequests = 32;
constexpr int maxLoopbackHeaderBytes = 16 * 1024;
constexpr int signInTimeoutMs = 20 * 60 * 1000;

bool constantTimeEquals(const QByteArray& a, const QByteArray& b) {
    return a.size() == b.size() && !a.isEmpty() && CRYPTO_memcmp(a.constData(), b.constData(), size_t(a.size())) == 0;
}

void sendHttpHtml(QTcpSocket* socket, int status, const QByteArray& reason, const QByteArray& htmlBody) {
    QByteArray resp;
    resp.append("HTTP/1.1 " + QByteArray::number(status) + " " + reason + "\r\n");
    resp.append("Content-Type: text/html; charset=utf-8\r\n");
    resp.append("Content-Length: " + QByteArray::number(htmlBody.size()) + "\r\n");
    resp.append("Cache-Control: no-store\r\n");
    resp.append("Referrer-Policy: no-referrer\r\n");
    resp.append("Content-Security-Policy: default-src 'none'\r\n");
    resp.append("Connection: close\r\n\r\n");
    resp.append(htmlBody);
    socket->write(resp);
    socket->flush();
    socket->waitForBytesWritten(2000);
    socket->disconnectFromHost();
}

QByteArray minimalHtmlPage(const QString& title, const QString& heading, const QString& body) {
    const QString html = QStringLiteral(
        "<!doctype html><html><head><meta charset=\"utf-8\"><title>%1</title></head>"
        "<body style=\"font-family:system-ui,sans-serif;max-width:460px;margin:48px auto;padding:0 16px;color:#1f2328\">"
        "<h2 style=\"font-size:18px;margin-bottom:8px\">%2</h2><p style=\"color:#59636e\">%3</p></body></html>")
        .arg(title.toHtmlEscaped(), heading.toHtmlEscaped(), body.toHtmlEscaped());
    return html.toUtf8();
}
}

QString waitForCode(QTcpServer& server, const QString& expectedState, bool (*isCancelled)(),
                    const CallbackMessages& messages, Error& error) {
    const quint16 port = server.serverPort();
    const QByteArray expectedHostIp = QStringLiteral("127.0.0.1:%1").arg(port).toLatin1();
    const QByteArray expectedHostLocal = QStringLiteral("localhost:%1").arg(port).toLatin1();
    QString authCode;
    QString oauthError;
    bool gotValidCallback = false;
    int requestCount = 0;

    QElapsedTimer totalTimer;
    totalTimer.start();

    while (!gotValidCallback) {
        if (isCancelled()) {
            server.close();
            error = messages.cancelled;
            return {};
        }
        if (totalTimer.elapsed() >= signInTimeoutMs) {
            server.close();
            error = messages.timedOut;
            return {};
        }
        if (!server.waitForNewConnection(100)) continue;
        while (server.hasPendingConnections()) {
            std::unique_ptr<QTcpSocket> sock(server.nextPendingConnection());
            if (!sock) continue;
            if (!sock->peerAddress().isLoopback()) {
                sock->abort();
                continue;
            }
            if (++requestCount > maxLoopbackRequests) {
                sendHttpHtml(sock.get(), 429, "Too Many Requests",
                             minimalHtmlPage(QStringLiteral("put.gd"), putgd::strings::storage::common::rate_limited(),
                                             putgd::strings::storage::common::restart_sign_in()));
                server.close();
                error = messages.tooManyRequests;
                return {};
            }

            QByteArray rawReq;
            QElapsedTimer readClock;
            readClock.start();
            while (!rawReq.contains("\r\n\r\n") && rawReq.size() < maxLoopbackHeaderBytes && readClock.elapsed() < 5000) {
                if (sock->bytesAvailable() > 0 || sock->waitForReadyRead(100)) {
                    rawReq.append(sock->read(maxLoopbackHeaderBytes - rawReq.size()));
                }
                if (sock->state() != QAbstractSocket::ConnectedState || isCancelled()) break;
            }
            const int headerEnd = rawReq.indexOf("\r\n\r\n");
            if (headerEnd < 0) {
                sendHttpHtml(sock.get(), 400, "Bad Request",
                             minimalHtmlPage(QStringLiteral("put.gd"), putgd::strings::storage::common::invalid_request(),
                                             putgd::strings::storage::common::to_put_gd_to_finish()));
                continue;
            }
            const QList<QByteArray> lines = rawReq.left(headerEnd).split('\n');
            if (lines.isEmpty()) {
                sendHttpHtml(sock.get(), 400, "Bad Request",
                             minimalHtmlPage(QStringLiteral("put.gd"), putgd::strings::storage::common::invalid_request(),
                                             putgd::strings::storage::common::to_put_gd_to_finish()));
                continue;
            }
            const QList<QByteArray> parts = lines.first().trimmed().split(' ');
            if (parts.size() != 3 || !parts[2].startsWith("HTTP/1.")) {
                sendHttpHtml(sock.get(), 400, "Bad Request",
                             minimalHtmlPage(QStringLiteral("put.gd"), putgd::strings::storage::common::invalid_request(),
                                             putgd::strings::storage::common::to_put_gd_to_finish()));
                continue;
            }
            if (parts[0] != "GET") {
                sendHttpHtml(sock.get(), 405, "Method Not Allowed",
                             minimalHtmlPage(QStringLiteral("put.gd"), putgd::strings::storage::common::method_not_allowed(),
                                             putgd::strings::storage::common::to_put_gd_to_finish()));
                continue;
            }

            // Validate Host header strictly against our loopback listener.
            QByteArray hostHeader;
            int hostCount = 0;
            for (int i = 1; i < lines.size(); ++i) {
                const QByteArray line = lines[i].trimmed();
                const int colon = line.indexOf(':');
                if (colon > 0 && line.left(colon).trimmed().compare("Host", Qt::CaseInsensitive) == 0) {
                    hostHeader = line.mid(colon + 1).trimmed().toLower();
                    ++hostCount;
                }
            }
            if (hostCount != 1 || (hostHeader != expectedHostIp && hostHeader != expectedHostLocal)) {
                sendHttpHtml(sock.get(), 400, "Bad Request",
                             minimalHtmlPage(QStringLiteral("put.gd"), putgd::strings::storage::common::invalid_host(),
                                             putgd::strings::storage::common::to_put_gd_to_finish()));
                continue;
            }

            const QUrl reqUrl(QStringLiteral("http://127.0.0.1") + QString::fromUtf8(parts[1]), QUrl::StrictMode);
            if (!reqUrl.isValid() || reqUrl.path() != QLatin1String("/callback")) {
                sendHttpHtml(sock.get(), 404, "Not Found",
                             minimalHtmlPage(QStringLiteral("put.gd"), putgd::strings::storage::common::not_found(),
                                             putgd::strings::storage::common::to_put_gd_to_finish()));
                continue;
            }

            // Reject duplicate state, code, or error query parameters.
            const auto items = QUrlQuery(reqUrl).queryItems(QUrl::FullyDecoded);
            int stateCount = 0, codeCount = 0, errCount = 0;
            QString gotState, gotCode, gotErr;
            for (const auto& [k, v] : items) {
                if (k == QLatin1String("state")) { ++stateCount; gotState = v; }
                else if (k == QLatin1String("code")) { ++codeCount; gotCode = v; }
                else if (k == QLatin1String("error")) { ++errCount; gotErr = v; }
            }
            if (stateCount != 1 || codeCount > 1 || errCount > 1 ||
                !constantTimeEquals(gotState.toUtf8(), expectedState.toUtf8())) {
                // Keep listener alive on invalid state / stray local probes (RFC 8252).
                sendHttpHtml(sock.get(), 400, "Bad Request",
                             minimalHtmlPage(QStringLiteral("put.gd"), putgd::strings::storage::common::sign_in_check_failed(),
                                             putgd::strings::storage::common::sign_in_link_didnt_match()));
                continue;
            }

            // Valid single-use callback received: close listener immediately.
            server.close();
            gotValidCallback = true;

            if (errCount == 1 && !gotErr.isEmpty()) {
                oauthError = gotErr;
                sendHttpHtml(sock.get(), 200, "OK",
                             minimalHtmlPage(QStringLiteral("put.gd"), putgd::strings::storage::common::sign_in_not_completed(),
                                             messages.cancelledPage));
                break;
            }
            if (codeCount != 1 || gotCode.isEmpty()) {
                oauthError = QStringLiteral("missing_code");
                sendHttpHtml(sock.get(), 400, "Bad Request",
                             minimalHtmlPage(QStringLiteral("put.gd"), putgd::strings::storage::common::sign_in_incomplete(),
                                             messages.missingCodePage));
                break;
            }

            authCode = gotCode;
            sendHttpHtml(sock.get(), 200, "OK",
                         minimalHtmlPage(putgd::strings::storage::common::in_to_put_gd(),
                                         putgd::strings::storage::common::in_to_put_gd(),
                                         putgd::strings::storage::common::in_to_put_gd_you()));
            break;
        }
    }

    if (!oauthError.isEmpty()) {
        if (oauthError == QLatin1String("access_denied")) {
            error = messages.denied;
        } else {
            error = messages.failed;
            error.details["reason"] = oauthError;
        }
        return {};
    }

    return authCode;
}
}

#pragma once

#include "WorkerHttpBody.h"
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkCookieJar>
#include <QNetworkReply>
#include <QScopedValueRollback>
#include <atomic>
#include <functional>

namespace putgd::worker {
// A cookie jar that keeps nothing: every request goes out as from a fresh visitor.
class NoCookies final : public QNetworkCookieJar {
public:
    bool setCookiesFromUrl(const QList<QNetworkCookie>&, const QUrl&) override { return false; }
};

class CookieFreeManager final : public QNetworkAccessManager {
public:
    CookieFreeManager() { setCookieJar(new NoCookies); }
};

// Cancellation still arrives on stdin while the worker finishes cleanup.
class CancelShield {
public:
    explicit CancelShield(bool& shielded) : restore_(shielded, true) {}
private:
    QScopedValueRollback<bool> restore_;
};

enum class RangeParseStatus { Empty, Valid, Malformed, OutOfRange };
RangeParseStatus parseConfirmedOffset(const QString& rangeHeader, qint64 maxConfirmed, qint64& outOffset,
                                      Qt::CaseSensitivity sensitivity = Qt::CaseSensitive);
QString transportReason(QNetworkReply::NetworkError error);

struct HttpReply {
    int status = 0;          // HTTP status; 0 when no reply arrived
    QByteArray body;         // at most maximumReplyBytes
    QUrl location;           // Redirect target, never followed
    bool reached = false;    // the complete request was handed to the transport
    bool connected = false;  // the connection was up before the request ended
    bool stopped = false;    // cancelled
    bool deadline = false;   // past the connect or request deadline
    bool cut = false;        // a status arrived, but the reply ended early
    bool overflow = false;   // the reply was longer than put.gd keeps: what's kept isn't all of it
    QString detail;          // bounded transport description, never request data
    QString text() const { return QString::fromUtf8(body); }
};

// A single HTTP/1.1 request, with no redirects, cookie storage or replay.
// The caller decides how to interpret redirects and the response body.
class WorkerHttpClient {
public:
    struct Options {
        QByteArray accept;
        int errorStatus;
    };
    WorkerHttpClient(int connectMs, int requestMs, const std::atomic_bool& cancelled, Options options);
    HttpReply send(const QByteArray& verb, const QUrl& url, const QByteArray& contentType,
                   OneShotBody* body, const std::function<void(qint64)>& sent = {});
private:
    CookieFreeManager nam_;
    int connectMs_, requestMs_;
    const std::atomic_bool& cancelled_;
    Options options_;
};

// A JSON API exchange permits HTTP/2. Only a public link check may follow
// redirects. Upload progress renews the deadline when a callback is present.
struct JsonReply {
    int status = 0;
    QByteArray body;
    QJsonObject json;
    QString location;
    QString range;
    QString retryAfter;
    QUrl finalUrl;
    bool transport = false;
    bool aborted = false;
    QString detail;
    bool ok() const { return status >= 200 && status < 300; }
};

JsonReply sendJsonRequest(QNetworkAccessManager& nam, const QByteArray& verb, const QUrl& url,
                          const QList<QPair<QByteArray, QByteArray>>& headers, QIODevice* bodyDevice,
                          qint64 contentLength, int timeoutMs, bool (*isCancelled)(),
                          const std::function<void(qint64, qint64)>& uploadProgress, bool allowSafeRedirects);
}

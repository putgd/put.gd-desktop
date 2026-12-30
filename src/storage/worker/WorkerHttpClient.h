#pragma once

#include "WorkerHttpBody.h"
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkCookieJar>
#include <QNetworkReply>
#include <QScopedValueRollback>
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

// A JSON API exchange permits HTTP/2. Only a public link check may follow
// redirects. Upload progress renews the deadline when a callback is present.
struct JsonReply {
    int status = 0;
    QByteArray body;
    QJsonObject json;
    QString location;
    QString range;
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

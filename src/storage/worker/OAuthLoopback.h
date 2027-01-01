#pragma once

#include "core/Error.h"
#include <QByteArray>
#include <QList>
#include <QString>
#include <optional>

class QTcpServer;

namespace putgd::worker::oauth {
// Worker-only helpers for browser sign-in. The caller binds the provider's
// registered port (or an ephemeral port) before opening the browser.
void cleanse(QString&);
void cleanse(QByteArray&);
std::optional<QString> randomBase64Url(int byteCount);
QByteArray formEncode(const QList<QPair<QString, QString>>& fields);

struct CallbackMessages {
    QString cancelledPage;
    QString missingCodePage;
    Error cancelled;
    Error timedOut;
    Error tooManyRequests;
    Error denied;
    Error failed;
};

QString waitForCode(QTcpServer& server, const QString& expectedState, bool (*isCancelled)(),
                    const CallbackMessages& messages, Error& error);
}

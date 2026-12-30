#pragma once

#include <QUrl>
#include <QUrlQuery>

namespace putgd::worker::oauth {
// Qt Core only. The resident checks the address before opening the browser.
// All required values are non-empty. Ignore unrelated provider parameters.
inline QString requiredValue(const QUrlQuery& query, const QString& key) {
    const auto values = query.allQueryItemValues(key, QUrl::FullyDecoded);
    return values.size() == 1 ? values.first() : QString{};
}

inline bool validAuthorizationQuery(const QUrlQuery& query, const QString& scope, int minPort, int maxPort) {
    const QUrl redirect(requiredValue(query, QStringLiteral("redirect_uri")), QUrl::StrictMode);
    return redirect.isValid() && redirect.scheme() == QLatin1String("http") &&
           redirect.host() == QLatin1String("127.0.0.1") &&
           redirect.port() >= minPort && redirect.port() <= maxPort &&
           redirect.path() == QLatin1String("/callback") && redirect.userInfo().isEmpty() &&
           !redirect.hasQuery() && !redirect.hasFragment() &&
           requiredValue(query, QStringLiteral("response_type")) == QLatin1String("code") &&
           requiredValue(query, QStringLiteral("scope")) == scope &&
           requiredValue(query, QStringLiteral("code_challenge_method")) == QLatin1String("S256") &&
           !requiredValue(query, QStringLiteral("state")).isEmpty() &&
           !requiredValue(query, QStringLiteral("code_challenge")).isEmpty();
}
}

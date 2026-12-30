#pragma once

#include "core/Error.h"
#include <QString>
#include <utility>
#include <atomic>
#include <functional>
#include <memory>

namespace putgd {
class CredentialStore;
struct Destination;
struct Credentials;

// One table per provider, keyed by the existing keychain reference or session
// profile. It never holds tokens or changes how a session is stored.
class OAuthSessionCoordinator {
public:
    OAuthSessionCoordinator(CredentialStore& credentials, std::atomic_bool& stopping);
    static QString credentialKey(const Destination& destination);

    enum class Refresh { Acquired, SigningOut, Stopping, TimedOut };
    Refresh acquireRefresh(const QString& key);
    void releaseRefresh(const QString& key);

    // Providers choose the admission point. Any last binding check must run
    // under the same lock that excludes sign-out.
    enum class Admission { Admitted, SigningOut, Invalid };
    Admission admit(const QString& key, const std::function<bool()>& validate = {});
    void release(const QString& key);
    bool active(const QString& key) const;
    bool signingOut(const QString& key) const;
    std::shared_ptr<void> enterSignOut(const QString& key);
    bool waitForIdle(const QString& key, int timeoutMs);
    void wakeWaiters();

    // The provider verifies the returned generation against its own client
    // and account binding before it accepts a refreshed session.
    std::pair<Error, quint64> saveIfCurrent(const Destination& destination, quint64 expectedGen,
                                           Credentials merged, const QString& timeoutMessage,
                                           const QString& queueFailureMessage);

private:
    struct Table;
    std::shared_ptr<Table> table_;
    CredentialStore& credentials_;
    const std::atomic_bool& stopping_;
};
}

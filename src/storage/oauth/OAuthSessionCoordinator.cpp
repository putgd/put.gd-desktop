#include "OAuthSessionCoordinator.h"
#include "core/StorageReceipt.h"
#include "putgd/strings/storage.h"
#include "secrets/CredentialStore.h"
#include <QCoreApplication>
#include <QEventLoop>
#include <QHash>
#include <QPointer>
#include <QThread>
#include <QTimer>
#include <future>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace putgd {
struct OAuthSessionCoordinator::Table {
    struct Entry {
        bool refreshing = false;
        int admitted = 0;
        int signingOut = 0;
        bool active() const { return refreshing || admitted > 0; }
    };
    std::mutex mutex;
    std::condition_variable cv;
    QHash<QString, Entry> entries;

    void prune(const QString& key) {
        const auto it = entries.find(key);
        if (it != entries.end() && !it->active() && !it->signingOut) entries.erase(it);
    }
};

namespace {
// The store thread must keep processing queued keychain callbacks while
// another thread finishes saving credentials. Never pump events under lock.
template<class Predicate>
bool processUntil(std::unique_lock<std::mutex>& lock, std::chrono::milliseconds timeout, Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        lock.unlock();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(2);
        lock.lock();
    }
    return true;
}
}

OAuthSessionCoordinator::OAuthSessionCoordinator(CredentialStore& credentials, std::atomic_bool& stopping)
    : table_(std::make_shared<Table>()), credentials_(credentials), stopping_(stopping) {}

QString OAuthSessionCoordinator::credentialKey(const Destination& destination) {
    const auto mode = destination.credentialReference["mode"].toString();
    const auto ref = destination.credentialReference["reference"].toString();
    if (mode == QLatin1String("keychain") && !ref.isEmpty()) return QStringLiteral("keychain:") + ref;
    return QStringLiteral("session:") + destination.profileId;
}

OAuthSessionCoordinator::Refresh OAuthSessionCoordinator::acquireRefresh(const QString& key) {
    const auto ready = [this, &key] {
        const auto it = table_->entries.constFind(key);
        return stopping_.load() || it == table_->entries.cend() || it->signingOut || !it->refreshing;
    };
    std::unique_lock lock(table_->mutex);
    if (QThread::currentThread() == credentials_.thread()) {
        if (!processUntil(lock, std::chrono::seconds(20), ready)) return Refresh::TimedOut;
    } else {
        table_->cv.wait(lock, ready);
    }
    if (stopping_.load()) return Refresh::Stopping;
    auto& entry = table_->entries[key];
    if (entry.signingOut) return Refresh::SigningOut;
    entry.refreshing = true;
    return Refresh::Acquired;
}

void OAuthSessionCoordinator::releaseRefresh(const QString& key) {
    {
        std::lock_guard lock(table_->mutex);
        table_->entries[key].refreshing = false;
        table_->prune(key);
    }
    table_->cv.notify_all();
}

OAuthSessionCoordinator::Admission OAuthSessionCoordinator::admit(const QString& key, const std::function<bool()>& validate) {
    std::lock_guard lock(table_->mutex);
    const auto it = table_->entries.constFind(key);
    if (it != table_->entries.cend() && it->signingOut) return Admission::SigningOut;
    if (validate && !validate()) return Admission::Invalid;
    ++table_->entries[key].admitted;
    return Admission::Admitted;
}

void OAuthSessionCoordinator::release(const QString& key) {
    {
        std::lock_guard lock(table_->mutex);
        --table_->entries[key].admitted;
        table_->prune(key);
    }
    table_->cv.notify_all();
}

bool OAuthSessionCoordinator::active(const QString& key) const {
    std::lock_guard lock(table_->mutex);
    const auto it = table_->entries.constFind(key);
    return it != table_->entries.cend() && it->active();
}

bool OAuthSessionCoordinator::signingOut(const QString& key) const {
    std::lock_guard lock(table_->mutex);
    const auto it = table_->entries.constFind(key);
    return it != table_->entries.cend() && it->signingOut;
}

std::shared_ptr<void> OAuthSessionCoordinator::enterSignOut(const QString& key) {
    {
        std::lock_guard lock(table_->mutex);
        ++table_->entries[key].signingOut;
    }
    table_->cv.notify_all();
    // The last queued sign-out callback may outlive the provider.
    return std::shared_ptr<void>(nullptr, [table = table_, key](void*) {
        {
            std::lock_guard lock(table->mutex);
            --table->entries[key].signingOut;
            table->prune(key);
        }
        table->cv.notify_all();
    });
}

bool OAuthSessionCoordinator::waitForIdle(const QString& key, int timeoutMs) {
    const auto ready = [this, &key] {
        const auto it = table_->entries.constFind(key);
        return stopping_.load() || it == table_->entries.cend() || !it->active();
    };
    const auto timeout = std::chrono::milliseconds(timeoutMs);
    std::unique_lock lock(table_->mutex);
    if (QThread::currentThread() == credentials_.thread())
        processUntil(lock, timeout, ready);
    else
        table_->cv.wait_for(lock, timeout, ready);
    return !stopping_.load() && ready();
}

void OAuthSessionCoordinator::wakeWaiters() {
    std::lock_guard lock(table_->mutex);
    table_->cv.notify_all();
}

std::pair<Error, quint64> OAuthSessionCoordinator::saveIfCurrent(
    const Destination& destination, quint64 expectedGen, Credentials merged,
    const QString& timeoutMessage, const QString& queueFailureMessage) {
    const bool isSessionMode = destination.credentialReference["mode"].toString() == QLatin1String("session");
    Error saveErr;
    quint64 committedGen = 0;
    if (isSessionMode) {
        credentials_.updateIfGeneration(destination.profileId, destination.credentialReference, expectedGen,
                                        std::move(merged), [&saveErr, &committedGen](Error e, quint64 gen) {
                                            saveErr = std::move(e);
                                            committedGen = gen;
                                        });
    } else if (QThread::currentThread() == credentials_.thread()) {
        auto sharedErr = std::make_shared<Error>();
        auto sharedGen = std::make_shared<quint64>(0);
        auto completed = std::make_shared<bool>(false);
        auto loop = std::make_shared<QEventLoop>();
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, loop.get(), &QEventLoop::quit);
        timeout.start(15000);
        credentials_.updateIfGeneration(destination.profileId, destination.credentialReference, expectedGen,
                                        std::move(merged),
                                        [sharedErr, sharedGen, completed, loop](Error e, quint64 gen) {
                                            *sharedErr = std::move(e);
                                            *sharedGen = gen;
                                            *completed = true;
                                            if (loop->isRunning()) loop->quit();
                                        });
        if (!*completed) loop->exec();
        if (*completed) {
            saveErr = *sharedErr;
            committedGen = *sharedGen;
        } else {
            saveErr = {QStringLiteral("credential_store_unavailable"),
                       timeoutMessage, {}};
        }
    } else {
        auto done = std::make_shared<std::promise<std::pair<Error, quint64>>>();
        auto fut = done->get_future();
        QPointer<CredentialStore> guard(&credentials_);
        const auto profileId = destination.profileId;
        const auto reference = destination.credentialReference;
        const bool queued = QMetaObject::invokeMethod(
            &credentials_,
            [guard, profileId, reference, expectedGen, merged = std::move(merged), done]() mutable {
                if (!guard) {
                    done->set_value({{QStringLiteral("credential_store_unavailable"),
                                      putgd::strings::storage::common::credential_store_is_no_longer(), {}},
                                     0});
                    return;
                }
                guard->updateIfGeneration(profileId, reference, expectedGen, std::move(merged),
                                          [done](Error e, quint64 gen) { done->set_value({std::move(e), gen}); });
            },
            Qt::QueuedConnection);
        if (!queued) {
            saveErr = {QStringLiteral("credential_store_unavailable"),
                       queueFailureMessage, {}};
        } else if (fut.wait_for(std::chrono::seconds(15)) == std::future_status::ready) {
            auto [e, gen] = fut.get();
            saveErr = std::move(e);
            committedGen = gen;
        } else {
            saveErr = {QStringLiteral("credential_store_unavailable"),
                       timeoutMessage, {}};
        }
    }
    return {std::move(saveErr), committedGen};
}
}

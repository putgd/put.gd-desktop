#include "SftpProvider.h"
#include "storage/worker/HelperProcess.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <algorithm>
#include <future>
#include <thread>
#include "putgd/strings/storage.h"
namespace putgd {
namespace {
// A worker that answered within this long still has its minute left; its own idle exit is 60 s.
constexpr qint64 reuseWithinMs = 50000;
// Bounded idle pool per destination (matching maximumConcurrentRequests) and overall.
constexpr size_t maxIdlePerDestination = 4;
constexpr size_t maxTotalIdle = 16;
// Lowered concurrency limits (from transient capacity failures, single-worker auth, or
// extra-worker fallbacks) expire after this long so a temporary hiccup or config change does
// not pin SFTP to 1 worker until restart; expiry always re-probes with 1 connection first.
constexpr auto limitCooldown = std::chrono::minutes(5);
// Bounded key-state map: idle entries with no active/idle workers expire after keyStateIdleTtl,
// and least-recently-used inactive entries are pruned whenever keys_ exceeds maxKeyStates.
constexpr size_t maxKeyStates = 64;
constexpr auto keyStateIdleTtl = std::chrono::minutes(10);
bool isNonInteractivePoolAuth(const QString& mode) {
    return mode == QLatin1String("password") || mode == QLatin1String("local_key");
}
void wipeCredentials(Credentials& credential) {
    for (auto it = credential.values.begin(); it != credential.values.end(); ++it) {
        it.value().fill(QChar(0));
        it.value().clear();
    }
}
// The worker reports at least every 250 ms while a file moves and has a 120 s SFTP deadline.
constexpr qint64 silenceLimitMs = 200000;
// How long a cancelled request may take to finish before the helper is stopped: the worker's
// 20 s OPEN wait, 3 s on its own connection and a cleanup over a new one fit inside it (#1888).
constexpr qint64 cancelGraceMs = 45000;
// Quit waits at most this long, whatever a cancel already under way still has left.
constexpr qint64 quitGraceMs = 30000;
Error parseError(const QJsonObject& value) { return {value["code"].toString("sftp_failed"), value["message"].toString(putgd::strings::storage::sftp_provider::the_sftp_request_failed()), value["details"].toObject()}; }
// Only these methods sign in, so only they get the password and passphrase.
bool signsIn(const QString& method) {
    static const QStringList methods{"connect", "checkName", "upload", "stat", "reconcile", "remove", "createFolder", "testDestination"};
    return methods.contains(method);
}
// Short requests a person waits for: a big upload never holds them up (#4616).
bool goesAside(const QString& method) {
    return method == QLatin1String("stat") || method == QLatin1String("remove") || method == QLatin1String("createFolder") || method == QLatin1String("testDestination");
}
// What a recorded upload needs for the identity check before a deletion (#1871).
bool recordable(const QJsonObject& object) {
    // The worker's own rule: the recorded known_hosts lines are the identity; a display fingerprint
    // may be empty (a server known only through a certificate authority).
    for (const auto* key : {"path", "host", "user", "sha256"}) if (object[key].toString().isEmpty()) return false;
    for (const auto* key : {"port", "size", "mtime", "uid"}) if (!object[key].isDouble()) return false;
    return !object["knownHosts"].toArray().isEmpty();
}
}
struct SftpProvider::Session {
    HelperProcess process;
    QElapsedTimer idle;
};
SftpProvider::SftpProvider(CredentialStore& credentials, QString knownHostsFile) : credentials_(credentials), knownHosts_(std::move(knownHostsFile)) {
    // Idle workers end when their time is up, whether or not their destination is asked again.
    reaper_ = std::thread([this] {
        std::unique_lock lock(mutex_);
        while (!stopping_.load()) {
            wake_.wait_for(lock, std::chrono::seconds(10));
            for (auto it = idle_.begin(); it != idle_.end();) {
                auto& bucket = it->second;
                for (auto sit = bucket.begin(); sit != bucket.end();) {
                    if (stopping_.load() || (*sit)->idle.elapsed() >= reuseWithinMs || !(*sit)->process.running()) {
                        (*sit)->process.closeInput();
                        sit = bucket.erase(sit);
                    } else ++sit;
                }
                if (bucket.empty()) it = idle_.erase(it);
                else ++it;
            }
            if (!stopping_.load()) pruneKeysLocked(std::chrono::steady_clock::now());
        }
    });
}
void SftpProvider::refreshKeyLimitLocked(KeyState& ks, std::chrono::steady_clock::time_point now) {
    if (ks.limitUntil != std::chrono::steady_clock::time_point{} && now >= ks.limitUntil && ks.active == 0 && !ks.aside && !ks.probing) {
        ks.limitUntil = {};
        ks.probed = false;
        ks.maxConcurrent = 1;
        ks.asideRefused = false;
        ks.extraAuth.clear();
    }
}
void SftpProvider::pruneKeysLocked(std::chrono::steady_clock::time_point now) {
    for (auto it = keys_.begin(); it != keys_.end();) {
        refreshKeyLimitLocked(it->second, now);
        const bool hasIdle = idle_.find(it->first) != idle_.end();
        const bool busy = it->second.active > 0 || it->second.aside || it->second.probing || hasIdle;
        const bool hasActiveLimit = it->second.limitUntil != std::chrono::steady_clock::time_point{};
        if (!busy && !hasActiveLimit && it->second.lastUsed != std::chrono::steady_clock::time_point{} && (now - it->second.lastUsed) >= keyStateIdleTtl) {
            it = keys_.erase(it);
        } else {
            ++it;
        }
    }
    while (keys_.size() > maxKeyStates) {
        auto victim = keys_.end();
        for (auto it = keys_.begin(); it != keys_.end(); ++it) {
            const bool hasIdle = idle_.find(it->first) != idle_.end();
            if (it->second.active > 0 || it->second.aside || it->second.probing || hasIdle) continue;
            if (victim == keys_.end() || it->second.lastUsed < victim->second.lastUsed) victim = it;
        }
        if (victim == keys_.end()) break;
        keys_.erase(victim);
    }
}
void SftpProvider::shutdown() {
    std::lock_guard lock(mutex_);
    stopping_ = true;
    wake_.notify_all();
    poolCv_.notify_all();
}
SftpProvider::~SftpProvider() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        wake_.notify_all();
        poolCv_.notify_all();
    }
    // Every thread this provider started ends before its state goes: anticipations see
    // stopping_ and stop their worker at once.
    if (reaper_.joinable()) reaper_.join();
    std::vector<Anticipation> threads;
    {
        std::lock_guard lock(mutex_);
        threads = std::move(anticipations_);
    }
    for (auto& entry : threads) if (entry.thread.joinable()) entry.thread.join();
    std::lock_guard lock(mutex_);
    for (auto& [key, bucket] : idle_)
        for (auto& session : bucket) session->process.closeInput();
    idle_.clear();
}
QString SftpProvider::workerPath() {
    const auto app = QDir::cleanPath(QCoreApplication::applicationDirPath());
#ifdef PUTGD_SFTP_BUILD_APP_DIR
    if (app == QString::fromUtf8(PUTGD_SFTP_BUILD_APP_DIR)) return QString::fromUtf8(PUTGD_SFTP_WORKER_PATH);
#endif
    return QDir(app).absoluteFilePath(sftp::workerName);
}
QJsonObject SftpProvider::diagnostics() const {
    std::lock_guard lock(mutex_);
    int idleCount = 0;
    for (const auto& [key, bucket] : idle_) idleCount += int(bucket.size());
    return {{"activeRequests", active_.load()}, {"idleSessions", idleCount}, {"protocolVersion", 1}};
}
ProviderCapabilities SftpProvider::receiptCapabilities(const StorageReceipt& receipt) const {
    auto caps = capabilities(receipt.destination);
    // A record without the server's identity and the file's size, time, owner and hash can't be
    // checked before a deletion, so it can't be deleted.
    if (!recordable(receipt.objectReference)) {
        caps.remove = false;
        caps.removeUnavailable = putgd::strings::storage::sftp_provider::uploads_record_lacks_the_server();
    }
    return caps;
}
ProviderCapabilities SftpProvider::capabilities(const Destination& destination) const {
    ProviderCapabilities caps;
    caps.conditionalCreate = true;  // the final name opens with CREAT|EXCL
    caps.conditionalDelete = true;  // after the identity check below; see deletionEffect
    caps.stat = true;
    caps.remove = true;
    caps.urls = destination.settings["publicUrlBase"].isString();
    caps.maximumNameBytes = 255;
    if (caps.urls) caps.encryptUnavailable.clear();
    else caps.encryptUnavailable = putgd::strings::storage::sftp_provider::encrypted_links_need_a_link();
    caps.encryptSplit = caps.urls;
    if (caps.urls) caps.pageUnavailable.clear();
    else caps.pageUnavailable = putgd::strings::storage::sftp_provider::albums_need_a_link_address();
    caps.deletionEffect = putgd::strings::storage::sftp_provider::deletes_the_file_after_checking();
    return caps;
}
QJsonObject SftpProvider::diagnosticSettings(const QJsonObject& settings) const {
    // The server, user, folder and link name private machines and people: a package says only whether each is set.
    QJsonObject out;
    for (const auto& key : {"server", "user", "folder"}) out[key] = settings[key].toString().isEmpty() ? QString() : QStringLiteral("(set)");
    out["publicUrlBase"] = settings["publicUrlBase"].isString() ? QJsonValue(QStringLiteral("(set)")) : QJsonValue(QJsonValue::Null);
    out["hostKeyFingerprint"] = settings["hostKeyFingerprint"];
    // A key file's path names its owner's home: only whether one is chosen (#1892).
    out["keyFile"] = sftp::keyFile(settings).isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(QStringLiteral("(set)"));
    return out;
}
QString SftpProvider::serializationKey(const Destination& destination, const QJsonObject& object, const QString& candidate) const {
    const auto& s = destination.settings;
    // The server ssh resolved and the folder's canonical path, as the name check and the receipt
    // record them: the same file has the same key however the destination names it.
    if (object["path"].isString() && object["host"].isString())
        return object["host"].toString() + "|" + QString::number(object["port"].toInt()) + "|" + object["user"].toString() + "|" + object["path"].toString();
    if (object["path"].isString()) return s["server"].toString() + "|" + s["user"].toString() + "|" + object["path"].toString();
    return s["server"].toString() + "|" + s["user"].toString() + "|" + sftp::remoteFolder(s["folder"].toString()) + "/" + candidate;
}
Error SftpProvider::validateSettings(const QJsonObject& settings) const { return sftp::validate(settings, false); }
QString SftpProvider::sessionKey(const Destination& destination) const {
    auto credential = credentials_.cached(destination.profileId, destination.credentialReference);
    const auto gen = credential ? QString::number(credential->generation) : QString();
    if (credential) wipeCredentials(*credential);
    const auto material = QJsonDocument(QJsonObject{{"profile", destination.profileId}, {"settings", destination.settings}, {"credentials", destination.credentialReference},
                                                    {"generation", gen}}).toJson(QJsonDocument::Compact);
    return QString::fromLatin1(QCryptographicHash::hash(material, QCryptographicHash::Sha256).toHex());
}
std::unique_ptr<SftpProvider::Session> SftpProvider::take(const QString& key) {
    const auto k = key.toStdString();
    while (true) {
        std::unique_ptr<Session> found;
        {
            std::lock_guard lock(mutex_);
            const auto it = idle_.find(k);
            if (it == idle_.end() || it->second.empty()) return {};
            found = std::move(it->second.back());
            it->second.pop_back();
            if (it->second.empty()) idle_.erase(it);
        }
        if (found->idle.elapsed() < reuseWithinMs && found->process.running()) return found;
        retire(std::move(found));
    }
}
void SftpProvider::park(const QString& key, std::unique_ptr<Session> session) {
    session->idle.restart();
    std::vector<std::unique_ptr<Session>> toRetire;
    {
        std::lock_guard lock(mutex_);
        if (!stopping_.load()) {
            const auto k = key.toStdString();
            const auto now = std::chrono::steady_clock::now();
            size_t cap = maxIdlePerDestination;
            if (const auto kit = keys_.find(k); kit != keys_.end()) {
                refreshKeyLimitLocked(kit->second, now);
                kit->second.lastUsed = now;
                cap = size_t(std::clamp(kit->second.maxConcurrent, 1, int(maxIdlePerDestination)));
            }
            auto& bucket = idle_[k];
            bucket.push_back(std::move(session));
            while (bucket.size() > cap) {
                toRetire.push_back(std::move(bucket.front()));
                bucket.pop_front();
            }
            size_t total = 0;
            for (const auto& [bk, b] : idle_) total += b.size();
            while (total > maxTotalIdle) {
                auto oldest = idle_.end();
                qint64 oldestElapsed = -1;
                for (auto it = idle_.begin(); it != idle_.end(); ++it) {
                    if (it->second.empty()) continue;
                    const auto elapsed = it->second.front()->idle.elapsed();
                    if (oldest == idle_.end() || elapsed > oldestElapsed) {
                        oldest = it;
                        oldestElapsed = elapsed;
                    }
                }
                if (oldest == idle_.end()) break;
                toRetire.push_back(std::move(oldest->second.front()));
                oldest->second.pop_front();
                if (oldest->second.empty()) idle_.erase(oldest);
                --total;
            }
        } else toRetire.push_back(std::move(session));
    }
    for (auto& old : toRetire) retire(std::move(old));
}
void SftpProvider::retire(std::unique_ptr<Session> session) {
    // Its stdin closes; the worker ends its ssh connection and exits on its own.
    if (session) session->process.closeInput();
}
std::shared_ptr<void> SftpProvider::anticipate(const Destination& destination) {
    if (stopping_.load() || sftp::validate(destination.settings, true)) return {};
    std::vector<Anticipation> finished;
    {
        std::lock_guard lock(mutex_);
        const auto k = sessionKey(destination).toStdString();
        const auto it = idle_.find(k);
        const auto kit = keys_.find(k);
        if (stopping_.load() || (it != idle_.end() && !it->second.empty()) ||
            (kit != keys_.end() && (kit->second.active > 0 || kit->second.aside || kit->second.probing)))
            return {};
        // Threads that are done are joined here, so none is ever left behind.
        for (auto it = anticipations_.begin(); it != anticipations_.end();)
            if (it->done->load()) { finished.push_back(std::move(*it)); it = anticipations_.erase(it); } else ++it;
        if (anticipations_.size() >= 8) return {};
        auto done = std::make_shared<std::atomic_bool>(false);
        // Connects ahead of the requests an action is about to make; the connected worker waits
        // in the pool for them, and ends itself after a minute if none comes.
        anticipations_.push_back({std::thread([this, destination, done] {
                                      Error ignored;
                                      call("connect", destination, {}, ignored);
                                      *done = true;
                                  }),
                                  done});
    }
    for (auto& entry : finished) entry.thread.join();
    return {};
}
QJsonObject SftpProvider::call(const QString& method, const Destination& destination, QJsonObject params, Error& error, bool* uncertain,
                               std::shared_ptr<std::atomic_bool> cancellation, std::function<void(const UploadProgress&)> progress, DurableCheckpoint checkpoint,
                               std::shared_ptr<std::atomic_bool> kill, std::function<void(const QString&)> notice, const Credentials* overrideCredentials) {
    if (uncertain) *uncertain = false;
    if (stopping_.load()) { error = {"operation_cancelled", putgd::strings::storage::common::put_gd_is_closing_so(), {}}; return {}; }
    if (auto e = sftp::validate(destination.settings, false)) { error = e; return {}; }
    params["schemaVersion"] = 1;
    params["method"] = method;
    params["destination"] = destination.toJson();
    params["knownHostsFile"] = knownHosts_;
    // Settings' address check learns only whether a password is set; signing-in secrets are
    // loaded right when serializing each attempt and cleared immediately afterwards.
    if (method == QLatin1String("inspect")) {
        auto credential = overrideCredentials ? std::optional<Credentials>(*overrideCredentials) : credentials_.cached(destination.profileId, destination.credentialReference);
        params["passwordSet"] = credential && !credential->values.value(sftp::passwordKey()).isEmpty();
        if (credential) wipeCredentials(*credential);
    }
    ++active_;
    struct Release { std::atomic_int& count; ~Release() { --count; } } release{active_};
    const bool pooled = !overrideCredentials && signsIn(method);
    const auto key = overrideCredentials ? QString() : sessionKey(destination);
    const auto k = key.toStdString();
    const bool uploads = method == QLatin1String("upload");
    const bool mutation = method == QLatin1String("upload") || method == QLatin1String("remove") || method == QLatin1String("testDestination") ||
                          method == QLatin1String("createFolder");

    bool fromConnectFallback = false;
    Error fallbackError;
    for (int attempt = 0; attempt < 2; ++attempt) {
        error = {};
        if (uncertain) *uncertain = false;
        bool holdsSlot = false;
        bool isAside = false;
        bool isProber = false;
        QString extraAuth;
        auto releaseSlot = [&] {
            if (!holdsSlot && !isAside) return;
            {
                std::lock_guard lock(mutex_);
                if (const auto it = keys_.find(k); it != keys_.end()) {
                    if (isProber) it->second.probing = false;
                    if (isAside) it->second.aside = false;
                    else if (it->second.active > 0) --it->second.active;
                    if (holdsSlot && uploads && it->second.uploading > 0) --it->second.uploading;
                    it->second.lastUsed = std::chrono::steady_clock::now();
                }
            }
            holdsSlot = false;
            isAside = false;
            isProber = false;
            poolCv_.notify_all();
        };
        struct SlotGuard {
            decltype(releaseSlot)& fn;
            ~SlotGuard() { fn(); }
        } slotGuard{releaseSlot};

        if (pooled) {
            std::unique_lock lock(mutex_);
            while (true) {
                if (stopping_.load()) {
                    error = {"operation_cancelled", putgd::strings::storage::common::put_gd_is_closing_so(), {}};
                    return {};
                }
                if (kill && kill->load()) {
                    error = {"sftp_transport_unknown", putgd::strings::storage::sftp_provider::put_gd_quit_the_sftp(), {{"reason", "quit"}}};
                    return {};
                }
                if (cancellation && cancellation->load()) {
                    error = {"cancelled", putgd::strings::storage::sftp::cancelled(), {}};
                    return {};
                }
                const auto now = std::chrono::steady_clock::now();
                if (keys_.size() >= maxKeyStates && keys_.find(k) == keys_.end()) pruneKeysLocked(now);
                auto& ks = keys_[k];
                refreshKeyLimitLocked(ks, now);
                ks.lastUsed = now;
                if (!ks.probed) {
                    if (!ks.probing && ks.active == 0) {
                        ks.probing = true;
                        ks.active = 1;
                        holdsSlot = true;
                        isProber = true;
                        break;
                    }
                } else if (ks.active < ks.maxConcurrent) {
                    ++ks.active;
                    holdsSlot = true;
                    if (ks.active > 1) extraAuth = ks.extraAuth;
                    break;
                } else if (ks.uploading > 0 && !ks.aside && !ks.asideRefused && goesAside(method) && !fromConnectFallback) {
                    // Parked afterwards, so the next deletion reuses this sign-in.
                    ks.aside = true;
                    isAside = true;
                    extraAuth = ks.extraAuth;
                    break;
                }
                poolCv_.wait_for(lock, std::chrono::milliseconds(50));
            }
            if (uploads) ++keys_[k].uploading;
        }

        const auto id = ++nextId_;
        auto session = overrideCredentials ? std::unique_ptr<Session>{} : take(key);
        if (fromConnectFallback && !session) {
            error = fallbackError;
            return {};
        }
        const bool reusedWarm = session != nullptr;
        if (!session) {
            session = std::make_unique<Session>();
            if (!session->process.start(workerPath(), {"--session"}, QProcessEnvironment::systemEnvironment())) {
                error = {"sftp_worker_start", putgd::strings::storage::sftp_provider::couldnt_start_the_sftp_helper(), {}};
                return {};
            }
        }
        QByteArray bytes;
        {
            QJsonObject wire = params;
            wire["id"] = double(id);
            if (!extraAuth.isEmpty()) wire["extraAuth"] = extraAuth;
            // A keychain destination whose secrets aren't loaded still signs in with the agent and key files.
            if (signsIn(method)) {
                auto credential = overrideCredentials ? std::optional<Credentials>(*overrideCredentials)
                                                      : credentials_.cached(destination.profileId, destination.credentialReference);
                QJsonObject creds{{sftp::passwordKey(), credential ? credential->values.value(sftp::passwordKey()) : QString()},
                                  {sftp::passphraseKey(), credential ? credential->values.value(sftp::passphraseKey()) : QString()}};
                wire["credentials"] = creds;
                creds = {};
                if (credential) wipeCredentials(*credential);
            }
            bytes = QJsonDocument(wire).toJson(QJsonDocument::Compact);
            wire = {};
        }
        bytes.append('\n');
        const auto written = session->process.write(bytes, 10000);
        bytes.fill('\0');
        if (written != bytes.size()) {
            retire(std::move(session));
            if (reusedWarm && attempt == 0 && !stopping_.load() && !(cancellation && cancellation->load()) && !(kill && kill->load())) continue;
            error = {"sftp_worker_start", putgd::strings::storage::sftp_provider::the_sftp_helper_didnt_accept(), {}};
            return {};
        }
        QByteArray pending;
        QJsonObject final;
        bool got = false, cancelSent = false, broken = false, seenAnyEvent = false, seenConnected = false;
        QElapsedTimer silence, cancelClock, quitClock;
        silence.start();
        QString journaled;  // the path the worker's last checkpoint named: an unknown outcome reports it
        const auto withPath = [&journaled](Error e) { if (!journaled.isEmpty()) e.details["path"] = journaled; return e; };
        while (!got) {
            // The provider is going away: the helper is stopped at once, not asked.
            if (stopping_.load() && method == QLatin1String("connect")) {
                session->process.kill();
                error = {"operation_cancelled", putgd::strings::storage::common::put_gd_is_closing_so(), {}};
                return {};
            }
            if (stopping_.load() && !quitClock.isValid()) quitClock.start();
            if ((kill && kill->load()) || (quitClock.isValid() && quitClock.elapsed() > quitGraceMs)) {
                session->process.kill();
                error = withPath({"sftp_transport_unknown", putgd::strings::storage::sftp_provider::put_gd_quit_the_sftp(), {{"reason", "quit"}}});
                if (uncertain) *uncertain = mutation;
                return {};
            }
            if (!cancelSent && (stopping_.load() || (cancellation && cancellation->load()))) {
                session->process.write("{\"cancel\":" + QByteArray::number(id) + "}\n", 2000);
                cancelSent = true;
                cancelClock.start();
            }
            if ((cancelSent && cancelClock.elapsed() > cancelGraceMs) || silence.elapsed() > silenceLimitMs) {
                session->process.kill();
                error = withPath({"sftp_transport_unknown", putgd::strings::storage::sftp_provider::the_sftp_helper_stopped_responding(), {{"reason", cancelSent ? "cancelled" : "deadline"}}});
                if (uncertain) *uncertain = mutation;
                return {};
            }
            if (!session->process.waitForReadable(100) && !session->process.outputOpen()) { broken = true; break; }
            const auto chunk = session->process.read(1024 * 1024);
            if (!chunk.isEmpty()) silence.restart();
            else if (!session->process.outputOpen()) { broken = true; break; }
            pending += chunk;
            if (pending.size() > 8 * 1024 * 1024) { broken = true; break; }
            while (pending.contains('\n') && !got) {
                const auto line = pending.left(pending.indexOf('\n'));
                pending.remove(0, line.size() + 1);
                const auto value = QJsonDocument::fromJson(line).object();
                if (qint64(value["id"].toDouble()) != id) continue;
                if (value["event"] == "progress") {
                    seenAnyEvent = true;
                    auto fields = value;
                    fields.remove("event");
                    fields.remove("id");
                    if (const auto report = UploadProgress::fromJson(fields); report && progress) progress(*report);
                    continue;
                }
                if (value["event"] == "notice") {
                    seenAnyEvent = true;
                    if (pooled && value["notice"].toString() == QLatin1String("touch")) {
                        std::lock_guard lock(mutex_);
                        const auto now = std::chrono::steady_clock::now();
                        auto& ks = keys_[k];
                        ks.maxConcurrent = 1;
                        ks.extraAuth.clear();
                        ks.limitUntil = now + limitCooldown;
                        ks.lastUsed = now;
                    }
                    if (notice) notice(value["message"].toString().left(200));
                    continue;
                }
                if (value["event"] == "connected") {
                    seenAnyEvent = true;
                    seenConnected = true;
                    if (pooled) {
                        const auto poolAuth = value["poolAuth"].toString();
                        const bool nonInteractive = isNonInteractivePoolAuth(poolAuth);
                        {
                            std::lock_guard lock(mutex_);
                            const auto now = std::chrono::steady_clock::now();
                            auto& ks = keys_[k];
                            ks.probed = true;
                            ks.lastUsed = now;
                            if (isProber) { ks.probing = false; isProber = false; }
                            if (nonInteractive && ks.limitUntil == std::chrono::steady_clock::time_point{}) {
                                ks.maxConcurrent = 4;
                                ks.extraAuth = poolAuth;
                            } else {
                                ks.maxConcurrent = 1;
                                ks.extraAuth.clear();
                                if (!nonInteractive && ks.limitUntil == std::chrono::steady_clock::time_point{})
                                    ks.limitUntil = now + limitCooldown;
                            }
                        }
                        poolCv_.notify_all();
                    }
                    continue;
                }
                if (value["event"] == "checkpoint") {
                    seenAnyEvent = true;
                    if (const auto at = value["journal"].toObject()["path"].toString(); !at.isEmpty()) journaled = at;
                    Error saved;
                    if (checkpoint) {
                        auto promise = std::make_shared<std::promise<Error>>();
                        auto future = promise->get_future();
                        checkpoint(value["journal"].toObject(), [promise](Error e) { promise->set_value(e); });
                        saved = future.get();
                    } else saved = {"checkpoint_failed", putgd::strings::storage::sftp_provider::request_keeps_no_journal(), {}};
                    QJsonObject ack{{"ack", !saved}, {"id", double(id)}};
                    if (saved) ack["error"] = QJsonObject{{"code", saved.code}, {"message", saved.message}};
                    session->process.write(QJsonDocument(ack).toJson(QJsonDocument::Compact) + '\n', 5000);
                    continue;
                }
                if (!value["ok"].isBool()) { broken = true; break; }
                final = value;
                got = true;
            }
            if (broken) break;
        }
        if (!got) {
            retire(std::move(session));
            if (reusedWarm && attempt == 0 && !seenAnyEvent && !cancelSent && journaled.isEmpty() &&
                !stopping_.load() && !(cancellation && cancellation->load()) && !(kill && kill->load())) {
                continue;
            }
            error = withPath({"sftp_transport_unknown", putgd::strings::storage::sftp_provider::the_sftp_helper_exited_without(), {}});
            if (uncertain) *uncertain = mutation;
            return {};
        }
        const bool ok = final["ok"].toBool();
        const bool connectFailed = !ok && final["connectFailed"].toBool();
        if (ok && pooled && final.contains("poolAuth")) {
            const auto poolAuth = final["poolAuth"].toString();
            const bool nonInteractive = isNonInteractivePoolAuth(poolAuth);
            {
                std::lock_guard lock(mutex_);
                const auto now = std::chrono::steady_clock::now();
                auto& ks = keys_[k];
                ks.probed = true;
                ks.lastUsed = now;
                if (isProber) { ks.probing = false; isProber = false; }
                if (!nonInteractive) {
                    ks.maxConcurrent = 1;
                    ks.extraAuth.clear();
                    if (ks.limitUntil == std::chrono::steady_clock::time_point{}) ks.limitUntil = now + limitCooldown;
                }
            }
            poolCv_.notify_all();
        }
        if (!ok) {
            error = parseError(final["error"].toObject());
            const bool finalUncertain = final["uncertain"].toBool();
            // If an extra (>1) concurrent worker failed during SSH connect while another worker
            // for this destination is already active or warm, cap concurrency at 1 (with a bounded
            // cooldown) and fall back to reusing the existing warm worker instead of failing the
            // request. This handles server session caps (MaxStartups/MaxSessions) and servers
            // (such as publickey,password 2FA) that reject the locked non-interactive extra mode.
            const bool authFallbackCode = error.code == QLatin1String("ssh_auth_failed") ||
                                          error.code == QLatin1String("ssh_needs_one_time_code");
            const bool capacityCode = error.code == QLatin1String("ssh_connection_refused") ||
                                      error.code == QLatin1String("ssh_connection_timeout") ||
                                      error.code == QLatin1String("ssh_failed") ||
                                      error.code == QLatin1String("ssh_no_sftp") ||
                                      error.code == QLatin1String("sftp_connection_lost");
            bool fallback = false;
            // A deletion saves its intent before it connects, so its journal says nothing about the server.
            const bool untouched = journaled.isEmpty() || method == QLatin1String("remove");
            if (pooled && connectFailed && !seenConnected &&
                (capacityCode || authFallbackCode) && !cancelSent && untouched && !finalUncertain &&
                !stopping_.load() && !(cancellation && cancellation->load()) && !(kill && kill->load())) {
                std::lock_guard lock(mutex_);
                const auto kit = keys_.find(k);
                const bool otherActive = kit != keys_.end() && kit->second.active > (isAside ? 0 : 1);
                const auto iit = idle_.find(k);
                const bool warmIdle = iit != idle_.end() && !iit->second.empty();
                // A refused agent key (the person said no) is final: waiting wouldn't change the answer.
                const bool refused = isAside && authFallbackCode && extraAuth.isEmpty();
                const bool canFallback = attempt == 0 && !refused && (!reusedWarm || !extraAuth.isEmpty()) && (otherActive || warmIdle);
                if (canFallback) {
                    if (kit != keys_.end()) {
                        const auto now = std::chrono::steady_clock::now();
                        kit->second.probed = true;
                        kit->second.maxConcurrent = 1;
                        kit->second.extraAuth.clear();
                        kit->second.limitUntil = now + limitCooldown;
                        kit->second.lastUsed = now;
                        if (isAside) kit->second.asideRefused = true;
                    }
                    fallback = true;
                } else if (kit != keys_.end() && (!extraAuth.isEmpty() || kit->second.maxConcurrent > 1)) {
                    // Demote to 1 worker without retrying a fresh login when no warm sibling exists
                    // so a server never sees repeated failed login attempts.
                    const auto now = std::chrono::steady_clock::now();
                    kit->second.probed = true;
                    kit->second.maxConcurrent = 1;
                    kit->second.extraAuth.clear();
                    kit->second.limitUntil = now + limitCooldown;
                    kit->second.lastUsed = now;
                }
            }
            if (fallback) {
                fromConnectFallback = true;
                fallbackError = error;
                retire(std::move(session));
                releaseSlot();
                continue;
            }
            // The worker knows whether its failure came after it created the file (a refused write
            // whose partial file it couldn't remove): its word stands, whatever the code.
            if (uncertain) *uncertain = finalUncertain;
        }
        const bool connectionAlive = !final.contains("connectionAlive") || final["connectionAlive"].toBool();
        // Park before releasing the concurrency slot so a waiting thread always finds the warm worker.
        if (!overrideCredentials && session->process.running() && !cancelSent && !connectFailed && connectionAlive) park(key, std::move(session));
        else retire(std::move(session));
        return final["result"].toObject();
    }
    return {};
}
void SftpProvider::checkName(const Destination& destination, const QString& candidate, std::function<void(NameCheck)> reply, std::shared_ptr<std::atomic_bool> cancellation) {
    if (auto e = sftp::validate(destination.settings, true)) { reply({"inconclusive", {}, {}, e}); return; }
    Error e;
    const auto r = call("checkName", destination, {{"candidate", candidate}}, e, nullptr, std::move(cancellation));
    reply({e ? "inconclusive" : r["status"].toString("inconclusive"), r["objectReference"].toObject(), {}, e});
}
void SftpProvider::upload(const UploadRequest& request, std::function<void(UploadResult)> reply) {
    if (request.condition != "absent") {
        reply({"failed", {}, {"unsupported_capability", putgd::strings::storage::common::replace_unsupported(putgd::strings::storage::brand::sftp()), {}}});
        return;
    }
    if (auto e = sftp::validate(request.destination.settings, true)) { reply({"failed", {}, e}); return; }
    Error e;
    bool uncertain = false;
    const auto r = call("upload", request.destination,
                        {{"artifact", request.artifact.toJson()}, {"candidate", request.candidate}, {"publicationId", request.publicationId},
                         {"condition", request.condition}, {"objectReference", request.objectReference}},
                        e, &uncertain, request.cancellation, request.progress, request.checkpoint);
    const auto status = r["status"].toString();
    if (status == "uploaded" && !e) { reply({"uploaded", StorageReceipt::fromJson(r["receipt"].toObject()), {}}); return; }
    if (status == "collision") { reply({"collision", {}, {"sftp_name_taken", putgd::strings::storage::sftp_provider::a_file_with_name_is(), {}}}); return; }
    reply({uncertain ? "unknown" : "failed", {}, e ? e : Error{"sftp_failed", putgd::strings::storage::sftp_provider::the_sftp_upload_failed(), {}}});
}
void SftpProvider::stat(const StorageReceipt& receipt, std::function<void(StatResult)> reply) { statForRemoval(receipt, {}, std::move(reply)); }
void SftpProvider::statForRemoval(const StorageReceipt& receipt, std::shared_ptr<std::atomic_bool> kill, std::function<void(StatResult)> reply) {
    Error e;
    const auto r = call("stat", receipt.destination, {{"receipt", receipt.toJson()}}, e, nullptr, {}, {}, {}, std::move(kill));
    reply({e ? "unknown" : r["status"].toString("unknown"), r.contains("receipt") ? StorageReceipt::fromJson(r["receipt"].toObject()) : receipt, e});
}
void SftpProvider::reconcile(const UploadRequest& request, std::function<void(StatResult)> reply) {
    Error e;
    const auto r = call("reconcile", request.destination,
                        {{"artifact", request.artifact.toJson()}, {"candidate", request.candidate}, {"publicationId", request.publicationId},
                         {"objectReference", request.objectReference}, {"resume", request.resume}}, e, nullptr, request.cancellation);
    reply({e ? "unknown" : r["status"].toString("unknown"), StorageReceipt::fromJson(r["receipt"].toObject()), e});
}
void SftpProvider::remove(const DeleteRequest& request, DurableCheckpoint checkpoint, std::function<void(DeleteResult)> reply) {
    Error e;
    bool uncertain = false;
    // The worker saves its intent through `checkpoint` and waits for it before REMOVE.
    QJsonObject saved = request.progress;
    DurableCheckpoint keep = [&saved, checkpoint](const QJsonObject& journal, std::function<void(Error)> ack) {
        if (!checkpoint) { ack({"checkpoint_failed", putgd::strings::storage::sftp_provider::deletion_keeps_no_journal(), {}}); return; }
        checkpoint(journal, [&saved, journal, ack](Error error) { if (!error) saved = journal; ack(error); });
    };
    const auto r = call("remove", request.receipt.destination, {{"receipt", request.receipt.toJson()}}, e, &uncertain, request.cancellation, {}, keep, request.kill);
    auto status = r["status"].toString();
    if (status.isEmpty() || (e && status != "unknown")) status = uncertain ? "unknown" : "failed";
    // An unclear outcome keeps the saved intent; a settled one has nothing left to resume.
    reply({status, status == "unknown" ? saved : QJsonObject{}, e});
}
void SftpProvider::testDestination(const Destination& destination, DurableCheckpoint checkpoint, std::function<void(QJsonObject, Error)> reply,
                                   std::function<void(const QString&)> notice, std::optional<Credentials> overrideCredentials) {
    if (auto e = sftp::validate(destination.settings, true)) { reply({}, e); return; }
    Error e;
    const auto r = call("testDestination", destination, {}, e, nullptr, {}, {}, std::move(checkpoint), {}, std::move(notice),
                        overrideCredentials ? &*overrideCredentials : nullptr);
    reply(r, e);
}
QJsonObject SftpProvider::setup(const QString& kind, const Destination& destination, const QJsonObject& input, Error& error) {
    if (kind == QLatin1String("inspectAccount")) return call("inspect", destination, {}, error);
    if (kind == QLatin1String("trustHostKey")) return call("trust", destination, {{"fingerprint", input["fingerprint"]}}, error);
    if (kind == QLatin1String("createFolder")) {
        if (auto e = sftp::validate(destination.settings, true)) { error = e; return {}; }
        // Only the folder the destination names: the request repeats it, so a stale form can't create another.
        if (input["name"].toString() != destination.settings["folder"].toString()) {
            error = {"sftp_settings_invalid", putgd::strings::storage::sftp_provider::create_folder_only_creates_the(), {{"field", "folder"}}};
            return {};
        }
        // The path the test reported missing: the worker makes it only if the folder resolves there still.
        return call("createFolder", destination, {{"path", input["path"]}}, error);
    }
    error = {"setup_unsupported", putgd::strings::storage::sftp_provider::sftp_setup_step_doesnt_exist(), {}};
    return {};
}
}

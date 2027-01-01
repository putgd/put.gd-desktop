#pragma once
#include "SftpCommon.h"
#include "core/StorageProvider.h"
#include "secrets/CredentialStore.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <unordered_map>
namespace putgd {
class HelperProcess;
// SFTP to the user's own server (#1871). Requests run in putgd-sftp-worker, which runs the
// user's own ssh and speaks SFTP v3 over it; the resident links no SSH or network code.
// Each worker serves one request at a time and keeps its connection for up to 50 s of reuse
// (ending itself after a minute idle). The first sign-in for an unseen destination key is
// serialized and stays at 1 warm worker unless sign-in is proven non-interactive (stored
// password answered via askpass, encrypted non-SK local key decrypted via stored passphrase,
// or unencrypted non-SK local key with no SSH agent and `publickey` proven via `ssh -v` when
// distro-default GSSAPIAuthentication is enabled). Agent keys (including FIDO keys,
// `ssh-add -c`, password-manager agents, and explicit keys when an agent may be used),
// local FIDO/sk-* keys, proxies, PKCS#11, Kerberos/GSSAPI logins, multi-factor partial auth,
// and unknown auth stay strictly at 1 warm worker so extra connections can never repeat a user
// prompt or trigger extra failed login attempts. Proven non-interactive destinations pool up
// to 4 concurrent workers, locking extra connections to `IdentityAgent=none` and
// `GSSAPIAuthentication=no` (plus `PubkeyAuthentication=no` for password auth) and falling
// back to 1 warm worker if a server refuses extra concurrent SSH sessions or rejects the locked
// non-interactive mode.
// Lowered caps expire after a bounded cooldown and re-probe serialized before raising again.
// A deletion, its check, Test upload and Create folder never wait behind an upload: with every
// connection taken, one of them at a time signs in on its own, as all of them once did (#4616).
// Calls block the calling worker thread.
class SftpProvider final : public StorageProvider {
public:
    // knownHostsFile: put.gd's own known_hosts, which Trust writes and every connection reads
    // after the user's own files.
    SftpProvider(CredentialStore&, QString knownHostsFile);
    ~SftpProvider() override;
    bool reportsUploadProgress() const override { return true; }
    int maximumConcurrentRequests(const Destination&) const override { return 4; }
    std::shared_ptr<void> anticipate(const Destination&) override;
    QJsonObject diagnostics() const override;
    ProviderCapabilities capabilities(const Destination&) const override;
    ProviderCapabilities receiptCapabilities(const StorageReceipt&) const override;
    QJsonObject diagnosticSettings(const QJsonObject& settings) const override;
    QString serializationKey(const Destination&, const QJsonObject&, const QString&) const override;
    Error validateSettings(const QJsonObject&) const override;
    void checkName(const Destination&, const QString&, std::function<void(NameCheck)>, std::shared_ptr<std::atomic_bool> cancellation = {}) override;
    void upload(const UploadRequest&, std::function<void(UploadResult)>) override;
    void stat(const StorageReceipt&, std::function<void(StatResult)>) override;
    void statForRemoval(const StorageReceipt&, std::shared_ptr<std::atomic_bool> kill, std::function<void(StatResult)>) override;
    void reconcile(const UploadRequest&, std::function<void(StatResult)>) override;
    void remove(const DeleteRequest&, DurableCheckpoint, std::function<void(DeleteResult)>) override;
    // Explicit setup: connect, host key, sign-in, folder, a test upload, its link fetched
    // anonymously and compared, and the test file deleted. Each step says what it proved.
    // `notice` hears what the user must do meanwhile, such as "Touch your security key".
    void testDestination(const Destination&, DurableCheckpoint, std::function<void(QJsonObject, Error)>, std::function<void(const QString&)> notice = {},
                         std::optional<Credentials> overrideCredentials = std::nullopt);
    // Settings and agents: inspectAccount (what ssh -G resolves), trustHostKey (input
    // {"fingerprint"}: fetched again and kept only when it is that one) and createFolder.
    QJsonObject setup(const QString& kind, const Destination&, const QJsonObject& input, Error&);
    // Resident shutdown, before it waits for operations: running requests are cancelled and get
    // at most 30 more seconds from here, a cancel already under way included.
    void shutdown();
    static QString workerPath();
    QString knownHostsFile() const { return knownHosts_; }
private:
    struct Session;
    struct KeyState {
        int active = 0;
        int uploading = 0;   // how many of `active` are uploads
        bool aside = false;  // one request that doesn't wait for uploads has its own connection
        bool asideRefused = false;  // the server refused such a connection: none is tried until the limit expires
        bool probing = false;
        bool probed = false;
        int maxConcurrent = 1;
        QString extraAuth;
        std::chrono::steady_clock::time_point limitUntil{};
        std::chrono::steady_clock::time_point lastUsed{};
    };
    static void refreshKeyLimitLocked(KeyState& ks, std::chrono::steady_clock::time_point now);
    void pruneKeysLocked(std::chrono::steady_clock::time_point now);
    QJsonObject call(const QString& method, const Destination&, QJsonObject params, Error&, bool* uncertain = nullptr,
                     std::shared_ptr<std::atomic_bool> cancellation = {}, std::function<void(const UploadProgress&)> progress = {},
                     DurableCheckpoint checkpoint = {}, std::shared_ptr<std::atomic_bool> kill = {}, std::function<void(const QString&)> notice = {},
                     const Credentials* overrideCredentials = nullptr);
    QString sessionKey(const Destination&) const;
    std::unique_ptr<Session> take(const QString& key);
    void park(const QString& key, std::unique_ptr<Session>);
    void retire(std::unique_ptr<Session>);
    CredentialStore& credentials_;
    QString knownHosts_;
    std::atomic_bool stopping_{false};
    std::atomic_int active_{0};
    std::atomic<qint64> nextId_{0};
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable poolCv_;
    struct Anticipation { std::thread thread; std::shared_ptr<std::atomic_bool> done; };
    std::vector<Anticipation> anticipations_;
    std::thread reaper_;
    std::unordered_map<std::string, std::deque<std::unique_ptr<Session>>> idle_;
    std::unordered_map<std::string, KeyState> keys_;
};
}

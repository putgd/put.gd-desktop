#include "KeyringState.h"
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusServiceWatcher>
#include <QDBusVariant>
#include <QElapsedTimer>
#include <QList>
#include <QMap>
#include <QPointer>
#include <optional>
#include <utility>
namespace putgd {
namespace {
constexpr int dbusTimeoutMs = 2000;
QString secretsService() { return QStringLiteral("org.freedesktop.secrets"); }
QString secretsPath() { return QStringLiteral("/org/freedesktop/secrets"); }
QString serviceInterface() { return QStringLiteral("org.freedesktop.Secret.Service"); }
QString promptInterface() { return QStringLiteral("org.freedesktop.Secret.Prompt"); }

QDBusMessage makeCall(const QString& service, const QString& path, const QString& interface, const QString& method, const QVariantList& arguments = {}) {
    auto message = QDBusMessage::createMethodCall(service, path, interface, method);
    message.setArguments(arguments);
    message.setAutoStartService(false);
    return message;
}
QVariant ask(const QString& service, const QString& path, const QString& interface, const QString& method, const QVariantList& arguments = {}) {
    const auto reply = QDBusConnection::sessionBus().call(makeCall(service, path, interface, method, arguments), QDBus::Block, dbusTimeoutMs);
    return reply.type() == QDBusMessage::ReplyMessage ? reply.arguments().value(0) : QVariant();
}
QString ownerOf(const QString& service) {
    return ask("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner", {service}).toString();
}
// Nothing in place of the default keyring: the desktop asks for a password for a new one when something is stored.
// Asked only before a store, which starts the keyring service anyway. One that starts on demand has to run to answer.
bool noDefaultKeyring() {
    auto question = makeCall(secretsService(), secretsPath(), serviceInterface(), "ReadAlias", {QStringLiteral("default")});
    question.setAutoStartService(true);
    const auto reply = QDBusConnection::sessionBus().call(question, QDBus::Block, dbusTimeoutMs);
    return reply.type() == QDBusMessage::ReplyMessage && reply.arguments().value(0).value<QDBusObjectPath>().path() == "/";
}
bool lockedOn(const QString& service) {
    return ask(service, "/org/freedesktop/secrets/aliases/default", "org.freedesktop.DBus.Properties", "Get",
               {QStringLiteral("org.freedesktop.Secret.Collection"), QStringLiteral("Locked")}).value<QDBusVariant>().variant().toBool();
}
// What KWallet itself says about its wallet. Nothing when it is switched off: it still runs, but QtKeychain doesn't use it.
std::optional<bool> openIn(const QString& owner, const QString& daemon) {
    const auto wallet = [&](const QString& method, const QVariantList& arguments = {}) {
        return ask(owner, "/modules/" + daemon, "org.kde.KWallet", method, arguments);
    };
    const auto name = wallet("networkWallet").toString();
    if (name.isEmpty()) return std::nullopt;
    return wallet("isOpen", {name}).toBool();
}
// Debian 13's KWallet (6.13) serves the Secret Service itself and calls its wallet locked there even
// while it is open; KWallet's own answer is right. A newer KWallet leaves the Secret Service to another
// process, ksecretd: there "locked" is right, and KWallet may call a locked wallet open.
bool walletOpen() {
    const auto owner = ownerOf("org.kde.kwalletd6");
    return !owner.isEmpty() && owner == ownerOf(secretsService()) && openIn(owner, "kwalletd6").value_or(false);
}
std::optional<bool> kwalletLocked() {
    if (qgetenv("XDG_CURRENT_DESKTOP") != "KDE" || !QDBusConnection::sessionBus().isConnected()) return std::nullopt;
    // QtKeychain uses KWallet on KDE. ksecretd answers for it under this name even when another keyring,
    // such as GNOME's, has the common one. An older KWallet has no ksecretd, and answers itself.
    const QString own = "org.kde.secretservicecompat";
    if (!ownerOf(own).isEmpty()) return lockedOn(own);
    const QString daemon = qgetenv("KDE_SESSION_VERSION") == "5" ? "kwalletd5" : "kwalletd6";
    if (const auto owner = ownerOf("org.kde." + daemon); !owner.isEmpty())
        if (const auto open = openIn(owner, daemon)) return !*open;
    return std::nullopt;
}
class DefaultKeyringUnlocker final : public QObject {
    Q_OBJECT
public:
    DefaultKeyringUnlocker(QObject* parent, const QMap<QString, QString>& attributes, std::function<void(KeyringUnlock)> done)
        : QObject(parent) {
        waiters_.append(std::move(done));
        deadline_.start();
        static const auto mapType = qDBusRegisterMetaType<QMap<QString, QString>>();
        (void)mapType;
        async("ReadAlias", {QStringLiteral("default")}, [this, attributes](const QDBusMessage& r) {
            collection_ = r.arguments().value(0).value<QDBusObjectPath>();
            if (collection_.path().isEmpty() || collection_.path() == "/") return finish(KeyringUnlock::Skipped);
            // GNOME Keyring already listed locked matches to libsecret and prompted; skip to avoid double-prompting.
            async("SearchItems", {QVariant::fromValue(attributes)},
                  [this](const QDBusMessage& s) {
                if (!qdbus_cast<QList<QDBusObjectPath>>(s.arguments().value(0)).isEmpty()) return finish(KeyringUnlock::Unlocked);
                if (!qdbus_cast<QList<QDBusObjectPath>>(s.arguments().value(1)).isEmpty()) return finish(KeyringUnlock::Skipped);
                // Readers with different schemas check their own matches before sharing the collection prompt.
                static QPointer<DefaultKeyringUnlocker> active;
                if (active && !active->finished_ && active->parent() == this->parent() && active->collection_ == collection_) {
                    active->waiters_.append(std::exchange(waiters_, {}));
                    return finish(KeyringUnlock::Skipped);
                }
                active = this;
                // oo7 0.7.0~beta looks up the caller's graphical session via OpenSession before choosing its prompter.
                async("OpenSession", {QStringLiteral("plain"), QVariant::fromValue(QDBusVariant(QString()))},
                      [this](const QDBusMessage& o) {
                    session_ = o.arguments().value(1).value<QDBusObjectPath>();
                    async("Unlock", {QVariant::fromValue(QList<QDBusObjectPath>{collection_})}, [this](const QDBusMessage& u) {
                        const auto unlocked = qdbus_cast<QList<QDBusObjectPath>>(u.arguments().value(0));
                        const auto prompt = u.arguments().value(1).value<QDBusObjectPath>();
                        if (prompt.path().isEmpty() || prompt.path() == "/")
                            return finish(unlocked.isEmpty() ? KeyringUnlock::Skipped : KeyringUnlock::Unlocked);
                        promptPath_ = prompt.path();
                        auto bus = QDBusConnection::sessionBus();
                        if (!bus.connect(secretsService(), promptPath_, promptInterface(), "Completed", this, SLOT(onCompleted(bool,QDBusVariant))))
                            return finish(KeyringUnlock::Skipped);
                        connect(new QDBusServiceWatcher(secretsService(), bus, QDBusServiceWatcher::WatchForUnregistration, this),
                                &QDBusServiceWatcher::serviceUnregistered, this, [this] { finish(KeyringUnlock::Skipped); });
                        auto* call = new QDBusPendingCallWatcher(bus.asyncCall(makeCall(secretsService(), promptPath_, promptInterface(), "Prompt", {QString()})), this);
                        connect(call, &QDBusPendingCallWatcher::finished, this, [this, call] {
                            const auto reply = call->reply();
                            call->deleteLater();
                            if (finished_ || reply.type() == QDBusMessage::ReplyMessage || reply.errorName() == QLatin1String("org.freedesktop.DBus.Error.NoReply")) return;
                            finish(reply.errorName() == QLatin1String("org.freedesktop.DBus.Error.UnknownObject") ? KeyringUnlock::Dismissed : KeyringUnlock::Skipped);
                        });
                    });
                }, true);
            });
        });
    }
    ~DefaultKeyringUnlocker() override { if (!finished_) cleanup(true); }
private slots:
    void onCompleted(bool dismissed, const QDBusVariant&) { finish(dismissed ? KeyringUnlock::Dismissed : KeyringUnlock::Unlocked); }
private:
    static void closeSession(const QDBusObjectPath& path) {
        if (path.path().isEmpty() || path.path() == "/") return;
        QDBusConnection::sessionBus().asyncCall(makeCall(secretsService(), path.path(), "org.freedesktop.Secret.Session", "Close"));
    }
    void async(const QString& method, const QVariantList& args, std::function<void(const QDBusMessage&)> next,
               bool optional = false, const QString& path = secretsPath(), const QString& iface = serviceInterface()) {
        const int left = dbusTimeoutMs - int(deadline_.elapsed());
        if (left <= 0) return finish(KeyringUnlock::Skipped);
        auto* watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(makeCall(secretsService(), path, iface, method, args), left), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher, method, next = std::move(next), optional] {
            const auto reply = watcher->reply();
            watcher->deleteLater();
            if (finished_) {
                if (method == QLatin1String("OpenSession") && reply.type() == QDBusMessage::ReplyMessage)
                    closeSession(reply.arguments().value(1).value<QDBusObjectPath>());
                return;
            }
            if (reply.type() != QDBusMessage::ReplyMessage) {
                if (optional && reply.errorName() != QLatin1String("org.freedesktop.DBus.Error.NoReply")) next(reply);
                else finish(KeyringUnlock::Skipped);
                return;
            }
            next(reply);
        });
    }
    void cleanup(bool dismissPrompt) {
        auto bus = QDBusConnection::sessionBus();
        if (!promptPath_.isEmpty()) {
            bus.disconnect(secretsService(), promptPath_, promptInterface(), "Completed", this, SLOT(onCompleted(bool,QDBusVariant)));
            if (dismissPrompt) bus.asyncCall(makeCall(secretsService(), promptPath_, promptInterface(), "Dismiss"));
            promptPath_.clear();
        }
        closeSession(std::exchange(session_, {}));
    }
    void finish(KeyringUnlock result) {
        if (finished_) return;
        finished_ = true;
        cleanup(false);
        const auto callbacks = std::exchange(waiters_, {});
        for (const auto& cb : callbacks) if (cb) cb(result);
        deleteLater();
    }
    QString promptPath_;
    QDBusObjectPath collection_, session_;
    QList<std::function<void(KeyringUnlock)>> waiters_;
    QElapsedTimer deadline_;
    bool finished_ = false;
};
}
bool defaultKeyringLocked() {
    if (!QDBusConnection::sessionBus().isConnected()) return false;
    return lockedOn(secretsService()) && !walletOpen();
}
bool loginKeyringLocked() {
    if (const auto k = kwalletLocked()) return *k;
    return defaultKeyringLocked();
}
bool secretServiceAsksForWrite() {
    const auto asks = [] { return QDBusConnection::sessionBus().isConnected() && (noDefaultKeyring() || defaultKeyringLocked()); };
    // Use the same store as QtKeychain reads and deletes. Its KDE fallbacks can
    // select KWallet even when the desktop's default Secret Service would ask.
    const auto backend = qgetenv("QTKEYCHAIN_BACKEND");
    if (!backend.isEmpty()) {
#ifdef PUTGD_QTKEYCHAIN_BACKEND_OVERRIDE
        return backend == "libsecret" && asks();
#else
        return false;
#endif
    }
    const auto session = qgetenv("DESKTOP_SESSION");
    if (qgetenv("XDG_CURRENT_DESKTOP").split(':').contains("KDE") || session == "kde" || session == "kde4" ||
        !qgetenv("KDE_FULL_SESSION").isEmpty()) return false;
    return asks();
}
void unlockDefaultKeyring(QObject* parent, const QString& entryName, std::function<void(KeyringUnlock)> done) {
    unlockDefaultKeyring(parent, {{"server", "putgd"}, {"user", entryName}}, std::move(done));
}
void unlockDefaultKeyring(QObject* parent, const QMap<QString, QString>& attributes, std::function<void(KeyringUnlock)> done) {
    if (!QDBusConnection::sessionBus().isConnected() || kwalletLocked().has_value() || !defaultKeyringLocked()) {
        done(KeyringUnlock::Skipped);
        return;
    }
    new DefaultKeyringUnlocker(parent, attributes, std::move(done));
}
}
#include "KeyringState.moc"

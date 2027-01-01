#include "DbusRecordingInhibit.h"
#include "core/Log.h"
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QMetaType>
#include <QPointer>
#include <utility>

namespace putgd {
namespace {
constexpr int callTimeoutMs = 2000;
constexpr quint32 idleFlag = 8;
constexpr auto kGnome = "org.gnome.SessionManager";
constexpr auto kScreenSaver = "org.freedesktop.ScreenSaver";
}

DbusRecordingInhibit::DbusRecordingInhibit(QObject* parent) : QObject(parent) {}
DbusRecordingInhibit::~DbusRecordingInhibit() { release(); }

void DbusRecordingInhibit::acquire(const QString& reason) {
    if (wanted_) return;
    wanted_ = true; reason_ = reason; ++generation_;
    if (!QDBusConnection::sessionBus().isConnected()) {
        logging::info(logRecording(), "Could not keep the screen awake while recording", {{"reason", "session_bus_unavailable"}});
        return;
    }
    tryStep(0, generation_);
}

void DbusRecordingInhibit::release() {
    if (!wanted_ && active_ == Backend::None) return;
    wanted_ = false; ++generation_;
    releaseCookie(std::exchange(active_, Backend::None), std::exchange(cookie_, 0u));
}

void DbusRecordingInhibit::releaseCookie(Backend backend, quint32 cookie) {
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected() || backend == Backend::None) return;
    const bool gnome = backend == Backend::Gnome;
    auto msg = QDBusMessage::createMethodCall(
        QLatin1String(gnome ? kGnome : kScreenSaver),
        gnome ? QStringLiteral("/org/gnome/SessionManager") : QStringLiteral("/org/freedesktop/ScreenSaver"),
        QLatin1String(gnome ? kGnome : kScreenSaver),
        gnome ? QStringLiteral("Uninhibit") : QStringLiteral("UnInhibit"));
    msg.setAutoStartService(false);
    msg << cookie;
    bus.call(msg, QDBus::NoBlock);
}

void DbusRecordingInhibit::tryStep(int step, quint64 generation) {
    if (!wanted_ || generation != generation_) return;
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) return;
    QDBusMessage call;
    Backend candidate = Backend::None;
    if (step == 0) {
        candidate = Backend::Gnome;
        call = QDBusMessage::createMethodCall(QLatin1String(kGnome), QStringLiteral("/org/gnome/SessionManager"), QLatin1String(kGnome), QStringLiteral("Inhibit"));
        call << QStringLiteral("putgd.desktop") << quint32(0) << reason_ << idleFlag;
    } else if (step == 1) {
        candidate = Backend::ScreenSaver;
        call = QDBusMessage::createMethodCall(QLatin1String(kScreenSaver), QStringLiteral("/org/freedesktop/ScreenSaver"), QLatin1String(kScreenSaver), QStringLiteral("Inhibit"));
        call << QStringLiteral("put.gd") << reason_;
    } else {
        logging::info(logRecording(), "Could not keep the screen awake while recording", {{"reason", "no_inhibit_service"}});
        return;
    }
    call.setAutoStartService(false);
    auto* watcher = new QDBusPendingCallWatcher(bus.asyncCall(call, callTimeoutMs), this);
    QPointer<DbusRecordingInhibit> guard(this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [guard, watcher, step, candidate, generation] {
        watcher->deleteLater();
        const QDBusMessage reply = watcher->reply();
        quint32 cookie = 0; bool valid = false;
        if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty() && reply.arguments().first().typeId() == QMetaType::UInt)
            cookie = reply.arguments().first().toUInt(&valid);
        if (!guard || !guard->wanted_ || guard->generation_ != generation) {
            if (valid) releaseCookie(candidate, cookie);
            return;
        }
        if (!valid) { guard->tryStep(step + 1, generation); return; }
        guard->active_ = candidate; guard->cookie_ = cookie;
        logging::info(logRecording(), "Keeping the screen awake while recording", {{"backend", candidate == Backend::Gnome ? "gnome_session" : "freedesktop_screensaver"}});
    });
}
}

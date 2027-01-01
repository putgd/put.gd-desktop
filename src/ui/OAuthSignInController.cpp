#include "OAuthSignInController.h"
#include "OAuthFolderPanel.h"
#include "OpenLink.h"
#include "SettingsWindow.h"
#include <QComboBox>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QTimer>
#include <memory>
#include <utility>

namespace putgd {
using SignIn = OAuthFolderPanel::SignIn;

void OAuthSignInController::receive(const QString& setupId, const QUrl& url) const {
    if (!panel) return;
    QJsonObject job;
    for (const auto& value : std::as_const(window.setupJobs_))
        if (value.toObject()["setupId"] == setupId) job = value.toObject();
    if (job["kind"] != QLatin1String("connectAccount") || job["profileId"] != window.profileId_->text()) return;
    if (setup.isEmpty()) {
        setup = setupId;
        adopted = setupId;
        if (panel->signIn() == SignIn::Idle) panel->setSignIn(SignIn::Starting);
    }
    if (setupId != setup || url.isEmpty() || panel->signIn() == SignIn::Waiting ||
        panel->signIn() == SignIn::BrowserFailed || !allowed(url, panel->settings())) return;
    panel->setSignIn(SignIn::Waiting, url);
    if (adopted != setupId) openBrowser();
    emit window.viewStateChanged();
}

void OAuthSignInController::openBrowser() const {
    if (!panel || !panel->signInUrl().isValid() || !allowed(panel->signInUrl(), panel->settings())) return;
    Ui::openLink(panel->signInUrl(), [guard = QPointer<SettingsWindow>(&window), id = setup,
                                     current = &setup, target = QPointer<OAuthFolderPanel>(panel)](const QJsonObject& result) {
        if (!guard || !target || *current != id || target->signIn() == SignIn::Idle) return;
        target->setSignIn(result["opened"].toBool() ? SignIn::Waiting : SignIn::BrowserFailed);
        emit guard->viewStateChanged();
    });
}

void OAuthSignInController::cancel() const {
    if (setup.isEmpty()) {
        if (!panel) return;
        if (panel->signIn() != SignIn::Idle) cancelPending = true;
        panel->setSignIn(SignIn::Idle);
        emit window.viewStateChanged();
        return;
    }
    window.settings_.request("setup.cancel", {{"id", setup}}, &window, [owner = &window](Error e, QJsonObject) {
        if (e) owner->status(e);
    });
}

// One inspection at a time. The window owns the timer and the request callbacks.
void SettingsWindow::pollSignOut(const QString& id, std::function<void(bool, const QJsonObject&)> finished) {
    QPointer<QTimer> timer = new QTimer(this);
    auto inFlight = std::make_shared<bool>(false);
    connect(timer, &QTimer::timeout, this, [this, timer, id, polls = 0, inFlight, finished]() mutable {
        if (*inFlight || !timer) return;
        if (++polls > 400) {
            timer->stop();
            timer->deleteLater();
            finished(false, {});
            return;
        }
        *inFlight = true;
        settings_.request("setup.inspect", {{"id", id}}, this, [timer, inFlight, finished](Error e, QJsonObject job) {
            *inFlight = false;
            if (!timer || !timer->isActive()) return;
            if (!e && job["state"] == QLatin1String("running")) return;
            timer->stop();
            timer->deleteLater();
            finished(!e, job);
        });
    });
    timer->start(300);
}

void SettingsWindow::revokeOAuthBeforeRemoving(const QString& profileId, QString& removing,
                                               const QString& feedback, const QString& unconfirmed) {
    const auto proceed = [guard = QPointer<SettingsWindow>(this), profileId, &removing, unconfirmed,
                          keychain = selectedLoginInKeychain()](bool confirmed, const QJsonObject& job) {
        if (!guard) return;
        const int index = guard->profile_->findData(profileId);
        if (index < 0) return;
        if (guard->profile_->currentIndex() != index) guard->profile_->setCurrentIndex(index);
        if (guard->profileId_->text() != profileId || guard->removalWaitsForKeychain(job)) return;
        removing = profileId;
        if (auto* remove = guard->findControl<QPushButton*>("removeDestination")) remove->click();
        if (!confirmed && !job["result"].toObject()["sharedGrantPreserved"].toBool())
            guard->sayOnceRemoved(profileId, withLoginLeft(unconfirmed, keychain, job));
    };
    setupFeedback(feedback);
    settings_.request("setup.signOut",
                      {{"profileId", profileId}, {"expectedRevision", settings_.revision()}, {"input", QJsonObject{{"eraseAll", true}}}},
                      this, [this, proceed](Error e, QJsonObject data) {
        if (e) { proceed(false, {}); return; }
        pollSignOut(data["setupId"].toString(), [this, proceed](bool ok, const QJsonObject& job) {
            const auto result = job["result"].toObject();
            const bool confirmed = ok && job["state"] == QLatin1String("completed") && result["revoked"].toBool();
            if (ok && result["credentialReferenceDetached"].toBool()) {
                settings_.refreshSnapshot([proceed, confirmed, job](Error) { proceed(confirmed, job); });
                return;
            }
            proceed(confirmed, job);
        });
    });
}
}

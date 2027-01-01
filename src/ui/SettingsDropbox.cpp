// Destinations for Dropbox (#2359): browser OAuth2 PKCE sign-in flow, folder refresh/create,
// account-change guard, sign-out before removal, and ui.dropboxDestination.
// Kept out of SettingsWindow.cpp; the form widgets live in DropboxPanel.
#include "SettingsWindow.h"
#include "DropboxPanel.h"
#include "OAuthSignInController.h"
#include "storage/dropbox/DropboxCommon.h"
#include <QApplication>
#include <QComboBox>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QRadioButton>
#include "putgd/strings/settings.h"

namespace putgd {
OAuthSignInController SettingsWindow::dropboxController() {
    return {*this, dropboxPanel_, dropboxSignInSetup_, dropboxAdoptedSetup_,
            dropboxCancelPending_, dropbox::authUrlAllowed};
}

void SettingsWindow::dropboxSignInEvent(const QString& setupId, const QUrl& url) {
    if (destinationsBuilt_ && dropboxPanel_ && providerType_->currentData().toString() == dropbox::providerId)
        dropboxController().receive(setupId, url);
}

void SettingsWindow::openDropboxBrowser() { dropboxController().openBrowser(); }
void SettingsWindow::cancelDropboxSignIn() { dropboxController().cancel(); }

void SettingsWindow::revokeDropboxBeforeRemoving(const QString& profileId) {
    revokeOAuthBeforeRemoving(profileId, dropboxRemoving_,
        putgd::strings::settings::settings_dropbox::signing_out_of_dropbox(),
        putgd::strings::settings::settings_dropbox::removed_locally_but_couldnt_confirm());
}

bool SettingsWindow::dropboxSetupFinished(const QJsonObject& job, const QJsonObject& data, const Error& error, bool currentTest) {
    const auto profileId = job["profileId"].toString();
    const auto kind = job["kind"].toString();
    auto profiles = draft_["profiles"].toArray();
    int index = -1;
    for (int i = 0; i < profiles.size(); ++i)
        if (profiles[i].toObject()["id"] == profileId) index = i;
    const auto provider = index >= 0 ? profiles[index].toObject()["provider"].toString() : QString();
    if (provider != dropbox::providerId) return false;

    const bool shown = destinationsBuilt_ && dropboxPanel_ && profileId == profileId_->text() && providerType_->currentData().toString() == dropbox::providerId;
    const auto result = data["result"].toObject();

    const auto applySettings = [&](const QJsonObject& updated) -> bool {
        if (!shown || conflict_) return false;
        dropboxPanel_->setSettings(updated);
        dirty();
        queueEdit(dropboxPanel_, "/profiles/{profile}/settings");
        refreshDestinationList();
        return true;
    };

    if (kind == QLatin1String("connectAccount")) {
        if (data["setupId"] == dropboxSignInSetup_ || job["setupId"] == dropboxSignInSetup_)
            dropboxSignInSetup_.clear();
        if (shown) dropboxPanel_->setSignIn(DropboxPanel::SignIn::Idle);
        if (error.code == QLatin1String("dropbox_signin_cancelled")) {
            setupFeedback(error.details.value("grantRevoked").toBool(true)
                              ? putgd::strings::settings::settings_dropbox::sign_in_cancelled()
                              : error.message);
            return true;
        }
        if (error) { status(error); return true; }

        const QString newAccountId = result["accountId"].toString();
        const QString newAccountName = result["accountName"].toString(result["accountEmail"].toString(newAccountId));
        if (!shown || conflict_) {
            setupFeedback(putgd::strings::settings::destination::signed_in_elsewhere());
            return true;
        }
        auto s = dropboxPanel_->settings();
        const QString oldAccountId = s["accountId"].toString();
        const bool accountChanged = !oldAccountId.isEmpty() && !newAccountId.isEmpty() && oldAccountId != newAccountId;
        s["accountId"] = newAccountId;
        s["accountName"] = newAccountName;
        if (accountChanged) {
            s["folderPath"] = QString();
            s["folderName"] = QString();
        }
        applySettings(s);
        dropboxPanel_->setFolders(result["folders"].toArray());
        dropboxPanel_->setNotice({});
        refreshCredentialHint();

        const auto warning = result["revokeWarning"].toString();
        if (accountChanged) {
            setupFeedback(putgd::strings::settings::settings_dropbox::signed_in_switched(newAccountName));
        } else if (!warning.isEmpty()) {
            setupFeedback(putgd::strings::settings::destination::signed_in(newAccountName) + QLatin1Char(' ') + warning);
        } else {
            setupFeedback(putgd::strings::settings::destination::signed_in(newAccountName), true);
        }
        return true;
    }

    if (kind == QLatin1String("inspectAccount")) {
        if (error) { status(error); return true; }
        if (!shown || conflict_) return true;
        auto s = dropboxPanel_->settings();
        const QString liveAccountId = result["accountId"].toString();
        const QString liveAccountName = result["accountName"].toString(result["accountEmail"].toString(liveAccountId));
        bool changed = false;
        if (!liveAccountId.isEmpty() && s["accountId"].toString() != liveAccountId) {
            if (!s["accountId"].toString().isEmpty()) {
                s["folderPath"] = QString();
                s["folderName"] = QString();
            }
            s["accountId"] = liveAccountId;
            changed = true;
        }
        if (!liveAccountName.isEmpty() && s["accountName"].toString() != liveAccountName) {
            s["accountName"] = liveAccountName;
            changed = true;
        }
        const QString liveFolderName = result["folderName"].toString();
        if (!s["folderPath"].toString().isEmpty() && result["folderValid"].toBool() &&
            !liveFolderName.isEmpty() && s["folderName"].toString() != liveFolderName) {
            s["folderName"] = liveFolderName;
            changed = true;
        }
        if (changed) applySettings(s);
        dropboxPanel_->setFolders(result["folders"].toArray());
        if (!s["folderPath"].toString().isEmpty() && !result["folderValid"].toBool()) {
            dropboxPanel_->setNotice(
                putgd::strings::settings::settings_dropbox::the_selected_dropbox_folder_is(),
                true);
        } else {
            dropboxPanel_->setNotice({});
        }
        setupFeedback(putgd::strings::settings::settings_dropbox::dropbox_folders_refreshed(), true);
        return true;
    }

    if (kind == QLatin1String("createFolder")) {
        if (error) { status(error); return true; }
        if (!shown || conflict_) {
            setupFeedback(putgd::strings::settings::destination::folder_created_elsewhere());
            return true;
        }
        const QString newPath = result["folderPath"].toString();
        const QString newName = result["folderName"].toString();
        if (!newPath.isEmpty()) {
            dropboxPanel_->selectFolder(newPath, newName);
            auto s = dropboxPanel_->settings();
            s["folderPath"] = newPath;
            s["folderName"] = newName;
            applySettings(s);
            dropboxPanel_->setNotice({});
        }
        setupFeedback(putgd::strings::settings::destination::folder_created(newName), true);
        return true;
    }

    if (kind == QLatin1String("signOut")) {
        if (error) {
            refreshCredentialHint();     // the login isn't loaded any more, so Unlock has to show
            status(error);
            return true;
        }
        if (result["credentialReferenceDetached"].toBool()) {
            settings_.refreshSnapshot();
            if (shown) {
                dropboxPanel_->setFolders({});
                dropboxPanel_->setNotice({});
            }
        } else if (shown && !conflict_) {
            auto s = dropboxPanel_->settings();
            s["accountId"] = QString();
            s["accountName"] = QString();
            s["folderPath"] = QString();
            s["folderName"] = QString();
            applySettings(s);
            dropboxPanel_->setFolders({});
            dropboxPanel_->setNotice({});
        }
        refreshCredentialHint();
        const auto revokeError = result["revokeError"].toObject();
        if (result["sharedGrantPreserved"].toBool()) {
            setupFeedback(putgd::strings::settings::settings_dropbox::out_of_destination_dropbox_access(), true);
        } else if (result["revoked"].toBool()) {
            setupFeedback(putgd::strings::settings::settings_dropbox::out_dropbox_access_was_revoked(), true);
        } else if (!revokeError.isEmpty()) {
            setupFeedback(putgd::strings::settings::settings_dropbox::revoke_failed(revokeError["message"].toString()));
        } else {
            setupFeedback(putgd::strings::settings::destination::signed_out(), true);
        }
        return true;
    }

    if (kind == QLatin1String("testDestination") && shown && currentTest) {
        if (error.code == QLatin1String("dropbox_folder_unavailable")) {
            dropboxPanel_->setNotice(error.message, true);
        } else if (!error) {
            dropboxPanel_->setNotice({});
            const QString liveFolderName = result["folderName"].toString();
            auto s = dropboxPanel_->settings();
            if (!s["folderPath"].toString().isEmpty() && !liveFolderName.isEmpty() && s["folderName"].toString() != liveFolderName) {
                s["folderName"] = liveFolderName;
                applySettings(s);
            }
        }
    }
    return false;
}

void SettingsWindow::dropboxCommand(const QJsonObject& params, std::function<void(Error, QJsonObject)> reply) {
    const auto action = params["action"].toString();
    const auto shown = [this](QWidget* widget) { return widget && widget->isVisibleTo(destinationPage_); };
    const auto usable = [&shown](QWidget* widget) { return shown(widget) && widget->isEnabled(); };
    const Error unavailable{QStringLiteral("control_unavailable"),
                            putgd::strings::settings::destination::control_unavailable(), {}};
    if (!destinationPage_ || !destinationPage_->isVisible()) {
        reply({QStringLiteral("ui_view_closed"), putgd::strings::settings::destination::open_first(), {}}, {});
        return;
    }
    ensureDestinations();
    if (QApplication::activeModalWidget()) { reply(unavailable, {}); return; }

    if (action == QLatin1String("add")) {
        if (!usable(addDestination_)) { reply(unavailable, {}); return; }
        const auto count = profile_->count();
        addS3Profile(QStringLiteral("Dropbox"), params["label"].toString(), dropbox::providerId);
        if (profile_->count() == count) {
            reply({QStringLiteral("profile_limit"), putgd::strings::settings::destination::add_failed(), {}}, {});
            return;
        }
        queueEdit(profileLabel_);
    } else {
        const auto requested = params["profileId"].toString();
        if (!requested.isEmpty() && requested != profileId_->text()) {
            const int index = profile_->findData(requested);
            if (index < 0) {
                reply({QStringLiteral("profile_not_found"), putgd::strings::settings::destination::unknown_id(), {}}, {});
                return;
            }
            if (!usable(destinationList_)) { reply(unavailable, {}); return; }
            profile_->setCurrentIndex(index);
        }
    }

    if (profileIndex_ < 0 || providerType_->currentData().toString() != dropbox::providerId) {
        reply({QStringLiteral("dropbox_not_selected"),
               putgd::strings::settings::settings_dropbox::select_a_dropbox_destination_in(), {}}, {});
        return;
    }

    const auto press = [&](const char* name) -> bool {
        auto* button = findControl<QPushButton*>(name);
        if (!usable(button)) return false;
        button->click();
        return true;
    };

    if (action == QLatin1String("set")) {
        const auto field = params["field"].toString();
        const auto value = params["value"].toString();
        if (field == QLatin1String("folderPath")) {
            auto* combo = findControl<QComboBox*>("dropboxFolder");
            if (!usable(combo) || !dropboxPanel_->setFolderByPath(value)) { reply(unavailable, {}); return; }
            dirty();
            queueEdit(dropboxPanel_, "/profiles/{profile}/settings");
        } else if (field == QLatin1String("shareByDefault")) {
            if (value != QLatin1String("true") && value != QLatin1String("false")) {
                reply({QStringLiteral("invalid_request"), putgd::strings::settings::destination::invalid_share_by_default(), {}}, {});
                return;
            }
            auto* radio = findControl<QRadioButton*>(value == QLatin1String("true") ? "dropboxCreateShareLink" : "dropboxKeepPrivate");
            if (!usable(radio)) { reply(unavailable, {}); return; }
            radio->click();
        } else if (field == QLatin1String("connectTimeoutMs") || field == QLatin1String("requestTimeoutMs")) {
            if (!setupJobs_.isEmpty() || !usable(dropboxPanel_)) { reply(unavailable, {}); return; }
            bool ok = false;
            const int ms = value.toInt(&ok);
            const int maxMs = field == QLatin1String("connectTimeoutMs") ? 120000 : 3600000;
            if (!ok || ms < 1000 || ms > maxMs) {
                reply({QStringLiteral("invalid_request"),
                       putgd::strings::settings::destination::invalid_timeout(maxMs), {}}, {});
                return;
            }
            auto s = dropboxPanel_->settings();
            s[field] = ms;
            dropboxPanel_->setSettings(s);
            dirty();
            queueEdit(dropboxPanel_, "/profiles/{profile}/settings");
        } else {
            reply({QStringLiteral("invalid_request"), putgd::strings::settings::settings_dropbox::unsupported_dropbox_field(), {}}, {});
            return;
        }
    } else if (action == QLatin1String("createFolder")) {
        if (!usable(findControl<QPushButton*>("dropboxCreateFolder"))) { reply(unavailable, {}); return; }
        const QString name = params["name"].toString().trimmed();
        if (name.isEmpty()) { reply({QStringLiteral("invalid_request"), putgd::strings::settings::destination::folder_name_required(), {}}, {}); return; }
        if (admitSetup()) beginSetup("createFolder", {{"name", name}});
    } else if (action == QLatin1String("customClient")) {
        auto* toggle = findControl<QPushButton*>("dropboxUseCustomClient");
        if (!usable(toggle)) { reply(unavailable, {}); return; }
        if (toggle->isChecked() != (params["value"].toString() == QLatin1String("show"))) toggle->click();
    } else if (action == QLatin1String("store")) {
        auto* button = findControl<QPushButton*>("storeCredentials");
        if (!usable(button) || !dropboxPanel_->hasTypedSecrets()) { reply(unavailable, {}); return; }
        button->click();
    } else {
        static const QHash<QString, const char*> buttons{
            {QStringLiteral("signIn"), "dropboxSignIn"},
            {QStringLiteral("cancelSignIn"), "dropboxCancelSignIn"},
            {QStringLiteral("openBrowser"), "dropboxRetryBrowser"},
            {QStringLiteral("signOut"), "dropboxSignOut"},
            {QStringLiteral("refreshFolders"), "dropboxRefreshFolders"},
            {QStringLiteral("clearClient"), "dropboxClearClient"},
            {QStringLiteral("test"), "testDestination"},
            {QStringLiteral("unlock"), "unlockCredentials"}};
        if (buttons.contains(action) && !press(buttons.value(action))) { reply(unavailable, {}); return; }
    }

    auto state = dropboxPanel_->state();
    state["profileId"] = profileId_->text();
    state["label"] = profileLabel_->text();
    state["saved"] = !selectedDestinationChanged() && !savePending();
    state["status"] = destinationStatus_ ? destinationStatus_->text() : QString();
    state["storedHint"] = credentialHint_->text();
    state["storeEnabled"] = usable(findControl<QPushButton*>("storeCredentials"));
    state["testEnabled"] = usable(findControl<QPushButton*>("testDestination"));
    state["setupRunning"] = !setupJobs_.isEmpty();
    reply({}, state);
}
}

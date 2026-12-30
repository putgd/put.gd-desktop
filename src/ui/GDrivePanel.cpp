#include "GDrivePanel.h"
#include "FileDialog.h"
#include "Ui.h"
#include "storage/gdrive/GDriveCommon.h"
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QSignalBlocker>
#include <QStandardPaths>
#include "putgd/strings/core.h"
#include "putgd/strings/settings.h"

namespace putgd {
namespace {
constexpr int gdriveFolderNameRole = Qt::UserRole + 1;
}

using Ui::Space;
using Ui::space;

QString GDrivePanel::provider() { return gdrive::providerId; }
QJsonObject GDrivePanel::defaultSettings() { return gdrive::defaults(); }

GDrivePanel::GDrivePanel(QWidget* parent) : OAuthFolderPanel(parent) {
    setObjectName(QStringLiteral("gdriveDestinationEditor"));
    hide();
}

GDrivePanel::~GDrivePanel() {
    importedClientJson_.fill(QChar('\0'));
}

void GDrivePanel::build(const RowBuilder& row, const RowBuilder& credentialRow) {
    if (built_) return;
    built_ = true;

    namespace labels = putgd::strings::settings::gdrive_panel;
    buildCards(row, QStringLiteral("gdrive"), {
        .account = labels::account(),
        .accountHint = labels::sign_in_with_google_to(),
        .signedOut = labels::signed_out(),
        .clientRequired = labels::add_a_google_oauth_desktop(),
        .signIn = labels::sign_in_with_google(),
        .cancelSignIn = labels::cancel_sign_in(),
        .openBrowserAgain = labels::open_browser_again(),
        .signOut = labels::sign_out(),
        .customClient = labels::use_your_own_oauth_client(),
        .scopeNote = labels::sign_in_opens_google_in(),
        .accountLabel = labels::google_account(),
        .folderSection = labels::where_files_go(),
        .uploadFolder = labels::upload_folder(),
        .refreshFolders = labels::refresh_folders(),
        .refreshHint = labels::reload_google_drive_folders_accessible(),
        .newFolder = labels::folder(),
        .newFolderHint = labels::create_a_folder_in_google(),
        .folderHint = labels::shows_my_drive_root_folders(),
        .links = labels::links(),
        .shareLink = labels::create_a_share_link(),
        .keepPrivate = labels::keep_upload_only(),
        .shareHint = labels::anyone_with_the_link_can(),
        .privateHint = labels::no_share_link_is_created()});
    connect(folderCombo_, &QComboBox::activated, this, [this](int idx) {
        if (loading_ || idx < 0) return;
        folderId_ = folderCombo_->itemData(idx).toString();
        folderName_ = folderCombo_->itemData(idx, gdriveFolderNameRole).toString();
        sync();
        emit edited(QStringLiteral("folderId"));
    });

    // Credentials card row: Google OAuth Desktop client JSON (masked input + Import JSON file… + Clear).
    auto* clientBox = new QWidget(this);
    clientBox->setObjectName(QStringLiteral("gdriveClientBox"));
    auto* clientLayout = new QHBoxLayout(clientBox);
    clientLayout->setContentsMargins(0, 0, 0, 0);
    clientLayout->setSpacing(space(Space::s));

    clientJsonInput_ = new QLineEdit(clientBox);
    clientJsonInput_->setObjectName(QStringLiteral("gdriveClientJson"));
    clientJsonInput_->setEchoMode(QLineEdit::Password);
    clientJsonInput_->setPlaceholderText(putgd::strings::settings::gdrive_panel::paste_desktop_oauth_client_json());
    clientJsonInput_->setAccessibleName(putgd::strings::settings::gdrive_panel::google_oauth_client_json());
    clientLayout->addWidget(clientJsonInput_, 1);

    importClientButton_ = new QPushButton(putgd::strings::settings::gdrive_panel::import_json_file(), clientBox);
    importClientButton_->setObjectName(QStringLiteral("gdriveImportClient"));
    importClientButton_->setAccessibleName(putgd::strings::settings::gdrive_panel::import_google_oauth_desktop_client());
    importClientButton_->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    clientLayout->addWidget(importClientButton_);

    clearClientButton_ = new QPushButton(putgd::strings::settings::gdrive_panel::clear(), clientBox);
    clearClientButton_->setObjectName(QStringLiteral("gdriveClearClient"));
    clearClientButton_->setAccessibleName(putgd::strings::settings::gdrive_panel::clear_custom_oauth_client());
    clearClientButton_->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    clientLayout->addWidget(clearClientButton_);

    auto* credRow = credentialRow(
        nullptr, putgd::strings::settings::gdrive_panel::oauth_client_json(), clientBox,
        putgd::strings::settings::gdrive_panel::desktop_app_oauth_client_json());
    credentialRows_.append(credRow);

    clientFeedback_ = new QLabel(credRow);
    clientFeedback_->setObjectName(QStringLiteral("gdriveClientFeedback"));
    clientFeedback_->setWordWrap(true);
    clientFeedback_->setTextFormat(Qt::PlainText);
    Ui::role(clientFeedback_, "muted");
    clientFeedback_->hide();
    if (auto* rowLayout = credRow->layout()) rowLayout->addWidget(clientFeedback_);

    clientChooser_ = new FileDialog(this);

    connect(importClientButton_, &QPushButton::clicked, this, [this] { chooseClientFile(); });
    connect(clearClientButton_, &QPushButton::clicked, this, &GDrivePanel::clearClientRequested);
    connect(clientJsonInput_, &QLineEdit::textChanged, this, [this] {
        if (loading_) return;
        if (!importedClientJson_.isEmpty()) {
            importedClientJson_.fill(QChar('\0'));
            importedClientJson_.clear();
            clientFromFile_ = false;
        }
        validateClientInput();
        emit secretsEdited();
    });

    setSettings(gdrive::defaults());
}

void GDrivePanel::setSettings(const QJsonObject& s) {
    if (!built_) return;
    loading_ = true;
    apiUrl_ = s["apiUrl"].toString(gdrive::defaultApiUrl);
    accountId_ = s["accountId"].toString();
    accountName_ = s["accountName"].toString();
    folderId_ = s["folderId"].toString();
    folderName_ = s["folderName"].toString();
    shareByDefault_ = s["shareByDefault"].toBool(true);
    connectTimeoutMs_ = s["connectTimeoutMs"].toInt(10000);
    requestTimeoutMs_ = s["requestTimeoutMs"].toInt(600000);
    allowLoopback_ = gdrive::isLoopbackUrl(apiUrl_);
    rebuildFolderItems();
    loading_ = false;
    validateClientInput();
    sync();
}

QJsonObject GDrivePanel::settings() const {
    auto s = gdrive::defaults();
    if (!built_) return s;
    s["apiUrl"] = apiUrl_.isEmpty() ? gdrive::defaultApiUrl : apiUrl_;
    s["accountId"] = accountId_;
    s["accountName"] = accountName_;
    s["folderId"] = folderId_;
    s["folderName"] = folderName_;
    s["shareByDefault"] = shareByDefault_;
    s["connectTimeoutMs"] = connectTimeoutMs_;
    s["requestTimeoutMs"] = requestTimeoutMs_;
    return s;
}

void GDrivePanel::setFolders(const QJsonArray& folders, const QString& selectFolderId, const QString& selectFolderName) {
    folders_ = folders;
    if (!selectFolderId.isEmpty()) {
        folderId_ = selectFolderId;
        folderName_ = selectFolderName;
    } else if (!folderId_.isEmpty() && folderId_ != gdrive::rootFolderId) {
        // Refresh cached display name if the folder was renamed in Google Drive.
        for (const auto& val : folders_) {
            const auto obj = val.toObject();
            if (obj["id"].toString() == folderId_ && !obj["name"].toString().isEmpty()) {
                folderName_ = obj["name"].toString();
                break;
            }
        }
    }
    rebuildFolderItems();
    sync();
}

void GDrivePanel::selectFolder(const QString& id, const QString& name) {
    folderId_ = id;
    folderName_ = name;
    if (!id.isEmpty() && id != gdrive::rootFolderId) {
        bool exists = false;
        for (int i = 0; i < folders_.size(); ++i) {
            if (folders_[i].toObject()["id"].toString() == id) {
                auto obj = folders_[i].toObject();
                if (!name.isEmpty()) obj["name"] = name;
                folders_[i] = obj;
                exists = true;
                break;
            }
        }
        if (!exists && !name.isEmpty()) folders_.append(QJsonObject{{"id", id}, {"name", name}});
    }
    rebuildFolderItems();
    sync();
}

bool GDrivePanel::setFolderById(const QString& id) {
    if (!folderCombo_) return false;
    const int idx = folderCombo_->findData(id);
    if (idx < 0) return false;
    folderCombo_->setCurrentIndex(idx);
    folderId_ = folderCombo_->itemData(idx).toString();
    folderName_ = folderCombo_->itemData(idx, gdriveFolderNameRole).toString();
    sync();
    return true;
}

void GDrivePanel::setAllowLoopbackEndpoints(bool allow) {
    if (allowLoopback_ == allow) return;
    allowLoopback_ = allow;
    validateClientInput();
}

void GDrivePanel::setStored(bool clientStored, bool sessionStored, bool known) {
    clientStored_ = clientStored;
    sessionStored_ = sessionStored;
    storedKnown_ = known;
    if (clientJsonInput_) {
        clientJsonInput_->setPlaceholderText(clientStored
            ? putgd::strings::settings::gdrive_panel::paste_import_a_desktop_oauth()
            : putgd::strings::settings::gdrive_panel::paste_desktop_oauth_client_json());
    }
    sync();
}

bool GDrivePanel::needsCustomClientRow() const {
    return !gdrive::hasBuiltInOAuthClient() || customClientShown_ || clientStored_ || hasTypedSecrets();
}

bool GDrivePanel::chooseClientFile() {
    if (!clientChooser_ || clientChooser_->isOpen()) return false;
    auto folder = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    if (folder.isEmpty() || !QFileInfo(folder).isDir()) folder = QDir::homePath();
    return clientChooser_->open(
        {FileDialog::Mode::Open, putgd::strings::core::window::title(putgd::strings::settings::gdrive_panel::import_google_oauth_client_json()), folder, {},
         {{putgd::strings::settings::gdrive_panel::json_files(), {QStringLiteral("*.json")}}}},
        [this](const FileDialog::Result& result) {
            if (result.failed()) {
                clientProblem_ = result.error;
                clientValid_ = false;
                if (clientFeedback_) {
                    Ui::role(clientFeedback_, "error");
                    clientFeedback_->setText(clientProblem_);
                    clientFeedback_->show();
                }
                emit secretsEdited();
                return;
            }
            if (!result.chosen()) return;
            importClientFile(result.path);
        });
}

bool GDrivePanel::importClientFile(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        clientProblem_ = putgd::strings::settings::gdrive_panel::couldnt_read_the_selected_oauth();
        clientValid_ = false;
        if (clientFeedback_) {
            Ui::role(clientFeedback_, "error");
            clientFeedback_->setText(clientProblem_);
            clientFeedback_->show();
        }
        emit secretsEdited();
        return false;
    }
    const QByteArray raw = file.read(gdrive::maximumClientJsonBytes + 1);
    file.close();
    if (raw.size() > gdrive::maximumClientJsonBytes) {
        clientProblem_ = putgd::strings::settings::gdrive_panel::the_selected_oauth_client_file();
        clientValid_ = false;
        if (clientFeedback_) {
            Ui::role(clientFeedback_, "error");
            clientFeedback_->setText(clientProblem_);
            clientFeedback_->show();
        }
        emit secretsEdited();
        return false;
    }
    QString text = QString::fromUtf8(raw);
    Error err;
    if (!gdrive::parseOAuthClientJson(text, allowLoopback_, &err)) {
        text.fill(QChar('\0'));
        importedClientJson_.fill(QChar('\0'));
        importedClientJson_.clear();
        clientFromFile_ = false;
        clientValid_ = false;
        clientProblem_ = err.message;
        if (clientFeedback_) {
            Ui::role(clientFeedback_, "error");
            clientFeedback_->setText(clientProblem_);
            clientFeedback_->show();
        }
        emit secretsEdited();
        return false;
    }
    const QSignalBlocker block(clientJsonInput_);
    clientJsonInput_->clear();
    importedClientJson_.fill(QChar('\0'));
    importedClientJson_ = std::move(text);
    clientFromFile_ = true;
    clientValid_ = true;
    clientProblem_.clear();
    if (clientFeedback_) {
        Ui::role(clientFeedback_, "success");
        clientFeedback_->setText(putgd::strings::settings::gdrive_panel::oauth_desktop_client_json_loaded());
        clientFeedback_->show();
    }
    emit secretsEdited();
    return true;
}

QString GDrivePanel::currentClientJson() const {
    if (!importedClientJson_.isEmpty()) return importedClientJson_;
    return clientJsonInput_ ? clientJsonInput_->text() : QString();
}

void GDrivePanel::validateClientInput() {
    const QString text = currentClientJson();
    if (text.isEmpty()) {
        clientValid_ = false;
        clientProblem_.clear();
        if (clientFeedback_) clientFeedback_->hide();
        return;
    }
    Error err;
    if (gdrive::parseOAuthClientJson(text, allowLoopback_, &err)) {
        clientValid_ = true;
        clientProblem_.clear();
        if (clientFeedback_) {
            Ui::role(clientFeedback_, "success");
            clientFeedback_->setText(clientFromFile_
                ? putgd::strings::settings::gdrive_panel::oauth_desktop_client_json_loaded()
                : putgd::strings::settings::gdrive_panel::oauth_desktop_client_json_ready());
            clientFeedback_->show();
        }
    } else {
        clientValid_ = false;
        clientProblem_ = err.message;
        if (clientFeedback_) {
            Ui::role(clientFeedback_, "error");
            clientFeedback_->setText(clientProblem_);
            clientFeedback_->show();
        }
    }
}

QMap<QString, QString> GDrivePanel::typedSecrets() const {
    const QString text = currentClientJson();
    if (text.isEmpty()) return {};
    return {{gdrive::oauthClientKey(), text}};
}

bool GDrivePanel::hasTypedSecrets() const {
    return !currentClientJson().isEmpty();
}

void GDrivePanel::setTypedSecrets(const QMap<QString, QString>& values) {
    const bool prev = loading_;
    loading_ = true;
    importedClientJson_.fill(QChar('\0'));
    importedClientJson_.clear();
    clientFromFile_ = false;
    const QString text = values.value(gdrive::oauthClientKey());
    if (clientJsonInput_) {
        const QSignalBlocker block(clientJsonInput_);
        clientJsonInput_->setText(text);
    }
    loading_ = prev;
    validateClientInput();
    sync();
}

void GDrivePanel::clearTypedSecrets() {
    const bool prev = loading_;
    loading_ = true;
    importedClientJson_.fill(QChar('\0'));
    importedClientJson_.clear();
    clientFromFile_ = false;
    clientValid_ = false;
    clientProblem_.clear();
    if (clientJsonInput_) {
        const QSignalBlocker block(clientJsonInput_);
        clientJsonInput_->clear();
    }
    if (clientFeedback_) {
        clientFeedback_->clear();
        clientFeedback_->hide();
    }
    loading_ = prev;
    sync();
}

QString GDrivePanel::testLabel() const {
    return shareByDefault_ ? putgd::strings::settings::gdrive_panel::test_upload_link() : putgd::strings::settings::gdrive_panel::test_upload();
}

void GDrivePanel::rebuildFolderItems() {
    if (!folderCombo_) return;
    const QSignalBlocker block(folderCombo_);
    folderCombo_->clear();

    if (folderId_.isEmpty()) {
        folderCombo_->addItem(putgd::strings::settings::gdrive_panel::choose_a_folder(), QString());
        folderCombo_->setItemData(0, QString(), gdriveFolderNameRole);
    }

    const int rootIdx = folderCombo_->count();
    folderCombo_->addItem(putgd::strings::settings::gdrive_panel::my_drive_root(), gdrive::rootFolderId);
    folderCombo_->setItemData(rootIdx, putgd::strings::settings::gdrive_panel::my_drive_root(), gdriveFolderNameRole);

    bool foundSelected = folderId_.isEmpty() || folderId_ == gdrive::rootFolderId;
    for (const auto& val : folders_) {
        const auto obj = val.toObject();
        const QString id = obj["id"].toString();
        const QString name = obj["name"].toString();
        if (id.isEmpty() || name.isEmpty() || id == gdrive::rootFolderId) continue;
        const int idx = folderCombo_->count();
        folderCombo_->addItem(name, id);
        folderCombo_->setItemData(idx, name, gdriveFolderNameRole);
        if (id == folderId_) foundSelected = true;
    }

    if (!foundSelected && !folderId_.isEmpty()) {
        const QString display = folderName_.isEmpty() ? folderId_ : folderName_;
        const int idx = folderCombo_->count();
        folderCombo_->addItem(display, folderId_);
        folderCombo_->setItemData(idx, display, gdriveFolderNameRole);
    }

    const int selectedIdx = folderCombo_->findData(folderId_);
    folderCombo_->setCurrentIndex(selectedIdx >= 0 ? selectedIdx : 0);
}

void GDrivePanel::sync() {
    if (!built_) return;
    const bool signingIn = signIn_ != SignIn::Idle;
    const bool signedIn = !accountId_.isEmpty() || !accountName_.isEmpty();
    const bool hasClient = gdrive::hasBuiltInOAuthClient() || clientStored_;

    QString statusText;
    switch (signIn_) {
    case SignIn::Starting:
        statusText = putgd::strings::settings::gdrive_panel::opening_google_sign_in();
        break;
    case SignIn::Waiting:
        statusText = putgd::strings::settings::gdrive_panel::finish_signing_in_to_google();
        break;
    case SignIn::BrowserFailed:
        statusText = putgd::strings::settings::gdrive_panel::couldnt_open_the_browser_google();
        break;
    case SignIn::Idle:
        statusText = signedIn
                         ? putgd::strings::settings::gdrive_panel::signed_in_as(accountName_.isEmpty() ? accountId_ : accountName_)
                         : putgd::strings::settings::gdrive_panel::signed_out();
        break;
    }
    accountStatus_->setText(statusText);

    clientRequirementHint_->setVisible(!signingIn && !hasClient && !signedIn);
    signInButton_->setText(signedIn ? putgd::strings::settings::gdrive_panel::sign_in_again() : putgd::strings::settings::gdrive_panel::sign_in_with_google());
    signInButton_->setVisible(!signingIn);
    signInButton_->setEnabled(!busy_ && hasClient);

    cancelSignIn_->setVisible(signingIn);
    cancelSignIn_->setEnabled(true);

    retryBrowser_->setVisible(signIn_ == SignIn::BrowserFailed || (signIn_ == SignIn::Waiting && signInUrl_.isValid()));
    retryBrowser_->setEnabled(signInUrl_.isValid());
    retryBrowser_->setText(signIn_ == SignIn::Waiting ? putgd::strings::settings::gdrive_panel::open_browser_again()
                                                      : putgd::strings::settings::gdrive_panel::opening_browser_again());

    signOutButton_->setVisible(signedIn && !signingIn);
    signOutButton_->setEnabled(!busy_);

    customClientToggle_->setVisible(gdrive::hasBuiltInOAuthClient() && !signingIn);
    customClientToggle_->setEnabled(!busy_);

    folderCombo_->setEnabled(!busy_ && signedIn);
    refreshFolders_->setEnabled(!busy_ && signedIn);
    createFolder_->setEnabled(!busy_ && signedIn);

    {
        const QSignalBlocker a(shareRadio_), b(privateRadio_);
        shareRadio_->setChecked(shareByDefault_);
        privateRadio_->setChecked(!shareByDefault_);
    }

    clearClientButton_->setVisible(clientStored_);
    clearClientButton_->setEnabled(!busy_ && clientStored_);
}

QJsonObject GDrivePanel::state() const {
    auto out = settings();
    out["provider"] = provider();
    out["builtInOAuthClient"] = gdrive::hasBuiltInOAuthClient();
    out["signIn"] = signIn_ == SignIn::Starting      ? QStringLiteral("starting")
                  : signIn_ == SignIn::Waiting       ? QStringLiteral("waiting")
                  : signIn_ == SignIn::BrowserFailed ? QStringLiteral("browserFailed")
                                                     : QStringLiteral("idle");
    out["signInUrl"] = signInUrl_.isValid() ? QJsonValue(signInUrl_.toString(QUrl::FullyEncoded)) : QJsonValue();
    out["hasClientInput"] = hasTypedSecrets();
    out["clientInputValid"] = clientValid_;
    out["clientFromFile"] = clientFromFile_;
    out["clientStored"] = clientStored_;
    out["sessionStored"] = sessionStored_;
    out["storedKnown"] = storedKnown_;
    out["clientProblem"] = clientProblem_;
    out["customClientShown"] = customClientShown_;
    out["clientChooser"] = clientChooser_ ? clientChooser_->state() : QJsonObject{};
    if (built_) {
        out["account"] = accountStatus_->text();
        out["folderDisplay"] = folderCombo_->currentText();
        out["folders"] = folders_;
        out["notice"] = notice_->isVisibleTo(this) ? QJsonValue(notice_->text()) : QJsonValue();
        out["actions"] = QJsonObject{
            {"signIn", signInButton_->isVisibleTo(this) && signInButton_->isEnabled()},
            {"cancelSignIn", cancelSignIn_->isVisibleTo(this)},
            {"openBrowser", retryBrowser_->isVisibleTo(this) && retryBrowser_->isEnabled()},
            {"signOut", signOutButton_->isVisibleTo(this) && signOutButton_->isEnabled()},
            {"refreshFolders", refreshFolders_->isVisibleTo(this) && refreshFolders_->isEnabled()},
            {"createFolder", createFolder_->isVisibleTo(this) && createFolder_->isEnabled()},
            {"clearClient", clearClientButton_->isVisibleTo(this) && clearClientButton_->isEnabled()}};
    }
    return out;
}
}

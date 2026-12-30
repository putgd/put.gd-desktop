#include "OAuthFolderPanel.h"
#include "PreferenceRows.h"
#include "Ui.h"
#include <QComboBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QRadioButton>
#include <QSignalBlocker>
#include <QVBoxLayout>

namespace putgd {
using Ui::Space;
using Ui::space;

void OAuthFolderPanel::buildCards(const RowBuilder& row, const QString& prefix, const CardText& text) {
    auto* page = new QVBoxLayout(this);
    page->setContentsMargins(0, 0, 0, 0);
    page->setSpacing(space(Space::xxl));

    auto* accountForm = PreferenceRows::card(page, text.account, text.accountHint);
    accountForm->parentWidget()->setObjectName(prefix + QStringLiteral("AccountSection"));

    auto* accountBox = new QWidget(this);
    accountBox->setObjectName(prefix + QStringLiteral("Account"));
    auto* accountColumn = new QVBoxLayout(accountBox);
    accountColumn->setContentsMargins(0, 0, 0, 0);
    accountColumn->setSpacing(space(Space::s));

    accountStatus_ = new QLabel(text.signedOut, accountBox);
    accountStatus_->setObjectName(prefix + QStringLiteral("AccountStatus"));
    accountStatus_->setWordWrap(true);
    accountStatus_->setTextFormat(Qt::PlainText);
    accountStatus_->setProperty("uiStatus", true);
    accountStatus_->setProperty("preferenceNote", true);
    Ui::role(accountStatus_, "secondary");
    accountColumn->addWidget(accountStatus_);

    clientRequirementHint_ = new QLabel(text.clientRequired, accountBox);
    clientRequirementHint_->setObjectName(prefix + QStringLiteral("ClientRequiredHint"));
    clientRequirementHint_->setWordWrap(true);
    clientRequirementHint_->setTextFormat(Qt::PlainText);
    clientRequirementHint_->setProperty("preferenceNote", true);
    Ui::role(clientRequirementHint_, "muted");
    accountColumn->addWidget(clientRequirementHint_);

    auto* buttons = new QHBoxLayout;
    buttons->setSpacing(space(Space::s));
    signInButton_ = new QPushButton(text.signIn, accountBox);
    signInButton_->setObjectName(prefix + QStringLiteral("SignIn"));
    Ui::role(signInButton_, "primary");
    cancelSignIn_ = new QPushButton(text.cancelSignIn, accountBox);
    cancelSignIn_->setObjectName(prefix + QStringLiteral("CancelSignIn"));
    retryBrowser_ = new QPushButton(text.openBrowserAgain, accountBox);
    retryBrowser_->setObjectName(prefix + QStringLiteral("RetryBrowser"));
    signOutButton_ = new QPushButton(text.signOut, accountBox);
    signOutButton_->setObjectName(prefix + QStringLiteral("SignOut"));
    for (auto* button : {signInButton_, cancelSignIn_, retryBrowser_, signOutButton_}) {
        button->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
        buttons->addWidget(button);
    }
    buttons->addStretch(1);
    accountColumn->addLayout(buttons);

    customClientToggle_ = new QPushButton(text.customClient, accountBox);
    customClientToggle_->setObjectName(prefix + QStringLiteral("UseCustomClient"));
    customClientToggle_->setFlat(true);
    customClientToggle_->setCheckable(true);
    customClientToggle_->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    accountColumn->addWidget(customClientToggle_, 0, Qt::AlignLeft);

    auto* scopeNote = new QLabel(text.scopeNote, accountBox);
    scopeNote->setObjectName(prefix + QStringLiteral("ScopeNote"));
    scopeNote->setWordWrap(true);
    scopeNote->setTextFormat(Qt::PlainText);
    scopeNote->setProperty("preferenceNote", true);
    Ui::role(scopeNote, "muted");
    accountColumn->addWidget(scopeNote);

    row(accountForm, text.accountLabel, accountBox, {});

    connect(signInButton_, &QPushButton::clicked, this, &OAuthFolderPanel::signInRequested);
    connect(cancelSignIn_, &QPushButton::clicked, this, &OAuthFolderPanel::cancelSignInRequested);
    connect(retryBrowser_, &QPushButton::clicked, this, &OAuthFolderPanel::browserRequested);
    connect(signOutButton_, &QPushButton::clicked, this, &OAuthFolderPanel::signOutRequested);
    connect(customClientToggle_, &QPushButton::toggled, this, [this](bool shown) {
        customClientShown_ = shown;
        sync();
        emit customClientToggled(shown);
    });

    auto* folderForm = PreferenceRows::card(page, text.folderSection);
    folderForm->parentWidget()->setObjectName(prefix + QStringLiteral("FolderSection"));

    auto* folderBox = new QWidget(this);
    folderBox->setObjectName(prefix + QStringLiteral("FolderPickerBox"));
    auto* folderLine = new QHBoxLayout(folderBox);
    folderLine->setContentsMargins(0, 0, 0, 0);
    folderLine->setSpacing(space(Space::s));

    folderCombo_ = Ui::choiceBox(folderBox);
    folderCombo_->setObjectName(prefix + QStringLiteral("Folder"));
    folderCombo_->setAccessibleName(text.uploadFolder);
    folderLine->addWidget(folderCombo_, 1);

    refreshFolders_ = new QPushButton(folderBox);
    refreshFolders_->setObjectName(prefix + QStringLiteral("RefreshFolders"));
    refreshFolders_->setAccessibleName(text.refreshFolders);
    refreshFolders_->setIcon(Ui::icon("refresh"));
    refreshFolders_->setFixedSize(Ui::scaled(36), Ui::scaled(36));
    refreshFolders_->setProperty("uiIconBase", QSize(20, 20));
    refreshFolders_->setIconSize(QSize(Ui::scaled(20), Ui::scaled(20)));
    refreshFolders_->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    refreshFolders_->setToolTip(text.refreshHint);
    folderLine->addWidget(refreshFolders_);

    createFolder_ = new QPushButton(text.newFolder, folderBox);
    createFolder_->setObjectName(prefix + QStringLiteral("CreateFolder"));
    createFolder_->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    createFolder_->setToolTip(text.newFolderHint);
    folderLine->addWidget(createFolder_);

    auto* folderRow = row(folderForm, text.uploadFolder, folderBox, text.folderHint);
    folderRow->setProperty("preferenceStacked", true);

    connect(refreshFolders_, &QPushButton::clicked, this, &OAuthFolderPanel::refreshFoldersRequested);
    connect(createFolder_, &QPushButton::clicked, this, &OAuthFolderPanel::createFolderRequested);

    auto* linksForm = PreferenceRows::card(page, text.links);
    linksForm->parentWidget()->setObjectName(prefix + QStringLiteral("LinksSection"));

    shareRadio_ = new QRadioButton(text.shareLink, this);
    shareRadio_->setObjectName(prefix + QStringLiteral("CreateShareLink"));
    privateRadio_ = new QRadioButton(text.keepPrivate, this);
    privateRadio_->setObjectName(prefix + QStringLiteral("KeepPrivate"));

    linksForm->addRow(PreferenceRows::radio(shareRadio_, text.shareHint, {}));
    linksForm->addRow(PreferenceRows::radio(privateRadio_, text.privateHint, {}));

    connect(shareRadio_, &QRadioButton::clicked, this, [this] {
        if (loading_) return;
        shareByDefault_ = true;
        sync();
        emit edited(QStringLiteral("shareByDefault"));
    });
    connect(privateRadio_, &QRadioButton::clicked, this, [this] {
        if (loading_) return;
        shareByDefault_ = false;
        sync();
        emit edited(QStringLiteral("shareByDefault"));
    });

    notice_ = new QLabel(this);
    notice_->setObjectName(prefix + QStringLiteral("Notice"));
    notice_->setWordWrap(true);
    notice_->setTextFormat(Qt::PlainText);
    notice_->setProperty("uiStatus", true);
    Ui::role(notice_, "secondary");
    page->addWidget(notice_);
    notice_->hide();
}

void OAuthFolderPanel::setSignIn(SignIn state, const QUrl& url) {
    signIn_ = state;
    if (state == SignIn::Idle) signInUrl_.clear();
    else if (url.isValid()) signInUrl_ = url;
    sync();
}

void OAuthFolderPanel::setShareByDefault(bool share) {
    shareByDefault_ = share;
    sync();
}

void OAuthFolderPanel::setCustomClientShown(bool shown) {
    if (!built_) return;
    customClientShown_ = shown;
    if (customClientToggle_ && customClientToggle_->isChecked() != shown) {
        const QSignalBlocker block(customClientToggle_);
        customClientToggle_->setChecked(shown);
    }
    sync();
}

void OAuthFolderPanel::setBusy(bool busy) {
    busy_ = busy;
    sync();
}

void OAuthFolderPanel::setNotice(const QString& text, bool warning) {
    if (!built_) return;
    notice_->setText(text);
    notice_->setVisible(!text.isEmpty());
    Ui::role(notice_, warning ? "warning" : "secondary");
}
}

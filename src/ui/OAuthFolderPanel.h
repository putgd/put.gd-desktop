#pragma once

#include <QJsonObject>
#include <QUrl>
#include <QWidget>
#include <functional>

class QComboBox;
class QFormLayout;
class QLabel;
class QPushButton;
class QRadioButton;

namespace putgd {
// The two destinations use different folder identifiers and credential editors.
// Keep those in their panels and share the cards and browser sign-in state.
class OAuthFolderPanel : public QWidget {
    Q_OBJECT
public:
    using QWidget::QWidget;
    using RowBuilder = std::function<QWidget*(QFormLayout*, const QString&, QWidget*, const QString&)>;
    virtual QJsonObject settings() const = 0;

    enum class SignIn { Idle, Starting, Waiting, BrowserFailed };
    void setSignIn(SignIn state, const QUrl& url = {});
    SignIn signIn() const { return signIn_; }
    QUrl signInUrl() const { return signInUrl_; }

    void setShareByDefault(bool share);
    bool shareByDefault() const { return shareByDefault_; }

    bool customClientShown() const { return customClientShown_; }
    void setCustomClientShown(bool shown);
    void setBusy(bool busy);
    void setNotice(const QString& text, bool warning = false);

signals:
    void edited(const QString& field);
    void secretsEdited();
    void signInRequested();
    void cancelSignInRequested();
    void browserRequested();
    void signOutRequested();
    void refreshFoldersRequested();
    void createFolderRequested();
    void clearClientRequested();
    void customClientToggled(bool shown);

protected:
    struct CardText {
        QString account;
        QString accountHint;
        QString signedOut;
        QString clientRequired;
        QString signIn;
        QString cancelSignIn;
        QString openBrowserAgain;
        QString signOut;
        QString customClient;
        QString scopeNote;
        QString accountLabel;
        QString folderSection;
        QString uploadFolder;
        QString refreshFolders;
        QString refreshHint;
        QString newFolder;
        QString newFolderHint;
        QString folderHint;
        QString links;
        QString shareLink;
        QString keepPrivate;
        QString shareHint;
        QString privateHint;
    };
    void buildCards(const RowBuilder& row, const QString& prefix, const CardText& text);
    virtual void sync() = 0;

    bool built_ = false;
    bool loading_ = false;
    bool busy_ = false;
    bool customClientShown_ = false;
    bool shareByDefault_ = true;
    SignIn signIn_ = SignIn::Idle;
    QUrl signInUrl_;

    QLabel* accountStatus_ = nullptr;
    QLabel* clientRequirementHint_ = nullptr;
    QLabel* notice_ = nullptr;

    QPushButton* signInButton_ = nullptr;
    QPushButton* cancelSignIn_ = nullptr;
    QPushButton* retryBrowser_ = nullptr;
    QPushButton* signOutButton_ = nullptr;
    QPushButton* customClientToggle_ = nullptr;

    QComboBox* folderCombo_ = nullptr;
    QPushButton* refreshFolders_ = nullptr;
    QPushButton* createFolder_ = nullptr;

    QRadioButton* shareRadio_ = nullptr;
    QRadioButton* privateRadio_ = nullptr;
};
}

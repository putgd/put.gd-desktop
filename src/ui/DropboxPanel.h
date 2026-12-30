#pragma once
#include "OAuthFolderPanel.h"
#include <QJsonArray>
#include <QMap>

class QLineEdit;

namespace putgd {
// Destinations → Dropbox (#2359).
// Owns the Account, Where files go, and Links cards plus the optional Credentials App key
// override row. Never echoes or persists OAuth tokens or App keys in settings.
class DropboxPanel final : public OAuthFolderPanel {
    Q_OBJECT
public:
    explicit DropboxPanel(QWidget* parent = nullptr);
    ~DropboxPanel() override;

    static QString provider();
    static QJsonObject defaultSettings();

    void build(const RowBuilder& row, const RowBuilder& credentialRow);
    QList<QWidget*> credentialRows() const { return credentialRows_; }

    void setSettings(const QJsonObject& settings);
    QJsonObject settings() const override;

    // Subfolder catalog returned by inspectAccount / connectAccount / createFolder.
    void setFolders(const QJsonArray& folders, const QString& selectFolderPath = {}, const QString& selectFolderName = {});
    void selectFolder(const QString& folderPath, const QString& folderName);
    bool setFolderByPath(const QString& folderPath);
    // Custom App key override controls (Credentials card).
    void setStored(bool clientStored, bool sessionStored, bool known);
    bool needsCustomClientRow() const;

    QMap<QString, QString> typedSecrets() const;
    bool hasTypedSecrets() const;
    bool inputValid() const { return clientValid_; }
    QString inputProblem() const { return clientProblem_; }
    void setTypedSecrets(const QMap<QString, QString>& values);
    void clearTypedSecrets();

    QString testLabel() const;

    // Non-secret form state for ui.dropboxDestination and tests.
    QJsonObject state() const;

private:
    QString currentAppKey() const;
    void validateClientInput();
    void rebuildFolderItems();
    void sync() override;

    bool clientStored_ = false;
    bool sessionStored_ = false;
    bool storedKnown_ = false;
    bool clientValid_ = false;

    QString apiUrl_;
    QString accountId_;
    QString accountName_;
    QString folderPath_;
    QString folderName_;
    int connectTimeoutMs_ = 10000;
    int requestTimeoutMs_ = 600000;

    QJsonArray folders_;

    QString clientProblem_;

    QList<QWidget*> credentialRows_;
    QLabel* clientFeedback_ = nullptr;

    QLineEdit* appKeyInput_ = nullptr;
    QPushButton* clearClientButton_ = nullptr;
};
}

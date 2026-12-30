#pragma once
#include "OAuthFolderPanel.h"
#include <QJsonArray>
#include <QMap>

class QLineEdit;

namespace putgd {
class FileDialog;

// Destinations → Google Drive (#2346).
// Owns the Account, Where files go, and Links cards plus the Credentials OAuth client
// JSON row and FileDialog. Never echoes or persists OAuth client secrets or tokens.
class GDrivePanel final : public OAuthFolderPanel {
    Q_OBJECT
public:
    explicit GDrivePanel(QWidget* parent = nullptr);
    ~GDrivePanel() override;

    static QString provider();
    static QJsonObject defaultSettings();

    void build(const RowBuilder& row, const RowBuilder& credentialRow);
    QList<QWidget*> credentialRows() const { return credentialRows_; }

    void setSettings(const QJsonObject& settings);
    QJsonObject settings() const override;

    // Folder catalog returned by inspectAccount / connectAccount / createFolder.
    void setFolders(const QJsonArray& folders, const QString& selectFolderId = {}, const QString& selectFolderName = {});
    void selectFolder(const QString& folderId, const QString& folderName);
    bool setFolderById(const QString& folderId);
    // Custom OAuth Desktop client JSON controls (Credentials card).
    void setAllowLoopbackEndpoints(bool allow);
    void setStored(bool clientStored, bool sessionStored, bool known);
    bool needsCustomClientRow() const;

    bool chooseClientFile();
    bool importClientFile(const QString& path);
    FileDialog& clientChooser() { return *clientChooser_; }

    QMap<QString, QString> typedSecrets() const;
    bool hasTypedSecrets() const;
    bool inputValid() const { return clientValid_; }
    QString inputProblem() const { return clientProblem_; }
    void setTypedSecrets(const QMap<QString, QString>& values);
    void clearTypedSecrets();

    QString testLabel() const;

    // Non-secret form state for ui.gdriveDestination and tests.
    QJsonObject state() const;

private:
    QString currentClientJson() const;
    void validateClientInput();
    void rebuildFolderItems();
    void sync() override;

    bool allowLoopback_ = false;
    bool clientStored_ = false;
    bool sessionStored_ = false;
    bool storedKnown_ = false;
    bool clientFromFile_ = false;
    bool clientValid_ = false;

    QString apiUrl_;
    QString accountId_;
    QString accountName_;
    QString folderId_;
    QString folderName_;
    int connectTimeoutMs_ = 10000;
    int requestTimeoutMs_ = 600000;

    QJsonArray folders_;

    QString importedClientJson_;
    QString clientProblem_;

    QList<QWidget*> credentialRows_;
    QLabel* clientFeedback_ = nullptr;

    QLineEdit* clientJsonInput_ = nullptr;
    QPushButton* importClientButton_ = nullptr;
    QPushButton* clearClientButton_ = nullptr;
    FileDialog* clientChooser_ = nullptr;
};
}

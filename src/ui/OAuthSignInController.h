#pragma once

#include <QJsonObject>
#include <QUrl>

namespace putgd {
class OAuthFolderPanel;
class SettingsWindow;

// Bind the selected panel to its own setup job. SettingsWindow owns the state
// so a browser result arriving after a destination change can be ignored.
struct OAuthSignInController {
    SettingsWindow& window;
    OAuthFolderPanel* panel;
    QString& setup;
    QString& adopted;
    bool& cancelPending;
    bool (*allowed)(const QUrl&, const QJsonObject&);

    void receive(const QString& setupId, const QUrl& url) const;
    void openBrowser() const;
    void cancel() const;
};
}

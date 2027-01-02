#pragma once
#include "core/Error.h"
#include "core/Settings.h"
#include <QDialog>
#include <QJsonObject>
#include <QKeySequence>
#include <QSet>
#include <functional>
#include <optional>

class QCheckBox;
class QComboBox;
class QLabel;
class QPushButton;
class QWidget;

namespace putgd {
class ExtraHotkeyDialog final : public QDialog {
 Q_OBJECT
public:
 using RecordingControl = std::function<void(bool, std::function<void(Error)>)>;

 ExtraHotkeyDialog(const QJsonObject& document,
                   const QJsonObject& shortcutStatus,
                   const QHash<QString, bool>& encryptChecked,
                   RecordingControl recordingControl,
                   const std::optional<ExtraHotkey>& editing = std::nullopt,
                   QWidget* parent = nullptr);
 ~ExtraHotkeyDialog() override;

 ExtraHotkey result() const;
 // True when Add mode selected Capture region + Clipboard only while Copy image from region is unassigned.
 bool assignsBuiltInCopyImage() const;

protected:
 bool eventFilter(QObject* watched, QEvent* event) override;
 void closeEvent(QCloseEvent* event) override;

private:
 void rebuildSendTo(const QString& keepValue = {});
 void updateDynamicRows();
 void updateAcceptEnabled();
 void startRecording();
 void stopRecording();
 void setRecordedKey(const QString& portable);
 QString findDuplicateLabel(const QString& portable) const;
 bool destinationCanEncrypt(const QJsonObject& profile) const;
 bool destinationSupportsSharing(const QJsonObject& profile) const;
 QJsonObject selectedProfile() const;

 QJsonObject document_;
 QJsonObject shortcutStatus_;
 QHash<QString, bool> encryptChecked_;
 RecordingControl recordingControl_;
 std::optional<ExtraHotkey> editing_;

 QComboBox* capture_ = nullptr;
 QComboBox* sendTo_ = nullptr;
 QLabel* sendToHint_ = nullptr;

 QWidget* encryptRowLabel_ = nullptr;
 QWidget* encryptRowField_ = nullptr;
 QCheckBox* encryptCheck_ = nullptr;
 QLabel* alwaysEncrypted_ = nullptr;
 QLabel* localUnencrypted_ = nullptr;
 QLabel* encryptNeedsTest_ = nullptr;
 QLabel* encryptUnsupported_ = nullptr;

 QWidget* sharingRowLabel_ = nullptr;
 QWidget* sharingRowField_ = nullptr;
 QComboBox* sharing_ = nullptr;

 QPushButton* keyButton_ = nullptr;
 QPushButton* clearKey_ = nullptr;
 QLabel* keyError_ = nullptr;
 QPushButton* acceptButton_ = nullptr;

 QString shortcut_;
 bool recording_ = false;
 bool duplicateError_ = false;
 bool hadEncryptIntent_ = false;
 bool encryptIncompatible_ = false;
 bool editingRemovedDestination_ = false;
 QKeySequence pendingChord_;
 QSet<int> heldKeys_;
};
}

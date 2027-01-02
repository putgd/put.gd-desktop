#pragma once
#include <QElapsedTimer>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QKeySequence>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <QWidget>
#include "core/Error.h"
#include "core/Settings.h"
#include <functional>
#include <memory>
#include <optional>

class QFormLayout;
class QLabel;
class QLineEdit;
class QMenu;
class QPushButton;
class QToolButton;

namespace putgd {
namespace Ui { class Banner; }
class ShortcutKeyboard;

class ShortcutEditor final : public QWidget {
public:
 explicit ShortcutEditor(QWidget* parent = nullptr);
 ~ShortcutEditor() override;

 using RecordingControl = std::function<void(bool, std::function<void(Error)>)>;
 using RefreshAction = std::function<void(std::function<void(Error, QJsonObject)>)>;
 using ActionCallback = std::function<void(const QString&, std::function<void(Error, QJsonObject)>)>;

 void setRecordingControl(RecordingControl control) { recordingControl_ = std::move(control); }
 void setRefreshAction(RefreshAction action) { refreshAction_ = std::move(action); }
 void setRestoreAction(ActionCallback action) { restoreAction_ = std::move(action); }
 void setClearBackendAction(ActionCallback action) { clearBackendAction_ = std::move(action); }
 void setPromptChanged(std::function<void()> action) { promptChanged_ = std::move(action); }

 void cancelRecording();
 void setActions(const QJsonObject&);
 QJsonObject actions(const QJsonObject&) const;
 void setStatus(const QJsonObject&);

 // Extra hotkeys (#2514): more lines under a capture, each with an output of its own. A line being
 // made isn't part of extraHotkeys() until its key was recorded or left as "Not set".
 void setDocument(const QJsonObject& document);
 void setExtraHotkeys(const QJsonArray& extras);
 QJsonArray extraHotkeys() const;
 bool extraHotkeysTouched() const { return extrasTouched_; }
 void extrasSaved(const QJsonArray& extras); // what the file holds once nothing waits to be saved
 void setExtrasChanged(std::function<void()> changed) { extrasChanged_ = std::move(changed); }
 void setOpenCheck(std::function<void(const QString& profileId)> open) { openCheck_ = std::move(open); }
 void setOpenOutput(std::function<void(const QString& action)> open) { openOutput_ = std::move(open); }
 void setCommandReadiness(const QJsonObject& capabilities);

 // Agent interface (ui.hotkeys): drives the page through its own path.
 QJsonObject inspectState() const;
 // Returns {error, needsSave, backendDone}: when a backend-only restore/clear is triggered without a config change,
 // reply is invoked once the backend answers; otherwise reply is invoked synchronously after updating the draft bridge.
 void setHotkeyFromAgent(const QString& action, const QString& portable, std::function<void(Error, bool needsSave)> reply);
 void clearHotkeyFromAgent(const QString& action, std::function<void(Error, bool needsSave)> reply);
 void restoreHotkeyFromAgent(const QString& action, std::function<void(Error)> reply);
 void checkFromAgent(std::function<void(Error)> reply);

 const QHash<QString, QLineEdit*>& editors() const { return editors_; }

protected:
 bool eventFilter(QObject*, QEvent*) override;

private:
 struct Row;
 struct PendingAnnouncement {
  QString action;
  QString key;
  bool clear = false;
  quint64 editGeneration = 0;
 };
 struct RowPresentation {
  QString state;
  QString key;
  QString shownKey;
  QStringList actual;
  QString previous;
  QString owner;
  QString reason;
  QString bindingNote;
  QString bindingTone; // danger, warning, muted, neutral
  QString restoreLabel;
  QString commandNote;
  QString commandReason;
  bool canClear = false;
  bool portalWithdraw = false;
  bool canRestore = false;
  bool editable = true;
  bool countsAttention = false;
  bool attentionCanFire = false;
  bool attentionDanger = false;
  bool pendingPast2s = false;
 };

 Row* makeRow(const QString& action, const QString& group, QWidget* card, QFormLayout* form);
 void addExtra(const QString& base);
 void chooseExtra(const QString& id);
 void removeExtra(const QString& id, bool offerUndo = true);
 void undoRemove();
 void dropUndo();
 void keepUnfinished(const QString& id);
 void extrasEdited();
 void noteNames();
 void fillOutputs(Row* row);
 void fillAddRow();
 void outputNoteFor(Row* row, const QString& key);
 bool encrypts(const Settings::ExtraHotkey& extra) const;
 bool needsCheck(const Settings::ExtraHotkey& extra) const;
 QString sameOutput(const Row* row) const;
 bool destinationKnown(const QString& profileId) const;
 QString freeExtraId() const;

 void startRecording(const QString& action);
 void finishRecording(bool announceCancel = false, const QString& prepareError = {}, std::function<void(Error)> afterResume = {});
 void settlePendingResumes(const Error& error);
 void whenResumed(std::function<void(Error)> cb);
 void clearRow(const QString& action, bool focusRow = true, std::function<void(Error)> backendDone = {});
 void triggerCheck(std::function<void(Error)> done = {});
 void triggerRestore(const QString& action, std::function<void(Error)> done = {}, const QString& forcedTarget = {});
 void refreshAll();
 void updateWidthsAndStacking();
 void applyStacking(Row* row);
 void announce(const QString& message);
 void updateThemeColors();
 RowPresentation computeRow(const QString& action) const;
 QString holderKey() const;
 QString holderProse() const;
 bool wholePageUnavailable() const;
 bool captureAvailable() const;
 QString findDuplicateAction(const QString& excludingAction, const QString& portable) const;

 QLabel* holder_ = nullptr;
 QWidget* statusSlot_ = nullptr;
 QLabel* statusText_ = nullptr;
 QPushButton* statusAction_ = nullptr;
 Ui::Banner* unavailableBanner_ = nullptr;
 QLabel* announcer_ = nullptr;
 QWidget* groups_ = nullptr;

 QHash<QString, Row*> rows_;
 QStringList extras_; // ids, in the order their lines were made
 QFormLayout* captureForm_ = nullptr;
 QWidget* captureCard_ = nullptr;
 QToolButton* addRow_ = nullptr;
 QWidget* undoRow_ = nullptr;
 QJsonObject document_;
 std::function<void()> extrasChanged_;
 std::function<void(const QString&)> openOutput_, openCheck_;
 QMenu* addMenu_ = nullptr;
 std::optional<Settings::ExtraHotkey> removed_; // the line Undo brings back
 int removedAt_ = 0;
 bool extrasTouched_ = false;
 bool extrasDue_ = false;
 QHash<QString, QLineEdit*> editors_;
 QJsonObject status_;
 QJsonObject capabilities_;

 RecordingControl recordingControl_;
 RefreshAction refreshAction_;
 ActionCallback restoreAction_;
 ActionCallback clearBackendAction_;
 std::function<void()> promptChanged_;

 std::unique_ptr<ShortcutKeyboard> keyboard_;
 QString recordingAction_;
 QString recordingRefusal_;
 QHash<QString, QString> prepareErrors_;
 QKeySequence chord_;
 QSet<quint64> pressed_;
 QSet<quint64> heldNonModifiers_;
 quint64 recordingGeneration_ = 0;
 QHash<quint64, QList<std::function<void(Error)>>> pendingResumeCallbacks_;
 bool resumingRecording_ = false;
 QString resumingAction_;
 bool resumingActionNeedsRestore_ = false;
 QString resumingActionRestoreTarget_;
 bool recordingReady_ = false;
 bool recordingPreparingShown_ = false;
 bool recordingActionNeedsRestore_ = false;
 QString recordingActionRestoreTarget_;
 bool pendingMouseFocusCancel_ = false;
 int preRecordingHolderHeight_ = 0;
 QPointer<QPushButton> canceledMouseRelease_;

 QTimer prepareTimer_;
 QTimer pendingTick_;
 QHash<QString, QElapsedTimer> pendingSince_;
 QSet<QString> userEditPending_;
 bool checking_ = false;
 QString checkError_;
 int preCheckCount_ = 0;
 bool preCheckUpdateOnly_ = false;
 bool preCheckDeclined_ = false;
 bool checkHadFocus_ = false;
 PendingAnnouncement pendingAnnouncement_;
 int sharedKeyWidth_ = 0;
};
}

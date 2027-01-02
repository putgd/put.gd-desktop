#include "ExtraHotkeyDialog.h"
#include "Dialog.h"
#include "RoundedBox.h"
#include "Theme.h"
#include "Ui.h"
#include "UiMetrics.h"
#include "core/CommandText.h"
#include "putgd/strings/core.h"
#include "putgd/strings/settings.h"
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QKeyEvent>
#include <QLabel>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QStyleOptionButton>
#include <QVBoxLayout>

namespace putgd {
namespace {
using Ui::Space;
using Ui::space;

// Keycap button styled identically to ShortcutEditor's KeyButton using Ui::paintRoundedBox.
class DialogKeyButton final : public QPushButton {
public:
 explicit DialogKeyButton(QWidget* parent = nullptr) : QPushButton(parent) {
  setFocusPolicy(Qt::StrongFocus);
  setCursor(Qt::PointingHandCursor);
  setMinimumHeight(Ui::scaled(Ui::Metric::control));
  setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
 }
 void setState(bool set, bool recording, bool danger) {
  set_ = set;
  recording_ = recording;
  danger_ = danger;
  update();
 }

protected:
 void paintEvent(QPaintEvent*) override {
  QPainter p(this);
  p.setRenderHint(QPainter::Antialiasing);
  const auto& c = Theme::current();
  const bool light = Theme::scheme() == Theme::Scheme::Light;
  const QColor filled = light ? c.surface : c.surfaceRaised;
  const QColor hoverFill = light ? c.selected : Ui::mix(c.surfaceRaised, c.selected, 0.65);

  QStyleOptionButton opt;
  initStyleOption(&opt);
  const bool hover = isEnabled() && (opt.state & QStyle::State_MouseOver);
  const bool down = isEnabled() && (opt.state & QStyle::State_Sunken);
  const bool kbdFocus = hasFocus() && Ui::keyboardFocus(this);

  QColor fill = set_ || recording_ ? (down ? c.selected : hover ? hoverFill : filled)
                                   : (hover || hasFocus() ? Ui::mix(c.surface, c.surfaceRaised, 0.55) : QColor());
  QColor stroke = danger_ ? c.danger : recording_ || kbdFocus ? c.accent : c.controlOutline;
  qreal strokeWidth = (danger_ || recording_ || kbdFocus) ? 2.0 : 1.0;
  QColor ink = set_ ? c.text : recording_ ? c.textSecondary : c.textMuted;

  Ui::paintRoundedBox(&p, QRectF(rect()), fill, stroke, Ui::scaled(Ui::Metric::radius), strokeWidth);
  QFont f = set_ ? Ui::monoFont(Ui::Type::technical) : Ui::font(Ui::Type::body);
  if (set_) f.setWeight(QFont::Medium);
  p.setFont(f);
  p.setPen(ink);
  const QRect textRect = rect().adjusted(space(Space::m), 0, -space(Space::m), 0);
  p.drawText(textRect, Qt::AlignLeft | Qt::AlignVCenter, p.fontMetrics().elidedText(text(), Qt::ElideRight, textRect.width()));
 }

private:
 bool set_ = false;
 bool recording_ = false;
 bool danger_ = false;
};

bool isModifierKey(int key) {
 return key == Qt::Key_Control || key == Qt::Key_Shift || key == Qt::Key_Alt ||
        key == Qt::Key_Meta || key == Qt::Key_AltGr || key == Qt::Key_Super_L ||
        key == Qt::Key_Super_R || key == Qt::Key_Hyper_L || key == Qt::Key_Hyper_R;
}

QString extraTargetPhrase(const ExtraHotkey& hk, const QJsonObject& doc) {
 if (hk.output == QLatin1String("clipboard")) return putgd::strings::settings::extra_hotkeys::row_to_clipboard();
 if (hk.output == QLatin1String("local")) return putgd::strings::settings::extra_hotkeys::row_to_local();
 QJsonObject profile;
 for (const auto& entry : doc["profiles"].toArray())
  if (entry.toObject()["id"].toString() == hk.profileId) { profile = entry.toObject(); break; }
 if (profile.isEmpty()) return putgd::strings::settings::extra_hotkeys::row_removed_destination();
 const auto lbl = profile["label"].toString().trimmed().isEmpty() ? hk.profileId : profile["label"].toString().trimmed();
 const bool enc = hk.encrypt || profile["encrypt"].toObject().value("mode").toString(QStringLiteral("off")) != QLatin1String("off");
 const bool priv = hk.publicationMode == QLatin1String("private");
 if (priv && enc) return putgd::strings::settings::extra_hotkeys::row_to_destination_private_encrypted(lbl);
 if (enc) return putgd::strings::settings::extra_hotkeys::row_to_destination_encrypted(lbl);
 if (priv) return putgd::strings::settings::extra_hotkeys::row_to_destination_private(lbl);
 return putgd::strings::settings::extra_hotkeys::row_to_destination(lbl);
}
} // namespace

ExtraHotkeyDialog::ExtraHotkeyDialog(const QJsonObject& document,
                                     const QJsonObject& shortcutStatus,
                                     const QHash<QString, bool>& encryptChecked,
                                     RecordingControl recordingControl,
                                     const std::optional<ExtraHotkey>& editing,
                                     QWidget* parent)
 : QDialog(parent),
   document_(document),
   shortcutStatus_(shortcutStatus),
   encryptChecked_(encryptChecked),
   recordingControl_(std::move(recordingControl)),
   editing_(editing) {
 setObjectName("extraHotkeyDialog");
 const QString heading = editing_ ? putgd::strings::settings::extra_hotkeys::edit_title()
                                  : putgd::strings::settings::extra_hotkeys::add_title();
 setWindowTitle(putgd::strings::core::window::title(heading));
 setModal(true);
 setFixedWidth(Ui::scaled(460));

 auto* root = new QVBoxLayout(this);
 root->setContentsMargins(space(Space::xl), space(Space::l) + space(Space::xs), space(Space::xl), space(Space::l));
 root->setSpacing(space(Space::m));
 root->setSizeConstraint(QLayout::SetMinAndMaxSize);

 auto* form = new QFormLayout;
 Ui::styleForm(form);
 form->setHorizontalSpacing(space(Space::l));
 form->setVerticalSpacing(space(Space::m));
 root->addLayout(form);

 // 1. Capture
 capture_ = Ui::choiceBox(this);
 capture_->setObjectName("extraHotkeyCapture");
 capture_->setMinimumWidth(Ui::scaled(280));
 for (const auto& action : Settings::extraHotkeyCaptureActions()) {
  capture_->addItem(Settings::actionLabel(action), action);
 }
 form->addRow(Ui::settingLabel(putgd::strings::settings::extra_hotkeys::capture_label(), {}, capture_, this), capture_);

 // 2. Send to
 auto* sendToWrap = new QWidget(this);
 auto* sendToBox = new QVBoxLayout(sendToWrap);
 sendToBox->setContentsMargins(0, 0, 0, 0);
 sendToBox->setSpacing(space(Space::xs));
 sendTo_ = Ui::choiceBox(sendToWrap);
 sendTo_->setObjectName("extraHotkeySendTo");
 sendTo_->setMinimumWidth(Ui::scaled(280));
 sendToBox->addWidget(sendTo_);
 sendToHint_ = Ui::label({}, "muted", sendToWrap);
 sendToHint_->setObjectName("extraHotkeySendToHint");
 sendToHint_->setWordWrap(true);
 sendToHint_->hide();
 sendToBox->addWidget(sendToHint_);
 form->addRow(Ui::settingLabel(putgd::strings::settings::extra_hotkeys::send_to_label(), {}, sendTo_, this), sendToWrap);

 // 3. Encrypt (conditional)
 encryptRowLabel_ = new QWidget(this);
 encryptRowField_ = new QWidget(this);
 auto* encryptBox = new QVBoxLayout(encryptRowField_);
 encryptBox->setContentsMargins(0, 0, 0, 0);
 encryptBox->setSpacing(space(Space::xs));
 encryptCheck_ = new QCheckBox(putgd::strings::settings::extra_hotkeys::encrypt_checkbox(), encryptRowField_);
 encryptCheck_->setObjectName("extraHotkeyEncrypt");
 encryptBox->addWidget(encryptCheck_);
 alwaysEncrypted_ = Ui::label({}, "muted", encryptRowField_);
 alwaysEncrypted_->setObjectName("extraHotkeyAlwaysEncrypted");
 alwaysEncrypted_->setWordWrap(true);
 alwaysEncrypted_->hide();
 encryptBox->addWidget(alwaysEncrypted_);
 localUnencrypted_ = Ui::label(putgd::strings::settings::extra_hotkeys::local_copy_unencrypted(), "muted", encryptRowField_);
 localUnencrypted_->setObjectName("extraHotkeyLocalUnencrypted");
 localUnencrypted_->setWordWrap(true);
 localUnencrypted_->hide();
 encryptBox->addWidget(localUnencrypted_);
 encryptNeedsTest_ = Ui::label(putgd::strings::settings::extra_hotkeys::encrypt_needs_test(), "warning", encryptRowField_);
 encryptNeedsTest_->setObjectName("extraHotkeyEncryptNeedsTest");
 encryptNeedsTest_->setWordWrap(true);
 encryptNeedsTest_->hide();
 encryptBox->addWidget(encryptNeedsTest_);
 encryptUnsupported_ = Ui::label({}, "warning", encryptRowField_);
 encryptUnsupported_->setObjectName("extraHotkeyEncryptUnsupported");
 encryptUnsupported_->setWordWrap(true);
 encryptUnsupported_->hide();
 encryptBox->addWidget(encryptUnsupported_);
 form->addRow(encryptRowLabel_, encryptRowField_);

 // 4. Sharing (conditional)
 sharing_ = Ui::choiceBox(this);
 sharing_->setObjectName("extraHotkeySharing");
 sharing_->setMinimumWidth(Ui::scaled(280));
 sharing_->addItem(putgd::strings::settings::settings_window::destination(), QStringLiteral("default"));
 sharing_->addItem(putgd::strings::settings::settings_window::create_a_share_link(), QStringLiteral("share"));
 sharing_->addItem(putgd::strings::settings::settings_window::keep(), QStringLiteral("private"));
 sharingRowLabel_ = Ui::settingLabel(putgd::strings::settings::extra_hotkeys::sharing_label(), {}, sharing_, this);
 sharingRowField_ = sharing_;
 form->addRow(sharingRowLabel_, sharingRowField_);

 // 5. Hotkey
 auto* keyWrap = new QWidget(this);
 auto* keyCol = new QVBoxLayout(keyWrap);
 keyCol->setContentsMargins(0, 0, 0, 0);
 keyCol->setSpacing(space(Space::xs));
 auto* keyLine = new QHBoxLayout;
 keyLine->setContentsMargins(0, 0, 0, 0);
 keyLine->setSpacing(space(Space::xs));
 auto* kb = new DialogKeyButton(keyWrap);
 kb->setObjectName("extraHotkeyRecorder");
 kb->setAutoDefault(false);
 kb->setDefault(false);
 kb->setText(putgd::strings::settings::extra_hotkeys::select_to_set());
 kb->installEventFilter(this);
 keyButton_ = kb;
 keyLine->addWidget(keyButton_, 1);
 clearKey_ = new QPushButton(Ui::chromeIcon("close"), {}, keyWrap);
 clearKey_->setObjectName("extraHotkeyClearKey");
 clearKey_->setAutoDefault(false);
 clearKey_->setDefault(false);
 clearKey_->setIconSize(QSize(Ui::scaled(12), Ui::scaled(12)));
 clearKey_->setFixedSize(Ui::scaled(28), Ui::scaled(28));
 clearKey_->setAccessibleName(putgd::strings::settings::shortcut_editor::clear_hotkey_tip());
 clearKey_->setToolTip(putgd::strings::settings::shortcut_editor::clear_hotkey_tip());
 Ui::role(clearKey_, "quiet");
 auto clearPolicy = clearKey_->sizePolicy();
 clearPolicy.setRetainSizeWhenHidden(true);
 clearKey_->setSizePolicy(clearPolicy);
 clearKey_->hide();
 keyLine->addWidget(clearKey_, 0, Qt::AlignVCenter);
 keyCol->addLayout(keyLine);
 keyError_ = Ui::label({}, "error", keyWrap);
 keyError_->setObjectName("extraHotkeyKeyError");
 keyError_->setWordWrap(true);
 keyError_->hide();
 keyCol->addWidget(keyError_);
 form->addRow(Ui::settingLabel(putgd::strings::settings::extra_hotkeys::hotkey_label(), {}, keyButton_, this), keyWrap);

 // 6. Footer buttons
 auto* buttons = new QHBoxLayout;
 buttons->setContentsMargins(0, space(Space::s), 0, 0);
 buttons->setSpacing(space(Space::s));
 buttons->addStretch(1);
 auto* cancel = new QPushButton(putgd::strings::settings::shorteners::cancel(), this);
 cancel->setObjectName("extraHotkeyCancel");
 cancel->setAutoDefault(false);
 cancel->setDefault(false);
 Ui::role(cancel, "quiet");
 acceptButton_ = new QPushButton(editing_ ? putgd::strings::settings::extra_hotkeys::save_button()
                                          : putgd::strings::settings::extra_hotkeys::add_button(), this);
 acceptButton_->setObjectName("extraHotkeyConfirm");
 Ui::role(acceptButton_, "primary");
 acceptButton_->setAutoDefault(true);
 acceptButton_->setDefault(true);
 buttons->addWidget(cancel);
 buttons->addWidget(acceptButton_);
 root->addLayout(buttons);

 connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
 connect(acceptButton_, &QPushButton::clicked, this, [this] {
  stopRecording();
  accept();
 });
 connect(capture_, &QComboBox::currentIndexChanged, this, [this] {
  rebuildSendTo(sendTo_->currentData().toString());
  updateDynamicRows();
  updateAcceptEnabled();
 });
 connect(sendTo_, &QComboBox::currentIndexChanged, this, [this] {
  updateDynamicRows();
  updateAcceptEnabled();
 });
 connect(encryptCheck_, &QCheckBox::toggled, this, [this](bool checked) {
  hadEncryptIntent_ = checked;
  updateDynamicRows();
  updateAcceptEnabled();
 });
 connect(keyButton_, &QPushButton::clicked, this, [this] {
  if (recording_) stopRecording();
  else startRecording();
 });
 connect(clearKey_, &QPushButton::clicked, this, [this] {
  stopRecording();
  setRecordedKey({});
 });

 // Seed initial values
 if (editing_) {
  const int capIdx = capture_->findData(editing_->action);
  if (capIdx >= 0) capture_->setCurrentIndex(capIdx);
  QString sendData;
  if (editing_->output == QLatin1String("clipboard")) sendData = QStringLiteral("clipboard");
  else if (editing_->output == QLatin1String("local")) sendData = QStringLiteral("local");
  else if (!editing_->profileId.isEmpty()) sendData = QStringLiteral("upload:") + editing_->profileId;
  rebuildSendTo(sendData);
  editingRemovedDestination_ = editing_->output == QLatin1String("upload") && sendTo_->currentIndex() == 0;
  hadEncryptIntent_ = editing_->encrypt;
  encryptCheck_->setChecked(editing_->encrypt);
  const int shareIdx = sharing_->findData(editing_->publicationMode.isEmpty() ? QStringLiteral("default") : editing_->publicationMode);
  if (shareIdx >= 0) sharing_->setCurrentIndex(shareIdx);
  setRecordedKey(editing_->shortcut);
 } else {
  rebuildSendTo({});
  setRecordedKey({});
 }
 updateDynamicRows();
 updateAcceptEnabled();
 Ui::frameDialog(this, Ui::DialogTone::Neutral, heading);
 if (auto* titleLabel = findChild<QLabel*>("dialogHeading")) {
  titleLabel->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
 }
 if (editingRemovedDestination_) sendTo_->setFocus(Qt::OtherFocusReason);
}

ExtraHotkeyDialog::~ExtraHotkeyDialog() { stopRecording(); }

void ExtraHotkeyDialog::closeEvent(QCloseEvent* event) {
 stopRecording();
 QDialog::closeEvent(event);
}

void ExtraHotkeyDialog::rebuildSendTo(const QString& keepValue) {
 const QSignalBlocker block(sendTo_);
 sendTo_->clear();
 sendTo_->addItem(putgd::strings::settings::extra_hotkeys::choose_place(), QString{});
 const auto profiles = document_["profiles"].toArray();
 for (const auto& entry : profiles) {
  const auto p = entry.toObject();
  const auto id = p["id"].toString();
  const auto label = p["label"].toString().trimmed().isEmpty() ? id : p["label"].toString().trimmed();
  sendTo_->addItem(label, QStringLiteral("upload:") + id);
 }
 if (!profiles.isEmpty()) sendTo_->insertSeparator(sendTo_->count());
 const QString action = capture_->currentData().toString();
 if (Settings::extraHotkeyClipboardActions().contains(action)) {
  sendTo_->addItem(putgd::strings::settings::extra_hotkeys::clipboard_only(), QStringLiteral("clipboard"));
 }
 sendTo_->addItem(putgd::strings::settings::extra_hotkeys::this_computer_only(), QStringLiteral("local"));
 const int idx = keepValue.isEmpty() ? 0 : sendTo_->findData(keepValue);
 sendTo_->setCurrentIndex(idx >= 0 ? idx : 0);
}

QJsonObject ExtraHotkeyDialog::selectedProfile() const {
 const auto data = sendTo_->currentData().toString();
 if (!data.startsWith(QLatin1String("upload:"))) return {};
 const auto id = data.mid(7);
 for (const auto& entry : document_["profiles"].toArray())
  if (entry.toObject()["id"].toString() == id) return entry.toObject();
 return {};
}

bool ExtraHotkeyDialog::destinationCanEncrypt(const QJsonObject& profile) const {
 if (profile.isEmpty()) return false;
 static const QStringList refusing{"proton-drive", "nextcloud", "google-drive", "dropbox", "uguu", "catbox", "litterbox", "imgur"};
 const auto provider = profile["provider"].toString();
 if (refusing.contains(provider)) return false;
 if (provider == QLatin1String("sftp") && profile["settings"].toObject()["publicUrlBase"].toString().trimmed().isEmpty()) return false;
 if (provider == QLatin1String("custom-http")) {
  const auto accepts = profile["settings"].toObject()["accepts"].toArray();
  if (accepts.size() == 1 && accepts.first().toString() == QLatin1String("image")) return false;
 }
 return true;
}

bool ExtraHotkeyDialog::destinationSupportsSharing(const QJsonObject& profile) const {
 if (profile.isEmpty()) return false;
 static const QStringList sharingProviders{"proton-drive", "google-drive", "dropbox"};
 return sharingProviders.contains(profile["provider"].toString());
}

void ExtraHotkeyDialog::updateDynamicRows() {
 const auto data = sendTo_->currentData().toString();
 const bool isClipboard = data == QLatin1String("clipboard");
 const bool isLocal = data == QLatin1String("local");
 const auto profile = selectedProfile();
 const bool isUpload = !profile.isEmpty();

 if (editingRemovedDestination_ && data.isEmpty()) {
  Ui::role(sendToHint_, "warning");
  sendToHint_->setText(putgd::strings::settings::extra_hotkeys::removed_edit_hint());
  sendToHint_->show();
 } else if (isClipboard) {
  Ui::role(sendToHint_, "muted");
  sendToHint_->setText(assignsBuiltInCopyImage()
                           ? putgd::strings::settings::extra_hotkeys::clipboard_copy_image_hint()
                           : putgd::strings::settings::extra_hotkeys::clipboard_hint());
  sendToHint_->show();
 } else if (isLocal) {
  Ui::role(sendToHint_, "muted");
  sendToHint_->setText(putgd::strings::settings::extra_hotkeys::local_hint());
  sendToHint_->show();
 } else {
  sendToHint_->hide();
 }

 const bool canEnc = isUpload && destinationCanEncrypt(profile);
 const bool alwaysEnc = canEnc && profile["encrypt"].toObject().value("mode").toString(QStringLiteral("off")) != QLatin1String("off");
 const bool keepLocal = document_["archive"].toObject()["keepUploads"].toBool(false);
 // Never silently drop an active Encrypt intent when switching to a destination that cannot encrypt.
 encryptIncompatible_ = isUpload && !canEnc && hadEncryptIntent_;
 const bool showEncryptRow = canEnc || encryptIncompatible_;
 encryptRowLabel_->setVisible(showEncryptRow);
 encryptRowField_->setVisible(showEncryptRow);
 if (canEnc) {
  encryptUnsupported_->hide();
  encryptCheck_->setVisible(!alwaysEnc);
  if (alwaysEnc) {
   const auto lbl = profile["label"].toString().trimmed().isEmpty() ? profile["id"].toString() : profile["label"].toString().trimmed();
   alwaysEncrypted_->setText(putgd::strings::settings::extra_hotkeys::always_encrypted(lbl));
   alwaysEncrypted_->show();
  } else {
   alwaysEncrypted_->hide();
  }
  const bool effEncrypt = alwaysEnc || encryptCheck_->isChecked();
  // Feature manager decision #2: tell the user honestly when Encrypt + Keep a local copy leaves an unencrypted local file.
  localUnencrypted_->setVisible(effEncrypt && keepLocal);
  const auto pid = profile["id"].toString();
  const bool needsTest = effEncrypt && encryptChecked_.contains(pid) && !encryptChecked_.value(pid);
  encryptNeedsTest_->setVisible(needsTest);
 } else if (encryptIncompatible_) {
  const auto lbl = profile["label"].toString().trimmed().isEmpty() ? profile["id"].toString() : profile["label"].toString().trimmed();
  encryptCheck_->setVisible(true);
  alwaysEncrypted_->hide();
  localUnencrypted_->hide();
  encryptNeedsTest_->hide();
  encryptUnsupported_->setText(putgd::strings::settings::extra_hotkeys::encrypt_unsupported_destination(lbl));
  encryptUnsupported_->show();
 } else {
  encryptUnsupported_->hide();
 }

 const bool hasSharing = isUpload && destinationSupportsSharing(profile);
 if (hasSharing) {
  const bool shareByDefault = profile["settings"].toObject()["shareByDefault"].toBool(true);
  sharing_->setItemText(0, shareByDefault
                               ? putgd::strings::settings::settings_window::destination_default_shared()
                               : putgd::strings::settings::settings_window::destination_default_private());
 }
 sharingRowLabel_->setVisible(hasSharing);
 sharingRowField_->setVisible(hasSharing);
 adjustSize();
}

void ExtraHotkeyDialog::startRecording() {
 if (recording_) return;
 recording_ = true;
 pendingChord_ = {};
 heldKeys_.clear();
 keyError_->hide();
 duplicateError_ = false;
 keyButton_->setText(putgd::strings::settings::shortcut_editor::press_keys());
 static_cast<DialogKeyButton*>(keyButton_)->setState(false, true, false);
 keyButton_->setFocus(Qt::OtherFocusReason);
 if (recordingControl_) {
  recordingControl_(true, [guard = QPointer<ExtraHotkeyDialog>(this)](Error err) {
   if (!guard || !guard->recording_ || !err) return;
   guard->stopRecording();
   guard->keyError_->setText(err.message);
   guard->keyError_->show();
   guard->adjustSize();
  });
 }
}

void ExtraHotkeyDialog::stopRecording() {
 if (!recording_) return;
 recording_ = false;
 heldKeys_.clear();
 pendingChord_ = {};
 if (recordingControl_) recordingControl_(false, [](Error) {});
 setRecordedKey(shortcut_);
}

QString ExtraHotkeyDialog::findDuplicateLabel(const QString& portable) const {
 if (portable.isEmpty()) return {};
 const auto target = QKeySequence::fromString(portable, QKeySequence::PortableText);
 if (target.isEmpty()) return {};
 const auto actions = document_["actions"].toObject();
 for (const auto& action : Settings::shortcutOrder()) {
  const auto saved = actions[action].toObject()["shortcut"].toString();
  if (!saved.isEmpty() && QKeySequence::fromString(saved, QKeySequence::PortableText) == target)
   return Settings::actionLabel(action);
 }
 for (const auto& entry : document_["hotkeys"].toArray()) {
  const auto hk = ExtraHotkey::fromJson(entry.toObject());
  if (editing_ && hk.id == editing_->id) continue;
  if (!hk.shortcut.isEmpty() && QKeySequence::fromString(hk.shortcut, QKeySequence::PortableText) == target)
   return putgd::strings::settings::extra_hotkeys::full_name(Settings::actionLabel(hk.action), extraTargetPhrase(hk, document_));
 }
 return {};
}

void ExtraHotkeyDialog::setRecordedKey(const QString& portable) {
 shortcut_ = portable;
 duplicateError_ = false;
 keyError_->hide();
 if (shortcut_.isEmpty()) {
  keyButton_->setText(putgd::strings::settings::extra_hotkeys::select_to_set());
  static_cast<DialogKeyButton*>(keyButton_)->setState(false, false, false);
  clearKey_->hide();
 } else {
  const auto display = commandtext::hotkeyText(shortcut_);
  keyButton_->setText(display.isEmpty() ? shortcut_ : display);
  clearKey_->show();
  if (const auto dup = findDuplicateLabel(shortcut_); !dup.isEmpty()) {
   duplicateError_ = true;
   keyError_->setText(putgd::strings::settings::extra_hotkeys::duplicate_conflict(dup, display.isEmpty() ? shortcut_ : display));
   keyError_->show();
   static_cast<DialogKeyButton*>(keyButton_)->setState(true, false, true);
  } else {
   static_cast<DialogKeyButton*>(keyButton_)->setState(true, false, false);
  }
 }
 updateAcceptEnabled();
 adjustSize();
}

void ExtraHotkeyDialog::updateAcceptEnabled() {
 const bool hasPlace = !sendTo_->currentData().toString().isEmpty();
 const bool hasValidKey = !shortcut_.isEmpty() && !duplicateError_ && !Settings::validateShortcut(shortcut_);
 acceptButton_->setEnabled(hasPlace && hasValidKey && !encryptIncompatible_);
}

bool ExtraHotkeyDialog::eventFilter(QObject* watched, QEvent* event) {
 if (watched == keyButton_) {
  if (event->type() == QEvent::KeyPress) {
   auto* ke = static_cast<QKeyEvent*>(event);
   const int key = ke->key();
   if (!recording_) {
    if (key == Qt::Key_Return || key == Qt::Key_Enter) {
     if (shortcut_.isEmpty()) startRecording();
     else if (acceptButton_->isEnabled()) acceptButton_->click();
     return true;
    }
    if (key == Qt::Key_Backspace || key == Qt::Key_Delete) {
     setRecordedKey({});
     return true;
    }
    return false;
   }
   if (ke->isAutoRepeat()) return true;
   if (key == Qt::Key_Escape) {
    stopRecording();
    return true;
   }
   if (isModifierKey(key)) return true;
   const auto mods = ke->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier | Qt::MetaModifier);
   const QKeySequence seq(QKeyCombination(mods, Qt::Key(key)));
   const QString portable = seq.toString(QKeySequence::PortableText);
   if (const auto err = Settings::validateShortcut(portable)) {
    keyError_->setText(err.message);
    keyError_->show();
    static_cast<DialogKeyButton*>(keyButton_)->setState(false, true, true);
    adjustSize();
    return true;
   }
   pendingChord_ = seq;
   heldKeys_.insert(key);
   const QString display = commandtext::hotkeyText(portable);
   keyButton_->setText(display.isEmpty() ? portable : display);
   static_cast<DialogKeyButton*>(keyButton_)->setState(true, true, false);
   return true;
  }
  if (event->type() == QEvent::KeyRelease && recording_) {
   auto* ke = static_cast<QKeyEvent*>(event);
   if (ke->isAutoRepeat()) return true;
   heldKeys_.remove(ke->key());
   if (!pendingChord_.isEmpty() && heldKeys_.isEmpty()) {
    const QString portable = pendingChord_.toString(QKeySequence::PortableText);
    recording_ = false;
    pendingChord_ = {};
    if (recordingControl_) recordingControl_(false, [](Error) {});
    setRecordedKey(portable);
    return true;
   }
   return true;
  }
  if (event->type() == QEvent::FocusOut && recording_) {
   stopRecording();
  }
 }
 return QDialog::eventFilter(watched, event);
}

bool ExtraHotkeyDialog::assignsBuiltInCopyImage() const {
 if (editing_) return false;
 if (capture_->currentData().toString() != QLatin1String("region")) return false;
 if (sendTo_->currentData().toString() != QLatin1String("clipboard")) return false;
 return document_["actions"].toObject()[Settings::imageCopyActionName()].toObject()["shortcut"].toString().isEmpty();
}

ExtraHotkey ExtraHotkeyDialog::result() const {
 ExtraHotkey hk;
 if (editing_) hk.id = editing_->id;
 hk.action = capture_->currentData().toString();
 const auto data = sendTo_->currentData().toString();
 if (data == QLatin1String("clipboard")) {
  hk.output = QStringLiteral("clipboard");
 } else if (data == QLatin1String("local")) {
  hk.output = QStringLiteral("local");
 } else if (data.startsWith(QLatin1String("upload:"))) {
  hk.output = QStringLiteral("upload");
  hk.profileId = data.mid(7);
  const auto profile = selectedProfile();
  if (destinationCanEncrypt(profile)) {
   const bool alwaysEnc = profile["encrypt"].toObject().value("mode").toString(QStringLiteral("off")) != QLatin1String("off");
   hk.encrypt = !alwaysEnc && encryptCheck_->isChecked();
  }
  if (destinationSupportsSharing(profile)) {
   hk.publicationMode = sharing_->currentData().toString();
  }
 }
 hk.shortcut = shortcut_;
 return hk;
}
}

#include "ShortcutEditor.h"
#include "core/StringsList.h"
#include "ShortcutKeyboard.h"
#include "Ui.h"
#include "core/CommandText.h"
#include "core/Settings.h"
#include <QAccessible>
#include <QAccessibleWidget>
#include <QApplication>
#include <QComboBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QResizeEvent>
#include <QStyleOptionButton>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <cmath>
#include <QAbstractItemView>
#include <QScrollArea>
#include "putgd/strings/core.h"
#include "putgd/strings/settings.h"
#include "putgd/strings/storage.h"

namespace putgd {
using Ui::Space;
using Ui::space;

namespace {
QString title(const QString& action) { return action.left(1).toUpper() + action.mid(1); }

// The width a layout gave this widget, or fallback before any layout placed it. A widget built
// on a hidden page keeps Qt's unplaced 100 px default until that page is first shown; measuring
// that as a real width stacked every hotkey row on the page's first view.
int placedWidth(const QWidget* widget, int fallback) {
 return widget->testAttribute(Qt::WA_Resized) && widget->width() > 0 ? widget->width() : fallback;
}


QStringList actualList(const QJsonValue& value) {
 QStringList out;
 if (value.isString()) {
  if (!value.toString().isEmpty()) out.append(value.toString());
 } else {
  for (const auto& item : value.toArray()) if (!item.toString().isEmpty()) out.append(item.toString());
 }
 return out;
}

QString boundedPlain(QString text, int maxLen = 48) {
 text = text.simplified();
 if (text.size() > maxLen) text = text.left(maxLen - 1) + QChar(0x2026);
 return text;
}

bool matchesRequested(const QJsonObject& entry, const QString& expected) {
 const QString reported = entry["requested"].toString();
 if (expected.isEmpty()) return reported.isEmpty();
 if (reported.isEmpty()) return false;
 const auto a = QKeySequence::fromString(reported, QKeySequence::PortableText);
 const auto b = QKeySequence::fromString(expected, QKeySequence::PortableText);
 return !a.isEmpty() ? a == b : reported == expected;
}

QString formatConflictOwner(const QJsonObject& entry, const QString& holder, QString* ownActionOut = nullptr) {
 const auto conflict = entry["conflict"].toObject();
 if (conflict.isEmpty()) return {};
 if (const auto act = conflict["action"].toString(); !act.isEmpty()) {
  if (ownActionOut) *ownActionOut = act;
  return Settings::actionLabel(act);
 }
 // Hyprland conflict object: {description, dispatcher, modmask, key}
 if (conflict.contains("description")) {
  const auto desc = boundedPlain(conflict["description"].toString());
  if (desc.startsWith(QLatin1String("put.gd: "))) {
   const auto label = desc.mid(8).trimmed();
   for (const auto& action : Settings::shortcutOrder()) {
    if (Settings::actionLabel(action).compare(label, Qt::CaseInsensitive) == 0) {
     if (ownActionOut) *ownActionOut = action;
     return Settings::actionLabel(action);
    }
   }
  }
  if (!desc.isEmpty()) return holder == QLatin1String("hyprland") ? putgd::strings::settings::shortcut_editor::hyprland_desc(desc) : desc;
 }
 // Budgie labwc bridge conflict object: {key, owner, command}
 if (conflict.contains("owner")) {
  const auto owner = conflict["owner"].toString().trimmed();
  if (owner == QLatin1String("rc.xml")) return putgd::strings::settings::shortcut_editor::your_labwc_config();
  if (owner.startsWith(QLatin1String("customputgd"))) {
   const auto act = owner.mid(11);
   if (const auto label = Settings::actionLabel(act); !label.isEmpty()) {
    if (ownActionOut) *ownActionOut = act;
    return label;
   }
  }
  if (!owner.isEmpty()) return putgd::strings::settings::shortcut_editor::budgies_owner_shortcut(boundedPlain(owner, 32));
 }
 return {};
}

// Accessible Grouping card: paints as Ui::Surface("surface") with preferenceCard=true and reports QAccessible::Grouping.
class HotkeyCard final : public Ui::Surface {
public:
 explicit HotkeyCard(const QString& sectionTitle, QWidget* parent = nullptr)
  : Ui::Surface("surface", {}, parent) {
  setProperty("preferenceCard", true);
  setAccessibleName(sectionTitle);
 }
};

class HotkeyCardAccessible final : public QAccessibleWidget {
public:
 explicit HotkeyCardAccessible(QWidget* w) : QAccessibleWidget(w, QAccessible::Grouping) {}
};

QAccessibleInterface* hotkeyCardAccessibleFactory(const QString& classname, QObject* object) {
 Q_UNUSED(classname);
 if (auto* card = dynamic_cast<HotkeyCard*>(object)) return new HotkeyCardAccessible(card);
 return nullptr;
}

void ensureAccessibleFactoryInstalled() {
 static const bool installed = [] {
  QAccessible::installFactory(hotkeyCardAccessibleFactory);
  return true;
 }();
 Q_UNUSED(installed);
}

// Painted hotkey keycap button: uses Ui::paintRoundedBox exclusively and respects dark/light Theme tokens.
class KeyButton final : public QPushButton {
public:
 enum class Visual {
  Set,
  Unset,
  Preparing,
  Recording,
  Pending,
  Unconfirmed,
  Danger,
  Warning,
  PortalUnassigned,
  PortalDeclined,
  LockedSet,
  LockedUnset,
 };

 explicit KeyButton(QWidget* parent = nullptr) : QPushButton(parent) {
  setFocusPolicy(Qt::StrongFocus);
  setCursor(Qt::PointingHandCursor);
  setMinimumHeight(Ui::scaled(Ui::Metric::control));
  setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
 }

 void setVisual(Visual visual, bool mono) {
  if (visual_ == visual && mono_ == mono) return;
  visual_ = visual;
  mono_ = mono;
  setCursor(visual_ == Visual::LockedSet || visual_ == Visual::LockedUnset ? Qt::ArrowCursor : Qt::PointingHandCursor);
  updateGeometry();
  update();
 }

 void setWrapping(bool wrapping) {
  if (wrapping_ == wrapping) return;
  wrapping_ = wrapping;
  setSizePolicy(wrapping_ ? QSizePolicy::Expanding : QSizePolicy::Fixed, QSizePolicy::Preferred);
  updateGeometry();
  update();
 }

 bool wrapping() const { return wrapping_; }

 QFont activeFont() const {
  if (mono_) {
   auto f = Ui::monoFont(Ui::Type::technical);
   if (visual_ != Visual::Pending && visual_ != Visual::Unconfirmed) f.setWeight(QFont::Medium);
   return f;
  }
  return Ui::font(Ui::Type::body);
 }

 int idealInlineWidth(const QString& label) const {
  const QFontMetricsF fm(activeFont());
  return int(std::ceil(fm.horizontalAdvance(label))) + 2 * space(Space::m) + 2;
 }

 bool hasHeightForWidth() const override { return wrapping_; }

 int heightForWidth(int w) const override {
  const int minH = Ui::scaled(Ui::Metric::control);
  if (!wrapping_) return minH;
  const int inner = qMax(40, w - 2 * space(Space::m));
  const QFontMetrics fm(activeFont());
  const QRect bounds = fm.boundingRect(QRect(0, 0, inner, 10000), Qt::AlignLeft | Qt::TextWordWrap, text());
  return qMax(minH, bounds.height() + 2 * space(Space::s));
 }

 QSize sizeHint() const override {
  const int minH = Ui::scaled(Ui::Metric::control);
  if (wrapping_) {
   const int w = placedWidth(this, Ui::scaled(220));
   return {w, heightForWidth(w)};
  }
  return {qMax(Ui::scaled(152), idealInlineWidth(text())), minH};
 }

 QSize minimumSizeHint() const override {
  return {wrapping_ ? Ui::scaled(120) : Ui::scaled(152), Ui::scaled(Ui::Metric::control)};
 }

protected:
 void paintEvent(QPaintEvent*) override {
  QPainter p(this);
  p.setRenderHint(QPainter::Antialiasing);
  const auto& c = Theme::current();
  const bool light = Theme::scheme() == Theme::Scheme::Light;
  const QColor filled = light ? c.surface : c.surfaceRaised;
  const QColor hoverFill = light ? c.selected : Ui::mix(c.surfaceRaised, c.selected, 0.65);
  const QColor unsetHover = light ? Ui::mix(Theme::preferenceCard(), c.surface, 0.7) : Ui::mix(c.surface, c.surfaceRaised, 0.55);

  QStyleOptionButton opt;
  initStyleOption(&opt);
  const bool enabled = isEnabled();
  const bool hover = enabled && (opt.state & QStyle::State_MouseOver);
  const bool down = enabled && (opt.state & QStyle::State_Sunken);
  const bool kbdFocus = hasFocus() && Ui::keyboardFocus(this);

  QColor fill;
  QColor stroke = c.controlOutline;
  QColor ink = c.text;
  qreal strokeWidth = 1.0;

  switch (visual_) {
  case Visual::Set:
   fill = down ? c.selected : hover ? hoverFill : filled;
   stroke = kbdFocus ? c.accent : c.controlOutline;
   strokeWidth = kbdFocus ? 2.0 : 1.0;
   ink = c.text;
   break;
  case Visual::Unset:
   fill = down ? c.selected : (hover || hasFocus()) ? unsetHover : QColor();
   stroke = kbdFocus ? c.accent : c.controlOutline;
   strokeWidth = kbdFocus ? 2.0 : 1.0;
   ink = c.textMuted;
   break;
  case Visual::Preparing:
  case Visual::Recording:
   fill = filled;
   stroke = c.accent;
   strokeWidth = 2.0;
   ink = mono_ ? c.text : c.textSecondary;
   break;
  case Visual::Pending:
   fill = down ? c.selected : hover ? unsetHover : QColor();
   stroke = kbdFocus ? c.accent : c.borderStrong;
   strokeWidth = kbdFocus ? 2.0 : 1.0;
   ink = c.textSecondary;
   break;
  case Visual::Unconfirmed:
   fill = down ? c.selected : hover ? hoverFill : filled;
   stroke = kbdFocus ? c.accent : c.danger;
   strokeWidth = kbdFocus ? 2.0 : 1.5;
   ink = c.textSecondary;
   break;
  case Visual::Danger:
   fill = down ? c.selected : hover ? hoverFill : filled;
   stroke = kbdFocus ? c.accent : c.danger;
   strokeWidth = kbdFocus ? 2.0 : 1.5;
   ink = c.text;
   break;
  case Visual::Warning:
   fill = down ? c.selected : hover ? hoverFill : filled;
   stroke = kbdFocus ? c.accent : c.warning;
   strokeWidth = kbdFocus ? 2.0 : 1.5;
   ink = c.text;
   break;
  case Visual::PortalUnassigned:
   fill = down ? c.selected : (hover || hasFocus()) ? unsetHover : QColor();
   stroke = kbdFocus ? c.accent : c.warning;
   strokeWidth = kbdFocus ? 2.0 : 1.5;
   ink = c.textMuted;
   break;
  case Visual::PortalDeclined:
   fill = down ? c.selected : (hover || hasFocus()) ? unsetHover : QColor();
   stroke = kbdFocus ? c.accent : c.controlOutline;
   strokeWidth = kbdFocus ? 2.0 : 1.0;
   ink = c.textMuted;
   break;
  case Visual::LockedSet:
   fill = filled;
   stroke = c.borderStrong;
   strokeWidth = 1.0;
   ink = c.textMuted;
   break;
  case Visual::LockedUnset:
   fill = QColor();
   stroke = c.borderStrong;
   strokeWidth = 1.0;
   ink = c.textMuted;
   break;
  }

  const QRectF box = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
  Ui::paintRoundedBox(&p, box, fill, stroke, Ui::Metric::radius, strokeWidth);

  const QFont f = activeFont();
  const QRectF inner = QRectF(rect()).adjusted(space(Space::m), space(Space::xs), -space(Space::m), -space(Space::xs));
  if (wrapping_) {
   p.save();
   p.setFont(f);
   p.setPen(ink);
   p.drawText(inner, Qt::AlignLeft | Qt::AlignVCenter | Qt::TextWordWrap, text());
   p.restore();
  } else {
   Ui::paintText(p, inner, text(), ink, f, Qt::AlignCenter, Qt::ElideRight);
  }
 }

private:
 Visual visual_ = Visual::Unset;
 bool mono_ = false;
 bool wrapping_ = false;
};

// Row wrapper that propagates height-for-width inside QFormLayout (matches SettingsWindow's FormRow).
class HotkeyRow final : public QWidget {
public:
 explicit HotkeyRow(QWidget* parent = nullptr) : QWidget(parent) {}

 // Called when a layout gives the row a new width, before its height is measured for it, so the
 // row chooses side by side or stacked for the width it is about to paint at.
 std::function<void()> widthChanged;

 bool hasHeightForWidth() const override { return layout() != nullptr; }

 int heightForWidth(int w) const override {
  const int floor = Ui::scaled(Ui::Metric::control) + 2 * space(Space::s);
  if (!layout()) return floor;
  return std::max({floor, layout()->totalMinimumSize().height(), layout()->totalHeightForWidth(w)});
 }

 void syncMinimumHeight() {
  if (!layout()) return;
  const int h = heightForWidth(placedWidth(this, sizeHint().width()));
  if (minimumHeight() != h) setMinimumHeight(h);
 }

protected:
 bool event(QEvent* e) override {
  const bool handled = QWidget::event(e);
  if (e->type() == QEvent::Resize && widthChanged && static_cast<QResizeEvent*>(e)->oldSize().width() != width()) widthChanged();
  if (layout() && (e->type() == QEvent::Resize || e->type() == QEvent::LayoutRequest || e->type() == QEvent::Show)) syncMinimumHeight();
  return handled;
 }
};

// Binding note with optional alert glyph and responsive inline/wrapped action button.
class BindingNoteWidget final : public QWidget {
public:
 explicit BindingNoteWidget(QWidget* parent = nullptr) : QWidget(parent) {
  setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
  grid_ = new QGridLayout(this);
  grid_->setContentsMargins(0, 0, 0, 0);
  grid_->setHorizontalSpacing(space(Space::xs));
  grid_->setVerticalSpacing(space(Space::xs));

  glyph_ = new QLabel(this);
  glyph_->setFixedSize(Ui::scaled(14), Ui::scaled(14));
  glyph_->hide();

  text_ = new QLabel(this);
  text_->setWordWrap(true);
  text_->setTextFormat(Qt::PlainText);
  text_->setAlignment(Qt::AlignLeft | Qt::AlignTop);
  text_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
  text_->setFont(Ui::font(Ui::Type::technical));

  restore_ = new QPushButton(this);
  Ui::role(restore_, "textAction");
  restore_->setProperty("uiFlush", true);
  restore_->setProperty("uiDensity", "compact");
  restore_->setProperty("uiInline", true);
  restore_->setFocusPolicy(Qt::StrongFocus);
  restore_->hide();

  grid_->addWidget(glyph_, 0, 0, Qt::AlignLeft | Qt::AlignTop);
  grid_->addWidget(text_, 0, 1, 1, 3);
  grid_->setColumnStretch(0, 0);
  grid_->setColumnStretch(1, 1);
  grid_->setColumnStretch(2, 0);
  grid_->setColumnStretch(3, 0);
 }

 QPushButton* restoreButton() const { return restore_; }
 QLabel* textLabel() const { return text_; }
 QString tone() const { return tone_; }

 void setContent(const QString& text, const QString& tone, const QString& restoreLabel) {
  tone_ = tone;
  text_->setText(text);
  const bool hasRestore = !restoreLabel.isEmpty();
  restore_->setText(QString(restoreLabel).replace('&', QLatin1String("&&")));
  restore_->setAccessibleName(restoreLabel);
  restore_->setVisible(hasRestore);
  const bool showGlyph = (tone == QLatin1String("danger") || tone == QLatin1String("warning")) && !text.isEmpty();
  glyph_->setVisible(showGlyph);
  applyColors();
  placeRestore(placedWidth(this, 0));
  setVisible(!text.isEmpty());
  syncMinimumHeight();
  updateGeometry();
 }

 void applyColors() {
  const auto& c = Theme::current();
  const QColor ink = tone_ == QLatin1String("danger") ? c.danger
                   : tone_ == QLatin1String("warning") ? c.warning
                   : tone_ == QLatin1String("muted") ? c.textMuted
                   : c.textSecondary;
  text_->setFont(Ui::font(Ui::Type::technical));
  QPalette pal = text_->palette();
  pal.setColor(QPalette::WindowText, ink);
  text_->setPalette(pal);
  const int glyphPx = Ui::scaled(14);
  glyph_->setFixedSize(glyphPx, glyphPx);
  const int lineH = QFontMetrics(text_->font()).height();
  glyph_->setContentsMargins(0, qMax(0, (lineH - glyphPx) / 2), 0, 0);
  glyph_->setFixedHeight(qMax(glyphPx, lineH));
  restore_->setFixedHeight(lineH + Ui::scaled(4));
  if (tone_ == QLatin1String("danger") || tone_ == QLatin1String("warning"))
   glyph_->setPixmap(Ui::icon("alert", ink).pixmap(QSize(glyphPx, glyphPx), devicePixelRatioF()));
 }

 bool hasHeightForWidth() const override { return true; }

 int heightForWidth(int w) const override {
  if (text_->text().isEmpty()) return 0;
  const int available = qMax(80, w);
  const int glyphW = glyph_->isHidden() ? 0 : glyph_->width() + space(Space::xs);
  const int textLineW = int(std::ceil(QFontMetricsF(text_->font()).horizontalAdvance(text_->text()))) + 4;
  const int textLineH = QFontMetrics(text_->font()).height();
  const bool hasRestore = !restore_->isHidden();
  const int restoreW = hasRestore ? restore_->sizeHint().width() + space(Space::s) : 0;
  const int restoreH = hasRestore ? restore_->minimumHeight() : 0;
  if (hasRestore && glyphW + textLineW + restoreW <= available) {
   return std::max({textLineH, restoreH, glyph_->isHidden() ? 0 : glyph_->height()});
  }
  const int inner = qMax(60, available - glyphW);
  const QRect bounds = QFontMetrics(text_->font()).boundingRect(QRect(0, 0, inner, 10000), Qt::AlignLeft | Qt::TextWordWrap, text_->text());
  const int firstH = std::max(bounds.height(), glyph_->isHidden() ? 0 : glyph_->height());
  return hasRestore ? firstH + space(Space::xs) + restoreH : firstH;
 }

 QSize sizeHint() const override {
  const int w = placedWidth(this, 400);
  return {w, heightForWidth(w)};
 }

 QSize minimumSizeHint() const override {
  const int lineH = QFontMetrics(text_->font()).height();
  return {Ui::scaled(80), qMax(lineH, glyph_->isHidden() ? 0 : glyph_->height())};
 }

protected:
 void resizeEvent(QResizeEvent* e) override {
  QWidget::resizeEvent(e);
  placeRestore(width());
  syncMinimumHeight();
 }

 bool event(QEvent* e) override {
  const bool handled = QWidget::event(e);
  if (e->type() == QEvent::LayoutRequest || e->type() == QEvent::Show) {
   placeRestore(placedWidth(this, 0));
   syncMinimumHeight();
  }
  return handled;
 }

private:
 enum class LayoutMode { TextOnly, InlineAction, StackedAction };

 void syncMinimumHeight() {
  if (isHidden() || text_->text().isEmpty()) {
   if (minimumHeight() != 0) setMinimumHeight(0);
   return;
  }
  const int w = placedWidth(this, 400);
  const int h = heightForWidth(w);
  if (minimumHeight() != h) setMinimumHeight(h);
 }

 void placeRestore(int w) {
  const bool hasRestore = !restore_->isHidden();
  LayoutMode next = LayoutMode::TextOnly;
  if (hasRestore) {
   const int available = w > 0 ? w : 400;
   const int glyphW = glyph_->isHidden() ? 0 : glyph_->width() + space(Space::xs);
   const int textW = int(std::ceil(QFontMetricsF(text_->font()).horizontalAdvance(text_->text()))) + 4;
   const int restoreW = restore_->sizeHint().width() + space(Space::s);
   next = (glyphW + textW + restoreW <= available) ? LayoutMode::InlineAction : LayoutMode::StackedAction;
  }
  if (next == mode_) return;
  mode_ = next;
  grid_->removeWidget(text_);
  grid_->removeWidget(restore_);
  text_->setAlignment(Qt::AlignLeft | (mode_ == LayoutMode::InlineAction ? Qt::AlignVCenter : Qt::AlignTop));
  if (mode_ == LayoutMode::TextOnly) {
   text_->setWordWrap(true);
   text_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
   grid_->addWidget(text_, 0, 1, 1, 3);
   grid_->setColumnStretch(1, 1);
   grid_->setColumnStretch(2, 0);
   grid_->setColumnStretch(3, 0);
   grid_->setHorizontalSpacing(space(Space::xs));
  } else if (mode_ == LayoutMode::InlineAction) {
   text_->setWordWrap(false);
   text_->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
   grid_->addWidget(text_, 0, 1, Qt::AlignLeft); // as high as the line, like the link, so both share a baseline
   grid_->addWidget(restore_, 0, 2, Qt::AlignLeft | Qt::AlignVCenter);
   grid_->setColumnStretch(1, 0);
   grid_->setColumnStretch(2, 0);
   grid_->setColumnStretch(3, 1);
   grid_->setHorizontalSpacing(space(Space::s));
  } else {
   text_->setWordWrap(true);
   text_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
   grid_->addWidget(text_, 0, 1, 1, 3);
   grid_->addWidget(restore_, 1, 1, 1, 3, Qt::AlignLeft | Qt::AlignTop);
   grid_->setColumnStretch(1, 1);
   grid_->setColumnStretch(2, 0);
   grid_->setColumnStretch(3, 0);
   grid_->setHorizontalSpacing(space(Space::xs));
  }
  updateGeometry();
 }

 QGridLayout* grid_ = nullptr;
 QLabel* glyph_ = nullptr;
 QLabel* text_ = nullptr;
 QPushButton* restore_ = nullptr;
 QString tone_;
 LayoutMode mode_ = LayoutMode::TextOnly;
};
} // namespace

static int rowOf(const QFormLayout* form, QWidget* widget) {
 int row = -1;
 QFormLayout::ItemRole role = QFormLayout::SpanningRole;
 form->getWidgetPosition(widget, &row, &role);
 return row;
}

struct ShortcutEditor::Row {
 QString action;
 QString label;
 QString group;
 QWidget* wrapper = nullptr;
 QBoxLayout* line = nullptr;
 QLabel* caption = nullptr;
 QWidget* controlGroup = nullptr;
 KeyButton* keyButton = nullptr;
 QWidget* clearSlot = nullptr;
 QPushButton* clearButton = nullptr;
 BindingNoteWidget* bindingNote = nullptr;
 QLabel* commandNote = nullptr;
 QLineEdit* bridge = nullptr;
 quint64 editGeneration = 0;
 bool longTrigger = false;
 BindingNoteWidget* outputNote = nullptr;
 // Extra hotkeys only.
 QComboBox* output = nullptr;
 Settings::ExtraHotkey extra; // its shortcut lives in the bridge
 bool unfinished = false;
 std::optional<Settings::ExtraHotkey> outputBefore; // what this key did before its output was changed here
};

ShortcutEditor::ShortcutEditor(QWidget* parent) : QWidget(parent) {
 ensureAccessibleFactoryInstalled();
 Ui::apply(*qApp);

 auto* layout = new QVBoxLayout(this);
 layout->setContentsMargins(0, 0, 0, 0);
 layout->setSpacing(space(Space::m));

 // Whole-page unavailable banner (replaces holder line and status slot when shortcuts cannot register).
 unavailableBanner_ = new Ui::Banner(Ui::Banner::Tone::Warning, {}, this);
 unavailableBanner_->setObjectName("shortcutUnavailableBanner");
 unavailableBanner_->actionButton()->setObjectName("refreshShortcutBanner");
 connect(unavailableBanner_->actionButton(), &QPushButton::clicked, this, [this] { triggerCheck(); });
 unavailableBanner_->hide();
 layout->addWidget(unavailableBanner_);

 // Top chrome: holder line + conditional status slot.
 holder_ = new QLabel(this);
 holder_->setObjectName("shortcutHolder");
 holder_->setWordWrap(true);
 holder_->setTextFormat(Qt::PlainText);
 Ui::role(holder_, "secondary");
 layout->addWidget(holder_);

 auto* statusNote = new BindingNoteWidget(this);
 statusSlot_ = statusNote;
 statusSlot_->setObjectName("shortcutStatusSlot");
 statusText_ = statusNote->textLabel();
 statusText_->setObjectName("shortcutStatus");
 statusAction_ = statusNote->restoreButton();
 statusAction_->setText(putgd::strings::settings::shortcut_editor::check_again());
 statusAction_->setObjectName("refreshShortcutSupport");
 connect(statusAction_, &QPushButton::clicked, this, [this] {
  if (checking_) return;
  triggerCheck();
 });
 statusSlot_->hide();
 layout->addWidget(statusSlot_);

 // Dedicated always-visible 1x1 live announcer so healthy-edit alerts reach Orca even when statusSlot_ is hidden.
 announcer_ = new QLabel(this);
 announcer_->setObjectName("shortcutLiveAnnouncer");
 announcer_->setFixedSize(1, 1);
 announcer_->move(0, 0);
 announcer_->setAttribute(Qt::WA_TransparentForMouseEvents);
 announcer_->setFocusPolicy(Qt::NoFocus);

 // Four named sections in Ui::CardColumns (Option A): Screen capture (left), Copy to clipboard + Upload + Albums (right).
 groups_ = new QWidget(this);
 groups_->setObjectName("shortcutGroups");
 auto* flow = new Ui::CardColumns(groups_);
 flow->setRule(Ui::keyRows);
 flow->setSpacing(space(Space::xl));
 layout->addWidget(groups_);

 int cardIndex = 0;
 for (const auto& group : Settings::hotkeyGroups()) {
  auto* section = new QWidget(groups_);
  section->setProperty("preferenceSection", true);
  section->setObjectName(QStringLiteral("shortcutSection%1").arg(cardIndex));
  auto* sectionBox = new QVBoxLayout(section);
  sectionBox->setContentsMargins(0, 0, 0, 0);
  sectionBox->setSpacing(space(Space::s));

  auto* heading = Ui::label(group.title, "sectionTitle", section);
  heading->setObjectName(QStringLiteral("shortcutSectionTitle%1").arg(cardIndex));
  sectionBox->addWidget(heading);

  auto* card = new HotkeyCard(group.title, section);
  card->setObjectName(cardIndex == 0 ? QStringLiteral("shortcutPreferenceCard") : QStringLiteral("shortcutPreferenceCard%1").arg(cardIndex + 1));
  auto* cardBox = new QVBoxLayout(card);
  cardBox->setContentsMargins(0, 0, 0, 0);
  cardBox->setSpacing(0);
  auto* form = new QFormLayout;
  Ui::styleForm(form);
  form->setHorizontalSpacing(0);
  form->setVerticalSpacing(0);
  cardBox->addLayout(form);
  sectionBox->addWidget(card);
  flow->addWidget(section);
  ++cardIndex;

  for (const auto& action : group.actions) form->addRow(makeRow(action, group.title, card, form)->wrapper);
  // Extra hotkeys are made where captures have theirs.
  if (!captureForm_ && group.actions.contains(QLatin1String("region"))) {
   captureForm_ = form;
   captureCard_ = card;
   addRow_ = new QToolButton(card);
   addRow_->setObjectName("addExtraHotkey");
   addRow_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
   addRow_->setIcon(Ui::icon("add"));
   Ui::role(addRow_, "quiet");
   addRow_->setProperty("uiFlush", true);
   addRow_->setProperty("preferenceAddRow", true);
   addRow_->setProperty("alignLeft", true);
   addRow_->setProperty("noChevron", true);
   addRow_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
   addMenu_ = new QMenu(addRow_);
   // Above its row, which stays readable: on Wayland the menu can't tell how much room is below.
   connect(addRow_, &QToolButton::clicked, this, [this] { addMenu_->popup(addRow_->mapToGlobal(QPoint(0, -addMenu_->sizeHint().height()))); });
   connect(addMenu_, &QMenu::aboutToShow, this, [this] { if (!recordingAction_.isEmpty()) cancelRecording(); });
   form->addRow(addRow_);
  }
 }
 fillAddRow();

 prepareTimer_.setSingleShot(true);
 prepareTimer_.setInterval(150);
 connect(&prepareTimer_, &QTimer::timeout, this, [this] {
  if (!recordingAction_.isEmpty() && !recordingReady_) {
   recordingPreparingShown_ = true;
   refreshAll();
  }
 });

 pendingTick_.setInterval(500);
 connect(&pendingTick_, &QTimer::timeout, this, [this] { refreshAll(); });

 connect(&Theme::Notifier::instance(), &Theme::Notifier::changed, this, [this] { updateThemeColors(); });

 qApp->installEventFilter(this);
 refreshAll();
}

ShortcutEditor::Row* ShortcutEditor::makeRow(const QString& action, const QString& group, QWidget* card, QFormLayout* form) {
 Q_UNUSED(form);
 const bool extra = Settings::isExtraHotkey(action);
 const QString labelText = Settings::actionLabel(action);
 auto* r = new Row;
 r->action = action;
 r->label = labelText;
 r->group = group;

 auto* rowWidget = new HotkeyRow(card);
 // Rows keep their layout while a chord is being entered (§11); finishRecording's refresh applies it.
 rowWidget->widthChanged = [this, action] {
  if (auto* row = rows_.value(action); row && recordingAction_.isEmpty()) applyStacking(row);
 };
 r->wrapper = rowWidget;
 r->wrapper->setProperty("preferenceRow", true);
 r->wrapper->setObjectName("shortcutRow" + title(action));
 auto* rowBox = new QVBoxLayout(r->wrapper);
 rowBox->setContentsMargins(space(Space::l) + (extra ? space(Space::l) : 0), space(Space::s), space(Space::l), space(Space::s));
 rowBox->setSpacing(space(Space::xs));
 if (extra) r->wrapper->setProperty("separatorInset", 2 * space(Space::l));

 r->line = new QBoxLayout(QBoxLayout::LeftToRight);
 r->line->setContentsMargins(0, 0, 0, 0);
 r->line->setSpacing(space(Space::m));
 rowBox->addLayout(r->line);

 if (extra) {
  r->output = Ui::choiceBox(r->wrapper);
  r->output->setObjectName("output" + title(action));
  r->output->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
  r->output->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
  r->output->setMinimumContentsLength(12);
  r->output->setPlaceholderText(putgd::strings::settings::shortcut_editor::choose_an_output());
  connect(r->output, &QComboBox::activated, this, [this, action] { chooseExtra(action); });
 } else {
  r->caption = Ui::label(labelText, "body", r->wrapper);
  r->caption->setObjectName("shortcutCaption" + title(action));
  r->caption->setWordWrap(true);
  r->caption->setTextFormat(Qt::PlainText);
  r->caption->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
  r->caption->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
  r->wrapper->setProperty("preferenceLabel", QVariant::fromValue(static_cast<QObject*>(r->caption)));
 }

 r->controlGroup = new QWidget(r->wrapper);
 auto* ctrlLayout = new QHBoxLayout(r->controlGroup);
 ctrlLayout->setContentsMargins(0, 0, 0, 0);
 ctrlLayout->setSpacing(space(Space::xs));

 r->keyButton = new KeyButton(r->controlGroup);
 r->keyButton->setObjectName("record" + title(action) + "Shortcut");
 r->keyButton->installEventFilter(this);

 r->clearSlot = new QWidget(r->controlGroup);
 r->clearSlot->setFixedWidth(Ui::scaled(32));
 auto* clearSlotLayout = new QHBoxLayout(r->clearSlot);
 clearSlotLayout->setContentsMargins(0, 0, 0, 0);
 clearSlotLayout->setSpacing(0);
 r->clearButton = new QPushButton(extra ? Ui::icon("remove") : Ui::chromeIcon("close"), {}, r->clearSlot);
 r->clearButton->setIconSize(QSize(Ui::scaled(extra ? 16 : 12), Ui::scaled(extra ? 16 : 12)));
 r->clearButton->setObjectName("clear" + title(action) + "Shortcut");
 r->clearButton->setAccessibleName(putgd::strings::settings::shortcut_editor::clear_action_hotkey(labelText));
 r->clearButton->setToolTip(putgd::strings::settings::shortcut_editor::clear_hotkey_tip());
 // Delete on the keycap clears a key; removing a whole line has no other way with the keyboard.
 r->clearButton->setFocusPolicy(extra ? Qt::StrongFocus : Qt::NoFocus);
 Ui::role(r->clearButton, "quiet");
 r->clearButton->setFixedSize(Ui::scaled(28), Ui::scaled(28));
 r->clearButton->hide();
 clearSlotLayout->addWidget(r->clearButton, 0, Qt::AlignCenter);

 ctrlLayout->addWidget(r->keyButton, 0, Qt::AlignVCenter);
 ctrlLayout->addWidget(r->clearSlot, 0, Qt::AlignVCenter);

 r->line->addWidget(extra ? static_cast<QWidget*>(r->output) : r->caption, 1);
 r->line->addWidget(r->controlGroup, 0, Qt::AlignVCenter);

 // Where this hotkey's capture goes, when a capture has several: a word about the output, over the key's own note.
 r->outputNote = new BindingNoteWidget(r->wrapper);
 r->outputNote->setObjectName("output" + title(action) + "Note");
 r->outputNote->restoreButton()->setObjectName("output" + title(action) + "NoteAction");
 r->outputNote->hide();
 rowBox->addWidget(r->outputNote);
 connect(r->outputNote->restoreButton(), &QPushButton::clicked, this, [this, action, extra] {
  if (!recordingAction_.isEmpty()) cancelRecording();
  auto* row = rows_.value(action);
  if (!extra) { if (openOutput_) openOutput_(action); return; }
  if (row && !row->outputBefore && needsCheck(row->extra)) { if (openCheck_) openCheck_(row->extra.profileId); return; }
  if (!row || !row->outputBefore) return;
  row->extra = *row->outputBefore;
  row->outputBefore.reset();
  fillOutputs(row);
  row->output->setFocus(Qt::OtherFocusReason);
  extrasEdited();
 });

 r->bindingNote = new BindingNoteWidget(r->wrapper);
 r->bindingNote->setObjectName("shortcut" + title(action) + "Status");
 r->bindingNote->restoreButton()->setObjectName("restore" + title(action) + "Shortcut");
 r->bindingNote->hide();
 rowBox->addWidget(r->bindingNote);

 r->commandNote = new QLabel(r->wrapper);
 r->commandNote->setObjectName("shortcut" + title(action) + "CommandNote");
 r->commandNote->setWordWrap(true);
 r->commandNote->setTextFormat(Qt::PlainText);
 r->commandNote->setFont(Ui::font(Ui::Type::technical));
 r->commandNote->hide();
 rowBox->addWidget(r->commandNote);

 // Internal hidden autosave bridge for SettingsWindow's bind(edit, "/actions/<action>/shortcut").
 r->bridge = new QLineEdit(r->wrapper);
 r->bridge->setObjectName("shortcut" + title(action));
 r->bridge->setFocusPolicy(Qt::NoFocus);
 r->bridge->setReadOnly(true);
 r->bridge->hide();
 editors_.insert(action, r->bridge);

 connect(r->keyButton, &QPushButton::clicked, this, [this, action] {
  if (wholePageUnavailable()) return;
  const auto p = computeRow(action);
  if (p.state == QLatin1String("unassigned") && holderKey() == QLatin1String("portal")) {
   triggerCheck();
   return;
  }
  if (recordingAction_ == action) cancelRecording();
  else startRecording(action);
 });
 connect(r->clearButton, &QPushButton::clicked, this, [this, action, extra] {
  if (extra) { removeExtra(action); return; }
  if (wholePageUnavailable()) return;
  if (!recordingAction_.isEmpty()) cancelRecording();
  clearRow(action, true);
 });
 connect(r->bindingNote->restoreButton(), &QPushButton::clicked, this, [this, action] {
  if (wholePageUnavailable()) return;
  triggerRestore(action);
 });
 connect(r->bridge, &QLineEdit::textChanged, this, [this, action, extra] {
  if (auto* row = rows_.value(action); extra && row) { row->outputBefore.reset(); extrasEdited(); }
  if (recordingAction_.isEmpty()) refreshAll();
 });
 rows_.insert(action, r);
 return r;
}

// Extra hotkeys (#2514).
bool ShortcutEditor::destinationKnown(const QString& profileId) const {
 for (const auto& value : document_.value("profiles").toArray()) if (value.toObject()["id"] == profileId) return true;
 return false;
}

// Whether what this line uploads is encrypted: chosen on the line, or the destination always does.
bool ShortcutEditor::encrypts(const Settings::ExtraHotkey& extra) const {
 if (extra.output != QLatin1String("upload")) return false;
 if (extra.encrypt) return true;
 for (const auto& value : document_.value("profiles").toArray()) {
  const auto profile = value.toObject();
  if (profile["id"] == extra.profileId) return profile["encrypt"].toObject()["mode"].toString("off") != QLatin1String("off") && commandtext::givesLinks(profile);
 }
 return false;
}

QString ShortcutEditor::freeExtraId() const {
 for (const auto& id : Settings::extraHotkeyIds())
  if (!extras_.contains(id) && !(removed_ && removed_->id == id)) return id;
 // Only the line Undo would bring back holds the last one.
 return extras_.size() < Settings::maximumExtraHotkeys && removed_ ? removed_->id : QString{};
}

QJsonArray ShortcutEditor::extraHotkeys() const {
 QJsonArray out;
 for (const auto& id : extras_) {
  const auto* r = rows_.value(id);
  if (!r || r->unfinished) continue;
  auto entry = r->extra;
  entry.shortcut = r->bridge->text();
  out.append(entry.toJson());
 }
 return out;
}

// What the rest of put.gd calls these lines, lines being made included: a taken key names its owner.
void ShortcutEditor::noteNames() {
 auto doc = document_;
 QJsonArray all;
 for (const auto& id : extras_) if (const auto* r = rows_.value(id); r && !r->extra.output.isEmpty()) all.append(r->extra.toJson());
 doc["extraHotkeys"] = all;
 Settings::noteExtraHotkeys(doc);
}

void ShortcutEditor::setDocument(const QJsonObject& document) {
 if (document_ == document) return;
 document_ = document;
 noteNames();
 for (const auto& id : extras_) if (auto* r = rows_.value(id)) {
  // Removing a destination leaves the output's words in the document; the line shows and keeps them.
  if (const auto saved = Settings::extraHotkey(document, id); saved.output == r->extra.output && saved.profileId == r->extra.profileId) r->extra.removed = saved.removed;
  fillOutputs(r);
 }
 fillAddRow();
 refreshAll();
}

void ShortcutEditor::fillAddRow() {
 if (!addRow_) return;
 const bool full = extras_.size() >= Settings::maximumExtraHotkeys;
 addRow_->setText(full ? putgd::strings::settings::shortcut_editor::extra_hotkeys_limit(Settings::maximumExtraHotkeys) : putgd::strings::settings::shortcut_editor::add_another_hotkey());
 addRow_->setEnabled(!full && !wholePageUnavailable());
 if (!addMenu_->isEmpty()) return;
 for (const auto& action : Settings::extraHotkeyActions())
  connect(addMenu_->addAction(Settings::actionLabel(action).replace('&', QLatin1String("&&"))), &QAction::triggered, this, [this, action] { addExtra(action); });
}

// One entry per result, in the order Destinations has them, then the two without an upload.
void ShortcutEditor::fillOutputs(Row* r) {
 const QSignalBlocker quiet(r->output);
 r->output->clear();
 const auto add = [&](const QString& output, const QString& profileId, bool encrypt) {
  r->output->addItem(commandtext::extraOutputName(document_, output, profileId, encrypt), QStringList{output, profileId, encrypt ? QStringLiteral("1") : QString{}});
 };
 const auto encryptable = capabilities_.value("encryptable").toObject();
 const auto& base = r->extra.action;
 const bool asksEncrypted = base != QLatin1String("scroll") && base != Settings::recordingActionName();
 for (const auto& value : document_.value("profiles").toArray()) {
  const auto profile = value.toObject();
  const auto id = profile["id"].toString();
  add(QStringLiteral("upload"), id, false);
  const bool always = profile["encrypt"].toObject()["mode"].toString("off") != QLatin1String("off");
  if (asksEncrypted && !always && encryptable.contains(id)) add(QStringLiteral("upload"), id, true);
 }
 if (QStringList{"region", "window", "monitor", "desktop"}.contains(base)) add(QStringLiteral("copy"), {}, false);
 if (document_.value("archive").toObject()["keepUploads"].toBool() || r->extra.output == QLatin1String("local")) add(QStringLiteral("local"), {}, false);
 const auto current = [&](bool encrypt) { return r->output->findData(QStringList{r->extra.output, r->extra.profileId, encrypt ? QStringLiteral("1") : QString{}}); };
 int at = r->extra.output.isEmpty() ? -1 : current(r->extra.encrypt);
 if (at < 0 && r->extra.encrypt && destinationKnown(r->extra.profileId)) {
  // The destination always encrypts now, or can't tell: the line still says what it was made for.
  const bool always = encrypts({{}, {}, QStringLiteral("upload"), r->extra.profileId, {}, false});
  if (!always) add(QStringLiteral("upload"), r->extra.profileId, true);
  at = current(!always);
 }
 r->output->setPlaceholderText(at < 0 && !r->extra.output.isEmpty() ? commandtext::extraOutputName(document_, r->extra) : putgd::strings::settings::shortcut_editor::choose_an_output());
 r->output->setCurrentIndex(at);
}

void ShortcutEditor::extrasEdited() {
 extrasTouched_ = true;
 extrasDue_ = false;
 noteNames();
 fillAddRow();
 refreshAll();
 if (extrasChanged_) extrasChanged_();
}

void ShortcutEditor::extrasSaved(const QJsonArray& extras) {
 if (extrasDue_) return;
 setExtraHotkeys(extras);
 extrasTouched_ = false;
}

void ShortcutEditor::setExtraHotkeys(const QJsonArray& extras) {
 if (extras == extraHotkeys()) return;
 QJsonObject doc{{"extraHotkeys", extras}};
 const auto wanted = Settings::extraHotkeys(doc);
 QStringList ids;
 for (const auto& extra : wanted) ids << extra.id;
 for (const auto& id : QStringList(extras_))
  if (!ids.contains(id) && !rows_[id]->unfinished) removeExtra(id, false);
 if (removed_ && ids.contains(removed_->id) && !extras_.contains(removed_->id)) dropUndo(); // it came back another way
 QHash<QString, QWidget*> before; // the line each capture's next one goes under
 for (const auto& extra : wanted) {
  auto* r = rows_.value(extra.id);
  if (r && r->extra.action != extra.action) { removeExtra(extra.id, false); r = nullptr; }
  if (!r) {
   r = makeRow(extra.id, rows_[extra.action]->group, captureCard_, captureForm_);
   r->extra = extra;
   const int at = rowOf(captureForm_, before.value(extra.action, rows_[extra.action]->wrapper));
   captureForm_->insertRow(at + 1, r->wrapper);
   extras_ << extra.id;
  }
  const QSignalBlocker quiet(r->bridge);
  // Changed elsewhere, back to what the key did: the line has nothing to undo.
  if (const auto& was = r->outputBefore; was && was->output == extra.output && was->profileId == extra.profileId && was->encrypt == extra.encrypt) r->outputBefore.reset();
  r->extra = extra;
  r->unfinished = false;
  r->bridge->setText(extra.shortcut);
  before[extra.action] = r->wrapper;
  fillOutputs(r);
 }
 for (const auto& id : std::as_const(extras_)) if (!ids.contains(id)) ids << id; // a line being made
 extras_ = ids;
 noteNames();
 fillAddRow();
 refreshAll();
}

// A new line opens its list right away; nothing is saved before an output was chosen.
void ShortcutEditor::addExtra(const QString& base) {
 const auto id = freeExtraId();
 if (id.isEmpty() || !rows_.contains(base) || wholePageUnavailable()) return;
 cancelRecording();
 dropUndo();
 auto* r = makeRow(id, rows_[base]->group, captureCard_, captureForm_);
 r->extra.id = id;
 r->extra.action = base;
 r->unfinished = true;
 int at = rowOf(captureForm_, rows_[base]->wrapper);
 for (const auto& other : std::as_const(extras_)) if (rows_[other]->extra.action == base) at = qMax(at, rowOf(captureForm_, rows_[other]->wrapper));
 captureForm_->insertRow(at + 1, r->wrapper);
 extras_ << id;
 fillOutputs(r);
 fillAddRow();
 refreshAll();
 // Closed without a choice (eventFilter), the line goes again.
 QTimer::singleShot(0, this, [this, id, wrapper = QPointer<QWidget>(r->wrapper)] {
  auto* row = rows_.value(id);
  if (!row || !wrapper || row->wrapper != wrapper) return;
  for (auto* parent = wrapper->parentWidget(); parent; parent = parent->parentWidget())
   if (auto* area = qobject_cast<QScrollArea*>(parent)) {
    if (area->widget() && area->widget()->layout()) area->widget()->layout()->activate();
    area->ensureWidgetVisible(wrapper, 0, Ui::scaled(24));
    break;
   }
  row->output->setFocus(Qt::OtherFocusReason);
  row->output->showPopup();
 });
}

void ShortcutEditor::chooseExtra(const QString& id) {
 auto* r = rows_.value(id);
 if (!r) return;
 const auto data = r->output->currentData().toStringList();
 if (data.size() != 3) return;
 const bool first = r->extra.output.isEmpty();
 auto next = r->extra;
 next.output = data[0];
 next.profileId = data[1];
 next.encrypt = !data[2].isEmpty();
 next.removed.clear();
 const auto same = [](const Settings::ExtraHotkey& a, const Settings::ExtraHotkey& b) { return a.output == b.output && a.profileId == b.profileId && a.encrypt == b.encrypt; };
 if (!first && same(next, r->extra)) return;
 if (!recordingAction_.isEmpty()) cancelRecording();
 // A key that already works does something else from now on: its line says so until a new key is set,
 // the change is undone or the page is left.
 if (!r->bridge->text().isEmpty()) {
  if (!r->outputBefore) r->outputBefore = r->extra;
  if (same(next, *r->outputBefore)) r->outputBefore.reset();
 }
 r->extra = next;
 if (!first) { extrasEdited(); return; }
 noteNames();
 refreshAll();
 // The list closes first; its window gives the keyboard back to this one.
 QTimer::singleShot(80, this, [this, id] {
  auto* row = rows_.value(id);
  if (!row || !row->unfinished) return;
  startRecording(id);
  if (recordingAction_ != id) keepUnfinished(id);
 });
}

// The recording of a new line ended, with a key or without one: the line stays.
void ShortcutEditor::keepUnfinished(const QString& id) {
 auto* r = rows_.value(id);
 if (!r || !r->unfinished) return;
 r->unfinished = false;
 // After the key, if one was recorded, is in place.
 extrasDue_ = true;
 QTimer::singleShot(0, this, [this] { if (extrasDue_) extrasEdited(); });
}

void ShortcutEditor::removeExtra(const QString& id, bool offerUndo) {
 auto* r = rows_.value(id);
 if (!r) return;
 const bool unfinished = r->unfinished;
 r->unfinished = false;
 if (!recordingAction_.isEmpty()) cancelRecording();
 if (offerUndo && !unfinished) {
  dropUndo();
  removed_ = r->extra;
  removed_->shortcut = r->bridge->text();
  removedAt_ = int(extras_.indexOf(id));
 }
 rows_.remove(id);
 editors_.remove(id);
 extras_.removeAll(id);
 userEditPending_.remove(id);
 pendingSince_.remove(id);
 prepareErrors_.remove(id);
 if (pendingAnnouncement_.action == id) pendingAnnouncement_ = {};
 const int at = rowOf(captureForm_, r->wrapper);
 const auto taken = captureForm_->takeRow(r->wrapper);
 delete taken.labelItem;
 delete taken.fieldItem;
 r->wrapper->hide();
 r->wrapper->deleteLater();
 delete r;
 if (!offerUndo) return;
 if (unfinished) {
  noteNames();
  fillAddRow();
  refreshAll();
  addRow_->setFocus(Qt::OtherFocusReason);
  return;
 }
 // Where the line was, its key and Undo, until the page is left.
 const auto said = putgd::strings::settings::shortcut_editor::removed_hotkey(removed_->shortcut.isEmpty() ? Settings::actionLabel(removed_->action) : commandtext::hotkeyText(removed_->shortcut), commandtext::extraOutputName(document_, *removed_));
 undoRow_ = new QWidget(captureCard_);
 undoRow_->setObjectName("removedHotkey");
 undoRow_->setProperty("preferenceRow", true);
 undoRow_->setProperty("separatorInset", 2 * space(Space::l));
 auto* undoBox = new QVBoxLayout(undoRow_);
 undoBox->setContentsMargins(2 * space(Space::l), space(Space::s), space(Space::l), space(Space::s));
 auto* undoNote = new BindingNoteWidget(undoRow_);
 undoNote->restoreButton()->setObjectName("undoRemoveHotkey");
 undoNote->setContent(said, QStringLiteral("neutral"), putgd::strings::settings::shortcut_editor::undo());
 connect(undoNote->restoreButton(), &QPushButton::clicked, this, [this] { undoRemove(); });
 undoBox->addWidget(undoNote);
 captureForm_->insertRow(at, undoRow_);
 extrasEdited();
 undoNote->restoreButton()->setFocus(Qt::OtherFocusReason);
 announce(said);
}

void ShortcutEditor::dropUndo() {
 removed_.reset();
 if (!undoRow_) return;
 const auto taken = captureForm_->takeRow(undoRow_);
 delete taken.labelItem;
 delete taken.fieldItem;
 undoRow_->hide();
 undoRow_->deleteLater();
 undoRow_ = nullptr;
}

void ShortcutEditor::undoRemove() {
 if (!removed_) return;
 auto extra = *removed_;
 dropUndo();
 if (!findDuplicateAction(extra.id, extra.shortcut).isEmpty()) extra.shortcut.clear();
 auto all = extraHotkeys();
 all.insert(qMin(removedAt_, int(all.size())), extra.toJson());
 setExtraHotkeys(all);
 extrasEdited();
 if (auto* r = rows_.value(extra.id)) r->keyButton->setFocus(Qt::OtherFocusReason);
}

// An encrypted output whose destination hasn't passed its check: the key captures nothing yet.
bool ShortcutEditor::needsCheck(const Settings::ExtraHotkey& extra) const {
 if (!encrypts(extra)) return false;
 const auto check = capabilities_.value("encryptable").toObject().value(extra.profileId).toObject();
 return check.contains("passed") && !check["passed"].toBool();
}

// Another key of the same capture that does exactly the same; empty without one.
QString ShortcutEditor::sameOutput(const Row* r) const {
 if (r->bridge->text().isEmpty()) return {};
 const auto mine = commandtext::extraOutputName(document_, r->extra);
 const auto* main = rows_.value(r->extra.action);
 if (main && !main->bridge->text().isEmpty() && commandtext::actionOutputName(document_, r->extra.action) == mine) return main->bridge->text();
 for (const auto& id : extras_) {
  const auto* other = rows_.value(id);
  if (other == r) break;
  if (other && other->extra.action == r->extra.action && !other->bridge->text().isEmpty() && commandtext::extraOutputName(document_, other->extra) == mine) return other->bridge->text();
 }
 return {};
}

// The line about the output: what changed, what is wrong, and, where a capture has several hotkeys, what the main one does.
void ShortcutEditor::outputNoteFor(Row* r, const QString& key) {
 if (!r->output) {
  bool several = false;
  const bool repeat = r->action == Settings::repeatActionName();
  for (const auto& id : std::as_const(extras_)) if (const auto* other = rows_.value(id)) several |= repeat ? other->extra.action == QLatin1String("region") || other->extra.action == QLatin1String("edit") : other->extra.action == r->action;
  if (!several) r->outputNote->setContent({}, {}, {});
  else if (repeat) r->outputNote->setContent(putgd::strings::settings::shortcut_editor::repeat_uses_its_output(), QStringLiteral("muted"), {});
  else r->outputNote->setContent(commandtext::actionOutputName(document_, r->action), QStringLiteral("neutral"), putgd::strings::settings::shortcut_editor::change_output());
  return;
 }
 if (r->extra.output.isEmpty()) { r->outputNote->setContent({}, {}, {}); return; }
 if (r->extra.output == QLatin1String("upload") && !destinationKnown(r->extra.profileId)) {
  r->outputNote->setContent(putgd::strings::settings::shortcut_editor::choose_another_output(), QStringLiteral("danger"), {});
  return;
 }
 if (needsCheck(r->extra) && !r->outputBefore) {
  r->outputNote->setContent(putgd::strings::settings::shortcut_editor::needs_encrypted_links_check(), QStringLiteral("danger"), putgd::strings::settings::shortcut_editor::open_destinations());
  return;
 }
 QString text;
 if (r->outputBefore) text = putgd::strings::settings::shortcut_editor::key_no_longer_uses(key, commandtext::extraOutputName(document_, *r->outputBefore));
 else if (const auto twin = sameOutput(r); !twin.isEmpty()) text = putgd::strings::settings::shortcut_editor::same_output_as(commandtext::hotkeyText(twin));
 if (encrypts(r->extra) && document_.value("archive").toObject()["keepUploads"].toBool()) {
  const auto copy = putgd::strings::settings::shortcut_editor::local_copy_not_encrypted();
  text = text.isEmpty() ? copy : putgd::strings::storage::common::two_sentences(text, copy);
 }
 r->outputNote->setContent(text, r->outputBefore ? QStringLiteral("neutral") : QStringLiteral("muted"), r->outputBefore ? putgd::strings::settings::shortcut_editor::undo() : QString{});
}

ShortcutEditor::~ShortcutEditor() {
 settlePendingResumes({"ui_view_closed", putgd::strings::settings::hotkey::settings_closed(), {}});
 cancelRecording();
 settlePendingResumes({"ui_view_closed", putgd::strings::settings::hotkey::settings_closed(), {}});
 qDeleteAll(rows_);
 rows_.clear();
}

void ShortcutEditor::setActions(const QJsonObject& actions) {
 cancelRecording();
 for (auto it = editors_.begin(); it != editors_.end(); ++it) {
  if (Settings::isExtraHotkey(it.key())) continue;
  const auto next = actions[it.key()].toObject()["shortcut"].toString();
  if (it.value()->text() != next) {
   if (auto* r = rows_.value(it.key())) ++r->editGeneration;
   const QSignalBlocker quiet(it.value());
   it.value()->setText(next);
  }
 }
 refreshAll();
}

QJsonObject ShortcutEditor::actions(const QJsonObject& base) const {
 auto out = base;
 for (auto it = editors_.begin(); it != editors_.end(); ++it) {
  if (Settings::isExtraHotkey(it.key())) continue;
  auto action = out[it.key()].toObject();
  action["shortcut"] = it.value()->text();
  out[it.key()] = action;
 }
 return out;
}

void ShortcutEditor::setCommandReadiness(const QJsonObject& capabilities) {
 if (capabilities_ == capabilities) return;
 capabilities_ = capabilities;
 for (const auto& id : std::as_const(extras_)) if (auto* r = rows_.value(id); r && !r->unfinished) fillOutputs(r);
 refreshAll();
}

void ShortcutEditor::setStatus(const QJsonObject& status) {
 status_ = status;
 checkError_.clear();
 const auto bindings = status_["bindings"].toObject();
 bool anyPending = false;
 for (const auto& action : Settings::shortcutOrder()) {
  const auto entry = bindings[action].toObject();
  const auto st = entry["state"].toString();
  const auto draft = editors_.value(action) ? editors_.value(action)->text() : QString{};
  const bool staleForPendingEdit = userEditPending_.contains(action) && !matchesRequested(entry, draft);
  const bool isPending = st == QLatin1String("pending") || staleForPendingEdit ||
                         (!draft.isEmpty() && entry.isEmpty() && status_.value("available").toBool(false));
  if (isPending) {
   anyPending = true;
   if (!pendingSince_.contains(action)) {
    QElapsedTimer t;
    t.start();
    pendingSince_.insert(action, t);
   }
  } else {
   pendingSince_.remove(action);
   userEditPending_.remove(action);
  }
 }
 if (anyPending && !pendingTick_.isActive()) pendingTick_.start();
 else if (!anyPending && pendingTick_.isActive()) pendingTick_.stop();

 // Deliver confirmed outcome announcement once when the desktop confirms the user's edit (Sol A4: match requested).
 if (!pendingAnnouncement_.action.isEmpty()) {
  const auto action = pendingAnnouncement_.action;
  const auto entry = bindings[action].toObject();
  const auto st = entry["state"].toString();
  const auto err = entry["error"].isObject() ? entry["error"].toObject()["code"].toString() : entry["error"].toString();
  const auto label = Settings::actionLabel(action);
  if (pendingAnnouncement_.clear) {
   if (matchesRequested(entry, {}) && (st == QLatin1String("unbound") || err == QLatin1String("disabled") || (!entry["bound"].toBool() && st != QLatin1String("pending") && st != QLatin1String("change_failed")))) {
    pendingAnnouncement_ = {};
    announce(putgd::strings::settings::shortcut_editor::label_hotkey_cleared(label));
   }
  } else {
   if (matchesRequested(entry, pendingAnnouncement_.key) && entry["bound"].toBool() &&
       st != QLatin1String("pending") && st != QLatin1String("change_failed") && err.isEmpty()) {
    const auto shown = commandtext::boundHotkeys(entry).value(0, pendingAnnouncement_.key);
    const auto display = commandtext::hotkeyText(shown.isEmpty() ? pendingAnnouncement_.key : shown);
    pendingAnnouncement_ = {};
    announce(putgd::strings::settings::shortcut_editor::label_hotkey_set_to_display(label, display));
   }
  }
 }

 refreshAll();
}

QString ShortcutEditor::holderKey() const {
 const auto holder = status_["holder"].toString();
 if (!holder.isEmpty()) return holder;
 const auto backend = status_["backend"].toString();
 if (backend == QLatin1String("hyprland-ipc")) return QStringLiteral("hyprland");
 if (backend == QLatin1String("labwc-bridge")) return QStringLiteral("budgie");
 if (backend == QLatin1String("portal-global-shortcuts")) return QStringLiteral("portal");
 if (status_.contains("available") && !status_["available"].toBool()) return QStringLiteral("none");
 return {};
}

bool ShortcutEditor::wholePageUnavailable() const {
 return status_.contains("available") && !status_["available"].toBool();
}

bool ShortcutEditor::captureAvailable() const {
 const auto source = capabilities_.value(QLatin1String("source")).toObject();
 const auto capture = source.value(QLatin1String("capture")).toObject();
 bool reported = false;
 const auto check = [&](const QJsonValue& value) {
  const auto state = value.isObject() ? value.toObject().value(QLatin1String("available")) : value;
  if (!state.isBool()) return false;
  reported = true;
  return state.toBool();
 };
 if (!capture.isEmpty()) {
  for (auto it = capture.constBegin(); it != capture.constEnd(); ++it)
   if (check(it.value())) return true;
 } else {
  for (const auto& kind : {QLatin1String("region"), QLatin1String("window"), QLatin1String("desktop"), QLatin1String("monitor"), QLatin1String("text"), QLatin1String("copyimage"), QLatin1String("pickcolor"), QLatin1String("ruler"), QLatin1String("pin")})
   if (check(source.value(kind))) return true;
 }
 return !reported;
}

QString ShortcutEditor::holderProse() const {
 const auto h = holderKey();
 if (h == QLatin1String("kde")) return putgd::strings::settings::shortcut_editor::kde_holds_keys();
 if (h == QLatin1String("gnome")) return putgd::strings::settings::shortcut_editor::the_put_gd_gnome_extension();
 if (h == QLatin1String("x11")) return putgd::strings::settings::shortcut_editor::put_gd_holds_these_keys();
 if (h == QLatin1String("hyprland")) return putgd::strings::settings::shortcut_editor::hyprland_holds_these_keys_put();
 if (h == QLatin1String("budgie")) return putgd::strings::settings::shortcut_editor::budgie_holds_these_keys_you();
 if (h == QLatin1String("portal")) return putgd::strings::settings::shortcut_editor::your_desktop_manages_these_keys();
 return putgd::strings::settings::shortcut_editor::waiting_the_desktop_to_report();
}

QString ShortcutEditor::findDuplicateAction(const QString& excludingAction, const QString& portable) const {
 if (portable.isEmpty()) return {};
 const auto target = QKeySequence::fromString(portable, QKeySequence::PortableText);
 if (target.isEmpty()) return {};
 const auto bindings = status_["bindings"].toObject();
 for (const auto& action : Settings::shortcutOrder()) {
  if (action == excludingAction) continue;
  const auto entry = bindings[action].toObject();
  if (entry["state"].toString() == QLatin1String("changed")) {
   for (const auto& k : actualList(entry["actual"])) {
    if (QKeySequence::fromString(k, QKeySequence::PortableText) == target) return action;
   }
   continue;
  }
  if (entry["state"].toString() == QLatin1String("removed")) continue;
  const auto saved = editors_.value(action) ? editors_.value(action)->text() : QString{};
  if (!saved.isEmpty() && QKeySequence::fromString(saved, QKeySequence::PortableText) == target) return action;
 }
 return {};
}

ShortcutEditor::RowPresentation ShortcutEditor::computeRow(const QString& action) const {
 RowPresentation p;
 const QString draft = editors_.value(action) ? editors_.value(action)->text() : QString{};
 p.key = draft;
 const bool locked = wholePageUnavailable();
 const QString holder = holderKey();
 const bool portal = holder == QLatin1String("portal");
 const auto bindings = status_["bindings"].toObject();
 const auto entry = bindings[action].toObject();
 const QString backendState = entry["state"].toString();
 const QString errorCode = entry["error"].isObject() ? entry["error"].toObject()["code"].toString() : entry["error"].toString();
 const QStringList actuals = actualList(entry["actual"]);
 p.actual = actuals;
 p.previous = entry["previous"].toString();

 const auto displayChord = [](const QString& portable) { return commandtext::hotkeyText(portable); };
 const auto boundKeys = commandtext::boundHotkeys(entry);
 const QString firstBound = boundKeys.value(0);

 // Command readiness (§6), shown when the row has a key set or is actively recording (override #3), and on a
 // row whose command can't work at all also while it has none (council 2026-12-08).
 QString cmdNote, cmdReason;
 if (action == Settings::regionEncryptedActionName()) {
  const auto reg = capabilities_["encryptedRegion"].toObject();
  const auto reason = reg["reason"].toString();
  if (!reason.isEmpty()) {
   cmdNote = reason;
   cmdReason = reg["reasonCode"].toString();
  }
 } else if (action == Settings::uploadEncryptedActionName()) {
  const auto uf = capabilities_["uploadFiles"].toObject();
  const auto enc = uf["encryptedEntry"].toObject();
  if (!uf["unavailableReason"].toString().isEmpty()) {
   cmdNote = uf["unavailableReason"].toString();
   cmdReason = uf["unavailableCode"].toString(QStringLiteral("no_destination"));
  } else if (uf["noDestination"].toBool() || enc["reason"].toString() == QLatin1String("no_destination")) {
   cmdNote = putgd::strings::settings::shortcut_editor::needs_an_upload_destination_add();
   cmdReason = QStringLiteral("no_destination");
  } else if (!uf["encryptedUnavailableReason"].toString().isEmpty()) {
   cmdNote = uf["encryptedUnavailableReason"].toString();
   cmdReason = uf["encryptedReasonCode"].toString(QStringLiteral("encrypt_unavailable"));
  } else if (!enc["message"].toString().isEmpty()) {
   cmdNote = enc["message"].toString();
   cmdReason = enc["reason"].toString(QStringLiteral("encrypt_unavailable"));
  } else if (uf["encryptedCheckRequired"].toBool()) {
   cmdNote = putgd::strings::settings::shortcut_editor::finish_the_encrypted_links_check();
   cmdReason = QStringLiteral("encrypt_check_required");
  }
 } else if (action == Settings::albumActionName() || action == Settings::albumImagesActionName()) {
  // No destination can show an album (Catbox, Litterbox, Proton Drive…): the key would open nothing useful.
  const auto album = capabilities_["album"].toObject();
  if (album.contains("available") && !album["available"].toBool()) {
   cmdNote = album["reason"].toString();
   cmdReason = album["reasonCode"].toString(QStringLiteral("page_unavailable"));
  }
 } else if (action == Settings::uploadFilesActionName()) {
  const auto uf = capabilities_["uploadFiles"].toObject();
  if (!uf["unavailableReason"].toString().isEmpty()) {
   cmdNote = uf["unavailableReason"].toString();
   cmdReason = uf["unavailableCode"].toString(QStringLiteral("no_destination"));
  } else if (uf["noDestination"].toBool()) {
   cmdNote = putgd::strings::settings::shortcut_editor::needs_an_upload_destination_add();
   cmdReason = QStringLiteral("no_destination");
  }
 }
 // Every other routed command: what its destination can't take ("Other uploads go to", OperationService routes).
 const auto route = capabilities_["routes"].toObject().value(action).toObject();
 if (cmdNote.isEmpty() && !route.value("reason").toString().isEmpty()) {
  cmdNote = route.value("reason").toString();
  cmdReason = route.value("reasonCode").toString();
 }
 const bool cmdUnavailable = !cmdNote.isEmpty() && route.contains("available") && !route.value("available").toBool();

 if (locked) {
  p.editable = false;
  p.canClear = false;
  p.state = draft.isEmpty() ? QStringLiteral("unset") : QStringLiteral("set");
  p.shownKey = draft.isEmpty() ? putgd::strings::settings::shortcut_editor::not_set() : displayChord(draft);
  if ((!draft.isEmpty() || cmdUnavailable) && !cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }

 // Active recording on this row.
 if (recordingAction_ == action) {
  p.editable = true;
  p.canClear = false;
  if (!recordingReady_) {
   p.state = QStringLiteral("preparing");
   if (recordingPreparingShown_) {
    p.shownKey = QStringLiteral("Preparing\u2026");
    p.bindingNote = putgd::strings::settings::shortcut_editor::pausing_esc_cancels();
    p.bindingTone = QStringLiteral("muted");
   } else {
    p.shownKey = draft.isEmpty() ? putgd::strings::settings::shortcut_editor::not_set() : displayChord(draft);
   }
  } else {
   p.state = QStringLiteral("recording");
   p.shownKey = chord_.isEmpty() ? putgd::strings::settings::shortcut_editor::press_keys() : displayChord(chord_.toString(QKeySequence::PortableText));
   if (!recordingRefusal_.isEmpty()) {
    p.bindingNote = recordingRefusal_;
    p.bindingTone = QStringLiteral("danger");
   } else {
    const auto* recordingRow = rows_.value(action);
    p.bindingNote = recordingRow && recordingRow->unfinished ? putgd::strings::settings::shortcut_editor::press_then_release_new() : putgd::strings::settings::shortcut_editor::press_then_release();
    p.bindingTone = QStringLiteral("muted");
   }
  }
  if (!cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }

 // Recording failed to start on this row: show its error while keeping the old key.
 const QString prepareErr = prepareErrors_.value(action);

 // Stale report for a pending edit: never show an older changed/removed/conflict/refused/bound report as current (Sol A4).
 const bool staleReport = !entry.isEmpty() && entry.contains("requested") && !matchesRequested(entry, draft) &&
                          (userEditPending_.contains(action) || !draft.isEmpty());
 if (staleReport) {
  const qint64 elapsedMs = pendingSince_.contains(action) ? pendingSince_.value(action).elapsed() : 0;
  p.shownKey = draft.isEmpty() ? putgd::strings::settings::shortcut_editor::not_set() : displayChord(draft);
  p.canClear = !draft.isEmpty();
  p.portalWithdraw = !draft.isEmpty() && portal;
  if (elapsedMs >= 15000) {
   p.state = QStringLiteral("unconfirmed");
   p.reason = QStringLiteral("unconfirmed");
   p.bindingNote = putgd::strings::settings::shortcut_editor::hotkey_not_confirmed_select_check();
   p.bindingTone = QStringLiteral("danger");
   p.countsAttention = true;
   p.attentionCanFire = false;
   p.attentionDanger = true;
  } else {
   p.state = QStringLiteral("pending");
   if (userEditPending_.contains(action)) {
    p.bindingNote = putgd::strings::settings::shortcut_editor::waiting_for_desktop();
    p.bindingTone = QStringLiteral("muted");
    if (elapsedMs >= 2000) p.pendingPast2s = true;
   } else if (elapsedMs >= 2000) {
    p.bindingNote = putgd::strings::settings::shortcut_editor::waiting_the_desktop_to_confirm();
    p.bindingTone = QStringLiteral("muted");
    p.pendingPast2s = true;
   }
  }
  if (!draft.isEmpty() && !cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }

 // Desktop-changed or desktop-removed states (KDE System Settings, Budgie Control Center, Portal ShortcutsChanged).
 if (backendState == QLatin1String("changed")) {
  p.state = QStringLiteral("changed");
  const QString settingsName = entry["settings"].toString(holder == QLatin1String("budgie") ? putgd::strings::settings::shortcut_editor::budgie_control_center() : putgd::strings::settings::shortcut_editor::system_settings());
  if (portal) {
   p.shownKey = actuals.value(0, displayChord(draft));
   p.bindingNote = putgd::strings::settings::shortcut_editor::changed_by_your_desktop();
   p.bindingTone = QStringLiteral("neutral");
   p.canClear = !draft.isEmpty();
   p.portalWithdraw = p.canClear;
  } else {
   QStringList formatted;
   for (const auto& k : actuals) formatted << displayChord(k);
   p.shownKey = formatted.value(0, displayChord(draft));
   p.canClear = true;
   if (p.previous.isEmpty()) {
    p.bindingNote = putgd::strings::settings::shortcut_editor::set_in_settings_name(settingsName);
    p.bindingTone = QStringLiteral("neutral");
   } else if (formatted.size() > 1) {
    p.bindingNote = putgd::strings::settings::shortcut_editor::changed_in_to(settingsName, putgd::strings::list(formatted, putgd::strings::Conjunction::None));
    p.bindingTone = QStringLiteral("neutral");
    p.canRestore = true;
    p.restoreLabel = putgd::strings::settings::shortcut_editor::restore_previous(displayChord(p.previous));
   } else {
    p.bindingNote = putgd::strings::settings::shortcut_editor::changed_in_settings_name_from(settingsName, displayChord(p.previous));
    p.bindingTone = QStringLiteral("neutral");
    p.canRestore = true;
    p.restoreLabel = putgd::strings::settings::shortcut_editor::restore_previous(displayChord(p.previous));
   }
  }
  if (!prepareErr.isEmpty()) { p.bindingNote = prepareErr; p.bindingTone = QStringLiteral("danger"); }
  if (!cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }

 if (backendState == QLatin1String("removed")) {
  p.state = QStringLiteral("removed");
  p.shownKey = putgd::strings::settings::shortcut_editor::not_set();
  p.canClear = false;
  const QString settingsName = entry["settings"].toString(holder == QLatin1String("budgie") ? putgd::strings::settings::shortcut_editor::budgie_control_center() : putgd::strings::settings::shortcut_editor::system_settings());
  const QString reason = entry["reason"].toString();
  p.reason = reason;
  if (reason == QLatin1String("command_changed")) {
   p.bindingNote = putgd::strings::settings::shortcut_editor::budgie_shortcut_no_longer_runs();
  } else {
   p.bindingNote = putgd::strings::settings::shortcut_editor::removed_in_settings_name(settingsName);
  }
  p.bindingTone = QStringLiteral("neutral");
  if (!p.previous.isEmpty()) {
   p.canRestore = true;
   p.restoreLabel = putgd::strings::settings::shortcut_editor::restore_previous(displayChord(p.previous));
  }
  if (!prepareErr.isEmpty()) { p.bindingNote = prepareErr; p.bindingTone = QStringLiteral("danger"); }
  return p;
 }

 // Change failed (left prior key still working).
 if (backendState == QLatin1String("change_failed")) {
  p.state = QStringLiteral("change_failed");
  p.reason = QStringLiteral("change_failed");
  const QString actualText = actuals.isEmpty() ? displayChord(draft) : displayChord(actuals.first());
  p.shownKey = actualText;
  p.canClear = true;
  if (draft.isEmpty()) {
   p.bindingNote = putgd::strings::settings::shortcut_editor::couldnt_clear_hotkey_actual_text(actualText);
  } else {
   p.bindingNote = putgd::strings::settings::shortcut_editor::couldnt_change_to_draft_actual(displayChord(draft), actualText);
  }
  p.bindingTone = QStringLiteral("danger");
  if (!p.previous.isEmpty()) {
   p.canRestore = true;
   p.restoreLabel = putgd::strings::settings::shortcut_editor::restore_previous(displayChord(p.previous));
  }
  p.countsAttention = true;
  p.attentionCanFire = true;
  p.attentionDanger = true;
  if (!cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }

 // Unset key (no draft configured).
 if (draft.isEmpty()) {
  p.state = QStringLiteral("unset");
  p.shownKey = putgd::strings::settings::shortcut_editor::not_set();
  p.canClear = false;
  if (!prepareErr.isEmpty()) { p.bindingNote = prepareErr; p.bindingTone = QStringLiteral("danger"); }
  if (cmdUnavailable) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }

 // From here on, draft is non-empty (key is configured).
 const QString draftDisplay = displayChord(draft);
 p.shownKey = draftDisplay;
 p.canClear = true;
 p.portalWithdraw = portal;

 // Portal declined state.
 if (backendState == QLatin1String("declined") || (portal && status_["declined"].toBool())) {
  p.state = QStringLiteral("declined");
  p.reason = QStringLiteral("portal_declined");
  p.shownKey = putgd::strings::settings::shortcut_editor::not_assigned();
  p.bindingNote = putgd::strings::settings::shortcut_editor::requested_draft_display(draftDisplay);
  p.bindingTone = QStringLiteral("muted");
  if (!cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }

 // Portal registered without a key.
 if (backendState == QLatin1String("unassigned")) {
  p.state = QStringLiteral("unassigned");
  p.reason = QStringLiteral("portal_unassigned");
  p.shownKey = putgd::strings::settings::shortcut_editor::not_assigned();
  p.bindingNote = putgd::strings::settings::shortcut_editor::your_desktop_registered_without_a();
  p.bindingTone = QStringLiteral("warning");
  p.countsAttention = true;
  p.attentionCanFire = false;
  p.attentionDanger = false;
  if (!cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }

 // GNOME extension needs update.
 if (errorCode == QLatin1String("helper_outdated")) {
  p.state = QStringLiteral("needs_update");
  p.reason = QStringLiteral("helper_outdated");
  p.bindingNote = entry["message"].toString(putgd::strings::settings::shortcut_editor::hotkey_needs_the_updated_put());
  p.bindingTone = QStringLiteral("warning");
  p.countsAttention = true;
  p.attentionCanFire = false;
  p.attentionDanger = false;
  if (!cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }

 // Pending / Unconfirmed.
 const bool entryPending = backendState == QLatin1String("pending") || (entry.isEmpty() && status_.value("available").toBool(false));
 if (entryPending) {
  const qint64 elapsedMs = pendingSince_.contains(action) ? pendingSince_.value(action).elapsed() : 0;
  if (elapsedMs >= 15000) {
   p.state = QStringLiteral("unconfirmed");
   p.reason = QStringLiteral("unconfirmed");
   p.bindingNote = putgd::strings::settings::shortcut_editor::hotkey_not_confirmed_select_check();
   p.bindingTone = QStringLiteral("danger");
   p.countsAttention = true;
   p.attentionCanFire = false;
   p.attentionDanger = true;
  } else {
   p.state = QStringLiteral("pending");
   if (userEditPending_.contains(action)) {
    p.bindingNote = putgd::strings::settings::shortcut_editor::waiting_for_desktop();
    p.bindingTone = QStringLiteral("muted");
    if (elapsedMs >= 2000) p.pendingPast2s = true;
   } else if (elapsedMs >= 2000) {
    p.bindingNote = putgd::strings::settings::shortcut_editor::waiting_the_desktop_to_confirm();
    p.bindingTone = QStringLiteral("muted");
    p.pendingPast2s = true;
   }
  }
  if (!cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }

 // Conflict.
 if (backendState == QLatin1String("shortcut_conflict") || errorCode == QLatin1String("shortcut_conflict")) {
  p.state = QStringLiteral("conflict");
  p.reason = QStringLiteral("shortcut_conflict");
  QString ownConflictAction;
  const QString owner = formatConflictOwner(entry, holder, &ownConflictAction);
  p.owner = owner;
  if (!ownConflictAction.isEmpty()) {
   p.bindingNote = putgd::strings::settings::shortcut_editor::own_conflict_action_already_uses(Settings::actionLabel(ownConflictAction), draftDisplay);
  } else if (!owner.isEmpty()) {
   p.bindingNote = putgd::strings::settings::shortcut_editor::already_used_by_owner_choose(owner);
  } else {
   p.bindingNote = putgd::strings::settings::shortcut_editor::already_used_by_another_shortcut();
  }
  p.bindingTone = QStringLiteral("danger");
  p.countsAttention = true;
  p.attentionCanFire = false;
  p.attentionDanger = true;
  if (!cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }

 // Refused (unsupported / unmapped / invalid / other desktop rejection).
 if (backendState == QLatin1String("shortcut_unsupported") || errorCode == QLatin1String("shortcut_unsupported")) {
  p.state = QStringLiteral("refused");
  p.reason = QStringLiteral("shortcut_unsupported");
  p.bindingNote = putgd::strings::settings::shortcut_editor::your_desktop_cant_use_draft(draftDisplay);
  p.bindingTone = QStringLiteral("danger");
  p.countsAttention = true;
  p.attentionCanFire = false;
  p.attentionDanger = true;
  if (!cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }
 if (backendState == QLatin1String("shortcut_unmapped") || errorCode == QLatin1String("shortcut_unmapped")) {
  p.state = QStringLiteral("refused");
  p.reason = QStringLiteral("shortcut_unmapped");
  p.bindingNote = putgd::strings::settings::shortcut_editor::draft_display_isnt_on_your(draftDisplay);
  p.bindingTone = QStringLiteral("danger");
  p.countsAttention = true;
  p.attentionCanFire = false;
  p.attentionDanger = true;
  if (!cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }
 if (backendState == QLatin1String("shortcut_invalid") || errorCode == QLatin1String("shortcut_invalid")) {
  p.state = QStringLiteral("refused");
  p.reason = QStringLiteral("shortcut_invalid");
  p.bindingNote = putgd::strings::settings::shortcut_editor::use_one_key_with_modifiers();
  p.bindingTone = QStringLiteral("danger");
  p.countsAttention = true;
  p.attentionCanFire = false;
  p.attentionDanger = true;
  if (!cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }

 // Per-row unavailable.
 if (backendState == QLatin1String("shortcut_unavailable") || errorCode == QLatin1String("shortcut_unavailable") || errorCode == QLatin1String("helper_unavailable")) {
  p.state = QStringLiteral("unavailable");
  p.reason = errorCode.isEmpty() ? QStringLiteral("shortcut_unavailable") : errorCode;
  p.bindingNote = putgd::strings::settings::shortcut_editor::couldnt_draft_display_right_now(draftDisplay);
  p.bindingTone = QStringLiteral("danger");
  p.countsAttention = true;
  p.attentionCanFire = false;
  p.attentionDanger = true;
  if (!cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }

 // Healthy bound / managed key.
 if (entry["bound"].toBool() && errorCode.isEmpty()) {
  if (portal || entry["managed"].toBool()) {
   p.state = QStringLiteral("managed");
   p.shownKey = actuals.isEmpty() ? draftDisplay : actuals.first();
   // Healthy portal rows drop "Set by your desktop." (already covered by holder line; override #3).
  } else {
   p.state = QStringLiteral("set");
   p.shownKey = firstBound.isEmpty() ? draftDisplay : displayChord(firstBound);
  }
  if (!prepareErr.isEmpty()) { p.bindingNote = prepareErr; p.bindingTone = QStringLiteral("danger"); }
  if (!cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }

 // Other backend error.
 if (!errorCode.isEmpty() && errorCode != QLatin1String("disabled")) {
  p.state = QStringLiteral("refused");
  p.reason = errorCode;
  p.bindingNote = putgd::strings::settings::shortcut_editor::your_desktop_didnt_accept_draft(draftDisplay);
  p.bindingTone = QStringLiteral("danger");
  p.countsAttention = true;
  p.attentionCanFire = false;
  p.attentionDanger = true;
  if (!cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
  return p;
 }

 // Default set (e.g. desktop hasn't reported yet, or another row is recording).
 p.state = QStringLiteral("set");
 if (!prepareErr.isEmpty()) { p.bindingNote = prepareErr; p.bindingTone = QStringLiteral("danger"); }
 if (!cmdNote.isEmpty()) { p.commandNote = cmdNote; p.commandReason = cmdReason; }
 return p;
}

void ShortcutEditor::refreshAll() {
 const bool unavailable = wholePageUnavailable();
 const QString h = holderKey();
 const bool portal = h == QLatin1String("portal");

 int attentionCount = 0;
 bool anyCannotFire = false;
 bool anyDanger = false;
 int pendingPast2sCount = 0;

 for (const auto& action : Settings::shortcutOrder()) {
  auto* r = rows_.value(action);
  if (!r) continue;
  const auto p = computeRow(action);

  if (p.countsAttention) {
   ++attentionCount;
   if (!p.attentionCanFire) anyCannotFire = true;
   if (p.attentionDanger) anyDanger = true;
  }
  if (p.pendingPast2s) ++pendingPast2sCount;

  // Key button visual + text.
  KeyButton::Visual visual = KeyButton::Visual::Unset;
  bool mono = false;
  if (!p.editable) {
   visual = p.state == QLatin1String("set") ? KeyButton::Visual::LockedSet : KeyButton::Visual::LockedUnset;
   mono = p.state == QLatin1String("set");
  } else if (p.state == QLatin1String("preparing")) {
   visual = recordingPreparingShown_ ? KeyButton::Visual::Preparing : (p.key.isEmpty() ? KeyButton::Visual::Unset : KeyButton::Visual::Set);
   mono = !recordingPreparingShown_ && !p.key.isEmpty();
  } else if (p.state == QLatin1String("recording")) {
   visual = KeyButton::Visual::Recording;
   mono = !chord_.isEmpty();
  } else if (p.state == QLatin1String("set") || p.state == QLatin1String("changed") || p.state == QLatin1String("managed")) {
   visual = KeyButton::Visual::Set;
   mono = true;
  } else if (p.state == QLatin1String("pending")) {
   visual = KeyButton::Visual::Pending;
   mono = true;
  } else if (p.state == QLatin1String("unconfirmed")) {
   visual = KeyButton::Visual::Unconfirmed;
   mono = true;
  } else if (p.state == QLatin1String("conflict") || p.state == QLatin1String("refused") || p.state == QLatin1String("unavailable") || p.state == QLatin1String("change_failed")) {
   visual = KeyButton::Visual::Danger;
   mono = true;
  } else if (p.state == QLatin1String("needs_update")) {
   visual = KeyButton::Visual::Warning;
   mono = true;
  } else if (p.state == QLatin1String("unassigned")) {
   visual = KeyButton::Visual::PortalUnassigned;
   mono = false;
  } else if (p.state == QLatin1String("declined")) {
   visual = KeyButton::Visual::PortalDeclined;
   mono = false;
  } else {
   visual = KeyButton::Visual::Unset;
   mono = false;
  }

  r->keyButton->setText(p.shownKey);
  r->keyButton->setVisual(visual, mono);
  Ui::setLocked(r->keyButton, !p.editable);
  r->keyButton->setEnabled(p.editable);

  // Tooltips (override #2: keyboard hint lives in button tooltips & AT-SPI descriptions).
  if (!p.editable) {
   r->keyButton->setToolTip({});
  } else if (p.state == QLatin1String("recording") || p.state == QLatin1String("preparing")) {
   r->keyButton->setToolTip(putgd::strings::settings::shortcut_editor::esc_cancels());
  } else if (portal) {
   r->keyButton->setToolTip(p.canClear ? putgd::strings::settings::shortcut_editor::select_to_ask_desktop() : putgd::strings::settings::shortcut_editor::select_to_set_a_hotkey());
  } else {
   r->keyButton->setToolTip(p.canClear ? putgd::strings::settings::shortcut_editor::select_to_change() : putgd::strings::settings::shortcut_editor::select_to_set_a_hotkey());
  }

  // Clear / withdraw button (reserved slot keeps right edge aligned).
  r->clearButton->setVisible(p.canClear && p.editable);
  r->clearButton->setEnabled(p.canClear && p.editable);
  if (p.portalWithdraw) {
   r->clearButton->setAccessibleName(putgd::strings::settings::shortcut_editor::withdraw_label_hotkey_request(r->label));
   r->clearButton->setToolTip(putgd::strings::settings::shortcut_editor::withdraw_hotkey_request());
  } else {
   r->clearButton->setAccessibleName(putgd::strings::settings::shortcut_editor::clear_label_hotkey(r->label));
   r->clearButton->setToolTip(putgd::strings::settings::shortcut_editor::clear_hotkey_tip());
  }

  if (r->output) {
   r->label = r->extra.output.isEmpty() ? Settings::actionLabel(r->extra.action) : Settings::actionLabel(action);
   r->output->setAccessibleName(putgd::strings::settings::shortcut_editor::output_for(Settings::actionLabel(r->extra.action)));
   r->output->setEnabled(p.editable);
   r->clearButton->setVisible(true);
   r->clearButton->setEnabled(p.editable);
   r->clearButton->setAccessibleName(putgd::strings::settings::shortcut_editor::remove_label_hotkey(r->label));
   r->clearButton->setToolTip(putgd::strings::settings::shortcut_editor::remove_hotkey_tip());
  }
  outputNoteFor(r, commandtext::hotkeyText(r->bridge->text()));

  // Binding note (slot 1) & command note (slot 2).
  r->bindingNote->setContent(p.bindingNote, p.bindingTone, p.canRestore ? p.restoreLabel : QString{});
  r->commandNote->setText(p.commandNote);
  r->commandNote->setVisible(!p.commandNote.isEmpty());

  // Accessibility: names & descriptions (§8).
  const QString prevDesc = r->keyButton->accessibleDescription();
  if (p.state == QLatin1String("recording") || (p.state == QLatin1String("preparing") && recordingPreparingShown_)) {
   r->keyButton->setAccessibleName(putgd::strings::settings::shortcut_editor::recording_label_hotkey(r->label));
   r->keyButton->setAccessibleDescription(p.bindingNote);
  } else {
   r->keyButton->setAccessibleName(putgd::strings::settings::shortcut_editor::label_hotkey_shown_key(r->label, p.shownKey));
   QStringList parts;
   if (p.editable) {
    if (p.canClear) parts << (portal ? putgd::strings::settings::shortcut_editor::enter_asks_desktop_withdraws_the() : putgd::strings::settings::shortcut_editor::enter_records_a_key_clears());
    else parts << putgd::strings::settings::shortcut_editor::enter_records_key();
   }
   if (!p.bindingNote.isEmpty()) parts << p.bindingNote;
   if (!p.commandNote.isEmpty()) parts << p.commandNote;
   r->keyButton->setAccessibleDescription(parts.join(' '));
  }
  if (prevDesc != r->keyButton->accessibleDescription() && (recordingAction_ == action)) {
   QAccessibleEvent ev(r->keyButton, QAccessible::DescriptionChanged);
   QAccessible::updateAccessibility(&ev);
  }
 }

 // Top chrome: whole-page unavailable banner vs holder line + conditional status slot.
 if (unavailable) {
  QString bannerText;
  QString bannerAction;
  const QString err = status_["error"].toString();
  if (h == QLatin1String("gnome")) {
   bannerText = putgd::strings::settings::shortcut_editor::extension_not_running();
   bannerAction = putgd::strings::settings::shortcut_editor::check_again();
  } else if (h == QLatin1String("kde")) {
   bannerText = putgd::strings::settings::shortcut_editor::kdes_global_shortcut_service_isnt();
   bannerAction = putgd::strings::settings::shortcut_editor::check_again();
  } else if (h == QLatin1String("budgie")) {
   bannerText = err.isEmpty() ? putgd::strings::settings::shortcut_editor::budgie_gave_put_gd_no()
                              : putgd::strings::settings::shortcut_editor::budgie_refused(err);
   bannerAction = putgd::strings::settings::shortcut_editor::check_again();
  } else if (h == QLatin1String("portal")) {
   bannerText = err.isEmpty() ? putgd::strings::settings::shortcut_editor::your_desktops_shortcut_portal_refused()
                              : putgd::strings::settings::shortcut_editor::portal_refused(err);
   bannerAction = putgd::strings::settings::shortcut_editor::check_again();
  } else {
   bannerText = captureAvailable()
    ? putgd::strings::settings::shortcut_editor::desktop_doesnt_let_apps_hotkeys()
    : putgd::strings::settings::shortcut_editor::desktop_doesnt_let_apps_hotkeys_no_capture();
   bannerAction = QString{};
  }
  unavailableBanner_->setTone(Ui::Banner::Tone::Warning);
  unavailableBanner_->setText(bannerText);
  unavailableBanner_->setAction(checking_ && !bannerAction.isEmpty() ? putgd::strings::settings::shortcut_editor::checking() : bannerAction);
  unavailableBanner_->show();
  holder_->hide();
  statusSlot_->hide();
 } else {
  unavailableBanner_->hide();
  holder_->show();

  // Holder line: swaps to accent recording text while recording (gated by 150 ms timer for Preparing).
  const bool showPaused = !recordingAction_.isEmpty() && (recordingReady_ || recordingPreparingShown_);
  if (showPaused) {
   holder_->setText(recordingReady_ ? putgd::strings::settings::shortcut_editor::hotkeys_are_paused_you_record()
                                    : putgd::strings::settings::shortcut_editor::pausing_hotkeys());
  } else {
   holder_->setText(holderProse());
  }

  // Conditional status slot (priority: checking > check error > portal decline > attention > pending >= 2 s).
  auto* statusNote = static_cast<BindingNoteWidget*>(statusSlot_);
  const bool portalDeclined = portal && status_["declined"].toBool();
  const bool wasActionFocused = statusAction_->hasFocus();
  if (checking_) {
   statusAction_->setAccessibleDescription(putgd::strings::settings::shortcut_editor::checking_desktop_hotkeys());
   statusNote->setContent(putgd::strings::settings::shortcut_editor::checking_desktop_hotkeys_status(), QStringLiteral("muted"), {});
  } else if (!checkError_.isEmpty()) {
   statusAction_->setAccessibleDescription(putgd::strings::settings::shortcut_editor::recheck_registered_desktop_hotkeys());
   statusNote->setContent(checkError_, QStringLiteral("danger"), putgd::strings::settings::shortcut_editor::check_again());
  } else if (portalDeclined) {
   statusAction_->setAccessibleDescription(putgd::strings::settings::shortcut_editor::ask_your_desktop_to_confirm());
   statusNote->setContent(putgd::strings::settings::shortcut_editor::hotkeys_were_declined_in_your(), QStringLiteral("warning"), putgd::strings::settings::shortcut_editor::ask_again());
  } else if (attentionCount > 0) {
   const QString text = anyCannotFire
    ? putgd::strings::settings::shortcut_editor::hotkeys_not_active(attentionCount)
    : putgd::strings::settings::shortcut_editor::hotkeys_not_updated(attentionCount);
   statusAction_->setAccessibleDescription(putgd::strings::settings::shortcut_editor::recheck_registered_desktop_hotkeys());
   statusNote->setContent(text, anyDanger ? QStringLiteral("danger") : QStringLiteral("warning"), putgd::strings::settings::shortcut_editor::check_again());
  } else if (pendingPast2sCount > 0) {
   const QString text = putgd::strings::settings::shortcut_editor::waiting_to_confirm(pendingPast2sCount);
   statusAction_->setAccessibleDescription(putgd::strings::settings::shortcut_editor::recheck_registered_desktop_hotkeys());
   statusNote->setContent(text, QStringLiteral("muted"), putgd::strings::settings::shortcut_editor::check_again());
  } else {
   statusNote->setContent({}, QStringLiteral("muted"), {});
   if (wasActionFocused) {
    for (const auto& action : Settings::shortcutOrder()) {
     if (auto* r = rows_.value(action); r && r->keyButton->isEnabled()) {
      r->keyButton->setFocus(Qt::OtherFocusReason);
      break;
     }
    }
   }
  }
 }

 updateThemeColors();
 // Never resize keycaps during active chord entry (§11); recalculate only when idle or on resize.
 if (recordingAction_.isEmpty()) updateWidthsAndStacking();
 if (groups_ && groups_->layout()) groups_->layout()->invalidate();
}

void ShortcutEditor::updateThemeColors() {
 const auto& c = Theme::current();
 const bool showPaused = !recordingAction_.isEmpty() && (recordingReady_ || recordingPreparingShown_);
 {
  QPalette pal = holder_->palette();
  pal.setColor(QPalette::WindowText, showPaused ? c.accent : c.textSecondary);
  holder_->setPalette(pal);
 }
 static_cast<BindingNoteWidget*>(statusSlot_)->applyColors();
 if (undoRow_) for (auto* child : undoRow_->findChildren<QWidget*>(Qt::FindDirectChildrenOnly)) if (auto* note = dynamic_cast<BindingNoteWidget*>(child)) note->applyColors();
 for (auto* r : std::as_const(rows_)) {
  r->bindingNote->applyColors();
  r->outputNote->applyColors();
  QPalette pal = r->commandNote->palette();
  pal.setColor(QPalette::WindowText, c.textMuted);
  r->commandNote->setPalette(pal);
  r->commandNote->setFont(Ui::font(Ui::Type::technical));
  r->keyButton->update();
 }
}

void ShortcutEditor::updateWidthsAndStacking() {
 const int floorW = Ui::scaled(152);
 const int capW = Ui::scaled(220);
 int shared = floorW;

 const QFont sansFont = Ui::font(Ui::Type::body);
 const QFontMetricsF sansFm(sansFont);
 const int pad = 2 * space(Space::m) + 2;

 shared = qMax(shared, int(std::ceil(sansFm.horizontalAdvance(putgd::strings::settings::shortcut_editor::not_set()))) + pad);
 shared = qMax(shared, int(std::ceil(sansFm.horizontalAdvance(putgd::strings::settings::shortcut_editor::press_keys()))) + pad);

 QHash<QString, bool> wideKey;
 for (const auto& action : Settings::shortcutOrder()) {
  auto* r = rows_.value(action);
  if (!r) continue;
  const int w = r->keyButton->idealInlineWidth(r->keyButton->text());
  if (w > capW) {
   wideKey.insert(action, true);
  } else {
   shared = qMax(shared, w);
  }
 }
 sharedKeyWidth_ = qMin(capW, shared);

 for (const auto& action : Settings::shortcutOrder()) {
  auto* r = rows_.value(action);
  if (!r) continue;
  const bool longTrigger = wideKey.value(action, false);
  r->longTrigger = longTrigger;

  if (longTrigger) {
   r->keyButton->setWrapping(true);
   r->keyButton->setMinimumWidth(sharedKeyWidth_);
   r->keyButton->setMaximumWidth(QWIDGETSIZE_MAX);
   if (auto* ctrl = qobject_cast<QHBoxLayout*>(r->controlGroup->layout())) ctrl->setStretch(0, 1);
  } else {
   r->keyButton->setWrapping(false);
   r->keyButton->setFixedWidth(sharedKeyWidth_);
   if (auto* ctrl = qobject_cast<QHBoxLayout*>(r->controlGroup->layout())) ctrl->setStretch(0, 0);
  }
  applyStacking(r);
  // Seed each row's minimumHeight before Show so QFormLayout reports real section heights
  // on CardColumns' first two-column placement when Hotkeys is built lazily (#4622).
  static_cast<HotkeyRow*>(r->wrapper)->syncMinimumHeight();
 }
}

// A row puts its caption above its key when its trigger is too long to sit inline, or when the
// width a layout gave it can't hold a short caption beside the key. A row no layout has placed
// yet has no width to judge (Qt's unplaced default is 100 px), so it stays inline until it has
// one: rows built on the hidden Hotkeys page then paint correctly on the page's first view, and
// each row settles again from its own Resize (HotkeyRow::widthChanged) whenever its width changes.
void ShortcutEditor::applyStacking(Row* r) {
 const int indent = r->output ? space(Space::l) : 0;
 const int clearW = Ui::scaled(32);
 const int ctrlGap = space(Space::xs);
 const int lineGap = space(Space::m);
 const int captionMinInline = Ui::scaled(r->output ? 184 : 110);
 const int placed = placedWidth(r->wrapper, 0);
 const int rowInnerW = placed > 0 ? placed - 2 * space(Space::l) - indent : 0;
 const bool narrow = rowInnerW > 0 && rowInnerW < captionMinInline + lineGap + sharedKeyWidth_ + ctrlGap + clearW;
 const bool stack = r->longTrigger || narrow;
 const auto direction = stack ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight;
 r->wrapper->setProperty("stacked", stack);
 if (r->line->direction() == direction) return;
 r->line->setDirection(direction);
 r->line->setSpacing(stack ? space(Space::xs) : lineGap);
 // Place the caption and key for the new direction now, so the row never paints them in the old one.
 if (r->wrapper->testAttribute(Qt::WA_Resized)) r->wrapper->layout()->activate();
}

void ShortcutEditor::announce(const QString& message) {
 if (message.isEmpty()) return;
 announcer_->setAccessibleName(message);
 // Each is about something just done, so the same words are said again.
 Ui::announceShown(announcer_, {});
 Ui::announceShown(announcer_, message);
}

void ShortcutEditor::settlePendingResumes(const Error& error) {
 resumingRecording_ = false;
 resumingAction_.clear();
 resumingActionNeedsRestore_ = false;
 resumingActionRestoreTarget_.clear();
 auto callbacks = std::move(pendingResumeCallbacks_);
 pendingResumeCallbacks_.clear();
 for (auto it = callbacks.begin(); it != callbacks.end(); ++it) {
  for (auto& cb : it.value()) {
   if (cb) cb(error);
  }
 }
}

void ShortcutEditor::whenResumed(std::function<void(Error)> cb) {
 if (!cb) return;
 if (resumingRecording_) {
  pendingResumeCallbacks_[recordingGeneration_].append(std::move(cb));
  return;
 }
 cb({});
}

void ShortcutEditor::startRecording(const QString& action) {
 if (!rows_.contains(action) || wholePageUnavailable()) return;
 if (!recordingAction_.isEmpty()) finishRecording(false);
 // Settle any delayed post-resume continuation before starting another recording (Sol A3).
 settlePendingResumes({"shortcut_recording_interrupted", putgd::strings::settings::shortcut_editor::recording_started_again_before_hotkeys(), {}});

 // Preserve whether this row had a restorable desktop override before pausing puts KDE/Budgie in "recording" (Sol A3).
 const auto pre = computeRow(action);
 recordingActionNeedsRestore_ = pre.canRestore && !pre.previous.isEmpty();
 recordingActionRestoreTarget_ = recordingActionNeedsRestore_ ? pre.previous : QString{};

 prepareErrors_.remove(action);
 recordingAction_ = action;
 recordingReady_ = false;
 recordingPreparingShown_ = false;
 recordingRefusal_.clear();
 chord_ = {};
 pressed_.clear();
 heldNonModifiers_.clear();
 const auto generation = ++recordingGeneration_;

 // Lock holder height so swapping to recording copy never shifts rows vertically (§11).
 if (holder_->isVisible()) {
  preRecordingHolderHeight_ = holder_->height();
  holder_->setMinimumHeight(preRecordingHolderHeight_);
 }

 rows_[action]->keyButton->setFocus(Qt::OtherFocusReason);
 keyboard_ = std::make_unique<ShortcutKeyboard>();
 prepareTimer_.start();
 refreshAll();
 if (promptChanged_) promptChanged_();

 if (!recordingControl_) {
  finishRecording(false, putgd::strings::settings::shortcut_editor::couldnt_start_recording_reopen_settings());
  return;
 }
 QPointer<ShortcutEditor> guard(this);
 recordingControl_(true, [guard, generation](Error error) {
  if (!guard || generation != guard->recordingGeneration_) return;
  if (error) {
   guard->finishRecording(false, putgd::strings::settings::shortcut_editor::recording_failed(error.message));
   return;
  }
  guard->prepareTimer_.stop();
  guard->recordingReady_ = true;
  guard->recordingPreparingShown_ = false;
  guard->refreshAll();
 });
}

void ShortcutEditor::cancelRecording() {
 if (!recordingAction_.isEmpty()) finishRecording(true);
}

void ShortcutEditor::finishRecording(bool announceCancel, const QString& prepareError, std::function<void(Error)> afterResume) {
 if (recordingAction_.isEmpty()) {
  if (afterResume) afterResume({});
  return;
 }
 const QString endedAction = recordingAction_;
 if (pendingMouseFocusCancel_) {
  if (auto* button = qobject_cast<QPushButton*>(QApplication::focusWidget())) {
   for (auto* r : std::as_const(rows_)) {
    if (r->keyButton == button) {
     canceledMouseRelease_ = button;
     button->setDown(false);
     break;
    }
   }
  }
 }
 prepareTimer_.stop();
 settlePendingResumes({"shortcut_recording_interrupted", putgd::strings::settings::shortcut_editor::recording_was_interrupted_before_hotkeys(), {}});
 ++recordingGeneration_;
 const bool prevNeedsRestore = recordingActionNeedsRestore_;
 const QString prevRestoreTarget = recordingActionRestoreTarget_;
 recordingReady_ = false;
 recordingPreparingShown_ = false;
 recordingActionNeedsRestore_ = false;
 recordingActionRestoreTarget_.clear();
 pendingMouseFocusCancel_ = false;
 recordingAction_.clear();
 recordingRefusal_.clear();
 pressed_.clear();
 heldNonModifiers_.clear();
 chord_ = {};
 keyboard_.reset();
 holder_->setMinimumHeight(0);
 preRecordingHolderHeight_ = 0;

 if (!prepareError.isEmpty()) prepareErrors_.insert(endedAction, prepareError);
 keepUnfinished(endedAction);
 refreshAll();
 if (promptChanged_) promptChanged_();
 if (announceCancel) announce(putgd::strings::settings::shortcut_editor::recording_cancelled());

 if (recordingControl_) {
  QPointer<ShortcutEditor> guard(this);
  const auto generation = recordingGeneration_;
  resumingRecording_ = true;
  resumingAction_ = endedAction;
  resumingActionNeedsRestore_ = prevNeedsRestore;
  resumingActionRestoreTarget_ = prevRestoreTarget;
  if (afterResume) pendingResumeCallbacks_[generation].append(std::move(afterResume));
  recordingControl_(false, [guard, generation](Error error) {
   if (!guard) return;
   auto list = guard->pendingResumeCallbacks_.take(generation);
   if (generation != guard->recordingGeneration_) {
    for (auto& cb : list) {
     if (cb) cb({"shortcut_recording_interrupted", putgd::strings::settings::shortcut_editor::recording_was_interrupted_before_hotkeys(), {}});
    }
    return;
   }
   guard->resumingRecording_ = false;
   guard->resumingAction_.clear();
   guard->resumingActionNeedsRestore_ = false;
   guard->resumingActionRestoreTarget_.clear();
   if (error) {
    if (error.code != QLatin1String("shortcut_recording_interrupted")) {
     guard->announce(putgd::strings::settings::shortcut_editor::restore_hotkeys_failed(error.message));
    }
    for (auto& cb : list) {
     if (cb) cb(error);
    }
    return;
   }
   for (auto& cb : list) {
    if (cb) cb({});
   }
  });
 } else if (afterResume) {
  afterResume({});
 }
}

void ShortcutEditor::clearRow(const QString& action, bool focusRow, std::function<void(Error)> backendDone) {
 auto* r = rows_.value(action);
 if (!r || wholePageUnavailable()) {
  if (backendDone) backendDone({"shortcuts_unavailable", putgd::strings::settings::shortcut_editor::hotkeys_arent_available_on_desktop(), {}});
  return;
 }
 prepareErrors_.remove(action);
 const auto clearEditGen = ++r->editGeneration;
 const bool wasEmpty = r->bridge->text().isEmpty();
 const bool hadDesktopKey = computeRow(action).canClear;
 userEditPending_.insert(action);
 QElapsedTimer t;
 t.start();
 pendingSince_.insert(action, t);
 pendingAnnouncement_ = {action, {}, true, clearEditGen};

 if (!wasEmpty) {
  r->bridge->clear();
  if (focusRow) r->keyButton->setFocus(Qt::OtherFocusReason);
  refreshAll();
  if (backendDone) backendDone({});
  return;
 }
 if (hadDesktopKey && clearBackendAction_) {
  // Desktop-assigned key on a row whose config was already empty: ask resident to clear desktop binding directly (Sol A2).
  if (focusRow) r->keyButton->setFocus(Qt::OtherFocusReason);
  refreshAll();
  QPointer<ShortcutEditor> guard(this);
  clearBackendAction_(action, [guard, action, clearEditGen, backendDone = std::move(backendDone)](Error error, QJsonObject shortcuts) mutable {
   if (!guard) return;
   if (error) {
    guard->userEditPending_.remove(action);
    guard->pendingSince_.remove(action);
    if (guard->pendingAnnouncement_.action == action && guard->pendingAnnouncement_.editGeneration == clearEditGen) guard->pendingAnnouncement_ = {};
    guard->prepareErrors_[action] = putgd::strings::settings::shortcut_editor::clear_hotkey_failed(error.message);
    if (!shortcuts.isEmpty()) guard->setStatus(shortcuts);
    else guard->refreshAll();
    guard->announce(putgd::strings::settings::shortcut_editor::couldnt_clear_action_hotkey_message(Settings::actionLabel(action), error.message));
   } else if (!shortcuts.isEmpty()) {
    guard->setStatus(shortcuts);
   } else {
    guard->refreshAll();
   }
   if (backendDone) backendDone(error);
  });
  return;
 }
 userEditPending_.remove(action);
 pendingSince_.remove(action);
 if (pendingAnnouncement_.action == action) pendingAnnouncement_ = {};
 if (focusRow) r->keyButton->setFocus(Qt::OtherFocusReason);
 refreshAll();
 if (backendDone) backendDone(hadDesktopKey ? Error{"shortcuts_unavailable", putgd::strings::settings::shortcut_editor::couldnt_clear_that_desktop_hotkey(), {}} : Error{});
}

void ShortcutEditor::triggerCheck(std::function<void(Error)> done) {
 if (checking_) {
  if (done) done({});
  return;
 }
 auto run = [this, done = std::move(done)]() mutable {
  // Snapshot pre-check problem state for unchanged-result announcement (§11 / override #2).
  int count = 0;
  bool anyCantFire = false;
  for (const auto& action : Settings::shortcutOrder()) {
   const auto p = computeRow(action);
   if (p.countsAttention) {
    ++count;
    if (!p.attentionCanFire) anyCantFire = true;
   }
  }
  preCheckCount_ = count;
  preCheckUpdateOnly_ = count > 0 && !anyCantFire;
  preCheckDeclined_ = holderKey() == QLatin1String("portal") && status_["declined"].toBool();
  checkHadFocus_ = statusAction_->hasFocus() || unavailableBanner_->actionButton()->hasFocus();
  checkError_.clear();
  checking_ = true;
  refreshAll();

  if (!refreshAction_) {
   checking_ = false;
   refreshAll();
   if (done) done({});
   return;
  }
  QPointer<ShortcutEditor> guard(this);
  refreshAction_([guard, done = std::move(done)](Error error, QJsonObject shortcuts) mutable {
   if (!guard) return;
   guard->checking_ = false;
   if (error) {
    if (!shortcuts.isEmpty()) guard->setStatus(shortcuts);
    guard->checkError_ = putgd::strings::settings::shortcut_editor::check_hotkeys_failed(error.message);
    guard->refreshAll();
    guard->announce(guard->checkError_);
    if (guard->checkHadFocus_ && guard->statusSlot_->isVisible() && !guard->statusAction_->isHidden()) {
     guard->statusAction_->setFocus(Qt::OtherFocusReason);
    }
    if (done) done(error);
    return;
   }
   if (!shortcuts.isEmpty()) guard->setStatus(shortcuts);
   else guard->refreshAll();

   // Recompute post-check state for unchanged announcement.
   int afterCount = 0;
   bool afterCantFire = false;
   for (const auto& action : Settings::shortcutOrder()) {
    const auto p = guard->computeRow(action);
    if (p.countsAttention) {
     ++afterCount;
     if (!p.attentionCanFire) afterCantFire = true;
    }
   }
   const bool afterDeclined = guard->holderKey() == QLatin1String("portal") && guard->status_["declined"].toBool();
   const bool afterUpdateOnly = afterCount > 0 && !afterCantFire;
   if (afterDeclined && guard->preCheckDeclined_) {
    guard->announce(putgd::strings::settings::shortcut_editor::checked_again_hotkeys_are_still());
   } else if (afterCount > 0 && afterCount == guard->preCheckCount_ && afterUpdateOnly == guard->preCheckUpdateOnly_) {
    if (!afterUpdateOnly) {
     guard->announce(putgd::strings::settings::shortcut_editor::still_not_active(afterCount));
    } else {
     guard->announce(putgd::strings::settings::shortcut_editor::still_not_updated(afterCount));
    }
   }
   if (guard->checkHadFocus_) {
    if (guard->statusSlot_->isVisible() && !guard->statusAction_->isHidden()) {
     guard->statusAction_->setFocus(Qt::OtherFocusReason);
    } else if (!guard->statusSlot_->isVisible() && !guard->unavailableBanner_->isVisible()) {
     for (const auto& action : Settings::shortcutOrder()) {
      if (auto* r = guard->rows_.value(action); r && r->keyButton->isEnabled()) {
       r->keyButton->setFocus(Qt::OtherFocusReason);
       break;
      }
     }
    }
   }
   if (done) done(error);
  });
 };

 // While recording, cancel recording and finish its resume before checking (§11).
 if (!recordingAction_.isEmpty()) {
  if (recordingControl_) {
   prepareTimer_.stop();
   keepUnfinished(recordingAction_);
   ++recordingGeneration_;
   recordingReady_ = false;
   recordingPreparingShown_ = false;
   recordingActionNeedsRestore_ = false;
   recordingActionRestoreTarget_.clear();
   pendingMouseFocusCancel_ = false;
   recordingAction_.clear();
   recordingRefusal_.clear();
   pressed_.clear();
   heldNonModifiers_.clear();
   chord_ = {};
   keyboard_.reset();
   holder_->setMinimumHeight(0);
   preRecordingHolderHeight_ = 0;
   refreshAll();
   QPointer<ShortcutEditor> guard(this);
   recordingControl_(false, [guard, run = std::move(run)](Error) mutable {
    if (guard) run();
   });
   return;
  }
  cancelRecording();
 }
 run();
}

void ShortcutEditor::triggerRestore(const QString& action, std::function<void(Error)> done, const QString& forcedTarget) {
 auto* r = rows_.value(action);
 if (!r) {
  if (done) done({"invalid_request", putgd::strings::settings::shortcut_editor::unknown_hotkey_action(), {}});
  return;
 }
 if (!recordingAction_.isEmpty()) cancelRecording();
 const auto p = computeRow(action);
 const QString target = !forcedTarget.isEmpty() ? forcedTarget : (p.canRestore ? p.previous : QString{});
 if (target.isEmpty()) {
  if (done) done({"invalid_request", putgd::strings::settings::shortcut_editor::hotkey_has_no_previous_key(), {}});
  return;
 }
 if (!restoreAction_) {
  if (done) done({"unsupported", putgd::strings::settings::shortcut_editor::desktop_does_not_support_restoring(), {}});
  return;
 }
 const quint64 editGen = ++r->editGeneration;
 userEditPending_.insert(action);
 QElapsedTimer t;
 t.start();
 pendingSince_.insert(action, t);
 pendingAnnouncement_ = {action, target, false, editGen};

 QPointer<ShortcutEditor> guard(this);
 restoreAction_(action, [guard, action, target, editGen, done = std::move(done)](Error error, QJsonObject shortcuts) mutable {
  if (!guard) return;
  if (!shortcuts.isEmpty()) guard->setStatus(shortcuts);
  else guard->refreshAll();
  if (error) {
   if (guard->pendingAnnouncement_.action == action && guard->pendingAnnouncement_.editGeneration == editGen) {
    guard->pendingAnnouncement_ = {};
   }
   guard->announce(error.message);
  } else if (auto* row = guard->rows_.value(action); row && row->editGeneration == editGen) {
   if (row->bridge->text() != target) row->bridge->setText(target);
   row->keyButton->setFocus(Qt::OtherFocusReason);
  }
  if (done) done(error);
 });
}

bool ShortcutEditor::eventFilter(QObject* object, QEvent* event) {
 // The list of a line being made closed: with nothing chosen, the line goes.
 if (event->type() == QEvent::Hide && object->isWidgetType()) {
  for (const auto& id : std::as_const(extras_)) {
   auto* r = rows_.value(id);
   if (!r || !r->unfinished || !r->extra.output.isEmpty() || object != r->output->view()->window()) continue;
   QTimer::singleShot(0, this, [this, id, wrapper = QPointer<QWidget>(r->wrapper)] {
    auto* row = rows_.value(id);
    if (row && wrapper && row->wrapper == wrapper && row->unfinished && row->extra.output.isEmpty()) removeExtra(id);
   });
  }
  // Undo lasts until the page is left.
  if (object == this && !event->spontaneous()) {
   dropUndo();
   for (const auto& id : std::as_const(extras_)) if (auto* r = rows_.value(id)) r->outputBefore.reset();
   QTimer::singleShot(0, this, [this] { refreshAll(); });
  }
 }
 if ((event->type() == QEvent::MouseButtonPress || event->type() == QEvent::MouseButtonDblClick) &&
     static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton)
  canceledMouseRelease_.clear();
 if (canceledMouseRelease_ && object == canceledMouseRelease_.data() &&
     event->type() == QEvent::MouseButtonRelease &&
     static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
  canceledMouseRelease_->setDown(false);
  canceledMouseRelease_.clear();
 }
 if (event->type() == QEvent::WindowActivate && object == window() && isVisible() &&
     recordingAction_.isEmpty() && !checking_ && (statusSlot_->isVisible() || (unavailableBanner_->isVisible() && !unavailableBanner_->actionButton()->isHidden())) && refreshAction_)
  triggerCheck();

 // Keyboard on focused idle key button: Enter/Return records, unmodified Delete/Backspace clears (§7).
 if (recordingAction_.isEmpty() && event->type() == QEvent::KeyPress) {
  if (auto* btn = dynamic_cast<KeyButton*>(object)) {
   auto* key = static_cast<QKeyEvent*>(event);
   QString action;
   for (auto it = rows_.cbegin(); it != rows_.cend(); ++it) {
    if (it.value()->keyButton == btn) { action = it.key(); break; }
   }
   if (!action.isEmpty() && btn->isEnabled()) {
    if (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) {
     btn->click();
     return true;
    }
    const auto mods = key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier | Qt::MetaModifier);
    if ((key->key() == Qt::Key_Delete || key->key() == Qt::Key_Backspace) && mods == Qt::NoModifier && !key->isAutoRepeat()) {
     if (computeRow(action).canClear) {
      clearRow(action, true);
      return true;
     }
    }
   }
  }
  return false;
 }

 if (recordingAction_.isEmpty()) return false;
 auto* activeRow = rows_.value(recordingAction_);
 if (!activeRow) return false;

 if (object == activeRow->keyButton && event->type() == QEvent::FocusOut) {
  // Preserve pendingMouseFocusCancel_ so clicking another row's key button doesn't collapse the note mid-click (override #4).
  auto* focus = dynamic_cast<KeyButton*>(QApplication::focusWidget());
  bool otherKeyButton = false;
  if (focus) {
   for (auto* r : std::as_const(rows_)) if (r->keyButton == focus) { otherKeyButton = true; break; }
  }
  if (otherKeyButton && QApplication::mouseButtons().testFlag(Qt::LeftButton)) {
   pendingMouseFocusCancel_ = true;
   return false;
  }
  cancelRecording();
  return false;
 }

 if (pendingMouseFocusCancel_ && event->type() == QEvent::MouseButtonRelease &&
     static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
  const auto generation = recordingGeneration_;
  QPointer<ShortcutEditor> guard(this);
  QTimer::singleShot(0, this, [guard, generation] {
   if (guard && generation == guard->recordingGeneration_) guard->cancelRecording();
  });
 }

 if ((object == this && event->type() == QEvent::Hide) ||
     (object == window() && (event->type() == QEvent::WindowDeactivate || event->type() == QEvent::Close || event->type() == QEvent::Hide)) ||
     event->type() == QEvent::ApplicationDeactivate) {
  cancelRecording();
  return false;
 }

 if (event->type() != QEvent::ShortcutOverride && event->type() != QEvent::KeyPress && event->type() != QEvent::KeyRelease)
  return false;
 auto* key = static_cast<QKeyEvent*>(event);
 event->accept();
 if (event->type() == QEvent::ShortcutOverride) return true;

 if (key->key() == Qt::Key_Escape) {
  cancelRecording();
  return true;
 }
 if (pendingMouseFocusCancel_) return true;

 // Tab / Shift+Tab cancels and moves focus on or back (§7).
 if ((key->key() == Qt::Key_Tab || key->key() == Qt::Key_Backtab) && event->type() == QEvent::KeyPress) {
  const bool forward = key->key() == Qt::Key_Tab && !key->modifiers().testFlag(Qt::ShiftModifier);
  cancelRecording();
  focusNextPrevChild(forward);
  return true;
 }

 // Unmodified Backspace or Delete clears and ends recording (§7).
 const auto mainMods = key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::ShiftModifier | Qt::MetaModifier);
 if ((key->key() == Qt::Key_Backspace || key->key() == Qt::Key_Delete) &&
     event->type() == QEvent::KeyPress && recordingReady_ && mainMods == Qt::NoModifier && !key->isAutoRepeat()) {
  const QString action = recordingAction_;
  finishRecording(false);
  clearRow(action, true);
  return true;
 }

 if (!recordingReady_ || key->isAutoRepeat()) return true;

 const quint64 identity = key->nativeScanCode() ? quint64(key->nativeScanCode()) : (quint64(1) << 32) | quint32(key->key());
 const auto modifier = [&] {
  switch (key->key()) {
  case Qt::Key_Control: return Qt::ControlModifier;
  case Qt::Key_Shift: return Qt::ShiftModifier;
  case Qt::Key_Alt: return Qt::AltModifier;
  case Qt::Key_Meta: return Qt::MetaModifier;
  default: return Qt::NoModifier;
  }
 }();

 // Helper: refusal keeps recording active, resets keycap back to "Press keys…", updates row note (override #4).
 auto refuseInRecorder = [this](const QString& note) {
  chord_ = {};
  recordingRefusal_ = note;
  refreshAll();
 };

 if (event->type() == QEvent::KeyPress) {
  if (pressed_.contains(identity)) return true;
  pressed_.insert(identity);
  if (modifier != Qt::NoModifier) return true;
  if (key->key() == Qt::Key_unknown || key->key() == 0 || key->key() == Qt::Key_AltGr ||
      key->modifiers().testFlag(Qt::GroupSwitchModifier)) {
   refuseInRecorder(putgd::strings::settings::shortcut_editor::that_key_cant_be_a());
   return true;
  }
  heldNonModifiers_.insert(identity);
  const auto pressed = keyboard_ ? keyboard_->chord(*key) : key->keyCombination();
  if (heldNonModifiers_.size() > 1 || (!chord_.isEmpty() && chord_[0].key() != pressed.key())) {
   refuseInRecorder(putgd::strings::settings::shortcut_editor::press_one_key_with_optional());
   return true;
  }
  const QString portable = QKeySequence(pressed).toString(QKeySequence::PortableText);
  if (auto err = Settings::validateShortcut(portable)) {
   if (err.details.value("reason").toString() == QLatin1String("key_not_allowed"))
    refuseInRecorder(putgd::strings::settings::shortcut_editor::that_key_cant_be_a());
   else
    refuseInRecorder(err.message);
   return true;
  }
  if (const auto dup = findDuplicateAction(recordingAction_, portable); !dup.isEmpty()) {
   refuseInRecorder(putgd::strings::settings::shortcut_editor::dup_already_uses_portable_press(Settings::actionLabel(dup), commandtext::hotkeyText(portable)));
   return true;
  }
  chord_ = QKeySequence(pressed);
  recordingRefusal_.clear();
  refreshAll();
 } else {
  pressed_.remove(identity);
  heldNonModifiers_.remove(identity);
  const auto heldModifiers = key->modifiers() & (Qt::ControlModifier | Qt::ShiftModifier | Qt::AltModifier | Qt::MetaModifier) & ~Qt::KeyboardModifiers(modifier);
  if (!chord_.isEmpty() && pressed_.isEmpty() && heldModifiers == Qt::NoModifier) {
   const QString action = recordingAction_;
   const QString text = chord_.toString(QKeySequence::PortableText);
   userEditPending_.insert(action);
   QElapsedTimer t;
   t.start();
   pendingSince_.insert(action, t);
   const bool needsExplicitRestore = recordingActionNeedsRestore_;
   const QString restoreTarget = recordingActionRestoreTarget_;
   auto* row = rows_.value(action);
   if (row && row->bridge->text() != text) {
    const auto editGen = ++row->editGeneration;
    pendingAnnouncement_ = {action, text, false, editGen};
    recordingActionNeedsRestore_ = false;
    recordingActionRestoreTarget_.clear();
    finishRecording(false);
    row->bridge->setText(text);
    row->keyButton->setFocus(Qt::OtherFocusReason);
   } else if (row) {
    const auto editGen = ++row->editGeneration;
    pendingAnnouncement_ = {action, text, false, editGen};
    // Wait for recording resume to finish before restoring or rechecking on KDE/Budgie (Sol A3).
    std::function<void(Error)> followUp;
    if (needsExplicitRestore && restoreAction_) {
     followUp = [guard = QPointer<ShortcutEditor>(this), action, editGen, restoreTarget](Error resumeErr) {
      if (!guard || !guard->rows_.contains(action)) return;
      if (guard->rows_[action]->editGeneration != editGen) return;
      if (resumeErr) {
       guard->userEditPending_.remove(action);
       guard->pendingSince_.remove(action);
       if (guard->pendingAnnouncement_.action == action && guard->pendingAnnouncement_.editGeneration == editGen) guard->pendingAnnouncement_ = {};
       if (resumeErr.code != QLatin1String("shortcut_recording_interrupted")) {
        guard->prepareErrors_.insert(action, putgd::strings::settings::shortcut_editor::restore_hotkey_failed(resumeErr.message));
       }
       guard->refreshAll();
       return;
      }
      guard->triggerRestore(action, {}, restoreTarget);
     };
    } else if (refreshAction_) {
     followUp = [guard = QPointer<ShortcutEditor>(this), action, editGen](Error resumeErr) {
      if (!guard || !guard->rows_.contains(action)) return;
      if (guard->rows_[action]->editGeneration != editGen) return;
      if (resumeErr) {
       guard->userEditPending_.remove(action);
       guard->pendingSince_.remove(action);
       if (guard->pendingAnnouncement_.action == action && guard->pendingAnnouncement_.editGeneration == editGen) guard->pendingAnnouncement_ = {};
       guard->refreshAll();
       return;
      }
      guard->triggerCheck();
     };
    }
    finishRecording(false, {}, std::move(followUp));
    row->keyButton->setFocus(Qt::OtherFocusReason);
   } else {
    finishRecording(false);
   }
  }
 }
 return true;
}

QJsonObject ShortcutEditor::inspectState() const {
 QJsonArray groupList;
 for (const auto& group : Settings::hotkeyGroups()) {
  QJsonArray acts;
  for (const auto& a : group.actions) acts.append(a);
  groupList.append(QJsonObject{{"title", group.title}, {"actions", acts}});
 }

 QJsonArray rowList;
 for (const auto& action : Settings::shortcutOrder()) {
  const auto p = computeRow(action);
  QJsonArray actualArr;
  for (const auto& k : p.actual) actualArr.append(k);
  rowList.append(QJsonObject{
   {"action", action},
   {"label", Settings::actionLabel(action)},
   {"group", rows_.value(action) ? rows_.value(action)->group : QString{}},
   {"state", p.state},
   {"key", p.key},
   {"shownKey", p.shownKey},
   {"actual", actualArr},
   {"previous", p.previous},
   {"owner", p.owner},
   {"reason", p.reason},
   {"bindingNote", p.bindingNote},
   {"bindingTone", p.bindingTone},
   {"commandNote", p.commandNote},
   {"commandReason", p.commandReason},
   {"canClear", p.canClear},
   {"canRestore", p.canRestore},
   {"restoreLabel", p.restoreLabel},
   {"editable", p.editable},
  });
 }

 QJsonValue bannerVal(QJsonValue::Null);
 if (!unavailableBanner_->isHidden()) {
  QJsonObject b{{"tone", "warning"}, {"text", unavailableBanner_->textLabel()->text()}};
  if (!unavailableBanner_->actionButton()->isHidden()) b["action"] = unavailableBanner_->actionButton()->text();
  bannerVal = b;
 }

 QJsonValue statusVal(QJsonValue::Null);
 if (!statusSlot_->isHidden()) {
  statusVal = QJsonObject{
   {"tone", static_cast<BindingNoteWidget*>(statusSlot_)->tone()},
   {"text", statusText_->text()},
   {"action", statusAction_->isHidden() ? QString{} : statusAction_->text()},
   {"checking", checking_},
  };
 }

 QJsonValue recordingVal(QJsonValue::Null);
 if (!recordingAction_.isEmpty()) {
  recordingVal = QJsonObject{
   {"action", recordingAction_},
   {"ready", recordingReady_},
   {"chord", chord_.toString(QKeySequence::PortableText)},
  };
 }

 int columns = 1;
 if (auto* flow = dynamic_cast<Ui::CardColumns*>(groups_->layout())) columns = flow->columns();

 return QJsonObject{
  {"visible", isVisible()},
  {"available", !wholePageUnavailable()},
  {"holder", holderKey()},
  {"holderText", !holder_->isHidden() ? holder_->text() : QString{}},
  {"banner", bannerVal},
  {"status", statusVal},
  {"recording", recordingVal},
  {"groups", groupList},
  {"columns", columns},
  {"rows", rowList},
 };
}

void ShortcutEditor::setHotkeyFromAgent(const QString& action, const QString& portable, std::function<void(Error, bool)> reply) {
 if (!rows_.contains(action)) { if (reply) reply({"invalid_request", putgd::strings::settings::shortcut_editor::unknown_hotkey_action(), {}}, false); return; }
 if (wholePageUnavailable()) { if (reply) reply({"shortcuts_unavailable", putgd::strings::settings::shortcut_editor::hotkeys_arent_available_on_desktop(), {}}, false); return; }
 if (portable.isEmpty()) { if (reply) reply({"invalid_request", putgd::strings::settings::shortcut_editor::shortcut_cannot_be_empty_use(), {}}, false); return; }
 if (auto err = Settings::validateShortcut(portable)) { if (reply) reply(err, false); return; }
 const QString canonical = QKeySequence::fromString(portable, QKeySequence::PortableText).toString(QKeySequence::PortableText);
 if (const auto dup = findDuplicateAction(action, canonical); !dup.isEmpty()) {
  if (reply) reply({"shortcut_duplicate", putgd::strings::settings::shortcut_editor::dup_already_uses_canonical(Settings::actionLabel(dup), commandtext::hotkeyText(canonical)), {{"action", dup}}}, false);
  return;
 }
 const auto preRow = computeRow(action);
 const bool useRecordingMeta = (recordingAction_ == action && recordingActionNeedsRestore_ && recordingActionRestoreTarget_ == canonical);
 const bool useResumingMeta = !useRecordingMeta && resumingRecording_ && resumingAction_ == action && resumingActionNeedsRestore_ && resumingActionRestoreTarget_ == canonical;
 const bool needsExplicitRestore = useRecordingMeta || useResumingMeta || (preRow.canRestore && !preRow.previous.isEmpty());
 const QString restoreTarget = useRecordingMeta
  ? recordingActionRestoreTarget_
  : (useResumingMeta ? resumingActionRestoreTarget_ : (needsExplicitRestore ? preRow.previous : QString{}));
 const bool wasRecording = !recordingAction_.isEmpty();
 auto* bridge = rows_[action]->bridge;
 if (bridge->text() != canonical) {
  recordingActionNeedsRestore_ = false;
  recordingActionRestoreTarget_.clear();
  if (resumingAction_ == action) {
   resumingActionNeedsRestore_ = false;
   resumingActionRestoreTarget_.clear();
  }
  cancelRecording();
  prepareErrors_.remove(action);
  const auto editGen = ++rows_[action]->editGeneration;
  userEditPending_.insert(action);
  QElapsedTimer t;
  t.start();
  pendingSince_.insert(action, t);
  pendingAnnouncement_ = {action, canonical, false, editGen};
  bridge->setText(canonical);
  refreshAll();
  if (reply) reply({}, true);
  return;
 }
 prepareErrors_.remove(action);
 const auto editGen = ++rows_[action]->editGeneration;
 userEditPending_.insert(action);
 QElapsedTimer t;
 t.start();
 pendingSince_.insert(action, t);
 pendingAnnouncement_ = {action, canonical, false, editGen};
 auto finishSameKey = [guard = QPointer<ShortcutEditor>(this), action, editGen, needsExplicitRestore, restoreTarget, reply = std::move(reply)](Error resumeErr) mutable {
  if (!guard || !guard->rows_.contains(action)) {
   if (reply) reply(resumeErr ? resumeErr : Error{"ui_view_closed", putgd::strings::settings::hotkey::settings_closed(), {}}, false);
   return;
  }
  if (guard->rows_[action]->editGeneration != editGen) {
   if (reply) reply({"shortcut_recording_interrupted", putgd::strings::settings::shortcut_editor::another_hotkey_edit_superseded_request(), {}}, false);
   return;
  }
  if (resumeErr) {
   guard->userEditPending_.remove(action);
   guard->pendingSince_.remove(action);
   if (guard->pendingAnnouncement_.action == action && guard->pendingAnnouncement_.editGeneration == editGen) guard->pendingAnnouncement_ = {};
   if (resumeErr.code != QLatin1String("shortcut_recording_interrupted")) {
    guard->prepareErrors_.insert(action, putgd::strings::settings::shortcut_editor::restore_hotkey_failed(resumeErr.message));
   }
   guard->refreshAll();
   if (reply) reply(resumeErr, false);
   return;
  }
  guard->refreshAll();
  if (needsExplicitRestore && guard->restoreAction_) {
   guard->triggerRestore(action, [reply = std::move(reply)](Error err) mutable { if (reply) reply(err, false); }, restoreTarget);
   return;
  }
  if (guard->refreshAction_) {
   guard->triggerCheck([reply = std::move(reply)](Error err) mutable { if (reply) reply(err, false); });
   return;
  }
  if (reply) reply({}, false);
 };
 if (wasRecording) {
  finishRecording(false, {}, std::move(finishSameKey));
  return;
 }
 if (resumingRecording_) {
  whenResumed(std::move(finishSameKey));
  return;
 }
 finishSameKey({});
}

void ShortcutEditor::clearHotkeyFromAgent(const QString& action, std::function<void(Error, bool)> reply) {
 if (!rows_.contains(action)) { if (reply) reply({"invalid_request", putgd::strings::settings::shortcut_editor::unknown_hotkey_action(), {}}, false); return; }
 if (wholePageUnavailable()) { if (reply) reply({"shortcuts_unavailable", putgd::strings::settings::shortcut_editor::hotkeys_arent_available_on_desktop(), {}}, false); return; }
 cancelRecording();
 const bool needsSave = !rows_[action]->bridge->text().isEmpty();
 clearRow(action, false, [reply = std::move(reply), needsSave](Error err) mutable {
  if (reply) reply(err, needsSave && !err);
 });
}

void ShortcutEditor::restoreHotkeyFromAgent(const QString& action, std::function<void(Error)> reply) {
 if (wholePageUnavailable()) {
  if (reply) reply({"shortcuts_unavailable", putgd::strings::settings::shortcut_editor::hotkeys_arent_available_on_desktop(), {}});
  return;
 }
 triggerRestore(action, std::move(reply));
}

void ShortcutEditor::checkFromAgent(std::function<void(Error)> reply) {
 triggerCheck(std::move(reply));
}

} // namespace putgd

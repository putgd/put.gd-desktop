#pragma once
#include <QFont>
#include <QIcon>
#include <QString>

namespace putgd::IconArt { struct TrayIcon; }
namespace putgd::Ui {
// Geometry in logical pixels at the default text scale.
namespace Metric {
constexpr int space = 4, control = 36, controlCompact = 28, compactRadius = 5, iconTarget = 32, radius = 6, segmentRadius = 6, trackRadius = 10, swatchRadius = 4, smallRadius = 4, containerRadius = 10, segmentInset = 4;
constexpr int header = 56, icon = 20, splitZone = 26;
// A split button's menu half: a full 32 px pointer target with the same small
// chevron (combo boxes and menu buttons keep splitZone for their chevron).
constexpr int splitArrow = 32;
constexpr int navRow = 38, destinationRow = 68, historyRow = 76, thumbWidth = 80, thumbHeight = 50;
constexpr int sidebar = 216, settingsSidebar = sidebar, destinationSidebar = sidebar, inspector = 340;
// Each form family measures its labels up to this bound.
constexpr int labelGutter = 220;
// Responsive content (ColumnRule): one readable column up to contentColumn; two columns of at
// least twoColumnMinimum and at most twoColumnMaximum each where both fit; the History details pane
// takes historyDetailsShare percent of the list page up to historyDetailsMaximum.
constexpr int contentColumn = 880, twoColumnMinimum = 600, twoColumnMaximum = 760;
constexpr int historyDetailsShare = 30, historyDetailsMaximum = 560;
}
// Type sizes and minimum line boxes in logical pixels.
namespace Type {
constexpr int caption = 12, metadata = caption, micro = caption, maskBadge = 12;
constexpr int body = 14, label = 14, section = 16, page = 22, compactPage = 20, technical = 13, display = 28;
constexpr int captionLine = 16, bodyLine = 20, sectionLine = 22, pageLine = 28;
constexpr int sectionAbove = 24, sectionBelow = 8;
}
enum class Space { xs = 4, s = 8, m = 12, l = 16, xl = 24, xxl = 32 };
// Decorative gaps and insets follow text only up to 1.15x; line boxes and
// control heights keep following the full font scale through scaled().
int space(Space);
int lineHeight(int pixels);
// Families registered by Fonts::load (IBM Plex) in processes that bundle them;
// the system families elsewhere.
QString uiFamily();
QString monoFamily();
void setFamilies(const QString& ui, const QString& mono);
QFont font(int pixels = Type::body, bool strong = false);
QFont labelFont(bool selected = false);
QFont monoFont(int pixels = Type::metadata);
// The desktop text size against the design's 14 px body (1 to 2); type and
// control heights scale with it. See Ui.cpp.
void setDesktopFont(const QFont&);
qreal textScale();
int scaled(int pixels);
// A glyph in the active scheme's icon colours. QIcon users repaint it in the
// new colours after a scheme switch (#60); a pixmap taken from it does not.
QIcon icon(const QString& name);
// A glyph in a fixed colour: tray tints, glyphs drawn on the accent.
QIcon icon(const QString& name,const QColor& color,int percent=-1,int recording=0);
// One tray frame, for the Qt tray. Never cached: seasonal and progress frames come and go.
QIcon trayIcon(const IconArt::TrayIcon& icon);
}

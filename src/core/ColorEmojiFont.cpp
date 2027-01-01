#include "ColorEmojiFont.h"
#include <QFontInfo>
#include <QRawFont>

namespace putgd {
namespace {
QString colorEmojiFamily() {
    static const QString cached = []() -> QString {
        const QFont probe(QStringLiteral("emoji"));
        const auto family = QFontInfo(probe).family();
        if (family.isEmpty()) return {};
        const auto raw = QRawFont::fromFont(probe);
        if (!raw.isValid()) return {};
        const bool picture = !raw.fontTable("CBLC").isEmpty() || !raw.fontTable("CPAL").isEmpty()
            || !raw.fontTable("sbix").isEmpty() || !raw.fontTable("SVG ").isEmpty()
            || (raw.fontTable("loca").isEmpty() && raw.fontTable("CFF ").isEmpty() && raw.fontTable("CFF2").isEmpty());
        return picture ? family : QString();
    }();
    return cached;
}
}
QFont withColorEmoji(QFont font) {
    const auto emoji = colorEmojiFamily();
    if (emoji.isEmpty()) return font;
    const auto primary = QFontInfo(font).family();
    auto families = font.families();
    if (families.isEmpty() && !font.family().isEmpty()) families.append(font.family());
    if (!primary.isEmpty() && !families.contains(primary)) families.append(primary);
    if (!families.contains(emoji)) families.append(emoji);
    if (!families.isEmpty()) font.setFamilies(families);
    return font;
}
}

#pragma once
#include <QFont>

namespace putgd {
// Places the system color emoji family behind the font's primary family so
// emoji do not fall through to Fontconfig symbol fonts.
QFont withColorEmoji(QFont);
}

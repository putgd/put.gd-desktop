#include "ByteSize.h"
#include "Strings.h"
#include "putgd/strings/core.h"
#include <cmath>
#include <limits>

namespace putgd::ByteSize {
QString summary(qint64 bytes) {
    const auto unit = bytes >= GiB ? GiB : MiB;
    auto whole = bytes / unit;
    auto hundredths = ((bytes % unit) * 100 + unit / 2) / unit;
    if (bytes > 0 && !whole && !hundredths) return strings::core::byte_size::under_hundredth_mb();
    if (hundredths == 100) {
        ++whole;
        hundredths = 0;
    }
    QString result = QString::number(whole);
    if (hundredths) {
        auto fraction = QString::number(hundredths).rightJustified(2, '0');
        while (fraction.endsWith('0')) fraction.chop(1);
        result += '.' + fraction;
    }
    return unit == GiB ? strings::core::byte_size::gb(result) : strings::core::byte_size::mb(result);
}

QString fileSummary(qint64 bytes) {
    if (bytes <= 0) return strings::core::byte_size::zero_kb();
    if (bytes <= 102) return strings::core::byte_size::under_tenth_kb();
    if (bytes < MiB) return strings::core::byte_size::kb(QString::number(double(bytes) / 1024, 'f', bytes < 10 * 1024 ? 1 : 0));
    return summary(bytes);
}

QString localized(qint64 bytes, int precision, const QLocale& locale) {
    if (bytes <= 0) return strings::core::byte_size::zero_kb();
    if (bytes <= 102) return strings::core::byte_size::under_tenth_kb();
    // The unit comes from whole powers of 1024; qint64 tops out below 8 EB.
    int unit = 0;
    for (qint64 scale = MiB; unit < 5 && bytes >= scale; scale *= 1024) {
        ++unit;
        if (scale > std::numeric_limits<qint64>::max() / 1024) break;
    }
    const double value = double(bytes) / std::pow(1024.0, unit + 1);
    const auto amount = locale.toString(value, 'f', precision);
    switch (unit) {
    case 0: return strings::core::byte_size::kb(amount);
    case 1: return strings::core::byte_size::mb(amount);
    case 2: return strings::core::byte_size::gb(amount);
    case 3: return strings::core::byte_size::tb(amount);
    case 4: return strings::core::byte_size::pb(amount);
    default: return strings::core::byte_size::eb(amount);
    }
}

QString admissionLimit(qint64 bytes) {
    // Rounded up for space requirements, but no space is still none.
    if (bytes <= 0) return strings::core::byte_size::zero_mb();
    constexpr double mib = 1024.0 * 1024, gib = mib * 1024, tib = gib * 1024;
    if (bytes >= tib) return strings::core::byte_size::tb(QString::number(bytes / tib, 'f', 1));
    if (bytes >= gib) return strings::core::byte_size::gb(QString::number(bytes / gib, 'f', 1));
    return strings::core::byte_size::mb(QString::number(qMax(1.0, std::ceil(bytes / mib)), 'f', 0));
}
}

// The catalog's size params. Here rather than in Strings.cpp, so a program that uses only the text
// lookup needs neither this file nor the catalog's core texts.
QString putgd::strings::detail::size(qint64 bytes) {
    return ByteSize::fileSummary(bytes);
}

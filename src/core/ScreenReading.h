#pragma once
#include "ClipboardPayload.h"
#include <QColor>
#include <QJsonArray>
#include <QJsonDocument>
#include <cmath>
#include <algorithm>

namespace putgd::screen {
inline bool validMode(const QString& mode) {
    return mode == "hex" || mode == "rgb" || mode == "hsl" || mode == "ruler" || mode == "window";
}
inline QString colorText(QColor color, const QString& mode) {
    if (mode == "rgb")
        return QStringLiteral("rgb(%1, %2, %3)").arg(color.red()).arg(color.green()).arg(color.blue());
    if (mode == "hsl") {
        // Use the same 8-bit conversion and rounding as the Shell preview.
        const int r = color.red(), g = color.green(), b = color.blue();
        const int hi = std::max({r,g,b}), lo = std::min({r,g,b});
        const double d = hi - lo;
        const double hue = !d ? 0 : hi == r ? (g-b)/d : hi == g ? 2+(b-r)/d : 4+(r-g)/d;
        const double saturation = d ? d/(255-std::abs(hi+lo-255)) : 0;
        return QStringLiteral("hsl(%1, %2%, %3%)").arg(qRound(360+60*hue) % 360)
            .arg(qRound(100*saturation)).arg(qRound((hi+lo)*100./510));
    }
    return color.name().toUpper();
}

// Only numbers cross the helper boundary. Never accept arbitrary clipboard text.
// One or two coordinate pairs in output pixels and/or logical desktop pixels.
inline bool valid(const QJsonObject& reading, const QString& mode) {
    if (mode == "window") return reading.size() == 1 && reading["window"].toInt(-1) >= 0;
    const bool ruler = mode == "ruler";
    if (!validMode(mode) || (!reading.contains("pixels") && !reading.contains("logical"))) return false;
    if (!ruler && (reading["rgb"].toInt(-1) < 0 || reading["rgb"].toInt() > 0xffffff)) return false;
    for (auto it = reading.begin(); it != reading.end(); ++it) {
        if (!ruler && it.key() == "rgb") continue;
        if (it.key() != "pixels" && it.key() != "logical") return false;
        const auto points = it.value().toArray();
        if (points.size() != (ruler ? 4 : 2)) return false;
        for (const auto& n : points)
            if (std::abs(n.toDouble(1e9)) > 10000000 || n.toDouble() != n.toInt()) return false;
    }
    return true;
}
inline PayloadResult payload(const QJsonObject& reading) {
    ClipboardPayload data;
    data.kind = "screen";
    data.bytes = QJsonDocument(reading).toJson(QJsonDocument::Compact);
    return {std::move(data), {}};
}
QJsonObject details(const QJsonObject& reading, const QString& mode, QStringList* lines = nullptr);
// What the open tool says to do next. held: the ruler's first point is down.
QString hint(const QString& mode, bool held);
}

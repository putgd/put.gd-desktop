#pragma once
#include "ClipboardPayload.h"
#include "putgd/strings/core.h"
#include <QColor>
#include <QJsonArray>
#include <QJsonDocument>
#include <cmath>
#include <algorithm>

namespace putgd::screen {
namespace labels = strings::core::screen_tools;
inline bool validMode(const QString& mode) {
    return mode == "hex" || mode == "rgb" || mode == "hsl" || mode == "ruler";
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
inline QJsonObject details(const QJsonObject& reading, const QString& mode, QStringList* lines = nullptr) {
    QJsonObject result;
    if (mode != "ruler") {
        result["value"] = colorText(QColor::fromRgb(reading["rgb"].toInt()), mode);
        if (lines) *lines << result["value"].toString();
    }
    for (const auto& key : QStringList{"pixels", "logical"}) {
        const auto points = reading[key].toArray();
        if (points.isEmpty()) continue;
        const auto unit = key == "pixels" ? labels::pixels() : labels::logical();
        const int x = points[0].toInt(), y = points[1].toInt();
        QJsonObject data{{"x", x}, {"y", y}};
        if (mode == "ruler") {
            const int endX = points[2].toInt(), endY = points[3].toInt();
            const int w = std::abs(endX - x), h = std::abs(endY - y);
            const double length = std::hypot(w, h);
            data["endX"] = endX;
            data["endY"] = endY;
            data["width"] = w;
            data["height"] = h;
            data["diagonal"] = length;
            const auto dimensions = labels::dimensions(w, h, unit);
            if (!result.contains("value")) result["value"] = dimensions;
            if (lines) *lines << dimensions << labels::diagonal(QString::number(length, 'f', 2), unit)
                              << labels::endpoints(x, y, endX, endY, unit);
        } else if (lines) *lines << labels::position(x, y, unit);
        result[key] = data;
    }
    return result;
}
}

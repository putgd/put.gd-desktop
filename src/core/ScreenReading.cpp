#include "ScreenReading.h"
#include "putgd/strings/core.h"

namespace putgd::screen {
namespace labels = strings::core::screen_tools;
QJsonObject details(const QJsonObject& reading, const QString& mode, QStringList* lines) {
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

QString hint(const QString& mode, bool held) {
    return mode == "window" ? labels::window_hint() : mode != "ruler" ? labels::pick_hint() : held ? labels::copy_hint() : labels::drag_hint();
}
}

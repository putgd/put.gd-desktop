#pragma once
#include <QList>
#include <QRect>
#include <QSize>
#include <QString>
#include <QStringList>
#include <algorithm>
#include <cmath>

namespace putgd::record {
// One area of GNOME's desktop and the monitors that show it.
struct MutterDisplay {
    QRect area;          // in Mutter's desktop units, as RecordArea takes them
    float scale = 1.0F;  // stream pixels per desktop unit; 1 where the desktop units are pixels already
    QStringList connectors;
};

// `mode` is the monitor's size in pixels before it is turned. With a desktop laid out in physical pixels Mutter
// leaves the area unscaled, whatever scale the monitor has.
inline MutterDisplay mutterDisplay(QPoint at, QSize mode, double scale, bool turned, bool physicalLayout, const QStringList& connectors) {
    if (turned) mode.transpose();
    const float used = physicalLayout || !(scale > 0) ? 1.0F : float(scale);
    return {QRect(at, QSize(int(std::lround(float(mode.width()) / used)), int(std::lround(float(mode.height()) / used)))), used, connectors};
}

// The size of the frames Mutter sends for an area: the highest scale of the displays it touches, rounded as Mutter
// rounds it (calculate_scale() and get_specs() in meta-screen-cast-area-stream*.c). A monitor is its whole area.
// Empty when the area touches no display.
inline QSize mutterStreamSize(const QRect& area, const QList<MutterDisplay>& displays) {
    float scale = 0;
    for (const auto& display : displays)
        if (display.area.intersects(area)) scale = std::max(scale, display.scale);
    if (area.isEmpty() || !(scale > 0)) return {};
    return {int(std::lround(float(area.width()) * scale)), int(std::lround(float(area.height()) * scale))};
}
inline QSize mutterStreamSize(const QString& connector, const QList<MutterDisplay>& displays) {
    for (const auto& display : displays)
        if (display.connectors.contains(connector)) return mutterStreamSize(display.area, {display});
    return {};
}
}

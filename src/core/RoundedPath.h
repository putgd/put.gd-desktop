#pragma once
#include <QPainterPath>
#include <QRectF>

namespace putgd::geometry {
enum Corner : unsigned { TopLeft = 1, TopRight = 2, BottomRight = 4, BottomLeft = 8, LeftCorners = TopLeft | BottomLeft, RightCorners = TopRight | BottomRight, TopCorners = TopLeft | TopRight, BottomCorners = BottomLeft | BottomRight, AllCorners = 15 };
// The corner profile: 0 is a circular arc; above 0 the curvature eases in
// along the straight edge (continuous curvature, a "squircle"), using up to
// (1 + smoothing) x radius of each side. Small boxes fall back towards an arc.
inline constexpr qreal cornerSmoothing = 0.6;
// The outline of a box with rounded corners. Geometry only: no device-pixel
// snapping, so it also serves IconArt's 24-unit glyphs.
QPainterPath roundedPath(const QRectF& rect, qreal radius, unsigned corners = AllCorners, qreal smoothing = cornerSmoothing);
}

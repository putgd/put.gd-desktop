#include "RoundedBox.h"
#include <QPainter>
#include <QTransform>
#include <algorithm>
#include <cmath>

namespace putgd::Ui {
QRectF pixelSnapped(const QPainter* painter, const QRectF& rect) {
    if (!painter) return rect;
    const QTransform& t = painter->deviceTransform();
    if (t.type() > QTransform::TxScale) return rect;
    bool invertible = false;
    const QTransform back = t.inverted(&invertible);
    if (!invertible) return rect;
    const QRectF device = t.mapRect(rect);
    const QRectF snapped(QPointF(std::round(device.left()), std::round(device.top())), QPointF(std::round(device.right()), std::round(device.bottom())));
    return back.mapRect(snapped);
}

namespace {
// The painter's device pixels per logical pixel, along x and y.
QPointF deviceScale(const QPainter* painter) {
    const QTransform& t = painter->deviceTransform();
    if (t.type() > QTransform::TxScale) return {1, 1};
    return {std::abs(t.m11()) > 0 ? std::abs(t.m11()) : 1, std::abs(t.m22()) > 0 ? std::abs(t.m22()) : 1};
}
}

QPainterPath roundedClip(const QPainter* painter, const QRectF& bounds, qreal radius, unsigned corners) {
    return roundedPath(pixelSnapped(painter, bounds), radius, corners);
}

void paintRoundedBox(QPainter* p, const QRectF& bounds, const QColor& fill, const QColor& stroke, qreal radius, qreal strokeWidth, unsigned corners) {
    if (!p || bounds.isEmpty()) return;
    const QRectF box = pixelSnapped(p, bounds);
    if (box.isEmpty()) return;
    p->save();
    p->setRenderHint(QPainter::Antialiasing);
    p->setPen(Qt::NoPen);
    const QPainterPath outer = roundedPath(box, radius, corners);
    const bool stroked = stroke.isValid() && stroke.alpha() > 0 && strokeWidth > 0;
    // A whole number of device pixels, so straight edges stay crisp.
    const QPointF scale = deviceScale(p);
    const qreal devicePixels = std::max<qreal>(1, std::round(strokeWidth * std::min(scale.x(), scale.y())));
    const qreal wx = devicePixels / scale.x(), wy = devicePixels / scale.y();
    if (fill.isValid() && fill.alpha() > 0) {
        p->setBrush(fill);
        // Under an outline the fill stops halfway into the ring: the ring covers its edge, and
        // the fill's colour doesn't tint the ring's antialiased outer pixels.
        p->drawPath(stroked ? roundedPath(box.adjusted(wx / 2, wy / 2, -wx / 2, -wy / 2), innerRadius(radius, std::max(wx, wy) / 2), corners) : outer);
    }
    if (stroked) {
        const QRectF inner = box.adjusted(wx, wy, -wx, -wy);
        QPainterPath ring = outer;
        if (!inner.isEmpty()) {
            ring.addPath(roundedPath(inner, innerRadius(radius, std::max(wx, wy)), corners));
            ring.setFillRule(Qt::OddEvenFill);
        }
        p->setBrush(stroke);
        p->drawPath(ring);
    }
    p->restore();
}
}

#pragma once
// Which part of the frames that arrive is recorded. A screen cast says its size in desktop units; the frames
// come in the display's own pixels, 1170x630 for 780x420 at 150 % (#4553).
#include <QRect>
#include <QSize>
#include <cmath>

namespace putgd::record {

// WANTED is a part of a stream of STATED size, or the whole stream when invalid. The same part of a frame of
// ARRIVED size, with an even width and height, which 4:2:0 encoders need.
inline QRect streamCrop(const QSize& arrived, const QSize& stated, const QRect& wanted) {
    QRect crop(QPoint(0, 0), arrived);
    if (wanted.isValid() && !stated.isEmpty()) {
        const double x = double(arrived.width()) / stated.width(), y = double(arrived.height()) / stated.height();
        const QPoint from(int(std::lround(wanted.x() * x)), int(std::lround(wanted.y() * y)));
        crop = crop.intersected(QRect(from, QSize(int(std::lround(wanted.width() * x)), int(std::lround(wanted.height() * y)))));
    }
    crop.setWidth(crop.width() & ~1);
    crop.setHeight(crop.height() & ~1);
    return crop;
}

} // namespace putgd::record

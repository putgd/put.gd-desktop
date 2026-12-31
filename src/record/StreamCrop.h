#pragma once
// Which part of the frames that arrive is recorded. A screen cast says its size in desktop units; the frames
// come in the display's own pixels, 1170x630 for 780x420 at 150 % (#4553).
#include <QRect>
#include <QSize>
#include <algorithm>
#include <cmath>
#include <cstring>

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

// GNOME draws a recorded window at the next whole scale of its display, but SAID, its place in the frame, has the
// size at the scale the app draws at: 1092 wide for 1456 at 150 % (#4562). The frame shows the real size: outside
// the window every byte is zero, and in it, even where it is black, the fourth byte of a pixel is not.
// PIXELS are FRAME.height() rows of 4-byte pixels, STRIDE bytes apart. Rows and columns are sampled, and half of
// them have to agree, so a mouse pointer over the window's edge doesn't count.
inline QRect drawnWindow(const uchar* pixels, qsizetype stride, const QSize& frame, const QRect& said) {
    constexpr int step = 8;
    const QRect inside = said.intersected(QRect(QPoint(0, 0), frame));
    if (inside.isEmpty()) return said;
    const auto drawn = [&](int x, int y) { quint32 pixel; std::memcpy(&pixel, pixels + y * stride + qsizetype(x) * 4, 4); return pixel != 0; };
    const int rows = (inside.height() + step - 1) / step, columns = (inside.width() + step - 1) / step;
    const auto columnDrawn = [&](int x) { int n = 0; for (int y = inside.top(); y <= inside.bottom(); y += step) n += drawn(x, y); return n * 2 > rows; };
    const auto rowDrawn = [&](int y) { int n = 0; for (int x = inside.left(); x <= inside.right(); x += step) n += drawn(x, y); return n * 2 > columns; };
    // The last drawn line after FROM. A window has no gaps, so a few looks are enough for each frame.
    const auto last = [](int from, int to, const auto& lineDrawn) {
        while (from < to) {
            const int middle = to - (to - from) / 2;
            if (lineDrawn(middle)) from = middle; else to = middle - 1;
        }
        return from;
    };
    const QPoint edge(last(inside.right(), frame.width() - 1, columnDrawn), last(inside.bottom(), frame.height() - 1, rowDrawn));
    if (edge == inside.bottomRight()) return said;
    // A shadow's faint end is zero too, more of it while the window has no focus, and the same on both sides. With
    // it the size stays the same, or the picture would zoom at each change of focus.
    int faint = 0;
    while (faint < inside.width() / 4 && !columnDrawn(inside.left() + faint)) ++faint;
    const double larger = double(edge.x() + 1 - inside.left() + faint) / inside.width();
    const QSize size(int(std::lround(inside.width() * larger)), int(std::lround(inside.height() * larger)));
    return QRect(inside.topLeft(), size).united(QRect(inside.topLeft(), edge)).intersected(QRect(QPoint(0, 0), frame));
}

} // namespace putgd::record

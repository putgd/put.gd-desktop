#pragma once
#include "RegionSelection.h"
#include <QCursor>
#include <QtMath>
#include "core/ScreenReading.h"

namespace putgd {
// Transient state shared by the frozen X11 and layer-shell selectors. Keep the
// pointer in desktop space and the sample in the original output's pixel grid.
class ScreenTool {
public:
    explicit ScreenTool(const QList<CaptureFrame>& frames) : frames_(frames) {}
    // windows, for mode "window" only, front to back: [x, y, width, height, offered] on the desktop.
    // One that isn't offered still covers those behind it.
    void start(const QString& mode, QPointF pointer, const QJsonArray& windows = {}) {
        mode_ = mode;
        windows_ = windows;
        if (active() && !move(pointer) && !frames_.isEmpty()) move(frames_.first().logicalRect.center());
    }
    bool active() const { return !mode_.isEmpty(); }
    bool ruler() const { return mode_ == "ruler"; }
    bool window() const { return mode_ == "window"; }
    bool move(QPointF p, bool fromKey = false) {
        if (held_) return false;
        // A click at the stationary pointer accepts keyboard nudges, even
        // when an arrow has moved the sample onto a neighbouring output.
        if (!fromKey && output_ >= 0 && pointer_ == p) return true;
        for (int i = 0; i < frames_.size(); ++i) {
            const auto& f = frames_[i];
            const auto r = f.logicalRect;
            if (p.x() < r.left() || p.x() >= r.right() || p.y() < r.top() || p.y() >= r.bottom() || f.pixels.isNull()) continue;
            if (!fromKey) pointer_ = p;
            output_ = i;
            pixel_ = {qMin(f.pixels.width() - 1, qFloor((p.x() - r.x()) * f.pixels.width() / r.width())),
                      qMin(f.pixels.height() - 1, qFloor((p.y() - r.y()) * f.pixels.height() / r.height()))};
            refresh();
            return true;
        }
        return false;
    }
    void press(QPointF p) {
        const bool wasHeld = held_;
        held_ = false;
        if (!move(p)) {
            held_ = wasHeld;
            return;
        }
        if (ruler()) {
            origin_ = logical();
            first_ = output_;
            refresh();
        }
    }
    bool release(QPointF p) {
        if (!ruler()) return move(p) && !reading_.isEmpty();
        // A grab can end in the gap between displays. Hold the last
        // visible endpoint until a new drag starts on an actual display.
        move(p);
        held_ = first_ >= 0;
        refresh();
        return false;
    }
    RegionKeyAction key(const QKeyEvent& e) {
        if (e.key() == Qt::Key_Escape) return RegionKeyAction::Cancel;
        if (output_ < 0) return RegionKeyAction::Ignore;
        if (e.key() == Qt::Key_Return || e.key() == Qt::Key_Enter || e.matches(QKeySequence::Copy))
            return reading_.isEmpty() ? RegionKeyAction::Ignore : RegionKeyAction::Accept;
        if (ruler() || window()) return RegionKeyAction::Ignore;
        QPoint step;
        switch (e.key()) {
        case Qt::Key_Left: step = {-1, 0}; break;
        case Qt::Key_Right: step = {1, 0}; break;
        case Qt::Key_Up: step = {0, -1}; break;
        case Qt::Key_Down: step = {0, 1}; break;
        default: return RegionKeyAction::Ignore;
        }
        const auto& f = frames_[output_];
        const auto next = pixel_ + step;
        if (f.pixels.valid(next)) {
            pixel_ = next;
            refresh();
        } else {
            // Enter the first pixel across the seam regardless of its density.
            auto target = center();
            const auto r = f.logicalRect;
            if (step.x()) target.setX(step.x() < 0 ? r.left() - 0.001 : r.right());
            if (step.y()) target.setY(step.y() < 0 ? r.top() - 0.001 : r.bottom());
            move(target, true);
        }
        return RegionKeyAction::Change;
    }
    QJsonObject reading() const { return reading_; }
    QString description() const { return lines_.join('\n'); }

    // Geometry and paint use the same boxes, so old marks are fully erased.
    QRegion draw(int index, const QRect& bounds, const QFontMetrics& metrics, QPainter* painter = nullptr) const {
        if (output_ < 0) return {};
        const auto offset = frames_[index].logicalRect.topLeft();
        const auto point = (center() - offset).toPoint();
        QRegion area;
        if (ruler() && first_ >= 0) {
            const auto start = (QPointF(origin_) - offset).toPoint();
            area += QRect(start, point).normalized().adjusted(-5,-5,5,5);
            if (painter) {
                painter->save();
                painter->setRenderHint(QPainter::Antialiasing);
                for (int width : {3, 1}) {
                    painter->setPen(QPen(width == 3 ? Qt::black : Qt::white, width));
                    painter->drawLine(start, point);
                    painter->drawEllipse(start, 3, 3);
                    painter->drawEllipse(point, 3, 3);
                }
                painter->restore();
            }
        }
        if (window() && !reading_.isEmpty()) {
            const QRect box = windowRect(reading_["window"].toInt()).translated(-offset.toPoint());
            area += QRegion(box) - box.adjusted(6,6,-6,-6);
            if (painter) {
                // The windows under it don't follow put.gd's theme: light on black shows on any of them.
                const auto accent = Theme::palette(Theme::Scheme::Dark).accent;
                for (int width : {6, 4}) {
                    painter->setPen(QPen(width == 6 ? Qt::black : accent, width, Qt::SolidLine, Qt::SquareCap, Qt::MiterJoin));
                    painter->drawRect(box.adjusted(3,3,-3,-3));
                }
            }
        }
        if (index != output_) return area.intersected(bounds);
        constexpr int pad = 12, gap = 20, cell = 12, side = cell * 9;
        int width = window() ? 0 : side + 80;
        for (const auto& line : lines_) width = qMax(width, metrics.horizontalAdvance(line));
        width += 2 * pad;
        const int height = 2 * pad + lines_.size() * metrics.height() + (picker() ? side + pad : 0);
        const auto place = [gap](int pos, int size, int extent) {
            return qBound(0, pos + gap + size <= extent ? pos + gap : pos - gap - size, qMax(0, extent-size));
        };
        const QRect panel(place(point.x(),width,bounds.width()),place(point.y(),height,bounds.height()),width,height);
        area += panel.adjusted(-1,-1,1,1);
        if (picker()) area += QRect(point-QPoint(5,5),QSize(11,11));
        if (painter) {
            auto& p = *painter;
            const auto& colors = Theme::current();
            Ui::paintRoundedBox(&p,panel,colors.surfaceRaised);
            int y = panel.top()+pad;
            if (picker()) {
                const auto& image = frames_[output_].pixels;
                const QRect grid(panel.center().x()-side/2,y,side,side);
                p.setRenderHint(QPainter::SmoothPixmapTransform,false);
                p.drawImage(grid,image,QRect(pixel_-QPoint(4,4),QSize(9,9)));
                const QRect target(grid.topLeft()+QPoint(4*cell,4*cell),QSize(cell,cell));
                for (int stroke : {3,1}) {
                    p.setPen(QPen(stroke == 3 ? Qt::black : Qt::white,stroke));
                    p.drawRect(target);
                    p.drawRect(QRect(point-QPoint(3,3),QSize(6,6)));
                }
                Ui::paintRoundedBox(&p,QRect(grid.right()+pad,y,24,side),image.pixelColor(pixel_),colors.text);
                y += side+pad;
            }
            p.setPen(colors.text);
            for (const auto& line : lines_) {
                p.drawText(QRect(panel.left(),y,width,metrics.height()),Qt::AlignCenter,line);
                y += metrics.height();
            }
        }
        return area.intersected(bounds);
    }
private:
    // The magnifier and its swatch belong to the color picker.
    bool picker() const { return !ruler() && !window(); }
    QRect windowRect(int i) const {
        const auto w = windows_.at(i).toArray();
        return {w[0].toInt(), w[1].toInt(), w[2].toInt(), w[3].toInt()};
    }
    QPoint logical() const { return {qFloor(pointer_.x()), qFloor(pointer_.y())}; }
    QPointF center() const {
        if (!picker()) return logical();
        const auto& f = frames_[output_];
        return f.logicalRect.topLeft() + QPointF((pixel_.x()+0.5)*f.logicalRect.width()/f.pixels.width(),
                                                  (pixel_.y()+0.5)*f.logicalRect.height()/f.pixels.height());
    }
    void refresh() {
        const auto& f = frames_[output_];
        const auto r = f.logicalRect;
        const bool scaled = r.size() != QSizeF(f.pixels.size());
        reading_ = {};
        lines_.clear();
        if (window()) {
            for (int i = 0; i < windows_.size(); ++i)
                if (windowRect(i).contains(logical())) {
                    if (windows_.at(i)[4].toBool()) reading_["window"] = i;
                    break;
                }
        } else if (!ruler()) {
            reading_["rgb"] = int(f.pixels.pixelColor(pixel_).rgb() & 0xffffff);
            reading_["pixels"] = QJsonArray{pixel_.x(),pixel_.y()};
            if (scaled || frames_.size()>1) reading_["logical"] = QJsonArray{qFloor(center().x()),qFloor(center().y())};
        } else if (first_ >= 0) {
            const auto end = logical();
            const auto& start = frames_[first_];
            const bool single = first_ == output_;
            if (single || qFuzzyCompare(start.density,f.density)) {
                // Match regionOutputSize, including outward rounding. A zero
                // span stays zero for a horizontal or vertical measurement.
                const auto edge = [](int a, int b, qreal base, qreal scale) {
                    const qreal v = (a-base)*scale;
                    return a > b ? qCeil(v) : qFloor(v);
                };
                const qreal x = single ? r.x() : 0, y = single ? r.y() : 0;
                const qreal sx = single ? f.pixels.width()/r.width() : f.density;
                const qreal sy = single ? f.pixels.height()/r.height() : f.density;
                reading_["pixels"] = QJsonArray{edge(origin_.x(),end.x(),x,sx),edge(origin_.y(),end.y(),y,sy),
                                                edge(end.x(),origin_.x(),x,sx),edge(end.y(),origin_.y(),y,sy)};
            }
            if (!single || scaled || frames_.size()>1)
                reading_["logical"] = QJsonArray{origin_.x(),origin_.y(),end.x(),end.y()};
        }
        if (!reading_.isEmpty() && !window()) screen::details(reading_,mode_,&lines_);
        lines_ << screen::hint(mode_, held_);
    }
    const QList<CaptureFrame>& frames_;
    QString mode_;
    QJsonArray windows_;
    int first_ = -1, output_ = -1;
    bool held_ = false;
    QPointF pointer_;
    QPoint origin_, pixel_;
    QJsonObject reading_;
    QStringList lines_;
};
}

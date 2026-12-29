#pragma once

#include "Ui.h"
#include <QDialog>
#include <QPainter>
#include <QVBoxLayout>

namespace putgd::Ui {

// A resizable document viewer with the same frame and content insets for
// images, QR codes and technical receipts. The desktop owns native borders.
class ViewerDialog : public QDialog { // dialog-frame: resizable document, not a confirmation
public:
    ViewerDialog(QWidget* parent, const QString& title);

    QVBoxLayout* contentLayout() const { return content_; }
    WindowHeader* header() const { return header_; }

protected:
    void paintEvent(QPaintEvent* event) override {
        QDialog::paintEvent(event);
        if (!WindowHeader::customFrame()) return;
        QPainter painter(this);
        painter.setPen(Theme::current().borderStrong);
        painter.drawRect(rect().adjusted(0, 0, -1, -1));
    }

private:
    QVBoxLayout* content_;
    WindowHeader* header_;
};
} // namespace putgd::Ui

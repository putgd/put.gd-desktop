#include "ViewerDialog.h"
#include "putgd/strings/core.h"

namespace putgd::Ui {
ViewerDialog::ViewerDialog(QWidget* parent, const QString& title) : QDialog(parent) {
    setWindowTitle(strings::core::window::title(title));
    styleWindow(*this);
    auto* frame = new QVBoxLayout(this);
    const int edge = WindowHeader::customFrame() ? 1 : 0;
    frame->setContentsMargins(edge, edge, edge, edge);
    frame->setSpacing(0);
    header_ = WindowHeader::install(this, frame, nullptr, WindowHeader::Density::Compact);
    header_->setDocument(title);
    content_ = new QVBoxLayout;
    const int pad = space(Space::l);
    content_->setContentsMargins(pad, pad, pad, pad);
    content_->setSpacing(space(Space::m));
    frame->addLayout(content_, 1);
}
} // namespace putgd::Ui

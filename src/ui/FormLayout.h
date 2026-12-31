#pragma once
#include <QFormLayout>
#include <QList>
#include <QWidget>

namespace putgd::Ui {
#if QT_VERSION < QT_VERSION_CHECK(6, 4, 3)
// Use this for a form whose rows are shown and hidden. Until 6.4.3, Qt never clears a hidden row's place in the form. The row
// still writes its height there, over the shown row that has the place now, and that row and the next are drawn on top of each
// other (#4470). Taken out and put back, a hidden row has no place until it is shown.
class FormLayout : public QFormLayout {
public:
    using QFormLayout::QFormLayout;
    QSize sizeHint() const override { forgetHiddenRows(); return QFormLayout::sizeHint(); }
    QSize minimumSize() const override { forgetHiddenRows(); return QFormLayout::minimumSize(); }
    bool hasHeightForWidth() const override { forgetHiddenRows(); return QFormLayout::hasHeightForWidth(); }
    int heightForWidth(int width) const override { forgetHiddenRows(); return QFormLayout::heightForWidth(width); }
    void setGeometry(const QRect& rect) override { forgetHiddenRows(); QFormLayout::setGeometry(rect); }
private:
    QList<const QWidget*> hidden_;
    // A widget of the row when all of the row is hidden. A row that holds a layout is left as it is.
    const QWidget* hiddenRow(int row) const {
        const QWidget* found = nullptr;
        for (const auto role : {LabelRole, FieldRole}) {
            auto* item = itemAt(row, role);
            if (!item) continue;
            found = item->widget();
            if (!found || !found->isHidden()) return nullptr;
        }
        return found;
    }
    // Qt asks for the sizes often, so nothing happens here until a row was shown or hidden.
    void forgetHiddenRows() const {
        qsizetype count = 0;
        bool same = true;
        for (int row = 0; row < rowCount(); ++row)
            if (const auto* widget = hiddenRow(row)) {
                same = same && count < hidden_.size() && hidden_.at(count) == widget;
                ++count;
            }
        if (same && count == hidden_.size()) return;
        auto* form = const_cast<FormLayout*>(this);
        QList<const QWidget*> hidden;
        for (int row = 0; row < rowCount(); ++row)
            if (const auto* widget = hiddenRow(row)) {
                hidden.append(widget);
                if (hidden_.contains(widget)) continue;
                for (const auto role : {LabelRole, itemAt(row, SpanningRole) ? SpanningRole : FieldRole})
                    if (auto* item = itemAt(row, role)) form->setItem(row, role, form->takeAt(indexOf(item)));
            }
        form->hidden_ = hidden;
        form->invalidate();
    }
};
#else
using FormLayout = QFormLayout;
#endif
}

#include "EditorWindow.h"
#include <QBuffer>
#include <QClipboard>
#include <QFile>
#include <QGuiApplication>
#include <QImageReader>
#include <QLabel>
#include <QMimeData>
#include <QThread>
#include <QTimer>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace putgd {
namespace {
namespace trLayer = strings::editor::layer;
constexpr qint64 maximumBytes = 64 * 1024 * 1024;

struct Layer {
    QImage image;
    bool excessive = false;
};

bool fits(const QSize& size) {
    return qint64(size.width()) * size.height() <= editor::EditDocument::maximumLayerPixels;
}

Layer readLayer(const QString& path, QByteArray bytes, QImage image) {
    if (image.isNull()) {
        QFile file;
        QBuffer buffer(&bytes);
        QIODevice* input = &buffer;
        if (path.isEmpty()) {
            if (bytes.size() > maximumBytes) return {{}, true};
            buffer.open(QIODevice::ReadOnly);
        } else {
            const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            if (fd < 0) return {};
            struct stat info {};
            if (::fstat(fd, &info) || !S_ISREG(info.st_mode) || !file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
                ::close(fd);
                return {};
            }
            if (info.st_size > maximumBytes) return {{}, true};
            input = &file;
        }
        const auto head = input->peek(8);
        const char* format = head.startsWith("\x89PNG\r\n\x1a\n") ? "png" : head.startsWith("\xff\xd8\xff") ? "jpeg" : nullptr;
        if (!format) return {};
        QImageReader reader(input, format);
        reader.setAutoDetectImageFormat(false);
        reader.setAutoTransform(true);
        const QSize size = reader.size();
        if (size.isEmpty() || reader.supportsAnimation()) return {};
        if (!fits(size)) return {{}, true};
        image = reader.read();
    }
    if (image.isNull()) return {};
    if (!fits(image.size())) return {{}, true};
    // Keep the editor's color conversion, then copy only pixels into the layer.
    return {editor::EditDocument(image).render()};
}
}

void EditorWindow::insertImage(const QJsonObject& command, TextDone done) {
    const auto fail = [this, done](const QString& code, const QString& message) {
        if (done) done({code, message, {}}, {});
        else setFailure(message);
    };
    const auto source = command["source"].toString();
    const auto path = command["path"].toString();
    const bool file = source == "file" && command.size() == 3 && path.startsWith('/') && !path.contains(QChar::Null);
    if (command["op"] != "insertImage" || (!file && !(source == "clipboard" && command.size() == 2)))
        return fail("edit_command_invalid", trLayer::usage());
    if (busy_ || inserting_ || savingCopy_ || copying_ || discard_ || doc_.inGesture() || canvas_->editingText() || canvas_->cropPending())
        return fail("editor_busy", trLayer::busy());

    inserting_ = true;
    saveFeedbackTimer_->stop();
    message_->setText(trLayer::loading());
    Ui::role(message_, "secondary");
    message_->show();
    placeDestination();
    QByteArray bytes;
    QImage image;
    if (!file) {
        // Obtain the clipboard offer on the GUI thread. Prefer encoded data so
        // an external image also passes the size check before decompression.
        const auto* mime = QGuiApplication::clipboard()->mimeData();
        if (mime && mime->hasFormat("image/png")) bytes = mime->data("image/png");
        else if (mime && mime->hasFormat("image/jpeg")) bytes = mime->data("image/jpeg");
        else if (mime && mime->hasImage()) image = qvariant_cast<QImage>(mime->imageData());
        if (bytes.isEmpty() && image.isNull()) {
            inserting_ = false;
            message_->hide();
            placeDestination();
            return fail("source_unsupported", trLayer::empty_clipboard());
        }
    }
    // The opening capture may have set a very small process-wide Qt limit.
    // Allow a 16-bit RGBA layer. readLayer checks dimensions before read().
    QImageReader::setAllocationLimit(int(editor::EditDocument::maximumLayerPixels * 8 / (1024 * 1024)) + 2);
    auto result = std::make_shared<Layer>();
    auto* thread = QThread::create([path, bytes, image, result] { *result = readLayer(path, bytes, image); });
    connect(thread, &QThread::finished, this, [this, result, done, fail] {
        inserting_ = false;
        if (busy_ || closing_) return;
        message_->hide();
        placeDestination();
        if (discard_ || doc_.inGesture() || canvas_->editingText() || canvas_->cropPending())
            return fail("editor_busy", trLayer::busy());
        if (result->excessive) return fail("input_excessive", trLayer::too_large());
        if (result->image.isNull()) return fail("source_unsupported", trLayer::unreadable());
        const auto id = doc_.insertImage(result->image);
        if (!id) return fail("input_excessive", trLayer::full());
        selectTool(editor::Tool::Select);
        canvas_->select(id);
        documentEdited();
        if (done) done({}, {{"created", QJsonArray{double(id)}}, {"state", editor::Commands::state(doc_)}});
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}
}

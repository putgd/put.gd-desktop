#include "EditorWindow.h"
#include "putgd/strings/editor.h"
#include "core/HelperFiles.h"
#include <QDialog>
#include <QFile>
#include <QImageReader>
#include <QLabel>
#include <QThread>
#include <QTimer>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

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

Layer readLayer(const QString& path, const std::shared_ptr<QFile>& staged, const QString& hash) {
    QFile local;
    QFile& file = staged ? *staged : local;
    if (staged) {
        if (hash.isEmpty() || helperfiles::digest(file, file.size()) != hash || !file.seek(0)) return {};
    } else {
        const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return {};
        struct stat info {};
        if (::fstat(fd, &info) || !S_ISREG(info.st_mode) || !file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
            ::close(fd);
            return {};
        }
        if (info.st_size > maximumBytes) return {{}, true};
    }
    const auto head = file.peek(8);
    const char* format = head.startsWith("\x89PNG\r\n\x1a\n") ? "png" : head.startsWith("\xff\xd8\xff") ? "jpeg" : nullptr;
    if (!format) return {};
    QImageReader reader(&file, format);
    reader.setAutoDetectImageFormat(false);
    reader.setAutoTransform(true);
    const QSize size = reader.size();
    if (size.isEmpty() || reader.supportsAnimation() || reader.imageCount() > 1) return {};
    if (!fits(size)) return {{}, true};
    const auto image = reader.read();
    if (image.isNull()) return {};
    if (!fits(image.size())) return {{}, true};
    // Keep the editor's color conversion, then copy only pixels into the layer.
    return {editor::EditDocument(image).render()};
}
}

bool EditorWindow::canInsert() const {
    return !busy_ && !inserting_ && !savingCopy_ && !copying_ && !discard_ && !doc_.inGesture()
        && !canvas_->editingText() && !canvas_->cropPending();
}

void EditorWindow::insertImage(const QJsonObject& command, TextDone done) {
    const auto source = command["source"].toString();
    const auto path = command["path"].toString();
    const bool file = source == "file" && command.size() == 3 && path.startsWith('/') && path.size() <= 4096 && !path.contains(QChar::Null);
    const auto fail = [this, &done](const QString& code, const QString& message) {
        if (done) done({code, message, {}}, {});
        else setFailure(message);
    };
    if (command["op"] != "insertImage" || (!file && !(source == "clipboard" && command.size() == 2)))
        return fail("edit_command_invalid", trLayer::usage());
    if (!canInsert()) return fail("editor_busy", trLayer::busy());
    inserting_ = true;
    insertDone_ = std::move(done);
    saveFeedbackTimer_->stop();
    message_->setText(trLayer::loading());
    Ui::role(message_, "secondary");
    message_->show();
    placeDestination();
    if (file) layerReady({}, path);
    else emit pasteRequested();
}

void EditorWindow::layerReady(Error error, const QString& path, std::shared_ptr<QFile> staged, const QString& hash) {
    if (error) {
        if (error.code == "source_unsupported") error.message = trLayer::empty_clipboard();
        finishInsert(error);
        return;
    }
    // The opening capture may have set a very small process-wide Qt limit.
    constexpr int needed = int(editor::EditDocument::maximumLayerPixels * 8 / (1024 * 1024)) + 2;
    if (QImageReader::allocationLimit() < needed) QImageReader::setAllocationLimit(needed);
    auto result = std::make_shared<Layer>();
    auto* thread = QThread::create([path, staged, hash, result] { *result = readLayer(path, staged, hash); });
    insertThread_ = thread;
    connect(thread, &QThread::finished, this, [this, result] {
        if (result->excessive) return finishInsert({"input_excessive", trLayer::too_large(), {}});
        if (result->image.isNull()) return finishInsert({"source_unsupported", trLayer::unreadable(), {}});
        finishInsert({}, result->image);
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

void EditorWindow::finishInsert(Error error, const QImage& image) {
    inserting_ = false;
    auto done = std::exchange(insertDone_, {});
    if (busy_ || closing_) return;
    message_->hide();
    placeDestination();
    if (!error && !canInsert()) error = {"editor_busy", trLayer::busy(), {}};
    const auto id = error ? 0 : doc_.insertImage(image);
    if (!id) {
        if (!error) error = {"input_excessive", trLayer::full(), {}};
        if (done) done(error, {});
        else setFailure(error.message);
        return;
    }
    selectTool(editor::Tool::Select);
    canvas_->select(id);
    documentEdited();
    if (done) done({}, {{"created", QJsonArray{double(id)}}, {"state", editor::Commands::state(doc_)}});
}
}

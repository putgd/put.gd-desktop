// put.gd's dialog component (src/ui/Dialog.h): the safe choice is the default
// and Escape's, and QR code saves default to Pictures/Home with sanitized names.
#include "ui/FileDialog.h"
#include "ui/QrCodeWindow.h"
#include "ui/Ui.h"
#include <QApplication>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QMessageBox>
#include <QPushButton>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTimer>
#include <QTest>
#include <memory>
#include <utility>
#include "fixtures/Waits.h"

using namespace putgd;

namespace {
template<class Dialog> Dialog* openDialog() {
    for (auto* widget : QApplication::topLevelWidgets())
        if (auto* dialog = qobject_cast<Dialog*>(widget); dialog && dialog->isVisible()) return dialog;
    return nullptr;
}
template<class Dialog> void pressInNext(int key) {
    auto* timer = new QTimer(qApp);
    timer->setInterval(10);
    QObject::connect(timer, &QTimer::timeout, timer, [timer, key] {
        auto* dialog = openDialog<Dialog>();
        if (!dialog) return;
        timer->deleteLater();
        auto* target = dialog->focusWidget() ? dialog->focusWidget() : static_cast<QWidget*>(dialog);
        QTest::keyClick(target, Qt::Key(key));
    });
    timer->start();
}
}

class DialogsTest : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { Ui::apply(*qApp); Ui::WindowHeader::setCustomFrameOverride(1); }
    void cleanupTestCase() { Ui::WindowHeader::setCustomFrameOverride(0); }

    void confirmationKeepsTheSafeChoiceOnEnterAndEscape() {
        QWidget parent;
        parent.show();
        for (const int key : {Qt::Key_Escape, Qt::Key_Return}) {
            pressInNext<QMessageBox>(key);
            QVERIFY2(!Ui::confirm(&parent, "Discard recording", "Discard this recording?\nDeletes it.", "Discard recording", true),
                     key == Qt::Key_Escape ? "Escape chose the action" : "Enter chose the action");
        }
        std::unique_ptr<QMessageBox> box(Ui::confirm(&parent, "Discard recording", "Discard this recording?\nDeletes it.", "Discard recording", "Keep reviewing", true));
        auto* action = box->findChild<QPushButton*>("confirmDiscard");
        auto* keep = box->button(QMessageBox::Cancel);
        QVERIFY(action && keep);
        QCOMPARE(box->defaultButton(), keep);
        QCOMPARE(box->escapeButton(), static_cast<QAbstractButton*>(keep));
        box->setWindowModality(Qt::WindowModal);
        box->open();
        PUTGD_TRY_VERIFY(box->isVisible());
        PUTGD_TRY_COMPARE(box->focusWidget(), static_cast<QWidget*>(keep));
        action->click();
        QCOMPARE(box->result(), int(QMessageBox::Yes));
    }

    // #4387: saving a QR code opens in Pictures (falling back to Home) and sanitizes unsafe filename characters.
    void qrCodeSaveDialogUsesPicturesAndSanitizesTitle() {
        const auto previousDialog = qgetenv("PUTGD_FILE_DIALOG");
        const auto previousHome = qgetenv("HOME");
        const auto previousConfig = qgetenv("XDG_CONFIG_HOME");
        const QString previousCwd = QDir::currentPath();
        const auto restore = qScopeGuard([previousDialog, previousHome, previousConfig, previousCwd] {
            QDir::setCurrent(previousCwd);
            if (previousDialog.isNull()) qunsetenv("PUTGD_FILE_DIALOG"); else qputenv("PUTGD_FILE_DIALOG", previousDialog);
            if (previousHome.isNull()) qunsetenv("HOME"); else qputenv("HOME", previousHome);
            if (previousConfig.isNull()) qunsetenv("XDG_CONFIG_HOME"); else qputenv("XDG_CONFIG_HOME", previousConfig);
        });
        QTemporaryDir fakeHome, cwd;
        QVERIFY(fakeHome.isValid() && cwd.isValid());
        const QString picturesDir = fakeHome.filePath(QStringLiteral("Pictures"));
        QVERIFY(QDir().mkpath(picturesDir));
        qputenv("PUTGD_FILE_DIALOG", "fallback");
        qputenv("HOME", fakeHome.path().toLocal8Bit());
        qputenv("XDG_CONFIG_HOME", fakeHome.filePath(QStringLiteral("config")).toLocal8Bit());
        QVERIFY(QDir::setCurrent(cwd.path()));

        const auto checkSave = [](const QString& title, const QString& expectedFolder, const QString& expectedFile) {
            QString savedPath;
            QrCodeWindow::Actions actions;
            actions.save = [&](const QString& path, bool, QrCodeWindow::Reply reply) {
                savedPath = path;
                reply({}, {{"path", path}});
            };
            QrCodeWindow window(QStringLiteral("item-1"), title, QStringLiteral("https://example.invalid/album"), std::move(actions));
            window.setAttribute(Qt::WA_DeleteOnClose, false);
            window.show();
            QVERIFY(putgd::test::waitForWindowExposed(&window));
            auto* saveButton = window.findChild<QPushButton*>("historyQrSave");
            auto* chooser = window.findChild<FileDialog*>();
            QVERIFY(saveButton && chooser);
            const auto cleanup = qScopeGuard([chooser] {
                if (chooser->isOpen()) chooser->cancel();
                QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            });
            saveButton->click();
            QFileDialog* dialog = nullptr;
            PUTGD_TRY_VERIFY((dialog = chooser->fallbackDialog()) && dialog->isVisible());
            QCOMPARE(dialog->directory().canonicalPath(), QDir(expectedFolder).canonicalPath());
            QMetaObject::invokeMethod(dialog, "accept");
            PUTGD_TRY_VERIFY(!savedPath.isEmpty());
            QCOMPARE(QFileInfo(savedPath).dir().canonicalPath(), QDir(expectedFolder).canonicalPath());
            QCOMPARE(QFileInfo(savedPath).fileName(), expectedFile);
        };

        for (const auto& [title, expected] : {
            std::pair{QStringLiteral("12/29 Trip"), QStringLiteral("12-29 Trip QR code.png")},
            std::pair{QStringLiteral(".."), QStringLiteral("link QR code.png")},
        }) {
            checkSave(title, picturesDir, expected);
            if (QTest::currentTestFailed()) return;
        }

        QVERIFY(QDir().rmdir(picturesDir));
        checkSave(QStringLiteral("12/29 Trip"), fakeHome.path(), QStringLiteral("12-29 Trip QR code.png"));
    }
};

QTEST_MAIN(DialogsTest)
#include "test_dialogs.moc"

#include "ipc/UiControl.h"
#include "core/BuildInfo.h"
#include "storage/s3/S3WorkerProtocol.h"
#include "ipc/StdioDevice.h"
#include <QCoreApplication>
#include <QFile>
#include <QJsonDocument>
#include <QSocketNotifier>
#include <QTimer>
#include <csignal>
#ifdef Q_OS_UNIX
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

using namespace putgd;
namespace {
#ifdef Q_OS_UNIX
int terminationPipe[2] = {-1, -1};
void onTerminate(int) {
    const char byte = 't';
    while (::write(terminationPipe[1], &byte, 1) < 0 && errno == EINTR) {}
}
#endif
}
int main(int argc, char** argv) {
    // The fixture exercises the production private-pipe framing and has no SDK,
    // credential lookup, sockets or network requests.
    UiControlPipes handles;
    if (!handles.valid() || argc != 1) return 2;
    QCoreApplication app(argc, argv);
    StdioDevice pipes(handles.input(), handles.output());
    if (!pipes.isOpen()) return 2;
    UiControl control(pipes);
#ifdef Q_OS_UNIX
    std::signal(SIGPIPE, SIG_IGN);
    // The parent terminates a worker whose cancellation grace expires. On a
    // loaded host that SIGTERM can land before this event loop has read the
    // shutdown frame the parent already wrote, or while a state save is still
    // syncing. Draining the pending frames first keeps the recorded state equal
    // to what the parent actually sent, independent of child scheduling.
    if (::pipe2(terminationPipe, O_CLOEXEC | O_NONBLOCK) != 0) return 2;
    struct sigaction termination {};
    termination.sa_handler = onTerminate;
    sigemptyset(&termination.sa_mask);
    termination.sa_flags = SA_RESTART;
    if (::sigaction(SIGTERM, &termination, nullptr) != 0) return 2;
    QSocketNotifier terminated(terminationPipe[0], QSocketNotifier::Read, &app);
    QObject::connect(&terminated, &QSocketNotifier::activated, &app, [&] {
        terminated.setEnabled(false);
        char drained[8];
        while (::read(terminationPipe[0], drained, sizeof drained) > 0) {}
        // The parent closes its write end before terminating, so the reader
        // observes EOF once every delivered frame has been handled.
        for (int pass = 0; pass < 8 && !pipes.atEnd(); ++pass)
            QCoreApplication::processEvents(QEventLoop::AllEvents);
        app.exit(0);
    });
#endif
    const auto mode = qEnvironmentVariable("PUTGD_S3_FAULT");
    const auto statePath = qEnvironmentVariable("PUTGD_S3_FAULT_STATE");
    if (mode.isEmpty() || statePath.isEmpty()) return 2;
    QJsonObject state{{"pid", QString::number(QCoreApplication::applicationPid())},
                      {"activated", false}, {"resultAck", false}, {"shutdown", false}};
    // The test process reads this record from the same host, so a write and an
    // atomic rename are enough. No fsync: QSaveFile::commit() syncs to disk, and
    // on a busy CI disk that sync outlasted the parent's SIGTERM-to-SIGKILL second,
    // so a cancel the fixture had already received was never recorded (#2765).
    const auto pendingPath = statePath + ".pending";
    auto saveState = [&] {
        const auto bytes = QJsonDocument(state).toJson(QJsonDocument::Compact);
        const auto path = QFile::encodeName(pendingPath);
        const int fd = ::open(path.constData(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        qsizetype written = 0;
        while (written < bytes.size()) {
            const auto result = ::write(fd, bytes.constData() + written, size_t(bytes.size() - written));
            if (result < 0 && errno == EINTR) continue;
            if (result <= 0) break;
            written += result;
        }
        return ::close(fd) == 0 && written == bytes.size() &&
               ::rename(path.constData(), QFile::encodeName(statePath).constData()) == 0;
    };
    if (!saveState()) return 2;
    QJsonObject identity;
    auto envelope = [&] {
        return QJsonObject{{"role", identity["role"]}, {"nonce", identity["nonce"]}, {"generation", identity["generation"]}};
    };
    auto valid = [&](const QJsonObject& object) {
        return object["role"] == identity["role"] && object["nonce"] == identity["nonce"] &&
               object["generation"] == identity["generation"];
    };
    QObject::connect(&pipes, &QIODevice::readChannelFinished, &app, [&] { app.exit(3); });
    QObject::connect(&control, &UiControl::failed, &app, [&] { app.exit(3); });
    QTimer::singleShot(30000, &app, [&] { app.exit(4); });
    QObject::connect(&control, &UiControl::frame, &app,
        [&](const QString& type, const QString&, const QJsonObject& object) {
            if (type == "bootstrap" && identity.isEmpty()) {
                if (object.size() != 7 || object["role"] != "s3-worker" || !object["nonce"].isString() ||
                    !object["generation"].isString() || !object["build"].isObject() || !object["contract"].isString() ||
                    !object["safeDelete"].isBool() || !object["modulePath"].isString()) { app.exit(3); return; }
                identity = object;
                auto ready = envelope();
                ready["build"] = QJsonDocument::fromJson(buildManifestJson()).object();
                ready["contract"] = object["contract"];
                ready["safeDelete"] = object["safeDelete"];
                if (mode == "wrong_build") ready["build"] = QJsonObject{{"fixture", "incompatible-build"}};
                if (mode == "wrong_nonce") ready["nonce"] = "00000000-0000-0000-0000-000000000001";
                control.send("ready", ready);
                return;
            }
            if (identity.isEmpty() || !valid(object)) { app.exit(3); return; }
            if (type == "shutdown" && object["cancel"] == true) {
                state["shutdown"] = true;
                if (!saveState()) { app.exit(3); return; }
                app.exit(0);
                return;
            }
            if (type == "activate" && !state["activated"].toBool()) {
                const auto method = object["method"].toString();
                if (method != "checkName" || !object["request"].isObject() ||
                    !s3wire::validateRequest(method, object["request"].toObject())) { app.exit(3); return; }
                state["activated"] = true;
                if (!saveState()) { app.exit(3); return; }
                auto activated = envelope();
                activated["kind"] = "activated";
                activated["data"] = QJsonObject{{"method", object["method"].toString()}};
                control.send("observed", activated);
                const auto request = object["request"].toObject();
                const auto destination = request["destination"].toObject();
                auto prefix = destination["settings"].toObject()["objectPrefix"].toString();
                if (!prefix.isEmpty() && !prefix.endsWith('/')) prefix += '/';
                NameCheck result{"absent", {{"schemaVersion", 1}, {"key", prefix + request["candidate"].toString()}}, {}, {}};
                auto terminal = envelope();
                terminal["kind"] = "result";
                terminal["data"] = s3wire::encode(result);
                control.send("checkpoint", terminal);
                return;
            }
            if (type == "checkpointAccepted" && state["activated"].toBool() && object["kind"] == "result" &&
                object["replyTo"] == "terminal" && object["data"].isObject() && object["data"].toObject().isEmpty()) {
                state["resultAck"] = true;
                if (!saveState()) { app.exit(3); return; }
                // A terminal frame is insufficient: the parent must also await
                // successful child exit before reporting any absence result.
                QTimer::singleShot(250, &app, [&] { app.exit(mode == "terminal_then_crash" ? 77 : 0); });
                return;
            }
            app.exit(3);
        });
    return app.exec();
}

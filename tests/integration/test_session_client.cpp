#include "client/SessionClient.h"
#include <QJsonDocument>
#include <QLocalServer>
#include <QLocalSocket>
#include <QPointer>
#include <QTemporaryDir>
#include <QTest>
#include <memory>
#include "fixtures/Waits.h"

using namespace putgd;
namespace {
QJsonObject envelope(const QJsonObject& request, const QJsonObject& result = {}) {
    return {{"schemaVersion", 1}, {"requestId", request["requestId"]}, {"ok", true},
            {"result", result}, {"error", Error{}.toJson()}};
}
QByteArray frame(const QJsonObject& object) {
    return QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n';
}
void respond(QLocalSocket* peer, const QJsonObject& request, const QJsonObject& result = {}) {
    peer->write(frame(envelope(request, result)));
    peer->disconnectFromServer();
}
class PeerServer : public QObject {
public:
    PeerServer() {
        server.setMaxPendingConnections(64);
        server.setListenBacklogSize(128);
        connect(&server, &QLocalServer::newConnection, this, [this] {
            while (auto* peer = server.nextPendingConnection()) {
                peers.append(peer);
                connect(peer, &QLocalSocket::readyRead, this, [this, peer] {
                    if (peer->property("handled").toBool()) return;
                    auto bytes = peer->property("request").toByteArray() + peer->readAll();
                    if (!bytes.contains('\n')) {
                        peer->setProperty("request", bytes);
                        return;
                    }
                    peer->setProperty("handled", true);
                    peer->setProperty("request", QByteArray{});
                    const auto request = QJsonDocument::fromJson(bytes).object();
                    requests.append(request);
                    if (onRequest) onRequest(peer, request);
                });
            }
        });
    }
    QString path() const { return directory.filePath("session.sock"); }
    bool listen() { return directory.isValid() && server.listen(path()); }

    QTemporaryDir directory;
    QLocalServer server;
    QList<QPointer<QLocalSocket>> peers;
    QList<QJsonObject> requests;
    std::function<void(QLocalSocket*, QJsonObject)> onRequest;
};
}
class SessionClientContract : public QObject {
    Q_OBJECT
private slots:


    void invalidReply_data() {
        QTest::addColumn<int>("variant");
        QTest::newRow("malformed-json") << 0;
        QTest::newRow("wrong-id") << 1;
        QTest::newRow("duplicate-frame") << 2;
    }
    void invalidReply() {
        QFETCH(int, variant);
        PeerServer server;
        QVERIFY(server.listen());
        server.onRequest = [variant](QLocalSocket* peer, const QJsonObject& request) {
            auto reply = envelope(request);
            QByteArray raw;
            switch (variant) {
            case 0: raw = "{malformed-DO_NOT_ECHO_RAW\n"; break;
            case 1: reply["requestId"] = "DO_NOT_ECHO_RAW"; break;
            case 2: raw = frame(reply) + frame(reply); break;
            }
            peer->write(raw.isEmpty() ? frame(reply) : raw);
            peer->disconnectFromServer();
        };
        SessionClient client(server.path());
        int callbacks = 0;
        Error error;
        client.request("settings.save", {{"marker", "DO_NOT_ECHO_RAW"}}, this,
            [&](Error e, QJsonObject result) {
                ++callbacks; error = e; QVERIFY(result.isEmpty());
            });
        QCOMPARE(callbacks, 0);
        PUTGD_TRY_COMPARE(callbacks, 1);
        QCOMPARE(error.code, QString("invalid_response"));
        QVERIFY(error.details["outcomeUnknown"].toBool());
        QVERIFY(!frame(error.toJson()).contains("DO_NOT_ECHO_RAW"));
        PUTGD_TRY_COMPARE(server.requests.size(), 1);
    }

    void lostReplyMakesMutationUnknownWithoutRetry() {
        PeerServer server;
        QVERIFY(server.listen());
        server.onRequest = [](QLocalSocket* peer, const QJsonObject&) {
            peer->write("{\"schemaVersion\":1");
            peer->disconnectFromServer();
        };
        SessionClient client(server.path());
        Error error;
        int callbacks = 0;
        client.request("action.invoke", {{"action", "clipboard"}}, this,
            [&](Error e, QJsonObject result) { ++callbacks; error = e; QVERIFY(result.isEmpty()); });
        PUTGD_TRY_COMPARE(callbacks, 1);
        QCOMPARE(error.code, QString("client_unavailable"));
        QVERIFY(error.details["outcomeUnknown"].toBool());
        PUTGD_TRY_COMPARE(server.requests.size(), 1);
        PUTGD_TRY_COMPARE(server.peers.size(), 1);
    }

    void receiverDeathSuppressesDelivery() {
        PeerServer server;
        QVERIFY(server.listen());
        SessionClient client(server.path());
        auto receiver = std::make_unique<QObject>();
        int callbacks = 0;
        client.request("action.invoke", {{"action", "clipboard"}}, receiver.get(),
            [&](Error, QJsonObject) { ++callbacks; });
        PUTGD_TRY_COMPARE(server.requests.size(), 1);
        receiver.reset();
        PUTGD_TRY_COMPARE(server.peers.front()->state(), QLocalSocket::UnconnectedState);
        QCOMPARE(callbacks, 0);
        QCOMPARE(server.requests.size(), 1);
        server.onRequest = [](QLocalSocket* peer, const QJsonObject& request) { respond(peer, request); };
        client.request("capabilities", {}, this, [&](Error error, QJsonObject) {
            QVERIFY(!error); ++callbacks;
        });
        PUTGD_TRY_COMPARE(callbacks, 1);
    }

    void callbackMayDeleteClient() {
        PeerServer server;
        QVERIFY(server.listen());
        server.onRequest = [](QLocalSocket* peer, const QJsonObject& request) { respond(peer, request); };
        auto client = std::make_unique<SessionClient>(server.path());
        int callbacks = 0;
        client->request("capabilities", {}, client.get(), [&](Error error, QJsonObject) {
            QVERIFY(!error); ++callbacks; client.reset();
        });
        PUTGD_TRY_COMPARE(callbacks, 1);
        QVERIFY(!client);
    }
};
QTEST_GUILESS_MAIN(SessionClientContract)
#include "test_session_client.moc"

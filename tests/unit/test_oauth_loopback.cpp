#include "storage/worker/OAuthLoopback.h"
#include "fixtures/Waits.h"
#include <QTcpServer>
#include <QTcpSocket>
#include <QUuid>

using namespace putgd;

class OAuthLoopbackTest : public QObject {
    Q_OBJECT
private slots:
    void ignoresStrayRequestsThenClosesAfterOneCallback() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        const int budget = test::scaled(test::defaultWaitMs);
        const auto state = QUuid::createUuid().toByteArray(QUuid::WithoutBraces);
        const auto code = QUuid::createUuid().toByteArray(QUuid::WithoutBraces);
        const QByteArray host = "Host: 127.0.0.1:" + QByteArray::number(server.serverPort()) + "\r\n";
        const QByteArray path = "GET /callback?state=" + state + "&code=" + code;
        // Queue the browser requests before entering the worker's blocking listener.
        auto send = [&](QTcpSocket& socket, const QByteArray& request) {
            socket.connectToHost(QHostAddress::LocalHost, server.serverPort());
            if (!socket.waitForConnected(budget)) return false;
            if (socket.write(request) != request.size()) return false;
            return !socket.bytesToWrite() || socket.waitForBytesWritten(budget);
        };
        QTcpSocket duplicateHost, duplicateState, browser;
        QVERIFY(send(duplicateHost, path + " HTTP/1.1\r\n" + host + host + "\r\n"));
        QVERIFY(send(duplicateState, path + "&state=" + state + " HTTP/1.1\r\n" + host + "\r\n"));
        QVERIFY(send(browser, path + " HTTP/1.1\r\n" + host + "\r\n"));

        static QDeadlineTimer deadline;
        deadline.setRemainingTime(budget);
        Error error;
        const auto result = worker::oauth::waitForCode(server, QString::fromLatin1(state),
            [] { return deadline.hasExpired(); }, {}, error);
        QVERIFY(!error);
        QVERIFY(result.toLatin1() == code);
        QVERIFY(!server.isListening());
        auto responseMatches = [&](QTcpSocket& socket, int status) {
            if (socket.state() != QAbstractSocket::UnconnectedState && !socket.waitForDisconnected(budget)) return false;
            const auto response = socket.readAll();
            return response.startsWith("HTTP/1.1 " + QByteArray::number(status) + " ") &&
                   response.contains("Cache-Control: no-store\r\n") &&
                   !response.contains(state) && !response.contains(code);
        };
        QVERIFY(responseMatches(duplicateHost, 400));
        QVERIFY(responseMatches(duplicateState, 400));
        QVERIFY(responseMatches(browser, 200));
    }
};

QTEST_GUILESS_MAIN(OAuthLoopbackTest)
#include "test_oauth_loopback.moc"

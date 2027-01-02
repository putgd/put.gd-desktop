#include "fixtures/U2Fixtures.h"
#include "app/LocalServer.h"
#include "fixtures/Waits.h"
#include <QLocalSocket>
#include <QElapsedTimer>
#include <QDir>
#ifdef Q_OS_LINUX
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <cstring>
#endif
using namespace putgd;
using namespace putgd::test;
class LocalIpcContract : public QObject {
 Q_OBJECT
 static QByteArray request(const QString& path) {
  return QJsonDocument(QJsonObject{{"schemaVersion",1},{"requestId","ipc-fixture"},{"session",path},{"method","capabilities"},{"params",QJsonObject{}}}).toJson(QJsonDocument::Compact)+'\n';
 }
 static QByteArray receive(QLocalSocket& socket) {
  QByteArray bytes;QElapsedTimer elapsed;elapsed.start();
  while(elapsed.elapsed()<putgd::test::scaled(3000)&&!bytes.contains('\n')){QCoreApplication::processEvents();bytes+=socket.readAll();putgd::test::settle(1);}
  return bytes;
 }
private slots:
 void endpointOwnershipAndLiveResident() {
  QTemporaryDir d;ProviderRegistry providers;SettingsService settings(d.filePath("config.json"));Source source;OperationService operations(d.filePath("data"),settings,providers,source);HistoryService history(operations);LocalServer server(settings,operations,history);QVERIFY(server.listen(d.filePath("runtime")));
  const auto path=server.socketPath();LocalServer second(settings,operations,history);QCOMPARE(second.listen(d.filePath("runtime")).error.code,QString("session_running"));
  QLocalSocket client;client.connectToServer(path);QVERIFY(client.waitForConnected(1000));client.write(request(path));QVERIFY(client.waitForBytesWritten(1000));QVERIFY(QJsonDocument::fromJson(receive(client)).object()["ok"].toBool());
  QVERIFY(!(QFile::permissions(path)&(QFile::ReadOther|QFile::WriteOther|QFile::ReadGroup|QFile::WriteGroup)));
  const auto other=d.filePath("not-a-socket");QVERIFY(QDir().mkpath(other));QFile file(other+"/session.sock");QVERIFY(file.open(QIODevice::WriteOnly));file.write("preserve");file.close();LocalServer blocked(settings,operations,history);QVERIFY(blocked.listen(other).error);QVERIFY(file.open(QIODevice::ReadOnly));QCOMPARE(file.readAll(),QByteArray("preserve"));
 }
#ifdef Q_OS_LINUX
 void teardownPreservesReplacementEndpoint() {
  QTemporaryDir d;const auto path=d.filePath("session.sock");
  {LocalIpcServer server;QVERIFY(server.listen(path));QVERIFY(QFile::remove(path));QFile replacement(path);QVERIFY(replacement.open(QIODevice::WriteOnly));replacement.write("preserve");}
  QFile replacement(path);QVERIFY(replacement.open(QIODevice::ReadOnly));QCOMPARE(replacement.readAll(),QByteArray("preserve"));
 }
 void recoversOwnedStaleSocket() {
  QTemporaryDir d;const auto runtime=d.filePath("runtime");QVERIFY(QDir().mkpath(runtime));const auto path=QFile::encodeName(runtime+"/session.sock");sockaddr_un address{};address.sun_family=AF_UNIX;QVERIFY(path.size()<qsizetype(sizeof(address.sun_path)));std::memcpy(address.sun_path,path.constData(),path.size()+1);
  const int fd=::socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0);QVERIFY(fd>=0);const int result=::bind(fd,reinterpret_cast<sockaddr*>(&address),sizeof(address));::close(fd);QCOMPARE(result,0);
  ProviderRegistry providers;SettingsService settings(d.filePath("config.json"));Source source;OperationService operations(d.filePath("data"),settings,providers,source);HistoryService history(operations);LocalServer server(settings,operations,history);QVERIFY(server.listen(runtime));
  QLocalSocket client;client.connectToServer(server.socketPath());QVERIFY(client.waitForConnected(1000));client.write(request(server.socketPath()));QVERIFY(client.waitForBytesWritten(1000));QVERIFY(QJsonDocument::fromJson(receive(client)).object()["ok"].toBool());
 }
#endif
};
QTEST_GUILESS_MAIN(LocalIpcContract)
#include "test_local_ipc.moc"

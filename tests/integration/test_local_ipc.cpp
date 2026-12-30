#include "fixtures/U2Fixtures.h"
#include "app/LocalServer.h"
#include "app/SetupService.h"
#include "client/SessionProtocol.h"
#include "secrets/CredentialStore.h"
#include <QLocalSocket>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QDir>
#include <QSignalSpy>
#include <QTimer>
#include <vector>
#include <thread>
#ifdef Q_OS_LINUX
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <cstring>
#include "fixtures/Waits.h"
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

 // A window that gives up first says "put.gd didn't respond in time." about work that then finishes.
 // The names come from the resident's own source, so a method added there is checked too.
 void windowsWaitAtLeastAsLongAsTheResident() {
  QFile source(QStringLiteral(LOCAL_SERVER_SOURCE));QVERIFY(source.open(QIODevice::ReadOnly));
  const auto text=QString::fromUtf8(source.readAll());
  static const QRegularExpression name(QStringLiteral("\"([a-z]+(?:\\.[a-zA-Z]+)+)\""));
  QSet<QString> methods;for(auto it=name.globalMatch(text);it.hasNext();)methods.insert(it.next().captured(1));
  QVERIFY(methods.contains("history.copyLink")&&methods.contains("history.unlockLinkCredentials")&&methods.contains("update.check"));
  QStringList early;for(const auto& method:std::as_const(methods))if(SessionProtocol::deadlineMs(method)<LocalServer::replyDeadlineMs(method))early<<method;
  early.sort();QVERIFY2(early.isEmpty(),qPrintable("The window gives up first: "+early.join(", ")));
 }
 void slowPeerReceivesCompleteReply() {
  QTemporaryDir d;LocalIpcServer server;QVERIFY(server.listen(d.filePath("session.sock")));
  QByteArray payload(2*1024*1024,'x');payload[12345]='y';payload.back()='z';
  int notifications=0;
  connect(&server,&LocalIpcServer::newConnection,this,[&]{
   auto* socket=server.nextPendingConnection();socket->setReadBufferSize(4096);
   connect(socket,&LocalIpcConnection::readyRead,this,[&,socket]{
    ++notifications;socket->readAll();socket->stopReading();
    QTimer::singleShot(50,socket,[socket,payload]{socket->sendAndClose(payload);});
   });
  });
  QLocalSocket peer;peer.setReadBufferSize(1024);peer.connectToServer(server.fullServerName());QVERIFY(peer.waitForConnected(1000));peer.write("request");QVERIFY(peer.waitForBytesWritten(1000));PUTGD_TRY_COMPARE(notifications,1);
  peer.write("ignored trailing bytes");QVERIFY(peer.waitForBytesWritten(1000));putgd::test::settle(100);PUTGD_TRY_COMPARE(notifications,1);PUTGD_TRY_VERIFY(peer.bytesAvailable()<=1024);
  QByteArray reply;QElapsedTimer elapsed;elapsed.start();
  while(elapsed.elapsed()<putgd::test::scaled(5000)&&reply.size()<payload.size()){QCoreApplication::processEvents();reply+=peer.readAll();putgd::test::settle(1);}
  QCOMPARE(reply,payload);
 }
 void handledRequestObservesDisconnectBeforeReply() {
  QTemporaryDir d;LocalIpcServer server;QVERIFY(server.listen(d.filePath("session.sock")));
  LocalIpcConnection* accepted=nullptr;int notifications=0;
  connect(&server,&LocalIpcServer::newConnection,this,[&]{
   accepted=server.nextPendingConnection();
   connect(accepted,&LocalIpcConnection::readyRead,this,[&]{
    ++notifications;QCOMPARE(accepted->readAll(),QByteArray("request"));accepted->stopReading();
   });
  });
  QLocalSocket peer;peer.connectToServer(server.fullServerName());QVERIFY(peer.waitForConnected(1000));
  peer.write("request");QVERIFY(peer.waitForBytesWritten(1000));PUTGD_TRY_COMPARE(notifications,1);
  QSignalSpy disconnected(accepted,&LocalIpcConnection::disconnected);
  // A response may be waiting on asynchronous work when the CLI exits.
  peer.write(QByteArray(128*1024,'x'));QVERIFY(peer.waitForBytesWritten(1000));
  putgd::test::settle(10);peer.abort();
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(disconnected.count(),1,1000);
  QCOMPARE(notifications,1);
  accepted->sendAndClose("late reply\n");
  QCoreApplication::processEvents();QCOMPARE(disconnected.count(),1);
 }
 void disconnectedPeerDoesNotInterruptOtherRequests() {
  QTemporaryDir d;LocalIpcServer server;QVERIFY(server.listen(d.filePath("session.sock")));int replies=0;
  connect(&server,&LocalIpcServer::newConnection,this,[&]{auto* socket=server.nextPendingConnection();
   connect(socket,&LocalIpcConnection::readyRead,this,[&,socket]{socket->readAll();socket->stopReading();QTimer::singleShot(30,socket,[&,socket]{socket->sendAndClose("reply\n");++replies;});});});
  QLocalSocket gone;gone.connectToServer(server.fullServerName());QVERIFY(gone.waitForConnected(1000));gone.write("first");QVERIFY(gone.waitForBytesWritten(1000));putgd::test::settle(5);gone.abort();PUTGD_TRY_COMPARE(replies,1);
  QLocalSocket healthy;healthy.connectToServer(server.fullServerName());QVERIFY(healthy.waitForConnected(1000));healthy.write("second");QVERIFY(healthy.waitForBytesWritten(1000));QCOMPARE(receive(healthy),QByteArray("reply\n"));
 }
 void incompleteRequestExpires() {
  QTemporaryDir d;ProviderRegistry providers;SettingsService settings(d.filePath("config.json"));Source source;OperationService operations(d.filePath("data"),settings,providers,source);HistoryService history(operations);LocalServer server(settings,operations,history);QVERIFY(server.listen(d.filePath("runtime")));
  QLocalSocket peer;peer.connectToServer(server.socketPath());QVERIFY(peer.waitForConnected(1000));peer.write("{partial");QVERIFY(peer.waitForBytesWritten(1000));
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(peer.state(),QLocalSocket::UnconnectedState,12000);
  QLocalSocket healthy;healthy.connectToServer(server.socketPath());QVERIFY(healthy.waitForConnected(1000));healthy.write(request(server.socketPath()));QVERIFY(healthy.waitForBytesWritten(1000));QVERIFY(QJsonDocument::fromJson(receive(healthy)).object()["ok"].toBool());
 }
 void clientLimitPreservesAcceptedRequests() {
  QTemporaryDir d;ProviderRegistry providers;SettingsService settings(d.filePath("config.json"));Source source;OperationService operations(d.filePath("data"),settings,providers,source);HistoryService history(operations);LocalServer server(settings,operations,history);QVERIFY(server.listen(d.filePath("runtime")));
  std::vector<std::unique_ptr<QLocalSocket>> peers;
  for(int i=0;i<65;++i){auto peer=std::make_unique<QLocalSocket>();peer->connectToServer(server.socketPath());QVERIFY(peer->waitForConnected(1000));QCoreApplication::processEvents();peers.push_back(std::move(peer));}
  PUTGD_TRY_COMPARE(peers.back()->state(),QLocalSocket::UnconnectedState);
  peers.front()->write(request(server.socketPath()));QVERIFY(peers.front()->waitForBytesWritten(1000));QVERIFY(QJsonDocument::fromJson(receive(*peers.front())).object()["ok"].toBool());
 }
 void fragmentedRequestAndDuplicateFrames() {
  QTemporaryDir d;ProviderRegistry providers;SettingsService settings(d.filePath("config.json"));Source source;OperationService operations(d.filePath("data"),settings,providers,source);HistoryService history(operations);LocalServer server(settings,operations,history);QVERIFY(server.listen(d.filePath("runtime")));
  const auto bytes=request(server.socketPath());QLocalSocket client;client.connectToServer(server.socketPath());QVERIFY(client.waitForConnected(1000));
  client.write(bytes.left(bytes.size()/2));QVERIFY(client.waitForBytesWritten(1000));PUTGD_VERIFY_STEADY(client.bytesAvailable()==0,20);
  client.write(bytes.mid(bytes.size()/2));QVERIFY(client.waitForBytesWritten(1000));const auto response=QJsonDocument::fromJson(receive(client)).object();QVERIFY(response["ok"].toBool());QCOMPARE(response["requestId"].toString(),QString("ipc-fixture"));
  QLocalSocket duplicate;duplicate.connectToServer(server.socketPath());QVERIFY(duplicate.waitForConnected(1000));duplicate.write(bytes+bytes);QVERIFY(duplicate.waitForBytesWritten(1000));QCOMPARE(QJsonDocument::fromJson(receive(duplicate)).object()["error"].toObject()["code"].toString(),QString("invalid_request"));
 }
 void endpointOwnershipAndLiveResident() {
  QTemporaryDir d;ProviderRegistry providers;SettingsService settings(d.filePath("config.json"));Source source;OperationService operations(d.filePath("data"),settings,providers,source);HistoryService history(operations);LocalServer server(settings,operations,history);QVERIFY(server.listen(d.filePath("runtime")));
  const auto path=server.socketPath();LocalServer second(settings,operations,history);QCOMPARE(second.listen(d.filePath("runtime")).error.code,QString("session_running"));
  QLocalSocket client;client.connectToServer(path);QVERIFY(client.waitForConnected(1000));client.write(request(path));QVERIFY(client.waitForBytesWritten(1000));QVERIFY(QJsonDocument::fromJson(receive(client)).object()["ok"].toBool());
  QVERIFY(!(QFile::permissions(path)&(QFile::ReadOther|QFile::WriteOther|QFile::ReadGroup|QFile::WriteGroup)));
  const auto other=d.filePath("not-a-socket");QVERIFY(QDir().mkpath(other));QFile file(other+"/session.sock");QVERIFY(file.open(QIODevice::WriteOnly));file.write("preserve");file.close();LocalServer blocked(settings,operations,history);QVERIFY(blocked.listen(other).error);QVERIFY(file.open(QIODevice::ReadOnly));QCOMPARE(file.readAll(),QByteArray("preserve"));
 }
#ifdef Q_OS_LINUX
 void aClaimedSessionQueuesRequestsWhileServicesStart() {
  QTemporaryDir d;const auto runtime=d.filePath("runtime");
  auto endpoint=std::make_unique<LocalIpcServer>();QVERIFY(LocalServer::claim(*endpoint,runtime));
  LocalIpcServer second;QCOMPARE(LocalServer::claim(second,runtime).error.code,QString("session_running"));
  QLocalSocket client;client.connectToServer(endpoint->fullServerName());QVERIFY(client.waitForConnected(1000));
  client.write(request(endpoint->fullServerName()));QVERIFY(client.waitForBytesWritten(1000));
  QCoreApplication::processEvents();QVERIFY(!endpoint->nextPendingConnection());
  ProviderRegistry providers;SettingsService settings(d.filePath("config.json"));Source source;
  OperationService operations(d.filePath("data"),settings,providers,source);HistoryService history(operations);
  LocalServer server(settings,operations,history,std::move(endpoint));
  QVERIFY(QJsonDocument::fromJson(receive(client)).object()["ok"].toBool());
 }
 void halfClosedRequestReceivesReply() {
  QTemporaryDir d;LocalIpcServer server;QVERIFY(server.listen(d.filePath("session.sock")));
  connect(&server,&LocalIpcServer::newConnection,this,[&]{auto* peer=server.nextPendingConnection();connect(peer,&LocalIpcConnection::readyRead,this,[peer]{if(peer->readAll()=="request")peer->sendAndClose("reply\n");});});
  QLocalSocket peer;peer.connectToServer(server.fullServerName());QVERIFY(peer.waitForConnected(1000));peer.write("request");QVERIFY(peer.waitForBytesWritten(1000));QCOMPARE(::shutdown(int(peer.socketDescriptor()),SHUT_WR),0);
  QCOMPARE(receive(peer),QByteArray("reply\n"));
 }
 void teardownPreservesReplacementEndpoint() {
  QTemporaryDir d;const auto path=d.filePath("session.sock");
  {LocalIpcServer server;QVERIFY(server.listen(path));QVERIFY(QFile::remove(path));QFile replacement(path);QVERIFY(replacement.open(QIODevice::WriteOnly));replacement.write("preserve");}
  QFile replacement(path);QVERIFY(replacement.open(QIODevice::ReadOnly));QCOMPARE(replacement.readAll(),QByteArray("preserve"));
 }
 // #1149: the resident's --upload client exchanges one request over the raw
 // socket. The reply deadline and size limit are the caller's, and sent tells
 // a lost reply (outcome unknown) from a request that never left.
 void exchangeHonoursDeadlineLimitAndReportsSent() {
  QTemporaryDir d;const auto path=QFile::encodeName(d.filePath("session.sock"));
  sockaddr_un address{};address.sun_family=AF_UNIX;std::memcpy(address.sun_path,path.constData(),size_t(path.size())+1);
  const int listener=::socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0);QVERIFY(listener>=0);
  QCOMPARE(::bind(listener,reinterpret_cast<sockaddr*>(&address),sizeof(address)),0);QCOMPARE(::listen(listener,4),0);
  // Each accepted peer: read its frame, then answer per scenario.
  enum class Answer { Echo, Oversize, Silent, Close, Fragmented };
  std::vector<Answer> answers{Answer::Echo,Answer::Fragmented,Answer::Oversize,Answer::Silent,Answer::Close};
  std::thread server([&]{
   for(const auto answer:answers) {
    const int peer=::accept(listener,nullptr,nullptr);if(peer<0)return;
    QByteArray frame;char chunk[4096];
    while(!frame.contains('\n')){const auto count=::recv(peer,chunk,sizeof(chunk),0);if(count<=0)break;frame.append(chunk,count);}
    if(answer==Answer::Echo)::send(peer,frame.constData(),size_t(frame.size()),MSG_NOSIGNAL);
    else if(answer==Answer::Fragmented){for(qsizetype i=0;i<frame.size();++i){::send(peer,frame.constData()+i,1,MSG_NOSIGNAL);std::this_thread::sleep_for(std::chrono::milliseconds(2));}}
    else if(answer==Answer::Oversize){const QByteArray big(3000,'x');::send(peer,big.constData(),size_t(big.size()),MSG_NOSIGNAL);}
    else if(answer==Answer::Silent)std::this_thread::sleep_for(std::chrono::milliseconds(putgd::test::scaled(600)));
    ::close(peer);
   }
  });
  const QByteArray request="{\"method\":\"capabilities\"}\n";
  const auto socketPath=d.filePath("session.sock");
  auto echo=exchangeLocalSession(socketPath,request,putgd::test::scaled(3000),2048);
  QVERIFY(echo.connected);QVERIFY(echo.sent);QVERIFY(echo.errorCode.isEmpty());QCOMPARE(echo.response,request);
  auto fragmented=exchangeLocalSession(socketPath,request,putgd::test::scaled(3000),2048);
  QVERIFY(fragmented.sent);QVERIFY(fragmented.errorCode.isEmpty());QCOMPARE(fragmented.response,request);
  auto oversize=exchangeLocalSession(socketPath,request,putgd::test::scaled(3000),2048);
  QVERIFY(oversize.sent);QCOMPARE(oversize.errorCode,QString("response_too_large"));QVERIFY(oversize.response.isEmpty());
  QElapsedTimer elapsed;elapsed.start();
  auto silent=exchangeLocalSession(socketPath,request,putgd::test::scaled(200),2048);
  QVERIFY(silent.connected);QVERIFY(silent.sent);QCOMPARE(silent.errorCode,QString("activation_timeout"));QVERIFY(elapsed.elapsed()<putgd::test::scaled(600));
  auto closed=exchangeLocalSession(socketPath,request,putgd::test::scaled(3000),2048);
  QVERIFY(closed.sent);QCOMPARE(closed.errorCode,QString("transport_failed"));QVERIFY(closed.response.isEmpty());
  server.join();::close(listener);
  auto absent=exchangeLocalSession(d.filePath("missing.sock"),request,putgd::test::scaled(500),2048);
  QVERIFY(!absent.connected);QVERIFY(!absent.sent);
 }
 void recoversOwnedStaleSocket() {
  QTemporaryDir d;const auto runtime=d.filePath("runtime");QVERIFY(QDir().mkpath(runtime));const auto path=QFile::encodeName(runtime+"/session.sock");sockaddr_un address{};address.sun_family=AF_UNIX;QVERIFY(path.size()<qsizetype(sizeof(address.sun_path)));std::memcpy(address.sun_path,path.constData(),path.size()+1);
  const int fd=::socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0);QVERIFY(fd>=0);const int result=::bind(fd,reinterpret_cast<sockaddr*>(&address),sizeof(address));::close(fd);QCOMPARE(result,0);
  ProviderRegistry providers;SettingsService settings(d.filePath("config.json"));Source source;OperationService operations(d.filePath("data"),settings,providers,source);HistoryService history(operations);LocalServer server(settings,operations,history);QVERIFY(server.listen(runtime));
  QLocalSocket client;client.connectToServer(server.socketPath());QVERIFY(client.waitForConnected(1000));client.write(request(server.socketPath()));QVERIFY(client.waitForBytesWritten(1000));QVERIFY(QJsonDocument::fromJson(receive(client)).object()["ok"].toBool());
 }
 // #2349 Item 1: setup.signOut rejects Google Drive-only options (localOnly, eraseAll) for
 // non-Drive providers before starting any sign-out job, while preserving no-input sign-out
 // for non-Drive providers and allowing both options for Google Drive.
 void signOutRejectsDriveOnlyOptionsForNonDriveProviders() {
  QTemporaryDir d;
  ProviderRegistry providers;
  SettingsService settings(d.filePath("config.json"),[](const QString&,const QJsonObject&){return Error{};});
  auto doc=Settings::defaults();
  const QJsonObject sessRef{{"mode","session"},{"reference",QJsonValue::Null}};
  doc["profiles"]=QJsonArray{
   QJsonObject{{"id","nc"},{"label","Nextcloud"},{"provider","nextcloud"},{"settings",QJsonObject{}},{"credentials",sessRef}},
   QJsonObject{{"id","wd"},{"label","WebDAV"},{"provider","webdav"},{"settings",QJsonObject{}},{"credentials",sessRef}},
   QJsonObject{{"id","pd"},{"label","Proton"},{"provider","proton-drive"},{"settings",QJsonObject{}},{"credentials",sessRef}},
   QJsonObject{{"id","gd"},{"label","Drive"},{"provider","google-drive"},{"settings",QJsonObject{}},{"credentials",sessRef}},
   QJsonObject{{"id","dbx"},{"label","Dropbox"},{"provider","dropbox"},{"settings",QJsonObject{}},{"credentials",sessRef}}
  };
  QVERIFY(!settings.save(doc,{}).error);
  Source source;
  OperationService operations(d.filePath("data"),settings,providers,source);
  HistoryService history(operations);
  CredentialStore credentials;
  SetupService setup(settings,credentials,{});
  QStringList startedProfiles;
  QList<QJsonObject> startedInputs;
  setup.setProviderSetup([&](const QString& kind,const Destination& dest,const QJsonObject& input,JsonReply finish,std::function<void(QJsonObject)>){
   if(kind=="signOut"){startedProfiles.append(dest.profileId);startedInputs.append(input);}
   finish({},{{"revoked",false}});
  });
  LocalServer server(settings,operations,history);
  server.setSetupService(&setup);
  QVERIFY(server.listen(d.filePath("runtime")));

  auto callSignOut=[&](const QString& profileId,std::optional<QJsonObject> input) -> QJsonObject {
   QJsonObject params{{"profileId",profileId},{"expectedRevision",settings.revision()}};
   if(input)params["input"]=*input;
   const QByteArray frame=QJsonDocument(QJsonObject{{"schemaVersion",1},{"requestId","so-"+profileId},{"session",server.socketPath()},{"method","setup.signOut"},{"params",params}}).toJson(QJsonDocument::Compact)+'\n';
   QLocalSocket client;client.connectToServer(server.socketPath());
   if(!client.waitForConnected(1000))return {};
   client.write(frame);
   if(!client.waitForBytesWritten(1000))return {};
   return QJsonDocument::fromJson(receive(client)).object();
  };

  // Non-Drive providers must reject localOnly and eraseAll before starting any setup job.
  for(const QString& pid : {QStringLiteral("nc"),QStringLiteral("wd"),QStringLiteral("pd")}) {
   const auto rLocalTrue=callSignOut(pid,QJsonObject{{"localOnly",true}});
   QVERIFY(!rLocalTrue["ok"].toBool());
   QCOMPARE(rLocalTrue["error"].toObject()["code"].toString(),QString("invalid_request"));
   const auto rLocalFalse=callSignOut(pid,QJsonObject{{"localOnly",false}});
   QVERIFY(!rLocalFalse["ok"].toBool());
   QCOMPARE(rLocalFalse["error"].toObject()["code"].toString(),QString("invalid_request"));
   const auto rErase=callSignOut(pid,QJsonObject{{"eraseAll",true}});
   QVERIFY(!rErase["ok"].toBool());
   QCOMPARE(rErase["error"].toObject()["code"].toString(),QString("invalid_request"));
  }
  QVERIFY(startedProfiles.isEmpty());

  // Existing no-input sign-out still works for Nextcloud, WebDAV, and Proton Drive.
  for(const QString& pid : {QStringLiteral("nc"),QStringLiteral("wd"),QStringLiteral("pd")}) {
   const auto rOk=callSignOut(pid,std::nullopt);
   QVERIFY2(rOk["ok"].toBool(),qPrintable(QJsonDocument(rOk).toJson(QJsonDocument::Compact)));
   QCoreApplication::processEvents();
  }
  QCOMPARE(startedProfiles,QStringList({"nc","wd","pd"}));

  // Google Drive and Dropbox both accept localOnly and eraseAll options.
  const auto rGd=callSignOut(QStringLiteral("gd"),QJsonObject{{"localOnly",true},{"eraseAll",false}});
  QVERIFY2(rGd["ok"].toBool(),qPrintable(QJsonDocument(rGd).toJson(QJsonDocument::Compact)));
  QCoreApplication::processEvents();
  QCOMPARE(startedProfiles.last(),QString("gd"));
  QCOMPARE(startedInputs.last()["localOnly"].toBool(),true);
  QCOMPARE(startedInputs.last()["eraseAll"].toBool(),false);

  const auto rDbx=callSignOut(QStringLiteral("dbx"),QJsonObject{{"localOnly",true},{"eraseAll",false}});
  QVERIFY2(rDbx["ok"].toBool(),qPrintable(QJsonDocument(rDbx).toJson(QJsonDocument::Compact)));
  QCoreApplication::processEvents();
  QCOMPARE(startedProfiles.last(),QString("dbx"));
  QCOMPARE(startedInputs.last()["localOnly"].toBool(),true);
  QCOMPARE(startedInputs.last()["eraseAll"].toBool(),false);
 }
 void passiveAccountInspectionOnlyAcceptsProtonAndBooleans() {
  QTemporaryDir d;
  ProviderRegistry providers;
  SettingsService settings(d.filePath("config.json"),[](const QString&,const QJsonObject&){return Error{};});
  auto doc=Settings::defaults();
  const QJsonObject ref{{"mode","keychain"},{"reference","putgd/proton/synthetic"}};
  doc["profiles"]=QJsonArray{
   QJsonObject{{"id","pd"},{"label","Proton"},{"provider","proton-drive"},{"settings",QJsonObject{}},{"credentials",ref}},
   QJsonObject{{"id","wd"},{"label","WebDAV"},{"provider","webdav"},{"settings",QJsonObject{}},{"credentials",ref}}
  };
  QVERIFY(!settings.save(doc,{}).error);
  Source source;
  OperationService operations(d.filePath("data"),settings,providers,source);
  HistoryService history(operations);
  CredentialStore credentials;
  SetupService setup(settings,credentials,{});
  QList<QJsonObject> inputs;
  setup.setProviderSetup([&](const QString&,const Destination&,const QJsonObject& input,JsonReply finish,auto){
   inputs.append(input);
   finish({},{});
  });
  LocalServer server(settings,operations,history);
  server.setSetupService(&setup);
  QVERIFY(server.listen(d.filePath("runtime")));
  const auto inspect=[&](const QString& profile,const QJsonValue& passive)->QJsonObject {
   const QJsonObject params{{"profileId",profile},{"expectedRevision",settings.revision()},{"passive",passive}};
   const auto request=QJsonDocument(QJsonObject{{"schemaVersion",1},{"requestId","inspect-fixture"},{"session",server.socketPath()},
                                               {"method","setup.inspectAccount"},{"params",params}}).toJson(QJsonDocument::Compact)+'\n';
   QLocalSocket client;client.connectToServer(server.socketPath());
   if(!client.waitForConnected(1000))return {};
   client.write(request);
   return QJsonDocument::fromJson(receive(client)).object();
  };
  for(const auto& reply:{inspect("pd","true"),inspect("wd",true),inspect("wd",false)})
   QCOMPARE(reply["error"].toObject()["code"].toString(),QString("invalid_request"));
  QVERIFY(inputs.isEmpty());
  QVERIFY(inspect("pd",true)["ok"].toBool());
  QCoreApplication::processEvents();
  QVERIFY(inspect("pd",false)["ok"].toBool());
  QCOMPARE(inputs,(QList<QJsonObject>{{{"passive",true}},{{"passive",false}}}));
 }
 void rejectedFieldsAndWindowAliases() {
  QElapsedTimer elapsed;elapsed.start();
  QTemporaryDir dir;
  ProviderRegistry providers;
  SettingsService settings(dir.filePath("config.json"));
  Source source;
  OperationService operations(dir.filePath("data"),settings,providers,source);
  HistoryService history(operations);
  LocalServer server(settings,operations,history);
  PUTGD_TRY_VERIFY(operations.ready());
  PageService pages(operations);server.setPageService(&pages);
  server.setUiCommand([](const QString&,const QJsonObject& params,JsonReply reply){reply({},params);});
  const auto call=[&](const QString& method,const QJsonObject& params){
   QJsonObject response;
   server.dispatch({{"schemaVersion",1},{"requestId","fixture"},{"session",server.socketPath()},
                    {"method",method},{"params",params}},[&](Error error,QJsonObject result){
    response=LocalServer::response("fixture",error,result);
   });
   return response;
  };
  const auto rejected=[&](const QString& method,const QJsonObject& params,const QString& field,const QString& reason){
   const auto error=call(method,params)["error"].toObject();
   QCOMPARE(error["code"].toString(),QString("invalid_request"));
   QCOMPARE(error["details"].toObject(),(QJsonObject{{"field",field},{"reason",reason}}));
  };
  rejected("page.addToDraft",{{"historyIds",QJsonArray{}}},"historyIds","invalid_value");
  rejected("page.addToDraft",{{"historyIds",QJsonArray{"id"}},{"unexpected",true}},"params","unexpected_field");
  rejected("page.addToDraft",{},"params","missing");
  rejected("recording.review",{{"action","setTrim"},{"id","id"},{"end",QJsonValue::Null},{"cutId",42}},"cutId","invalid_value");
  rejected("editor.view",{{"id","id"},{"delta",QJsonArray{1}}},"delta","invalid_value");
  rejected("ui.encryptedLinks",{{"action","mode"},{"mode","invalid"}},"mode","invalid_value");
  rejected("ui.hotkeys",{{"action","set"},{"hotkeyAction","region"},{"shortcut",""}},"shortcut","invalid_value");
  rejected("ui.errorLog",{{"action","step"},{"step","unknown"}},"step","invalid_value");
  rejected("ui.show",{{"view","settings"},{"encrypt",true}},"encrypt","invalid_value");
  rejected("ui.show",{{"view","settings"},{"untrusted-name","untrusted-value"}},"params","unexpected_field");
  rejected("settings.patch",{{"patch",QJsonObject{}}},"expectedRevision","missing");
  rejected("settings.patch",{{"patch",QJsonObject{}},{"expectedRevision",3}},"expectedRevision","invalid_value");
  rejected("ui.history",{{"action","setFilter"},{"key","untrusted-value"},{"value","true"}},"key","invalid_value");
  rejected("ui.gcsDestination",{{"action","set"},{"field","bucket"},{"value",42}},"value","invalid_value");
  for(const auto* method:{"ui.r2Destination","ui.gcsDestination"}){
   for(const QString prefix:{"connectTimeout","requestTimeout"}){
    QJsonObject params{{"action","set"},{"field",prefix+"Seconds"},{"value","5"}};
    const auto result=call(method,params)["result"].toObject();
    params["field"]=prefix+"Ms";
    QCOMPARE(result,params);
    QCOMPARE(call(method,params)["result"].toObject(),params);
   }
  }
  for(const auto* method:{"ui.gdriveDestination","ui.dropboxDestination"})
   for(const auto* field:{"connectTimeoutSeconds","requestTimeoutSeconds"})
    rejected(method,{{"action","set"},{"field",field},{"value","5"}},"field","invalid_value");
  for(const auto* key:{"includeCancelled","includeCanceled"}){
   const auto set=call("ui.history",{{"action","setFilter"},{"key",key},{"value","true"}})["result"].toObject();
   QCOMPARE(set["key"].toString(),QString("includeCanceled"));
   const auto result=call("ui.history",{{"action","removeFilter"},{"key",key}})["result"].toObject();
   QCOMPARE(result["key"].toString(),QString("includeCanceled"));
  }
  qInfo("session_validation_ms=%lld",elapsed.elapsed());
 }
#endif
};
QTEST_GUILESS_MAIN(LocalIpcContract)
#include "test_local_ipc.moc"

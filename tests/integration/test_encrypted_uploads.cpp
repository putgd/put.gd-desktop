#include "fixtures/U2Fixtures.h"
#include "fixtures/Waits.h"
#include "encrypt/EncryptCrypto.h"
#include "encrypt/EncryptPage.h"
#include "app/EncryptCheck.h"
#include "core/EncryptJob.h"
#include "app/LocalServer.h"
#include "app/HistoryService.h"
#include "core/HistoryStore.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <QBuffer>
#include <QDir>
#include <QDirIterator>
#include <atomic>
#include <thread>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QUuid>
#include <QSqlQuery>
#include <QSqlDatabase>
using namespace putgd;using namespace putgd::test;
namespace {
// A destination that keeps what it was sent, by name, and serves it under one public folder:
// the encrypted page and its data file are read back from here as a browser would get them.
class KeepingProvider final:public StorageProvider {
public:
 OpaqueProvider storage;mutable QMutex mutex;QHash<QString,QByteArray> files;QString encryptUnavailable;bool encryptSplit=true,privateUploads=false;int failNext=0;QString linkBase=QStringLiteral("https://files.example.invalid/f/");
 ProviderCapabilities capabilities(const Destination& d) const override {auto c=storage.capabilities(d);c.encryptUnavailable=encryptUnavailable;c.encryptSplit=encryptSplit;c.privateUploads=privateUploads;return c;}
 QString serializationKey(const Destination& d,const QJsonObject& o,const QString& n) const override {return storage.serializationKey(d,o,n);}
 Error validateSettings(const QJsonObject& s) const override {return storage.validateSettings(s);}
 void checkName(const Destination& d,const QString& n,std::function<void(NameCheck)> cb,std::shared_ptr<std::atomic_bool> c={}) override {storage.checkName(d,n,cb,c);}
 void upload(const UploadRequest& r,std::function<void(UploadResult)> cb) override {
  {QMutexLocker lock(&mutex);if(failNext>0){--failNext;cb({"failed",{},{"fixture_failed","Synthetic failure",{}}});return;}}
  QFile file(r.artifact.path);QByteArray bytes;if(file.open(QIODevice::ReadOnly))bytes=file.readAll();
  storage.upload(r,[this,r,bytes,cb](UploadResult result){
   if(result.status=="uploaded"){QMutexLocker lock(&mutex);files.insert(r.candidate,bytes);result.receipt.directUrl=linkBase+r.candidate;}
   cb(result);
  });
 }
 void stat(const StorageReceipt& r,std::function<void(StatResult)> cb) override {storage.stat(r,cb);}
 void reconcile(const UploadRequest& r,std::function<void(StatResult)> cb) override {storage.reconcile(r,[this,r,cb](StatResult stat){if(stat.status=="own")stat.receipt.directUrl=linkBase+r.candidate;cb(stat);});}
 void remove(const DeleteRequest& r,DurableCheckpoint d,std::function<void(DeleteResult)> cb) override {storage.remove(r,d,cb);}
 QByteArray file(const QString& name) const {QMutexLocker lock(&mutex);return files.value(name);}
 int count() const {QMutexLocker lock(&mutex);return int(files.size());}
};
// A stand-in for putgd-cli --encrypt-job: reads the request, sets $page to its page path, then runs `body`.
QString encryptHelper(const QTemporaryDir& dir,const QString& body) {
 const auto path=dir.filePath("helper.sh");QFile script(path);
 if(!script.open(QIODevice::WriteOnly))return {};
 script.write(("#!/bin/sh\nrequest=$(cat)\npage=$(printf '%s' \"$request\" | sed -n 's/.*\"page\":\"\\([^\"]*\\)\".*/\\1/p')\n"+body).toUtf8());script.close();
 QFile::setPermissions(path,QFileDevice::ReadOwner|QFileDevice::WriteOwner|QFileDevice::ExeOwner);return path;
}
Artifact input(const QTemporaryDir& dir) {Artifact file;file.path=fixture(dir.path(),"in.txt","plain");file.bytes=5;file.name="in.txt";file.mime="text/plain";return file;}
QByteArray read(const QString& path) {QFile file(path);return file.open(QIODevice::ReadOnly)?file.readAll():QByteArray();}
// Every History record (the projection agents and the window read), raw.
QByteArray rawHistory(const QString& path){QByteArray out;{auto db=QSqlDatabase::addDatabase("QSQLITE","raw-history");db.setDatabaseName(path);if(db.open()){QSqlQuery q(db);if(q.exec("SELECT data FROM history"))while(q.next())out+=q.value(0).toByteArray();}db.close();}QSqlDatabase::removeDatabase("raw-history");return out;}
QByteArray pattern(qint64 size) {QByteArray out(size,'\0');for(qint64 i=0;i<size;++i)out[i]=char((i*131+17)%253);return out;}
// Opens an encrypted page as a recipient would: the page, and for the split form its data file beside it.
Error open(const KeepingProvider& provider,const QString& link,const QString& passphrase,QByteArray& plain,encrypt::Meta& meta) {
 const auto hash=link.indexOf('#');if(hash<0)return {"no_key","no key",{}};
 const auto name=QUrl(link.left(hash)).fileName();encrypt::ParsedPage parsed;
 if(auto e=encrypt::parsePage(provider.file(name),parsed))return e;
 const auto container=parsed.split?provider.file(parsed.bin):QByteArray::fromBase64(parsed.base64);
 QBuffer input;input.setData(container);input.open(QIODevice::ReadOnly);plain.clear();
 return encrypt::open(input,container.size(),encrypt::keyFromFragment(link.mid(hash)),passphrase,[&plain](const char* d,qint64 n){plain.append(d,n);return true;},&meta);
}
struct Fixture {
 QTemporaryDir dir;ProviderRegistry registry;std::shared_ptr<KeepingProvider> provider=std::make_shared<KeepingProvider>();
 std::unique_ptr<SettingsService> settings;Source source;std::unique_ptr<OperationService> operations;
 QString checkState="passed",passphrase;
 explicit Fixture(const QJsonObject& encrypt,const QString& sharing={}) {
  registry.add("opaque",provider);provider->privateUploads=sharing=="private";
  settings=std::make_unique<SettingsService>(dir.filePath("config.json"),[this](auto id,auto value){return registry.validate(id,value);});
  auto doc=configuration(dir.path());auto profiles=doc["profiles"].toArray();auto profile=profiles[0].toObject();if(!encrypt.isEmpty())profile["encrypt"]=encrypt;profiles[0]=profile;doc["profiles"]=profiles;
  if(!sharing.isEmpty())doc["captureDefaults"]=QJsonObject{{"destination","upload"},{"profileId","test"},{"publicationMode",sharing}};
  if(!settings->save(doc,{}))qFatal("settings");
  operations=std::make_unique<OperationService>(dir.filePath("data"),*settings,registry,source);
  operations->setEncryptHelperForTesting(QStringLiteral(PUTGD_CLI_PATH));
  operations->setEncryptHooks([this](const QString&,const QJsonObject&){return QJsonObject{{"state",checkState},{"reason","Synthetic check refusal."}};},[this](const QString&,const QJsonObject&){return passphrase;});
 }
 // Uploads one file and waits until its operation ends; returns the operation.
 Operation upload(const QByteArray& bytes,const QString& name,const QJsonObject& encrypt={}) {
  const auto path=fixture(dir.path(),name,bytes);QString id;
  operations->uploadFiles({path},"test",{},[&](Error e,QJsonObject r){if(!e)id=r["operationId"].toString();else id="error:"+e.code;},"report",encrypt);
  if(!waitFor([&]{return !id.isEmpty();},10000)||id.startsWith("error:"))return {};
  HistoryStore journal(operations->databasePath());
  (void)waitFor([&]{return !journal.operation(id).active()&&operations->diagnostics()["activeOperations"].toInt()==0;},120000);
  return journal.operation(id);
 }
 QJsonObject detail(const QString& id) {HistoryStore journal(operations->databasePath());return journal.detail(id);}
 // Several files in one upload.
 Operation uploadAll(const QStringList& names) {
  QStringList paths;for(const auto& name:names)paths.append(fixture(dir.path(),name,name.toUtf8()));QString id;
  operations->uploadFiles(paths,"test",{},[&](Error e,QJsonObject r){id=e?"error:"+e.code:r["operationId"].toString();},"report");
  if(!waitFor([&]{return !id.isEmpty();},10000)||id.startsWith("error:"))return {};
  HistoryStore journal(operations->databasePath());
  (void)waitFor([&]{return !journal.operation(id).active()&&operations->diagnostics()["activeOperations"].toInt()==0;},120000);
  return journal.operation(id);
 }
};
// Serves what the provider keeps at http://127.0.0.1:<port>/f/<name> as text/html, as a link
// address would, with `extra` bytes after it; a probe on this computer may use plain http.
struct LinkServer {
 const KeepingProvider& provider;QByteArray extra;int listener=-1;quint16 port=0;std::thread thread;std::atomic_bool stop{false};
 LinkServer(const KeepingProvider& keeping,QByteArray more):provider(keeping),extra(std::move(more)) {
  listener=::socket(AF_INET,SOCK_STREAM,0);sockaddr_in address{};address.sin_family=AF_INET;address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
  socklen_t size=sizeof(address);
  if(::bind(listener,reinterpret_cast<sockaddr*>(&address),size)!=0||::listen(listener,8)!=0||::getsockname(listener,reinterpret_cast<sockaddr*>(&address),&size)!=0)return;
  port=ntohs(address.sin_port);
  thread=std::thread([this]{while(!stop){const int client=::accept(listener,nullptr,nullptr);if(client<0)break;
   QByteArray request;char chunk[4096];while(!request.contains("\r\n\r\n")){const auto n=::read(client,chunk,sizeof(chunk));if(n<=0)break;request.append(chunk,n);}
   const auto target=request.split(' ').value(1);const auto body=provider.file(QString::fromLatin1(target.mid(target.lastIndexOf('/')+1)))+extra;
   const auto reply="HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: "+QByteArray::number(body.size())+"\r\nConnection: close\r\n\r\n"+body;
   for(qsizetype sent=0;sent<reply.size();){const auto n=::send(client,reply.constData()+sent,size_t(reply.size()-sent),MSG_NOSIGNAL);if(n<=0)break;sent+=n;}
   ::close(client);}});
 }
 QString base() const {return QStringLiteral("http://127.0.0.1:%1/f/").arg(port);}
 ~LinkServer(){stop=true;::shutdown(listener,SHUT_RDWR);::close(listener);if(thread.joinable())thread.join();}
};
}
// Encrypted links (#2079) through the upload pipeline: what is sent, the link, Retry and History.
class EncryptedUploadsTest:public QObject {
 Q_OBJECT
private slots:
 void initTestCase() {QVERIFY(QFileInfo(QStringLiteral(PUTGD_CLI_PATH)).isExecutable());}
 // A destination set to encrypt uploads an encrypted page under a random name; its link carries the
 // key after #, opens to the file with its name, and is what History and the clipboard copy.
 void encryptedUploadSendsOnlyThePage() {
  Fixture f({{"mode","on"}});PUTGD_TRY_VERIFY(f.operations->ready());
  const auto bytes=QByteArray("a secret capture, not for the bucket\n");
  const auto op=f.upload(bytes,"Screen-Capture-secret.txt");
  QCOMPARE(op.stateName(),QString("completed"));const auto item=op.items.first();
  QVERIFY(item.encrypted());QCOMPARE(item.encrypt["form"].toString(),QString("inline"));QVERIFY(!item.encrypt["passphrase"].toBool());
  QVERIFY2(QRegularExpression("^[A-Za-z0-9]{12}\\.html$").match(item.candidate).hasMatch(),qPrintable(item.candidate));
  QCOMPARE(f.provider->count(),1);QVERIFY(!f.provider->file(item.candidate).contains("secret"));
  // #2405: the size checked before upload is never smaller than the page sent, and only the meta record's room apart.
  const auto bound=encrypt::encryptedSize(bytes.size(),false);const auto sentPage=f.provider->file(item.candidate).size();
  QVERIFY2(sentPage<=bound.page&&bound.page-sentPage<=(encrypt::maximumMetaBytes+4)*4/3+4,qPrintable(QString("%1 %2").arg(sentPage).arg(bound.page)));QCOMPARE(bound.data,qint64(0));
  // The artifact is still the file: previews and local copies use it.
  QCOMPARE(item.artifact.name,QString("Screen-Capture-secret.txt"));
  const auto link=item.link();QVERIFY(link.startsWith(item.receipt.directUrl+"#v1."));QCOMPARE(link.size(),item.receipt.directUrl.size()+47);
  QByteArray plain;encrypt::Meta meta;const auto e=open(*f.provider,link,{},plain,meta);QVERIFY2(!e,qPrintable(e.message));
  QCOMPARE(plain,bytes);QCOMPARE(meta.name,QString("Screen-Capture-secret.txt"));QCOMPARE(meta.type,item.artifact.mime);
  QVERIFY(f.source.copiedTexts.contains(link));
  const auto record=f.detail(item.artifact.id);QCOMPARE(record["link"].toString(),link);QVERIFY(record["encrypted"].toBool());
  QVERIFY(!record["encrypt"].toObject()["page"].toObject().contains("path"));
  // The public operation keeps the private files private.
  QVERIFY(!op.publicJson()["items"].toArray()[0].toObject()["encrypt"].toObject()["page"].toObject().contains("path"));
 }
 // The upload's own choice beats the destination's, both ways.
 void perUploadChoiceOverridesTheDestination() {
  Fixture off({});PUTGD_TRY_VERIFY(off.operations->ready());
  auto op=off.upload("plain","a.txt",{{"enabled",true}});QVERIFY(op.items.first().encrypted());
  Fixture on({{"mode","on"}});PUTGD_TRY_VERIFY(on.operations->ready());
  op=on.upload("plain","b.txt",{{"enabled",false}});QVERIFY(op.items.first().encrypt.isEmpty());QCOMPARE(on.provider->file("b.txt"),QByteArray("plain"));
 }
 // Encrypting that was asked for and can't happen here never uploads the file unencrypted.
 void encryptingThatCantHappenUploadsNothing_data() {
  QTest::addColumn<QString>("check");QTest::addColumn<QString>("unavailable");QTest::addColumn<QString>("mode");QTest::addColumn<QString>("code");
  QTest::newRow("untested")<<"untested"<<""<<"on"<<"encrypt_check_required";
  QTest::newRow("destination-type")<<"passed"<<"Proton Drive already encrypts files end to end."<<"on"<<"encrypt_unavailable";
  QTest::newRow("passphrase-not-loaded")<<"passed"<<""<<"passphrase"<<"encrypt_passphrase_locked";
 }
 void encryptingThatCantHappenUploadsNothing() {
  QFETCH(QString,check);QFETCH(QString,unavailable);QFETCH(QString,mode);QFETCH(QString,code);
  QJsonObject encrypt{{"mode",mode}};if(mode=="passphrase")encrypt["passphraseCredentials"]=QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}};
  Fixture f(encrypt);f.checkState=check;f.provider->encryptUnavailable=unavailable;PUTGD_TRY_VERIFY(f.operations->ready());
  const auto op=f.upload("must stay home","c.txt");
  QCOMPARE(op.items.first().uploadStatus,QString("failed"));QCOMPARE(op.items.first().error.code,code);QCOMPARE(f.provider->count(),0);
  // Once what refused it is put right, Retry encrypts it and sends the page, never the file.
  f.checkState="passed";f.provider->encryptUnavailable.clear();f.passphrase="put right";
  bool accepted=false;f.operations->retry(op.id,[&](Error e,QJsonObject){QVERIFY2(!e,qPrintable(e.message));accepted=true;});PUTGD_TRY_VERIFY(accepted);
  HistoryStore journal(f.operations->databasePath());PUTGD_TRY_COMPARE(journal.operation(op.id).items.first().uploadStatus,QString("uploaded"));
  const auto item=journal.operation(op.id).items.first();QVERIFY(item.encrypted());QCOMPARE(f.provider->count(),1);QVERIFY(f.provider->file(item.candidate).startsWith("<!doctype html>"));
 }
 // #2118, through the session socket as putgd-cli and MCP send them: a request that asks to encrypt
 // where the check hasn't passed gets its error envelope, and no operation, History row or capture
 // starts. Another installation is refused for that first; a recording asking to encrypt keeps its
 // own invalid_request.
 void encryptRequestsAreRefusedAtTheSocket() {
  Fixture f({});f.checkState="untested";f.operations->setInstallation("appimage");PUTGD_TRY_VERIFY(f.operations->ready());
  HistoryService history(*f.operations);LocalServer server(*f.settings,*f.operations,history);QVERIFY(server.listen(f.dir.filePath("runtime")));
  const auto call=[&](const QString& method,const QJsonObject& params){auto answer=std::make_shared<std::pair<bool,Error>>();
   server.dispatch({{"schemaVersion",1},{"requestId","encrypt-refusal"},{"session",server.socketPath()},{"method",method},{"params",params}},[answer](Error e,QJsonObject){answer->first=true;answer->second=e;});
   (void)waitFor([&]{return answer->first;});return answer->second;};
  const auto path=fixture(f.dir.path(),"r.txt","stays home");const QJsonObject encrypt{{"enabled",true}};
  const auto says=QString("Synthetic opaque provider needs one passed Test upload and link before it can encrypt.");
  auto e=call("upload.files",{{"paths",QJsonArray{path}},{"profileId","test"},{"encrypt",encrypt}});
  QCOMPARE(e.code,QString("encrypt_check_required"));QVERIFY2(e.message.startsWith(says),qPrintable(e.message));QVERIFY(e.message.endsWith("Or upload it without encryption."));
  e=call("upload.files",{{"paths",QJsonArray{path}},{"encrypt",encrypt}});QCOMPARE(e.code,QString("encrypt_check_required"));
  e=call("upload.files",{{"paths",QJsonArray{path}},{"installation","system"},{"encrypt",encrypt}});QCOMPARE(e.code,QString("installation_mismatch"));
  e=call("action.invoke",{{"action","region"},{"encrypt",true}});QCOMPARE(e.code,QString("encrypt_check_required"));QVERIFY(e.message.startsWith(says));
  e=call("action.invoke",{{"action","record"},{"encrypt",true}});QCOMPARE(e.code,QString("invalid_request"));
  QCOMPARE(f.source.reads,0);QCOMPARE(f.operations->diagnostics()["activeOperations"].toInt(),0);
  HistoryStore journal(f.operations->databasePath());QCOMPARE(journal.list({}).total,qint64(0));QCOMPARE(f.provider->count(),0);
 }
 // A private upload gets no link, and an encrypted file opens only from its link: it is refused
 // before encrypting, never sent, and the editor's toggle says why.
 void privateUploadIsNeverEncrypted() {
  Fixture f({{"mode","on"}},"private");PUTGD_TRY_VERIFY(f.operations->ready());
  const auto op=f.upload("no link to open it","p.txt");const auto item=op.items.first();
  QCOMPARE(item.uploadStatus,QString("failed"));QCOMPARE(item.error.code,QString("encrypt_needs_link"));QVERIFY(item.error.message.contains("Private upload"));
  QVERIFY(item.encrypt.isEmpty());QCOMPARE(f.provider->count(),0);QCOMPARE(f.provider->storage.uploads.load(),0);
  // Encrypt off, the same upload goes out privately.
  const auto plain=f.upload("no link to open it","q.txt",{{"enabled",false}});QCOMPARE(plain.items.first().uploadStatus,QString("uploaded"));QCOMPARE(f.provider->count(),1);
 }
 // With a passphrase, the link alone opens nothing.
 void passphraseIsNeededBesideTheLink() {
  Fixture f({{"mode","passphrase"},{"passphraseCredentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}});
  f.passphrase="correct horse";PUTGD_TRY_VERIFY(f.operations->ready());
  const auto op=f.upload("behind two locks","d.txt");const auto item=op.items.first();
  QVERIFY(item.encrypted());QVERIFY(item.encrypt["passphrase"].toBool());
  QByteArray plain;encrypt::Meta meta;
  QCOMPARE(open(*f.provider,item.link(),{},plain,meta).code,QString("encrypt_passphrase_required"));
  QCOMPARE(open(*f.provider,item.link(),"wrong",plain,meta).code,QString("encrypt_passphrase"));
  QVERIFY(!open(*f.provider,item.link(),"correct horse",plain,meta));QCOMPARE(plain,QByteArray("behind two locks"));
  QVERIFY(!QJsonDocument(op.toJson()).toJson().contains("correct horse"));
 }
 // A passphrase that came with the request (putgd-cli upload --passphrase-file) is never kept:
 // a Retry that still has to encrypt refuses rather than encrypt without it.
 void retryNeverEncryptsWithoutTheRequestsPassphrase() {
  Fixture f({{"mode","on"}});f.checkState="untested";PUTGD_TRY_VERIFY(f.operations->ready());
  const auto op=f.upload("needs its passphrase","p.txt",{{"enabled",true},{"passphrase","given once"}});
  QCOMPARE(op.items.first().error.code,QString("encrypt_check_required"));QCOMPARE(op.encrypt["passphraseFrom"].toString(),QString("request"));
  QVERIFY(!QJsonDocument(op.toJson()).toJson().contains("given once"));
  f.checkState="passed";bool accepted=false;f.operations->retry(op.id,[&](Error e,QJsonObject){QVERIFY2(!e,qPrintable(e.message));accepted=true;});PUTGD_TRY_VERIFY(accepted);
  HistoryStore journal(f.operations->databasePath());PUTGD_TRY_COMPARE(journal.operation(op.id).items.first().error.code,QString("encrypt_passphrase_missing"));
  QCOMPARE(f.provider->count(),0);
 }
 // The probe passes only for exactly the page sent: one byte more fails.
 void encryptCheckNeedsExactlyThePage_data() {
  QTest::addColumn<QByteArray>("extra");QTest::addColumn<QString>("state");
  QTest::newRow("exact")<<QByteArray()<<"passed";QTest::newRow("one byte more")<<QByteArray("x")<<"failed";
 }
 void encryptCheckNeedsExactlyThePage() {
  QFETCH(QByteArray,extra);QFETCH(QString,state);
  KeepingProvider provider;QTemporaryDir dir;LinkServer server(provider,extra);QVERIFY(server.port);provider.linkBase=server.base();
  const QJsonObject profile{{"provider","opaque"},{"settings",QJsonObject{{"workspace","w"}}},{"credentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}};
  const auto result=runEncryptCheck(provider,encryptCheckDestination("test",profile,"revision-7"),dir.filePath("encrypt-check"),QStringLiteral(PUTGD_CLI_PATH),{});
  QCOMPARE(result["state"].toString(),state);
  if(state=="failed")QCOMPARE(result["reason"].toString(),QString("The destination changed the test page's bytes, so put.gd's encrypted links and albums can't open there."));
 }
 // Retry sends the same encrypted page, so a link someone already has keeps working.
 void retryUploadsTheSameCiphertext() {
  Fixture f({{"mode","on"}});f.provider->failNext=1;PUTGD_TRY_VERIFY(f.operations->ready());
  auto op=f.upload("retry me","e.txt");auto item=op.items.first();
  QCOMPARE(item.uploadStatus,QString("failed"));QVERIFY(item.encrypted());
  const auto key=item.encrypt["key"].toString(),page=item.encrypt["page"].toObject()["sha256"].toString(),name=item.candidate;
  bool accepted=false;f.operations->retry(op.id,[&](Error e,QJsonObject){QVERIFY2(!e,qPrintable(e.message));accepted=true;});PUTGD_TRY_VERIFY(accepted);
  HistoryStore journal(f.operations->databasePath());PUTGD_TRY_COMPARE(journal.operation(op.id).items.first().uploadStatus,QString("uploaded"));
  item=journal.operation(op.id).items.first();
  QCOMPARE(item.encrypt["key"].toString(),key);QCOMPARE(item.encrypt["page"].toObject()["sha256"].toString(),page);QCOMPARE(item.candidate,name);
  QCOMPARE(QString::fromLatin1(QCryptographicHash::hash(f.provider->file(name),QCryptographicHash::Sha256).toHex()),page);
 }
 // Over 64 MB: the page and its data file side by side; the page fetches ./NAME.bin.
 void largeFilesEncryptAsPageAndDataFile() {
  Fixture f({{"mode","on"}});PUTGD_TRY_VERIFY(f.operations->ready());
  const auto bytes=pattern(encrypt::inlineLimit+12345);
  const auto op=f.upload(bytes,"recording.webm");const auto item=op.items.first();
  QCOMPARE(op.stateName(),QString("completed"));QVERIFY(item.encrypted());QCOMPARE(item.encrypt["form"].toString(),QString("split"));
  const auto data=item.encrypt["data"].toObject();QCOMPARE(data["uploadStatus"].toString(),QString("uploaded"));
  QVERIFY(QRegularExpression("^[A-Za-z0-9]{12}\\.bin$").match(data["candidate"].toString()).hasMatch());
  QCOMPARE(f.provider->count(),2);
  // The page is the viewer and its data element only; the bytes are in the data file.
  QVERIFY(f.provider->file(item.candidate).size()<encrypt::viewer().size()+1024);
  // #2405: the bound checked before upload covers both, and the data file only by the meta record's room.
  const auto bound=encrypt::encryptedSize(bytes.size(),true);const auto sentData=f.provider->file(data["candidate"].toString()).size();
  QCOMPARE(qint64(f.provider->file(item.candidate).size()),bound.page);
  QVERIFY2(sentData<=bound.data&&bound.data-sentData<=encrypt::maximumMetaBytes+4,qPrintable(QString("%1 %2").arg(sentData).arg(bound.data)));
  QByteArray plain;encrypt::Meta meta;const auto e=open(*f.provider,item.link(),{},plain,meta);QVERIFY2(!e,qPrintable(e.message));QCOMPARE(plain,bytes);
 }
 // #2436: an encrypted link is given out only where its page opens safely: https, or http on this computer. A destination
 // that answers an upload with a plain http link elsewhere keeps the upload, but no link is copied or recorded, and the
 // reason is said.
 void encryptedLinkOnPlainHttpIsNotGivenOut_data(){QTest::addColumn<QString>("base");QTest::addColumn<bool>("given");
  QTest::newRow("https")<<"https://files.example.invalid/f/"<<true;
  QTest::newRow("http-elsewhere")<<"http://files.example.invalid/f/"<<false;
  QTest::newRow("http-this-computer")<<"http://127.0.0.1:9/f/"<<true;}
 void encryptedLinkOnPlainHttpIsNotGivenOut(){
  QFETCH(QString,base);QFETCH(bool,given);
  Fixture f({{"mode","on"}});f.provider->linkBase=base;PUTGD_TRY_VERIFY(f.operations->ready());
  const auto op=f.upload("a secret, not for plain http","secret.txt");const auto item=op.items.first();
  QCOMPARE(item.uploadStatus,QString("uploaded"));QVERIFY(item.encrypted());QCOMPARE(f.provider->count(),1);
  QCOMPARE(item.linkAvailable(),given);
  const auto record=f.detail(item.artifact.id);
  const QRegularExpression anyKey(QStringLiteral("v1\\.[A-Za-z0-9_-]{43}"));
  const auto keyOnDisk=[&]{for(QDirIterator it(f.dir.path(),QDir::Files|QDir::Hidden,QDirIterator::Subdirectories);it.hasNext();){QFile file(it.next());if(file.open(QIODevice::ReadOnly)&&anyKey.match(QString::fromLatin1(file.readAll())).hasMatch())return true;}return false;};
  // A safe link's key is kept (for its link and Forget key): the scan below finds keys where they are.
  if(given){QVERIFY(item.link().startsWith(base));QVERIFY(f.source.copiedTexts.contains(item.link()));QCOMPARE(record["link"].toString(),item.link());QVERIFY(keyOnDisk());return;}
  QVERIFY(item.link().isEmpty());QCOMPARE(item.error.code,QString("page_link_insecure"));
  QVERIFY2(item.error.message.contains("plain HTTP")&&item.error.message.contains("forgot its key"),qPrintable(item.error.message));
  // The key is gone everywhere: the operation, an agent's view of it, History's record; nothing was copied.
  QVERIFY(item.encrypt["key"].toString().isEmpty());QVERIFY(item.encrypt["keyForgotten"].toBool());
  const auto shown=QJsonDocument(op.publicJson()).toJson(QJsonDocument::Compact)+QJsonDocument(record).toJson(QJsonDocument::Compact);
  QVERIFY2(!shown.contains("#v1.")&&!shown.contains("\"key\":\"v1."),shown.constData());
  for(const auto& text:f.source.copiedTexts)QVERIFY2(!text.contains("#v1."),qPrintable(text));
  QVERIFY(record["link"].toString().isEmpty());
  // What was uploaded stays in History, with its key forgotten, as Forget key leaves it (Delete stays offered there).
  QVERIFY(!record.isEmpty());QVERIFY(record["encrypt"].toObject()["keyForgotten"].toBool());
  // No key is left anywhere put.gd wrote (its History database, freed pages included, journals, logs and files):
  // nothing on disk can pair a key with the address that wasn't safe.
  QVERIFY(!keyOnDisk());
 }
 // #2436: a key leaves put.gd only inside a link safe to give out. The operation as agents see it carries that link
 // (the tray opens it) but never the bare key, nor do History's replies, also for a record saved before this check whose
 // link is plain http (rewritten here): it gives out no link. Its receipt stays whole, so Delete still has it.
 void keysStayInsideSafeLinks(){
  Fixture f({{"mode","on"}});PUTGD_TRY_VERIFY(f.operations->ready());
  const auto op=f.upload("a secret","secret.txt");const auto item=op.items.first();QVERIFY(item.linkAvailable());
  const auto key=item.encrypt["key"].toString();QVERIFY(!key.isEmpty());
  QCOMPARE(op.publicJson()["items"].toArray()[0].toObject()["link"].toString(),item.link());
  QVERIFY(!QJsonDocument(op.publicJson()["items"].toArray()[0].toObject()["encrypt"].toObject()).toJson().contains(key.toUtf8()));
  HistoryService history(*f.operations);
  const auto detail=[&]{QJsonObject out;bool done=false;history.detail(item.artifact.id,[&](Error,QJsonObject d){out=d;done=true;});(void)waitFor([&]{return done;},10000);return out;};
  auto shown=detail();QVERIFY(shown["link"].toString().endsWith("#"+key));QVERIFY(!shown["encrypt"].toObject().contains("key"));
  HistoryStore journal(f.operations->databasePath());
  QVERIFY(rawHistory(f.operations->databasePath()).contains(key.toUtf8()));  // the raw read sees a safe link's key
  {auto doc=journal.operation(op.id).toJson();auto items=doc["items"].toArray();auto entry=items[0].toObject();auto receipt=entry["receipt"].toObject();
   receipt["directUrl"]=QStringLiteral("http://files.example.invalid/f/")+entry["candidate"].toString();entry["receipt"]=receipt;items[0]=entry;doc["items"]=items;
   // A checkpoint that names none of its items as changed still rewrites this one's History record.
   QVERIFY(!journal.checkpointOperation(Operation::fromJson(doc),{}));}
  // Whoever writes it, no record pairs a key with an address that isn't safe: the store forgot it on that write.
  QVERIFY(journal.operation(op.id).items.first().encrypt["key"].toString().isEmpty());
  QVERIFY(!rawHistory(f.operations->databasePath()).contains(key.toUtf8()));
  shown=detail();
  QVERIFY(shown["link"].toString().isEmpty());QVERIFY(!shown["linkAvailable"].toBool());
  QVERIFY2(!QJsonDocument(shown).toJson(QJsonDocument::Compact).contains(key.toUtf8()),"no key in History's reply");
  // Delete is prepared from the whole receipt.
  QJsonObject prepared;Error prepareError;bool done=false;history.prepareDelete({item.artifact.id},[&](Error e,QJsonObject d){prepareError=e;prepared=d;done=true;});PUTGD_TRY_VERIFY(done);
  QVERIFY2(!prepareError,qPrintable(prepareError.code+": "+prepareError.message));QCOMPARE(prepared["targets"].toArray().size(),qsizetype(1));
  QVERIFY(!QJsonDocument(prepared).toJson(QJsonDocument::Compact).contains(key.toUtf8()));
 }
 // A record an older put.gd left pairing a key with a plain http address (written here behind the store's back) has
 // its key forgotten when the resident starts.
 void unsafeKeysLeftByAnOlderWriterAreForgottenAtStartup_data(){
  QTest::addColumn<QString>("change");
  QTest::newRow("plain-http")<<QStringLiteral("UPDATE operations SET data=json_set(data,'$.items[0].receipt.directUrl','http://files.example.invalid/f/x.html') WHERE id='%1'");
  QTest::newRow("renewed-plain-http")<<QStringLiteral("UPDATE item_state SET data=json_set(data,'$.shareReceipt',json_set((SELECT json_extract(data,'$.items[0].receipt') FROM operations WHERE id='%1'),'$.directUrl','http://files.example.invalid/f/x.html')) WHERE operation_id='%1'");
 }
 void unsafeKeysLeftByAnOlderWriterAreForgottenAtStartup(){
  QFETCH(QString,change);
  Fixture f({{"mode","on"}});PUTGD_TRY_VERIFY(f.operations->ready());
  const auto op=f.upload("a secret","secret.txt");const auto key=op.items.first().encrypt["key"].toString();QVERIFY(!key.isEmpty());
  f.operations.reset();
  {auto db=QSqlDatabase::addDatabase("QSQLITE","raw-2436");db.setDatabaseName(f.dir.filePath("data/history.sqlite"));QVERIFY(db.open());
   QSqlQuery raw(db);for(const auto& statement:change.arg(op.id).split("; ")){QVERIFY(raw.exec(statement));QCOMPARE(raw.numRowsAffected(),1);}
   raw.finish();db.close();}
  QSqlDatabase::removeDatabase("raw-2436");
  {HistoryStore before(f.dir.filePath("data/history.sqlite"));QCOMPARE(before.operation(op.id).items.first().encrypt["key"].toString(),key);}
  f.operations=std::make_unique<OperationService>(f.dir.filePath("data"),*f.settings,f.registry,f.source);PUTGD_TRY_VERIFY(f.operations->ready());
  const auto after=HistoryStore(f.operations->databasePath()).operation(op.id).items.first();
  QVERIFY(after.encrypt["key"].toString().isEmpty());QVERIFY(after.encrypt["keyForgotten"].toBool());QVERIFY(!after.linkAvailable());
  QCOMPARE(after.error.code,QString("page_link_insecure"));  // History says why
  QVERIFY(!rawHistory(f.operations->databasePath()).contains(key.toUtf8()));
 }
 // A split upload whose data file comes back on plain http: its key is forgotten before anything records that address.
 // The page is still sent, so the item settles as uploaded and Delete covers both files. Nothing on disk holds a key.
 void splitUploadWithAnUnsafeDataLinkForgetsItsKey(){
  Fixture f({{"mode","on"}});f.operations->setEncryptLimitsForTesting(64,1LL<<30);f.provider->linkBase=QStringLiteral("http://files.example.invalid/f/");PUTGD_TRY_VERIFY(f.operations->ready());
  const auto op=f.upload(pattern(200),"clip.webm");const auto item=op.items.first();
  QCOMPARE(item.encrypt["form"].toString(),QString("split"));QCOMPARE(f.provider->count(),2);QCOMPARE(item.uploadStatus,QString("uploaded"));
  QCOMPARE(item.error.code,QString("page_link_insecure"));QVERIFY(item.encrypt["key"].toString().isEmpty());QVERIFY(!item.linkAvailable());
  HistoryService history(*f.operations);
  QJsonObject prepared;Error prepareError;bool done=false;history.prepareDelete({item.artifact.id},[&](Error e,QJsonObject d){prepareError=e;prepared=d;done=true;});PUTGD_TRY_VERIFY(done);
  QVERIFY2(!prepareError,qPrintable(prepareError.code+": "+prepareError.message));
  QVERIFY(!prepared["targets"].toArray()[0].toObject()["encryptData"].toObject().isEmpty());
  const QRegularExpression anyKey(QStringLiteral("v1\\.[A-Za-z0-9_-]{43}"));
  for(QDirIterator it(f.dir.path(),QDir::Files|QDir::Hidden,QDirIterator::Subdirectories);it.hasNext();){QFile file(it.next());if(file.open(QIODevice::ReadOnly))QVERIFY2(!anyKey.match(QString::fromLatin1(file.readAll())).hasMatch(),qPrintable(it.filePath()));}
 }
 // An encrypted request that encrypting can't take is never sent unencrypted: it fails before anything
 // goes out, and Retry keeps it encrypted (#2079, the design's limits).
 void fileTooLargeToEncryptIsNeverSent() {
  Fixture f({{"mode","on"}});f.operations->setEncryptLimitsForTesting(64,128);PUTGD_TRY_VERIFY(f.operations->ready());
  const auto op=f.upload(pattern(129),"huge.bin");const auto item=op.items.first();
  QCOMPARE(item.uploadStatus,QString("failed"));QCOMPARE(item.error.code,QString("encrypt_too_large"));QVERIFY(item.error.message.contains("2 GB"));
  QVERIFY(item.encrypt.isEmpty());QCOMPARE(f.provider->count(),0);
  bool accepted=false;f.operations->retry(op.id,[&](Error e,QJsonObject){QVERIFY2(!e,qPrintable(e.message));accepted=true;});PUTGD_TRY_VERIFY(accepted);
  // The Retry itself finishes, and fails the same way, before anything is asked of the destination.
  HistoryStore journal(f.operations->databasePath());
  PUTGD_TRY_VERIFY(!journal.operation(op.id).active()&&f.operations->diagnostics()["activeOperations"].toInt()==0);
  // A failed file never leaves its operation completed (put.gd reports it partial).
  QVERIFY(journal.operation(op.id).stateName()!="completed");QCOMPARE(journal.operation(op.id).items.first().error.code,QString("encrypt_too_large"));
  QCOMPARE(f.provider->count(),0);QCOMPARE(f.provider->storage.uploads.load(),0);QCOMPARE(f.provider->storage.checks.load(),0);
  // Turning Encrypt off for a new upload is how it goes out as an ordinary link.
  const auto plain=f.upload(pattern(129),"huge-again.bin",{{"enabled",false}});QCOMPARE(plain.items.first().uploadStatus,QString("uploaded"));QCOMPARE(f.provider->count(),1);
 }
 void twoFilesWhereLinksCantServeThemIsNeverSent() {
  Fixture f({{"mode","on"}});f.provider->encryptSplit=false;f.operations->setEncryptLimitsForTesting(64,1LL<<30);PUTGD_TRY_VERIFY(f.operations->ready());
  const auto op=f.upload(pattern(65),"big.bin");const auto item=op.items.first();
  QCOMPARE(item.uploadStatus,QString("failed"));QCOMPARE(item.error.code,QString("encrypt_split_unavailable"));QVERIFY(item.encrypt.isEmpty());QCOMPARE(f.provider->count(),0);
  QCOMPARE(f.provider->storage.uploads.load(),0);QCOMPARE(f.provider->storage.checks.load(),0);QVERIFY(op.stateName()!="completed");
  // The same file fits one page where the limit allows it, and encrypts.
  const auto small=f.upload(pattern(64),"fits.bin");QVERIFY(small.items.first().encrypted());QCOMPARE(f.provider->count(),1);
 }
 // Encrypting jobs remove only files they made (#2079). The resident creates both outputs itself and
 // removes a path only while it is still that file, so a file already there, or one that took
 // the path's place while the helper ran, survives a refusal, a crash or a Cancel.
 void foreignFileAtAnOutputPathSurvives() {
  QTemporaryDir dir;const auto marker=dir.filePath("started");
  const auto helper=encryptHelper(dir,"touch '"+marker+"'\necho '{\"ok\":false}'\n");
  const auto id=QUuid::createUuid().toString(QUuid::WithoutBraces);QVERIFY(!fixture(dir.path(),id,"not ours").isEmpty());
  EncryptJob job(helper);job.setOutputIdsForTesting(id,{});
  const auto result=job.run(input(dir),dir.path(),"inline","a.html",{},{});
  QCOMPARE(result.error.code,QString("encrypt_failed"));QVERIFY(!QFileInfo::exists(marker));QCOMPARE(read(dir.filePath(id)),QByteArray("not ours"));
 }
 // Forget key: History keeps no way to open it, and offers no link.
 void forgetKeyLeavesNoLink() {
  Fixture f({{"mode","on"}});PUTGD_TRY_VERIFY(f.operations->ready());
  const auto op=f.upload("forget me","g.txt");const auto id=op.items.first().artifact.id;
  HistoryStore journal(f.operations->databasePath());QVERIFY(!journal.forgetEncryptKey(id));
  const auto record=f.detail(id);QVERIFY(!record["linkAvailable"].toBool());QVERIFY(record["link"].toString().isEmpty());QVERIFY(record["encrypt"].toObject()["keyForgotten"].toBool());
  QVERIFY(journal.operation(op.id).items.first().encrypt["key"].toString().isEmpty());
  // A writer that read the operation before Forget key can't put the key back.
  QVERIFY(!journal.saveOperation(op));
  QVERIFY(journal.operation(op.id).items.first().encrypt["key"].toString().isEmpty());QVERIFY(f.detail(id)["link"].toString().isEmpty());
  QCOMPARE(journal.forgetEncryptKey("missing-id").code,QString("history_not_found"));
  // The mark lives in the operation's journal: removing the History record doesn't lift it, and
  // the other file of the same upload keeps its key.
  const auto pair=f.uploadAll({"one.txt","two.txt"});QCOMPARE(pair.items.size(),2);
  const auto first=pair.items[0].artifact.id,second=pair.items[1].artifact.id;const auto secondKey=pair.items[1].encrypt["key"].toString();QVERIFY(!secondKey.isEmpty());
  QVERIFY(!journal.forgetEncryptKey(first));
  int removed=0;QVERIFY(!journal.forget({first},{},&removed));QCOMPARE(removed,1);
  QVERIFY(!journal.saveOperation(pair));
  const auto saved=journal.operation(pair.id);
  QVERIFY(saved.items[0].encrypt["key"].toString().isEmpty());QVERIFY(saved.items[0].encrypt["keyForgotten"].toBool());
  QCOMPARE(saved.items[1].encrypt["key"].toString(),secondKey);
  const auto plain=f.upload("not encrypted","h.txt",{{"enabled",false}});QCOMPARE(journal.forgetEncryptKey(plain.items.first().artifact.id).code,QString("history_not_encrypted"));
 }
};
QTEST_GUILESS_MAIN(EncryptedUploadsTest)
#include "test_encrypted_uploads.moc"

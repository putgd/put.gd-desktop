#include "app/LogService.h"
#include "app/ErrorLog.h"
#include "core/Log.h"
#include "storage/s3/SdkRuntime.h"
#include "fixtures/U2Fixtures.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QTest>
#include "fixtures/Waits.h"
using namespace putgd;
namespace {
// Each canary is a value that must never reach a log line (#74 §1).
const QStringList canaries{"synthetic-private-secret","synthetic-private-token","synthetic-private-signature","synthetic-private-password",
 "synthetic-private-clipboard","synthetic-private-bytes","AKIASYNTHETIC0000001","wJalrXUtnFEMI/K7MDENG/bPxRfiCYsynthetic1","synthetic-private-share"};
QByteArray readLogs(const QString& directory) {
 QByteArray bytes;for(const auto& name:QDir(directory).entryList({"putgd-*.jsonl"},QDir::Files,QDir::Name)) {QFile file(directory+"/"+name);if(file.open(QIODevice::ReadOnly))bytes+=file.readAll();}
 return bytes;
}
QList<QJsonObject> records(const QByteArray& bytes) {
 QList<QJsonObject> result;
 for(const auto& line:bytes.split('\n')) {if(line.isEmpty())continue;QJsonParseError error;const auto document=QJsonDocument::fromJson(line,&error);if(error.error!=QJsonParseError::NoError||!document.isObject())return {};result.append(document.object());}
 return result;
}
void verifyNoCanary(const QByteArray& bytes) {for(const auto& canary:canaries)QVERIFY2(!bytes.contains(canary.toUtf8()),qPrintable(canary));}
// A provider whose every upload fails the way S3 reports a denied PUT.
class DeniedProvider final:public StorageProvider {
public:
 ProviderCapabilities capabilities(const Destination&) const override {return {true,true,true,true,true,true,true,255,"Remove the recorded object"};}
 QString serializationKey(const Destination&,const QJsonObject& reference,const QString& name) const override {return reference.isEmpty()?name:reference["key"].toString();}
 Error validateSettings(const QJsonObject& settings) const override {return settings["workspace"].isString()?Error{}:Error{"config_invalid","A workspace is required",{}};}
 void checkName(const Destination&,const QString& name,std::function<void(NameCheck)> reply, std::shared_ptr<std::atomic_bool> cancellation = {}) override {reply({"absent",{{"key",name}},{},{}});}
 void upload(const UploadRequest&,std::function<void(UploadResult)> reply) override {
  reply({"failed",{},{"s3_permission_denied","S3 denied the request (HTTP 403).",{{"httpStatus",403},{"serviceCode","AccessDenied"},{"requestStage","upload_put"},
   {"requestId","SYNTHREQ0123ABCD"},{"extendedRequestId","synthetic+Extended/Id2="}}}});
 }
 void stat(const StorageReceipt&,std::function<void(StatResult)> reply) override {reply({"missing",{},{}});}
 void reconcile(const UploadRequest&,std::function<void(StatResult)> reply) override {reply({"missing",{},{}});}
 void remove(const DeleteRequest&,DurableCheckpoint,std::function<void(DeleteResult)> reply) override {reply({"removed",{},{}});}
};
}
class LoggingContract final:public QObject {
 Q_OBJECT
private slots:
 void presignedBearerFieldsAreRedacted() {
  const auto value=logging::redact(QJsonObject{{"X-Amz-Signature","signature-canary"},{"X-Amz-Credential","credential-canary"},{"X-Amz-Security-Token","session-canary"},{"url","https://s3.example/bucket/object?X-Amz-Signature=url-canary&X-Amz-Credential=key-canary"}});
  const auto encoded=QJsonDocument(value.toObject()).toJson();
  for(const auto* secret:{"signature-canary","credential-canary","session-canary","url-canary","key-canary"})QVERIFY(!encoded.contains(secret));
 }

 void cleanup() {logging::close();logging::setDebug(false);}
 void redactionRemovesSecretsButKeepsDiagnosis() {
  const QStringList inputs{
   "Authorization: AWS4-HMAC-SHA256 Credential=AKIASYNTHETIC0000001/20261019/us-east-2/s3/aws4_request, Signature=synthetic-private-signature",
   "X-Amz-Security-Token: synthetic-private-token",
   "GET https://bucket.example.invalid/key.png?X-Amz-Credential=AKIASYNTHETIC0000001&X-Amz-Signature=synthetic-private-signature HTTP/1.1",
   "share https://drive.proton.me/urls/ABCDEF#synthetic-private-share",
   "aws_secret_access_key=synthetic-private-secret",
   "{\"secretKey\":\"synthetic-private-secret\",\"sessionToken\":\"synthetic-private-token\"}",
   "password: synthetic-private-password",
   "Bearer synthetic-private-token",
   "secret wJalrXUtnFEMI/K7MDENG/bPxRfiCYsynthetic1 in prose",
   "-----BEGIN PRIVATE KEY-----\nsynthetic-private-secret\n-----END PRIVATE KEY-----"};
  for(const auto& input:inputs) {
   const auto redacted=logging::redact(input);
   for(const auto& canary:canaries)QVERIFY2(!redacted.contains(canary),qPrintable(redacted));
  }
  // What a maintainer needs stays readable.
  QCOMPARE(logging::redact(QString("HTTP 403 AccessDenied request SYNTHREQ0123ABCD id2 synthetic+Extended/Id2= commit 0123456789abcdef0123456789abcdef01234567")),
   QString("HTTP 403 AccessDenied request SYNTHREQ0123ABCD id2 synthetic+Extended/Id2= commit 0123456789abcdef0123456789abcdef01234567"));
  QCOMPARE(logging::redact(QString("https://put.gd/Screen-Capture.png")),QString("https://put.gd/Screen-Capture.png"));
  const auto fields=logging::redact(QJsonObject{{"password","synthetic-private-password"},{"clipboardText","synthetic-private-clipboard"},
   {"credentials",QJsonObject{{"secretKey","synthetic-private-secret"}}},{"nested",QJsonArray{QJsonObject{{"token","synthetic-private-token"}}}},{"httpStatus",403}}).toObject();
  verifyNoCanary(QJsonDocument(fields).toJson());
  QCOMPARE(fields["httpStatus"].toInt(),403);
 }
 void recordsAreRedactedJsonLinesInAPrivateFolder() {
  QTemporaryDir dir;const auto logs=dir.filePath("state/putgd/logs");
  logging::open(logs,{},"putgd-test");
  logging::warning(logS3(),"Upload failed: Authorization: AWS4-HMAC-SHA256 Credential=AKIASYNTHETIC0000001/x, Signature=synthetic-private-signature",
   {{"operationId","op-1"},{"itemId","item-1"},{"error",QJsonObject{{"code","s3_permission_denied"},{"details",QJsonObject{{"httpStatus",403},{"requestId","SYNTHREQ0123ABCD"}}}}},
    {"secretKey","synthetic-private-secret"},{"url","https://bucket.example.invalid/a.png?X-Amz-Signature=synthetic-private-signature"},{"content","synthetic-private-bytes"}});
  qWarning("Qt warning with password=synthetic-private-password");
  logging::debug(logOperation(),"debug records stay out by default");
  logging::flush();
  const auto bytes=readLogs(logs);verifyNoCanary(bytes);
  const auto lines=records(bytes);QCOMPARE(lines.size(),2);
  const auto first=lines[0];
  QCOMPARE(first["category"].toString(),QString("putgd.s3"));QCOMPARE(first["level"].toString(),QString("warning"));
  QCOMPARE(first["process"].toString(),QString("putgd-test"));QCOMPARE(first["pid"].toInteger(),QCoreApplication::applicationPid());
  QCOMPARE(first["operationId"].toString(),QString("op-1"));QCOMPARE(first["itemId"].toString(),QString("item-1"));
  QCOMPARE(first["fields"].toObject()["error"].toObject()["details"].toObject()["requestId"].toString(),QString("SYNTHREQ0123ABCD"));
  QVERIFY(QDateTime::fromString(first["time"].toString(),Qt::ISODateWithMs).isValid());
  QCOMPARE(lines[1]["category"].toString(),QString("default"));
#ifdef Q_OS_UNIX
  QCOMPARE(QFileInfo(logs).permissions()&(QFile::ReadGroup|QFile::ReadOther|QFile::WriteGroup|QFile::WriteOther|QFile::ExeGroup|QFile::ExeOther),QFile::Permissions{});
  QCOMPARE(QFileInfo(logging::currentFile()).permissions()&(QFile::ReadGroup|QFile::ReadOther|QFile::WriteGroup|QFile::WriteOther),QFile::Permissions{});
#endif
  const auto status=logging::status();
  QVERIFY(status["available"].toBool());QCOMPARE(status["files"].toInt(),1);QVERIFY(status["bytes"].toInteger()>0);QVERIFY(!status["degraded"].toBool());
  QCOMPARE(status["oldestRecord"].toString(),first["time"].toString());
 }
 void debugLoggingIsOptInAndRulesStillApply() {
  QTemporaryDir dir;logging::open(dir.path());
  logging::debug(logOperation(),"hidden");
  // The distro rule (see main) hides qDebug until debug logging is on.
  QVERIFY(!QLoggingCategory::defaultCategory()->isDebugEnabled());
  logging::setDebug(true,QDateTime::currentDateTimeUtc().addSecs(60));
  QVERIFY(QLoggingCategory::defaultCategory()->isDebugEnabled());
  logging::debug(logOperation(),"shown");qDebug("qt debug shown");
  QVERIFY(!logging::status()["debugLoggingExpiresAt"].isNull());
  logging::setDebug(false);
  logging::debug(logOperation(),"hidden again");
  logging::flush();
  const auto bytes=readLogs(dir.path());
  QVERIFY(!bytes.contains("hidden"));QVERIFY(bytes.contains("\"shown\""));QVERIFY(bytes.contains("qt debug shown"));
 }
 void rotationAndRetentionBoundTheFolder() {
  QTemporaryDir dir;
  // An old file and an unrelated file: only the first is the log's to delete.
  const auto old=dir.filePath("putgd-20200101T000000000Z-1-1.jsonl");QFile stale(old);QVERIFY(stale.open(QIODevice::WriteOnly));stale.write("{}\n");stale.flush();
  stale.setFileTime(QDateTime::currentDateTimeUtc().addDays(-30),QFileDevice::FileModificationTime);stale.close();
  QFile other(dir.filePath("notes.txt"));QVERIFY(other.open(QIODevice::WriteOnly));other.close();
  logging::open(dir.path(),{14,1024*1024});
  const auto filler=QString("lorem ipsum ").repeated(75);
  for(int index=0;index<2500;++index)logging::info(logApp(),filler,{{"index",index}});
  logging::flush();logging::cleanup();logging::flush();
  QVERIFY(!QFile::exists(old));QVERIFY(QFile::exists(dir.filePath("notes.txt")));
  const auto files=logging::files();QVERIFY2(files.size()>=3,qPrintable(files.join(',')));
  qint64 total=0;for(const auto& name:files){const auto size=QFileInfo(dir.filePath(name)).size();QVERIFY(size<=256*1024);total+=size;}
  QVERIFY2(total<=1024*1024,qPrintable(QString::number(total)));
  QCOMPARE(logging::status()["bytes"].toInteger(),total);
  // The newest records survive; the oldest went first.
  const auto lines=records(readLogs(dir.path()));QVERIFY(!lines.isEmpty());
  QCOMPARE(lines.last()["fields"].toObject()["index"].toInt(),2499);QVERIFY(lines.first()["fields"].toObject()["index"].toInt()>0);
  // Tightening the limit applies at once.
  logging::setRetention({1,1024*1024});logging::flush();
  Error error;const auto cleared=logging::clear(error);QVERIFY(!error);
  QCOMPARE(cleared["removedFiles"].toInt(),int(files.size()));
  const auto after=records(readLogs(dir.path()));QCOMPARE(after.size(),1);QCOMPARE(after[0]["message"].toString(),QString("Logs cleared"));
 }
 void awsTraceCannotBeSelected() {
  QCOMPARE(SdkRuntime::logLevel(nullptr),SdkRuntime::LogLevel::Warn);
  QCOMPARE(SdkRuntime::logLevel("warn"),SdkRuntime::LogLevel::Warn);
  QCOMPARE(SdkRuntime::logLevel("info"),SdkRuntime::LogLevel::Info);
  QCOMPARE(SdkRuntime::logLevel("error"),SdkRuntime::LogLevel::Error);
  for(const char* value:{"trace","debug","Trace","DEBUG","6","5",""})QCOMPARE(SdkRuntime::logLevel(value),SdkRuntime::LogLevel::Warn);
 }
 void debugLoggingTurnsItselfOffAfterADay() {
  QTemporaryDir dir;logging::open(dir.filePath("logs"));
  SettingsService settings(dir.filePath("config.json"));auto document=Settings::defaults();
  auto preferences=document["preferences"].toObject();preferences["diagnostics"]=QJsonObject{{"debugLogging",true}};document["preferences"]=preferences;
  QVERIFY(settings.save(document,{}));
  auto now=QDateTime::currentDateTimeUtc();
  LogService service(settings,dir.path());service.setClock([&]{return now;});service.apply();
  QVERIFY(logging::debug());QVERIFY(QFile::exists(dir.filePath("debug-logging.json")));
  QCOMPARE(service.debugStatus()["expiresAt"].toString(),now.addMSecs(LogService::debugLifetimeMs).toString(Qt::ISODateWithMs));
  // A restart keeps the original start time instead of extending it.
  now=now.addSecs(23*3600);
  LogService restarted(settings,dir.path());restarted.setClock([&]{return now;});restarted.apply();
  QVERIFY(logging::debug());QCOMPARE(restarted.debugStatus()["expiresAt"],service.debugStatus()["expiresAt"]);
  now=now.addSecs(3600+1);restarted.apply();
  QVERIFY(!logging::debug());
  PUTGD_TRY_VERIFY(!settings.snapshot().debugLogging);
  PUTGD_TRY_VERIFY(!QFile::exists(dir.filePath("debug-logging.json")));
 }
 // #2466: a destination rule's refusal isn't a failure. A refused hotkey or tray operation, and a refused request,
 // leave no Error log entry; a real failure on the same operation (its local copy) still does.
 void ruleRefusalsStayOutOfTheErrorLog() {
  QTemporaryDir dir;logging::open(dir.filePath("logs"));
  ProviderRegistry registry;registry.add("opaque",std::make_shared<DeniedProvider>());
  SettingsService settings(dir.filePath("config.json"),[&registry](const auto& id,const auto& value){return registry.validate(id,value);});
  QVERIFY(settings.save(test::configuration(dir.path()),{}));
  test::Source source;OperationService operations(dir.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  ErrorLog errors(operations);
  const auto refusal=ruleRefusal({"unsupported_type","Pics takes images only.",{{"profileId","pics"}}},true);
  QVERIFY(!ErrorLog::userFacing(refusal));QVERIFY(ErrorLog::userFacing({"unsupported_type","Pics takes images only.",{}}));
  const QJsonObject refusalJson{{"code",refusal.code},{"message",refusal.message},{"details",refusal.details}};
  // The refused capture: nothing stored, the operation's error is the refusal.
  emit operations.outcome({{"id","refused-op"},{"action","region"},{"state","failed"},{"items",QJsonArray{}},{"error",refusalJson},{"destination",QJsonObject{{"profileId","pics"},{"providerId","opaque"}}}});
  // A split part the rule refused, whose local copy also failed: only the local copy is logged.
  const QJsonObject local{{"status","failed"},{"error",QJsonObject{{"code","local_write_failed"},{"message","The disk is full."}}}};
  const QJsonObject item{{"uploadStatus","failed"},{"error",refusalJson},{"artifact",QJsonObject{{"id","h1"},{"name","a.zip"}}},{"local",local}};
  emit operations.outcome({{"id","part-op"},{"action","region"},{"state","failed"},{"error",refusalJson},{"items",QJsonArray{item}},{"destination",QJsonObject{{"profileId","pics"},{"providerId","opaque"}}}});
  QJsonObject page;bool listing=false;
  const auto poll=[&]{if(!listing){listing=true;errors.list({},[&](Error e,QJsonObject r){listing=false;if(!e)page=r;});}return page;};
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(!poll()["entries"].toArray().isEmpty(),10000);
  // The log answers in order, behind its own writes: one more list after the first entry shows every write.
  page={};PUTGD_TRY_VERIFY_WITH_TIMEOUT(!poll()["entries"].toArray().isEmpty(),10000);
  const auto entries=page["entries"].toArray();
  QCOMPARE(entries.size(),1);
  QCOMPARE(entries.first().toObject()["kind"].toString(),QString("local_save"));QCOMPARE(entries.first().toObject()["code"].toString(),QString("local_write_failed"));
  operations.shutdown();
 }
 // Also the error log entry it leaves (#1753): its details, next steps and no secret on disk.
 void failedUploadIsLoggedWithoutPrivateContent() {
  QTemporaryDir dir;logging::open(dir.filePath("logs"));
  ProviderRegistry registry;registry.add("opaque",std::make_shared<DeniedProvider>());
  SettingsService settings(dir.filePath("config.json"),[&registry](const auto& id,const auto& value){return registry.validate(id,value);});
  QVERIFY(settings.save(test::configuration(dir.path()),{}));
  test::Source source;source.payload.kind="text";source.payload.bytes="synthetic-private-clipboard text that must stay out of every log";
  OperationService operations(dir.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  ErrorLog errors(operations);
  QString id;bool accepted=false;
  operations.invoke("clipboard",[&](Error error,QJsonObject result){QVERIFY(!error);id=result["operationId"].toString();accepted=true;});
  PUTGD_TRY_VERIFY(accepted);
  QList<QJsonObject> lines;
  auto find=[&](const QString& message){for(const auto& line:lines)if(line["message"]==message&&line["operationId"]==id)return line;return QJsonObject{};};
  PUTGD_TRY_VERIFY_WITH_TIMEOUT((logging::flush(),lines=records(readLogs(dir.filePath("logs"))),!find("Operation finished").isEmpty()),10000);
  verifyNoCanary(readLogs(dir.filePath("logs")));
  QVERIFY(!find("Operation accepted").isEmpty());QVERIFY(!find("Artifacts acquired").isEmpty());QVERIFY(!find("Upload names chosen").isEmpty());QVERIFY(!find("Upload attempt").isEmpty());
  const auto failure=find("Upload failed");QVERIFY(!failure.isEmpty());QCOMPARE(failure["level"].toString(),QString("warning"));
  const auto details=failure["fields"].toObject()["error"].toObject()["details"].toObject();
  QCOMPARE(failure["fields"].toObject()["error"].toObject()["code"].toString(),QString("s3_permission_denied"));
  QCOMPARE(details["httpStatus"].toInt(),403);QCOMPARE(details["requestId"].toString(),QString("SYNTHREQ0123ABCD"));QCOMPARE(details["extendedRequestId"].toString(),QString("synthetic+Extended/Id2="));
  const auto final=find("Operation finished");QVERIFY(!final.isEmpty());QVERIFY(final["fields"].toObject().contains("durationMs"));
  QVERIFY(final["fields"].toObject()["byteCount"].toInteger()>0);
  // #1753: the same failure is in the error log, with what put.gd recorded and what to do next.
  // One list request at a time: the log answers in order, behind its own writes.
  QJsonObject page;bool listing=false;
  const auto poll=[&]{if(!listing){listing=true;errors.list({},[&](Error e,QJsonObject r){listing=false;if(!e)page=r;});}return page;};
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(!poll()["entries"].toArray().isEmpty(),10000);
  const auto entry=page["entries"].toArray().first().toObject();
  QCOMPARE(entry["kind"].toString(),QString("upload"));QCOMPARE(entry["code"].toString(),QString("s3_permission_denied"));QCOMPARE(entry["operationId"].toString(),id);
  QCOMPARE(entry["details"].toObject()["requestId"].toString(),QString("SYNTHREQ0123ABCD"));QVERIFY(!entry["resolved"].toBool());
  for(const auto* step:{"retry","show_in_history","save_diagnostics"})QVERIFY2(entry["nextSteps"].toArray().contains(QJsonValue(QString(step))),step);
  // A key the destination refused is not fixed by unlocking it (#1759): no Unlock step.
  QVERIFY(!entry["nextSteps"].toArray().contains(QJsonValue("unlock_credentials")));
  // An entry is redacted like a log record before it is stored: no secret reaches the journal.
  ErrorLog::Entry leaky;leaky.subject="synthetic";leaky.details={{"secretKey","synthetic-private-secret"},{"url","https://s3.example/b/o?X-Amz-Signature=synthetic-private-signature"}};
  errors.record("upload",{"synthetic_failure","Authorization: Bearer synthetic-private-token rejected",leaky.details},leaky);
  const auto codes=[&]{QStringList list;for(const auto& v:page["entries"].toArray())list<<v.toObject()["kind"].toString()+":"+v.toObject()["code"].toString();return list;};
  page={};PUTGD_TRY_VERIFY_WITH_TIMEOUT((poll(),codes().contains("upload:synthetic_failure")),10000);
  verifyNoCanary(QJsonDocument(page).toJson());
  // A refused call's entry never offers Retry: repeating a refused share-only retry as operation.retry would upload.
  ErrorLog::Entry refused;refused.subject="operation.retry:"+id;refused.operationId=id;refused.details={{"method","operation.retry"}};
  errors.record("upload",{"retry_would_upload","Upload the remaining files first",{}},refused);
  page={};PUTGD_TRY_VERIFY_WITH_TIMEOUT((poll(),codes().contains("upload:retry_would_upload")),10000);
  // #2179: a page draft conflict answers with the current draft (title, captions); the log keeps only the conflict.
  // A caller that copies the answer into its own context (the draft under "current") is kept out the same way.
  ErrorLog::Entry conflict;conflict.subject="page.share:test";conflict.details={{"method","page.share"},{"current",QJsonObject{{"draft",QJsonObject{{"title","synthetic-private-context"}}}}}};
  errors.record("upload",{"page_draft_conflict","The page draft changed since it was read.",{{"revision",3},{"current",QJsonObject{{"draft",QJsonObject{{"title","synthetic-private-caption"},{"rows",QJsonArray{QJsonObject{{"caption","synthetic-private-caption"}}}}}}}}}},conflict);
  page={};PUTGD_TRY_VERIFY_WITH_TIMEOUT((poll(),codes().contains("upload:page_draft_conflict")),10000);
  QVERIFY(!QJsonDocument(page).toJson().contains("synthetic-private-caption"));QVERIFY(!QJsonDocument(page).toJson().contains("synthetic-private-context"));
  for(const auto& value:page["entries"].toArray())if(value.toObject()["code"]=="retry_would_upload")QVERIFY(!value.toObject()["nextSteps"].toArray().contains(QJsonValue("retry")));for(const auto& value:page["entries"].toArray())if(value.toObject()["code"]=="synthetic_failure")QVERIFY(value.toObject()["message"].toString().startsWith("Authorization"));
  {HistoryStore store(operations.databasePath());QVERIFY(!store.saveError({{"id","bound-1"},{"time","2026-01-01T00:00:00.000Z"},{"kind","other"}},1,{}));QCOMPARE(store.errorSummary()["total"].toInt(),1);}
  // Diagnostics report the log without reading it.
  const auto diagnostics=operations.diagnostics();
  QVERIFY(diagnostics["logging"].toObject()["available"].toBool());QVERIFY(!diagnostics["loggingDegraded"].toBool());QVERIFY(diagnostics.contains("uncleanExit"));
  operations.shutdown();
 }
};
// Every host runs this suite as if its distro disabled debug output the way
// Fedora's /usr/share/qt6/qtlogging.ini does (*.debug=false, #191): Qt reads
// the user's QtProject/qtlogging.ini with the same low precedence.
int main(int argc,char** argv) {
 QTemporaryDir config;
 if(!config.isValid()||!QDir().mkpath(config.filePath("QtProject")))return 2;
 {QFile rules(config.filePath("QtProject/qtlogging.ini"));if(!rules.open(QIODevice::WriteOnly))return 2;rules.write("[Rules]\n*.debug=false\n");}
 qputenv("XDG_CONFIG_HOME",config.path().toLocal8Bit());
 qunsetenv("QT_LOGGING_RULES");qunsetenv("QT_LOGGING_CONF");
 QCoreApplication app(argc,argv);
 LoggingContract test;
 QTEST_SET_MAIN_SOURCE_PATH
 return QTest::qExec(&test,argc,argv);
}
#include "test_logging.moc"

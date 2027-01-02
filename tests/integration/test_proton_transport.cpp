#include <QElapsedTimer>
#include "storage/proton/ProtonProvider.h"
#include <QDBusConnection>
#include <QTest>
#include <QUuid>
using namespace putgd;
// The default collection of a Secret Service on the test's private bus.
class LockedCollection:public QObject {
 Q_OBJECT
 Q_CLASSINFO("D-Bus Interface","org.freedesktop.Secret.Collection")
 Q_PROPERTY(bool Locked READ locked)
public:
 bool isLocked=true;
 bool locked()const{return isLocked;}
};
class ProtonTransportTest:public QObject {
 Q_OBJECT
 static Destination destination(const QString& fixture="auth") {
  auto settings=ProtonProvider::defaults();settings["fixture"]=fixture;settings["requestTimeoutMs"]=1000;
  return {"proton-drive","synthetic","revision",settings,{{"mode","keychain"},{"reference","putgd/proton/transport-"+QUuid::createUuid().toString(QUuid::WithoutBraces)}}};
 }
 static UploadResult upload(ProtonProvider& provider,const Destination& d,std::shared_ptr<std::atomic_bool> cancel={},std::function<void(const UploadProgress&)> progress={},std::optional<int> timeoutOverride={}) {
  UploadRequest req;req.destination=d;req.condition="absent";req.candidate="synthetic.txt";req.publicationId="synthetic";
  req.cancellation=std::move(cancel);req.progress=std::move(progress);req.requestTimeoutMs=timeoutOverride;
  UploadResult result;provider.upload(req,[&](UploadResult r){result=r;});return result;
 }
private slots:
 void transportFailureDisposition_data(){
  QTest::addColumn<QString>("fixture");QTest::addColumn<QString>("status");QTest::addColumn<QString>("error");
  QTest::newRow("confirmed-auth-failure")<<QString("auth")<<QString("failed")<<QString("authentication_required");
  QTest::newRow("unconfirmed-exit")<<QString("crash")<<QString("unknown")<<QString("proton_result_unknown");
 }
 void transportFailureDisposition(){
  QFETCH(QString,fixture);QFETCH(QString,status);QFETCH(QString,error);ProtonProvider provider;provider.setUploadTimeoutsForTesting(1000,1000);const auto d=destination(fixture);
  const auto r=upload(provider,d);QCOMPARE(r.status,status);QCOMPARE(r.error.code,error);
  ShareRequest req;req.id="synthetic-share";req.action="create";req.receipt.destination=d;ShareResult sharing;
  provider.share(req,[](const QJsonObject&,auto ack){ack({});},[&](ShareResult r){sharing=r;});QCOMPARE(sharing.status,status);QCOMPARE(sharing.error.code,error);QCOMPARE(provider.diagnostics()["activeHelpers"].toInt(),0);
 }
 // Cancellation after dispatch must not tell the caller it is safe to upload again.
 void cancelAfterDispatchLeavesTheUploadOutcomeUnknown(){
  ProtonProvider provider;provider.setUploadTimeoutsForTesting(1000,1000);
  auto cancel=std::make_shared<std::atomic_bool>(false);
  const auto r=upload(provider,destination("cancel-slow"),cancel,[&](const UploadProgress& p){
   if(p.bytesTransferred&&*p.bytesTransferred>=200)cancel->store(true);
  });
  QCOMPARE(r.status,QString("unknown"));QCOMPARE(r.error.code,QString("proton_result_unknown"));
  QVERIFY2(r.error.message.contains("Upload was cancelled after it was sent"),qPrintable(r.error.message));
  QCOMPARE(provider.diagnostics()["activeHelpers"].toInt(),0);
 }
 // A helper that finds no session while the keychain's default collection is locked was hidden
 // the session, not signed out: the user is told to unlock, not to reconnect.
 void lockedKeychainIsNotSignedOut(){
  auto bus=QDBusConnection::sessionBus();QVERIFY(bus.isConnected());
  LockedCollection collection;
  QVERIFY(bus.registerObject("/org/freedesktop/secrets/aliases/default",&collection,QDBusConnection::ExportAllProperties));
  QVERIFY(bus.registerService("org.freedesktop.secrets"));
  ProtonProvider provider;
  auto r=upload(provider,destination("auth"));
  QCOMPARE(r.status,QString("failed"));QCOMPARE(r.error.code,QString("keychain_unavailable"));QVERIFY(r.error.details["locked"].toBool());
  // The upload preflight's name check carries the failure inside an ok reply; its status stays.
  NameCheck check;
  provider.checkName(destination("nested-auth"),"name.png",[&](NameCheck value){check=value;});
  QCOMPARE(check.status,QString("inconclusive"));QCOMPARE(check.error.code,QString("keychain_unavailable"));QVERIFY(check.error.details["locked"].toBool());
  // An open keychain: the account really is signed out.
  collection.isLocked=false;
  QCOMPARE(upload(provider,destination("auth")).error.code,QString("authentication_required"));
  provider.checkName(destination("nested-auth"),"name.png",[&](NameCheck value){check=value;});
  QCOMPARE(check.error.code,QString("authentication_required"));
  // #3151: a login that isn't in an open keychain is nothing to delete; a locked keychain may hide it.
  Error forgetting;QCOMPARE(provider.setup("forgetCredentials",destination("auth"),{},forgetting),(QJsonObject{{"deleted",false}}));QVERIFY(!forgetting);
  collection.isLocked=true;
  // The helper would crash here: it isn't asked, so the link password stays with the login.
  provider.setup("forgetCredentials",destination("crash"),{{"passwordReference","synthetic-link-password"}},forgetting);
  QCOMPARE(forgetting.code,QString("credential_access_denied"));QVERIFY(forgetting.details["locked"].toBool());collection.isLocked=false;
  QVERIFY(bus.unregisterService("org.freedesktop.secrets"));bus.unregisterObject("/org/freedesktop/secrets/aliases/default");
  r=upload(provider,destination("auth"));
  QCOMPARE(r.error.code,QString("authentication_required"));
 }
};
QTEST_GUILESS_MAIN(ProtonTransportTest)
#include "test_proton_transport.moc"

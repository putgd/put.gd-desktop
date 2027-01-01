#include "app/FileUploads.h"
#include "core/ArtifactStore.h"
#include "core/ByteSize.h"
#include "app/UploadClient.h"
#include "app/HistoryService.h"
#include "app/LocalServer.h"
#include "core/Log.h"
#include "encrypt/EncryptPage.h"
#include "fixtures/U2Fixtures.h"
#include "fixtures/Waits.h"
#include "core/HistoryStore.h"
#include <QUuid>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <atomic>
#include <optional>
#include <thread>
#include <fcntl.h>
#include <unistd.h>
using namespace putgd;
// "Upload with put.gd" from a file manager (#1105): the checks upload.files
// runs before an operation exists, its stored route, and the --upload client's
// pure parts (cgroup leaf, library path, URI resolution and gio parsing).
namespace {
QJsonObject wait(std::function<void(JsonReply)> start,Error* error=nullptr) {
 bool done=false;QJsonObject value;
 start([&](Error e,QJsonObject result){if(error)*error=e;value=result;done=true;});
 if(!putgd::test::waitFor([&]{return done;},20000))qWarning("timed out");
 return value;
}
QJsonObject profile(const QString& id){return {{"id",id},{"label","Synthetic "+id},{"provider","opaque"},{"settings",QJsonObject{{"workspace","fixture-workspace"}}},{"credentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}};}
Settings settingsWith(const QJsonArray& profiles,const QJsonObject& captureDefaults={},const QJsonObject& preferences={}){
 auto document=test::configuration(QDir::tempPath());document["profiles"]=profiles;
 auto actions=document["actions"].toObject();for(const auto& name:Settings::actionNames()){auto action=actions[name].toObject();action["profileId"]=profiles.isEmpty()?QJsonValue(QJsonValue::Null):profiles.first().toObject()["id"];actions[name]=action;}document["actions"]=actions;
 if(!captureDefaults.isEmpty())document["captureDefaults"]=captureDefaults;
 auto prefs=document["preferences"].toObject();for(auto it=preferences.begin();it!=preferences.end();++it)prefs[it.key()]=it.value();document["preferences"]=prefs;
 return Settings::fromValidated(document);
}
QString write(const QString& path,const QByteArray& bytes){QDir().mkpath(QFileInfo(path).absolutePath());QFile file(path);if(!file.open(QIODevice::WriteOnly))return {};file.write(bytes);return path;}
}
class FileUploadsContract final:public QObject {
 Q_OBJECT
 QTemporaryDir dir_;
 std::shared_ptr<test::OpaqueProvider> provider_=std::make_shared<test::OpaqueProvider>();
 std::unique_ptr<ProviderRegistry> registry_;std::unique_ptr<SettingsService> settings_;std::unique_ptr<test::Source> source_;
 std::unique_ptr<OperationService> operations_;
 QString files(const QString& name) const {return dir_.filePath("files/"+name);}
 QJsonObject finished(const QString& id){
  QJsonObject operation;
  putgd::test::waitFor([&]{operation=wait([&](JsonReply reply){operations_->inspect(id,std::move(reply));});return !Operation::activeState(operation["state"].toString());},30000);
  return operation;
 }
private slots:
 void refusalNames() {
  QCOMPARE(UploadClient::noticeName("sftp://alice:secret@host/?token=x"),QString("sftp://host/"));
 }
 // #2405: an encrypted upload is checked by what it sends. An unknown size (a recording before its export) checks
 // only the page's type; a size that is only a bound (a folder before it is zipped) is refused only when every form
 // it could take is, so a destination that refuses .bin still takes a folder that may zip under the inline limit.
 void encryptedChecksFollowWhatIsKnownAboutTheSize(){
  FileUploads::Policy policy;policy.encrypt=true;policy.encryptInlineBytes=1024*1024;
  ProviderCapabilities caps;caps.maximumObjectBytes=10*1024;
  // Unknown: no size limit applies yet, whatever it is.
  QVERIFY(!FileUploads::fileProblem(caps,{"recording.webm",-1},"Tiny",policy));
  caps.refusedTypes={"html"};
  auto problem=FileUploads::fileProblem(caps,{"recording.webm",-1},"Tiny",policy);
  QCOMPARE(problem.code,QString("destination_type_unsupported"));QCOMPARE(problem.message,QString("Tiny doesn't accept .html files, and encrypted, this file uploads as a .html page."));
  // A bound over the inline limit, where a page and data file would be refused for .bin but a page alone would fit.
  ProviderCapabilities noBin;noBin.refusedTypes={"bin"};
  QCOMPARE(FileUploads::fileProblem(noBin,{"folder.zip",2*1024*1024},"No bin",policy).code,QString("destination_type_unsupported"));
  QVERIFY(!FileUploads::fileProblem(noBin,{"folder.zip",2*1024*1024},"No bin",policy,true));
  // A bound refused in each form it could take: the data file's limit and the inline page's both.
  ProviderCapabilities small;small.maximumObjectBytes=encrypt::encryptedSize(0,true).page+16;
  problem=FileUploads::fileProblem(small,{"folder.zip",2*1024*1024},"Small",policy,true);
  QCOMPARE(problem.code,QString("destination_object_too_large"));
  QVERIFY2(problem.message.startsWith("Encrypted, this file's data uploads beside its page as a file of up to "),qPrintable(problem.message));
  // An exact size says the page's size, and a bound says "up to".
  ProviderCapabilities typed;typed.typeMaximumBytes={{"html",2048}};
  const auto typedMessage=FileUploads::fileProblem(typed,{"notes.txt",10},"Typed",policy).message;
  QCOMPARE(typedMessage,QStringLiteral("Encrypted, this file uploads as a page of up to %1. Typed accepts .html files up to %2.").arg(ByteSize::fileSummary(encrypt::encryptedSize(10,false).page),ByteSize::fileSummary(2048)));
  QCOMPARE(FileUploads::encryptedFileProblem(typed,FileUploads::EncryptedPart::Page,4096,"Typed").message,QStringLiteral("Encrypted, this file uploads as a %1 page. Typed accepts .html files up to %2.").arg(ByteSize::fileSummary(4096),ByteSize::fileSummary(2048)));
  // An image-only host takes the image, never its page.
  ProviderCapabilities images;images.acceptedTypes={"png","jpg"};
  QVERIFY(!FileUploads::fileProblem(images,{"shot.png",10},"Images",FileUploads::Policy{}));
  QCOMPARE(FileUploads::fileProblem(images,{"shot.png",10},"Images",policy).code,QString("destination_type_unsupported"));
 }
 void initTestCase() {
  QVERIFY(dir_.isValid());logging::open(dir_.filePath("state/logs"));
  registry_=std::make_unique<ProviderRegistry>();registry_->add("opaque",provider_);
  auto* registry=registry_.get();
  settings_=std::make_unique<SettingsService>(dir_.filePath("config.json"),[registry](const auto& id,const auto& value){return registry->validate(id,value);});
  QVERIFY(settings_->save(test::configuration(dir_.path()),{}));
  source_=std::make_unique<test::Source>();source_->payload=test::textPayload();
  operations_=std::make_unique<OperationService>(dir_.filePath("data"),*settings_,*registry_,*source_);PUTGD_TRY_VERIFY(operations_->ready());
  operations_->setInstallation("system");
 }
 void cleanupTestCase() {operations_->shutdown();logging::close();}

 // Routing: requested profile, else a capture default with a profile, else the only destination.
 void routeResolution() {
  const auto two=QJsonArray{profile("a"),profile("b")};
  auto route=FileUploads::resolve(settingsWith(two,{{"destination","upload"},{"profileId","b"},{"publicationMode","private"}}));
  QVERIFY(!route.error);QCOMPARE(route.profileId,QString("b"));QCOMPARE(route.publicationMode,QString("private"));
  route=FileUploads::resolve(settingsWith(two,{{"destination","upload"},{"profileId","b"},{"publicationMode","share"}}),"a");
  QCOMPARE(route.profileId,QString("a"));QCOMPARE(route.publicationMode,QString("share"));
  QCOMPARE(FileUploads::resolve(settingsWith(two),"missing").error.code,QString("profile_not_found"));
  // A capture default with a null profile, or a local one, does not choose.
  QCOMPARE(FileUploads::resolve(settingsWith(two,{{"destination","upload"},{"profileId",QJsonValue::Null},{"publicationMode","default"}})).error.code,QString("destination_required"));
  QCOMPARE(FileUploads::resolve(settingsWith(two,{{"destination","local"},{"profileId","a"},{"publicationMode","default"}})).error.code,QString("destination_required"));
  route=FileUploads::resolve(settingsWith(QJsonArray{profile("only")},{{"destination","local"},{"profileId",QJsonValue::Null},{"publicationMode","default"}}));
  QVERIFY(!route.error);QCOMPARE(route.profileId,QString("only"));
  QCOMPARE(FileUploads::resolve(settingsWith({})).error.code,QString("destination_required"));
  // The operation's own settings carry the route and still validate.
  const auto document=FileUploads::routedDocument(settingsWith(two),{{},"b","private"});
  QVERIFY(!Settings::validate(document,[](const QString&,const QJsonObject&){return Error{};}));
  QCOMPARE(document["captureDefaults"]["profileId"].toString(),QString("b"));QCOMPARE(document["captureDefaults"]["publicationMode"].toString(),QString("private"));
 }
 void installationIdentity() {
  QVERIFY(!FileUploads::matchInstallation("system","system"));
  const auto error=FileUploads::matchInstallation("appimage","system");
  QCOMPARE(error.code,QString("installation_mismatch"));QVERIFY(error.message.contains("installed package"));
 }
 // Every bad item is named; nothing is accepted when any is bad.
 void foldersFollowTheSetting() {
  const auto root=dir_.filePath("tree/Photos");
  write(root+"/a.jpg","a");write(root+"/nested/b.jpg","bb");write(root+"/.hidden","h");QDir().mkpath(root+"/empty");
  QFile::link(root+"/a.jpg",root+"/link.jpg");
  auto selection=FileUploads::select({root},settingsWith(QJsonArray{profile("a")},{},{{"fileManagerFolders","files"}}),"files",0,-1);
  QVERIFY2(!selection.error,qPrintable(selection.error.message));
  QCOMPARE(selection.files.size(),3); // the symlink is skipped
  for(const auto& origin:selection.origins)QCOMPARE(origin,root);
  QVERIFY(!selection.zipFolders);
  selection=FileUploads::select({root},settingsWith(QJsonArray{profile("a")}),"files",0,-1);
  QVERIFY2(!selection.error,qPrintable(selection.error.message));QVERIFY(selection.zipFolders);QCOMPARE(selection.files,QStringList{root});
  QVERIFY(selection.diskBytes>=selection.sourceBytes);
  // A backslash can't go into a zip portably: refused by name, like files mode's naming policy.
  const auto odd=dir_.filePath("tree/Odd");write(odd+"/a\\b.txt","x");
  selection=FileUploads::select({odd},settingsWith(QJsonArray{profile("a")}),"files",0,-1);
  QCOMPARE(selection.error.code,QString("files_rejected"));QVERIFY(selection.error.message.contains("backslash"));
  // Names that are not UTF-8 can't keep their name in a zip, and could collide.
  const auto latin=dir_.filePath("tree/Latin");QDir().mkpath(latin);
  {const auto name=QFile::encodeName(latin)+"/a\xff.txt";const int fd=::open(name.constData(),O_WRONLY|O_CREAT|O_TRUNC,0600);QVERIFY(fd>=0);QCOMPARE(::write(fd,"x",1),ssize_t(1));::close(fd);}
  selection=FileUploads::select({latin},settingsWith(QJsonArray{profile("a")}),"files",0,-1);
  QCOMPARE(selection.error.code,QString("files_rejected"));QVERIFY(selection.error.message.contains("UTF-8"));
  // A valid name may start with U+FEFF, which a QString round trip would drop.
  const auto bom=dir_.filePath(QStringLiteral("tree/\uFEFFphotos"));write(bom+"/a.jpg","a");
  QVERIFY2(!FileUploads::select({bom},settingsWith(QJsonArray{profile("a")}),"files",0,-1).error,"a U+FEFF folder name is valid UTF-8");
  // Over the file limit in files mode: the folder is named.
  auto document=settingsWith(QJsonArray{profile("a")},{},{{"fileManagerFolders","files"}}).document;auto limits=document["limits"].toObject();limits["maxFiles"]=2;document["limits"]=limits;
  selection=FileUploads::select({root},Settings::fromValidated(document),"files",0,-1);
  QCOMPARE(selection.error.code,QString("input_excessive"));QVERIFY(selection.error.message.contains("Photos"));
 }

 // The session method end to end: an operation that uploads, links and copies like a capture.
 void uploadsThroughTheStoredRoute() {
  const auto a=write(files("route-a.txt"),"alpha"),b=write(files("route-b.txt"),"beta");
  Error error;const auto accepted=wait([&](JsonReply reply){operations_->uploadFiles({a,b},{},"system",std::move(reply));},&error);
  QVERIFY2(!error,qPrintable(error.message));
  const auto operation=finished(accepted["operationId"].toString());
  QCOMPARE(operation["state"].toString(),QString("completed"));QCOMPARE(operation["action"].toString(),QString(OperationService::fileManagerAction));
  QCOMPARE(operation["items"].toArray().size(),2);
  for(const auto& item:operation["items"].toArray())QCOMPARE(item.toObject()["uploadStatus"].toString(),QString("uploaded"));
  QCOMPARE(operation["destination"]["profileId"].toString(),QString("test"));
 }
 void refusalsComeBeforeAnyOperation() {
  const auto a=write(files("refused.txt"),"x");
  Error error;wait([&](JsonReply reply){operations_->uploadFiles({a},{},"appimage",std::move(reply));},&error);
  QCOMPARE(error.code,QString("installation_mismatch"));
  wait([&](JsonReply reply){operations_->uploadFiles({a,files("gone.txt")},{},"system",std::move(reply));},&error);
  QCOMPARE(error.code,QString("files_rejected"));
  wait([&](JsonReply reply){operations_->uploadFiles({a},"nope","system",std::move(reply));},&error);
  QCOMPARE(error.code,QString("profile_not_found"));
  // No destination: refused, Settings opens, nothing saved locally.
  auto document=settings_->document();const auto saved=document;
  auto actions=document["actions"].toObject();for(const auto& name:Settings::actionNames()){auto action=actions[name].toObject();action["profileId"]=QJsonValue::Null;action["destination"]="local";actions[name]=action;}
  document["actions"]=actions;document["profiles"]=QJsonArray{};QVERIFY(settings_->save(document,settings_->revision()));
  QSignalSpy opened(operations_.get(),&OperationService::destinationRequired);
  wait([&](JsonReply reply){operations_->uploadFiles({a},{},"system",std::move(reply));},&error);
  QCOMPARE(error.code,QString("destination_required"));QCOMPARE(opened.size(),1);
  QVERIFY(settings_->save(saved,settings_->revision()));
 }

 // "Other uploads go to": an unlinked image-only host refuses non-images without uploading
 // anything; linked, a mixed file batch sends the image to the host and the other file to
 // its link, and clipboard text goes to the link.
 void imageHostSendsOtherUploadsToItsLink() {
  auto host=std::make_shared<test::OpaqueProvider>();host->acceptedTypes={"png","jp*"};registry_->add("imagehost",host);
  const auto saved=settings_->document();
  const auto restore=qScopeGuard([&]{settings_->save(saved,settings_->revision());});
  const auto linked=[&](bool link){
   auto document=saved;auto profiles=document["profiles"].toArray();
   QJsonObject pics{{"id","pics"},{"label","Pics"},{"provider","imagehost"},{"settings",QJsonObject{{"workspace","pics"}}},{"credentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}};
   if(link)pics["otherUploads"]="test";
   profiles.append(pics);document["profiles"]=profiles;
   auto actions=document["actions"].toObject();for(const auto& name:Settings::actionNames()){auto action=actions[name].toObject();action["destination"]="upload";action["profileId"]="pics";actions[name]=action;}document["actions"]=actions;
   document["captureDefaults"]=QJsonObject{{"destination","upload"},{"profileId","pics"},{"publicationMode","default"}};
   return document;
  };
  const auto png=write(files("photo.png"),"not really a png"),txt=write(files("notes.txt"),"plain text");
  const int hostBefore=host->uploads.load(),otherBefore=provider_->uploads.load();
  // No link: refused before anything is sent.
  QVERIFY(settings_->save(linked(false),settings_->revision()));
  Error error;wait([&](JsonReply reply){operations_->uploadFiles({png,txt},{},"system",std::move(reply));},&error);
  QCOMPARE(error.code,QString("destination_type_unsupported"));
  QCOMPARE(host->uploads.load(),hostBefore);QCOMPARE(provider_->uploads.load(),otherBefore);
  // Linked: images stay on the image host; other files and clipboard text route to the link.
  QVERIFY(settings_->save(linked(true),settings_->revision()));
  auto accepted=wait([&](JsonReply reply){operations_->uploadFiles({txt,png},{},"system",std::move(reply));},&error);
  QVERIFY2(!error,qPrintable(error.message));
  const auto ids=accepted["operations"].toArray();QCOMPARE(ids.size(),2);
  const auto own=finished(ids[0].toString()),moved=finished(ids[1].toString());
  QCOMPARE(own["state"].toString(),QString("completed"));QCOMPARE(own["destination"]["profileId"].toString(),QString("pics"));
  QCOMPARE(own["items"][0]["artifact"]["name"].toString(),QString("photo.png"));
  QCOMPARE(moved["state"].toString(),QString("completed"));QCOMPARE(moved["destination"]["profileId"].toString(),QString("test"));
  QCOMPARE(moved["items"][0]["artifact"]["name"].toString(),QString("notes.txt"));
  accepted=wait([&](JsonReply reply){operations_->invoke("clipboard",std::move(reply));},&error);
  QVERIFY2(!error,qPrintable(error.message));
  const auto clipboard=finished(accepted["operationId"].toString());
  QCOMPARE(clipboard["state"].toString(),QString("completed"));QCOMPARE(clipboard["destination"]["profileId"].toString(),QString("test"));
  QCOMPARE(host->uploads.load(),hostBefore+1);QCOMPARE(provider_->uploads.load(),otherBefore+2);
  PUTGD_TRY_COMPARE(operations_->diagnostics()["activeOperations"].toInt(),0);
 }
 // Security (CodeRabbit, Sr Manager): an encrypted upload never reaches an image-only host, and when it follows that
 // host's Other uploads link it keeps the host's passphrase rule on every route (upload.files, an encrypted capture, a
 // recording) or is refused. A diagnostics package goes only where it was sent, never to Other uploads.
 void imageHostLinkKeepsDiagnosticsAndPassphrase() {
  auto host=std::make_shared<test::OpaqueProvider>();host->acceptedTypes={"png","jp*"};registry_->add("imagehost-sec",host);
  const auto saved=settings_->document();
  const auto restore=qScopeGuard([&]{settings_->save(saved,settings_->revision());provider_->encryptable=false;operations_->setEncryptHooks({},{});});
  // The link's encrypted-page check has passed, so only the passphrase rule can refuse.
  operations_->setEncryptHooks([](const QString&,const QJsonObject&){return QJsonObject{{"state","passed"}};},[](const QString&,const QJsonObject&){return QString();});
  provider_->encryptable=true;
  const auto settingsWith=[&](bool link,const QString& ownMode,const QString& linkMode){
   auto document=saved;auto profiles=document["profiles"].toArray();
   for(qsizetype i=0;i<profiles.size();++i){auto other=profiles[i].toObject();if(other["id"]=="test"){if(linkMode=="off")other.remove("encrypt");else other["encrypt"]=QJsonObject{{"mode",linkMode},{"passphraseCredentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}};profiles[i]=other;}}
   QJsonObject pics{{"id","pics"},{"label","Pics"},{"provider","imagehost-sec"},{"settings",QJsonObject{{"workspace","pics"}}},{"credentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}};
   if(link)pics["otherUploads"]="test";
   if(ownMode!="off")pics["encrypt"]=QJsonObject{{"mode",ownMode},{"passphraseCredentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}}};
   profiles.append(pics);document["profiles"]=profiles;
   auto actions=document["actions"].toObject();for(const auto& name:Settings::actionNames()){auto action=actions[name].toObject();action["destination"]="upload";action["profileId"]="pics";actions[name]=action;}document["actions"]=actions;
   document["captureDefaults"]=QJsonObject{{"destination","upload"},{"profileId","pics"},{"publicationMode","default"}};
   return document;
  };
  // A file manager's encrypted request, as upload.files runs it (LocalServer): the encrypted entry's check, then the upload.
  const auto menuUpload=[&](const QStringList& paths){
   if(auto refused=operations_->encryptRefusal(QString::fromLatin1(OperationService::fileManagerAction),{},"system"))return refused;
   Error error;wait([&](JsonReply reply){operations_->uploadFiles(paths,{},"system",std::move(reply),"report",{{"enabled",true}});},&error);
   return error;
  };
  const auto png=write(files("secret.png"),"not really a png");
  // 1. No link: an encrypted upload to the image host is refused before anything is sent; it never reaches the host.
  QVERIFY(settings_->save(settingsWith(false,"off","off"),settings_->revision()));
  auto error=menuUpload({png});
  QCOMPARE(error.code,QString("encrypt_unavailable"));QVERIFY(isRuleRefusal(error));
  // 2. The host requires a passphrase and its link encrypts with a key only: refused on every route.
  QVERIFY(settings_->save(settingsWith(true,"passphrase","on"),settings_->revision()));
  error=menuUpload({png});
  QCOMPARE(error.code,QString("encrypt_passphrase_required"));
  wait([&](JsonReply reply){operations_->uploadFiles({png},{},"system",std::move(reply));},&error);
  QCOMPARE(error.code,QString("encrypt_passphrase_required"));
  wait([&](JsonReply reply){operations_->invoke("clipboard",std::move(reply),{{"encrypt",true}});},&error);
  QCOMPARE(error.code,QString("encrypt_passphrase_required"));
  {Operation clip;clip.action=Settings::recordingActionName();clip.settings=settings_->snapshot();
   const auto profile=clip.settings.profiles.value("pics");clip.destination={"imagehost-sec","pics",{},profile["settings"].toObject(),profile["credentials"].toObject()};
   QCOMPARE(operations_->recordingUploadCheck(clip,"test","recording.mp4",-1,true).code,QString("encrypt_passphrase_required"));
   QCOMPARE(operations_->recordingUploadCheck(clip,"test","recording.mp4",4096,true).code,QString("encrypt_passphrase_required"));
   // Not encrypted, the clip follows the link as before: the passphrase rule is about encryption only.
   QVERIFY(operations_->recordingUploadCheck(clip,"test","recording.mp4",4096,false).code!=QLatin1String("encrypt_passphrase_required"));}
  // 3. A passphrase sent with the request keeps it passphrase-protected: that upload may follow the link.
  QVERIFY(!operations_->passphraseCarried(settings_->snapshot(),"pics","test",true));
  // Retry: an encrypted upload already routed to the key-only link (before this rule) is never sent again that way.
  {Operation routed;routed.id=QUuid::createUuid().toString(QUuid::WithoutBraces);routed.action=QString::fromLatin1(OperationService::fileManagerAction);
   routed.settings=settings_->snapshot();routed.settingsRevision=settings_->revision();routed.created=QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
   const auto profile=routed.settings.profiles.value("test");routed.destination={profile["provider"].toString(),"test",settings_->revision(),profile["settings"].toObject(),profile["credentials"].toObject()};
   routed.encrypt={{"requested",true}};routed.request={{"routedFrom",QJsonObject{{"profileId","pics"},{"label","Pics"}}},{"reason","encryptedLinks"}};
   OperationItem item;item.artifact.id=QUuid::createUuid().toString(QUuid::WithoutBraces);item.artifact.name="secret.png";item.artifact.path=png;item.artifact.mime="image/png";item.artifact.bytes=16;
   item.uploadStatus="failed";item.publicationId=QUuid::createUuid().toString(QUuid::WithoutBraces);routed.items.append(item);routed.restore(OperationState::Failed);
   {HistoryStore store(operations_->databasePath());const auto saved=store.saveOperation(routed);QVERIFY2(!saved,qPrintable(saved.message));}
   const int uploads=provider_->uploads.load();
   Error retried;wait([&](JsonReply reply){operations_->retry(routed.id,std::move(reply));},&retried);
   QCOMPARE(retried.code,QString("encrypt_passphrase_required"));QCOMPARE(provider_->uploads.load(),uploads);}
  // 4. The link uses a passphrase too: the same rule holds there, so the upload goes to the link, never to the host.
  QVERIFY(settings_->save(settingsWith(true,"passphrase","passphrase"),settings_->revision()));
  QVERIFY(!operations_->passphraseCarried(settings_->snapshot(),"pics","test",false));
  QCOMPARE(host->uploads.load(),0);
  // A diagnostics package for Pics, which takes no .zip, stays with Pics and is refused there; nothing goes to its link
  // (before the fix it followed Other uploads and reached the link's destination).
  {QVERIFY(settings_->save(settingsWith(true,"off","off"),settings_->revision()));
   const auto uploads=provider_->uploads.load();
   const auto package=write(files("putgd-diagnostics-20261208-120000Z.zip"),"not really a zip");
   Error refused;bool answered=false;std::optional<Operation> ended;
   operations_->uploadDiagnostics(package,"pics",[&](Error e,QJsonObject){refused=e;answered=true;},[&](const Operation& op){ended=op;});
   PUTGD_TRY_VERIFY(ended.has_value());
   QVERIFY2(answered&&!refused,qPrintable(refused.message));
   QCOMPARE(ended->destination.profileId,QString("pics"));QCOMPARE(ended->state(),OperationState::Failed);
   QCOMPARE(ended->error.code,QString("destination_type_unsupported"));
   QCOMPARE(provider_->uploads.load(),uploads);QCOMPARE(host->uploads.load(),0);}
 }
 // #2465: Other uploads belongs to a destination that takes only some types, the only kind whose Settings page shows the
 // card. A link stored on any other destination (by hand, or through the settings API) does nothing: encrypted uploads
 // and new albums stay with that destination, which says it can't make them, and nothing names the link.
 void otherUploadsOnlyWhereTheCardShows() {
  auto general=std::make_shared<test::OpaqueProvider>();registry_->add("general-2465",general);
  auto host=std::make_shared<test::OpaqueProvider>();host->acceptedTypes={"png"};registry_->add("switching-2465",host);
  const auto saved=settings_->document();
  const auto restore=qScopeGuard([&]{settings_->save(saved,settings_->revision());provider_->encryptable=false;provider_->pageable=false;});
  // The link: it can make encrypted links and show albums.
  provider_->encryptable=true;provider_->pageable=true;
  const auto linkedFrom=[&](const QString& id,const QString& providerId){
   auto document=saved;auto profiles=document["profiles"].toArray();
   profiles.append(QJsonObject{{"id",id},{"label","Box"},{"provider",providerId},{"settings",QJsonObject{{"workspace",id}}},{"credentials",QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}},{"otherUploads","test"}});
   document["profiles"]=profiles;
   auto actions=document["actions"].toObject();for(const auto& name:Settings::actionNames()){auto action=actions[name].toObject();action["destination"]="upload";action["profileId"]=id;actions[name]=action;}document["actions"]=actions;
   document["captureDefaults"]=QJsonObject{{"destination","upload"},{"profileId",id},{"publicationMode","default"}};
   return document;
  };
  const auto ignored=[&](const QString& id){
   const auto snapshot=settings_->snapshot();
   QVERIFY(snapshot.profiles.value(id).contains("otherUploads"));
   QVERIFY(FileUploads::otherUploads(snapshot,*registry_,id).isEmpty());
   QVERIFY(operations_->encryptingProfile(snapshot,id).isEmpty());
   QCOMPARE(operations_->defaultProfileId(),id);
   QString from;Error refusal;QCOMPARE(operations_->albumProfile({},from,refusal),id);QVERIFY(from.isEmpty());
   const auto entry=operations_->encryptedEntryState();QVERIFY(!entry["shown"].toBool());QCOMPARE(entry["profileId"].toString(),id);
   QVERIFY(!operations_->encryptedRegionEntry()["shown"].toBool());
   QVERIFY(!operations_->routes()["clipboard"].toObject().contains("otherUploads"));
   // An encrypted request is refused with the destination's own reason; it never goes to the link.
   const auto refused=operations_->encryptRefusal(QString::fromLatin1(OperationService::fileManagerAction));
   QCOMPARE(refused.code,QString("encrypt_unavailable"));QCOMPARE(refused.details["profileId"].toString(),id);
  };
  // A destination that takes every type (Catbox, say) with a link written into its settings.
  QVERIFY(settings_->save(linkedFrom("box","general-2465"),settings_->revision()));
  ignored("box");
  // A destination that took only images had the card and its link was followed; switched to take any file (a custom
  // uploader's Accepts), the stored link stays and does nothing, as the card is gone.
  QVERIFY(settings_->save(linkedFrom("pics","switching-2465"),settings_->revision()));
  QCOMPARE(FileUploads::otherUploads(settings_->snapshot(),*registry_,"pics"),QString("test"));
  QCOMPARE(operations_->encryptingProfile(settings_->snapshot(),"pics"),QString("test"));QCOMPARE(operations_->defaultProfileId(),QString("test"));
  host->acceptedTypes.clear();
  ignored("pics");
 }
 // #1105, #4439: files chosen while put.gd still reads its saved credentials wait as a queued upload.
 void uploadWaitsForTheGate() {
  const auto a=write(files("gated.txt"),"x");std::atomic_bool reading{true};
  const auto leave=qScopeGuard([this]{operations_->setUploadGate({});});
  operations_->setUploadGate([&reading]{return reading?Error{"initializing","put.gd is reading its saved credentials",{}}:Error{};});
  const auto phase=[this](const QString& id){return wait([&](JsonReply reply){operations_->inspect(id,std::move(reply));})["phase"].toString();};
  const auto start=[&]{Error error;const auto accepted=wait([&](JsonReply reply){operations_->uploadFiles({a},{},"system",std::move(reply));},&error);
   if(error)qWarning("%s",qPrintable(error.message));return accepted["operationId"].toString();};
  const auto cancelled=start(),uploaded=start();QVERIFY(!cancelled.isEmpty()&&!uploaded.isEmpty());
  PUTGD_COMPARE_STEADY(phase(uploaded),QString("queued"),300);
  wait([&](JsonReply reply){operations_->cancel(cancelled,std::move(reply));});
  QCOMPARE(finished(cancelled)["state"].toString(),QString("cancelled"));
  QCOMPARE(phase(uploaded),QString("queued"));
  reading=false;
  QCOMPARE(finished(uploaded)["state"].toString(),QString("completed"));
  // A destination that binds an upload to its account (Dropbox) needs the credentials for that: it waits too.
  std::atomic_bool readable{true};const auto unbind=qScopeGuard([this]{provider_->bind={};});
  provider_->bind=[&](Destination& destination){
   if(reading||!readable)return Error{"credential_setup_required","Unlock the saved credentials",{}};
   destination.binding={{"accountId","made-up"}};return Error{};};
  const auto bound=[this](const QString& id){Error error;return HistoryStore(operations_->databasePath()).operation(id,&error).destination.binding["accountId"].toString();};
  reading=true;const auto binds=start();QVERIFY(!binds.isEmpty());reading=false;
  QCOMPARE(finished(binds)["state"].toString(),QString("completed"));QCOMPARE(bound(binds),QString("made-up"));
  // The credentials couldn't be read: the files are kept for a Retry, which binds it once they are.
  reading=true;readable=false;const auto kept=start();QVERIFY(!kept.isEmpty());reading=false;
  const auto failed=finished(kept);
  QCOMPARE(failed["state"].toString(),QString("failed"));QCOMPARE(failed["error"].toObject()["code"].toString(),QString("credential_setup_required"));
  // "failed" is saved a moment before the upload is over, and until then a Retry is refused.
  PUTGD_TRY_COMPARE(operations_->diagnostics()["activeOperations"].toInt(),0);
  readable=true;Error error;wait([&](JsonReply reply){operations_->retry(kept,std::move(reply));},&error);
  QVERIFY2(!error,qPrintable(error.message));
  QCOMPARE(finished(kept)["state"].toString(),QString("completed"));QCOMPARE(bound(kept),QString("made-up"));
  PUTGD_TRY_COMPARE(operations_->diagnostics()["activeOperations"].toInt(),0);
 }
 void albumWaitsForTheGate() {
  const QByteArray bytes("made-up album item");const auto path=write(files("album.txt"),bytes);std::atomic_bool reading{false},readable{true};
  provider_->pageable=true;QJsonObject returned;operations_->setEncryptHelperForTesting(QCoreApplication::applicationDirPath()+"/putgd-cli");
  const auto leave=qScopeGuard([this]{operations_->setUploadGate({});operations_->setEncryptHooks({},{});operations_->setPageDraftReturn({},{});provider_->pageable=false;provider_->bind={};});
  operations_->setUploadGate([&reading]{return reading?Error{"initializing","put.gd is reading its saved credentials",{}}:Error{};});
  operations_->setEncryptHooks([](const QString&,const QJsonObject&){return QJsonObject{{"state","passed"}};},{});
  operations_->setPageDraftReturn([&returned](const QJsonObject& draft){returned=draft;return true;},[]{return true;});
  // As with Dropbox: the album can be bound to its account only once the credentials are read.
  provider_->bind=[&](Destination& destination){
   if(reading||!readable)return Error{"credential_setup_required","Unlock the saved credentials",{}};
   destination.binding={{"accountId","made-up"}};return Error{};};
  const auto phase=[this](const QString& id){return wait([&](JsonReply reply){operations_->inspect(id,std::move(reply));})["phase"].toString();};
  // An album holds History items: one is uploaded before the wait.
  const auto item=wait([&](JsonReply reply){operations_->uploadFiles({path},{},"system",std::move(reply));})["operationId"].toString();
  QCOMPARE(finished(item)["state"].toString(),QString("completed"));
  Error error;const auto kept=HistoryStore(operations_->databasePath()).operation(item,&error).items.value(0).artifact;QVERIFY(!kept.id.isEmpty());
  reading=true;
  const auto share=[&](const QString& title){
   OperationService::PageAdmission admission;OperationService::PageSource source;
   source.path=kept.path;source.historyId=kept.id;source.operationId=item;source.name="album.txt";source.type="text/plain";source.bytes=bytes.size();source.sha256=QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
   admission.sources={source};admission.title=title;admission.profileId=operations_->defaultProfileId();admission.composer=true;
   admission.manifest={{"v",1},{"title",title},{"items",QJsonArray{QJsonObject{{"name",source.name},{"type",source.type},{"size",double(source.bytes)},{"caption",""}}}}};
   admission.contentBytes=OperationService::pageBundleBytes(admission.manifest);admission.encrypt={{"enabled",false}};admission.draft={{"title",title},{"rows",QJsonArray{}}};
   Error refused;const auto accepted=wait([&](JsonReply reply){operations_->sharePage(std::move(admission),std::move(reply));},&refused);
   if(refused)qWarning("%s",qPrintable(refused.message));return accepted["operationId"].toString();};
  const auto cancelled=share("Cancelled album"),shared=share("Shared album");QVERIFY(!cancelled.isEmpty()&&!shared.isEmpty());
  PUTGD_COMPARE_STEADY(phase(shared),QString("queued"),300);
  // Cancel gives the album back to its window.
  wait([&](JsonReply reply){operations_->cancel(cancelled,std::move(reply));});
  QCOMPARE(finished(cancelled)["state"].toString(),QString("cancelled"));QCOMPARE(returned["title"].toString(),QString("Cancelled album"));
  const auto retry=[&](const QString& id){Error refused;wait([&](JsonReply reply){operations_->retry(id,std::move(reply));},&refused);return refused;};
  QCOMPARE(phase(shared),QString("queued"));
  reading=false;
  const auto done=finished(shared);
  QVERIFY2(done["state"].toString()=="completed",qPrintable(done["error"].toObject()["message"].toString()));
  QCOMPARE(HistoryStore(operations_->databasePath()).operation(shared,&error).destination.binding["accountId"].toString(),QString("made-up"));
  // The credentials couldn't be read: the album is kept for a Retry.
  reading=true;readable=false;const auto unread=share("Kept album");QVERIFY(!unread.isEmpty());reading=false;
  QCOMPARE(finished(unread)["error"].toObject()["code"].toString(),QString("credential_setup_required"));
  PUTGD_TRY_COMPARE(operations_->diagnostics()["activeOperations"].toInt(),0);
  readable=true;const auto refusal=retry(unread);QVERIFY2(!refusal,qPrintable(refusal.message));
  QCOMPARE(finished(unread)["state"].toString(),QString("completed"));
  PUTGD_TRY_COMPARE(operations_->diagnostics()["activeOperations"].toInt(),0);
  // The cancelled album was never checked, so it is shared again only from its window.
  QCOMPARE(retry(cancelled).code,QString("page_not_checked"));
 }
 void uriResolution() {
  QVERIFY(UploadClient::decodedNewline("sftp://host/a%0Ab.txt"));QVERIFY(!UploadClient::decodedNewline("sftp://host/a%20b.txt"));
  QCOMPARE(UploadClient::normalizedUri("SFTP://Host:22/a%20b"),UploadClient::normalizedUri("sftp://host/a%20b"));
  const auto parsed=UploadClient::parseGioInfo("type: regular\nuri: sftp://host/%C3%A9.txt\nlocal path: /run/user/1000/gvfs/sftp:host=host/é.txt\nattributes:\n  standard::type: 1\n"
                                               "type: regular\nuri: smb://srv/share/x\nattributes:\n");
  QCOMPARE(parsed.value(UploadClient::normalizedUri("sftp://host/%C3%A9.txt")),QString("/run/user/1000/gvfs/sftp:host=host/é.txt"));
  QVERIFY(!parsed.contains(UploadClient::normalizedUri("smb://srv/share/x")));
  // Recent and Starred items: no local path, a file:// target (#1105).
  const auto recent=UploadClient::parseGioInfo("type: shortcut\nuri: recent:///0c78a927\nattributes:\n  standard::type: 6\n  standard::target-uri: file:///home/lab/a%20b.png\n");
  QCOMPARE(recent.value(UploadClient::normalizedUri("recent:///0c78a927")),QString("/home/lab/a b.png"));
  // AppImage: file:// is decoded in-process; other schemes go to the host gio, newlines never do.
  QStringList asked;
  const auto result=UploadClient::resolve({"/abs/a.txt","file:///tmp/b%20c.txt","sftp://host/%C3%A9.txt","sftp://host/a%0Ab.txt","relative","-platform"},true,[&](const QStringList& uris){
   asked=uris;UploadClient::GioAnswer answer;answer.found.insert(UploadClient::normalizedUri("sftp://host/%C3%A9.txt"),"/run/user/1000/gvfs/sftp:host=host/é.txt");return answer;});
  QCOMPARE(asked,QStringList{"sftp://host/%C3%A9.txt"});
  QCOMPARE(result.paths,(QStringList{"/abs/a.txt","/tmp/b c.txt","/run/user/1000/gvfs/sftp:host=host/é.txt"}));
  QCOMPARE(result.unresolved,(QStringList{"sftp://host/a%0Ab.txt","relative","-platform"}));
  QVERIFY(result.needingGio.isEmpty());
  // A gio that couldn't run is told apart from one that found no local path.
  // Only what gio had to resolve is put down to it.
  const auto gioCantRun=[](const QStringList&){UploadClient::GioAnswer answer;answer.unavailable=true;return answer;};
  const auto noGio=UploadClient::resolve({"recent:///43a92608","relative.txt","/abs/a.txt"},true,gioCantRun);
  QCOMPARE(noGio.unresolved,(QStringList{"recent:///43a92608","relative.txt"}));QCOMPARE(noGio.needingGio,QStringList{"recent:///43a92608"});
  QVERIFY(UploadClient::resolve({"file:///tmp/x"},true,gioCantRun).needingGio.isEmpty());
  QVERIFY(UploadClient::resolve({"recent:///43a92608"},true,[](const QStringList&){return UploadClient::GioAnswer{};}).needingGio.isEmpty());
  // DEB/RPM: GIO in-process.
  QCOMPARE(UploadClient::resolve({"file:///tmp/x%20y"},false,{}).paths,QStringList{"/tmp/x y"});
 }
 // `--upload [--encrypt] --` (#2119): anything else is a usage error, so a build without
 // --encrypt refuses an encrypted entry's command line instead of uploading it plainly.
 void encryptOptionComesBeforeTheSeparator() {
  const auto first=[](QList<QByteArray> words,bool& encrypt){
   std::vector<char*> argv;for(auto& word:words)argv.push_back(word.data());
   return UploadClient::firstPath(int(argv.size()),argv.data(),encrypt);
  };
  bool encrypt=true;
  QCOMPARE(first({"putgd","--upload","--","/a"},encrypt),3);QVERIFY(!encrypt);
  QCOMPARE(first({"putgd","--upload","--encrypt","--","/a","--encrypt"},encrypt),4);QVERIFY(encrypt);
  QCOMPARE(first({"putgd","--upload","--encrypt","--"},encrypt),4);
  QCOMPARE(first({"putgd","--upload","--encrypt","/a"},encrypt),-1);
  QCOMPARE(first({"putgd","--upload","--","--encrypt"},encrypt),3);QVERIFY(!encrypt);
  QCOMPARE(first({"putgd","--upload","--encrypted","--","/a"},encrypt),-1);
  QCOMPARE(first({"putgd","--upload"},encrypt),-1);
 }
 // #2119: an encrypted request asks for capabilities first. A resident without
 // uploadFiles.encrypt (before #2079, or before the up-front check) gets no upload request at all.
 void residentWithoutEncryptGetsNoUpload() {
  QStringList asked;QJsonObject capabilities,sent;
  const UploadClient::Requester send=[&](const QString& method,const QJsonObject& params,Error& error){error={};asked<<method;if(method=="upload.files")sent=params;return method=="capabilities"?capabilities:QJsonObject{{"operationId","synthetic"}};};
  const QJsonObject encrypted{{"paths",QJsonArray{"/a"}},{"installation","system"},{"encrypt",QJsonObject{{"enabled",true}}}};
  Error error;
  for(const auto& older:{QJsonObject{},QJsonObject{{"schemaVersion",1}},QJsonObject{{"uploadFiles",QJsonObject{{"encrypt",false}}}}}) {
   asked.clear();capabilities=older;
   QVERIFY(UploadClient::sendUpload(send,encrypted,error).isEmpty());
   QCOMPARE(asked,QStringList{"capabilities"});QCOMPARE(error.code,QString("resident_outdated"));
   QCOMPARE(error.message,QString("put.gd was updated. Quit put.gd and open it again, then try again."));
  }
  // A resident that says yes gets the request exactly as built: encryption on, and a passphrase when one was given.
  asked.clear();capabilities={{"uploadFiles",QJsonObject{{"encrypt",true}}}};
  QCOMPARE(UploadClient::sendUpload(send,encrypted,error)["operationId"].toString(),QString("synthetic"));QVERIFY(!error);
  QCOMPARE(asked,(QStringList{"capabilities","upload.files"}));QCOMPARE(sent,encrypted);QVERIFY(sent["encrypt"].toObject()["enabled"].toBool());
  auto withPassphrase=encrypted;withPassphrase["encrypt"]=QJsonObject{{"enabled",true},{"passphrase","synthetic phrase"}};
  UploadClient::sendUpload(send,withPassphrase,error);QCOMPARE(sent["encrypt"].toObject()["passphrase"].toString(),QString("synthetic phrase"));QVERIFY(sent["encrypt"].toObject()["enabled"].toBool());
  // A plain upload asks nothing first.
  asked.clear();UploadClient::sendUpload(send,{{"paths",QJsonArray{"/a"}}},error);QCOMPARE(asked,QStringList{"upload.files"});
  // A capabilities request that fails, even after it was sent, sends nothing and is no unknown outcome.
  asked.clear();
  const UploadClient::Requester down=[&](const QString& method,const QJsonObject&,Error& e){asked<<method;e={"client_timeout","synthetic",{{"outcomeUnknown",true}}};return QJsonObject{};};
  UploadClient::sendUpload(down,encrypted,error);QCOMPARE(asked,QStringList{"capabilities"});QCOMPARE(error.code,QString("client_timeout"));QVERIFY(!error.details.contains("outcomeUnknown"));
  QCOMPARE(operations_->capabilities()["uploadFiles"].toObject()["encrypt"].toBool(),true);
 }
 // #2118, #2119: an encrypted upload.files to a destination that hasn't passed its encrypted-page
 // check is refused before anything is accepted, naming that destination. Only a menu entry (it
 // names its installation) opens the destination's Encrypted links card; another installation's
 // entry is refused as that first.
 void encryptedUploadToAnUntestedDestinationOpensItsTest() {
  HistoryService history(*operations_);LocalServer server(*settings_,*operations_,history);
  const auto a=write(files("encrypted.txt"),"secret");
  // A destination type that can encrypt, whose check hasn't run in this fixture.
  provider_->encryptable=true;
  QSignalSpy opened(operations_.get(),&OperationService::encryptCheckRequired);
  const auto refused=[&](const QJsonObject& params){
   QJsonObject result;Error error;bool done=false;
   server.dispatch({{"schemaVersion",1},{"requestId","encrypted-menu-upload"},{"session",server.socketPath()},{"method","upload.files"},{"params",params}},[&](Error e,QJsonObject r){error=e;result=r;done=true;});
   if(!putgd::test::waitFor([&]{return done;},20000))qWarning("upload.files timed out");
   return error;
  };
  const QJsonObject encrypt{{"enabled",true}};
  auto error=refused({{"paths",QJsonArray{a}},{"installation","system"},{"encrypt",encrypt}});
  QCOMPARE(error.code,QString("encrypt_check_required"));QCOMPARE(error.details["profileId"].toString(),QString("test"));
  QCOMPARE(opened.size(),1);QCOMPARE(opened.first().first().toString(),QString("test"));
  // The CLI and MCP name no installation: the same refusal, and no window.
  error=refused({{"paths",QJsonArray{a}},{"encrypt",encrypt}});
  QCOMPARE(error.code,QString("encrypt_check_required"));QCOMPARE(opened.size(),1);
  error=refused({{"paths",QJsonArray{a}},{"installation","appimage"},{"encrypt",encrypt}});
  QCOMPARE(error.code,QString("installation_mismatch"));QCOMPARE(opened.size(),1);
  provider_->encryptable=false;
 }
 // #1149: the client's requests cross the resident's raw session socket with
 // SessionClient's envelope: replies and refusals arrive as the resident sent
 // them, and a missing resident is client_unavailable with no unknown outcome.
 void requestOverTheRawSessionSocket() {
  HistoryService history(*operations_);LocalServer server(*settings_,*operations_,history);
  const auto runtime=dir_.filePath("rt");QVERIFY(QDir().mkpath(runtime));QVERIFY(!server.listen(runtime).error);
  const auto path=server.socketPath();
  // The resident answers from this thread's event loop, so the synchronous client runs beside it.
  auto ask=[&](const QString& socket,const QString& method,const QJsonObject& params,Error& error){
   QJsonObject result;std::atomic<bool> done{false};
   std::thread client([&]{result=UploadClient::request(socket,method,params,error);done=true;});
   if(!putgd::test::waitFor([&]{return done.load();},20000))qWarning("request timed out");
   client.join();return result;
  };
  Error error;const auto capabilities=ask(path,"capabilities",{},error);
  QVERIFY2(!error,qPrintable(error.code));QVERIFY(capabilities.contains("methods")||!capabilities.isEmpty());
  const auto unknown=ask(path,"no.such.method",{},error);
  QCOMPARE(error.code,QString("unknown_method"));QVERIFY(unknown.isEmpty());QVERIFY(!error.details.contains("outcomeUnknown"));
  const auto refused=ask(path,"upload.files",{{"paths",QJsonArray{"relative.txt"}},{"installation","system"}},error);
  QVERIFY(error);QVERIFY(refused.isEmpty());
  ask(dir_.filePath("rt/none/session.sock"),"capabilities",{},error);
  QCOMPARE(error.code,QString("client_unavailable"));QVERIFY(!error.details.contains("outcomeUnknown"));
 }
};
QTEST_GUILESS_MAIN(FileUploadsContract)
#include "test_file_uploads.moc"

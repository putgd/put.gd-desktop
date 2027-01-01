// #2179 Share as one page: the composer. Only failures that would be silent and costly: a page meant to be encrypted
// shared plain, typed captions lost, an unseen draft shared or discarded, or a wrong destination used.
#include <QApplication>
#include <QCoreApplication>
#include <QFocusEvent>
#include <QJsonArray>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTest>
#include <QTimer>
#include <algorithm>
#include "ui/PageComposer.h"
#include "fixtures/Waits.h"
using namespace putgd;
namespace {
// The resident's page.draft side as contract §5 gives it, kept in memory: it stores the draft, answers with the rows
// resolved from a table of items and the destinations the test sets, and records every call.
class DraftResident final:public SessionClient {
public:
 DraftResident():SessionClient(QString()){}
 QJsonObject draft{{"title",""},{"profileId",""},{"encrypt",QJsonValue::Null},{"rows",QJsonArray{}},{"fromPage",""},{"editKind",""}};
 QJsonArray destinations;QString defaultProfile;int revision=1;
 QHash<QString,QJsonObject> items; // historyId → resolved row (available, uploadedName, encryptedSource…) plus name/type/bytes
 QList<std::pair<QString,QJsonObject>> calls;
 QList<QJsonObject> shared; // the drafts page.share took
 // With holdSets, each page.draft set is decided at once but its answer waits in `held` until the test sends it.
 bool holdSets=false;QList<std::function<void()>> held;
 // With holdGets, each page.draft get reads the draft at once (as the resident answers in order) but its answer
 // waits in `held` too.
 bool holdGets=false;
 // Answers held by "method" or "method:action": decided at once, or when released for those also in decideLater.
 QSet<QString> hold,decideLater;
 // Another writer (an agent, History) changes the draft behind the window's back.
 void changeElsewhere(const QString& caption){auto rows=draft.value("rows").toArray();auto row=rows[0].toObject();row["caption"]=caption;rows[0]=row;draft["rows"]=rows;++revision;}
 // As the resident (#2179 round 6): every row has a rowId of its own, kept through every change.
 int rowIds=0;
 void stamp(){auto rows=draft.value("rows").toArray();QSet<QString> used;for(qsizetype i=0;i<rows.size();++i){auto r=rows[i].toObject();const auto id=r.value("rowId").toString();if(!id.isEmpty()&&!used.contains(id)){used.insert(id);continue;}r["rowId"]=QStringLiteral("r%1").arg(++rowIds);used.insert(r["rowId"].toString());rows[i]=r;}draft["rows"]=rows;}
 static bool at(const QJsonObject& p,int revision){const auto v=p.contains("expectRevision")?p.value("expectRevision"):p.value("revision");return v.isDouble()&&v.toInteger()==revision;}
 QJsonObject answer(){
  stamp();QJsonArray resolved;for(const auto& v:draft.value("rows").toArray()){auto r=items.value(v.toObject().value("historyId").toString());r.remove("name");r.remove("type");r.remove("bytes");if(!r.contains("available"))r["available"]=true;resolved.append(r);}
  return {{"revision",double(revision)},{"draft",draft},{"rows",resolved},{"destinations",destinations},{"defaultProfileId",defaultProfile}};
 }
 QStringList methods()const{QStringList out;for(const auto& c:calls)out<<c.first+(c.second.contains("action")?":"+c.second.value("action").toString():QString());return out;}
 RequestId request(const QString& method,const QJsonObject& params,QObject* receiver,Reply reply)override{
  calls.append({method,params});QPointer<QObject> guard(receiver);
  const auto key=method+(params.contains("action")?":"+params.value("action").toString():QString());
  if(hold.contains(key)||hold.contains(method)){
   if(decideLater.contains(key)||decideLater.contains(method)){held.append([this,guard,reply,method,params]{if(!guard)return;Error error;const auto out=handle(method,params,error);reply(error,out);});return ++next_;}
   Error error;const auto out=handle(method,params,error);held.append([guard,reply,error,out]{if(guard)reply(error,out);});return ++next_;}
  if(holdGets&&method=="page.draft"&&params.value("action")=="get"){const auto out=answer();held.append([guard,reply,out]{if(guard)reply({},out);});return ++next_;}
  if(holdSets&&method=="page.draft"&&params.value("action")=="set"){Error error;const auto out=handle(method,params,error);held.append([guard,reply,error,out]{if(guard)reply(error,out);});return ++next_;}
  QTimer::singleShot(0,this,[this,method,params,guard,reply]{if(!guard)return;Error error;const auto out=handle(method,params,error);reply(error,out);});
  return ++next_;
 }
 void abandon(RequestId)override{}
private:
 QJsonObject handle(const QString& method,const QJsonObject& p,Error& error){
  if(method=="page.draft"){
   const auto action=p.value("action").toString();
   if(action=="get")return answer();
   if(action=="discard"){if((p.contains("revision")||p.contains("expectRevision"))&&!at(p,revision)){error={"page_draft_conflict","The draft changed.",{{"current",answer()}}};return {};}draft=QJsonObject{{"title",""},{"profileId",""},{"encrypt",QJsonValue::Null},{"rows",QJsonArray{}},{"fromPage",""},{"editKind",""}};++revision;return {{"revision",double(revision)}};}
   if(action=="set"){if(!at(p,revision)){error={"page_draft_conflict","The draft changed.",{{"current",answer()}}};return {};}draft=p.value("draft").toObject();++revision;return answer();}
  }
  // As the resident: a share names the revision the window showed, and a changed draft is refused.
  if(method=="page.share"){if(!at(p,revision)){error={"page_draft_conflict","The draft changed.",{{"current",answer()}}};return {};}shared.append(draft);
   // As the resident: the shared draft is emptied, and the answer says at which revision.
   draft=QJsonObject{{"title",""},{"profileId",""},{"encrypt",QJsonValue::Null},{"rows",QJsonArray{}},{"fromPage",""},{"editKind",""}};++revision;return {{"operationId","page-operation"},{"draftRevision",double(revision)}};}
  error={"unknown_method","Not part of this test.",{}};return {};
 }
 RequestId next_=0;
};
QJsonObject destination(const QString& id,const QString& check,const QString& mode="off",bool canEncrypt=true){
 return {{"profileId",id},{"label","Team bucket"},{"provider","s3"},{"check",QJsonObject{{"state",check}}},{"encrypt",QJsonObject{{"available",check=="passed"&&canEncrypt},{"mode",mode},{"passphraseLoaded",true},{"reason",canEncrypt?QString():QString("This destination can no longer encrypt.")}}},{"deletionUrl",true}};
}
QJsonObject item(const QString& name,qint64 bytes=1000,bool available=true){return {{"name",name},{"type","image/png"},{"bytes",bytes},{"uploadedName",name},{"available",available}};}
struct Harness {
 DraftResident resident;UiSession session{resident};PageComposer composer{session};
 explicit Harness(const QStringList& names={"a.png","b.png","c.png"},const QString& check="passed"){
  resident.destinations={destination("team",check)};resident.defaultProfile="team";
  QJsonArray rows;for(const auto& n:names){resident.items.insert(n,item(n));rows.append(QJsonObject{{"historyId",n},{"caption",""},{"name",n},{"type","image/png"},{"bytes",1000},{"sha256",QString(64,'0')}});}
  resident.draft["rows"]=rows;
 }
 bool open(){composer.show();composer.activateWindow();return putgd::test::waitForWindowActive(&composer)&&putgd::test::waitFor([&]{return composer.state().value("loaded").toBool();});}
 QStringList shownOrder()const{QStringList out;for(const auto& r:composer.state().value("rows").toArray())out<<r.toObject().value("historyId").toString();return out;}
 QList<QPlainTextEdit*> captions()const{auto list=composer.findChildren<QPlainTextEdit*>("pageRowCaption");std::sort(list.begin(),list.end(),[](auto* a,auto* b){return a->mapTo(a->window(),QPoint()).y()<b->mapTo(b->window(),QPoint()).y();});return list;}
 QJsonObject command(const QJsonObject& params){QJsonObject out;bool done=false;Error error;composer.command(params,[&](Error e,QJsonObject r){error=e;out=r;done=true;});if(!putgd::test::waitFor([&]{return done;}))return {{"timedOut",true}};if(error)out["error"]=error.code;return out;}
};
// Answers the next modal question with the named button (or Cancel when empty), once it appears.
void answerQuestion(const QString& button,bool* seen=nullptr){
 auto* timer=new QTimer;timer->setInterval(20);auto tries=std::make_shared<int>(0);
 QObject::connect(timer,&QTimer::timeout,[timer,tries,button,seen]{
  if(auto* box=qobject_cast<QMessageBox*>(QApplication::activeModalWidget())){if(seen)*seen=true;timer->stop();timer->deleteLater();for(auto* b:box->buttons())if(b->text()==(button.isEmpty()?QString("Cancel"):button)){b->click();break;}return;}
  if(++*tries>250){timer->stop();timer->deleteLater();}
 });
 timer->start();
}
}
class PageComposerGui:public QObject {
 Q_OBJECT
private slots:
 // Encrypt: on for items uploaded encrypted, the user's choice sticks and is sent with Share, and
 // a choice the destination can't honour disables Share rather than sharing the page plain.
 void encryptDefaultsStickAndAreNeverWeakened(){
  Harness h({"secret.png","plain.png"});auto secret=h.resident.items["secret.png"];secret["encryptedSource"]=true;h.resident.items["secret.png"]=secret;
  QVERIFY(h.open());auto* encrypt=h.composer.findChild<QPushButton*>("pageEncrypt");QVERIFY(encrypt);
  PUTGD_TRY_VERIFY(encrypt->isChecked());QVERIFY(!h.composer.state().value("encrypt").toObject().value("userChoice").toBool());
  // Turned off by the user: kept in the draft, so adding items or reopening doesn't turn it back on.
  encrypt->click();PUTGD_TRY_COMPARE(h.resident.draft.value("encrypt"),QJsonValue(false));
  h.composer.load();PUTGD_VERIFY_STEADY(!encrypt->isChecked(),100);
  // On again, then the destination can no longer encrypt: Share is disabled, Encrypt stays on, and
  // Share sends nothing.
  encrypt->click();PUTGD_TRY_COMPARE(h.resident.draft.value("encrypt"),QJsonValue(true));
  h.resident.destinations={destination("team","passed","off",false)};h.composer.load();
  PUTGD_TRY_VERIFY(!h.composer.state().value("shareReason").toString().isEmpty());
  QVERIFY(encrypt->isChecked());QVERIFY(!h.composer.findChild<QPushButton*>("pageShare")->isEnabled());
  QCOMPARE(h.command({{"action","share"}}).value("error").toString(),QString("control_unavailable"));QVERIFY(!h.resident.methods().contains("page.share"));
  // Able again: Share carries Encrypt as shown.
  h.resident.destinations={destination("team","passed")};h.composer.load();PUTGD_TRY_VERIFY(h.composer.findChild<QPushButton*>("pageShare")->isEnabled());
  QCOMPARE(h.command({{"action","share"}}).value("operationId").toString(),QString("page-operation"));
  const auto shared=std::find_if(h.resident.calls.cbegin(),h.resident.calls.cend(),[](const auto& c){return c.first=="page.share";});QVERIFY(shared!=h.resident.calls.cend());
  QCOMPARE(shared->second.value("encrypt").toObject().value("enabled").toBool(),true);QCOMPARE(shared->second.value("fromDraft").toBool(),true);QCOMPARE(shared->second.value("profileId").toString(),QString("team"));
 }
 // Discard draft asks only when there's typed work (a title or a caption) and keeps it on Cancel.
 void discardAsksOnlyWithTypedText(){
  {Harness h;QVERIFY(h.open());auto* discard=h.composer.findChild<QPushButton*>("pageDiscard");PUTGD_TRY_VERIFY(discard->isEnabled());
   discard->click();PUTGD_TRY_VERIFY(h.resident.methods().contains("page.draft:discard"));}
  {Harness h;h.resident.draft["title"]="Reset a destination";QVERIFY(h.open());auto* discard=h.composer.findChild<QPushButton*>("pageDiscard");PUTGD_TRY_VERIFY(discard->isEnabled());
   bool asked=false;answerQuestion({},&asked);discard->click();QVERIFY(asked);PUTGD_VERIFY_STEADY(!h.resident.methods().contains("page.draft:discard"),100);QCOMPARE(h.resident.draft.value("title").toString(),QString("Reset a destination"));
   answerQuestion("Discard");discard->click();PUTGD_TRY_VERIFY(h.resident.methods().contains("page.draft:discard"));}
 }
 // Share sends only the draft the window shows. When another writer changed the draft first (a conflict on the
 // window's own save, or a change it hadn't read yet), nothing is shared: the window shows the resident's draft
 // and keeps typed captions.
 void shareNeverSendsADraftTheWindowDidntShow(){
  Harness h;QVERIFY(h.open());PUTGD_TRY_COMPARE(h.captions().size(),3);
  // A typed caption waits for its save while someone else changes the draft. The typed caption survives the
  // conflict and reaches the resident, but nothing is shared.
  auto* caption=h.captions()[0];caption->setFocus();QTest::keyClicks(caption,"Mine");h.resident.changeElsewhere("Theirs");
  auto out=h.command({{"action","share"}});QCOMPARE(out.value("error").toString(),QString("page_draft_conflict"));
  QVERIFY(h.resident.shared.isEmpty());QVERIFY(h.composer.isVisible());
  PUTGD_TRY_COMPARE(h.resident.draft.value("rows").toArray().first().toObject().value("caption").toString(),QString("Mine"));
  QCOMPARE(h.captions()[0]->toPlainText(),QString("Mine"));
  QVERIFY(!h.composer.state().value("blocking").toArray().isEmpty());
  // A change the window hasn't read yet, with nothing typed: the share is refused too.
  h.resident.changeElsewhere("Newer");out=h.command({{"action","share"}});QCOMPARE(out.value("error").toString(),QString("page_draft_conflict"));QVERIFY(h.resident.shared.isEmpty());
  PUTGD_TRY_COMPARE(h.captions()[0]->toPlainText(),QString("Newer"));
  // Once the window shows the resident's draft, Share sends exactly that.
  out=h.command({{"action","share"}});QCOMPARE(out.value("operationId").toString(),QString("page-operation"));
  QCOMPARE(h.resident.shared.size(),1);QCOMPARE(h.resident.shared.first().value("rows").toArray().first().toObject().value("caption").toString(),QString("Newer"));
 }
 // #2179 Sol D1: a Share waits for a save; History's add moves the draft on (rows the person hasn't looked at) and the
 // window shows it; then the save's answer arrives, naming the older revision. The Share is refused as a conflict and
 // no page.share goes out for the newer revision.
 void aShareWaitingOnASaveNeverSharesADraftAddedMeanwhile(){
  Harness h;QVERIFY(h.open());PUTGD_TRY_COMPARE(h.captions().size(),3);
  h.resident.items.insert("d.png",item("d.png"));
  h.resident.holdSets=true;
  auto* caption=h.captions()[0];caption->setFocus();QTest::keyClicks(caption,"Mine");
  Error shareError;bool shareDone=false;
  h.composer.command({{"action","share"}},[&](Error e,QJsonObject){shareError=e;shareDone=true;});
  PUTGD_TRY_COMPARE(int(h.resident.held.size()),1);QVERIFY(!shareDone);
  // History adds an item: the resident's draft moves on, and the window adopts it while the Share still waits.
  auto rows=h.resident.draft.value("rows").toArray();rows.append(QJsonObject{{"historyId","d.png"},{"caption",""},{"name","d.png"},{"type","image/png"},{"bytes",1000},{"sha256",QString(64,'0')}});
  h.resident.draft["rows"]=rows;++h.resident.revision;auto added=h.resident.answer();added["added"]=1;added["leftOut"]=QJsonArray{};
  h.composer.showAdded(added);
  // Now the older save's answer.
  const auto stale=h.resident.held.takeFirst();h.resident.holdSets=false;stale();
  PUTGD_TRY_VERIFY(shareDone);
  QCOMPARE(shareError.code,QString("page_draft_conflict"));
  QVERIFY(!h.resident.methods().contains("page.share"));QVERIFY(h.resident.shared.isEmpty());
  // The person's caption is not lost, and the older answer never rolls the window back from the draft History made.
  PUTGD_TRY_COMPARE(h.captions()[0]->toPlainText(),QString("Mine"));
  QVERIFY(h.shownOrder().contains("d.png"));PUTGD_TRY_COMPARE(h.composer.state().value("revision").toInteger(),qint64(h.resident.revision));
 }
 // #2179 Sol S2: a draft read starts, then a save of the person's caption succeeds, then the read's answer arrives,
 // naming the revision before the save. The window keeps the saved caption and revision: an older read never rolls
 // it back.
 void anOlderDraftReadNeverRollsBackASave(){
  Harness h;QVERIFY(h.open());PUTGD_TRY_COMPARE(h.captions().size(),3);
  const auto before=h.resident.revision;
  h.resident.holdGets=true;h.composer.load();PUTGD_TRY_COMPARE(int(h.resident.held.size()),1);h.resident.holdGets=false;
  auto* caption=h.captions()[0];caption->setFocus();QTest::keyClicks(caption,"Mine");
  PUTGD_TRY_COMPARE(h.resident.draft.value("rows").toArray().first().toObject().value("caption").toString(),QString("Mine"));
  PUTGD_TRY_COMPARE(h.composer.state().value("revision").toInteger(),qint64(before+1));
  h.resident.held.takeFirst()();
  QCoreApplication::processEvents();
  QCOMPARE(h.composer.state().value("revision").toInteger(),qint64(before+1));
  QCOMPARE(h.composer.state().value("rows").toArray().first().toObject().value("caption").toString(),QString("Mine"));
  QCOMPARE(h.captions()[0]->toPlainText(),QString("Mine"));
  PUTGD_TRY_VERIFY(h.composer.state().value("shareEnabled").toBool());
 }
 // #2179 Sol S13: while Share admission is outstanding nothing in the draft can be edited, by the person or an agent;
 // when the resident refuses it as a conflict, editing comes back and the caption typed before Share survives.
 void editingIsLockedWhileAShareIsAdmitted(){
  Harness h;QVERIFY(h.open());PUTGD_TRY_COMPARE(h.captions().size(),3);
  auto* caption=h.captions()[1];caption->setFocus();QTest::keyClicks(caption,"Mine");
  h.resident.hold={"page.share"};h.resident.decideLater={"page.share"};
  Error shareError;bool shareDone=false;
  h.composer.command({{"action","share"}},[&](Error e,QJsonObject){shareError=e;shareDone=true;});
  PUTGD_TRY_COMPARE(int(h.resident.held.size()),1);
  for(auto* c:h.captions())QVERIFY(c->isReadOnly());
  QVERIFY(h.composer.findChild<QLineEdit*>("pageTitle")->isReadOnly());
  QTest::keyClicks(h.captions()[2],"Late");QCOMPARE(h.captions()[2]->toPlainText(),QString());
  QCOMPARE(h.command({{"action","caption"},{"index",2},{"text","Late"}}).value("error").toString(),QString("control_unavailable"));
  // Another writer changes the draft before the share is decided: a conflict.
  h.resident.changeElsewhere("Theirs");h.resident.hold.clear();h.resident.decideLater.clear();h.resident.held.takeFirst()();
  PUTGD_TRY_VERIFY(shareDone);QCOMPARE(shareError.code,QString("page_draft_conflict"));QVERIFY(h.resident.shared.isEmpty());
  QCOMPARE(h.captions()[1]->toPlainText(),QString("Mine"));QVERIFY(!h.captions()[1]->isReadOnly());
  QCOMPARE(h.resident.draft.value("rows").toArray().at(1).toObject().value("caption").toString(),QString("Mine"));
 }
 // #2179 Sol S16: the capture default changes while Share waits on a save. The page goes to the destination the
 // person saw, or not at all; never to the new default.
 void aShareNeverGoesToADefaultThatChangedWhileItWaited(){
  Harness h;auto other=destination("other","passed");other["label"]="Other bucket";h.resident.destinations.append(other);
  QVERIFY(h.open());QCOMPARE(h.composer.state().value("destination").toObject().value("profileId").toString(),QString("team"));
  h.resident.defaultProfile="other";
  auto* caption=h.captions()[0];caption->setFocus();QTest::keyClicks(caption,"Mine");
  // The save Share waits on brings the new default: the window now shows another destination, so the Share stops.
  const auto out=h.command({{"action","share"}});QVERIFY(!out.contains("timedOut"));
  QCOMPARE(out.value("error").toString(),QString("page_draft_conflict"));
  for(const auto& call:h.resident.calls)QVERIFY(call.first!="page.share");
 }
 // #4502: pressing Share album right after typing takes the keyboard from the field, which saves at once. The resident names
 // the new revision before it answers that save, while the mouse button is still down. The click shares the album all the same.
 // Another writer's change in that moment is still read, and nothing is shared unseen.
 void aClickOnShareRightAfterTypingShares_data(){QTest::addColumn<bool>("elsewhere");QTest::newRow("only the title changed")<<false;QTest::newRow("another writer too")<<true;}
 void aClickOnShareRightAfterTypingShares(){
  QFETCH(bool,elsewhere);Harness h;QVERIFY(h.open());PUTGD_TRY_COMPARE(h.captions().size(),3);
  const auto announce=[&]{h.session.applySnapshot(QJsonObject{{"pageDraft",QJsonObject{{"revision",double(h.resident.revision)},{"rows",3},{"typed",true}}}});};
  auto* title=h.composer.findChild<QLineEdit*>("pageTitle");auto* share=h.composer.findChild<QPushButton*>("pageShare");
  title->setFocus();QTest::keyClicks(title,"Demo");QVERIFY(share->isEnabled());
  h.resident.hold={"page.draft:set","page.draft:get"};const auto reads=h.resident.methods().count("page.draft:get");
  QTest::mousePress(share,Qt::LeftButton);PUTGD_TRY_COMPARE(int(h.resident.held.size()),1);QCOMPARE(h.resident.methods().last(),QString("page.draft:set"));
  if(elsewhere)h.resident.changeElsewhere("Theirs");
  announce();QCoreApplication::processEvents();QVERIFY(share->isEnabled());QVERIFY(share->isDown());
  QTest::mouseRelease(share,Qt::LeftButton);h.resident.hold.clear();
  while(!h.resident.held.isEmpty())h.resident.held.takeFirst()();
  if(!elsewhere){PUTGD_TRY_COMPARE(int(h.resident.shared.size()),1);QCOMPARE(h.resident.shared.first().value("title").toString(),QString("Demo"));QCOMPARE(h.resident.methods().count("page.draft:get"),reads);return;}
  PUTGD_TRY_COMPARE(h.captions()[0]->toPlainText(),QString("Theirs"));PUTGD_TRY_VERIFY(share->isEnabled());
  QVERIFY(h.resident.shared.isEmpty());QCOMPARE(title->text(),QString("Demo"));
 }
 // #2179 Sol S20: Discard waits on a save; another writer adds an item and the window reads it; then the save answers.
 // The newer draft is never discarded unseen: the person is asked again.
 void aDiscardNeverEmptiesADraftChangedWhileItWaited(){
  Harness h;h.resident.items.insert("d.png",item("d.png"));QVERIFY(h.open());PUTGD_TRY_COMPARE(h.captions().size(),3);
  h.resident.holdSets=true;auto* caption=h.captions()[0];caption->setFocus();QTest::keyClicks(caption,"Mine");
  QFocusEvent out(QEvent::FocusOut);QCoreApplication::sendEvent(caption,&out);PUTGD_TRY_COMPARE(int(h.resident.held.size()),1);
  Error discardError;bool discardDone=false;
  h.composer.command({{"action","discard"},{"confirm",true}},[&](Error e,QJsonObject){discardError=e;discardDone=true;});
  auto rows=h.resident.draft.value("rows").toArray();rows.append(QJsonObject{{"historyId","d.png"},{"caption",""},{"name","d.png"},{"type","image/png"},{"bytes",1000},{"sha256",QString(64,'0')}});h.resident.draft["rows"]=rows;++h.resident.revision;
  h.resident.holdSets=false;const int reads=int(h.resident.methods().count("page.draft:get"));h.composer.load();
  PUTGD_TRY_VERIFY(int(h.resident.methods().count("page.draft:get"))>reads);QCoreApplication::processEvents();
  h.resident.held.takeFirst()();
  PUTGD_TRY_VERIFY(discardDone);QCOMPARE(discardError.code,QString("page_draft_conflict"));
  QVERIFY(!h.resident.methods().contains("page.draft:discard"));QCOMPARE(h.resident.draft.value("rows").toArray().size(),4);
 }
 // #2179 Sol S26: History adds an item while the Discard question is open; the person confirms. The discard names the
 // revision shown when the question opened, so the resident refuses it and nothing is discarded unseen.
 void aDiscardConfirmedAfterAnAddDiscardsNothing(){
  Harness h;h.resident.draft["title"]="Kept";h.resident.items.insert("d.png",item("d.png"));QVERIFY(h.open());PUTGD_TRY_COMPARE(h.captions().size(),3);
  auto* timer=new QTimer(&h.composer);timer->setInterval(20);bool added=false;
  QObject::connect(timer,&QTimer::timeout,&h.composer,[&]{
   auto* box=qobject_cast<QMessageBox*>(QApplication::activeModalWidget());if(!box)return;timer->stop();
   auto rows=h.resident.draft.value("rows").toArray();rows.append(QJsonObject{{"historyId","d.png"},{"caption",""},{"name","d.png"},{"type","image/png"},{"bytes",1000},{"sha256",QString(64,'0')}});
   h.resident.draft["rows"]=rows;++h.resident.revision;auto answer=h.resident.answer();answer["added"]=1;answer["leftOut"]=QJsonArray{};h.composer.showAdded(answer);added=true;
   for(auto* b:box->buttons())if(b->text()=="Discard"){b->click();break;}});
  timer->start();h.composer.findChild<QPushButton*>("pageDiscard")->click();
  QVERIFY(added);QCoreApplication::processEvents();PUTGD_TRY_VERIFY(!h.composer.state().value("blocking").toArray().isEmpty());
  QCOMPARE(h.resident.draft.value("rows").toArray().size(),4);QCOMPARE(h.resident.draft.value("title").toString(),QString("Kept"));
 }
 // #2179 CodeRabbit: Share names the destination as the window showed it (its fingerprint), so the resident can refuse
 // a destination changed before admission.
 void shareNamesTheDestinationItShowed(){
  Harness h({"a.png"});auto team=destination("team","passed");team["fingerprint"]="shown-fingerprint";h.resident.destinations={team};QVERIFY(h.open());
  QVERIFY(!h.command({{"action","share"}}).contains("error"));
  QJsonObject sent;for(const auto& c:h.resident.calls)if(c.first=="page.share")sent=c.second;
  QCOMPARE(sent.value("destinationFingerprint").toString(),QString("shown-fingerprint"));
 }
 // A destination the person chose for the draft that can no longer show pages (or is gone) stays chosen and
 // blocks Share; the page never goes to another bucket on its own.
 void aChosenDestinationNeverSilentlySwitches(){
  Harness h({"a.png"});h.resident.draft["profileId"]="team";
  auto other=destination("other","passed");other["label"]="Other bucket";
  auto broken=destination("team","passed");broken["pageUnavailable"]="This destination type can't show put.gd pages.";
  h.resident.destinations={broken,other};h.resident.defaultProfile="other";QVERIFY(h.open());
  const auto state=h.composer.state();QCOMPARE(state.value("destination").toObject().value("profileId").toString(),QString("team"));
  QVERIFY(!state.value("shareEnabled").toBool());QVERIFY(!state.value("shareReason").toString().isEmpty());
  QCOMPARE(h.command({{"action","share"}}).value("error").toString(),QString("control_unavailable"));QVERIFY(h.resident.shared.isEmpty());
  // Gone from Settings altogether: still not switched.
  h.resident.destinations={other};h.composer.load();
  PUTGD_TRY_VERIFY(!h.composer.state().value("shareReason").toString().isEmpty());
  QCOMPARE(h.composer.state().value("destination").toObject().value("profileId").toString(),QString("team"));QVERIFY(h.resident.shared.isEmpty());
 }
};
QTEST_MAIN(PageComposerGui)
#include "test_page_composer.moc"

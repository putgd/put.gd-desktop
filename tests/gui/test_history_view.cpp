// History actions that remove or cancel something: each reaches exactly the
// confirmed targets. Layout, copy and view states are left to acceptance and
// the rendered catalog, except a layout that puts a control out of reach.
#include <QVBoxLayout>
#include <QBuffer>
#include <QDateTime>
#include <QUuid>
#include <QFontMetricsF>
#include <QJsonDocument>
#include <QFile>
#include <QTextDocument>
#include <cmath>
#include <memory>
#include <QAccessible>
#include <QApplication>
#include <QDir>
#include <QAction>
#include <QDialog>
#include <QFileDialog>
#include "ui/FileDialog.h"
#include "platform/HostOpen.h"
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScopeGuard>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalSpy>
#include <QTest>
#include <QTimer>
#include <QToolButton>
#include <QWindow>
#include <QStandardItemModel>
#include "Announcements.h"
#include "ui/HistoryFilmstrip.h"
#include "ui/ViewState.h"
#include "ui/HistoryModel.h"
#include "core/Recovery.h"
#include "ui/HistoryWindow.h"
#include "ui/Ui.h"
#include "putgd/strings/history.h"
#include "fixtures/UiSessionFixture.h"
#include "fixtures/FakeRecordingBackend.h"
#include "fixtures/Waits.h"
using namespace putgd;using namespace putgd::test;
class HistoryGui:public QObject {
 Q_OBJECT
 // The remote-deletion confirmation, as an agent or test finds it.
 static QDialog* deletionDialog(){for(auto* widget:QApplication::topLevelWidgets())if(auto* dialog=qobject_cast<QDialog*>(widget);dialog&&dialog->isVisible()&&dialog->objectName()=="confirmAction"&&dialog->windowTitle()=="Delete from destination — put.gd")return dialog;return nullptr;}
 static void selectRow(QListView* view,int row){view->selectionModel()->select(view->model()->index(row,0),QItemSelectionModel::ClearAndSelect|QItemSelectionModel::Rows);view->setCurrentIndex(view->model()->index(row,0));}
private slots:
 // #4523: the ages are worked out as a row is drawn, so an open window that nobody touches has to draw them again.
 void agesGoOnInAnOpenWindowNobodyTouches(){
  QTemporaryDir d;ProviderRegistry registry;SettingsService settings(d.filePath("config.json"));QVERIFY(settings.save(configuration(d.path(),true),{}));
  Source source;OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
  auto* list=view.findChild<QListView*>("historyList");auto* times=view.findChild<QTimer*>("historyTimes");QVERIFY(list);QVERIFY2(times,"Nothing draws the ages again");QVERIFY(times->isActive()&&times->interval()<=60000);
  auto* model=qobject_cast<HistoryModel*>(list->model());QVERIFY(model);PUTGD_TRY_VERIFY(!model->busy());
  const auto age=[&]{return list->model()->index(0,0).data(HistoryModel::CreatedRole).toString();};
  // What the list's own paint events drew last, without asking it to draw.
  struct Drawn:QObject {std::function<QString()> age;QString last;bool eventFilter(QObject*,QEvent* event)override{if(event->type()==QEvent::Paint)last=age();return false;}} drawn;drawn.age=age;list->viewport()->installEventFilter(&drawn);
  // Stored with the window open: loading it takes less than the six seconds to its fifth minute.
  {HistoryStore ledger(operations.databasePath());Operation op;op.id="capture";op.action="region";op.created=QDateTime::currentDateTimeUtc().addSecs(-5*60+6).toString(Qt::ISODateWithMs);op.restore(OperationState::Completed);op.settings=settings.snapshot();
   OperationItem item;item.artifact.id="image";item.artifact.name="capture.png";item.artifact.mime="image/png";item.artifact.category="images";item.uploadStatus="uploaded";item.receipt.directUrl="https://example.invalid/image.png";op.items.append(item);QVERIFY(!ledger.saveOperation(op));}
  view.refresh();PUTGD_TRY_COMPARE(list->model()->rowCount(),1);PUTGD_TRY_COMPARE(drawn.last,strings::history::model::minutes_ago(4));
  times->setInterval(50);
  PUTGD_TRY_COMPARE_WITH_TIMEOUT(drawn.last,strings::history::model::minutes_ago(5),15000);
  view.hide();QVERIFY(!times->isActive());view.show();QVERIFY(times->isActive());
 }
 // #4550: an item offers Delete… or Delete from destination…, never both, and the Delete key asks before anything goes.
 void deleteIsOfferedOnlyWhereNothingCanBeDeletedOnline(){
  QTemporaryDir d;const auto home=qgetenv("HOME"),share=qgetenv("XDG_DATA_HOME");const auto restore=qScopeGuard([&]{qputenv("HOME",home);if(share.isNull())qunsetenv("XDG_DATA_HOME");else qputenv("XDG_DATA_HOME",share);});
  qputenv("HOME",QFile::encodeName(d.path()));qputenv("XDG_DATA_HOME",QFile::encodeName(d.filePath("share")));QVERIFY(QDir(d.path()).mkpath("share"));
  ProviderRegistry registry;registry.add("opaque",std::make_shared<OpaqueProvider>());const auto keeps=std::make_shared<OpaqueProvider>();keeps->allowDelete=false;registry.add("keeps",keeps);
  auto doc=configuration(d.path(),true);auto profiles=configuration(d.path())["profiles"].toArray();auto other=profiles.first().toObject();other["id"]="kept";other["label"]="Uguu";other["provider"]="keeps";profiles.append(other);doc["profiles"]=profiles;
  SettingsService settings(d.filePath("config.json"),[&](auto id,auto value){return registry.validate(id,value);});QVERIFY(settings.save(doc,{}));
  Source source;OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  const auto store=[&](const QString& name,int age,const QString& provider,const QString& profile){
   Operation op;op.id=name;op.action="region";op.settings=settings.snapshot();op.created=QDateTime::currentDateTimeUtc().addSecs(-age).toString(Qt::ISODateWithMs);op.restore(OperationState::Completed);
   OperationItem item;auto& file=item.artifact;file.id=name+"-file";file.name=name+".png";file.mime="image/png";file.category="images";const auto path=fixture(d.path(),file.name,name.toUtf8());
   file.bytes=name.size();file.sha256=QString::fromLatin1(QCryptographicHash::hash(name.toUtf8(),QCryptographicHash::Sha256).toHex());item.uploadStatus="local_only";item.local.status="saved";item.local.path=path;
   if(!provider.isEmpty()){item.uploadStatus="uploaded";auto& receipt=item.receipt;receipt.destination={provider,profile,"revision",QJsonObject{{"workspace","fixture-workspace"}},QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}};receipt.objectReference={{"format",1},{"fileId",name}};receipt.publicationId=name;receipt.concurrencyToken=name;receipt.directUrl="https://example.invalid/"+name;}
   op.items.append(item);return !HistoryStore(operations.databasePath()).saveOperation(op);
  };
  QVERIFY(store("saved",1,{},{})&&store("kept",2,"keeps","kept")&&store("uploaded",3,"opaque","test"));
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
  auto* list=view.findChild<QListView*>("historyList");QVERIFY(list);PUTGD_TRY_COMPARE(list->model()->rowCount(),3);auto* model=qobject_cast<HistoryModel*>(list->model());PUTGD_TRY_VERIFY(!model->busy());
  const auto menu=[&](const QList<int>& rows){
   QStringList deletes;list->clearSelection();for(const int row:rows)list->selectionModel()->select(list->model()->index(row,0),QItemSelectionModel::Select|QItemSelectionModel::Rows);
   QTimer::singleShot(0,&view,[&]{auto* menu=qobject_cast<QMenu*>(QApplication::activePopupWidget());if(!menu)return;for(const auto* action:menu->actions())if(action->text().startsWith("Delete"))deletes<<action->text();menu->close();});
   emit list->customContextMenuRequested(list->visualRect(list->model()->index(rows.first(),0)).center());return deletes;
  };
  QCOMPARE(menu({0}),QStringList{"Delete…"});QCOMPARE(menu({1}),QStringList{"Delete…"});QCOMPARE(menu({2}),QStringList{strings::history::window::delete_from_destination()});
  QCOMPARE(menu({0,1}),QStringList{"Delete…"});QCOMPARE(menu({0,2}),QStringList{strings::history::window::delete_count_from_destination(1)});
  // The question names every file, says what stays online, and Cancel is what Enter and Esc choose.
  QString asked;bool agree=false;QTimer answer;answer.setInterval(20);connect(&answer,&QTimer::timeout,&view,[&]{
   auto* box=qobject_cast<QMessageBox*>(QApplication::activeModalWidget());if(!box||!box->findChild<QPushButton*>("historyDeleteLocalConfirm"))return;
   answer.stop();asked=box->property("confirmationText").toString().remove(QChar(0x200b));QCOMPARE(box->defaultButton(),box->button(QMessageBox::Cancel));box->button(agree?QMessageBox::Yes:QMessageBox::Cancel)->click();});
  auto* key=view.findChild<QAction*>("historyDeleteKey");QVERIFY(key);QSignalSpy pressed(key,&QAction::triggered);
  // The key goes to the active window only, and a closed question doesn't hand that back here: count that it arrived.
  const auto pressDelete=[&](const QList<int>& rows){view.activateWindow();QVERIFY(waitForWindowActive(&view));asked.clear();pressed.clear();list->clearSelection();for(const int row:rows)list->selectionModel()->select(list->model()->index(row,0),QItemSelectionModel::Select|QItemSelectionModel::Rows);list->setFocus();answer.start();QTest::keyClick(list,Qt::Key_Delete);QCOMPARE(pressed.size(),1);};
  // Pressed again before the question is there, the key doesn't ask twice.
  pressDelete({0,1});QTest::keyClick(list,Qt::Key_Delete);PUTGD_TRY_VERIFY(!asked.isEmpty());PUTGD_VERIFY_STEADY(!QApplication::activeModalWidget(),300);for(const auto* part:{"Delete 2 items from this computer?","saved.png","kept.png","Uguu"})QVERIFY2(asked.contains(part)||asked.contains(d.filePath(part)),part);
  QCOMPARE(list->model()->rowCount(),3);QVERIFY(QFile::exists(d.filePath("saved.png"))&&QFile::exists(d.filePath("kept.png")));
  // On an upload that can be deleted online the key does nothing, as before.
  pressDelete({2});PUTGD_VERIFY_STEADY(asked.isEmpty(),300);answer.stop();
  // Without a trash the person is told, and the file and its item stay.
  const auto refused=[&]{return QJsonDocument(view.historyState()["errorNotice"].toObject()).toJson(QJsonDocument::Compact);};const auto trash=d.filePath("share/Trash");
  QVERIFY(!QFile::exists(trash));QFile blocked(trash);QVERIFY(blocked.open(QIODevice::WriteOnly));blocked.close();
  agree=true;pressDelete({0});PUTGD_TRY_VERIFY(!asked.isEmpty());PUTGD_TRY_VERIFY(refused().contains("to the trash"));QVERIFY2(refused().contains("saved.png"),refused().constData());
  QCOMPARE(list->model()->rowCount(),3);QVERIFY(QFile::exists(d.filePath("saved.png")));QVERIFY(QFile::remove(trash));
  pressDelete({0});PUTGD_TRY_VERIFY(!asked.isEmpty());QVERIFY(asked.contains(d.filePath("saved.png")));
  PUTGD_TRY_VERIFY(list->model()->rowCount()==2);QVERIFY2(list->model()->rowCount()==2,refused().constData());
  QVERIFY(!QFile::exists(d.filePath("saved.png"))&&QFile::exists(d.filePath("kept.png")));
  QCOMPARE(QDir(d.filePath("share/Trash/files")).entryList(QDir::Files),QStringList{"saved.png"});
 }
 // A file that moves after selection is refused by page.addToDraft. Keep its
 // machine-readable reason in the reply, but explain it in the History notice.
 void albumNoticeExplainsMissingLocalCopy(){
  QTemporaryDir d;
  SettingsService settings(d.filePath("config.json"));
  QVERIFY(settings.save(configuration(d.path(),true),{}));
  ProviderRegistry registry;Source source;
  OperationService operations(d.filePath("data"),settings,registry,source);
  PUTGD_TRY_VERIFY(operations.ready());
  const auto path=d.filePath("sample.png");
  QImage image(64,64,QImage::Format_RGB32);image.fill(Qt::blue);
  QVERIFY(image.save(path));
  {
   HistoryStore ledger(operations.databasePath());
   Operation op;op.id="sample";op.action="region";op.settings=settings.snapshot();
   op.created=QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
   op.restore(OperationState::Completed);
   OperationItem item;auto& file=item.artifact;
   file.id="sample-file";file.name="sample.png";file.mime="image/png";file.category="images";
   item.uploadStatus="local_only";item.local.status="saved";item.local.path=path;
   QFile original(path);QVERIFY(original.open(QIODevice::ReadOnly));file.bytes=original.size();
   file.sha256=QString::fromLatin1(QCryptographicHash::hash(original.readAll(),QCryptographicHash::Sha256).toHex());
   op.items.append(item);QVERIFY(!ledger.saveOperation(op));
   // #4490: an upload that never started has an entry without a file. It is named like the others.
   Operation empty;empty.id="empty";empty.action="clipboard";empty.settings=op.settings;
   empty.created=QDateTime::currentDateTimeUtc().addSecs(1).toString(Qt::ISODateWithMs);
   empty.error={"source_unsupported","Synthetic empty clipboard.",{}};empty.restore(OperationState::Failed);QVERIFY(!ledger.saveOperation(empty));
  }
  HistoryService history(operations);PageService pages(operations);
  UiSessionFixture fixture(settings,operations,history);fixture.server.setPageService(&pages);
  HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
  auto* list=view.findChild<QListView*>("historyList");
  auto* notice=view.findChild<QLabel*>("historyErrorNoticeText");
  QVERIFY(list&&notice);
  PUTGD_TRY_COMPARE(list->model()->rowCount(),2);
  // A screen reader gets the failed entry's error as the row's name, and only the keys as its description.
  auto* rows=QAccessible::queryAccessibleInterface(list);QVERIFY(rows);QCOMPARE(rows->childCount(),2);
  for(int row=0;row<2;++row){auto* item=rows->child(row);QVERIFY(item);QCOMPARE(item->text(QAccessible::Description),QString("Press Enter for details or Menu for actions."));}
  list->selectAll();
  PUTGD_TRY_VERIFY(view.historyState()["pageShare"].toObject()["action"].toObject()["enabled"].toBool());
  Announcements heard;
  QVERIFY(QFile::rename(path,d.filePath("moved.png")));
  QJsonObject result;
  view.command({{"action","sharePage"}},[&](Error error,QJsonObject state){
   QVERIFY(!error);result=state["pageAdd"].toObject();
  });
  PUTGD_TRY_VERIFY(!result.isEmpty());
  QCOMPARE(result["leftOut"].toArray().size(),2);
  QCOMPARE(result["leftOut"].toArray().first().toObject()["reason"].toString(),QString("local_moved"));
  QCOMPARE(result["leftOut"].toArray().last().toObject()["reason"].toString(),QString("no_file"));
  // The notice shows in History's floating feedback layer, which places and
  // shows itself on the next event-loop turn (Ui::floatingFeedback), so the
  // reply can arrive before the banner is on screen.
  QVERIFY(!view.historyState()["errorNotice"].toObject().isEmpty());
  PUTGD_TRY_VERIFY(notice->isVisible());
  QCOMPARE(notice->text(),QString("Nothing to add. sample.png (local copy moved or changed). Clipboard capture (no file)."));
  if(Announcements::supported)PUTGD_TRY_COMPARE(Announcements::said().count(notice->text()),1);
 }
 void errorFactsKeepOpaqueMessagesAndSeparateAlbumAdvice(){
  const auto reason=QStringLiteral("Item (a. Select Edit page b, so c.png) changed! Try again.");
  const auto step=QStringLiteral("Recommencez ici !");
  auto error=recoveryError("page_item_changed",reason,step);
  QJsonObject row{{"operationId","op"},{"page",QJsonObject{}},{"uploadStatus","failed"},
                  {"records",QJsonArray{QJsonObject{}}},{"error",error.toJson()}};
  const auto displayed=[&]{return HistoryModel::statusFacts(row,{},HistoryModel::Presentation::Row);};
  QCOMPARE(displayed().value(1).text,reason);
  QCOMPARE(HistoryModel::statusFacts(row).value(1).text,reason+" "+step);
  error.details={};row["error"]=error.toJson();
  QCOMPARE(displayed().value(1).text,error.message);
  row.remove("page");
  QCOMPARE(displayed().value(1).text,error.message);
  error.message=HistoryModel::failureLabel(row);row["error"]=error.toJson();
  QCOMPARE(displayed().size(),1);
 }
 void feedbackDoesNotMoveTheWorkArea(){
  QWidget area;
  area.resize(720,460);
  auto* box=new QVBoxLayout(&area);
  auto* work=new QPushButton(&area);
  box->addWidget(work);
  auto* message=Ui::floatingFeedback(&area);
  area.show();
  PUTGD_TRY_VERIFY(work->isVisible());
  const auto position=work->geometry();
  Ui::feedback(message,strings::history::window::stored_link_copied());
  auto* dismiss=area.findChild<QToolButton*>("dismissFeedback");
  PUTGD_TRY_VERIFY(dismiss&&dismiss->isVisible());
  QCOMPARE(work->geometry(),position);
  dismiss->click();
  QVERIFY(!message->isVisible());
  Ui::feedback(message,strings::history::window::stored_link_copied());
  PUTGD_TRY_VERIFY(message->isVisible());
  Ui::feedback(message,{});
  QVERIFY(!message->isVisible());
  QCOMPARE(work->geometry(),position);
 }
 void filmstripKeepsSelectionAndVerifiesRetainedBytes(){
  QTemporaryDir d;SettingsService settings(d.filePath("config.json"));
  QVERIFY(settings.save(configuration(d.path(),true),{}));
  ProviderRegistry registry;Source source;
  OperationService operations(d.filePath("data"),settings,registry,source);
  PUTGD_TRY_VERIFY(operations.ready());
  {
   HistoryStore ledger(operations.databasePath());
   for(int i=0;i<2;++i){
    Operation op;op.id=QString("frame%1").arg(i);op.action="region";
    op.created=QDateTime::currentDateTimeUtc().addSecs(-i).toString(Qt::ISODateWithMs);
    op.restore(OperationState::Completed);op.settings=settings.snapshot();
    OperationItem item;auto& file=item.artifact;
    file.id=QString("item%1").arg(i);file.name=file.id+".png";file.mime="image/png";file.category="images";
    item.uploadStatus="local_only";item.local.status="saved";item.local.path=d.filePath(file.name);
    QImage image(640,360,QImage::Format_RGB32);image.fill(Qt::blue);QVERIFY(image.save(item.local.path));
    QFile original(item.local.path);QVERIFY(original.open(QIODevice::ReadOnly));file.bytes=original.size();
    file.sha256=QString::fromLatin1(QCryptographicHash::hash(original.readAll(),QCryptographicHash::Sha256).toHex());
    original.close();file.previewPath=d.filePath(file.id+"-thumb.png");
    QVERIFY(image.scaled(120,68).save(file.previewPath));
    if(i){image.fill(Qt::red);QVERIFY(image.save(item.local.path));}
    op.items.append(item);QVERIFY(!ledger.saveOperation(op));
   }
  }
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);
  HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
  auto* strip=view.findChild<QListView*>("historyFilmstrip");
  auto* list=view.findChild<QListView*>("historyList");
  QVERIFY(strip);QCOMPARE(strip->selectionModel(),list->selectionModel());
  PUTGD_TRY_COMPARE(strip->model()->rowCount(),2);
  QCOMPARE(view.historyState()["view"].toString(),QString("list"));
  auto* controls=view.findChild<QWidget*>("historyHeader");QVERIFY(controls);
  const int top=controls->mapTo(&view,QPoint()).y();
  const auto change=[&](QString name){
   view.command({{"action","setView"},{"view",name}},[](Error error,QJsonObject){QVERIFY(!error);});
   QCOMPARE(view.historyState()["view"].toString(),name);
   const auto state=view.saveViewState();
   QVERIFY(!validateUiState({{"schemaVersion",1},{"history",state}}));
   PUTGD_TRY_COMPARE(controls->mapTo(&view,QPoint()).y(),top);
   HistoryWindow restored(fixture.session);
   QVERIFY(restored.restoreViewState(state));
   QCOMPARE(restored.historyState()["view"].toString(),name);
  };
  change("filmstrip");PUTGD_TRY_VERIFY(strip->isVisible());
  PUTGD_TRY_COMPARE(view.historyState()["previewSource"].toString(),QString("local"));
  strip->setFocus();QTest::keyClick(strip,Qt::Key_Right);
  PUTGD_TRY_COMPARE(view.historyState()["previewSource"].toString(),QString("thumbnail"));
  QCOMPARE(strip->currentIndex().row(),1);
  QTest::keyClick(strip,Qt::Key_Space);PUTGD_TRY_VERIFY(view.historyState()["previewExpanded"].toBool());
  QVERIFY(!QApplication::activeModalWidget());
  QVERIFY(!strip->isVisible());
  auto* enlarged=view.findChild<QPushButton*>("historyEnlargedStage");
  QVERIFY(enlarged&&enlarged->isVisible());
  QTest::keyClick(enlarged,Qt::Key_Left);
  PUTGD_TRY_COMPARE(view.historyState()["previewSource"].toString(),QString("local"));
  QCOMPARE(strip->currentIndex().row(),0);
  QVERIFY(enlarged->isVisible());
  QTest::keyClick(enlarged,Qt::Key_Right);
  PUTGD_TRY_COMPARE(view.historyState()["previewSource"].toString(),QString("thumbnail"));
  QVERIFY(enlarged->isVisible());
  QTest::keyClick(enlarged,Qt::Key_Escape);
  PUTGD_TRY_VERIFY(strip->isVisible()&&strip->hasFocus());
  QCOMPARE(strip->currentIndex().row(),1);
  auto* stage=view.findChild<QPushButton*>("historyStage");QVERIFY(stage);
  QTest::keyClick(stage,Qt::Key_Return);
  PUTGD_TRY_VERIFY(view.historyState()["previewExpanded"].toBool());
  view.command({{"action","closePreview"}},[](Error e,QJsonObject){QVERIFY(!e);});
  QVERIFY(!view.historyState()["previewExpanded"].toBool());
  change("gallery");QCOMPARE(list->currentIndex().row(),1);
  change("list");QVERIFY(!strip->isVisible());QCOMPARE(list->currentIndex().row(),1);
  PUTGD_TRY_VERIFY(view.historyState()["canExpandPreview"].toBool());
  view.command({{"action","expandPreview"}},[](Error e,QJsonObject){QVERIFY(!e);});
  auto* viewer=view.findChild<QDialog*>("historyExpandedPreview");
  QVERIFY(viewer&&viewer->isVisible());
  QCOMPARE(viewer->windowFlags().testFlag(Qt::FramelessWindowHint),Ui::WindowHeader::customFrame());
  QCOMPARE(viewer->findChildren<QWidget*>("documentName").size(),1);
  QTest::keyClick(viewer,Qt::Key_Escape);
  change("filmstrip");QCOMPARE(strip->currentIndex().row(),1);
  QTest::keyClick(stage,Qt::Key_Return);
  PUTGD_TRY_VERIFY(enlarged->isVisible());
  fixture.client.failOnce["history.list"]={"history_io","Synthetic read failure",{}};
  view.command({{"action","setFilter"},{"key","mime"},{"value","image/png"}},[](Error e,QJsonObject){QVERIFY(!e);});
  QVERIFY(view.findChild<QLabel*>("historyFiltering")->isVisible());
  QVERIFY(!enlarged->isVisible()&&!strip->isVisible()&&!stage->isVisible());
  PUTGD_TRY_VERIFY(view.findChild<QPushButton*>("historyRetryLoading")->isVisible());
  QVERIFY(!strip->isVisible()&&!stage->isVisible());
  view.command({{"action","retryLoading"}},[](Error e,QJsonObject){QVERIFY(!e);});
  PUTGD_TRY_VERIFY(strip->isVisible()&&stage->isVisible());
 }

 // #3754: Filmstrip uses the same fallback icon as Grid/List for every kind without a thumbnail.
 void filmstripFallbackIconMatchesGridForEveryKind(){
  auto makeAlbum=[](const QString& firstType){
   QJsonArray items;
   if(!firstType.isEmpty())items.append(QJsonObject{{"name","first"},{"type",firstType},{"size",10}});
   return QJsonObject{{"mime",HistoryModel::pageMime},{"category","other"},{"name","Album"},{"page",QJsonObject{{"manifest",QJsonObject{{"items",items}}}}}};
  };
  struct Case { QString label; QJsonObject record; bool failed; QString expectedIcon; };
  const QList<Case> cases{
   {"image",  QJsonObject{{"category","images"},{"name","shot.png"}}, false, "images"},
   {"video",  QJsonObject{{"category","videos"},{"name","clip.mp4"}}, false, "record"},
   {"text",   QJsonObject{{"category","text"},{"name","note.txt"}},   false, "clipboard"},
   {"file",   QJsonObject{{"category","other"},{"name","doc.pdf"}},   false, "document"},
   {"link",   QJsonObject{{"category","links"},{"name","Short link"}},false, "open-external"},
   {"album-image", makeAlbum("image/png"),  false, "images"},
   {"album-video", makeAlbum("video/mp4"),  false, "record"},
   {"album-text",  makeAlbum("text/plain"), false, "clipboard"},
   {"album-other", makeAlbum("application/pdf"), false, "document"},
   {"album-empty", makeAlbum({}),           false, "document"},
   {"failed-edit", QJsonObject{{"operation",QJsonObject{{"action","edit"},{"state","failed"}}},{"name","Region & edit capture"},{"records",QJsonArray{}}}, true, "document"},
  };

  HistoryFrame delegate;
  const QSize size=HistoryFrame::cell();
  const QRect box(4,3,size.width()-8,Ui::scaled(73));
  const QRect picture=box.adjusted(4,4,-4,-4);
  const int side=Ui::scaled(28);
  const QRect iconRect(picture.center()-QPoint(side/2,side/2),QSize(side,side));
  auto renderIconOnWell=[&](const QString& iconName){
   QImage img(size,QImage::Format_ARGB32_Premultiplied);
   img.fill(Theme::current().well);
   QPainter p(&img);
   Ui::icon(iconName).paint(&p,iconRect);
   return img.copy(iconRect);
  };
  const QImage textGlyph=renderIconOnWell("text");

  for(const auto& c:cases){
   QCOMPARE(historyFallbackIcon(c.record),c.expectedIcon);
   QStandardItemModel model(1,1);
   model.setData(model.index(0,0),c.record,HistoryModel::RecordRole);
   model.setData(model.index(0,0),c.failed,HistoryModel::FailedRole);
   QImage rendered(size,QImage::Format_ARGB32_Premultiplied);
   rendered.fill(Qt::transparent);
   QPainter painter(&rendered);
   QStyleOptionViewItem opt;
   opt.rect=QRect(QPoint(0,0),size);
   delegate.paint(&painter,opt,model.index(0,0));
   painter.end();
   const QImage actualCenter=rendered.copy(iconRect);
   const QImage expectedCenter=renderIconOnWell(c.expectedIcon);
   QVERIFY2(actualCenter==expectedCenter,qPrintable(c.label+": filmstrip center icon does not match "+c.expectedIcon));
   QVERIFY2(actualCenter!=textGlyph,qPrintable(c.label+": filmstrip unexpectedly painted the text T icon"));
  }
 }

 // #3237: the wide list's choice to keep details closed is handed out to be kept, and a new window can start with it.
 // The gallery's pane, opened and closed on request, is no such choice.
 void aClosedDetailsPaneStaysClosedInTheNextWindow(){
  QTemporaryDir d;SettingsService settings(d.filePath("config.json"));QVERIFY(settings.save(configuration(d.path(),true),{}));
  ProviderRegistry registry;Source source;source.payload=textPayload();
  OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  {HistoryStore ledger(operations.databasePath());Operation op;op.id="one";op.action="region";op.created=QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
   op.restore(OperationState::Completed);op.settings=settings.snapshot();OperationItem item;item.artifact.id="item";item.artifact.name="item.txt";item.artifact.mime="text/plain";item.artifact.category="text";
   item.uploadStatus="local_only";op.items.append(item);QVERIFY(!ledger.saveOperation(op));}
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);
  HistoryWindow first(fixture.session),next(fixture.session);
  const auto open=[](HistoryWindow& window){
   window.resize(1280,800);window.show();auto* list=window.findChild<QListView*>("historyList");
   PUTGD_TRY_COMPARE(list->model()->rowCount(),1);selectRow(list,0);PUTGD_TRY_COMPARE(window.historyState()["selectedRows"].toInt(),1);
  };
  const auto drive=[](HistoryWindow& window,QJsonObject params){window.command(params,[](Error e,QJsonObject){QVERIFY(!e);});};
  const auto shown=[](HistoryWindow& window){return window.historyState()["inspectorVisible"].toBool();};
  QSignalSpy chosen(&first,&HistoryWindow::detailsChosen);
  open(first);QVERIFY(shown(first));
  drive(first,{{"action","closeDetails"}});QVERIFY(!shown(first));QCOMPARE(chosen.size(),1);QCOMPARE(chosen.at(0).at(0).toBool(),false);
  next.startWithDetails(false);open(next);QVERIFY(!shown(next));
  auto* toggle=next.findChild<QToolButton*>("historyDetailsToggle");QVERIFY(!toggle->isChecked());QCOMPARE(toggle->accessibleName(),strings::history::window::show_details());
  toggle->click();QVERIFY(shown(next));
  drive(first,{{"action","openDetails"}});QCOMPARE(chosen.size(),2);QCOMPARE(chosen.at(1).at(0).toBool(),true);
  drive(first,{{"action","setView"},{"view","gallery"}});drive(first,{{"action","openDetails"}});QVERIFY(shown(first));drive(first,{{"action","closeDetails"}});QVERIFY(!shown(first));
  QCOMPARE(chosen.size(),2);
 }
 // A journal whose recovery failed says why, not "waiting to initialize" forever (#1576).
 void failedJournalRecoveryShowsItsError(){
  QTemporaryDir d;SettingsService settings(d.filePath("config.json"));QVERIFY(settings.save(configuration(d.path(),true),{}));ProviderRegistry registry;Source source;
  QVERIFY(QDir().mkpath(d.filePath("data/history.sqlite")));  // the database cannot be opened
  OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.notReadyError().code=="history_io");
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow window(fixture.session);window.show();
  bool refreshed=false;fixture.session.refreshSnapshot([&](Error){refreshed=true;});PUTGD_TRY_VERIFY(refreshed);QVERIFY(!fixture.session.ready());QCOMPARE(fixture.session.journalError().code,QString("history_io"));
  window.refresh();auto* status=window.findChild<QLabel*>("historyStatus");
  QVERIFY(status);PUTGD_TRY_VERIFY(status->text().contains("history_io"));QVERIFY(!status->text().contains("Waiting for the resident journal"));
  QVERIFY(!window.historyState()["busy"].toBool());
  auto* filtering=window.findChild<QLabel*>("historyFiltering");QVERIFY(filtering&&!filtering->isVisible());
 }
 void recordingBannerAsksBeforeDiscarding(){
  QTemporaryDir d;
  SettingsService settings(d.filePath("config.json"));
  QVERIFY(settings.save(configuration(d.path(),true),{}));
  ProviderRegistry registry;
  Source source;
  OperationService operations(d.filePath("data"),settings,registry,source);
  auto backend=std::make_unique<FakeRecordingBackend>();
  auto* recorder=backend.get();
  operations.setRecordingBackend(std::move(backend));
  PUTGD_TRY_VERIFY(operations.ready());
  HistoryService history(operations);
  UiSessionFixture fixture(settings,operations,history);
  HistoryWindow window(fixture.session);
  window.show();
  QString id;
  operations.recordingCommand("prepare",{{"target",QJsonObject{{"kind","region"},{"rect",QJsonArray{100,100,640,360}}}},{"format","mp4"}},
   [&](Error e,QJsonObject result){QVERIFY(!e);id=result["recordingId"].toString();});
  PUTGD_TRY_VERIFY(!id.isEmpty());
  QString phase;
  auto inspect=[&]{operations.recordingCommand("inspect",{{"id",id}},[&](Error,QJsonObject result){phase=result["state"].toString();});return phase;};
  PUTGD_TRY_COMPARE(inspect(),QString("ready"));
  operations.recordingCommand("start",{{"id",id}},[](Error,QJsonObject){});
  PUTGD_TRY_COMPARE(inspect(),QString("recording"));

  auto* banner=window.findChild<QPushButton*>("cancelBannerOperation");
  QVERIFY(banner);
  window.refresh();
  PUTGD_TRY_VERIFY(banner->isVisible()&&banner->isEnabled());
  PUTGD_TRY_COMPARE(banner->text(),QString("Discard…"));
  QTest::mouseClick(banner,Qt::LeftButton);
  PUTGD_TRY_VERIFY(recorder->log.contains("askDiscard")||recorder->cancels);
  QCOMPARE(recorder->cancels,0);
  QCOMPARE(inspect(),QString("recording"));
  QCOMPARE(banner->text(),QString("Discard…"));
 }
 // #4568: recordings put.gd kept are still to be found when their notice is gone, and only then the menu offers them.
 void keptRecordingsAreInTheManageMenu(){
  QTemporaryDir d;SettingsService settings(d.filePath("config.json"));QVERIFY(settings.save(configuration(d.path(),true),{}));ProviderRegistry registry;Source source;
  OperationService operations(d.filePath("data"),settings,registry,source);operations.setRecordingBackend(std::make_unique<FakeRecordingBackend>());PUTGD_TRY_VERIFY(operations.ready());
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow window(fixture.session);window.show();
  QList<QUrl> opened;host::setTestOpener([&](const QUrl& url){opened.append(url);});const auto restore=qScopeGuard([]{host::setTestOpener({});});
  auto* manage=window.findChild<QToolButton*>("historyManagementExpanded");auto* menu=window.findChild<QMenu*>("historyManagementMenu");auto* open=window.findChild<QAction*>("historyOpenRecovered");QVERIFY(manage&&menu&&open);
  const QString folder=d.filePath("data/recovered-recordings");
  for(const bool kept:{false,true,false}){
   if(kept){QVERIFY(QDir().mkpath(folder));QFile clip(folder+"/recording-1.mkv");QVERIFY(clip.open(QIODevice::WriteOnly));}else QFile::remove(folder+"/recording-1.mkv");
   manage->setChecked(true);QVERIFY(menu->isVisible());PUTGD_TRY_COMPARE(open->isVisible(),kept);
   if(kept){open->trigger();QCOMPARE(opened,QList<QUrl>{QUrl::fromLocalFile(folder)});}
   menu->hide();PUTGD_TRY_VERIFY(!manage->isChecked());
  }
  // Whoever leaves History at once never meets the menu somewhere else.
  manage->setChecked(true);window.hide();QVERIFY(!menu->isVisible()&&!manage->isChecked());PUTGD_VERIFY_STEADY(!menu->isVisible()&&!open->isVisible(),300);
  // Something was kept while History was closed: the entry is due as soon as it shows again, before the menu opens.
  {QFile clip(folder+"/recording-2.mkv");QVERIFY(clip.open(QIODevice::WriteOnly));}
  window.show();PUTGD_TRY_VERIFY(open->isVisible());manage->setChecked(true);QVERIFY(menu->isVisible()&&open->isVisible());
 }
 // Cancel all cancels only the uploads that were running when it was confirmed.
 void cancelAllCapturesExactIdsAndRequiresConfirmation(){
  QTemporaryDir d;SettingsService settings(d.filePath("config.json"));QVERIFY(settings.save(configuration(d.path(),true),{}));ProviderRegistry registry;Source source;OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow window(fixture.session);window.show();fixture.server.setUiCommand([&](const QString& name,const QJsonObject& p,JsonReply reply){QCOMPARE(name,QString("history"));window.command(p,std::move(reply));});
  const auto start=QDateTime::currentDateTimeUtc().addSecs(-10);
  auto add=[&](const QString& id,int order,bool recording=false){
   HistoryStore ledger(operations.databasePath());
   Operation op;
   op.id=id;
   op.created=start.addSecs(order).toString(Qt::ISODateWithMs);
   op.action=recording?"record":"files";
   op.restore(recording?OperationState::Recording:OperationState::Running);
   op.phase=recording?"recording":"uploading";
   op.settings=settings.snapshot();
   QVERIFY(!ledger.saveOperation(op));
   window.refresh();
  };
  auto* more=window.findChild<QPushButton*>("historyMoreActive");
  auto* all=window.findChild<QPushButton*>("cancelAllBannerOperations");
  auto* banner=window.findChild<QPushButton*>("cancelBannerOperation");
  QVERIFY(more&&all&&banner);
  add("recording",2,true);
  PUTGD_TRY_COMPARE(window.historyState()["activeOperationCount"].toInt(),1);
  QCOMPARE(banner->text(),QString("Discard…"));
  QVERIFY(!more->isVisible()&&!all->isVisible());
  add("first-active",0);
  PUTGD_TRY_VERIFY(more->isVisible());
  QCOMPARE(more->text(),QString("1 more active"));
  QVERIFY(!all->isVisible());
  add("second-active",1);
  PUTGD_TRY_VERIFY(all->isVisible());
  QCOMPARE(more->text(),QString("2 more active"));
  QCOMPARE(all->text(),QString("Cancel all (2)…"));
  more->click();
  PUTGD_TRY_COMPARE(window.historyState()["query"].toObject()["uploadStatus"].toString(),QString("uploading"));
  PUTGD_TRY_VERIFY(!window.historyState()["busy"].toBool());
  QStringList cancellations;fixture.client.beforeDispatch=[&](const QString& method,const QJsonObject& p){if(method=="operation.cancel")cancellations.append(p["id"].toString());};auto drive=[&](const QString& action){bool done=false;Error error;fixture.client.request("ui.history",{{"action",action}},&window,[&](Error e,QJsonObject){error=e;done=true;});PUTGD_TRY_VERIFY(done);QVERIFY2(!error,qPrintable(error.message));};
  drive("cancelAll");QVERIFY(cancellations.isEmpty());drive("keepUploading");QVERIFY(cancellations.isEmpty());drive("cancelAll");add("new-active",3);PUTGD_TRY_COMPARE(window.historyState()["activeOperationCount"].toInt(),4);drive("confirmCancelAll");PUTGD_TRY_COMPARE(cancellations.size(),2);cancellations.sort();QCOMPARE(cancellations,QStringList({"first-active","second-active"}));
  PUTGD_TRY_COMPARE(window.historyState()["activeOperationCount"].toInt(),2);
  QCOMPARE(banner->text(),QString("Cancel this upload"));
  QVERIFY(!more->isVisible()&&!all->isVisible());
 }
 // #3174: a notice that credentials are locked goes when they are unlocked; a notice about anything else stays.
 void theLockedNoticeGoesOnceTheCredentialsAreUnlocked(){
  QTemporaryDir d;ProviderRegistry registry;auto provider=std::make_shared<OpaqueProvider>();registry.add("opaque",provider);
  SettingsService settings(d.filePath("config.json"),[&](auto id,auto doc){return registry.validate(id,doc);});QVERIFY(settings.save(configuration(d.path()),{}));
  Source source;OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  Operation op;op.id="capture";op.created="2020-01-01T00:00:00.000Z";op.restore(OperationState::Completed);op.settings=settings.snapshot();
  OperationItem item;item.artifact.id="image";item.artifact.name="image.png";item.artifact.mime="image/png";item.artifact.category="images";item.uploadStatus="uploaded";item.remoteStatus="present";
  item.receipt.destination={"opaque","synthetic","revision",{{"workspace","one"}},{{"mode","keychain"},{"reference","synthetic-reference"}}};item.receipt.publicationId="synthetic-publication";
  item.receipt.objectReference={{"fileId","synthetic-file"},{"linkExpiresAt","2000-01-02T00:00:00.000Z"}};item.receipt.directUrl="https://example.invalid/image.png";
  op.destination=item.receipt.destination;op.items={item};{HistoryStore ledger(operations.databasePath());QVERIFY(!ledger.saveOperation(op));}
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
  auto* list=view.findChild<QListView*>("historyList");auto* copy=view.findChild<QPushButton*>("copyHistoryLink");auto* unlock=view.findChild<QPushButton*>("historyUnlockLinkCredentials");QVERIFY(list&&copy&&unlock);
  PUTGD_TRY_COMPARE(list->model()->rowCount(),1);selectRow(list,0);PUTGD_TRY_VERIFY(copy->isVisible()&&copy->isEnabled());
  const auto notice=[&]{return view.historyState()["errorNotice"].toObject()["text"].toString();};
  const auto refuse=[&](const char* method,const QString& text){fixture.client.failOnce[method]={"credential_setup_required",text,{}};};
  refuse("history.copyLink","Synthetic: locked");copy->click();PUTGD_TRY_COMPARE(notice(),QString("Synthetic: locked"));PUTGD_TRY_VERIFY(unlock->isVisible());
  unlock->click();PUTGD_TRY_COMPARE(provider->unlocks.load(),1);PUTGD_TRY_VERIFY(!unlock->isVisible());QCOMPARE(notice(),QString());
  // An unlock that fails says so, and that notice goes as well once the next one succeeds.
  PUTGD_TRY_VERIFY(copy->isVisible()&&copy->isEnabled());refuse("history.copyLink","Synthetic: locked");copy->click();PUTGD_TRY_COMPARE(notice(),QString("Synthetic: locked"));PUTGD_TRY_VERIFY(unlock->isVisible());
  refuse("history.unlockLinkCredentials","Synthetic: still locked");unlock->click();PUTGD_TRY_COMPARE(notice(),QString("Synthetic: still locked"));PUTGD_TRY_VERIFY(unlock->isEnabled());
  unlock->click();PUTGD_TRY_COMPARE(provider->unlocks.load(),2);PUTGD_TRY_VERIFY(!unlock->isVisible());QCOMPARE(notice(),QString());
  PUTGD_TRY_VERIFY(copy->isVisible()&&copy->isEnabled());
  refuse("history.copyLink","Synthetic: locked");copy->click();PUTGD_TRY_COMPARE(notice(),QString("Synthetic: locked"));PUTGD_TRY_VERIFY(unlock->isVisible());
  fixture.client.failOnce["history.list"]={"history_io","Synthetic read failure",{}};view.refresh();PUTGD_TRY_COMPARE(notice(),QString("Synthetic read failure"));
  PUTGD_TRY_VERIFY(unlock->isVisible()&&unlock->isEnabled());unlock->click();PUTGD_TRY_COMPARE(provider->unlocks.load(),3);PUTGD_TRY_VERIFY(!unlock->isVisible());QCOMPARE(notice(),QString("Synthetic read failure"));
 }
 // #4208: a slow server can take half a minute to renew an expired link. History says so until the answer.
 void anExpiredLinkSaysThatItIsRefreshing(){
  QTemporaryDir d;ProviderRegistry registry;auto provider=std::make_shared<OpaqueProvider>();registry.add("opaque",provider);
  provider->renewLink=[](StorageReceipt receipt){receipt.objectReference["linkExpiresAt"]="2100-01-02T00:00:00.000Z";return receipt;};
  SettingsService settings(d.filePath("config.json"),[&](auto id,auto doc){return registry.validate(id,doc);});QVERIFY(settings.save(configuration(d.path()),{}));
  Source source;OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  // The newest is the first row. The last one expires while its row is on screen.
  enum {First,Second,Working,Expiring};
  const auto soon=QDateTime::currentDateTimeUtc().addMSecs(1200);
  const QStringList expiries{"2000-01-02T00:00:00.000Z","2000-01-02T00:00:00.000Z","2100-01-02T00:00:00.000Z",soon.toString(Qt::ISODateWithMs)};
  for(int row=First;row<=Expiring;++row){
   const auto id=QString::number(row);
   Operation op;op.id="capture-"+id;op.created=QString("2020-01-0%1T00:00:00.000Z").arg(9-row);op.restore(OperationState::Completed);op.settings=settings.snapshot();
   OperationItem item;item.artifact.id="image-"+id;item.artifact.name=id+".png";item.artifact.mime="image/png";item.artifact.category="images";item.uploadStatus="uploaded";item.remoteStatus="present";
   item.receipt.destination={"opaque","synthetic","revision",{{"workspace","one"}},{{"mode","keychain"},{"reference","synthetic-reference"}}};item.receipt.publicationId="synthetic-"+id;
   item.receipt.objectReference={{"fileId",id},{"linkExpiresAt",expiries[row]}};item.receipt.directUrl="https://example.invalid/"+id+".png";
   op.destination=item.receipt.destination;op.items={item};HistoryStore ledger(operations.databasePath());QVERIFY(!ledger.saveOperation(op));
  }
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
  int codes=0;fixture.server.setUiCommand([&](const QString&,const QJsonObject&,JsonReply reply){++codes;reply({},{});});
  auto* list=view.findChild<QListView*>("historyList");auto* copy=view.findChild<QPushButton*>("copyHistoryLink");auto* copies=view.findChild<QPushButton*>("historyCopyLinks");
  auto* qr=view.findChild<QPushButton*>("showHistoryQrCode");auto* status=view.findChild<QLabel*>("historyStatus");QVERIFY(list&&copy&&copies&&qr&&status);
  PUTGD_TRY_COMPARE(list->model()->rowCount(),4);
  auto& client=fixture.client;const QString one("Refreshing link…"),two("Refreshing 2 links…"),three("Refreshing 3 links…");
  client.hold=[](const QString& method,const QJsonObject&){return QStringList{"history.copyLink","history.copyLinks","history.qr"}.contains(method);};
  // The actions come back once the row's details are read.
  const auto select=[&](int row){selectRow(list,row);PUTGD_TRY_VERIFY(copy->isVisible()&&copy->isEnabled());};
  const auto press=[&](QPushButton* button){const auto waiting=client.held.size();PUTGD_TRY_VERIFY(button->isEnabled());button->click();PUTGD_TRY_COMPARE(client.held.size(),waiting+1);};
  const auto fail=[&](const char* method){client.failOnce[method]={"synthetic","Synthetic: no answer",{}};QVERIFY(client.release());};
  // One link asked for twice is still one link, and each answer ends only its own wait.
  select(First);press(copy);QCOMPARE(status->text(),one);press(copy);QCOMPARE(status->text(),one);
  select(Second);press(copy);QCOMPARE(status->text(),two);
  select(Working);fail("history.copyLink");QCOMPARE(status->text(),two);fail("history.copyLink");QCOMPARE(status->text(),one);
  // A link that still works is neither announced nor ends the message for another.
  press(qr);QCOMPARE(status->text(),one);QVERIFY(client.release(1));PUTGD_TRY_COMPARE(codes,1);PUTGD_TRY_VERIFY(qr->isEnabled());QCOMPARE(status->text(),one);
  fail("history.copyLink");QCOMPARE(status->text(),QString());
  press(copy);QCOMPARE(status->text(),QString());fail("history.copyLink");
  // The row was loaded before its link expired. Of all four, only three have to be renewed.
  PUTGD_TRY_VERIFY(QDateTime::currentDateTimeUtc()>soon);
  select(Expiring);press(copy);QCOMPARE(status->text(),one);fail("history.copyLink");QCOMPARE(status->text(),QString());
  list->selectAll();press(copies);QCOMPARE(status->text(),three);
  // Hiding the window ends a message that would go by itself after a few seconds, but not this one.
  view.hide();QCOMPARE(status->text(),three);view.show();fail("history.copyLinks");QCOMPARE(status->text(),QString());
  // The QR code opens in its own window, so nothing else replaces the message.
  select(First);press(qr);QCOMPARE(status->text(),one);QVERIFY(client.release());PUTGD_TRY_COMPARE(codes,2);PUTGD_TRY_COMPARE(status->text(),QString());
 }
 // #4302: Copy links renews the expired links it copies. History shows each renewed one, also when another
 // could not be renewed, with the same rows selected and scrolled to the same place.
 void copyingSeveralLinksShowsTheRenewedOnesInPlace(){
  QTemporaryDir d;ProviderRegistry registry;auto provider=std::make_shared<OpaqueProvider>();registry.add("opaque",provider);
  // The first and a much older file have expired links. The server renews the older one only when asked again.
  constexpr int Rows=40,Newest=0,Older=35;std::atomic_bool refuseOlder{true};
  provider->renewLink=[&](StorageReceipt receipt){if(!refuseOlder||receipt.publicationId!=QString("synthetic-%1").arg(Older))receipt.objectReference["linkExpiresAt"]="2100-01-02T00:00:00.000Z";return receipt;};
  SettingsService settings(d.filePath("config.json"),[&](auto id,auto doc){return registry.validate(id,doc);});QVERIFY(settings.save(configuration(d.path()),{}));
  Source source;OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  const QDateTime newest(QDate(2020,1,1),QTime(12,0),Qt::UTC);
  {
   HistoryStore ledger(operations.databasePath());
   for(int row=0;row<Rows;++row){
    const auto id=QString::number(row);const bool expired=row==Newest||row==Older;
    Operation op;op.id="capture-"+id;op.created=newest.addSecs(-60*row).toString(Qt::ISODateWithMs);op.restore(OperationState::Completed);op.settings=settings.snapshot();
    OperationItem item;item.artifact.id="image-"+id;item.artifact.name=id+".png";item.artifact.mime="image/png";item.artifact.category="images";item.uploadStatus="uploaded";item.remoteStatus="present";
    item.receipt.destination={"opaque","synthetic","revision",{{"workspace","one"}},{{"mode","keychain"},{"reference","synthetic-reference"}}};item.receipt.publicationId="synthetic-"+id;
    item.receipt.objectReference={{"fileId",id},{"linkExpiresAt",expired?"2000-01-02T00:00:00.000Z":"2100-01-02T00:00:00.000Z"}};item.receipt.directUrl="https://example.invalid/"+id+".png";
    op.destination=item.receipt.destination;op.items={item};QVERIFY(!ledger.saveOperation(op));
   }
  }
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
  auto* list=view.findChild<QListView*>("historyList");auto* copies=view.findChild<QPushButton*>("historyCopyLinks");QVERIFY(list&&copies);
  PUTGD_TRY_COMPARE(list->model()->rowCount(),Rows);
  // What the row menu, a drag and the next Copy links read.
  const auto works=[&](int row){const auto index=list->model()->index(row,0);const auto record=index.data(HistoryModel::RecordRole).toJsonObject();return record["linkAvailable"].toBool()&&!record["linkRefreshable"].toBool()&&index.flags().testFlag(Qt::ItemIsDragEnabled);};
  const auto selected=[&]{QList<int> rows;for(const auto& index:list->selectionModel()->selectedRows())rows.append(index.row());std::sort(rows.begin(),rows.end());return rows;};
  QVERIFY(!works(Newest)&&!works(Older)&&works(1));
  selectRow(list,Older);list->selectionModel()->select(list->model()->index(Newest,0),QItemSelectionModel::Select|QItemSelectionModel::Rows);
  PUTGD_TRY_VERIFY(copies->isEnabled());
  auto* bar=list->verticalScrollBar();bar->setValue(bar->maximum()/2);const int place=bar->value();PUTGD_COMPARE_STEADY(bar->value(),place,100);
  QVERIFY(!list->viewport()->rect().intersects(list->visualRect(list->model()->index(Newest,0))));
  copies->click();
  PUTGD_TRY_VERIFY(works(Newest));QVERIFY(!works(Older));QCOMPARE(source.copies,0);
  PUTGD_COMPARE_STEADY(bar->value(),place,100);QCOMPARE(selected(),(QList<int>{Newest,Older}));
  refuseOlder=false;copies->click();
  PUTGD_TRY_COMPARE(source.copies,1);QCOMPARE(source.copied.text,QString("https://example.invalid/%1.png\nhttps://example.invalid/%2.png").arg(Newest).arg(Older));
  PUTGD_TRY_VERIFY(works(Older));PUTGD_COMPARE_STEADY(bar->value(),place,100);QCOMPARE(selected(),(QList<int>{Newest,Older}));
 }
 // #4505: a new search shows its newest match, however far down the list was. Enter on the same search keeps the place.
 void aNewSearchStartsAtTheNewestMatch(){
  QTemporaryDir d;ProviderRegistry registry;SettingsService settings(d.filePath("config.json"));QVERIFY(settings.save(configuration(d.path(),true),{}));
  Source source;OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  constexpr int Rows=45;
  {
   HistoryStore ledger(operations.databasePath());const QDateTime newest(QDate(2020,1,1),QTime(12,0),Qt::UTC);
   for(int row=0;row<Rows;++row){
    const auto id=QString::number(row);Operation op;op.id="capture-"+id;op.action="region";op.created=newest.addSecs(-60*row).toString(Qt::ISODateWithMs);op.restore(OperationState::Completed);op.settings=settings.snapshot();
    OperationItem item;item.artifact.id="image-"+id;item.artifact.name="capture-"+id+".png";item.artifact.mime="image/png";item.artifact.category="images";item.uploadStatus="uploaded";item.receipt.directUrl="https://example.invalid/"+id+".png";
    op.items.append(item);QVERIFY(!ledger.saveOperation(op));
   }
  }
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
  auto* list=view.findChild<QListView*>("historyList");auto* search=view.findChild<QLineEdit*>("historySearch");QVERIFY(list&&search);
  auto* model=qobject_cast<HistoryModel*>(list->model());QVERIFY(model);auto* bar=list->verticalScrollBar();
  for(const auto& mode:{QString("list"),QString("gallery")})for(const bool chosen:{false,true}){
   view.chooseView(mode);list->clearSelection();search->clear();QTest::keyClick(search,Qt::Key_Return);
   PUTGD_TRY_VERIFY(!model->busy()&&model->query().search.isEmpty()&&model->rowCount()==Rows);
   // At rest first: a list that is still being laid out would lose its place by itself.
   putgd::test::settle(500);
   if(chosen)list->setCurrentIndex(model->index(20,0));
   bar->setValue(bar->maximum());const int end=bar->value();QVERIFY(end>0);PUTGD_COMPARE_STEADY(bar->value(),end,300);
   QTest::keyClicks(search,"capture");
   PUTGD_TRY_VERIFY(!model->busy()&&model->query().search=="capture"&&model->rowCount()==Rows);
   PUTGD_COMPARE_STEADY(bar->value(),0,300);
   bar->setValue(bar->maximum()/2);const int place=bar->value();QVERIFY(place>0);
   QTest::keyClick(search,Qt::Key_Return);PUTGD_TRY_VERIFY(!model->busy()&&model->rowCount()==Rows);
   PUTGD_COMPARE_STEADY(bar->value(),place,300);
  }
 }
 // #3174: the same for a deletion the credentials stopped; unlocking one destination leaves a notice about another.
 void aDeletionsLockedNoticeGoesOnlyWithItsOwnCredentials(){
  QTemporaryDir d;ProviderRegistry registry;auto provider=std::make_shared<OpaqueProvider>();registry.add("opaque",provider);
  provider->removeOverride=[](const DeleteRequest&,DurableCheckpoint,std::function<void(DeleteResult)> cb){cb({"failed",{},{"credential_setup_required","Synthetic: locked",{}}});};
  SettingsService settings(d.filePath("config.json"),[&](auto id,auto doc){return registry.validate(id,doc);});
  auto document=configuration(d.path());auto profiles=document["profiles"].toArray();const auto sample=profiles.first().toObject();
  for(const QString id:{"a","b","c"}){auto profile=sample;profile["id"]="synthetic-"+id;profile["label"]="Synthetic "+id;profile["settings"]=QJsonObject{{"workspace",id}};profile["credentials"]=QJsonObject{{"mode","keychain"},{"reference","synthetic-"+id}};profiles.append(profile);}
  document["profiles"]=profiles;QVERIFY(settings.save(document,{}));
  Source source;OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  const QJsonObject locked{{"code","credential_setup_required"},{"message","Synthetic: locked"}};QHash<QString,QJsonObject> failed;
  {HistoryStore ledger(operations.databasePath());
   for(const QString id:{"a","b","c"}){
    Operation op;op.id="capture-"+id;op.created="2020-01-01T00:00:00.000Z";op.restore(OperationState::Completed);op.settings=settings.snapshot();
    OperationItem item;item.artifact.id=id;item.artifact.name=id+".png";item.artifact.mime="image/png";item.artifact.category="images";item.uploadStatus="uploaded";item.remoteStatus="present";
    item.receipt.destination={"opaque","synthetic-"+id,"revision",{{"workspace",id}},{{"mode","keychain"},{"reference","synthetic-"+id}}};item.receipt.publicationId="publication-"+id;item.receipt.objectReference={{"fileId","file-"+id}};item.receipt.directUrl="https://example.invalid/"+id+".png";
    op.destination=item.receipt.destination;op.items={item};QVERIFY(!ledger.saveOperation(op));provider->objects["file-"+id]=item.receipt;failed[id]={{"historyId",id},{"receipt",item.receipt.toJson()},{"status","failed"},{"error",locked}};
   }
   QVERIFY(!ledger.saveDeletion({{"id","two"},{"state","completed"},{"items",QJsonArray{failed["a"],failed["b"]}}}));
   QVERIFY(!ledger.saveDeletion({{"id","one"},{"state","completed"},{"items",QJsonArray{failed["c"]}}}));}
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow view(fixture.session);view.resize(1400,800);view.show();
  auto* list=view.findChild<QListView*>("historyList");auto* model=qobject_cast<HistoryModel*>(list->model());auto* retry=view.findChild<QPushButton*>("retryHistoryDeletion");auto* unlock=view.findChild<QPushButton*>("unlockHistoryDeletionCredentials");QVERIFY(model&&retry&&unlock);
  PUTGD_TRY_COMPARE(model->rowCount(),3);
  const auto notice=[&]{return view.historyState()["errorNotice"].toObject()["text"].toString();};
  const auto pick=[&](const QString& id){for(int row=0;row<model->rowCount();++row)if(model->record(row)["id"]==id)selectRow(list,row);return waitFor([&]{return view.historyState()["deletion"].toObject()["historyId"]==id&&unlock->isVisible()&&unlock->isEnabled()&&retry->isEnabled();});};
  // The reply enables the button again; details still loading from the retry may show it once more.
  const auto unlocks=[&](int count){unlock->click();return waitFor([&]{return provider->unlocks.load()==count&&unlock->isEnabled();});};
  QVERIFY(pick("c"));retry->click();PUTGD_TRY_VERIFY(notice().contains("Synthetic: locked"));
  // Copying a link that hasn't expired needs no credentials, so it doesn't prove that they are unlocked.
  auto* copy=view.findChild<QPushButton*>("copyHistoryLink");auto* status=view.findChild<QLabel*>("historyStatus");QVERIFY(copy&&status);
  QVERIFY(pick("c"));PUTGD_TRY_VERIFY(copy->isVisible()&&copy->isEnabled());copy->click();PUTGD_TRY_VERIFY(status->text().contains("copied"));QVERIFY(notice().contains("Synthetic: locked"));
  QVERIFY(pick("a"));QVERIFY(unlocks(1));QVERIFY(notice().contains("Synthetic: locked"));
  QVERIFY(pick("c"));QVERIFY(unlocks(2));QCOMPARE(notice(),QString());
  // Two destinations are locked: unlocking one doesn't settle the notice.
  QVERIFY(pick("b"));retry->click();PUTGD_TRY_VERIFY(notice().contains("Synthetic: locked"));
  QVERIFY(pick("b"));QVERIFY(unlocks(3));QVERIFY(notice().contains("Synthetic: locked"));
 }
 // Deleting a selection names exactly the selected files and deletes only those.
 void multiSelectionOffersBatchActionsWithExactIds(){
  QTemporaryDir d;ProviderRegistry registry;auto provider=std::make_shared<OpaqueProvider>();registry.add("opaque",provider);SettingsService settings(d.filePath("config.json"),[&](auto id,auto doc){return registry.validate(id,doc);});QVERIFY(settings.save(configuration(d.path()),{}));Source source;source.payload=textPayload();OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  for(int i=0;i<3;++i){operations.invoke("clipboard",[](Error e,QJsonObject){QVERIFY(!e);});PUTGD_TRY_COMPARE(provider->uploads.load(),i+1);PUTGD_TRY_COMPARE(operations.diagnostics()["activeOperations"].toInt(),0);}
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow window(fixture.session);window.resize(1100,700);window.show();
  auto* list=window.findChild<QListView*>("historyList");auto* model=qobject_cast<HistoryModel*>(list->model());PUTGD_TRY_COMPARE(model->rowCount(),3);
  const QStringList chosenNames{model->record(0)["name"].toString(),model->record(1)["name"].toString()};const QStringList chosen{model->record(0)["id"].toString(),model->record(1)["id"].toString()};const auto kept=model->record(2)["id"].toString();
  list->selectionModel()->select(QItemSelection(model->index(0),model->index(1)),QItemSelectionModel::ClearAndSelect|QItemSelectionModel::Rows);list->selectionModel()->setCurrentIndex(model->index(1),QItemSelectionModel::NoUpdate);PUTGD_TRY_VERIFY(window.findChild<QPushButton*>("historyDeleteSelected")->isVisible());
  QString shown,details;QTimer accept;accept.setInterval(10);connect(&accept,&QTimer::timeout,this,[&]{if(auto* dialog=deletionDialog()){for(auto* label:dialog->findChildren<QLabel*>())shown+=label->text()+"\n";details=dialog->findChild<QPlainTextEdit*>("deleteConfirmationDetails")->toPlainText();dialog->findChild<QPushButton*>("confirmActionButton")->click();}});accept.start();
  window.findChild<QPushButton*>("historyDeleteSelected")->click();PUTGD_TRY_COMPARE(provider->deletes.load(),2);accept.stop();
  for(const auto& name:chosenNames){QVERIFY2(shown.contains(name),qPrintable(shown));}
  for(const auto& id:chosen){QVERIFY(details.contains(id));}
  QVERIFY(!details.contains(kept));
  auto remote=[&](const QString& id){for(int row=0;row<model->rowCount();++row)if(model->record(row)["id"]==id)return model->record(row)["remoteStatus"].toString();return QString{};};
  PUTGD_TRY_VERIFY(remote(chosen[0])=="removed"&&remote(chosen[1])=="removed");QVERIFY(remote(kept)!="removed");PUTGD_COMPARE_STEADY(provider->deletes.load(),2,50);
 }
 // Delete prepares exactly the selected files, cancelling sends no delete, and
 // a selected row that leaves the list on a reload is never acted on.
 // Retrying a failed deletion acts only on the selected row's deletion.
 // #4528: a click on a capture's notice selects it in the whole list. One past the first page is found as the error
 // log's Show in History finds it, and one that is gone leaves the list whole and says so.
 void aNoticeSelectsItsCapture(){
  QTemporaryDir d;SettingsService settings(d.filePath("config.json"));QVERIFY(settings.save(configuration(d.path(),true),{}));
  ProviderRegistry registry;Source source;OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  {
   HistoryStore ledger(operations.databasePath());const QDateTime first(QDate(2020,1,1),QTime(0,0),Qt::UTC);
   for(int i=0;i<60;++i){
    Operation op;op.id=QStringLiteral("op-%1").arg(i);op.action="region";op.created=first.addSecs(i).toString(Qt::ISODateWithMs);op.restore(OperationState::Completed);op.settings=settings.snapshot();
    OperationItem item;item.artifact.id=QStringLiteral("item-%1").arg(i);item.artifact.name=QStringLiteral("capture-%1.png").arg(i);item.artifact.mime="image/png";item.artifact.category="images";item.uploadStatus="local_only";
    op.items.append(item);QVERIFY(!ledger.saveOperation(op));
   }
  }
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow view(fixture.session);view.resize(1280,720);view.show();
  auto* list=view.findChild<QListView*>("historyList");auto* model=qobject_cast<HistoryModel*>(list->model());auto* search=view.findChild<QLineEdit*>("historySearch");
  const auto selected=[&]{QStringList ids;for(const auto& row:list->selectionModel()->selectedRows())ids<<model->record(row.row())["id"].toString();return ids;};
  PUTGD_TRY_COMPARE(model->rowCount(),50);
  search->setText("capture-7.png");QTest::keyClick(search,Qt::Key_Return);PUTGD_TRY_COMPARE(model->rowCount(),1);
  view.showNoticeItem("item-58");
  PUTGD_TRY_COMPARE(selected(),QStringList{"item-58"});QCOMPARE(model->rowCount(),50);QVERIFY(search->text().isEmpty());
  view.showNoticeItem("item-3");
  PUTGD_TRY_COMPARE(selected(),QStringList{"item-3"});QCOMPARE(model->rowCount(),1);
  auto* notice=view.findChild<QWidget*>("historyErrorNotice");QVERIFY(notice->isHidden());
  view.showNoticeItem("item-gone");
  PUTGD_TRY_VERIFY(!notice->isHidden());QCOMPARE(model->rowCount(),50);QCOMPARE(selected(),QStringList{});
 }
 void deletionRecoveryFollowsOnlyTheSelectedTarget(){
  QTemporaryDir d;ProviderRegistry registry;auto provider=std::make_shared<OpaqueProvider>();registry.add("opaque",provider);SettingsService settings(d.filePath("config.json"),[&](auto id,auto doc){return registry.validate(id,doc);});QVERIFY(settings.save(configuration(d.path()),{}));Source source;source.payload=textPayload();OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  for(int i=0;i<2;++i){operations.invoke("clipboard",[](Error e,QJsonObject){QVERIFY(!e);});PUTGD_TRY_COMPARE(provider->uploads.load(),i+1);PUTGD_TRY_COMPARE(operations.diagnostics()["activeOperations"].toInt(),0);}
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow window(fixture.session);window.resize(1400,800);window.show();auto* list=window.findChild<QListView*>("historyList");auto* model=qobject_cast<HistoryModel*>(list->model());PUTGD_TRY_COMPARE(model->rowCount(),2);const auto file=model->record(0)["records"].toArray().first().toObject();
  {HistoryStore ledger(operations.databasePath());QVERIFY(!ledger.saveDeletion({{"id","synthetic-deletion"},{"state","completed"},{"items",QJsonArray{QJsonObject{{"historyId",file["id"]},{"receipt",file["receipt"]},{"status","failed"},{"error",QJsonObject{{"code","synthetic_failure"},{"message","Synthetic removal failure"}}}}}}}));}window.refresh();PUTGD_TRY_COMPARE(model->record(0)["deleteOperationId"].toString(),QString("synthetic-deletion"));selectRow(list,0);
  auto* retry=window.findChild<QPushButton*>("retryHistoryDeletion");PUTGD_TRY_VERIFY(retry->isVisible());QCOMPARE(window.historyState()["deletion"].toObject()["historyId"],file["id"]);
  selectRow(list,1);PUTGD_TRY_VERIFY(!retry->isVisible());QVERIFY(window.historyState()["deletion"].toObject().isEmpty());selectRow(list,0);PUTGD_TRY_VERIFY(retry->isVisible());retry->click();PUTGD_TRY_COMPARE(provider->deletes.load(),1);PUTGD_TRY_VERIFY(!retry->isVisible());QCOMPARE(provider->uploads.load(),2);
 }
 // A reload keeps what an unfinished deletion offers until the deletion answers. An answer that no longer has it
 // takes all of it away, and an older answer that arrives late changes nothing.
 void deletionFollowsOnlyItsNewestAnswer(){
  QTemporaryDir d;ProviderRegistry registry;auto provider=std::make_shared<OpaqueProvider>();registry.add("opaque",provider);
  SettingsService settings(d.filePath("config.json"),[&](auto id,auto doc){return registry.validate(id,doc);});QVERIFY(settings.save(configuration(d.path()),{}));
  Source source;source.payload=textPayload();OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  operations.invoke("clipboard",[](Error e,QJsonObject){QVERIFY(!e);});PUTGD_TRY_COMPARE(provider->uploads.load(),1);PUTGD_TRY_COMPARE(operations.diagnostics()["activeOperations"].toInt(),0);
  int answers=0;HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow window(fixture.session);window.resize(1400,800);window.show();
  auto* list=window.findChild<QListView*>("historyList");auto* model=qobject_cast<HistoryModel*>(list->model());PUTGD_TRY_COMPARE(model->rowCount(),1);
  const auto file=model->record(0)["records"].toArray().first().toObject();
  const auto save=[&](const QString& state,const QString& status){HistoryStore ledger(operations.databasePath());
   QVERIFY(!ledger.saveDeletion({{"id","synthetic-deletion"},{"state",state},{"items",QJsonArray{QJsonObject{{"historyId",file["id"]},{"receipt",file["receipt"]},{"status",status},{"error",QJsonObject{{"code","synthetic_failure"},{"message","Synthetic removal failure"}}}}}}}));};
  save("completed","failed");window.refresh();PUTGD_TRY_COMPARE(model->record(0)["deleteOperationId"].toString(),QString("synthetic-deletion"));selectRow(list,0);
  auto* retry=window.findChild<QPushButton*>("retryHistoryDeletion");auto* cancel=window.findChild<QPushButton*>("cancelHistoryDeletion");auto* details=window.findChild<QPlainTextEdit*>("historyDetails");QVERIFY(retry&&cancel&&details);
  PUTGD_TRY_VERIFY(retry->isVisible());putgd::test::settle(200);
  const auto block=QStringLiteral("\"deletion\"");QVERIFY(details->toPlainText().contains(block));
  auto& client=fixture.client;client.answered=[&answers](const QString& method){if(method=="delete.inspect")++answers;};
  client.hold=[](const QString& method,const QJsonObject&){return method=="delete.inspect";};
  // Each reload asks once more; the requests wait here until they are let go.
  const auto ask=[&]{const auto before=client.held.size();emit fixture.session.operationsChanged();PUTGD_TRY_VERIFY(client.held.size()>before);putgd::test::settle(100);};
  const auto answer=[&](int index){const int before=answers;QVERIFY(client.release(index));PUTGD_TRY_VERIFY(answers>before);};
  const Error lost{"history_io","Synthetic read failure",{}};
  ask();const auto older=client.held.size();ask();QVERIFY(client.held.size()>older);
  while(client.held.size()>older+1)answer(int(older));
  answer(int(client.held.size())-1);QVERIFY(retry->isVisible());
  // Late: one that failed, or one that still saw the deletion at work.
  client.failOnce["delete.inspect"]=lost;answer(0);
  QVERIFY(retry->isVisible());QVERIFY(details->toPlainText().contains(block));
  while(!client.held.isEmpty())answer(0);
  ask();ask();answer(int(client.held.size())-1);QVERIFY(retry->isVisible());
  save("running","deleting");while(!client.held.isEmpty())answer(0);
  QVERIFY(retry->isVisible());QVERIFY(!cancel->isVisible());
  // The newest one failed: the buttons and the facts under Advanced file details go together, and it is announced.
  save("completed","failed");ask();while(client.held.size()>1)answer(0);
  QVERIFY(retry->isVisible());QSignalSpy changed(&window,&HistoryWindow::viewStateChanged);
  client.failOnce["delete.inspect"]=lost;answer(0);
  QVERIFY(!retry->isVisible());QVERIFY(!details->toPlainText().contains(block));QVERIFY(!changed.isEmpty());
  QVERIFY(window.historyState()["deletion"].toObject().isEmpty());
 }
 // While a deletion runs, History asks about it twice a second. Text marked in Advanced file details and their scroll
 // position stay as long as nothing changed, and a late answer doesn't bring an older state back.
 void aRunningDeletionLeavesTheDetailsAlone(){
  QTemporaryDir d;ProviderRegistry registry;auto provider=std::make_shared<OpaqueProvider>();registry.add("opaque",provider);
  SettingsService settings(d.filePath("config.json"),[&](auto id,auto doc){return registry.validate(id,doc);});QVERIFY(settings.save(configuration(d.path()),{}));
  Source source;source.payload=textPayload();OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  operations.invoke("clipboard",[](Error e,QJsonObject){QVERIFY(!e);});PUTGD_TRY_COMPARE(provider->uploads.load(),1);PUTGD_TRY_COMPARE(operations.diagnostics()["activeOperations"].toInt(),0);
  int answers=0;HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow window(fixture.session);window.resize(1400,800);window.show();
  auto* list=window.findChild<QListView*>("historyList");auto* model=qobject_cast<HistoryModel*>(list->model());PUTGD_TRY_COMPARE(model->rowCount(),1);
  const auto file=model->record(0)["records"].toArray().first().toObject();
  const auto save=[&](const QString& state,const QString& status){HistoryStore ledger(operations.databasePath());
   QVERIFY(!ledger.saveDeletion({{"id","synthetic-deletion"},{"state",state},{"items",QJsonArray{QJsonObject{{"historyId",file["id"]},{"receipt",file["receipt"]},{"status",status}}}}}));};
  save("running","deleting");window.refresh();PUTGD_TRY_COMPARE(model->record(0)["deleteOperationId"].toString(),QString("synthetic-deletion"));selectRow(list,0);
  auto* cancel=window.findChild<QPushButton*>("cancelHistoryDeletion");auto* details=window.findChild<QPlainTextEdit*>("historyDetails");auto* receipt=window.findChild<QToolButton*>("historyReceiptExpanded");QVERIFY(cancel&&details&&receipt);
  receipt->setChecked(true);PUTGD_TRY_VERIFY(cancel->isVisible()&&details->isVisible());
  auto& client=fixture.client;client.answered=[&answers](const QString& method){if(method=="delete.inspect")++answers;};
  PUTGD_TRY_VERIFY(answers>=2);
  auto cursor=details->textCursor();cursor.setPosition(3);cursor.setPosition(20,QTextCursor::KeepAnchor);details->setTextCursor(cursor);const auto marked=cursor.selectedText();
  auto* bar=details->verticalScrollBar();QVERIFY(bar->maximum()>0);bar->setValue(bar->maximum());const int scrolled=bar->value();
  const int before=answers;PUTGD_TRY_VERIFY(answers>=before+2);
  QCOMPARE(details->textCursor().selectedText(),marked);QCOMPARE(bar->value(),scrolled);
  // A poll that waits here while a reload asks and is answered first.
  client.hold=[](const QString& method,const QJsonObject&){return method=="delete.inspect";};
  const auto answer=[&](int index){const int before=answers;QVERIFY(client.release(index));PUTGD_TRY_VERIFY(answers>before);};
  const auto overtaken=[&]{PUTGD_TRY_COMPARE(int(client.held.size()),1);emit fixture.session.operationsChanged();PUTGD_TRY_VERIFY(client.held.size()>1);putgd::test::settle(100);};
  const auto running=QStringLiteral("\"state\": \"running\""),block=QStringLiteral("\"deletion\"");
  overtaken();save("completed","failed");answer(int(client.held.size())-1);QVERIFY(!details->toPlainText().contains(running));
  save("running","deleting");answer(0);QVERIFY(details->toPlainText().contains(block));QVERIFY(!details->toPlainText().contains(running));
  while(!client.held.isEmpty())answer(0);
  // The same when the newer answer took the deletion away.
  overtaken();client.failOnce["delete.inspect"]=Error{"history_io","Synthetic read failure",{}};answer(int(client.held.size())-1);
  QVERIFY(!details->toPlainText().contains(block));answer(0);QVERIFY(!details->toPlainText().contains(block));
 }
 // A Proton Drive target carrying S3 effects cannot be confirmed.
 void deletionConfirmationRejectsStaleProtonEffects(){
  QWidget parent;parent.resize(1060,680);parent.show();QJsonArray targets;QHash<QString,QString> names;
  names["0"]="Synthetic.png";targets.append(QJsonObject{{"historyId","0"},{"effect","Deletes exactly this object version. Older versions and other objects in the bucket remain."},{"receipt",QJsonObject{{"destination",QJsonObject{{"providerId","proton-drive"},{"settings",QJsonObject{{"folderName","put.gd"}}}}},{"objectReference",QJsonObject{{"key","stale-s3-key"},{"versionId","stale-s3-version"},{"nodeUid","synthetic-node"}}}}}});
  std::unique_ptr<QDialog> dialog(HistoryWindow::deletionConfirmation(&parent,{{"targets",targets}},names,{}));dialog->show();QCoreApplication::processEvents();QVERIFY(!dialog->findChild<QPushButton*>("confirmActionButton"));
  QSignalSpy accepted(dialog.get(),&QDialog::accepted);dialog->findChild<QPushButton*>("confirmCancel")->click();QVERIFY(!dialog->isVisible());QCOMPARE(accepted.count(),0);
 }
 // #3529: labwc keeps the keyboard on the modal question unless its details window is modal too. Elsewhere the
 // question stays usable while the details are open.
 void deletionDetailsTakeTheKeyboardOnBudgie_data(){
  QTest::addColumn<QByteArray>("desktop");QTest::addColumn<bool>("modal");
  QTest::newRow("Budgie")<<QByteArray("Budgie")<<true;
  QTest::newRow("Budgie with GNOME")<<QByteArray("Budgie:GNOME")<<true;
  QTest::newRow("GNOME")<<QByteArray("GNOME")<<false;
  QTest::newRow("KDE")<<QByteArray("KDE")<<false;
 }
 void deletionDetailsTakeTheKeyboardOnBudgie(){
  QFETCH(QByteArray,desktop);QFETCH(bool,modal);
  const bool had=qEnvironmentVariableIsSet("XDG_CURRENT_DESKTOP");const auto before=qgetenv("XDG_CURRENT_DESKTOP");
  const auto restore=qScopeGuard([&]{if(had)qputenv("XDG_CURRENT_DESKTOP",before);else qunsetenv("XDG_CURRENT_DESKTOP");});
  qputenv("XDG_CURRENT_DESKTOP",desktop);
  QWidget parent;parent.resize(1060,680);parent.show();
  const QJsonArray targets{QJsonObject{{"historyId","0"},{"receipt",QJsonObject{{"destination",QJsonObject{{"providerId","s3"},{"settings",QJsonObject{{"bucket","captures"}}}}},{"objectReference",QJsonObject{{"key","shot.png"}}}}}}};
  std::unique_ptr<QDialog> dialog(HistoryWindow::deletionConfirmation(&parent,{{"targets",targets}},{{"0","Synthetic.png"}},{}));dialog->show();
  auto* toggle=dialog->findChild<QToolButton*>("deleteConfirmationDetailsExpanded");QVERIFY(toggle);toggle->click();
  auto* details=dialog->findChild<QPlainTextEdit*>("deleteConfirmationDetails");QVERIFY(details);auto* window=qobject_cast<QDialog*>(details->window());QVERIFY(window&&window!=dialog.get());
  PUTGD_TRY_VERIFY(window->isVisible());QCOMPARE(window->windowModality(),modal?Qt::WindowModal:Qt::NonModal);
  // Closing the details gives the question back, still open and with the keyboard where it was.
  window->reject();PUTGD_TRY_COMPARE(QApplication::activeWindow(),dialog.get());PUTGD_TRY_VERIFY(toggle->hasFocus());
  QVERIFY(dialog->isVisible());QVERIFY(!toggle->isChecked());
 }
 // #2179: deleting an item that is also on a live page says the page keeps its copy. Without the line the
 // user takes the item for gone from the web while the page still shows it.
 void deletionOfAnItemOnALivePageNamesThePage(){
  QWidget parent;parent.resize(1060,680);parent.show();
  const QJsonObject receipt{{"destination",QJsonObject{{"providerId","s3"},{"profileId","archive"},{"settings",QJsonObject{{"bucket","captures"}}}}},{"objectReference",QJsonObject{{"key","step.png"}}}};
  const QJsonArray onPages{QJsonObject{{"historyId","page-1"},{"title","Reset a destination"},{"itemCount",3},{"deletable",true},{"state","uploaded"}}};
  std::unique_ptr<QDialog> dialog(HistoryWindow::deletionConfirmation(&parent,{{"targets",QJsonArray{QJsonObject{{"historyId","item-1"},{"receipt",receipt},{"onPages",onPages}}}}},{{"item-1","step.png"}},{}));
  auto* line=dialog->findChild<QLabel*>("deleteConfirmationPagesLine");QVERIFY(line);QVERIFY2(line->text().contains("Reset a destination"),qPrintable(line->text()));QVERIFY2(line->text().contains("which keeps its own copy"),qPrintable(line->text()));
  // A batch with the page itself names the one item also on another page, and says what stays visible if the page's deletion fails.
  const QJsonObject untitled{{"historyId","page-2"},{"title",""},{"itemCount",3},{"deletable",true},{"state","uploaded"}};
  const QJsonArray batch{QJsonObject{{"historyId","page-1"},{"receipt",receipt}},QJsonObject{{"historyId","item-1"},{"receipt",receipt},{"onPages",onPages}},QJsonObject{{"historyId","item-2"},{"receipt",receipt},{"onPages",QJsonArray{onPages.first(),untitled}}}};
  std::unique_ptr<QDialog> both(HistoryWindow::deletionConfirmation(&parent,{{"targets",batch}},{{"page-1","Reset a destination"},{"item-1","step.png"},{"item-2","forget-menu.png"}},{},0,{"page-1"}));
  QStringList lines;for(auto* label:both->findChildren<QLabel*>("deleteConfirmationPagesLine"))lines.append(label->text());
  QVERIFY2(lines.contains("forget-menu.png is also in an untitled album (3 items), which keeps its own copy. Delete that album to take it down."),qPrintable(lines.join('|')));
  QVERIFY2(lines.contains("If “Reset a destination” can't be deleted, the selected items stay visible on it."),qPrintable(lines.join('|')));
  // #2179 CodeRabbit: a selected page with a second copy (or a partial one) keeps it even when its deletion succeeds,
  // and the confirmation says so: selected on its own, or with an item on it.
  const auto leftover=[&](const QJsonArray& targets,const QHash<QString,QString>& titles){std::unique_ptr<QDialog> d(HistoryWindow::deletionConfirmation(&parent,{{"targets",targets}},titles,{},0,{"page-1"}));
   QStringList out;for(auto* label:d->findChildren<QLabel*>("deleteConfirmationPagesLine"))out.append(label->text());return out;};
  const auto alone=leftover({QJsonObject{{"historyId","page-1"},{"receipt",receipt},{"page",true},{"secondCopy",true}}},{{"page-1","Reset a destination"}});
  QVERIFY2(alone.contains("“Reset a destination” may have a second copy put.gd can't delete, which deleting it doesn't take down."),qPrintable(alone.join('|')));
  const auto withItem=leftover({QJsonObject{{"historyId","page-1"},{"receipt",receipt},{"page",true},{"partialCopy",true}},QJsonObject{{"historyId","item-1"},{"receipt",receipt},{"onPages",onPages}}},{{"page-1","Reset a destination"},{"item-1","step.png"}});
  QVERIFY2(withItem.contains("If “Reset a destination” can't be deleted, the selected item stays visible on it."),qPrintable(withItem.join('|')));
  QVERIFY2(withItem.contains("“Reset a destination” may have a partial copy put.gd can't delete, which deleting it doesn't take down."),qPrintable(withItem.join('|')));
  // On several pages, the item asks to delete only the pages put.gd can delete, and names what to do about the rest.
  auto unsure=untitled;unsure["state"]="unknown";unsure["deletable"]=false;unsure["destinationLabel"]="Archive";auto kept=onPages.first().toObject();kept["historyId"]="page-3";kept["title"]="Onboarding";kept["deletable"]=false;kept["destinationLabel"]="Proton Drive";
  std::unique_ptr<QDialog> several(HistoryWindow::deletionConfirmation(&parent,{{"targets",QJsonArray{QJsonObject{{"historyId","item-1"},{"receipt",receipt},{"onPages",QJsonArray{onPages.first(),unsure,kept}}}}}},{{"item-1","step.png"}},{}));
  QCOMPARE(several->findChild<QLabel*>("deleteConfirmationPagesLine")->text(),QString("It's also in albums (“Reset a destination”, an untitled album (3 items) and “Onboarding”), which keep their own copies. Delete “Reset a destination” to remove it from that album. put.gd can't delete “Onboarding” from Proton Drive. The upload status of the untitled album (3 items) is unknown. Check Archive."));
 }
 // A link whose object was removed is never offered for copying.
 // An uploaded file whose link was not confirmed is finished by one click: the link-only
 // retry for exactly its operation, which makes the link once and uploads nothing (#1496).
 // Finish share link is offered only when the retry would do nothing but links; the
 // operation's own items count, so a file hidden by a filter or page still blocks it.
 void finishShareLinkNeedsEveryUploadDone(){
  const QJsonObject file{{"id","file-a"},{"operationId","op"},{"uploadStatus","uploaded"},{"shareStatus","unknown"},{"shareIntent","create"},{"linkFinishable",true},{"receipt",QJsonObject{}}};
  auto row=[](QJsonObject first,const QJsonArray& files,const QJsonObject& operation={}){first["records"]=files;if(!operation.isEmpty())first["operation"]=operation;return first;};
  QCOMPARE(HistoryModel::finishShareLabel(row(file,{file})),QString("Finish share link"));
  auto second=file;second["id"]="file-b";QCOMPARE(HistoryModel::finishShareLabel(row(file,{file,second})),QString("Finish share links"));
  const QJsonObject hidden{{"uploadStatus","failed"},{"shareStatus","not_requested"}};QVERIFY(!HistoryModel::finishShareLink(row(file,{file},{{"state","completed"},{"items",QJsonArray{file,hidden}}})));
  QVERIFY(!HistoryModel::finishShareLink(row(file,{file},{{"state","running"},{"items",QJsonArray{file}}})));
  auto changed=file;changed["shareStatus"]="changed";changed["linkFinishable"]=false;QVERIFY(!HistoryModel::finishShareLink(row(changed,{changed})));
  QCOMPARE(HistoryModel::statusText(row(changed,{changed})),QString("Share link changed"));
  auto noIntent=file;noIntent["shareIntent"]="";noIntent["linkFinishable"]=false;QCOMPARE(HistoryModel::statusText(row(noIntent,{noIntent})),QString("Share link status unknown"));
 }
 // #2436: an uploaded page whose link wasn't given out says so, also when a sibling's link was copied.
 void withheldPageLinkIsSaidEvenWhenASiblingCopied(){
  const QJsonObject file{{"id","file-a"},{"operationId","op"},{"uploadStatus","uploaded"},{"shareStatus","shared"},{"error",QJsonObject{{"code","page_link_insecure"},{"message","The destination answered with a plain http link."}}},{"receipt",QJsonObject{}}};
  auto row=file;row["records"]=QJsonArray{file};row["operation"]=QJsonObject{{"state","completed"},{"copyStatus","copied"},{"items",QJsonArray{file}}};
  QCOMPARE(HistoryModel::statusText(row),QString("Uploaded · Link not given out (plain http)"));
 }
 // #2449: the details pane's Link row says a withheld link wasn't given out, not that none was requested.
 // The inspector's Upload, Local copy, Link and Remote file rows leave out what the outcome line already says. That
 // is read from the facts' keys: across every state below the rows are the ones the old word search showed, and
 // rewording every fact changes none of them.
 // The tray counts an unknown-outcome upload as failed and opens Failed uploads:
 // that page lists it and its heading count includes it (#1539).
 void failedUploadsListAndCountUnknownOutcomes() {
  QTemporaryDir d;SettingsService settings(d.filePath("config.json"));QVERIFY(settings.save(configuration(d.path(),true),{}));ProviderRegistry registry;Source source;OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  {HistoryStore ledger(operations.databasePath());for(const auto& status:QStringList{"uploaded","failed","unknown"}){Operation op;op.id="operation-"+status;op.created="2026-11-14T00:00:00.000Z";op.restore(status=="unknown"?OperationState::Interrupted:OperationState::Completed);op.settings=settings.snapshot();OperationItem item;item.artifact.id="item-"+status;item.artifact.name=status+".png";item.artifact.mime="image/png";item.artifact.category="images";item.uploadStatus=status;op.items.append(item);QVERIFY(!ledger.saveOperation(op));}}
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow window(fixture.session);window.show();
  auto* categories=window.findChild<QToolButton*>("historyCategoryMenu");QVERIFY(categories&&categories->menu());
  auto* failed=categories->menu()->actions().last();QCOMPARE(failed->data().toString(),QString("failed"));
  failed->trigger();QVERIFY(failed->isChecked());
  auto* list=window.findChild<QListView*>("historyList");PUTGD_TRY_COMPARE(list->model()->rowCount(),2);
  for(int row=0;row<2;++row){const auto record=qobject_cast<HistoryModel*>(list->model())->record(row);QVERIFY(HistoryModel::failed(record));QVERIFY(HistoryModel::retryUpload(record));QVERIFY(HistoryModel::statusText(record).startsWith("Upload failed"));}
  PUTGD_TRY_COMPARE(window.findChild<QLabel*>("historyCount")->text(),strings::history::window::items(2));
  categories->menu()->actions().first()->trigger();
  PUTGD_TRY_COMPARE(list->model()->rowCount(),3);QVERIFY(!failed->isChecked());
 }
 // A refused request that stored no file is a row of All items, so All items counts it (#2430, k72 recheck).
 // #2287: four images from one file-manager upload are four History rows, each with its own file. Retry upload
 // re-runs the whole upload, so a file's row says how many uploads it starts and names the others.
 // #2287: a file of a batch shows what happened to it, not to its batch: one waiting while another uploads, one done
 // while the rest run, and an uploaded one of a partly failed batch is uploaded, not failed.
 // A file name with no break opportunity wraps inside the details pane rather than
 // widening it past the window, where its close button and Copy link were cut off.
 // Responsive layout: the details pane takes a share of a wide window. Made narrower again, the pane
 // goes back to its width at the window's right edge and the list gets the rest (m74, 2026-12-02: the
 // splitter kept the wide slot, leaving an empty strip beside the pane and eliding the list).
 // #2182: a History row drags out as its saved local file, or as its live link when it
 // has no local copy; a row with neither starts no drag. A wrong kind or format order
 // fails silently in the drop target (a link where a file was wanted, nothing attached).
 // #2179: a page row drags its link only, an encrypted page's key included, never a file, even when its
 // record names a file on disk: a dropped page file would hand over the bundle instead of the shared page.
 // The page goes through the store as an encrypted page operation, so the keyed link is the one History builds.
 // #2179: a page whose upload was cancelled offers Edit page, never Edit as new page, which is for a page that was
 // shared. Without it the cancelled page offers no way back, and its items must be found and added again by hand.
 // Council 2026-12-02: an untitled album is named by its item count. Albums shared before the rename say "Page · N
 // items": both prefixes are untitled, so an old row never reads as a title the user typed, and shows as an album.
 // History loads the open details again whenever the resident reports a change. The link field lost the keyboard and
 // the marked text then, so Ctrl+C copied nothing (Budgie, 2026-12-23). Nothing may take the keyboard even for a
 // moment: that scrolls the details back to the field and makes a screen reader read both controls again.
 void reloadKeepsKeyboardAndMarkedLink(){
  QTemporaryDir d;SettingsService settings(d.filePath("config.json"));
  QVERIFY(settings.save(configuration(d.path(),true),{}));
  ProviderRegistry registry;Source source;
  OperationService operations(d.filePath("data"),settings,registry,source);
  PUTGD_TRY_VERIFY(operations.ready());
  Operation op;op.id="capture";op.created="2020-01-01T00:00:00.000Z";
  op.restore(OperationState::Completed);op.settings=settings.snapshot();
  OperationItem item;auto& file=item.artifact;
  file.id="image";file.name="image.png";file.mime="image/png";file.category="images";
  file.previewPath=d.filePath(file.name);
  QImage image(320,180,QImage::Format_RGB32);image.fill(Qt::blue);QVERIFY(image.save(file.previewPath));
  item.uploadStatus="uploaded";item.receipt.directUrl="https://example.invalid/image.png";
  op.items.append(item);
  {HistoryStore ledger(operations.databasePath());QVERIFY(!ledger.saveOperation(op));}
  int answers=0;QStringList moves;
  // Controls hidden or disabled on the way, even if they come back in the same turn.
  struct Interruptions final:QObject{
   QWidget* pane=nullptr;QStringList seen;
   bool eventFilter(QObject* object,QEvent* event)override{
    auto* widget=qobject_cast<QWidget*>(object);if(!pane||!widget||!pane->isAncestorOf(widget))return false;
    if(event->type()==QEvent::Hide||(event->type()==QEvent::EnabledChange&&!widget->isEnabled()))seen.append(widget->objectName());
    return false;}
  } interruptions;
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);
  HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
  auto* list=view.findChild<QListView*>("historyList");
  auto* link=view.findChild<QLineEdit*>("historyLink");
  auto* open=view.findChild<QPushButton*>("openHistoryLink");QVERIFY(open);
  view.activateWindow();
  PUTGD_TRY_COMPARE(list->model()->rowCount(),1);
  selectRow(list,0);
  PUTGD_TRY_COMPARE(link->text(),item.receipt.directUrl);
  fixture.client.answered=[&answers](const QString& method){if(method=="history.detail")++answers;};
  connect(qApp,&QApplication::focusChanged,&view,[&moves](QWidget*,QWidget* now){moves.append(now?now->objectName():QStringLiteral("nothing"));});
  // Returns once the reply has been handled, not only asked for.
  const auto reload=[&]{moves.clear();interruptions.seen.clear();const int before=answers;emit fixture.session.operationsChanged();PUTGD_TRY_VERIFY(answers>before);};
  // Advanced file details shows the file as History has it: no deletion where there never was one, loaded once or again.
  auto* details=view.findChild<QPlainTextEdit*>("historyDetails");QVERIFY(details);
  for(int loaded=0;loaded<3;++loaded){
   const auto shown=QJsonDocument::fromJson(details->toPlainText().toUtf8()).object();
   QVERIFY(!shown.isEmpty());QVERIFY(!shown.contains("deletion"));reload();
  }
  const auto url=item.receipt.directUrl;
  QScrollArea* area=nullptr;for(auto* w=link->parentWidget();w&&!area;w=w->parentWidget())area=qobject_cast<QScrollArea*>(w);
  QVERIFY(area);auto* bar=area->verticalScrollBar();interruptions.pane=area->widget();qApp->installEventFilter(&interruptions);
  link->setFocus(Qt::MouseFocusReason);link->selectAll();
  reload();
  PUTGD_COMPARE_STEADY(view.focusWidget(),static_cast<QWidget*>(link),100);
  QCOMPARE(moves,QStringList{});QCOMPARE(interruptions.seen,QStringList{});QCOMPARE(link->selectedText(),url);
  link->setSelection(3,7);reload();
  PUTGD_COMPARE_STEADY(link->selectedText(),url.mid(3,7),100);
  QCOMPARE(link->cursorPosition(),10);
  // Marked from right to left, the cursor stays at the left end.
  link->setSelection(10,-7);reload();
  PUTGD_COMPARE_STEADY(link->selectedText(),url.mid(3,7),100);
  QCOMPARE(link->cursorPosition(),3);
  link->deselect();link->setCursorPosition(5);reload();
  PUTGD_COMPARE_STEADY(link->cursorPosition(),5,100);
  QVERIFY(!link->hasSelectedText());QCOMPARE(moves,QStringList{});
  open->setFocus(Qt::TabFocusReason);reload();
  PUTGD_COMPARE_STEADY(view.focusWidget(),static_cast<QWidget*>(open),100);
  QCOMPARE(moves,QStringList{});
  // A person who scrolled away from the focused field stays where they are.
  view.resize(1280,420);link->setFocus(Qt::TabFocusReason);
  PUTGD_TRY_VERIFY(bar->maximum()>0);putgd::test::settle(200);
  bar->triggerAction(QAbstractSlider::SliderToMaximum);const int scrolled=bar->value();QVERIFY(scrolled>0);
  reload();
  PUTGD_COMPARE_STEADY(bar->value(),scrolled,100);
  QCOMPARE(view.focusWidget(),static_cast<QWidget*>(link));QCOMPARE(moves,QStringList{});
  // A fact in the details keeps the text marked in it.
  auto* summary=view.findChild<QWidget*>("historySummary");QVERIFY(summary);
  QPointer<QLabel> fact;for(auto* label:summary->findChildren<QLabel*>())if(label->textInteractionFlags().testFlag(Qt::TextSelectableByKeyboard)){fact=label;break;}
  QVERIFY(fact);fact->setFocus(Qt::MouseFocusReason);fact->setSelection(0,2);const auto marked=fact->selectedText();QVERIFY(!marked.isEmpty());
  reload();
  QVERIFY(fact);PUTGD_COMPARE_STEADY(fact->selectedText(),marked,100);
  QCOMPARE(view.focusWidget(),static_cast<QWidget*>(fact.data()));QCOMPARE(moves,QStringList{});
  // The keyboard stays in the list where it was there.
  list->setFocus(Qt::OtherFocusReason);reload();
  PUTGD_COMPARE_STEADY(view.focusWidget(),static_cast<QWidget*>(list),100);
 }
 // #2691: copying a link reloads the selected file. A paint before the reply
 // must still have the link and actions, even if the preview is already cached.
 void copyLinkKeepsDetailsWhileRefreshing(){
  QTemporaryDir d;SettingsService settings(d.filePath("config.json"));
  QVERIFY(settings.save(configuration(d.path(),true),{}));
  ProviderRegistry registry;Source source;
  OperationService operations(d.filePath("data"),settings,registry,source);
  PUTGD_TRY_VERIFY(operations.ready());
  Operation op;op.id="capture";op.created="2020-01-01T00:00:00.000Z";
  op.restore(OperationState::Completed);op.settings=settings.snapshot();
  OperationItem item;auto& file=item.artifact;
  file.id="image";file.name="image.png";file.mime="image/png";file.category="images";
  file.previewPath=d.filePath(file.name);
  QImage image(320,180,QImage::Format_RGB32);image.fill(Qt::blue);QVERIFY(image.save(file.previewPath));
  item.uploadStatus="uploaded";item.receipt.directUrl="https://example.invalid/image.png";
  op.items.append(item);
  {HistoryStore ledger(operations.databasePath());QVERIFY(!ledger.saveOperation(op));}
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);
  HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
  auto* list=view.findChild<QListView*>("historyList");
  auto* copy=view.findChild<QPushButton*>("copyHistoryLink");
  auto* link=view.findChild<QLineEdit*>("historyLink");
  auto* preview=view.findChild<QLabel*>("historyPreview");
  PUTGD_TRY_COMPARE(list->model()->rowCount(),1);
  selectRow(list,0);
  PUTGD_TRY_VERIFY(copy->isVisible()&&copy->isEnabled()&&!preview->pixmap().isNull());
  QCOMPARE(link->text(),item.receipt.directUrl);
  fixture.client.hold=[](const QString& method,const QJsonObject&){return method=="history.detail";};
  QTest::mouseClick(copy,Qt::LeftButton);
  PUTGD_TRY_COMPARE(source.copies,1);
  PUTGD_TRY_VERIFY(!fixture.client.held.isEmpty());
  QVERIFY(copy->isVisible()&&link->isVisible());
  QCOMPARE(link->text(),item.receipt.directUrl);
  QVERIFY(!preview->pixmap().isNull());
  op.items.first().receipt.directUrl="https://example.invalid/updated.png";
  {HistoryStore ledger(operations.databasePath());QVERIFY(!ledger.saveOperation(op));}
  fixture.client.hold={};
  while(!fixture.client.held.isEmpty())QVERIFY(fixture.client.release());
  PUTGD_TRY_COMPARE(link->text(),op.items.first().receipt.directUrl);
  QCOMPARE(list->currentIndex().row(),0);
  QVERIFY(copy->isVisible()&&copy->isEnabled()&&!preview->pixmap().isNull());
 }
 void offlineSearchUsesOriginalReceiptsAndRemovedLinksAreDisabled() {
  QTemporaryDir d;SettingsService settings(d.filePath("config.json"));QVERIFY(settings.save(configuration(d.path(),true),{}));ProviderRegistry registry;Source source;OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  {HistoryStore ledger(operations.databasePath());Operation op;op.id="synthetic-operation";op.created="2020-01-01T00:00:00.000Z";op.restore(OperationState::Completed);op.settings=settings.snapshot();OperationItem item;item.artifact.id="old-item";item.artifact.name="old-image.png";item.artifact.mime="image/png";item.artifact.category="images";item.uploadStatus="uploaded";item.remoteStatus="removed";item.receipt.directUrl="https://example.invalid/original.png";op.items.append(item);QVERIFY(!ledger.saveOperation(op));}
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryModel model(fixture.session);UiHistoryQuery query;query.search="old-image";model.setQuery(query);PUTGD_TRY_COMPARE(model.rowCount(),1);QVERIFY(!model.linkAvailable(0));
  HistoryWindow window(fixture.session);window.show();auto* list=window.findChild<QListView*>("historyList");PUTGD_TRY_COMPARE(list->model()->rowCount(),1);selectRow(list,0);PUTGD_TRY_VERIFY(!window.findChild<QPushButton*>("copyHistoryLink")->isEnabled());QCOMPARE(source.copies,0);
 }

 // #3259: opening History fresh while history.list is waiting on a slow disk shows "Loading history…"
 // instead of a blank empty box, and transitions cleanly to rows once the reply arrives.
 void freshHistoryShowsLoadingIndicatorWhileInitialListWaits() {
  QTemporaryDir d;SettingsService settings(d.filePath("config.json"));QVERIFY(settings.save(configuration(d.path(),true),{}));
  ProviderRegistry registry;Source source;OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  {HistoryStore ledger(operations.databasePath());Operation op;op.id="slow-open";op.created="2026-12-23T00:00:00.000Z";op.restore(OperationState::Completed);op.settings=settings.snapshot();
   OperationItem item;item.artifact.id="slow-item";item.artifact.name="slow.txt";item.artifact.mime="text/plain";item.artifact.category="text";item.uploadStatus="local_only";op.items.append(item);QVERIFY(!ledger.saveOperation(op));}
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);
  fixture.client.hold=[](const QString& method,const QJsonObject&){return method=="history.list";};
  HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
  PUTGD_TRY_VERIFY(!fixture.client.held.isEmpty());
  auto* label=view.findChild<QLabel*>("historyFiltering");
  QVERIFY(label&&label->isVisible());
  QCOMPARE(label->text(),strings::history::window::loading_history());
  QVERIFY(view.historyState()["busy"].toBool());
  QVERIFY(view.historyState()["page"].toObject()["loading"].toBool());
  fixture.client.hold={};
  while(!fixture.client.held.isEmpty())QVERIFY(fixture.client.release());
  auto* list=view.findChild<QListView*>("historyList");
  PUTGD_TRY_COMPARE(list->model()->rowCount(),1);
  QVERIFY(!view.historyState()["busy"].toBool());
  QVERIFY(!label->isVisible());
  // Retrying a failed filtered load shows "Filtering history…" rather than "Loading history…".
  fixture.client.failOnce["history.list"]={"history_io","Synthetic read failure",{}};
  view.command({{"action","setFilter"},{"key","mime"},{"value","text/plain"}},[](Error e,QJsonObject){QVERIFY(!e);});
  PUTGD_TRY_VERIFY(view.findChild<QPushButton*>("historyRetryLoading")->isVisible());
  fixture.client.hold=[](const QString& method,const QJsonObject&){return method=="history.list";};
  view.command({{"action","retryLoading"}},[](Error e,QJsonObject){QVERIFY(!e);});
  PUTGD_TRY_VERIFY(!fixture.client.held.isEmpty());
  QVERIFY(label->isVisible());
  QCOMPARE(label->text(),strings::history::window::filtering_history());
  fixture.client.hold={};
  while(!fixture.client.held.isEmpty())QVERIFY(fixture.client.release());
  PUTGD_TRY_COMPARE(list->model()->rowCount(),1);
  QVERIFY(!view.historyState()["busy"].toBool());
 }

 // #3772: the "Saved ..." banner after Save a copy lives in the footer layout slot so it never
 // overlaps Delete from destination in the details pane, auto-dismisses when idle, pauses on
 // hover/focus, and dismisses when leaving History.
 void savedCopyBannerNeverCoversDeleteAndAutoDismisses() {
  QTemporaryDir d;SettingsService settings(d.filePath("config.json"));QVERIFY(settings.save(configuration(d.path(),true),{}));
  ProviderRegistry registry;registry.add("opaque",std::make_shared<OpaqueProvider>());
  Source source;OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  const auto localFile=d.filePath("source-shot.png");
  QImage img(32,32,QImage::Format_ARGB32);img.fill(Qt::darkCyan);QVERIFY(img.save(localFile,"PNG"));
  {HistoryStore ledger(operations.databasePath());Operation op;op.id="save-copy-op";op.created="2026-12-23T00:00:00.000Z";op.restore(OperationState::Completed);op.settings=settings.snapshot();
   OperationItem item;item.artifact.id="save-copy-item";item.artifact.name="shot.png";item.artifact.mime="image/png";item.artifact.category="images";item.artifact.bytes=QFileInfo(localFile).size();
   item.uploadStatus="uploaded";item.local.status="saved";item.local.path=localFile;item.remoteStatus="present";
   item.receipt.destination={"opaque","synthetic","revision",{{"workspace","one"}},{{"mode","session"},{"reference",QJsonValue::Null}}};
   item.receipt.publicationId="pub-1";item.receipt.directUrl="https://example.invalid/shot.png";item.receipt.objectReference={{"fileId","shot.png"}};
   op.destination=item.receipt.destination;op.items.append(item);QVERIFY(!ledger.saveOperation(op));}
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);
  const auto previousDialog=qgetenv("PUTGD_FILE_DIALOG");qputenv("PUTGD_FILE_DIALOG","fallback");
  const auto restoreDialog=qScopeGuard([previousDialog]{if(previousDialog.isNull())qunsetenv("PUTGD_FILE_DIALOG");else qputenv("PUTGD_FILE_DIALOG",previousDialog);});

  HistoryWindow view(fixture.session);view.resize(1280,720);view.show();
  auto* list=view.findChild<QListView*>("historyList");
  PUTGD_TRY_COMPARE(list->model()->rowCount(),1);
  selectRow(list,0);
  auto* deleteBtn=view.findChild<QPushButton*>("deleteHistoryRemote");
  PUTGD_TRY_VERIFY(deleteBtn&&deleteBtn->isVisible());

  auto* timer=view.findChild<QTimer*>("historySavedCopyTimer");QVERIFY(timer);
  const int defaultMs=timer->interval();QVERIFY(defaultMs>=5000);
  timer->setInterval(120);

  // Trigger Save a copy… via the fallback file dialog.
  view.saveAsDialogCommand("open",{},[](Error,QJsonObject){});
  QFileDialog* chooser=nullptr;
  PUTGD_TRY_VERIFY((chooser=view.saveAsDialog().fallbackDialog())&&chooser->isVisible());
  chooser->selectFile(d.filePath("copied-shot.png"));
  QMetaObject::invokeMethod(chooser,"accept");

  auto* banner=view.findChild<QWidget*>("historySavedCopy");QVERIFY(banner);
  PUTGD_TRY_VERIFY(banner->isVisible());
  QVERIFY(view.historyState()["savedCopyVisible"].toBool());

  // Banner must never overlap Delete from destination… in window coordinates!
  const QRect bannerRect(banner->mapTo(&view,QPoint(0,0)),banner->size());
  const QRect deleteRect(deleteBtn->mapTo(&view,QPoint(0,0)),deleteBtn->size());
  QVERIFY2(!bannerRect.intersects(deleteRect),qPrintable(QString("banner %1,%2 %3x%4 overlapped delete %5,%6 %7x%8").arg(bannerRect.x()).arg(bannerRect.y()).arg(bannerRect.width()).arg(bannerRect.height()).arg(deleteRect.x()).arg(deleteRect.y()).arg(deleteRect.width()).arg(deleteRect.height())));

  // Focusing a button inside the banner pauses auto-dismiss.
  auto* showBtn=view.findChild<QPushButton*>("showHistorySavedCopy");QVERIFY(showBtn);
  QFocusEvent focusIn(QEvent::FocusIn);QCoreApplication::sendEvent(showBtn,&focusIn);
  QVERIFY(!timer->isActive());

  // Leaving focus restarts the timer and auto-dismisses the banner.
  QFocusEvent focusOut(QEvent::FocusOut);QCoreApplication::sendEvent(showBtn,&focusOut);
  PUTGD_TRY_VERIFY(!banner->isVisible());
  QVERIFY(!view.historyState()["savedCopyVisible"].toBool());

  // Saving again and hiding History (switching tabs) dismisses the banner immediately.
  timer->setInterval(defaultMs);
  view.saveAsDialogCommand("open",{},[](Error,QJsonObject){});
  PUTGD_TRY_VERIFY((chooser=view.saveAsDialog().fallbackDialog())&&chooser->isVisible());
  chooser->selectFile(d.filePath("copied-shot-2.png"));
  QMetaObject::invokeMethod(chooser,"accept");
  PUTGD_TRY_VERIFY(banner->isVisible());
  view.hide();
  QVERIFY(!view.historyState()["savedCopyVisible"].toBool());
 }

 // #3771: searching History for a failed capture (which stored no file) keeps the header count,
 // total, day section headings, and ui.history state in agreement across List, Grid and Filmstrip views.
 void searchCountsIncludeFailedCapturesAcrossViews() {
  QTemporaryDir d;SettingsService settings(d.filePath("config.json"));QVERIFY(settings.save(configuration(d.path(),true),{}));
  ProviderRegistry registry;Source source;OperationService operations(d.filePath("data"),settings,registry,source);
  PUTGD_TRY_VERIFY(operations.ready());
  const auto today=QDate::currentDate();
  const auto stamp=[](const QDate& day,const QTime& time){return QDateTime(day,time).toUTC().toString(Qt::ISODateWithMs);};
  {
   HistoryStore ledger(operations.databasePath());
   auto addUpload=[&](const QString& id,const QString& name,const QString& when){
    Operation op;op.id=id;op.action="region";op.created=when;op.restore(OperationState::Completed);op.settings=settings.snapshot();
    OperationItem item;item.artifact.id=id+"-item";item.artifact.name=name;item.artifact.mime="image/png";item.artifact.category="images";item.artifact.bytes=128;
    item.uploadStatus="uploaded";item.receipt.directUrl="https://example.invalid/"+name;
    op.items.append(item);QVERIFY(!ledger.saveOperation(op));
   };
   addUpload("ok-today","alpha.png",stamp(today,QTime(11,0)));
   addUpload("ok-yesterday","beta.png",stamp(today.addDays(-1),QTime(15,0)));
   Operation failed;failed.id="failed-region";failed.action="region";failed.created=stamp(today,QTime(12,0));
   failed.restore(OperationState::Failed);failed.error={"capture_failed","Log out and back in to enable region capture.",{}};failed.settings=settings.snapshot();
   QVERIFY(!ledger.saveOperation(failed));
   Operation cancelled;cancelled.id="cancelled-window";cancelled.action="window";cancelled.created=stamp(today,QTime(11,30));
   cancelled.restore(OperationState::Cancelled);cancelled.cancelled=true;cancelled.settings=settings.snapshot();
   QVERIFY(!ledger.saveOperation(cancelled));
  }
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);
  HistoryWindow view(fixture.session);view.resize(1280,720);view.show();
  auto* list=view.findChild<QListView*>("historyList");
  auto* count=view.findChild<QLabel*>("historyCount");
  auto* search=view.findChild<QLineEdit*>("historySearch");
  auto* model=qobject_cast<HistoryModel*>(list->model());QVERIFY(model);
  auto inspect=[&]() -> QJsonObject {
   bool done=false;Error err;QJsonObject state;
   view.command({{"action","inspect"}},[&](Error e,QJsonObject s){err=e;state=s;done=true;});
   return done&&!err?state:QJsonObject{};
  };
  auto applySearch=[&](const QString& text){
   search->setText(text);QTest::keyClick(search,Qt::Key_Return);
   PUTGD_TRY_VERIFY(!model->busy()&&model->query().search==text);
  };

  // Unfiltered: 2 stored captures + 1 failed Region capture = 3 items across List, Grid and Filmstrip.
  PUTGD_TRY_COMPARE(model->rowCount(),3);
  PUTGD_TRY_COMPARE(count->text(),strings::history::window::items(3));
  PUTGD_TRY_COMPARE(model->index(0).data(HistoryModel::DayCountRole).toString(),strings::history::model::items(2));
  PUTGD_TRY_COMPARE(inspect()["categoryTotals"].toObject()["all"].toInt(),3);
  for(const QString& mode:{QString("list"),QString("gallery"),QString("filmstrip")}){
   view.chooseView(mode);
   const auto state=inspect();
   QCOMPARE(state["view"].toString(),mode);
   QCOMPARE(state["rows"].toInt(),3);
   QCOMPARE(state["total"].toInt(),3);
   QCOMPARE(state["countLabel"].toString(),strings::history::window::items(3));
   QCOMPARE(state["categoryTotals"].toObject()["all"].toInt(),3);
   QCOMPARE(state["categoryTotals"].toObject()["images"].toInt(),2);
   QCOMPARE(state["page"].toObject()["total"].toInt(),3);
   QCOMPARE(state["page"].toObject()["firstItem"].toInt(),1);
   QCOMPARE(state["page"].toObject()["lastItem"].toInt(),3);
   QCOMPARE(model->index(0).data(HistoryModel::DayCountRole).toString(),strings::history::model::items(2));
   QCOMPARE(model->index(2).data(HistoryModel::DayCountRole).toString(),strings::history::model::items(1));
   const auto days=state["days"].toArray();QCOMPARE(days.size(),2);
   QCOMPARE(days[0].toObject()["files"].toInt(),2);
   QCOMPARE(days[1].toObject()["files"].toInt(),1);
  }

  // Search matching only the failed Region capture: "1 of 3 items" and "Today · 1 item" in all views.
  const auto oneOfThree=strings::history::window::count_of_total(QLocale().toString(1),strings::history::window::items(3));
  applySearch("region capture");
  PUTGD_TRY_COMPARE(model->rowCount(),1);
  PUTGD_TRY_COMPARE(count->text(),oneOfThree);
  PUTGD_TRY_COMPARE(model->index(0).data(HistoryModel::DayCountRole).toString(),strings::history::model::items(1));
  for(const QString& mode:{QString("list"),QString("gallery"),QString("filmstrip")}){
   view.chooseView(mode);
   const auto state=inspect();
   QCOMPARE(state["view"].toString(),mode);
   QCOMPARE(state["rows"].toInt(),1);
   QCOMPARE(state["total"].toInt(),1);
   QCOMPARE(state["countLabel"].toString(),oneOfThree);
   QCOMPARE(state["categoryTotals"].toObject()["all"].toInt(),3);
   QCOMPARE(state["page"].toObject()["pageCount"].toInt(),1);
   QCOMPARE(state["page"].toObject()["firstItem"].toInt(),1);
   QCOMPARE(state["page"].toObject()["lastItem"].toInt(),1);
   QCOMPARE(state["page"].toObject()["total"].toInt(),1);
   QCOMPARE(model->index(0).data(HistoryModel::DayCountRole).toString(),strings::history::model::items(1));
   const auto days=state["days"].toArray();QCOMPARE(days.size(),1);
   QCOMPARE(days[0].toObject()["files"].toInt(),1);
  }

  // Search matching only a stored capture still keeps the failed capture in the total ("1 of 3 items").
  applySearch("alpha");
  PUTGD_TRY_COMPARE(model->rowCount(),1);
  PUTGD_TRY_COMPARE(count->text(),oneOfThree);
  PUTGD_TRY_COMPARE(model->index(0).data(HistoryModel::DayCountRole).toString(),strings::history::model::items(1));
  QCOMPARE(inspect()["categoryTotals"].toObject()["all"].toInt(),3);
  QCOMPARE(inspect()["days"].toArray()[0].toObject()["files"].toInt(),1);

  // Search matching nothing keeps the total at 3 ("0 of 3 items").
  applySearch("no-such-capture");
  PUTGD_TRY_COMPARE(model->rowCount(),0);
  PUTGD_TRY_COMPARE(count->text(),strings::history::window::count_of_total(QLocale().toString(0),strings::history::window::items(3)));

  // Include cancelled updates both numerator, denominator and day heading while searching.
  applySearch("capture");
  PUTGD_TRY_COMPARE(model->rowCount(),1);
  PUTGD_TRY_COMPARE(count->text(),oneOfThree);
  PUTGD_TRY_COMPARE(model->index(0).data(HistoryModel::DayCountRole).toString(),strings::history::model::items(1));
  view.command({{"action","setFilter"},{"key","includeCanceled"},{"value","true"}},[](Error e,QJsonObject){QVERIFY(!e);});
  const auto twoOfFour=strings::history::window::count_of_total(QLocale().toString(2),strings::history::window::items(4));
  PUTGD_TRY_COMPARE(model->rowCount(),2);
  PUTGD_TRY_COMPARE(count->text(),twoOfFour);
  PUTGD_TRY_COMPARE(model->index(0).data(HistoryModel::DayCountRole).toString(),strings::history::model::items(2));
  QCOMPARE(inspect()["categoryTotals"].toObject()["all"].toInt(),4);
  QCOMPARE(inspect()["total"].toInt(),2);
  QCOMPARE(inspect()["days"].toArray()[0].toObject()["files"].toInt(),2);
  view.command({{"action","removeFilter"},{"key","includeCanceled"}},[](Error e,QJsonObject){QVERIFY(!e);});
  PUTGD_TRY_COMPARE(model->rowCount(),1);
  PUTGD_TRY_COMPARE(count->text(),oneOfThree);
  PUTGD_TRY_COMPARE(model->index(0).data(HistoryModel::DayCountRole).toString(),strings::history::model::items(1));

  // Images category excludes no-file rows from both match and category totals.
  view.command({{"action","showCategory"},{"category","images"}},[](Error e,QJsonObject){QVERIFY(!e);});
  applySearch("alpha");
  PUTGD_TRY_COMPARE(model->rowCount(),1);
  PUTGD_TRY_COMPARE(count->text(),strings::history::window::count_of_total(QLocale().toString(1),strings::history::window::items(2)));
 }
 // #3845: when no removed-destination target is forgettable, the dialog has only a Close
 // button and must not tell the user to select Remove from History only.
 void removedDestinationDialogMatchesOfferedRemoveButton(){
  const auto makeTarget=[](const QString& id,bool forgettable,const QString& retainedBy){
   QJsonObject receipt{{"destination",QJsonObject{{"profileId","gone"},{"providerId","s3"},{"settings",QJsonObject{{"bucket","b"}}}}},{"objectReference",QJsonObject{{"key",id+".png"}}}};
   return QJsonObject{{"historyId",id},{"receipt",receipt},{"destinationRemoved",true},{"forgettable",forgettable},{"retainedBy",retainedBy}};
  };
  {
   std::unique_ptr<QDialog> dialog(HistoryWindow::deletionConfirmation(nullptr,{{"targets",QJsonArray{makeTarget("kept-1",false,"deletion")}}},{{"kept-1","kept.png"}},{}));
   QVERIFY(!dialog->findChild<QPushButton*>("forgetHistoryRecords"));
   QVERIFY(dialog->findChild<QPushButton*>("confirmCancel"));
   auto* text=dialog->findChild<QLabel*>("deleteConfirmationText");QVERIFY(text);
   QVERIFY2(!text->text().contains("Select Remove from History only"),qPrintable(text->text()));
   QVERIFY2(text->text().contains("Add a destination for the same place again to delete it."),qPrintable(text->text()));
   QVERIFY2(text->text().contains("can't be removed from History yet"),qPrintable(text->text()));
  }
  {
   std::unique_ptr<QDialog> dialog(HistoryWindow::deletionConfirmation(nullptr,{{"targets",QJsonArray{makeTarget("free-1",true,"")}}},{{"free-1","free.png"}},{}));
   auto* forget=dialog->findChild<QPushButton*>("forgetHistoryRecords");QVERIFY(forget);
   auto* text=dialog->findChild<QLabel*>("deleteConfirmationText");QVERIFY(text);
   QVERIFY2(text->text().contains("Select Remove from History only"),qPrintable(text->text()));
   QCOMPARE(dialog->property("forgetIds").toJsonArray(),QJsonArray{"free-1"});
  }
 }
 // #4115: quit-interrupted uploads (single file, batch, and legacy records written with op.cancelled=true
 // + uploadStatus=failed) show in History with Retry upload and exact Failed/Today counts, while an upload
 // cancelled by hand stays hidden by default and never counts as Failed.
 void quitInterruptedAndManualCancelCountsMatchRows() {
  QTemporaryDir d;
  SettingsService settings(d.filePath("config.json"));
  QVERIFY(settings.save(configuration(d.path(), true), {}));
  ProviderRegistry registry;
  Source source;
  OperationService operations(d.filePath("data"), settings, registry, source);
  PUTGD_TRY_VERIFY(operations.ready());
  const auto today = QDate::currentDate();
  const auto stamp = [](const QDate& day, const QTime& time) { return QDateTime(day, time).toUTC().toString(Qt::ISODateWithMs); };
  {
   HistoryStore ledger(operations.databasePath());
   auto makeItem = [](const QString& id, const QString& name, const QString& status, Error err = {}) {
    OperationItem item;
    item.artifact.id = id; item.artifact.name = name; item.artifact.mime = "image/png";
    item.artifact.category = "images"; item.artifact.bytes = 128;
    item.uploadStatus = status; item.phase = status; item.error = err;
    if (status == "uploaded") item.receipt.directUrl = "https://example.invalid/" + name;
    return item;
   };
   const auto quitErr = recoveryError("operation_interrupted", "put.gd quit during this upload.", "Select Retry upload in History.");

   // 1) Uploaded file.
   Operation ok; ok.id = "op-ok"; ok.action = "region"; ok.created = stamp(today, QTime(10, 0));
   ok.restore(OperationState::Completed); ok.settings = settings.snapshot();
   ok.items.append(makeItem("item-ok", "ok.png", "uploaded"));
   QVERIFY(!ledger.saveOperation(ok));

   // 2) Single-file upload interrupted by quit.
   Operation intr; intr.id = "op-intr"; intr.action = "region"; intr.created = stamp(today, QTime(10, 5));
   intr.restore(OperationState::Interrupted); intr.settings = settings.snapshot(); intr.error = quitErr;
   intr.items.append(makeItem("item-intr", "interrupted-shot.png", "failed", quitErr));
   QVERIFY(!ledger.saveOperation(intr));

   // 3) Multi-file batch interrupted by quit (1 uploaded, 1 failed).
   Operation batch; batch.id = "op-batch"; batch.action = "files"; batch.created = stamp(today, QTime(10, 10));
   batch.restore(OperationState::Interrupted); batch.settings = settings.snapshot(); batch.error = quitErr;
   batch.items.append(makeItem("item-batch-1", "batch-ok.png", "uploaded"));
   batch.items.append(makeItem("item-batch-2", "batch-cut.png", "failed", quitErr));
   QVERIFY(!ledger.saveOperation(batch));

   // 4) Upload cancelled by hand: must stay hidden by default and never count as Failed.
   Operation manual; manual.id = "op-manual"; manual.action = "region"; manual.created = stamp(today, QTime(10, 15));
   manual.restore(OperationState::Cancelled); manual.cancelled = true; manual.settings = settings.snapshot();
   manual.items.append(makeItem("item-manual", "manual-cancel.png", "cancelled", {"cancelled", "Upload cancelled.", {}}));
   QVERIFY(!ledger.saveOperation(manual));

   // 5) Legacy quit-interrupted entry already in SQLite (op.cancelled=true + uploadStatus=failed).
   Operation legacy; legacy.id = "op-legacy"; legacy.action = "region"; legacy.created = stamp(today, QTime(10, 20));
   legacy.restore(OperationState::Cancelled); legacy.cancelled = true; legacy.settings = settings.snapshot();
   legacy.items.append(makeItem("item-legacy", "legacy-quit.png", "failed", {"cancelled", "Upload cancelled. Requests already sent to the server cannot be recalled.", {}}));
   QVERIFY(!ledger.saveOperation(legacy));

   // 6) Legacy cancelled batch with an unstarted 'stored' file (pre-#4115 break/lease-cancel shape):
   //    startup recover() normalizes it to 'cancelled' so it stays hidden by default and never counts as Failed.
   Operation legacyStored; legacyStored.id = "op-legacy-stored"; legacyStored.action = "files"; legacyStored.created = stamp(today, QTime(10, 25));
   legacyStored.restore(OperationState::Cancelled); legacyStored.cancelled = true; legacyStored.settings = settings.snapshot();
   legacyStored.items.append(makeItem("item-legacy-stored", "legacy-unstarted.png", "stored"));
   QVERIFY(!ledger.saveOperation(legacyStored));
   Error recoverErr;
   ledger.recover(&recoverErr);
   QVERIFY(!recoverErr);
  }

  HistoryService history(operations);
  UiSessionFixture fixture(settings, operations, history);
  HistoryWindow view(fixture.session);
  view.resize(1280, 720);
  view.show();
  auto* list = view.findChild<QListView*>("historyList");
  auto* count = view.findChild<QLabel*>("historyCount");
  auto* model = qobject_cast<HistoryModel*>(list->model());
  QVERIFY(list && count && model);
  auto inspect = [&]() -> QJsonObject {
   bool done = false; Error err; QJsonObject state;
   view.command({{"action", "inspect"}}, [&](Error e, QJsonObject s) { err = e; state = s; done = true; });
   return done && !err ? state : QJsonObject{};
  };

  // Default All items: 5 rows (manual-cancel and legacy-unstarted both hidden), Today = 5 items, Failed = 3.
  PUTGD_TRY_COMPARE(model->rowCount(), 5);
  PUTGD_TRY_COMPARE(count->text(), strings::history::window::items(5));
  PUTGD_TRY_COMPARE(model->index(0).data(HistoryModel::DayCountRole).toString(), strings::history::model::items(5));
  PUTGD_TRY_COMPARE(inspect()["categoryTotals"].toObject()["all"].toInt(), 5);
  QCOMPARE(inspect()["categoryTotals"].toObject()["failed"].toInt(), 3);
  QCOMPARE(inspect()["days"].toArray()[0].toObject()["files"].toInt(), 5);

  bool sawInterrupted = false, sawLegacy = false;
  for (int row = 0; row < model->rowCount(); ++row) {
   const auto rec = model->record(row);
   QVERIFY(rec["id"].toString() != "item-manual");
   QVERIFY(rec["id"].toString() != "item-legacy-stored");
   if (rec["id"].toString() == "item-intr") {
    sawInterrupted = true;
    const auto subtitle = model->index(row).data(HistoryModel::SubtitleRole).toString();
    QVERIFY2(subtitle.contains("put.gd quit during this upload."), qPrintable(subtitle));
    QVERIFY(HistoryModel::failed(rec));
    QVERIFY(HistoryModel::retryUpload(rec));
    QCOMPARE(model->index(row).data(HistoryModel::PrimaryKindRole).toInt(), int(HistoryModel::RowAction::RetryUpload));
   }
   if (rec["id"].toString() == "item-legacy") {
    sawLegacy = true;
    QVERIFY(HistoryModel::failed(rec));
    QVERIFY(HistoryModel::retryUpload(rec));
    QCOMPARE(model->index(row).data(HistoryModel::PrimaryKindRole).toInt(), int(HistoryModel::RowAction::RetryUpload));
   }
  }
  QVERIFY(sawInterrupted);
  QVERIFY(sawLegacy);

  // Failed uploads view: exactly 3 rows matching Failed (3).
  view.command({{"action", "showCategory"}, {"category", "failed"}}, [](Error e, QJsonObject) { QVERIFY(!e); });
  PUTGD_TRY_COMPARE(model->rowCount(), 3);
  PUTGD_TRY_COMPARE(count->text(), strings::history::window::items(3));
  QCOMPARE(inspect()["categoryTotals"].toObject()["failed"].toInt(), 3);

  // Back to All items, toggle Include cancelled ON -> 7 rows (manual-cancel + legacy-unstarted shown), Today = 7 items, Failed STILL 3.
  view.command({{"action", "showCategory"}, {"category", ""}}, [](Error e, QJsonObject) { QVERIFY(!e); });
  PUTGD_TRY_COMPARE(model->rowCount(), 5);
  view.command({{"action", "setFilter"}, {"key", "includeCanceled"}, {"value", "true"}}, [](Error e, QJsonObject) { QVERIFY(!e); });
  PUTGD_TRY_COMPARE(model->rowCount(), 7);
  PUTGD_TRY_COMPARE(count->text(), strings::history::window::items(7));
  PUTGD_TRY_COMPARE(model->index(0).data(HistoryModel::DayCountRole).toString(), strings::history::model::items(7));
  PUTGD_TRY_COMPARE(inspect()["categoryTotals"].toObject()["all"].toInt(), 7);
  QCOMPARE(inspect()["categoryTotals"].toObject()["failed"].toInt(), 3);
  QCOMPARE(inspect()["days"].toArray()[0].toObject()["files"].toInt(), 7);

  // Toggle Include cancelled OFF -> back to 5 rows, Today = 5 items, Failed = 3.
  view.command({{"action", "removeFilter"}, {"key", "includeCanceled"}}, [](Error e, QJsonObject) { QVERIFY(!e); });
  PUTGD_TRY_COMPARE(model->rowCount(), 5);
  PUTGD_TRY_COMPARE(count->text(), strings::history::window::items(5));
  PUTGD_TRY_COMPARE(model->index(0).data(HistoryModel::DayCountRole).toString(), strings::history::model::items(5));
  PUTGD_TRY_COMPARE(inspect()["categoryTotals"].toObject()["failed"].toInt(), 3);
 }
 // #4101: gallery cards elide long status lines (such as "Saved previously · Local file unavailable"
 // or a long scrolling note) before the right-aligned timestamp so status and time never overlap,
 // at both 100% and 150% text scale.
 void galleryCaptionKeepsStatusAndTimeApart(){
  QTemporaryDir d;
  SettingsService settings(d.filePath("config.json"));
  QVERIFY(settings.save(configuration(d.path(),true),{}));
  ProviderRegistry registry;Source source;
  OperationService operations(d.filePath("data"),settings,registry,source);
  PUTGD_TRY_VERIFY(operations.ready());
  const auto missingPath=d.filePath("deleted-local.png");
  const auto longNotePath=d.filePath("long-status.png");
  QImage image(64,64,QImage::Format_RGB32);image.fill(Qt::blue);
  QVERIFY(image.save(missingPath));
  QVERIFY(image.save(longNotePath));
  const auto saveSample=[&](const QString& id,const QString& action,const QString& path,const QString& name,const QString& note,const QString& copyStatus,int secsAgo){
   HistoryStore ledger(operations.databasePath());
   Operation op;op.id=id;op.action=action;op.settings=settings.snapshot();
   op.created=QDateTime::currentDateTimeUtc().addSecs(-secsAgo).toString(Qt::ISODateWithMs);
   op.note=note;op.copyStatus=copyStatus;op.restore(OperationState::Completed);
   OperationItem item;auto& file=item.artifact;
   file.id=id+"-file";file.name=name;file.mime="image/png";file.category="images";
   item.uploadStatus="local_only";item.local.status="saved";item.local.path=path;
   QFile original(path);QVERIFY(original.open(QIODevice::ReadOnly));file.bytes=original.size();
   file.sha256=QString::fromLatin1(QCryptographicHash::hash(original.readAll(),QCryptographicHash::Sha256).toHex());
   op.items.append(item);QVERIFY(!ledger.saveOperation(op));
  };
  saveSample("missing-local","region",missingPath,"deleted-local.png",{},{},120);
  saveSample("long-status","scroll",longNotePath,"long-status.png",
   "Stopped at the maximum capture height after stitching twenty full screens of content","suppressed",240);
  // Delete the first local copy externally so History shows "Saved previously · Local file unavailable".
  QVERIFY(QFile::remove(missingPath));

  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);
  HistoryWindow view(fixture.session);view.resize(900,700);view.show();
  auto* list=view.findChild<QListView*>("historyList");QVERIFY(list);
  PUTGD_TRY_COMPARE(list->model()->rowCount(),2);
  view.chooseView("gallery");
  PUTGD_TRY_COMPARE(view.historyState()["view"].toString(),QString("gallery"));
  PUTGD_TRY_VERIFY(!list->visualRect(list->model()->index(0,0)).isEmpty());

  // 1. metadataDocument stays strictly within the width allotted beside the timestamp across widths.
  for(int row=0;row<2;++row){
   const auto idx=list->model()->index(row,0);
   for(const int w:{220,160,120,80,32,0}){
    QTextDocument doc;
    HistoryWindow::metadataDocument(doc,idx,w,true,false,0,true);
    QVERIFY2(doc.idealWidth()<=w,qPrintable(QString("row %1 w=%2 idealWidth=%3 text=%4").arg(row).arg(w).arg(doc.idealWidth()).arg(doc.toPlainText())));
    if(w==0)QVERIFY(doc.toPlainText().isEmpty());
    else if(w>=80){
     QVERIFY2(!doc.toPlainText().isEmpty(),qPrintable(QString("row %1 w=%2 became empty").arg(row).arg(w)));
     if(w<=140)QVERIFY2(doc.toPlainText().endsWith(QChar(0x2026)),qPrintable(QString("row %1 w=%2 text=%3").arg(row).arg(w).arg(doc.toPlainText())));
    }
   }
  }

  // 2. Rendered gallery cards keep status ink left of the gap, an empty gap of Space::s, and time ink on the right.
  const auto metaFont=Ui::font(Ui::Type::technical);
  const int metaHeight=QFontMetrics(metaFont).height(),gap=Ui::space(Ui::Space::s);
  for(int row=0;row<2;++row){
   const auto idx=list->model()->index(row,0);
   const auto rect=list->visualRect(idx);
   QVERIFY(!rect.isEmpty());
   QImage canvas(rect.size(),QImage::Format_ARGB32_Premultiplied);
   canvas.fill(Theme::current().bg);
   QPainter painter(&canvas);
   QStyleOptionViewItem opt;
   opt.rect=QRect(QPoint(0,0),rect.size());
   opt.state=QStyle::State_Enabled;
   list->itemDelegate()->paint(&painter,opt,idx);
   painter.end();

   const QRect card=opt.rect.adjusted(Ui::space(Ui::Space::s),Ui::space(Ui::Space::s),-Ui::space(Ui::Space::s),-Ui::space(Ui::Space::s));
   const int bodyLeft=card.left()+Ui::space(Ui::Space::l);
   const int bodyWidth=card.width()-2*Ui::space(Ui::Space::l);
   const int metaTop=card.bottom()-Ui::space(Ui::Space::m)-metaHeight+1;
   const auto timeText=idx.data(HistoryModel::CreatedRole).toString();
   QVERIFY(!timeText.isEmpty());
   const int timeWidth=int(std::ceil(QFontMetricsF(metaFont).horizontalAdvance(timeText)));
   const int detailWidth=bodyWidth-timeWidth-gap;
   QVERIFY2(detailWidth>20,qPrintable(QString("row %1 detailWidth=%2 bodyWidth=%3 timeWidth=%4").arg(row).arg(detailWidth).arg(bodyWidth).arg(timeWidth)));

   const QColor surface=canvas.pixelColor(bodyLeft,card.bottom()-2);
   auto countInk=[&](int x0,int x1){
    int ink=0;
    for(int y=metaTop;y<metaTop+metaHeight;++y)
     for(int x=x0;x<x1;++x)
      if(canvas.pixelColor(x,y)!=surface)++ink;
    return ink;
   };
   const int statusInk=countInk(bodyLeft,bodyLeft+detailWidth);
   const int gapInk=countInk(bodyLeft+detailWidth,bodyLeft+bodyWidth-timeWidth);
   const int timeInk=countInk(bodyLeft+bodyWidth-timeWidth,bodyLeft+bodyWidth);
   QVERIFY2(statusInk>0,qPrintable(QString("row %1 missing status ink").arg(row)));
   QVERIFY2(gapInk==0,qPrintable(QString("row %1 status overlapped timestamp gap (%2 ink px)").arg(row).arg(gapInk)));
   QVERIFY2(timeInk>0,qPrintable(QString("row %1 missing timestamp ink").arg(row)));
  }
 }
 void previewRendersPhysicalPixelsAtHiDpiScales(){
  const auto resetScale=qScopeGuard([]{HistoryWindow::setPreviewScaleOverrideForTesting(0.0);});
  QTemporaryDir d;
  SettingsService settings(d.filePath("config.json"));
  QVERIFY(settings.save(configuration(d.path(),true),{}));
  ProviderRegistry registry;Source source;
  OperationService operations(d.filePath("data"),settings,registry,source);
  PUTGD_TRY_VERIFY(operations.ready());

  auto makeStripes=[](QSize size){
   QImage img(size,QImage::Format_RGB32);
   for(int y=0;y<size.height();++y){
    auto* line=reinterpret_cast<QRgb*>(img.scanLine(y));
    for(int x=0;x<size.width();++x)line[x]=(x%2==0)?qRgb(250,250,250):qRgb(10,10,10);
   }
   return img;
  };
  auto saveImage=[&](const QString& id,const QString& name,const QImage& img,int secsAgo){
   const auto path=d.filePath(name);
   QVERIFY(img.save(path,"PNG"));
   QFile original(path);QVERIFY(original.open(QIODevice::ReadOnly));
   const auto bytes=original.readAll();
   HistoryStore ledger(operations.databasePath());
   Operation op;op.id="op-"+id;op.action="region";op.settings=settings.snapshot();
   op.created=QDateTime::currentDateTimeUtc().addSecs(-secsAgo).toString(Qt::ISODateWithMs);
   op.restore(OperationState::Completed);
   OperationItem item;auto& file=item.artifact;
   file.id=id;file.name=name;file.mime="image/png";file.category="images";
   file.bytes=bytes.size();
   file.sha256=QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
   file.previewPath=path;
   item.uploadStatus="local_only";item.local.status="saved";item.local.path=path;
   op.items.append(item);QVERIFY(!ledger.saveOperation(op));
  };

  QImage photo(1920,1080,QImage::Format_RGB32);photo.fill(QColor(0x28,0x48,0x78));
  saveImage("photo-hd","photo-hd.png",photo,400);
  saveImage("stripes-100","stripes-100.png",makeStripes({354,200}),300);
  saveImage("stripes-150","stripes-150.png",makeStripes({531,300}),200);
  saveImage("stripes-200","stripes-200.png",makeStripes({708,400}),100);

  auto previewAvailable=[](const QLabel* label){
   return label->contentsRect().size()-QSize(2*label->margin(),2*label->margin());
  };
  auto physicalTarget=[](const QSize& logical,qreal dpr){
   return QSize(qMax(1,int(std::lround(logical.width()*dpr))),qMax(1,int(std::lround(logical.height()*dpr))));
  };
  auto fittedOf=[](const QLabel* label){
   return HistoryWindow::fittedPreviewPixmapForTesting(label);
  };

  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);
  // 1. At 100%, 150%, and 200%, the inspector preview scales into physical pixels with matching DPR.
  for(const qreal dpr:{1.0,1.5,2.0}){
   HistoryWindow::setPreviewScaleOverrideForTesting(dpr);
   HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
   auto* list=view.findChild<QListView*>("historyList");
   auto* preview=view.findChild<QLabel*>("historyPreview");
   QVERIFY(list&&preview);
   PUTGD_TRY_COMPARE(list->model()->rowCount(),4);
   view.command({{"action","select"},{"ids",QJsonArray{"photo-hd"}}},[](Error e,QJsonObject){QVERIFY(!e);});
   PUTGD_TRY_VERIFY(!preview->pixmap().isNull()&&!fittedOf(preview).isNull()&&view.historyState()["previewSource"].toString()=="local");
   const QSize available=previewAvailable(preview);
   QVERIFY2(available.width()>50&&available.height()>50,qPrintable(QString("%1x%2").arg(available.width()).arg(available.height())));
   const auto pm=fittedOf(preview);
   const QSize expected=QSize(1920,1080).scaled(physicalTarget(available,dpr),Qt::KeepAspectRatio);
   QCOMPARE(pm.devicePixelRatio(),dpr);
   QCOMPARE(pm.size(),expected);
   if(dpr>1.0){
    QVERIFY2(pm.width()>available.width()&&pm.height()>available.height(),
     qPrintable(QString("dpr=%1 pixmap=%2x%3 logical=%4x%5").arg(dpr).arg(pm.width()).arg(pm.height()).arg(available.width()).arg(available.height())));
   }
  }

  // 2. Rendered 1px alternating-column detail survives at 100%, 150%, and 200% with no 2x block doubling.
  struct Case { qreal dpr; const char* id; QSize px; };
  HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
  auto* list=view.findChild<QListView*>("historyList");
  auto* preview=view.findChild<QLabel*>("historyPreview");
  QVERIFY(list&&preview);
  PUTGD_TRY_COMPARE(list->model()->rowCount(),4);
  for(const Case& tc:{Case{1.0,"stripes-100",{354,200}},Case{1.5,"stripes-150",{531,300}},Case{2.0,"stripes-200",{708,400}}}){
   HistoryWindow::setPreviewScaleOverrideForTesting(tc.dpr);
   view.command({{"action","select"},{"ids",QJsonArray{QString::fromLatin1(tc.id)}}},[](Error e,QJsonObject){QVERIFY(!e);});
   PUTGD_TRY_VERIFY(!preview->pixmap().isNull()&&!fittedOf(preview).isNull()&&view.historyState()["previewSource"].toString()=="local");
   const int inset=2*preview->margin();
   preview->setFixedSize(354+inset,200+inset);
   PUTGD_TRY_COMPARE(previewAvailable(preview),QSize(354,200));
   PUTGD_TRY_COMPARE(fittedOf(preview).devicePixelRatio(),tc.dpr);
   const auto fitted=fittedOf(preview);
   QCOMPARE(fitted.size(),tc.px);

   const QPoint originLogical(preview->contentsRect().left()+preview->margin(),preview->contentsRect().top()+preview->margin());
   const int originX=int(std::lround(originLogical.x()*tc.dpr));
   const QSize surfacePx(int(std::lround(preview->width()*tc.dpr)),int(std::lround(preview->height()*tc.dpr)));
   auto verifyCrispStripes=[&](const QImage& surface,const char* mode){
    const int y=surfacePx.height()/2;
    const int x0=originX+8,x1=originX+tc.px.width()-8;
    QVERIFY(x1-x0>100);
    double evenDiffSum=0.0,oddDiffSum=0.0;int evenCount=0,oddCount=0;
    for(int x=x0;x<x1-1;++x){
     const int dL=std::abs(qGray(surface.pixel(x,y))-qGray(surface.pixel(x+1,y)));
     QVERIFY2(dL>=200,qPrintable(QString("%1 dpr=%2 x=%3 dL=%4 (expected crisp 1px stripe, not doubled block)").arg(mode).arg(tc.dpr).arg(x).arg(dL)));
     if(((x-originX)&1)==0){evenDiffSum+=dL;++evenCount;}
     else{oddDiffSum+=dL;++oddCount;}
    }
    const double evenMean=evenDiffSum/evenCount,oddMean=oddDiffSum/oddCount;
    const double parityRatio=std::min(evenMean,oddMean)/std::max(evenMean,oddMean);
    QVERIFY2(parityRatio>=0.95,qPrintable(QString("%1 dpr=%2 parityRatio=%3").arg(mode).arg(tc.dpr).arg(parityRatio)));
   };

   QImage surface(surfacePx,QImage::Format_ARGB32_Premultiplied);
   surface.setDevicePixelRatio(tc.dpr);
   surface.fill(Qt::gray);
   {
    QPainter painter(&surface);
    painter.drawPixmap(QPointF(originLogical),fitted);
   }
   verifyCrispStripes(surface,"fitted");

   if(std::abs(preview->devicePixelRatioF()-tc.dpr)<1e-6){
    QImage rendered(surfacePx,QImage::Format_ARGB32_Premultiplied);
    rendered.setDevicePixelRatio(tc.dpr);
    rendered.fill(Qt::gray);
    preview->render(&rendered);
    verifyCrispStripes(rendered,"render");
   }
  }
 }
 void previewRefitsOnDevicePixelRatioChangeResizeAndVideoBadge(){
  const auto resetScale=qScopeGuard([]{HistoryWindow::setPreviewScaleOverrideForTesting(0.0);});
  QTemporaryDir d;
  SettingsService settings(d.filePath("config.json"));
  QVERIFY(settings.save(configuration(d.path(),true),{}));
  ProviderRegistry registry;Source source;
  OperationService operations(d.filePath("data"),settings,registry,source);
  PUTGD_TRY_VERIFY(operations.ready());

  const auto photoPath=d.filePath("photo.png");
  QImage photo(1920,1080,QImage::Format_RGB32);photo.fill(QColor(0x30,0x60,0x90));
  QVERIFY(photo.save(photoPath,"PNG"));
  QFile photoFile(photoPath);QVERIFY(photoFile.open(QIODevice::ReadOnly));
  const auto photoBytes=photoFile.readAll();

  const auto videoPosterPath=d.filePath("clip-poster.png");
  QImage poster(640,360,QImage::Format_RGB32);poster.fill(QColor(0,255,0));
  poster.setText(HistoryModel::durationKey,QStringLiteral("12000"));
  QVERIFY(poster.save(videoPosterPath,"PNG"));

  {
   HistoryStore ledger(operations.databasePath());
   Operation op1;op1.id="op-photo";op1.action="region";op1.settings=settings.snapshot();
   op1.created=QDateTime::currentDateTimeUtc().addSecs(-200).toString(Qt::ISODateWithMs);
   op1.restore(OperationState::Completed);
   OperationItem item1;item1.artifact.id="item-photo";item1.artifact.name="photo.png";
   item1.artifact.mime="image/png";item1.artifact.category="images";item1.artifact.bytes=photoBytes.size();
   item1.artifact.sha256=QString::fromLatin1(QCryptographicHash::hash(photoBytes,QCryptographicHash::Sha256).toHex());
   item1.artifact.previewPath=photoPath;
   item1.uploadStatus="local_only";item1.local.status="saved";item1.local.path=photoPath;
   op1.items.append(item1);QVERIFY(!ledger.saveOperation(op1));

   Operation op2;op2.id="op-video";op2.action="record";op2.settings=settings.snapshot();
   op2.created=QDateTime::currentDateTimeUtc().addSecs(-100).toString(Qt::ISODateWithMs);
   op2.restore(OperationState::Completed);
   OperationItem item2;item2.artifact.id="item-video";item2.artifact.name="clip.mp4";
   item2.artifact.mime="video/mp4";item2.artifact.category="videos";item2.artifact.bytes=1024;
   item2.artifact.previewPath=videoPosterPath;item2.uploadStatus="local_only";
   op2.items.append(item2);QVERIFY(!ledger.saveOperation(op2));
  }

  auto previewAvailable=[](const QLabel* label){
   return label->contentsRect().size()-QSize(2*label->margin(),2*label->margin());
  };
  auto physicalTarget=[](const QSize& logical,qreal dpr){
   return QSize(qMax(1,int(std::lround(logical.width()*dpr))),qMax(1,int(std::lround(logical.height()*dpr))));
  };
  auto fittedOf=[](const QLabel* label){
   return HistoryWindow::fittedPreviewPixmapForTesting(label);
  };

  HistoryWindow::setPreviewScaleOverrideForTesting(1.0);
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);
  HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
  auto* list=view.findChild<QListView*>("historyList");
  auto* preview=view.findChild<QLabel*>("historyPreview");
  QVERIFY(list&&preview);
  PUTGD_TRY_VERIFY(view.windowHandle()!=nullptr);
  PUTGD_TRY_COMPARE(list->model()->rowCount(),2);
  view.command({{"action","select"},{"ids",QJsonArray{"item-photo"}}},[](Error e,QJsonObject){QVERIFY(!e);});
  PUTGD_TRY_VERIFY(!preview->pixmap().isNull()&&!fittedOf(preview).isNull()&&view.historyState()["previewSource"].toString()=="local");

  const QSize baseAvail=previewAvailable(preview);
  QCOMPARE(fittedOf(preview).devicePixelRatio(),1.0);
  QCOMPARE(fittedOf(preview).size(),QSize(1920,1080).scaled(baseAvail,Qt::KeepAspectRatio));

  // 1. DevicePixelRatioChange refits synchronously on Qt >= 6.6.
#if QT_VERSION >= QT_VERSION_CHECK(6,6,0)
  HistoryWindow::setPreviewScaleOverrideForTesting(2.0);
  QEvent dprEvent(QEvent::DevicePixelRatioChange);
  QCoreApplication::sendEvent(preview,&dprEvent);
  QCOMPARE(fittedOf(preview).devicePixelRatio(),2.0);
  QCOMPARE(fittedOf(preview).size(),QSize(1920,1080).scaled(physicalTarget(baseAvail,2.0),Qt::KeepAspectRatio));
#endif

  // 2. QWindow::screenChanged refits synchronously on Qt 6.4.2 and newer.
  HistoryWindow::setPreviewScaleOverrideForTesting(1.5);
  emit view.windowHandle()->screenChanged(view.screen());
  QCOMPARE(fittedOf(preview).devicePixelRatio(),1.5);
  QCOMPARE(fittedOf(preview).size(),QSize(1920,1080).scaled(physicalTarget(baseAvail,1.5),Qt::KeepAspectRatio));

  // 3. Even without a DPR/screen event, painting detects the stale scale and refits.
  HistoryWindow::setPreviewScaleOverrideForTesting(2.0);
  {
   QImage paintBuf(preview->size(),QImage::Format_ARGB32_Premultiplied);
   preview->render(&paintBuf);
  }
  PUTGD_TRY_COMPARE(fittedOf(preview).devicePixelRatio(),2.0);
  QCOMPARE(fittedOf(preview).size(),QSize(1920,1080).scaled(physicalTarget(baseAvail,2.0),Qt::KeepAspectRatio));

  // 4. Resizing at 200% refits to physical pixels and never reverts to a stale 1x pixmap.
  for(const QSize& next:{QSize(260,160),QSize(420,250)}){
   preview->setFixedSize(next);
   PUTGD_TRY_COMPARE(preview->size(),next);
   const QSize avail=previewAvailable(preview);
   QCOMPARE(fittedOf(preview).devicePixelRatio(),2.0);
   QCOMPARE(fittedOf(preview).size(),QSize(1920,1080).scaled(physicalTarget(avail,2.0),Qt::KeepAspectRatio));
  }

  // 5. Expanded preview dialog also renders at physical pixels and refits on screen change.
  view.command({{"action","expandPreview"}},[](Error e,QJsonObject){QVERIFY(!e);});
  QPointer<QDialog> dialog;
  QPointer<QLabel> expanded;
  PUTGD_TRY_VERIFY((dialog=view.findChild<QDialog*>("historyExpandedPreview"))&&dialog->isVisible()&&dialog->windowHandle()
                   &&(expanded=dialog->findChild<QLabel*>("historyExpandedImage"))&&!expanded->pixmap().isNull()
                   &&!fittedOf(expanded).isNull()&&previewAvailable(expanded).width()>=100);
  const QSize expandedAvail=previewAvailable(expanded);
  QCOMPARE(fittedOf(expanded).devicePixelRatio(),2.0);
  QCOMPARE(fittedOf(expanded).size(),QSize(1920,1080).scaled(physicalTarget(expandedAvail,2.0),Qt::KeepAspectRatio));
  HistoryWindow::setPreviewScaleOverrideForTesting(1.5);
  emit dialog->windowHandle()->screenChanged(dialog->screen());
  QCOMPARE(fittedOf(expanded).devicePixelRatio(),1.5);
  QCOMPARE(fittedOf(expanded).size(),QSize(1920,1080).scaled(physicalTarget(expandedAvail,1.5),Qt::KeepAspectRatio));
  dialog->close();
  PUTGD_TRY_VERIFY(!dialog);

  // 6. Video badge paints in logical coordinates on a HiDPI pixmap (centered play icon & corner duration pill).
  HistoryWindow::setPreviewScaleOverrideForTesting(2.0);
  view.command({{"action","select"},{"ids",QJsonArray{"item-video"}}},[](Error e,QJsonObject){QVERIFY(!e);});
  PUTGD_TRY_VERIFY(!preview->pixmap().isNull()&&fittedOf(preview).devicePixelRatio()==2.0
                   &&fittedOf(preview).width()>=64&&fittedOf(preview).height()>=64
                   &&fittedOf(preview).toImage().pixelColor(4,4)==QColor(0,255,0));
  const QImage videoImg=fittedOf(preview).toImage();
  QCOMPARE(videoImg.pixelColor(4,4),QColor(0,255,0));
  QVERIFY2(videoImg.pixelColor(videoImg.width()/2,videoImg.height()/2)!=QColor(0,255,0),
   "Video play badge was not drawn at the center of the HiDPI pixmap");
  QVERIFY2(videoImg.pixelColor(videoImg.width()-16,videoImg.height()-14)!=QColor(0,255,0),
   "Video duration pill was not drawn inside the bottom-right corner of the HiDPI pixmap");

  // 7. Moving back to a 100% display refits cleanly to 1x.
  HistoryWindow::setPreviewScaleOverrideForTesting(1.0);
  emit view.windowHandle()->screenChanged(view.screen());
  const QSize videoAvail=previewAvailable(preview);
  const QSize videoDecoded=QSize(640,360).scaled(900,540,Qt::KeepAspectRatio);
  QCOMPARE(fittedOf(preview).devicePixelRatio(),1.0);
  QCOMPARE(fittedOf(preview).size(),videoDecoded.scaled(videoAvail,Qt::KeepAspectRatio));
 }

 // Round 7 Part A invariant (b): when History is open during an upload, the row
 // receives its deferred thumbnail cleanly via changed(opId) / dataChanged(ThumbnailRole)
 // without resetting the model or jumping selection.
 void deferredUploadPreviewUpdatesRowWithoutResettingModel(){
  QTemporaryDir d;ProviderRegistry registry;auto provider=std::make_shared<OpaqueProvider>();registry.add("opaque",provider);
  SettingsService settings(d.filePath("config.json"),[&](auto id,auto value){return registry.validate(id,value);});
  QVERIFY(settings.save(configuration(d.path(),false),{}));
  Source source;source.deferCopy=true;
  auto drainCopies=qScopeGuard([&]{while(!source.copyCompletions.isEmpty())source.copyCompletions.takeFirst()();});
  QImage img(64,48,QImage::Format_RGB32);img.fill(QColor(35,145,215));
  QByteArray png;
  {QBuffer buf(&png);QVERIFY(buf.open(QIODevice::WriteOnly));QVERIFY(img.save(&buf,"PNG"));}
  source.payload={};source.payload.kind="image";source.payload.mime="image/png";source.payload.image=img;source.payload.encodedPng=png;
  OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  // Seed one older completed item so History is open with existing content.
  {
   HistoryStore ledger(operations.databasePath());
   Operation existing;existing.id=QUuid::createUuid().toString(QUuid::WithoutBraces);existing.action="region";
   existing.created=QDateTime::currentDateTimeUtc().addSecs(-120).toString(Qt::ISODateWithMs);
   existing.restore(OperationState::Completed);existing.copyStatus="copied";existing.settings=settings.snapshot();
   OperationItem item;item.artifact.id=QUuid::createUuid().toString(QUuid::WithoutBraces);item.artifact.name="older.png";
   item.artifact.mime="image/png";item.artifact.category="images";item.uploadStatus="uploaded";
   item.receipt.directUrl="https://example.invalid/older.png";existing.items.append(item);
   QVERIFY(!ledger.saveOperation(existing));
  }
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);
  HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
  auto* list=view.findChild<QListView*>("historyList");QVERIFY(list);
  auto* model=qobject_cast<HistoryModel*>(list->model());QVERIFY(model);
  PUTGD_TRY_COMPARE(model->rowCount(),1);PUTGD_TRY_VERIFY(!model->busy());
  // 1) Live upload while History is open: row appears without a preview while link copy is pending,
  //    then receives its thumbnail cleanly once link copy completes and pumpPosters attaches it.
  QString id;operations.invoke("region",[&](Error e,QJsonObject r){QVERIFY2(!e,qPrintable(e.code+": "+e.message));id=r["operationId"].toString();});
  PUTGD_TRY_VERIFY(!id.isEmpty());
  PUTGD_TRY_COMPARE(int(source.copyCompletions.size()),1);
  PUTGD_TRY_COMPARE(model->rowCount(),2);
  QVERIFY(model->record(0)["previewPath"].toString().isEmpty());
  source.copyCompletions.takeFirst()();
  drainCopies.dismiss();
  PUTGD_TRY_VERIFY(!model->record(0)["previewPath"].toString().isEmpty());
  PUTGD_TRY_VERIFY(!model->data(model->index(0,0),HistoryModel::ThumbnailRole).value<QImage>().isNull());
  // 2) Attaching a preview to a settled uploaded row updates in place via dataChanged(ThumbnailRole)
  //    with ZERO modelReset and without disturbing the selected row.
  const auto settledOpId=QUuid::createUuid().toString(QUuid::WithoutBraces);
  const auto settledItemId=QUuid::createUuid().toString(QUuid::WithoutBraces);
  const auto spoolDir=d.filePath("data/artifacts/"+settledOpId);QVERIFY(QDir().mkpath(spoolDir));
  const auto spoolPath=spoolDir+"/"+settledItemId;
  {QFile f(spoolPath);QVERIFY(f.open(QIODevice::WriteOnly));QCOMPARE(f.write(png),qint64(png.size()));}
  {
   HistoryStore ledger(operations.databasePath());
   Operation settled;settled.id=settledOpId;settled.action="region";
   settled.created=QDateTime::currentDateTimeUtc().addSecs(10).toString(Qt::ISODateWithMs);
   settled.restore(OperationState::Completed);settled.copyStatus="copied";settled.settings=settings.snapshot();
   OperationItem item;item.artifact.id=settledItemId;item.artifact.name="settled.png";item.artifact.mime="image/png";
   item.artifact.category="images";item.artifact.path=spoolPath;item.artifact.bytes=png.size();
   item.artifact.sha256=QString::fromLatin1(QCryptographicHash::hash(png,QCryptographicHash::Sha256).toHex());
   item.uploadStatus="uploaded";item.receipt.directUrl="https://example.invalid/settled.png";
   settled.items.append(item);QVERIFY(!ledger.saveOperation(settled));
  }
  view.refresh();
  PUTGD_TRY_COMPARE(model->rowCount(),3);PUTGD_TRY_VERIFY(!model->busy());
  QCOMPARE(model->record(0)["id"].toString(),settledItemId);
  QVERIFY(model->record(0)["previewPath"].toString().isEmpty());
  selectRow(list,1);
  const auto selectedBefore=model->record(1)["id"].toString();
  QSignalSpy resets(model,&QAbstractItemModel::modelReset);
  QSignalSpy changed(model,&QAbstractItemModel::dataChanged);
  bool previewMade=false;
  operations.makePreview(settledItemId,[&](Error e,QJsonObject){QVERIFY2(!e,qPrintable(e.code+": "+e.message));previewMade=true;});
  PUTGD_TRY_VERIFY(previewMade);
  PUTGD_TRY_VERIFY(!model->record(0)["previewPath"].toString().isEmpty());
  PUTGD_TRY_VERIFY(!model->data(model->index(0,0),HistoryModel::ThumbnailRole).value<QImage>().isNull());
  QCOMPARE(int(resets.size()),0);
  QVERIFY(!changed.isEmpty());
  QCOMPARE(list->currentIndex().row(),1);
  QCOMPARE(model->record(list->currentIndex().row())["id"].toString(),selectedBefore);
  operations.shutdown();
 }
};QTEST_MAIN(HistoryGui)
#include "test_history_view.moc"

// History actions that remove or cancel something: each reaches exactly the
// confirmed targets. Layout, copy and view states are left to acceptance and
// the rendered catalog.
#include <QDateTime>
#include <QJsonDocument>
#include <QFile>
#include <memory>
#include <QApplication>
#include <QDir>
#include <QAction>
#include <QDialog>
#include <QLabel>
#include <QListView>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTest>
#include <QTimer>
#include "ui/HistoryModel.h"
#include "ui/HistoryWindow.h"
#include "ui/Ui.h"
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
 // #4550: the Delete key must ask before moving local files to the trash.
 void deleteKeyProtectsLocalFiles(){
  QTemporaryDir d;const auto home=qgetenv("HOME"),share=qgetenv("XDG_DATA_HOME");const auto restore=qScopeGuard([&]{qputenv("HOME",home);if(share.isNull())qunsetenv("XDG_DATA_HOME");else qputenv("XDG_DATA_HOME",share);});
  qputenv("HOME",QFile::encodeName(d.path()));qputenv("XDG_DATA_HOME",QFile::encodeName(d.filePath("share")));QVERIFY(QDir(d.path()).mkpath("share"));
  ProviderRegistry registry;const auto provider=std::make_shared<OpaqueProvider>();registry.add("opaque",provider);const auto keeps=std::make_shared<OpaqueProvider>();keeps->allowDelete=false;registry.add("keeps",keeps);
  auto doc=configuration(d.path(),true);auto profiles=configuration(d.path())["profiles"].toArray();auto other=profiles.first().toObject();other["id"]="kept";other["label"]="Uguu";other["provider"]="keeps";profiles.append(other);doc["profiles"]=profiles;
  SettingsService settings(d.filePath("config.json"),[&](auto id,auto value){return registry.validate(id,value);});QVERIFY(settings.save(doc,{}));
  Source source;OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  const auto now=QDateTime::currentDateTimeUtc();
  const auto store=[&](const QString& name,int age,const QString& provider,const QString& profile){
   Operation op;op.id=name;op.action="region";op.settings=settings.snapshot();op.created=now.addSecs(-age).toString(Qt::ISODateWithMs);op.restore(OperationState::Completed);
   OperationItem item;auto& file=item.artifact;file.id=name+"-file";file.name=name+".png";file.mime="image/png";file.category="images";const auto path=fixture(d.path(),file.name,name.toUtf8());
   file.bytes=name.size();file.sha256=QString::fromLatin1(QCryptographicHash::hash(name.toUtf8(),QCryptographicHash::Sha256).toHex());item.uploadStatus="local_only";item.local.status="saved";item.local.path=path;
   if(!provider.isEmpty()){item.uploadStatus="uploaded";auto& receipt=item.receipt;receipt.destination={provider,profile,"revision",QJsonObject{{"workspace","fixture-workspace"}},QJsonObject{{"mode","session"},{"reference",QJsonValue::Null}}};receipt.objectReference={{"format",1},{"fileId",name}};receipt.publicationId=name;receipt.concurrencyToken=name;receipt.directUrl="https://example.invalid/"+name;}
   op.items.append(item);return !HistoryStore(operations.databasePath()).saveOperation(op);
  };
  QVERIFY(store("saved",1,{},{})&&store("kept",2,"keeps","kept")&&store("uploaded",3,"opaque","test"));
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow view(fixture.session);view.resize(1280,800);view.show();
  auto* list=view.findChild<QListView*>("historyList");QVERIFY(list);PUTGD_TRY_COMPARE(list->model()->rowCount(),3);auto* model=qobject_cast<HistoryModel*>(list->model());PUTGD_TRY_VERIFY(!model->busy());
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
  // #4676: On an upload that can be deleted online (or a mixed selection) Delete opens Delete from destination… with Cancel as default, never deleting on its own.
  QString remoteAsked;bool cancelDefault=false;QTimer remoteAnswer;remoteAnswer.setInterval(20);connect(&remoteAnswer,&QTimer::timeout,&view,[&]{
   auto* dialog=qobject_cast<QDialog*>(QApplication::activeModalWidget());if(!dialog||dialog->objectName()!="confirmAction")return;
   remoteAnswer.stop();auto* text=dialog->findChild<QLabel*>("deleteConfirmationText");auto* cancel=dialog->findChild<QPushButton*>("confirmCancel");auto* confirm=dialog->findChild<QPushButton*>("confirmActionButton");
   remoteAsked=text?text->text():QString();cancelDefault=cancel&&cancel->isDefault()&&(!confirm||!confirm->autoDefault());if(cancel)cancel->click();});
  remoteAnswer.start();pressDelete({2});answer.stop();PUTGD_TRY_VERIFY(!remoteAsked.isEmpty());QVERIFY(cancelDefault);QCOMPARE(provider->deletes.load(),0);
  remoteAsked.clear();remoteAnswer.start();pressDelete({0,2});answer.stop();PUTGD_TRY_VERIFY(remoteAsked.contains("It stays in History, and any copy on this computer is untouched."));QCOMPARE(provider->deletes.load(),0);QVERIFY(QFile::exists(d.filePath("saved.png")));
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
 // Retrying a failed deletion acts only on the selected row's deletion.
 void deletionRecoveryFollowsOnlyTheSelectedTarget(){
  QTemporaryDir d;ProviderRegistry registry;auto provider=std::make_shared<OpaqueProvider>();registry.add("opaque",provider);SettingsService settings(d.filePath("config.json"),[&](auto id,auto doc){return registry.validate(id,doc);});QVERIFY(settings.save(configuration(d.path()),{}));Source source;source.payload=textPayload();OperationService operations(d.filePath("data"),settings,registry,source);PUTGD_TRY_VERIFY(operations.ready());
  for(int i=0;i<2;++i){operations.invoke("clipboard",[](Error e,QJsonObject){QVERIFY(!e);});PUTGD_TRY_COMPARE(provider->uploads.load(),i+1);PUTGD_TRY_COMPARE(operations.diagnostics()["activeOperations"].toInt(),0);}
  HistoryService history(operations);UiSessionFixture fixture(settings,operations,history);HistoryWindow window(fixture.session);window.resize(1400,800);window.show();auto* list=window.findChild<QListView*>("historyList");auto* model=qobject_cast<HistoryModel*>(list->model());PUTGD_TRY_COMPARE(model->rowCount(),2);const auto file=model->record(0)["records"].toArray().first().toObject();
  {HistoryStore ledger(operations.databasePath());QVERIFY(!ledger.saveDeletion({{"id","synthetic-deletion"},{"state","completed"},{"items",QJsonArray{QJsonObject{{"historyId",file["id"]},{"receipt",file["receipt"]},{"status","failed"},{"error",QJsonObject{{"code","synthetic_failure"},{"message","Synthetic removal failure"}}}}}}}));}window.refresh();PUTGD_TRY_COMPARE(model->record(0)["deleteOperationId"].toString(),QString("synthetic-deletion"));selectRow(list,0);
  auto* retry=window.findChild<QPushButton*>("retryHistoryDeletion");PUTGD_TRY_VERIFY(retry->isVisible());QCOMPARE(window.historyState()["deletion"].toObject()["historyId"],file["id"]);
  selectRow(list,1);PUTGD_TRY_VERIFY(!retry->isVisible());QVERIFY(window.historyState()["deletion"].toObject().isEmpty());selectRow(list,0);PUTGD_TRY_VERIFY(retry->isVisible());retry->click();PUTGD_TRY_COMPARE(provider->deletes.load(),1);PUTGD_TRY_VERIFY(!retry->isVisible());QCOMPARE(provider->uploads.load(),2);
 }
 // A Proton Drive target carrying S3 effects cannot be confirmed.
 void deletionConfirmationRejectsStaleProtonEffects(){
  QWidget parent;parent.resize(1060,680);parent.show();QJsonArray targets;QHash<QString,QString> names;
  names["0"]="Synthetic.png";targets.append(QJsonObject{{"historyId","0"},{"effect","Deletes exactly this object version. Older versions and other objects in the bucket remain."},{"receipt",QJsonObject{{"destination",QJsonObject{{"providerId","proton-drive"},{"settings",QJsonObject{{"folderName","put.gd"}}}}},{"objectReference",QJsonObject{{"key","stale-s3-key"},{"versionId","stale-s3-version"},{"nodeUid","synthetic-node"}}}}}});
  std::unique_ptr<QDialog> dialog(HistoryWindow::deletionConfirmation(&parent,{{"targets",targets}},names,{}));dialog->show();QCoreApplication::processEvents();QVERIFY(!dialog->findChild<QPushButton*>("confirmActionButton"));
  QSignalSpy accepted(dialog.get(),&QDialog::accepted);dialog->findChild<QPushButton*>("confirmCancel")->click();QVERIFY(!dialog->isVisible());QCOMPARE(accepted.count(),0);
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
};QTEST_MAIN(HistoryGui)
#include "test_history_view.moc"

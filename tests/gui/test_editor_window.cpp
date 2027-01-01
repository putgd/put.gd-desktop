// The editor window never uploads without an explicit action, and uploads what the user cropped to.
#include "ui/EditorWindow.h"
#include "ui/SensitivePrompt.h"
#include "ui/TooLargePrompt.h"
#include "core/SanitizedPng.h"
#include "ui/FileDialog.h"
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonObject>
#include <QLineEdit>
#include <QPainter>
#include <QPushButton>
#include <QScopeGuard>
#include <QShortcut>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <utility>
#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "fixtures/Waits.h"
using namespace putgd;using namespace putgd::editor;

static QByteArray writeCopy(EditorWindow& window,const QString& path,QString& reason){
 QByteArray png;bool finished=false;
 if(!window.writeCopy(path,[&](const QByteArray& bytes,const QString& error){png=bytes;reason=error;finished=true;})){reason="save not started";return {};}
 if(!putgd::test::waitFor([&]{return finished;},10000))reason="save timed out";
 return png;
}

class EditorWindowTest:public QObject {
 Q_OBJECT
 static QImage canvasImage(){QImage image(400,260,QImage::Format_RGB32);image.fill(QColor("#20242c"));return image;}
private slots:
 void magnifierReadsWholeFilterBlocks(){
  for(bool pixelate:{true,false}){
   auto image=canvasImage();image.fill(Qt::black);
   {QPainter p(&image);p.fillRect(QRect(190,120,20,20),Qt::white);}
   EditDocument doc(image);
   Shape filter;filter.kind=Shape::Kind::Blur;filter.pixelate=pixelate;
   filter.rect={175,105,64,64};filter.strength=16;doc.add(filter);
   const int expected=doc.render().pixelColor(190,120).red();
   // The lens starts at the very last pixel of the first 16x16 block.
   // A filter applied to the 20x20 white sample alone would leave it white.
   Shape lens;lens.kind=Shape::Kind::Magnifier;lens.lens={7,false};
   lens.rect={130,60,140,140};doc.add(lens);
   QVERIFY(expected<128);
   QVERIFY(std::abs(doc.render().pixelColor(133,63).red()-expected)<=2);
  }
 }
 void magnifierNeverRevealsCoveredPixels(){
  for(bool round:{true,false}){
   const auto output=[&](QColor hidden,bool redactFirst,bool layer){
    auto image=canvasImage();
    Shape cover;cover.kind=Shape::Kind::Redact;cover.rect={206,124,6,12};
    {QPainter p(&image);p.fillRect(cover.rect,hidden);p.fillRect(QRect(187,124,6,12),Qt::green);}
    EditDocument doc(layer?canvasImage():image);
    if(redactFirst)doc.add(cover);
    if(layer&&redactFirst)doc.insertImage(image);
    Shape lens;lens.kind=Shape::Kind::Magnifier;lens.rect={140,70,120,120};lens.lens={3,round};
    doc.add(lens);
    if(layer&&!redactFirst)doc.insertImage(image);
    if(!redactFirst)doc.add(cover);
    EditorCanvas canvas(doc);canvas.resize(image.size());canvas.actualSize();
    QImage shown(canvas.size(),QImage::Format_RGB32);canvas.render(&shown);
    return std::pair{doc.snapshotForExport().exportPng(),shown.copy(lens.rect)};
   };
   for(bool layer:{true,false}){
    const auto a=output(Qt::blue,true,layer);
    const auto b=output(Qt::red,false,layer);
    QVERIFY(!a.first.isEmpty());
    QCOMPARE(a.first,b.first);
    QCOMPARE(a.second,b.second);
    QCOMPARE(a.second.pixelColor(87,60),QColor(Qt::black));
    const auto png=QImage::fromData(a.first);
    QCOMPARE(png.pixelColor(170,130),QColor(Qt::green));
    QCOMPARE(png.pixelColor(209,130),QColor(Qt::black));
    QCOMPARE(png.pixelColor(227,130),QColor(Qt::black));
   }
  }
 }
 void insertedPictureEffects_data(){
  QTest::addColumn<QString>("effect");
  for(const auto* effect:{"blur","pixelate","highlight"})QTest::newRow(effect)<<QString(effect);
 }
 void insertedPictureEffects(){
  QFETCH(QString,effect);
  Shape mark;mark.kind=effect=="highlight"?Shape::Kind::Highlight:Shape::Kind::Blur;
  mark.color=QColor(250,204,21);mark.rect={140,90,120,80};mark.pixelate=effect=="pixelate";mark.strength=12;
  Shape cover;cover.kind=Shape::Kind::Redact;cover.rect={164,100,13,32};
  QImage expected;
  for(bool first:{false,true}){
   EditDocument doc(canvasImage());
   QImage layer(mark.rect.size(),QImage::Format_RGB32);layer.fill(Qt::white);
   {QPainter p(&layer);p.fillRect(56,0,5,80,Qt::black);p.fillRect(cover.rect.translated(-mark.rect.topLeft()),first?Qt::red:Qt::blue);}
   if(first)doc.add(cover);
   const auto id=doc.insertImage(layer.scaled(layer.size()*2));
   auto resized=*doc.find(id);resized.rect=mark.rect;QVERIFY(doc.replace(resized));
   if(!first)doc.add(cover);
   const auto plain=doc.render();doc.add(mark);
   const auto output=doc.snapshotForExport().render();
   QVERIFY(output!=plain);
   if(first)QCOMPARE(output,expected);else expected=output;
   const auto tile=effect=="highlight"?doc.highlightPreview(mark,1):doc.blurPreview(mark,1);
   QCOMPARE(tile,output.copy(mark.rect));
   EditorCanvas canvas(doc);canvas.resize(400,260);canvas.actualSize();
   const auto shown=[&]{QImage image(canvas.size(),QImage::Format_RGB32);canvas.render(&image);return image.copy(mark.rect);};
   QCOMPARE(shown(),tile);
   auto moved=*doc.find(id);moved.rect.translate(130,0);QVERIFY(doc.replace(moved));
   QVERIFY(shown()!=tile);
   QVERIFY(doc.undo());QCOMPARE(shown(),tile);
  }
 }
 void insertedPictureChangesRecognition(){
  EditDocument doc(canvasImage());EditorWindow window(doc);auto& text=window.text();
  text.setRunner([](const QImage& input,const textjob::Options&,Error&,TextJob::Cancel){
   TextResult result;
   if(input.pixelColor(200,130)==Qt::green){
    result.text="jane@example.com";result.lineTops={120};
    result.words={{result.text,QRect(120,120,160,20),98}};result.candidates=result.words;
   }
   return result;
  });
  const auto read=[&]{text.start();return putgd::test::waitFor([&]{return text.state()=="completed";});};
  const auto invalidated=[&]{
   const auto before=text.revision();text.documentChanged();
   return before!=text.revision()&&!text.identity()&&text.allText().isEmpty()&&text.candidates().isEmpty();
  };
  QVERIFY(read());QVERIFY(text.allText().isEmpty());
  QImage layer(180,60,QImage::Format_RGB32);layer.fill(Qt::green);
  const auto id=doc.insertImage(layer);QVERIFY(invalidated());QVERIFY(read());
  QCOMPARE(text.allText(),QString("jane@example.com"));
  auto shape=*doc.find(id);shape.rect.translate(1,0);QVERIFY(doc.replace(shape));QVERIFY(invalidated());
  QVERIFY(read());shape.rect.setWidth(185);QVERIFY(doc.replace(shape));QVERIFY(invalidated());
  QVERIFY(read());QVERIFY(doc.remove(id));QVERIFY(invalidated());
  QVERIFY(read());QVERIFY(text.allText().isEmpty());
  QVERIFY(doc.undo());QVERIFY(invalidated());QVERIFY(doc.redo());QVERIFY(invalidated());QVERIFY(doc.undo());QVERIFY(invalidated());
  bool answered=false;Error error;
  window.quickRedact({"email"},[&](Error e,QJsonObject){error=e;answered=true;});
  QVERIFY(putgd::test::waitFor([&]{return answered;}));QVERIFY2(!error,qPrintable(error.message));
  QCOMPARE(doc.shapes().last().kind,Shape::Kind::Redact);
  QCOMPARE(doc.render().pixelColor(200,130),QColor(Qt::black));
  QVERIFY(read());QVERIFY(text.allText().isEmpty());
 }
 void insertedImageIsAnEditableLayer(){
  EditDocument doc(canvasImage());EditorWindow window(doc);
  QImage sticker(20,10,QImage::Format_ARGB32);sticker.fill(Qt::green);sticker.setText("Camera","Synthetic");
  QTemporaryDir root;const auto path=root.filePath("sticker.png");
  QVERIFY(sticker.save(path));
  window.text().setRunner([](const QImage&,const textjob::Options&,Error&,TextJob::Cancel){return TextResult{};});
  window.selectTool(Tool::CopyText);
  QVERIFY(putgd::test::waitFor([&]{return window.text().state()=="completed";}));
  window.insertImage({{"op","insertImage"},{"source","file"},{"path",path}});
  QVERIFY(putgd::test::waitFor([&]{return !window.insertingImage();},5000));
  QCOMPARE(window.text().state(),QString("idle"));
  QCOMPARE(doc.shapes().size(),1);
  const auto layer=doc.shapes().first();
  QCOMPARE(window.canvas().selected(),layer.id);
  QCOMPARE(layer.rect,QRect(190,125,20,10));
  QVERIFY(layer.image&&layer.image->textKeys().isEmpty());
  QVERIFY(window.canvas().setSelectionGeometry({25,30,80,40}));
  QCOMPARE(doc.render().pixelColor(26,31),QColor(Qt::green));
  QVERIFY(doc.undo());QCOMPARE(doc.shapes().first().rect,layer.rect);
  QVERIFY(doc.redo());QVERIFY(doc.shapes().first().image==layer.image);
  Shape cover;cover.kind=Shape::Kind::Redact;cover.rect={25,30,15,20};doc.add(cover);
  const auto reopened=QImage::fromData(doc.snapshotForExport().exportPng());
  QCOMPARE(reopened.pixelColor(26,31),QColor(Qt::black));
  QCOMPARE(reopened.pixelColor(45,31),QColor(Qt::green));
  QVERIFY(reopened.textKeys().isEmpty());
 }
 void resizedLayerCannotSampleAcrossRedaction(){
  const auto output=[](QColor hidden,bool redactFirst){
   EditDocument doc(canvasImage());
   Shape cover;cover.kind=Shape::Kind::Redact;cover.rect={60,30,20,20};
   QImage sticker(4,2,QImage::Format_RGB32);sticker.fill(Qt::green);
   sticker.setPixelColor(2,0,hidden);sticker.setPixelColor(2,1,hidden);
   if(redactFirst)doc.add(cover);
   const auto id=doc.insertImage(sticker);
   auto layer=*doc.find(id);layer.rect={20,30,80,20};doc.replace(layer);
   if(!redactFirst)doc.add(cover);
   return doc.snapshotForExport().exportPng();
  };
  const auto a=output(Qt::blue,true),b=output(Qt::red,false);
  QVERIFY(!a.isEmpty());QCOMPARE(a,b);
  QCOMPARE(QImage::fromData(a).pixelColor(30,40),QColor(Qt::green));
 }
 void keyboardContractNeverUploadsOnPlainEnter(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  QSignalSpy uploads(&window,&EditorWindow::uploadRequested);
  // Plain Enter is never an upload shortcut.
  for(auto* shortcut:window.findChildren<QShortcut*>())QVERIFY(shortcut->key()!=QKeySequence(Qt::Key_Return));
  window.activateWindow();window.canvas().setFocus();
  QTest::keyClick(&window.canvas(),Qt::Key_C);QCOMPARE(window.canvas().tool(),Tool::Crop);
  QTest::keyClick(&window.canvas(),Qt::Key_Return);QCOMPARE(uploads.size(),0);QCOMPARE(window.canvas().tool(),Tool::Select);
  QTest::keyClick(&window.canvas(),Qt::Key_T);QCOMPARE(window.canvas().tool(),Tool::Text);
  QTest::mouseClick(&window.canvas(),Qt::LeftButton,{},window.canvas().rect().center());
  auto* text=window.canvas().findChild<QLineEdit*>("annotationText");QVERIFY(text);QVERIFY(text->isVisible());
  QTest::keyClicks(text,"Ready");
  QTest::keyClick(text,Qt::Key_Return);QCOMPARE(uploads.size(),0);QCOMPARE(doc.shapes().size(),1);QCOMPARE(doc.shapes().first().text,QString("Ready"));
  QTest::keyClick(&window,Qt::Key_Return,Qt::ControlModifier);QCOMPARE(uploads.size(),1);
 }
 // A crop drawn but not yet applied is applied before Upload exports the image.
 void uploadFinishesThePendingCrop(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  QString code,message;window.viewCommand({{"action","tool"},{"tool","crop"}},code,message);
  window.viewCommand({{"action","geometry"},{"rect",QJsonArray{25,35,30,20}}},code,message);QVERIFY2(code.isEmpty(),qPrintable(message));
  QVERIFY(window.canvas().cropPending());QCOMPARE(doc.crop(),doc.imageRect());
  QSignalSpy uploads(&window,&EditorWindow::uploadRequested);window.findChild<QPushButton*>("editorUpload")->click();
  QCOMPARE(uploads.size(),1);QCOMPARE(doc.crop(),QRect(25,35,30,20));
 }
 // Save Copy, from the window or an agent, writes the crop that was drawn but not applied.
 void saveCopyFinishesThePendingCropLikeUpload(){
  qputenv("PUTGD_FILE_DIALOG","fallback");auto restore=qScopeGuard([]{qunsetenv("PUTGD_FILE_DIALOG");});
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  QString code,message;window.viewCommand({{"action","tool"},{"tool","crop"}},code,message);
  window.viewCommand({{"action","geometry"},{"rect",QJsonArray{20,30,200,100}}},code,message);QVERIFY2(code.isEmpty(),qPrintable(message));
  QVERIFY(window.canvas().cropPending());QVERIFY(window.saveCopy());
  QTemporaryDir dir;const auto path=dir.filePath("copy.png");
  QFileDialog* chooser=nullptr;PUTGD_TRY_VERIFY((chooser=window.fileDialog().fallbackDialog())&&chooser->isVisible());
  chooser->selectFile(path);QMetaObject::invokeMethod(chooser,"accept");
  PUTGD_TRY_VERIFY(QFileInfo::exists(path));PUTGD_TRY_VERIFY(!window.savingCopy());QCOMPARE(QImageReader(path).size(),QSize(200,100));
  window.viewCommand({{"action","tool"},{"tool","crop"}},code,message);window.viewCommand({{"action","geometry"},{"rect",QJsonArray{20,30,50,40}}},code,message);
  QString reason;const auto png=writeCopy(window,dir.filePath("second.png"),reason);QVERIFY2(!png.isEmpty(),qPrintable(reason));
  QCOMPARE(QImage::fromData(png,"PNG").size(),QSize(50,40));
 }
 // #1898: the sensitive text prompt offers Redact and upload (the default, one step), Open in editor, Upload anyway
 // and Cancel, each choosing its own decision once; a variant drops only what it can't do.
 void sensitivePromptOffersFourChoices(){
  SensitivePrompt::Model model;model.findings.found={{"card",1}};model.preview=canvasImage();model.destination="Upload to Project archive · Shared link";
  {
   SensitivePrompt prompt(model);prompt.show();QVERIFY(putgd::test::waitForWindowExposed(&prompt));
   QCOMPARE(prompt.choices(),(QStringList{"redact_upload","edit","upload","cancel"}));
   QSignalSpy chosen(&prompt,&SensitivePrompt::chosen);
   // Return takes the default, Redact and upload; a second choice is refused.
   prompt.activateWindow();QTest::keyClick(&prompt,Qt::Key_Return);
   QCOMPARE(chosen.size(),1);QCOMPARE(chosen.first().first().toString(),QString("redact_upload"));QVERIFY(!prompt.choose("upload"));
  }
  {
   SensitivePrompt prompt(model);QSignalSpy chosen(&prompt,&SensitivePrompt::chosen);
   prompt.findChild<QPushButton*>("sensitiveEdit")->click();QCOMPARE(chosen.first().first().toString(),QString("edit"));
  }
  {
   // A file of a larger selection: no editor, but Redact and upload still covers this file.
   auto files=model;files.editAllowed=false;files.file="File 2 of 3: receipt.png";SensitivePrompt prompt(files);
   QCOMPARE(prompt.choices(),(QStringList{"redact_upload","upload","cancel"}));QVERIFY(!prompt.findChild<QPushButton*>("sensitiveEdit"));
  }
  {
   // A check that couldn't finish and found nothing has nothing to cover in one step.
   auto partial=model;partial.findings.found={};partial.findings.complete=false;partial.findings.reason="truncated";SensitivePrompt prompt(partial);
   QCOMPARE(prompt.choices(),(QStringList{"edit","upload","cancel"}));QVERIFY(!prompt.choose("redact_upload"));
  }
 }
 // An edited PNG over its destination's limit: Upload hands nothing off, offers only saved destinations that take it,
 // refuses one that can't, and choosing an alternative reports it and uploads there.
 void overLimitImageOffersADestinationThatTakesIt(){
  constexpr qint64 mib=1024*1024;
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  window.setDestination("Upload to Catbox · Shared link","Catbox","share",true);
  const auto rules=[](qint64 maximum){return QJsonObject{{"maximumObjectBytes",double(maximum)}};};
  window.setUploadChoices({{"profileId","cat"},{"label","Catbox"},{"fileRules",rules(20*mib)},{"alternatives",QJsonArray{
   QJsonObject{{"profileId","lit"},{"label","Litterbox"},{"fileRules",rules(1024*mib)},{"summary","Upload to Litterbox · Shared link"},{"sharingMode","share"},{"links",true}},
   QJsonObject{{"profileId","tiny"},{"label","Tiny"},{"fileRules",rules(mib)},{"summary","Upload to Tiny"},{"sharingMode","share"}}}}});
  QVERIFY(window.uploadState()["warning"].isNull());QVERIFY(!window.uploadState()["switcherShown"].toBool());
  QVERIFY(!window.uploadProblem(5*mib));
  const auto problem=window.uploadProblem(30*mib);QCOMPARE(problem.code,QString("destination_object_too_large"));
  QSignalSpy chosen(&window,&EditorWindow::destinationChosen),uploads(&window,&EditorWindow::uploadRequested);
  window.showUploadRefused(problem,30*mib);
  auto state=window.uploadState();
  QVERIFY(!state["warning"].toString().isEmpty());
  QCOMPARE(state["bytes"].toDouble(),double(30*mib));
  QVERIFY(state["switcherShown"].toBool());
  auto* choice=window.findChild<QComboBox*>("editorDestinationChoice");QVERIFY(choice&&choice->isVisible());
  QCOMPARE(choice->count(),2);QCOMPARE(choice->itemData(1).toString(),QString("lit")); // Tiny can't take 30 MB
  QString refusal;QVERIFY(!window.chooseDestination("tiny",&refusal));QVERIFY(!refusal.isEmpty());
  // Upload to Litterbox instead: chosen, reported, and Upload goes now.
  window.findChild<QPushButton*>("editorUploadInstead")->click();
  QCOMPARE(chosen.size(),1);QCOMPARE(chosen[0][0].toString(),QString("lit"));QCOMPARE(uploads.size(),1);
  state=window.uploadState();QCOMPARE(state["profileId"].toString(),QString("lit"));QVERIFY(state["warning"].isNull());
  QVERIFY(!window.uploadProblem(30*mib));
  // Back to the capture's own destination.
  QVERIFY(window.chooseDestination({},&refusal));QCOMPARE(chosen.size(),2);QCOMPARE(chosen[1][0].toString(),QString());
  QCOMPARE(window.uploadState()["profileId"].toString(),QString("cat"));
 }
 // #3823: when Local only has archiving turned off (sharingMode "none"), hide the primary submit button
 // and refuse Ctrl+Enter submit; TooLargePrompt also refuses submit when no output is enabled.
 void primaryButtonHiddenWhenNoOutputEnabledAndFollowsChanges(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  auto* primary=window.findChild<QPushButton*>("editorUpload");
  auto* saveCopy=window.findChild<QPushButton*>("editorSaveCopy");
  QVERIFY(primary&&saveCopy);
  const QString noOutput=QStringLiteral("No output enabled · Save a copy is available");
  window.setDestination(noOutput,"local","none",false);
  QVERIFY(!primary->isVisibleTo(&window));
  QVERIFY(saveCopy->isVisibleTo(&window)&&saveCopy->isEnabled());
  QVERIFY(window.viewState()["uploadLabel"].isNull());
  QSignalSpy uploads(&window,&EditorWindow::uploadRequested);
  window.activateWindow();window.canvas().setFocus();QCoreApplication::processEvents();
  QTest::keyClick(&window.canvas(),Qt::Key_Return,Qt::ControlModifier);
  QCOMPARE(uploads.size(),0);
  window.allowClose();window.close();
  // TooLargePrompt hides submit and refuses upload when no output is enabled.
  TooLargePrompt::Model tooLargeModel;tooLargeModel.width=1600;tooLargeModel.height=22400;tooLargeModel.limitPixels=24000000;
  tooLargeModel.destination=noOutput;tooLargeModel.uploads=false;tooLargeModel.canSubmit=false;
  TooLargePrompt prompt(tooLargeModel);prompt.show();QVERIFY(putgd::test::waitForWindowExposed(&prompt));
  auto* promptUpload=prompt.findChild<QPushButton*>("tooLargeUpload");
  auto* promptSave=prompt.findChild<QPushButton*>("tooLargeSaveCopy");
  QVERIFY(promptUpload&&promptSave);
  QVERIFY(!promptUpload->isVisibleTo(&prompt));
  QVERIFY(promptSave->isVisibleTo(&prompt));
  QVERIFY(!prompt.choose("upload"));
  QCOMPARE(prompt.state()["choices"].toArray(),QJsonArray({"saveCopy","cancel"}));
  prompt.close();
 }
 void writeCopyHandlesReadOnlyDestinationAndProducesLosslessPng(){
  QImage photo(320,200,QImage::Format_RGB32);
  for(int y=0;y<200;++y){
   auto* row=reinterpret_cast<QRgb*>(photo.scanLine(y));
   for(int x=0;x<320;++x)row[x]=qRgb((x*3+y)&255,(x+y*5)&255,((x^y)+40)&255);
  }
  EditDocument doc(photo);
  Shape redact;redact.kind=Shape::Kind::Redact;redact.rect=QRect(20,20,80,40);doc.add(redact);
  EditorWindow window(doc);
  QTemporaryDir root;QVERIFY(root.isValid());
  // 1. Valid destination saves exact lossless sanitized PNG matching EditDocument::exportPng().
  const QString okPath=root.filePath("saved-photo.png");
  QString reason;
  const QByteArray saved=writeCopy(window,okPath,reason);
  QVERIFY2(!saved.isEmpty(),qPrintable(reason));
  QVERIFY(!inspectSanitizedPng(saved));
  QCOMPARE(QImage::fromData(saved,"PNG").convertToFormat(QImage::Format_RGB32),doc.render());
  QFile disk(okPath);QVERIFY(disk.open(QIODevice::ReadOnly));QCOMPARE(disk.readAll(),saved);
  // 2. Missing parent directory fails cleanly and leaves window usable.
  reason.clear();
  QVERIFY(writeCopy(window,root.filePath("no-such-dir/copy.png"),reason).isEmpty());
  QVERIFY(!reason.isEmpty());
  QCOMPARE(window.viewState()["lastSave"].toObject()["status"].toString(),QString("failed"));
  QVERIFY(!window.savingCopy());
#ifdef Q_OS_UNIX
  // 3. Read-only destination directory fails cleanly (when not running as root).
  if(::geteuid()!=0){
   const QString roDir=root.filePath("readonly");
   QVERIFY(QDir().mkdir(roDir));
   QCOMPARE(::chmod(QFile::encodeName(roDir).constData(),0500),0);
   auto restore=qScopeGuard([&]{::chmod(QFile::encodeName(roDir).constData(),0700);});
   reason.clear();
   QVERIFY(writeCopy(window,roDir+"/blocked.png",reason).isEmpty());
   QVERIFY(!reason.isEmpty());
   QCOMPARE(window.viewState()["lastSave"].toObject()["status"].toString(),QString("failed"));
   QVERIFY(!window.savingCopy());
  }
#endif
  // 4. Subsequent valid save after failures still succeeds.
  reason.clear();
  const QByteArray recovered=writeCopy(window,root.filePath("after-error.png"),reason);
  QVERIFY2(!recovered.isEmpty(),qPrintable(reason));
  QCOMPARE(recovered,saved);
 }
 // Redaction edge sanitization under fitted and fractional pan: secret variants must be bit-identical.
 void editorCanvasCachePixelEquivalenceAndInvalidation(){
  QImage base(1600,900,QImage::Format_RGB32);base.fill(QColor(0xf4,0xf6,0xf8));
  const QRect redactBox(341,203,277,139);
  Shape redact;redact.kind=Shape::Kind::Redact;redact.rect=redactBox;
  QImage secA=base.copy(),secB=base.copy();
  {QPainter p(&secA);p.fillRect(redactBox,Qt::red);}
  {QPainter p(&secB);p.fillRect(redactBox,Qt::cyan);}
  EditDocument docA(secA),docB(secB);
  docA.add(redact);docB.add(redact);
  EditorCanvas canvasA(docA),canvasB(docB);
  canvasA.resize(521,361);canvasB.resize(521,361);
  auto grab=[](EditorCanvas& targetCanvas,qreal dpr){
   QImage out(int(std::lround(targetCanvas.width()*dpr)),int(std::lround(targetCanvas.height()*dpr)),QImage::Format_RGB32);
   out.setDevicePixelRatio(dpr);
   targetCanvas.render(&out);
   return out;
  };
  for(const qreal dpr:{1.0,1.5}){
   canvasA.fit();canvasB.fit();
   QCOMPARE(grab(canvasA,dpr),grab(canvasB,dpr));
   const double panZoom=std::min(0.6,0.75/dpr);
   canvasA.setZoom(panZoom);canvasB.setZoom(panZoom);
   grab(canvasA,dpr);grab(canvasB,dpr);
   canvasA.panBy(QPointF(-25.25,-10.25));canvasB.panBy(QPointF(-25.25,-10.25));
   QCOMPARE(grab(canvasA,dpr),grab(canvasB,dpr));
   QCOMPARE(grab(canvasA,dpr),grab(canvasB,dpr));
  }
 }
};
QTEST_MAIN(EditorWindowTest)
#include "test_editor_window.moc"

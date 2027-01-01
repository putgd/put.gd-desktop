// The editor window never uploads without an explicit action, and uploads what the user cropped to.
#include "Announcements.h"
#include "ui/EditorWindow.h"
#include "putgd/strings/editor.h"
#include "ui/SensitivePrompt.h"
#include "ui/TooLargePrompt.h"
#include "core/PaddleModel.h"
#include "core/SanitizedPng.h"
#include "ui/FileDialog.h"
#include "ui/ScreenFit.h"
#include "ui/Theme.h"
#include "ui/Ui.h"
#include "ui/RoundedBox.h"
#include "ui/BlurRadius.h"
#include "editor/EditorCommands.h"
#include "platform/HostOpen.h"
#include <QApplication>
#include <QPainter>
#include <QResizeEvent>
#include <QAccessible>
#ifdef Q_OS_LINUX
#include <QDBusConnection>
#include <QDBusMessage>
#endif
#include <algorithm>
#include <cmath>
#include <vector>
#include <QBuffer>
#include <QClipboard>
#include <QColorDialog>
#include <QComboBox>
#include <QFileDialog>
#include <QFontDatabase>
#include <QImageReader>
#include <QImageWriter>
#include <QtEndian>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QMenu>
#include <QGridLayout>
#include <QVBoxLayout>
#include <QRegularExpression>
#include <tuple>
#include <QScopeGuard>
#include <QScrollArea>
#include <QTemporaryDir>
#include <QLineEdit>
#include <QPushButton>
#include <QShortcut>
#include <QToolButton>
#include <QSpinBox>
#include <QSplitter>
#include <QSlider>
#include <QProgressBar>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStyleOptionSlider>
#include <QStyleOptionComboBox>
#include <QStyleOptionFrame>
#include <QTimer>
#include <QFontComboBox>
#include <QSignalSpy>
#include <cstdlib>
#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <QTest>
#include <QWheelEvent>
#include "fixtures/Waits.h"
#include "fixtures/WheelProbe.h"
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
 void magnifierCanBePlacedAndResizedByKeyboard(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1060,720);window.show();
  QVERIFY(putgd::test::waitForWindowExposed(&window));
  auto& canvas=window.canvas();window.activateWindow();canvas.setFocus();
  QTest::keyClick(&canvas,Qt::Key_M);QCOMPARE(canvas.tool(),Tool::Magnifier);
  QTest::keyClick(&canvas,Qt::Key_Insert);
  QCOMPARE(doc.shapes().size(),1);
  const auto lens=doc.shapes().first();
  QVERIFY(lens.roundLens());QCOMPARE(lens.lens.zoom,2);QCOMPARE(lens.rect.size(),QSize(130,130));
  QTest::keyClick(&canvas,Qt::Key_Right);
  QTest::keyClick(&canvas,Qt::Key_Right,Qt::ShiftModifier);
  QCOMPARE(doc.shapes().first().rect,QRect(lens.rect.topLeft()+QPoint(1,0),QSize(131,131)));
  QString code,message;
  window.viewCommand({{"action","magnifier"},{"style","rectangle"},{"zoom",4}},code,message);
  QVERIFY2(code.isEmpty(),qPrintable(message));
  const auto fields=Commands::shapeJson(doc.shapes().first());
  QCOMPARE(fields["zoom"].toInt(),4);QCOMPARE(fields["style"].toString(),QString("rectangle"));
  QVERIFY(doc.undo());QVERIFY(doc.shapes().first().roundLens());QCOMPARE(doc.shapes().first().lens.zoom,2);
  QVERIFY(doc.redo());QVERIFY(canvas.setSelectionGeometry({20,30,150,100}));
  QCOMPARE(doc.shapes().first().rect,QRect(20,30,150,100));
  QJsonArray ids;
  const auto change=[&](int zoom){
   return Commands::apply(doc,{QJsonObject{{"op","update"},{"shapeId",double(lens.id)},{"shape",QJsonObject{{"style","round"},{"zoom",zoom}}}}},ids,code,message);
  };
  QVERIFY(!change(9));QVERIFY(change(8));
  QCOMPARE(doc.shapes().first().rect,QRect(45,30,100,100));
 }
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
 void drawingAMagnifierOrRedactionKeepsTheOtherInPlace(){
  for(bool redactFirst:{false,true}){
   EditDocument doc(canvasImage());
   Shape original;original.kind=redactFirst?Shape::Kind::Redact:Shape::Kind::Magnifier;
   original.rect={140,70,120,120};
   const auto id=doc.add(original);
   EditorCanvas canvas(doc);canvas.resize(doc.size());canvas.actualSize();
   canvas.setTool(redactFirst?Tool::Magnifier:Tool::Redact);
   QTest::mousePress(&canvas,Qt::LeftButton,{},QPoint(180,110));
   QTest::mouseMove(&canvas,QPoint(220,150));
   QTest::mouseRelease(&canvas,Qt::LeftButton,{},QPoint(220,150));
   QCOMPARE(doc.shapes().size(),2);
   QCOMPARE(doc.find(id)->rect,original.rect);
   QCOMPARE(doc.shapes().last().kind,redactFirst?Shape::Kind::Magnifier:Shape::Kind::Redact);
   QCOMPARE(doc.render().pixelColor(200,130),QColor(Qt::black));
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
 void speechBubbleHasAnIndependentTail(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1060,720);window.show();
  QVERIFY(putgd::test::waitForWindowExposed(&window));
  auto& canvas=window.canvas();window.activateWindow();canvas.setFocus();
  QTest::keyClick(&canvas,Qt::Key_Q);QCOMPARE(canvas.tool(),Tool::Bubble);
  QTest::keyClick(&canvas,Qt::Key_Insert);
  auto* edit=canvas.findChild<QLineEdit*>("annotationText");QVERIFY(edit);
  QTest::keyClicks(edit,"Here");QTest::keyClick(edit,Qt::Key_Return);
  QCOMPARE(doc.shapes().size(),1);
  const auto before=doc.shapes().first();
  QCOMPARE(before.kind,Shape::Kind::Bubble);QVERIFY(!before.rect.contains(before.to));
  canvas.fit();
  const auto start=(QRectF(canvas.rect()).center()+QPointF(before.to-QPoint(200,130))*canvas.zoom()).toPoint();
  const auto end=start+QPoint(40,0);
  QTest::mousePress(&canvas,Qt::LeftButton,{},start);
  QTest::mouseMove(&canvas,end);
  QTest::mouseRelease(&canvas,Qt::LeftButton,{},end);
  const auto aimed=doc.shapes().first();
  QVERIFY(aimed.to.x()>before.to.x());QCOMPARE(aimed.rect,before.rect);
  QVERIFY(doc.undo());QCOMPARE(doc.shapes().first().to,before.to);
  QVERIFY(doc.redo());QCOMPARE(doc.shapes().first().to,aimed.to);
  QTest::keyClick(&canvas,Qt::Key_Right);
  QCOMPARE(doc.shapes().first().to,aimed.to+QPoint(1,0));
  QTest::keyClick(&canvas,Qt::Key_Right,Qt::ShiftModifier);
  QCOMPARE(doc.shapes().first().fontPixels,aimed.fontPixels+1);
  QJsonArray ids;QString code,message;
  auto change=[&](QPoint tip){
   const QJsonObject fields{{"tail",QJsonArray{tip.x(),tip.y()}}};
   return Commands::apply(doc,{QJsonObject{{"op","update"},{"shapeId",double(aimed.id)},{"shape",fields}}},ids,code,message);
  };
  const int x=doc.shapes().first().rect.center().x();
  QVERIFY(!change({-1,0}));QVERIFY(change({x,245}));
  const auto json=Commands::shapeJson(doc.shapes().first());
  QCOMPARE(json["kind"].toString(),QString("bubble"));QCOMPARE(json["tail"].toArray(),QJsonArray({x,245}));
  const auto png=QImage::fromData(doc.snapshotForExport().exportPng());
  QVERIFY(!png.isNull());QCOMPARE(png,doc.render().convertToFormat(png.format()));
  QVERIFY(png.pixelColor(x,225)!=doc.base().pixelColor(x,225));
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
 void insertedPictureUnderMarks(){
  EditDocument doc(canvasImage());
  Shape blur;blur.kind=Shape::Kind::Blur;blur.rect={180,110,40,40};
  const auto mark=doc.add(blur);
  QImage layer(200,120,QImage::Format_RGB32);layer.fill(Qt::green);
  QVERIFY(doc.insertImage(layer));
  QVERIFY(doc.setCrop({150,80,140,100}));
  // Highlight looks beyond the crop to identify the background at its edge.
  QCOMPARE(doc.analysisSource().pixelColor(149,130),QColor(Qt::green));
  QVERIFY(doc.setCrop(doc.imageRect()));
  EditorCanvas canvas(doc);canvas.resize(400,260);canvas.actualSize();canvas.setTool(Tool::Arrow);
  QTest::mouseClick(&canvas,Qt::LeftButton,{},QPoint(200,130));
  QCOMPARE(canvas.selected(),mark);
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
 void photoStylesOnlyAffectNewMarks(){
  EditDocument doc(canvasImage());EditorWindow window(doc);
  window.setAnnotationDefaults({{"step",QJsonObject{{"color","#228844"},{"size",52}}},
                                {"arrow",QJsonObject{{"color","#0066cc"},{"size",7}}},
                                {"blur",QJsonObject{{"size",24},{"pixelate",true}}}});
  window.selectTool(Tool::Step);
  QVERIFY(window.canvas().placeMark());
  QCOMPARE(doc.shapes().last().number,1);
  QCOMPARE(doc.shapes().last().rect.width(),52);
  QCOMPARE(doc.shapes().last().color,QColor("#228844"));
  const auto first=doc.render();
  window.selectTool(Tool::Arrow);
  QCOMPARE(doc.render(),first);
  window.canvas().select(doc.shapes().first().id);
  window.findChild<QToolButton*>("colorSwatchBlue")->click();
  window.canvas().select(0);
  QCOMPARE(window.canvas().style().color,QColor("#0066cc"));
  QCOMPARE(window.canvas().style().width,7);
  QVERIFY(doc.undo());
  window.canvas().select(doc.shapes().first().id);
  QVERIFY(window.canvas().placeMark());
  QCOMPARE(doc.shapes().last().width,7);
  QCOMPARE(doc.shapes().last().color,QColor("#0066cc"));
  const auto both=doc.render();
  QVERIFY(doc.undo());QCOMPARE(doc.render(),first);
  QVERIFY(doc.redo());QCOMPARE(doc.render(),both);
  window.selectTool(Tool::Step);
  QVERIFY(window.canvas().placeMark());
  QCOMPARE(doc.shapes().last().number,2);
  window.selectTool(Tool::Blur);
  QVERIFY(window.canvas().placeMark());
  QVERIFY(doc.shapes().last().pixelate);
  QCOMPARE(doc.shapes().last().strength,24);
  QString code,message;
  const QJsonObject arrow{{"kind","arrow"},{"from",QJsonArray{20,30}},{"to",QJsonArray{90,60}},{"color","#ffffff"}};
  window.applyCommands({QJsonObject{{"op","add"},{"shape",arrow}}},code,message);
  QVERIFY2(code.isEmpty(),qPrintable(message));
  QCOMPARE(doc.shapes().last().color,QColor(Qt::white));
  QCOMPARE(doc.shapes().last().width,7);
 }
 // #3042: sized on a large screen and shown on a 1366x768 one at 125%, the editor and its Upload button stay on it.
 void fitsTheScreenItOpensOn(){
  Ui::setScreenRoomOverride({1069,566});const auto anyScreen=qScopeGuard([]{Ui::setScreenRoomOverride({});});
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1180,820);window.show();QCOMPARE(window.size(),QSize(1069,566));
  auto* upload=window.findChild<QPushButton*>("editorUpload");QVERIFY(upload);PUTGD_TRY_VERIFY(window.rect().contains(QRect(upload->mapTo(&window,QPoint()),upload->size())));
 }
 // #3044: on a 1280x720 screen at 150% the bottom row keeps its height, and the text beside the buttons its own place.
 void bottomRowKeepsItsHeightOnASmallScreen(){
  Ui::setScreenRoomOverride({767,444});const auto anyScreen=qScopeGuard([]{Ui::setScreenRoomOverride({});});
  EditDocument doc(canvasImage());EditorWindow window(doc);window.setDestination("Project archive","Project archive","private",false);window.resize(1180,820);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));QCOMPARE(window.size(),QSize(767,444));
  const auto place=[&](const char* name){auto* widget=window.findChild<QWidget*>(name);return QRect(widget->mapTo(&window,QPoint()),widget->size());};
  const auto text=place("editorDocument");
  for(const auto* name:{"editorCopyImage","editorSaveCopy","editorCancel","editorUpload"}){
   auto* button=window.findChild<QPushButton*>(name);QVERIFY2(button&&button->isVisible(),name);
   QVERIFY2(button->height()>=button->sizeHint().height(),name);QVERIFY2(window.rect().contains(place(name)),name);QVERIFY2(!place(name).intersects(text),name);
  }
  QVERIFY(!place("editorFooter").intersects(QRect(window.canvas().mapTo(&window,QPoint()),window.canvas().size())));
 }
 // #2117: the wheel over a toolbar control changes nothing: not its value, and not the canvas
 // beside it, which pans and zooms only under the pointer.
 void toolbarControlsIgnoreTheWheel(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  QSignalSpy view(&window.canvas(),&EditorCanvas::viewChanged);
  const auto sweep=putgd::test::sweepClosedControls(&window);
  QVERIFY2(sweep.changed.isEmpty(),qPrintable(sweep.changed.join(", ")));
  for(const auto* name:{"lensShape","lensZoom","stepNumber","textFont","textSize","geometryWidth","blurStrength","blurStrengthValue"})QVERIFY2(sweep.checked.contains(name),name);
  QCOMPARE(view.size(),0);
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
 // #2857: the crop fields follow a crop drawn, moved or resized with the mouse. Stale, they put the old area
 // back over the drag as soon as one of them was changed.
 void cropFieldsFollowTheMouseAndKeepTheDrag(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  QString code,message;window.viewCommand({{"action","tool"},{"tool","crop"}},code,message);QVERIFY2(code.isEmpty(),qPrintable(message));
  auto& canvas=window.canvas();QList<QSpinBox*> fields;for(const auto* name:{"geometryX","geometryY","geometryWidth","geometryHeight"})fields<<window.findChild<QSpinBox*>(name);
  const auto shown=[&]{return QRect(fields[0]->value(),fields[1]->value(),fields[2]->value(),fields[3]->value());};
  const auto drag=[&](QPoint from,QPoint to){QTest::mousePress(&canvas,Qt::LeftButton,{},from);QTest::mouseMove(&canvas,to);QTest::mouseRelease(&canvas,Qt::LeftButton,{},to);};
  const auto center=canvas.rect().center();QCOMPARE(shown(),doc.imageRect());
  drag(center-QPoint(60,40),center+QPoint(60,40));const auto drawn=*canvas.selectionGeometry();QVERIFY(drawn!=doc.imageRect());QCOMPARE(shown(),drawn);
  drag(center,center+QPoint(20,10));const auto moved=*canvas.selectionGeometry();QVERIFY(moved!=drawn);QCOMPARE(shown(),moved);
  drag(center+QPoint(80,50),center+QPoint(50,30));const auto resized=*canvas.selectionGeometry();QVERIFY(resized.size()!=moved.size());QCOMPARE(shown(),resized);
  fields[0]->setValue(resized.x()+1);QCOMPARE(*canvas.selectionGeometry(),resized.translated(1,0));
 }
 // Round 2 (U1): switching tools while a mark is being drawn abandons the drag, and its document gesture with it.
 // Left open, the gesture would hold every later edit (Quick redact's marks among them) out of the undo history.
 void switchingToolsDuringADragEndsTheDocumentGesture(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  QString code,message;window.viewCommand({{"action","tool"},{"tool","redact"}},code,message);QVERIFY2(code.isEmpty(),qPrintable(message));
  const auto center=window.canvas().rect().center();
  QTest::mousePress(&window.canvas(),Qt::LeftButton,{},center);QTest::mouseMove(&window.canvas(),center+QPoint(60,30));
  QVERIFY(doc.inGesture()); // the half-drawn mark is a gesture of the document
  window.viewCommand({{"action","tool"},{"tool","select"}},code,message);QVERIFY2(code.isEmpty(),qPrintable(message));
  QVERIFY(!doc.inGesture());QVERIFY(doc.shapes().isEmpty()); // abandoned, not kept
  QTest::mouseRelease(&window.canvas(),Qt::LeftButton,{},center+QPoint(60,30));
  QVERIFY(!doc.inGesture());QVERIFY(doc.shapes().isEmpty());
 }
 // Round 3 (U1): a middle-button press during a left-button drag turns it into a pan; the document gesture ends with the drag.
 void middleButtonPanDuringADragEndsTheDocumentGesture(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  QString code,message;window.viewCommand({{"action","tool"},{"tool","redact"}},code,message);QVERIFY2(code.isEmpty(),qPrintable(message));
  const auto center=window.canvas().rect().center();
  QTest::mousePress(&window.canvas(),Qt::LeftButton,{},center);QTest::mouseMove(&window.canvas(),center+QPoint(60,30));
  QVERIFY(doc.inGesture());
  QTest::mousePress(&window.canvas(),Qt::MiddleButton,{},center+QPoint(60,30));
  QVERIFY(!doc.inGesture());QVERIFY(doc.shapes().isEmpty());
  QTest::mouseRelease(&window.canvas(),Qt::MiddleButton,{},center+QPoint(60,30));
  QTest::mouseRelease(&window.canvas(),Qt::LeftButton,{},center+QPoint(60,30));
  QVERIFY(!doc.inGesture());
  // The document edits normally afterwards: one undo step per change.
  QVERIFY(doc.add(Shape{})>0);QVERIFY(doc.undo());
 }
 // Round 3 (U13): while a mark is being dragged, every change an agent asks for answers editor_busy, and the drag
 // still completes normally. Without it, abandoning the drag would roll back an edit the agent was told succeeded.
 void agentChangesDuringADragAnswerBusyAndTheDragCompletes(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  QString code,message;window.viewCommand({{"action","tool"},{"tool","redact"}},code,message);QVERIFY2(code.isEmpty(),qPrintable(message));
  const auto center=window.canvas().rect().center();
  QTest::mousePress(&window.canvas(),Qt::LeftButton,{},center);QTest::mouseMove(&window.canvas(),center+QPoint(60,30));
  QVERIFY(doc.inGesture());
  const auto refused=[&](const QJsonObject& command){QString c,m;const auto result=window.applyCommands(QJsonArray{command},c,m);return c==QString("editor_busy")&&result.isEmpty();};
  const QJsonObject rect{{"kind","redact"},{"rect",QJsonArray{5,5,20,20}}};
  QVERIFY(refused({{"op","add"},{"shape",rect}}));
  QVERIFY(refused({{"op","update"},{"shapeId",1},{"shape",QJsonObject{{"rect",QJsonArray{6,6,20,20}}}}}));
  QVERIFY(refused({{"op","remove"},{"shapeId",1}}));
  QVERIFY(refused({{"op","crop"},{"rect",QJsonArray{0,0,100,100}}}));
  QVERIFY(refused({{"op","resetCrop"}}));
  QVERIFY(refused({{"op","undo"}}));
  for(const auto* action:{"removeMark","removeSuggestions","place","geometry","applyCrop","blurStyle","stepNumber","magnifier"}){
   code.clear();window.viewCommand({{"action",action}},code,message);QCOMPARE(code,QString("editor_busy"));
  }
  Error asked{"pending","",{}};window.quickRedact({"email"},[&](Error e,QJsonObject){asked=e;});QCOMPARE(asked.code,QString("editor_busy"));
  // Views that change nothing still answer.
  code.clear();window.viewCommand({{"action","zoom"},{"percent",150}},code,message);QVERIFY2(code.isEmpty(),qPrintable(code+": "+message));
  // The drag completes as if nothing had been asked: one new mark, and one undo removes it.
  QTest::mouseRelease(&window.canvas(),Qt::LeftButton,{},center+QPoint(60,30));
  QVERIFY(!doc.inGesture());QCOMPARE(doc.shapes().size(),1);
  QString c,m;QVERIFY(!window.applyCommands(QJsonArray{QJsonObject{{"op","add"},{"shape",rect}}},c,m).isEmpty());QCOMPARE(doc.shapes().size(),2);
  QVERIFY(doc.undo());QVERIFY(doc.undo());QVERIFY(doc.shapes().isEmpty());
 }
 // Round 4 (U13): an agent cannot change the selection in the middle of a drag. Selecting another shape while a pen
 // stroke was being drawn made the next pointer move read that shape's (empty) point list.
 void selectionViewsDuringAPenDragAnswerBusyAndTheStrokeCompletes(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  Shape box;box.kind=Shape::Kind::Rectangle;box.rect=QRect(5,5,40,30);const auto boxId=doc.add(box);
  QString code,message;window.viewCommand({{"action","tool"},{"tool","pen"}},code,message);QVERIFY2(code.isEmpty(),qPrintable(message));
  const auto start=window.canvas().rect().center();
  QTest::mousePress(&window.canvas(),Qt::LeftButton,{},start);QTest::mouseMove(&window.canvas(),start+QPoint(20,10));
  QVERIFY(doc.inGesture());
  const auto before=window.canvas().selected();QVERIFY(before!=boxId);
  for(const auto& params:{QJsonObject{{"action","select"},{"shapeId",double(boxId)}},QJsonObject{{"action","select"},{"shapeId",QJsonValue()}},QJsonObject{{"action","selectNext"}},QJsonObject{{"action","selectPrevious"}},QJsonObject{{"action","selectAffectedText"}}}){
   code.clear();window.viewCommand(params,code,message);QCOMPARE(code,QString("editor_busy"));
  }
  QCOMPARE(window.canvas().selected(),before); // nothing changed
  QTest::mouseMove(&window.canvas(),start+QPoint(40,25));QTest::mouseMove(&window.canvas(),start+QPoint(60,20));
  QTest::mouseRelease(&window.canvas(),Qt::LeftButton,{},start+QPoint(60,20));
  QVERIFY(!doc.inGesture());QCOMPARE(doc.shapes().size(),2);
  const auto& pen=doc.shapes().last();QCOMPARE(pen.kind,Shape::Kind::Pen);QVERIFY(pen.points.size()>=3);
  QVERIFY(doc.find(boxId)->points.isEmpty()); // the rectangle was never treated as the stroke
  QVERIFY(doc.undo());QCOMPARE(doc.shapes().size(),1); // one stroke, one undo step
 }
 // CodeRabbit 4613753548: keys that edit or change the selection wait for a pointer drag, so a nudge cannot join the drag's
 // undo step and be rolled back with it when the drag is abandoned.
 void keysDuringAPointerDragWaitForIt(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  Shape box;box.kind=Shape::Kind::Rectangle;box.rect=QRect(5,5,40,30);const auto boxId=doc.add(box);
  QString code,message;window.viewCommand({{"action","tool"},{"tool","arrow"}},code,message);QVERIFY2(code.isEmpty(),qPrintable(message));
  window.canvas().setFocus();
  const auto start=window.canvas().rect().center();
  QTest::mousePress(&window.canvas(),Qt::LeftButton,{},start);QTest::mouseMove(&window.canvas(),start+QPoint(60,30));
  QVERIFY(doc.inGesture());const auto drawing=window.canvas().selected();
  QTest::keyClick(&window.canvas(),Qt::Key_BracketLeft);QTest::keyClick(&window.canvas(),Qt::Key_Right);QTest::keyClick(&window.canvas(),Qt::Key_Delete);
  QCOMPARE(window.canvas().selected(),drawing);QCOMPARE(doc.find(boxId)->rect,QRect(5,5,40,30)); // not selected, not moved, not deleted
  // A middle-button pan then drops only the unfinished arrow.
  QTest::mousePress(&window.canvas(),Qt::MiddleButton,{},start+QPoint(60,30));
  QVERIFY(!doc.inGesture());QCOMPARE(doc.shapes().size(),1);QCOMPARE(doc.shapes().first().id,boxId);QCOMPARE(doc.shapes().first().rect,QRect(5,5,40,30));
  QTest::mouseRelease(&window.canvas(),Qt::MiddleButton,{},start+QPoint(60,30));QTest::mouseRelease(&window.canvas(),Qt::LeftButton,{},start+QPoint(60,30));
  // Keys work again once nothing is being dragged.
  window.canvas().select(boxId);QTest::keyClick(&window.canvas(),Qt::Key_Right);QCOMPARE(doc.find(boxId)->rect,QRect(6,5,40,30));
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
 // #2977: a failure is said when it shows, and said again when the same thing fails again.
 void aRepeatedFailureIsSaidAgain(){
  if(!Announcements::supported)QSKIP("Qt before 6.8 can't make announcements");
  Announcements heard;EditDocument doc(canvasImage());EditorWindow window(doc);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  window.setFailure("Synthetic failure");PUTGD_TRY_COMPARE(heard.said().count("Synthetic failure"),1);
  window.setFailure("Synthetic failure");PUTGD_TRY_COMPARE(heard.said().count("Synthetic failure"),2);
 }
 // #1898: the sensitive text prompt offers Redact and upload (the default, one step), Open in editor, Upload anyway
 // and Cancel, each choosing its own decision once; a variant drops only what it can't do.
 void sensitivePromptOffersFourChoices(){
  SensitivePrompt::Model model;model.findings.found={{"card",1}};model.preview=canvasImage();model.destination="Upload to Project archive · Shared link";
  {
   SensitivePrompt prompt(model);prompt.show();QVERIFY(putgd::test::waitForWindowExposed(&prompt));
   QCOMPARE(prompt.choices(),(QStringList{"redact_upload","edit","upload","cancel"}));
   const QStringList names{"sensitiveRedact","sensitiveEdit","sensitiveUpload","sensitiveCancel"};
   for(const auto& name:names){auto* button=prompt.findChild<QPushButton*>(name);QVERIFY2(button&&button->isVisible(),qPrintable(name));
    // Every label is whole: the fixed panel is at least as wide as each button asks.
    QVERIFY2(button->width()>=button->sizeHint().width(),qPrintable(name));
    for(const auto& other:names)if(other!=name)QVERIFY(!button->geometry().intersects(prompt.findChild<QPushButton*>(other)->geometry()));}
   QCOMPARE(prompt.state()["buttonRows"].toInt(),1);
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
   // A long name with no spaces doesn't widen the panel past the screen.
   auto files=model;files.editAllowed=false;files.file="File 2 of 3: "+QString(240,'x')+".png";files.destination="Upload to "+QString(180,'y');
   SensitivePrompt prompt(files);prompt.show();QVERIFY(putgd::test::waitForWindowExposed(&prompt));
   QVERIFY2(prompt.width()<=prompt.screen()->availableGeometry().width(),qPrintable(QString::number(prompt.width())));
   for(auto* button:prompt.findChildren<QPushButton*>())QVERIFY(button->geometry().right()<prompt.width());
  }
  {
   // A check that couldn't finish and found nothing has nothing to cover in one step.
   auto partial=model;partial.findings.found={};partial.findings.complete=false;partial.findings.reason="truncated";SensitivePrompt prompt(partial);
   QCOMPARE(prompt.choices(),(QStringList{"edit","upload","cancel"}));QVERIFY(!prompt.choose("redact_upload"));
  }
 }
 // A check PaddleOCR couldn't run says what is wrong with the model and what to do; "not available" stays for a
 // helper, sandbox or ONNX Runtime that can't run at all.
 void sensitivePromptNamesThePaddleModelProblem(){
  const auto paddle=[](const QString& reason){QJsonObject details{{"engine","paddle"}};if(!reason.isEmpty())details["reason"]=reason;return Error{"engine_unavailable","PaddleOCR",details};};
  QCOMPARE(sensitiveReasonFor(paddle("model_missing")),QString("model_missing"));
  QCOMPARE(sensitiveReasonFor(paddle("model_outdated")),QString("model_outdated"));
  QCOMPARE(sensitiveReasonFor(paddle("model_corrupt")),QString("model_corrupt"));
  QCOMPARE(sensitiveReasonFor(paddle("model_unsafe")),QString("model_unsafe"));
  QCOMPARE(sensitiveReasonFor(paddle("ort_missing")),QString("unavailable"));
  QCOMPARE(sensitiveReasonFor(paddle({})),QString("unavailable"));
  // A model reason only counts from PaddleOCR.
  QCOMPARE(sensitiveReasonFor(Error{"engine_unavailable","Tesseract",{{"reason","model_missing"}}}),QString("unavailable"));
  QCOMPARE(sensitiveReasonFor(Error{"text_helper_missing","",{}}),QString("unavailable"));
  QCOMPARE(sensitiveReasonFor(Error{"helper_sandbox_unavailable","",{}}),QString("unavailable"));
  QCOMPARE(sensitiveReasonFor(Error{"language_unavailable","",{{"engine","paddle"}}}),QString("language_missing"));
  QCOMPARE(sensitiveReasonFor(Error{"text_job_timeout","",{}}),QString("recognition_failed"));
  const QList<QPair<QString,QString>> lines{
   {"model_missing","The PaddleOCR model isn't downloaded yet. Download it in Settings → Text & redaction, or switch to Tesseract."},
   {"model_outdated","An older PaddleOCR model pack is installed. Download the updated model in Settings → Text & redaction, or switch to Tesseract."},
   {"model_corrupt","The PaddleOCR model files are incomplete or damaged. Download them again in Settings → Text & redaction, or switch to Tesseract."},
   {"model_unsafe",QStringLiteral("The PaddleOCR model folder failed safety checks. Check %1, or switch to Tesseract.").arg(paddleModel::displayDirectory())},
   {"unavailable","Text recognition is not available."}};
  for(const auto& [reason,line]:lines){
   QCOMPARE(sensitiveReasonText(reason),line);
   SensitivePrompt::Model model;model.findings.complete=false;model.findings.reason=reason;model.destination="Upload to Project archive · Shared link";
   SensitivePrompt prompt(model);auto* summary=prompt.findChild<QLabel*>("sensitiveSummary");QVERIFY(summary);
   QVERIFY2(summary->text().contains(line),qPrintable(summary->text()));
   QVERIFY2(reason=="unavailable"||!summary->text().contains("not available"),qPrintable(summary->text()));
   QCOMPARE(model.findings.json()["reason"].toString(),reason);
  }
 }
 // #2134: Not sensitive asks for a false-alarm report and leaves every choice where it was; its line says how it went,
 // and the panel grows to show it. Only offered when asked for.
 void sensitivePromptNotSensitiveKeepsTheChoices(){
  SensitivePrompt::Model model;model.findings.found={{"phone",1}};model.preview=canvasImage();model.destination="Upload to Project archive · Shared link";
  {SensitivePrompt plain(model);QVERIFY(!plain.findChild<QPushButton*>("sensitiveFalseAlarm"));QCOMPARE(plain.state()["falseAlarm"].toObject()["offered"].toBool(),false);}
  model.falseAlarmAllowed=true;
  SensitivePrompt prompt(model);prompt.show();QVERIFY(putgd::test::waitForWindowExposed(&prompt));
  auto* button=prompt.findChild<QPushButton*>("sensitiveFalseAlarm");QVERIFY(button&&button->isVisible()&&button->isEnabled());
  QCOMPARE(button->text(),QString("Not sensitive"));QVERIFY(button->width()>=button->sizeHint().width());
  QSignalSpy asked(&prompt,&SensitivePrompt::falseAlarmRequested);QSignalSpy chosen(&prompt,&SensitivePrompt::chosen);
  button->click();QCOMPARE(asked.size(),1);QCOMPARE(chosen.size(),0);
  const int before=prompt.height();
  prompt.showFalseAlarm("saving","Saving a report for diagnostics…");QVERIFY(!button->isEnabled());button->click();QCOMPARE(asked.size(),1);
  prompt.showFalseAlarm("failed","Couldn't save the report. Check free disk space and try again.");QVERIFY(button->isEnabled());
  prompt.showFalseAlarm("saved","Report saved for diagnostics.");
  auto* line=prompt.findChild<QLabel*>("sensitiveFalseAlarmLine");QVERIFY(line&&line->isVisible());QCOMPARE(line->text(),QString("Report saved for diagnostics."));
  QVERIFY(!button->isVisible());QVERIFY(prompt.height()>before);
  QCOMPARE(prompt.state()["falseAlarm"].toObject()["state"].toString(),QString("saved"));
  // Every choice is still there and still works.
  QCOMPARE(prompt.choices(),(QStringList{"redact_upload","edit","upload","cancel"}));
  for(const auto* name:{"sensitiveRedact","sensitiveEdit","sensitiveUpload","sensitiveCancel"})QVERIFY2(prompt.findChild<QPushButton*>(name)->isEnabled(),name);
  prompt.findChild<QPushButton*>("sensitiveUpload")->click();QCOMPARE(chosen.size(),1);QCOMPARE(chosen.first().first().toString(),QString("upload"));
 }
 // #2134 F2, F5: the editor's Not sensitive asks for a report from its own button, and never clips: beside Quick redact
 // where the pane has room, under it where it hasn't.
 void editorNotSensitiveButtonAsksAndFits(){
  editor::EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1180,820);window.selectTool(editor::Tool::Redact);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  auto* button=window.findChild<QPushButton*>("editorFalseAlarm");QVERIFY(button);QVERIFY(!button->isVisible());
  window.offerFalseAlarm(true);PUTGD_TRY_VERIFY(button->isVisible());
  QSignalSpy asked(&window,&EditorWindow::falseAlarmRequested);button->click();QCOMPARE(asked.size(),1);
  auto* quick=window.findChild<QToolButton*>("quickRedact");
  PUTGD_TRY_VERIFY(button->width()>=button->sizeHint().width()&&quick->width()>=quick->sizeHint().width());
  // A wide side pane: side by side on one row. The default narrow pane: stacked, Not sensitive under Quick redact,
  // neither clipped.
  const auto at=[&](QWidget* w){return QRect(w->mapTo(&window,QPoint(0,0)),w->size());};
  auto* splitter=window.findChild<QSplitter*>();QVERIFY(splitter);const auto sizes=splitter->sizes();
  splitter->setSizes({600,560});
  PUTGD_TRY_VERIFY(at(button).left()>=at(quick).right()&&std::abs(at(button).center().y()-at(quick).center().y())<at(quick).height());
  splitter->setSizes(sizes);
  PUTGD_TRY_VERIFY(at(button).top()>=at(quick).bottom()&&button->width()>=button->sizeHint().width()&&quick->width()>=quick->sizeHint().width());
  window.showFalseAlarm("saved","Report saved for diagnostics.","putgd-false-alarm-20261128T000000000Z-0123abcd");
  QCOMPARE(window.falseAlarmState()["name"].toString(),QString("putgd-false-alarm-20261128T000000000Z-0123abcd"));PUTGD_TRY_VERIFY(!button->isVisible());
  window.allowClose();window.close();
 }
 // #1941: QR codes Keys and tokens found are named by their kind, apart from the other keys, never by content.
 void sensitivePromptNamesSecretCodesByKind(){
  SensitivePrompt::Model model;model.findings.found={{"card",1},{"key",3}};model.codes={{"otp",1},{"wifi",1}};
  SensitivePrompt prompt(model);
  QCOMPARE(prompt.findChild<QLabel*>("sensitiveSummary")->text(),QString("This capture shows a card number, a key or token, a 2FA QR code and a Wi-Fi QR code. It hasn't been uploaded."));
  // What the resident is told stays kinds and counts of the categories.
  QCOMPARE(prompt.state()["found"].toObject(),(QJsonObject{{"card",1},{"key",3}}));
  auto covered=model;covered.findings.found={};covered.covered={{"key",1}};covered.codes={{"key",1}};covered.findings.complete=true;
  SensitivePrompt automatic(covered);
  QVERIFY2(automatic.findChild<QLabel*>("sensitiveSummary")->text().contains("put.gd already covered a QR code with a key."),qPrintable(automatic.findChild<QLabel*>("sensitiveSummary")->text()));
  // #3777: a payment QR code matched under card is named as a payment QR code rather than a card number.
  SensitivePrompt::Model payModel;payModel.findings.found={{"card",1}};payModel.codes={{"payment",1}};
  SensitivePrompt payPrompt(payModel);
  QCOMPARE(payPrompt.findChild<QLabel*>("sensitiveSummary")->text(),QString("This capture shows a payment QR code. It hasn't been uploaded."));
  SensitivePrompt::Model bothCards;bothCards.findings.found={{"card",2}};bothCards.codes={{"payment",1}};
  SensitivePrompt bothPrompt(bothCards);
  QCOMPARE(bothPrompt.findChild<QLabel*>("sensitiveSummary")->text(),QString("This capture shows a card number and a payment QR code. It hasn't been uploaded."));
 }
 // The upload bar names the destination and its sharing from the route's data, never from the summary's words: a
 // reworded summary still shows the destination's name and the right sharing, and a route that doesn't upload
 // shows its summary.
 void uploadBarReadsTheRouteNotTheSummary(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  auto* where=window.findChild<QLabel*>("editorDestination");auto* mode=window.findChild<QLabel*>("editorSharingMode");QVERIFY(where&&mode);
  const QList<std::tuple<QString,bool,QString>> routes{{"private",false,"Private upload"},{"private",true,"Private upload"},{"share",true,"Shared link"},{"share",false,"Upload only"},{"default",true,"Shared link"}};
  for(const auto& [sharing,links,expected]:routes){
   window.setDestination("Reworded summary",QStringLiteral("Project archive"),sharing,links);
   QCOMPARE(where->text(),QString("Project archive"));QCOMPARE(mode->text(),expected);}
  window.setDestination("Save to the local archive","local","local",false);
  QCOMPARE(where->text(),QString("Save to the local archive"));QVERIFY(mode->text().isEmpty());
 }
 // An edited PNG over its destination's limit: Upload hands nothing off, the notice says the exact size and
 // the limit, and offers the saved destination that takes it, beside a switcher listing only those; choosing
 // one reports it to the resident and the next Upload goes there.
 void overLimitImageOffersADestinationThatTakesIt(){
  constexpr qint64 mib=1024*1024;
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  window.setDestination("Upload to Catbox · Shared link","Catbox","share",true);
  const auto rules=[](qint64 maximum){return QJsonObject{{"maximumObjectBytes",double(maximum)}};};
  window.setUploadChoices({{"profileId","cat"},{"label","Catbox"},{"fileRules",rules(20*mib)},{"alternatives",QJsonArray{
   QJsonObject{{"profileId","lit"},{"label","Litterbox"},{"fileRules",rules(1024*mib)},{"summary","Upload to Litterbox · Shared link"},{"sharingMode","share"},{"links",true}},
   QJsonObject{{"profileId","tiny"},{"label","Tiny"},{"fileRules",rules(mib)},{"summary","Upload to Tiny"},{"sharingMode","share"}}}}});
  // Nothing to say until Upload has the PNG.
  QVERIFY(window.uploadState()["warning"].isNull());QVERIFY(!window.uploadState()["switcherShown"].toBool());
  QVERIFY(!window.uploadProblem(5*mib));
  const auto problem=window.uploadProblem(30*mib);QCOMPARE(problem.code,QString("destination_object_too_large"));
  QSignalSpy chosen(&window,&EditorWindow::destinationChosen),uploads(&window,&EditorWindow::uploadRequested);
  window.showUploadRefused(problem,30*mib);
  auto state=window.uploadState();
  QCOMPARE(state["warning"].toString(),QString("This image is 30 MB. Catbox accepts files up to 20 MB."));
  QCOMPARE(state["bytes"].toDouble(),double(30*mib));QCOMPARE(state["action"].toString(),QString("Upload to Litterbox instead"));
  QVERIFY(state["switcherShown"].toBool());
  auto* choice=window.findChild<QComboBox*>("editorDestinationChoice");QVERIFY(choice&&choice->isVisible());
  QCOMPARE(choice->count(),2);QCOMPARE(choice->itemData(1).toString(),QString("lit"));  // Tiny can't take 30 MB
  QString refusal;QVERIFY(!window.chooseDestination("tiny",&refusal));QVERIFY2(refusal.contains("Tiny accepts files up to 1 MB"),qPrintable(refusal));
  // Upload to Litterbox instead: chosen, reported, and Upload goes now.
  window.findChild<QPushButton*>("editorUploadInstead")->click();
  QCOMPARE(chosen.size(),1);QCOMPARE(chosen[0][0].toString(),QString("lit"));QCOMPARE(uploads.size(),1);
  state=window.uploadState();QCOMPARE(state["profileId"].toString(),QString("lit"));QVERIFY(state["warning"].isNull());
  QCOMPARE(window.findChild<QWidget*>("editorDestination")->accessibleName(),QString("Litterbox"));
  QVERIFY(!window.uploadProblem(30*mib));
  // Back to the capture's own destination.
  QVERIFY(window.chooseDestination({},&refusal));QCOMPARE(chosen.size(),2);QCOMPARE(chosen[1][0].toString(),QString());
  QCOMPARE(window.findChild<QWidget*>("editorDestination")->accessibleName(),QString("Catbox"));
 }
 // Padding is a choice of its own: another size keeps the name of the look, a preset's or the saved one's (#2887).
 void styleLookStaysWithAnotherPadding(){
  EditDocument doc(canvasImage());EditorWindow window(doc);
  auto own=CaptureStyle::preset("paper");own.color="#335577";window.setSavedStyle(own);window.selectTool(Tool::Style);
  auto* look=window.findChild<QComboBox*>("editorStyleLook");QVERIFY(look);
  for(const auto* id:{"paper","graphite","clear","saved"})for(const auto* padding:{"Large","Small"}){
   emit look->activated(look->findData(id));
   window.findChild<QToolButton*>(QStringLiteral("editorStylePadding")+QLatin1String(padding))->click();
   QCOMPARE(doc.captureStyle().padding,QString(padding).toLower());
   QCOMPARE(look->currentData().toString(),QString(id));
  }
 }
 // On Linux a drop-down's accessible name is its chosen text, so its title has to come from its label (#2962).
 void fieldsTellScreenReadersTheirTitle(){
  EditDocument doc(canvasImage());EditorWindow window(doc);
  for(const auto& [name,title]:{std::pair{"lineWidth","Line width"},{"textFont","Font"},{"editorStyleLook","Look"}}){
   auto* field=QAccessible::queryAccessibleInterface(window.findChild<QWidget*>(name));QVERIFY(field);
   const auto labels=field->relations(QAccessible::Label);QCOMPARE(labels.size(),1);
   QCOMPARE(labels[0].first->text(QAccessible::Name),QString(title));
  }
 }
 // #3747: Blur, Pixelate and Highlight on a transparent PNG must replace the
 // unblurred base pixels in the editor canvas instead of compositing over them.
 void transparentBlurAndPixelateReplaceOriginalInCanvas(){
  QImage source(240,160,QImage::Format_ARGB32);source.fill(Qt::transparent);
  // Sharp 6 px opaque white stripe on transparency (left) and uniform translucent patch (right).
  for(int y=44;y<116;++y)for(int x=57;x<63;++x)source.setPixel(x,y,qRgba(255,255,255,255));
  for(int y=44;y<116;++y)for(int x=136;x<204;++x)source.setPixel(x,y,qRgba(0,180,220,120));
  for(const bool pixelate:{false,true}){
   for(const QString& preset:{QString(),QStringLiteral("paper"),QStringLiteral("amber"),QStringLiteral("clear")}){
    EditDocument doc(source);
    if(!preset.isEmpty())QVERIFY(doc.setCaptureStyle(CaptureStyle::preset(preset)));
    Shape leftBlur;leftBlur.kind=Shape::Kind::Blur;leftBlur.pixelate=pixelate;leftBlur.strength=16;leftBlur.rect=QRect(24,36,72,88);doc.add(leftBlur);
    Shape rightBlur=leftBlur;rightBlur.rect=QRect(144,52,52,56);doc.add(rightBlur);
    EditorWindow window(doc);window.resize(900,640);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
    window.canvas().actualSize();
    QImage shown(window.canvas().size(),QImage::Format_ARGB32);shown.fill(Qt::black);
    window.canvas().render(&shown);
    // Expected: exported image composited once over the canvas well.
    const QImage exported=doc.render();
    QImage expected(exported.size(),QImage::Format_ARGB32);expected.fill(Theme::current().well);
    {QPainter p(&expected);p.drawImage(0,0,exported);}
    const auto geometry=doc.styleGeometry();
    const int pad=!preset.isEmpty()&&geometry.valid()?geometry.padding:0;
    const QPoint origin(qRound((window.canvas().width()-source.width())/2.0),qRound((window.canvas().height()-source.height())/2.0));
    // Over the sharp white stripe: blur/pixelate must not leave the unblurred stripe bleeding through.
    const QRgb stripeShown=shown.pixel(origin+QPoint(60,80));
    const QRgb stripeExpected=expected.pixel(pad+60,pad+80);
    const int stripeDiff=std::max({std::abs(qRed(stripeShown)-qRed(stripeExpected)),std::abs(qGreen(stripeShown)-qGreen(stripeExpected)),std::abs(qBlue(stripeShown)-qBlue(stripeExpected))});
    QVERIFY2(stripeDiff<=3,qPrintable(QString("pixelate=%1 preset=%2 stripe mismatch: shown=(%3,%4,%5) expected=(%6,%7,%8)")
     .arg(pixelate).arg(preset).arg(qRed(stripeShown)).arg(qGreen(stripeShown)).arg(qBlue(stripeShown))
     .arg(qRed(stripeExpected)).arg(qGreen(stripeExpected)).arg(qBlue(stripeExpected))));
    // Inside the uniform translucent patch: must not double-composite over the original alpha.
    const QRgb patchShown=shown.pixel(origin+QPoint(170,80));
    const QRgb patchExpected=expected.pixel(pad+170,pad+80);
    const int patchDiff=std::max({std::abs(qRed(patchShown)-qRed(patchExpected)),std::abs(qGreen(patchShown)-qGreen(patchExpected)),std::abs(qBlue(patchShown)-qBlue(patchExpected))});
    QVERIFY2(patchDiff<=3,qPrintable(QString("pixelate=%1 preset=%2 translucent patch mismatch: shown=(%3,%4,%5) expected=(%6,%7,%8)")
     .arg(pixelate).arg(preset).arg(qRed(patchShown)).arg(qGreen(patchShown)).arg(qBlue(patchShown))
     .arg(qRed(patchExpected)).arg(qGreen(patchExpected)).arg(qBlue(patchExpected))));
    window.allowClose();window.close();
   }
  }
  // Highlight overlapping Blur over a translucent patch must match export without double-compositing.
  EditDocument doc(source);
  Shape underBlur;underBlur.kind=Shape::Kind::Blur;underBlur.strength=16;underBlur.rect=QRect(136,44,68,72);doc.add(underBlur);
  Shape hl;hl.kind=Shape::Kind::Highlight;hl.color=QColor(250,204,21);hl.rect=QRect(144,52,52,56);doc.add(hl);
  EditorWindow window(doc);window.resize(900,640);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  window.canvas().actualSize();
  QImage shown(window.canvas().size(),QImage::Format_ARGB32);shown.fill(Qt::black);
  window.canvas().render(&shown);
  const QImage exported=doc.render();
  QImage expected(exported.size(),QImage::Format_ARGB32);expected.fill(Theme::current().well);
  {QPainter p(&expected);p.drawImage(0,0,exported);}
  const QPoint origin(qRound((window.canvas().width()-source.width())/2.0),qRound((window.canvas().height()-source.height())/2.0));
  const QRgb hlShown=shown.pixel(origin+QPoint(170,80)),hlExpected=expected.pixel(170,80);
  const int hlDiff=std::max({std::abs(qRed(hlShown)-qRed(hlExpected)),std::abs(qGreen(hlShown)-qGreen(hlExpected)),std::abs(qBlue(hlShown)-qBlue(hlExpected))});
  QVERIFY2(hlDiff<=3,qPrintable(QString("highlight+blur mismatch: shown=(%1,%2,%3) expected=(%4,%5,%6)")
   .arg(qRed(hlShown)).arg(qGreen(hlShown)).arg(qBlue(hlShown)).arg(qRed(hlExpected)).arg(qGreen(hlExpected)).arg(qBlue(hlExpected))));
  window.allowClose();window.close();
  // Opaque ARGB32 image at fractional zoom and 1.5x DPR: opaque tiles skip clearing and leave no dark seam.
  QImage opaqueWhite(240,160,QImage::Format_ARGB32);opaqueWhite.fill(Qt::white);
  EditDocument opaqueDoc(opaqueWhite);
  Shape opaqueBlur;opaqueBlur.kind=Shape::Kind::Blur;opaqueBlur.strength=16;opaqueBlur.rect=QRect(33,27,91,73);opaqueDoc.add(opaqueBlur);
  EditorWindow opaqueWindow(opaqueDoc);opaqueWindow.resize(900,640);opaqueWindow.show();QVERIFY(putgd::test::waitForWindowExposed(&opaqueWindow));
  for(const double dpr:{1.0,1.5}){
   for(const double zoom:{0.5,0.67,0.75,1.33}){
    opaqueWindow.canvas().setZoom(zoom);
    QImage frame(QSize(qRound(opaqueWindow.canvas().width()*dpr),qRound(opaqueWindow.canvas().height()*dpr)),QImage::Format_ARGB32);
    frame.setDevicePixelRatio(dpr);frame.fill(Qt::black);
    opaqueWindow.canvas().render(&frame);
    const int left=qRound(((opaqueWindow.canvas().width()-opaqueWhite.width()*zoom)/2.0)*dpr)+3;
    const int top=qRound(((opaqueWindow.canvas().height()-opaqueWhite.height()*zoom)/2.0)*dpr)+3;
    const int right=left+int(opaqueWhite.width()*zoom*dpr)-6;
    const int bottom=top+int(opaqueWhite.height()*zoom*dpr)-6;
    for(int y=top;y<bottom;++y)for(int x=left;x<right;++x){
     const QRgb p=frame.pixel(x,y);
     QVERIFY2(qRed(p)>=250&&qGreen(p)>=250&&qBlue(p)>=250,qPrintable(QString("dpr=%1 zoom=%2 dark seam at (%3,%4): (%5,%6,%7)")
      .arg(dpr).arg(zoom).arg(x).arg(y).arg(qRed(p)).arg(qGreen(p)).arg(qBlue(p))));
    }
   }
  }
  opaqueWindow.allowClose();opaqueWindow.close();
 }
 // #3750: on a local-only route the primary button says "Keep in archive" (matching Too large to edit),
 // with its icon, tooltip and accessible name in agreement, and updates when the destination changes live.
 void primaryButtonFollowsLocalOnlyAndDestinationChanges(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  auto* primary=window.findChild<QPushButton*>("editorUpload");QVERIFY(primary);
  auto accessibleName=[&]{auto* iface=QAccessible::queryAccessibleInterface(primary);return iface?iface->text(QAccessible::Name):QString();};
  // Upload route: Upload label, icon, accessible name and upload tooltip.
  window.setDestination("Upload to Project archive · Shared link","Project archive","share",true);
  QCOMPARE(primary->text(),QString("Upload"));
  QCOMPARE(primary->accessibleName(),QString("Upload"));
  QCOMPARE(accessibleName(),QString("Upload"));
  QCOMPARE(primary->toolTip(),QString("Upload edited image to Project archive with a shared link (Ctrl+Enter)"));
  QCOMPARE(primary->accessibleDescription(),primary->toolTip());
  QCOMPARE(window.viewState()["uploadLabel"].toString(),QString("Upload"));
  const QImage uploadIcon=primary->icon().pixmap(20,20).toImage();
  // Switch to Local only while the editor is open.
  window.setDestination("Save to the local archive","local","local",false);
  QCOMPARE(primary->text(),QString("Keep in archive"));
  QCOMPARE(primary->accessibleName(),QString("Keep in archive"));
  QCOMPARE(accessibleName(),QString("Keep in archive"));
  QCOMPARE(primary->toolTip(),QString("Save to the local archive (Ctrl+Enter)"));
  QCOMPARE(primary->accessibleDescription(),primary->toolTip());
  QCOMPARE(window.viewState()["uploadLabel"].toString(),QString("Keep in archive"));
  QVERIFY(!primary->toolTip().contains("Upload",Qt::CaseInsensitive));
  QVERIFY(primary->icon().pixmap(20,20).toImage()!=uploadIcon);
  PUTGD_TRY_VERIFY(primary->width()>=primary->sizeHint().width());
  // Local only with an empty summary still gives a local-only tooltip.
  window.setDestination("","local","local",false);
  QCOMPARE(primary->text(),QString("Keep in archive"));
  QCOMPARE(primary->accessibleName(),QString("Keep in archive"));
  QCOMPARE(primary->toolTip(),QString("Keep edited image in the local archive (Ctrl+Enter)"));
  QCOMPARE(primary->accessibleDescription(),primary->toolTip());
  // Switch back to an upload destination (private upload).
  window.setDestination("Upload to Backup · Private upload","Backup","private",false);
  QCOMPARE(primary->text(),QString("Upload"));
  QCOMPARE(primary->accessibleName(),QString("Upload"));
  QCOMPARE(accessibleName(),QString("Upload"));
  QCOMPARE(primary->toolTip(),QString("Upload edited image to Backup as a private upload (Ctrl+Enter)"));
  QCOMPARE(primary->accessibleDescription(),primary->toolTip());
  QCOMPARE(window.viewState()["uploadLabel"].toString(),QString("Upload"));
  QCOMPARE(primary->icon().pixmap(20,20).toImage(),uploadIcon);
  // Changing destination via the switcher also updates button text, tooltip and accessible name.
  window.setDestination("Save to the local archive","local","local",false);
  window.setUploadChoices({{"profileId","local"},{"label","local"},{"fileRules",QJsonObject{}},{"alternatives",QJsonArray{
   QJsonObject{{"profileId","cat"},{"label","Catbox"},{"fileRules",QJsonObject{}},{"summary","Upload to Catbox · Shared link"},{"sharingMode","share"},{"links",true}}}}});
  QString refusal;
  QVERIFY(window.chooseDestination("cat",&refusal));
  QCOMPARE(primary->text(),QString("Upload"));
  QCOMPARE(primary->accessibleName(),QString("Upload"));
  QCOMPARE(accessibleName(),QString("Upload"));
  QCOMPARE(primary->toolTip(),QString("Upload edited image to Catbox with a shared link (Ctrl+Enter)"));
  QCOMPARE(primary->accessibleDescription(),primary->toolTip());
  QVERIFY(window.chooseDestination({},&refusal));
  QCOMPARE(primary->text(),QString("Keep in archive"));
  QCOMPARE(primary->accessibleName(),QString("Keep in archive"));
  QCOMPARE(accessibleName(),QString("Keep in archive"));
  QCOMPARE(primary->toolTip(),QString("Save to the local archive (Ctrl+Enter)"));
  QCOMPARE(primary->accessibleDescription(),primary->toolTip());
  // Legacy empty sharingMode keeps Upload.
  window.setDestination("Upload to synthetic destination","","",false);
  QCOMPARE(primary->text(),QString("Upload"));
  QCOMPARE(primary->accessibleName(),QString("Upload"));
  QCOMPARE(primary->toolTip(),QString("Upload to synthetic destination (Ctrl+Enter)"));
  window.allowClose();window.close();
 }
 // #3753: the empty inline text field shows its full placeholder hint at every offered
 // font size, stays inside the canvas near the right edge, and restores the exact typed
 // font and geometry once the user types.
 void inlineTextFieldShowsFullHintAtEveryFontSize(){
  auto textAreaWidth=[](QLineEdit* edit){
   QStyleOptionFrame option;option.initFrom(edit);option.rect=edit->rect();
   option.lineWidth=edit->hasFrame()?edit->style()->pixelMetric(QStyle::PM_DefaultFrameWidth,&option,edit):0;
   option.midLineWidth=0;option.state|=QStyle::State_Sunken;
   option.features=QStyleOptionFrame::None;
   return edit->style()->subElementRect(QStyle::SE_LineEditContents,&option,edit).marginsRemoved(edit->textMargins()).adjusted(2,1,-2,-1).width();
  };
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  window.selectTool(Tool::Text);
  auto* sizeBox=window.findChild<QSpinBox*>("textSize");QVERIFY(sizeBox);
  for(const int px:{8,12,28,34,48,72,96,120,200}){
   sizeBox->setValue(px);
   QTest::mouseClick(&window.canvas(),Qt::LeftButton,{},window.canvas().rect().center());
   auto* text=window.canvas().findChild<QLineEdit*>("annotationText");QVERIFY2(text&&text->isVisible(),qPrintable(QString::number(px)));
   const QString hint=text->placeholderText();QVERIFY(!hint.isEmpty());
   const int area=textAreaWidth(text);
   const QString rendered=QFontMetrics(text->font()).elidedText(hint,Qt::ElideRight,area);
   QVERIFY2(rendered==hint,qPrintable(QString("px=%1 fontPx=%2 w=%3 area=%4 rendered=%5").arg(px).arg(text->font().pixelSize()).arg(text->width()).arg(area).arg(rendered)));
   QVERIFY2(window.canvas().rect().contains(text->geometry()),qPrintable(QString::number(px)));
   if(px==28||px==200){
    QTest::keyClicks(text,"Hi");
    const int expectedFontPx=std::clamp(int(std::lround(px*window.canvas().zoom())),12,96);
    QCOMPARE(text->font().pixelSize(),expectedFontPx);
    const QRect bounds=window.canvas().rect().adjusted(4,4,-4,-4);
    const QFontMetrics metrics(text->font());
    QCOMPARE(text->width(),std::min(bounds.width(),std::max(220,metrics.horizontalAdvance(QString("Hi"))+48)));
    QCOMPARE(text->height(),std::min(bounds.height(),metrics.height()+12));
    QTest::keyClick(text,Qt::Key_Return);
    QVERIFY(!doc.shapes().isEmpty());
    QCOMPARE(doc.shapes().last().text,QString("Hi"));
    QCOMPARE(doc.shapes().last().fontPixels,px);
    QVERIFY(doc.undo());
   }else{
    QTest::keyClick(text,Qt::Key_Escape);
   }
   QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);
  }
  window.allowClose();window.close();
  // Near the right edge of a small picture, the empty field still stays inside the view and shows the full hint.
  QImage small(240,160,QImage::Format_RGB32);small.fill(QColor("#20242c"));
  EditDocument smallDoc(small);EditorWindow smallWin(smallDoc);smallWin.resize(767,444);smallWin.show();QVERIFY(putgd::test::waitForWindowExposed(&smallWin));
  smallWin.selectTool(Tool::Text);
  auto* smallSize=smallWin.findChild<QSpinBox*>("textSize");QVERIFY(smallSize);
  smallSize->setValue(34);
  const QPoint nearRight(smallWin.canvas().rect().center().x()+110,smallWin.canvas().rect().center().y());
  QTest::mouseClick(&smallWin.canvas(),Qt::LeftButton,{},nearRight);
  auto* smallText=smallWin.canvas().findChild<QLineEdit*>("annotationText");QVERIFY(smallText&&smallText->isVisible());
  QVERIFY(smallWin.canvas().rect().contains(smallText->geometry()));
  QCOMPARE(QFontMetrics(smallText->font()).elidedText(smallText->placeholderText(),Qt::ElideRight,textAreaWidth(smallText)),smallText->placeholderText());
  smallWin.allowClose();smallWin.close();
 }
 // #4388: wheel-panning moves an open inline text box along with its anchor, like drag-panning and Alt+arrows.
 void wheelPanMovesOpenInlineTextEditor(){
  QImage large(2000,1500,QImage::Format_RGB32);large.fill(QColor("#20242c"));
  EditDocument doc(large);EditorWindow window(doc);window.resize(1060,720);window.show();
  QVERIFY(putgd::test::waitForWindowExposed(&window));
  auto& canvas=window.canvas();
  canvas.actualSize();
  QVERIFY(canvas.visibleImageRect().width()<large.width());
  QVERIFY(canvas.visibleImageRect().height()<large.height());
  window.selectTool(Tool::Text);
  const QPoint clickAt(canvas.width()/2-40,canvas.height()/2);
  QTest::mouseClick(&canvas,Qt::LeftButton,{},clickAt);
  auto* text=canvas.findChild<QLineEdit*>("annotationText");
  QVERIFY(text&&text->isVisible());
  QTest::keyClicks(text,"Hello");
  const QRect before=text->geometry();
  const QRect visibleBefore=canvas.visibleImageRect();
  const QPointF at(20,20);
  QWheelEvent vertical(at,canvas.mapToGlobal(at),QPoint(),QPoint(0,-120),Qt::NoButton,Qt::NoModifier,Qt::NoScrollPhase,false);
  QApplication::sendEvent(&canvas,&vertical);
  QVERIFY(canvas.visibleImageRect().top()>visibleBefore.top());
  QCOMPARE(text->geometry(),before.translated(0,-60));
  QWheelEvent horizontal(at,canvas.mapToGlobal(at),QPoint(),QPoint(0,-120),Qt::NoButton,Qt::ShiftModifier,Qt::NoScrollPhase,false);
  QApplication::sendEvent(&canvas,&horizontal);
  QVERIFY(canvas.visibleImageRect().left()>visibleBefore.left());
  QCOMPARE(text->geometry(),before.translated(-60,-60));
  QVERIFY(canvas.editingText());
  QTest::keyClick(text,Qt::Key_Return);
  QCOMPARE(doc.shapes().size(),1);
  QCOMPARE(doc.shapes().first().text,QStringLiteral("Hello"));
  window.allowClose();window.close();
 }
 // #3752: switching to Style with a mark selected deselects it and shows only Style's controls
 // (by click, key, and CLI), and selecting a mark while in Style never mixes Style into its panel.
 void styleToolDoesNotMixWithSelectedMark(){
  EditDocument doc(canvasImage());
  Shape label;label.kind=Shape::Kind::Text;label.text=QStringLiteral("Caption");label.color=QColor("#ef4444");label.fontPixels=28;label.rect=QRect(40,40,120,36);
  const quint64 id=doc.add(label);
  EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  auto* title=window.findChild<QLabel*>("editorToolTitle");
  auto* styleRow=window.findChild<QWidget*>("editorStyle");
  auto* geometryRow=window.findChild<QWidget*>("editorGeometry");
  auto* textFont=window.findChild<QWidget*>("textFont");
  auto* colorSwatch=window.findChild<QWidget*>("colorSwatchRed");
  auto* removeMark=window.findChild<QWidget*>("removeMark");
  QVERIFY(title&&styleRow&&geometryRow&&textFont&&colorSwatch&&removeMark);
  QToolButton* styleButton=nullptr;QToolButton* selectButton=nullptr;
  for(auto* button:window.findChildren<QToolButton*>()){
   if(button->text()==QStringLiteral("Style"))styleButton=button;
   if(button->text()==QStringLiteral("Select"))selectButton=button;
  }
  QVERIFY(styleButton&&selectButton);
  auto verifyStyleOnly=[&]{
   QCOMPARE(window.canvas().tool(),Tool::Style);
   QCOMPARE(window.canvas().selected(),quint64(0));
   QCOMPARE(title->text(),QString("Style"));
   QVERIFY(styleRow->isVisibleTo(&window));
   QVERIFY(!textFont->isVisibleTo(&window));
   QVERIFY(!colorSwatch->isVisibleTo(&window));
   QVERIFY(!geometryRow->isVisibleTo(&window));
   QVERIFY(!removeMark->isVisibleTo(&window));
  };
  auto verifyTextOnly=[&]{
   QCOMPARE(window.canvas().selected(),id);
   QCOMPARE(title->text(),QString("Text"));
   QVERIFY(!styleRow->isVisibleTo(&window));
   QVERIFY(textFont->isVisibleTo(&window));
   QVERIFY(colorSwatch->isVisibleTo(&window));
   QVERIFY(geometryRow->isVisibleTo(&window));
   QVERIFY(removeMark->isVisibleTo(&window));
  };
  // By click.
  window.selectTool(Tool::Select);window.canvas().select(id);verifyTextOnly();
  styleButton->click();verifyStyleOnly();
  // By key (S).
  selectButton->click();window.canvas().select(id);verifyTextOnly();
  window.activateWindow();window.canvas().setFocus();QCoreApplication::processEvents();
  QTest::keyClick(&window.canvas(),Qt::Key_S);verifyStyleOnly();
  // Through the CLI (editor.view).
  selectButton->click();window.canvas().select(id);verifyTextOnly();
  QString code,message;
  const auto state=window.viewCommand({{"action","tool"},{"tool","style"}},code,message);
  QVERIFY2(code.isEmpty(),qPrintable(code+": "+message));
  QCOMPARE(state["tool"].toString(),QString("style"));
  QVERIFY(state["selectedShapeId"].isNull());
  verifyStyleOnly();
  // Selecting a mark while already in Style shows the mark's panel cleanly without Style controls.
  window.canvas().select(id);verifyTextOnly();
  // Going back to Select keeps the mark selected and shows its panel cleanly.
  selectButton->click();QCOMPARE(window.canvas().tool(),Tool::Select);verifyTextOnly();
  // Choosing Style again when already in Style with a mark selected returns to Style's panel.
  styleButton->click();verifyStyleOnly();
  window.canvas().select(id);verifyTextOnly();
  styleButton->click();verifyStyleOnly();
  // Going back to Select after Style deselected, then picking the mark, shows the mark's panel again.
  selectButton->click();QCOMPARE(window.canvas().tool(),Tool::Select);QCOMPARE(window.canvas().selected(),quint64(0));
  window.canvas().select(id);verifyTextOnly();
  window.allowClose();window.close();
 }
 // #3823: when Local only has archiving turned off (sharingMode "none"), hide the primary submit button
 // rather than offering "Keep in archive", and follow live output changes while the editor is open.
 void primaryButtonHiddenWhenNoOutputEnabledAndFollowsChanges(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1000,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  auto* primary=window.findChild<QPushButton*>("editorUpload");
  auto* uploadGroup=window.findChild<QWidget*>("editorUploadGroup");
  auto* destination=window.findChild<QLabel*>("editorDestination");
  auto* saveCopy=window.findChild<QPushButton*>("editorSaveCopy");
  auto* copyImage=window.findChild<QPushButton*>("editorCopyImage");
  auto* cancel=window.findChild<QPushButton*>("editorCancel");
  QVERIFY(primary&&uploadGroup&&destination&&saveCopy&&copyImage&&cancel);
  const QString noOutput=QStringLiteral("No output enabled · Save a copy is available");
  window.setDestination(noOutput,"local","none",false);
  QCOMPARE(destination->text(),noOutput);
  QVERIFY(!primary->isVisibleTo(&window));
  QVERIFY(!uploadGroup->isVisibleTo(&window));
  QVERIFY(saveCopy->isVisibleTo(&window)&&saveCopy->isEnabled());
  QVERIFY(copyImage->isVisibleTo(&window)&&copyImage->isEnabled());
  QVERIFY(cancel->isVisibleTo(&window)&&cancel->isEnabled());
  QVERIFY(window.viewState()["uploadLabel"].isNull());
  QSignalSpy uploads(&window,&EditorWindow::uploadRequested);
  window.activateWindow();window.canvas().setFocus();QCoreApplication::processEvents();
  QTest::keyClick(&window.canvas(),Qt::Key_Return,Qt::ControlModifier);
  QCOMPARE(uploads.size(),0);
  // Changing output to local archive shows Keep in archive.
  window.setDestination("Save to the local archive","local","local",false);
  QVERIFY(primary->isVisibleTo(&window));
  QVERIFY(uploadGroup->isVisibleTo(&window));
  QCOMPARE(primary->text(),QString("Keep in archive"));
  QCOMPARE(window.viewState()["uploadLabel"].toString(),QString("Keep in archive"));
  // Changing to an upload destination shows Upload.
  window.setDestination("Upload to Project archive · Shared link","Project archive","share",true);
  QVERIFY(primary->isVisibleTo(&window));
  QCOMPARE(primary->text(),QString("Upload"));
  QCOMPARE(window.viewState()["uploadLabel"].toString(),QString("Upload"));
  // Returning to no output hides the primary button again.
  window.setDestination(noOutput,"local","none",false);
  QVERIFY(!primary->isVisibleTo(&window));
  QVERIFY(!uploadGroup->isVisibleTo(&window));
  QVERIFY(window.viewState()["uploadLabel"].isNull());
  // Switching via upload choices from no-output to an upload destination and back.
  window.setUploadChoices({{"profileId","local"},{"label","local"},{"fileRules",QJsonObject{}},{"alternatives",QJsonArray{
   QJsonObject{{"profileId","cat"},{"label","Catbox"},{"fileRules",QJsonObject{}},{"summary","Upload to Catbox · Shared link"},{"sharingMode","share"},{"links",true}}}}});
  QString refusal;
  QVERIFY(window.chooseDestination("cat",&refusal));
  QVERIFY(primary->isVisibleTo(&window));
  QCOMPARE(primary->text(),QString("Upload"));
  QVERIFY(window.chooseDestination({},&refusal));
  QVERIFY(!primary->isVisibleTo(&window));
  QVERIFY(window.viewState()["uploadLabel"].isNull());
  window.allowClose();window.close();
  // TooLargePrompt hides Keep in archive and refuses submit when no output is enabled.
  TooLargePrompt::Model tooLargeModel;tooLargeModel.width=1600;tooLargeModel.height=22400;tooLargeModel.limitPixels=24000000;
  tooLargeModel.destination=noOutput;tooLargeModel.uploads=false;tooLargeModel.canSubmit=false;
  TooLargePrompt prompt(tooLargeModel);prompt.show();QVERIFY(putgd::test::waitForWindowExposed(&prompt));
  auto* promptUpload=prompt.findChild<QPushButton*>("tooLargeUpload");
  auto* promptSave=prompt.findChild<QPushButton*>("tooLargeSaveCopy");
  auto* promptDiscard=prompt.findChild<QPushButton*>("tooLargeDiscard");
  QVERIFY(promptUpload&&promptSave&&promptDiscard);
  QVERIFY(!promptUpload->isVisibleTo(&prompt));
  QVERIFY(promptSave->isVisibleTo(&prompt));
  QVERIFY(promptDiscard->isVisibleTo(&prompt));
  QVERIFY(!prompt.choose("upload"));
  const auto promptState=prompt.state();
  QVERIFY(promptState["uploadLabel"].isNull());
  QCOMPARE(promptState["choices"].toArray(),QJsonArray({"saveCopy","cancel"}));
  prompt.close();
 }
 static QToolButton* toolbarButton(const EditorWindow& window,const QString& name){for(auto* button:window.findChildren<QToolButton*>())if(button->accessibleName()==name)return button;return nullptr;}
 // #4462: after an undo or a redo the panel shows the style the selected mark has, and its next change starts from that style.
 void undoShowsTheStyleOfTheSelectedMark_data(){
  using Kind=Shape::Kind;QTest::addColumn<int>("kind");QTest::addColumn<QStringList>("changes");
  const auto row=[](const char* name,Kind kind,const QStringList& changes){QTest::newRow(name)<<int(kind)<<changes;};
  row("Blur",Kind::Blur,{"blurStylePixelate","blurStrengthValue"});row("Text",Kind::Text,{"textSize","colorSwatchGreen"});row("Speech bubble",Kind::Bubble,{"textSize","colorSwatchGreen"});
  row("Arrow",Kind::Arrow,{"lineWidth","colorSwatchGreen"});row("Line",Kind::Line,{"lineWidth","colorSwatchGreen"});row("Rectangle",Kind::Rectangle,{"lineWidth","colorSwatchGreen"});row("Ellipse",Kind::Ellipse,{"lineWidth","colorSwatchGreen"});
  row("Highlight",Kind::Highlight,{"colorSwatchGreen"});row("Step",Kind::Step,{"colorSwatchGreen"});row("Magnifier",Kind::Magnifier,{"lensZoom","lensShape"});
 }
 void undoShowsTheStyleOfTheSelectedMark(){
  QFETCH(int,kind);QFETCH(QStringList,changes);
  EditDocument doc(canvasImage());EditorWindow window(doc);window.resize(1100,700);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  Shape mark;mark.kind=Shape::Kind(kind);mark.rect={20,20,60,60};mark.from={20,20};mark.to={90,70};if(mark.hasText())mark.text="Made up";
  const auto id=doc.add(mark);window.documentEdited();window.canvas().select(id);
  const auto panel=[&]{
   QStringList shown{QString::fromUtf8(QJsonDocument(window.viewState()["style"].toObject()).toJson(QJsonDocument::Compact)),window.findChild<QLabel*>("editorToolTitle")->text(),window.findChild<QLabel*>("editorToolWarning")->text()};
   for(const char* name:{"blurStrengthValue","textSize","lensZoom"}){auto* box=window.findChild<QSpinBox*>(name);shown<<box->text()<<box->accessibleName();}
   shown<<window.findChild<QComboBox*>("lineWidth")->currentText()<<window.findChild<QComboBox*>("lensShape")->currentText();
   for(auto* button:window.findChildren<QToolButton*>())if(button->isChecked()&&(button->objectName().startsWith("colorSwatch")||button->objectName().startsWith("blurStyle")))shown<<button->objectName();
   return shown;};
  QList<QStringList> steps{panel()};
  for(const auto& change:std::as_const(changes)){
   auto* control=window.findChild<QWidget*>(change);QVERIFY2(control,qPrintable(change));const auto before=doc.generation();
   if(auto* button=qobject_cast<QToolButton*>(control))button->click();
   else if(auto* box=qobject_cast<QSpinBox*>(control))box->setValue(box->value()+(change=="lensZoom"?1:12));
   else {auto* choice=qobject_cast<QComboBox*>(control);choice->setCurrentIndex(choice->count()-1);}
   QVERIFY2(doc.generation()!=before,qPrintable(change));steps<<panel();QVERIFY(steps.last()!=steps.at(steps.size()-2));
  }
  auto* undo=toolbarButton(window,putgd::strings::editor::editor_window::undo_ctrl_z());auto* redo=toolbarButton(window,putgd::strings::editor::editor_window::redo_ctrl_shift_z());QVERIFY(undo&&redo);
  for(int step=steps.size()-2;step>=0;--step){undo->click();QCOMPARE(window.canvas().selected(),id);QCOMPARE(panel(),steps.at(step));}
  // Showing it was no edit of its own: every step can still be redone.
  for(int step=1;step<steps.size();++step){QVERIFY(redo->isEnabled());redo->click();QCOMPARE(panel(),steps.at(step));}
  QVERIFY(!doc.canRedo());
 }
 void sizeAfterUndoKeepsTheBlurABlur(){
  EditDocument doc(canvasImage());EditorWindow window(doc);window.selectTool(Tool::Blur);
  const auto id=window.canvas().placeMark();QVERIFY(id);auto* size=window.findChild<QSpinBox*>("blurStrengthValue");
  auto* undo=toolbarButton(window,putgd::strings::editor::editor_window::undo_ctrl_z());QVERIFY(undo);
  window.findChild<QToolButton*>("blurStylePixelate")->click();QVERIFY(doc.find(id)->pixelate);
  undo->click();QVERIFY(!doc.find(id)->pixelate);
  // The style chosen last stays the one for new marks, as before.
  QVERIFY(window.canvas().placeMark());QVERIFY(doc.shapes().last().pixelate);
  window.canvas().select(id);window.findChild<QToolButton*>("blurStylePixelate")->click();undo->click();
  size->setValue(20);QCOMPARE(doc.find(id)->strength,20);QVERIFY(!doc.find(id)->pixelate);
 }
 // #4100: on default settings, clicking or moving an existing mark never hijacks the active tool's style,
 // editing a mark of another kind edits only that mark, editing a mark of the current tool updates that tool
 // (matching draw-then-pick on nightly), and shared defaults still carry over across drawing tools.
 void selectingOrEditingMarkKeepsToolStyleOnDefaultSettings(){
  EditDocument doc(canvasImage());EditorWindow window(doc);
  auto* widthBox=window.findChild<QComboBox*>("lineWidth");QVERIFY(widthBox);
  // 1. Draw a red rectangle, switch to Highlight (yellow), select (and even recolor) the rectangle: Highlight stays yellow.
  window.selectTool(Tool::Rectangle);
  const quint64 rectId=window.canvas().placeMark();QVERIFY(rectId);
  QCOMPARE(doc.find(rectId)->color,QColor("#dc2626"));
  window.selectTool(Tool::Highlight);
  QCOMPARE(window.canvas().style().color,QColor("#facc15"));
  window.canvas().select(rectId);
  QCOMPARE(window.canvas().style().color,QColor("#dc2626"));
  window.findChild<QToolButton*>("colorSwatchGreen")->click();
  QCOMPARE(doc.find(rectId)->color,QColor("#22c55e"));
  const quint64 hlId=window.canvas().placeMark();QVERIFY(hlId);
  QCOMPARE(doc.find(hlId)->color,QColor("#facc15"));
  // Deselecting restores the active tool's own controls.
  window.canvas().select(rectId);
  window.canvas().select(0);
  QCOMPARE(window.canvas().style().color,QColor("#facc15"));
  // 2. Plain draw-pick-draw flow on Arrow: draw a red arrow, pick Blue + Thick (8 px) while it stays selected,
  //    then draw again -> arrow1 turns Blue + 8 px and arrow2 also draws Blue + 8 px.
  window.selectTool(Tool::Arrow);
  const quint64 arrow1=window.canvas().placeMark();QVERIFY(arrow1);
  QCOMPARE(doc.find(arrow1)->color,QColor("#dc2626"));
  QCOMPARE(doc.find(arrow1)->width,4);
  window.findChild<QToolButton*>("colorSwatchBlue")->click();
  widthBox->setCurrentIndex(widthBox->findData(8));
  QCOMPARE(doc.find(arrow1)->color,QColor("#3b82f6"));
  QCOMPARE(doc.find(arrow1)->width,8);
  const quint64 arrow2=window.canvas().placeMark();QVERIFY(arrow2);
  QCOMPARE(doc.find(arrow2)->color,QColor("#3b82f6"));
  QCOMPARE(doc.find(arrow2)->width,8);
  // 3. On default settings, color and width chosen on Arrow carry over to Rectangle (same as nightly).
  window.selectTool(Tool::Rectangle);
  QCOMPARE(window.canvas().style().color,QColor("#3b82f6"));
  QCOMPARE(window.canvas().style().width,8);
  const quint64 rect2=window.canvas().placeMark();QVERIFY(rect2);
  QCOMPARE(doc.find(rect2)->color,QColor("#3b82f6"));
  QCOMPARE(doc.find(rect2)->width,8);
  // 4. Selecting (without editing) an existing different-style mark of the same kind, a highlight, or a redaction
  //    never hijacks Arrow's Blue + 8 px style.
  window.selectTool(Tool::Arrow);
  Shape thinOrange;thinOrange.kind=Shape::Kind::Arrow;thinOrange.from=QPoint(10,10);thinOrange.to=QPoint(80,40);thinOrange.color=QColor("#f59e0b");thinOrange.width=2;
  const quint64 oldArrow=doc.add(thinOrange);
  window.canvas().select(oldArrow);
  QCOMPARE(window.canvas().style().color,QColor("#f59e0b"));
  QCOMPARE(window.canvas().style().width,2);
  const quint64 arrow3=window.canvas().placeMark();QVERIFY(arrow3);
  QCOMPARE(doc.find(arrow3)->color,QColor("#3b82f6"));
  QCOMPARE(doc.find(arrow3)->width,8);
  window.canvas().select(hlId);
  QCOMPARE(window.canvas().style().color,QColor("#facc15"));
  const quint64 arrow4=window.canvas().placeMark();QVERIFY(arrow4);
  QCOMPARE(doc.find(arrow4)->color,QColor("#3b82f6"));
  QCOMPARE(doc.find(arrow4)->width,8);
  window.selectTool(Tool::Redact);
  const quint64 redactId=window.canvas().placeMark();QVERIFY(redactId);
  window.selectTool(Tool::Arrow);
  window.canvas().select(redactId);
  const quint64 arrow5=window.canvas().placeMark();QVERIFY(arrow5);
  QCOMPARE(doc.find(arrow5)->color,QColor("#3b82f6"));
  QCOMPARE(doc.find(arrow5)->width,8);
  // 5. Blur: draw blur1, switch it to Pixelate + strength 24 while selected -> blur1 and blur2 are both Pixelate + 24;
  //    selecting a smooth blur (without editing) keeps Blur at Pixelate + 24.
  window.selectTool(Tool::Blur);
  const quint64 blur1=window.canvas().placeMark();QVERIFY(blur1);
  QVERIFY(!doc.find(blur1)->pixelate);
  window.findChild<QToolButton*>("blurStylePixelate")->click();
  window.findChild<QSpinBox*>("blurStrengthValue")->setValue(24);
  QVERIFY(doc.find(blur1)->pixelate);
  QCOMPARE(doc.find(blur1)->strength,24);
  const quint64 blur2=window.canvas().placeMark();QVERIFY(blur2);
  QVERIFY(doc.find(blur2)->pixelate);
  QCOMPARE(doc.find(blur2)->strength,24);
  Shape smoothBlur;smoothBlur.kind=Shape::Kind::Blur;smoothBlur.rect=QRect(20,20,60,40);smoothBlur.strength=6;smoothBlur.pixelate=false;
  const quint64 oldBlur=doc.add(smoothBlur);
  window.canvas().select(oldBlur);
  const quint64 blur3=window.canvas().placeMark();QVERIFY(blur3);
  QVERIFY(doc.find(blur3)->pixelate);
  QCOMPARE(doc.find(blur3)->strength,24);
  // 6. Text: selecting an existing 18 px label (without editing) keeps Text at 40 px; editing a selected label
  //    while on Text updates both that label and Text's size for new labels.
  window.selectTool(Tool::Text);
  window.findChild<QSpinBox*>("textSize")->setValue(40);
  Shape existingText;existingText.kind=Shape::Kind::Text;existingText.text=QStringLiteral("Old");existingText.color=QColor("#22c55e");existingText.fontPixels=18;existingText.rect=QRect(20,20,80,24);
  const quint64 textId=doc.add(existingText);
  window.canvas().select(textId);
  QCOMPARE(window.canvas().style().fontPixels,18);
  window.canvas().select(0);
  QCOMPARE(window.canvas().style().fontPixels,40);
  window.canvas().select(textId);
  window.findChild<QSpinBox*>("textSize")->setValue(64);
  QCOMPARE(doc.find(textId)->fontPixels,64);
  window.canvas().select(0);
  QCOMPARE(window.canvas().style().fontPixels,64);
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
 // Exhaustive parity check: EditorCanvas::boundedText() must choose the exact
 // same fontPixels and rect as the descending reference linear scan across
 // text kinds, picture edges/corners/interior, all handles, font sizes 8..200,
 // and bad/degenerate inputs.
 void boundedTextMatchesReferenceLinearScan(){
  auto referenceDirect=[](const EditDocument& doc,const Shape& original,Shape requested,int handle){
   const QRectF allowed=QRectF(doc.crop()).united(QRectF(original.rect)).united(textOutputBounds(original));
   for(int pixels=requested.fontPixels;pixels>=minimumFontPixels;--pixels){
    requested.fontPixels=pixels;
    requested.rect.setSize(requested.labelSize());
    if(handle==0)requested.rect.moveBottomRight(original.rect.bottomRight());
    else if(handle==2)requested.rect.moveBottomLeft(original.rect.bottomLeft());
    else if(handle==6)requested.rect.moveTopRight(original.rect.topRight());
    else requested.rect.moveTopLeft(original.rect.topLeft());
    if(allowed.contains(QRectF(requested.rect))&&allowed.contains(textOutputBounds(requested)))return requested;
   }
   return original;
  };
  // Precomputing the descending linear scan for every requested size in 8..200
  // in a single ascending pass is mathematically identical: for each r, the
  // largest fitting p <= r is the last fitting p seen up to r.
  struct ReferenceScan {std::vector<Shape> table;std::vector<bool> fitted;};
  auto referenceTable=[](const EditDocument& doc,const Shape& original,const Shape& requestedTemplate,int handle){
   const QRectF allowed=QRectF(doc.crop()).united(QRectF(original.rect)).united(textOutputBounds(original));
   ReferenceScan scan{std::vector<Shape>(size_t(maximumFontPixels+1),original),
                      std::vector<bool>(size_t(maximumFontPixels+1),false)};
   Shape best=original;
   for(int pixels=minimumFontPixels;pixels<=maximumFontPixels;++pixels){
    Shape cand=requestedTemplate;
    cand.fontPixels=pixels;
    cand.rect.setSize(cand.labelSize());
    if(handle==0)cand.rect.moveBottomRight(original.rect.bottomRight());
    else if(handle==2)cand.rect.moveBottomLeft(original.rect.bottomLeft());
    else if(handle==6)cand.rect.moveTopRight(original.rect.topRight());
    else cand.rect.moveTopLeft(original.rect.topLeft());
    if(allowed.contains(QRectF(cand.rect))&&allowed.contains(textOutputBounds(cand))){
     best=cand;
     scan.fitted[size_t(pixels)]=true;
    }
    scan.table[size_t(pixels)]=best;
   }
   return scan;
  };
  // Minimal synthetic CBDT/CBLC color bitmap emoji font (U+1F680 🚀, U+1F389 🎉)
  // so picture-font bounds are covered even when no system emoji font is installed.
  auto makeColorEmojiFont=[](const QString& familyName){
   auto be16=[](QByteArray& out,quint16 v){char b[2];qToBigEndian(v,b);out.append(b,2);};
   auto be32=[](QByteArray& out,quint32 v){char b[4];qToBigEndian(v,b);out.append(b,4);};
   auto solidPng=[](const QColor& c){
    QImage img(16,16,QImage::Format_ARGB32);img.fill(Qt::transparent);
    for(int y=2;y<14;++y)for(int x=2;x<14;++x)img.setPixelColor(x,y,c);
    QByteArray png;QBuffer buf(&png);buf.open(QIODevice::WriteOnly);QImageWriter(&buf,"png").write(img);return png;
   };
   const QByteArray png1=solidPng(QColor(0,188,212)),png2=solidPng(QColor(34,197,94));
   QByteArray cbdt;be32(cbdt,0x00030000);
   auto addGlyph=[&](const QByteArray& png){
    const quint32 off=quint32(cbdt.size())-4;
    cbdt.append(char(16)).append(char(16)).append(char(0)).append(char(16)).append(char(16));
    be32(cbdt,quint32(png.size()));cbdt.append(png);return off;
   };
   const quint32 off1=addGlyph(png1),off2=addGlyph(png2),offEnd=quint32(cbdt.size())-4;
   QByteArray cblc;be32(cblc,0x00030000);be32(cblc,1);
   be32(cblc,56);be32(cblc,28);be32(cblc,1);be32(cblc,0);
   cblc.append(char(16)).append(char(0)).append(char(16)).append(QByteArray(9,0));
   cblc.append(QByteArray(12,0));
   be16(cblc,1);be16(cblc,2);cblc.append(char(16)).append(char(16)).append(char(32)).append(char(1));
   be16(cblc,1);be16(cblc,2);be32(cblc,8);
   be16(cblc,1);be16(cblc,17);be32(cblc,4);be32(cblc,off1);be32(cblc,off2);be32(cblc,offEnd);
   QByteArray cmap;be16(cmap,0);be16(cmap,1);be16(cmap,3);be16(cmap,10);be32(cmap,12);
   be16(cmap,12);be16(cmap,0);be32(cmap,16+24);be32(cmap,0);be32(cmap,2);
   be32(cmap,0x1F389);be32(cmap,0x1F389);be32(cmap,2);
   be32(cmap,0x1F680);be32(cmap,0x1F680);be32(cmap,1);
   QByteArray head(54,0);
   qToBigEndian<quint32>(0x00010000,head.data()+0);qToBigEndian<quint32>(0x00010000,head.data()+4);
   qToBigEndian<quint32>(0x5F0F3CF5,head.data()+12);qToBigEndian<quint16>(0x000B,head.data()+16);
   qToBigEndian<quint16>(1024,head.data()+18);qToBigEndian<qint16>(-256,head.data()+38);
   qToBigEndian<qint16>(1024,head.data()+40);qToBigEndian<qint16>(1024,head.data()+42);
   qToBigEndian<quint16>(8,head.data()+46);qToBigEndian<qint16>(2,head.data()+48);
   QByteArray hhea(36,0);
   qToBigEndian<quint32>(0x00010000,hhea.data()+0);qToBigEndian<qint16>(900,hhea.data()+4);
   qToBigEndian<qint16>(-250,hhea.data()+6);qToBigEndian<quint16>(1024,hhea.data()+10);
   qToBigEndian<qint16>(1,hhea.data()+18);qToBigEndian<quint16>(3,hhea.data()+34);
   QByteArray hmtx;for(int i=0;i<3;++i){be16(hmtx,1024);be16(hmtx,0);}
   QByteArray maxp;be32(maxp,0x00005000);be16(maxp,3);
   QByteArray os2(96,0);
   qToBigEndian<quint16>(4,os2.data()+0);qToBigEndian<qint16>(1024,os2.data()+2);
   qToBigEndian<quint16>(400,os2.data()+4);qToBigEndian<quint16>(5,os2.data()+6);
   qToBigEndian<quint16>(0x0040,os2.data()+62);qToBigEndian<quint16>(0xFFFF,os2.data()+64);qToBigEndian<quint16>(0xFFFF,os2.data()+66);
   qToBigEndian<qint16>(900,os2.data()+68);qToBigEndian<qint16>(-250,os2.data()+70);
   qToBigEndian<quint16>(900,os2.data()+74);qToBigEndian<quint16>(250,os2.data()+76);
   QByteArray post(32,0);qToBigEndian<quint32>(0x00030000,post.data()+0);
   auto utf16be=[&](const QString& s){QByteArray b;for(const QChar ch:s)be16(b,ch.unicode());return b;};
   const QList<QPair<quint16,QByteArray>> names{{1,utf16be(familyName)},{2,utf16be("Regular")},{4,utf16be(familyName)},{6,utf16be(familyName)}};
   QByteArray name;be16(name,0);be16(name,quint16(names.size()));be16(name,quint16(6+names.size()*12));
   QByteArray nameStr;
   for(const auto& [id,bytes]:names){be16(name,3);be16(name,1);be16(name,0x0409);be16(name,id);be16(name,quint16(bytes.size()));be16(name,quint16(nameStr.size()));nameStr.append(bytes);}
   name.append(nameStr);
   const QList<QPair<QByteArray,QByteArray>> tables{{"CBDT",cbdt},{"CBLC",cblc},{"OS/2",os2},{"cmap",cmap},{"head",head},{"hhea",hhea},{"hmtx",hmtx},{"maxp",maxp},{"name",name},{"post",post}};
   QByteArray sfnt;be32(sfnt,0x00010000);be16(sfnt,quint16(tables.size()));be16(sfnt,128);be16(sfnt,3);be16(sfnt,quint16(tables.size()*16-128));
   quint32 offset=quint32(12+tables.size()*16);QByteArray body;
   auto checksum=[](const QByteArray& data){
    quint32 sum=0;for(qsizetype i=0;i<data.size();i+=4){quint32 w=0;for(int j=0;j<4;++j)w=(w<<8)|(i+j<data.size()?quint8(data[i+j]):0);sum+=w;}return sum;
   };
   for(const auto& [tag,data]:tables){
    sfnt.append(tag);be32(sfnt,checksum(data));be32(sfnt,offset);be32(sfnt,quint32(data.size()));
    body.append(data);while(body.size()%4)body.append('\0');offset=quint32(12+tables.size()*16+body.size());
   }
   return sfnt+body;
  };
  const QString emojiFamily=QStringLiteral("PutgdTestEmojiBoundedText");
  const int emojiFontId=QFontDatabase::addApplicationFontFromData(makeColorEmojiFont(emojiFamily));
  QVERIFY2(emojiFontId>=0,"failed to load synthetic CBDT/CBLC test font");
  const auto cleanupFont=qScopeGuard([emojiFontId]{QFontDatabase::removeApplicationFont(emojiFontId);});

  auto makeLabel=[](Shape::Kind kind,const QString& text,int initPx,QPoint at,const QString& family={}){
   Shape s;s.kind=kind;s.text=text;s.fontPixels=initPx;s.fontFamily=family;s.color=QColor(220,38,38);
   s.rect=QRect(at,s.labelSize());
   if(kind==Shape::Kind::Bubble)s.to=s.rect.bottomLeft()+QPoint(8,24);
   return s;
  };
  auto checkSize=[&](const QString& label,const EditorCanvas& canvas,const Shape& original,
                     const Shape& requestedTemplate,int handle,int reqPx,const Shape& expected){
   Shape req=requestedTemplate;req.fontPixels=reqPx;
   const Shape actual=canvas.boundedText(original,req,handle);
   QVERIFY2(actual.fontPixels==expected.fontPixels&&actual.rect==expected.rect&&actual==expected,
            qPrintable(QString("%1 handle=%2 req=%3: actual=(px=%4 rect=%5,%6 %7x%8) expected=(px=%9 rect=%10,%11 %12x%13)")
             .arg(label).arg(handle).arg(reqPx)
             .arg(actual.fontPixels).arg(actual.rect.x()).arg(actual.rect.y()).arg(actual.rect.width()).arg(actual.rect.height())
             .arg(expected.fontPixels).arg(expected.rect.x()).arg(expected.rect.y()).arg(expected.rect.width()).arg(expected.rect.height())));
  };
  auto verifyAllSizes=[&](const QString& label,const EditDocument& doc,const EditorCanvas& canvas,
                          const Shape& original,const Shape& requestedTemplate,int handle){
   const auto scan=referenceTable(doc,original,requestedTemplate,handle);
   for(int reqPx=minimumFontPixels;reqPx<=maximumFontPixels;++reqPx){
    checkSize(label,canvas,original,requestedTemplate,handle,reqPx,scan.table[size_t(reqPx)]);
    if(QTest::currentTestFailed())return;
   }
   for(const int reqPx:{0,minimumFontPixels-1}){
    Shape req=requestedTemplate;req.fontPixels=reqPx;
    checkSize(label,canvas,original,requestedTemplate,handle,reqPx,referenceDirect(doc,original,req,handle));
    if(QTest::currentTestFailed())return;
   }
  };
  // Verify every transition boundary +/- 2 (every fit/no-fit change in the
  // precomputed reference table) plus a sparse spread across 8..200.
  auto verifyTargetedSizes=[&](const QString& label,const EditDocument& doc,const EditorCanvas& canvas,
                               const Shape& original,const Shape& requestedTemplate,int handle){
   const auto scan=referenceTable(doc,original,requestedTemplate,handle);
   std::vector<bool> testPx(size_t(maximumFontPixels+1),false);
   for(const int px:{minimumFontPixels,textStrokeLinearMinPixels-1,textStrokeLinearMinPixels,
                     textStrokeLinearMinPixels+1,20,40,80,140,maximumFontPixels})
    if(px>=minimumFontPixels&&px<=maximumFontPixels)testPx[size_t(px)]=true;
   auto markNeighborhood=[&](int center){
    for(int d=-2;d<=2;++d){
     const int p=std::clamp(center+d,minimumFontPixels,maximumFontPixels);
     testPx[size_t(p)]=true;
    }
   };
   for(int p=minimumFontPixels;p<=maximumFontPixels;++p){
    if(p==minimumFontPixels||scan.fitted[size_t(p)]!=scan.fitted[size_t(p-1)])markNeighborhood(p);
   }
   for(int reqPx=minimumFontPixels;reqPx<=maximumFontPixels;++reqPx){
    if(!testPx[size_t(reqPx)])continue;
    checkSize(label,canvas,original,requestedTemplate,handle,reqPx,scan.table[size_t(reqPx)]);
    if(QTest::currentTestFailed())return;
   }
   for(const int reqPx:{0,minimumFontPixels-1}){
    Shape req=requestedTemplate;req.fontPixels=reqPx;
    checkSize(label,canvas,original,requestedTemplate,handle,reqPx,referenceDirect(doc,original,req,handle));
    if(QTest::currentTestFailed())return;
   }
  };

  const QString shortClick=QStringLiteral("Click");
  const QString shortWord=QStringLiteral("Important");
  const QString sawtoothText=QString::fromUtf8("\xC3\x84\xC3\xB6\xC3\xBC \xC3\x89\xC3\x85 gyjpq");
  const QString mediumFive=QStringLiteral("Click here to save changes");
  const QString longTwenty=QStringLiteral("Please verify the deployment configuration settings carefully before publishing this production release to all connected regional edge servers today");
  const QString multiline=QStringLiteral("First line\nSecond line");
  const QString unicodeEmoji=QString::fromUtf8("\xC3\x84\xC3\xB6\xC3\xBC \xF0\x9F\x9A\x80 \xF0\x9F\x8E\x89");
  const QString rtlCjk=QString::fromUtf8("\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 \xE4\xB8\x96\xE7\x95\x8C");

  // 1. Full 8..200 sweeps on 3 representative edge cases:
  //    - 1080p (0,0) left-edge short text (full 200 -> ~19 textOutputBounds search),
  //    - compact top-edge accented/descender text (ascent sawtooth),
  //    - compact (0,0) speech bubble.
  {
   QImage hd(1920,1080,QImage::Format_RGB32);hd.fill(QColor("#20242c"));
   EditDocument doc(hd);EditorCanvas canvas(doc);
   const Shape clickOrig=makeLabel(Shape::Kind::Text,shortClick,12,QPoint(0,0));
   verifyAllSizes(QStringLiteral("1080p_click_0_0"),doc,canvas,clickOrig,clickOrig,4);
   if(QTest::currentTestFailed())return;
   // Long 20-word on 1080p at (0,0) (box caps around ~22px; targeted transitions +/- 2 + spread).
   const Shape longOrig=makeLabel(Shape::Kind::Text,longTwenty,12,QPoint(0,0));
   verifyTargetedSizes(QStringLiteral("1080p_long_20w_0_0"),doc,canvas,longOrig,longOrig,4);
   if(QTest::currentTestFailed())return;
  }

  // 2. Compact 420x260: full 8..200 on sawtooth top-edge & bubble origin, plus
  //    targeted transition-boundary +/- 2 & spread across all 4 edges/corners,
  //    interior, handles 0/2/4/6, medium/long/multiline/emoji/RTL+CJK/bubble,
  //    font-family switch, and cropped-outside labels.
  {
   QImage compact(420,260,QImage::Format_RGB32);compact.fill(QColor("#20242c"));
   EditDocument doc(compact);EditorCanvas canvas(doc);
   auto placedAtEdge=[&](Shape::Kind kind,const QString& text,int initPx,const QString& where,const QString& family={}){
    Shape s=makeLabel(kind,text,initPx,QPoint(0,0),family);
    if(where==QStringLiteral("top_edge"))s.rect.moveTopLeft(QPoint(120,0));
    else if(where==QStringLiteral("bottom_right"))s.rect.moveBottomRight(QPoint(compact.width()-1,compact.height()-1));
    else if(where==QStringLiteral("left_edge"))s.rect.moveTopLeft(QPoint(0,110));
    else if(where==QStringLiteral("interior"))s.rect.moveTopLeft(QPoint(120,96));
    if(kind==Shape::Kind::Bubble)s.to=s.defaultTail(doc.crop());
    return s;
   };
   const Shape sawTop=placedAtEdge(Shape::Kind::Text,sawtoothText,14,QStringLiteral("top_edge"));
   verifyAllSizes(QStringLiteral("sawtooth_top_edge"),doc,canvas,sawTop,sawTop,4);
   if(QTest::currentTestFailed())return;
   const Shape bubbleOrig=placedAtEdge(Shape::Kind::Bubble,QStringLiteral("Bubble"),12,QStringLiteral("origin"));
   verifyAllSizes(QStringLiteral("bubble_origin"),doc,canvas,bubbleOrig,bubbleOrig,4);
   if(QTest::currentTestFailed())return;

   for(const auto& [where,h]:QList<QPair<QString,int>>{
        {"top_edge",6},{"bottom_right",0},{"left_edge",2},{"interior",0},{"interior",4}}){
    const Shape orig=placedAtEdge(Shape::Kind::Text,shortWord,12,where);
    verifyTargetedSizes(QString("short_%1").arg(where),doc,canvas,orig,orig,h);
    if(QTest::currentTestFailed())return;
   }
   for(const auto& [where,h]:QList<QPair<QString,int>>{{"origin",4},{"bottom_right",0}}){
    const Shape orig=placedAtEdge(Shape::Kind::Text,sawtoothText,14,where);
    verifyTargetedSizes(QString("sawtooth_%1").arg(where),doc,canvas,orig,orig,h);
    if(QTest::currentTestFailed())return;
   }
   for(const auto& [where,h]:QList<QPair<QString,int>>{{"origin",4},{"bottom_right",0},{"interior",4}}){
    const Shape orig=placedAtEdge(Shape::Kind::Text,mediumFive,12,where);
    verifyTargetedSizes(QString("medium5_%1").arg(where),doc,canvas,orig,orig,h);
    if(QTest::currentTestFailed())return;
   }
   const struct {const char* name;Shape::Kind kind;QString text;QString family;} extraKinds[]={
    {"multiline",Shape::Kind::Text,multiline,{}},
    {"emoji",Shape::Kind::Text,unicodeEmoji,emojiFamily},
    {"rtl_cjk",Shape::Kind::Text,rtlCjk,{}},
    {"bubble",Shape::Kind::Bubble,QStringLiteral("Speech bubble"),{}},
   };
   for(const auto& ek:extraKinds){
    for(const auto& [where,h]:QList<QPair<QString,int>>{{"origin",4},{"bottom_right",0},{"interior",2}}){
     if(QString::fromLatin1(ek.name)==QStringLiteral("bubble")&&where==QStringLiteral("origin"))continue;
     const Shape orig=placedAtEdge(ek.kind,ek.text,12,where,ek.family);
     verifyTargetedSizes(QString("%1_%2").arg(QString::fromLatin1(ek.name),where),doc,canvas,orig,orig,h);
     if(QTest::currentTestFailed())return;
    }
   }
   {
    const Shape orig=placedAtEdge(Shape::Kind::Text,shortWord,24,QStringLiteral("origin"));
    Shape reqTemplate=orig;reqTemplate.fontFamily=QStringLiteral("DejaVu Serif");
    verifyTargetedSizes(QStringLiteral("font_family_switch"),doc,canvas,orig,reqTemplate,4);
    if(QTest::currentTestFailed())return;
   }
   {
    EditDocument croppedDoc(compact);
    const Shape orig=makeLabel(Shape::Kind::Text,shortWord,28,QPoint(20,20));
    QVERIFY(croppedDoc.setCrop(QRect(60,40,300,180)));
    EditorCanvas croppedCanvas(croppedDoc);
    for(const int h:{0,4}){
     verifyTargetedSizes(QStringLiteral("cropped_outside"),croppedDoc,croppedCanvas,orig,orig,h);
     if(QTest::currentTestFailed())return;
    }
   }
  }

  // 3. Bad / degenerate conditions: tiny image (< minimumFontPixels), empty text,
  //    whitespace-only text, leading space, and single huge word.
  {
   QImage tiny(4,4,QImage::Format_RGB32);tiny.fill(Qt::black);
   EditDocument tinyDoc(tiny);EditorCanvas tinyCanvas(tinyDoc);
   Shape orig=makeLabel(Shape::Kind::Text,shortWord,8,QPoint(0,0));
   verifyTargetedSizes(QStringLiteral("tiny_image_4x4"),tinyDoc,tinyCanvas,orig,orig,4);
   if(QTest::currentTestFailed())return;
   Shape tinyBox=orig;tinyBox.rect=QRect(0,0,4,4);
   verifyTargetedSizes(QStringLiteral("tiny_image_4x4_tiny_box"),tinyDoc,tinyCanvas,tinyBox,tinyBox,0);
   if(QTest::currentTestFailed())return;
  }
  {
   EditDocument doc(canvasImage());EditorCanvas canvas(doc);
   for(const auto& [name,text]:QList<QPair<QString,QString>>{
        {"empty_text",QString()},
        {"spaces_only",QStringLiteral("   ")},
        {"leading_space",QStringLiteral("  Indented")},
        {"huge_word",QString(120,QLatin1Char('W'))}}){
    Shape orig=makeLabel(Shape::Kind::Text,text,12,QPoint(0,0));
    verifyTargetedSizes(name,doc,canvas,orig,orig,4);
    if(QTest::currentTestFailed())return;
   }
  }

  // 4. End-to-end interactive corner-resize drag on EditorCanvas at (0,0) and interior.
  {
   QImage hd(1920,1080,QImage::Format_RGB32);hd.fill(QColor("#20242c"));
   EditDocument doc(hd);
   EditorCanvas canvas(doc);canvas.resize(1121,741);canvas.fit();
   const double scale=canvas.zoom();
   const QPointF offset((canvas.width()-hd.width()*scale)/2.0,(canvas.height()-hd.height()*scale)/2.0);
   auto toWidgetPt=[&](QPointF img){return offset+img*scale;};
   for(const bool atEdge:{true,false}){
    const Shape orig=makeLabel(Shape::Kind::Text,mediumFive,atEdge?12:28,atEdge?QPoint(0,0):QPoint(300,300));
    const quint64 id=doc.add(orig);
    canvas.setTool(Tool::Text);canvas.select(id);
    const QPointF tl=toWidgetPt(QPointF(orig.rect.topLeft()));
    const QPointF br=toWidgetPt(QPointF(orig.rect.left()+orig.rect.width(),orig.rect.top()+orig.rect.height()));
    const QPointF target=atEdge?(tl+(br-tl)*18.0):(tl+(br-tl)*3.0);
    QTest::mousePress(&canvas,Qt::LeftButton,{},br.toPoint());
    QVERIFY(doc.inGesture());
    QTest::mouseMove(&canvas,target.toPoint());
    const Shape dragged=*doc.find(id);
    QTest::mouseRelease(&canvas,Qt::LeftButton,{},target.toPoint());
    QVERIFY(!doc.inGesture());
    // Compute exact reference for the same projected drag scale.
    const QRectF exact(orig.rect);
    const QPointF imgNow=(QPointF(target.toPoint())-offset)/scale;
    const QPointF diag=exact.bottomRight()-exact.topLeft();
    const double projScale=std::max(0.0,QPointF::dotProduct(imgNow-exact.topLeft(),diag)/QPointF::dotProduct(diag,diag));
    Shape req=orig;req.fontPixels=std::clamp(int(std::lround(orig.fontPixels*projScale)),minimumFontPixels,maximumFontPixels);
    const Shape expected=referenceDirect(doc,orig,req,4);
    QCOMPARE(dragged.fontPixels,expected.fontPixels);
    QCOMPARE(dragged.rect,expected.rect);
    QVERIFY(doc.remove(id));
   }
  }
 }
 void editorCanvasCachePixelEquivalenceAndInvalidation(){
  const auto prevScheme=Theme::scheme();
  const auto restoreScheme=qScopeGuard([prevScheme]{Theme::setScheme(prevScheme);});

  auto imageDiffStats=[](const QImage& a,const QImage& b){
   struct Stats {int maxDiff=0;int gt8=0;};
   Stats s;
   const QImage ia=a.convertToFormat(QImage::Format_ARGB32);
   const QImage ib=b.convertToFormat(QImage::Format_ARGB32);
   if(ia.size()!=ib.size()){s.maxDiff=255;s.gt8=ia.width()*ia.height()+1;return s;}
   for(int y=0;y<ia.height();++y){
    const auto* ra=reinterpret_cast<const QRgb*>(ia.constScanLine(y));
    const auto* rb=reinterpret_cast<const QRgb*>(ib.constScanLine(y));
    for(int x=0;x<ia.width();++x){
     const int d=std::max({std::abs(qRed(ra[x])-qRed(rb[x])),
                           std::abs(qGreen(ra[x])-qGreen(rb[x])),
                           std::abs(qBlue(ra[x])-qBlue(rb[x]))});
     if(d>s.maxDiff)s.maxDiff=d;
     if(d>8)++s.gt8;
    }
   }
   return s;
  };

  // 1. Ui::paintImageShadow matches the 13-path reference on Dark across DPR 1.0, 1.25, 1.5, 2.0
  //    for exact-grid (cached 9-slice), off-grid integer, and fractional rects, and is a no-op on Light.
  auto refShadow=[](QImage& img,const QRectF& target){
   QPainter p(&img);
   p.setRenderHint(QPainter::Antialiasing);
   p.setBrush(Qt::NoBrush);
   for(int spread=12;spread>=0;--spread){
    const int alpha=int(std::lround(89*std::exp(-spread*spread/32.0)));
    p.setPen(QPen(QColor(0,0,0,alpha),1));
    p.drawPath(Ui::roundedPath(QRectF(target.translated(0,2).adjusted(-spread,-spread,spread,spread)),spread,Ui::AllCorners,0));
   }
  };
  Theme::setScheme(Theme::Scheme::Dark);
  for(const qreal dpr:{1.0,1.25,1.5,2.0}){
   const QSize px(int(std::lround(220*dpr)),int(std::lround(170*dpr)));
   // Exact-grid rect (outer corners land on whole device pixels at 1.0, 1.25, 1.5, 2.0 -> cached 9-slice).
   {
    const QRectF frame(24,22,140,92);
    QImage got(px,QImage::Format_ARGB32_Premultiplied);got.setDevicePixelRatio(dpr);got.fill(Qt::white);
    QImage ref(px,QImage::Format_ARGB32_Premultiplied);ref.setDevicePixelRatio(dpr);ref.fill(Qt::white);
    {QPainter p(&got);Ui::paintImageShadow(p,frame);}
    refShadow(ref,frame);
    const auto d=imageDiffStats(got,ref);
    QVERIFY2(d.maxDiff<=2&&d.gt8==0,qPrintable(QString("shadow exactGrid dpr=%1 maxDiff=%2 gt8=%3").arg(dpr).arg(d.maxDiff).arg(d.gt8)));
   }
   // Off-grid integer rect at 1.25x and 1.5x (falls back to direct path, zero subpixel shift).
   {
    const QRectF frame(25,24,140,90);
    QImage got(px,QImage::Format_ARGB32_Premultiplied);got.setDevicePixelRatio(dpr);got.fill(Qt::white);
    QImage ref(px,QImage::Format_ARGB32_Premultiplied);ref.setDevicePixelRatio(dpr);ref.fill(Qt::white);
    {QPainter p(&got);Ui::paintImageShadow(p,frame);}
    refShadow(ref,frame);
    const auto d=imageDiffStats(got,ref);
    QVERIFY2(d.maxDiff<=2&&d.gt8==0,qPrintable(QString("shadow offGridInt dpr=%1 maxDiff=%2 gt8=%3").arg(dpr).arg(d.maxDiff).arg(d.gt8)));
   }
   // Fractional rect on Dark canvas well background (direct path on every DPR).
   {
    const QRectF frame(24.0,24.21875,140.0,90.5625);
    const QColor well=Theme::current().well;
    QImage got(px,QImage::Format_ARGB32_Premultiplied);got.setDevicePixelRatio(dpr);got.fill(well);
    QImage ref(px,QImage::Format_ARGB32_Premultiplied);ref.setDevicePixelRatio(dpr);ref.fill(well);
    {QPainter p(&got);Ui::paintImageShadow(p,frame);}
    refShadow(ref,frame);
    const auto d=imageDiffStats(got,ref);
    QVERIFY2(d.maxDiff<=2&&d.gt8==0,qPrintable(QString("shadow fractional dpr=%1 maxDiff=%2 gt8=%3").arg(dpr).arg(d.maxDiff).arg(d.gt8)));
   }
  }
  Theme::setScheme(Theme::Scheme::Light);
  {
   QImage light(200,150,QImage::Format_ARGB32_Premultiplied);light.fill(Qt::white);
   {QPainter p(&light);Ui::paintImageShadow(p,QRectF(24,24,140,90));}
   QCOMPARE(light.pixelColor(24,116),QColor(Qt::white));
  }

  // 2. High-contrast synthetic base + text labels + redaction mask: verify cached rendering
  //    matches uncached direct rendering across DPR 1.0, 1.25, 1.5, 2.0, fitted & panned, Light & Dark.
  QImage base(1600,900,QImage::Format_RGB32);
  base.fill(QColor(0xf4,0xf6,0xf8));
  {
   QPainter p(&base);
   p.fillRect(0,0,1600,90,QColor(0x2b,0x30,0x3a));
   p.fillRect(0,90,260,810,QColor(0xe6,0xea,0xf0));
   p.fillRect(960,140,540,340,QColor(0x22,0xc5,0x5e));
   QFont f;f.setPixelSize(28);p.setFont(f);p.setPen(QColor(0x1e,0x20,0x24));
   for(int r=0;r<12;++r)p.drawText(300,150+r*56,QStringLiteral("Pixel equivalence row %1: 0123456789 ABCDEF").arg(r));
  }
  EditDocument doc(base);
  const QRect redactBox(341,203,277,139);
  Shape redact;redact.kind=Shape::Kind::Redact;redact.rect=redactBox;
  doc.add(redact);
  Shape tSmall;tSmall.kind=Shape::Kind::Text;tSmall.text=QStringLiteral("Sharp 16px: Il1O0");tSmall.fontPixels=16;tSmall.color=QColor(255,255,255);tSmall.rect=QRect(120,120,260,24);
  doc.add(tSmall);
  Shape tMed;tMed.kind=Shape::Kind::Text;tMed.text=QStringLiteral("Accent 18px label");tMed.fontPixels=18;tMed.color=QColor(220,38,38);tMed.rect=QRect(320,420,260,28);
  doc.add(tMed);
  Shape tLarge;tLarge.kind=Shape::Kind::Text;tLarge.text=QStringLiteral("First");tLarge.fontPixels=48;tLarge.color=QColor(59,130,246);tLarge.rect=QRect(680,220,240,64);
  const quint64 textId=doc.add(tLarge);

  // Odd logical canvas size forces fractional fitted placement and non-integer scaled dimensions.
  EditorCanvas canvas(doc);
  canvas.resize(521,361);
  auto grab=[&](EditorCanvas& targetCanvas,qreal dpr){
   QImage out(int(std::lround(targetCanvas.width()*dpr)),int(std::lround(targetCanvas.height()*dpr)),QImage::Format_RGB32);
   out.setDevicePixelRatio(dpr);
   targetCanvas.render(&out);
   return out;
  };
  auto assertMatchesDirect=[&](EditorCanvas& targetCanvas,qreal dpr,const QString& label){
   targetCanvas.setRenderCachesEnabled(false);
   const QImage direct=grab(targetCanvas,dpr);
   targetCanvas.setRenderCachesEnabled(true);
   const QImage warm=grab(targetCanvas,dpr);
   const QImage hit=grab(targetCanvas,dpr);
   const auto dw=imageDiffStats(warm,direct);
   const auto dh=imageDiffStats(hit,direct);
   // 8-bit ARGB32_Premultiplied compositing of high-contrast antialiased stroke+fill edges can differ by <= 6/255.
   QVERIFY2(dw.maxDiff<=6&&dw.gt8==0,qPrintable(QString("%1 warm dpr=%2 maxDiff=%3 gt8=%4").arg(label).arg(dpr).arg(dw.maxDiff).arg(dw.gt8)));
   QVERIFY2(dh.maxDiff<=6&&dh.gt8==0,qPrintable(QString("%1 hit dpr=%2 maxDiff=%3 gt8=%4").arg(label).arg(dpr).arg(dh.maxDiff).arg(dh.gt8)));
  };

  for(const auto scheme:{Theme::Scheme::Dark,Theme::Scheme::Light}){
   Theme::setScheme(scheme);
   const QString themeTag=scheme==Theme::Scheme::Dark?QStringLiteral("dark"):QStringLiteral("light");
   for(const qreal dpr:{1.0,1.25,1.5,2.0}){
    canvas.fit();
    QVERIFY(canvas.zoom()<0.85);
    assertMatchesDirect(canvas,dpr,themeTag+QStringLiteral("_fitted"));

    // Zoomed-out pan (effectiveScale <= 0.85): test integer pan, fractional pan, and settled repaint.
    const double panZoom=std::min(0.6,0.75/dpr);
    canvas.setZoom(panZoom);
    assertMatchesDirect(canvas,dpr,themeTag+QStringLiteral("_zoomed"));
    const quint64 rebuildsBeforePan=canvas.scaledBaseRebuilds();
    const quint64 textRebuildsBeforePan=canvas.textSpriteRebuilds();
    QVERIFY(rebuildsBeforePan>=1);
    QVERIFY(textRebuildsBeforePan>=1);

    // Whole device-pixel pan delta keeps phase across 1.0, 1.25, 1.5, 2.0 (0 rebuilds even after settling: real cache hit).
    canvas.panBy(QPointF(-40.0,-32.0));
    grab(canvas,dpr);
    const QImage pannedInt=grab(canvas,dpr);
    QCOMPARE(canvas.scaledBaseRebuilds(),rebuildsBeforePan);
    QCOMPARE(canvas.textSpriteRebuilds(),textRebuildsBeforePan);
    canvas.setRenderCachesEnabled(false);
    const QImage pannedIntDirect=grab(canvas,dpr);
    canvas.setRenderCachesEnabled(true);
    const auto dInt=imageDiffStats(pannedInt,pannedIntDirect);
    QVERIFY2(dInt.maxDiff<=6&&dInt.gt8==0,qPrintable(QString("%1 pan_int dpr=%2 maxDiff=%3 gt8=%4").arg(themeTag).arg(dpr).arg(dInt.maxDiff).arg(dInt.gt8)));

    // Prime cache again before testing fractional pan bypass (0 base & text rebuilds during active pan, direct pixels).
    grab(canvas,dpr);
    const quint64 rebuildsBeforeFrac=canvas.scaledBaseRebuilds();
    const quint64 textRebuildsBeforeFrac=canvas.textSpriteRebuilds();
    canvas.panBy(QPointF(-25.25,-10.25));
    const QImage pannedFrac=grab(canvas,dpr);
    QCOMPARE(canvas.scaledBaseRebuilds(),rebuildsBeforeFrac);
    QCOMPARE(canvas.textSpriteRebuilds(),textRebuildsBeforeFrac);
    canvas.setRenderCachesEnabled(false);
    const QImage pannedFracDirect=grab(canvas,dpr);
    canvas.setRenderCachesEnabled(true);
    const auto dFrac=imageDiffStats(pannedFrac,pannedFracDirect);
    QVERIFY2(dFrac.maxDiff<=6&&dFrac.gt8==0,qPrintable(QString("%1 pan_frac dpr=%2 maxDiff=%3 gt8=%4").arg(themeTag).arg(dpr).arg(dFrac.maxDiff).arg(dFrac.gt8)));

    // Stationary repaint at the settled fractional pan position matches direct rendering.
    assertMatchesDirect(canvas,dpr,themeTag+QStringLiteral("_pan_settled"));
   }
  }

  // 3. Transparent ARGB32 base + redaction + text matches direct rendering across DPR 1.0, 1.25, 1.5.
  QImage alphaBase(1200,800,QImage::Format_ARGB32);alphaBase.fill(qRgba(20,30,40,180));
  {QPainter p(&alphaBase);p.fillRect(180,140,420,260,qRgba(220,38,38,255));p.fillRect(680,400,360,240,qRgba(34,197,94,255));}
  EditDocument alphaDoc(alphaBase);
  Shape alphaRedact;alphaRedact.kind=Shape::Kind::Redact;alphaRedact.rect=QRect(261,183,187,113);alphaDoc.add(alphaRedact);
  Shape alphaText;alphaText.kind=Shape::Kind::Text;alphaText.text=QStringLiteral("Alpha 18px");alphaText.fontPixels=18;alphaText.color=QColor(255,255,255);alphaText.rect=QRect(200,480,220,28);alphaDoc.add(alphaText);
  EditorCanvas alphaCanvas(alphaDoc);alphaCanvas.resize(521,361);alphaCanvas.fit();
  Theme::setScheme(Theme::Scheme::Dark);
  for(const qreal dpr:{1.0,1.25,1.5})assertMatchesDirect(alphaCanvas,dpr,QStringLiteral("alpha_dark_fitted"));

  // 4. Redaction edge sanitization under fitted AND fractional pan: secret variants must be bit-identical.
  QImage secA=base.copy(),secB=base.copy();
  {QPainter p(&secA);p.fillRect(redactBox,Qt::red);}
  {QPainter p(&secB);p.fillRect(redactBox,Qt::cyan);}
  EditDocument docA(secA),docB(secB);
  docA.add(redact);docB.add(redact);
  EditorCanvas canvasA(docA),canvasB(docB);
  canvasA.resize(521,361);canvasB.resize(521,361);
  for(const qreal dpr:{1.0,1.25,1.5}){
   canvasA.fit();canvasB.fit();
   QCOMPARE(grab(canvasA,dpr),grab(canvasB,dpr));
   const double panZoom=std::min(0.6,0.75/dpr);
   canvasA.setZoom(panZoom);canvasB.setZoom(panZoom);
   grab(canvasA,dpr);grab(canvasB,dpr);
   grab(canvasA,dpr);grab(canvasB,dpr);
   canvasA.panBy(QPointF(-25.25,-10.25));canvasB.panBy(QPointF(-25.25,-10.25));
   QCOMPARE(grab(canvasA,dpr),grab(canvasB,dpr));
   QCOMPARE(grab(canvasA,dpr),grab(canvasB,dpr));
  }

  // 5. Cache invalidation on theme, DPR, text edit, undo/redo, zoom, and full-res vector export.
  Theme::setScheme(Theme::Scheme::Dark);
  canvas.fit();
  grab(canvas,1.0);
  const QImage dark1x=grab(canvas,1.0);
  const QImage dark2x=grab(canvas,2.0);
  QCOMPARE(dark2x.size(),QSize(canvas.width()*2,canvas.height()*2));
  Theme::setScheme(Theme::Scheme::Light);
  const QImage light1x=grab(canvas,1.0);
  QVERIFY(light1x!=dark1x);

  Theme::setScheme(Theme::Scheme::Dark);
  auto edited=*doc.find(textId);edited.text=QStringLiteral("Updated");edited.color=QColor(245,158,11);
  QVERIFY(doc.replace(edited));
  canvas.documentChanged();
  const QImage afterEdit=grab(canvas,1.0);
  QVERIFY(afterEdit!=dark1x);
  QVERIFY(doc.undo());canvas.documentChanged();
  QCOMPARE(grab(canvas,1.0),dark1x);
  QVERIFY(doc.redo());canvas.documentChanged();
  QCOMPARE(grab(canvas,1.0),afterEdit);

  canvas.actualSize();
  const QImage at100=grab(canvas,1.0);
  QVERIFY(at100!=afterEdit);
  canvas.fit();
  const QImage refitDirect=grab(canvas,1.0);
  const auto dRefit=imageDiffStats(refitDirect,afterEdit);
  QVERIFY2(dRefit.maxDiff<=6&&dRefit.gt8==0,qPrintable(QString("refit direct maxDiff=%1 gt8=%2").arg(dRefit.maxDiff).arg(dRefit.gt8)));
  QCOMPARE(grab(canvas,1.0),afterEdit);

  // 6. Active zoom/resize skip scaledBase rebuilds until settled; high-zoom 800% avoids text
  //    sprite thrashing; offscreen labels are skipped while partially visible labels stay painted.
  const quint64 rebuildsBeforeZoom=canvas.scaledBaseRebuilds();
  canvas.setZoom(0.42);
  grab(canvas,1.0);
  QCOMPARE(canvas.scaledBaseRebuilds(),rebuildsBeforeZoom);
  canvas.setZoom(0.48);
  const QImage activeZoomImg=grab(canvas,1.0);
  QCOMPARE(canvas.scaledBaseRebuilds(),rebuildsBeforeZoom);
  const QImage settledZoomImg=grab(canvas,1.0);
  QCOMPARE(canvas.scaledBaseRebuilds(),rebuildsBeforeZoom+1);
  const auto dZoom=imageDiffStats(settledZoomImg,activeZoomImg);
  QVERIFY2(dZoom.maxDiff<=6&&dZoom.gt8==0,qPrintable(QString("settled zoom maxDiff=%1 gt8=%2").arg(dZoom.maxDiff).arg(dZoom.gt8)));
  grab(canvas,1.0);
  QCOMPARE(canvas.scaledBaseRebuilds(),rebuildsBeforeZoom+1);

  canvas.fit();
  grab(canvas,1.0);
  grab(canvas,1.0);
  auto resizeCanvas=[&](QSize next){
   const QSize prev=canvas.size();
   canvas.resize(next);
   QResizeEvent ev(next,prev);
   QCoreApplication::sendEvent(&canvas,&ev);
  };
  const quint64 rebuildsBeforeResize=canvas.scaledBaseRebuilds();
  resizeCanvas(QSize(581,391));
  grab(canvas,1.0);
  QCOMPARE(canvas.scaledBaseRebuilds(),rebuildsBeforeResize);
  resizeCanvas(QSize(641,431));
  grab(canvas,1.0);
  QCOMPARE(canvas.scaledBaseRebuilds(),rebuildsBeforeResize);
  grab(canvas,1.0);
  QCOMPARE(canvas.scaledBaseRebuilds(),rebuildsBeforeResize+1);
  grab(canvas,1.0);
  QCOMPARE(canvas.scaledBaseRebuilds(),rebuildsBeforeResize+1);
  resizeCanvas(QSize(521,361));
  grab(canvas,1.0);

  // High-zoom (800%) with 8 labels falls back to direct drawing with zero sprite rebuilds.
  QList<quint64> extraTextIds;
  for(int i=0;i<5;++i){
   Shape extra;extra.kind=Shape::Kind::Text;extra.text=QStringLiteral("Zoom label %1").arg(i);
   extra.fontPixels=32;extra.color=QColor(255,255,255);extra.rect=QRect(120+i*155,160+i*68,220,40);
   extraTextIds.append(doc.add(extra));
  }
  canvas.documentChanged();
  canvas.setZoom(8.0);
  grab(canvas,1.0);
  const quint64 textRebuildsAt800=canvas.textSpriteRebuilds();
  const QImage zoom800Cached=grab(canvas,1.0);
  QCOMPARE(canvas.textSpriteRebuilds(),textRebuildsAt800);
  canvas.setRenderCachesEnabled(false);
  const QImage zoom800Direct=grab(canvas,1.0);
  canvas.setRenderCachesEnabled(true);
  const auto d800=imageDiffStats(zoom800Cached,zoom800Direct);
  QVERIFY2(d800.maxDiff<=6&&d800.gt8==0,qPrintable(QString("zoom800 maxDiff=%1 gt8=%2").arg(d800.maxDiff).arg(d800.gt8)));

  // Partially visible label across viewport edge still matches direct rendering; offscreen labels skip caching.
  canvas.actualSize();
  canvas.panBy(QPointF(500.0,300.0)); // top-left of image in view, lower/right labels offscreen
  {
   // Verify at least one label genuinely crosses the viewport edge (partially clipped) and one is fully offscreen.
   const QRectF visImg(canvas.visibleImageRect());
   bool hasPartial=false,hasOffscreen=false;
   for(const auto& s:doc.shapes()){
    if(s.kind!=Shape::Kind::Text)continue;
    const QRectF br=textOutputBounds(s);
    if(visImg.intersects(br)&&!visImg.contains(br))hasPartial=true;
    if(!visImg.intersects(br))hasOffscreen=true;
   }
   QVERIFY2(hasPartial,"expected at least one label crossing viewport edge");
   QVERIFY2(hasOffscreen,"expected at least one label fully offscreen");
  }
  assertMatchesDirect(canvas,1.0,QStringLiteral("partial_clip_edge"));
  canvas.panBy(QPointF(-1200.0,-700.0)); // pan to bottom-right empty corner where no labels intersect
  canvas.setRenderCachesEnabled(false);
  grab(canvas,1.0);
  canvas.setRenderCachesEnabled(true);
  const quint64 textRebuildsOffscreen=canvas.textSpriteRebuilds();
  grab(canvas,1.0);
  grab(canvas,1.0);
  QCOMPARE(canvas.textSpriteRebuilds(),textRebuildsOffscreen);
  for(const quint64 id:extraTextIds)doc.remove(id);
  canvas.documentChanged();

  // Full-resolution export render() remains crisp full-res vector text.
  const QImage exported=doc.render();
  QCOMPARE(exported.size(),base.size());
  int amberPixels=0;
  for(int y=200;y<320;++y)for(int x=660;x<960;++x){const auto c=exported.pixelColor(x,y);if(c.red()>220&&c.green()>130&&c.blue()<60)++amberPixels;}
  QVERIFY2(amberPixels>250,qPrintable(QString("full-res vector text missing: amberPixels=%1").arg(amberPixels)));

  // textOutputBounds cache tracks shape movement accurately.
  auto moved=*doc.find(textId);
  const QRectF b0=textOutputBounds(moved);
  moved.rect.translate(37,-19);
  const QRectF b1=textOutputBounds(moved);
  QCOMPARE(b1,b0.translated(37,-19));
 }

 // #4522: 100% in the image editor draws 1 image pixel per 1 physical screen
 // pixel across 125/150/175%, Fit counts in physical pixels, monitor DPR
 // changes update Fit without jumping custom zoom, and exports stay byte-identical.
 void scaledDisplayPhysicalPixelZoom(){
  const auto resetScale=qScopeGuard([]{EditorCanvas::setDisplayScaleOverrideForTesting(0.0);});
  QImage base(900,500,QImage::Format_RGB32);
  base.fill(QColor(30,34,44));
  {
   QPainter p(&base);
   p.fillRect(100,100,200,100,QColor(255,0,255));
   for(int x=100;x<500;++x)p.fillRect(x,240,1,80,(x%2)==0?Qt::white:Qt::black);
  }
  auto renderAt=[](EditorCanvas& canvas,double dpr){
   QImage out(qRound(canvas.width()*dpr),qRound(canvas.height()*dpr),QImage::Format_ARGB32_Premultiplied);
   out.setDevicePixelRatio(dpr);
   out.fill(Qt::transparent);
   QPainter p(&out);
   canvas.render(&p);
   return out;
  };
  for(const double dpr:{1.0,1.25,1.5,1.75}){
   EditorCanvas::setDisplayScaleOverrideForTesting(dpr);
   EditDocument doc(base);
   EditorCanvas canvas(doc);
   canvas.resize(960,600);
   canvas.actualSize();
   QVERIFY(std::abs(canvas.zoom()-1.0)<1e-6);
   const QImage frame=renderAt(canvas,dpr);
   int minX=frame.width(),minY=frame.height(),maxX=-1,maxY=-1;
   for(int y=0;y<frame.height();++y){
    const auto* row=reinterpret_cast<const QRgb*>(frame.constScanLine(y));
    for(int x=0;x<frame.width();++x){
     if(qRed(row[x])>240&&qGreen(row[x])<15&&qBlue(row[x])>240){
      minX=std::min(minX,x);maxX=std::max(maxX,x);
      minY=std::min(minY,y);maxY=std::max(maxY,y);
     }
    }
   }
   QCOMPARE(maxX-minX+1,200);
   QCOMPARE(maxY-minY+1,100);
   // 1px alternating stripes 140 px below magenta top must stay crisp 0/255 with no blur.
   const int stripeY=minY+160;
   const auto* stripeRow=reinterpret_cast<const QRgb*>(frame.constScanLine(stripeY));
   for(int i=0;i<400;++i){
    const int expected=(i%2)==0?255:0;
    QCOMPARE(qRed(stripeRow[minX+i]),expected);
   }
  }

  // Fit on a large image counts physical pixels; small images cap at 100% physical.
  QImage large(1920,1080,QImage::Format_RGB32);large.fill(QColor(24,28,36));
  EditDocument largeDoc(large);
  EditorWindow window(largeDoc);
  window.resize(1100,600);
  EditorCanvas::setDisplayScaleOverrideForTesting(1.0);
  window.show();
  QVERIFY(putgd::test::waitForWindowExposed(&window));
  window.canvas().fit();
  const double fit1x=window.canvas().zoom();
  const QSize canvasSz=window.canvas().size();
  const double expected1x=std::min({1.0,(canvasSz.width()-32.0)/1920.0,(canvasSz.height()-32.0)/1080.0});
  QVERIFY(std::abs(fit1x-expected1x)<1e-6);

  // Moving from 100% to 150% updates Fit percentage and toolbar button text.
  EditorCanvas::setDisplayScaleOverrideForTesting(1.5);
  emit window.windowHandle()->screenChanged(window.screen());
  const double fit15x=window.canvas().zoom();
  const double expected15x=std::min({1.0,((canvasSz.width()-32.0)*1.5)/1920.0,((canvasSz.height()-32.0)*1.5)/1080.0});
  QVERIFY(std::abs(fit15x-expected15x)<1e-6);
  QVERIFY(fit15x>fit1x*1.4);
  auto* zoomButton=window.findChild<QToolButton*>("editorZoom");
  QVERIFY(zoomButton);
  QCOMPARE(zoomButton->text(),putgd::strings::editor::editor_window::fit_percent(int(std::lround(fit15x*100))));

  // Small image at 150% Fit caps at 100% physical (never enlarges past 1:1).
  {
   QImage small(400,200,QImage::Format_RGB32);small.fill(Qt::black);
   EditDocument smallDoc(small);
   EditorCanvas smallCanvas(smallDoc);
   smallCanvas.resize(800,480);
   smallCanvas.fit();
   QCOMPARE(smallCanvas.zoom(),1.0);
  }

  // Remembered custom zoom (!fitted) must not jump across 100% <-> 150% monitor changes.
  window.canvas().setZoom(1.35);
  QVERIFY(!window.canvas().fitted());
  const QPoint beforeCenter=window.canvas().visibleImageRect().center();
  EditorCanvas::setDisplayScaleOverrideForTesting(1.0);
  window.canvas().handleDevicePixelRatioChange();
  QVERIFY(std::abs(window.canvas().zoom()-1.35)<1e-6);
  QVERIFY(!window.canvas().fitted());
  QCOMPARE(zoomButton->text(),QStringLiteral("135%"));
  QVERIFY(std::abs(window.canvas().visibleImageRect().center().x()-beforeCenter.x())<=2);
  QVERIFY(std::abs(window.canvas().visibleImageRect().center().y()-beforeCenter.y())<=2);
  EditorCanvas::setDisplayScaleOverrideForTesting(1.5);
  window.canvas().handleDevicePixelRatioChange();
  QVERIFY(std::abs(window.canvas().zoom()-1.35)<1e-6);
  QCOMPARE(zoomButton->text(),QStringLiteral("135%"));

  // Wheel zoom at 150% updates physical zoom smoothly.
  const double beforeWheel=window.canvas().zoom();
  QWheelEvent wheel(QPointF(window.canvas().width()/2.0,window.canvas().height()/2.0),
                    window.canvas().mapToGlobal(QPointF(window.canvas().width()/2.0,window.canvas().height()/2.0)),
                    QPoint(),QPoint(0,120),Qt::NoButton,Qt::ControlModifier,Qt::NoScrollPhase,false);
  QCoreApplication::sendEvent(&window.canvas(),&wheel);
  QVERIFY(window.canvas().zoom()>beforeWheel);

  // Same edits (arrow, text, redaction, blur, crop) produce byte-for-byte identical saved PNG at 100% and 150%.
  auto exportAt=[&](double dpr,QByteArray& bytes){
   EditorCanvas::setDisplayScaleOverrideForTesting(dpr);
   EditDocument doc(base);
   EditorCanvas canvas(doc);
   canvas.resize(960,600);
   canvas.actualSize();
   canvas.setTool(Tool::Arrow);
   const quint64 aId=canvas.placeMark();
   QVERIFY(aId);
   QVERIFY(canvas.setSelectionGeometry(QRect(120,120,160,60)));
   canvas.setTool(Tool::Text);
   canvas.placeMark();
   auto* textEdit=canvas.findChild<QLineEdit*>("annotationText");
   QVERIFY(textEdit);
   QTest::keyClicks(textEdit,"Sample note");
   QTest::keyClick(textEdit,Qt::Key_Return);
   canvas.setTool(Tool::Redact);
   const quint64 rId=canvas.placeMark();
   QVERIFY(rId);
   QVERIFY(canvas.setSelectionGeometry(QRect(120,110,80,40)));
   canvas.setTool(Tool::Blur);
   const quint64 bId=canvas.placeMark();
   QVERIFY(bId);
   QVERIFY(canvas.setSelectionGeometry(QRect(240,240,140,70)));
   canvas.setTool(Tool::Crop);
   QVERIFY(canvas.setSelectionGeometry(QRect(50,50,600,350)));
   QVERIFY(canvas.applyCrop());
   QBuffer buf(&bytes);QVERIFY(buf.open(QIODevice::WriteOnly));
   QVERIFY(doc.render().save(&buf,"PNG"));
  };
  QByteArray png150,png100;
  exportAt(1.5,png150);
  exportAt(1.0,png100);
  QVERIFY(!png150.isEmpty());
  QCOMPARE(png150,png100);
 }
 // #4621: default editor width holds the entire toolbar on one row at normal and larger text sizes
 // whenever the screen allows, and still wraps cleanly on a narrow window or small screen.
 void defaultWidthKeepsToolbarOnOneRowAndWrapsWhenNarrow(){
  auto verifyAtScale=[](double fontMultiplier,int& outNeeded){
   const QFont savedFont=QApplication::font();
   const auto restore=qScopeGuard([&]{QApplication::setFont(savedFont);Ui::apply(*qApp);});
   if(fontMultiplier>1.0){
    QFont larger=savedFont;
    larger.setPointSizeF((larger.pointSizeF()>0?larger.pointSizeF():10.0)*fontMultiplier);
    QApplication::setFont(larger);
    Ui::apply(*qApp);
   }
   QImage small(320,200,QImage::Format_RGB32);small.fill(QColor("#20242c"));
   EditDocument doc(small);
   EditorWindow window(doc);
   const int needed=window.toolbarSingleRowWidth();
   outNeeded=needed;
   QVERIFY2(needed>900,qPrintable(QStringLiteral("Expected toolbar width > 900, got %1").arg(needed)));
   // Small screen cap still stays at 90% of available width.
   QCOMPARE(EditorWindow::initialSize(small.size(),QSize(800,600),needed).width(),720);
   // On a 1920x1080 screen, initialSize widens to hold one full toolbar row.
   const QSize desktopSize=EditorWindow::initialSize(small.size(),QSize(1920,1080),needed);
   QCOMPARE(desktopSize.width(),needed);
   window.resize(desktopSize);
   window.show();
   QVERIFY(putgd::test::waitForWindowExposed(&window));
   QApplication::processEvents();
   auto* undo=toolbarButton(window,putgd::strings::editor::editor_window::undo_ctrl_z());
   auto* redo=toolbarButton(window,putgd::strings::editor::editor_window::redo_ctrl_shift_z());
   auto* zoom=window.findChild<QToolButton*>("editorZoom");
   auto* select=toolbarButton(window,putgd::strings::editor::editor_window::select_move());
   auto* insert=window.findChild<QToolButton*>("editorInsertImage");
   QVERIFY(undo&&redo&&zoom&&select&&insert);
   QVERIFY(insert->isVisible());
   const int rowY=select->mapTo(&window,QPoint(0,0)).y();
   QCOMPARE(undo->mapTo(&window,QPoint(0,0)).y(),rowY);
   QCOMPARE(redo->mapTo(&window,QPoint(0,0)).y(),rowY);
   QCOMPARE(zoom->mapTo(&window,QPoint(0,0)).y(),rowY);
   // Narrowing the window manually still wraps Undo/Redo/Zoom onto a second row.
   window.resize(760,620);
   QApplication::processEvents();
   QVERIFY(undo->mapTo(&window,QPoint(0,0)).y()>select->mapTo(&window,QPoint(0,0)).y());
  };
  int w100=0,w125=0;
  verifyAtScale(1.0,w100);
  if(QTest::currentTestFailed())return;
  verifyAtScale(1.25,w125);
  if(QTest::currentTestFailed())return;
  QVERIFY2(w125>w100,qPrintable(QStringLiteral("Expected 1.25x text toolbar (%1) > 1.0x (%2)").arg(w125).arg(w100)));
 }
};
QTEST_MAIN(EditorWindowTest)
#include "test_editor_window.moc"

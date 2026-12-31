// The layer-shell region selector's own state, on Qt's offscreen platform with
// two monitors: no compositor, so the test sends the events one would.
#include "core/ScreenReading.h"
#include "platform/wayland/LayerShellRegionOverlay.h"
#include <QApplication>
#include <QCursor>
#include <QEnterEvent>
#include <QScreen>
#include <QScopeGuard>
#include <QTest>
#include <latch>
#include "fixtures/Waits.h"
namespace putgd {
class WaylandRegionOverlayTest:public QObject {
 Q_OBJECT
 static QWidget* surfaceOn(QScreen* screen){
  for(auto* widget:QApplication::topLevelWidgets())if(widget->objectName()=="putgd-wayland-region-overlay"&&widget->geometry()==screen->geometry())return widget;
  return nullptr;
 }
 static void enter(QScreen* screen){const QPointF at(20,20);QEnterEvent event(at,at,at+screen->geometry().topLeft());QCoreApplication::sendEvent(surfaceOn(screen),&event);}
 static QList<CaptureFrame> layout(){
  QList<CaptureFrame> frames;for(auto* screen:QGuiApplication::screens()){CaptureFrame frame;frame.logicalRect=screen->geometry();frame.identity=screen->name();frames.append(frame);}
  return frames;
 }
 struct Paints:QObject {int count=0;bool eventFilter(QObject*,QEvent* event)override{count+=event->type()==QEvent::Paint;return false;}};
private slots:
 void screenColorUsesOriginalPixelsAndArrowSteps(){
  QImage pixels(150,150,QImage::Format_RGB32);pixels.fill(Qt::black);
  pixels.setPixelColor(16,15,QColor(255,0,128));
  const QList<CaptureFrame> frames{{"one",QRectF(-100,0,100,100),pixels.rect(),1.5,0,pixels}};
  ScreenTool tool(frames);tool.start("hex",{-90,10});
  QCOMPARE(tool.reading()["pixels"].toArray(),(QJsonArray{15,15}));
  QKeyEvent right(QEvent::KeyPress,Qt::Key_Right,Qt::NoModifier);
  QCOMPARE(tool.key(right),RegionKeyAction::Change);
  tool.press({-90,10});QVERIFY(tool.release({-90,10}));
  const auto reading=tool.reading();
  QCOMPARE(reading["pixels"].toArray(),(QJsonArray{16,15}));
  QCOMPARE(screen::details(reading,"hex")["value"].toString(),QString("#FF0080"));
  QCOMPARE(screen::details(reading,"rgb")["value"].toString(),QString("rgb(255, 0, 128)"));
  QCOMPARE(screen::details(reading,"hsl")["value"].toString(),QString("hsl(330, 100%, 50%)"));
  QCOMPARE(screen::colorText(Qt::black,"hsl"),QString("hsl(0, 0%, 0%)"));
  QVERIFY(!screen::valid(reading,"ruler"));
  QVERIFY(!screen::valid({{"pixels",QJsonArray{1,2}},{"rgb",-1}},"rgb"));
  QKeyEvent escape(QEvent::KeyPress,Qt::Key_Escape,Qt::NoModifier);
  QCOMPARE(tool.key(escape),RegionKeyAction::Cancel);
 }
 void arrowsCrossScaledSeamOnePixelAtATime(){
  QImage a(100,100,QImage::Format_RGB32),b(200,200,QImage::Format_RGB32);
  a.fill(Qt::red);b.fill(Qt::blue);
  const QList<CaptureFrame> frames{{"left",QRectF(0,0,100,100),a.rect(),1,0,a},
                                   {"right",QRectF(100,0,100,100),b.rect(),2,0,b}};
  ScreenTool tool(frames);tool.start("hex",{99,40});
  QKeyEvent right(QEvent::KeyPress,Qt::Key_Right,Qt::NoModifier);
  tool.key(right);
  tool.press({99,40});QVERIFY(tool.release({99,40}));
  QCOMPARE(tool.reading()["pixels"].toArray(),(QJsonArray{0,81}));
  QCOMPARE(screen::details(tool.reading(),"hex")["value"].toString(),QString("#0000FF"));
 }
 void rulerMatchesSelectionAndLabelsMixedScales(){
  QImage a(150,150,QImage::Format_RGB32),b(100,100,QImage::Format_RGB32);
  const QList<CaptureFrame> frames{{"one",QRectF(0,0,100,100),a.rect(),1.5,0,a},
                                   {"two",QRectF(100,0,100,100),b.rect(),1,0,b}};
  ScreenTool tool(frames);tool.start("ruler",{10,10});
  tool.press({41,51});QVERIFY(!tool.release({11,11}));
  const auto result=screen::details(tool.reading(),"ruler");
  QCOMPARE(result["value"].toString(),QString("46 × 61 px"));
  QCOMPARE(result["logical"].toObject()["diagonal"].toDouble(),50.);
  QCOMPARE(regionOutputSize({11,11,30,40},frames),QSize(46,61));
  QVERIFY(!tool.move({50,60}));
  tool.press({90,20});tool.release({120,20});
  QVERIFY(!tool.reading().contains("pixels"));
  QCOMPARE(screen::details(tool.reading(),"ruler")["value"].toString(),QString("30 × 0 logical px"));
  tool.press({10,10});tool.move({20,20});tool.release({220,20});
  const auto held=tool.reading();
  QCOMPARE(held["logical"].toArray(),(QJsonArray{10,10,20,20}));
  QVERIFY(!tool.move({30,30}));
  tool.press({220,20});QVERIFY(!tool.move({40,40}));
  QCOMPARE(tool.reading(),held);
  tool.press({1,1});tool.release({1,9});
  QCOMPARE(screen::details(tool.reading(),"ruler")["value"].toString(),QString("0 × 13 px"));
 }

 // #4331: Capture window in the tray on Hyprland.
 void aClickTakesTheFrontWindowUnderThePointer(){
  QImage a(300,300,QImage::Format_RGB32),b(200,200,QImage::Format_RGB32);a.fill(Qt::gray);b.fill(Qt::gray);
  const QList<CaptureFrame> frames{{"one",QRectF(0,0,200,200),a.rect(),1.5,0,a},{"two",QRectF(200,0,200,200),b.rect(),1,0,b}};
  // A floating window across both monitors, put.gd's own window, and two tiled ones behind them.
  const QJsonArray windows{QJsonArray{150,50,100,100,true},QJsonArray{0,0,60,60,false},QJsonArray{0,0,200,200,true},QJsonArray{200,0,100,200,true}};
  ScreenTool tool(frames);tool.start("window",{160,60},windows);
  const auto under=[&tool](QPointF p){tool.move(p);return tool.reading()["window"].toInt(-1);};
  QCOMPARE(under({160,60}),0);QCOMPARE(under({249,60}),0);QCOMPARE(under({250,60}),3);QCOMPARE(under({100,100}),2);
  // Neither put.gd's window nor an empty part of the screen can be clicked.
  for(const QPointF p:{QPointF(10,10),QPointF(350,100)}){
   QCOMPARE(under(p),-1);tool.press(p);QVERIFY(!tool.release(p));
   QKeyEvent enter(QEvent::KeyPress,Qt::Key_Return,Qt::NoModifier);QCOMPARE(tool.key(enter),RegionKeyAction::Ignore);
  }
  QCOMPARE(under({249,60}),0);QVERIFY(screen::valid(tool.reading(),"window"));QVERIFY(!screen::valid({{"window",-1}},"window"));
  // The outline is on both monitors, the hint only where the pointer is.
  const QFontMetrics metrics{QFont()};const QRect screen(0,0,200,200);
  const auto left=tool.draw(0,screen,metrics),right=tool.draw(1,screen,metrics);
  QCOMPARE(left,QRegion(150,50,50,100)-QRect(156,56,44,88));
  QVERIFY(right.contains(QPoint(49,149)));QVERIFY(!right.contains(QPoint(20,60)));QVERIFY(right.boundingRect().right()>50);
  // Drawn the same in the light theme: the window under it can be dark.
  const auto scheme=Theme::scheme();const auto restore=qScopeGuard([scheme]{Theme::setScheme(scheme);});
  for(const auto theme:{Theme::Scheme::Dark,Theme::Scheme::Light}){
   Theme::setScheme(theme);QImage drawn(200,200,QImage::Format_RGB32);drawn.fill(Qt::gray);{QPainter p(&drawn);tool.draw(0,screen,metrics,&p);}
   QCOMPARE(drawn.pixelColor(150,100),QColor(Qt::black));QCOMPARE(drawn.pixelColor(152,100),Theme::palette(Theme::Scheme::Dark).accent);
   QCOMPARE(drawn.pixelColor(155,100),QColor(Qt::black));QCOMPARE(drawn.pixelColor(156,100),QColor(Qt::gray));
  }
  tool.press({249,60});QVERIFY(tool.release({249,60}));
  QKeyEvent escape(QEvent::KeyPress,Qt::Key_Escape,Qt::NoModifier);QCOMPARE(tool.key(escape),RegionKeyAction::Cancel);
 }

 // The offscreen platform has a pointer of its own on the first monitor and would report it there.
 void init(){QCursor::setPos(9000,9000);}
 // #2860: a compositor says where the pointer is only once the surfaces are up.
 void enterSavesTheMonitorUnderThePointer(){
  const auto screens=QGuiApplication::screens();QCOMPARE(screens.size(),2);const auto frames=layout();
  {
   LayerShellRegionOverlay overlay(frames);overlay.start();
   QVERIFY(surfaceOn(screens[0])&&surfaceOn(screens[1]));
   enter(screens[1]);
   QCOMPARE(overlay.hintScreen_,1);
   // Moving on afterwards changes nothing: the monitor is the one it opened on.
   enter(screens[0]);
   QTest::keyClick(surfaceOn(screens[0]),Qt::Key_Return);
   QCOMPARE(overlay.selection_,QRectF(screens[1]->geometry()));
  }
  // A monitor already chosen with the keyboard is kept.
  LayerShellRegionOverlay overlay(frames);overlay.start();
  QTest::keyClick(surfaceOn(screens[0]),Qt::Key_Tab);
  const int chosen=overlay.keyboardScreen_;
  enter(screens[1-chosen]);
  QCOMPARE(overlay.keyboardScreen_,chosen);
 }
 // Hyprland: the press catcher keeps the pointer and the keyboard until the pointer moves, and relays both.
 void aRelayedPointerAndKeySaveTheMonitorUnderThePointer(){
  const auto screens=QGuiApplication::screens();
  LayerShellRegionOverlay overlay(layout());overlay.setDeferKeyboard(true);overlay.start();
  overlay.relayPointer("enter",screens[1]->geometry().topLeft());
  overlay.takeKeyboard(Qt::Key_Return,0);
  QCOMPARE(overlay.selection_,QRectF(screens[1]->geometry()));
 }
 // A slip of the hand is no area to record, but a still image can be one pixel (#2891).
 void aSlipCancelsARecordingArea(){
  for(const auto& [recording,size,accepted]:{std::tuple(true,3,false),std::tuple(true,4,true),std::tuple(false,1,true)}){
   LayerShellRegionOverlay overlay(layout(),nullptr,recording);overlay.start();int cancelled=0;
   connect(&overlay,&LayerShellRegionOverlay::cancelled,&overlay,[&]{++cancelled;});
   overlay.press({100,100});overlay.release({100.0+size,100.0+size});
   QCOMPARE(cancelled,accepted?0:1);
   if(accepted)QCOMPARE(overlay.selection_,QRectF(100,100,size,size));
  }
 }
 // The first monitor may have drawn the hint before the pointer was known.
 void theHintLeavesTheMonitorItMovesFrom(){
  const auto screens=QGuiApplication::screens();
  LayerShellRegionOverlay overlay(layout());overlay.start();
  auto* first=surfaceOn(screens[0]);QVERIFY(putgd::test::waitForWindowExposed(first));QCoreApplication::processEvents();
  Paints paints;first->installEventFilter(&paints);
  enter(screens[1]);
  PUTGD_TRY_VERIFY(paints.count>0);
 }
 void scaledFramesReportOutputPixelsInSizeLabelAndDescription(){
  const auto screens=QGuiApplication::screens();
  QList<CaptureFrame> frames;
  for(auto* screen:screens){
   CaptureFrame frame;
   frame.identity=screen->name();
   frame.logicalRect=screen->geometry();
   frame.density=1.5;
   frame.nativeRect=QRect(QPoint(qRound(frame.logicalRect.x()*1.5),qRound(frame.logicalRect.y()*1.5)),
                          QSize(qRound(frame.logicalRect.width()*1.5),qRound(frame.logicalRect.height()*1.5)));
   frames.append(frame);
  }
  const QPointF origin=frames.first().logicalRect.topLeft();
  const QRectF selection(origin+QPointF(100,100),QSizeF(599,299));
  QCOMPARE(regionSizeLabel(selection,frames),QStringLiteral("899 × 449"));
  LayerShellRegionOverlay overlay(frames);
  overlay.start();
  auto* first=surfaceOn(screens[0]);
  QVERIFY(first);
  overlay.press(selection.topLeft());
  overlay.move(selection.bottomRight());
  QVERIFY2(first->accessibleDescription().contains(QStringLiteral("899 × 449")),
           qPrintable(first->accessibleDescription()));
 }
 void focusBeforeFontsAreReadyStillPaintsTheHint(){
  auto* screen=QGuiApplication::primaryScreen();
  const auto frames=layout();
  LayerShellRegionOverlay overlay(frames);
  overlay.setCheckInputFocus(true);
  QVERIFY(overlay.addSurface(frames.first(),screen));
  auto* first=surfaceOn(screen);
  QVERIFY(putgd::test::waitForWindowExposed(first));
  QCoreApplication::processEvents();

  RegionHintFade::setElapsedForTesting(0);
  const auto resetFade=qScopeGuard([]{RegionHintFade::setElapsedForTesting();});
  std::latch fontGate(1);
  auto fonts=LayerShellRegionOverlay::preloadFonts(std::thread([&fontGate]{fontGate.wait();}));
  Paints paints;
  first->installEventFilter(&paints);
  overlay.inputReceived();
  fontGate.count_down();
  fonts.join();
  PUTGD_TRY_VERIFY(paints.count>0);
 }
};
}
int main(int argc,char** argv){QApplication app(argc,argv);putgd::WaylandRegionOverlayTest test;return QTest::qExec(&test,argc,argv);}
#include "test_wayland_region_overlay.moc"

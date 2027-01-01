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
private slots:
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
};
}
int main(int argc,char** argv){QApplication app(argc,argv);putgd::WaylandRegionOverlayTest test;return QTest::qExec(&test,argc,argv);}
#include "test_wayland_region_overlay.moc"

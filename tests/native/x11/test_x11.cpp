#include "platform/x11/X11Shortcuts.h"
#include "platform/x11/X11SourceAdapter.h"
#include "platform/x11/X11Capture.h"
#include "platform/x11/NativeRegionOverlay.h"
#include "platform/x11/X11Reply.h"
#include "record/RaiseWatch.h"
#include "ui/FileDialog.h"
#include "ui/SelectionOutline.h"
#include "ui/WindowActivation.h"
#include "fixtures/Waits.h"
#include "fixtures/CinnamonFixture.h"
#include "fixtures/X11DesktopFixture.h"
#include <QApplication>
#include <QDBusConnection>
#include <QDBusContext>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QPainter>
#include <QScopeGuard>
#include <QShortcut>
#include <QTimer>
#include <QWidget>
#include <X11/keysym.h>
#include <algorithm>
#include <optional>
using namespace putgd;
// A screen locker on the disposable bus that x11_isolated supplies (#341).
class ScreenSaverFixture:public QObject {
 Q_OBJECT
 Q_CLASSINFO("D-Bus Interface","org.freedesktop.ScreenSaver")
public:
 explicit ScreenSaverFixture(bool active):active(active){auto bus=QDBusConnection::sessionBus();registered=bus.registerObject("/org/freedesktop/ScreenSaver",this,QDBusConnection::ExportAllSlots)&&bus.registerService("org.freedesktop.ScreenSaver");}
 ~ScreenSaverFixture(){auto bus=QDBusConnection::sessionBus();if(registered)bus.unregisterService("org.freedesktop.ScreenSaver");bus.unregisterObject("/org/freedesktop/ScreenSaver");}
 bool active,registered=false;int calls=0;
public slots:
 bool GetActive(){++calls;return active;}
};
// The desktop's file chooser on the disposable bus (#4437): it accepts a request and answers it when the test says so.
class FileChooserFixture:public QObject,protected QDBusContext {
 Q_OBJECT
 Q_CLASSINFO("D-Bus Interface","org.freedesktop.portal.FileChooser")
public:
 FileChooserFixture(){registered=bus.registerObject("/org/freedesktop/portal/desktop",this,QDBusConnection::ExportAllSlots)&&bus.registerService("org.freedesktop.portal.Desktop");}
 ~FileChooserFixture(){bus.unregisterService("org.freedesktop.portal.Desktop");bus.unregisterObject("/org/freedesktop/portal/desktop");QDBusConnection::disconnectFromBus("x11-file-chooser");}
 void answer(uint response,const QVariantMap& results={}){auto signal=QDBusMessage::createSignal(std::exchange(request,{}),"org.freedesktop.portal.Request","Response");signal<<response<<results;bus.send(signal);}
 QDBusConnection bus=QDBusConnection::connectToBus(QDBusConnection::SessionBus,"x11-file-chooser");bool registered=false;QString request;
public slots:
 QDBusObjectPath SaveFile(const QString&,const QString&,const QVariantMap& options){
  request="/org/freedesktop/portal/desktop/request/"+message().service().mid(1).replace('.','_')+"/"+options["handle_token"].toString();
  return QDBusObjectPath(request);
 }
};
class X11Test:public QObject {
 Q_OBJECT
private slots:
 void residentWindowIsRejected() {
  QWidget window;window.resize(40,30);window.show();
  auto* c=xcb_connect(nullptr,nullptr);const auto root=xcb_setup_roots_iterator(xcb_get_setup(c)).data->root;
  auto* atom=xcb_intern_atom_reply(c,xcb_intern_atom(c,0,18,"_NET_ACTIVE_WINDOW"),nullptr);QVERIFY(atom);
  const xcb_window_t own=window.winId();xcb_change_property(c,XCB_PROP_MODE_REPLACE,root,atom->atom,XCB_ATOM_WINDOW,32,1,&own);xcb_flush(c);
  auto* sync=xcb_get_input_focus_reply(c,xcb_get_input_focus(c),nullptr);free(sync);
  X11Capture capture;Error error;capture.freeze("window",error);QCOMPARE(error.code,QString("capture_target"));
  xcb_delete_property(c,root,atom->atom);free(atom);xcb_disconnect(c);
 }

 void desktopCaptureWaitsForCinnamonToDrawWithoutAClosedWindow() {
  X11DesktopFixture closed;CinnamonFixture cinnamon(closed);QVERIFY(cinnamon.registered);
  X11Capture screen;QVERIFY(screen.cinnamonCompositor());
  Error error;const auto target=screen.freeze("desktop",error);QVERIFY(!error);
  const QColor green(0,255,0);
  QCOMPARE(screen.frames(target,error).first().pixels.pixelColor(40,40),green);
  std::optional<PayloadResult> captured;X11SourceAdapter source;
  source.acquireFrozen(target,{},[&](PayloadResult result){captured=std::move(result);});
  PUTGD_TRY_VERIFY(captured);
  QVERIFY2(!captured->error,qPrintable(captured->error.message));
  QVERIFY(captured->payload.image.pixelColor(40,40)!=green);
 }
 void desktopCaptureGoesAheadWhenCinnamonDoesNotDraw() {
  X11DesktopFixture window;CinnamonFixture cinnamon(window);QVERIFY(cinnamon.registered);cinnamon.draws=false;
  X11Capture screen;Error error;const auto target=screen.freeze("desktop",error);QVERIFY(!error);
  std::optional<PayloadResult> captured;X11SourceAdapter source;
  source.acquireFrozen(target,{},[&](PayloadResult result){captured=std::move(result);});
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(captured,5000);
  QVERIFY2(!captured->error,qPrintable(captured->error.message));
  QCOMPARE(captured->payload.image.pixelColor(40,40),QColor(0,255,0));
 }

 void frozenRegionCaptureOnCinnamonUsesRootAfterTwoDraws() {
  X11DesktopFixture closed;auto* c=closed.connection;
  const auto* xscreen=xcb_setup_roots_iterator(xcb_get_setup(c)).data;const auto root=xscreen->root;
  const auto blueWindow=xcb_generate_id(c);const uint32_t blueValues[]{0x0000ff,1};
  xcb_create_window(c,xscreen->root_depth,blueWindow,root,140,20,80,60,0,XCB_WINDOW_CLASS_INPUT_OUTPUT,xscreen->root_visual,XCB_CW_BACK_PIXEL|XCB_CW_OVERRIDE_REDIRECT,blueValues);
  xcb_map_window(c,blueWindow);xcb_flush(c);closed.inputFocus();
  const auto cleanupBlue=qScopeGuard([&]{xcb_destroy_window(c,blueWindow);xcb_flush(c);closed.inputFocus();});
  CinnamonFixture cinnamon(closed);QVERIFY(cinnamon.registered);cinnamon.pictureColor=QColor(255,0,0);
  X11Capture screen;QVERIFY(screen.cinnamonCompositor());
  Error error;auto target=screen.freeze("region",error);QVERIFY(!error);target.screenshotFirst=true;
  const auto before=screen.frames(target,error);QVERIFY(!error);
  QCOMPARE(before.first().pixels.pixelColor(40,40),QColor(0,255,0));
  QCOMPARE(before.first().pixels.pixelColor(160,40),QColor(0,0,255));
  const auto shown=[]{return std::ranges::any_of(QApplication::topLevelWidgets(),[](const QWidget* widget){return widget->objectName()=="putgd-region-overlay"&&widget->isVisible();});};
  const auto send=[&](uint8_t type,uint8_t detail,int16_t x,int16_t y){xcb_test_fake_input(c,type,detail,0,root,x,y,0);xcb_flush(c);putgd::test::settle(50);};
  std::optional<PayloadResult> captured;X11SourceAdapter source;
  source.acquireFrozen(target,{},[&](PayloadResult result){captured=std::move(result);});
  PUTGD_TRY_VERIFY(shown());
  QCOMPARE(cinnamon.areas,(QList<QSize>{QSize(1,1),QSize(1,1)}));
  putgd::test::settle(100);
  send(XCB_MOTION_NOTIFY,0,20,20);send(XCB_BUTTON_PRESS,1,0,0);send(XCB_MOTION_NOTIFY,0,110,60);send(XCB_MOTION_NOTIFY,0,200,100);send(XCB_BUTTON_RELEASE,1,0,0);
  PUTGD_TRY_VERIFY(captured);
  QVERIFY2(!captured->error,qPrintable(captured->error.message));
  QCOMPARE(cinnamon.areas,(QList<QSize>{QSize(1,1),QSize(1,1)}));
  QVERIFY(captured->payload.image.pixelColor(20,20)!=QColor(0,255,0));
  QCOMPARE(captured->payload.image.pixelColor(140,20),QColor(0,0,255));
 }

 void frozenRegionCaptureGoesAheadWhenCinnamonDoesNotDraw() {
  X11DesktopFixture window;auto* c=window.connection;
  const auto root=xcb_setup_roots_iterator(xcb_get_setup(c)).data->root;
  CinnamonFixture cinnamon(window);QVERIFY(cinnamon.registered);cinnamon.draws=false;
  X11Capture screen;Error error;auto target=screen.freeze("region",error);QVERIFY(!error);target.screenshotFirst=true;
  const auto shown=[]{return std::ranges::any_of(QApplication::topLevelWidgets(),[](const QWidget* widget){return widget->objectName()=="putgd-region-overlay"&&widget->isVisible();});};
  const auto send=[&](uint8_t type,uint8_t detail,int16_t x,int16_t y){xcb_test_fake_input(c,type,detail,0,root,x,y,0);xcb_flush(c);putgd::test::settle(50);};
  std::optional<PayloadResult> captured;X11SourceAdapter source;
  source.acquireFrozen(target,{},[&](PayloadResult result){captured=std::move(result);});
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(shown(),5000);
  putgd::test::settle(100);
  send(XCB_MOTION_NOTIFY,0,20,20);send(XCB_BUTTON_PRESS,1,0,0);send(XCB_MOTION_NOTIFY,0,70,60);send(XCB_MOTION_NOTIFY,0,120,100);send(XCB_BUTTON_RELEASE,1,0,0);
  PUTGD_TRY_VERIFY(captured);
  QVERIFY2(!captured->error,qPrintable(captured->error.message));
  QCOMPARE(cinnamon.areas,(QList<QSize>{QSize(1,1)}));
  QCOMPARE(captured->payload.image.pixelColor(20,20),QColor(0,255,0));
 }

 void liveRegionCaptureOnCinnamonStillReadsCinnamonScene() {
  X11DesktopFixture desktop;auto* c=desktop.connection;
  const auto root=xcb_setup_roots_iterator(xcb_get_setup(c)).data->root;
  CinnamonFixture cinnamon(desktop);QVERIFY(cinnamon.registered);cinnamon.pictureColor=QColor(255,0,0);
  X11Capture screen;QVERIFY(screen.cinnamonCompositor());
  Error error;const auto target=screen.freeze("region",error);QVERIFY(!error);
  const auto shown=[]{return std::ranges::any_of(QApplication::topLevelWidgets(),[](const QWidget* widget){return widget->objectName()=="putgd-region-overlay"&&widget->isVisible();});};
  const auto send=[&](uint8_t type,uint8_t detail,int16_t x,int16_t y){xcb_test_fake_input(c,type,detail,0,root,x,y,0);xcb_flush(c);putgd::test::settle(50);};
  std::optional<PayloadResult> captured;X11SourceAdapter source;
  source.acquireFrozen(target,{},[&](PayloadResult result){captured=std::move(result);});
  PUTGD_TRY_VERIFY(shown());
  QVERIFY(cinnamon.areas.isEmpty());
  putgd::test::settle(100);
  send(XCB_MOTION_NOTIFY,0,20,20);send(XCB_BUTTON_PRESS,1,0,0);send(XCB_MOTION_NOTIFY,0,70,60);send(XCB_MOTION_NOTIFY,0,120,100);send(XCB_BUTTON_RELEASE,1,0,0);
  PUTGD_TRY_VERIFY(captured);
  QVERIFY2(!captured->error,qPrintable(captured->error.message));
  QCOMPARE(cinnamon.areas,(QList<QSize>{target.layout.first().nativeRect.size()}));
  QCOMPARE(captured->payload.image.pixelColor(20,20),QColor(255,0,0));
 }

 void selectionSurvivesAWindowThatOpens() {
  X11DesktopFixture other,desktop;
  auto* c=desktop.connection;
  const auto root=xcb_setup_roots_iterator(xcb_get_setup(c)).data->root;
  const auto active=x11::internAtom(c,"_NET_ACTIVE_WINDOW");
  auto announce=[&](xcb_window_t window){
   xcb_change_property(c,XCB_PROP_MODE_REPLACE,root,active,XCB_ATOM_WINDOW,32,1,&window);
  };
  announce(desktop.window);
  QCOMPARE(desktop.inputFocus(),desktop.window);
  X11Capture capture;Error error;
  const auto frozen=capture.freeze("window",error);
  QVERIFY(!error);
  QCOMPARE(frozen.window,desktop.window);
  NativeRegionOverlay selector(frozen.layout);
  bool ready=false;
  selector.setCursorObserver([&](int,int,int,int,const uint32_t*){ready=true;});
  QSignalSpy selected(&selector,&RegionSelector::selected);
  QStringList cancellations;
  connect(&selector,&RegionSelector::cancelled,this,[&](const Error& error){cancellations<<error.code;});
  selector.start();
  PUTGD_TRY_VERIFY(ready);

  // Focus a child, repeat the WM announcement and prove input still reaches
  // the selector by starting a drag after these events.
  const auto child=xcb_generate_id(c);
  xcb_create_window(c,XCB_COPY_FROM_PARENT,child,desktop.window,0,0,20,20,0,XCB_WINDOW_CLASS_INPUT_OUTPUT,XCB_COPY_FROM_PARENT,0,nullptr);
  xcb_map_window(c,child);
  xcb_set_input_focus(c,XCB_INPUT_FOCUS_POINTER_ROOT,child,XCB_CURRENT_TIME);
  announce(desktop.window);
  QCOMPARE(desktop.inputFocus(),child);
  xcb_test_fake_input(c,XCB_MOTION_NOTIFY,0,0,root,40,40,0);
  xcb_test_fake_input(c,XCB_BUTTON_PRESS,1,0,root,0,0,0);
  xcb_test_fake_input(c,XCB_MOTION_NOTIFY,0,0,root,120,100,0);
  xcb_flush(c);
  PUTGD_TRY_VERIFY(selector.stats().motions>=2);
  QVERIFY(cancellations.isEmpty());

  const uint32_t x=250;
  xcb_configure_window(c,other.window,XCB_CONFIG_WINDOW_X,&x);
  xcb_set_input_focus(c,XCB_INPUT_FOCUS_POINTER_ROOT,other.window,XCB_CURRENT_TIME);
  announce(other.window);
  QCOMPARE(desktop.inputFocus(),other.window);
  // The drag goes on and ends where the pointer is, whatever became active.
  xcb_test_fake_input(c,XCB_MOTION_NOTIFY,0,0,root,160,130,0);
  xcb_test_fake_input(c,XCB_BUTTON_RELEASE,1,0,root,0,0,0);
  xcb_flush(c);
  PUTGD_TRY_COMPARE(selected.size(),1);
  QCOMPARE(selected.first().first().toRectF(),QRectF(40,40,120,90));
  QVERIFY2(cancellations.isEmpty(),qPrintable(cancellations.join(' ')));
  xcb_delete_property(c,root,active);
  QCOMPARE(desktop.inputFocus(),other.window);
  // A separate window request still crops to its original target.
  const auto frames=capture.frames(frozen,error);
  QCOMPARE(frames.size(),1);
  QCOMPARE(frames.first().nativeRect,frozen.nativeWindowRect);
  X11GrabbingClient next(true);
  QVERIFY(next.grabbed);
 }

 void selectionWaitsForAnOpenMenu_data() {
  QTest::addColumn<bool>("mouse");
  QTest::addColumn<bool>("closes");
  QTest::newRow("the menu is closed")<<true<<true;
  QTest::newRow("the menu stays open")<<true<<false;
  QTest::newRow("another program holds only the keyboard")<<false<<false;
 }
 void selectionWaitsForAnOpenMenu() {
  // The resident's own selector, on every X11 desktop but Cinnamon. Another
  // program's menu gets the drag for as long as it holds the mouse.
  QFETCH(bool,mouse);QFETCH(bool,closes);
  X11DesktopFixture desktop;auto* c=desktop.connection;
  const auto root=xcb_setup_roots_iterator(xcb_get_setup(c)).data->root;
  const auto shown=[]{return std::ranges::any_of(QApplication::topLevelWidgets(),[](const QWidget* widget){return widget->objectName()=="putgd-region-overlay"&&widget->isVisible();});};
  X11GrabbingClient menu(mouse);QVERIFY(menu.grabbed);
  X11Capture capture;Error error;const auto target=capture.freeze("region",error);QVERIFY2(!error,qPrintable(error.message));
  X11SourceAdapter source;std::optional<RegionSelectionResult> result;
  source.selectRegionFrozen(target,{},[&](RegionSelectionResult value){result=std::move(value);});
  const auto send=[&](uint8_t type,uint8_t detail,int16_t x,int16_t y){xcb_test_fake_input(c,type,detail,0,root,x,y,0);xcb_flush(c);putgd::test::settle(50);};
  // The selection must not ask for a drag that the menu gets.
  if(mouse)PUTGD_VERIFY_STEADY(!result&&!shown(),500);
  if(mouse&&!closes){
   PUTGD_TRY_VERIFY_WITH_TIMEOUT(result,5000);
   QCOMPARE(result->error.code,QString("capture_unavailable"));
   QCOMPARE(result->error.details["check"].toString(),QString("input_grab"));
   return;
  }
  if(mouse){
   // The click that closes the menu: the menu lets go before the button is up,
   // and the release belongs to the menu.
   const auto up=qScopeGuard([&]{send(XCB_BUTTON_RELEASE,1,0,0);});
   send(XCB_BUTTON_PRESS,1,0,0);menu.release();
   PUTGD_VERIFY_STEADY(!shown(),300);
  }
  // Less than the wait for a mouse that is taken: a taken keyboard delays nothing.
  PUTGD_TRY_VERIFY_WITH_TIMEOUT(shown(),1000);
  // The first drag selects. Qt needs to have seen the window before the press.
  putgd::test::settle(100);
  send(XCB_MOTION_NOTIFY,0,60,50);send(XCB_BUTTON_PRESS,1,0,0);send(XCB_MOTION_NOTIFY,0,100,80);send(XCB_MOTION_NOTIFY,0,160,130);send(XCB_BUTTON_RELEASE,1,0,0);
  PUTGD_TRY_VERIFY(result);
  QVERIFY2(!result->error,qPrintable(result->error.message));
  QCOMPARE(result->rectangle.size().toSize(),QSize(100,80));
 }

 void selectionStartsOverADesktopPanel_data() {
  QTest::addColumn<bool>("drag");
  QTest::newRow("a drag selects")<<true;QTest::newRow("Esc cancels")<<false;
 }
 void selectionStartsOverADesktopPanel() {
  // GNOME keeps its top bar and its dock above the selector: a window of another
  // program lies over the place where the drag starts.
  QFETCH(bool,drag);
  X11DesktopFixture panel;auto* c=panel.connection;
  const auto root=xcb_setup_roots_iterator(xcb_get_setup(c)).data->root;
  const auto shown=[]{return std::ranges::any_of(QApplication::topLevelWidgets(),[](const QWidget* widget){return widget->objectName()=="putgd-region-overlay"&&widget->isVisible();});};
  const auto send=[&](uint8_t type,uint8_t detail,int16_t x,int16_t y){xcb_test_fake_input(c,type,detail,0,root,x,y,0);xcb_flush(c);putgd::test::settle(50);};
  X11Capture capture;Error error;const auto target=capture.freeze("region",error);QVERIFY2(!error,qPrintable(error.message));
  X11SourceAdapter source;std::optional<RegionSelectionResult> result;
  source.selectRegionFrozen(target,{},[&](RegionSelectionResult value){result=std::move(value);});
  PUTGD_TRY_VERIFY(shown());
  const uint32_t above=XCB_STACK_MODE_ABOVE;xcb_configure_window(c,panel.window,XCB_CONFIG_WINDOW_STACK_MODE,&above);
  send(XCB_MOTION_NOTIFY,0,40,40);
  auto pointer=x11::reply(xcb_query_pointer_reply(c,xcb_query_pointer(c,root),nullptr));QVERIFY(pointer);QCOMPARE(pointer->child,panel.window);
  if(drag){send(XCB_BUTTON_PRESS,1,0,0);send(XCB_MOTION_NOTIFY,0,100,80);send(XCB_MOTION_NOTIFY,0,140,120);send(XCB_BUTTON_RELEASE,1,0,0);}
  else {panel.key(XK_Escape,true);panel.key(XK_Escape,false);}
  PUTGD_TRY_VERIFY(result);
  if(drag){QVERIFY2(!result->error,qPrintable(result->error.message));QCOMPARE(result->rectangle.size().toSize(),QSize(100,80));}
  else QCOMPARE(result->error.code,QString("cancelled"));
  // Other programs can have the mouse and the keyboard again.
  PUTGD_TRY_VERIFY(X11GrabbingClient(true).grabbed);
 }

 void regionPictureLeavesTheSelectionOutlineOut_data() {
  QTest::addColumn<bool>("clears");
  QTest::newRow("the compositor draws late")<<true;
  QTest::newRow("the screen really shows such an outline")<<false;
 }
 // #54: a busy Plasma draws nothing for a while after the selection ends, so the
 // screen still shows the outline. A window that looks like it stands in for that.
 void regionPictureLeavesTheSelectionOutlineOut() {
  QFETCH(bool,clears);
  struct Screen final:QWidget {
   Screen():QWidget(nullptr,Qt::Tool|Qt::FramelessWindowHint|Qt::X11BypassWindowManagerHint|Qt::WindowDoesNotAcceptFocus){}
   void paintEvent(QPaintEvent*) override {QPainter painter(this);painter.fillRect(rect(),QColor(40,90,160));if(outline)paintSelectionOutline(painter,rect());}
   bool outline=true;
  } screen;
  X11DesktopFixture desktop;auto* c=desktop.connection;
  const auto root=xcb_setup_roots_iterator(xcb_get_setup(c)).data->root;
  const auto compositor=x11::internAtom(c,"_NET_WM_CM_S0");
  xcb_set_selection_owner(c,desktop.window,compositor,XCB_CURRENT_TIME);desktop.inputFocus();
  const auto shown=[]{return std::ranges::any_of(QApplication::topLevelWidgets(),[](const QWidget* widget){return widget->objectName()=="putgd-region-overlay"&&widget->isVisible();});};
  const auto send=[&](uint8_t type,uint8_t detail,int16_t x,int16_t y){xcb_test_fake_input(c,type,detail,0,root,x,y,0);xcb_flush(c);putgd::test::settle(50);};
  X11Capture capture;Error error;const auto target=capture.freeze("region",error);QVERIFY2(!error,qPrintable(error.message));
  X11SourceAdapter source;std::optional<RegionSelectionResult> selection;std::optional<PayloadResult> captured;
  source.selectRegionFrozen(target,{},[&](RegionSelectionResult value){selection=std::move(value);});
  PUTGD_TRY_VERIFY(shown());putgd::test::settle(100);
  send(XCB_MOTION_NOTIFY,0,60,50);send(XCB_BUTTON_PRESS,1,0,0);send(XCB_MOTION_NOTIFY,0,100,80);send(XCB_MOTION_NOTIFY,0,160,130);send(XCB_BUTTON_RELEASE,1,0,0);
  PUTGD_TRY_VERIFY(selection);QVERIFY2(!selection->error,qPrintable(selection->error.message));
  screen.setGeometry(selection->rectangle.toRect());screen.show();QVERIFY(putgd::test::waitForWindowExposed(&screen));
  const auto edge=[&]{return capture.frames(target,error).first().pixels.pixelColor(selection->rectangle.topLeft().toPoint()+QPoint(1,40));};
  PUTGD_TRY_VERIFY(edge()==QColor(Qt::white));
  source.acquireSelectedRegionFrozen(target,*selection,{},[&](PayloadResult result){captured=std::move(result);});
  // Longer than the pause that counts as the end of the compositor's repaints.
  if(clears){PUTGD_VERIFY_STEADY(!captured,250);screen.outline=false;screen.update();}
  PUTGD_TRY_VERIFY(captured);
  QVERIFY2(!captured->error,qPrintable(captured->error.message));
  QCOMPARE(captured->payload.image.size(),QSize(100,80));
  QCOMPARE(captured->payload.image.pixelColor(1,40),clears?QColor(40,90,160):QColor(Qt::white));
  xcb_set_selection_owner(c,XCB_WINDOW_NONE,compositor,XCB_CURRENT_TIME);desktop.inputFocus();
 }
 void selectionOutlineIsRecognizedAtEveryScale_data() {
  QTest::addColumn<qreal>("density");
  for(const qreal density:{1.0,1.25,1.5,1.75,2.0,3.0})QTest::newRow(qPrintable(QString::number(density)))<<density;
 }
 void selectionOutlineIsRecognizedAtEveryScale() {
  QFETCH(qreal,density);
  QImage screen((QSizeF(300,200)*density).toSize(),QImage::Format_RGB32);screen.setDevicePixelRatio(density);screen.fill(Qt::white);
  const QRectF selection(31,23,150,90),bounds(selection.topLeft()*density,selection.size()*density);
  const auto shown=[&]{auto picture=screen;picture.setDevicePixelRatio(1);return selectionOutlineShown(picture,bounds,density);};
  {QPainter painter(&screen);for(int y=0;y<200;y+=9)painter.drawText(QPointF(5,y),"Black text on a white page, black text on a white page");}
  QVERIFY(!shown());
  {QPainter painter(&screen);paintSelectionOutline(painter,selection.adjusted(0,0,-12,-9));}
  QVERIFY2(shown(),"the outline from just before the end of the drag");
  {QPainter painter(&screen);painter.fillRect(QRectF(0,0,300,200),Qt::white);paintSelectionOutline(painter,selection);painter.fillRect(QRectF(0,0,300,30),QColor(60,60,60));}
  QVERIFY2(shown(),"a panel covers the top edge");
 }

 void rawShortcutIsIgnoredWhileTheSessionIsLocked() {
  // A screen locker holds the keyboard too; the raw path must not capture
  // from a locked session (#341).
  X11DesktopFixture desktop;X11Shortcuts shortcuts;int activated=0;
  connect(&shortcuts,&X11Shortcuts::activated,this,[&](const QString&){++activated;});
  shortcuts.bind({{"region","Ctrl+Shift+1"}});QVERIFY(shortcuts.status()["region"].toObject()["bound"].toBool());
  ScreenSaverFixture saver(true);QVERIFY(saver.registered);
  X11GrabbingClient locker;QVERIFY(locker.grabbed);
  auto chord=[&]{desktop.key(XK_Control_L,true);desktop.key(XK_Shift_L,true);desktop.key(XK_1,true);desktop.key(XK_1,false);desktop.key(XK_Shift_L,false);desktop.key(XK_Control_L,false);desktop.inputFocus();};
  chord();
  PUTGD_TRY_COMPARE(shortcuts.keyPaths()["lastActivation"].toObject()["suppressed"].toString(),QString("session_locked"));
  QCOMPARE(activated,0);QVERIFY(saver.calls>=1);
  saver.active=false;chord();PUTGD_TRY_COMPARE(activated,1);
  QCOMPARE(shortcuts.keyPaths()["lastActivation"].toObject()["path"].toString(),QString("raw"));
  QVERIFY(!shortcuts.keyPaths()["lastActivation"].toObject().contains("suppressed"));
 }

 void shortcutsWorkAfterTheFileChooserCloses_data() {
  QTest::addColumn<uint>("response");QTest::addColumn<bool>("elsewhere");
  QTest::newRow("saved")<<0u<<false;QTest::newRow("cancelled")<<1u<<false;
  QTest::newRow("saved, another program in use")<<0u<<true;QTest::newRow("cancelled, another program in use")<<1u<<true;
 }
 // #4437: Plasma gives the window the keyboard back before the portal answers, while put.gd's window is still blocked.
 void shortcutsWorkAfterTheFileChooserCloses() {
  QFETCH(uint,response);QFETCH(bool,elsewhere);
  X11DesktopFixture chooser;auto* c=chooser.connection;
  const auto focus=[&](xcb_window_t window){xcb_set_input_focus(c,XCB_INPUT_FOCUS_POINTER_ROOT,window,XCB_CURRENT_TIME);xcb_flush(c);return chooser.inputFocus()==window;};
  FileChooserFixture portal;QVERIFY(portal.registered);
  QWidget window;window.resize(60,40);int pressed=0;QShortcut shortcut(QKeySequence("Ctrl+S"),&window);connect(&shortcut,&QShortcut::activated,this,[&]{++pressed;});
  const auto press=[&]{chooser.key(XK_Control_L,true);chooser.key(XK_s,true);chooser.key(XK_s,false);chooser.key(XK_Control_L,false);chooser.inputFocus();};
  window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  const auto id=xcb_window_t(window.winId());QVERIFY(focus(id));PUTGD_TRY_VERIFY(window.isActiveWindow());
  press();PUTGD_TRY_COMPARE(pressed,1);

  FileDialog dialog(&window);bool answered=false;
  QVERIFY(dialog.open({FileDialog::Mode::Save,"Save a copy",{},"copy.png",{}},[&](const FileDialog::Result&){answered=true;}));
  PUTGD_TRY_VERIFY(!portal.request.isEmpty());
  QVERIFY(focus(chooser.window));PUTGD_TRY_VERIFY(!window.isActiveWindow());
  if(!elsewhere){QVERIFY(focus(id));PUTGD_VERIFY_STEADY(!window.isActiveWindow(),200);}
  portal.answer(response,response?QVariantMap{}:QVariantMap{{"uris",QStringList{"file:///tmp/copy.png"}}});
  PUTGD_TRY_VERIFY(answered);
  if(elsewhere){PUTGD_VERIFY_STEADY(!window.isActiveWindow(),200);QCOMPARE(chooser.inputFocus(),chooser.window);return;}
  PUTGD_TRY_VERIFY(window.isActiveWindow());
  press();PUTGD_TRY_COMPARE(pressed,2);
 }

 // #3536: Cinnamon refuses a request that is older than the last key press in the window in use, and Qt takes the window
 // for focused all the same. This test is the window manager: it reads the request and says which window is active.
 void aRequestCarriesItsOwnTimeAndARefusalIsNoticed() {
  X11DesktopFixture desktop;auto* c=desktop.connection;const auto root=xcb_setup_roots_iterator(xcb_get_setup(c)).data->root;
  const auto active=x11::internAtom(c,"_NET_ACTIVE_WINDOW"),supported=x11::internAtom(c,"_NET_SUPPORTED");
  const auto inUse=[&](xcb_window_t window){xcb_change_property(c,XCB_PROP_MODE_REPLACE,root,active,XCB_ATOM_WINDOW,32,1,&window);xcb_flush(c);desktop.inputFocus();};
  const auto leave=qScopeGuard([&]{xcb_delete_property(c,root,active);xcb_delete_property(c,root,supported);xcb_flush(c);desktop.inputFocus();});
  const uint32_t events=XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;xcb_change_window_attributes(c,root,XCB_CW_EVENT_MASK,&events);
  xcb_change_property(c,XCB_PROP_MODE_REPLACE,root,supported,XCB_ATOM_ATOM,32,1,&active);
  QWidget window;window.resize(60,40);window.show();QVERIFY(putgd::test::waitForWindowExposed(&window));
  inUse(desktop.window);
  QList<QPair<xcb_window_t,quint32>> asked;
  const auto requests=[&]{desktop.inputFocus();while(const auto event=x11::reply(xcb_poll_for_event(c)))if((event->response_type&127)==XCB_CLIENT_MESSAGE){const auto* m=reinterpret_cast<const xcb_client_message_event_t*>(event.get());if(m->type==active)asked.append({m->window,m->data.data32[1]});}return asked;};
  requests();asked.clear();

  const auto before=x11ActivationTime(X11Shortcuts::activationToken());QVERIFY(before);
  const auto token=X11Shortcuts::activationToken();const auto now=x11ActivationTime(token);QVERIFY(now&&*now>=*before);QVERIFY(validActivationToken(token));
  QList<bool> said;record::RaiseWatch watch([&said](bool behind){said<<behind;},50);
  putgd::activateWindow(&window,token);watch.watch();
  PUTGD_TRY_COMPARE(requests().size(),1);
  QCOMPARE(asked.first().first,xcb_window_t(window.winId()));QCOMPARE(asked.first().second,*now);
  // Refused: the other window stays the active one, whatever Qt says about this one.
  window.activateWindow();
  PUTGD_TRY_COMPARE(said,QList<bool>{true});QVERIFY(!putgd::hasActiveWindow());
  inUse(window.winId());
  PUTGD_TRY_COMPARE(said,(QList<bool>{true,false}));QVERIFY(putgd::hasActiveWindow());
  watch.watch();PUTGD_COMPARE_STEADY(said.size(),2,200);
 }
};
QTEST_MAIN(X11Test)
#include "test_x11.moc"

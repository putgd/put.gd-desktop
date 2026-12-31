#include <QCursor>
#include "ui/SelectionOutline.h"
#include "ui/RegionSelection.h"
#include "RegionOverlay.h"
#include <QPainter>
#include <QPaintEvent>
#include <QMouseEvent>
#include <QKeyEvent>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QScreen>
#include <QTimer>
#include <QtGui/qguiapplication_platform.h>
#include <cstdlib>
#include <cstring>
#include "putgd/strings/platform.h"
#include "putgd/strings/ui.h"
#if QT_CONFIG(xcb)
#include <xcb/xcb.h>
#endif
namespace putgd {
namespace {
// Still captures retain single logical-pixel selections (original X11 selector).
constexpr int minimumSelectionSize=1;
}

namespace {
// KWin/X11 otherwise fades a closed selector out over several hundred
// milliseconds, and region capture waits for the compositor to stop repainting.
void skipCloseAnimation(QWidget* surface){
#if QT_CONFIG(xcb)
 auto* native=qGuiApp->nativeInterface<QNativeInterface::QX11Application>();
 auto* connection=native?native->connection():nullptr;
 if(!connection)return;
 const char name[]="_KDE_NET_WM_SKIP_CLOSE_ANIMATION";
 auto* atom=xcb_intern_atom_reply(connection,xcb_intern_atom(connection,0,std::strlen(name),name),nullptr);
 if(!atom)return;
 const uint32_t skip=1;
 xcb_change_property(connection,XCB_PROP_MODE_REPLACE,surface->winId(),atom->atom,XCB_ATOM_CARDINAL,32,1,&skip);
 std::free(atom);
#else
 Q_UNUSED(surface);
#endif
}
struct HeldInput{bool pointer=false,keyboard=false;};
// What another client holds now. The try runs on a connection of its own,
// because the server gives this client's own connection its grab again, also
// while one of put.gd's own menus is open. It lets go at once.
HeldInput heldInput(){
 HeldInput held;
#if QT_CONFIG(xcb)
 if(!qGuiApp->nativeInterface<QNativeInterface::QX11Application>())return held;
 auto* connection=xcb_connect(nullptr,nullptr);
 if(!xcb_connection_has_error(connection)){
  const auto busy=[](uint8_t status){return status==XCB_GRAB_STATUS_ALREADY_GRABBED||status==XCB_GRAB_STATUS_FROZEN;};
  const auto root=xcb_setup_roots_iterator(xcb_get_setup(connection)).data->root;
  const auto pointerCookie=xcb_grab_pointer(connection,false,root,0,XCB_GRAB_MODE_ASYNC,XCB_GRAB_MODE_ASYNC,XCB_WINDOW_NONE,XCB_CURSOR_NONE,XCB_CURRENT_TIME);
  const auto keyboardCookie=xcb_grab_keyboard(connection,false,root,XCB_CURRENT_TIME,XCB_GRAB_MODE_ASYNC,XCB_GRAB_MODE_ASYNC);
  xcb_ungrab_keyboard(connection,XCB_CURRENT_TIME);xcb_ungrab_pointer(connection,XCB_CURRENT_TIME);
  auto* pointer=xcb_grab_pointer_reply(connection,pointerCookie,nullptr);auto* keyboard=xcb_grab_keyboard_reply(connection,keyboardCookie,nullptr);
  held={pointer&&busy(pointer->status),keyboard&&busy(keyboard->status)};
  std::free(pointer);std::free(keyboard);
  // The ungrabs have taken effect once this is answered.
  std::free(xcb_get_input_focus_reply(connection,xcb_get_input_focus(connection),nullptr));
 }
 xcb_disconnect(connection);
#endif
 return held;
}
}
class RegionOverlay::Surface final:public QWidget {
public:
 Surface(RegionOverlay& owner,const CaptureFrame& frame):QWidget(nullptr,Qt::Tool|Qt::FramelessWindowHint|Qt::WindowStaysOnTopHint|Qt::X11BypassWindowManagerHint|Qt::WindowDoesNotAcceptFocus),owner_(owner),logicalRect_(frame.logicalRect),identity_(frame.identity){setObjectName("putgd-region-overlay");setAccessibleName(putgd::strings::ui::region_overlay::capture_region());describeRegion(this,{},false,putgd::strings::ui::region_overlay::display_active_screen(activeScreen()+1),logicalRect_,owner_.frames_,false,owner_.outcome_);setAttribute(Qt::WA_TranslucentBackground);for(auto* screen:QGuiApplication::screens())if(screen->name()==frame.identity){setScreen(screen);break;}setGeometry(frame.logicalRect.toAlignedRect());setCursor(Qt::CrossCursor);setMouseTracking(true);setFocusPolicy(Qt::StrongFocus);}
 // Damage only what the previous and the next state paint: the outline rings
 // and the pills. A frozen backdrop is blitted for those pixels alone, and the
 // backing store flushes just that region, so each pointer event costs a few
 // strips rather than a monitor-sized repaint and upload (#6).
 void updateSelection(){
  if(owner_.tool_.active()){
   setAccessibleDescription(owner_.tool_.description());
   const auto next=chromeArea();update(painted_|next);painted_=next;return;
  }
  describeRegion(this,owner_.selection_,false,putgd::strings::ui::region_overlay::display_active_screen(activeScreen()+1),owner_.frames_[activeScreen()].logicalRect,owner_.frames_,owner_.dragging_,owner_.outcome_);const auto next=chromeArea();update(painted_|next);painted_=next;}
 QRegion chromeArea()const{
  if(owner_.tool_.active())return owner_.tool_.draw(ownScreen(),rect(),QFontMetrics(font()));
  const int own=ownScreen();QList<QRectF> displays;for(const auto& frame:std::as_const(owner_.frames_))displays.append(frame.logicalRect);return regionChromeArea(rect(),QFontMetrics(font()),owner_.selection_.translated(-logicalRect_.topLeft()),regionSizeLabel(owner_.selection_,owner_.frames_),own==owner_.hintScreen_&&owner_.hint_.visible(),regionLabelDisplay(displays,owner_.selection_)==own);}
protected:
 void paintEvent(QPaintEvent* e) override {
  QElapsedTimer work;work.start();
  QPainter painter(this);
  painter.setClipRegion(e->region());
  const int own=ownScreen();
  if(owner_.frozen_&&!owner_.frames_[own].pixels.isNull())painter.drawImage(rect(),owner_.frames_[own].pixels);
  if(owner_.tool_.active()){
   if(painted_.isEmpty())painted_=chromeArea();
   owner_.tool_.draw(own,rect(),QFontMetrics(font()),&painter);
   return;
  }
  const auto clipped=owner_.selection_.intersected(logicalRect_);
  if(!clipped.isEmpty())paintSelectionOutline(painter,clipped.translated(-logicalRect_.topLeft()));
  QList<QRectF> displays;for(const auto& frame:std::as_const(owner_.frames_))displays.append(frame.logicalRect);
  paintRegionChrome(painter,rect(),owner_.selection_.translated(-logicalRect_.topLeft()),regionSizeLabel(owner_.selection_,owner_.frames_),own==owner_.hintScreen_,owner_.hint_.opacity(),regionLabelDisplay(displays,owner_.selection_)==own);
  owner_.stats_.painted(work.nsecsElapsed()/1e6);
 }
 int ownScreen() const {for(int i=0;i<owner_.frames_.size();++i)if(owner_.frames_[i].identity==identity_)return i;return 0;}
 void mousePressEvent(QMouseEvent* e) override {if(e->button()==Qt::RightButton){owner_.cancel();return;}if(e->button()==Qt::LeftButton){owner_.press(e->globalPosition());grabMouse();}}
 void mouseMoveEvent(QMouseEvent* e) override {owner_.move(e->globalPosition());}
 void mouseReleaseEvent(QMouseEvent* e) override {if(e->button()==Qt::LeftButton){releaseMouse();owner_.release(e->globalPosition());}}
 bool event(QEvent* e) override {if(e->type()==QEvent::KeyPress){auto* key=static_cast<QKeyEvent*>(e);if(key->key()==Qt::Key_Tab||key->key()==Qt::Key_Backtab){keyPressEvent(key);return true;}}return QWidget::event(e);}
 int activeScreen() const {if(owner_.keyboardScreen_>=0)return owner_.keyboardScreen_;for(int i=0;i<owner_.frames_.size();++i)if(owner_.frames_[i].identity==identity_)return i;return 0;}
 void keyPressEvent(QKeyEvent* e) override {
  if(owner_.finished_)return;
  if(owner_.tool_.active()){
   switch(owner_.tool_.key(*e)){
   case RegionKeyAction::Cancel:owner_.cancel();break;
   case RegionKeyAction::Accept:owner_.finish();emit owner_.selected({});break;
   case RegionKeyAction::Change:owner_.repaint();break;
   case RegionKeyAction::Ignore:break;
   }
   return;
  }
  int screen=activeScreen();QList<QRectF> screens;for(const auto& frame:std::as_const(owner_.frames_))screens.append(frame.logicalRect);
  const bool switched=switchRegionDisplay(owner_.selection_,screens,screen,e->key(),e->modifiers());
  const auto action=switched?RegionKeyAction::Change:regionKey(owner_.selection_,screens[screen],e->key(),e->modifiers());
  switch(action){
  case RegionKeyAction::Cancel:owner_.cancel();break;
  case RegionKeyAction::Accept:{const auto selected=owner_.selection_;owner_.finish();emit owner_.selected(selected);break;}
  case RegionKeyAction::Change:owner_.keyboardScreen_=screen;owner_.dragging_=false;for(auto* surface:owner_.surfaces_)surface->updateSelection();break;
  case RegionKeyAction::Ignore:e->ignore();break;
  }
 }

private:
 RegionOverlay& owner_;
 QRectF logicalRect_;QString identity_;
 QRegion painted_;
};
RegionOverlay::RegionOverlay(QList<CaptureFrame> frames,QObject* parent,QString outcome,bool frozen):RegionSelector(parent),frames_(std::move(frames)),outcome_(std::move(outcome)),frozen_(frozen){}
void RegionOverlay::repaint(){for(auto* surface:surfaces_)surface->updateSelection();}
RegionOverlay::~RegionOverlay(){finish();for(auto* s:surfaces_)delete s;}
void RegionOverlay::watchScreens(){
 connect(qGuiApp,&QGuiApplication::screenAdded,this,[this]{cancel({"display_changed",putgd::strings::ui::region_overlay::display_changed_during_region_selection(),{}});});connect(qGuiApp,&QGuiApplication::screenRemoved,this,[this]{cancel({"display_changed",putgd::strings::ui::region_overlay::display_changed_during_region_selection(),{}});});
 for(auto* screen:QGuiApplication::screens()) {connect(screen,&QScreen::geometryChanged,this,[this]{cancel({"display_changed",putgd::strings::ui::region_overlay::display_geometry_changed_during_region(),{}});});connect(screen,&QScreen::logicalDotsPerInchChanged,this,[this]{cancel({"display_changed",putgd::strings::ui::region_overlay::display_scale_changed_during_region(),{}});});connect(screen,&QScreen::orientationChanged,this,[this]{cancel({"display_changed",putgd::strings::ui::region_overlay::display_rotation_changed_during_region(),{}});});}
}
void RegionOverlay::start(){
 watchScreens();
 grabClock_.start();waitForInput();
}
void RegionOverlay::waitForInput(){
 if(finished_)return;
 ++grabAttempts_;
 const auto held=heldInput();
 // Only the mouse is needed: a program that keeps the keyboard for itself, such
 // as a remote desktop, still leaves a selection to drag. After a menu, which
 // holds both, wait for both.
 if(!held.pointer&&(!held.keyboard||grabAttempts_==1)){open();return;}
 const int waited=int(grabClock_.elapsed());
 if(waited>=(frozen_?frozenGrabWaitMs:grabWaitMs)){
  if(!held.pointer){open();return;}
  cancel({"capture_unavailable",putgd::strings::platform::native_region_overlay::region_selection_couldnt_start_because(),{{"stage","select"},{"check","input_grab"},{"waitedMs",waited},{"attempts",grabAttempts_},{"pointerHeld",held.pointer},{"keyboardHeld",held.keyboard}}});
  return;
 }
 QTimer::singleShot(grabRetryMs,this,[this]{waitForInput();});
}
void RegionOverlay::open(){
 for(const auto& frame:frames_){auto* surface=new Surface(*this,frame);surfaces_.append(surface);skipCloseAnimation(surface);surface->show();surface->raise();}
 Surface* focus=surfaces_.isEmpty()?nullptr:surfaces_.first();for(auto* s:surfaces_)if(s->geometry().contains(QCursor::pos()))focus=s;
 if(focus){keyboardScreen_=hintScreen_=surfaces_.indexOf(focus);focus->grabKeyboard();for(auto* surface:surfaces_)surface->updateSelection();}
 hint_.start();
}
void RegionOverlay::press(QPointF point){if(finished_)return;if(tool_.active()){tool_.press(point);repaint();return;}keyboardScreen_=-1;anchor_=point;dragging_=true;selection_=QRectF(point,QSizeF{});for(auto* s:surfaces_)s->updateSelection();}
void RegionOverlay::move(QPointF point){if(tool_.active()&&!finished_){if(tool_.move(point))repaint();return;}if(!dragging_||finished_)return;selection_=QRectF(anchor_,point).normalized();++stats_.moves;for(auto* s:surfaces_)s->updateSelection();}
void RegionOverlay::release(QPointF point){if(tool_.active()&&!finished_){if(tool_.release(point)){finish();emit selected({});}else repaint();return;}if(!dragging_||finished_)return;move(point);if(selection_.width()<minimumSelectionSize||selection_.height()<minimumSelectionSize){cancel();return;}finish();emit selected(selection_);}
void RegionOverlay::finish(){if(!finished_&&stats_.paints)regionDebugLog(stats_.summary(QStringLiteral("qt region")));finished_=true;hint_.stop();for(auto* s:std::as_const(surfaces_)){s->releaseKeyboard();s->releaseMouse();s->hide();}}
void RegionSelector::cancel(){cancel({"cancelled",putgd::strings::ui::region_selector::region_selection_cancelled(),{}});}
void RegionOverlay::cancel(){cancel({"cancelled",putgd::strings::ui::region_overlay::region_selection_cancelled(),{}});}
void RegionOverlay::cancel(Error error){if(finished_)return;finish();emit cancelled(error);}
}

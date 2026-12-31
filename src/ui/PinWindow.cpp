#include "PinWindow.h"
#include "Ui.h"
#include "Theme.h"
#include "core/PinGeometry.h"
#include "putgd/strings/core.h"
#include <QApplication>
#include <QCloseEvent>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QScreen>
#include <QTimer>
#include <QToolButton>
#include <QWindow>
#include <cmath>
#include <memory>
#include <vector>
#include <utility>
#ifdef PUTGD_PIN_LAYER_SHELL
#include <LayerShellQt/Window>
#endif

namespace putgd {
namespace {
namespace label=strings::core::pins;
class Surface;
struct Picture {
 QIODevice& pipe;
 QImage image;
 PinGeometry geometry;
 bool layer=false,gnome=false,focusOnPress=false,placing=false,ack=false;
 bool mapped=false,correcting=false,autoSized=false;
 qreal autoScale=1.0;
 QPointer<QScreen> autoScreen;
 QJsonObject queuedUpdate;
 std::vector<std::unique_ptr<Surface>> views,discarded;
 std::unique_ptr<QObject> screenWatch;
 QTimer settle;   // runs while the displays are changing
 int refused=0;
 QByteArray output;
 explicit Picture(QIODevice& device):pipe(device){}
 void flush(){
  while(!output.isEmpty()){
   const auto n=pipe.write(output);
   if(n<0){QCoreApplication::exit(1);return;}
   if(!n)return;
   output.remove(0,n);
  }
 }
 void send(const QJsonObject& message){
  output+=QJsonDocument(message).toJson(QJsonDocument::Compact)+'\n';
  if(output.size()>65536)QCoreApplication::exit(1);
  else flush();
 }
 void display(bool applied=false,bool placed=false);
 void report();
 void apply(const QJsonObject& msg);
 void copy(){send({{"event","copy"}});}
 bool arranging()const{return views.empty();}
 void watchScreens();
 void cover();
 void layoutChanged();
 void arrange();
};

QList<PinScreen> pinScreens(){
 QList<PinScreen> list;
 // Without any display Qt keeps one that has no size.
 for(auto* screen:QGuiApplication::screens())if(!screen->geometry().isEmpty())list.append({screen->name(),screen->geometry()});
 return list;
}

// A fixed coordinate system while dragging, even across outputs. Only the
// painted part of a layer accepts input. The selector uses the higher Overlay
// layer and sees presses over a pin just as it does over other windows.
class Surface final:public QWidget {
 Picture& pin_;
 PinGeometry& g_;
 QPointer<QScreen> screen_;
 QRect output_,area_;
 bool dragging_=false,pendingAutoScale_=false;
 void syncAutoScale(){
  if(!pin_.autoSized||!screen_||screen_!=pin_.autoScreen)return;
  const qreal dpr=devicePixelRatioF();
  if(!std::isfinite(dpr)||dpr<=0.0||qAbs(dpr-pin_.autoScale)<=1e-3)return;
  pin_.autoScale=dpr;
  g_.rect=PinGeometry::initialRect(pin_.image.size(),screen_->availableGeometry(),dpr);
  g_.original=g_.rect.size();
  pin_.display();
 }
#ifdef PUTGD_PIN_LAYER_SHELL
 bool awaitingFrame_=false;
 bool acceptsKeyboard_=false;
 void enableKeyboard(){
  if(!pin_.layer||acceptsKeyboard_)return;
  awaitingFrame_=false;
  acceptsKeyboard_=true;
  using Layer=LayerShellQt::Window;
  Layer::get(windowHandle())->setKeyboardInteractivity(Layer::KeyboardInteractivityOnDemand);
  update();
 }
#endif
 QPoint grab_;
 Ui::Surface* tools_;
 QToolButton *close_,*copy_;
 void controls(bool on) {
  if(!on||dragging_){tools_->hide();return;}
  const QRect visible=area_.intersected(rect());
  if(visible.isEmpty()){tools_->hide();return;}
  // Keep a drag target beside the buttons even on a small selection.
  const int edge=qMin(32,qMin(visible.height(),visible.width()/2));
  if(edge<12){tools_->hide();return;}
  const int count=edge<32?1:qBound(1,(visible.width()-12)/32,3);
  close_->setGeometry(0,0,edge,edge);
  tools_->resize(count*edge,edge);
  tools_->move(qMax(visible.left(),visible.right()+1-tools_->width()),visible.top());
  tools_->show();
 }
 QPoint desktop(QMouseEvent* e)const{
  return pin_.layer?output_.topLeft()+e->position().toPoint():e->globalPosition().toPoint();
 }
public:
 Surface(Picture& pin,QScreen* screen)
  :QWidget(nullptr,Qt::Tool|Qt::FramelessWindowHint|Qt::WindowStaysOnTopHint),
   pin_(pin),g_(pin.geometry),screen_(screen),output_(screen->geometry()){
  setAttribute(Qt::WA_TranslucentBackground);
  setAttribute(Qt::WA_ShowWithoutActivating);
  setFocusPolicy(Qt::StrongFocus);
  setCursor(Qt::OpenHandCursor);
  setWindowTitle(strings::core::window::title(label::title()));
  setAccessibleName(label::title());setAccessibleDescription(label::hint());
  setScreen(screen);
  tools_=new Ui::Surface("raised",{},this);tools_->setCursor(Qt::ArrowCursor);tools_->hide();
  const auto button=[this](int x,const QIcon& icon,const QString& text){
   auto* b=Ui::toolButton({},{},"quiet",tools_);
   b->setIcon(icon);b->setToolTip(text);b->setAccessibleName(text);b->setGeometry(x,0,32,32);
   return b;
  };
  close_=button(0,Ui::chromeIcon("close"),label::close());
  copy_=button(32,Ui::icon("copy"),label::copy());
  auto* opacity=button(64,Ui::icon("eye"),label::opacity());
  connect(close_,&QToolButton::clicked,this,[]{QCoreApplication::quit();});
  connect(copy_,&QToolButton::clicked,this,[this]{pin_.copy();});
  connect(opacity,&QToolButton::clicked,this,[this]{
   g_.opacity=g_.opacity<=25?100:g_.opacity-25;pin_.display();
  });
#ifdef PUTGD_PIN_LAYER_SHELL
  if(pin.layer){
   setGeometry(output_);winId();
   if(windowHandle())windowHandle()->setScreen(screen);
   using Layer=LayerShellQt::Window;
   auto* layer=Layer::get(windowHandle());
   layer->setScope("putgd-pin");layer->setLayer(Layer::LayerTop);
   layer->setAnchors(Layer::Anchors(Layer::AnchorTop)|Layer::AnchorBottom|Layer::AnchorLeft|Layer::AnchorRight);
   layer->setExclusiveZone(-1);
   // labwc gives a top layer keyboard focus on map even in on-demand
   // mode. Enable click-to-focus only after the first frame is on screen.
   layer->setKeyboardInteractivity(Layer::KeyboardInteractivityNone);
   // KWin activates a mapped top layer when it starts accepting keys.
   // Wait for an actual click there, including clicks on the controls.
   if(pin.focusOnPress){
    for(auto* b:{close_,copy_,opacity})connect(b,&QToolButton::pressed,this,&Surface::enableKeyboard);
   }else windowHandle()->installEventFilter(this);
  }
#endif
 }
 bool mapped()const{return isVisible()&&windowHandle()&&windowHandle()->isExposed();}
 void copied(bool ok){
  copy_->setIcon(ok?Ui::icon("check"):Ui::chromeIcon("close"));
  copy_->setToolTip(ok?label::copy():label::copy_failed());
  QTimer::singleShot(1400,this,[this]{copy_->setIcon(Ui::icon("copy"));copy_->setToolTip(label::copy());});
 }
 void sync(){
  const auto old=area_;
  if(pin_.layer){
   area_=g_.rect.translated(-output_.topLeft());
   const QRect visible=area_.intersected(QRect(QPoint(),output_.size()));
   if(visible.isEmpty()&&!dragging_){hide();return;}
   // An empty Wayland input mask means the entire surface.
   windowHandle()->setMask(visible.isEmpty()?QRegion(-2,-2,1,1):QRegion(visible));
  }else{
   area_=QRect(QPoint(),g_.rect.size());
   setGeometry(g_.rect);
  }
  if(!tools_->isHidden())controls(true);
  // At 125, 150 or 175 % an edge can lie within a screen pixel. Rounded, the region then leaves out the pixels
  // the outline is drawn on, and a line of the pin stayed behind at each place it was dragged through (#4521).
  constexpr QMargins edge(2,2,2,2);
  show();update(QRegion(old+edge)|(area_+edge));
 }
protected:
 bool event(QEvent* e)override{
#if QT_VERSION>=QT_VERSION_CHECK(6,6,0)
  if(e->type()==QEvent::DevicePixelRatioChange)syncAutoScale();
#endif
  return QWidget::event(e);
 }
#ifdef PUTGD_PIN_LAYER_SHELL
 bool eventFilter(QObject* object,QEvent* event)override{
  if(object==windowHandle()&&event->type()==QEvent::UpdateRequest&&awaitingFrame_)enableKeyboard();
  return QWidget::eventFilter(object,event);
 }
 void hideEvent(QHideEvent* event)override{
  if(pin_.layer&&windowHandle()){
   awaitingFrame_=acceptsKeyboard_=false;
   using Layer=LayerShellQt::Window;
   Layer::get(windowHandle())->setKeyboardInteractivity(Layer::KeyboardInteractivityNone);
  }
  QWidget::hideEvent(event);
 }
#endif
 void paintEvent(QPaintEvent*)override{
  const qreal dpr=devicePixelRatioF();
  if(pin_.autoSized&&screen_&&screen_==pin_.autoScreen&&!pendingAutoScale_&&std::isfinite(dpr)&&dpr>0.0&&qAbs(dpr-pin_.autoScale)>1e-3){
   pendingAutoScale_=true;
   QMetaObject::invokeMethod(this,[this]{pendingAutoScale_=false;syncAutoScale();},Qt::QueuedConnection);
  }
  QPainter p(this);
  p.setCompositionMode(QPainter::CompositionMode_Source);p.fillRect(rect(),Qt::transparent);
  p.setCompositionMode(QPainter::CompositionMode_SourceOver);
  p.setOpacity(g_.opacity/100.);
  if(PinGeometry::isOneToOne(area_.size(),pin_.image.size(),dpr,g_.zoom)){
   p.save();
   p.setClipRect(area_);
   p.setRenderHint(QPainter::SmoothPixmapTransform,false);
   p.scale(1.0/dpr,1.0/dpr);
   p.drawImage(QPoint(qRound(area_.left()*dpr),qRound(area_.top()*dpr)),pin_.image);
   p.restore();
  }else{
   p.setRenderHint(QPainter::SmoothPixmapTransform,true);
   p.drawImage(area_,pin_.image);
  }
  p.setPen(QPen(palette().color(QPalette::Mid),0));p.drawRect(area_.adjusted(0,0,-1,-1));
#ifdef PUTGD_PIN_LAYER_SHELL
  // Like the region selector, wait for Qt Wayland's frame callback.
  if(pin_.layer&&!pin_.focusOnPress&&!acceptsKeyboard_&&!awaitingFrame_){
   awaitingFrame_=true;
   windowHandle()->requestUpdate();
  }
#endif
 }
 void enterEvent(QEnterEvent*)override{controls(true);}
 void leaveEvent(QEvent*)override{controls(false);}
 void closeEvent(QCloseEvent* e)override{
  // A person closes a layer with its button, Escape or the middle button. The desktop closes it with its display.
  if(!pin_.layer||(!pin_.mapped&&++pin_.refused>5))QCoreApplication::quit();
  else{e->accept();pin_.layoutChanged();}
 }
 void mousePressEvent(QMouseEvent* e)override{
  if(e->button()==Qt::MiddleButton){QCoreApplication::quit();return;}
  if(e->button()!=Qt::LeftButton)return;
#ifdef PUTGD_PIN_LAYER_SHELL
  if(pin_.focusOnPress)enableKeyboard();
#endif
  setFocus();
  pin_.autoSized=false;
  if(pin_.gnome){
   if(!pin_.placing){
    pin_.placing=true;
    pin_.send({{"event","place"},{"drag",true},{"x",e->position().toPoint().x()},{"y",e->position().toPoint().y()}});
   }
   return;
  }
  dragging_=true;grab_=desktop(e)-g_.rect.topLeft();
  controls(false);setCursor(Qt::ClosedHandCursor);
 }
 void mouseMoveEvent(QMouseEvent* e)override{
  if(!dragging_)return;
  g_.rect.moveTopLeft(desktop(e)-grab_);pin_.display();
 }
 void mouseReleaseEvent(QMouseEvent* e)override{
  if(e->button()!=Qt::LeftButton||!dragging_)return;
  dragging_=false;setCursor(Qt::OpenHandCursor);pin_.display();controls(underMouse());
 }
 void wheelEvent(QWheelEvent* e)override{
  const int delta=e->angleDelta().y();
  if(!delta||pin_.placing||dragging_)return;
  if(e->modifiers().testFlag(Qt::ControlModifier))g_.opacity=qBound(10,g_.opacity+(delta>0?5:-5),100);
  else{pin_.autoSized=false;g_.scale(g_.zoom+(delta>0?10:-10),g_.rect.topLeft()+e->position().toPoint()-area_.topLeft());}
  pin_.display();
 }
 void keyPressEvent(QKeyEvent* e)override{
  if(e->key()==Qt::Key_Escape)QCoreApplication::quit();
  else if(e->matches(QKeySequence::Copy))pin_.copy();
  else QWidget::keyPressEvent(e);
 }
};

// Watch every QScreen (even one temporarily reporting an empty geometry) so
// gaining or changing size triggers a clean rearrange.
void Picture::watchScreens(){
 screenWatch=std::make_unique<QObject>();
 for(auto* screen:QGuiApplication::screens())
  QObject::connect(screen,&QScreen::geometryChanged,screenWatch.get(),[this]{layoutChanged();});
}

// A layer belongs to one display for life.
void Picture::cover(){
 watchScreens();
 for(auto* screen:QGuiApplication::screens()){
  if(screen->geometry().isEmpty())continue;
  views.push_back(std::make_unique<Surface>(*this,screen));
 }
}

// The old layers go at once: their input areas are wrong on the new layout. They are deleted later, for one of
// them may be what brought us here. Displays report a change in several steps, so the new ones wait for the last.
void Picture::layoutChanged(){
 for(auto& view:views){view->hide();discarded.push_back(std::move(view));}
 views.clear();
 settle.start();
}

void Picture::arrange(){
 discarded.clear();
 watchScreens();
 const auto screens=pinScreens();
 if(screens.isEmpty())return;   // until one is added
 geometry.arrange(screens);
 mapped=false;cover();
 display();
 if(!queuedUpdate.isEmpty())apply(std::exchange(queuedUpdate,{}));
}

void Picture::display(bool applied,bool placed){
 if(layer&&arranging())return;
 QList<QRect> screens;
 for(auto* screen:QGuiApplication::screens())screens.append(screen->geometry());
 const auto before=geometry.rect;
 geometry.keepVisible(screens);
 if(gnome&&placed){
  if(before!=geometry.rect){
   if(correcting){QCoreApplication::exit(2);return;}
   correcting=true;placed=false;
  }else correcting=false;
 }
 if(layer)geometry.remember(pinScreens());
 for(auto& view:views)view->sync();
 ack|=applied;
 if(!mapped){
  // A role request alone doesn't mean the compositor mapped the surface.
  for(const auto& view:views)if(view->mapped())mapped=true;
  if(!mapped){
   QTimer::singleShot(25,&pipe,[this]{display();});
   return;
  }
  refused=0;
 }
 if(gnome&&!placed){
  if(placing)return;
  placing=true;
  send({{"event","place"},{"x",geometry.rect.x()},{"y",geometry.rect.y()}});
  return;
 }
 report();
}

void Picture::apply(const QJsonObject& msg){
 if(placing||(layer&&arranging())){queuedUpdate=msg;return;}
 auto& g=geometry;
 if(msg.contains("zoom")){autoSized=false;g.scale(msg["zoom"].toInt(),g.rect.center());}
 if(msg.contains("x")){autoSized=false;g.rect.moveTopLeft({msg["x"].toInt(),msg["y"].toInt()});}
 if(msg.contains("opacity"))g.opacity=msg["opacity"].toInt();
 display(true);
}

void Picture::report(){
 const auto r=geometry.rect;
 send({{"event","state"},{"applied",std::exchange(ack,false)},{"x",r.x()},{"y",r.y()},
       {"width",r.width()},{"height",r.height()},{"zoom",geometry.zoom},{"opacity",geometry.opacity}});
}
}

int runPin(QApplication& app,QIODevice& pipe){
 Picture pin(pipe);
 QByteArray input;QJsonObject header;
 QObject::connect(&pipe,&QIODevice::readChannelFinished,&app,&QCoreApplication::quit);
 QObject::connect(&pipe,&QIODevice::bytesWritten,&app,[&]{pin.flush();});
 QObject::connect(&pipe,&QIODevice::readyRead,&app,[&]{
  input+=pipe.readAll();
  if(header.isEmpty()){
   const auto end=input.indexOf('\n');
   if(end<0)return;
   header=QJsonDocument::fromJson(input.left(end)).object();input.remove(0,end+1);
   if(header["bytes"].toInt()<=0||header["bytes"].toInt()>128*1024*1024){app.exit(2);return;}
  }
  if(pin.image.isNull()){
   const auto bytes=header["bytes"].toInt();
   if(input.size()<bytes)return;
   pin.layer=header["layer"].toBool();pin.gnome=header["gnome"].toBool();
   pin.focusOnPress=header["focusOnPress"].toBool();
#ifndef PUTGD_PIN_LAYER_SHELL
   if(pin.layer){app.exit(2);return;}
#endif
   Theme::setScheme(header["appearance"]=="light"?Theme::Scheme::Light:Theme::Scheme::Dark);
   if((pin.gnome||pin.layer)!=app.platformName().startsWith("wayland")){app.exit(2);return;}
   pin.image=QImage::fromData(reinterpret_cast<const uchar*>(input.constData()),bytes,"PNG");
   input=input.mid(bytes);
   if(pin.image.isNull()){app.exit(2);return;}
   auto& g=pin.geometry;
   g.rect=QRect(header["x"].toInt(),header["y"].toInt(),header["width"].toInt(),header["height"].toInt());
   auto* primary=app.primaryScreen();
   if(!primary){app.exit(2);return;}
   if(g.rect.isEmpty()){
    const bool wayland=pin.layer||pin.gnome;
    pin.autoSized=!wayland||QT_VERSION>=QT_VERSION_CHECK(6,5,0);
    pin.autoScreen=primary;
    pin.autoScale=PinGeometry::initialScale(primary->devicePixelRatio(),wayland);
    g.rect=PinGeometry::initialRect(pin.image.size(),primary->availableGeometry(),pin.autoScale);
   }
   g.original=g.rect.size();
   if(pin.layer){
    pin.settle.setSingleShot(true);pin.settle.setInterval(250);
    QObject::connect(&pin.settle,&QTimer::timeout,&pipe,[&]{pin.arrange();});
    QObject::connect(&app,&QGuiApplication::screenAdded,&pipe,[&]{pin.layoutChanged();});
    QObject::connect(&app,&QGuiApplication::screenRemoved,&pipe,[&]{pin.layoutChanged();});
    pin.cover();
   }else pin.views.push_back(std::make_unique<Surface>(pin,primary));
   pin.display();
  }
  while(input.contains('\n')){
   const auto end=input.indexOf('\n');const auto msg=QJsonDocument::fromJson(input.left(end)).object();input.remove(0,end+1);
   if(msg.contains("appearance")){
    Theme::setScheme(msg["appearance"]=="light"?Theme::Scheme::Light:Theme::Scheme::Dark);
    continue;
   }
   if(msg.contains("copied")){for(auto& view:pin.views)view->copied(msg["copied"].toBool());continue;}
   if(msg["placed"].toBool()){
    pin.placing=false;
    pin.geometry.rect.moveTopLeft({msg["x"].toInt(),msg["y"].toInt()});
    pin.display(false,true);
    if(!pin.queuedUpdate.isEmpty())pin.apply(std::exchange(pin.queuedUpdate,{}));
   }else pin.apply(msg);
  }
 });
 return app.exec();
}
}

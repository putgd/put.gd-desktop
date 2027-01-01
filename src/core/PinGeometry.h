#pragma once
#include <QRect>
#include <QList>
#include <QString>
#include <QtGlobal>
#include <algorithm>
#include <cmath>

namespace putgd {
enum class PinBackend { Unsupported, X11, LayerShell, Gnome };
inline PinBackend pinBackend(const QString& adapter) {
 if(adapter=="cinnamon-x11"||adapter=="cinnamon-core-x11")return PinBackend::X11;
 if(adapter=="kde-wayland"||adapter=="hyprland-wayland"||adapter=="budgie-wayland")return PinBackend::LayerShell;
 if(adapter=="gnome-wayland")return PinBackend::Gnome;
 return PinBackend::Unsupported;
}

struct PinScreen { QString name; QRect rect; };

// A pin is sized in desktop coordinates. A 300 px image selected across
// 200 logical pixels must still cover 200 at 100%, even on another output.
struct PinGeometry {
 QRect rect;
 QSize original;
 int zoom=100,opacity=100;
 static qreal initialScale(qreal reportedScale,bool wayland,int qtVersion=QT_VERSION) {
  // Qt older than 6.5 lacks wp_fractional_scale_v1 and reports the rounded-up
  // integer wl_output scale (for example 2 at 125% or 150%), which would shrink
  // pinned images below their actual pixel size. Keep today's 1.0 sizing there.
  if(wayland&&qtVersion<QT_VERSION_CHECK(6,5,0))return 1.0;
  return (std::isfinite(reportedScale)&&reportedScale>0.0)?reportedScale:1.0;
 }
 static QRect initialRect(const QSize& imagePixels,const QRect& available,qreal scale) {
  const qreal dpr=(std::isfinite(scale)&&scale>0.0)?scale:1.0;
  QSize size(std::max(1,int(std::ceil(imagePixels.width()/dpr-1e-6))),
             std::max(1,int(std::ceil(imagePixels.height()/dpr-1e-6))));
  const QSize limit=(available.size()/2).expandedTo(QSize(1,1));
  if(size.width()>limit.width()||size.height()>limit.height())
   size.scale(limit,Qt::KeepAspectRatio);
  QRect placement(QPoint(),size.expandedTo(QSize(1,1)));
  placement.moveCenter(available.center());
  return placement;
 }
 static bool isOneToOne(const QSize& logicalArea,const QSize& imagePixels,qreal scale,int zoomPercent) {
  if(logicalArea.isEmpty()||imagePixels.isEmpty()||!std::isfinite(scale)||scale<=0.0)return false;
  const qreal physW=logicalArea.width()*scale;
  const qreal physH=logicalArea.height()*scale;
  const qreal tolerance=std::max<qreal>(1.0,scale);
  if(zoomPercent==100&&std::abs(physW-imagePixels.width())<=tolerance&&std::abs(physH-imagePixels.height())<=tolerance)
   return true;
  return std::abs(physW-imagePixels.width())<0.5&&std::abs(physH-imagePixels.height())<0.5;
 }
 void scale(int percent,QPoint anchor) {
  zoom=qBound(10,percent,800);
  const auto size=(original*(zoom/100.)).expandedTo(QSize(1,1));
  const auto offset=anchor-rect.topLeft();
  rect=QRect(anchor-QPoint(qRound(double(offset.x())*size.width()/rect.width()),
                           qRound(double(offset.y())*size.height()/rect.height())),size);
 }
 void keepVisible(const QList<QRect>& screens) {
  if(screens.isEmpty())return;
  for(const auto& screen:screens){
   const auto visible=screen.intersected(rect);
   if(visible.width()>=qMin(16,rect.width())&&visible.height()>=qMin(16,rect.height()))return;
  }
  rect.moveCenter(screens.first().center());
 }
 // The display the pin is on and its place there. A display that is switched off, comes back or gets another
 // scale also moves the others in desktop coordinates, so the pin follows its display and not the number.
 void remember(const QList<PinScreen>& screens) {
  if(rect==kept_)return;   // here since arrange(); the pin's own display may still come back
  qint64 most=0;
  for(const auto& screen:screens){
   const auto part=screen.rect.intersected(rect).size();
   if(part.isEmpty()||qint64(part.width())*part.height()<=most)continue;
   most=qint64(part.width())*part.height();
   home_=screen.name;offset_=rect.topLeft()-screen.rect.topLeft();homeSize_=screen.rect.size();
  }
  kept_=rect;
 }
 // After the displays have changed. The size stays, as a window's does.
 void arrange(const QList<PinScreen>& screens) {
  QList<QRect> order;
  bool matched=false;
  for(const auto& screen:screens){
   if(!matched&&!home_.isEmpty()&&screen.name==home_){
    matched=true;
    order.prepend(screen.rect);
    QPoint placed=screen.rect.topLeft()+offset_;
    if(!homeSize_.isEmpty()&&screen.rect.size()!=homeSize_){
     const int ox=qRound(double(offset_.x())*screen.rect.width()/homeSize_.width());
     const int oy=qRound(double(offset_.y())*screen.rect.height()/homeSize_.height());
     placed=screen.rect.topLeft()+QPoint(ox,oy);
     const int maxX=screen.rect.right()+1-rect.width();
     const int maxY=screen.rect.bottom()+1-rect.height();
     if(maxX>=screen.rect.left())placed.setX(qBound(screen.rect.left(),placed.x(),maxX));
     else placed.setX(screen.rect.center().x()-(rect.width()-1)/2);
     if(maxY>=screen.rect.top())placed.setY(qBound(screen.rect.top(),placed.y(),maxY));
     else placed.setY(screen.rect.center().y()-(rect.height()-1)/2);
    }
    rect.moveTopLeft(placed);
    continue;
   }
   order.append(screen.rect);
  }
  keepVisible(order);kept_=rect;
 }
 // Kept by remember() and arrange().
 QString home_;
 QPoint offset_;
 QSize homeSize_;
 QRect kept_;
};
}

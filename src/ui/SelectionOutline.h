#pragma once
#include <QColor>
#include <QImage>
#include <QPainter>
#include <QRectF>
#include <QtMath>
#include <algorithm>
namespace putgd {
// Paint entirely inside the selected bounds; selection/capture geometry is independent.
inline void paintSelectionOutline(QPainter& painter,const QRectF& bounds){
 auto ring=[&](QRectF rect,qreal width,QColor color){
  if(rect.isEmpty())return;
  const qreal x=std::min(width,rect.width()),y=std::min(width,rect.height());
  painter.fillRect(QRectF(rect.left(),rect.top(),rect.width(),y),color);
  painter.fillRect(QRectF(rect.left(),rect.bottom()-y,rect.width(),y),color);
  painter.fillRect(QRectF(rect.left(),rect.top(),x,rect.height()),color);
  painter.fillRect(QRectF(rect.right()-x,rect.top(),x,rect.height()),color);
 };
 ring(bounds,3,Qt::black);
 ring(bounds.adjusted(1,1,-1,-1),1,Qt::white);
}
// Whether a picture of the screen still shows that outline around bounds, both in
// pixels of the picture. Two of the four edges are enough: a desktop panel can lie
// over one, and an outline from just before the end of a drag shares only the two
// edges at the drag's start.
inline bool selectionOutlineShown(const QImage& screen,const QRectF& bounds,qreal density){
 const auto area=bounds.toAlignedRect();
 const int depth=qCeil(3*density)+1;
 if(std::min(area.width(),area.height())<2*depth)return false;
 const auto crosses=[&](QPoint at,QPoint inward){
  int passed=0; // black, white, black
  for(int i=0;i<=depth&&passed<3;++i,at+=inward){
   if(!screen.valid(at))continue;
   const auto color=screen.pixelColor(at);
   const auto [low,high]=std::minmax({color.red(),color.green(),color.blue()});
   if(passed==1?low>=240:high<=15)++passed;
  }
  return passed==3;
 };
 constexpr int points=12;
 int found=0;
 for(int i=0;i<points;++i){
  const int x=area.left()+area.width()*(2*i+1)/(2*points),y=area.top()+area.height()*(2*i+1)/(2*points);
  found+=crosses({x,area.top()},{0,1})+crosses({x,area.bottom()},{0,-1})+crosses({area.left(),y},{1,0})+crosses({area.right(),y},{-1,0});
 }
 return found*5>=4*points*2;
}
}

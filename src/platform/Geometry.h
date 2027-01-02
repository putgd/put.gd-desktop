#pragma once
#include "core/Error.h"
#include <QImage>
#include <QRectF>
#include <QList>
#include <algorithm>
#include <cmath>
#include <utility>
namespace putgd {
// Pixels are already oriented as displayed. Rotation records the native output
// orientation; it must not cause a second rotation of the desktop snapshot.
struct CaptureFrame {
 QString identity;
 QRectF logicalRect;
 QRect nativeRect;
 qreal density=1;
 int rotation=0;
 QImage pixels;
};
// True when density matches the output's native/logical ratio within the rounding of the logical size.
inline bool frameDensityMatches(const QSize& native,const QRectF& logical,qreal density) {
 return !native.isEmpty()&&!logical.isEmpty()&&std::isfinite(density)&&density>0&&
        std::abs(native.width()/density-logical.width())<=0.5+1e-6&&
        std::abs(native.height()/density-logical.height())<=0.5+1e-6;
}
// Native crop rectangle for one output. Uses frame.density when logicalRect was
// rounded from native / density, keeping native / logical otherwise (including
// exact divisions where float32 compositor scales carry rounding noise). Pins
// the far edge so a full-output selection returns the exact native size.
inline QRect frameCropRect(const CaptureFrame& frame,const QRectF& selection) {
 const QSize native=frame.pixels.isNull()?frame.nativeRect.size():frame.pixels.size();
 const QRectF lr=frame.logicalRect,part=lr.intersected(selection);
 if(native.isEmpty()||lr.isEmpty()||part.isEmpty())return {};
 const qreal step=frame.density*120;
 const bool rounded=frameDensityMatches(native,lr,frame.density)&&
  (std::abs(native.width()/frame.density-lr.width())>1e-3||
   (std::abs(native.height()/frame.density-lr.height())>1e-3&&std::abs(step-std::round(step))<1e-4));
 const qreal sx=rounded?frame.density:native.width()/lr.width(),sy=rounded?frame.density:native.height()/lr.height();
 const auto axis=[](qreal a,qreal b,qreal minV,qreal maxV,qreal scale,int limit)->std::pair<int,int>{
  const int lo=int(std::clamp(std::floor((a-minV)*scale+1e-6),qreal(0),qreal(limit-1)));
  const int hi=b>=maxV?limit:int(std::clamp(std::ceil((b-minV)*scale-1e-6),qreal(lo+1),qreal(limit)));
  return {lo,hi};
 };
 const auto [left,right]=axis(part.left(),part.right(),lr.left(),lr.right(),sx,native.width());
 const auto [top,bottom]=axis(part.top(),part.bottom(),lr.top(),lr.bottom(),sy,native.height());
 return QRect(left,top,right-left,bottom-top);
}
QImage composeFrames(const QList<CaptureFrame>&,const QRectF& selection,qint64 maxPixels,Error&);
}

#pragma once
#include "platform/Geometry.h"
#include <cmath>
namespace putgd {
// A validated complete single-output snapshot already is the composed image.
// QImage shares immutable pixels until a writer detaches; partial captures and
// every rejected metadata/budget case retain the shared geometry implementation.
// Whether a frozen layout still describes the outputs: same outputs, rectangles, density and
// rotation. Shared by the Wayland adapters' "did the display change?" checks.
inline bool sameOutputLayout(const QList<CaptureFrame>& before,const QList<CaptureFrame>& now){
 if(now.size()!=before.size())return false;
 for(const auto& frame:before){bool found=false;for(const auto& current:now)if(current.identity==frame.identity&&current.logicalRect==frame.logicalRect&&current.nativeRect==frame.nativeRect&&current.density==frame.density&&current.rotation==frame.rotation)found=true;if(!found)return false;}
 return true;
}
inline QImage composeOutputFrames(const QList<CaptureFrame>& frames,const QRectF& selection,
                              qint64 maxPixels,Error& error) {
 if(frames.size()==1){
  const auto& frame=frames.constFirst();const auto rect=frame.logicalRect;
  if(rect==selection&&std::isfinite(rect.x())&&std::isfinite(rect.y())&&
     std::isfinite(rect.width())&&std::isfinite(rect.height())&&rect.width()>0&&rect.height()>0&&
     !frame.identity.isEmpty()&&!frame.nativeRect.isEmpty()&&std::isfinite(frame.density)&&frame.density>0&&
     !frame.pixels.isNull()&&frame.pixels.size()==frame.nativeRect.size()&&
     qint64(frame.pixels.width())*frame.pixels.height()<=maxPixels){
   // Only skip the deep copy if it would copy the complete pixel rectangle.
   if(frameCropRect(frame,selection)==frame.pixels.rect())return frame.pixels;
  }
 }
 return composeFrames(frames,selection,maxPixels,error);
}
}

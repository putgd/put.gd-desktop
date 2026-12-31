#include "Geometry.h"
#include <QPainter>
#include <QRegion>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>
#include "putgd/strings/platform.h"
namespace putgd {
namespace {
bool frameOpaque(const QImage& image,const QRectF& source) {
 if(!image.hasAlphaChannel())return true;
 const auto format=image.format();
 if(format!=QImage::Format_ARGB32&&format!=QImage::Format_ARGB32_Premultiplied&&
    format!=QImage::Format_RGBA8888&&format!=QImage::Format_RGBA8888_Premultiplied)return false;
 const QRect area=source.toAlignedRect().adjusted(-1,-1,1,1).intersected(image.rect());
 if(area.isEmpty())return false;
 const int x0=area.left(),width=area.width();
 for(int y=area.top();y<=area.bottom();++y){
  const uchar* row=image.constScanLine(y)+qsizetype(x0)*4;
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
  int x=0;
  for(;x+4<=width;x+=4){
   quint64 w0=0,w1=0;
   std::memcpy(&w0,row+qsizetype(x)*4,8);
   std::memcpy(&w1,row+qsizetype(x)*4+8,8);
   if(((w0&w1)&0xff000000ff000000ULL)!=0xff000000ff000000ULL)return false;
  }
  for(;x<width;++x){
   quint32 px=0;
   std::memcpy(&px,row+qsizetype(x)*4,4);
   if((px&0xff000000U)!=0xff000000U)return false;
  }
#else
  if(format==QImage::Format_ARGB32||format==QImage::Format_ARGB32_Premultiplied){
   const auto* pixels=reinterpret_cast<const QRgb*>(row);
   for(int x=0;x<width;++x)if(qAlpha(pixels[x])!=255)return false;
  }else{
   for(int x=0;x<width;++x)if(row[qsizetype(x)*4+3]!=255)return false;
  }
#endif
 }
 return true;
}
}
QImage composeFrames(const QList<CaptureFrame>& frames,const QRectF& selection,qint64 maxPixels,Error& error) {
 auto finite=[](const QRectF& r){return std::isfinite(r.x())&&std::isfinite(r.y())&&std::isfinite(r.width())&&std::isfinite(r.height())&&r.width()>0&&r.height()>0;};
 if(!finite(selection)||frames.isEmpty()) {error={"capture_geometry",putgd::strings::platform::geometry::no_valid_capture_selection(),{}};return {};}
 qreal density=0;QList<const CaptureFrame*> participating;
 for(const auto& f:frames) {
  if(!finite(f.logicalRect)||f.nativeRect.isEmpty()||f.identity.isEmpty()||!std::isfinite(f.density)||f.density<=0||f.pixels.isNull()||f.pixels.width()!=f.nativeRect.width()||f.pixels.height()!=f.nativeRect.height()) {error={"capture_geometry",putgd::strings::platform::geometry::invalid_monitor_frame_metadata(),{}};return {};}
  if(f.logicalRect.intersects(selection)){participating.append(&f);density=std::max(density,f.density);}
 }
 if(participating.isEmpty()){error={"capture_geometry",putgd::strings::platform::geometry::selection_does_not_intersect_an(),{}};return {};}
 if(participating.size()==1){
  const auto& f=*participating.first();const auto part=f.logicalRect.intersected(selection);
  const qreal sx=f.pixels.width()/f.logicalRect.width(),sy=f.pixels.height()/f.logicalRect.height();
  const int left=int(std::floor((part.left()-f.logicalRect.left())*sx)),top=int(std::floor((part.top()-f.logicalRect.top())*sy));
  const int right=int(std::ceil((part.right()-f.logicalRect.left())*sx)),bottom=int(std::ceil((part.bottom()-f.logicalRect.top())*sy));
  if(qint64(right-left)*(bottom-top)>maxPixels){error={"image_limit",putgd::strings::platform::failure::pixel_limit(),{}};return {};}
  // An entirely single-monitor selection preserves its original pixel grid.
  // Selections extending into layout gaps still need the transparent canvas.
  if(f.logicalRect.contains(selection))return f.pixels.copy(QRect(left,top,right-left,bottom-top));
 }

 // Round output boundaries outwards once, then derive every destination rectangle
 // from the same origin so adjacent monitor edges cannot acquire rounding cracks.
 const qreal originX=std::floor(selection.left()*density),originY=std::floor(selection.top()*density);
 const auto width=std::ceil(selection.right()*density)-originX,height=std::ceil(selection.bottom()*density)-originY;
 if(!std::isfinite(width)||!std::isfinite(height)||width>std::numeric_limits<int>::max()||height>std::numeric_limits<int>::max()||width*height>maxPixels) {error={"image_limit",putgd::strings::platform::failure::pixel_limit(),{}};return {};}
 const int outW=int(width),outH=int(height);
 struct Draw {const CaptureFrame* frame;QRectF dest,source;};
 QList<Draw> draws;draws.reserve(participating.size());
 QRegion covered;
 bool exactCoverage=outW>0&&outH>0;
 for(const auto* f:participating) {
  const auto intersection=f->logicalRect.intersected(selection);
  const auto left=std::floor(intersection.left()*density-originX),top=std::floor(intersection.top()*density-originY);
  const auto right=std::ceil(intersection.right()*density-originX),bottom=std::ceil(intersection.bottom()*density-originY);
  const qreal sx=f->pixels.width()/f->logicalRect.width(),sy=f->pixels.height()/f->logicalRect.height();
  const QRectF source=QRectF((intersection.x()-f->logicalRect.x())*sx,(intersection.y()-f->logicalRect.y())*sy,intersection.width()*sx,intersection.height()*sy).intersected(QRectF(0,0,f->pixels.width(),f->pixels.height()));
  const QRectF dest(left,top,right-left,bottom-top);
  draws.append({f,dest,source});
  if(left>=0&&top>=0&&right<=outW&&bottom<=outH&&right>left&&bottom>top&&source.width()>=1.0&&source.height()>=1.0)
   covered+=QRect(int(left),int(top),int(right-left),int(bottom-top));
  else exactCoverage=false;
 }
 bool opaque=exactCoverage&&(QRegion(QRect(0,0,outW,outH))-covered).isEmpty();
 if(opaque)for(const auto& d:std::as_const(draws))if(!frameOpaque(d.frame->pixels,d.source)){opaque=false;break;}
 QImage result(outW,outH,opaque?QImage::Format_RGB32:QImage::Format_ARGB32);if(result.isNull()){error={"image_limit",putgd::strings::platform::geometry::cannot_allocate_capture_image(),{}};return {};}
 if(!opaque)result.fill(Qt::transparent);
 QPainter painter(&result);painter.setRenderHint(QPainter::SmoothPixmapTransform,false);
 if(opaque)painter.setCompositionMode(QPainter::CompositionMode_Source);
 for(const auto& d:std::as_const(draws))painter.drawImage(d.dest,d.frame->pixels,d.source);
 return result;
}
}

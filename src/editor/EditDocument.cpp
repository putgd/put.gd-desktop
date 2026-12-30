#include "EditDocument.h"
#include "core/CaptureStyleRender.h"
#include "core/ColorEmojiFont.h"
#include "core/RoundedPath.h"
#include "HighlightFilter.h"
#include <QBuffer>
#include <QColorSpace>
#include <QFont>
#include <QFontInfo>
#include <QFontMetrics>
#include <QGlyphRun>
#include <QHash>
#include <QImageWriter>
#include <QPainter>
#include <QPainterPath>
#include <QPainterPathStroker>
#include <QRawFont>
#include <QSet>
#include <QTextLayout>
#include <QtMath>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <vector>

namespace putgd::editor {
namespace {
QRect normalizedBox(const QPoint& a,const QPoint& b){return QRect(QPoint(std::min(a.x(),b.x()),std::min(a.y(),b.y())),QPoint(std::max(a.x(),b.x()),std::max(a.y(),b.y())));}
// Exact 24-bit fixed-point reciprocal for window in [1, 256]:
// for all 0 <= s <= 255 * window, ((s * recip) >> 24) == s / window bit-for-bit.
constexpr uint32_t boxReciprocal24(uint32_t window){return ((1u<<24)+window-1u)/window;}

void boxHorizontalPassFast(uint8_t* base,qsizetype strideBytes,int width,int height,int box,std::vector<uint8_t>& rowBuf){
 if(width<2||box<1)return;
 const uint32_t window=uint32_t(2*box+1);
 const uint32_t recip=boxReciprocal24(window);
 const size_t rowBytes=size_t(width)*4;
 rowBuf.resize(rowBytes);
 uint8_t* __restrict__ src=rowBuf.data();
 const bool split=width>2*box+1;
 const int rightStart=width-box-1;
 const int lastOff=(width-1)*4;
 for(int y=0;y<height;++y){
  uint8_t* __restrict__ dst=base+qsizetype(y)*strideBytes;
  std::memcpy(src,dst,rowBytes);
  uint32_t c0=uint32_t(src[0])*uint32_t(box+1);
  uint32_t c1=uint32_t(src[1])*uint32_t(box+1);
  uint32_t c2=uint32_t(src[2])*uint32_t(box+1);
  uint32_t c3=uint32_t(src[3])*uint32_t(box+1);
  for(int i=1;i<=box;++i){
   const int off=std::min(i,width-1)*4;
   c0+=src[off];c1+=src[off+1];c2+=src[off+2];c3+=src[off+3];
  }
  if(split){
   for(int x=0;x<box;++x){
    const int d=x*4,inOff=(x+box+1)*4;
    dst[d]=uint8_t((c0*recip)>>24);dst[d+1]=uint8_t((c1*recip)>>24);dst[d+2]=uint8_t((c2*recip)>>24);dst[d+3]=uint8_t((c3*recip)>>24);
    c0+=uint32_t(src[inOff])-uint32_t(src[0]);c1+=uint32_t(src[inOff+1])-uint32_t(src[1]);
    c2+=uint32_t(src[inOff+2])-uint32_t(src[2]);c3+=uint32_t(src[inOff+3])-uint32_t(src[3]);
   }
   for(int x=box;x<rightStart;++x){
    const int d=x*4,outOff=(x-box)*4,inOff=(x+box+1)*4;
    dst[d]=uint8_t((c0*recip)>>24);dst[d+1]=uint8_t((c1*recip)>>24);dst[d+2]=uint8_t((c2*recip)>>24);dst[d+3]=uint8_t((c3*recip)>>24);
    c0+=uint32_t(src[inOff])-uint32_t(src[outOff]);c1+=uint32_t(src[inOff+1])-uint32_t(src[outOff+1]);
    c2+=uint32_t(src[inOff+2])-uint32_t(src[outOff+2]);c3+=uint32_t(src[inOff+3])-uint32_t(src[outOff+3]);
   }
   for(int x=rightStart;x<width;++x){
    const int d=x*4,outOff=(x-box)*4;
    dst[d]=uint8_t((c0*recip)>>24);dst[d+1]=uint8_t((c1*recip)>>24);dst[d+2]=uint8_t((c2*recip)>>24);dst[d+3]=uint8_t((c3*recip)>>24);
    c0+=uint32_t(src[lastOff])-uint32_t(src[outOff]);c1+=uint32_t(src[lastOff+1])-uint32_t(src[outOff+1]);
    c2+=uint32_t(src[lastOff+2])-uint32_t(src[outOff+2]);c3+=uint32_t(src[lastOff+3])-uint32_t(src[outOff+3]);
   }
  }else{
   for(int x=0;x<width;++x){
    const int d=x*4,outOff=std::clamp(x-box,0,width-1)*4,inOff=std::clamp(x+box+1,0,width-1)*4;
    dst[d]=uint8_t((c0*recip)>>24);dst[d+1]=uint8_t((c1*recip)>>24);dst[d+2]=uint8_t((c2*recip)>>24);dst[d+3]=uint8_t((c3*recip)>>24);
    c0+=uint32_t(src[inOff])-uint32_t(src[outOff]);c1+=uint32_t(src[inOff+1])-uint32_t(src[outOff+1]);
    c2+=uint32_t(src[inOff+2])-uint32_t(src[outOff+2]);c3+=uint32_t(src[inOff+3])-uint32_t(src[outOff+3]);
   }
  }
 }
}

// Cache-friendly row-major vertical box pass: slides a contiguous 1-row
// accumulator across columns with a bounded (box+1)-row ring buffer of original
// rows so we never stride down columns or allocate a full-image copy.
void boxVerticalPassFast(uint8_t* base,qsizetype strideBytes,int width,int height,int box,std::vector<uint32_t>& acc,std::vector<uint8_t>& ring){
 if(height<2||box<1)return;
 const uint32_t window=uint32_t(2*box+1);
 const uint32_t recip=boxReciprocal24(window);
 const int n=width*4;
 const size_t rowBytes=size_t(n);
 const int ringRows=std::min(box+1,height);
 acc.resize(rowBytes);
 ring.resize(size_t(ringRows)*rowBytes);
 uint32_t* __restrict__ sums=acc.data();
 const uint8_t* __restrict__ row0=base;
 const uint32_t mult=uint32_t(box+1);
 for(int i=0;i<n;++i)sums[i]=uint32_t(row0[i])*mult;
 for(int dy=1;dy<=box;++dy){
  const uint8_t* __restrict__ r=base+qsizetype(std::min(dy,height-1))*strideBytes;
  for(int i=0;i<n;++i)sums[i]+=uint32_t(r[i]);
 }
 for(int y=0;y<height;++y){
  uint8_t* __restrict__ dst=base+qsizetype(y)*strideBytes;
  if(y+1<height){
   uint8_t* slot=ring.data()+size_t(y%ringRows)*rowBytes;
   std::memcpy(slot,dst,rowBytes);
   const int outY=std::max(0,y-box);
   const int inY=std::min(height-1,y+box+1);
   const uint8_t* __restrict__ outRow=ring.data()+size_t(outY%ringRows)*rowBytes;
   const uint8_t* __restrict__ inRow=base+qsizetype(inY)*strideBytes;
   for(int i=0;i<n;++i){
    const uint32_t s=sums[i];
    dst[i]=uint8_t((s*recip)>>24);
    sums[i]=s+uint32_t(inRow[i])-uint32_t(outRow[i]);
   }
  }else{
   for(int i=0;i<n;++i)dst[i]=uint8_t((sums[i]*recip)>>24);
  }
 }
}

// Fallback for extreme synthetic radii (box > 127, window > 256) where 24-bit
// reciprocal does not apply; still row-major and exact.
void boxPassWide(uint8_t* base,qsizetype strideBytes,int width,int height,int box){
 const qint64 window=2*qint64(box)+1;
 if(width>=2){
  std::vector<uint8_t> rowBuf(size_t(width)*4);
  for(int y=0;y<height;++y){
   uint8_t* dst=base+qsizetype(y)*strideBytes;
   std::memcpy(rowBuf.data(),dst,rowBuf.size());
   qint64 c[4]={0,0,0,0};
   for(int k=0;k<4;++k)c[k]=qint64(rowBuf[size_t(k)])*(qint64(box)+1);
   for(int i=1;i<=box;++i){const size_t off=size_t(std::min(i,width-1))*4;for(int k=0;k<4;++k)c[k]+=rowBuf[off+size_t(k)];}
   for(int x=0;x<width;++x){
    for(int k=0;k<4;++k)dst[x*4+k]=uint8_t(c[k]/window);
    const size_t outOff=size_t(std::clamp(x-box,0,width-1))*4;
    const size_t inOff=size_t(std::clamp(x+box+1,0,width-1))*4;
    for(int k=0;k<4;++k)c[k]+=qint64(rowBuf[inOff+size_t(k)])-qint64(rowBuf[outOff+size_t(k)]);
   }
  }
 }
 if(height>=2){
  const int n=width*4;
  const size_t rowBytes=size_t(n);
  const int ringRows=std::min(box+1,height);
  std::vector<qint64> acc(rowBytes);
  std::vector<uint8_t> ring(size_t(ringRows)*rowBytes);
  for(int i=0;i<n;++i)acc[size_t(i)]=qint64(base[i])*(qint64(box)+1);
  for(int dy=1;dy<=box;++dy){
   const uint8_t* r=base+qsizetype(std::min(dy,height-1))*strideBytes;
   for(int i=0;i<n;++i)acc[size_t(i)]+=r[i];
  }
  for(int y=0;y<height;++y){
   uint8_t* dst=base+qsizetype(y)*strideBytes;
   if(y+1<height){
    std::memcpy(ring.data()+size_t(y%ringRows)*rowBytes,dst,rowBytes);
    const uint8_t* outRow=ring.data()+size_t(std::max(0,y-box)%ringRows)*rowBytes;
    const uint8_t* inRow=base+qsizetype(std::min(height-1,y+box+1))*strideBytes;
    for(int i=0;i<n;++i){
     const qint64 s=acc[size_t(i)];
     dst[i]=uint8_t(s/window);
     acc[size_t(i)]=s+qint64(inRow[i])-qint64(outRow[i]);
    }
   }else{
    for(int i=0;i<n;++i)dst[i]=uint8_t(acc[size_t(i)]/window);
   }
  }
 }
}
QColor contrast(const QColor& color){return color.lightnessF()>0.6?QColor(20,20,20):QColor(255,255,255);}
// A step's label and rim: white while it keeps the 3:1 large-text contrast on
// the disc (red, blue, black), else near-black (yellow, orange, green, white).
double whiteContrast(const QColor& color){
 auto channel=[](double c){return c<=0.04045?c/12.92:std::pow((c+0.055)/1.055,2.4);};
 const double luminance=0.2126*channel(color.redF())+0.7152*channel(color.greenF())+0.0722*channel(color.blueF());
 return 1.05/(luminance+0.05);
}
QColor stepInk(const QColor& color){
 return whiteContrast(color)>=3.0?QColor(255,255,255):QColor(20,20,20);
}
struct PictureFontCache {
 std::mutex mutex;
 QHash<QString,bool> entries;
};
PictureFontCache& pictureFontCache(){static PictureFontCache cache;return cache;}
bool isPictureFont(const QRawFont& font){
 if(!font.isValid())return false;
 const auto family=font.familyName();
 QString key;
 if(!family.isEmpty()){
  key=family+QChar(0)+font.styleName()+QChar(0)+QString::number(font.weight())+QChar(0)+QString::number(int(font.style()));
  auto& cache=pictureFontCache();
  std::lock_guard guard(cache.mutex);
  const auto it=cache.entries.constFind(key);
  if(it!=cache.entries.cend())return it.value();
 }
 // Check tiny index/palette tables before outline tables so multi-MB CBDT/glyf
 // blobs are never copied, and pathForGlyph() is never called on a bitmap color
 // font (which corrupts Qt's cached FreeType advances). Fonts with CPAL/sbix/SVG
 // (such as COLR emoji or color display fonts) also draw as pictures so their
 // color layers are kept; the result is cached per face so CFF fonts like Noto
 // Sans CJK read their table at most once.
 const bool picture=!font.fontTable("CBLC").isEmpty()||!font.fontTable("CPAL").isEmpty()||
                    !font.fontTable("sbix").isEmpty()||!font.fontTable("SVG ").isEmpty()||
                    (font.fontTable("loca").isEmpty()&&font.fontTable("CFF ").isEmpty()&&font.fontTable("CFF2").isEmpty());
 if(!key.isEmpty()){
  auto& cache=pictureFontCache();
  std::lock_guard guard(cache.mutex);
  if(cache.entries.size()>=256)cache.entries.clear();
  cache.entries.insert(key,picture);
 }
 return picture;
}
struct TextGraphicCache {
 std::mutex mutex;
 QHash<QString,TextGraphic> entries;
 QList<QString> order;
};
TextGraphicCache& textGraphicCache(){static TextGraphicCache cache;return cache;}
TextGraphic buildTextGraphicAtZero(const QString& text,const QString& fontFamily,int fontPixels,const QColor& color){
 const auto font=textFont(fontFamily,fontPixels);
 QTextLayout layout(text,font);
 layout.setCacheEnabled(true);
 layout.beginLayout();
 const auto line=layout.createLine();
 layout.endLayout();
 if(!line.isValid())return {};
 const QPointF baseline(0.0,QFontMetrics(font).ascent());
 const QPointF origin(baseline.x(),baseline.y()-line.ascent());
 TextGraphic result;
 QList<QGlyphRun> pictures;
 for(const auto& run:layout.glyphRuns()){
  const auto rawFont=run.rawFont();
  if(isPictureFont(rawFont)){pictures.append(run);continue;}
  const auto glyphs=run.glyphIndexes();const auto positions=run.positions();
  const auto count=std::min(glyphs.size(),positions.size());
  for(qsizetype i=0;i<count;++i){
   const auto glyph=rawFont.pathForGlyph(glyphs[i]);
   if(!glyph.isEmpty())result.outline.addPath(glyph.translated(origin+positions[i]));
  }
 }
 if(!pictures.isEmpty()){
  double minX=std::numeric_limits<double>::infinity(),maxX=-minX,minY=minX,maxY=-minX;
  bool any=false;
  for(const auto& run:pictures){
   for(const auto& pos:run.positions()){
    minX=std::min(minX,pos.x());maxX=std::max(maxX,pos.x());
    minY=std::min(minY,pos.y());maxY=std::max(maxY,pos.y());
    any=true;
   }
  }
  if(any){
   const int padX=std::max(8,int(std::ceil(fontPixels*1.8)));
   const int padTop=std::max(8,int(std::ceil(std::max<double>(fontPixels*1.4,line.ascent()))));
   const int padBottom=std::max(8,int(std::ceil(std::max<double>(fontPixels*0.8,line.descent()))));
   const int left=int(std::floor(origin.x()+minX))-padX;
   const int top=int(std::floor(origin.y()+minY))-padTop;
   const int right=std::min(int(std::ceil(origin.x()+maxX))+padX,left+32766);
   const int bottom=std::min(int(std::ceil(origin.y()+maxY))+padBottom,top+32766);
   const QRect box(QPoint(left,top),QPoint(right,bottom));
   if(box.width()>0&&box.height()>0&&qint64(box.width())*box.height()<=32*1024*1024){
    QImage canvas(box.size(),QImage::Format_ARGB32_Premultiplied);
    if(!canvas.isNull()){
     canvas.fill(Qt::transparent);
     {
      QPainter painter(&canvas);
      painter.setRenderHint(QPainter::Antialiasing,true);
      painter.setRenderHint(QPainter::SmoothPixmapTransform,true);
      painter.setPen(color);
      const QPointF drawAt=origin-QPointF(box.topLeft());
      for(const auto& run:pictures)painter.drawGlyphRun(drawAt,run);
     }
     int cLeft=canvas.width(),cTop=canvas.height(),cRight=-1,cBottom=-1;
     for(int y=0;y<canvas.height();++y){
      const auto* row=reinterpret_cast<const QRgb*>(canvas.constScanLine(y));
      for(int x=0;x<canvas.width();++x){
       if(qAlpha(row[x])==0)continue;
       cLeft=std::min(cLeft,x);cRight=std::max(cRight,x);
       cTop=std::min(cTop,y);cBottom=std::max(cBottom,y);
      }
     }
     if(cRight>=cLeft&&cBottom>=cTop){
      result.picture=canvas.copy(QRect(QPoint(cLeft,cTop),QPoint(cRight,cBottom)));
      result.pictureAt=QPointF(box.left()+cLeft,box.top()+cTop);
     }
    }
   }
  }
  // If a color font (for example COLRv1 on Qt 6.4) produced no bitmap pixels
  // but still carries vector outlines, fall back to its outlines rather than
  // drawing blank. Never call pathForGlyph() on bitmap-only fonts.
  if(result.picture.isNull()){
   for(const auto& run:pictures){
    const auto rawFont=run.rawFont();
    if(!rawFont.fontTable("CBLC").isEmpty()||!rawFont.fontTable("sbix").isEmpty())continue;
    if(rawFont.fontTable("loca").isEmpty()&&rawFont.fontTable("CFF ").isEmpty()&&rawFont.fontTable("CFF2").isEmpty())continue;
    const auto glyphs=run.glyphIndexes();const auto positions=run.positions();
    const auto count=std::min(glyphs.size(),positions.size());
    for(qsizetype i=0;i<count;++i){
     const auto glyph=rawFont.pathForGlyph(glyphs[i]);
     if(!glyph.isEmpty())result.outline.addPath(glyph.translated(origin+positions[i]));
    }
   }
  }
 }
 return result;
}
QPoint labelInset(const Shape& shape){
 return shape.kind==Shape::Kind::Bubble?QPoint(shape.fontPixels/2,shape.fontPixels/4):QPoint{};
}
QColor labelInk(const Shape& shape){
 if(shape.kind!=Shape::Kind::Bubble)return shape.color;
 return whiteContrast(shape.color)>=4.5?Qt::white:Qt::black;
}
}
QSize Shape::labelSize() const {
 const QFontMetrics metrics(textFont(fontFamily,fontPixels));
 const auto pad=labelInset(*this);
 return {metrics.horizontalAdvance(text)+1+2*pad.x(),metrics.height()+2*pad.y()};
}
QPainterPath Shape::bubblePath() const {
 // A bowed balloon. Start the tail just inside the nearest edge so it
 // stays joined as the tip crosses from one side to another.
 const QRectF body(rect);
 const auto c=body.center();
 const double rx=body.width()/2,ry=body.height()/2;
 const double bend=std::min(rx,ry)*0.55;
 auto path=geometry::roundedPath(body,bend);
 const QPointF tip(to);
 if(body.contains(tip))return path;
 const double half=std::min(rx,ry)*0.26;
 const auto delta=tip-c;
 const bool side=std::abs(delta.x())*ry>std::abs(delta.y())*rx;
 const double x=side?std::copysign(rx-bend/2,delta.x()):std::clamp(delta.x(),bend-rx,rx-bend);
 const double y=side?std::clamp(delta.y(),bend-ry,ry-bend):std::copysign(ry-bend/2,delta.y());
 const QPointF root=c+QPointF(x,y),spread=side?QPointF(0,half):QPointF(half,0);
 QPainterPath tail;tail.moveTo(root-spread);tail.lineTo(tip);tail.lineTo(root+spread);tail.closeSubpath();
 return path.united(tail);
}

QPoint Shape::defaultTail(const QRect& crop) const {
 const int reach=fontPixels*2;
 const int y=crop.bottom()-rect.bottom()>=rect.top()-crop.top()?rect.bottom()+reach:rect.top()-reach;
 return {std::clamp(rect.left()+rect.width()/4,crop.left(),crop.right()),std::clamp(y,crop.top(),crop.bottom())};
}
TextGraphic textGraphic(const Shape& shape){
 if(shape.text.isEmpty())return {};
 const QString key=shape.text+QChar(0)+shape.fontFamily+QChar(0)+QString::number(shape.fontPixels)+QChar(0)+QString::number(labelInk(shape).rgba())+QChar(0)+QFont().key();
 TextGraphic cached;
 bool hit=false;
 {
  auto& cache=textGraphicCache();
  std::lock_guard guard(cache.mutex);
  const auto it=cache.entries.constFind(key);
  if(it!=cache.entries.cend()){cached=it.value();hit=true;}
 }
 if(!hit){
  cached=buildTextGraphicAtZero(shape.text,shape.fontFamily,shape.fontPixels,labelInk(shape));
  auto& cache=textGraphicCache();
  std::lock_guard guard(cache.mutex);
  if(!cache.entries.contains(key)){
   if(cache.order.size()>=32){cache.entries.remove(cache.order.takeFirst());}
   cache.order.append(key);
   cache.entries.insert(key,cached);
  }
 }
 const QPointF shift(shape.rect.topLeft()+labelInset(shape));
 if(!cached.outline.isEmpty())cached.outline.translate(shift);
 if(!cached.picture.isNull())cached.pictureAt+=shift;
 return cached;
}

void Shape::fitLens(){
 if(!roundLens()||rect.width()==rect.height())return;
 const int side=std::min(rect.width(),rect.height());
 const auto center=rect.center();
 rect.setSize(QSize(side,side));rect.moveCenter(center);
}

QRect Shape::bounds() const {
 if(kind==Kind::Magnifier)return rect.adjusted(-5,-5,5,7);
 if(kind==Kind::Arrow){const int pad=std::max(12,width*5);return normalizedBox(from,to).adjusted(-pad,-pad,pad,pad);}
 if(kind==Kind::Line){const int pad=width;return normalizedBox(from,to).adjusted(-pad,-pad,pad,pad);}
 if(kind==Kind::Pen){const int pad=width;return box().adjusted(-pad,-pad,pad,pad);}
 if(kind==Kind::Rectangle||kind==Kind::Ellipse){const int pad=width;return rect.adjusted(-pad,-pad,pad,pad);}
 if(kind==Kind::Step){const int pad=std::max(2,rect.width()/12);return rect.adjusted(-pad,-pad,pad,pad);}
 if(kind==Kind::Bubble){
  const int pad=std::max(2,(fontPixels+39)/40);
  return rect.united(QRect(to,QSize(1,1))).adjusted(-pad,-pad,pad,pad);
 }
 if(kind==Kind::Text){const int pad=std::max(2,fontPixels/6);return rect.adjusted(-pad,-pad,pad,pad);}
 return rect;
}
QRect Shape::box() const {
 if(twoPoint())return normalizedBox(from,to);
 if(kind!=Kind::Pen)return rect;
 if(points.isEmpty())return {};
 int left=points.first().x(),right=left,top=points.first().y(),bottom=top;
 for(const auto& p:points){left=std::min(left,p.x());right=std::max(right,p.x());top=std::min(top,p.y());bottom=std::max(bottom,p.y());}
 return QRect(QPoint(left,top),QPoint(right,bottom));
}

QPainterPath stepLabelPath(const Shape& shape){
 const auto label=QString::number(shape.number);const int d=shape.rect.width();
 // Three digits get a smaller face so they stay inside the circle.
 const auto font=textFont({},std::max(4,int(std::lround(d*(label.size()>2?0.40:label.size()>1?0.48:0.56)))));
 QPainterPath path;path.addText(QPointF(0,0),font,label);
 const auto ink=path.boundingRect();
 return path.translated(QRectF(shape.rect).center()-ink.center());
}
QPainterPath strokePath(const QList<QPoint>& points){
 QPainterPath path;if(points.isEmpty())return path;
 path.moveTo(points.first());
 if(points.size()==1){path.lineTo(QPointF(points.first())+QPointF(0.01,0));return path;}
 // Quadratic segments through the midpoints keep corners soft without
 // overshooting the points the user drew.
 for(qsizetype i=1;i+1<points.size();++i)path.quadTo(points[i],(QPointF(points[i])+QPointF(points[i+1]))/2);
 path.lineTo(points.last());return path;
}
namespace {
double segmentDistance(const QPointF& p,const QPointF& a,const QPointF& b){
 const QPointF ab=b-a;const double length=QPointF::dotProduct(ab,ab);
 if(length<=0)return QLineF(p,a).length();
 const double t=std::clamp(QPointF::dotProduct(p-a,ab)/length,0.0,1.0);
 return QLineF(p,a+t*ab).length();
}
void simplify(const std::vector<QPointF>& points,size_t first,size_t last,double tolerance,std::vector<bool>& keep){
 double worst=0;size_t index=first;
 for(size_t i=first+1;i<last;++i){const double d=segmentDistance(points[i],points[first],points[last]);if(d>worst){worst=d;index=i;}}
 if(worst>tolerance){keep[index]=true;simplify(points,first,index,tolerance,keep);simplify(points,index,last,tolerance,keep);}
}
}
QList<QPoint> limitStroke(QList<QPoint> points){
 // Thin the interior evenly rather than cutting the end: a long live drag
 // keeps following the pointer, and both ends stay where they were drawn.
 while(points.size()>maximumPenPoints){QList<QPoint> fewer;fewer.reserve(points.size()/2+2);for(qsizetype i=0;i<points.size();++i)if(i%2==0||i==points.size()-1)fewer.append(points[i]);points=std::move(fewer);}
 return points;
}
QList<QPoint> smoothStroke(const QList<QPoint>& raw){
 if(raw.size()<3)return raw;
 // A five-point moving average (shorter at the ends) evens out hand jitter;
 // the first and last points stay where the stroke began and ended.
 std::vector<QPointF> smooth(size_t(raw.size()));
 for(qsizetype i=0;i<raw.size();++i){
  const qsizetype reach=std::min<qsizetype>({2,i,raw.size()-1-i});QPointF sum;
  for(qsizetype j=i-reach;j<=i+reach;++j)sum+=QPointF(raw[j]);
  smooth[size_t(i)]=sum/double(2*reach+1);
 }
 std::vector<bool> keep(smooth.size(),false);keep.front()=keep.back()=true;
 simplify(smooth,0,smooth.size()-1,0.5,keep);
 QList<QPoint> result;
 for(size_t i=0;i<smooth.size();++i)if(keep[i]){const QPoint p(int(std::lround(smooth[i].x())),int(std::lround(smooth[i].y())));if(result.isEmpty()||result.last()!=p)result.append(p);}
 return limitStroke(std::move(result));
}
QList<QPoint> fitStroke(const QList<QPoint>& points,const QRect& from,const QRect& box){
 QList<QPoint> result;result.reserve(points.size());
 const double sx=from.width()>1?double(box.width()-1)/(from.width()-1):1,sy=from.height()>1?double(box.height()-1)/(from.height()-1):1;
 for(const auto& p:points)result.append(QPoint(box.left()+int(std::lround((p.x()-from.left())*sx)),box.top()+int(std::lround((p.y()-from.top())*sy))));
 return result;
}

EditDocument::EditDocument(const QImage& source){
 QImage image=source;
 if(image.colorSpace().isValid()&&image.colorSpace()!=QColorSpace(QColorSpace::SRgb))image.convertToColorSpace(QColorSpace::SRgb);
 base_=image.convertToFormat(image.hasAlphaChannel()?QImage::Format_ARGB32:QImage::Format_RGB32);
 state_.crop=base_.rect();
}

const Shape* EditDocument::find(quint64 id) const {for(const auto& shape:state_.shapes)if(shape.id==id)return &shape;return nullptr;}

QRect EditDocument::clampRect(const QRect& rect,const QRect& bounds){return rect.normalized().intersected(bounds);}

QFont textFont(const QString& family,int pixels){
 QFont font;if(!family.isEmpty())font.setFamily(family);
 font.setPixelSize(std::max(4,pixels));font.setBold(true);
 return withColorEmoji(font);
}
struct TextBoundsCache {
 std::mutex mutex;
 QHash<QString,QRectF> entries;
 QList<QString> order;
};
TextBoundsCache& textBoundsCache(){static TextBoundsCache cache;return cache;}
QRectF textOutputBounds(const Shape& shape){
 if(shape.text.isEmpty())return {};
 const QString key=shape.text+QChar(0)+shape.fontFamily+QChar(0)+QString::number(shape.fontPixels)+QChar(0)+QFont().key();
 QRectF local;
 bool hit=false;
 {
  auto& cache=textBoundsCache();
  std::lock_guard guard(cache.mutex);
  const auto it=cache.entries.constFind(key);
  if(it!=cache.entries.cend()){local=it.value();hit=true;}
 }
 if(!hit){
  const auto font=textFont(shape.fontFamily,shape.fontPixels);
  QTextLayout layout(shape.text,font);
  layout.setCacheEnabled(true);
  layout.beginLayout();
  const auto line=layout.createLine();
  layout.endLayout();
  if(line.isValid()){
   const QPointF baseline(0.0,QFontMetrics(font).ascent());
   const QPointF origin(baseline.x(),baseline.y()-line.ascent());
   QPainterPath outline;
   for(const auto& run:layout.glyphRuns()){
    const auto rawFont=run.rawFont();
    if(isPictureFont(rawFont)){
     // Compute picture-glyph bounds from glyph metrics without rasterizing a scratch
     // image, since boundedText() probes many font sizes during interactive resize.
     QRectF runBox=run.boundingRect();
     if(!runBox.isEmpty()){
      local=local.united(runBox.translated(origin));
     }else{
      for(const auto& pos:run.positions())
       local=local.united(QRectF(origin.x()+pos.x(),origin.y()+pos.y()-line.ascent(),shape.fontPixels,line.height()));
     }
     continue;
    }
    const auto glyphs=run.glyphIndexes();const auto positions=run.positions();
    const auto count=std::min(glyphs.size(),positions.size());
    for(qsizetype i=0;i<count;++i){
     const auto glyph=rawFont.pathForGlyph(glyphs[i]);
     if(!glyph.isEmpty())outline.addPath(glyph.translated(origin+positions[i]));
    }
   }
   if(!outline.isEmpty()){
    QPainterPathStroker stroke;stroke.setWidth(std::max(2.0,shape.fontPixels/7.0));stroke.setCapStyle(Qt::RoundCap);stroke.setJoinStyle(Qt::RoundJoin);
    local=local.united(outline.boundingRect().united(stroke.createStroke(outline).boundingRect()));
   }
  }
  auto& cache=textBoundsCache();
  std::lock_guard guard(cache.mutex);
  if(!cache.entries.contains(key)){
   if(cache.order.size()>=64){cache.entries.remove(cache.order.takeFirst());}
   cache.order.append(key);
   cache.entries.insert(key,local);
  }
 }
 return local.isEmpty()?local:local.translated(QPointF(shape.rect.topLeft()+labelInset(shape)));
}
qint64 EditDocument::bytesOf(const State& state){
 qint64 total=qint64(sizeof(State))+qint64(state.shapes.size())*qint64(sizeof(Shape))+qint64(state.dismissed.size())*qint64(sizeof(Dismissed));
 for(const auto& shape:state.shapes)total+=qint64(shape.text.size()+shape.fontFamily.size()+shape.suggested.size())*qint64(sizeof(QChar))+qint64(shape.points.size())*qint64(sizeof(QPoint));
 return total;
}

void EditDocument::push(State before){
 if(before==state_)return;
 for(const auto& state:redo_)historyBytes_-=bytesOf(state);
 redo_.clear();
 historyBytes_+=bytesOf(before);undo_.append(std::move(before));
 // Evicting the oldest step only shortens undo; the visible state never changes.
 while(!undo_.isEmpty()&&(undo_.size()>maximumHistory||historyBytes_>maximumHistoryBytes)){historyBytes_-=bytesOf(undo_.first());undo_.removeFirst();truncated_=true;}
}

quint64 EditDocument::insertImage(const QImage& image){
 if(image.isNull()||gesture_)return 0;
 // A layer's pixels never change. Count each id once, newest history first.
 // Adding clears redo. Drop only undo steps that would exceed the budget.
 qint64 pixels=qint64(image.width())*image.height();
 QSet<quint64> seen;
 auto count=[&](const State& state){
  for(const auto& shape:state.shapes)if(shape.image&&!seen.contains(shape.id)){
   seen.insert(shape.id);
   pixels+=qint64(shape.image->width())*shape.image->height();
  }
  return pixels<=maximumLayerPixels;
 };
 if(!count(state_))return 0;
 for(qsizetype i=undo_.size();i>0;--i)if(!count(undo_.at(i-1))){
  while(i>0){--i;historyBytes_-=bytesOf(undo_.first());undo_.removeFirst();}
  truncated_=true;
  break;
 }
 Shape layer;
 layer.kind=Shape::Kind::Image;
 layer.image=std::make_shared<const QImage>(image);
 auto size=image.size();
 if(size.width()>state_.crop.width()||size.height()>state_.crop.height())
  size.scale(state_.crop.size(),Qt::KeepAspectRatio);
 layer.rect=QRect(QPoint(),size.expandedTo(QSize(1,1)));
 layer.rect.moveCenter(state_.crop.center());
 return add(layer);
}

quint64 EditDocument::add(Shape shape){
 shape.id=nextId_++;
 shape.text.truncate(maximumTextCharacters);
 shape.strength=std::clamp(shape.strength,minimumBlur,maximumBlur);
 shape.number=std::clamp(shape.number,1,maximumStepNumber);
 shape.points=limitStroke(std::move(shape.points));
 auto before=state_;state_.shapes.append(shape);++generation_;if(!gesture_)push(std::move(before));
 return shape.id;
}
bool EditDocument::replace(const Shape& changed){
 for(qsizetype i=0;i<state_.shapes.size();++i)if(state_.shapes.at(i).id==changed.id){
  auto next=changed;next.text.truncate(maximumTextCharacters);next.strength=std::clamp(next.strength,minimumBlur,maximumBlur);next.number=std::clamp(next.number,1,maximumStepNumber);next.points=limitStroke(std::move(next.points));
  if(state_.shapes.at(i)==next)return false;
  // Copy first, then write through the list: it detaches from the snapshot.
  // (A reference taken before the copy wrote into both, losing the step.)
  auto before=state_;state_.shapes[i]=next;++generation_;if(!gesture_)push(std::move(before));return true;
 }
 return false;
}
void EditDocument::preview(const Shape& shape){const bool live=gesture_;gesture_=true;replace(shape);gesture_=live;}
bool EditDocument::remove(quint64 id){
 for(qsizetype i=0;i<state_.shapes.size();++i)if(state_.shapes[i].id==id){
  auto before=state_;const auto gone=state_.shapes[i];state_.shapes.removeAt(i);
  if(!gone.suggested.isEmpty()&&gone.suggestedAt.isValid()&&!state_.dismissed.contains(Dismissed{gone.suggestedAt,gone.suggested}))state_.dismissed.append({gone.suggestedAt,gone.suggested});
  ++generation_;if(!gesture_)push(std::move(before));return true;
 }
 return false;
}
bool EditDocument::dismissed(const QRect& suggestedAt,const QString& category) const{
 const auto area=[](const QRect& r){return qint64(r.width())*r.height();};
 for(const auto& gone:state_.dismissed){
  if(gone.category!=category)continue;
  const auto shared=area(gone.at.intersected(suggestedAt));
  const auto together=area(gone.at)+area(suggestedAt)-shared;
  if(shared>0&&together>0&&shared*2>=together)return true;
 }
 return false;
}
int EditDocument::removeSuggested(){
 auto before=state_;const auto removed=state_.shapes.removeIf([](const Shape& shape){return !shape.suggested.isEmpty();});
 if(!removed)return 0;
 ++generation_;if(!gesture_)push(std::move(before));return int(removed);
}
int EditDocument::removeSuggested(const QStringList& categories){
 auto before=state_;const auto removed=state_.shapes.removeIf([&](const Shape& shape){return !shape.suggested.isEmpty()&&categories.contains(shape.suggested);});
 if(!removed)return 0;
 ++generation_;if(!gesture_)push(std::move(before));return int(removed);
}
bool EditDocument::setCrop(const QRect& requested){
 const auto crop=clampRect(requested,base_.rect());
 if(crop.width()<1||crop.height()<1||crop==state_.crop)return false;
 auto before=state_;state_.crop=crop;++generation_;if(!gesture_)push(std::move(before));return true;
}
void EditDocument::beginGesture(){if(!gesture_){gestureStart_=state_;gesture_=true;}}
void EditDocument::commitGesture(){if(!gesture_)return;gesture_=false;push(std::exchange(gestureStart_,{}));}
void EditDocument::cancelGesture(){if(!gesture_)return;gesture_=false;state_=std::exchange(gestureStart_,{});++generation_;}
bool EditDocument::undo(){
 if(gesture_||undo_.isEmpty())return false;
 historyBytes_-=bytesOf(undo_.last());auto previous=undo_.takeLast();
 historyBytes_+=bytesOf(state_);redo_.append(std::exchange(state_,std::move(previous)));++generation_;return true;
}
bool EditDocument::redo(){
 if(gesture_||redo_.isEmpty())return false;
 historyBytes_-=bytesOf(redo_.last());auto next=redo_.takeLast();
 historyBytes_+=bytesOf(state_);undo_.append(std::exchange(state_,std::move(next)));++generation_;return true;
}

void EditDocument::blurInPlace(QImage& image,const QRect& requested,int radius){
 const auto area=clampRect(requested,image.rect());
 if(area.isEmpty()||radius<1||image.depth()!=32)return;
 // Three box passes approximate a Gaussian; each pass reads only this area.
 const int box=std::max(1,radius/2);
 uint8_t* base=image.scanLine(area.top())+qsizetype(area.left())*4;
 const qsizetype strideBytes=image.bytesPerLine();
 const int w=area.width(),h=area.height();
 if(box<=127){
  std::vector<uint8_t> rowBuf,ring;
  std::vector<uint32_t> acc;
  for(int pass=0;pass<3;++pass){
   boxHorizontalPassFast(base,strideBytes,w,h,box,rowBuf);
   boxVerticalPassFast(base,strideBytes,w,h,box,acc,ring);
  }
 }else{
  for(int pass=0;pass<3;++pass)boxPassWide(base,strideBytes,w,h,box);
 }
}

void EditDocument::pixelateInPlace(QImage& image,const QRect& requested,const QPoint& origin,int block){
 const auto area=clampRect(requested,image.rect());
 if(area.isEmpty()||block<1||image.depth()!=32)return;
 // Blocks sit on the shape's own grid, so a crop never shifts them; each
 // averages only the pixels it covers inside the area, as blur reads.
 auto floorDiv=[](int a,int b){return a>=0?a/b:-((-a+b-1)/b);};
 const int firstColumn=floorDiv(area.left()-origin.x(),block),lastColumn=floorDiv(area.right()-origin.x(),block);
 const int columns=lastColumn-firstColumn+1;
 std::vector<qint64> sums(static_cast<size_t>(columns)*4);
 std::vector<QRgb> colors(static_cast<size_t>(columns));
 std::vector<int> colLeft(static_cast<size_t>(columns)),colRight(static_cast<size_t>(columns));
 for(int column=0;column<columns;++column){
  colLeft[size_t(column)]=std::max(origin.x()+(firstColumn+column)*block,area.left());
  colRight[size_t(column)]=std::min(origin.x()+(firstColumn+column+1)*block-1,area.right());
 }
 for(int rowTop=origin.y()+floorDiv(area.top()-origin.y(),block)*block;rowTop<=area.bottom();rowTop+=block){
  const int top=std::max(rowTop,area.top()),bottom=std::min(rowTop+block-1,area.bottom());
  const int rowCount=bottom-top+1;
  std::fill(sums.begin(),sums.end(),0);
  for(int y=top;y<=bottom;++y){
   const auto* line=reinterpret_cast<const QRgb*>(image.constScanLine(y));
   for(int column=0;column<columns;++column){
    const int left=colLeft[size_t(column)],right=colRight[size_t(column)];
    qint64 sa=0,sr=0,sg=0,sb=0;
    for(int x=left;x<=right;++x){
     const auto p=line[x];
     sa+=qAlpha(p);sr+=qRed(p);sg+=qGreen(p);sb+=qBlue(p);
    }
    const auto c=size_t(column)*4;
    sums[c]+=sa;sums[c+1]+=sr;sums[c+2]+=sg;sums[c+3]+=sb;
   }
  }
  for(int column=0;column<columns;++column){
   const qint64 count=qint64(colRight[size_t(column)]-colLeft[size_t(column)]+1)*rowCount;
   const auto c=size_t(column)*4;
   colors[size_t(column)]=count>0?qRgba(int(sums[c+1]/count),int(sums[c+2]/count),int(sums[c+3]/count),int(sums[c]/count)):0;
  }
  for(int y=top;y<=bottom;++y){
   auto* line=reinterpret_cast<QRgb*>(image.scanLine(y));
   for(int column=0;column<columns;++column)std::fill(line+colLeft[size_t(column)],line+colRight[size_t(column)]+1,colors[size_t(column)]);
  }
 }
}

void EditDocument::pixelatePreview(QImage& target,const QRect& window,const Shape& shape) const {
 const auto full=clampRect(shape.rect,state_.crop),area=full.intersected(window);if(area.isEmpty()||target.isNull())return;
 // Block colours come from full-resolution pixels (the redacted base): every
 // whole block the window touches, so the preview shows the export's blocks
 // at any zoom, even where the window cuts a block. Compute only the block
 // rows sampled by `target` directly from `base_` (or `sourcePixels` when an
 // inserted image overlaps) without allocating a full-resolution copy.
 const int b=std::max(1,shape.strength);const auto origin=shape.rect.topLeft();
 auto floorDiv=[](int a,int d){return a>=0?a/d:-((-a+d-1)/d);};
 const int firstCol=floorDiv(area.left()-origin.x(),b),lastCol=floorDiv(area.right()-origin.x(),b);
 const int firstRow=floorDiv(area.top()-origin.y(),b),lastRow=floorDiv(area.bottom()-origin.y(),b);
 const QRect grown=QRect(QPoint(origin.x()+firstCol*b,origin.y()+firstRow*b),QPoint(origin.x()+(lastCol+1)*b-1,origin.y()+(lastRow+1)*b-1)).intersected(full);
 if(grown.isEmpty())return;
 const double sx=double(target.width())/window.width(),sy=double(target.height())/window.height();
 const QRect mapped=QRectF((area.left()-window.left())*sx,(area.top()-window.top())*sy,area.width()*sx,area.height()*sy).toAlignedRect().intersected(target.rect());
 if(mapped.isEmpty())return;

 const int cols=lastCol-firstCol+1;
 const int rows=lastRow-firstRow+1;
 std::vector<int> txToCol(static_cast<size_t>(mapped.width()));
 for(int tx=mapped.left();tx<=mapped.right();++tx){
  const int ix=std::clamp(int(std::floor(window.left()+(tx+0.5)/sx)),area.left(),area.right());
  txToCol[size_t(tx-mapped.left())]=floorDiv(ix-origin.x(),b)-firstCol;
 }
 std::vector<int> tyToRow(static_cast<size_t>(mapped.height()));
 std::vector<uint8_t> rowNeeded(static_cast<size_t>(rows),0);
 for(int ty=mapped.top();ty<=mapped.bottom();++ty){
  const int iy=std::clamp(int(std::floor(window.top()+(ty+0.5)/sy)),area.top(),area.bottom());
  const int br=floorDiv(iy-origin.y(),b)-firstRow;
  tyToRow[size_t(ty-mapped.top())]=br;
  rowNeeded[size_t(br)]=1;
 }

 const bool layered=hasImageIn(grown);
 QImage layeredSrc;
 QList<QRect> redacts;
 if(layered){
  layeredSrc=sourcePixels(grown);
  if(layeredSrc.isNull())return;
 }else{
  for(const auto& other:state_.shapes)if(other.kind==Shape::Kind::Redact){
   const auto overlap=other.rect.intersected(grown);
   if(!overlap.isEmpty())redacts.append(overlap);
  }
 }

 std::vector<int> colLeft(static_cast<size_t>(cols)),colRight(static_cast<size_t>(cols));
 for(int c=0;c<cols;++c){
  colLeft[size_t(c)]=std::max(origin.x()+(firstCol+c)*b,grown.left());
  colRight[size_t(c)]=std::min(origin.x()+(firstCol+c+1)*b-1,grown.right());
 }
 std::vector<qint64> sums(static_cast<size_t>(cols)*4);
 std::vector<QRgb> rowColors(static_cast<size_t>(cols));
 std::vector<QRgb> scratchRow;
 if(!redacts.isEmpty())scratchRow.resize(size_t(grown.width()));

 const int mappedLeft=mapped.left(),mappedWidth=mapped.width();
 int tyCursor=mapped.top();
 for(int br=0;br<rows;++br){
  if(!rowNeeded[size_t(br)])continue;
  const int top=std::max(origin.y()+(firstRow+br)*b,grown.top());
  const int bottom=std::min(origin.y()+(firstRow+br+1)*b-1,grown.bottom());
  const int rowCount=bottom-top+1;
  std::fill(sums.begin(),sums.end(),0);
  for(int y=top;y<=bottom;++y){
   const QRgb* line=nullptr;
   int lineOriginX=0;
   if(layered){
    line=reinterpret_cast<const QRgb*>(layeredSrc.constScanLine(y-grown.top()));
    lineOriginX=grown.left();
   }else{
    bool rowRedacted=false;
    for(const auto& r:std::as_const(redacts))if(y>=r.top()&&y<=r.bottom()){rowRedacted=true;break;}
    if(!rowRedacted){
     line=reinterpret_cast<const QRgb*>(base_.constScanLine(y));
     lineOriginX=0;
    }else{
     const auto* srcLine=reinterpret_cast<const QRgb*>(base_.constScanLine(y))+grown.left();
     std::memcpy(scratchRow.data(),srcLine,size_t(grown.width())*sizeof(QRgb));
     for(const auto& r:std::as_const(redacts))if(y>=r.top()&&y<=r.bottom())
      std::fill(scratchRow.data()+(r.left()-grown.left()),scratchRow.data()+(r.right()-grown.left()+1),qRgba(0,0,0,255));
     line=scratchRow.data();
     lineOriginX=grown.left();
    }
   }
   for(int c=0;c<cols;++c){
    const int left=colLeft[size_t(c)]-lineOriginX,right=colRight[size_t(c)]-lineOriginX;
    qint64 sa=0,sr=0,sg=0,sb=0;
    for(int x=left;x<=right;++x){
     const auto p=line[x];
     sa+=qAlpha(p);sr+=qRed(p);sg+=qGreen(p);sb+=qBlue(p);
    }
    const auto idx=size_t(c)*4;
    sums[idx]+=sa;sums[idx+1]+=sr;sums[idx+2]+=sg;sums[idx+3]+=sb;
   }
  }
  for(int c=0;c<cols;++c){
   const qint64 count=qint64(colRight[size_t(c)]-colLeft[size_t(c)]+1)*rowCount;
   const auto idx=size_t(c)*4;
   rowColors[size_t(c)]=count>0?qRgba(int(sums[idx+1]/count),int(sums[idx+2]/count),int(sums[idx+3]/count),int(sums[idx]/count)):0;
  }
  while(tyCursor<=mapped.bottom()&&tyToRow[size_t(tyCursor-mapped.top())]==br){
   auto* out=reinterpret_cast<QRgb*>(target.scanLine(tyCursor))+mappedLeft;
   for(int dx=0;dx<mappedWidth;++dx)out[dx]=rowColors[size_t(txToCol[size_t(dx)])];
   ++tyCursor;
  }
 }
}

void EditDocument::applyRedactions(QImage& image,const QRect& within) const {
 // Integer source-pixel rectangles, painted with Source composition and no
 // antialiasing, replace every covered value with opaque black.
 QPainter painter(&image);painter.setCompositionMode(QPainter::CompositionMode_Source);painter.setRenderHint(QPainter::Antialiasing,false);
 for(const auto& shape:state_.shapes)if(shape.kind==Shape::Kind::Redact){
  const auto area=clampRect(shape.rect,within);if(area.isEmpty())continue;
  painter.fillRect(area.translated(-within.topLeft()),QColor(0,0,0,255));
 }
}

void EditDocument::paintLens(QPainter& painter,const Shape& shape) const {
 const QRectF target(shape.rect);
 if(target.isEmpty()||!shape.rect.intersects(crop()))return;
 const auto zoom=std::clamp(shape.lens.zoom,Lens::minimumZoom,Lens::maximumZoom);
 QRectF source(QPointF(),target.size()/zoom);
 source.moveCenter(target.center());
 QRect window=source.toAlignedRect().intersected(crop());
 if(window.isEmpty())return;
 // Trace the filters backwards. A block can reach another block width
 // minus one pixel, and each of the three blur passes reads half a radius.
 // Earlier filters must also cover the neighbours read by later ones.
 for(auto it=state_.shapes.crbegin();it!=state_.shapes.crend();++it){
  if(it->kind!=Shape::Kind::Blur||!it->rect.intersects(window))continue;
  const int reach=it->pixelate?it->strength-1:3*std::max(1,it->strength/2);
  window|=window.adjusted(-reach,-reach,reach,reach).intersected(it->rect).intersected(crop());
 }
 // Sanitize a fresh source at its native resolution on every paint. Neither
 // a later redaction nor an undo can leave an older magnified tile behind.
 auto sample=sourcePixels(window);
 if(sample.isNull())return;
 for(const auto& mark:state_.shapes)if(mark.kind==Shape::Kind::Blur&&mark.rect.intersects(window)){
  const auto area=mark.rect.translated(-window.topLeft());
  if(mark.pixelate)pixelateInPlace(sample,area,area.topLeft(),mark.strength);
  else blurInPlace(sample,area,mark.strength);
 }
 QRegion visible(crop());
 for(const auto& cover:redactionRects())visible-=cover;
 QPainterPath rim;
 if(shape.lens.round)rim.addEllipse(target);else rim.addRect(target);
 painter.save();
 painter.setClipRegion(visible,Qt::IntersectClip);
 painter.setRenderHint(QPainter::Antialiasing,true);
 painter.setBrush(Qt::NoBrush);
 painter.setPen(QPen(QColor(0,0,0,55),8,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
 painter.drawPath(rim.translated(0,2));
 painter.save();
 painter.setClipPath(rim,Qt::IntersectClip);
 painter.setRenderHint(QPainter::SmoothPixmapTransform,true);
 painter.drawImage(target,sample,source.translated(-window.topLeft()));
 painter.restore();
 painter.setPen(QPen(QColor(30,32,36),5,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));painter.drawPath(rim);
 painter.setPen(QPen(Qt::white,3,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));painter.drawPath(rim);
 painter.restore();
}

void EditDocument::paintMark(QPainter& painter,const Shape& shape,const TextGraphic* frozenText) const {
 if(shape.kind==Shape::Kind::Magnifier)return paintLens(painter,shape);
 if(shape.kind!=Shape::Kind::Image){paintAnnotation(painter,shape,frozenText);return;}
 // Redact covers inserted pixels as well as the capture, in either order.
 if(!shape.image||shape.rect.isEmpty())return;
 QRegion visible(shape.rect.intersected(imageRect())),hidden;
 QImage pixels=*shape.image;
 // Clipping destination writes alone lets bilinear sampling pick up hidden
 // neighbours. Cover every source pixel touched, rounding out on both axes.
 const auto range=[](int start,int length,int source,int target){
  return std::pair{int(qint64(start)*source/target),int((qint64(start+length)*source+target-1)/target)};
 };
 for(const auto& cover:redactionRects()){
  const QRect overlap=cover.intersected(shape.rect);
  if(overlap.isEmpty())continue;
  visible-=overlap;
  if(visible.isEmpty())return;
  const auto local=overlap.translated(-shape.rect.topLeft());
  const auto [x,endX]=range(local.x(),local.width(),pixels.width(),shape.rect.width());
  const auto [y,endY]=range(local.y(),local.height(),pixels.height(),shape.rect.height());
  hidden+=QRect(x,y,endX-x,endY-y);
 }
 if(!hidden.isEmpty()){
  // The canvas, snapping and the filter tiles often need the same masked
  // picture. Reuse it only for identical source pixels and exact coverage.
  if(maskedSource_.lock()==shape.image&&maskedArea_==hidden)pixels=maskedPixels_;
  else{
   QPainter mask(&pixels);
   if(!mask.isActive())return;
   for(const auto& rect:hidden)mask.fillRect(rect,Qt::black);
   mask.end();
   maskedSource_=shape.image;maskedArea_=hidden;maskedPixels_=pixels;
  }
 }
 painter.save();
 painter.setClipRegion(visible,Qt::IntersectClip);
 painter.setRenderHint(QPainter::SmoothPixmapTransform);
 painter.drawImage(shape.rect,pixels);
 painter.restore();
}

void EditDocument::paintAnnotation(QPainter& painter,const Shape& shape,const TextGraphic* frozenText){
 painter.save();painter.setRenderHint(QPainter::Antialiasing,true);painter.setRenderHint(QPainter::TextAntialiasing,true);
 switch(shape.kind){
 case Shape::Kind::Rectangle:{
  QPen pen(shape.color,shape.width);pen.setJoinStyle(Qt::MiterJoin);painter.setPen(pen);painter.setBrush(Qt::NoBrush);
  painter.drawRect(QRectF(shape.rect).adjusted(shape.width/2.0,shape.width/2.0,-shape.width/2.0,-shape.width/2.0));break;
 }
 case Shape::Kind::Highlight:
  // A pixel filter, applied by render() and the canvas tile, not a paint.
  break;
 case Shape::Kind::Arrow:{
  const QLineF line(shape.from,shape.to);if(line.length()<1)break;
  const double head=std::max(12.0,shape.width*4.0),angle=std::atan2(-line.dy(),line.dx());
  const QPointF tip=shape.to;
  const QPointF left=tip-QPointF(std::sin(angle+M_PI/3)*head,std::cos(angle+M_PI/3)*head);
  const QPointF right=tip-QPointF(std::sin(angle+M_PI-M_PI/3)*head,std::cos(angle+M_PI-M_PI/3)*head);
  const QPointF base=(left+right)/2;
  QPen pen(shape.color,shape.width,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin);painter.setPen(pen);
  if(line.length()>head)painter.drawLine(QLineF(shape.from,base));
  painter.setPen(Qt::NoPen);painter.setBrush(shape.color);painter.drawPolygon(QPolygonF{tip,left,right});break;
 }
 case Shape::Kind::Ellipse:{
  QPen pen(shape.color,shape.width);painter.setPen(pen);painter.setBrush(Qt::NoBrush);
  painter.drawEllipse(QRectF(shape.rect).adjusted(shape.width/2.0,shape.width/2.0,-shape.width/2.0,-shape.width/2.0));break;
 }
 case Shape::Kind::Line:{
  if(shape.from==shape.to)break;
  painter.setPen(QPen(shape.color,shape.width,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));painter.drawLine(QLineF(shape.from,shape.to));break;
 }
 case Shape::Kind::Pen:{
  if(shape.points.isEmpty())break;
  painter.setPen(QPen(shape.color,shape.width,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));painter.setBrush(Qt::NoBrush);painter.drawPath(strokePath(shape.points));break;
 }
 case Shape::Kind::Step:{
  // A filled disc in the colour with a contrasting rim and label, so it
  // reads on light and dark content alike.
  const QRectF disc(shape.rect);if(disc.width()<1)break;
  const double rim=std::max(1.5,disc.width()/16.0);
  const auto ink=stepInk(shape.color);
  painter.setPen(QPen(ink,rim));painter.setBrush(shape.color);painter.drawEllipse(disc.adjusted(rim/2,rim/2,-rim/2,-rim/2));
  const auto path=frozenText?frozenText->outline:stepLabelPath(shape);
  painter.setPen(Qt::NoPen);painter.setBrush(ink);painter.drawPath(path);break;
 }
 case Shape::Kind::Bubble:
 case Shape::Kind::Text:{
  if(shape.text.isEmpty())break;
  if(shape.kind==Shape::Kind::Bubble){
   painter.setBrush(shape.color);
   painter.setPen(QPen(labelInk(shape),std::max(1.0,shape.fontPixels/20.0),Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
   painter.drawPath(shape.bubblePath());
  }
  const auto owned=frozenText?TextGraphic{}:textGraphic(shape);
  const auto& graphic=frozenText?*frozenText:owned;
  if(!graphic.outline.isEmpty()){
   if(shape.kind==Shape::Kind::Text){
    painter.setPen(QPen(contrast(shape.color),std::max(2.0,shape.fontPixels/7.0),Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
    painter.setBrush(Qt::NoBrush);painter.drawPath(graphic.outline);
   }
   painter.setPen(Qt::NoPen);painter.setBrush(labelInk(shape));painter.drawPath(graphic.outline);
  }
  if(!graphic.picture.isNull()){
   painter.setRenderHint(QPainter::SmoothPixmapTransform,true);
   painter.drawImage(graphic.pictureAt,graphic.picture);
  }
  break;
 }
 case Shape::Kind::Magnifier:case Shape::Kind::Image:case Shape::Kind::Redact:case Shape::Kind::Blur:break;
 }
 painter.restore();
}

EditDocument EditDocument::snapshotForExport() const {
 // #1893: the backdrop picture is read here, on the GUI thread; the snapshot shares it.
 stylePicture();
 // Qt's FreeType outlines can change after a canvas repaint, even with the
 // same font and draft. Reuse one set for every copy and Upload of that draft.
 const QFont defaultFont;
 if(textGraphicsGeneration_!=generation_||textGraphicsFont_!=defaultFont){
  textGraphics_.clear();textGraphicsGeneration_=generation_;textGraphicsFont_=defaultFont;
  for(const auto& shape:state_.shapes){if(shape.hasText())textGraphics_.insert(shape.id,textGraphic(shape));else if(shape.kind==Shape::Kind::Step)textGraphics_.insert(shape.id,{stepLabelPath(shape),{},{}});}
 }
 // A worker keeps the GUI's resolved outlines and emoji pictures regardless of its default font.
 auto snapshot=*this;snapshot.textGraphicsFrozen_=true;return snapshot;
}

bool EditDocument::hasImageIn(const QRect& area) const {
 return std::any_of(state_.shapes.cbegin(),state_.shapes.cend(),[&](const Shape& s){
  return s.kind==Shape::Kind::Image&&area.intersects(s.rect);
 });
}

QImage EditDocument::analysisSource() const {
 return hasImageIn(imageRect())?sourcePixels(imageRect()):base_;
}

QRect EditDocument::snapHighlight(const QRect& requested) const {
 const auto box=requested.intersected(imageRect());if(box.isEmpty())return requested;
 const auto area=highlight::snapWindow(box,imageRect());
 if(qint64(area.width())*area.height()>highlight::maximumSnapPixels)return requested;
 auto masks=redactionRects();
 if(!hasImageIn(area))return highlight::snapToText(base_,requested,masks);
 // A drag asks on every pointer move. Compose only the strip searched for ink.
 for(auto& mask:masks)mask.translate(-area.topLeft());
 return highlight::snapToText(sourcePixels(area),requested.translated(-area.topLeft()),masks).translated(area.topLeft());
}

QImage EditDocument::sourcePixels(const QRect& area) const {
 if(area.isEmpty()||!imageRect().contains(area))return {};
 // Copy only the requested region. A fresh raster drops reader metadata.
 QImage out(area.size(),base_.format());if(out.isNull())return {};
 const auto rowBytes=size_t(area.width())*sizeof(QRgb);
 for(int y=0;y<area.height();++y)std::memcpy(out.scanLine(y),base_.constScanLine(area.top()+y)+qsizetype(area.left())*qsizetype(sizeof(QRgb)),rowBytes);
 applyRedactions(out,area);
 if(hasImageIn(area)){
  // paintMark masks each picture before scaling and clips covered destinations.
  QPainter painter(&out);painter.translate(-area.topLeft());
  for(const auto& layer:state_.shapes)if(layer.kind==Shape::Kind::Image&&area.intersects(layer.rect))paintMark(painter,layer);
 }
 return out;
}

QImage EditDocument::render() const {
 const auto crop=state_.crop;
 auto out=sourcePixels(crop);if(out.isNull())return {};
 // Highlights decide their colours on the redacted base, before blur, the
 // same pixels the canvas preview reads; they tint the blurred result.
 QList<std::pair<QRect,highlight::Plan>> highlights;
 for(const auto& shape:state_.shapes)if(shape.kind==Shape::Kind::Highlight){const auto area=clampRect(shape.rect,crop).translated(-crop.topLeft());if(!area.isEmpty())highlights.append({area,highlight::plan(out,area,{},shape.color)});}
 for(const auto& shape:state_.shapes)if(shape.kind==Shape::Kind::Blur){
  if(shape.pixelate)pixelateInPlace(out,shape.rect.translated(-crop.topLeft()),shape.rect.topLeft()-crop.topLeft(),shape.strength);
  else blurInPlace(out,shape.rect.translated(-crop.topLeft()),shape.strength);
 }
 if(highlights.size()==1)highlight::apply(out,highlights.first().first,highlights.first().second);
 else if(!highlights.isEmpty()){
  // Each highlight tints the pre-highlight pixels, and the later one wins
  // where they overlap, as the canvas paints its tiles.
  const QImage before=out.copy();
  for(const auto& [area,plan]:highlights){QImage tile=before.copy(area);highlight::apply(tile,tile.rect(),plan);QPainter painter(&out);painter.setCompositionMode(QPainter::CompositionMode_Source);painter.drawImage(area.topLeft(),tile);}
 }
 {
  QPainter painter(&out);painter.translate(-crop.topLeft());
  for(const auto& shape:state_.shapes)if(shape.kind!=Shape::Kind::Image&&shape.kind!=Shape::Kind::Redact&&shape.kind!=Shape::Kind::Blur){const auto graphic=textGraphics_.constFind(shape.id);paintMark(painter,shape,textGraphicsGeneration_==generation_&&(textGraphicsFrozen_||textGraphicsFont_==QFont())&&graphic!=textGraphics_.cend()?&graphic.value():nullptr);}
 }
 if(out.hasAlphaChannel())for(int y=0;y<out.height();++y){auto* line=reinterpret_cast<QRgb*>(out.scanLine(y));for(int x=0;x<out.width();++x)if(qAlpha(line[x])==0)line[x]=0;}
 // #1893: the capture style goes around the finished result, last; the renderer clears hidden colours again.
 if(const auto geometry=styleGeometry();geometry.valid()){
  // A picture not read on the GUI thread (a worker's snapshot always carries it) is read here.
  return style::render(out,state_.style,geometry,stylePicture());
 }
 return out;
}

QImage EditDocument::renderPreview(int maxEdge) const {
 const QSize fullExport=exportSize();
 if(maxEdge<=0||(fullExport.width()<=maxEdge&&fullExport.height()<=maxEdge))return render();
 const auto crop=state_.crop;
 const auto geometry=styleGeometry();
 const QSize target=fullExport.scaled(maxEdge,maxEdge,Qt::KeepAspectRatio);
 if(target.isEmpty())return {};

 const auto renderCropped=[&](const QSize& innerTarget)->QImage{
  auto out=previewSource(crop,innerTarget);
  if(out.isNull())return {};
  const double sx=double(innerTarget.width())/crop.width();
  const double sy=double(innerTarget.height())/crop.height();
  const double scale=std::min(sx,sy);
  auto mapped=[&](const QRect& rect){
   return QRectF((rect.left()-crop.left())*sx,(rect.top()-crop.top())*sy,rect.width()*sx,rect.height()*sy).toAlignedRect().intersected(out.rect());
  };
  // Ensure redactions cover every touched preview pixel before blur/highlight.
  {
   QPainter painter(&out);painter.setCompositionMode(QPainter::CompositionMode_Source);
   for(const auto& shape:state_.shapes)if(shape.kind==Shape::Kind::Redact){
    const auto overlap=clampRect(shape.rect,crop);if(!overlap.isEmpty())painter.fillRect(mapped(overlap),Qt::black);
   }
  }
  QList<std::pair<QRect,highlight::Plan>> highlights;
  for(const auto& shape:state_.shapes)if(shape.kind==Shape::Kind::Highlight){
   const auto area=clampRect(shape.rect,crop);if(area.isEmpty())continue;
   if(hasImageIn(area)){
    const auto pixels=sourcePixels(area);
    if(!pixels.isNull())highlights.append({mapped(area),highlight::plan(pixels,pixels.rect(),{},shape.color)});
   }else{
    highlights.append({mapped(area),highlight::plan(base_,area,redactionRects(),shape.color)});
   }
  }
  for(const auto& shape:state_.shapes)if(shape.kind==Shape::Kind::Blur){
   const auto overlap=clampRect(shape.rect,crop);if(overlap.isEmpty())continue;
   if(shape.pixelate)pixelatePreview(out,crop,shape);
   else blurInPlace(out,mapped(overlap),std::max(1,int(std::lround(shape.strength*scale))));
  }
  if(highlights.size()==1){
   if(!highlights.first().first.isEmpty())highlight::apply(out,highlights.first().first,highlights.first().second);
  }else if(!highlights.isEmpty()){
   const QImage before=out.copy();
   for(const auto& [area,plan]:highlights){
    if(area.isEmpty())continue;
    QImage tile=before.copy(area);highlight::apply(tile,tile.rect(),plan);
    QPainter painter(&out);painter.setCompositionMode(QPainter::CompositionMode_Source);painter.drawImage(area.topLeft(),tile);
   }
  }
  {
   QPainter painter(&out);painter.scale(sx,sy);painter.translate(-crop.topLeft());
   for(const auto& shape:state_.shapes)if(shape.kind!=Shape::Kind::Image&&shape.kind!=Shape::Kind::Redact&&shape.kind!=Shape::Kind::Blur&&shape.kind!=Shape::Kind::Highlight){
    const auto graphic=textGraphics_.constFind(shape.id);
    paintMark(painter,shape,textGraphicsGeneration_==generation_&&(textGraphicsFrozen_||textGraphicsFont_==QFont())&&graphic!=textGraphics_.cend()?&graphic.value():nullptr);
   }
  }
  if(out.hasAlphaChannel())for(int y=0;y<out.height();++y){auto* line=reinterpret_cast<QRgb*>(out.scanLine(y));for(int x=0;x<out.width();++x)if(qAlpha(line[x])==0)line[x]=0;}
  return out;
 };

 if(!geometry.valid())return renderCropped(target);
 const double sx=double(target.width())/geometry.canvas.width();
 const double sy=double(target.height())/geometry.canvas.height();
 const QSize innerSize(std::max(1,int(std::lround(crop.width()*sx))),std::max(1,int(std::lround(crop.height()*sy))));
 auto inner=renderCropped(innerSize);if(inner.isNull())return {};
 const bool opaque=state_.style.backdrop!="none";
 QImage out(target,opaque?QImage::Format_RGB32:QImage::Format_ARGB32_Premultiplied);
 if(out.isNull())return {};
 out.fill(opaque?Qt::black:Qt::transparent);
 bool transparentCapture=false;
 if(inner.hasAlphaChannel()){
  for(int y=0;y<inner.height()&&!transparentCapture;++y){
   const auto* row=reinterpret_cast<const QRgb*>(inner.constScanLine(y));
   for(int x=0;x<inner.width();++x)if(qAlpha(row[x])<255){transparentCapture=true;break;}
  }
 }
 {
  QPainter painter(&out);
  painter.scale(sx,sy);
  style::paintBackdrop(painter,state_.style,geometry,crop.size(),stylePicture(),transparentCapture&&opaque);
  if(transparentCapture&&!opaque&&geometry.sigma>0){
   painter.save();painter.setRenderHint(QPainter::Antialiasing,true);
   painter.setCompositionMode(QPainter::CompositionMode_DestinationOut);
   painter.setPen(Qt::NoPen);painter.setBrush(Qt::black);
   painter.drawPath(style::captureOutline(geometry,crop.size()));
   painter.restore();
  }
  painter.save();
  if(geometry.radius>0){painter.setRenderHint(QPainter::Antialiasing,true);painter.setClipPath(style::captureOutline(geometry,crop.size()),Qt::IntersectClip);}
  painter.setRenderHint(QPainter::SmoothPixmapTransform,true);
  painter.drawImage(QRectF(QPointF(geometry.padding,geometry.padding),QSizeF(crop.size())),inner);
  painter.restore();
 }
 if(opaque)return out;
 auto result=out.convertToFormat(QImage::Format_ARGB32);
 for(int y=0;y<result.height();++y){auto* line=reinterpret_cast<QRgb*>(result.scanLine(y));for(int x=0;x<result.width();++x)if(qAlpha(line[x])==0)line[x]=0;}
 return result;
}

bool EditDocument::setCaptureStyle(const CaptureStyle& requested){
 auto style=requested;
 if(style==state_.style)return false;
 auto before=state_;state_.style=style;push(std::move(before));++generation_;return true;
}
CaptureStyle::Geometry EditDocument::styleGeometry() const {
 if(!state_.style.enabled)return {};
 return state_.style.fitted(state_.crop.size(),styleLimit_);
}
QSize EditDocument::exportSize() const {
 const auto geometry=styleGeometry();return geometry.valid()?geometry.canvas:state_.crop.size();
}
const QImage& EditDocument::stylePicture() const {
 const auto& style=state_.style;
 const auto path=style.enabled&&style.backdrop=="picture"?style.picture:QString();
 if(path!=picturePath_){
  picturePath_=path;picture_={};
  // Decoded once for the largest canvas this document can export: the whole image, styled.
  if(!path.isEmpty())picture_=style::loadPicture(path,style.fitted(base_.size(),styleLimit_).canvas.expandedTo(base_.size()));
 }
 return picture_;
}
QByteArray EditDocument::exportPng() const {
 QByteArray encoded;
 {
  auto image=render();if(image.isNull())return {};
  QBuffer buffer(&encoded);if(!buffer.open(QIODevice::WriteOnly))return {};
  QImageWriter writer(&buffer,"png");if(!writer.write(image))return {};
 }
 return encoded;
}

int EditDocument::nextStepNumber() const {
 int highest=0;for(const auto& shape:state_.shapes)if(shape.kind==Shape::Kind::Step)highest=std::max(highest,shape.number);
 return std::min(highest+1,maximumStepNumber);
}

QList<QRect> EditDocument::redactionRects() const {
 QList<QRect> rects;for(const auto& shape:state_.shapes)if(shape.kind==Shape::Kind::Redact)rects.append(clampRect(shape.rect,base_.rect()));return rects;
}

QRect EditDocument::highlightWindow(const Shape& shape) const {
 // The box plus the reach, inside the box's crop, of every blur crossing its
 // edge (three box passes of radius/2, plus one): what the preview must hold.
 const auto area=clampRect(shape.rect,state_.crop);QRect window=area;
 if(area.isEmpty())return window;
 for(const auto& other:state_.shapes)if(other.kind==Shape::Kind::Blur){
  // A pixelation reads its blocks from the base, not from this window.
  if(other.pixelate)continue;
  const int reach=3*std::max(1,other.strength/2)+1;
  const auto overlap=clampRect(other.rect,state_.crop).intersected(area.adjusted(-reach,-reach,reach,reach));
  if(!overlap.isEmpty()&&other.rect.intersects(area))window|=overlap;
 }
 return window;
}

void EditDocument::paintPreviewSource(QPainter& painter,const QRectF& target,const QRectF& source,
 const std::function<void(QPainter&,const QRectF&)>& backdrop,const QRect& samplingBounds,
 const QImage* scaledBase,const QPointF& scaledBaseAt) const {
 if(target.isEmpty()||source.isEmpty())return;
 const QRect bounds=samplingBounds.isEmpty()?base_.rect():samplingBounds.intersected(base_.rect());if(bounds.isEmpty())return;
 const QImage view(base_.constScanLine(bounds.top())+qsizetype(bounds.left())*sizeof(QRgb),bounds.width(),bounds.height(),base_.bytesPerLine(),base_.format());
 const auto origin=bounds.topLeft();const auto localSource=source.translated(-origin);
 const double sx=target.width()/source.width(),sy=target.height()/source.height();
 const QTransform logical(sx,0,0,sy,target.x()-localSource.x()*sx,target.y()-localSource.y()*sy);
 // Share one source-to-target transform across the base and every patch.
 // Re-deriving a scale from each patch's rectangle changes fixed-point
 // sampling phase (especially at fractional zoom on a high-DPI backing store).
 painter.save();painter.setClipRect(target,Qt::IntersectClip);
 if(scaledBase&&!scaledBase->isNull()){
  painter.setRenderHint(QPainter::SmoothPixmapTransform,false);
  painter.drawImage(scaledBaseAt,*scaledBase);
 }else{
  painter.setWorldTransform(logical,true);
  painter.drawImage(QPointF(0,0),view);
 }
 painter.restore();
 auto masks=redactionRects();if(masks.isEmpty())return;
 for(auto& mask:masks)mask.translate(-origin);
 const auto device=logical*painter.deviceTransform();const auto fromDevice=device.inverted();
 const auto deviceToLogical=painter.deviceTransform().inverted();
 const auto painted=painter.hasClipping()?target.intersected(painter.clipBoundingRect()):target;
 const auto viewport=painter.deviceTransform().mapRect(painted).toAlignedRect();
 // Restrict work to edge bands. The interior is opaque black; only pixels
 // near a mask edge can mix a covered source sample into a neighbour.
 painter.save();painter.setClipRect(target,Qt::IntersectClip);
 for(const auto& mask:std::as_const(masks))painter.fillRect(logical.mapRect(QRectF(mask)),Qt::black);
 const int stepX=std::clamp(int(1020*std::abs(device.m11())),1,64);
 const int stepY=std::clamp(int(1020*std::abs(device.m22())),1,64);
 for(const auto& mask:masks){
  const QRect box=device.mapRect(QRectF(mask)).toAlignedRect();
  const bool smooth=painter.testRenderHint(QPainter::SmoothPixmapTransform);
  const int fringeX=smooth?int(std::ceil(std::abs(device.m11())/2))+1:1;
  const int fringeY=smooth?int(std::ceil(std::abs(device.m22())/2))+1:1;
  // At high DPI a logical downscale can still magnify source pixels on the
  // backing store. Include both sides of the full device-space filter reach.
  const auto outer=box.adjusted(-fringeX,-fringeY,fringeX,fringeY),inner=box.adjusted(fringeX,fringeY,-fringeX,-fringeY);
  QList<QRect> bands;
  if(inner.isEmpty())bands.append(outer);
  else bands={QRect(outer.x(),outer.y(),outer.width(),inner.y()-outer.y()),
              QRect(outer.x(),inner.y()+inner.height(),outer.width(),outer.y()+outer.height()-inner.y()-inner.height()),
              QRect(outer.x(),inner.y(),inner.x()-outer.x(),inner.height()),
              QRect(inner.x()+inner.width(),inner.y(),outer.x()+outer.width()-inner.x()-inner.width(),inner.height())};
  for(auto band:std::as_const(bands)){
   band=band.intersected(viewport);
   for(int y=band.y();y<band.y()+band.height();y+=stepY)for(int x=band.x();x<band.x()+band.width();x+=stepX){
    const int left=viewport.x()+((x-viewport.x())/4)*4;
    const int right=std::min(viewport.x()+viewport.width(),viewport.x()+((x+std::min(stepX,band.x()+band.width()-x)-viewport.x()+3)/4)*4);
    // Match the full span's four-pixel SIMD groups, avoiding a different
    // scalar filter precision at the ends of a narrow edge patch.
    const QRect pixels(left,y,right-left,std::min(stepY,band.y()+band.height()-y));
    // Qt's smooth painter samples the two adjacent source pixels per axis.
    // Two source pixels of halo keep the filter footprint off patch borders.
    const auto area=fromDevice.mapRect(QRectF(pixels)).toAlignedRect().adjusted(-2,-2,2,2).intersected(view.rect());
    if(area.isEmpty())continue;
    const QPoint position=area.topLeft()+origin;
    const QImage raw(base_.constScanLine(position.y())+qsizetype(position.x())*sizeof(QRgb),area.width(),area.height(),base_.bytesPerLine(),base_.format());
    auto patch=raw.copy();
    {QPainter cover(&patch);cover.setCompositionMode(QPainter::CompositionMode_Source);
     for(const auto& other:std::as_const(masks))cover.fillRect(other.intersected(area).translated(-area.topLeft()),Qt::black);}
    const auto clip=deviceToLogical.mapRect(QRectF(pixels));
    painter.save();painter.setClipRect(clip,Qt::IntersectClip);
    // Restore the backdrop before replacing a filtered alpha edge, rather
    // than blending it over the already-filtered, unsanitized base a second time.
    if(backdrop)backdrop(painter,clip);
    else{painter.setCompositionMode(QPainter::CompositionMode_Source);painter.fillRect(clip,Qt::transparent);}
    painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
    painter.setWorldTransform(logical,true);painter.drawImage(QPointF(area.topLeft()),patch);painter.restore();
   }
  }
 }
 painter.restore();
}
QImage EditDocument::previewSource(const QRect& area,const QSize& displaySize) const {
 if(hasImageIn(area)){
  const auto pixels=sourcePixels(area);
  return pixels.scaled(displaySize,Qt::IgnoreAspectRatio,Qt::SmoothTransformation);
 }
 QImage image(displaySize,base_.format());if(image.isNull())return {};
 image.fill(Qt::transparent);QPainter painter(&image);painter.setRenderHint(QPainter::SmoothPixmapTransform);
 paintPreviewSource(painter,QRectF(image.rect()),QRectF(area),{},area);return image;
}

QImage EditDocument::highlightPreview(const Shape& shape,double scale) const {
 const auto area=clampRect(shape.rect,state_.crop);if(area.isEmpty())return {};
 // The plan reads full-resolution pixels (sampled); only the tint runs on the
 // bounded preview raster, like blur. The raster is a window around the box
 // that holds the reach of every blur crossing its edge, so the blur sees the
 // same neighbours it sees in the export. Other highlights are not laid: the
 // export tints each from the pre-highlight pixels too, and the later one wins.
 const auto window=highlightWindow(shape);
 const bool layered=hasImageIn(window);
 auto pixels=layered?sourcePixels(window):QImage{};
 if(layered&&pixels.isNull())return {};
 const auto plan=layered?highlight::plan(pixels,area.translated(-window.topLeft()),{},shape.color)
                        :highlight::plan(base_,area,redactionRects(),shape.color);
 constexpr double previewPixels=1.5e6;
 scale=std::min({1.0,scale,std::sqrt(previewPixels/(double(window.width())*window.height()))});
 const QSize target(std::max(1,int(std::lround(window.width()*scale))),std::max(1,int(std::lround(window.height()*scale))));
 auto preview=layered?pixels.scaled(target,Qt::IgnoreAspectRatio,Qt::SmoothTransformation):previewSource(window,target);
 pixels=QImage{};
 const double sx=double(target.width())/window.width(),sy=double(target.height())/window.height();
 auto mapped=[&](const QRect& rect){return QRectF((rect.left()-window.left())*sx,(rect.top()-window.top())*sy,rect.width()*sx,rect.height()*sy).toAlignedRect();};
 {
  QPainter painter(&preview);painter.setCompositionMode(QPainter::CompositionMode_Source);
  for(const auto& other:state_.shapes)if(other.kind==Shape::Kind::Redact){const auto overlap=other.rect.intersected(window);if(!overlap.isEmpty())painter.fillRect(mapped(overlap),Qt::black);}
 }
 for(const auto& other:state_.shapes)if(other.kind==Shape::Kind::Blur){
  const auto overlap=clampRect(other.rect,state_.crop).intersected(window);if(overlap.isEmpty())continue;
  if(other.pixelate)pixelatePreview(preview,window,other);else blurInPlace(preview,mapped(overlap),std::max(1,int(std::lround(other.strength*std::min(sx,sy)))));
 }
 highlight::apply(preview,mapped(area),plan);
 const auto cut=mapped(area).intersected(preview.rect());
 return cut==preview.rect()?preview:preview.copy(cut);
}

QImage EditDocument::blurPreview(const Shape& shape,double scale) const {
 const auto area=clampRect(shape.rect,state_.crop);if(area.isEmpty())return {};
 // Bound preview work to about 1.5 megapixels regardless of the selected area.
 constexpr double previewPixels=1.5e6;
 scale=std::min({1.0,scale,std::sqrt(previewPixels/(double(area.width())*area.height()))});
 const QSize target(std::max(1,int(std::lround(area.width()*scale))),std::max(1,int(std::lround(area.height()*scale))));
 if(shape.pixelate){QImage preview(target,base_.format());if(preview.isNull())return {};pixelatePreview(preview,area,shape);return preview;}
 auto preview=previewSource(area,target);
 const double sx=double(target.width())/area.width(),sy=double(target.height())/area.height();
 {
  QPainter painter(&preview);painter.setCompositionMode(QPainter::CompositionMode_Source);
  for(const auto& other:state_.shapes)if(other.kind==Shape::Kind::Redact){
   const auto overlap=other.rect.intersected(area);if(overlap.isEmpty())continue;
   const QRectF mapped((overlap.left()-area.left())*sx,(overlap.top()-area.top())*sy,overlap.width()*sx,overlap.height()*sy);
   painter.fillRect(mapped.toAlignedRect(),Qt::black);
  }
 }
 blurInPlace(preview,preview.rect(),std::max(1,int(std::lround(shape.strength*std::min(sx,sy)))));
 return preview;
}
}

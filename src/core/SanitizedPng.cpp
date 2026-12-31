#include "SanitizedPng.h"
#include <QtEndian>
#include <algorithm>
#include <cstring>
#include <zlib.h>
#include "putgd/strings/core.h"
namespace putgd {
namespace {
constexpr quint32 tagOf(const char (&s)[5]) {
 return (quint32(quint8(s[0]))<<24)|(quint32(quint8(s[1]))<<16)|(quint32(quint8(s[2]))<<8)|quint32(quint8(s[3]));
}
constexpr quint32 tagIhdr=tagOf("IHDR"),tagPlte=tagOf("PLTE"),tagTrns=tagOf("tRNS"),
                  tagGama=tagOf("gAMA"),tagChrm=tagOf("cHRM"),tagSrgb=tagOf("sRGB"),
                  tagPhys=tagOf("pHYs"),tagIdat=tagOf("IDAT"),tagIend=tagOf("IEND");
int allowedChunkIndex(quint32 tag) {
 switch(tag) {
  case tagIhdr: return 0;
  case tagPlte: return 1;
  case tagTrns: return 2;
  case tagGama: return 3;
  case tagChrm: return 4;
  case tagSrgb: return 5;
  case tagPhys: return 6;
  case tagIdat: return 7;
  case tagIend: return 8;
  default: return -1;
 }
}
bool validTypeBytes(const char* t) {
 for(int i=0;i<4;++i){
  const char c=t[i];
  if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')))return false;
 }
 return true;
}
quint32 crc(const char* data,qsizetype size){
 uLong c=::crc32(0L,Z_NULL,0);
 const auto* ptr=reinterpret_cast<const Bytef*>(data);
 while(size>0){
  const uInt step=uInt(std::min<qsizetype>(size,0x40000000));
  c=::crc32(c,ptr,step);
  ptr+=step;size-=step;
 }
 return quint32(c);
}
quint32 be32(const char* p){return (quint32(quint8(p[0]))<<24)|(quint32(quint8(p[1]))<<16)|(quint32(quint8(p[2]))<<8)|quint32(quint8(p[3]));}
bool validIhdrFields(quint8 bitDepth,quint8 colorType,quint8 compression,quint8 filter,quint8 interlace) {
 if(compression!=0||filter!=0||interlace>1)return false;
 switch(colorType){
  case 0: return bitDepth==1||bitDepth==2||bitDepth==4||bitDepth==8||bitDepth==16;
  case 2: case 4: case 6: return bitDepth==8||bitDepth==16;
  case 3: return bitDepth==1||bitDepth==2||bitDepth==4||bitDepth==8;
  default: return false;
 }
}
Error rejected(){return {"edit_output_invalid",putgd::strings::core::validation::unsanitized_image(),{}};}
bool hasHiddenTransparentRgb(const QImage& decoded) {
 const int w=decoded.width(),h=decoded.height();
#if Q_BYTE_ORDER == Q_LITTLE_ENDIAN
 // Both Format_ARGB32 (B,G,R,A -> 0xAARRGGBB) and Format_RGBA8888 (R,G,B,A -> 0xAABBGGRR)
 // store alpha in the most significant byte of each little-endian 32-bit pixel.
 // A pixel has alpha == 0 and non-zero RGB iff (px - 1U) < 0x00ffffffU.
 for(int y=0;y<h;++y){
  const auto* row=decoded.constScanLine(y);
  int x=0;
  for(;x+4<=w;x+=4){
   quint64 w0=0,w1=0;
   std::memcpy(&w0,row+qsizetype(x)*4,8);
   std::memcpy(&w1,row+qsizetype(x)*4+8,8);
   if(((w0&w1)&0x8000000080000000ULL)==0x8000000080000000ULL)continue;
   if((w0|w1)==0)continue;
   for(int i=0;i<4;++i){
    quint32 px=0;
    std::memcpy(&px,row+qsizetype(x+i)*4,4);
    if(px-1U<0x00ffffffU)return true;
   }
  }
  for(;x<w;++x){
   quint32 px=0;
   std::memcpy(&px,row+qsizetype(x)*4,4);
   if(px-1U<0x00ffffffU)return true;
  }
 }
#else
 if(decoded.format()==QImage::Format_ARGB32){
  for(int y=0;y<h;++y){
   const auto* row=reinterpret_cast<const QRgb*>(decoded.constScanLine(y));
   for(int x=0;x<w;++x)if(qAlpha(row[x])==0&&(row[x]&0x00ffffffU)!=0)return true;
  }
 }else{
  for(int y=0;y<h;++y){
   const auto* row=decoded.constScanLine(y);
   for(int x=0;x<w;++x){
    const auto* px=row+qsizetype(x)*4;
    if(px[3]==0&&(px[0]|px[1]|px[2])!=0)return true;
   }
  }
 }
#endif
 return false;
}
}
Error inspectSanitizedPng(const QByteArray& png,QSize* size){
 static constexpr char signature[8]={'\x89','P','N','G','\r','\n','\x1a','\n'};
 if(png.size()<8||std::memcmp(png.constData(),signature,8)!=0)return rejected();
 const char* const base=png.constData();
 qsizetype offset=8;quint32 seenMask=0;bool ended=false,data=false;quint32 width=0,height=0;quint8 colorType=0;
 while(offset<png.size()){
  if(ended||png.size()-offset<12)return rejected();
  const auto length=be32(base+offset);
  if(length>0x7fffffffU||qint64(length)>qint64(png.size()-offset-12))return rejected();
  const char* const typePtr=base+offset+4;
  if(!validTypeBytes(typePtr))return rejected();
  const int idx=allowedChunkIndex(be32(typePtr));
  if(idx<0)return rejected();
  if(crc(typePtr,qsizetype(length)+4)!=be32(base+offset+8+length))return rejected();
  if(seenMask==0&&idx!=0)return rejected();
  const quint32 bit=1U<<idx;
  if(idx<=6&&(seenMask&bit)!=0)return rejected();
  if(idx==0){
   if(length!=13)return rejected();
   width=be32(base+offset+8);height=be32(base+offset+12);
   if(width<1||height<1||width>0x7fffffffU||height>0x7fffffffU)return rejected();
   const auto* ihdr=reinterpret_cast<const quint8*>(base+offset+8);
   colorType=ihdr[9];
   if(!validIhdrFields(ihdr[8],colorType,ihdr[10],ihdr[11],ihdr[12]))return rejected();
  }else if(idx==7){data=true;}
  else if(idx==8){if(length!=0||!data)return rejected();ended=true;}
  else{
   // PLTE, tRNS, gAMA, cHRM, sRGB, pHYs must all appear before IDAT.
   if(data)return rejected();
   if(idx==1&&(length<3||length>768||length%3!=0))return rejected();
  }
  seenMask|=bit;offset+=12+qsizetype(length);
 }
 if(!ended||(colorType==3&&(seenMask&(1U<<1))==0))return rejected();
 if(size)*size=QSize(int(width),int(height));
 return {};
}
QByteArray sanitizePngBytes(const QByteArray& png,const QImage& decoded){
 static constexpr char signature[8]={'\x89','P','N','G','\r','\n','\x1a','\n'};
 if(png.size()<8||std::memcmp(png.constData(),signature,8)!=0||decoded.isNull()||decoded.width()<1||decoded.height()<1)return {};
 QByteArray out;out.reserve(png.size());out.append(signature,8);
 const char* const base=png.constData();
 qsizetype offset=8;
 bool seenIhdr=false,data=false,dataClosed=false,ended=false;
 quint8 colorType=0;
 while(offset<png.size()){
  if(ended||png.size()-offset<12)return {};
  const auto length=be32(base+offset);
  if(length>0x7fffffffU||qint64(length)>qint64(png.size()-offset-12))return {};
  const char* const typePtr=base+offset+4;
  if(!validTypeBytes(typePtr))return {};
  const quint32 tag=be32(typePtr);
  if(crc(typePtr,qsizetype(length)+4)!=be32(base+offset+8+length))return {};
  const qsizetype chunkBytes=12+qsizetype(length);
  if(!seenIhdr){
   if(tag!=tagIhdr||length!=13)return {};
   const auto* ihdr=reinterpret_cast<const quint8*>(base+offset+8);
   const quint32 width=be32(base+offset+8),height=be32(base+offset+12);
   const quint8 bitDepth=ihdr[8];colorType=ihdr[9];
   const quint8 compression=ihdr[10],filter=ihdr[11],interlace=ihdr[12];
   if(width!=quint32(decoded.width())||height!=quint32(decoded.height())||bitDepth!=8||(colorType!=2&&colorType!=6)||compression!=0||filter!=0||interlace!=0)return {};
   seenIhdr=true;out.append(base+offset,chunkBytes);
  }else if(tag==tagIhdr){
   return {};
  }else if(tag==tagIdat){
   if(dataClosed)return {};
   data=true;out.append(base+offset,chunkBytes);
  }else if(tag==tagIend){
   if(length!=0||!data)return {};
   ended=true;out.append(base+offset,chunkBytes);
  }else{
   // Reject unexpected critical chunks (e.g. PLTE); drop all ancillary/metadata chunks.
   if((quint8(typePtr[0])&0x20U)==0)return {};
   if(data)dataClosed=true;
  }
  offset+=chunkBytes;
 }
 if(!ended||offset!=png.size())return {};
 if(colorType==2){
  if(decoded.hasAlphaChannel())return {};
 }else if(colorType==6){
  // Inspect only straight-alpha buffers so premultiplication cannot mask non-zero RGB under alpha == 0.
  if(decoded.format()!=QImage::Format_ARGB32&&decoded.format()!=QImage::Format_RGBA8888)return {};
  if(hasHiddenTransparentRgb(decoded))return {};
 }
 return out;
}
}

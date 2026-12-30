#include "EncryptPage.h"
#include "CompiledViewers.h"
#include "EncryptCrypto.h"
#include <QCryptographicHash>
#include <array>
#include <cstdint>
#include <iterator>
#include "putgd/strings/encrypt.h"
namespace putgd::encrypt {
// Written by tools/encrypt/pin_viewer.py; a change to viewer.html changes it deliberately.
const char viewerSha256[]="c93c6a1d630d664fadb63e53c2c1339ef51b4d013634b289b871b7b8ad6a1aa6";
// Written by tools/encrypt/pin_viewer.py: every viewer released before the current one, oldest
// first, each kept as src/encrypt/viewers/<sha256>.html. Never remove one: links already shared
// carry it.
const char* const earlierViewerSha256[]={
 // earlier-viewers-begin
 "3f271e733ddbb3ab7921d52a7dc8256a8eb6fdbb7a61409371a4961ef6f3d042",
 "46f1817328c4adfe9eaf34d91bc8044ea792aaec95c6d548cdea96fe566c0634",
 "e50c62a89664fe9a71f4784a5340d4810826d5bf8faaa83666d3a3e67e430db6",
 // earlier-viewers-end
 nullptr};
const int earlierViewerCount=int(std::size(earlierViewerSha256))-1;
// The earlier viewers released before pages (#2179): they show single files only. Never add a viewer
// that shows pages here.
const char* const pagelessViewerSha256[]={"3f271e733ddbb3ab7921d52a7dc8256a8eb6fdbb7a61409371a4961ef6f3d042"};
namespace {
// v1 format identifiers; they keep the feature's original name so existing vectors and links stay valid. The data element's id, putgd-sealed, is one of them.
const QByteArray marker=QByteArrayLiteral("<!--putgd-sealed-->");
const QByteArray inlineCsp=QByteArrayLiteral("connect-src 'none'");
const QByteArray splitCsp=QByteArrayLiteral("connect-src 'self'");
const QByteArray splitOpen=QByteArrayLiteral("<script id=\"putgd-sealed\" type=\"application/octet-stream\" data-form=\"split\" data-bin=\"");
const QByteArray inlineOpen=QByteArrayLiteral("<script id=\"putgd-sealed\" type=\"application/octet-stream\" data-form=\"inline\">");
const QByteArray plainOpen=QByteArrayLiteral("<script id=\"putgd-sealed\" type=\"application/octet-stream\" data-form=\"plain\">");
Error changed() {return {"encrypt_page_changed",putgd::strings::encrypt::encrypt_page::page_isnt_put_gds_encrypted(),{}};}
constexpr std::array<uint8_t,256> makeBase64Table() {
 std::array<uint8_t,256> t{};
 for(auto& v:t)v=0x80u;
 for(uint8_t c='A';c<='Z';++c)t[c]=uint8_t(c-'A');
 for(uint8_t c='a';c<='z';++c)t[c]=uint8_t(26+(c-'a'));
 for(uint8_t c='0';c<='9';++c)t[c]=uint8_t(52+(c-'0'));
 t[uint8_t('+')]=62u;
 t[uint8_t('/')]=63u;
 return t;
}
constexpr std::array<uint8_t,256> kB64=makeBase64Table();
constexpr std::array<uint32_t,256> makeShiftedTable(int shift) {
 std::array<uint32_t,256> t{};
 for(int i=0;i<256;++i)t[size_t(i)]=(kB64[size_t(i)]&0x80u)?0x80000000u:(uint32_t(kB64[size_t(i)])<<shift);
 return t;
}
constexpr std::array<uint32_t,256> kDec0=makeShiftedTable(18);
constexpr std::array<uint32_t,256> kDec1=makeShiftedTable(12);
constexpr std::array<uint32_t,256> kDec2=makeShiftedTable(6);
constexpr std::array<uint32_t,256> kDec3=makeShiftedTable(0);
bool base64Text(QByteArrayView text) {
 const qsizetype n=text.size();
 if((n&3)!=0)return false;
 if(n==0)return true;
 const auto* p=reinterpret_cast<const uint8_t*>(text.data());
 const qsizetype bodyEnd=n-2;
 qsizetype i=0;
 while(i<bodyEnd) {
  const qsizetype limit=qMin(bodyEnd,i+4096);
  uint8_t bad=0;
  for(;i+8<=limit;i+=8) {
   bad|=kB64[p[i]]|kB64[p[i+1]]|kB64[p[i+2]]|kB64[p[i+3]]
       |kB64[p[i+4]]|kB64[p[i+5]]|kB64[p[i+6]]|kB64[p[i+7]];
  }
  for(;i<limit;++i)bad|=kB64[p[i]];
  if((bad&0x80u)!=0)return false;
 }
 const uint8_t c0=p[n-2],c1=p[n-1];
 if(c0=='=')return c1=='=';
 if((kB64[c0]&0x80u)!=0)return false;
 return c1=='='||(kB64[c1]&0x80u)==0;
}
QByteArray sha(const QByteArray& bytes) {return QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex();}
// A viewer as pages are checked against it: whole, with one marker and the inline CSP once.
bool wellFormed(const QByteArray& page) {return page.count(marker)==1&&page.count(inlineCsp)==1&&!page.contains(splitCsp);}
struct PreparedViewer {
 QByteArray sha,inlinePrefix,splitPrefix,suffix;
 bool pages=false;
};
// Verified once per process against the pinned SHA-256 and wellFormed() on the immutable compiled-in viewers.
const QList<PreparedViewer>& preparedViewers() {
 static const QList<PreparedViewer> list=[] {
  QList<PreparedViewer> out;
  auto add=[&](const QByteArray& pin,const QByteArray& bytes,bool pages) {
   if(bytes.isEmpty())return;
   const auto at=bytes.indexOf(marker);
   const auto head=bytes.left(at),suffix=bytes.mid(at+marker.size());
   auto splitHead=head;splitHead.replace(inlineCsp,splitCsp);
   out.append({pin,head,splitHead,suffix,pages});
  };
  if(viewerIntact())add(QByteArray(viewerSha256),viewer(),true);
  for(int i=0;i<earlierViewerCount;++i) {
   const QByteArray pin(earlierViewerSha256[i]);
   add(pin,earlierViewer(pin),viewerShowsPages(pin));
  }
  return out;
 }();
 return list;
}
}
QByteArray viewer() {return QByteArray(reinterpret_cast<const char*>(encryptViewerBytes),qsizetype(encryptViewerSize));}
bool viewerIntact() {
 static const bool intact=[] {
  const auto page=viewer();
  return sha(page)==QByteArray(viewerSha256)&&wellFormed(page);
 }();
 return intact;
}
bool viewerShowsPages(const QByteArray& pin) {
 if(pin==QByteArray(viewerSha256))return true;
 bool listed=false;for(int i=0;i<earlierViewerCount;++i)if(pin==earlierViewerSha256[i])listed=true;
 if(!listed)return false;
 for(const char* pageless:pagelessViewerSha256)if(pin==pageless)return false;
 return true;
}
QByteArray earlierViewer(const QByteArray& pin) {
 bool listed=false;for(int i=0;i<earlierViewerCount;++i)if(pin==earlierViewerSha256[i])listed=true;
 if(!listed)return {};
 for(const auto* compiled=encryptEarlierViewers;compiled->sha256;++compiled) {
  if(pin!=compiled->sha256)continue;
  const QByteArray page(reinterpret_cast<const char*>(compiled->bytes),qsizetype(compiled->size));
  return sha(page)==pin&&wellFormed(page)?page:QByteArray();
 }
 return {};
}
QByteArray pagePrefix(PageForm form) {
 auto head=viewer();head.truncate(head.indexOf(marker));
 if(form==PageForm::Split)head.replace(inlineCsp,splitCsp);
 return head;
}
QByteArray pagePrefix(bool split) {return pagePrefix(split?PageForm::Split:PageForm::Inline);}
QByteArray pageSuffix() {const auto page=viewer();return page.mid(page.indexOf(marker)+marker.size());}
QByteArray probePage() {
 static const QByteArray container=QByteArrayLiteral("UEdEU0VBTDEBAAAAABAAAAAAAAADa1R8loijOZDLopPqh3yF/iPaaYootZrv7DwsRokmQu+87nchyoEAAAAAAJnbfqrab+ZMLDuTno2a6/GmFds8T4HIhSKB9qlyVw85lZVDKp4CAkBDDzKkU2rir3YgnrQKW6hWxG0DrGZ9Z2AaKJtAHQgAFzvzWsFAoelvXhrP7xA5LHkYoGnN5FskiRVPGe20yQB8oR92ecQiaVO+dEDa9ZBpptDdmrKuPd7g1PzqfA==");
 return pagePrefix(false)+dataOpen(false)+container+dataClose()+pageSuffix();
}
QString probeFragment() {return QStringLiteral("v1.")+QString::fromLatin1(QByteArray::fromHex("b88f6e3d577beb7ae6550951a8c4970711c41bc0f48cbc52ada4f44856b24aa9").toBase64(QByteArray::Base64UrlEncoding|QByteArray::OmitTrailingEquals));}
bool validBinName(const QString& name) {
 if(!name.endsWith(".bin"))return false;
 const auto stem=name.chopped(4);if(stem.isEmpty()||stem.size()>128)return false;
 for(const QChar c:stem)if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'||c=='-'))return false;
 return true;
}
QByteArray dataOpen(PageForm form,const QString& bin) {
 switch(form) {
  case PageForm::Split:return splitOpen+bin.toLatin1()+"\">";
  case PageForm::Plain:return plainOpen;
  case PageForm::Inline:break;
 }
 return inlineOpen;
}
QByteArray dataOpen(bool split,const QString& bin) {return dataOpen(split?PageForm::Split:PageForm::Inline,bin);}
// The windows size an encrypted upload with destinationrules' copy of the container's layout: it must be this one.
static_assert(destinationrules::containerHeaderBytes==headerBytes&&destinationrules::containerTagBytes==tagBytes&&destinationrules::containerChunkBytes==chunkBytes&&destinationrules::containerMetaBytes==4+maximumMetaBytes);
static_assert(inlineLimit==67108864LL,"destinationrules::EncryptedForms' default inline limit");
destinationrules::EncryptedForms encryptedForms(qint64 inlineLimit) {
 // The page around its data element; a split page names a data file of EncryptJob::randomName's length.
 static const qint64 inlineFrame=pagePrefix(false).size()+dataOpen(false).size()+dataClose().size()+pageSuffix().size();
 static const qint64 splitFrame=pagePrefix(true).size()+dataOpen(true,QStringLiteral("AAAAAAAAAAAA.bin")).size()+dataClose().size()+pageSuffix().size();
 return {inlineFrame,splitFrame,inlineLimit};
}
EncryptedSize encryptedSize(qint64 fileBytes,bool split) {
 const auto sizes=destinationrules::encryptedSizes(encryptedForms(),fileBytes,split);
 return {sizes.page,sizes.data};
}
bool decodeBase64(QByteArrayView base64,const std::function<bool(const char*,qint64)>& sink) {
 const qsizetype n=base64.size();
 if((n&3)!=0)return false;
 if(n==0)return true;
 const auto* p=reinterpret_cast<const uint8_t*>(base64.data());
 // Decode in chunks (multiple of 4 input -> multiple of 3 output) for flat memory and cache locality.
 constexpr qsizetype kChunkIn=262144; // 256 KiB in -> 192 KiB out
 constexpr qsizetype kChunkOut=(kChunkIn/4)*3;
 QByteArray buf(kChunkOut,Qt::Uninitialized);
 const qsizetype mainEnd=n-4;
 qsizetype i=0;
 while(i<mainEnd) {
  const qsizetype limit=qMin(mainEnd,i+kChunkIn);
  char* dst=buf.data();
  uint32_t bad=0;
  for(;i<limit;i+=4,dst+=3) {
   const uint32_t v=kDec0[p[i]]|kDec1[p[i+1]]|kDec2[p[i+2]]|kDec3[p[i+3]];
   bad|=v;
   dst[0]=char(v>>16);
   dst[1]=char(v>>8);
   dst[2]=char(v);
  }
  if((bad&0x80000000u)!=0)return false;
  const qint64 wrote=dst-buf.data();
  if(wrote>0&&!sink(buf.constData(),wrote))return false;
 }
 // Final 4-byte group: accepts XXXX, XXX=, XX==; rejects any other padding or invalid byte.
 const uint8_t c0=p[n-4],c1=p[n-3],c2=p[n-2],c3=p[n-1];
 char tail[3];qint64 tailLen=0;
 if(c2=='=') {
  if(c3!='=')return false;
  const uint32_t v=kDec0[c0]|kDec1[c1];
  if((v&0x80000000u)!=0)return false;
  tail[0]=char(v>>16);tailLen=1;
 }else if(c3=='=') {
  const uint32_t v=kDec0[c0]|kDec1[c1]|kDec2[c2];
  if((v&0x80000000u)!=0)return false;
  tail[0]=char(v>>16);tail[1]=char(v>>8);tailLen=2;
 }else {
  const uint32_t v=kDec0[c0]|kDec1[c1]|kDec2[c2]|kDec3[c3];
  if((v&0x80000000u)!=0)return false;
  tail[0]=char(v>>16);tail[1]=char(v>>8);tail[2]=char(v);tailLen=3;
 }
 return sink(tail,tailLen);
}
bool decodeBase64(QByteArrayView base64,QByteArray& out) {
 out.clear();
 const qsizetype n=base64.size();
 if((n&3)!=0)return false;
 if(n==0)return true;
 const auto* p=reinterpret_cast<const uint8_t*>(base64.data());
 qsizetype outLen=(n/4)*3;
 if(p[n-1]=='=')--outLen;
 if(p[n-2]=='=')--outLen;
 out.resize(outLen);
 char* dst=out.data();
 const qsizetype mainEnd=n-4;
 uint32_t bad=0;
 for(qsizetype i=0;i<mainEnd;i+=4,dst+=3) {
  const uint32_t v=kDec0[p[i]]|kDec1[p[i+1]]|kDec2[p[i+2]]|kDec3[p[i+3]];
  bad|=v;
  dst[0]=char(v>>16);
  dst[1]=char(v>>8);
  dst[2]=char(v);
 }
 if((bad&0x80000000u)!=0){out.clear();return false;}
 const uint8_t c0=p[n-4],c1=p[n-3],c2=p[n-2],c3=p[n-1];
 if(c2=='=') {
  if(c3!='='){out.clear();return false;}
  const uint32_t v=kDec0[c0]|kDec1[c1];
  if((v&0x80000000u)!=0){out.clear();return false;}
  dst[0]=char(v>>16);
 }else if(c3=='=') {
  const uint32_t v=kDec0[c0]|kDec1[c1]|kDec2[c2];
  if((v&0x80000000u)!=0){out.clear();return false;}
  dst[0]=char(v>>16);dst[1]=char(v>>8);
 }else {
  const uint32_t v=kDec0[c0]|kDec1[c1]|kDec2[c2]|kDec3[c3];
  if((v&0x80000000u)!=0){out.clear();return false;}
  dst[0]=char(v>>16);dst[1]=char(v>>8);dst[2]=char(v);
 }
 return true;
}
Error parsePageView(QByteArrayView page,ParsedPageView& parsed) {
 static const QByteArray closeTag=dataClose();
 const auto& candidates=preparedViewers();
 for(const auto& candidate:candidates) {
  if(!page.endsWith(candidate.suffix))continue;
  for(const bool split:{false,true}) {
   const auto& prefix=split?candidate.splitPrefix:candidate.inlinePrefix;
   if(page.size()<prefix.size()+candidate.suffix.size()||!page.startsWith(prefix))continue;
   const QByteArrayView element=page.sliced(prefix.size(),page.size()-prefix.size()-candidate.suffix.size());
   if(!element.endsWith(closeTag))return changed();
   if(split) {
    if(!element.startsWith(splitOpen))return changed();
    const QByteArrayView rest=element.sliced(splitOpen.size());
    const auto end=rest.indexOf("\">");
    if(end<0)return changed();
    const auto bin=QString::fromLatin1(rest.data(),end);
    if(!validBinName(bin)||rest.sliced(end+2)!=closeTag)return changed();
    parsed={PageForm::Split,true,bin,{},candidate.sha};return {};
   }
   const bool plain=candidate.pages&&element.startsWith(plainOpen);
   const auto& open=plain?plainOpen:inlineOpen;
   if(!element.startsWith(open)||element.size()<open.size()+closeTag.size())return changed();
   const QByteArrayView body=element.sliced(open.size(),element.size()-open.size()-closeTag.size());
   if(!base64Text(body))return changed();
   parsed={plain?PageForm::Plain:PageForm::Inline,false,{},body,candidate.sha};return {};
  }
 }
 return changed();
}
Error parsePage(const QByteArray& page,ParsedPage& parsed) {
 ParsedPageView view;
 if(auto e=parsePageView(page,view))return e;
 parsed={view.form,view.split,view.bin,view.base64.toByteArray(),view.viewerSha256};
 return {};
}
}

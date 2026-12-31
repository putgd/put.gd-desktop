#include "core/ArtifactStore.h"
#include "core/FolderZip.h"
#include "core/Settings.h"
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QProcess>
#include <QRandomGenerator>
#include <QSet>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
using namespace putgd;
namespace {
constexpr qint64 mib=1024*1024,gib=1024*mib;
quint32 le(const QByteArray& b,int at,int bytes) {quint32 v=0;for(int i=bytes-1;i>=0;--i)v=v<<8|quint8(b[at+i]);return v;}
quint64 le64(const QByteArray& b,int at) {return quint64(le(b,at,4))|quint64(le(b,at+4,4))<<32;}
struct ZipEntry {QByteArray name;quint16 flags=0,method=0;quint32 crc=0,external=0;quint64 size=0,compressed=0,offset=0;QByteArray content;};
struct ZipListing {QList<ZipEntry> entries;quint64 total=0,directoryOffset=0;quint32 classicEntries=0,classicOffset=0;QString error;};
// An independent reader: classic end record, ZIP64 locator and end record, the central
// directory, then every local header, which must carry the final CRC and sizes (no data
// descriptors). Entry data is inflated and checked against its CRC; contents up to
// `keep` bytes are returned.
ZipListing readZip(const QString& path,qint64 keep=16*mib) {
 ZipListing out;QFile f(path);if(!f.open(QIODevice::ReadOnly)) {out.error="cannot open";return out;}
 const qint64 size=f.size();if(size<98) {out.error="too short";return out;}
 f.seek(size-98);const auto tail=f.read(98);
 if(le(tail,76,4)!=0x06054b50||le(tail,56,4)!=0x07064b50||le(tail,0,4)!=0x06064b50) {out.error="end records missing";return out;}
 out.classicEntries=le(tail,76+10,2);out.classicOffset=le(tail,76+16,4);
 if(le64(tail,56+8)!=quint64(size-98)) {out.error="locator offset wrong";return out;}
 out.total=le64(tail,32);const auto directoryBytes=le64(tail,40);out.directoryOffset=le64(tail,48);
 if(out.directoryOffset+directoryBytes!=quint64(size-98)) {out.error="directory does not end at the end records";return out;}
 f.seek(qint64(out.directoryOffset));const auto directory=f.read(qint64(directoryBytes));
 for(qint64 at=0;at<directory.size();) {
  if(le(directory,at,4)!=0x02014b50) {out.error="central signature";return out;}
  ZipEntry e;e.flags=le(directory,at+8,2);e.method=le(directory,at+10,2);e.crc=le(directory,at+16,4);
  const int name=le(directory,at+28,2),extra=le(directory,at+30,2),comment=le(directory,at+32,2);e.external=le(directory,at+38,4);
  e.name=directory.mid(at+46,name);const auto x=directory.mid(at+46+name,extra);
  if(le(directory,at+20,4)!=0xffffffff||le(directory,at+24,4)!=0xffffffff||le(directory,at+42,4)!=0xffffffff||extra!=28||le(x,0,2)!=1||le(x,2,2)!=24) {out.error="central ZIP64 extra missing: "+e.name;return out;}
  e.size=le64(x,4);e.compressed=le64(x,12);e.offset=le64(x,20);out.entries.append(e);at+=46+name+extra+comment;
 }
 if(quint64(out.entries.size())!=out.total) {out.error="entry count";return out;}
 z_stream z{};inflateInit2(&z,-MAX_WBITS);QByteArray in(4*mib,0),inflated(4*mib,0);
 for(auto& e:out.entries) {
  f.seek(qint64(e.offset));const auto local=f.read(30);
  const int name=le(local,26,2),extra=le(local,28,2);const auto rest=f.read(name+extra);
  if(le(local,0,4)!=0x04034b50||le(local,6,2)!=e.flags||le(local,8,2)!=e.method||le(local,14,4)!=e.crc||rest.left(name)!=e.name) {out.error="local header differs: "+e.name;break;}
  const auto x=rest.mid(name);
  if(extra!=20||le(x,0,2)!=1||le64(x,4)!=e.size||le64(x,12)!=e.compressed) {out.error="local ZIP64 sizes not patched: "+e.name;break;}
  quint32 crc=0;quint64 produced=0;qint64 left=qint64(e.compressed);inflateReset(&z);
  while(left>0||e.method==8) {
   const auto chunk=f.read(qMin<qint64>(left,in.size()));left-=chunk.size();
   if(e.method==0) {crc=crc32(crc,reinterpret_cast<const Bytef*>(chunk.constData()),uInt(chunk.size()));produced+=chunk.size();if(qint64(e.size)<=keep)e.content+=chunk;if(chunk.isEmpty())break;continue;}
   z.next_in=reinterpret_cast<Bytef*>(const_cast<char*>(chunk.constData()));z.avail_in=uInt(chunk.size());int status=Z_OK;
   do {z.next_out=reinterpret_cast<Bytef*>(inflated.data());z.avail_out=uInt(inflated.size());status=inflate(&z,Z_NO_FLUSH);
    if(status!=Z_OK&&status!=Z_STREAM_END&&status!=Z_BUF_ERROR)break;
    const auto n=inflated.size()-z.avail_out;crc=crc32(crc,reinterpret_cast<const Bytef*>(inflated.constData()),uInt(n));produced+=n;if(qint64(e.size)<=keep)e.content+=inflated.left(n);
   } while(z.avail_out==0);
   if(status==Z_STREAM_END)break;
   if(chunk.isEmpty()||(status!=Z_OK&&status!=Z_BUF_ERROR)) {out.error="inflate failed: "+e.name;break;}
  }
  if(!out.error.isEmpty())break;
  if(crc!=e.crc||produced!=e.size) {out.error="data differs from CRC or size: "+e.name;break;}
 }
 inflateEnd(&z);return out;
}
QString tool(const QString& name) {return QStandardPaths::findExecutable(name);}
// Info-ZIP and 7-Zip, run under a UTF-8 locale so names keep their bytes.
QString runTool(const QString& program,const QStringList& arguments,int timeout=600000) {
 QProcess p;auto environment=QProcessEnvironment::systemEnvironment();environment.insert("LC_ALL","C.UTF-8");p.setProcessEnvironment(environment);
 p.start(program,arguments);if(!p.waitForFinished(timeout))return "did not finish";
 return p.exitStatus()==QProcess::NormalExit&&p.exitCode()==0?QString{}:QString::fromUtf8(p.readAllStandardOutput()+p.readAllStandardError()).right(2000);
}
bool make(const QString& path,const QByteArray& data) {QDir().mkpath(QFileInfo(path).path());QFile f(path);return f.open(QIODevice::WriteOnly)&&f.write(data)==data.size();}
QByteArray randomBytes(qint64 n) {QByteArray b(n,0);QRandomGenerator::global()->fillRange(reinterpret_cast<quint32*>(b.data()),n/4);return b;}
QByteArray deterministicRandom(qint64 n,quint32 seed,const char* prefix8="TAR0DATA") {
 QByteArray b(n,0);QRandomGenerator rng(seed);rng.fillRange(reinterpret_cast<quint32*>(b.data()),n/4);
 const qint64 copy=qMin<qint64>(n,8);for(qint64 i=0;i<copy;++i)b[int(i)]=prefix8[i];
 return b;
}
QByteArray logLines(qint64 targetBytes) {
 QByteArray out;out.reserve(targetBytes+256);
 for(int i=0;out.size()<targetBytes;++i) {
  out.append("2026-04-01T12:00:");out.append(QByteArray::number(i%60).rightJustified(2,'0'));
  out.append("Z INFO archive-worker: synced bucket=synthetic-");out.append(QByteArray::number(i%15).rightJustified(2,'0'));
  out.append(" shard=");out.append(QByteArray::number(i%20).rightJustified(2,'0'));out.append(" status=ok\n");
 }
 out.truncate(targetBytes);return out;
}
QByteArray structuredJson(qint64 targetBytes) {
 QByteArray out;out.reserve(targetBytes+128);out.append("{\"items\":[");
 for(int i=0;out.size()<targetBytes;++i) {
  if(i>0)out.append(',');
  out.append("{\"id\":");out.append(QByteArray::number(i));
  out.append(",\"name\":\"item-");out.append(QByteArray::number(i%997));
  out.append("\",\"tags\":[\"alpha\",\"beta\",\"gamma\"],\"active\":");
  out.append(i%2?"true}":"false}");
 }
 out.append("]}");return out;
}
quint64 referenceDeflateSize(const QByteArray& input) {
 z_stream z{};
 if(deflateInit2(&z,Z_DEFAULT_COMPRESSION,Z_DEFLATED,-MAX_WBITS,8,Z_DEFAULT_STRATEGY)!=Z_OK)return 0;
 QByteArray out(int(deflateBound(&z,uLong(input.size()))),0);
 z.next_in=reinterpret_cast<Bytef*>(const_cast<char*>(input.constData()));z.avail_in=uInt(input.size());
 z.next_out=reinterpret_cast<Bytef*>(out.data());z.avail_out=uInt(out.size());
 const int status=deflate(&z,Z_FINISH);const quint64 total=z.total_out;
 deflateEnd(&z);return status==Z_STREAM_END?total:0;
}
QByteArray fileBytes(const QString& path) {QFile f(path);return f.open(QIODevice::ReadOnly)?f.readAll():QByteArray();}
QStringList entriesOf(const QString& dir) {return QDir(dir).entryList(QDir::AllEntries|QDir::Hidden|QDir::System|QDir::NoDotAndDotDot);}
qint64 statusKiB(const QByteArray& key) {QFile f("/proc/self/status");if(!f.open(QIODevice::ReadOnly))return -1;for(const auto& line:f.readAll().split('\n'))if(line.startsWith(key+":"))return line.mid(key.size()+1).trimmed().split(' ').value(0).toLongLong();return -1;}
// Resets VmHWM to the current RSS (Linux 4.0+), so a peak covers only what follows.
void resetPeak() {QFile f("/proc/self/clear_refs");if(f.open(QIODevice::WriteOnly))f.write("5");}
const ZipEntry* find(const ZipListing& l,const QByteArray& name) {for(const auto& e:l.entries)if(e.name==name)return &e;return nullptr;}
// Every external check available on this host; a missing tool is reported, not failed.
void externalChecks(const QString& archive) {
 if(const auto unzip=tool("unzip");!unzip.isEmpty()) {const auto r=runTool(unzip,{"-tqq",archive});QVERIFY2(r.isEmpty(),qPrintable("unzip -t: "+r));}
 else qInfo("unzip not installed: skipped unzip -t");
 const auto sevenZip=!tool("7z").isEmpty()?tool("7z"):tool("7zz");
 if(!sevenZip.isEmpty()) {const auto r=runTool(sevenZip,{"t","-bd",archive});QVERIFY2(r.isEmpty(),qPrintable("7z t: "+r));}
 else qInfo("7-Zip not installed: skipped 7z t");
}
}
class FolderZipTest:public QObject {
 Q_OBJECT
 static bool large() {return qEnvironmentVariableIntValue("PUTGD_FOLDER_ZIP_LARGE")==1;}
private slots:
 void archiveOpensToTheFolder() {
  QTemporaryDir d;const auto root=d.filePath("Photos");
  QVERIFY(make(root+"/a.txt","first file\n"));QVERIFY(make(root+"/.hidden","hidden\n"));QVERIFY(QDir().mkpath(root+"/empty"));
  const QString unicode=QString::fromUtf8("sub/ü-é 日本.txt");QVERIFY(make(root+"/"+unicode,"unicode\n"));
  QVERIFY(QFile::link(root+"/a.txt",root+"/link.txt"));QVERIFY(QFile::link(root+"/sub",root+"/dirlink"));QVERIFY(QFile::link(d.filePath("missing"),root+"/dangling"));
  QCOMPARE(mkfifo(QFile::encodeName(root+"/fifo").constData(),0600),0);
  const auto plan=FolderZip::plan(root);QVERIFY2(!plan.error,qPrintable(plan.error.message));
  QCOMPARE(plan.archiveName,QString("Photos.zip"));QCOMPARE(plan.folder,root);
  QCOMPARE(plan.entries,6);QCOMPARE(plan.files,3);QCOMPARE(plan.sourceBytes,qint64(11+7+8));
  const auto out=d.filePath("out/Photos.zip");QVERIFY(QDir().mkpath(d.filePath("out")));
  const auto error=FolderZip::write(plan,out);QVERIFY2(!error,qPrintable(error.message));
  QCOMPARE(entriesOf(d.filePath("out")),QStringList{"Photos.zip"});
  QCOMPARE(QFileInfo(out).permissions()&(QFile::ReadGroup|QFile::WriteGroup|QFile::ReadOther|QFile::WriteOther),QFile::Permissions{});
  QVERIFY(QFileInfo(out).size()<=plan.finalBound);QVERIFY(plan.peakBytes>=plan.finalBound);
  const auto zip=readZip(out);QVERIFY2(zip.error.isEmpty(),qPrintable(zip.error));
  QSet<QByteArray> names;for(const auto& e:zip.entries) {names.insert(e.name);QVERIFY(e.flags&0x0800);QVERIFY(!(e.flags&0x0008));}
  QCOMPARE(names,(QSet<QByteArray>{"Photos/","Photos/a.txt","Photos/.hidden","Photos/empty/","Photos/sub/",("Photos/"+unicode).toUtf8()}));
  QCOMPARE(find(zip,"Photos/a.txt")->content,QByteArray("first file\n"));QCOMPARE(find(zip,("Photos/"+unicode).toUtf8())->content,QByteArray("unicode\n"));
  QVERIFY(find(zip,"Photos/empty/")->external&0x10);QCOMPARE(find(zip,"Photos/empty/")->size,0ULL);
  // The classic end record holds the real count and offset when they fit.
  QCOMPARE(zip.classicEntries,6u);QCOMPARE(quint64(zip.classicOffset),zip.directoryOffset);
  externalChecks(out);
  if(const auto unzip=tool("unzip");!unzip.isEmpty()) {
   const auto r=runTool(unzip,{"-q",out,"-d",d.filePath("x")});QVERIFY2(r.isEmpty(),qPrintable(r));
   QCOMPARE(entriesOf(d.filePath("x")),QStringList{"Photos"});
   QCOMPARE(fileBytes(d.filePath("x/Photos/.hidden")),QByteArray("hidden\n"));QCOMPARE(fileBytes(d.filePath("x/Photos/"+unicode)),QByteArray("unicode\n"));
   QVERIFY(QFileInfo(d.filePath("x/Photos/empty")).isDir());QVERIFY(!QFileInfo::exists(d.filePath("x/Photos/link.txt")));QVERIFY(!QFileInfo::exists(d.filePath("x/Photos/fifo")));
  }
  // An existing output is never replaced.
  QCOMPARE(FolderZip::write(plan,out).code,QString("artifact_io"));QVERIFY(QFileInfo(out).size()>0);
 }
 void emptyFolderIsAValidArchive() {
  QTemporaryDir d;QVERIFY(QDir().mkpath(d.filePath("Nothing")));
  const auto plan=FolderZip::plan(d.filePath("Nothing"));QVERIFY(!plan.error);QCOMPARE(plan.entries,1);QCOMPARE(plan.files,0);
  QVERIFY(!FolderZip::write(plan,d.filePath("n.zip")));const auto zip=readZip(d.filePath("n.zip"));QVERIFY2(zip.error.isEmpty(),qPrintable(zip.error));
  QCOMPARE(zip.entries.size(),1);QCOMPARE(zip.entries[0].name,QByteArray("Nothing/"));externalChecks(d.filePath("n.zip"));
 }
 void mixesStoredAndDeflatedEntries() {
  QTemporaryDir d;const auto root=d.filePath("Mixed");
  const auto noise=randomBytes(3*mib),text=QByteArray("put.gd folder zip ").repeated(40000);
  QByteArray halves(QByteArray(mib,'z'));halves+=randomBytes(2*mib);
  QVERIFY(make(root+"/noise.bin",noise));QVERIFY(make(root+"/zeros.bin",QByteArray(3*mib,0)));QVERIFY(make(root+"/text.txt",text));
  QVERIFY(make(root+"/tiny",QByteArray("ab")));QVERIFY(make(root+"/empty.txt",{}));QVERIFY(make(root+"/probe.bin",QByteArray(mib,'p')));
  QVERIFY(make(root+"/two.bin",QByteArray(2*mib,'q')));QVERIFY(make(root+"/halves.bin",halves));
  const auto plan=FolderZip::plan(root);QVERIFY(!plan.error);
  QVERIFY(!FolderZip::write(plan,d.filePath("m.zip")));QVERIFY(QFileInfo(d.filePath("m.zip")).size()<=plan.finalBound);
  const auto zip=readZip(d.filePath("m.zip"));QVERIFY2(zip.error.isEmpty(),qPrintable(zip.error));
  const auto method=[&](const char* name){return find(zip,QByteArray("Mixed/")+name)->method;};
  QCOMPARE(method("noise.bin"),quint16(0));QCOMPARE(find(zip,"Mixed/noise.bin")->compressed,quint64(noise.size()));QCOMPARE(find(zip,"Mixed/noise.bin")->content,noise);
  QCOMPARE(method("zeros.bin"),quint16(8));QVERIFY(find(zip,"Mixed/zeros.bin")->compressed<quint64(64*1024));QCOMPARE(find(zip,"Mixed/zeros.bin")->content,QByteArray(3*mib,0));
  QCOMPARE(method("text.txt"),quint16(8));QCOMPARE(find(zip,"Mixed/text.txt")->content,text);
  QCOMPARE(method("tiny"),quint16(0));QCOMPARE(method("empty.txt"),quint16(0));QCOMPARE(find(zip,"Mixed/empty.txt")->size,0ULL);
  // Exactly one probe, and exactly two read chunks: both end on a chunk boundary.
  QCOMPARE(method("probe.bin"),quint16(8));QCOMPARE(find(zip,"Mixed/probe.bin")->content,QByteArray(mib,'p'));
  QCOMPARE(method("two.bin"),quint16(8));QCOMPARE(find(zip,"Mixed/two.bin")->content,QByteArray(2*mib,'q'));
  // The probe said deflate; the random rest makes it larger than its first MiB suggested. Still valid.
  QCOMPARE(method("halves.bin"),quint16(8));QCOMPARE(find(zip,"Mixed/halves.bin")->content,halves);
  externalChecks(d.filePath("m.zip"));
 }
 void detectsPrecompressedFilesFromHeaderBytes() {
  QTemporaryDir d;const auto root=d.filePath("Magic");
  // Highly compressible bodies prove header detection bypasses the deflate probe even
  // without extensions, while misnamed files with compressible text still deflate.
  const auto smallBody=QByteArray("compressible-body-").repeated(2000);
  const auto largeBody=QByteArray("compressible-large-body-").repeated(12000);
  auto withMagic=[](const char* magic,int len,const QByteArray& body) {return QByteArray(magic,len)+body;};
  struct Case {QString name;QByteArray data;};
  const QList<Case> stored={
   {"png_noext",withMagic("\x89PNG\r\n\x1a\n",8,largeBody)},
   {"jpeg_blob",withMagic("\xff\xd8\xff\xe0",4,smallBody)},
   {"webp_blob",withMagic("RIFF\x24\x00\x00\x00WEBP",12,largeBody)},
   {"gif_blob",withMagic("GIF89a",6,smallBody)},
   {"jxl_raw",withMagic("\xff\x0a",2,smallBody)},
   {"jxl_box",withMagic("\x00\x00\x00\x0cJXL \r\n\x87\n",12,smallBody)},
   {"mp4_noext",withMagic("\x00\x00\x00\x18""ftypmp42\x00\x00\x00\x00mp42isom",24,largeBody)},
   {"avif_blob",withMagic("\x00\x00\x00\x18""ftypavif\x00\x00\x00\x00""avifmif1",24,smallBody)},
   {"webm_blob",withMagic("\x1a\x45\xdf\xa3",4,largeBody)},
   {"zip_noext",withMagic("PK\x03\x04",4,smallBody)},
   {"gzip_blob",withMagic("\x1f\x8b\x08\x00",4,largeBody)},
   {"zstd_blob",withMagic("\x28\xb5\x2f\xfd",4,smallBody)},
   {"xz_blob",withMagic("\xfd""7zXZ\0",6,smallBody)},
   {"bz2_blob",withMagic("BZh9\x31\x41\x59\x26\x53\x59",10,smallBody)},
   {"7z_blob",withMagic("7z\xbc\xaf\x27\x1c",6,smallBody)},
   {"rar_blob",withMagic("Rar!\x1a\x07\x01\x00",8,smallBody)},
   {"ogg_blob",withMagic("OggS\0",5,smallBody)},
   {"flac_blob",withMagic("fLaC",4,smallBody)},
   {"woff2_blob",withMagic("wOF2",4,smallBody)},
   {"mp3_id3",withMagic("ID3\x03\x00\x00\x00\x00\x00\x10",10,smallBody)},
   {"mp3_sync",withMagic("\xff\xfb\x90\x00",4,smallBody)},
  };
  const QList<Case> deflated={
   {"text.png",largeBody},
   {"notes.jpg",smallBody},
   {"script.mp4",structuredJson(200*1024)},
   {"readme.zip",smallBody},
   {"audio.wav",withMagic("RIFF\x24\x00\x00\x00WAVE",12,largeBody)},
   {"doc.pdf",withMagic("%PDF-1.7\n",9,largeBody)},
   {"all_ff.bin",QByteArray(128*1024,'\xff')},
   {"id3_text.txt",QByteArray("ID3 tags explained in plain text.\n").repeated(3000)},
   {"utf16le_bom.txt",withMagic("\xff\xfe",2,QByteArray("H\0e\0l\0l\0o\0 \0U\0T\0F\0-\0""1\0""6\0\n\0",26).repeated(2000))},
   {"utf16le_json.json",withMagic("\xff\xfe",2,QByteArray("{\0\"\0k\0\"\0:\0\"\0v\0\"\0}\0\n\0",20).repeated(3000))},
   {"utf32le_bom.txt",withMagic("\xff\xfe\x00\x00",4,QByteArray("A\0\0\0B\0\0\0C\0\0\0\n\0\0\0",16).repeated(3000))},
  };
  for(const auto& c:stored)QVERIFY(make(root+"/"+c.name,c.data));
  for(const auto& c:deflated)QVERIFY(make(root+"/"+c.name,c.data));
  const auto plan=FolderZip::plan(root);QVERIFY2(!plan.error,qPrintable(plan.error.message));
  const auto out=d.filePath("magic.zip");
  const auto error=FolderZip::write(plan,out);QVERIFY2(!error,qPrintable(error.message));
  QVERIFY(QFileInfo(out).size()<=plan.finalBound);
  const auto zip=readZip(out);QVERIFY2(zip.error.isEmpty(),qPrintable(zip.error));
  for(const auto& c:stored) {
   const auto* e=find(zip,("Magic/"+c.name).toUtf8());QVERIFY2(e,qPrintable(c.name));
   QCOMPARE(e->method,quint16(0));QCOMPARE(e->size,quint64(c.data.size()));
   QCOMPARE(e->compressed,quint64(c.data.size()));QCOMPARE(e->content,c.data);
  }
  for(const auto& c:deflated) {
   const auto* e=find(zip,("Magic/"+c.name).toUtf8());QVERIFY2(e,qPrintable(c.name));
   QCOMPARE(e->method,quint16(8));QCOMPARE(e->size,quint64(c.data.size()));
   QVERIFY(e->compressed<e->size);QCOMPARE(e->content,c.data);
  }
  externalChecks(out);
 }
 void streamsLargeCompressibleAndBoundaryFilesCleanly() {
  QTemporaryDir d;const auto root=d.filePath("Stream");
  const qint64 probe=64*1024,io=256*1024;
  const auto smallJson=structuredJson(32*1024);
  const auto exactProbeJson=structuredJson(probe).left(probe);QCOMPARE(exactProbeJson.size(),probe);
  const auto probePlusOneJson=structuredJson(probe+1).left(probe+1);QCOMPARE(probePlusOneJson.size(),probe+1);
  const auto twoProbesJson=structuredJson(2*probe).left(2*probe);QCOMPARE(twoProbesJson.size(),2*probe);
  const auto probePlusIoJson=structuredJson(probe+io).left(probe+io);QCOMPARE(probePlusIoJson.size(),probe+io);
  const auto largeJson=structuredJson(2*mib+mib/2);
  const auto randomSmall=randomBytes(32*1024),randomExact=randomBytes(probe),randomLarge=randomBytes(700*1024);
  // Exercises the borderline Z_SYNC_FLUSH probe path followed by an incompressible tail.
  QByteArray borderline=randomBytes(probe-4096);borderline[0]='A';borderline[1]='B';
  borderline+=QByteArray(4096,'z');borderline+=randomBytes(512*1024);
  const QByteArray oneByte("x"),fourBytes("aaaa"),fiveBytes("aaaaa"),tinyRepeat(128,'r');
  QVERIFY(make(root+"/empty.dat",{}));QVERIFY(make(root+"/one.txt",oneByte));QVERIFY(make(root+"/four.txt",fourBytes));
  QVERIFY(make(root+"/five.txt",fiveBytes));QVERIFY(make(root+"/tiny_repeat.txt",tinyRepeat));
  QVERIFY(make(root+"/small.json",smallJson));QVERIFY(make(root+"/exact_probe.json",exactProbeJson));
  QVERIFY(make(root+"/probe_plus_one.json",probePlusOneJson));QVERIFY(make(root+"/two_probes.json",twoProbesJson));
  QVERIFY(make(root+"/probe_plus_io.json",probePlusIoJson));QVERIFY(make(root+"/large.json",largeJson));
  QVERIFY(make(root+"/random_small.bin",randomSmall));QVERIFY(make(root+"/random_exact.bin",randomExact));
  QVERIFY(make(root+"/random_large.bin",randomLarge));QVERIFY(make(root+"/borderline.bin",borderline));
  const auto plan=FolderZip::plan(root);QVERIFY2(!plan.error,qPrintable(plan.error.message));
  const auto out=d.filePath("stream.zip");
  const auto error=FolderZip::write(plan,out);QVERIFY2(!error,qPrintable(error.message));
  QVERIFY(QFileInfo(out).size()<=plan.finalBound);
  const auto zip=readZip(out);QVERIFY2(zip.error.isEmpty(),qPrintable(zip.error));
  auto check=[&](const char* name,quint16 expectedMethod,const QByteArray& expectedBytes) {
   const auto* e=find(zip,QByteArray("Stream/")+name);QVERIFY2(e,name);
   QCOMPARE(e->method,expectedMethod);QCOMPARE(e->size,quint64(expectedBytes.size()));QCOMPARE(e->content,expectedBytes);
   if(expectedMethod==0)QCOMPARE(e->compressed,e->size);
   else QVERIFY(e->compressed<e->size);
  };
  check("empty.dat",0,{});check("one.txt",0,oneByte);check("four.txt",0,fourBytes);
  QCOMPARE(find(zip,"Stream/five.txt")->content,fiveBytes);
  check("tiny_repeat.txt",8,tinyRepeat);
  check("small.json",8,smallJson);check("exact_probe.json",8,exactProbeJson);
  check("probe_plus_one.json",8,probePlusOneJson);check("two_probes.json",8,twoProbesJson);
  check("probe_plus_io.json",8,probePlusIoJson);check("large.json",8,largeJson);
  const quint64 refSize=referenceDeflateSize(largeJson);QVERIFY(refSize>0);
  QVERIFY2(find(zip,"Stream/large.json")->compressed<=refSize,qPrintable(QString("compressed %1 > reference %2").arg(find(zip,"Stream/large.json")->compressed).arg(refSize)));
  check("random_small.bin",0,randomSmall);check("random_exact.bin",0,randomExact);check("random_large.bin",0,randomLarge);
  const auto* edge=find(zip,"Stream/borderline.bin");QVERIFY(edge);
  QCOMPARE(edge->method,quint16(8));QCOMPARE(edge->content,borderline);
  externalChecks(out);
 }
 void probesUpToOneMiBForUnknownFormats() {
  QTemporaryDir d;
  // Unknown-format file with ~200 KiB incompressible prefix followed by 4 MiB of logs:
  // must keep probing past 64 KiB (up to 1 MiB), choose DEFLATE, and stay within a few
  // hundred bytes of a pure-deflate baseline on the same input.
  const QByteArray tarMixed=deterministicRandom(200*1024,0x1a2b3c4du,"TAR0DATA")+logLines(4*mib);
  const quint64 tarRef=referenceDeflateSize(tarMixed);QVERIFY(tarRef>0);
  {
   const auto singleRoot=d.filePath("MixedTar");
   QVERIFY(make(singleRoot+"/archive.tar",tarMixed));
   const auto plan=FolderZip::plan(singleRoot);QVERIFY2(!plan.error,qPrintable(plan.error.message));
   const auto singleOut=d.filePath("mixed_tar.zip");
   const auto error=FolderZip::write(plan,singleOut);QVERIFY2(!error,qPrintable(error.message));
   const qint64 zipBytes=QFileInfo(singleOut).size();
   QVERIFY(zipBytes<=plan.finalBound);
   QVERIFY2(zipBytes<=qint64(tarRef)+512,qPrintable(QString("archive %1 > ref %2 + 512").arg(zipBytes).arg(tarRef)));
   const auto zip=readZip(singleOut);QVERIFY2(zip.error.isEmpty(),qPrintable(zip.error));
   const auto* e=find(zip,"MixedTar/archive.tar");QVERIFY(e);
   QCOMPARE(e->method,quint16(8));QCOMPARE(e->size,quint64(tarMixed.size()));
   QVERIFY2(e->compressed<=tarRef+256,qPrintable(QString("compressed %1 > ref %2 + 256").arg(e->compressed).arg(tarRef)));
   QVERIFY2(e->compressed<quint64(350*1024),qPrintable(QString("compressed %1 >= 350 KiB").arg(e->compressed)));
   QCOMPARE(e->content,tarMixed);
   externalChecks(singleOut);
  }
  // Multi-file check: late compressible text (800 KiB random prefix), borderline 1 MiB
  // Z_SYNC_FLUSH path, and >1 MiB unknown-format random file choosing STORE.
  const auto root=d.filePath("ProbeCap");
  const QByteArray lateText=deterministicRandom(800*1024,0x55aa1234u,"TAR0DATA")+logLines(4*mib);
  const QByteArray unknownRandom=deterministicRandom(2*mib,0x99887766u,"UNK0RAND");
  QByteArray borderline1m=deterministicRandom(mib-3*1024,0x2468ace0u,"UNK0RAND");
  borderline1m+=QByteArray(3*1024,'z');
  borderline1m+=deterministicRandom(256*1024,0x13579bdfu,"UNK0TAIL");
  QVERIFY(make(root+"/late_text_noext",lateText));
  QVERIFY(make(root+"/unknown_random.bin",unknownRandom));
  QVERIFY(make(root+"/borderline_1m.dat",borderline1m));
  const auto plan=FolderZip::plan(root);QVERIFY2(!plan.error,qPrintable(plan.error.message));
  const auto out=d.filePath("probe_cap.zip");
  const auto error=FolderZip::write(plan,out);QVERIFY2(!error,qPrintable(error.message));
  QVERIFY(QFileInfo(out).size()<=plan.finalBound);
  const auto zip=readZip(out);QVERIFY2(zip.error.isEmpty(),qPrintable(zip.error));
  const auto* late=find(zip,"ProbeCap/late_text_noext");QVERIFY(late);
  const quint64 lateRef=referenceDeflateSize(lateText);QVERIFY(lateRef>0);
  QCOMPARE(late->method,quint16(8));QCOMPARE(late->size,quint64(lateText.size()));
  QVERIFY2(late->compressed<=lateRef+256,qPrintable(QString("compressed %1 > ref %2 + 256").arg(late->compressed).arg(lateRef)));
  QVERIFY2(late->compressed<quint64(950*1024),qPrintable(QString("compressed %1 >= 950 KiB").arg(late->compressed)));
  QCOMPARE(late->content,lateText);
  const auto* rnd=find(zip,"ProbeCap/unknown_random.bin");QVERIFY(rnd);
  QCOMPARE(rnd->method,quint16(0));QCOMPARE(rnd->size,quint64(unknownRandom.size()));
  QCOMPARE(rnd->compressed,rnd->size);QCOMPARE(rnd->content,unknownRandom);
  const auto* edge1m=find(zip,"ProbeCap/borderline_1m.dat");QVERIFY(edge1m);
  QCOMPARE(edge1m->method,quint16(8));QCOMPARE(edge1m->size,quint64(borderline1m.size()));
  QCOMPARE(edge1m->content,borderline1m);
  externalChecks(out);
 }
 void localHeadersCarryTheFinalValues() {
  QTemporaryDir d;QVERIFY(make(d.filePath("L/one.txt"),QByteArray("local header ").repeated(1000)));QVERIFY(make(d.filePath("L/two.bin"),randomBytes(4096)));
  const auto plan=FolderZip::plan(d.filePath("L"));QVERIFY(!FolderZip::write(plan,d.filePath("l.zip")));
  const auto bytes=fileBytes(d.filePath("l.zip"));QVERIFY(bytes.size()>30);
  // Walk the local headers in order, as a streaming unzipper does.
  qint64 at=0;int files=0;
  while(le(bytes,at,4)==0x04034b50) {
   const auto flags=le(bytes,at+6,2),name=le(bytes,at+26,2),extra=le(bytes,at+28,2);
   QCOMPARE(flags,0x0800u);QCOMPARE(le(bytes,at+4,2),45u);QCOMPARE(le(bytes,at+18,4),0xffffffffu);QCOMPARE(le(bytes,at+22,4),0xffffffffu);
   const auto entry=bytes.mid(at+30,name);const auto compressed=le64(bytes,at+30+name+12),size=le64(bytes,at+30+name+4);
   if(!entry.endsWith('/')) {++files;QVERIFY(le(bytes,at+14,4)!=0);QVERIFY(size>0);}
   at+=30+name+extra+qint64(compressed);
  }
  QCOMPARE(files,2);QCOMPARE(le(bytes,at,4),0x02014b50u);
 }
 void boundsCoverTheArchive() {
  QTemporaryDir d;const auto root=d.filePath("Bounds");
  for(int i=0;i<200;++i)QVERIFY(make(root+QStringLiteral("/d%1/f%2.bin").arg(i%7).arg(i),i%3?randomBytes(i*13):QByteArray(i*31,'x')));
  QVERIFY(QDir().mkpath(root+"/deep/a/b/c/d/e"));
  const auto plan=FolderZip::plan(root);QVERIFY(!plan.error);QCOMPARE(plan.files,200);QCOMPARE(plan.entries,1+7+200+6);
  QVERIFY(!FolderZip::write(plan,d.filePath("b.zip")));
  const auto size=QFileInfo(d.filePath("b.zip")).size();QVERIFY(size<=plan.finalBound);QVERIFY(plan.peakBytes>=plan.finalBound);
  // The peak adds one more copy of the central directory: the spill beside its appended copy.
  const auto zip=readZip(d.filePath("b.zip"));QVERIFY2(zip.error.isEmpty(),qPrintable(zip.error));
  QVERIFY(plan.peakBytes-plan.finalBound>=qint64(quint64(size-98)-zip.directoryOffset));
  externalChecks(d.filePath("b.zip"));
 }
 void sourceThatChangesNeverCorruptsTheArchive() {
  QTemporaryDir d;const auto root=d.filePath("Grow");const auto noise=randomBytes(mib);
  QVERIFY(make(root+"/log.bin",noise));QVERIFY(make(root+"/other.txt","other\n"));
  auto plan=FolderZip::plan(root);QVERIFY(!plan.error);
  // Grows past the bound after the plan: refused by name, and nothing is left behind.
  {QFile f(root+"/log.bin");QVERIFY(f.open(QIODevice::Append));f.write(randomBytes(256*1024));}
  QVERIFY(QDir().mkpath(d.filePath("out")));
  auto error=FolderZip::write(plan,d.filePath("out/g.zip"));
  QCOMPARE(error.code,QString("source_changed"));QVERIFY2(error.message.contains("Grow/log.bin"),qPrintable(error.message));
  QVERIFY(entriesOf(d.filePath("out")).isEmpty());
  // A few bytes fit the slack: the archive holds what was actually read.
  plan=FolderZip::plan(root);QVERIFY(!plan.error);
  {QFile f(root+"/other.txt");QVERIFY(f.open(QIODevice::Append));f.write("more\n");}
  {QFile f(root+"/log.bin");QVERIFY(f.resize(4096));}
  error=FolderZip::write(plan,d.filePath("out/g.zip"));QVERIFY2(!error,qPrintable(error.message));
  auto zip=readZip(d.filePath("out/g.zip"));QVERIFY2(zip.error.isEmpty(),qPrintable(zip.error));
  QCOMPARE(find(zip,"Grow/other.txt")->content,QByteArray("other\nmore\n"));QCOMPARE(find(zip,"Grow/log.bin")->content,noise.left(4096));
  // New entries after the plan, beyond its bound, are refused too.
  QVERIFY(QFile::remove(d.filePath("out/g.zip")));plan=FolderZip::plan(root);
  for(int i=0;i<50;++i)QVERIFY(make(root+QStringLiteral("/new%1.txt").arg(i),"n"));
  QCOMPARE(FolderZip::write(plan,d.filePath("out/g.zip")).code,QString("source_changed"));QVERIFY(entriesOf(d.filePath("out")).isEmpty());
 }
 void cancelAndUnreadableSourcesLeaveNothing() {
  QTemporaryDir d;const auto root=d.filePath("Stop");QVERIFY(make(root+"/a.bin",QByteArray(3*mib,'a')));
  const auto plan=FolderZip::plan(root);QVERIFY(QDir().mkpath(d.filePath("out")));
  int polls=0;const auto error=FolderZip::write(plan,d.filePath("out/s.zip"),[&]{return ++polls>2;});
  QCOMPARE(error.code,QString("cancelled"));QVERIFY(entriesOf(d.filePath("out")).isEmpty());
  QVERIFY(FolderZip::plan(d.filePath("missing")).error);QCOMPARE(FolderZip::plan(root+"/a.bin").error.code,QString("source_unavailable"));
  if(geteuid()==0)QSKIP("root reads every file");
  QVERIFY(make(root+"/locked/secret.txt","s"));QVERIFY(make(root+"/closed.txt","c"));
  QVERIFY(QFile::setPermissions(root+"/closed.txt",{}));
  auto refused=FolderZip::plan(root);QCOMPARE(refused.error.code,QString("source_unavailable"));QVERIFY2(refused.error.message.contains("Stop/closed.txt"),qPrintable(refused.error.message));
  QVERIFY(QFile::setPermissions(root+"/closed.txt",QFile::ReadOwner|QFile::WriteOwner));QVERIFY(QFile::setPermissions(root+"/locked",QFile::ExeOwner));
  refused=FolderZip::plan(root);QVERIFY2(refused.error.message.contains("Stop/locked"),qPrintable(refused.error.message));
  QVERIFY(QFile::setPermissions(root+"/locked",QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
 }
 void storeAcquiresAFolderBesideAFile() {
  QTemporaryDir d;const auto root=d.filePath("Photos");QVERIFY(make(root+"/a.txt","alpha\n"));QVERIFY(make(root+"/b/c.bin",QByteArray(5000,'c')));
  QVERIFY(make(d.filePath("note.txt"),"note\n"));
  ClipboardPayload p;p.kind="files";p.files={root,d.filePath("note.txt")};p.zipFolders=true;
  ArtifactStore store(d.filePath("spool"));const auto op=QUuid::createUuid().toString(QUuid::WithoutBraces);
  auto result=store.acquire(op,p,ResourceLimits{},"upload");QVERIFY2(!result.error,qPrintable(result.error.message));QCOMPARE(result.artifacts.size(),2);
  const auto& zip=result.artifacts[0];
  QCOMPARE(zip.name,QString("Photos.zip"));QCOMPARE(zip.mime,QString("application/zip"));QVERIFY(zip.originalFile);QCOMPARE(zip.category,QString("other"));
  QCOMPARE(zip.bytes,QFileInfo(zip.path).size());QVERIFY(!store.verify(zip));QVERIFY(zip.path.startsWith(d.filePath("spool/"+op+"/")));
  const auto listing=readZip(zip.path);QVERIFY2(listing.error.isEmpty(),qPrintable(listing.error));QCOMPARE(listing.entries.size(),4);
  QCOMPARE(find(listing,"Photos/a.txt")->content,QByteArray("alpha\n"));
  QCOMPARE(result.artifacts[1].name,QString("note.txt"));QCOMPARE(fileBytes(result.artifacts[1].path),QByteArray("note\n"));
  // Only the two artifacts and the manifest remain: no spill file.
  QCOMPARE(entriesOf(d.filePath("spool/"+op)).size(),3);
  QCOMPARE(store.recover(op).artifacts.size(),2);
  // An empty folder is one valid archive, not an empty source.
  QVERIFY(QDir().mkpath(d.filePath("Empty")));p.files={d.filePath("Empty")};
  result=store.acquire(QUuid::createUuid().toString(QUuid::WithoutBraces),p,ResourceLimits{});QVERIFY2(!result.error,qPrintable(result.error.message));
  QCOMPARE(result.artifacts[0].name,QString("Empty.zip"));QCOMPARE(readZip(result.artifacts[0].path).entries.size(),1);
  // Without zip mode a folder stays an unsupported source; a symlink to a folder is never zipped.
  p.files={root};p.zipFolders=false;result=store.acquire(QUuid::createUuid().toString(QUuid::WithoutBraces),p,ResourceLimits{});
  QCOMPARE(result.error.code,QString("source_unavailable"));QCOMPARE(result.error.message,QString("Source is not an accessible regular file"));QCOMPARE(result.error.details["itemIndex"].toInt(),0);
  QVERIFY(QFile::link(root,d.filePath("linked")));p.files={d.filePath("linked")};p.zipFolders=true;
  QCOMPARE(store.acquire(QUuid::createUuid().toString(QUuid::WithoutBraces),p,ResourceLimits{}).error.code,QString("source_unavailable"));
  QCOMPARE(entriesOf(d.filePath("spool")).size(),2);
 }
 void storeChecksAFolderByItsTotal() {
  QTemporaryDir d;const auto root=d.filePath("Photos");QVERIFY(make(root+"/a.bin",QByteArray(3*mib,0)));QVERIFY(make(d.filePath("one.bin"),QByteArray(mib,'1')));
  ClipboardPayload p;p.kind="files";p.files={d.filePath("one.bin"),root};p.zipFolders=true;ArtifactStore store(d.filePath("spool"));
  const auto id=[]{return QUuid::createUuid().toString(QUuid::WithoutBraces);};
  ResourceLimits limits;limits.maxFileBytes=2*mib;
  // #2428: beside a file that fits, a folder too large for one file is left out and the file is stored.
  ArtifactStore partial(d.filePath("partial"));
  auto r=partial.acquire(id(),p,limits,"clipboard",Settings::fromValidated(Settings::defaults()),{},1LL<<40);QVERIFY2(!r.error,qPrintable(r.error.message));QCOMPARE(r.artifacts.size(),1);
  QCOMPARE(r.skipped.size(),1);QCOMPARE(r.skipped.first().toObject().value("index").toInt(),1);QCOMPARE(r.skipped.first().toObject().value("code").toString(),QString("input_excessive"));
  QVERIFY2(r.skipped.first().toObject().value("message").toString().startsWith("Photos (folder) totals 3 MB. The Largest file limit is 2 MB"),qPrintable(r.skipped.first().toObject().value("message").toString()));
  // Alone, it fails the acquisition as before.
  p.files={root};r=store.acquire(id(),p,limits);QCOMPARE(r.error.code,QString("input_excessive"));QCOMPARE(r.error.details["itemIndex"].toInt(),0);
  QVERIFY2(r.error.message.startsWith("Photos (folder) totals 3 MB. The Largest file limit is 2 MB"),qPrintable(r.error.message));
  p.files={d.filePath("one.bin"),root};
  limits=ResourceLimits{};limits.maxBatchBytes=3*mib+mib/2;r=store.acquire(id(),p,limits);
  QVERIFY2(r.error.message.contains("Photos (folder) totals 3 MB. This batch would pass the Largest batch limit"),qPrintable(r.error.message));
  r=partial.acquire(id(),p,ResourceLimits{},"clipboard",Settings::fromValidated(Settings::defaults()),{},2*mib);
  QVERIFY(!r.error);QCOMPARE(r.skipped.first().toObject().value("code").toString(),QString("destination_object_too_large"));
  QVERIFY2(r.skipped.first().toObject().value("message").toString().startsWith("Photos (folder) totals 3 MB. This destination accepts"),qPrintable(r.skipped.first().toObject().value("message").toString()));
  // The zip's own bound is checked too: many empty files total nothing but still take headers.
  const auto many=d.filePath("Many");for(int i=0;i<300;++i)QVERIFY(make(many+QStringLiteral("/empty-file-with-a-long-name-%1.txt").arg(i),{}));
  p.files={many};limits=ResourceLimits{};limits.maxFileBytes=32*1024;r=store.acquire(id(),p,limits);
  QCOMPARE(r.error.code,QString("input_excessive"));QVERIFY2(r.error.message.startsWith("Many (folder) can zip to up to"),qPrintable(r.error.message));
  // The disk reservation is the folder's peak plus the plain file's size.
  p.files={d.filePath("one.bin"),root};const auto plan=FolderZip::plan(root);
  ArtifactStore::setDiskForTesting(gib+mib,4*gib);r=store.acquire(id(),p,ResourceLimits{});ArtifactStore::setDiskForTesting(-1,-1);
  QCOMPARE(r.error.code,QString("disk_space_insufficient"));QCOMPARE(r.error.details["requiredBytes"].toInteger(),plan.peakBytes+mib);
  // The archive's real size counts toward the waiting-uploads limit like any artifact.
  limits=ResourceLimits{};limits.pendingArtifactBytes=mib+1024;r=store.acquire(id(),p,limits);
  QCOMPARE(r.error.code,QString("input_excessive"));QVERIFY(r.error.message.contains("Space for queued files"));QCOMPARE(r.error.details["itemIndex"].toInt(),1);
  limits.pendingArtifactBytes=2*mib;r=store.acquire(id(),p,limits);QVERIFY2(!r.error,qPrintable(r.error.message));
  QCOMPARE(entriesOf(d.filePath("spool")).size(),1);
 }
 // PUTGD_FOLDER_ZIP_LARGE=1: over 4 GiB of data. The stored file's first MiB is random
 // (so the probe stores it) and the rest a sparse hole; the deflated one is all hole.
 void largerThanFourGiB() {
  if(!large())QSKIP("set PUTGD_FOLDER_ZIP_LARGE=1 for the >4 GiB case");
  QTemporaryDir d;const auto root=d.filePath("Large");QVERIFY(make(root+"/stored.bin",randomBytes(mib)));
  {QFile f(root+"/stored.bin");QVERIFY(f.open(QIODevice::ReadWrite));QVERIFY(f.resize(4*gib+256*mib));}
  {QFile f(root+"/zeros.bin");QVERIFY(QDir().mkpath(root));QVERIFY(f.open(QIODevice::WriteOnly));QVERIFY(f.resize(5*gib));}
  const auto block=randomBytes(mib);QByteArray pattern;for(int i=0;i<64;++i)pattern+=block;QVERIFY(make(root+"/pattern.bin",pattern));
  for(int i=0;i<16;++i)QVERIFY(make(root+QStringLiteral("/small/%1.txt").arg(i),QByteArray("small ").repeated(i*100+1)));
  QElapsedTimer clock;clock.start();const auto plan=FolderZip::plan(root);QVERIFY(!plan.error);
  resetPeak();const auto before=statusKiB("VmRSS");
  const auto error=FolderZip::write(plan,d.filePath("large.zip"));QVERIFY2(!error,qPrintable(error.message));
  const auto growth=statusKiB("VmHWM")-before;const auto written=clock.elapsed();
  const auto size=QFileInfo(d.filePath("large.zip")).size();QVERIFY(size<=plan.finalBound);QVERIFY(size>4*gib);
  qInfo("large: %lld source bytes -> %lld archive bytes (bound %lld, peak %lld) in %lld ms; peak RSS growth %lld KiB",plan.sourceBytes,size,plan.finalBound,plan.peakBytes,written,growth);
  QVERIFY2(growth>=0&&growth<32*1024,qPrintable(QString::number(growth)));
  const auto zip=readZip(d.filePath("large.zip"),0);QVERIFY2(zip.error.isEmpty(),qPrintable(zip.error));
  QCOMPARE(find(zip,"Large/stored.bin")->method,quint16(0));QCOMPARE(find(zip,"Large/stored.bin")->size,quint64(4*gib+256*mib));
  QCOMPARE(find(zip,"Large/zeros.bin")->method,quint16(8));QCOMPARE(find(zip,"Large/zeros.bin")->size,quint64(5*gib));
  QCOMPARE(find(zip,"Large/pattern.bin")->method,quint16(0));
  QVERIFY(zip.directoryOffset>quint64(4*gib));QCOMPARE(zip.classicOffset,0xffffffffu);
  qint64 above=0;for(const auto& e:zip.entries)if(e.offset>0xffffffffULL)++above;qInfo("large: %lld local headers beyond 4 GiB",above);
  clock.restart();externalChecks(d.filePath("large.zip"));qInfo("large: unzip -t and 7z t took %lld ms",clock.elapsed());
 }
 void moreThan65535Entries() {
  if(!large())QSKIP("set PUTGD_FOLDER_ZIP_LARGE=1 for the >65,535-entry case");
  QTemporaryDir d;const auto root=d.filePath("Many");
  for(int dir=0;dir<200;++dir)for(int i=0;i<350;++i)QVERIFY(make(root+QStringLiteral("/d%1/f%2").arg(dir).arg(i),i%2?QByteArray::number(dir*i):QByteArray{}));
  QElapsedTimer clock;clock.start();const auto plan=FolderZip::plan(root);QVERIFY(!plan.error);QCOMPARE(plan.entries,qint64(1+200+70000));
  const auto planned=clock.restart();resetPeak();const auto before=statusKiB("VmRSS");
  const auto error=FolderZip::write(plan,d.filePath("many.zip"));QVERIFY2(!error,qPrintable(error.message));
  const auto growth=statusKiB("VmHWM")-before;const auto size=QFileInfo(d.filePath("many.zip")).size();
  qInfo("many: %lld entries, plan %lld ms, write %lld ms, %lld archive bytes (bound %lld, peak %lld); peak RSS growth %lld KiB",plan.entries,planned,clock.elapsed(),size,plan.finalBound,plan.peakBytes,growth);
  QVERIFY(size<=plan.finalBound);QVERIFY2(growth>=0&&growth<32*1024,qPrintable(QString::number(growth)));
  const auto zip=readZip(d.filePath("many.zip"));QVERIFY2(zip.error.isEmpty(),qPrintable(zip.error));
  QCOMPARE(zip.total,quint64(70201));QCOMPARE(zip.classicEntries,0xffffu);
  clock.restart();externalChecks(d.filePath("many.zip"));qInfo("many: unzip -t and 7z t took %lld ms",clock.elapsed());
 }
};
QTEST_GUILESS_MAIN(FolderZipTest)
#include "test_folder_zip.moc"

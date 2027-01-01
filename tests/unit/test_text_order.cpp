// #2852: PaddleOCR reads a page in rows across its columns. The copied text of a tall page has to give one column
// after the other, while everything Quick redact and the check before uploading work with stays as the engine gave it.
#include "core/QrImage.h"
#include "core/TextJobProtocol.h"
#include "editor/QuickRedact.h"
#include "editor/TextLayer.h"
#include "ocr/CodeReader.h"
#include "ocr/PaddleEngine.h"
#include "ocr/RecognitionBackend.h"
#include "ocr/Words.h"
#include <QFontMetrics>
#include <QImage>
#include <QPainter>
#include <QTest>
#include <cmath>
#include <vector>
using namespace putgd;
using namespace putgd::ocr;
namespace {
struct Cell { int x=0,y=0;QString text; };
// Stands in for PaddleOCR: the words of a painted page row by row, each cell a line of its own, as the engine makes
// them when a gap is wide. Its time can run out after some rows.
class RowEngine final:public RecognitionBackend {
public:
 RowEngine(const QList<Cell>& cells,const QFontMetrics& metrics,int rows=-1,const QString& name=QStringLiteral("paddle"),
           const QList<QRect>& copyPanels={}):name_(name) {
  out_.copyPanels=copyPanels;
  out_.truncated=rows>=0;int previous=-1,block=0,row=-1;
  for(const auto& cell:cells){
   if(cell.y!=previous)++row;
   if(rows>=0&&row>=rows)break;
   if(previous>=0&&cell.y-previous-metrics.height()>metrics.height()*6/5)++block;
   previous=cell.y;
   const int line=int(out_.recognition.lines.size());int x=cell.x;
   out_.recognition.lines.append({QRect(cell.x,cell.y,metrics.horizontalAdvance(cell.text),metrics.height()),block});
   for(const auto& text:cell.text.split(' ')){
    Word word;word.text=text;word.rect=QRect(x,cell.y,metrics.horizontalAdvance(text),metrics.height());word.confidence=95;word.line=line;word.lineHeight=metrics.height();
    out_.recognition.words.append(word);x+=metrics.horizontalAdvance(text+' ');
   }
  }
 }
 QString name() const override {return name_;}
 bool needsProfile() const override {return false;}
 BackendOutput recognize(const BackendInput&) override {return out_;}
private:
 QString name_;BackendOutput out_;
};
QFont font() {QFont f(QStringLiteral("DejaVu Sans"));f.setPixelSize(20);return f;}
struct Read { TextResult result; };
Read read(const QSize& size,const QList<Cell>& cells,bool panels,int rows=-1,const QString& engine=QStringLiteral("paddle"),
          const QImage& paper={},const QList<QRect>& copyPanels={}) {
 const QFontMetrics metrics(font());QImage page(size,QImage::Format_Grayscale8);page.fill(255);if(!paper.isNull())page=paper;
 {QPainter painter(&page);painter.setFont(font());for(const auto& cell:cells)painter.drawText(cell.x,cell.y+metrics.ascent(),cell.text);}
 RowEngine backend(cells,metrics,rows,engine,copyPanels);
 JobOptions options;options.words=options.candidates=true;options.panels=panels;
 Read out;out.result=toTextResult(recognizeImage({page.constBits(),page.width(),page.height(),int(page.bytesPerLine())},options,&backend),options);
 return out;
}
// What Quick redact marks, as the editor hands it the candidates; the check before uploading runs it too.
QStringList marks(const Read& read) {
 QStringList out;
 QList<editor::RecognizedWord> found;for(const auto& word:read.result.candidates)found.append({word.text,word.rect,word.confidence,0,word.second});
 QList<editor::RecognizedCode> codes;editor::TextLayer::exclude(found,codes,{});
 for(const auto& match:editor::quickRedact::find(found,{"email","phone","ip","card","key"})){QStringList words;for(const int w:match.words)words.append(found[w].text);out.append(match.category+": "+words.join(' '));}
 return out;
}
// Two columns of 45 lines. The left one has a paragraph gap where the right one goes on.
constexpr int gapRow=12;
QString leftLine(int i) {return i==20?QStringLiteral("write to jane.doe@example.com about it"):QStringLiteral("the left column has its line %1 here").arg(i);}
QString rightLine(int i) {return i==30?QStringLiteral("call 555-010-0199 before the meeting"):QStringLiteral("and on the right this is line %1").arg(i);}
int top(int i) {return 20+i*43;}
QList<Cell> columns() {
 QList<Cell> cells;
 for(int i=0;i<45;++i){if(i!=gapRow)cells.append({60,top(i),leftLine(i)});cells.append({1060,top(i),rightLine(i)});}
 return cells;
}
QList<std::tuple<QString,QRect,int,bool>> plain(const QList<TextWord>& words) {QList<std::tuple<QString,QRect,int,bool>> out;for(const auto& w:words)out.append({w.text,w.rect,w.confidence,w.second});return out;}
}
class TextOrder final:public QObject {
 Q_OBJECT
private slots:
 void columnsAreCopiedOneAfterTheOther_data() {
  QTest::addColumn<int>("rows");
  QTest::newRow("whole page")<<45;
  QTest::newRow("time ran out")<<35;
 }
 void columnsAreCopiedOneAfterTheOther() {
  QFETCH(int,rows);
  const auto now=read({2000,2000},columns(),true,rows),before=read({2000,2000},columns(),false,rows);
  // A blank line takes the top of the line after it.
  QStringList lines;QList<int> tops;
  for(int i=0;i<rows;++i){if(i==gapRow){lines.append(QString());tops.append(top(i+1));}else{lines.append(leftLine(i));tops.append(top(i));}}
  lines.append(QString());tops.append(top(0));
  for(int i=0;i<rows;++i){lines.append(rightLine(i));tops.append(top(i));}
  QCOMPARE(now.result.text,lines.join('\n'));
  QCOMPARE(now.result.lineTops,tops);
  // Nothing else moves.
  QVERIFY(before.result.text.startsWith(leftLine(0)+'\n'+rightLine(0)+'\n'+leftLine(1)+'\n'));
  // The editor's words follow the copied text, so selecting and Copy all text there go down one column at a time.
  QStringList words;for(const auto& word:std::as_const(now.result.words))words.append(word.text);
  QCOMPARE(words.join(' '),now.result.text.simplified());
  auto was=plain(before.result.words),is=plain(now.result.words);QVERIFY(was!=is);
  const auto byPlace=[](const auto& a,const auto& b){return std::pair(std::get<1>(a).top(),std::get<1>(a).left())<std::pair(std::get<1>(b).top(),std::get<1>(b).left());};
  std::sort(was.begin(),was.end(),byPlace);std::sort(is.begin(),is.end(),byPlace);QCOMPARE(is,was);
  QCOMPARE(plain(now.result.candidates),plain(before.result.candidates));
  const auto marked=marks(now);
  QCOMPARE(marked,marks(before));
  QCOMPARE(marked,(QStringList{"email: jane.doe@example.com","phone: 555-010-0199"}));
  QCOMPARE(now.result.truncated,before.result.truncated);
 }
 void plainTableOrder_data() {
  QTest::addColumn<QString>("layout");
  QTest::addColumn<bool>("across");
  QTest::newRow("padded single-line cells")<<"plain"<<true;
  QTest::newRow("padded cells with overlapping OCR boxes")<<"overlap"<<true;
  QTest::newRow("continued prose in aligned columns")<<"prose"<<false;
  QTest::newRow("independent columns with a vertical rule")<<"rule"<<false;
  QTest::newRow("independent columns with a softly shaded panel")<<"panel"<<false;
 }
 void plainTableOrder() {
  QFETCH(QString,layout);
  QFETCH(bool,across);
  QImage page(2200,1900,QImage::Format_Grayscale8);
  page.fill(255);
  if(layout=="rule"||layout=="panel"){
   QPainter painter(&page);
   if(layout=="rule")painter.fillRect(535,30,1,1000,Qt::gray);
   else painter.fillRect(25,30,535,1000,QColor(248,248,248));
  }
  const QList<int> starts{60,750,1460};
  QList<QRect> panels;
  QList<Cell> columnMajor,rowMajor;
  QStringList columns,table;
  for(int col=0;col<starts.size();++col){
   panels.append(QRect(starts[col]-5,48,420,970));
   for(int row=0;row<20;++row){
    QString text=QStringLiteral("Section %1 row %2 has sample text").arg(col).arg(row);
    if(layout!="prose"||row%4==3)text+='.';
    columnMajor.append({starts[col],52+row*44,text});
    columns.append(text);
   }
  }
  for(int row=0;row<20;++row)for(int col=0;col<starts.size();++col){
   const auto& cell=columnMajor[col*20+row];
   rowMajor.append(cell);table.append(cell.text);
  }
  const GreyView image{page.constBits(),page.width(),page.height(),int(page.bytesPerLine())};
  const QFontMetrics metrics(font());
  for(const auto order:{CopyOrder::PanelsAndTables,CopyOrder::TablesOnly}){
   RowEngine backend(order==CopyOrder::TablesOnly?columnMajor:rowMajor,metrics);
   auto original=backend.recognize({}).recognition;
   if(layout=="overlap")for(auto& word:original.words)word.rect.adjust(0,-13,0,13);
   const auto ordered=inPanelOrder(original,panels,image,order);
   QCOMPARE(copiedText(ordered).split('\n',Qt::SkipEmptyParts),across?table:columns);
  }
 }
 void aCodeStaysInItsColumn_data() {
  QTest::addColumn<QRect>("code");QTest::addColumn<QString>("before");
  QTest::newRow("right column")<<QRect(1100,1000,120,120)<<rightLine(25);
  QTest::newRow("left column")<<QRect(100,1000,120,120)<<leftLine(25);
  QTest::newRow("under the right column")<<QRect(1100,1960,30,30)<<QString();
  QTest::newRow("under the left column")<<QRect(100,1960,30,30)<<rightLine(0);
 }
 void aCodeStaysInItsColumn() {
  QFETCH(QRect,code);QFETCH(QString,before);
  auto result=read({2000,2000},columns(),true).result;QVERIFY(result.lineSides.isEmpty());
  // The sides go to the parent only with a code to place; here they come from the words.
  int word=0;for(const auto& line:result.text.split('\n')){
   if(line.isEmpty()){result.lineSides.append(TextResult::Sides{});continue;}
   const int last=word+int(line.count(' '));result.lineSides.append({result.words[word].rect.left(),result.words[last].rect.right()});word=last+1;
  }
  for(qsizetype i=result.lineSides.size()-2;i>=0;--i)if(result.lineSides[i]==TextResult::Sides{})result.lineSides[i]=result.lineSides[i+1];
  TextCode qr;qr.format="QRCode";qr.text="https://example.com/menu";qr.length=qr.text.size();qr.quad={code.topLeft(),code.topRight(),code.bottomRight(),code.bottomLeft()};result.codes={qr};
  textjob::Options options;options.words=true;options.languages={"eng"};TextResult decoded;
  QVERIFY(textjob::decodeResult(textjob::encodeResult(result,options),{2000,2000,2000,6000},options,decoded));QCOMPARE(decoded.lineSides,result.lineSides);
  auto lines=textjob::copyText(decoded).split('\n');lines.removeAll(QString());
  const auto at=lines.indexOf(qr.text);QVERIFY(at>0);QCOMPARE(lines.value(at+1),before);
  // In a text read across the page it goes where it always went: by its height alone.
  auto across=read({2000,2000},columns(),false).result;across.codes={qr};auto plain=across;
  across.lineSides=QList<TextResult::Sides>(across.lineTops.size(),{0,10});QCOMPARE(textjob::copyText(across),textjob::copyText(plain));
 }
 // #3020: every column of this table has three or more words, like text set in columns. Its lines, its shaded rows
 // or its framed heading show that it is read across, and wrapped cells inside ruled or shaded rows stay whole.
 // Two windows with a picture, a border or a gap between them have none of those.
 void aRuledTableIsReadAcross_data() {
  QTest::addColumn<QString>("look");QTest::addColumn<bool>("across");
  QTest::newRow("lines between the rows")<<"lines"<<true;
  QTest::newRow("lines around every cell")<<"grid"<<true;
  QTest::newRow("every other row shaded")<<"shaded"<<true;
  QTest::newRow("two lines in the left cells")<<"lines wrapped"<<true;
  QTest::newRow("two lines in every cell but the heading")<<"lines wrapped both"<<true;
  QTest::newRow("every other row shaded, two lines in every cell")<<"shaded wrapped both"<<true;
  QTest::newRow("vertically centred cells with lines")<<"lines valign"<<true;
  QTest::newRow("booktabs rules around the heading and foot")<<"booktabs"<<true;
  QTest::newRow("shaded heading with no lines in the body")<<"header"<<true;
  QTest::newRow("nothing between the columns")<<"plain"<<false;
  QTest::newRow("two lines on the left and nothing between")<<"plain wrapped"<<false;
  QTest::newRow("a few lines on the page")<<"few"<<false;
  QTest::newRow("a picture between two windows")<<"picture"<<false;
  QTest::newRow("a window with lines beside another")<<"window"<<false;
  QTest::newRow("windows with lines and a gap between them")<<"windows"<<false;
  QTest::newRow("touching windows with shaded headings")<<"touching windows"<<false;
  QTest::newRow("borderless tiled windows with shaded headings")<<"borderless windows"<<false;
  QTest::newRow("a slow change of shade")<<"gradient"<<false;
 }
 void aRuledTableIsReadAcross() {
  QFETCH(QString,look);QFETCH(bool,across);
  const bool wrapped=look.contains("wrapped")||look.contains("valign");
  const int pitch=wrapped?70:43,count=wrapped?26:40,end=9+count*pitch;
  QList<Cell> cells;QStringList cellOrder;
  for(int i=0;i<count;++i){
   const int y=20+i*pitch;
   const QString l1=i==5?QStringLiteral("write to jane.doe@example.com row %1").arg(i):QStringLiteral("the left cell of row %1").arg(i);
   const QString l2=QStringLiteral("and more of the cell %1").arg(i);
   const QString r1=i==10?QStringLiteral("call 555-010-0199 on row %1").arg(i):QStringLiteral("what the right one says %1").arg(i);
   const QString r2=QStringLiteral("and more on the right %1").arg(i);
   const int ry=look.contains("valign")?y+13:y;
   cells.append({60,y,l1});
   cells.append({1060,ry,r1});
   if(wrapped)cells.append({60,y+26,l2});
   if(look.contains("both")&&i>0)cells.append({1060,y+26,r2});
   cellOrder.append(l1);
   if(wrapped)cellOrder.append(l2);
   cellOrder.append(r1);
   if(look.contains("both")&&i>0)cellOrder.append(r2);
  }
  std::stable_sort(cells.begin(),cells.end(),[](const Cell& a,const Cell& b){return a.y<b.y;});
  QImage page(2000,2000,QImage::Format_Grayscale8);page.fill(255);
  const auto fill=[&](const QRect& r,int shade){for(int y=r.top();y<=r.bottom();++y)for(int x=r.left();x<=r.right();++x)page.scanLine(y)[x]=uchar(shade);};
  for(int i=0;i<count;++i){
   const int line=9+(i+1)*pitch;
   if(look.startsWith("lines")||look=="grid"||(look=="few"&&i%10==0))fill({40,line,1900,1},220);
   if(look.startsWith("shaded")&&i%2)fill({40,line-pitch,1900,pitch},246);
   if(look=="window"||look=="windows")fill({0,line,980,1},220);
   if(look=="windows")fill({1040,line,960,1},220);
  }
  if(look=="grid")for(const int x:{40,780,1940})fill({x,9,1,end-9},220);
  if(look=="booktabs"){fill({40,9,1900,1},180);fill({40,9+pitch,1900,1},180);fill({40,end,1900,1},180);}
  if(look=="header")fill({40,9,1900,pitch},235);
  if(look=="touching windows"){fill({0,9,980,pitch},235);fill({981,9,1019,pitch},235);fill({980,0,1,2000},180);}
  if(look=="borderless windows")fill({0,9,2000,pitch},235);
  if(look=="window")fill({980,0,1,2000},180);
  if(look=="windows")fill({980,0,60,2000},120);
  if(look=="picture")for(int y=0;y<2000;++y)for(int x=600;x<1000;++x)page.scanLine(y)[x]=uchar((x*7+y*13)%200);
  if(look=="gradient")for(int y=0;y<2000;++y)fill({0,y,2000,1},255-y/8);
  const auto now=read(page.size(),cells,true,-1,QStringLiteral("paddle"),page);
  const auto before=read(page.size(),cells,false,-1,QStringLiteral("paddle"),page);
  const auto lines=now.result.text.split('\n',Qt::SkipEmptyParts);
  QStringList rows,columns;
  for(const auto& cell:cells)rows.append(cell.text);
  for(const bool left:{true,false})for(const auto& cell:cells)if((cell.x==60)==left)columns.append(cell.text);
  const bool rowBanded=look.startsWith("lines")||look=="grid"||look.startsWith("shaded");
  QCOMPARE(lines,across?(rowBanded?cellOrder:rows):columns);
  // Row-banded tables measure gaps between bands consistently (no spurious blank lines after shorter right cells).
  if(across&&rowBanded)QCOMPARE(now.result.text,cellOrder.join('\n'));
  // Quick redact reads the same candidates, whatever the copied order is.
  QCOMPARE(plain(now.result.candidates),plain(before.result.candidates));
  const auto marked=marks(now);
  QCOMPARE(marked,marks(before));
  QCOMPARE(marked,(QStringList{"email: jane.doe@example.com","phone: 555-010-0199"}));
 }
 // #3098: the two are nearly the same shape. In a number, an O that the model found hardly likelier than a 0 is a 0.
 void anUncertainOInANumberIsAZero_data() {
  QTest::addColumn<QString>("read");QTest::addColumn<float>("letter");QTest::addColumn<float>("zero");QTest::addColumn<QString>("word");
  QTest::newRow("first in a number")<<"O08"<<0.503f<<0.489f<<"008";
  QTest::newRow("last in a number")<<"01O"<<0.521f<<0.475f<<"010";
  QTest::newRow("in a date")<<"2026-O1-08"<<0.6f<<0.35f<<"2026-01-08";
  QTest::newRow("an O the model is sure of")<<"O365"<<0.9f<<0.08f<<"O365";
  QTest::newRow("beside another letter")<<"RO08"<<0.503f<<0.489f<<"RO08";
  QTest::newRow("alone")<<"O"<<0.503f<<0.489f<<"O";
 }
 void anUncertainOInANumberIsAZero() {
  QFETCH(QString,read);QFETCH(float,letter);QFETCH(float,zero);QFETCH(QString,word);
  const QStringList vocab{"","0","1","2","3","5","6","8","O","R","-"};const int classes=int(vocab.size());
  // Each character over two steps, the first a weaker one, and a blank step after it; then the same as logits.
  for(const bool logits:{false,true}){
   std::vector<float> steps;
   for(const QChar c:read)for(const float strength:{0.5f,1.0f,0.0f}){
    std::vector<float> row(size_t(classes),0.0f);const int at=int(vocab.indexOf(QString(c)));
    if(strength==0)row[0]=0.99f;
    // The weaker step says the opposite: the stronger one decides.
    else if(c=='O'&&strength<1){row[size_t(at)]=0.3f;row[1]=letter<=2*zero?0.02f:0.25f;}
    else if(c=='O'){row[size_t(at)]=letter;row[1]=zero;}
    else row[size_t(at)]=0.98f*strength;
    // The model's probabilities add up to 1: the other characters share the rest.
    float rest=1;int others=0;for(const float v:row){rest-=v;others+=v==0;}for(float& v:row)if(v==0)v=rest/float(others);
    for(const float v:row)steps.push_back(logits?std::log(std::max(v,1e-6f)):v);
   }
   const int count=int(read.size())*3;
   const auto spans=paddle::tokensToCropSpans(paddle::decodeCtcGreedy(steps.data(),count,classes,vocab),count,count*8,count*8,count*8,0);
   const auto words=paddle::sliceSpanWords(spans,QRect(0,0,count*8,48),QSize(count*8,48),0,0);
   QCOMPARE(words.size(),1);QCOMPARE(words.first().text,word);
  }
 }
 // #3122: detection broke "Row 00148 column 000888" at its spaces, and "Row" read alone came out as "RoW".
 void thePiecesOfALineAreReadTogether() {
  const auto boxes=[](std::initializer_list<QRect> rects){QList<PaddleBox> list;for(const auto& r:rects)list.append({r,0.9f});paddle::sortReadingOrder(list);paddle::joinLinePieces(list);QList<QRect> out;for(const auto& b:list)out.append(b.rect);return out;};
  // Three pieces: the first two overlap, the third starts a space later. The next line is its own.
  QCOMPARE(boxes({{885,148,84,17},{967,149,56,15},{1028,147,188,18},{885,168,331,18}}),(QList<QRect>{{885,147,331,18},{885,168,331,18}}));
  // Two columns, two buttons, and a heading beside small print stay apart.
  const QList<QRect> apart{{8,10,330,18},{362,10,330,18}},buttons{{8,40,60,18},{78,40,60,18}},sizes{{8,80,120,40},{130,95,90,16}};
  for(const auto& row:{apart,buttons,sizes})QCOMPARE(boxes({row[0],row[1]}),row);
 }
 // #3116: of a page read in rows of tiles, only the lines that end above the next row are complete.
 void aLineThatReachesTheNextTilesWaits() {
  QList<PaddleBox> list;for(const auto& r:{QRect(400,190,100,20),QRect(10,100,300,20),QRect(10,186,300,20),QRect(10,150,300,20)})list.append({r,0.9f});
  QCOMPARE(paddle::sortReadingOrder(list,205),2);QCOMPARE(list[2].rect,QRect(10,186,300,20));QCOMPARE(list[3].rect,QRect(400,190,100,20));
  QCOMPARE(paddle::sortReadingOrder(list),4);
 }
 // #2876: a large page is searched for codes in tiles. A code on the edges of tiles or larger than one is found once, and
 // two equal ones side by side are two. After its time nothing more is searched.
 void codesOnALargePageAreFoundOnce() {
  QImage page(3000,2000,QImage::Format_Grayscale8);page.fill(255);QList<QPoint> written;
  const auto paint=[&](const QByteArray& text,int left,int top,int module){
   qr::Matrix code;QVERIFY(!qr::encode(text,code));for(int y=0;y<code.size*module;++y)for(int x=0;x<code.size*module;++x)if(code.dark(x/module,y/module))page.setPixel(left+x,top+y,qRgb(0,0,0));
   written.append({left+code.size*module/2,top+code.size*module/2});
  };
  paint("https://example.invalid/twice",300,60,4);paint("https://example.invalid/twice",460,60,4);paint("https://example.invalid/corner",900,900,8);paint("https://example.invalid/large",1500,500,48);
  const GreyView view{page.constBits(),page.width(),page.height(),int(page.bytesPerLine())};bool cut=true;
  const auto codes=readCodes(view,std::chrono::steady_clock::time_point::max(),cut);QVERIFY(!cut);QCOMPARE(codes.size(),4);
  for(const auto& point:written)QCOMPARE(std::count_if(codes.begin(),codes.end(),[&](const Code& c){return (c.centre()-point).manhattanLength()<20;}),1);
  QVERIFY(readCodes(view,std::chrono::steady_clock::now(),cut).isEmpty());QVERIFY(cut);
 }
 // #2876: ZXing works out a turned code's corners, and one can fall past the edge of the page. The contract refuses such a
 // result, and the text is lost with it.
 void cornersOfACodeStayOnThePage_data() {
  QTest::addColumn<QSize>("size");QTest::newRow("whole")<<QSize(601,601);QTest::newRow("in tiles")<<QSize(2501,1301);
 }
 void cornersOfACodeStayOnThePage() {
  QFETCH(QSize,size);qr::Matrix code;QVERIFY(!qr::encode("https://example.invalid/edge",code));int read=0;
  // The last two pixels of the code are cut off, as in a tight selection.
  for(int turn=5;turn<90;turn+=5){
   QImage page(size,QImage::Format_Grayscale8);page.fill(255);const double angle=turn*M_PI/180,side=code.size*6,half=side/2*(std::cos(angle)+std::sin(angle))-2;
   {QPainter painter(&page);painter.setRenderHint(QPainter::Antialiasing);painter.translate(size.width()-half,size.height()-half);painter.rotate(turn);painter.translate(-side/2,-side/2);
    for(int y=0;y<code.size;++y)for(int x=0;x<code.size;++x)if(code.dark(x,y))painter.fillRect(x*6,y*6,6,6,Qt::black);}
   bool cut=false;const auto codes=readCodes({page.constBits(),page.width(),page.height(),int(page.bytesPerLine())},std::chrono::steady_clock::time_point::max(),cut);
   read+=codes.size()==1;for(const auto& found:codes)for(const auto& corner:found.quad)QVERIFY2(corner.x()>=0&&corner.y()>=0&&corner.x()<=size.width()&&corner.y()<=size.height(),qPrintable(QStringLiteral("%1 degrees: %2,%3").arg(turn).arg(corner.x()).arg(corner.y())));
  }
  QVERIFY2(read>=12,qPrintable(QString::number(read)));
 }
 // #2876: two equal codes on their points, side by side at a slant: the boxes around them overlap, the codes do not.
 void equalCodesAtASlantAreTwo() {
  qr::Matrix code;QVERIFY(!qr::encode("https://example.invalid/slant",code));const int side=code.size*6;
  QImage page(2000,1500,QImage::Format_Grayscale8);page.fill(255);
  {QPainter painter(&page);painter.setRenderHint(QPainter::Antialiasing);painter.translate(600,400);painter.rotate(45);
   for(const int left:{0,side+48})for(int y=0;y<code.size;++y)for(int x=0;x<code.size;++x)if(code.dark(x,y))painter.fillRect(left+x*6,y*6,6,6,Qt::black);}
  bool cut=true;QCOMPARE(readCodes({page.constBits(),page.width(),page.height(),int(page.bytesPerLine())},std::chrono::steady_clock::time_point::max(),cut).size(),2);
  // A strip one pixel high has no half size.
  const QByteArray strip(2600000,char(255));cut=true;QVERIFY(readCodes({reinterpret_cast<const uint8_t*>(strip.constData()),2600000,1,2600000},std::chrono::steady_clock::time_point::max(),cut).isEmpty());QVERIFY(!cut);
 }
 // #2876: a search for codes that ran out of time costs no word of a second read, which Quick redact works with.
 void secondReadsStayWhenTheCodesAreCut() {
  JobResult job;job.truncated=true;Word first;first.text="first";first.rect=QRect(10,10,50,20);Word again=first;again.text="again";again.kept=false;again.reread=true;job.recognition.words={first,again};
  JobOptions options;options.candidates=true;const auto result=toTextResult(job,options);
  QVERIFY(result.truncated);QCOMPARE(result.candidates.size(),2);QCOMPARE(result.candidates.last().text,QStringLiteral("again"));
 }
};
QTEST_MAIN(TextOrder)
#include "test_text_order.moc"

#include "PlainLetters.h"
#include <QChar>
#include <QHash>
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace putgd::ocr {
namespace {
// Grey levels between a glyph and its background, below which its pixels prove nothing.
constexpr int minimumContrast=40;
// A column or row belongs to a glyph when its darkest pixel has this much of the glyph's own darkest (0..255).
constexpr int inkLevel=46;
// The palest pixel, of the word's contrast (0..255), that still joins two parts of a letter from the line above or below.
constexpr int joinLevel=23;
// How far two glyphs may differ in any square of 2x2 pixels, as the sum of its four differences (0..1020): 16% for a
// sign, 10% for a letter, whose accent can be a single pale pixel in small type.
constexpr int signDifference=163,letterDifference=102;

struct Glyph {
 QChar text;
 int word=0,symbol=0;
 int line=0;
 int width=0,height=0;
 int bottom=0;         // the row below it, from the row most glyphs of its line end on
 bool whole=false;     // every character of its word was told apart
 std::vector<uint8_t> ink;
};
bool plain(QChar c) {return c.unicode()>0x20&&c.unicode()<0x7f;}
// Chinese, Japanese and Korean text is left alone: strokes there look like plain signs.
bool eastAsian(QChar c) {
 switch(c.script()){
 case QChar::Script_Han:case QChar::Script_Hiragana:case QChar::Script_Katakana:case QChar::Script_Hangul:case QChar::Script_Bopomofo:return true;
 default:return (c.unicode()>=0x3000&&c.unicode()<=0x303f)||c.unicode()>=0xff00;
 }
}
// A sign the way people write it: on its own, or between two numbers ("1920×1080", "10–95"). Not the "0×" of a hexadecimal
// number, nor a dash inside a longer word such as an identifier.
bool writtenSign(const QString& word,int at) {
 static const QString signs=QStringLiteral("×−–±·→");
 if(!signs.contains(word[at]))return false;
 if(word.size()==1)return true;
 if(at==0||at+1==word.size()||!word[at-1].isDigit()||!word[at+1].isDigit())return false;
 if(word[at]==QChar(0x00d7))return word[at-1]!=QLatin1Char('0')||(at>1&&word[at-2].isDigit());
 if(word[at]!=QChar(0x2013)&&word[at]!=QChar(0x2212))return false;
 for(int i=0;i<word.size();++i)if(i!=at&&!word[i].isDigit())return false;
 return true;
}

// Greek has letters drawn exactly like plain ones, so a word is code only when plain letters and digits outnumber those of
// the other script. Latin letters need no such rule: an accent shows.
bool otherScript(const QString& word,QChar letter) {
 if(!letter.isLetter()||letter.script()==QChar::Script_Latin)return false;
 int other=0,ours=0;
 for(const QChar c:word){if(c.isLetter()&&c.script()==letter.script())++other;else if(plain(c)&&c.isLetterOrNumber())++ours;}
 return other>=ours;
}

// The rows from the middle of the gap to the line above a word to the middle of the gap to the line below it, and a little
// more, because a box can miss a part of its line. Boxes of close lines overlap: then it is the middle of what they share.
// What is outside belongs to another line.
struct Rows {int first=0,last=0;};
Rows ownRows(const Word& word,const QHash<int,QRect>& lines,int height) {
 Rows rows{0,height-1};const int middle=2*word.rect.y()+word.rect.height(),little=std::max(1,word.rect.height()/10);
 for(auto it=lines.cbegin();it!=lines.cend();++it){
  const QRect& line=it.value();
  if(it.key()==word.line||line.right()<word.rect.left()||line.left()>word.rect.right())continue;
  const int other=2*line.y()+line.height();
  if(middle-other>word.rect.height())rows.first=std::max(rows.first,(word.rect.top()+line.bottom()+2)/2-little);
  else if(other-middle>word.rect.height())rows.last=std::min(rows.last,(word.rect.bottom()+line.top())/2+little);
 }
 return rows;
}

// Cuts the glyphs of a word out of the picture and appends those whose character is certain: a letter that touches the
// next one, or stands where another was read, is left out.
void cutGlyphs(const Word& word,int index,const GreyView& image,const Rows& own,std::vector<Glyph>& out) {
 const int count=int(word.symbols.size());
 if(word.emoji||count==0||count!=word.text.size())return;
 for(const auto& symbol:word.symbols)if(symbol.length!=1)return;
 // The box can miss an accent, so the area goes on above and below it: a little, and further where no other line is.
 const int height=word.rect.height(),little=std::max(2,int(std::lround(height*0.2))),most=std::max(4,height/2);
 const int top=std::min(word.rect.top()-little,std::max(own.first,word.rect.top()-most)),bottom=std::max(word.rect.bottom()+little,std::min(own.last,word.rect.bottom()+most));
 const QRect area=QRect(QPoint(word.rect.left()-2,top),QPoint(word.rect.right()+2,bottom)).intersected(QRect(0,0,image.width,image.height));
 if(area.isEmpty())return;
 std::array<int,256> levels{};
 for(int y=area.top();y<=area.bottom();++y){const auto* row=image.row(y);for(int x=area.left();x<=area.right();++x)++levels[row[x]];}
 const int background=int(std::max_element(levels.begin(),levels.end())-levels.begin());
 int lowest=0,highest=255;while(!levels[size_t(lowest)])++lowest;while(!levels[size_t(highest)])--highest;
 const int contrast=std::max(background-lowest,highest-background);
 if(contrast<minimumContrast)return;
 // In a terminal the lines stand so close that the lowest and highest parts of their letters reach into the word's area.
 // Such a part goes on past the edge of the area. It is taken out, unless it touches something in the word's own rows,
 // where it can be joined to an accent. Ink that ends at the edge is no such part.
 enum:uint8_t {Unseen,Seen,Foreign};
 std::vector<uint8_t> marks(size_t(area.width())*size_t(area.height()),Unseen);
 const auto mark=[&](int x,int y)->uint8_t&{return marks[size_t(y-area.top())*size_t(area.width())+size_t(x-area.left())];};
 const auto ink=[&](int x,int y){return mark(x,y)==Foreign?0:std::abs(int(image.row(y)[x])-background)*255/contrast;};
 std::vector<QPoint> part;
 for(const int edge:{area.top(),area.bottom()}){
  const int past=edge==area.top()?edge-1:edge+1;
  if((edge>=own.first&&edge<=own.last)||past<0||past>=image.height)continue;
  for(int seed=area.left();seed<=area.right();++seed){
   if(mark(seed,edge)!=Unseen||ink(seed,edge)<=joinLevel||std::abs(int(image.row(past)[seed])-background)*255/contrast<=joinLevel)continue;
   bool joined=false;part.assign(1,QPoint(seed,edge));mark(seed,edge)=Seen;
   for(size_t i=0;i<part.size();++i)for(int y=std::max(area.top(),part[i].y()-1);y<=std::min(area.bottom(),part[i].y()+1);++y)for(int x=std::max(area.left(),part[i].x()-1);x<=std::min(area.right(),part[i].x()+1);++x){
    if(mark(x,y)!=Unseen||ink(x,y)<=joinLevel)continue;
    if(y>=own.first&&y<=own.last){joined=true;continue;}
    mark(x,y)=Seen;part.push_back(QPoint(x,y));
   }
   if(!joined)for(const auto& point:part)mark(point.x(),point.y())=Foreign;
  }
 }
 struct Run {int from=0,to=0;double centre()const{return (from+to)/2.0;}};  // to: the column after it
 std::vector<Run> runs;
 for(int x=area.left(),from=-1;x<=area.right()+1;++x){
  bool inked=false;
  if(x<=area.right())for(int y=area.top();y<=area.bottom()&&!inked;++y)inked=ink(x,y)>inkLevel;
  if(inked&&from<0)from=x;
  else if(!inked&&from>=0){runs.push_back({from,x});from=-1;}
 }
 if(runs.empty())return;
 // In a coloured word the accent of a dim letter can be too pale for the word but not for the letter, so each glyph is
 // measured again by its own darkest pixel, up to the middle of the gap to its neighbours.
 std::vector<int> darkest;
 const auto coarse=runs;
 for(size_t i=0;i<runs.size();++i){
  int most=0;
  for(int y=area.top();y<=area.bottom();++y)for(int x=coarse[i].from;x<coarse[i].to;++x)most=std::max(most,ink(x,y));
  darkest.push_back(most);
  const int left=i?(coarse[i-1].to+coarse[i].from)/2:area.left(),right=i+1<runs.size()?(coarse[i].to+coarse[i+1].from)/2:area.right()+1;
  for(int x=left;x<right;++x)for(int y=area.top();y<=area.bottom();++y)if(ink(x,y)*255>inkLevel*most){runs[i].from=std::min(runs[i].from,x);runs[i].to=std::max(runs[i].to,x+1);break;}
 }
 const bool whole=int(runs.size())==count;const size_t first=out.size();
 std::vector<double> centres;std::vector<int> run,used(runs.size(),0);std::vector<double> off;
 for(int i=0;i<count;++i){
  const auto& box=word.symbols[i].rect;const double centre=box.x()+box.width()/2.0;centres.push_back(centre);
  int nearest=i;
  if(!whole)nearest=int(std::min_element(runs.begin(),runs.end(),[&](const Run& a,const Run& b){return std::abs(a.centre()-centre)<std::abs(b.centre()-centre);})-runs.begin());
  run.push_back(nearest);++used[size_t(nearest)];off.push_back(runs[size_t(nearest)].centre()-centre);
 }
 // The model places all characters of a word a little to one side.
 double side=0;
 if(count>2){auto sorted=off;const auto middle=sorted.begin()+count/2;std::nth_element(sorted.begin(),middle,sorted.end());side=*middle;if(std::abs(side)>0.15*height)side=0;}
 for(int i=0;i<count;++i){
  double next=height;
  if(i>0)next=std::min(next,std::abs(centres[size_t(i)]-centres[size_t(i-1)]));
  if(i+1<count)next=std::min(next,std::abs(centres[size_t(i+1)]-centres[size_t(i)]));
  if(used[size_t(run[size_t(i)])]>1||std::abs(off[size_t(i)]-side)>std::max(1.0,std::min(0.18*height,0.35*next)))continue;
  const auto [from,to]=runs[size_t(run[size_t(i)])];
  const int most=darkest[size_t(run[size_t(i)])];int top=-1,bottom=-1;
  if(most*contrast<minimumContrast*255)continue;
  for(int y=area.top();y<=area.bottom();++y)for(int x=from;x<to;++x)if(ink(x,y)*255>inkLevel*most){if(top<0)top=y;bottom=y;}
  Glyph glyph;glyph.text=word.text[i];glyph.word=index;glyph.symbol=i;glyph.line=word.line;glyph.width=to-from;glyph.height=bottom-top+1;glyph.bottom=bottom+1;glyph.whole=whole;
  glyph.ink.reserve(size_t(glyph.width)*size_t(glyph.height));
  for(int y=top;y<=bottom;++y)for(int x=from;x<to;++x)glyph.ink.push_back(uint8_t(std::min(255,ink(x,y)*255/most)));
  out.push_back(std::move(glyph));
 }
 if(int(out.size()-first)<count)for(size_t i=first;i<out.size();++i)out[i].whole=false;
}

// Whether two glyphs of nearly the same size look the same, one of them moved by up to a pixel: every square of 2x2 pixels within `most`.
bool same(const Glyph& a,const Glyph& b,int most) {
 if(std::abs(a.bottom-b.bottom)>1)return false;
 const auto at=[](const Glyph& g,int x,int y){return x<0||y<0||x>=g.width||y>=g.height?0:int(g.ink[size_t(y)*size_t(g.width)+size_t(x)]);};
 const int width=std::max(a.width,b.width),height=std::max(a.height,b.height),up=a.height==b.height?0:1;
 for(int dy=-up;dy<=up;++dy)for(int dx=-1;dx<=1;++dx){
  bool close=true;
  for(int y=-2;y<=height&&close;++y)for(int x=-2;x<=width&&close;++x){
   int difference=0;
   for(int v=0;v<2;++v)for(int u=0;u<2;++u)difference+=at(a,x+u,y+v)-at(b,x+u-dx,y+v-dy);
   close=std::abs(difference)<=most;
  }
  if(close)return true;
 }
 return false;
}
}

int restorePlainLetters(QList<Word>& words,const GreyView& image,const std::function<bool()>& stopped,int* comparisons) {
 if(comparisons)*comparisons=0;
 // The Turkish "ı" stays as well: it has no accent to tell it by, and the model reads most of them as "1", which would be proof.
 const auto candidate=[](const Word& word,int i){const QChar c=word.text[i];return c.unicode()>0x7f&&c!=QChar(0x0131)&&!c.isSurrogate()&&!eastAsian(c)&&!writtenSign(word.text,i)&&!otherScript(word.text,c);};
 bool any=false;
 for(const auto& word:std::as_const(words)){for(int i=0;i<word.text.size()&&!any;++i)any=word.kept&&candidate(word,i);if(any)break;}
 if(!any||!image.valid())return 0;
 std::vector<Glyph> glyphs;QHash<int,QRect> lines;
 for(const auto& word:std::as_const(words))lines[word.line]|=word.rect;
 for(int i=0;i<words.size();++i){if(stopped&&stopped())return 0;if(words.at(i).kept)cutGlyphs(words.at(i),i,image,ownRows(words.at(i),lines,image.height),glyphs);}
 QHash<int,std::vector<int>> bottoms;
 for(const auto& glyph:glyphs)bottoms[glyph.line].push_back(glyph.bottom);
 // One or two glyphs don't show where their line ends, and only the height tells a dash from an underscore.
 std::erase_if(glyphs,[&](const Glyph& glyph){return bottoms[glyph.line].size()<3;});
 for(auto& line:bottoms)std::nth_element(line.begin(),line.begin()+qsizetype(line.size()/2),line.end());
 // How often the page has each character, also where it touches the next one and couldn't be cut out.
 QHash<QChar,int> written;for(const auto& word:std::as_const(words))if(word.kept)for(const QChar c:word.text)++written[c];
 // A screen draws most copies of a character equal to the last pixel, so each drawing is compared once, not every copy.
 struct Drawing {const Glyph* glyph=nullptr;int copies=0;QHash<QChar,int> read;};
 QHash<std::pair<int,int>,std::vector<const Glyph*>> sizes;QHash<std::pair<int,int>,std::vector<Drawing>> drawings;
 for(auto& glyph:glyphs){const auto& line=bottoms[glyph.line];glyph.bottom-=line[line.size()/2];sizes[{glyph.width,glyph.height}].push_back(&glyph);}
 for(auto it=sizes.begin();it!=sizes.end();++it){
  auto& list=drawings[it.key()];
  std::sort(it->begin(),it->end(),[](const Glyph* a,const Glyph* b){return a->bottom!=b->bottom?a->bottom<b->bottom:a->ink<b->ink;});
  for(const auto* glyph:*it){
   if(list.empty()||list.back().glyph->bottom!=glyph->bottom||list.back().glyph->ink!=glyph->ink)list.push_back({glyph,0,{}});
   ++list.back().copies;++list.back().read[glyph->text];
  }
 }
 struct Change {int word,symbol;QChar text;};
 std::vector<Change> changes;
 for(const auto& glyph:glyphs){
  if(!candidate(words.at(glyph.word),glyph.symbol))continue;
  if(stopped&&stopped())break;
  const bool letter=glyph.text.script()==QChar::Script_Latin;
  if(letter&&!glyph.whole)continue;
  QHash<QChar,int> alike;int all=0;  // the character itself is one reading of its shape
  for(int width=glyph.width-1;width<=glyph.width+1;++width)for(int height=glyph.height-1;height<=glyph.height+1;++height){
   const auto near=drawings.constFind({width,height});
   if(near!=drawings.cend())for(const auto& other:*near){
    if(comparisons)++*comparisons;
    if(!same(glyph,*other.glyph,letter?letterDifference:signDifference))continue;
    all+=other.copies;for(auto read=other.read.cbegin();read!=other.read.cend();++read)alike[read.key()]+=read.value();
   }
  }
  QChar best;int most=0;
  for(auto it=alike.cbegin();it!=alike.cend();++it)if(plain(it.key())&&(it.value()>most||(it.value()==most&&it.key()<best))){best=it.key();most=it.value();}
  // When the model misreads a real letter as a plain one elsewhere on the page, those copies match too. They must be the
  // usual shape of that plain character, and more than all other readings of the shape together.
  if(most<(letter?3:2)||most*2<=all||most*(letter?2:10)<written.value(best))continue;
  changes.push_back({glyph.word,glyph.symbol,best});
 }
 for(const auto& change:changes)words[change.word].text[change.symbol]=change.text;
 return int(changes.size());
}
}

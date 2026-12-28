#include "PlainLetters.h"
#include <QChar>
#include <QHash>
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace putgd::ocr {
namespace {
// Grey levels between a word's letters and its background, below which its pixels prove nothing.
constexpr int minimumContrast=40;
// A column or row belongs to a glyph when its darkest pixel has this much of the word's contrast (0..255).
constexpr int inkLevel=46;
// A glyph paler than this next to its word (0..255) is left out: the cut could miss its accent, which is paler still.
constexpr int palestGlyph=180;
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

// Cuts the glyphs of a word out of the picture and appends those whose character is certain: a letter that touches the
// next one, or stands where another was read, is left out.
void cutGlyphs(const Word& word,int index,const GreyView& image,std::vector<Glyph>& out) {
 const int count=int(word.symbols.size());
 if(word.emoji||count==0||count!=word.text.size())return;
 for(const auto& symbol:word.symbols)if(symbol.length!=1)return;
 const int height=word.rect.height(),more=std::max(2,int(std::lround(height*0.2)));  // the box can cut an accent off
 const QRect area=word.rect.adjusted(-2,-more,2,more).intersected(QRect(0,0,image.width,image.height));
 if(area.isEmpty())return;
 std::array<int,256> levels{};
 for(int y=area.top();y<=area.bottom();++y){const auto* row=image.row(y);for(int x=area.left();x<=area.right();++x)++levels[row[x]];}
 const int background=int(std::max_element(levels.begin(),levels.end())-levels.begin());
 int lowest=0,highest=255;while(!levels[size_t(lowest)])++lowest;while(!levels[size_t(highest)])--highest;
 const int contrast=std::max(background-lowest,highest-background);
 if(contrast<minimumContrast)return;
 const auto ink=[&](int x,int y){return std::abs(int(image.row(y)[x])-background)*255/contrast;};
 struct Run {int from=0,to=0;double centre()const{return (from+to)/2.0;}};  // to: the column after it
 std::vector<Run> runs;
 for(int x=area.left(),from=-1;x<=area.right()+1;++x){
  bool inked=false;
  if(x<=area.right())for(int y=area.top();y<=area.bottom()&&!inked;++y)inked=ink(x,y)>inkLevel;
  if(inked&&from<0)from=x;
  else if(!inked&&from>=0){runs.push_back({from,x});from=-1;}
 }
 if(runs.empty())return;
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
  int top=-1,bottom=-1,darkest=0;
  for(int y=area.top();y<=area.bottom();++y)for(int x=from;x<to;++x)darkest=std::max(darkest,ink(x,y));
  if(darkest<palestGlyph)continue;
  for(int y=area.top();y<=area.bottom();++y)for(int x=from;x<to;++x)if(ink(x,y)*255>inkLevel*darkest){if(top<0)top=y;bottom=y;}
  Glyph glyph;glyph.text=word.text[i];glyph.word=index;glyph.symbol=i;glyph.line=word.line;glyph.width=to-from;glyph.height=bottom-top+1;glyph.bottom=bottom+1;glyph.whole=whole;
  glyph.ink.reserve(size_t(glyph.width)*size_t(glyph.height));
  for(int y=top;y<=bottom;++y)for(int x=from;x<to;++x)glyph.ink.push_back(uint8_t(std::min(255,ink(x,y)*255/darkest)));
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

int restorePlainLetters(QList<Word>& words,const GreyView& image,const std::function<bool()>& stopped) {
 const auto candidate=[](const Word& word,int i){const QChar c=word.text[i];return c.unicode()>0x7f&&!c.isSurrogate()&&!eastAsian(c)&&!writtenSign(word.text,i)&&!otherScript(word.text,c);};
 bool any=false;
 for(const auto& word:std::as_const(words)){for(int i=0;i<word.text.size()&&!any;++i)any=word.kept&&candidate(word,i);if(any)break;}
 if(!any||!image.valid())return 0;
 std::vector<Glyph> glyphs;
 for(int i=0;i<words.size();++i){if(stopped&&stopped())return 0;if(words.at(i).kept)cutGlyphs(words.at(i),i,image,glyphs);}
 QHash<int,std::vector<int>> bottoms;
 for(const auto& glyph:glyphs)bottoms[glyph.line].push_back(glyph.bottom);
 // One or two glyphs don't show where their line ends, and only the height tells a dash from an underscore.
 std::erase_if(glyphs,[&](const Glyph& glyph){return bottoms[glyph.line].size()<3;});
 for(auto& line:bottoms)std::nth_element(line.begin(),line.begin()+qsizetype(line.size()/2),line.end());
 QHash<QChar,int> written;QHash<std::pair<int,int>,std::vector<const Glyph*>> sizes;
 for(auto& glyph:glyphs){const auto& line=bottoms[glyph.line];glyph.bottom-=line[line.size()/2];++written[glyph.text];sizes[{glyph.width,glyph.height}].push_back(&glyph);}
 struct Change {int word,symbol;QChar text;};
 std::vector<Change> changes;
 for(const auto& glyph:glyphs){
  if(!candidate(words.at(glyph.word),glyph.symbol))continue;
  if(stopped&&stopped())break;
  const bool letter=glyph.text.script()==QChar::Script_Latin;
  if(letter&&!glyph.whole)continue;
  QHash<QChar,int> alike;int all=1;  // the character itself is one reading of its shape
  for(int width=glyph.width-1;width<=glyph.width+1;++width)for(int height=glyph.height-1;height<=glyph.height+1;++height){
   const auto near=sizes.constFind({width,height});
   if(near!=sizes.cend())for(const auto* other:*near)if(other!=&glyph&&same(glyph,*other,letter?letterDifference:signDifference)){++alike[other->text];++all;}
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

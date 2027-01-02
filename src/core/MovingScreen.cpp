#include "MovingScreen.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>

namespace putgd::scroll {
namespace {
constexpr int step = 4;       // pixels between the ones looked at, both ways
constexpr int everyMs = 200;  // between two looks
constexpr int stillMs = 400;  // no frame for this long: the screen stood still
constexpr int columns = 12, rows = 8;
constexpr int levels = 2;           // brightness steps a pixel must change by
constexpr double tileShare = 0.01;  // of a tile's pixels, for the tile to have changed
// A video whose camera stands still or sits on a studio background changes
// only part of the screen from one look to the next. What says that it is
// large is how far apart those tiles are. Keep the stricter 20% tile share for
// the full-screen route (while still followed) so scattered widgets cannot span
// a 75% box.
constexpr double leastShare = 0.12, fullShare = 0.20;
// The box around them, as a share of the screen. While the tracker still
// follows the page (or after the opening window), a smaller video beside other
// content isn't what loses it, so only the fullBox route applies.
constexpr double largeBox = 0.25, fullBox = 0.75;
// How far the changed tiles of two frames in a row agree, as a correlation. Most
// frames of a video reach 0.7 to 0.98; on a page that scrolls too fast to follow
// most stay under 0.45.
constexpr double alike = 0.60;
constexpr int enoughLooks = 5;
constexpr int openingWindowLooks = 8;
constexpr int maxLostLooks = 8;
constexpr int maxQuietInRow = 1;
constexpr int maxBeatsPerRun = 2;

struct Tile {
  int64_t pixels = 0, changed = 0, a = 0, b = 0, aa = 0, bb = 0, ab = 0;
};
struct Change {
  int tiles = 0, box = 0;  // the changed tiles and the box around them
  double likeness = 0;     // of nothing to compare: a blank screen
};

Change compare(const std::vector<uint8_t>& was, const std::vector<uint8_t>& is, int w, int h) {
  std::array<Tile, columns * rows> tiles{};
  for (int y = 0; y < h; ++y) {
    const uint8_t* p = was.data() + size_t(y) * size_t(w);
    const uint8_t* q = is.data() + size_t(y) * size_t(w);
    for (int column = 0; column < columns; ++column) {
      Tile& tile = tiles[size_t(y * rows / h * columns + column)];
      const int from = column * w / columns, to = (column + 1) * w / columns;
      int changed = 0, a = 0, b = 0, aa = 0, bb = 0, ab = 0;
      for (int x = from; x < to; ++x) {
        const int u = p[x], v = q[x];
        changed += std::abs(u - v) > levels;
        a += u;
        b += v;
        aa += u * u;
        bb += v * v;
        ab += u * v;
      }
      tile.pixels += to - from;
      tile.changed += changed;
      tile.a += a;
      tile.b += b;
      tile.aa += aa;
      tile.bb += bb;
      tile.ab += ab;
    }
  }
  Change out;
  int x0 = columns, x1 = -1, y0 = rows, y1 = -1;
  double aa = 0, bb = 0, ab = 0;
  for (int i = 0; i < columns * rows; ++i) {
    const Tile& t = tiles[size_t(i)];
    if (double(t.changed) < std::max(1.0, tileShare * double(t.pixels))) continue;
    ++out.tiles;
    x0 = std::min(x0, i % columns);
    x1 = std::max(x1, i % columns);
    y0 = std::min(y0, i / columns);
    y1 = std::max(y1, i / columns);
    const double n = double(t.pixels), a = double(t.a), b = double(t.b);
    aa += double(t.aa) - a * a / n;
    bb += double(t.bb) - b * b / n;
    ab += double(t.ab) - a * b / n;
  }
  if (out.tiles > 0) out.box = (x1 - x0 + 1) * (y1 - y0 + 1);
  if (aa > 0 && bb > 0) out.likeness = ab / std::sqrt(aa * bb);
  return out;
}
}  // namespace

void MovingScreen::frame(const FrameView& frame, long long atMs, bool lost) {
  if (verdict_ != Verdict::Open) return;
  const int w = frame.width / step, h = frame.height / step;
  if (w < columns || h < rows) return;
  const bool first = look_.empty() || w != width_ || h != height_;
  const long long quiet = first ? 0 : atMs - frameAt_;
  frameAt_ = atMs;
  const auto resetRun = [&] { changes_ = alike_ = large_ = full_ = quiet_ = beats_ = 0; };
  now_.resize(size_t(w) * size_t(h));
  for (int y = 0; y < h; ++y) {
    const uint8_t* from = frame.row(y * step);
    uint8_t* to = now_.data() + size_t(y) * size_t(w);
    for (int x = 0; x < w; ++x, from += step * 4) to[x] = uint8_t((from[0] + 2 * from[1] + from[2]) / 4);
  }
  if (first || quiet > stillMs) {
    width_ = w;
    height_ = h;
    lookedAt_ = atMs;
    looks_ += quiet / everyMs;
    resetRun();
    look_ = before_ = now_;
    // Any quiet pause after Lost ends the decision so later slow scrolling
    // back cannot look like a video.
    if (!first && lost) verdict_ = Verdict::Unknown;
    return;
  }
  constexpr double all = columns * rows;
  if (const Change since = compare(before_, now_, w, h); since.tiles >= leastShare * all) {
    ++changes_;
    alike_ += since.likeness >= alike;
  }
  before_ = now_;
  if (atMs - lookedAt_ < everyMs) return;
  lookedAt_ = atMs;
  ++looks_;
  if (lost) {
    if (lostLooks_ == 0) lostEarly_ = looks_ <= openingWindowLooks;
    ++lostLooks_;
  } else {
    lostLooks_ = 0;
    lostEarly_ = false;
  }
  const Change change = compare(look_, now_, w, h);
  look_ = now_;
  if (change.tiles >= leastShare * all && change.box >= largeBox * all) {
    ++large_;
    quiet_ = 0;
    full_ = (change.tiles >= fullShare * all && change.box >= fullBox * all) ? full_ + 1 : 0;
  } else if (large_ > 0 && quiet_ < maxQuietInRow && beats_ < maxBeatsPerRun) {
    // Tolerate a brief still beat (up to 2 total per run) without wiping the
    // accumulated streak.
    ++quiet_;
    ++beats_;
    full_ = 0;
  } else {
    resetRun();
    if (lost) {
      verdict_ = Verdict::Unknown;
      return;
    }
  }
  const bool videoLike = changes_ > 0 && 2 * alike_ >= changes_;
  const bool lostOnVideo = lost && lostEarly_ && lostLooks_ <= maxLostLooks && large_ >= enoughLooks;
  if ((lostOnVideo || full_ >= enoughLooks) && videoLike) verdict_ = Verdict::Moving;
  else if (lost && (!lostEarly_ || lostLooks_ >= maxLostLooks)) verdict_ = Verdict::Unknown;
}

}  // namespace putgd::scroll

// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollFrame.h"
#include "ScrollStore.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>

namespace putgd::scroll {

// A see-through bar that stays on the screen (a page's blurred header, #3842)
// changes the text that passes under it, and only its labels are pinned: between
// them the page seems to change. What tells it from a video is where the change
// ends. A video's edge moves with the page, the bar's stays where it is on the
// screen. A row that changed was on either side of the bar's edge in the two
// frames, so each pair says between which two rows of the screen the edge lies,
// and for a bar all pairs agree on one place. Kept for each band and for the
// screen's top and bottom.
void ScrollTracker::watchVeils(const std::vector<uint8_t>& rows, long long curPos, int dp) {
  const int H = height_, B = int(bandLo_.size()) - 1;
  if (veils_.empty()) veils_.resize(size_t(B) * 2);
  // Rows without text that a change may go on behind (the space between two
  // lines), and rows of text that agree again before it is over.
  constexpr int kGap = 24, kAgain = 3;
  for (int k = 0; k < B; ++k)
    for (const int side : {0, 1}) {
      Veil& v = veils_[size_t(k) * 2 + size_t(side)];
      const auto state = [&](int i) { return rows[size_t(side ? H - 1 - i : i) * size_t(B) + size_t(k)]; };
      int inner = -1, agreed = 0;
      for (int i = 0; i < H; ++i) {
        const uint8_t s = state(i);
        if (s == 1) {
          inner = i;
          agreed = 0;
        } else if (inner >= 0 && ((agreed += s == 2) >= kAgain || i - inner > kGap)) {
          break;
        } else if (inner < 0 && i > H / 2) {
          break;
        }
      }
      // Text that keeps its look across every row the edge may be at: there is
      // no bar there (any more).
      if (v.fits > 0 && dp != 0) {
        const int step = std::abs(dp);
        const auto crossing = [&](int from, int what) {
          const int y = dp > 0 ? from : from + step;
          return from >= 0 && from + step < H && rows[size_t(y) * size_t(B) + size_t(k)] == what;
        };
        int same = 0, other = 0;
        for (int from = v.lo - step; from < v.lo; ++from) {
          same += crossing(from, 2);
          other += crossing(from, 1);
        }
        const auto gone = [&] { return same >= 2 * kAgain && same > other; };
        bool none = gone();
        for (int edge = v.lo; none && edge < v.hi; ++edge) {
          same += crossing(edge, 2) - crossing(edge - step, 2);
          other += crossing(edge, 1) - crossing(edge - step, 1);
          none = gone();
        }
        if (none) v = Veil{};
      }
      const int y = side ? H - 1 - inner : inner;
      v.innerFrom = inner < 0 ? -1 : std::min(y, y + dp);
      v.innerTo = inner < 0 ? H : std::max(y, y + dp);
      if (inner < 0 || dp == 0) continue;
      const int lo = std::min(y, y + dp) + 1, hi = std::max(y, y + dp);
      const int newLo = std::max(lo, v.lo), newHi = std::min(hi, v.hi);
      if (v.fits > 0 && newLo <= newHi) {
        v.lo = newLo;
        v.hi = newHi;
        v.minPos = std::min({v.minPos, curPos, curPos - dp});
        v.maxPos = std::max({v.maxPos, curPos, curPos - dp});
        ++v.fits;
        v.moved = false;
      } else if (!v.sure()) {
        // The change's edge moved: not a bar's. The next pair is held against
        // the place this one gives.
        const bool moved = v.fits > 0;
        v = Veil{lo, hi, std::min(curPos, curPos - dp), std::max(curPos, curPos - dp), 1, moved, v.innerFrom, v.innerTo};
      }
    }
  if (dp == 0) return;
  // A bar is wide and its edge straight: bands beside each other agree on one
  // place, those behind a label, which show nothing of it, between them. One
  // band by itself is a box on the page that scrolls or plays.
  constexpr int kBarBands = 3, kBarGap = 6;
  bars_.assign(size_t(B) * 2, Bar{});
  barKnown_.resize(size_t(B) * 2);
  for (const int side : {0, 1})
    for (int k = 0; k < B;) {
      const auto at = [&](int j) -> const Veil& { return veils_[size_t(j) * 2 + size_t(side)]; };
      const auto shows = [&](int j) { return at(j).fits > 0 && !at(j).moved; };
      if (!shows(k)) {
        ++k;
        continue;
      }
      Bar bar{at(k).lo, at(k).hi, false};
      int last = k, bands = 1, sure = at(k).sure();
      for (int j = k + 1; j < B && j - last <= kBarGap; ++j) {
        if (!shows(j)) continue;
        const int lo = std::max(bar.lo, at(j).lo), hi = std::min(bar.hi, at(j).hi);
        if (lo > hi) continue;
        bar.lo = lo;
        bar.hi = hi;
        last = j;
        ++bands;
        sure += at(j).sure();
      }
      bar.sure = sure >= kBarBands;
      // And it lies along the screen's edge.
      if (bands < kBarBands || (side ? 4 * bar.hi < 3 * H : 4 * bar.lo > H)) {
        k = last + 1;  // not from its next band: that finds chance groups in a video
        continue;
      }
      const bool fromStart = bar.sure && startFits(k, last, side, bar);
      for (int j = k; j <= last; ++j) {
        bars_[size_t(j) * 2 + size_t(side)] = bar;
        uint8_t& known = barKnown_[size_t(j) * 2 + size_t(side)];
        if (!bar.sure || known) continue;
        known = 1;
        // In the capture's first frames, the rows that came in from under it
        // until now were taken for the clear page, and so were those it
        // covered in the first one.
        if (bottom_ - top_ > H + H / 2) continue;
        const bool cameIn = (dp > 0) == (side == 1);
        long long from = top_, to = bottom_;
        if (side)
          from = (cameIn ? at(j).minPos : at(j).maxPos) + bar.lo;
        else
          to = (cameIn ? at(j).maxPos : at(j).minPos) + bar.hi;
        for (long long p = from; at(j).fits > 0 && p < to; ++p) doubt(p, j);
        if (fromStart) restoreStart(j, side, bar);
      }
      k = last + 1;
    }
}

// A band of a page row that was first seen under such a bar keeps what the
// image has only until a clear look at it.
void ScrollTracker::doubt(long long p, int k) {
  if (!store_->has(p)) return;
  uint64_t* again = &store_->again[size_t(p - store_->origin) * size_t(store_->words)];
  const int last = int(bandLo_.size()) - 2;
  for (int c = k ? bandLo_[size_t(k)] : 0; c < (k == last ? cells_ : bandLo_[size_t(k) + 1]); ++c)
    again[c >> 6] |= 1ull << (c & 63);
}

// How far the capture went from its first frame, towards what the bar at that
// side of the screen covers; 0 where that frame is not kept.
long long ScrollTracker::startWent(int side) const {
  return start_.pixels.empty() ? 0 : side ? start_.low - start_.pos : start_.high - start_.pos;
}

// Whether the frame the capture started with still shows the page the image has
// next to the rows restoreStart() would write in the bands k0 to k1: not where
// the page changed since, a step was placed wrong, or nothing is there to tell.
bool ScrollTracker::startFits(int k0, int k1, int side, const Bar& bar) const {
  constexpr int kBeside = 128;
  const long long went = startWent(side);
  if (went == 0) return false;
  const int P = opts_.cellPx, from = int(side ? bar.lo + went - kBarLine - kBeside : bar.hi + went + kBarLine);
  const int c0 = k0 ? bandLo_[size_t(k0)] : 0, c1 = bandLo_[size_t(k1) + 1];
  std::vector<uint8_t> saved(size_t(width_) * 4);
  int same = 0, other = 0;  // cells with writing in either
  for (int y = std::max(0, from); y < std::min(height_, from + kBeside); ++y) {
    const long long p = start_.pos + y;
    if (!store_->has(p) || !canvas_.readRow(p, saved.data())) continue;
    const uint8_t* was = &start_.pixels[size_t(y) * size_t(width_) * 4];
    for (int k = k0; k <= k1; ++k) {
      if (store_->isDyn(p, k)) continue;
      for (int c = std::max(c0, bandLo_[size_t(k)]); c < std::min(c1, bandLo_[size_t(k) + 1]); ++c) {
        if (store_->level(p, c) < 2) continue;
        bool writing = false, differs = false;
        for (int x = c * P * 4; x < std::min(width_, (c + 1) * P) * 4; ++x) {
          if (x % 4 == 3) continue;
          writing |= std::abs(was[x] - was[c * P * 4 + x % 4]) > 24 || std::abs(saved[size_t(x)] - saved[size_t(c * P * 4 + x % 4)]) > 24;
          differs |= std::abs(was[x] - saved[size_t(x)]) > 24;
        }
        if (writing) ++(differs ? other : same);
      }
    }
  }
  return same > 8 * other;
}

// The rows beside such a bar in the frame the capture started with go under it
// with the first steps. Until the bar was known, its blurred look and its line
// were written over what nothing had proved yet: a row only that frame showed
// clear, the plain inside of a picture. They are written from that frame again,
// but where the line may have been in it, a clear look still replaces that.
void ScrollTracker::restoreStart(int k, int side, const Bar& bar) {
  const long long went = startWent(side);
  const int B = int(bandLo_.size()) - 1, words = store_->words;
  std::vector<uint64_t> blocked, mask(static_cast<size_t>(words)), notClear(static_cast<size_t>(words));
  blockedWords(blocked);
  const long long from = side ? bar.lo + went - kBarLine : bar.lo, to = side ? bar.hi : bar.hi + went + kBarLine;
  for (int y = int(std::max(0LL, from)); y < std::min<long long>(height_, to); ++y) {
    const long long p = start_.pos + y;
    if (p < allowLo_ || p >= allowHi_ || !store_->has(p) || store_->isDyn(p, k)) continue;
    const bool onLine = side ? y >= bar.lo - kBarLine : y < bar.hi + kBarLine;
    const size_t at = size_t(p - store_->origin) * size_t(words);
    const size_t block = size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * size_t(words);
    std::fill(mask.begin(), mask.end(), 0);
    // Not the browser's scroll bar, whose handle was elsewhere then.
    for (int c = k ? bandLo_[size_t(k)] : 0;
         c < (k == B - 1 ? cells_ : bandLo_[size_t(k) + 1]) && (c + 3) * opts_.cellPx < width_; ++c)
      mask[size_t(c >> 6)] |= 1ull << (c & 63);
    // Nor what a later frame wrote where it was clear of the bar.
    const uint16_t* wrote = &start_.wrote[size_t(y) * size_t(cells_)];
    for (int w = 0; w < words; ++w)
      for (uint64_t bits = mask[size_t(w)]; bits; bits &= bits - 1) {
        const int row = wrote[size_t(w) * 64 + size_t(std::countr_zero(bits))];
        if (row != Start::kNever && (side ? row < bar.lo - kBarLine : row >= bar.hi + kBarLine)) mask[size_t(w)] ^= bits & -bits;
      }
    uint64_t any = 0;
    for (int w = 0; w < words; ++w) {
      mask[size_t(w)] &= ~(blocked[block + size_t(w)] | (start_.excluded.empty() ? 0 : start_.excluded[block + size_t(w)]));
      any |= mask[size_t(w)];
      // Only this band's values are the ones the image gets, and not the line's.
      notClear[size_t(w)] = onLine ? ~0ull : ~mask[size_t(w)];
      uint64_t& again = store_->again[at + size_t(w)];
      again = onLine ? again | mask[size_t(w)] : again & ~mask[size_t(w)];
    }
    if (!any) continue;
    const uint16_t* bands = &start_.bands[size_t(y) * size_t(B) * 2];
    writeCells(p, &start_.pixels[size_t(y) * size_t(width_) * 4], bands, bands + B, mask.data(), 2, notClear.data());
  }
}

// Whether a page row that changed between two rows of the screen, from <= to,
// did so as it went under such a bar or came out: the band's change ends at the
// bar's edge. One that goes on beyond it is the page's (a video that passes
// under the bar). While it is not sure that it
// is one, a change that fits waits (heldHits_), and the clear text saved before
// stays that long.
ScrollTracker::Veiled ScrollTracker::underVeil(int k, int from, int to) const {
  if (bars_.empty()) return Veiled::No;
  const auto beyond = [](const Veil& v, const Bar& bar, int side) { return side ? v.innerTo < bar.lo : v.innerFrom >= bar.hi; };
  const Bar &top = bars_[size_t(k) * 2], &bottom = bars_[size_t(k) * 2 + 1];
  if ((top.sure && from < top.lo && !beyond(veils_[size_t(k) * 2], top, 0)) ||
      (bottom.sure && to >= bottom.hi && !beyond(veils_[size_t(k) * 2 + 1], bottom, 1)))
    return Veiled::Yes;
  if (from == to) return Veiled::No;
  return (top.hi > 0 && !top.sure && from < top.hi) || (bottom.hi > 0 && !bottom.sure && to >= bottom.lo) ? Veiled::Perhaps
                                                                                                    : Veiled::No;
}

// The cells of a row of the screen that such a bar covers, by words; false for
// none.
bool ScrollTracker::veiledCells(int y, std::vector<uint64_t>& out) const {
  const int B = int(bandLo_.size()) - 1;
  bool any = false;
  for (int k = 0; k < B && !bars_.empty(); ++k) {
    const Bar &top = bars_[size_t(k) * 2], &bottom = bars_[size_t(k) * 2 + 1];
    if (!(top.sure && y < top.hi) && !(bottom.sure && y >= bottom.lo)) continue;
    if (!any) out.assign(size_t(store_->words), 0);
    any = true;
    for (int c = k ? bandLo_[size_t(k)] : 0; c < (k == B - 1 ? cells_ : bandLo_[size_t(k) + 1]); ++c)
      out[size_t(c >> 6)] |= 1ull << (c & 63);
  }
  return any;
}

// Keeps the frame the capture started with, for restoreStart(), while the
// capture is within a quarter of the screen of it.
void ScrollTracker::keepStart(const FrameView& f, const Signature& cur, bool first, long long pos) {
  if (first) {
    start_.pos = start_.low = start_.high = pos;
  } else {
    if (start_.pixels.empty()) return;
    start_.low = std::min(start_.low, pos);
    start_.high = std::max(start_.high, pos);
    if (start_.high - start_.low > height_ / 4) start_ = Start{};
    return;
  }
  const size_t B = bandLo_.size() - 1;
  start_.pixels.resize(size_t(height_) * size_t(width_) * 4);
  start_.bands.resize(size_t(height_) * B * 2);
  start_.excluded = exclWords_;
  start_.wrote.assign(size_t(height_) * size_t(cells_), Start::kNever);
  for (int y = 0; y < height_; ++y) {
    std::memcpy(&start_.pixels[size_t(y) * size_t(width_) * 4], f.row(y), size_t(width_) * 4);
    std::memcpy(&start_.bands[size_t(y) * B * 2], cur.bandRow(y), B * 2);
    std::memcpy(&start_.bands[size_t(y) * B * 2 + B], cur.bandTexRow(y), B * 2);
  }
}

}  // namespace putgd::scroll

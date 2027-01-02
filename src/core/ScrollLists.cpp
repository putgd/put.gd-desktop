// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollScores.h"
#include "ScrollStore.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace putgd::scroll {

namespace {
// out = 1 where a cell is the same in both rows: in brightness, and where neither shows
// anything, in colour (see plainSameColour).
void sameLanes(const uint16_t* a, const uint16_t* b, const uint16_t* ta, const uint16_t* tb, const uint32_t* ca,
               const uint32_t* cb, int n, unsigned tol, uint16_t* out) {
  int k = 0;
#if defined(__SSE2__)
  const __m128i t = _mm_set1_epi16(short(tol)), zero = _mm_setzero_si128(), colTol = _mm_set1_epi32(0xFF000000 | kPlainColourTol * 0x010101);
  const auto sameColours = [&](int at) {
    const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ca + at)), y = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cb + at));
    return _mm_cmpeq_epi32(_mm_subs_epu8(_mm_or_si128(_mm_subs_epu8(x, y), _mm_subs_epu8(y, x)), colTol), zero);
  };
  for (; k + 8 <= n; k += 8) {
    const __m128i plain = _mm_cmpeq_epi16(_mm_or_si128(ld(ta + k), ld(tb + k)), zero);
    __m128i same = le(absd(ld(a + k), ld(b + k)), t);
    if (_mm_movemask_epi8(plain)) same = _mm_and_si128(same, _mm_or_si128(_mm_packs_epi32(sameColours(k), sameColours(k + 4)), _mm_cmpeq_epi16(plain, zero)));
    st(out + k, _mm_srli_epi16(same, 15));
  }
#endif
  for (; k < n; ++k) out[k] = absDiff(a[k], b[k]) <= tol && ((ta[k] | tb[k]) || plainSameColour(ca[k], cb[k]));
}

// A frame whose cells agree less than this with the frame some rows further down
// is no list of alike rows. A panel beside the list may be nearly half of it.
constexpr double kRowsAlike = .4;
// Four lines near `y` that a list of rows `step` apart has copies of it on: two an
// odd number of rows away and two an even number, as rows come in two shades.
struct RowCopies {
  int row[4] = {}, n = 0;
  RowCopies(int h, int y, int step) {
    for (int odd : {1, 0}) {
      const int full = n + 2;
      for (int k = 2 - odd; k <= 4; k += 2)
        for (int z : {y - k * step, y + k * step})
          if (z >= 0 && z < h && n < full) row[n++] = z;
    }
  }
};
}  // namespace

// How far down the next copy of a row is, in a list whose rows look alike: the
// shortest step at which the frame is as much like itself as at any other, or
// nearly. 0 when there is none within a third of the frame, or the frame is no
// such list.
int ScrollTracker::rowStep(const Signature& sig, const uint16_t* closed) const {
  // Asked more than once about a frame.
  const size_t blocks = size_t(blockRowCount_) * size_t(sig.cells);
  if (rowStepOf_ != &sig || !std::equal(closed, closed + blocks, rowStepClosed_.begin(), rowStepClosed_.end())) {
    rowStep_ = findRowStep(sig, closed);
    rowStepClosed_.assign(closed, closed + blocks);
    rowStepOf_ = &sig;
  }
  return rowStep_;
}

int ScrollTracker::findRowStep(const Signature& sig, const uint16_t* closed) const {
  const int H = sig.h, C = sig.cells;
  const auto block = [&](int y) { return size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * size_t(C); };
  std::vector<uint16_t> open(size_t(blockRowCount_) * size_t(C));
  std::transform(closed, closed + open.size(), open.begin(), [](uint16_t c) { return uint16_t(c ? 0 : 1); });
  // How much of the frame looks like the frame `s` lines on: in all lines, or in
  // the best two thirds of them.
  struct Line {
    unsigned agree, inf;
  };
  std::vector<Line> lines;
  const auto alike = [&](int s, bool best) {
    lines.clear();
    unsigned all = 0, agree = 0, inf = 0;
    for (int y : anchors_) {
      if (y + s >= H) continue;
      Line l{0, 0};
      lanes(sig.cellRow(y) + cellLo_, sig.cellRow(y + s) + cellLo_, sig.cellTexRow(y) + cellLo_,
            sig.cellTexRow(y + s) + cellLo_, &open[block(y) + size_t(cellLo_)], &open[block(y + s) + size_t(cellLo_)],
            cellHi_ - cellLo_, unsigned(opts_.cellTolerance), l.agree, l.inf);
      if (!l.inf) continue;
      lines.push_back(l);
      all += l.inf;
    }
    if (best)
      std::sort(lines.begin(), lines.end(), [](const Line& a, const Line& b) { return a.agree * b.inf > b.agree * a.inf; });
    for (const Line& l : lines) {
      if (best && 3 * inf >= 2 * all) break;
      agree += l.agree;
      inf += l.inf;
    }
    return inf >= unsigned(2 * opts_.minEvidenceRows) ? double(agree) / inf : 0.0;
  };
  std::vector<double> like(size_t(H / 3 + 2), 0.0);
  for (int s = kSamePlaceRows; 3 * s <= H; ++s) like[size_t(s)] = alike(s, false);
  const double most = *std::max_element(like.begin(), like.end());
  if (most < kRowsAlike) return 0;
  int step = kSamePlaceRows;
  while (3 * step <= H && !(like[size_t(step)] >= most - kRepeatMargin && like[size_t(step)] >= like[size_t(step) + 1])) ++step;
  if (3 * step > H) return 0;
  // In a short list the lit row is in many of the pairs, but in fewer of them at a
  // step of some rows too many. In its best lines the list then fits nearly as well
  // at the right one, which a wrong one is far from.
  const double enough = std::max(kRowsAlike, alike(step, true) - 3 * kRepeatMargin);
  for (int rows = 6; rows > 1; --rows)
    if (step % rows == 0 && step / rows >= kSamePlaceRows && alike(step / rows, true) >= enough) return step / rows;
  return step;
}

bool ScrollTracker::sameCell(const Signature& a, int y, const Signature& b, int z, int c) const {
  return absDiff(a.cellRow(y)[c], b.cellRow(z)[c]) <= unsigned(opts_.cellTolerance) &&
         ((a.cellTexRow(y)[c] | b.cellTexRow(z)[c]) || plainSameColour(a.sampleRow(y)[c], b.sampleRow(z)[c]));
}

// What stands in front of a list or beside it says nothing about whether the list
// moved, and it kept a list that repeats from looking like one (#3588). Both of
// these close its cells for that check.
//
// A row stands in front where most of its cells differ from copies of the row that
// are like each other: the lit row under the pointer.
void ScrollTracker::closeRowInFront(const Signature& sig, std::vector<uint16_t>& closed, int step) const {
  const int H = sig.h, C = sig.cells;
  // The first and the last line of a block say whether such a row reaches into it,
  // and 64 cells or a few more whether most of the line is different.
  const int every = std::max(1, (cellHi_ - cellLo_) / 64);
  for (int r = 0; r < blockRowCount_; ++r) {
    uint16_t* pin = &closed[size_t(r) * size_t(C)];
    bool front = false;
    for (int y : {r * opts_.blockRows, std::min((r + 1) * opts_.blockRows, H) - 1}) {
      if (front) break;
      const RowCopies copies(H, y, step);
      int lit = 0, open = 0, all = 0;
      // Until those left can't make it most of them.
      for (int c = cellLo_; c < cellHi_ && 2 * lit + (cellHi_ - c - 1) / every + 1 > open; c += every) {
        ++all;
        if (pin[c]) continue;
        ++open;
        // How many look like this line, and like each copy, themselves included.
        int own = 1, alike[4] = {1, 1, 1, 1};
        for (int i = 0; i < copies.n; ++i) own += sameCell(sig, y, sig, copies.row[i], c);
        if (own >= copies.n) continue;
        for (int i = 0; i < copies.n; ++i) {
          for (int k = 0; k < i; ++k)
            if (sameCell(sig, copies.row[k], sig, copies.row[i], c)) ++alike[k], ++alike[i];
        }
        lit += *std::max_element(alike, alike + 4) > own;
      }
      front |= 2 * lit > open && 4 * open >= all;
    }
    if (front) std::fill_n(pin, C, uint16_t(1));
  }
}

// Leaves the lit row under the pointer out of the comparison of two frames: where it
// is now and where it was. Those rows disagree at the step a list moved by, while a
// step too many leaves them out of the overlap and fits better (#3650). False unless
// one row stands in front in each frame, and one pointer can be on both: a row that
// moves with the page belongs to it.
bool ScrollTracker::leaveOutRowInFront(const Signature& cur, const Signature& ref) {
  const int C = cur.cells;
  const int step = rowStep(cur, closed16_.data());
  if (!step) return false;
  int first[2] = {-1, -1}, last[2] = {-1, -1};
  std::vector<uint8_t> front[2];
  for (int k : {0, 1}) {
    std::vector<uint16_t> closed = closed16_;
    for (size_t i = 0; k && i < closed.size(); ++i) closed[i] = uint16_t(closed[i] | exclRef_[i]);
    const std::vector<uint16_t> before = closed;
    closeRowInFront(k ? ref : cur, closed, step);
    front[k].assign(size_t(blockRowCount_), 0);
    for (int r = 0; r < blockRowCount_; ++r) {
      const size_t at = size_t(r) * size_t(C);
      if (std::equal(&before[at], &before[at] + C, &closed[at])) continue;
      front[k][size_t(r)] = 1;
      if (first[k] < 0) first[k] = r;
      last[k] = r;
    }
    if (first[k] < 0 || (last[k] - first[k] - 1) * opts_.blockRows >= step) return false;
  }
  if (first[0] > last[1] || first[1] > last[0]) return false;
  front_[0] = std::move(front[0]);
  front_[1] = std::move(front[1]);
  leaveOutFront(cur, ref);
  return true;
}

void ScrollTracker::leaveOutFront(const Signature& cur, const Signature& ref) {
  const int B = cur.bands, C = cur.cells;
  for (int y = 0; y < cur.h; ++y) {
    if (inFront(cur, y)) {
      std::fill_n(&bandIncl_[size_t(y) * B], B, uint16_t(0));
      std::fill_n(&cellIncl_[size_t(y) * C], C, uint16_t(0));
    }
    if (inFront(ref, y)) {
      std::fill_n(&refBandIncl_[size_t(y) * B], B, uint16_t(0));
      std::fill_n(&refCellIncl_[size_t(y) * C], C, uint16_t(0));
    }
  }
}

// A cell stands beside the list, as in a side panel, where nothing changed since
// `other` and nothing repeats. Such cells may not be most of the frame.
void ScrollTracker::closeBesideList(const Signature& sig, const Signature& other, std::vector<uint16_t>& closed,
                                    int step) const {
  const int H = sig.h, C = sig.cells;
  const auto block = [&](int y) { return size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * size_t(C); };
  const size_t lo = size_t(cellLo_), hi = size_t(cellHi_);
  std::vector<uint16_t> still(closed.size(), 1), alone(closed.size(), 0), same(size_t(C), 0), repeats = same;
  const auto compare = [&](int y, const Signature& in, int z) {
    sameLanes(sig.cellRow(y) + lo, in.cellRow(z) + lo, sig.cellTexRow(y) + lo, in.cellTexRow(z) + lo, sig.sampleRow(y) + lo,
              in.sampleRow(z) + lo, int(hi - lo), unsigned(opts_.cellTolerance), same.data() + lo);
  };
  for (int y = 0; y < H; ++y) {
    uint16_t *stands = &still[block(y)], *single = &alone[block(y)];
    if (std::none_of(stands + lo, stands + hi, [](uint16_t v) { return v != 0; })) continue;
    compare(y, other, y);
    for (size_t c = lo; c < hi; ++c) stands[c] &= same[c];
    const RowCopies copies(H, y, step);
    std::fill(repeats.begin(), repeats.end(), uint16_t(0));
    for (int i = 0; i < copies.n; ++i) {
      compare(y, sig, copies.row[i]);
      for (size_t c = lo; c < hi; ++c) repeats[c] |= same[c];
    }
    for (size_t c = lo; c < hi; ++c) single[c] = uint16_t(single[c] | (repeats[c] ^ 1));
  }
  unsigned left = 0, asked = 0;
  for (int y = 0; y < H; ++y)
    for (int c = cellLo_; c < cellHi_; ++c) {
      const size_t at = block(y) + size_t(c);
      if (!closed[at] && sig.cellTexRow(y)[c]) ++(alone[at] && still[at] ? left : asked);
    }
  if (left > asked) return;
  for (size_t i = 0; i < closed.size(); ++i)
    if (alone[i] && still[i]) closed[i] = 1;
}

// Whether what changed since `ref` is what a list looks like that moved by whole
// rows: in those cells `cur` shows what `ref` has some rows further up or down.
// A video, or a table whose numbers change, doesn't.
bool ScrollTracker::movedByRows(const Signature& cur, const Signature& ref, const std::vector<uint16_t>& curClosed,
                                const std::vector<uint16_t>& refClosed, int step) const {
  const int H = cur.h, C = cur.cells;
  const auto pins = [&](const std::vector<uint16_t>& closed, int y) {
    return &closed[size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * size_t(C)];
  };
  const auto alike = [&](int y, int z, int c) {
    return absDiff(cur.cellRow(y)[c], ref.cellRow(z)[c]) <= unsigned(opts_.cellTolerance);
  };
  std::vector<std::pair<int, int>> changed;
  for (int y = 0; y < H; ++y) {
    const uint16_t *pin = pins(curClosed, y), *was = pins(refClosed, y);
    for (int c = cellLo_; c < cellHi_; ++c)
      if (!pin[c] && !was[c] && (cur.cellTexRow(y)[c] | ref.cellTexRow(y)[c]) && !alike(y, y, c)) changed.emplace_back(y, c);
  }
  // A few thousand of them are enough. A third of them has to be on screen in both.
  const size_t every = std::max<size_t>(1, changed.size() / 4096), all = (changed.size() + every - 1) / every;
  for (int d = step; d < H; d += step)
    for (int shift : {d, -d}) {
      size_t on = 0, fit = 0;
      for (size_t i = 0; i < changed.size(); i += every) {
        const auto [y, c] = changed[i];
        if (y + shift < 0 || y + shift >= H || pins(refClosed, y + shift)[c]) continue;
        ++on;
        fit += alike(y, y + shift, c);
      }
      if (3 * on >= all && on >= size_t(opts_.minEvidenceRows) && 10 * fit >= 8 * on) return true;
    }
  return false;
}

int ScrollTracker::repeatingRowStep(const Signature& cur) const {
  const int H = cur.h, B = cur.bands;
  bool maybeList = (rowStepOf_ == &cur && rowStep_ > 0);
  if (!maybeList) {
    std::vector<uint16_t> open(size_t(blockRowCount_) * size_t(B));
    for (size_t i = 0; i < open.size(); ++i) open[i] = uint16_t(bandPinned16_[i] ? 0 : 1);
    const unsigned btol = unsigned(bandTol_);
    for (int s = kSamePlaceRows; 3 * s <= H && !maybeList; ++s) {
      unsigned ag = 0, inf = 0;
      for (size_t ai = 0; ai < anchors_.size(); ai += 2) {
        const int y = anchors_[ai];
        if (y + s >= H) continue;
        const size_t ba = size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * size_t(B);
        const size_t bb = size_t(std::min((y + s) / opts_.blockRows, blockRowCount_ - 1)) * size_t(B);
        lanes(cur.bandRow(y), cur.bandRow(y + s), cur.bandTexRow(y), cur.bandTexRow(y + s), &open[ba], &open[bb], B,
              btol, ag, inf);
      }
      if (inf >= unsigned(opts_.minEvidenceRows) && double(ag) >= kRowsAlike * double(inf)) maybeList = true;
    }
  }
  return maybeList ? rowStep(cur, closed16_.data()) : 0;
}

// Scores `off` on non-repeating cells that tell rows apart (plus genuine
// non-subpixel mismatches on repeating cells). When `moving` is set, only its
// moving tiles vote (#3510); otherwise the whole unpinned voting overlap votes
// and <=1 px (<=2 px on scaled rows) vertical blends are skipped (#2822).
ScrollTracker::DistinctiveScore ScrollTracker::scoreDistinctive(const Signature& cur, const Signature& ref, int off,
                                                                int step, const std::vector<uint8_t>* moving,
                                                                std::vector<uint8_t>* curRep,
                                                                std::vector<uint8_t>* refRep) const {
  const int H = cur.h, C = cur.cells, B = cur.bands;
  const unsigned tol = unsigned(opts_.cellTolerance);
  const int shiftMax = step >= 64 ? 2 : 1;
  const bool sameRef = (&ref == last_.get());
  const long long refPos = sameRef ? lastPos_ : prevPos_;
  const auto block = [&](int y) { return size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * size_t(C); };
  const auto refBlocked = [&](int y, int col) {
    const size_t at = block(y) + size_t(col);
    return sameRef ? ((closed_[at] | ghost_[at] | exclRef_[at]) != 0) : (closed16_[at] != 0);
  };
  const auto repeatsIn = [&](const Signature& sig, int yy, int col, int band, long long sigPos, bool isRef,
                             std::vector<uint8_t>* cache) {
    const size_t idx = size_t(yy) * size_t(C) + size_t(col);
    if (cache && (*cache)[idx]) return (*cache)[idx] == 2;
    int chk = 0, mat = 0;
    for (int m : {1, 2})
      for (int zz : {yy - m * step, yy + m * step}) {
        if (zz < 0 || zz >= H) continue;
        if (isRef ? refBlocked(zz, col) : (closed16_[block(zz) + size_t(col)] != 0)) continue;
        if (hasDyn_ && store_->has(sigPos + zz) && store_->dynRow(sigPos + zz)[band]) continue;
        ++chk;
        mat += absDiff(sig.cellRow(yy)[col], sig.cellRow(zz)[col]) <= tol;
      }
    const bool rep = chk > 0 && mat * 2 >= chk;
    if (cache) (*cache)[idx] = rep ? 2 : 1;
    return rep;
  };
  const auto between = [&](unsigned v, unsigned a, unsigned b) {
    return v + tol >= std::min(a, b) && v <= std::max(a, b) + tol;
  };
  DistinctiveScore s;
  const int y0 = std::max(0, -off), y1 = std::min(H, H - off);
  int lastTile = -1;
  for (int y = y0; y < y1; y += 2) {
    const int yr = y + off;
    const size_t tr = size_t(y / kTileRows) * size_t(B);
    const uint16_t* pc = &closed16_[block(y)];
    const uint16_t* ic = &cellIncl_[size_t(y) * size_t(C)];
    const uint16_t* ir = &refCellIncl_[size_t(yr) * size_t(C)];
    bool rowAgree = false;
    for (int k = 0; k < B; ++k) {
      if (moving && (tr + size_t(k) >= moving->size() || (*moving)[tr + size_t(k)] != 1)) continue;
      for (int col = cur.bandLo[size_t(k)]; col < cur.bandLo[size_t(k) + 1]; ++col) {
        if (pc[col] || refBlocked(yr, col) || !ic[col] || !ir[col]) continue;
        if (!(cur.cellTexRow(y)[col] | ref.cellTexRow(yr)[col])) continue;
        const unsigned a = cur.cellRow(y)[col], b = ref.cellRow(yr)[col];
        const bool ag = absDiff(a, b) <= tol;
        const bool rep = repeatsIn(cur, y, col, k, refPos + off, false, curRep) &&
                         repeatsIn(ref, yr, col, k, refPos, true, refRep);
        if (rep && ag) continue;
        if (!ag && !moving) {
          bool subpixel = false;
          for (int s = 1; s <= shiftMax && !subpixel; ++s)
            subpixel = (yr >= s && between(a, b, ref.cellRow(yr - s)[col])) ||
                       (yr + s < H && between(a, b, ref.cellRow(yr + s)[col])) ||
                       (y >= s && between(b, a, cur.cellRow(y - s)[col])) ||
                       (y + s < H && between(b, a, cur.cellRow(y + s)[col]));
          if (subpixel) continue;
        }
        ++s.inf;
        s.agree += ag;
        rowAgree |= ag;
      }
    }
    if (rowAgree) {
      if (s.firstY < 0) s.firstY = y;
      s.lastY = y;
      if (y / kTileRows != lastTile) {
        ++s.tileRows;
        lastTile = y / kTileRows;
      }
    }
  }
  return s;
}

bool ScrollTracker::lacksDistinctiveRows(const Signature& cur, const Signature& ref, const Candidate& c) const {
  if (std::abs(c.d) < kSamePlaceRows || std::abs(c.d) >= cur.h) return false;
  const int step = repeatingRowStep(cur);
  if (step <= 0) return false;
  const DistinctiveScore s = scoreDistinctive(cur, ref, c.d, step, &c.moving, nullptr, nullptr);
  return s.agree < 4u || s.agree * 4u < s.inf * 3u;
}

// True when repeating rows have distinctive cells that agree at `d` across
// multiple periods while `0`, rivals, and row-multiples disagree (#2822).
bool ScrollTracker::distinctiveStep(const Signature& cur, const Signature& ref, int d,
                                    const std::vector<Candidate>* cands) const {
  const int H = cur.h;
  if (d == 0 || std::abs(d) >= H) return false;
  const int step = repeatingRowStep(cur);
  if (step <= 0 || H - std::abs(d) < std::max(sliverRows(opts_, H), 2 * step)) return false;
  std::vector<uint8_t> curRep(hasDyn_ ? 0 : size_t(H) * size_t(cur.cells), 0);
  std::vector<uint8_t> refRep(size_t(H) * size_t(ref.cells), 0);
  std::vector<uint8_t>* curCache = hasDyn_ ? nullptr : &curRep;
  const DistinctiveScore own = scoreDistinctive(cur, ref, d, step, nullptr, curCache, &refRep);
  if (own.agree < 16u || own.agree * 100u < own.inf * 88u || own.tileRows < 4 || own.lastY - own.firstY < 2 * step)
    return false;
  const DistinctiveScore still = scoreDistinctive(cur, ref, 0, step, nullptr, curCache, &refRep);
  if (still.inf == 0 || still.agree * 4u >= still.inf * 3u) return false;
  if (cands) {
    for (const Candidate& c : *cands) {
      if ((!c.accepted && c.bandsKept < opts_.acceptBandsWithCells) || std::abs(c.d - d) < kSamePlaceRows) continue;
      const DistinctiveScore rival = scoreDistinctive(cur, ref, c.d, step, nullptr, curCache, &refRep);
      if (rival.inf == 0 ? (H - std::abs(c.d) >= 2 * step) : (rival.agree * 4u >= rival.inf * 3u)) return false;
    }
  }
  const int unit = (step % 2 == 0 && step / 2 >= kSamePlaceRows) ? step / 2 : step;
  for (int sign : {-1, 1})
    for (int off = d + sign * unit; H - std::abs(off) >= opts_.minOverlapRows; off += sign * unit) {
      if (off == 0) continue;
      const DistinctiveScore rival = scoreDistinctive(cur, ref, off, step, nullptr, curCache, &refRep);
      if (rival.inf >= 4u && rival.agree * 4u >= rival.inf * 3u) return false;
    }
  return true;
}

}  // namespace putgd::scroll

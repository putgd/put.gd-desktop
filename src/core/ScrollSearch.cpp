// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollScores.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <tuple>
#include <utility>

namespace putgd::scroll {

namespace {

// Peaks and fine candidates kept beyond the usual few when they are about as
// good as the best (content that repeats), at most this many, within this
// share of the best.
constexpr size_t kSimilarMax = 16;
constexpr double kSimilarShare = 0.02;

// Offsets the quick look by cells looks at more closely, and those it lists
// (searchByCells).
constexpr size_t kCellLooks = 32;
constexpr size_t kCellPeaks = 3;

}  // namespace

// The coarse look at a candidate: the share of agreeing bands over every
// 16th row of the overlap, the first quarter of them (every 64th) before it
// is given up.
double ScrollTracker::coarseShare(const Signature& cur, const Signature& ref, int d, double abortBelow,
                                  const std::vector<uint16_t>& incl) const {
  const int H = cur.h, B = cur.bands;
  const unsigned tol = unsigned(bandTol_);
  unsigned agree = 0, inf = 0;
  int used = 0;
  for (int y : anchors_) {
    if (y + d < 0 || y + d >= H) continue;
    lanes(cur.bandRow(y), ref.bandRow(y + d), cur.bandTexRow(y), ref.bandTexRow(y + d), &incl[size_t(y) * B],
          &refBandIncl_[size_t(y + d) * B], B, tol, agree, inf);
    ++used;
    if ((used == 8 || used == 24) && inf >= 24 && double(agree) / inf < abortBelow) break;
    if (used == 64) break;
  }
  return inf >= 16 ? double(agree) / inf : 0.0;
}

// Every offset that keeps more than a sliver of overlap, coarse first, then
// the local best of each basin on every row, then cells.
std::vector<ScrollTracker::Candidate> ScrollTracker::searchPair(const Signature& cur, const Signature& ref,
                                                                 int expected, double floorOverride) const {
  std::vector<Candidate> out;
  searchPass(cur, ref, expected, bandIncl_, out, floorOverride);
  // A second layer: when the best candidate leaves much of the frame neither
  // moving with it nor standing still, something else moved too (the page
  // under a dense inner box, or the box over a sparse page). Its tiles are
  // left out of a second coarse look, so the other layer is found, and the
  // decision chooses between them.
  int first = -1;
  for (size_t i = 0; i < out.size(); ++i)
    if (out[i].accepted && (first < 0 || out[i].cells > out[size_t(first)].cells)) first = int(i);
  if (first < 0 || out[size_t(first)].other < opts_.secondLayer) return out;
  const int B = cur.bands, H = cur.h;
  std::vector<uint16_t> masked = bandIncl_;
  const std::vector<uint8_t>& m = out[size_t(first)].moving;
  for (int y = 0; y < H; ++y)
    for (int k = 0; k < B; ++k)
      if (m[size_t(y / kTileRows) * B + k] == 1) masked[size_t(y) * B + k] = 0;
  searchPass(cur, ref, expected, masked, out, floorOverride);
  return out;
}

// Whether an offset explains a tile: nearly every cell compared in it agrees.
bool ScrollTracker::explains(unsigned agree, unsigned inf) const {
  return inf >= kTileCells && agree >= opts_.recoverCells * inf;
}

// Another quick look, by cells and by how many of them agree, where every
// candidate leaves a fifth or more of what the frame shows unexplained. A
// playing video fills whole bands at each offset that keeps it in view: the
// page's own short step agreed in 16% of the bands and was not even listed,
// but in 87% of the cells, where the look-alike taken agreed in 39% (#3152).
// What it finds is listed for decide's comparison only.
void ScrollTracker::searchByCells(const Signature& cur, const Signature& ref, int expected, int uncertainty,
                                  std::vector<Candidate>& out) const {
  int shown = 0, explained = -1;
  for (size_t i = 0; i < texCellTile_.size(); ++i) shown += texCellTile_[i] >= 2;
  for (const Candidate& c : out) {
    if (!c.accepted) continue;
    int n = 0;
    for (size_t i = 0; i < c.moving.size(); ++i) n += texCellTile_[i] >= 2 && (c.moving[i] == 1 || stillTile(i));
    explained = std::max(explained, n);
  }
  if (explained < 0 || explained >= (1.0 - opts_.secondLayer) * shown) return;
  const int H = height_, C = cur.cells, lo = cellLo_, dmax = H - sliverRows(opts_, H);
  if (dmax < 1) return;
  const unsigned tol = unsigned(opts_.cellTolerance);
  std::vector<int> agreeing(size_t(2 * dmax + 1), 0);
  for (int d = -dmax; d <= dmax; ++d) {
    if (d == 0) continue;
    unsigned agree = 0, inf = 0;
    for (int y : anchors_)
      if (y + d >= 0 && y + d < H)
        lanes(cur.cellRow(y) + lo, ref.cellRow(y + d) + lo, cur.cellTexRow(y) + lo, ref.cellTexRow(y + d) + lo,
              &cellIncl_[size_t(y) * C + lo], &refCellIncl_[size_t(y + d) * C + lo], cellHi_ - lo, tol, agree, inf);
    agreeing[size_t(d + dmax)] = int(agree);
  }
  // The video's cells count here too: its own pattern agrees with itself in
  // half of them at some offset. So the best ones are compared by the tiles
  // they explain.
  std::vector<int> peaks;
  for (int i = 0; i <= 2 * dmax; ++i) {
    const auto from = agreeing.begin() + std::max(0, i - 1), to = agreeing.begin() + std::min(2 * dmax + 1, i + 2);
    if (agreeing[size_t(i)] > 0 && std::max_element(from, to) - agreeing.begin() == i) peaks.push_back(i);
  }
  const auto best = [&](size_t keep) {
    std::sort(peaks.begin(), peaks.end(), [&](int a, int b) {
      return std::make_tuple(-agreeing[size_t(a)], std::abs(a - dmax - expected), a) <
             std::make_tuple(-agreeing[size_t(b)], std::abs(b - dmax - expected), b);
    });
    if (peaks.size() > keep) peaks.resize(keep);
  };
  // A step of most of the frame has few cells to agree in: where the driver
  // expects one, the best there is listed too.
  int there = -1;
  for (int p : peaks)
    if (std::abs(p - dmax - expected) <= uncertainty && (there < 0 || agreeing[size_t(p)] > agreeing[size_t(there)])) there = p;
  best(kCellLooks);
  Tally bands, cells;
  for (int p : peaks) {
    cellTally(cur, ref, p - dmax, cells);
    int& tiles = agreeing[size_t(p)] = 0;
    for (size_t i = 0; i < cells.inf.size(); ++i) tiles += explains(cells.agree[i], cells.inf[i]);
  }
  best(kCellPeaks);
  if (there >= 0 && std::find(peaks.begin(), peaks.end(), there) == peaks.end()) peaks.push_back(there);
  for (int p : peaks) {
    const int d = p - dmax;
    if (std::any_of(out.begin(), out.end(), [&](const Candidate& c) { return c.d == d; })) continue;
    bandTally(cur, ref, d, bands);
    cellTally(cur, ref, d, cells);
    Candidate& c = out.emplace_back();
    c.d = d;
    judge(c, bands, cells, std::max(0, -d), std::min(H, H - d));
  }
}

// One look: every offset that keeps more than a sliver of overlap, coarsely
// (with `incl` for this frame's lanes), then the local best of each basin
// on every row, then cells; the candidates are added to `out`.
void ScrollTracker::searchPass(const Signature& cur, const Signature& ref, int expected,
                               const std::vector<uint16_t>& incl, std::vector<Candidate>& out,
                               double floorOverride) const {
  const int H = cur.h;
  // A limit, not a defect: the pair follows moves up to H less a sliver
  // (minOverlapRows, or minOverlapFraction of H). At the product's smallest
  // region (64 rows) that is 16 rows; a larger move is looked up in the
  // image, which needs the same overlap, so a region that small follows a
  // wheel only when the application animates its notches in small frames.
  const int dmax = H - sliverRows(opts_, H);
  if (dmax < 1) return;
  const int n = 2 * dmax + 1;
  std::vector<float> coarse(size_t(n), 0.f);
  const double floor = floorOverride > 0.0 ? floorOverride : opts_.coarseFloor;
  for (int d = -dmax; d <= dmax; ++d)
    if (d != 0) coarse[size_t(d + dmax)] = float(coarseShare(cur, ref, d, floor, incl));
  std::vector<int> peaks = pickPeaks(coarse, floor, std::clamp(expected, -dmax, dmax) + dmax);
  // The step the lines were straightened by is one of them. The edges of the
  // highlight are a list's richest rows, and can fill the peaks without it (#4090).
  if (shift_ && shiftOfLast_ && &ref == last_.get() && std::abs(shift_->offset) <= dmax &&
      std::none_of(peaks.begin(), peaks.end(), [&](int p) { return std::abs(p - dmax - shift_->offset) <= 1; }))
    peaks.push_back(shift_->offset + dmax);
  // Each basin's best on every row; the most promising ones then by cells.
  struct Fine {
    int d = 0;
    Tally bands;
  };
  std::vector<Fine> fine;
  Tally t, tc;
  for (int p : peaks) {
    const int at = p - dmax;
    Fine best;
    double bestShare = -1;
    for (int d = std::max(-dmax, at - 1); d <= std::min(dmax, at + 1); ++d) {
      if (d == 0) continue;
      bandTally(cur, ref, d, t);
      if (t.share() > bestShare) {
        bestShare = t.share();
        best.d = d;
        best.bands = t;
      }
    }
    if (bestShare >= 0) fine.push_back(std::move(best));
  }
  // Best by bands, in steps of 0.01 (a comparison within a tolerance would
  // not be a strict weak ordering); equal ones nearest the expected offset.
  const auto fineKey = [&](const Fine& f) {
    return std::make_tuple(-std::llround(f.bands.share() * 100), std::abs(f.d - expected), f.d);
  };
  std::sort(fine.begin(), fine.end(), [&](const Fine& a, const Fine& b) { return fineKey(a) < fineKey(b); });
  if (!fine.empty()) {
    const double top = fine[0].bands.share();
    std::erase_if(fine, [&](const Fine& f) { return f.bands.share() < top - 0.4; });
  }
  // The five best, and every other one about as good as the best (content
  // that repeats: a far offset that fits as well must be judged, or the one
  // nearest the expected offset wins unopposed; #1515's acceptance lost four
  // rows of a pull request's test table so).
  if (fine.size() > 5) {
    const double top = fine[0].bands.share();
    size_t keep = 5;
    while (keep < fine.size() && keep < kSimilarMax && fine[keep].bands.share() >= top - kSimilarShare) ++keep;
    fine.resize(keep);
  }
  for (const Fine& f : fine) {
    cellTally(cur, ref, f.d, tc);
    Candidate c;
    c.d = f.d;
    judge(c, f.bands, tc, std::max(0, -f.d), std::min(H, H - f.d), floorOverride > 0.0);
    out.push_back(c);
  }
  // The best by cells, and any that ties with it, to the row: a neighbour
  // that agrees in more cells is the place (whole pixels, never one off).
  // At most kWalk rows each way: the basins come from a look at every
  // offset, so the place is a few rows from one, and each step costs a full
  // look by cells and bands.
  double best = -1;
  for (const Candidate& c : out) best = std::max(best, c.cells);
  for (Candidate& c : out) {
    if (c.cells < best - opts_.tieCells) continue;
    for (int step : {-1, 1}) {
      for (int d = c.d + step, walked = 0; d != 0 && std::abs(d) <= dmax && walked < kWalk; d += step, ++walked) {
        cellTally(cur, ref, d, tc);
        if (tc.share() <= c.cells) break;
        bandTally(cur, ref, d, t);
        Candidate n;
        n.d = d;
        judge(n, t, tc, std::max(0, -d), std::min(H, H - d), floorOverride > 0.0);
        c = n;
      }
    }
  }
  std::sort(out.begin(), out.end(), [](const Candidate& a, const Candidate& b) { return a.d < b.d; });
  out.erase(std::unique(out.begin(), out.end(), [](const Candidate& a, const Candidate& b) { return a.d == b.d; }), out.end());
}

// High-confidence fallback for fast single-frame snap steps whose overlap is
// narrow (minOverlapRows..max(sliverRows, 128), where coarseShare's 16-row
// anchors may have too few rows or searchPair's sliver cutoff stopped short)
// (#2510). Invoked only when normal searchPair found no match; never accepts
// weak or ambiguous overlaps.
std::vector<ScrollTracker::Candidate> ScrollTracker::searchNarrowOverlap(const Signature& cur, const Signature& ref,
                                                                         int expected, bool hinted,
                                                                         double* repeatFloor) const {
  if (repeatFloor) *repeatFloor = 0.0;
  std::vector<Candidate> out;
  const int H = cur.h;
  const int sliver = sliverRows(opts_, H);
  const int minOv = opts_.minOverlapRows;
  const int narrowSpan = std::min(H / 2, std::max(sliver, 128));
  if (narrowSpan <= minOv || H <= minOv) return out;
  const int dLo = H - narrowSpan;
  const int dHi = H - minOv;
  if (dHi < dLo) return out;
  Tally t, tc;
  struct Fine {
    int d = 0;
    Tally bands;
  };
  std::vector<Fine> fine;
  const int span = dHi - dLo + 1;
  std::vector<double> scores(static_cast<size_t>(span), -1.0);
  std::vector<Tally> tallies(static_cast<size_t>(span));
  for (const int sign : {1, -1}) {
    std::fill(scores.begin(), scores.end(), -1.0);
    double maxScore = -1.0;
    for (int i = 0; i < span; ++i) {
      const int d = sign * (dLo + i);
      bandTally(cur, ref, d, t);
      if (t.rows < opts_.minEvidenceRows || int(t.infSum) < 4 * opts_.minEvidenceRows) continue;
      const double sh = t.share();
      if (sh >= opts_.coarseFloor) {
        scores[size_t(i)] = sh;
        tallies[size_t(i)] = t;
        maxScore = std::max(maxScore, sh);
      }
    }
    if (maxScore < 0.0) continue;
    // Collect local peaks (radius 4) within 0.15 of the best so repeating
    // patterns surface multiple candidates and decide() rejects them as ambiguous.
    for (int i = 0; i < span; ++i) {
      const double s = scores[size_t(i)];
      if (s < maxScore - 0.15) continue;
      bool peak = true;
      for (int j = std::max(0, i - 4); j <= std::min(span - 1, i + 4) && peak; ++j)
        if (j != i && (scores[size_t(j)] > s || (scores[size_t(j)] == s && j < i))) peak = false;
      if (peak) fine.push_back(Fine{sign * (dLo + i), tallies[size_t(i)]});
    }
  }
  if (fine.size() > 8) {
    std::sort(fine.begin(), fine.end(), [](const Fine& a, const Fine& b) { return a.bands.share() > b.bands.share(); });
    fine.resize(8);
  }
  for (const Fine& f : fine) {
    cellTally(cur, ref, f.d, tc);
    Candidate c;
    c.d = f.d;
    judge(c, f.bands, tc, std::max(0, -f.d), std::min(H, H - f.d), false, minOv);
    if (c.accepted && (c.bandsKept < 0.92 || c.cellsKept < 0.90 || repeatingMatch(cur, c))) {
      c.accepted = false;
    } else if (c.accepted && !hinted && overlapRepeats(cur, ref, c.d)) {
      if (repeatFloor) *repeatFloor = std::max(*repeatFloor, c.cells);
      c.accepted = false;
    }
    out.push_back(std::move(c));
  }
  // Refine accepted narrow candidates locally by cells within [dLo, dHi].
  for (Candidate& c : out) {
    if (!c.accepted) continue;
    const int sign = c.d > 0 ? 1 : -1;
    bool vetoed = false;
    for (int step : {-1, 1}) {
      if (vetoed) break;
      for (int d = c.d + step, walked = 0; std::abs(d) >= dLo && std::abs(d) <= dHi && (d > 0 ? 1 : -1) == sign && walked < 8;
           d += step, ++walked) {
        cellTally(cur, ref, d, tc);
        if (tc.share() <= c.cells) break;
        bandTally(cur, ref, d, t);
        Candidate n;
        n.d = d;
        judge(n, t, tc, std::max(0, -d), std::min(H, H - d), false, minOv);
        if (!n.accepted || n.bandsKept < 0.92 || n.cellsKept < 0.90 || repeatingMatch(cur, n)) break;
        if (!hinted && overlapRepeats(cur, ref, n.d)) {
          if (repeatFloor) *repeatFloor = std::max(*repeatFloor, n.cells);
          c.accepted = false;
          vetoed = true;
          break;
        }
        c = std::move(n);
      }
    }
  }
  (void)expected;
  return out;
}

// Local maxima of a coarse score above the floor, best first, a few of them,
// and none far below the best.
std::vector<int> ScrollTracker::pickPeaks(const std::vector<float>& coarse, double floor, long long center) const {
  const int n = int(coarse.size());
  std::vector<int> peaks;
  for (int i = 0; i < n; ++i) {
    const float v = coarse[size_t(i)];
    if (v < floor) continue;
    bool peak = true;
    for (int j = std::max(0, i - 3); j <= std::min(n - 1, i + 3) && peak; ++j)
      if (j != i && (coarse[size_t(j)] > v || (coarse[size_t(j)] == v && j < i))) peak = false;
    if (peak) peaks.push_back(i);
  }
  // Equal ones (content that repeats) nearest the expected place first, so
  // that the candidates the expected offset must choose between are kept.
  // In steps of 0.02, as a strict weak ordering.
  const auto peakKey = [&](int i) { return std::make_tuple(-std::lround(coarse[size_t(i)] * 50.0), std::llabs(i - center), i); };
  std::sort(peaks.begin(), peaks.end(), [&](int a, int b) { return peakKey(a) < peakKey(b); });
  if (!peaks.empty()) {
    const float best = coarse[size_t(peaks[0])];
    std::erase_if(peaks, [&](int i) { return coarse[size_t(i)] < best - 0.35f; });
  }
  // Six, and every other one about as good as the best (see searchPass).
  if (peaks.size() > 6) {
    const float best = coarse[size_t(peaks[0])];
    size_t keep = 6;
    while (keep < peaks.size() && keep < kSimilarMax && coarse[size_t(peaks[keep])] >= best - float(kSimilarShare)) ++keep;
    peaks.resize(keep);
  }
  return peaks;
}

}  // namespace putgd::scroll

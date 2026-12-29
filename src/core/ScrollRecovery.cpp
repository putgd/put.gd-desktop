// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollScores.h"
#include "ScrollStore.h"

#include <algorithm>

namespace putgd::scroll {

namespace {
// Milliseconds a cell looks the same before it counts as at rest: longer than
// a film shows one picture.
constexpr uint32_t kRestMs = 250;
}  // namespace

// Bands of the frame placed at pos against the store's rows.
void ScrollTracker::storeBandTally(const Signature& cur, long long pos, int rowStep, Tally& t) const {
  const int H = cur.h, B = cur.bands;
  t.clear(B, H);
  const unsigned tol = unsigned(bandTol_);
  for (int y = 0; y < H; y += rowStep) {
    const long long p = pos + y;
    if (!store_->has(p)) continue;
    const uint16_t* sv = store_->validRow(p);
    const uint16_t* sb = store_->bandRow(p);
    const uint16_t* a = cur.bandRow(y);
    const uint16_t* ta = cur.bandTexRow(y);
    const uint16_t* st = store_->texRow(p);
    const uint16_t* inc = &bandIncl_[size_t(y) * B];
    const uint16_t* pa = &bandPinned16_[size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * B];
    const bool hasUp = y > 0 && store_->has(p - 1);
    const bool hasDn = y + 1 < H && store_->has(p + 1);
    const uint16_t* aUp = hasUp ? cur.bandRow(y - 1) : nullptr;
    const uint16_t* sbUp = hasUp ? store_->bandRow(p - 1) : nullptr;
    const uint16_t* svUp = hasUp ? store_->validRow(p - 1) : nullptr;
    const uint16_t* incUp = hasUp ? &bandIncl_[size_t(y - 1) * B] : nullptr;
    const uint16_t* aDn = hasDn ? cur.bandRow(y + 1) : nullptr;
    const uint16_t* sbDn = hasDn ? store_->bandRow(p + 1) : nullptr;
    const uint16_t* svDn = hasDn ? store_->validRow(p + 1) : nullptr;
    const uint16_t* incDn = hasDn ? &bandIncl_[size_t(y + 1) * B] : nullptr;
    uint16_t* tA = &t.agree[size_t(y / kTileRows) * B];
    uint16_t* tI = &t.inf[size_t(y / kTileRows) * B];
    uint16_t* tE = &t.edgeAgree[size_t(y / kTileRows) * B];
    unsigned rowAgree = 0, rowInf = 0, rowTex = 0;
    for (int k = 0; k < B; ++k) {
      const unsigned use = unsigned(ta[k] | st[k]) & sv[k] & inc[k];
      const unsigned ok = use & unsigned(absDiff(a[k], sb[k]) <= tol);
      unsigned edgeOk = ok;
      if (ok && !(ta[k] & st[k])) {
        const bool upBad = hasUp && !incUp[k] && svUp[k] && absDiff(aUp[k], sbUp[k]) > tol;
        const bool dnBad = hasDn && !incDn[k] && svDn[k] && absDiff(aDn[k], sbDn[k]) > tol;
        edgeOk = unsigned(!(upBad || dnBad));
      }
      tI[k] = uint16_t(tI[k] + use);
      tA[k] = uint16_t(tA[k] + ok);
      tE[k] = uint16_t(tE[k] + edgeOk);
      rowAgree += ok;
      rowInf += use;
      rowTex += unsigned(ta[k]) & unsigned(!pa[k]) & sv[k];
    }
    t.agreeSum += rowAgree;
    t.infSum += rowInf;
    t.rows += rowAgree >= 2;
    t.texturedRows += rowTex >= 2;
  }
}

// The coarse look at a position in the image: bands against the store over
// every 16th row, the first half before it is given up.
double ScrollTracker::storeCoarseShare(const Signature& cur, long long pos, double abortBelow) const {
  const int B = cur.bands;
  const unsigned tol = unsigned(bandTol_);
  unsigned agree = 0, inf = 0;
  int used = 0;
  for (int y : anchors_) {
    const long long p = pos + y;
    if (!store_->has(p)) continue;
    lanes(cur.bandRow(y), store_->bandRow(p), cur.bandTexRow(y), store_->texRow(p), &bandIncl_[size_t(y) * B],
          store_->validRow(p), B, tol, agree, inf);
    ++used;
    // A position whose first anchors agree on less than half the floor is
    // given up early (the page's own place agrees on nearly all of them).
    if (used == 6 && inf >= 12 && 2.0 * agree < abortBelow * inf) break;
    if ((used == 16 || used == 40) && inf >= 32 && double(agree) / inf < abortBelow) break;
    if (used == 64) break;
  }
  return inf >= 16 ? double(agree) / inf : 0.0;
}

// The cell signatures of the canvas's written rows [from, from + n), read
// back and computed the same way as a frame's (have: 0 where not written).
void ScrollTracker::storeCellSigs(long long from, int n, std::vector<uint16_t>& sigs, std::vector<uint8_t>& have) const {
  const int C = cells_, P = opts_.cellPx;
  sigs.assign(size_t(n) * C, 0);
  have.assign(size_t(n), 0);
  std::vector<uint8_t> row(size_t(width_) * 4);
  for (int i = 0; i < n; ++i) {
    const long long p = from + i;
    if (!store_->has(p) || !canvas_.readRow(p, row.data())) continue;
    have[size_t(i)] = 1;
    uint16_t* sig = &sigs[size_t(i) * C];
    int c = cellLo_;
#if defined(__SSE2__)
    if (P == 8 && c < std::min(cellHi_, width_ / P)) {
      const int whole = std::min(cellHi_, width_ / P);
      cellSums8(row.data() + size_t(c) * 32, whole - c, sig + c);
      c = whole;
    }
#endif
    for (; c < cellHi_; ++c) {
      const int x0 = c * P, x1 = std::min(width_, x0 + P);
      unsigned sum = 0;
      for (int x = x0; x < x1; ++x) sum += unsigned(row[4 * x]) + 2u * row[4 * x + 1] + row[4 * x + 2];
      sig[c] = uint16_t(sum * 16u / unsigned(x1 - x0));
    }
  }
}

// Cells of the frame placed at pos against the canvas's written rows, from
// signatures of the rows [from, from + n) computed once (storeCellSigs).
void ScrollTracker::storeCellTally(const Signature& cur, long long pos, const std::vector<uint16_t>& sigs,
                                   const std::vector<uint8_t>& have, long long from, Tally& t) const {
  const int H = cur.h, C = cur.cells, B = cur.bands;
  t.clear(B, H);
  const unsigned tol = unsigned(opts_.cellTolerance);
  const long long n = (long long)have.size();
  for (int y = 0; y < H; ++y) {
    const long long p = pos + y;
    if (p < from || p >= from + n || !have[size_t(p - from)]) continue;
    const uint16_t* sig = &sigs[size_t(p - from) * C];
    const uint16_t* a = cur.cellRow(y);
    const uint16_t* ta = cur.cellTexRow(y);
    const uint16_t* inc = &cellIncl_[size_t(y) * C];
    uint16_t* tA = &t.agree[size_t(y / kTileRows) * B];
    uint16_t* tI = &t.inf[size_t(y / kTileRows) * B];
    const uint8_t* sd = store_->has(p) ? store_->dynRow(p) : nullptr;
    for (int k = 0; k < B; ++k) {
      if (sd && sd[k]) continue;
      for (int c = cur.bandLo[k]; c < cur.bandLo[k + 1]; ++c) {
        if (store_->level(p, c) == 0 || !inc[c] || !ta[c]) continue;
        const unsigned ok = absDiff(a[c], sig[size_t(c)]) <= tol;
        ++tI[k];
        tA[k] = uint16_t(tA[k] + ok);
        ++t.infSum;
        t.agreeSum += ok;
      }
    }
  }
}

// The share of the frame's informative cells of rows [y0, y1) that agree with
// the image's written cells when the frame is at pos (0 with none).
double ScrollTracker::storeCells(const Signature& cur, long long pos, int y0, int y1, StoreFit* fitOut) const {
  StoreFit local;
  StoreFit& fo = fitOut ? *fitOut : local;
  fo = {};
  if (y1 <= y0) return 0;
  std::vector<uint16_t> sigs;
  std::vector<uint8_t> have;
  storeCellSigs(pos + y0, y1 - y0, sigs, have);
  const int C = cur.cells, B = cur.bands;
  const unsigned tol = unsigned(opts_.cellTolerance);
  unsigned agree = 0, inf = 0;
  for (int y = y0; y < y1; ++y) {
    const long long p = pos + y;
    const uint8_t* sd = store_->has(p) ? store_->dynRow(p) : nullptr;
    if (!have[size_t(y - y0)]) {
      for (int k = 0; k < B; ++k)
        if (!sd || !sd[k]) fo.cells += cur.bandLo[size_t(k) + 1] - cur.bandLo[size_t(k)];
      continue;
    }
    const uint16_t* sig = &sigs[size_t(y - y0) * C];
    const uint16_t* a = cur.cellRow(y);
    const uint16_t* ta = cur.cellTexRow(y);
    const uint16_t* inc = &cellIncl_[size_t(y) * C];
    unsigned rowAgree = 0;
    for (int k = 0; k < B; ++k) {
      if (sd && sd[k]) continue;
      for (int c = cur.bandLo[size_t(k)]; c < cur.bandLo[size_t(k) + 1]; ++c) {
        ++fo.cells;
        if (store_->level(p, c) == 0) continue;
        ++fo.written;
        if (!inc[c] || !ta[c]) continue;
        ++inf;
        const bool ok = absDiff(a[c], sig[size_t(c)]) <= tol;
        agree += ok;
        rowAgree += ok;
      }
    }
    fo.rows += rowAgree >= 2;
  }
  return inf ? double(agree) / inf : 0.0;
}

// Whether the image shows, where the tracker put a frame, what the frame
// shows. The pair of frames cannot tell: after one join at a place that looks
// alike every later pair agrees, and so does a page that moved by a whole
// number of its stripes and was taken for standing still. The other
// comparisons with the image judge a movement, so they leave out what did not
// change since the last frame; at Done nothing changed, and they would compare
// nothing. This one takes the image's own pixels and every cell with texture
// on either side, and flat ones where they differ: a bar code or a block of
// colour is flat but for its edges.
// What changes by itself (a playing film, a side bar at a pace of its own) or
// stays while the page moves (a header) is no evidence against the image.
// With `before`, a frame that moved: only cells that agree with the frame
// before, moved by the page's step. Without it, the frame at Done: only cells
// at rest for kRestMs, and one that has not changed since the page was last
// placed further on is as it was then, whatever the image holds.
// Twice the cell tolerance: text drawn anew with other antialiasing is the
// same text (kRedrawTolerance).
ScrollTracker::ImageFit ScrollTracker::imageFit(const Signature& cur, long long pos, const Signature* before, int step) const {
  const int H = cur.h, C = cur.cells, B = cur.bands;
  std::vector<uint16_t> sigs;
  std::vector<uint8_t> have;
  // With the rows above and below it, for the image's own texture.
  storeCellSigs(pos - 1, H + 2, sigs, have);
  const unsigned same = unsigned(opts_.cellTolerance) / 4, tol = kRedrawTolerance * unsigned(opts_.cellTolerance);
  const unsigned texture = unsigned(opts_.cellTexture);
  const auto written = [&](long long p, int c) { return store_->level(p, c) > 0 || store_->plain(p, c); };
  struct Count {
    int cells = 0, agree = 0;
    bool off() const { return cells > 0 && 10 * (cells - agree) >= cells; }
  };
  std::vector<Count> rows(size_t((H + kTileRows - 1) / kTileRows)), bands(static_cast<size_t>(B));
  // step is 0 without a frame before.
  for (int y = std::max(0, -step); y < std::min(H, H - step); ++y) {
    if (!have[size_t(y) + 1]) continue;
    const long long p = pos + y;
    const uint16_t* a = cur.cellRow(y);
    const uint16_t* ta = cur.cellTexRow(y);
    const uint16_t* was = before ? before->cellRow(y + step) : nullptr;
    const uint32_t* since = &steadyAt_[size_t(y) * C];
    const uint16_t* image = &sigs[(size_t(y) + 1) * C];
    const uint16_t* pin = &closed16_[size_t(y / opts_.blockRows) * C];
    const uint8_t* dyn = store_->dynRow(p);
    for (int k = 0; k < B; ++k) {
      if (dyn[k]) continue;
      Count n;
      for (int c = cur.bandLo[size_t(k)]; c < cur.bandLo[size_t(k) + 1]; ++c) {
        if (was ? absDiff(a[c], was[c]) > same : steadyNow_ - since[c] < kRestMs) continue;
        if (pin[c] || !written(p, c)) continue;
        const auto edge = [&](int row) {
          return have[size_t(row)] && written(pos - 1 + row, c) && absDiff(image[c], sigs[size_t(row) * C + c]) >= texture;
        };
        const bool ok = absDiff(a[c], image[c]) <= tol || (!was && steadyNow_ - since[c] >= steadyNow_ - movedAt_);
        if (ok && !ta[c] && !edge(y) && !edge(y + 2)) continue;
        ++n.cells;
        n.agree += ok;
      }
      for (Count* sum : {&rows[size_t(y / kTileRows)], &bands[size_t(k)]}) {
        sum->cells += n.cells;
        sum->agree += n.agree;
      }
    }
  }
  ImageFit fit;
  fit.tileRows = int(rows.size());
  for (const Count& n : rows) {
    fit.cells += n.cells;
    fit.agree += n.agree;
    fit.rows += n.cells > 0;
    fit.rowsOff += n.off();
  }
  for (const Count& n : bands) {
    fit.bands += n.cells > 0;
    fit.bandsOff += n.off();
  }
  return fit;
}

// Looks the frame up in the image already built, at the positions [lo, hi]
// that keep more than a sliver of overlap with the extent (peaks nearest the
// expected one first), by bands against the store, then cells against the
// canvas.
std::vector<ScrollTracker::Candidate> ScrollTracker::searchStore(const Signature& cur, long long expectedPos, long long lo,
                                                                 long long hi, size_t maxPeaks) const {
  std::vector<Candidate> out;
  const int H = cur.h;
  const int sliver = sliverRows(opts_, H);
  lo = std::max(lo, top_ - H + sliver);
  hi = std::min(hi, bottom_ - sliver);
  if (hi < lo) return out;
  const double floor = opts_.coarseFloor;
  const long long n = hi - lo + 1;
  std::vector<float> coarse(size_t(n), 0.f);
  for (long long pos = lo; pos <= hi; ++pos) coarse[size_t(pos - lo)] = float(storeCoarseShare(cur, pos, floor));
  std::vector<long long> peaks;
  for (int i : pickPeaks(coarse, floor, std::clamp(expectedPos, lo, hi) - lo)) peaks.push_back(lo + i);
  if (peaks.size() > maxPeaks) peaks.resize(maxPeaks);
  Tally t, tc;
  std::vector<uint16_t> sigs;
  std::vector<uint8_t> have;
  for (long long p : peaks) {
    // The best of the peak's neighbours by bands on every second row, then
    // the best of that one's by cells.
    long long bestPos = p;
    double bestBands = -1;
    for (long long pos = std::max(lo, p - 3); pos <= std::min(hi, p + 3); ++pos) {
      storeBandTally(cur, pos, 2, t);
      if (t.share() > bestBands) {
        bestBands = t.share();
        bestPos = pos;
      }
    }
    Candidate best;
    best.cells = -1;
    storeCellSigs(bestPos - 1, H + 2, sigs, have);
    for (long long pos = bestPos - 1; pos <= bestPos + 1; ++pos) {
      storeCellTally(cur, pos, sigs, have, bestPos - 1, tc);
      if (tc.share() <= best.cells) continue;
      storeBandTally(cur, pos, 1, t);
      Candidate c;
      c.d = int(pos - lastPos_);
      judge(c, t, tc, int(std::clamp<long long>(top_ - pos, 0, H)), int(std::clamp<long long>(bottom_ - pos, 0, H)));
      best = c;
    }
    if (best.cells < 0) continue;
    bool dup = false;
    for (const Candidate& o : out) dup |= o.d == best.d;
    if (!dup) out.push_back(best);
  }
  return out;
}

}  // namespace putgd::scroll

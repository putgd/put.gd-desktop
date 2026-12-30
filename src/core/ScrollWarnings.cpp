// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollScores.h"
#include "ScrollStore.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <functional>
#include <numeric>
#include <utility>

namespace putgd::scroll {

namespace {
// For the scattered differences check in doubtfulStep, skip matches at this
// share of agreement or higher, the first few frames and steps where bands and
// rows of tiles that agree throughout hold this share of it. On two recorded
// pages this finds about 4 in 10 wrong joins after a jump past the screen.
// When bands do agree throughout alongside genuine disagreement, also doubt
// the step if the agreeing cells repeat elsewhere at 90% or more across at
// least half of them (a look-alike table copy whose unique column differs).
constexpr double kSureStep = 0.95;
constexpr int kFirstSteps = 3;
constexpr double kAgreesThroughout = 0.45;
constexpr int kMinRepeatShift = 24;
constexpr int kRepeatStoreWindow = 6000;
// orderUnsure: outside the strip the other place may disagree in this share of
// its rows of tiles, and may have this many times fewer agreeing cells.
constexpr double kOneSpot = 0.10;
constexpr double kLessProof = 1.25;
}  // namespace

// A frame that shows other rows than the image differs nearly all over. What
// changes at its own place (a caret, a header that sticks, a side bar, a film
// over part of the screen) differs in some rows of tiles or in some bands.
// Over 160 recorded captures of real pages no frame differed in more than 72%
// of the rows (side bars and a header that fade in, though in 81% of the
// bands); the last frames of #2828 and #2819 differ in 95% or more.
bool ScrollTracker::mismatches(const ImageFit& fit) {
  return 3 * fit.rows >= fit.tileRows && fit.agree < 0.92 * fit.cells && fit.rowsOff >= 0.80 * fit.rows &&
         fit.bandsOff >= 0.40 * fit.bands;
}

// Whether a step may have joined two screens that only look alike (#3006):
// the page moved further than a screen between two frames, so no place is
// right, and the frame was put where part of it fits (the same column of
// boxes, a bar at the page's foot like the one at its head). `agree` is the
// share of what was compared that agreed. A step the page really made agrees
// nearly all over, or whole bands and rows of tiles do beside what changes by
// itself: films, advertisements. Two places that look alike differ here and
// there in all of them. Not doubted: a page that moves on as fast as before,
// and the first ones, where a header that stays still counts as
// a difference.
bool ScrollTracker::doubtfulStep(const Signature& cur, const Signature& ref, int d, double agree) const {
  const int H = cur.h, C = cur.cells, B = cur.bands;
  const bool weakJump = agree < kSureStep && 5 * std::abs(d) >= 2 * H;
  if (totals_.placed < kFirstSteps || std::abs(d - lastMove_) <= 2 || std::abs(d) >= H ||
      (!weakJump && (hintKnown_ || std::abs(d) < kMinRepeatShift)))
    return false;
  const unsigned same = unsigned(opts_.cellTolerance) / 4, tol = kRedrawTolerance * unsigned(opts_.cellTolerance);
  struct Count {
    int cells = 0, off = 0;
    bool whole() const { return 50 * off <= cells; }
  };
  std::vector<Count> rows(size_t((H + kTileRows - 1) / kTileRows)), bands(static_cast<size_t>(B));
  std::vector<int> tiles(rows.size() * size_t(B));
  int cells = 0, staticCells = 0, staticOff = 0;
  struct Changes {
    int first = -1, last = -1, rows = 0;
  };
  std::vector<Changes> changes(static_cast<size_t>(B));
  const int y0 = std::max(0, -d), y1 = std::min(H, H - d);
  for (int y = y0; y < y1; ++y) {
    const uint16_t* a = cur.cellRow(y);
    const uint16_t* b = ref.cellRow(y + d);
    const uint16_t* there = ref.cellRow(y);
    const uint16_t* ta = cur.cellTexRow(y);
    const uint16_t* tb = ref.cellTexRow(y + d);
    const size_t row = size_t(y / opts_.blockRows) * C, rowRef = size_t((y + d) / opts_.blockRows) * C;
    const long long pRef = lastPos_ + y + d;
    const uint8_t* sd = (hasDyn_ && store_->has(pRef)) ? store_->dynRow(pRef) : nullptr;
    for (int k = 0; k < B; ++k) {
      Count n;
      for (int c = cur.bandLo[size_t(k)]; c < cur.bandLo[size_t(k) + 1]; ++c) {
        if (closed16_[row + c] || closed16_[rowRef + c] || exclRef_[rowRef + c] || (!ta[c] && !tb[c])) continue;
        const bool off = absDiff(a[c], b[c]) > tol;
        if (off && !exclRef_[row + c] && absDiff(a[c], there[c]) <= same) continue;  // it stayed where it was
        ++n.cells;
        n.off += off;
      }
      for (Count* sum : {&rows[size_t(y / kTileRows)], &bands[size_t(k)]}) {
        sum->cells += n.cells;
        sum->off += n.off;
      }
      tiles[size_t(y / kTileRows) * size_t(B) + size_t(k)] += n.cells;
      cells += n.cells;
      if (!(sd && sd[k])) {
        staticCells += n.cells;
        staticOff += n.off;
        auto& changed = changes[size_t(k)];
        if (n.off && changed.last != y / kTileRows) {
          if (!changed.rows) changed.first = y / kTileRows;
          changed.last = y / kTileRows;
          ++changed.rows;
        }
      }
    }
  }
  int whole = 0;
  for (size_t r = 0; r < rows.size(); ++r)
    for (size_t k = 0; k < bands.size(); ++k)
      if (rows[r].whole() || bands[k].whole()) whole += tiles[r * bands.size() + k];
  if (weakJump && whole < kAgreesThroughout * cells) return true;
  if (staticCells < 32) return false;

  // A burst can land on another copy of a block with only the IDs
  // different. Even a short apparent step or a near-perfect match can
  // then hide a screenful. Flat ID bars have texture only at their
  // edges. Count distinct rows of tiles in one band, not the fraction
  // of all cells. Require changes spanning half the overlap so a local
  // highlight is not enough. The agreeing content must repeat too.
  const int overlapRows = (y1 - 1) / kTileRows - y0 / kTileRows + 1;
  const bool columnChanged = !hintKnown_ && std::any_of(changes.begin(), changes.end(), [&](const Changes& c) {
    return c.rows >= 4 && 3 * c.rows >= overlapRows && 2 * (c.last - c.first) >= overlapRows;
  });
  if (!columnChanged && (!weakJump || staticCells - staticOff >= kSureStep * staticCells)) return false;

  struct SampleRow {
    int y = 0;
    std::vector<int> cols;
    std::vector<int> bands;
  };
  const int rowStep = std::max(4, (y1 - y0) / 160);
  std::vector<SampleRow> sampleRows;
  sampleRows.reserve(size_t((y1 - y0 + rowStep - 1) / rowStep));
  int agSampled = 0, agBSampled = 0;
  for (int y = y0; y < y1; y += rowStep) {
    const uint16_t* a = cur.cellRow(y);
    const uint16_t* b = ref.cellRow(y + d);
    const uint16_t* ta = cur.cellTexRow(y);
    const uint16_t* tb = ref.cellTexRow(y + d);
    const uint16_t* bt = cur.bandTexRow(y);
    const size_t row = size_t(y / opts_.blockRows) * C, rowRef = size_t((y + d) / opts_.blockRows) * C;
    const long long pRef = lastPos_ + y + d;
    const uint8_t* sd = (hasDyn_ && store_->has(pRef)) ? store_->dynRow(pRef) : nullptr;
    SampleRow sr;
    sr.y = y;
    for (int k = 0; k < B; ++k) {
      if (sd && sd[k]) continue;
      int bandTex = 0, bandAg = 0;
      for (int c = cur.bandLo[size_t(k)]; c < cur.bandLo[size_t(k) + 1]; ++c) {
        if (closed16_[row + c] || closed16_[rowRef + c] || exclRef_[rowRef + c] || (!ta[c] && !tb[c])) continue;
        ++bandTex;
        if (absDiff(a[c], b[c]) <= tol) {
          sr.cols.push_back(c);
          ++bandAg;
          ++agSampled;
        }
      }
      if (bt[k] && (bands[size_t(k)].whole() || 4 * bands[size_t(k)].off <= bands[size_t(k)].cells) && bandTex > 0 &&
          bandAg == bandTex) {
        sr.bands.push_back(k);
        ++agBSampled;
      }
    }
    if (!sr.cols.empty() || !sr.bands.empty()) sampleRows.push_back(std::move(sr));
  }
  if (agSampled < 48) return false;
  const int minCov = std::max(48, agSampled / 2);
  const unsigned ctol = unsigned(opts_.cellTolerance);

  std::vector<int> pref(sampleRows.size() + 1, 0);
  for (size_t i = 0; i < sampleRows.size(); ++i) pref[i + 1] = pref[i] + int(sampleRows[i].cols.size());
  const auto repeatsInFrame = [&](const Signature& sig, int shiftToCur) {
    for (int s = kMinRepeatShift; s < H - 32; ++s) {
      for (const int dir : {-1, 1}) {
        const int shift = shiftToCur + dir * s;
        const auto itLo = std::lower_bound(sampleRows.begin(), sampleRows.end(), -shift,
                                           [](const SampleRow& r, int v) { return r.y < v; });
        const auto itHi = std::lower_bound(itLo, sampleRows.end(), H - shift,
                                           [](const SampleRow& r, int v) { return r.y < v; });
        const size_t lo = size_t(itLo - sampleRows.begin()), hi = size_t(itHi - sampleRows.begin());
        const int inBounds = pref[hi] - pref[lo];
        if (inBounds < minCov) continue;
        const int maxBad = inBounds / 10;
        int bad = 0;
        for (size_t i = lo; i < hi && bad <= maxBad; ++i) {
          const int y = sampleRows[i].y + shiftToCur;
          const int z = y + dir * s;
          const uint16_t* ry = sig.cellRow(y);
          const uint16_t* rz = sig.cellRow(z);
          const uint16_t* tz = sig.cellTexRow(z);
          for (int c : sampleRows[i].cols) {
            bad += !(tz[c] && absDiff(ry[c], rz[c]) <= ctol);
            if (bad > maxBad) break;
          }
        }
        if (bad <= maxBad) return true;
      }
    }
    return false;
  };
  if (repeatsInFrame(cur, 0) || repeatsInFrame(ref, d)) return true;

  // The first screen may still be partly unwritten. An apparent
  // reversal can be the false match itself, so check either retained
  // screen if kept in full. Require texture as well as colour: plain
  // rows next to thin rules can otherwise match a blank background.
  if (columnChanged && agBSampled >= 16) {
    for (const FrameCopy* edge : {&topCopy_, &bottomCopy_}) {
      if (edge->bands.empty() || std::llabs(lastPos_ + d - edge->pos) > kRepeatStoreWindow) continue;
      Signature saved;
      const FrameView frame{edge->px.data(), width_, H, std::ptrdiff_t(width_) * 4};
      computeSignature(frame, opts_.cellPx, bandLo_, opts_.cellTexture, opts_.bandTexture, saved);
      for (int shift = -y0; shift <= H - y1; ++shift) {
        if (std::llabs(edge->pos + shift - (lastPos_ + d)) < kMinRepeatShift) continue;
        int bad = 0;
        for (const SampleRow& sr : sampleRows) {
          const int y = sr.y + shift;
          for (int k : sr.bands)
            bad += !saved.bandTexRow(y)[k] || absDiff(saved.bandRow(y)[k], cur.bandRow(sr.y)[k]) > unsigned(bandTol_);
          if (10 * bad > agBSampled) break;
        }
        if (10 * bad > agBSampled) continue;
        bad = 0;
        for (const SampleRow& sr : sampleRows) {
          const int y = sr.y + shift;
          for (int c : sr.cols)
            bad += edge->tag[size_t(y / opts_.blockRows) * C + c] != edge->serial ||
                   !saved.cellTexRow(y)[c] || absDiff(saved.cellRow(y)[c], cur.cellRow(sr.y)[c]) > ctol;
          if (10 * bad > agSampled) break;
        }
        if (10 * bad <= agSampled) return true;
      }
    }
  }

  if (agBSampled >= 16) {
    const long long pos = lastPos_ + d;
    const long long sLo = std::max(top_ - y0, pos - kRepeatStoreWindow);
    const long long sHi = std::min(bottom_ - y1, pos + kRepeatStoreWindow);
    const int minBCov = std::max(16, agBSampled / 2);
    const unsigned btol = unsigned(bandTol_);
    struct Peak {
      double share = 0;
      long long sp = 0;
    };
    std::vector<Peak> peaks;
    for (long long sp = sLo; sp <= sHi; ++sp) {
      if (std::llabs(sp - pos) < kMinRepeatShift) continue;
      int seen = 0, inf = 0, bad = 0;
      for (const SampleRow& sr : sampleRows) {
        if (sr.bands.empty()) continue;
        const long long p = sp + sr.y;
        if (!store_->has(p)) {
          seen += int(sr.bands.size());
          if (inf + (agBSampled - seen) < minBCov) break;
          continue;
        }
        const uint16_t* sb = store_->bandRow(p);
        const uint16_t* sv = store_->validRow(p);
        const uint16_t* st = store_->texRow(p);
        const uint16_t* cb = cur.bandRow(sr.y);
        for (int k : sr.bands) {
          ++seen;
          if (!sv[k]) continue;
          ++inf;
          bad += !(st[k] && absDiff(cb[k], sb[k]) <= btol);
        }
        const int rem = agBSampled - seen;
        if (inf + rem < minBCov || 10 * bad > inf + rem) break;
      }
      if (inf < minBCov || 10 * bad > inf) continue;
      const double share = double(inf - bad) / inf;
      if (!peaks.empty() && sp - peaks.back().sp < kMinRepeatShift) {
        if (share > peaks.back().share) peaks.back() = {share, sp};
      } else {
        peaks.push_back({share, sp});
      }
    }
    if (!peaks.empty()) {
      std::sort(peaks.begin(), peaks.end(), [](const Peak& a, const Peak& b) { return a.share > b.share; });
      if (peaks.size() > 8) peaks.resize(8);
      const int P = opts_.cellPx;
      std::vector<uint8_t> rowBuf(size_t(width_) * 4);
      for (const Peak& pk : peaks) {
        for (const int delta : {0, -1, 1}) {
          const long long sp = pk.sp + delta;
          if (std::llabs(sp - pos) < kMinRepeatShift) continue;
          int cInf = 0, cAg = 0;
          for (const SampleRow& sr : sampleRows) {
            if (sr.cols.empty()) continue;
            const long long p = sp + sr.y;
            if (!store_->has(p) || !canvas_.readRow(p, rowBuf.data())) continue;
            const uint16_t* ry = cur.cellRow(sr.y);
            for (int c : sr.cols) {
              if (store_->level(p, c) == 0) continue;
              const int x0 = c * P, x1 = std::min(width_, x0 + P);
              unsigned sum = 0;
              for (int x = x0; x < x1; ++x)
                sum += unsigned(rowBuf[size_t(4 * x)]) + 2u * rowBuf[size_t(4 * x + 1)] + rowBuf[size_t(4 * x + 2)];
              const uint16_t sig = uint16_t(sum * 16u / unsigned(x1 - x0));
              ++cInf;
              cAg += absDiff(ry[c], sig) <= ctol;
            }
          }
          if (cInf >= minCov && 10 * cAg >= 9 * cInf) return true;
        }
      }
    }
  }
  return false;
}

// Whether the frame may belong on the other side of the last one (#2804). A strip
// that appears again (a heading, an advertisement) fits the first screen's top to
// the second screen's bottom in every cell, and one step down can put the second
// screen above the first. The page's own step can agree a little less, where
// something changed, or in part of a row only. The pixels can't tell the two apart,
// so nothing is placed by this: it says that another step has about as much for it.
// That step is one of the pair's accepted `places`, judged on the cells outside the
// strip, where it must agree but for one spot. A place that a page of similar rows
// offers differs all over, in every row's number, and one whose overlap repeats says
// nothing. Asked only where the frame shares less than half a screen with the last one
// and with the image, and neither the driver nor the pace of the last step expects it.
bool ScrollTracker::orderUnsure(const Signature& cur, const Signature& ref, const std::vector<Candidate>& places,
                                const Candidate& strip) const {
  const int H = height_, d = strip.d;
  const long long pos = lastPos_ + d;
  if (2 * std::abs(d) <= H || std::abs(d) >= H || 2 * (std::min(bottom_, pos + H) - std::max(top_, pos)) >= H) return false;
  const int from = std::max(0, -d), to = std::min(H, H - d);
  const int proof = std::accumulate(strip.tileAgree.begin(), strip.tileAgree.end(), 0);
  const size_t B = bandLo_.size() - 1;
  for (const Candidate& c : places) {
    if (!c.accepted || c.d == 0 || std::abs(c.d - d) < kSamePlaceRows) continue;
    int agree = 0, compared = 0, rows = 0, rowsOff = 0;
    for (size_t tr = 0; tr < c.rowVerdicts.size(); ++tr) {
      if (int(tr + 1) * kTileRows > from && int(tr) * kTileRows < to) continue;
      rows += c.rowVerdicts[tr] != 0;
      rowsOff += c.rowVerdicts[tr] == 2;
      for (size_t t = tr * B; t < (tr + 1) * B; ++t) agree += c.tileAgree[t], compared += c.tileInf[t];
    }
    if (rowsOff <= kOneSpot * rows && agree >= opts_.recoverCells * compared && kLessProof * agree >= proof &&
        !overlapRepeats(cur, ref, c.d))
      return true;
  }
  return fitsBetweenRows(cur, ref, d);
}

// At a fractional scale the page moves by parts of a row, and no whole step
// agrees. Drawn between two rows, a cell lies between what those rows showed.
// Whether one of the two screens does so over a wider overlap than the strip that
// step `d` shares (#2804).
bool ScrollTracker::fitsBetweenRows(const Signature& cur, const Signature& ref, int strip, bool oppositeOnly) const {
  const int H = height_, B = cur.bands, dmax = H - kWiderTimes * (H - std::abs(strip));
  if (dmax < 1) return false;
  const auto lies = [](int v, int a, int b, int tol) { return v >= std::min(a, b) - tol && v <= std::max(a, b) + tol; };
  // Row y of `in` between the rows y + d and y + d + 1 of `of`, outside the strip,
  // which is not asked: first by bands on a few rows for every step, then by cells
  // on every row for the best steps.
  const auto fits = [&](const Signature& in, const Signature& of, int first, const std::vector<uint16_t>& incl,
                        const std::vector<uint8_t>& excluded) {
    const auto compared = [&](int y, int d) {
      return y + d >= 0 && y + d + 1 < H && (y < first || y >= first + H - std::abs(strip));
    };
    std::vector<std::pair<double, int>> steps;
    for (int d = -dmax; d < dmax; ++d) {
      // A strip at the bottom (first > 0) suggests a negative step.
      if (oppositeOnly && (d >= 0) != (first > 0)) continue;
      int shown = 0, between = 0;
      for (const int y : anchors_) {
        if (!compared(y, d)) continue;
        const uint16_t *v = in.bandRow(y), *t = in.bandTexRow(y), *a = of.bandRow(y + d), *b = of.bandRow(y + d + 1);
        for (int k = 0; k < B; ++k) {
          const int counts = t[k] && incl[size_t(y) * B + k];
          shown += counts;
          between += counts && lies(v[k], a[k], b[k], bandTol_);
        }
      }
      if (shown >= 4 * opts_.minEvidenceRows) steps.emplace_back(double(between) / shown, d);
    }
    const size_t looks = std::min(kBetweenLooks, steps.size());
    std::partial_sort(steps.begin(), steps.begin() + std::ptrdiff_t(looks), steps.end(), std::greater<>());
    for (size_t i = 0; i < looks; ++i) {
      const int d = steps[i].second;
      int shown = 0, between = 0, above = 0, below = 0;
      for (int y = 0; y < H; ++y) {
        if (!compared(y, d)) continue;
        const uint16_t *v = in.cellRow(y), *t = in.cellTexRow(y), *a = of.cellRow(y + d), *b = of.cellRow(y + d + 1);
        const size_t block = size_t(y / opts_.blockRows) * cells_;
        for (int c = cellLo_; c < cellHi_; ++c) {
          if (!t[c] || closed_[block + c] || excluded[block + c]) continue;
          ++shown;
          between += lies(v[c], a[c], b[c], opts_.cellTolerance);
          above += std::abs(v[c] - a[c]) <= opts_.cellTolerance;
          below += std::abs(v[c] - b[c]) <= opts_.cellTolerance;
        }
      }
      // On a page of similar rows a whole step agrees nearly as well: that is no blur.
      if (shown >= 4 * opts_.minEvidenceRows && between >= kBetweenRows * shown &&
          std::max(above, below) <= kOnOneRow * shown && 2 * (shown - between) <= shown - std::max(above, below))
        return true;
    }
    return false;
  };
  return fits(cur, ref, std::max(0, -strip), bandIncl_, excl_) || fits(ref, cur, std::max(0, strip), refBandIncl_, exclRef_);
}

}  // namespace putgd::scroll

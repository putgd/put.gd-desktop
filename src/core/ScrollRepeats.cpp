// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollScores.h"
#include "ScrollStore.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace putgd::scroll {

// The share of textured cells outside what is pinned, excluded or dynamic,
// over the whole overlap, that agree between the frame and the reference at d
// (the still lanes included).
double ScrollTracker::wholeCells(const Signature& cur, const Signature& ref, int d, double* rowsDiffer) const {
  const int H = cur.h, C = cur.cells, B = cur.bands;
  const unsigned tol = unsigned(opts_.cellTolerance);
  unsigned agree = 0, inf = 0;
  int compared = 0, differing = 0;
  unsigned rowAgree = 0, rowInf = 0;
  const int first = std::max(0, -d), end = std::min(H, H - d);
  for (int y = first; y < end; ++y) {
    const uint16_t* pa = &closed16_[size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * C];
    const uint16_t* pb = &closed16_[size_t(std::min((y + d) / opts_.blockRows, blockRowCount_ - 1)) * C];
    const uint16_t *a = cur.cellRow(y), *b = ref.cellRow(y + d), *ta = cur.cellTexRow(y), *tb = ref.cellTexRow(y + d);
    const long long p = lastPos_ + y + d;
    const uint8_t* sd = store_->has(p) ? store_->dynRow(p) : nullptr;
    const bool lit = inFront(cur, y) || inFront(ref, y + d);
    for (int k = 0; k < B; ++k) {
      if (lit || (sd && sd[k])) continue;
      for (int c = cur.bandLo[size_t(k)]; c < cur.bandLo[size_t(k) + 1]; ++c) {
        if (pa[c] || pb[c] || !(ta[c] | tb[c])) continue;
        ++inf;
        agree += absDiff(a[c], b[c]) <= tol;
      }
    }
    if ((y - first + 1) % kTileRows == 0 || y + 1 == end) {
      compared += inf > rowInf;
      differing += inf - agree > rowInf - rowAgree;
      rowAgree = agree;
      rowInf = inf;
    }
  }
  if (rowsDiffer) *rowsDiffer = compared ? double(differing) / compared : 0.0;
  return inf ? double(agree) / inf : 0.0;
}

// How well rows [y0, y1) of a frame repeat elsewhere in it: the best share
// of agreeing bands between those rows and the rows s above or below them,
// over shifts of a sliver or more (textured lanes, what is pinned left out,
// every second row).
double ScrollTracker::selfRepeat(const Signature& sig, int y0, int y1, long long sigPos, const Candidate* moved,
                                 int shift) const {
  const int H = sig.h, B = sig.bands, far = sliverRows(opts_, H);
  const unsigned tol = unsigned(bandTol_);
  y0 = std::clamp(y0, 0, H);
  y1 = std::clamp(y1, y0, H);
  // What is open in each row, and of the rows asked for, what moved.
  std::vector<uint16_t> open(size_t(H) * size_t(B), 0), asked(open.size(), 0);
  for (int y = 0; y < H; ++y) {
    if (inFront(sig, y)) continue;
    const uint16_t* pin = &bandPinned16_[size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * B];
    const uint8_t* dyn = hasDyn_ && store_->has(sigPos + y) ? store_->dynRow(sigPos + y) : nullptr;
    const uint8_t* mv = moved && y >= y0 && y < y1 ? &moved->moving[size_t((y - shift) / kTileRows) * B] : nullptr;
    for (int k = 0; k < B; ++k) {
      const size_t at = size_t(y) * size_t(B) + size_t(k);
      open[at] = !pin[k] && !(dyn && dyn[k]);
      asked[at] = open[at] && !(mv && mv[k] != 1);
    }
  }
  double best = 0;
  for (int s = far; s < H; ++s)
    for (const int dir : {-1, 1}) {
      unsigned agree = 0, inf = 0;
      for (int y = y0; y < y1; y += 2) {
        const int z = y + dir * s;
        if (z >= 0 && z < H)
          lanes(sig.bandRow(y), sig.bandRow(z), sig.bandTexRow(y), sig.bandTexRow(z), &asked[size_t(y) * size_t(B)],
                &open[size_t(z) * size_t(B)], B, tol, agree, inf);
      }
      if (inf >= unsigned(2 * opts_.minEvidenceRows)) best = std::max(best, double(agree) / inf);
    }
  return best;
}

// True when the tiles marked moving in `c` repeat vertically within `cur` at
// some small shift s in [6, 48] at the cell level (e.g. Venetian blinds or
// repeating table rows), so a low-area or narrow-overlap match on those tiles
// alone could lock onto the wrong period (#2510).
bool ScrollTracker::repeatingMatch(const Signature& cur, const Candidate& c) const {
  const int H = cur.h, B = cur.bands;
  const unsigned tol = unsigned(opts_.cellTolerance);
  for (int s = 6; s <= 48; s += 2) {
    const int s2 = s / 2;
    const int s3 = std::max(2, s / 3);
    unsigned agree = 0, inf = 0;
    for (int y = 0; y + s < H; y += 2) {
      const size_t t0 = size_t(y / kTileRows) * size_t(B);
      const size_t t1 = size_t((y + s) / kTileRows) * size_t(B);
      const uint16_t *ca = cur.cellRow(y), *cb = cur.cellRow(y + s);
      const uint16_t *cm2 = cur.cellRow(y + s2), *cm3 = cur.cellRow(y + s3);
      const uint16_t *ta = cur.cellTexRow(y), *tb = cur.cellTexRow(y + s);
      for (int k = 0; k < B; ++k) {
        if (t0 + size_t(k) >= c.moving.size() || c.moving[t0 + size_t(k)] != 1) continue;
        if (t1 + size_t(k) >= c.moving.size() || c.moving[t1 + size_t(k)] != 1) continue;
        for (int col = cur.bandLo[size_t(k)]; col < cur.bandLo[size_t(k) + 1]; ++col) {
          if (!(ta[col] | tb[col])) continue;
          // Ignore vertically constant edges (card borders, vertical rules):
          // genuine vertical periodicity varies between y and y + s.
          if (absDiff(ca[col], cm2[col]) <= tol && absDiff(ca[col], cm3[col]) <= tol) continue;
          ++inf;
          agree += absDiff(ca[col], cb[col]) <= tol;
        }
      }
    }
    if (inf >= unsigned(4 * opts_.minEvidenceRows) && double(agree) / inf >= 0.90) return true;
  }
  return false;
}

// True when the entire overlap of `d` repeats verbatim elsewhere inside `cur`
// or `ref` at an agreement matching the pair's own overlap: via a full-slice
// shift within one frame, full-coverage internal periodicity (period <=
// overlap / 2), or (when `peerOffsets` supplies a strictly larger-overlap
// accepted same-column peer and pair agreement is >= 0.998) a joint-frame
// shifted pair whose per-row frame rescues lie within one stationary screen
// band of at most min(112, H / 4) px apart and <= 16 px gap between cur- and
// ref-rescued ranges (capped at 64 full evaluations). Distinguishes a
// period-shifted repeating-table match (such as 80- or 240-row repeating rows)
// from a match anchored by unique content (such as section headers or numbered
// rows) without preferring smaller offsets (#2703).
bool ScrollTracker::overlapRepeats(const Signature& cur, const Signature& ref, int d, double* shareOut,
                                   const std::vector<int>* peerOffsets) const {
  if (shareOut) *shareOut = 0.0;
  const int H = cur.h, B = cur.bands, C = cur.cells;
  const unsigned tol = unsigned(opts_.cellTolerance);
  int y0 = std::max(0, -d), y1 = std::min(H, H - d);
  const unsigned btol = unsigned(bandTol_);
  const int minTexRows = std::max(1, opts_.minEvidenceRows / 2);
  const unsigned minInf = unsigned(2 * opts_.minEvidenceRows);

  // Preserve the reference frame's exclusion snapshot (exclRef_) when the
  // excluded rectangle moved between ref and cur.
  std::vector<uint16_t> curClosedBuf, curBandBuf, refClosedBuf, refBandBuf;
  const uint16_t* curCellMask = closed16_.data();
  const uint16_t* refCellMask = curCellMask;
  const uint16_t* curBandMask = bandPinned16_.data();
  const uint16_t* refBandMask = curBandMask;
  const auto closedBands = [&](const std::vector<uint16_t>& cells) {
    std::vector<uint16_t> bands(size_t(blockRowCount_) * size_t(B), 0);
    for (int r = 0; r < blockRowCount_; ++r)
      for (int k = 0; k < B; ++k)
        for (int c = bandLo_[size_t(k)]; c < bandLo_[size_t(k) + 1]; ++c)
          if (cells[size_t(r) * size_t(C) + size_t(c)]) {
            bands[size_t(r) * size_t(B) + size_t(k)] = 1;
            break;
          }
    return bands;
  };
  if (exclRef_ != excl_) {
    refClosedBuf.assign(closed_.begin(), closed_.end());
    for (size_t i = 0; i < refClosedBuf.size() && i < exclRef_.size(); ++i)
      refClosedBuf[i] = uint16_t(refClosedBuf[i] | exclRef_[i]);
    for (size_t i = 0; i < refClosedBuf.size() && i < ghost_.size(); ++i)
      refClosedBuf[i] = uint16_t(refClosedBuf[i] | ghost_[i]);
    refBandBuf = closedBands(refClosedBuf);
    refCellMask = refClosedBuf.data();
    refBandMask = refBandBuf.data();
  }

  if (d == 0) {
    // At rest a heading not known yet fits as well as the rows under it. Only
    // the rows between the first and the last that changed are asked.
    const auto changed = [&](int y) {
      const size_t at = size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * size_t(C);
      const uint8_t* dyn = hasDyn_ && store_->has(lastPos_ + y) ? store_->dynRow(lastPos_ + y) : nullptr;
      for (int k = 0; k < B; ++k)
        for (int c = std::max(cellLo_, bandLo_[size_t(k)]); c < std::min(cellHi_, bandLo_[size_t(k) + 1]); ++c)
          if (!(dyn && dyn[k]) && !curCellMask[at + size_t(c)] && !refCellMask[at + size_t(c)] &&
              absDiff(cur.cellRow(y)[c], ref.cellRow(y)[c]) > tol)
            return true;
      return false;
    };
    while (y0 < y1 && !changed(y0)) ++y0;
    while (y0 < y1 && !changed(y1 - 1)) --y1;
    if (y1 - y0 < opts_.minOverlapRows) return false;
    if (const int step = rowStep(cur, curCellMask)) {
      const size_t cells = size_t(blockRowCount_) * size_t(C);
      curClosedBuf.assign(curCellMask, curCellMask + cells);
      refClosedBuf = std::vector<uint16_t>(refCellMask, refCellMask + cells);
      closeRowInFront(cur, curClosedBuf, step);
      closeRowInFront(ref, refClosedBuf, step);
      // Once the page has moved, a panel beside the list that is still the same
      // doesn't show that it came back.
      if (skipsSincePlaced_ > 0 || movedByRows(cur, ref, curClosedBuf, refClosedBuf, step)) {
        closeBesideList(cur, ref, curClosedBuf, step);
        closeBesideList(ref, cur, refClosedBuf, step);
      }
      curBandBuf = closedBands(curClosedBuf);
      refBandBuf = closedBands(refClosedBuf);
      curCellMask = curClosedBuf.data();
      refCellMask = refClosedBuf.data();
      curBandMask = curBandBuf.data();
      refBandMask = refBandBuf.data();
    }
  }
  if (d != 0 && !front_[0].empty()) {
    const size_t cells = size_t(blockRowCount_) * size_t(C);
    curClosedBuf.assign(curCellMask, curCellMask + cells);
    refClosedBuf = std::vector<uint16_t>(refCellMask, refCellMask + cells);
    for (int r = 0; r < blockRowCount_; ++r) {
      if (front_[0][size_t(r)]) std::fill_n(&curClosedBuf[size_t(r) * size_t(C)], C, uint16_t(1));
      if (front_[1][size_t(r)]) std::fill_n(&refClosedBuf[size_t(r) * size_t(C)], C, uint16_t(1));
    }
    curBandBuf = closedBands(curClosedBuf);
    refBandBuf = closedBands(refClosedBuf);
    curCellMask = curClosedBuf.data();
    refCellMask = refClosedBuf.data();
    curBandMask = curBandBuf.data();
    refBandMask = refBandBuf.data();
  }
  const int L = y1 - y0;
  if (L < opts_.minOverlapRows) return false;

  // Exact cell + plain-colour comparison on every second row (matching cellTally
  // and selfRepeat). When minRepAbort > 0, visits stride-16 rows first and aborts
  // as soon as remaining unmasked cells cannot reach minRepAbort.
  const unsigned activeCells = unsigned(cellHi_ - cellLo_);
#if defined(__SSE2__)
  const __m128i vZero = _mm_setzero_si128();
  const __m128i vOne = _mm_set1_epi16(1);
  const __m128i vTol = _mm_set1_epi16(short(tol));
  const __m128i vColTol = _mm_set1_epi8(char(kPlainColourTol));
#endif
  const auto compareRows = [&](const Signature& sa, int a0, long long posA, const uint16_t* maskA, const Signature& sb,
                               int b0, long long posB, const uint16_t* maskB, int rows, double minRepAbort,
                               const uint16_t* rowTex, unsigned remTex, int* texRowsOut, unsigned* infOut) -> double {
    unsigned agree = 0, disagree = 0, inf = 0;
    int texRows = 0;
    int remRows = (rows + 1) / 2;
    const auto visitRow = [&](int i) {
      const int ya = a0 + i, yb = b0 + i;
      const uint16_t* pa = &maskA[size_t(std::min(ya / opts_.blockRows, blockRowCount_ - 1)) * size_t(C)];
      const uint16_t* pb = &maskB[size_t(std::min(yb / opts_.blockRows, blockRowCount_ - 1)) * size_t(C)];
      const uint16_t *va = sa.cellRow(ya), *vb = sb.cellRow(yb);
      const uint16_t *ta = sa.cellTexRow(ya), *tb = sb.cellTexRow(yb);
      const uint32_t *ca = sa.sampleRow(ya), *cb = sb.sampleRow(yb);
      unsigned rowTexAgree = 0;
      const auto compareSpan = [&](int lo, int hi) {
        int c = lo;
#if defined(__SSE2__)
        __m128i okSum = vZero, badSum = vZero;
        for (; c + 8 <= hi; c += 8) {
          const __m128i unmasked = _mm_cmpeq_epi16(_mm_or_si128(ld(pa + c), ld(pb + c)), vZero);
          const __m128i tex = _mm_cmpeq_epi16(_mm_or_si128(ld(ta + c), ld(tb + c)), vOne);
          const __m128i valSame = le(absd(ld(va + c), ld(vb + c)), vTol);
          const __m128i ca0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ca + c));
          const __m128i cb0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cb + c));
          const __m128i cd0 = _mm_or_si128(_mm_subs_epu8(ca0, cb0), _mm_subs_epu8(cb0, ca0));
          const __m128i cs0 = _mm_cmpeq_epi32(_mm_subs_epu8(cd0, vColTol), vZero);
          const __m128i ca1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ca + c + 4));
          const __m128i cb1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cb + c + 4));
          const __m128i cd1 = _mm_or_si128(_mm_subs_epu8(ca1, cb1), _mm_subs_epu8(cb1, ca1));
          const __m128i cs1 = _mm_cmpeq_epi32(_mm_subs_epu8(cd1, vColTol), vZero);
          const __m128i colSame = _mm_packs_epi32(cs0, cs1);
          const __m128i same = _mm_and_si128(valSame, _mm_or_si128(tex, colSame));
          // Agreeing informative cells are unmasked && tex && same; disagreeing are unmasked && !same.
          const __m128i ok = _mm_and_si128(_mm_and_si128(unmasked, tex), same);
          const __m128i bad = _mm_andnot_si128(same, unmasked);
          okSum = _mm_sub_epi16(okSum, ok);
          badSum = _mm_sub_epi16(badSum, bad);
        }
        const unsigned okN = hsum(okSum), badN = hsum(badSum);
        agree += okN;
        disagree += badN;
        inf += okN + badN;
        rowTexAgree += okN;
#endif
        for (; c < hi; ++c) {
          if (pa[c] || pb[c]) continue;
          const bool tex = (ta[c] | tb[c]) != 0;
          if (!tex && va[c] == vb[c] && ca[c] == cb[c]) continue;
          const bool same = absDiff(va[c], vb[c]) <= tol && (tex || plainSameColour(ca[c], cb[c]));
          if (!tex && same) continue;
          ++inf;
          agree += same;
          disagree += !same;
          rowTexAgree += tex && same;
        }
      };
      if (!hasDyn_) {
        compareSpan(cellLo_, cellHi_);
      } else {
        const uint8_t* da = store_->has(posA + ya) ? store_->dynRow(posA + ya) : nullptr;
        const uint8_t* db = store_->has(posB + yb) ? store_->dynRow(posB + yb) : nullptr;
        for (int k = 0; k < B; ++k) {
          if ((da && da[k]) || (db && db[k])) continue;
          compareSpan(sa.bandLo[size_t(k)], sa.bandLo[size_t(k) + 1]);
        }
      }
      texRows += rowTexAgree >= 2;
      --remRows;
      if (rowTex) remTex -= unsigned(rowTex[ya]) + unsigned(rowTex[yb]);
    };

    if (minRepAbort > 0.0 && rowTex) {
      for (int i = 0; i < rows; i += 16) {
        visitRow(i);
        const unsigned maxAgree = agree + std::min(remTex, unsigned(remRows) * activeCells);
        if (double(maxAgree) < minRepAbort * double(maxAgree + disagree)) return 0.0;
      }
      for (int i = 0; i < rows; i += 2) {
        if ((i & 15) == 0) continue;
        visitRow(i);
        const unsigned maxAgree = agree + std::min(remTex, unsigned(remRows) * activeCells);
        if (double(maxAgree) < minRepAbort * double(maxAgree + disagree)) return 0.0;
      }
    } else {
      for (int i = 0; i < rows; i += 2) visitRow(i);
    }
    if (texRowsOut) *texRowsOut = texRows;
    if (infOut) *infOut = inf;
    return inf ? double(agree) / double(inf) : 0.0;
  };

  if (shareOut) {
    *shareOut = compareRows(cur, y0, lastPos_ + d, curCellMask, ref, y0 + d, lastPos_, refCellMask, L, 0.0, nullptr, 0,
                            nullptr, nullptr);
    return false;
  }
  bool pairReady = false, pairValid = false;
  double minRep = kWholeShare, pairShareVal = 0.0;
  const auto ensurePair = [&]() {
    if (pairReady) return pairValid;
    pairReady = true;
    unsigned pairInf = 0;
    int pairTexRows = 0;
    pairShareVal = compareRows(cur, y0, lastPos_ + d, curCellMask, ref, y0 + d, lastPos_, refCellMask, L,
                               0.0, nullptr, 0, &pairTexRows, &pairInf);
    if (pairTexRows < minTexRows || pairInf < minInf) return false;
    const double pairErr = 1.0 - pairShareVal;
    const double maxErr = pairErr + std::min(opts_.tieCells, std::max(0.002, pairErr));
    minRep = std::max(kWholeShare, 1.0 - maxErr);
    pairValid = true;
    return true;
  };

  const auto sliceRepeats = [&](const Signature& sig, int a0, int a1, long long sigPos, const uint16_t* cellMask,
                                const uint16_t* bandMask) {
    const int len = a1 - a0;
    std::vector<int> rich;
    rich.reserve(size_t(len));
    for (int y = a0; y < a1; ++y) {
      const uint16_t* pin = &bandMask[size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * size_t(B)];
      if (countAndNot(sig.bandTexRow(y), pin, B) >= 1) rich.push_back(y);
    }
    if (rich.empty()) return false;
    std::vector<int> probes;
    const size_t n = rich.size();
    const size_t probeCount = std::min<size_t>(n, 24);
    probes.reserve(probeCount);
    const size_t step = std::max<size_t>(1, size_t(double(n) * 0.6180339887));
    size_t at = 0;
    std::vector<uint8_t> used(n, 0);
    for (size_t i = 0; i < probeCount; ++i) {
      while (used[at]) at = (at + 1) % n;
      used[at] = 1;
      probes.push_back(rich[at]);
      at = (at + step) % n;
    }

    const auto bandPrefilter = [&](int from, int count, int shift) {
      unsigned agree = 0, inf = 0;
      int seen = 0;
      for (int y : probes) {
        if (y < from || y >= from + count) continue;
        const int z = y + shift;
        const uint16_t* pa = &bandMask[size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * size_t(B)];
        const uint16_t* pb = &bandMask[size_t(std::min(z / opts_.blockRows, blockRowCount_ - 1)) * size_t(B)];
        const uint8_t* da = hasDyn_ && store_->has(sigPos + y) ? store_->dynRow(sigPos + y) : nullptr;
        const uint8_t* db = hasDyn_ && store_->has(sigPos + z) ? store_->dynRow(sigPos + z) : nullptr;
        const uint16_t *va = sig.bandRow(y), *vb = sig.bandRow(z);
        const uint16_t *ta = sig.bandTexRow(y), *tb = sig.bandTexRow(z);
        for (int k = 0; k < B; ++k) {
          if (pa[k] || pb[k] || (da && da[k]) || (db && db[k]) || !(ta[k] | tb[k])) continue;
          ++inf;
          agree += absDiff(va[k], vb[k]) <= btol;
        }
        ++seen;
        if ((seen == 4 || seen == 12) && inf >= 16 && double(agree) / double(inf) < 0.75) return false;
      }
      return inf == 0 || double(agree) / double(inf) >= 0.80;
    };

    // Lazily precompute per-row unmasked textured cell counts and parity prefix
    // sums only if at least one shift passes bandPrefilter.
    std::vector<uint16_t> rowTex;
    std::array<std::vector<unsigned>, 2> prefTex;
    const auto ensureTexPrefix = [&]() {
      if (!rowTex.empty()) return;
      rowTex.assign(size_t(H), 0);
      prefTex[0].assign(size_t(H) + 1, 0);
      prefTex[1].assign(size_t(H) + 1, 0);
      for (int y = 0; y < H; ++y) {
        const uint16_t* pm = &cellMask[size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * size_t(C)];
        const unsigned cnt = countAndNot(sig.cellTexRow(y) + cellLo_, pm + cellLo_, cellHi_ - cellLo_);
        rowTex[size_t(y)] = uint16_t(cnt);
        prefTex[0][size_t(y) + 1] = prefTex[0][size_t(y)] + ((y & 1) == 0 ? cnt : 0u);
        prefTex[1][size_t(y) + 1] = prefTex[1][size_t(y)] + ((y & 1) == 1 ? cnt : 0u);
      }
    };
    const auto paritySum = [&](int start, int rows) {
      const int par = start & 1;
      return prefTex[size_t(par)][size_t(start + rows)] - prefTex[size_t(par)][size_t(start)];
    };

    // 1. Full-slice repetition: the entire [a0, a1) matches [a0 + s, a1 + s) inside sig.
    for (int s = -a0; s <= H - a1; ++s) {
      if (std::abs(s) < kSamePlaceRows) continue;
      if (!bandPrefilter(a0, len, s)) continue;
      if (!ensurePair()) return false;
      ensureTexPrefix();
      int texRows = 0;
      unsigned inf = 0;
      const unsigned rem = paritySum(a0, len) + paritySum(a0 + s, len);
      const double rep = compareRows(sig, a0, sigPos, cellMask, sig, a0 + s, sigPos, cellMask, len, minRep,
                                     rowTex.data(), rem, &texRows, &inf);
      if (texRows >= minTexRows && inf >= minInf && rep >= minRep) return true;
    }

    // 2. Full-coverage internal periodicity: period p <= len / 2 so every row in
    //    [a0, a1) participates in [a0, a1 - p) vs [a0 + p, a1) with no gap.
    for (int p = kSamePlaceRows; 2 * p <= len; ++p) {
      const int rows = len - p;
      if (!bandPrefilter(a0, rows, p)) continue;
      if (!ensurePair()) return false;
      ensureTexPrefix();
      int texRows = 0;
      unsigned inf = 0;
      const unsigned rem = paritySum(a0, rows) + paritySum(a0 + p, rows);
      const double rep = compareRows(sig, a0, sigPos, cellMask, sig, a0 + p, sigPos, cellMask, rows, minRep,
                                     rowTex.data(), rem, &texRows, &inf);
      if (texRows >= minTexRows && inf >= minInf && rep >= minRep) return true;
    }
    return false;
  };

  if (sliceRepeats(cur, y0, y1, lastPos_ + d, curCellMask, curBandMask) ||
      sliceRepeats(ref, y0 + d, y1 + d, lastPos_, refCellMask, refBandMask))
    return true;
  if (!peerOffsets || peerOffsets->empty()) return false;
  const bool hasLargerPeer = std::any_of(peerOffsets->begin(), peerOffsets->end(), [&](int dp) {
    return dp != 0 && dp != d && std::abs(dp) < std::abs(d);
  });
  if (!hasLargerPeer || !ensurePair() || pairShareVal < 0.998) return false;

  // Joint-frame repeat check under a local screen-anchored disturbance (e.g. a
  // stationary hover row highlight, #2703): when cur and ref also align at a
  // strictly larger-overlap accepted same-column offset `dPeer`, a repeating
  // copy of this near-exact overlap lies at qCur in cur and qRef = qCur + dPeer
  // in ref. A stationary highlight on distinct page rows obscures different
  // rows in cur vs ref, so selecting the higher-agreement unmasked frame per
  // row (never mixing cells across frames within a row) proves the entire
  // L-row overlap repeats verbatim while still rejecting unique content absent
  // from both frames at (qCur, qRef).
  const double jointMinRep = std::max(minRep, 0.998);
  const int r0 = y0 + d;
  std::vector<int> richOff;
  richOff.reserve(size_t(L));
  for (int i = 0; i < L; ++i) {
    const int yc = y0 + i, yr = r0 + i;
    const uint16_t* pc = &curBandMask[size_t(std::min(yc / opts_.blockRows, blockRowCount_ - 1)) * size_t(B)];
    const uint16_t* pr = &refBandMask[size_t(std::min(yr / opts_.blockRows, blockRowCount_ - 1)) * size_t(B)];
    if (countAndNot(cur.bandTexRow(yc), pc, B) >= 1 || countAndNot(ref.bandTexRow(yr), pr, B) >= 1) richOff.push_back(i);
  }
  if (richOff.empty()) return false;
  std::vector<int> probes;
  const size_t nRich = richOff.size();
  const size_t probeCount = std::min<size_t>(nRich, 24);
  probes.reserve(probeCount);
  const size_t step = std::max<size_t>(1, size_t(double(nRich) * 0.6180339887));
  size_t at = 0;
  std::vector<uint8_t> used(nRich, 0);
  for (size_t i = 0; i < probeCount; ++i) {
    while (used[at]) at = (at + 1) % nRich;
    used[at] = 1;
    probes.push_back(richOff[at]);
    at = (at + step) % nRich;
  }

  const auto bandRowMatch = [&](const Signature& sig, int ya, int yb, long long sigPos, const uint16_t* bandMask) {
    const uint16_t* pa = &bandMask[size_t(std::min(ya / opts_.blockRows, blockRowCount_ - 1)) * size_t(B)];
    const uint16_t* pb = &bandMask[size_t(std::min(yb / opts_.blockRows, blockRowCount_ - 1)) * size_t(B)];
    const uint8_t* da = hasDyn_ && store_->has(sigPos + ya) ? store_->dynRow(sigPos + ya) : nullptr;
    const uint8_t* db = hasDyn_ && store_->has(sigPos + yb) ? store_->dynRow(sigPos + yb) : nullptr;
    const uint16_t *va = sig.bandRow(ya), *vb = sig.bandRow(yb);
    const uint16_t *ta = sig.bandTexRow(ya), *tb = sig.bandTexRow(yb);
    unsigned agree = 0, inf = 0;
    for (int k = 0; k < B; ++k) {
      if (pa[k] || pb[k] || (da && da[k]) || (db && db[k]) || !(ta[k] | tb[k])) continue;
      ++inf;
      agree += absDiff(va[k], vb[k]) <= btol;
    }
    return inf == 0 || 5 * agree >= 4 * inf;
  };

  const auto evalCellRow = [&](const Signature& sig, int ya, int yb, long long sigPos, const uint16_t* cellMask,
                               unsigned& agreeOut, unsigned& disOut, unsigned& texAgreeOut, unsigned& unmaskedOut) {
    const uint16_t* pa = &cellMask[size_t(std::min(ya / opts_.blockRows, blockRowCount_ - 1)) * size_t(C)];
    const uint16_t* pb = &cellMask[size_t(std::min(yb / opts_.blockRows, blockRowCount_ - 1)) * size_t(C)];
    const uint16_t *va = sig.cellRow(ya), *vb = sig.cellRow(yb);
    const uint16_t *ta = sig.cellTexRow(ya), *tb = sig.cellTexRow(yb);
    const uint32_t *ca = sig.sampleRow(ya), *cb = sig.sampleRow(yb);
    unsigned ag = 0, dis = 0, tag = 0, unm = 0;
    const auto span = [&](int lo, int hi) {
      for (int c = lo; c < hi; ++c) {
        if (pa[c] || pb[c]) continue;
        ++unm;
        const bool tex = (ta[c] | tb[c]) != 0;
        if (!tex && va[c] == vb[c] && ca[c] == cb[c]) continue;
        const bool same = absDiff(va[c], vb[c]) <= tol && (tex || plainSameColour(ca[c], cb[c]));
        if (!tex && same) continue;
        ag += same;
        dis += !same;
        tag += tex && same;
      }
    };
    if (!hasDyn_) {
      span(cellLo_, cellHi_);
    } else {
      const uint8_t* da = store_->has(sigPos + ya) ? store_->dynRow(sigPos + ya) : nullptr;
      const uint8_t* db = store_->has(sigPos + yb) ? store_->dynRow(sigPos + yb) : nullptr;
      for (int k = 0; k < B; ++k) {
        if ((da && da[k]) || (db && db[k])) continue;
        span(sig.bandLo[size_t(k)], sig.bandLo[size_t(k) + 1]);
      }
    }
    agreeOut = ag;
    disOut = dis;
    texAgreeOut = tag;
    unmaskedOut = unm;
  };

  std::vector<int> uniqPeers;
  uniqPeers.reserve(peerOffsets->size());
  for (int dp : *peerOffsets) {
    if (dp == 0 || dp == d || std::abs(dp) >= std::abs(d)) continue;
    if (std::find(uniqPeers.begin(), uniqPeers.end(), dp) == uniqPeers.end()) uniqPeers.push_back(dp);
  }
  constexpr int kMaxJointFullEvals = 64;
  int fullEvals = 0;
  for (int dPeer : uniqPeers) {
    const int qLo = std::max(0, -dPeer);
    const int qHi = std::min(H - L, H - L - dPeer);
    for (int qCur = qLo; qCur <= qHi; ++qCur) {
      const int qRef = qCur + dPeer;
      if (std::abs(qCur - y0) < kSamePlaceRows || std::abs(qRef - r0) < kSamePlaceRows) continue;
      int okProbes = 0, seen = 0;
      bool pass = true;
      for (int i : probes) {
        okProbes += bandRowMatch(cur, y0 + i, qCur + i, lastPos_ + d, curBandMask) ||
                    bandRowMatch(ref, r0 + i, qRef + i, lastPos_, refBandMask);
        ++seen;
        if ((seen == 4 && okProbes < 3) || (seen == 12 && okProbes < 9)) {
          pass = false;
          break;
        }
      }
      if (!pass || okProbes * 5 < seen * 4) continue;
      if (++fullEvals > kMaxJointFullEvals) return false;
      unsigned agree = 0, disagree = 0;
      int texRows = 0;
      const int maxStationarySpan = std::min(112, H / 4);
      int cResMin = H, cResMax = -1;
      int rResMin = H, rResMax = -1;
      const int totalSteps = (L + 1) / 2;
      const unsigned maxAllowedDis = unsigned(double(totalSteps) * double(activeCells) * (1.0 - jointMinRep) + 2.0);
      auto visitJoint = [&](int i) {
        unsigned ac = 0, dc = 0, tc = 0, uc = 0, ar = 0, dr = 0, tr = 0, ur = 0;
        evalCellRow(cur, y0 + i, qCur + i, lastPos_ + d, curCellMask, ac, dc, tc, uc);
        evalCellRow(ref, r0 + i, qRef + i, lastPos_, refCellMask, ar, dr, tr, ur);
        bool pickRef = false;
        if (uc == 0) {
          pickRef = ur > 0;
        } else if (ur > 0) {
          const uint64_t lhs = uint64_t(dr) * uint64_t(uc);
          const uint64_t rhs = uint64_t(dc) * uint64_t(ur);
          pickRef = (lhs < rhs) || (lhs == rhs && (dr < dc || (dr == dc && ar > ac)));
        }
        if (pickRef && dc > 0) {
          const int sy = qCur + i;
          cResMin = std::min(cResMin, sy);
          cResMax = std::max(cResMax, sy);
        } else if (!pickRef && dr > 0) {
          const int sy = qRef + i;
          rResMin = std::min(rResMin, sy);
          rResMax = std::max(rResMax, sy);
        }
        agree += pickRef ? ar : ac;
        disagree += pickRef ? dr : dc;
        texRows += (pickRef ? tr : tc) >= 2;
      };
      auto stationarySpanOk = [&]() {
        if (cResMax >= 0 && cResMax - cResMin > maxStationarySpan) return false;
        if (rResMax >= 0 && rResMax - rResMin > maxStationarySpan) return false;
        if (cResMax >= 0 && rResMax >= 0) {
          const int lo = std::min(cResMin, rResMin);
          const int hi = std::max(cResMax, rResMax);
          if (hi - lo > maxStationarySpan) return false;
        }
        return true;
      };
      bool aborted = false;
      for (int i = 0; i < L; i += 16) {
        visitJoint(i);
        if (disagree > maxAllowedDis || !stationarySpanOk()) {
          aborted = true;
          break;
        }
      }
      if (aborted) continue;
      for (int i = 0; i < L; i += 2) {
        if ((i & 15) == 0) continue;
        visitJoint(i);
        if (disagree > maxAllowedDis || !stationarySpanOk()) {
          aborted = true;
          break;
        }
      }
      if (aborted) continue;
      if (cResMax >= 0 && rResMax >= 0) {
        const int gap = std::max(cResMin, rResMin) - std::min(cResMax, rResMax);
        if (gap > 16) continue;
      }
      const unsigned inf = agree + disagree;
      if (texRows >= minTexRows && inf >= minInf && double(agree) / double(inf) >= jointMinRep) return true;
    }
  }
  return false;
}

bool ScrollTracker::repeatsAt(int rows) const {
  if (!hasFrame_ || rows <= 0 || rows > height_ / 2) return false;
  // A scrollbar or the capture bar cannot make a step visible to
  // stillFrame. Compare the page only where both rows can vote.
  int compared = 0;
  for (int y = 0; y < height_ - rows; ++y) {
    const int r = y + rows;
    const size_t a = size_t(y / opts_.blockRows) * cells_, b = size_t(r / opts_.blockRows) * cells_;
    bool open = false;
    for (int c = cellLo_; c < cellHi_; ++c) {
      if (closed16_[a + c] || closed16_[b + c] || exclRef_[a + c] || exclRef_[b + c]) continue;
      if (last_->cellRow(y)[c] != last_->cellRow(r)[c] || last_->sampleRow(y)[c] != last_->sampleRow(r)[c])
        return false;
      open = true;
    }
    compared += open;
  }
  return compared >= opts_.minEvidenceRows;
}

// A list between two stationary bars (#2819). A repeated label or a column
// of equal numbers can look pinned. Check the entire width instead: both
// boundaries stay put and every overlapping scanline moves together.
ScrollTracker::FixedBody ScrollTracker::fixedBody(const Signature& cur, const Signature& ref) const {
  if (skipRun_ || hasDyn_ || shift_ || height_ < 192 || cells_ < 32 ||
      std::ranges::any_of(excl_, [](auto v) { return v; }) ||
      std::ranges::any_of(exclRef_, [](auto v) { return v; })) return {};
  const auto edge = [&](int y) {
    int changes = 0;
    for (int c = 0; c < cells_; ++c)
      changes += absDiff(cur.cellRow(y)[c], cur.cellRow(y - 1)[c]) > unsigned(opts_.cellTolerance) &&
                 absDiff(ref.cellRow(y)[c], ref.cellRow(y - 1)[c]) > unsigned(opts_.cellTolerance);
    return changes * 2 >= cells_;
  };
  const int R = opts_.blockRows;
  int a = 0, b = height_;
  while (a < height_ / 4 && cur.sameRow(a, ref, a)) {
    ++a;
    if (a % R == 0 && edge(a)) break;
  }
  while (b > height_ * 3 / 4 && cur.sameRow(b - 1, ref, b - 1)) {
    --b;
    if (b % R == 0 && edge(b)) break;
  }
  if (!a || b == height_ || a % R || b % R || !edge(a) || !edge(b)) return {};
  // A transition in the middle must occur only once in either frame.
  const int mid = (a + b) / 2;
  const auto match = [&](int direction) {
    int anchor = direction > 0 ? mid : mid - 1;
    while (std::abs(anchor - mid) < (b - a) / 8 && cur.sameRow(anchor, cur, anchor - 1)) anchor += direction;
    if (std::abs(anchor - mid) >= (b - a) / 8) return 0;
    int step = 0;
    for (int y = a + 1; y < b; ++y) {
      if (y != anchor && cur.sameRow(anchor, cur, y) && cur.sameRow(anchor - 1, cur, y - 1)) return 0;
      if (cur.sameRow(anchor, ref, y) && cur.sameRow(anchor - 1, ref, y - 1)) {
        if (step || y == anchor) return 0;
        step = y - anchor;
      }
    }
    return step;
  };
  int step = match(1);
  // On a forward step of half the body only the upper half overlaps.
  if (!step) step = match(-1);
  if (!step || 2 * std::abs(step) > b - a) return {};
  int left = 0, right = 0;
  for (int y = a; y < b; ++y) {
    if (y + step >= a && y + step < b && !cur.sameRow(y, ref, y + step)) return {};
    const auto changed = [&](int start) {
      for (int c = start; c < start + cells_ / 4; ++c)
        if (absDiff(cur.cellRow(y)[c], ref.cellRow(y)[c]) > unsigned(opts_.cellTolerance)) return true;
      return false;
    };
    left += changed(0);
    right += changed(cells_ - cells_ / 4);
  }
  if (std::min(left, right) < opts_.minEvidenceRows) return {};
  return {a, b, step};
}

// A small mark moving by exactly one period leaves two sets of changed
// rows: where it was and where it arrived. They must be translations of
// each other, and only one direction may explain the entire overlap.
int ScrollTracker::markShift(const Signature& cur, const Signature& ref) const {
  if (texturedRows_.back() < opts_.minEvidenceRows || !excludedRect_.empty()) return 0;
  std::vector<int> changed;
  for (int y = 0; y < height_; ++y)
    if (!cur.sameRow(y, ref, y)) changed.push_back(y);
  const size_t half = changed.size() / 2;
  if (half < 2 || changed.size() % 2) return 0;
  const int distance = changed[half] - changed[0];
  if (distance < opts_.blockRows || distance * 2 > height_) return 0;
  for (size_t i = 0; i < half; ++i)
    if (changed[i + half] - changed[i] != distance ||
        !cur.sameRow(changed[i], ref, changed[i + half]) ||
        !cur.sameRow(changed[i + half], ref, changed[i])) return 0;
  const auto exact = [&](int d) {
    for (int y = std::max(0, -d); y < std::min(height_, height_ - d); ++y)
      if (!cur.sameRow(y, ref, y + d)) return false;
    return true;
  };
  const bool down = exact(distance), up = exact(-distance);
  return down == up ? 0 : down ? distance : -distance;
}

}  // namespace putgd::scroll

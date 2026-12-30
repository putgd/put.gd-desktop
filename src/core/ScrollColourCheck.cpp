// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollStore.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace putgd::scroll {

bool ScrollTracker::wrongColourFill(const std::vector<uint64_t>& unwritten,
                                    const std::vector<uint8_t>& staticCols) const {
  // #3719 / #3657: when a page's background changes colour on the way down
  // (e.g. light to dark) while pinned bars or floating controls stay in the
  // opening colour, flushPending() restricts out-of-area plain votes to the
  // opening colour and finish()'s hole pass can smear that colour into the
  // switched section. Detect cells filled that way without changing a pixel.
  const long long totalH = bottom_ - top_;
  const long long loRow = height_ / 2;
  const long long hiRow = totalH - height_ / 2;
  const int C = cells_, P = opts_.cellPx, words = store_->words;
  if (hiRow <= loRow || cellHi_ <= cellLo_ || staticCols.size() != size_t(C) ||
      unwritten.size() != size_t(totalH) * size_t(words))
    return false;

  constexpr int kSwitchContrast = 56;  // ~22% of 0..255 luma: past light-grey box borders, catches dark/tinted bands
  constexpr int kMinRowBgCells = 8;    // >= 64 px of in-area plain cells to establish a row's background
  constexpr int kNearColRows = 128;    // vertical reach in the same column proving it belongs to the switched section
  constexpr int kColSampleStride = 4;
  constexpr int kMinColSamples = 4;
  constexpr int kMinRowWrongCells = 4;  // >= 32 px wide on one row
  constexpr int kMinWrongRows = 8;      // one full 8-row tracker block tall

  const int binTol = std::clamp(opts_.cellTolerance / 64, 1, 64);
  const int pageBin0 = std::min(255, int(pageCell_ / 64));
  const size_t interiorH = size_t(hiRow - loRow);

  const auto isUnwritten = [&](long long ri, int c) {
    return ((unwritten[size_t(ri) * size_t(words) + size_t(c >> 6)] >> (c & 63)) & 1) != 0;
  };
  // 0: hole filled in finish(); 1: out-of-area plain vote; 2: in-area plain vote; 3: frame/pinned/end write.
  const auto cellKind = [&](long long ri, int c) -> uint8_t {
    if (!isUnwritten(ri, c)) return 3;
    const long long p = top_ + ri;
    if (!store_->plain(p, c)) return 0;
    return store_->leadFromArea(p, c) ? 2 : 1;
  };
  const auto plainValAt = [&](long long ri, int c) -> uint8_t {
    return store_->plainVal[size_t(top_ + ri - store_->origin) * size_t(C) + size_t(c)];
  };

  // Per interior row: modal brightness of non-static in-area plain cells, kept
  // only where it departs clearly from the opening page background.
  std::vector<int16_t> rowBg(interiorH, -1);
  bool anySwitched = false;
  for (long long ri = loRow; ri < hiRow; ++ri) {
    std::array<int, 256> bins{};
    int cnt = 0;
    for (int c = cellLo_; c < cellHi_; ++c) {
      if (staticCols[size_t(c)] || cellKind(ri, c) != 2) continue;
      ++bins[plainValAt(ri, c)];
      ++cnt;
    }
    if (cnt < kMinRowBgCells) continue;
    int best = -1, bestN = 0, cur = 0;
    for (int b = 0; b <= std::min(255, binTol); ++b) cur += bins[size_t(b)];
    for (int b = 0; b < 256; ++b) {
      if (cur > bestN) {
        bestN = cur;
        best = b;
      }
      if (b - binTol >= 0) cur -= bins[size_t(b - binTol)];
      if (b + binTol + 1 < 256) cur += bins[size_t(b + binTol + 1)];
    }
    if (best >= 0 && 2 * bestN >= cnt && std::abs(best - pageBin0) >= kSwitchContrast) {
      rowBg[size_t(ri - loRow)] = int16_t(best);
      anySwitched = true;
    }
  }
  if (!anySwitched) return false;

  // Read back final canvas brightness only for switched interior rows that
  // actually have a non-static hole cell.
  std::vector<int> holeRowIdx(interiorH, -1);
  std::vector<int16_t> holeLum;
  std::vector<uint8_t> rowBuf;
  for (long long ri = loRow; ri < hiRow; ++ri) {
    if (rowBg[size_t(ri - loRow)] < 0) continue;
    bool hasHole = false;
    for (int c = cellLo_; c < cellHi_; ++c) {
      if (!staticCols[size_t(c)] && cellKind(ri, c) == 0) {
        hasHole = true;
        break;
      }
    }
    if (!hasHole) continue;
    if (rowBuf.empty()) rowBuf.resize(size_t(width_) * 4);
    if (!canvas_.readRow(top_ + ri, rowBuf.data())) continue;
    const int idx = int(holeLum.size() / size_t(C));
    holeRowIdx[size_t(ri - loRow)] = idx;
    holeLum.resize(size_t(idx + 1) * size_t(C), -1);
    int16_t* dst = &holeLum[size_t(idx) * size_t(C)];
    for (int c = cellLo_; c < cellHi_; ++c) {
      if (!staticCols[size_t(c)] && cellKind(ri, c) == 0) {
        const int x = std::min(width_ - 1, c * P + P / 2);
        const uint8_t* q = &rowBuf[size_t(x) * 4];
        dst[c] = int16_t((int(q[0]) + 2 * int(q[1]) + int(q[2])) / 4);
      }
    }
  }

  const auto wrongCellAt = [&](long long ri, int c) -> bool {
    const int rbg = rowBg[size_t(ri - loRow)];
    if (rbg < 0) return false;
    const uint8_t k = cellKind(ri, c);
    if (k != 0 && k != 1) return false;
    int v = -1;
    if (k == 1) {
      v = plainValAt(ri, c);
    } else {
      if (store_->hidden(top_ + ri, c)) return false;
      const int idx = holeRowIdx[size_t(ri - loRow)];
      if (idx >= 0) v = holeLum[size_t(idx) * size_t(C) + size_t(c)];
    }
    return v >= 0 && std::abs(v - rbg) >= kSwitchContrast;
  };

  // Modal brightness of in-area plain cells in column `c` over [a, b), sampled
  // from the edge closest to the non-plain run.
  const auto colWindowModal = [&](int c, long long a, long long b, bool fromBottom) -> int {
    a = std::max<long long>(0, a);
    b = std::min<long long>(totalH, b);
    std::array<int, kNearColRows / kColSampleStride + 1> vals{};
    int nv = 0;
    if (fromBottom) {
      for (long long q = b - 1; q >= a && nv < int(vals.size()); q -= kColSampleStride)
        if (cellKind(q, c) == 2) vals[size_t(nv++)] = plainValAt(q, c);
    } else {
      for (long long q = a; q < b && nv < int(vals.size()); q += kColSampleStride)
        if (cellKind(q, c) == 2) vals[size_t(nv++)] = plainValAt(q, c);
    }
    if (nv < kMinColSamples) return -1;
    int bestV = -1, bestN = 0;
    for (int i = 0; i < nv; ++i) {
      int n = 0;
      for (int j = 0; j < nv; ++j)
        if (std::abs(vals[j] - vals[i]) <= 2 * binTol) ++n;
      if (n > bestN) {
        bestN = n;
        bestV = vals[i];
      }
    }
    return 2 * bestN >= nv ? bestV : -1;
  };

  // For each non-static column, check contiguous vertical spans without
  // in-area plain cells. A filled/out-of-area cell inside such a span counts as
  // wrong-colour only when the same column shows the row's switched background
  // immediately above or below the span (within kNearColRows), so permanent
  // sidebars and contrasting panels never trigger.
  std::vector<int> rowWrong(interiorH, 0);
  for (int c = cellLo_; c < cellHi_; ++c) {
    if (staticCols[size_t(c)]) continue;
    bool anyCand = false;
    for (long long ri = loRow; ri < hiRow; ++ri) {
      if (wrongCellAt(ri, c)) {
        anyCand = true;
        break;
      }
    }
    if (!anyCand) continue;

    for (long long ri = 0; ri < totalH;) {
      if (cellKind(ri, c) == 2) {
        ++ri;
        continue;
      }
      const long long r0 = ri;
      while (ri < totalH && cellKind(ri, c) != 2) ++ri;
      const long long r1 = ri;
      const long long spanLo = std::max(r0, loRow);
      const long long spanHi = std::min(r1, hiRow);
      if (spanLo >= spanHi) continue;

      bool spanHasCand = false;
      for (long long p = spanLo; p < spanHi; ++p) {
        if (wrongCellAt(p, c)) {
          spanHasCand = true;
          break;
        }
      }
      if (!spanHasCand) continue;

      const int binA = colWindowModal(c, r0 - kNearColRows, r0, true);
      const int binB = colWindowModal(c, r1, r1 + kNearColRows, false);
      if (binA < 0 && binB < 0) continue;

      for (long long p = spanLo; p < spanHi; ++p) {
        if (!wrongCellAt(p, c)) continue;
        const int rbg = rowBg[size_t(p - loRow)];
        const bool nearA = (p - r0 < kNearColRows) && binA >= 0 && std::abs(binA - rbg) <= 2 * binTol;
        const bool nearB = (r1 - 1 - p < kNearColRows) && binB >= 0 && std::abs(binB - rbg) <= 2 * binTol;
        if (nearA || nearB) ++rowWrong[size_t(p - loRow)];
      }
    }
  }

  int wrongRows = 0;
  for (int n : rowWrong)
    if (n >= kMinRowWrongCells) ++wrongRows;
  return wrongRows >= kMinWrongRows;
}

}  // namespace putgd::scroll

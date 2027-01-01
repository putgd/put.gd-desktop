// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollScores.h"
#include "ScrollStore.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <tuple>

namespace putgd::scroll {

// A slight scale change can hide a short step from the band search.
// Register the leading strip in both directions, including every neighbour
// and every repeat. The opposite end must identify the very same step
// after vertical averaging. A picture stretched by a full row gives two
// different answers; choosing either one would be a guess.
int ScrollTracker::diagramStep(const Signature& cur, const Signature& ref) const {
  const int H = cur.h, C = cellHi_ - cellLo_;
  if (H < 192 || C < 32 || lastPos_ + H != bottom_ || hasDyn_) return 0;
  for (size_t i = 0; i < closed_.size(); ++i)
    if (closed_[i] || excl_[i] || exclRef_[i]) return 0;

  // Compare 64 sums of seven rows at the trailing edge.
  // Keep the leading strip sharp: at that edge the two renderings must
  // already be close without filtering.
  const auto locate = [&](const Signature& a, int start, const Signature& b, bool smooth) {
    const int rows = smooth ? 64 : 32, span = smooth ? 7 : 1;
    const long long scale = 1LL * C * rows * span;
    const long long limit = scale * opts_.cellTolerance / 2;
    long long best = 2 * limit, second = best;
    int at = -1;
    for (int j = 0; j <= H - rows - span + 1; ++j) {
      long long error = 0;
      for (int y = 0; y < rows && error < second; ++y) {
        const auto* p = a.cellRow(start + y);
        const auto* q = b.cellRow(j + y);
        for (int x = cellLo_; x < cellHi_; ++x) {
          int delta = int(p[x]) - q[x];
          for (int k = 1; k < span; ++k) delta += int(p[k * cur.cells + x]) - q[k * cur.cells + x];
          error += std::abs(delta);
        }
      }
      if (error < best) {
        second = best;
        best = error;
        at = j;
      } else second = std::min(second, error);
    }
    if (best > limit || second - best < scale * opts_.cellTolerance / 12 ||
        (smooth ? 6 * best >= 5 * second : 2 * best >= second)) return -1;
    return at;
  };
  const int d = locate(cur, 0, ref, false);
  if (d <= 0 || d > H / 4 || locate(ref, d, cur, false) != 0) return 0;
  const int end = H - (64 + 7 - 1);
  if (locate(ref, end, cur, true) != end - d || locate(cur, end - d, ref, true) != end) return 0;

  // The two strips cannot vouch for an unrelated panel in between.
  // Check every voting column in each block, including the last partial
  // block. Compare cell brightness and the sampled RGB channels separately.
  const int overlap = H - d;
  std::vector<std::array<long long, 3>> costs(size_t((overlap - 7 + kTileRows - 1) / kTileRows));
  for (int x = cellLo_; x < cellHi_; ++x) {
    std::array<int, 4> sum{}, error{};
    const auto add = [&](int y, int sign) {
      sum[0] += sign * (int(cur.cellRow(y)[x]) - ref.cellRow(y + d)[x]);
      const uint32_t a = cur.sampleRow(y)[x], b = ref.sampleRow(y + d)[x];
      for (int k = 0; k < 3; ++k)
        sum[k + 1] += sign * 64 * (int((a >> (8 * k)) & 255) - int((b >> (8 * k)) & 255));
    };
    int count = 0;
    for (int y = 0; y < overlap; ++y) {
      add(y, 1);
      if (y < 6) continue;
      if (y >= 7) add(y - 7, -1);
      for (int k = 0; k < 4; ++k) error[k] += std::abs(sum[k]);
      if (y + 1 < overlap) {
        auto& block = costs[size_t((y - 6) / kTileRows)];
        const int z = y + d;
        block[0] += std::abs(sum[0]);
        block[1] += std::abs(sum[0] + ref.cellRow(z)[x] - ref.cellRow(z - 7)[x]);
        block[2] += std::abs(sum[0] + ref.cellRow(z - 6)[x] - ref.cellRow(z + 1)[x]);
      }
      if (++count == kTileRows || y + 1 == overlap) {
        for (int e : error)
          if (e > 7 * count * opts_.cellTolerance) return 0;
        count = 0;
        error.fill(0);
      }
    }
  }

  // A locally shifted panel must not borrow the rest of the page's vote.
  for (const auto& block : costs)
    if (block[0] >= std::min(block[1], block[2])) return 0;

  // Independent colour detail at vertical edges must travel with the
  // strip. A mean alone cannot distinguish different rows in a table.
  int anchors = 0, first = H, last = -1;
  for (int y = 1; y < H - d; ++y) {
    int lo = cellHi_, hi = -1, count = 0;
    for (int x = cellLo_; x < cellHi_; ++x) {
      const uint32_t p = cur.sampleRow(y)[x], q = ref.sampleRow(y + d)[x];
      const auto distance = [](uint32_t a, uint32_t b) {
        return std::max({absDiff(a & 255, b & 255), absDiff((a >> 8) & 255, (b >> 8) & 255),
                         absDiff(a >> 16, b >> 16)});
      };
      if (distance(p, q) > 2 || distance(p, cur.sampleRow(y - 1)[x]) <= 20 ||
          distance(q, ref.sampleRow(y + d - 1)[x]) <= 20) continue;
      const auto [blue, green, red] = std::tuple{p & 255, (p >> 8) & 255, p >> 16};
      if (std::max({blue, green, red}) - std::min({blue, green, red}) < 16) continue;
      lo = std::min(lo, x);
      hi = x;
      ++count;
    }
    if (count >= 4 && 4 * (hi - lo) >= C) {
      ++anchors;
      first = std::min(first, y);
      last = y;
    }
  }
  return anchors >= opts_.minEvidenceRows && last - first >= H / 10 ? d : 0;
}

// The normal search must have found the step. Verify it independently on
// unchanged detail (e.g. an illustration between paragraphs), before
// attributing disagreement to redrawn text or a resampled diagram.
bool ScrollTracker::verifiedRedraw(const FrameView& frame, const Signature& cur, const Signature& ref, const Candidate& c) const {
  const int d = c.d, H = cur.h, C = cur.cells;
  // A fast wheel step may leave only the last paragraph and the top of
  // the diagram in common. Only consider that shorter overlap on a new
  // stretch of page, with broad agreement and no obscured voting cells.
  const bool fast = d > H / 4;
  if (fast && (d > 3LL * H / 4 || lastPos_ + H != bottom_ || c.area < 0.90 ||
               c.coverage < 1.0 || c.cells < 0.75 || c.bands < 0.75)) return false;
  if (d <= 0 || c.rows < opts_.minEvidenceRows || c.area < 0.5 || c.coverage < 0.8 ||
      c.cells < 0.55 || c.bands < 0.5 || repeatingMatch(cur, c)) return false;
  // Use the page between the established stationary bars. The boundary
  // block can contain pixels from both the bar and the document.
  std::vector<uint8_t> chrome;
  strictRows(chrome);
  std::vector<int> bandOfCell(size_t(C), 0);
  for (int k = 0; k < cur.bands; ++k)
    for (int x = cur.bandLo[size_t(k)]; x < cur.bandLo[size_t(k) + 1]; ++x) bandOfCell[size_t(x)] = k;
  const auto visible = [&](int y, int x) {
    const size_t a = size_t(y / opts_.blockRows) * C + x;
    const size_t b = size_t((y + d) / opts_.blockRows) * C + x;
    return !chrome[a / C] && !chrome[b / C] && !closed16_[a] && !closed16_[b] && !exclRef_[b] &&
           !(hasDyn_ && store_->isDyn(lastPos_ + y + d, bandOfCell[size_t(x)]));
  };
  int anchors = 0, first = H, last = -1, probes = 0;
  const int required = fast ? 2 * opts_.minEvidenceRows : opts_.minEvidenceRows;
  int exactRows = 0;
  int inf = 0, strict = 0, loose = 0, flips = 0, edges = 0, plain = 0, same = 0;
  std::vector<int> cols;
  for (int y = 1; y < H - d; ++y) {
    cols.clear();
    bool exact = true;
    for (int x = cellLo_; x < cellHi_; ++x) {
      if (!visible(y, x)) {
        if (fast) return false;
        continue;
      }
      const int z = y + d;
      const auto a = cur.cellRow(y)[x], b = ref.cellRow(z)[x];
      const unsigned diff = absDiff(a, b);
      if (diff || cur.sampleRow(y)[x] != ref.sampleRow(z)[x]) exact = false;
      if (!(cur.cellTexRow(y)[x] | ref.cellTexRow(z)[x])) {
        ++plain;
        same += diff <= unsigned(opts_.cellTolerance);
        continue;
      }
      ++inf;
      strict += diff <= unsigned(opts_.cellTolerance);
      loose += diff <= 2 * unsigned(opts_.cellTolerance);
      if (diff == 0 && cur.sampleRow(y)[x] == ref.sampleRow(z)[x] && visible(y - 1, x) &&
          absDiff(a, cur.cellRow(y - 1)[x]) > unsigned(opts_.cellTexture) &&
          cur.cellRow(y - 1)[x] == ref.cellRow(z - 1)[x] && cur.sampleRow(y - 1)[x] == ref.sampleRow(z - 1)[x])
        cols.push_back(x);
      // An LCD glyph has a blue fringe on the side where green rises
      // to the right, and red where it falls. Count only samples that
      // changed from near-neutral, and check against both adjacent pixels.
      const int ix = x * opts_.cellPx + opts_.cellPx / 2;
      if (opts_.cellPx < 3 || ix <= 0 || ix + 1 >= width_) continue;
      const uint8_t* p = frame.row(y) + 4 * ix;
      const uint32_t old = ref.sampleRow(z)[x];
      if (std::abs(p[0] - p[2]) > 32 && std::abs(int(old & 255) - int((old >> 16) & 255)) < 24) {
        ++flips;
        edges += (p[0] - p[2]) * (p[5] - p[-3]) > 0;
      }
    }
    // Several exact two-row changes spread across the page make one
    // landmark. Bound the number of full-height searches on a near-repeat.
    if (cols.size() < 4 || 4 * (cols.back() - cols.front()) < cellHi_ - cellLo_) continue;
    if (exact) ++exactRows;
    // For a long step every landmark must itself be an intact row.
    if (fast && !exact) continue;
    if (anchors >= required && (last - first >= H / 10 || y - first < H / 10)) continue;
    if (++probes > 4 * opts_.minEvidenceRows) return false;
    // Check every row in both pictures, including neighbours and repeats
    // that did not survive the coarse search.
    const auto unique = [&](const Signature& s, int row) {
      for (int i = 1; i < H; ++i) {
        if (i == row) continue;
        if (std::all_of(cols.begin(), cols.end(), [&](int x) {
              return s.cellRow(i)[x] == cur.cellRow(y)[x] && s.cellRow(i - 1)[x] == cur.cellRow(y - 1)[x];
            })) return false;
      }
      return true;
    };
    if (unique(cur, y) && unique(ref, y + d)) {
      first = std::min(first, y);
      last = y;
      ++anchors;
    }
  }
  if (anchors < required || last - first < H / 10 || inf < 256 || same < opts_.stillShare * plain)
    return false;
  if (!fast && strict >= 0.70 * inf && loose >= opts_.stillShare * inf && flips >= 0.20 * inf && edges >= 0.95 * flips)
    return true;

  // Firefox can switch filters on a scaled diagram as scrolling starts.
  // Require unchanged textured rows outside it. Inside it the differences
  // must run both ways and cancel locally at this exact offset. A similar
  // picture shifted by a row must not borrow the unchanged text's vote.
  if (fast) {
    if (6LL * exactRows < H - d || strict < 0.80 * inf || same != plain) return false;
  } else if (exactRows < H / 10) return false;
  int sampled = 0, smooth = 0, above = 0, below = 0, brighter = 0, darker = 0;
  const auto limit = 7LL * opts_.cellTolerance;
  for (int y = 4; y + d + 4 < H; ++y) {
    const int z = y + d;
    for (int x = cellLo_; x < cellHi_; ++x) {
      const int delta = int(cur.cellRow(y)[x]) - ref.cellRow(z)[x];
      if (!delta || !(cur.cellTexRow(y)[x] | ref.cellTexRow(z)[x])) continue;
      bool clear = true;
      for (int i = -4; i <= 4; ++i) {
        if (!visible(y + i, x)) { clear = false; break; }
      }
      if (!clear) continue;
      int sum = 0;
      for (int i = -3; i <= 3; ++i) sum += int(cur.cellRow(y + i)[x]) - ref.cellRow(z + i)[x];
      ++sampled;
      smooth += std::abs(sum) <= limit;
      above += std::abs(sum + ref.cellRow(z + 3)[x] - ref.cellRow(z - 4)[x]) <= limit;
      below += std::abs(sum + ref.cellRow(z - 3)[x] - ref.cellRow(z + 4)[x]) <= limit;
      brighter += delta > opts_.cellTolerance;
      darker += -delta > opts_.cellTolerance;
    }
  }
  return sampled >= 256 && sampled >= inf / 5 && smooth >= (fast ? 0.99 : 0.90) * sampled &&
         std::max(above, below) < smooth - sampled / 5 && std::min(brighter, darker) > sampled / 10;
}

}  // namespace putgd::scroll

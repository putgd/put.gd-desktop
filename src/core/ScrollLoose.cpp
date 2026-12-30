// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollFrame.h"
#include "ScrollStore.h"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <numeric>

namespace putgd::scroll {

// Groups of the mask's connected parts that are one pinned thing: parts that
// share columns, one close above the other, or a side bar's list items with
// their edges aligned (as finish() groups them), both narrow or both wide. Returns the number of groups;
// groupOf is -1 off the mask.
int ScrollTracker::pinnedGroups(const std::vector<uint8_t>& mask, std::vector<int>& groupOf) const {
  const int C = cells_, R = blockRowCount_;
  groupOf.assign(size_t(R) * C, -1);
  struct Box {
    int r0 = 1 << 30, r1 = -1, c0 = 1 << 30, c1 = -1;
  };
  std::vector<Box> parts;
  std::vector<int> stack;
  for (int i = 0; i < R * C; ++i) {
    if (!mask[size_t(i)] || groupOf[size_t(i)] >= 0) continue;
    const int id = int(parts.size());
    parts.push_back({});
    groupOf[size_t(i)] = id;
    stack.assign(1, i);
    while (!stack.empty()) {
      const int j = stack.back();
      stack.pop_back();
      const int r = j / C, c = j % C;
      Box& b = parts.back();
      b.r0 = std::min(b.r0, r);
      b.r1 = std::max(b.r1, r);
      b.c0 = std::min(b.c0, c);
      b.c1 = std::max(b.c1, c);
      const int nb[4] = {r > 0 ? j - C : -1, r + 1 < R ? j + C : -1, c > 0 ? j - 1 : -1, c + 1 < C ? j + 1 : -1};
      for (int k : nb)
        if (k >= 0 && mask[size_t(k)] && groupOf[size_t(k)] < 0) {
          groupOf[size_t(k)] = id;
          stack.push_back(k);
        }
    }
  }
  // A part that fills far more of one block row than of the next is two
  // things that touch (a sticky header across the frame over the contents
  // and tools columns beside the page): from the row where its blocks double
  // or halve, by at least 16, the rows are a part of their own; and its
  // pieces that only the header joined are parts of their own too.
  {
    const size_t n = parts.size();
    std::vector<int> piece(groupOf.size(), -1);
    int pieces = 0;
    for (size_t i = 0; i < n; ++i) {
      int id = pieces++, prev = -1;
      for (int r = parts[i].r0; r <= parts[i].r1; ++r) {
        int count = 0;
        for (int c = parts[i].c0; c <= parts[i].c1; ++c) count += groupOf[size_t(r) * C + c] == int(i);
        if (count == 0) {
          prev = -1;
          continue;
        }
        const int more = std::max(count, prev), fewer = std::min(count, prev);
        if (prev > 0 && more >= 2 * fewer && more - fewer >= 16) id = pieces++;
        prev = count;
        for (int c = parts[i].c0; c <= parts[i].c1; ++c)
          if (groupOf[size_t(r) * C + c] == int(i)) piece[size_t(r) * C + c] = id;
      }
    }
    if (pieces > int(n)) {
      // Connected within a piece.
      parts.clear();
      std::fill(groupOf.begin(), groupOf.end(), -1);
      for (int i = 0; i < R * C; ++i) {
        if (piece[size_t(i)] < 0 || groupOf[size_t(i)] >= 0) continue;
        const int id = int(parts.size());
        parts.push_back({});
        groupOf[size_t(i)] = id;
        stack.assign(1, i);
        while (!stack.empty()) {
          const int j = stack.back();
          stack.pop_back();
          const int r = j / C, c = j % C;
          Box& b = parts.back();
          b.r0 = std::min(b.r0, r);
          b.r1 = std::max(b.r1, r);
          b.c0 = std::min(b.c0, c);
          b.c1 = std::max(b.c1, c);
          const int nb[4] = {r > 0 ? j - C : -1, r + 1 < R ? j + C : -1, c > 0 ? j - 1 : -1, c + 1 < C ? j + 1 : -1};
          for (int k : nb)
            if (k >= 0 && piece[size_t(k)] == piece[size_t(j)] && groupOf[size_t(k)] < 0) {
              groupOf[size_t(k)] = id;
              stack.push_back(k);
            }
        }
      }
    }
  }
  std::vector<int> up(parts.size());
  std::iota(up.begin(), up.end(), 0);
  const auto find = [&](int i) {
    while (up[size_t(i)] != i) i = up[size_t(i)] = up[size_t(up[size_t(i)])];
    return i;
  };
  for (size_t a = 0; a < parts.size(); ++a)
    for (size_t b = a + 1; b < parts.size(); ++b) {
      const Box& A = parts[a];
      const Box& B = parts[b];
      const int overlap = std::min(A.c1, B.c1) - std::max(A.c0, B.c0) + 1;
      const int narrower = std::min(A.c1 - A.c0, B.c1 - B.c0) + 1;
      const int gap = std::max(A.r0, B.r0) - std::min(A.r1, B.r1) - 1;
      const int wa = A.c1 - A.c0 + 1, wb = B.c1 - B.c0 + 1;
      const bool list = std::max(wa, wb) * 3 < C && (std::abs(A.c0 - B.c0) <= 2 || std::abs(A.c1 - B.c1) <= 2);
      // Never a bar across the frame with a column beside the page (the
      // browser's toolbar or a banner and a contents column): they move apart.
      const bool kind = (wa * 3 < C) == (wb * 3 < C);
      if (!kind || overlap * 2 < narrower || (gap > R / 4 && !list)) continue;
      // Nor across a bar that lies between them (MDN: the header's own
      // buttons above its toolbar across the frame, and the contents column
      // below it): the rows between them are not a gap, they are the bar's.
      bool across = false;
      if (gap > 0)
        for (size_t x = 0; x < parts.size() && !across; ++x) {
          const Box& X = parts[x];
          if (x == a || x == b || (X.c1 - X.c0 + 1) * 3 < C) continue;
          across = X.r1 >= std::min(A.r1, B.r1) + 1 && X.r0 <= std::max(A.r0, B.r0) - 1 && X.c1 >= std::max(A.c0, B.c0) &&
                   X.c0 <= std::min(A.c1, B.c1);
        }
      if (!across) up[size_t(find(int(a)))] = find(int(b));
    }
  std::vector<int> number(parts.size(), -1);
  int groups = 0;
  for (size_t i = 0; i < parts.size(); ++i)
    if (number[size_t(find(int(i)))] < 0) number[size_t(find(int(i)))] = groups++;
  for (int& g : groupOf)
    if (g >= 0) g = number[size_t(find(g))];
  return groups;
}

// The share of a loose part's textured cells that the frame shows the same,
// `s` rows below where it was pinned; those that lie outside the frame, or
// behind another part that stays on the screen (a contents column sliding up
// under the sticky header as the page's end carries it off), are not
// compared. Gives up (0) once it cannot reach `floor`.
double ScrollTracker::looseShare(const Loose& part, const Signature& cur, int s, double floor, int* compared) const {
  const unsigned tol = unsigned(opts_.cellTolerance);
  const size_t n = part.values.size();
  const long long allowed = (long long)((1.0 - floor) * double(n));
  long long agree = 0, miss = 0;
  int seen = 0;
  for (size_t k = 0; k < n; ++k) {
    const int y = part.ys[k] + s;
    if (y < 0 || y >= height_ || hiddenAt(part, y, part.cs[k])) continue;
    ++seen;
    if (absDiff(cur.cellRow(y)[part.cs[k]], part.values[k]) <= tol) {
      ++agree;
    } else if (++miss > allowed) {
      if (compared) *compared = seen;
      return 0;
    }
  }
  if (compared) *compared = seen;
  return seen ? double(agree) / seen : 0;
}

// Whether frame row y, cell c is a spot where the screen cannot show `part`:
// not its own place (a column's rectangle, a bar's blocks), not where a loose
// part lay in the last placed frame, and not the page's area there (what
// stays on the screen: a header and its plain top margin, a bar).
bool ScrollTracker::hiddenAt(const Loose& part, int y, int c) const {
  const int C = cells_, br = std::min(y / opts_.blockRows, blockRowCount_ - 1);
  const size_t i = size_t(br) * C + c;
  if (followArea_.empty()) return false;
  if ((followArea_[size_t(br) * store_->words + size_t(c >> 6)] >> (c & 63)) & 1) return false;
  if (i < ghostPrev_.size() && ghostPrev_[i]) return false;
  if (br < part.r0 || br > part.r1 || c < part.c0 || c > part.c1) return true;
  const int w = part.c1 - part.c0 + 1;
  if (w * 3 < C) return false;
  return !part.blocks[size_t(br - part.r0) * size_t(w) + size_t(c - part.c0)];
}

// The offset in [lo, hi] at which the frame shows a loose part, the best by
// share, at least kLooseShare over kLooseCells cells and minEvidenceRows rows
// of it; INT_MIN where there is none.
int ScrollTracker::findLoose(const Loose& part, const Signature& cur, int prefer, int lo, int hi) const {
  lo = std::max(lo, -height_ + 1);
  hi = std::min(hi, height_ - 1);
  int best = INT_MIN;
  double bestShare = 0;
  for (int s = lo; s <= hi; ++s) {
    int compared = 0;
    const double share = looseShare(part, cur, s, kLooseShare, &compared);
    // An equal share (a list of equal items a period apart) goes to the
    // offset nearest the expected one, not to the order of the search.
    if (share < kLooseShare || compared < kLooseCells || share < bestShare ||
        (share == bestShare && (best == INT_MIN || std::abs(s - prefer) >= std::abs(best - prefer))))
      continue;
    // Rows of it in the frame: enough of the part to tell its place (its
    // samples go cell by cell, so a row is counted once however many cells
    // of it there are).
    int rows = 0;
    std::vector<uint8_t> seen(size_t(height_), 0);
    for (size_t k = 0; k < part.ys.size(); ++k) {
      const int y = part.ys[k] + s;
      if (y < 0 || y >= height_ || seen[size_t(y)] || hiddenAt(part, y, part.cs[k])) continue;
      seen[size_t(y)] = 1;
      ++rows;
    }
    if (rows < opts_.minEvidenceRows) continue;
    best = s;
    bestShare = share;
  }
  return best;
}

}  // namespace putgd::scroll

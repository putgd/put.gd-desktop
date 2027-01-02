// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollFrame.h"
#include "ScrollStore.h"

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdlib>
#include <numeric>
#include <utility>

namespace putgd::scroll {

namespace {
// Pictures of parts that came loose kept for finish(): a page that lets go of
// its columns again and again keeps the latest.
constexpr size_t kKeptPictures = 16;
// A move of the whole view goes on for at most this many placed frames that
// keep moving its way.
constexpr int kViewRunFrames = 8;
int floorDiv(int a, int b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
}  // namespace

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

// The blocks a loose part lies over in the frame, now: a narrow one (a side
// bar's list, under a third of the width) its whole rectangle, also the rows
// between its learned items that steps over half the frame never showed twice.
void ScrollTracker::markLoose(const Loose& part) {
  const int C = cells_, R = opts_.blockRows, Rb = blockRowCount_;
  const int w = part.c1 - part.c0 + 1;
  const bool column = w * 3 < C;
  for (int br = part.r0; br <= part.r1; ++br)
    for (int c = part.c0; c <= part.c1; ++c) {
      if (!column && !part.blocks[size_t(br - part.r0) * w + (c - part.c0)]) continue;
      const int y0 = br * R + part.shift, y1 = std::min(br * R + R, height_) - 1 + part.shift;
      if (y1 < 0 || y0 >= height_) continue;
      for (int b = std::max(0, floorDiv(y0, R)); b <= std::min(Rb - 1, floorDiv(y1, R)); ++b) ghost_[size_t(b) * C + c] = 1;
    }
}

// Before a placed frame is learned from and composed: the pinned parts that
// came loose since the last placed frame, and where the loose ones are now.
void ScrollTracker::followPinned(const Signature& cur, const Signature& ref, int d) {
  const int C = cells_, R = opts_.blockRows, H = height_;
  // Where a part can be seen (hiddenAt): the page's area and where the loose
  // parts lay, as the last placed frame left them.
  pageArea(followArea_);
  ghostPrev_ = ghost_;
  const std::vector<uint8_t>& ghostBefore = ghostPrev_;
  std::fill(ghost_.begin(), ghost_.end(), 0);
  viewMoved_ = false;
  bool maskChanged = false;
  // The loose parts: they move with the page at most, from where they were.
  for (size_t k = 0; k < loose_.size();) {
    Loose& part = loose_[k];
    const int s = findLoose(part, cur, part.shift - d, std::min(part.shift, part.shift - d) - kLooseSlack,
                            std::max(part.shift, part.shift - d) + kLooseSlack);
    const bool topSticky = part.r0 * opts_.blockRows * 2 < H;
    if (s == INT_MIN || (s != 0 && (topSticky ? s > 0 : s < 0))) {  // gone, no longer the same, or back past its pinned place
      loose_.erase(loose_.begin() + std::ptrdiff_t(k));
      continue;
    }
    if (s == 0) {  // stopped where it was pinned: pinned again
      const int w = part.c1 - part.c0 + 1;
      for (int br = part.r0; br <= part.r1; ++br)
        for (int c = part.c0; c <= part.c1; ++c) {
          const size_t i = size_t(br) * C + c;
          if (!part.blocks[size_t(br - part.r0) * w + (c - part.c0)] || excl_[i]) continue;
          pinned_[i] = 1;
          stayed_[i] = uint8_t(opts_.pinAfterSteps);
        }
      maskChanged = true;
      loose_.erase(loose_.begin() + std::ptrdiff_t(k));
      continue;
    }
    // A loose part that stops moving while the page keeps scrolling has stuck
    // again at a new row (a header whose top banner scrolled off). Re-pin only
    // the shifted blocks whose textured cells still match there and let go of
    // the rest of its old footprint so ghost_ never stays frozen over the page.
    if (d != 0) {
      if (std::abs(s - part.stillAnchor) <= 1) {
        ++part.stillSteps;
        part.stillScroll += d;
      } else {
        part.stillAnchor = s;
        part.stillSteps = 0;
        part.stillScroll = 0;
      }
      if (part.stillSteps >= opts_.pinAfterSteps && std::abs(part.stillScroll) >= 2 * R) {
        const unsigned tol = unsigned(opts_.cellTolerance);
        const int Rb = blockRowCount_;
        std::vector<int> blkTotal(size_t(Rb) * size_t(C), 0), blkAgree(size_t(Rb) * size_t(C), 0);
        for (size_t q = 0; q < part.ys.size(); ++q) {
          const int y = part.ys[q] + s;
          if (y < 0 || y >= H) continue;
          const size_t bi = size_t(std::min(y / R, Rb - 1)) * size_t(C) + size_t(part.cs[q]);
          ++blkTotal[bi];
          if (absDiff(cur.cellRow(y)[part.cs[q]], part.values[q]) <= tol) ++blkAgree[bi];
        }
        for (size_t i = 0; i < blkTotal.size(); ++i) {
          if (blkTotal[i] == 0 || excl_[i] || blkAgree[i] * 10 < blkTotal[i] * 8) continue;
          pinned_[i] = 1;
          stayed_[i] = uint8_t(opts_.pinAfterSteps);
          picAt_[i] = 0;
        }
        maskChanged = true;
        loose_.erase(loose_.begin() + std::ptrdiff_t(k));
        continue;
      }
    }
    part.shift = s;
    markLoose(part);
    ++k;
  }
  // The pinned parts: still where they were pinned, or come loose. Their
  // pictures are of the blocks that are pinned themselves (not the holes and
  // the edge the closed mask adds: the page beside a part moves on), and a
  // part comes loose only from where the last placed frame showed it.
  bool anyClosed = false;
  for (uint8_t v : closed_) anyClosed |= v != 0;
  if (anyClosed) {
    const uint32_t last = frameSerial_, now = frameSerial_ + 1;
    std::vector<int> groupOf;
    const int groups = pinnedGroups(closed_, groupOf);
    std::vector<Loose> found(static_cast<size_t>(groups));
    for (Loose& g : found) {
      g.r0 = g.c0 = 1 << 30;
      g.r1 = g.c1 = -1;
    }
    for (size_t i = 0; i < groupOf.size(); ++i) {
      const int g = groupOf[i];
      if (g < 0) continue;
      Loose& part = found[size_t(g)];
      const int br = int(i) / C, c = int(i) % C;
      part.r0 = std::min(part.r0, br);
      part.r1 = std::max(part.r1, br);
      part.c0 = std::min(part.c0, c);
      part.c1 = std::max(part.c1, c);
      // Pinned since the last pair: the last placed frame shows it where it is pinned.
      if (pinned_[i] && !picAt_[i]) {
        picAt_[i] = last;
        for (int y = br * R; y < std::min(H, (br + 1) * R); ++y) {
          pinPic_[size_t(y) * C + c] = ref.cellRow(y)[c];
          pinTex_[size_t(y) * C + c] = uint8_t(ref.cellTexRow(y)[c] != 0);
        }
      }
    }
    // Where each part that can be followed is: 0 in place, the offset it
    // moved to, or INT_MIN (cannot tell).
    std::vector<int> shiftOf(static_cast<size_t>(groups), INT_MIN);
    // Found only further than the page moved: it can only have moved with the whole view.
    std::vector<int> viewOnly(static_cast<size_t>(groups), INT_MIN);
    std::vector<uint8_t> followable(static_cast<size_t>(groups), 0);
    for (int g = 0; g < groups; ++g) {
      Loose& part = found[size_t(g)];
      const int w = part.c1 - part.c0 + 1;
      part.blocks.assign(size_t(part.r1 - part.r0 + 1) * w, 0);
      size_t stale = 0;
      for (int br = part.r0; br <= part.r1; ++br)
        for (int c = part.c0; c <= part.c1; ++c) {
          const size_t i = size_t(br) * C + c;
          if (groupOf[i] != g) continue;
          part.blocks[size_t(br - part.r0) * w + (c - part.c0)] = 1;
          if (!pinned_[i] || !picAt_[i]) continue;
          for (int y = br * R; y < std::min(H, (br + 1) * R); ++y)
            if (pinTex_[size_t(y) * C + c]) {
              part.ys.push_back(y);
              part.cs.push_back(c);
              part.values.push_back(pinPic_[size_t(y) * C + c]);
              stale += picAt_[i] != last;
            }
        }
      if (int(part.values.size()) < kLooseCells) continue;  // too little of it to follow
      followable[size_t(g)] = 1;
      int compared = 0;
      const double here = looseShare(part, cur, 0, 0.0, &compared);
      int s = INT_MIN;
      if (here < kInPlace && 10 * stale <= part.values.size()) {
        s = findLoose(part, cur, -d, std::min(0, -d) - kLooseSlack, std::max(0, -d) + kLooseSlack);
        // An internal list shifting inside a narrow fixed panel (such as a live
        // chat advancing one message) leaves both its top and bottom chrome in
        // place at s == 0 while the messages match at s != 0 (#3759). Requiring
        // both ends keeps a sticky side menu beneath a fixed top bar free to
        // come loose when a footer pushes its lower end upward.
        if (s != INT_MIN && std::abs(s) >= R && (part.c1 - part.c0 + 1) * 2 < C) {
          const int topEdge = std::min(std::max(1, H / 12), 40);
          const int botEdge = std::min(std::max(1, H / 10), 64);
          const unsigned tol = unsigned(opts_.cellTolerance);
          const unsigned bgCell = pageSwitched_ ? activeBgCell_ : pageCell_;
          const auto endStayed = [&](int y0, int y1) {
            int n = 0, stay = 0, uniqueStay = 0;
            for (int y = y0; y < y1; ++y) {
              const int br = std::min(y / R, blockRowCount_ - 1);
              for (int c = part.c0; c <= part.c1; ++c) {
                const size_t i = size_t(br) * C + size_t(c);
                if (excl_[i] || exclRef_[i]) continue;
                const uint16_t cv = cur.cellRow(y)[c], rv = ref.cellRow(y)[c];
                if (!cur.cellTexRow(y)[c] && !ref.cellTexRow(y)[c] &&
                    absDiff(cv, bgCell) <= tol && absDiff(rv, bgCell) <= tol)
                  continue;
                ++n;
                const bool at0 = absDiff(cv, rv) <= tol;
                const bool fromShift = y - s >= 0 && y - s < H && absDiff(cv, ref.cellRow(y - s)[c]) <= tol;
                const bool fromPage = y + d >= 0 && y + d < H && absDiff(cv, ref.cellRow(y + d)[c]) <= tol;
                stay += at0;
                uniqueStay += at0 && !fromShift && !fromPage;
              }
            }
            return uniqueStay >= 16 && stay * 20 >= n * 17;
          };
          if (endStayed(0, topEdge) && endStayed(H - botEdge, H)) s = INT_MIN;
        }
        // Not within the page's move: perhaps the whole view moved (below).
        if (s == INT_MIN) {
          const int wide = findLoose(part, cur, -d, -H / 4, H / 4);
          if (wide != INT_MIN && wide != 0) viewOnly[size_t(g)] = wide;
        }
      }
      if (s == INT_MIN || s == 0) {
        // Where it was pinned: its picture as the frame shows it now (a
        // contents column's highlighted entry moves on).
        if (here >= kPictureKeep)
          for (int br = part.r0; br <= part.r1; ++br)
            for (int c = part.c0; c <= part.c1; ++c) {
              const size_t i = size_t(br) * C + c;
              if (groupOf[i] != g || !pinned_[i]) continue;
              picAt_[i] = now;
              for (int y = br * R; y < std::min(H, (br + 1) * R); ++y) {
                pinPic_[size_t(y) * C + c] = cur.cellRow(y)[c];
                pinTex_[size_t(y) * C + c] = uint8_t(cur.cellTexRow(y)[c] != 0);
              }
            }
        if (here >= kInPlace) shiftOf[size_t(g)] = 0;
        continue;
      }
      shiftOf[size_t(g)] = s;
    }
    // Every part that can be followed moved by one offset in one frame: the
    // browser's view moved (an information bar opened above the page and
    // pushed it down, fixed parts and all: Firefox's DRM bar on the Al
    // Jazeera article). Nothing came loose: where they lie now they are not
    // the page in this frame, and they stay pinned (learned again where they
    // stand from now on).
    // A bar across the frame (a header, a banner: two thirds of its width or
    // more) is among the parts that moved: side columns that let go together
    // where their column ends, however wide, move with the page as the view
    // does, and are no view move.
    const auto barPart = [&](int g) { return (found[size_t(g)].c1 - found[size_t(g)].c0 + 1) * 3 >= 2 * C; };
    int moved = 0, still = 0, common = INT_MIN;
    bool same = true, barMoved = false;
    for (int g = 0; g < groups; ++g) {
      if (!followable[size_t(g)]) continue;
      const int s = shiftOf[size_t(g)] != INT_MIN ? shiftOf[size_t(g)] : viewOnly[size_t(g)];
      if (s == INT_MIN || s == 0) {
        still += s == 0;
        continue;
      }
      ++moved;
      barMoved |= barPart(g);
      if (common == INT_MIN) common = s;
      same &= std::abs(s - common) <= 1;
    }
    // Or, frame to frame: more parts moved with the page by its step in this
    // pair than stayed where the last frame showed them, and none is in place
    // by its picture. An information bar that opens in steps moves the view
    // again before the parts' pictures are known where they stand now (the
    // second step of Firefox's DRM bar, whose sub-navigation would otherwise
    // pass for the page moving); what sticks to the bottom of the view stays.
    // A column that comes loose at its end moves alone: the header stays.
    int pairMoved = 0, pairStill = 0;
    bool pairBarMoved = false;
    if (d != 0) {
      const unsigned tol = unsigned(opts_.cellTolerance);
      for (int g = 0; g < groups; ++g) {
        if (!followable[size_t(g)]) continue;
        const Loose& part = found[size_t(g)];
        int stay = 0, withPage = 0, n = 0;
        for (int br = part.r0; br <= part.r1; ++br)
          for (int c = part.c0; c <= part.c1; ++c) {
            const size_t i = size_t(br) * C + c;
            if (groupOf[i] != g || !pinned_[i]) continue;
            for (int y = br * R; y < std::min(H, (br + 1) * R); ++y) {
              if (!cur.cellTexRow(y)[c]) continue;
              ++n;
              const uint16_t a = cur.cellRow(y)[c];
              if (absDiff(a, ref.cellRow(y)[c]) <= tol) ++stay;
              else if (y + d >= 0 && y + d < H && absDiff(a, ref.cellRow(y + d)[c]) <= tol) ++withPage;
            }
          }
        if (n < kLooseCells) continue;
        if (double(stay) >= kInPlace * n) {
          ++pairStill;
        } else if (withPage >= kLooseCells && double(withPage) >= kLooseShare * double(n - stay)) {
          ++pairMoved;
          pairBarMoved |= barPart(g);
        }
      }
    }
    bool viewMoved = (moved >= 2 && same && still == 0 && barMoved) ||
                     (pairMoved >= 2 && pairMoved > pairStill && still == 0 && pairBarMoved);
    // The view's move goes on while the frames keep moving its way (the bar's
    // opening eases out over a few frames of a pixel or two, too little to
    // tell apart), up to kViewRunFrames frames, while most of the parts are
    // still away from where they were pinned: no frame of it is the page
    // scrolling. Only a move against the way the page was scrolling goes on
    // (a bar opening above the page pushes it down while it scrolls up the
    // screen); one the same way cannot be told from the scrolling itself.
    int followed = 0;
    for (int g = 0; g < groups; ++g) followed += followable[size_t(g)];
    const int way = d > 0 ? 1 : -1;
    if (viewMoved) {
      if (viewRun_ == way || (lastMove_ != 0 && (lastMove_ > 0 ? 1 : -1) != way)) {
        viewRun_ = way;
        viewRunFrames_ = 0;
      }
    } else if (viewRun_ != 0 && d != 0 && way == viewRun_ && 2 * still < followed && ++viewRunFrames_ <= kViewRunFrames) {
      viewMoved = true;
    } else {
      viewRun_ = 0;
    }
    viewMoved_ = viewMoved;
    if (viewMoved) {  // its bars are at other rows now
      veils_.clear();
      bars_.clear();
      heldHits_.clear();
      start_ = Start{};
    }
    for (int g = 0; g < groups; ++g) {
      const int s = viewMoved && shiftOf[size_t(g)] == INT_MIN ? viewOnly[size_t(g)] : shiftOf[size_t(g)];
      if (s == INT_MIN || s == 0) continue;
      Loose& part = found[size_t(g)];
      if (viewMoved) {
        part.shift = s;
        markLoose(part);
        continue;
      }
      // Come loose: no longer pinned; drawn once by finish where it was.
      for (int br = part.r0; br <= part.r1; ++br)
        for (int c = part.c0; c <= part.c1; ++c) {
          const size_t i = size_t(br) * C + c;
          // Composition must also forget unpinned changing margins of the
          // released part. Matching keeps its original per-group evidence.
          wanderingAt_[i] = 0;
          if (groupOf[i] != g) continue;
          pinned_[i] = stayed_[i] = thinStayed_[i] = weakHold_[i] = wandering_[i] = wanderingPage_[i] =
              wanderingEdge_[i] = 0;
          wanderingMinPos_[i] = wanderingMaxPos_[i] = wanderingEdgePos_[i] = 0;
          picAt_[i] = 0;
          blocked_[i] = 0;
          released_[i] = 1;
        }
      maskChanged = true;
      // Back where the page lays it out: a part that sticks at the top lies
      // lower there (the page scrolled back up to its start), one that sticks
      // at the bottom higher. That is the page, as the page shows it; only
      // the other way (its column ended under it) it is not.
      const bool topSticky = part.r0 * R * 2 < H;
      if (topSticky ? s > 0 : s < 0) continue;
      part.shift = s;
      part.stillAnchor = s;
      markLoose(part);
      // Its picture, for finish() to find where the first or the last screen shows it.
      if (releasedPics_.size() >= kKeptPictures) releasedPics_.erase(releasedPics_.begin());
      releasedPics_.push_back(part);
      loose_.push_back(std::move(part));
    }
  }
  if (maskChanged) closeMask();
  else if (ghost_ != ghostBefore) refreshLanes();
}

}  // namespace putgd::scroll

// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollFrame.h"

#include <algorithm>
#include <cstdlib>
#include <numeric>

namespace putgd::scroll {

void ScrollTracker::finishPinMask(const Signature& cur, const Signature& ref, int d, const PinVotes& evidence,
                                  std::vector<uint8_t>& weak) {
  const int H = cur.h, C = cur.cells, R = opts_.blockRows;
  const unsigned tol = unsigned(opts_.cellTolerance);
  const auto& stay = evidence.stay;
  const auto& move = evidence.move;
  const auto& astray = evidence.astray;
  const auto& beyond = evidence.beyond;
  const auto& apart = evidence.apart;
  const auto onPage = [&](int y) { return y >= 0 && y < H && !beyond[size_t(std::min(y / R, blockRowCount_ - 1))]; };
  // What a frame offers the image: not what is pinned, nor what stood still
  // in this pair, its short gaps in a column closed (a side bar that has
  // just stuck holds back the flat rows between its items too) and widened
  // by a block. A step over half the frame leaves rows in its middle that
  // neither frame shows twice, so nothing there can vote: the pair's still
  // parts are closed as pinned parts are, across those rows. Then the blocks
  // that stood still by a row or two (above), as they are: closed or widened,
  // a few such blocks of a side bar's items would hold back the page between
  // them. A pinned part that ends one cell short of the frame's edge holds
  // that cell back too: a banner's border down its edge looks the same
  // wherever the page moved it, so nothing votes on it, and two frames always
  // agree on it.
  // A pinned bar across a third of the frame or more and a third of its
  // height or less (a banner at the bottom, a header) offers the image
  // nothing in its whole rectangle (#1538): a banner's border down its side
  // looks the same at every row of it, so no pair of frames shows it standing
  // still, and it was in every row of the image. (It still votes: steps over
  // half the frame need every lane of evidence.)
  // Measured twice: by its pinned blocks alone, and by them with what stood
  // still joined to them (a header whose pinned part is its title, with its
  // bottom line across the whole width that has only stood still so far:
  // the plain white beside the title is the header's too).
  const auto bars = [&] {
    std::vector<uint8_t> joined(blocked_.size());
    for (size_t i = 0; i < joined.size(); ++i) joined[i] = blocked_[i] | closed_[i];
    // A line across the frame learned with gaps (where the page beside it
    // happened to look the same) is one line: gaps of up to 32 cells in a
    // block row are closed, as a banner's flat inside is.
    for (int r = 0; r < blockRowCount_; ++r) {
      uint8_t* row = &joined[size_t(r) * C];
      for (int c = 0, last = -1; c < C; ++c) {
        if (!row[c]) continue;
        if (last >= 0 && c - last > 1 && c - last - 1 <= 32) std::fill(row + last + 1, row + c, uint8_t(1));
        last = c;
      }
    }
    std::vector<uint8_t> hold(blocked_.size(), 0);
    std::vector<int> part(closed_.size());
    std::vector<int> stack;
    for (const std::vector<uint8_t>* in : {&closed_, &joined}) {
      std::fill(part.begin(), part.end(), -1);
      for (int i = 0; i < blockRowCount_ * C; ++i) {
        if (!closed_[size_t(i)] || part[size_t(i)] >= 0) continue;
        int r0 = blockRowCount_, r1 = -1, c0 = C, c1 = -1;
        part[size_t(i)] = i;
        stack.assign(1, i);
        while (!stack.empty()) {
          const int j = stack.back();
          stack.pop_back();
          const int r = j / C, c = j % C;
          r0 = std::min(r0, r);
          r1 = std::max(r1, r);
          c0 = std::min(c0, c);
          c1 = std::max(c1, c);
          // Not up or down the frame's two outermost columns: the window's
          // scroll bar there stands still in every row, and joined a header
          // to the 280 rows below it after a step of 806 rows; those rows,
          // shown by that frame only, were painted flat (#1837, GitHub on
          // Cinnamon).
          const bool edge = c < 2 || c >= C - 2;
          const int nb[4] = {r > 0 && !edge ? j - C : -1, r + 1 < blockRowCount_ && !edge ? j + C : -1, c > 0 ? j - 1 : -1,
                             c + 1 < C ? j + 1 : -1};
          for (int k : nb)
            if (k >= 0 && (*in)[size_t(k)] && part[size_t(k)] < 0) {
              part[size_t(k)] = i;
              stack.push_back(k);
            }
        }
        if ((c1 - c0 + 1) * 3 < C || (r1 - r0 + 1) * 3 > blockRowCount_) continue;
        if (pageSwitched_) {
          // After a colour switch, extend a pinned bar to a stationary
          // horizontal border line 1-2 block rows outside it when no moving
          // text lies between them (for example a bar matching the new colour
          // whose plain interior is no longer flood-filled). Expand columns
          // only along contiguous border cells touching [c0, c1].
          const auto isBorderCell = [&](int r, int c) {
            const size_t k = size_t(r) * C + size_t(c);
            return !excl_[k] && stay[k] >= 1 && move[k] == 0 && astray[k] == 0;
          };
          const auto borderRow = [&](int r, int& loC, int& hiC) {
            int kept = 0;
            for (int c = c0; c <= c1; ++c)
              if (isBorderCell(r, c)) ++kept;
            if (kept < 16 || 4 * kept < (c1 - c0 + 1)) return false;
            loC = c0;
            hiC = c1;
            while (loC > 0 && isBorderCell(r, loC - 1)) --loC;
            while (hiC + 1 < C && isBorderCell(r, hiC + 1)) ++hiC;
            return true;
          };
          const auto plainGap = [&](int r) {
            for (int c = c0; c <= c1; ++c) {
              const size_t k = size_t(r) * C + size_t(c);
              if (move[k] >= 3 || astray[k] >= 3) return false;
            }
            return true;
          };
          for (int step = 1; step <= 2 && r0 - step >= 0; ++step) {
            if (step == 2 && !plainGap(r0 - 1)) break;
            int loC = c0, hiC = c1;
            if (borderRow(r0 - step, loC, hiC)) {
              r0 -= step;
              c0 = loC;
              c1 = hiC;
              break;
            }
          }
          for (int step = 1; step <= 2 && r1 + step < blockRowCount_; ++step) {
            if (step == 2 && !plainGap(r1 + 1)) break;
            int loC = c0, hiC = c1;
            if (borderRow(r1 + step, loC, hiC)) {
              r1 += step;
              c0 = loC;
              c1 = hiC;
              break;
            }
          }
        }
        for (int r = r0; r <= r1; ++r)
          for (int c = c0; c <= c1; ++c) hold[size_t(r) * C + c] = 1;
      }
    }
    for (size_t i = 0; i < hold.size(); ++i) blocked_[i] |= hold[i];
  };
  const auto lastly = [&] {
    bars();
    // A strip of text between fixed bars may share the bars' background.
    // Do not widen the bars over it when every textured row in the overlap
    // follows the page (allowing independent rounding). On a long step the
    // overlap is shorter, and the middle blocks have no votes of their own.
    // So may the first letters of a page's lines beside what stands still at its
    // edge, with bars or without: only the margin of that is theirs, no spot
    // that stood still itself (#4665).
    const bool barred = beyond.front() && beyond.back();
    const auto besideStill = [&](int r, int c) {
      for (int k = std::max(0, r - 1); k <= std::min(blockRowCount_ - 1, r + 1); ++k)
        if (stillNow_[size_t(k) * C + c - 1] || stillNow_[size_t(k) * C + c + 1]) return true;
      return false;
    };
    if (!viewMoved_) {
      const int needed = shift_ || !apart[0].empty() ? 12 : 24;
      bool unpinned = false;
      const auto release = [&](int c, bool strip) {
        // This check can only clear a blocked or weak vote or release a pin.
        const auto canClear = [&](int r) {
          const size_t i = size_t(r) * C + c;
          if (beyond[size_t(r)] || ghost_[i] || excl_[i] || weakHold_[i]) return false;
          if (strip) return blocked_[i] || weak[i] || pinned_[i];
          return blocked_[i] && !weak[i] && !pinned_[i] && !stillNow_[i] && !stay[i] && !evidence.stayFlat[i] && !wandering_[i] &&
                 besideStill(r, c);
        };
        int first = 0;
        while (first < blockRowCount_ && !canClear(first)) ++first;
        if (first == blockRowCount_) return;
        int hits = 0, changes = 0, transitions = 0, previous = -1;
        for (int y = std::max(1, 1 - d); y < std::min(H - 1, H - 1 - d); ++y) {
          const int z = y + d;
          if (!onPage(y) || !onPage(z) || !cur.cellTexRow(y)[c]) continue;
          if (excl_[size_t(y / R) * C + c] || exclRef_[size_t(z / R) * C + c]) continue;
          const auto a = cur.cellRow(y)[c];
          if (a != ref.cellRow(z)[c] && a != ref.cellRow(z - 1)[c] && a != ref.cellRow(z + 1)[c]) {
            hits = 0;
            break;
          }
          ++hits;
          transitions += previous != a;
          previous = a;
          changes += absDiff(a, ref.cellRow(y)[c]) > tol;
        }
        if (transitions < 12 || hits < 24) return;
        // A whole number of lines can put the same leading zero in
        // exactly the same place. Require moving text on those same
        // rows beside it before bridging a long step in that column.
        const bool repeat = changes < needed;
        if (repeat) {
          if (strip && apart[0].empty()) return;
          int beside = 0;
          for (int y = std::max(0, -d); y < std::min(H, H - d); ++y) {
            if (!onPage(y) || !onPage(y + d) || !cur.cellTexRow(y)[c]) continue;
            if (excl_[size_t(y / R) * C + c] || exclRef_[size_t((y + d) / R) * C + c]) continue;
            // A space in a line is crossed, no wider gap: past that is another column.
            for (int k = c + 1, blank = 0; k < std::min(C, c + (strip ? 5 : 17)) && blank < 5; ++k) {
              blank = cur.cellTexRow(y)[k] ? 0 : blank + 1;
              if (excl_[size_t(y / R) * C + k] || exclRef_[size_t((y + d) / R) * C + k]) break;
              if (strip ? blank > 0 : pinned_[size_t(y / R) * C + k] || stillNow_[size_t(y / R) * C + k]) break;
              if (cur.cellRow(y)[k] != ref.cellRow(y + d)[k]) break;
              if (!exclRef_[size_t(y / R) * C + k] && absDiff(cur.cellRow(y)[k], ref.cellRow(y)[k]) > tol) {
                ++beside;
                break;
              }
            }
          }
          if (beside < 24) return;
        }
        for (int r = first; r < blockRowCount_; ++r) {
          if (!canClear(r)) continue;
          const size_t i = size_t(r) * C + c;
          // Check both ends of the step before overriding stationary votes.
          bool movedHere = false, hidden = false, changedHere = false;
          for (int y = r * R; y < std::min(H, (r + 1) * R); ++y) {
            changedHere |= !exclRef_[i] && cur.cellRow(y)[c] != ref.cellRow(y)[c];
            for (int sign : {-1, 1}) {
              if (sign < 0 && exclRef_[i]) continue;
              const int z = y + sign * d;
              if (z < 1 || z >= H - 1 || !onPage(z)) continue;
              const size_t other = size_t(z / R) * C + c;
              if (excl_[other] || exclRef_[other] || ghost_[other]) continue;
              const auto& a = sign > 0 ? cur : ref;
              const auto& b = sign > 0 ? ref : cur;
              if (!a.cellTexRow(y)[c] && !b.cellTexRow(z)[c]) continue;
              const auto v = a.cellRow(y)[c];
              const bool fit = v == b.cellRow(z)[c] || v == b.cellRow(z - 1)[c] || v == b.cellRow(z + 1)[c];
              hidden |= !fit;
              movedHere |= fit && a.cellTexRow(y)[c];
            }
          }
          if (hidden || (!movedHere && (pinned_[i] || wandering_[i] || stay[i] || (!repeat && !changedHere)))) continue;
          // Otherwise the finish pass can draw the fixed bar back over
          // a newly exposed digit at the foot of the page.
          if (movedHere && changedHere && !repeat && pinned_[i]) {
            pinned_[i] = stayed_[i] = thinStayed_[i] = stillNow_[i] = wandering_[i] = everWandering_[i] = 0;
            wanderingPage_[i] = wanderingEdge_[i] = 0;
            wanderingMinPos_[i] = wanderingMaxPos_[i] = wanderingEdgePos_[i] = 0;
            picAt_[i] = 0;
            unpinned = true;
          }
          blocked_[i] = weak[i] = 0;
        }
      };
      for (int c = 1; c + 1 < C; ++c) {
        if (barred) release(c, true);
        release(c, false);
      }
      if (unpinned) closeMask();
    }
    for (size_t i = 0; i < weak.size(); ++i) {
      blocked_[i] |= weak[i];
      stationaryForComposition_[i] |= stillNow_[i];
    }
    if (C < 3) return;
    for (int r = 0; r < blockRowCount_; ++r) {
      uint8_t* o = &blocked_[size_t(r) * C];
      const uint8_t* p = &closed_[size_t(r) * C];
      o[0] |= p[1];
      o[C - 1] |= p[C - 2];
    }
  };
  if (2 * std::abs(d) > H) {
    std::vector<uint8_t> either(pinned_.size());
    for (size_t i = 0; i < either.size(); ++i) either[i] = pinned_[i] | stillNow_[i];
    close(either, blocked_, true);
    lastly();
    return;
  }
  const int Rb = blockRowCount_;
  std::vector<uint8_t> still = stillNow_;
  for (int c = 0; c < C; ++c) {
    int last = -1;
    for (int r = 0; r < Rb; ++r) {
      if (!stillNow_[size_t(r) * C + c]) continue;
      if (last >= 0 && r - last > 1 && r - last - 1 <= 6)
        for (int k = last + 1; k < r; ++k) still[size_t(k) * C + c] = 1;
      last = r;
    }
  }
  std::vector<uint8_t> noCrossFromLeft, noCrossFromRight;
  paneNoCross(noCrossFromLeft, noCrossFromRight);
  std::vector<uint8_t> wide(still.size(), 0);
  for (int r = 0; r < Rb; ++r) {
    const uint8_t* in = &still[size_t(r) * C];
    uint8_t* o = &wide[size_t(r) * C];
    for (int c = 0; c < C; ++c) {
      uint8_t v = in[c];
      if (c > 0 && !noCrossFromLeft[size_t(c)]) v |= in[c - 1];
      if (c + 1 < C && !noCrossFromRight[size_t(c)]) v |= in[c + 1];
      o[c] = v;
    }
  }
  blocked_ = closed_;
  for (int r = 0; r < Rb; ++r) {
    uint8_t* o = &blocked_[size_t(r) * C];
    const uint8_t* mid = &wide[size_t(r) * C];
    const uint8_t* up = r > 0 ? mid - C : mid;
    const uint8_t* dn = r + 1 < Rb ? mid + C : mid;
    for (int c = 0; c < C; ++c) o[c] |= up[c] | mid[c] | dn[c];
  }
  lastly();
}

// The closed mask: pinned blocks, plus the holes of a pinned part (the flat
// inside of a box has nothing that could vote) up to closeFraction of the
// frame, within one connected part.
void ScrollTracker::close(const std::vector<uint8_t>& src, std::vector<uint8_t>& out, bool lists) const {
  const int C = cells_, R = blockRowCount_;
  out = src;
  std::vector<int> label(size_t(R) * C, -1);
  int next = 0;
  std::vector<int> stack;
  for (int i = 0; i < R * C; ++i) {
    if (!src[size_t(i)] || label[size_t(i)] >= 0) continue;
    label[size_t(i)] = next;
    stack.push_back(i);
    while (!stack.empty()) {
      const int j = stack.back();
      stack.pop_back();
      // One part: pinned blocks up to three blocks apart (the lines of a
      // side bar's text, with the flat rows between them).
      const int r = j / C, c = j % C;
      for (int rr = std::max(0, r - 3); rr <= std::min(R - 1, r + 3); ++rr)
        for (int cc = std::max(0, c - 3); cc <= std::min(C - 1, c + 3); ++cc) {
          const int k = rr * C + cc;
          if (src[size_t(k)] && label[size_t(k)] < 0) {
            label[size_t(k)] = next;
            stack.push_back(k);
          }
        }
    }
    ++next;
  }
  const int vGap = std::max(1, int(opts_.closeFraction * R));
  const int hGap = std::max(1, int(opts_.closeWidthFraction * C));
  // With `lists`, for a pair whose step is over half the frame (#1538): down
  // a column, the parts of one side bar's list are one thing however far
  // apart (narrow parts, under a third of the width, sharing columns, with
  // their left or right edges aligned). Such a step leaves the list's middle
  // rows in one frame only, never learned, between the rows learned above
  // and below them.
  std::vector<int> column(static_cast<size_t>(next));
  std::iota(column.begin(), column.end(), 0);
  if (lists) {
    std::vector<int> c0(static_cast<size_t>(next), C), c1(static_cast<size_t>(next), -1);
    for (int i = 0; i < R * C; ++i) {
      const int l = label[size_t(i)];
      if (l < 0) continue;
      c0[size_t(l)] = std::min(c0[size_t(l)], i % C);
      c1[size_t(l)] = std::max(c1[size_t(l)], i % C);
    }
    const auto find = [&](int i) {
      while (column[size_t(i)] != i) i = column[size_t(i)] = column[size_t(column[size_t(i)])];
      return i;
    };
    for (int a = 0; a < next; ++a)
      for (int b = a + 1; b < next; ++b) {
        const int wa = c1[size_t(a)] - c0[size_t(a)] + 1, wb = c1[size_t(b)] - c0[size_t(b)] + 1;
        const int overlap = std::min(c1[size_t(a)], c1[size_t(b)]) - std::max(c0[size_t(a)], c0[size_t(b)]) + 1;
        if (std::max(wa, wb) * 3 < C && overlap * 2 >= std::min(wa, wb) &&
            (std::abs(c0[size_t(a)] - c0[size_t(b)]) <= 2 || std::abs(c1[size_t(a)] - c1[size_t(b)]) <= 2))
          column[size_t(find(a))] = find(b);
      }
    for (int l = 0; l < next; ++l) column[size_t(l)] = find(l);
  }
  for (int c = 0; c < C; ++c) {
    int lastR = -1, lastL = -1;
    for (int r = 0; r < R; ++r) {
      const int l0 = label[size_t(r) * C + c];
      if (l0 < 0) continue;
      const int l = column[size_t(l0)];
      if (lastL == l && r - lastR > 1 && r - lastR - 1 <= vGap)
        for (int k = lastR + 1; k < r; ++k) out[size_t(k) * C + c] = 1;
      lastR = r;
      lastL = l;
    }
  }
  // Such a list's rows that no part of it holds, between rows that do: across
  // its whole width (an entry in those rows can be longer than any learned).
  if (lists) {
    std::vector<int> c0(static_cast<size_t>(next), C), c1(static_cast<size_t>(next), -1), parts(static_cast<size_t>(next), 0);
    std::vector<int> seenLabel(static_cast<size_t>(next), 0);
    for (int i = 0; i < R * C; ++i) {
      const int l0 = label[size_t(i)];
      if (l0 < 0) continue;
      const size_t g = size_t(column[size_t(l0)]);
      c0[g] = std::min(c0[g], i % C);
      c1[g] = std::max(c1[g], i % C);
      if (!seenLabel[size_t(l0)]) {
        seenLabel[size_t(l0)] = 1;
        ++parts[g];
      }
    }
    std::vector<uint8_t> holds(static_cast<size_t>(R));
    for (int g = 0; g < next; ++g) {
      if (parts[size_t(g)] < 2) continue;
      for (int r = 0; r < R; ++r) {
        holds[size_t(r)] = 0;
        for (int c = c0[size_t(g)]; c <= c1[size_t(g)] && !holds[size_t(r)]; ++c) {
          const int l0 = label[size_t(r) * C + c];
          holds[size_t(r)] = l0 >= 0 && column[size_t(l0)] == g;
        }
      }
      int last = -1;
      for (int r = 0; r < R; ++r) {
        if (!holds[size_t(r)]) continue;
        if (last >= 0 && r - last > 1 && r - last - 1 <= vGap)
          for (int k = last + 1; k < r; ++k)
            for (int c = c0[size_t(g)]; c <= c1[size_t(g)]; ++c) out[size_t(k) * C + c] = 1;
        last = r;
      }
    }
  }
  for (int r = 0; r < R; ++r) {
    int lastC = -1, lastL = -1;
    for (int c = 0; c < C; ++c) {
      const int l = label[size_t(r) * C + c];
      if (l < 0) continue;
      if (lastL == l && c - lastC > 1 && c - lastC - 1 <= hGap)
        for (int k = lastC + 1; k < c; ++k) out[size_t(r) * C + k] = 1;
      lastC = c;
      lastL = l;
    }
  }
  // One block around: the edges of a pinned part (the vertical border of a
  // box has no texture to vote with) are not the page's either. Never step
  // horizontally across a confirmed static side pane boundary into the first
  // whole scrolling cell of the page (#2722, #2700).
  {
    std::vector<uint8_t> noCrossFromLeft, noCrossFromRight;
    paneNoCross(noCrossFromLeft, noCrossFromRight);
    const std::vector<uint8_t> core = out;
    for (int r = 0; r < R; ++r)
      for (int c = 0; c < C; ++c) {
        if (core[size_t(r) * C + c]) continue;
        bool near = false;
        for (int dr = -1; dr <= 1 && !near; ++dr)
          for (int dc = -1; dc <= 1 && !near; ++dc) {
            if (dc < 0 && noCrossFromLeft[size_t(c)]) continue;
            if (dc > 0 && noCrossFromRight[size_t(c)]) continue;
            const int rr = r + dr, cc = c + dc;
            near = rr >= 0 && rr < R && cc >= 0 && cc < C && core[size_t(rr) * C + cc];
          }
        if (near) out[size_t(r) * C + c] = 1;
      }
  }
}

void ScrollTracker::closeMask() {
  close(pinned_, closed_);
  for (size_t i = 0; i < closed_.size() && i < excl_.size(); ++i)
    if (excl_[i]) closed_[i] = 0;
  refreshLanes();
}

}  // namespace putgd::scroll

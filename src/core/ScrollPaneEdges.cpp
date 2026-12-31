// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollFrame.h"
#include "ScrollStore.h"

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

namespace putgd::scroll {

void ScrollTracker::EdgeStrip::ensure(long long lo, long long hi, int cellPx) {
  if (hi <= lo) return;
  if (count == 0) {
    origin = lo;
    count = hi - lo;
    px.assign(size_t(count) * size_t(cellPx) * 4, 0);
    lvl.assign(size_t(count), 0);
    return;
  }
  if (lo >= origin && hi <= origin + count) return;
  const long long nlo = std::min(origin, lo), nhi = std::max(origin + count, hi);
  const long long n = nhi - nlo;
  std::vector<uint8_t> npx(size_t(n) * size_t(cellPx) * 4, 0);
  std::vector<uint8_t> nlvl(size_t(n), 0);
  const size_t at = size_t(origin - nlo);
  std::memcpy(&npx[at * size_t(cellPx) * 4], px.data(), px.size());
  std::memcpy(&nlvl[at], lvl.data(), lvl.size());
  px.swap(npx);
  lvl.swap(nlvl);
  origin = nlo;
  count = n;
}

ScrollTracker::EdgeStrip* ScrollTracker::edgeStripFor(int cell, bool create) {
  for (EdgeStrip& s : edgeStrips_)
    if (s.cell == cell) return &s;
  if (!create) return nullptr;
  edgeStrips_.push_back({});
  edgeStrips_.back().cell = cell;
  return &edgeStrips_.back();
}

const uint8_t* ScrollTracker::edgePixelAt(int cell, long long p) const {
  for (const EdgeStrip& s : edgeStrips_) {
    if (s.cell != cell) continue;
    if (s.count == 0 || p < s.origin || p >= s.origin + s.count) return nullptr;
    const size_t at = size_t(p - s.origin);
    if (!s.lvl[at]) return nullptr;
    return &s.px[at * size_t(opts_.cellPx) * 4];
  }
  return nullptr;
}

bool ScrollTracker::columnRepeats(int x) const {
  if (stepsSeen_.empty() || staticPx_.empty()) return false;
  const int H = height_, W = width_, P = opts_.cellPx, BR = opts_.blockRows, R = blockRowCount_, C = cells_;
  const int c = x / P;
  const auto at = [&](int y) { return px(&staticPx_[(size_t(y) * W + size_t(x)) * 4]); };
  const auto hid = [&](int y) { return excl_[size_t(std::min(y / BR, R - 1)) * C + size_t(c)] != 0; };
  const auto marked = [&](int y) {
    const uint32_t v = at(y);
    return (y > 0 && at(y - 1) != v) || (y + 1 < H && at(y + 1) != v);
  };
  bool any = false;
  for (int y = 0; y < H && !any; ++y) any = !hid(y) && marked(y);
  if (!any) return false;
  any = false;
  for (const int step : stepsSeen_) {
    if (step >= H) continue;
    long long same = 0, apart = 0;
    for (int y = 0; y + step < H; ++y) {
      if (hid(y) || hid(y + step) || !marked(y)) continue;
      ++(at(y) == at(y + step) && marked(y + step) ? same : apart);
    }
    if (same + apart == 0) continue;
    if (same <= apart) return false;
    any = true;
  }
  return any;
}

std::vector<ScrollTracker::PaneEdge> ScrollTracker::computePaneEdges() const {
  std::vector<PaneEdge> edges;
  if (staticOff_ || staticPairs_ < opts_.pinAfterSteps || staticRuns_.empty() || int(staticCols_.size()) == cells_) return edges;
  const int P = opts_.cellPx, W = width_, C = cells_, H = height_, BR = opts_.blockRows, R = blockRowCount_;
  const auto compared = [&](int c) { return c >= cellLo_ && c < cellHi_; };
  const auto colRepeats = [&](int c) {
    for (int x = c * P; x < std::min(W, (c + 1) * P); ++x)
      if (columnRepeats(x)) return true;
    return false;
  };
  // Mirror drawStaticColumns' ownEdge check: skip blank page-coloured margins
  // and gutters so only real side panes with their own ground or border stop
  // mask widening or allocate EdgeStrips.
  const auto ownEdge = [&](int x) {
    if (x < 0 || x >= W || staticPx_.empty()) return false;
    const int col = x / P;
    int rows = 0, page = 0;
    for (int y = 0; y < H; ++y) {
      const size_t bi = size_t(std::min(y / BR, R - 1)) * C + size_t(col);
      if (excl_[bi] || exclWas_[bi]) continue;
      ++rows;
      page += sameColour(px(&staticPx_[(size_t(y) * W + size_t(x)) * 4]), pageColour_);
    }
    return rows > 0 && 2 * page < rows;
  };
  const auto edgePx = [&](int x) { return !pxChanged_[size_t(x)] && !columnRepeats(x); };
  for (const auto& [raw0, raw1] : staticRuns_) {
    // Peel repeating scrolling columns (e.g. step == multiple of row period)
    // off the outer edges of a static run without scanning interior pane cols.
    int c0 = raw0, c1 = raw1;
    while (c1 > c0 && c1 < C && colRepeats(c1 - 1)) --c1;
    while (c0 < c1 && c0 > 0 && colRepeats(c0)) ++c0;
    if (c0 >= c1) continue;
    if (c1 < C && compared(c1)) {
      const int start = c1 * P, end = std::min(W, start + P);
      int x1 = start;
      while (x1 < end && edgePx(x1)) ++x1;
      if (x1 == start && ownEdge(x1 - 1)) {
        edges.push_back({-1, start, start, c1, +1});
      } else if (x1 > start && x1 < end && c1 + 1 < C && (!isStatic_[size_t(c1 + 1)] || colRepeats(c1 + 1)) &&
                 ownEdge(x1 - 1)) {
        edges.push_back({c1, x1, end, c1 + 1, +1});
      }
    }
    if (c0 > 0 && compared(c0 - 1)) {
      const int cell = c0 - 1;
      const int start = cell * P, end = std::min(W, start + P);
      int x0 = end;
      while (x0 > start && edgePx(x0 - 1)) --x0;
      if (x0 == end && ownEdge(x0)) {
        edges.push_back({-1, end, end, cell, -1});
      } else if (x0 < end && x0 > start && cell > 0 && (!isStatic_[size_t(cell - 1)] || colRepeats(cell - 1)) &&
                 ownEdge(x0)) {
        edges.push_back({cell, start, x0, cell - 1, -1});
      }
    }
  }
  return edges;
}

void ScrollTracker::updateDynamicEdges(const FrameView& f, int d, const std::vector<PaneEdge>& staticEdges,
                                       const FrameView* raw) {
  if (viewMoved_ || staticOff_ || staticPx_.empty()) {
    dynamicEdges_.clear();
    return;
  }
  if (d == 0) return;
  const int H = height_, W = width_, C = cells_, P = opts_.cellPx, BR = opts_.blockRows, R = blockRowCount_;
  if (C < 2) return;
  const int yLo = std::max(0, -d), yHi = std::min(H, H - d);
  if (yHi - yLo < opts_.minEvidenceRows) return;
  const auto staticTouches = [&](int col) {
    for (const PaneEdge& e : staticEdges)
      if (e.sharedCell == col || e.pageCell == col) return true;
    return false;
  };
  int pageRow0 = 0, pageRow1 = R - 1;
  while (pageRow0 < R && !pageRows_[size_t(pageRow0)]) ++pageRow0;
  while (pageRow1 >= 0 && !pageRows_[size_t(pageRow1)]) --pageRow1;
  const bool hasPageRows = pageRow0 <= pageRow1;
  const int rLo = hasPageRows ? pageRow0 : 0, rHi = hasPageRows ? pageRow1 + 1 : R;
  const auto colBlk = [&](int col) {
    int n = 0;
    for (int r = rLo; r < rHi; ++r) {
      const size_t idx = size_t(r) * C + size_t(col);
      n += (pinned_[idx] || stillNow_[idx]);
    }
    return n;
  };
  // Fast exit on the common case where cell 0 is not blocked and no dynamic
  // edge is active yet: zero pixel work per frame. Only cell 0 is checked
  // (the right edge C - 1 sits in the scrollbar margin and is left alone).
  const bool checkLeft = !isStatic_[0] && !staticTouches(0) && !staticTouches(1);
  const int leftBlk = checkLeft ? colBlk(0) : 0;
  if (dynamicEdges_.empty() && leftBlk < 2) return;
  // When UnevenLines straightened this frame but left cell `c` unstraightened
  // (shift_->stays), sample `raw` at `y + shift_->from[y]` to inspect the exact
  // aligned pixels that straightening would place in `c`.
  const auto alignedRow = [&](int c, int y) -> const uint8_t* {
    if (raw && shift_) {
      const size_t column = shift_->columnAt(c * P);
      if (shift_->goneAt(y, column) && !goneRow_.empty()) return goneRow_.data();
      const int from = shift_->fromAt(y, column);
      if (from != y && (shift_->stays[size_t(y) * C + size_t(c)] || shift_->stays[size_t(from) * C + size_t(c)]))
        return raw->row(from);
    }
    return f.row(y);
  };
  struct ColEval {
    int rows = 0, agree = 0;
    int blockedTotal = 0, blockedMatch = 0, blockedPageBg = 0;
    int texRows = 0, texAgree = 0;
    bool aborted = false;
    bool ok(int minRows) const {
      if (aborted || rows < minRows) return false;
      if (agree * 20 < rows * 19) return false;
      if (blockedTotal > 0) {
        if (blockedMatch * 20 < blockedTotal * 19) return false;
        if (texRows == 0 ? blockedPageBg * 2 < blockedTotal : blockedPageBg * 20 < blockedTotal) return false;
      }
      if (texRows > 0 && texAgree * 10 < texRows * 9) return false;
      return true;
    }
  };
  const auto evalCol = [&](int c, int cp, int x) {
    ColEval ev;
    const int maxBad = std::max(4, (yHi - yLo) / 20);
    int bad = 0;
    for (int y = yLo; y < yHi; ++y) {
      if (raw && shift_ && shift_->goneAt(y, shift_->columnAt(x))) continue;
      const int brow = std::min(y / BR, R - 1), bref = std::min((y + d) / BR, R - 1);
      if (hasPageRows && (brow < pageRow0 || brow > pageRow1 || bref < pageRow0 || bref > pageRow1)) continue;
      const size_t bi = size_t(brow) * C + size_t(c), biRef = size_t(bref) * C + size_t(c);
      const size_t bp = size_t(brow) * C + size_t(cp), bpRef = size_t(bref) * C + size_t(cp);
      if (excl_[bi] || exclWas_[biRef] || excl_[bp] || exclWas_[bpRef]) continue;
      if (ghost_[bp] || ghost_[bpRef]) continue;
      if (pinned_[bp] || stillNow_[bp] || pinned_[bpRef] || stillNow_[bpRef]) continue;
      const uint32_t curPx = px(alignedRow(c, y) + size_t(x) * 4);
      const uint32_t prevPx = px(&staticPx_[(size_t(y + d) * W + size_t(x)) * 4]);
      const bool ok = sameColour(curPx, prevPx);
      ++ev.rows;
      ev.agree += ok;
      if (!ok && ++bad > maxBad) {
        ev.aborted = true;
        return ev;
      }
      if (pinned_[bi] || stillNow_[bi] || pinned_[biRef] || stillNow_[biRef]) {
        ++ev.blockedTotal;
        ev.blockedMatch += ok;
        ev.blockedPageBg += pageBackgroundColour(curPx);
      }
      const bool tex = (y > yLo && !sameColour(curPx, px(alignedRow(c, y - 1) + size_t(x) * 4))) ||
                       (y + 1 < yHi && !sameColour(curPx, px(alignedRow(c, y + 1) + size_t(x) * 4)));
      if (tex) {
        ++ev.texRows;
        ev.texAgree += ok;
      }
    }
    return ev;
  };
  // Maintain existing dynamic edge on cell 0: drop if a static edge took over
  // or its page-side sub-strip stops agreeing with the page's motion. Only
  // require pixel agreement here (not blockedPageBg, which can dip to 0 on a
  // single step where only a glyph stem is blocked).
  std::vector<PaneEdge> kept;
  bool hasLeft = false;
  for (PaneEdge e : dynamicEdges_) {
    const int c = e.sharedCell, cp = e.pageCell;
    if (c != 0 || cp != 1 || staticTouches(0) || staticTouches(1) || isStatic_[0]) continue;
    int xf = e.xFrom, xt = e.xTo;
    const auto stillAgrees = [&](int x) {
      const ColEval ev = evalCol(0, 1, x);
      if (ev.aborted) return false;
      return ev.rows < opts_.minEvidenceRows || ev.agree * 10 >= ev.rows * 9;
    };
    int x = xt;
    while (x > xf && stillAgrees(x - 1)) --x;
    xf = x;
    if (xf >= xt) continue;
    e.xFrom = xf;
    hasLeft = true;
    kept.push_back(e);
  }
  // Discover a new dynamic edge on cell 0: a blocked non-static left-edge cell
  // whose outer pixel(s) carry a transient/moving mark (e.g. Konsole's
  // scroll-highlight bar, #3257) while its page-facing pixel(s) scroll cleanly
  // with textured content matching staticPx_[y + d].
  const auto colRepeats = [&](int col) {
    for (int x = col * P; x < std::min(W, (col + 1) * P); ++x)
      if (columnRepeats(x)) return true;
    // At fractional display scales (UnevenLines), a repeating prefix column
    // (e.g. "2026-12-23" in a terminal log) shifts by d or d+1 on the raw first
    // screen so columnRepeats(x) can miss it, while the straightened frame f
    // still matches staticPx_ pixel-for-pixel at y + d.
    if (shift_) {
      for (int x = col * P; x < std::min(W, (col + 1) * P); ++x) {
        int tex = 0, agree = 0;
        for (int y = yLo; y < yHi; ++y) {
          const uint32_t curPx = px(f.row(y) + size_t(x) * 4);
          const bool marked = (y > yLo && !sameColour(curPx, px(f.row(y - 1) + size_t(x) * 4))) ||
                              (y + 1 < yHi && !sameColour(curPx, px(f.row(y + 1) + size_t(x) * 4)));
          if (!marked) continue;
          ++tex;
          agree += sameColour(curPx, px(&staticPx_[(size_t(y + d) * W + size_t(x)) * 4]));
        }
        if (tex >= opts_.minEvidenceRows && agree * 10 >= tex * 9) return true;
      }
    }
    return false;
  };
  if (checkLeft && !hasLeft && leftBlk >= 2 && (!isStatic_[1] || colRepeats(1)) && colBlk(1) < leftBlk) {
    const int x1 = std::min(W, P);
    int xf = x1, texAgreeSum = 0;
    bool sawBlocked = false;
    for (int x = x1; x > 0; --x) {
      const ColEval ev = evalCol(0, 1, x - 1);
      if (!ev.ok(opts_.minEvidenceRows)) break;
      xf = x - 1;
      texAgreeSum += ev.texAgree;
      sawBlocked |= ev.blockedTotal > 0;
    }
    if (xf > 0 && xf < x1 && sawBlocked && texAgreeSum >= opts_.minEvidenceRows)
      kept.push_back({0, xf, x1, 1, +1, true});
  }
  dynamicEdges_ = std::move(kept);
}

void ScrollTracker::paneNoCross(std::vector<uint8_t>& fromLeft, std::vector<uint8_t>& fromRight) const {
  fromLeft.assign(size_t(cells_), 0);
  fromRight.assign(size_t(cells_), 0);
  for (const PaneEdge& e : paneEdges_) {
    if (e.pageCell < 0 || e.pageCell >= cells_) continue;
    if (e.dir > 0) fromLeft[size_t(e.pageCell)] = 1;
    else if (e.dir < 0) fromRight[size_t(e.pageCell)] = 1;
  }
}

void ScrollTracker::recordEdgeStrips(const FrameView& f, int d, long long pos) {
  if (d == 0 || viewMoved_ || staticOff_ || paneEdges_.empty()) return;
  const int H = height_, W = width_, C = cells_, P = opts_.cellPx, BR = opts_.blockRows, R = blockRowCount_;
  const int yLo = std::max(0, -d), yHi = std::min(H, H - d);
  if (yHi <= yLo) return;
  const int B = int(bandLo_.size()) - 1;
  for (const PaneEdge& e : paneEdges_) {
    if (e.sharedCell < 0 || e.xFrom >= e.xTo) continue;
    const int c = e.sharedCell, cp = e.pageCell;
    int band = 0;
    if (hasDyn_)
      for (int k = 0; k < B; ++k)
        if (c >= (k == 0 ? 0 : bandLo_[size_t(k)]) && c < (k == B - 1 ? C : bandLo_[size_t(k) + 1])) {
          band = k;
          break;
        }
    EdgeStrip* strip = edgeStripFor(c, true);
    const long long pLo = std::max(pos + yLo, allowLo_), pHi = std::min(pos + yHi, allowHi_);
    if (pHi <= pLo) continue;
    const long long nlo = strip->count ? std::min(strip->origin, pLo) : pLo;
    const long long nhi = strip->count ? std::max(strip->origin + strip->count, pHi) : pHi;
    if (nhi - nlo > opts_.maxOutputRows + 2LL * H) continue;
    strip->ensure(pLo, pHi, P);
    const int x0 = c * P, nPx = std::min(W - x0, P);
    for (int y = yLo; y < yHi; ++y) {
      // A small step can match a bar against itself in a shared cell.
      // Such a match would keep the page from ever replacing the strip.
      if (fixedEdgeRow(y) || fixedEdgeRow(y + d)) continue;
      const long long p = pos + y;
      if (p < pLo || p >= pHi) continue;
      const size_t at = size_t(p - strip->origin);
      if (strip->lvl[at] >= 2) continue;
      const int brow = std::min(y / BR, R - 1), bref = std::min((y + d) / BR, R - 1);
      const size_t bi = size_t(brow) * C + size_t(c), biRef = size_t(bref) * C + size_t(c);
      const size_t bp = size_t(brow) * C + size_t(cp), bpRef = size_t(bref) * C + size_t(cp);
      if (excl_[bi] || exclWas_[biRef] || (e.dynamic ? (ghost_[bp] || ghost_[bpRef]) : (ghost_[bi] || ghost_[biRef]))) continue;
      if (blocked_[size_t(brow) * C + size_t(cp)] || blocked_[size_t(bref) * C + size_t(cp)]) continue;
      if (hasDyn_ && store_->has(p) && store_->isDyn(p, band)) continue;
      const uint8_t* curRow = f.row(y);
      const uint8_t* prevRow = &staticPx_[size_t(y + d) * W * 4];
      bool agree = true;
      for (int x = e.xFrom; x < e.xTo && agree; ++x)
        agree = sameColour(px(curRow + size_t(x) * 4), px(prevRow + size_t(x) * 4));
      if (!agree) continue;
      std::memcpy(&strip->px[at * size_t(P) * 4], curRow + size_t(x0) * 4, size_t(nPx) * 4);
      strip->lvl[at] = 2;
    }
  }
}

}  // namespace putgd::scroll

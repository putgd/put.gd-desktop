// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollFrame.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

namespace putgd::scroll {

namespace {
// A column is static while no more than this share of its cells ever changed
// (a badge that appears, a clock: not something that comes to cover the
// column, which the frames' votes decide as before), and the page's step
// never brought anything to it.
constexpr double kStaticShare = 0.05;
}  // namespace

// A run of stuck blocks narrower than a third of the screen, as in finish().
void ScrollTracker::noteSideColumns() {
  const int C = cells_;
  const auto stuck = [](uint8_t block) { return block != 0; };
  for (int r = 0; r < blockRowCount_; ++r) {
    const uint8_t *row = &blocked_[size_t(r) * C], *end = row + C;
    for (const uint8_t* from = std::find_if(row, end, stuck); from != end;) {
      const uint8_t* to = std::find(from, end, 0);
      if ((to - from) * 3 < C) std::fill(sideColumn_.begin() + (from - row), sideColumn_.begin() + (to - row), 1);
      from = std::find_if(to, end, stuck);
    }
  }
}

// A fingerprint of every pixel of a cell (FNV-1a over their colours): the
// same again only when the cell shows exactly what it showed.
uint32_t ScrollTracker::printAt(const uint8_t* row, int c) const {
  const int P = opts_.cellPx;
  uint32_t h = 2166136261u;
  for (int x = c * P; x < std::min(width_, (c + 1) * P); ++x) h = (h ^ px(row + size_t(x) * 4)) * 16777619u;
  return h;
}

void ScrollTracker::staticRuns() {
  staticRuns_.clear();
  watchRuns_.clear();
  trackRuns_.clear();
  isStatic_.assign(static_cast<size_t>(cells_), 0);
  isWatched_.assign(static_cast<size_t>(cells_), 0);
  for (size_t k = 0; k < staticCols_.size();) {
    size_t e = k + 1;
    while (e < staticCols_.size() && staticCols_[e] == staticCols_[e - 1] + 1) ++e;
    const int first = staticCols_[k], past = staticCols_[e - 1] + 1;
    staticRuns_.emplace_back(first, past);
    for (int c = first; c < past; ++c) isStatic_[size_t(c)] = 1;
    k = e;
  }
  for (size_t k = 0; k < watchCols_.size();) {
    size_t e = k + 1;
    while (e < watchCols_.size() && watchCols_[e] == watchCols_[e - 1] + 1) ++e;
    const int first = watchCols_[k], past = watchCols_[e - 1] + 1;
    watchRuns_.emplace_back(first, past);
    for (int c = first; c < past; ++c) isWatched_[size_t(c)] = 1;
    // With the cell on either side; two runs a cell apart share it.
    const int from = std::max(0, first - 1), to = std::min(cells_, past + 1);
    if (!trackRuns_.empty() && trackRuns_.back().second >= from) trackRuns_.back().second = to;
    else trackRuns_.emplace_back(from, to);
    k = e;
  }
}

void ScrollTracker::noteStatic(const FrameView& f, int d, const FrameView* raw) {
  const int H = height_, C = cells_, BR = opts_.blockRows, P = opts_.cellPx, W = width_;
  std::fill(changedNow_.begin(), changedNow_.end(), 0);
  ++staticPairs_;
  // A move of the whole view (a bar opening above the page) takes every pane
  // with it: what is static then is left to the rules there were.
  if (viewMoved_ && !staticOff_) {
    staticOff_ = true;
    staticCols_.clear();
    watchCols_.clear();
    paneEdges_.clear();
    dynamicEdges_.clear();
    edgeStrips_.clear();
    staticRuns();
  }
  if (staticOff_ || staticPx_.empty()) return;
  if (d != 0 && stepsSeen_.size() < 16 && std::find(stepsSeen_.begin(), stepsSeen_.end(), std::abs(d)) == stepsSeen_.end())
    stepsSeen_.push_back(std::abs(d));
  std::fill(rowChanged_.begin(), rowChanged_.end(), 0);
  // What the pair before left untested has been seen again by now: it changed
  // again (and is judged below) or stayed while the page moved.
  if (d != 0) freshCells_.clear();
  if (!watchCols_.empty()) {
    for (int y = 0; y < H; ++y) {
    const size_t block = size_t(std::min(y / BR, blockRowCount_ - 1)) * C, at = size_t(y) * C;
    const bool there = d != 0 && y + d >= 0 && y + d < H;
    const int ys = there ? y + d : y;  // the row the page's step says this row's content came from
    const size_t srcBlock = size_t(std::min(ys / BR, blockRowCount_ - 1)) * C;
    const uint8_t* row = f.row(y);
    const uint8_t* was = &staticPx_[size_t(y) * W * 4];
    uint8_t* ever = &everChanged_[at];
    for (const auto& [first, past] : trackRuns_) {
      const int rx0 = first * P, rx1 = std::min(W, past * P);
      const bool rowSame = std::memcmp(row + size_t(rx0) * 4, was + size_t(rx0) * 4, size_t(rx1 - rx0) * 4) == 0;
      if (rowSame) continue;
      rowChanged_[size_t(y)] = 1;
      for (int c = first; c < past; ++c) {
        const size_t bi = block + size_t(c);
        // Under the excluded rectangle now or in the frame before, a change is the rectangle's.
        const bool hidden = excl_[bi] || exclWas_[bi];
        const int cx0 = c * P, cx1 = std::min(W, cx0 + P);
        bool changed = false;
        for (int x = cx0; x < cx1; ++x)
          if (px(row + size_t(x) * 4) != px(was + size_t(x) * 4)) {
            changed = true;
            if (!hidden) pxChanged_[size_t(x)] = 1;
          }
        if (!isWatched_[size_t(c)]) continue;  // the cell beside a run: only its pixel columns are watched
        if (changed) changedNow_[bi] = 1;
        if (hidden || !changed) continue;
        if (!ever[c]) {
          ever[c] = 1;
          ++colChanged_[size_t(c)];
        }
        // Arrived: it shows something the first frame did not show here, and
        // exactly what the frame before showed a step away (where the
        // rectangle did not cover it then), and the rows of the cell right
        // above and below show what lay above and below there too. Then
        // either an edge came along (one of those rows is not this row), or
        // the row is plain like them and what was here before was a flat row
        // of another colour, all of it gone. Only pixels that moved by the
        // step say so. Something that comes and goes over a pane (a browser's
        // status line fading in, a tooltip, its text changing) is for a frame
        // about as bright as what was a step away; and where its text goes,
        // the plain patch left looks like the plain patch under it, but it
        // was there between the letters before: neither is the page arriving.
        // Where the step uncovered the row, or the rectangle covered what
        // would have been its source, nothing can tell: remembered until the
        // next moving pair (drawStaticColumns).
        if (!there || exclWas_[srcBlock + size_t(c)]) {
          if (d != 0 && isStatic_[size_t(c)]) freshCells_.emplace_back(y, c);
          continue;
        }
        if (printAt(row, c) == firstPrint_[at + size_t(c)]) continue;
        // This cell's row y + dy shows what the frame before showed at ys + dy.
        const auto cameFrom = [&](int dy) {
          const uint8_t* now = f.row(y + dy);
          const uint8_t* then = &staticPx_[size_t(ys + dy) * W * 4];
          for (int x = cx0; x < cx1; ++x)
            if (px(now + size_t(x) * 4) != px(then + size_t(x) * 4)) return false;
          return true;
        };
        bool moved = cameFrom(0), edge = false;
        for (const int dy : {-1, 1}) {
          if (!moved) break;
          if (y + dy < 0 || y + dy >= H || ys + dy < 0 || ys + dy >= H) continue;
          // A row the excluded rectangle covers, now or in the frame before, says nothing either way.
          const size_t beside = size_t(std::min((y + dy) / BR, blockRowCount_ - 1)) * C + size_t(c);
          const size_t besideSrc = size_t(std::min((ys + dy) / BR, blockRowCount_ - 1)) * C + size_t(c);
          if (excl_[beside] || exclWas_[beside] || exclWas_[besideSrc]) continue;
          if (!cameFrom(dy)) {
            moved = false;
            break;
          }
          const uint8_t* other = f.row(y + dy);
          for (int x = cx0; !edge && x < cx1; ++x) edge = px(other + size_t(x) * 4) != px(row + size_t(x) * 4);
        }
        if (!moved) continue;
        // Without an edge: a flat row of another colour was here, every pixel
        // of it, and is gone (a header's band or a rule that scrolled away,
        // the page's ground a step under it in its place).
        if (!edge) {
          const uint32_t before = px(was + size_t(cx0) * 4);
          edge = true;
          for (int x = cx0; edge && x < cx1; ++x) edge = px(was + size_t(x) * 4) == before && px(row + size_t(x) * 4) != before;
        }
        if (edge) ++colArrived_[size_t(c)];
      }
    }
    }
  }
  const uint32_t most = uint32_t(kStaticShare * H);
  const size_t beforeStatic = staticCols_.size(), beforeWatch = watchCols_.size();
  const auto prevTrackRuns = trackRuns_;
  if (!watchCols_.empty()) {
    std::erase_if(staticCols_, [&](int c) { return colChanged_[size_t(c)] > most || colArrived_[size_t(c)] > 0; });
    const auto colMovedBlocks = [&](int c) {
      int n = 0;
      for (int r = 0; r < blockRowCount_; ++r) n += pageMoved_[size_t(r) * C + size_t(c)] != 0;
      return n;
    };
    std::erase_if(watchCols_, [&](int c) {
      return colArrived_[size_t(c)] >= 16 || (colChanged_[size_t(c)] > most && colMovedBlocks(c) >= 6);
    });
    if (staticCols_.size() != beforeStatic || watchCols_.size() != beforeWatch) staticRuns();
  }
  auto newEdges = computePaneEdges();
  updateDynamicEdges(f, d, newEdges, raw);
  newEdges.insert(newEdges.end(), dynamicEdges_.begin(), dynamicEdges_.end());
  if (newEdges != paneEdges_) {
    paneEdges_ = std::move(newEdges);
    std::erase_if(edgeStrips_, [&](const EdgeStrip& s) {
      return std::none_of(paneEdges_.begin(), paneEdges_.end(),
                          [&](const PaneEdge& e) { return e.sharedCell == s.cell; });
    });
    // If a dynamic shared edge was just discovered on a straightened frame
    // whose sharedCell was left unstraightened by UnevenLines, immediately
    // straighten its page-side sub-pixels [xFrom, xTo) in `straight_` so
    // recordEdgeStrips and compose see aligned pixels on this frame too.
    // `*work_`'s signature for cell 0 still reflects pre-straightened pixels
    // on this discovery frame, which is benign because cell 0 is blocked here.
    if (raw && shift_ && f.data == straight_.data()) {
      const size_t bytes = size_t(W) * 4;
      for (const PaneEdge& e : paneEdges_) {
        if (!e.dynamic || e.sharedCell < 0 || e.xFrom >= e.xTo) continue;
        const int c = e.sharedCell;
        const size_t span = size_t(e.xTo - e.xFrom) * 4, column = shift_->columnAt(e.xFrom);
        for (int y = 0; y < H; ++y) {
          const bool gone = shift_->goneAt(y, column);
          const int from = gone ? y : shift_->fromAt(y, column);
          if (from == y && !gone) continue;
          if (!shift_->stays[size_t(y) * C + size_t(c)] && !shift_->stays[size_t(from) * C + size_t(c)]) continue;
          const uint8_t* src = gone && !goneRow_.empty() ? goneRow_.data() : raw->row(from);
          std::memcpy(&straight_[size_t(y) * bytes + size_t(e.xFrom) * 4], src + size_t(e.xFrom) * 4, span);
        }
      }
    }
    closeMask();
    // Clear stale pane-side horizontal dilation in blocked_ on the boundary
    // frame where a static pane edge first becomes known, before compose runs.
    for (const PaneEdge& e : paneEdges_) {
      const int cp = e.pageCell;
      const int pageNb = cp + e.dir;
      for (int r = 0; r < blockRowCount_; ++r) {
        const size_t idx = size_t(r) * C + size_t(cp);
        if (!blocked_[idx] || closed_[idx] || stillNow_[idx]) continue;
        if (r > 0 && stillNow_[size_t(r - 1) * C + size_t(cp)]) continue;
        if (r + 1 < blockRowCount_ && stillNow_[size_t(r + 1) * C + size_t(cp)]) continue;
        if (pageNb >= 0 && pageNb < C && blocked_[size_t(r) * C + size_t(pageNb)]) continue;
        blocked_[idx] = 0;
      }
    }
  }
  recordEdgeStrips(f, d, lastPos_ + d);
  // Only now the watched pixels of this frame take the place of the last one's
  // (the rows above were still read as the frame before left them). Always keep
  // the two leftmost cells (0..1) current so a transient left-edge mark (e.g.
  // Konsole's scroll highlight bar, #3257) stays inspectable even after
  // watchCols_ empties.
  const int leftEdgePx = std::min(W, 2 * P);
  for (int y = 0; y < H; ++y) {
    uint8_t* dst = &staticPx_[size_t(y) * W * 4];
    const uint8_t* src = f.row(y);
    if (rowChanged_[size_t(y)]) {
      for (const auto& [first, past] : prevTrackRuns) {
        const int rx0 = first * P, rx1 = std::min(W, past * P);
        std::memcpy(dst + size_t(rx0) * 4, src + size_t(rx0) * 4, size_t(rx1 - rx0) * 4);
      }
    }
    if (leftEdgePx > 0) std::memcpy(dst, src, size_t(leftEdgePx) * 4);
  }
  exclWas_ = excl_;
}

}  // namespace putgd::scroll

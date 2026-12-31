// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollFrame.h"
#include "SideStep.h"
#include "UnevenLines.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace putgd::scroll {

// Some editors round the line numbers independently of the text. Only
// straighten a strip if one adjacent offset explains its entire overlap
// and the chosen page offset disagrees repeatedly. This never picks a
// different page position.
FrameView ScrollTracker::alignStrip(FrameView frame, Signature& cur, const Signature& ref, int d,
                                    std::vector<uint8_t>& pixels) const {
  const int H = height_, P = opts_.cellPx;
  const size_t bytes = size_t(width_) * 4;
  const auto visible = [&](int c) {
    for (int r = 0; r < blockRowCount_; ++r) {
      const size_t i = size_t(r) * cells_ + c;
      if (excl_[i] || exclRef_[i] || ghost_[i]) return false;
    }
    return true;
  };
  for (int c = 0; c < cells_; ++c) {
    if (!visible(c)) continue;
    int lo = H, hi = -1, changed = 0;
    for (int y = 1; y < H - 1; ++y) {
      if (cur.cellRow(y)[c] == ref.cellRow(y)[c]) continue;
      lo = std::min(lo, y);
      hi = y;
      ++changed;
    }
    const int first = lo + std::max(0, -d) + 2, last = hi - std::max(0, d) - 2;
    if (changed < 8 || last - first < 24) continue;
    for (int shift : {-1, 1}) {
      const auto fit = [&](int column) {
        int different = 0;
        for (int y = first; y <= last; ++y) {
          if (cur.cellRow(y + shift)[column] != ref.cellRow(y + d)[column]) return -1;
          different += cur.cellRow(y)[column] != ref.cellRow(y + d)[column];
        }
        return different;
      };
      if (fit(c) < 6) continue;
      // A higher digit may first appear below the overlap (99 to 100).
      // Include a matching prefix up to three cells wide.
      int left = c;
      while (left > 0 && c - left < 3 && visible(left - 1) && fit(left - 1) >= 0) {
        bool fixed = false, changedPrefix = false;
        for (int y = lo; y <= hi; ++y) {
          const size_t i = size_t(y / opts_.blockRows) * cells_ + left - 1;
          changedPrefix |= cur.cellRow(y)[left - 1] != ref.cellRow(y)[left - 1];
          if (pinned_[i] && cur.cellTexRow(y)[left - 1] && cur.cellRow(y)[left - 1] == ref.cellRow(y)[left - 1]) {
            fixed = true;
            break;
          }
        }
        if (fixed || !changedPrefix) break;
        --left;
      }
      if (pixels.empty()) {
        pixels.resize(bytes * H);
        for (int y = 0; y < H; ++y) std::memcpy(&pixels[size_t(y) * bytes], frame.row(y), bytes);
      }
      const size_t x = size_t(left * P) * 4, span = size_t(std::min(width_, (c + 1) * P)) * 4 - x;
      for (int y = lo; y <= hi; ++y) {
        int from = y + shift;
        if (from < lo || from > hi) {
          from = y;
          while (from >= lo && from <= hi && cur.cellTexRow(from)[c]) from -= shift;
          if (from < lo || from > hi) continue;
        }
        std::memcpy(&pixels[size_t(y) * bytes + x], frame.row(from) + x, span);
      }
      break;
    }
  }
  if (pixels.empty()) return frame;
  frame = {pixels.data(), width_, height_, std::ptrdiff_t(bytes)};
  computeSignature(frame, opts_.cellPx, bandLo_, opts_.cellTexture, opts_.bandTexture, cur);
  return frame;
}

FrameView ScrollTracker::toSide(const FrameView& given, const Side& to, std::vector<uint8_t>& pixels) const {
  const int side = to.by;
  const size_t bytes = size_t(width_) * 4;
  pixels.resize(bytes * size_t(height_));
  for (int y = 0; y < height_; ++y) std::memcpy(&pixels[size_t(y) * bytes], given.row(y), bytes);
  const auto standsAt = [&](int x) { return !to.stands.empty() && to.stands[size_t(x / opts_.cellPx)]; };
  for (int x0 = 0; x0 < width_;) {
    int x1 = x0;
    while (x1 < width_ && x1 + side >= 0 && x1 + side < width_ && !standsAt(x1) && !standsAt(x1 + side)) ++x1;
    for (int y = 0; x1 > x0 && y < height_; ++y)
      std::memcpy(&pixels[size_t(y) * bytes + size_t(x0) * 4], given.row(y) + size_t(x0 + side) * 4, size_t(x1 - x0) * 4);
    x0 = x1 + 1;
  }
  // put.gd's own bar stays where it is, and doesn't run into the page beside it.
  const TrackerRect& e = excludedRect_;
  const int b0 = std::clamp(e.x - 1, 0, width_), b1 = int(std::clamp<long long>((long long)e.x + e.w + 1, b0, width_));
  for (int y = std::max(0, e.y); !e.empty() && y < height_ && y - e.y < e.h; ++y)
    std::memcpy(&pixels[size_t(y) * bytes + size_t(b0) * 4], given.row(y) + size_t(b0) * 4, size_t(b1 - b0) * 4);
  return {pixels.data(), width_, height_, std::ptrdiff_t(bytes)};
}

FrameView ScrollTracker::onSameColumns(const FrameView& given) {
  // From where the last placed frame was: the one after it may have been refused.
  side_ = lastSide_;
  FrameView frame = side_.by ? toSide(given, side_, sidePixels_) : given;
  computeSignature(frame, opts_.cellPx, bandLo_, opts_.cellTexture, opts_.bandTexture, *work_);
  const auto rows = [](const Signature& s) { return CellRows{s.cell.data(), s.cellTex.data(), s.h, s.cells}; };
  if (!hasFrame_) return frame;
  const RowTable before(rows(*last_), cellLo_, cellHi_);
  std::vector<int> few;
  if (before.stepFits(rows(*work_), few)) return frame;
  // Some rows tell cheaply that it isn't this: a playing video changes in every frame.
  const size_t bytes = size_t(width_) * 4;
  const auto maybe = [&](int side) {
    const int from = std::max(0, -side), n = width_ - std::abs(side);
    std::vector<uint8_t> pixels(few.size() * bytes);
    for (size_t i = 0; i < few.size(); ++i) {
      std::memcpy(&pixels[i * bytes], given.row(few[i]), bytes);
      std::memcpy(&pixels[i * bytes + size_t(from) * 4], given.row(few[i]) + size_t(from + side) * 4, size_t(n) * 4);
    }
    Signature some;
    computeSignature({pixels.data(), width_, int(few.size()), std::ptrdiff_t(bytes)}, opts_.cellPx, bandLo_, opts_.cellTexture,
                     opts_.bandTexture, some);
    return before.has(rows(some), few);
  };
  Signature plain, back;
  // Never further than a pixel from where the page was at first: one that is moved
  // to the side goes on.
  for (int side = -1; side <= 1; ++side) {
    if (side == side_.by || !maybe(side)) continue;
    std::vector<uint8_t> hidden = excl_;
    for (size_t i = 0; i < hidden.size(); ++i) hidden[i] |= exclRef_[i];
    // The page beside put.gd's bar lacks the pixel that was under it.
    for (int y = std::max(0, excludedRect_.y); y < std::min(height_, excludedRect_.y + excludedRect_.h); ++y)
      for (int x : {excludedRect_.x - 1, excludedRect_.x + excludedRect_.w})
        if (x >= 0 && x < cells_ * opts_.cellPx) hidden[size_t(y / opts_.blockRows) * size_t(cells_) + size_t(x / opts_.cellPx)] = 1;
    if (side_.by && !plain.h) computeSignature(given, opts_.cellPx, bandLo_, opts_.cellTexture, opts_.bandTexture, plain);
    FrameView moved = given;
    if (side) {
      moved = toSide(given, {side, {}}, sideTry_);
      computeSignature(moved, opts_.cellPx, bandLo_, opts_.cellTexture, opts_.bandTexture, back);
    } else {
      back = plain;
    }
    const auto step = sideStep(rows(back), rows(side_.by ? plain : *work_), before, hidden, opts_.blockRows);
    if (!step) continue;
    side_ = {side, step->stands};
    if (!besideBar_) {
      besideBar_ = true;
      applyExcluded();
    }
    if (side) moved = toSide(given, side_, sidePixels_);
    computeSignature(moved, opts_.cellPx, bandLo_, opts_.cellTexture, opts_.bandTexture, *work_);
    return moved;
  }
  return frame;
}

FrameView ScrollTracker::onSameRows(const FrameView& given, LineSplit& split) {
  const Signature& cur = *work_;
  const size_t bytes = size_t(width_) * 4;
  if (hasFrame_) {
    // The same screen again, or most of it: what was found for it holds.
    int shown = 0, changed = 0;
    for (int y = 0; y < height_; ++y) {
      const uint16_t *a = cur.cellRow(y), *t = cur.cellTexRow(y), *was = &given_[size_t(y) * cells_];
      int n = 0, other = 0;
      for (int c = cellLo_; c < cellHi_; ++c) {
        n += t[c] != 0;
        other += t[c] && a[c] != was[c];
      }
      shown += n > 0;
      changed += 8 * other > n;
    }
    if (4 * changed >= shown) {
      std::vector<uint8_t> hidden = excl_;
      for (size_t i = 0; i < hidden.size(); ++i) hidden[i] |= exclRef_[i];
      shift_ = unevenLines({{cur.cell.data(), cur.cellTex.data(), height_, cells_},
                            {last_->cell.data(), last_->cellTex.data(), height_, cells_}, lastGiven_.data(), given_.data(), given.data,
                            given.stride, width_, opts_.cellPx, &rounding_},
                           cellLo_, cellHi_, hidden, closed_, opts_.blockRows, totals_.mismatched ? nullptr : &split);
      shiftOfLast_ = true;
      if (shift_ && shift_->gone >= 0) {
        const long long row = takenPos_ ? lastPos_ + shift_->offset + shift_->gone - *takenPos_ : -1;
        if (row < 0 || row >= height_) {
          shift_->gone = -1;
        } else {
          goneRow_.assign(&taken_[size_t(row) * bytes], &taken_[size_t(row) * bytes] + bytes);
          const size_t block = size_t(row / opts_.blockRows) * cells_;
          for (int c = 0; c < cells_; ++c)
            if (shift_->lacks[shift_->columnAt(c * opts_.cellPx)])
              shift_->stays[size_t(shift_->gone) * cells_ + c] |= shift_->stays[size_t(row) * cells_ + c] | hidden[block + c] | closed_[block + c];
        }
      }
    }
  }
  given_ = cur.cell;
  noteOverlays(given);
  if (!shift_) return given;
  taken_.resize(bytes * size_t(height_));
  const FrameView frame = straighten(given);
  computeSignature(frame, opts_.cellPx, bandLo_, opts_.cellTexture, opts_.bandTexture, *work_);
  return frame;
}

// Dolphin's status bar floats over the names of its list (#2708). Between two lines its
// upright edge looks the same a step further down, as if it were the page. A line of
// the page moves with it, both ends of an overlay's edge stay on their rows. What is
// longer divides the columns of a table, and what repeats further down is in its rows.
void ScrollTracker::noteOverlays(const FrameView& given) {
  uprights_.clear();
  overlay_.clear();
  if (!rounding_.proved) return;
  const auto at = [&](int x, int y) {
    uint32_t v;
    std::memcpy(&v, given.row(y) + size_t(x) * 4, 4);
    return v & 0xFFFFFFu;
  };
  const auto edge = [&](int x, int y, uint32_t v) { return at(x, y) == v && at(x - 1, y) != v && at(x + 1, y) != v; };
  constexpr int kLeast = 12;
  std::vector<int> seenTo(size_t(width_), 0);
  std::vector<Upright> found;
  for (int y = 0; y + kLeast / 2 < height_; y += kLeast / 2)
    for (int x = 1; x + 1 < width_; ++x) {
      if (y < seenTo[size_t(x)]) continue;
      const uint32_t v = at(x, y);
      if (!edge(x, y, v) || !edge(x, y + kLeast / 2, v)) continue;
      int from = y, to = y + 1;
      while (from > 0 && edge(x, from - 1, v)) --from;
      while (to < height_ && edge(x, to, v)) ++to;
      seenTo[size_t(x)] = to;
      if (to - from >= kLeast && 2 * (to - from) < height_) found.push_back({x, v, to - from, from});
    }
  std::sort(found.begin(), found.end());
  const auto alike = [&](size_t a, size_t b) {
    return b < found.size() && found[a].x == found[b].x && found[a].colour == found[b].colour && found[a].rows == found[b].rows;
  };
  for (size_t i = 0; i < found.size(); ++i)
    if (!alike(i, i + 1) && (!i || !alike(i, i - 1))) uprights_.push_back(found[i]);
  for (const Upright& u : uprights_) {
    if (!std::binary_search(lastUprights_.begin(), lastUprights_.end(), u)) continue;
    overlay_.resize(size_t(blockRowCount_) * cells_);
    for (int y = u.from; y < u.from + u.rows; ++y)
      overlay_[size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * cells_ + size_t(std::min(u.x / opts_.cellPx, cells_ - 1))] = 1;
  }
}

FrameView ScrollTracker::straighten(const FrameView& given) {
  const size_t bytes = size_t(width_) * 4;
  straight_.resize(bytes * size_t(height_));
  for (int y = 0; y < height_; ++y) {
    uint8_t* out = &straight_[size_t(y) * bytes];
    for (size_t column = 0; column < shift_->columns.size(); ++column) {
      const int left = shift_->columns[column], right = column + 1 < shift_->columns.size() ? shift_->columns[column + 1] : width_;
      const bool gone = shift_->goneAt(y, column);
      const int from = gone ? y : shift_->fromAt(y, column);
      std::memcpy(out + size_t(left) * 4, (gone ? goneRow_.data() : given.row(from)) + size_t(left) * 4, size_t(right - left) * 4);
      if (from == y && !gone) continue;
      // What stays on the screen didn't move with the lines. For a cell shared
      // with a dynamic edge mark (#3257), leave its page-side sub-pixels
      // straightened with the page.
      const uint8_t *here = &shift_->stays[size_t(y) * cells_], *there = &shift_->stays[size_t(from) * cells_];
      for (int c = left / opts_.cellPx; c < cells_ && c * opts_.cellPx < right; ++c) {
        if (!here[c] && !there[c]) continue;
        const int keepLo = std::max(left, c * opts_.cellPx);
        int keepHi = std::min(right, (c + 1) * opts_.cellPx);
        for (const PaneEdge& e : paneEdges_)
          if (e.dynamic && e.sharedCell == c && e.xFrom < e.xTo && e.dir > 0)
            keepHi = std::min(keepHi, e.xFrom);
        if (keepLo < keepHi)
          std::memcpy(out + size_t(keepLo) * 4, given.row(y) + size_t(keepLo) * 4, size_t(keepHi - keepLo) * 4);
      }
    }
  }
  return {straight_.data(), width_, height_, std::ptrdiff_t(bytes)};
}

}  // namespace putgd::scroll

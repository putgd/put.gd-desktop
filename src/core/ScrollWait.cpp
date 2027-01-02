// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollFrame.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>
#include <utility>

namespace putgd::scroll {

void ScrollTracker::expire(long long nowMs) {
  if (!waiting_.empty() && nowMs - waitingSince_ >= opts_.halfDrawnMs) placeWaiting(waitingSince_ + opts_.halfDrawnMs);
  if (restPending_) {
    if (nowMs == std::numeric_limits<long long>::max()) restPending_ = false;
    else if (restAt_ >= 0 && nowMs - restAt_ >= kRestSettleMs) promoteRest();
  }
  if (state_ == TrackState::Lost || capped_ || skipRun_ < opts_.lostAfterSkips) return;
  if (settledAt_ < 0 || nowMs - settledAt_ >= opts_.lostAfterMs) state_ = TrackState::Lost;
}

bool ScrollTracker::skipRunLost() const {
  if (skipRun_ < opts_.lostAfterSkips) return false;
  return frameAt_ < 0 || settledAt_ < 0 || frameAt_ - settledAt_ >= opts_.lostAfterMs;
}

namespace {
// Rows next to a blank part by which another view's same part is known.
constexpr int kBlankEdgeRows = 48;
}  // namespace

bool ScrollTracker::blankRow(const Signature& s, int y, const Blank& b) const {
  return std::all_of(s.cellRow(y) + cellLo_, s.cellRow(y) + cellHi_, [&](uint16_t v) { return v == b.cell; }) &&
         std::all_of(s.sampleRow(y) + cellLo_, s.sampleRow(y) + cellHi_, [&](uint32_t v) { return v == b.sample; });
}

bool ScrollTracker::rowStays(const Signature& a, const Signature& b, int y) const {
  return std::equal(a.cellRow(y) + cellLo_, a.cellRow(y) + cellHi_, b.cellRow(y) + cellLo_) &&
         std::equal(a.sampleRow(y) + cellLo_, a.sampleRow(y) + cellHi_, b.sampleRow(y) + cellLo_);
}

ScrollTracker::Blank ScrollTracker::blankAt(const Signature& cur, const Signature& ref, bool bottom) const {
  const auto row = [&](int i) { return bottom ? height_ - 1 - i : i; };
  // What stays may be a header or a footer. Rows of the blank's own colour in it are the blank's.
  int from = 0;
  while (from < height_ && rowStays(cur, ref, row(from))) ++from;
  if (from == height_) return {};
  Blank b;
  b.cell = cur.cellRow(row(from))[cellLo_];
  b.sample = cur.sampleRow(row(from))[cellLo_];
  int end = from;
  while (end < height_ && blankRow(cur, row(end), b)) ++end;
  // Too little is drawn to place the frame by.
  if (end == from || height_ - end < kBlankEdgeRows) return {};
  while (from > 0 && blankRow(cur, row(from - 1), b)) --from;
  b.rows = end - from;
  b.edge = row(end);
  return b;
}

ScrollTracker::BlankSeen ScrollTracker::blankSeen(const Signature& view, const Signature& of, const Blank& b, bool bottom) const {
  const int away = bottom ? -1 : 1;
  // A very light tint is within the tolerance of white, but it isn't blank.
  const auto blank = [&](const Signature& s, int y, int x) { return s.cellRow(y)[x] == b.cell && s.sampleRow(y)[x] == b.sample; };
  int drawn = 0;
  for (int k = 0; k < kBlankEdgeRows; ++k)
    for (int x = cellLo_; x < cellHi_; ++x) drawn += !blank(of, b.edge + away * k, x);
  const int allowed = drawn / 20;
  BlankSeen seen;
  for (int e = bottom ? kBlankEdgeRows - 1 : 0; bottom ? e < height_ : e + kBlankEdgeRows <= height_; ++e) {
    int differ = 0;
    for (int k = 0; k < kBlankEdgeRows && differ <= allowed; ++k) {
      const int y = e + away * k, z = b.edge + away * k;
      const uint16_t *a = view.cellRow(y), *c = of.cellRow(z);
      for (int x = cellLo_; x < cellHi_; ++x)
        differ += absDiff(a[x], c[x]) > unsigned(opts_.cellTolerance) || blank(view, y, x) != blank(of, z, x);
    }
    if (differ > allowed) continue;
    seen.sameRow |= e == b.edge;
    int y = e - away, rows = 0;
    for (; y >= 0 && y < height_ && blankRow(view, y, b); y -= away) ++rows;
    if (rows > seen.rows) {
      seen.rows = rows;
      seen.cut = y < 0 || y >= height_;
    }
  }
  return seen;
}

// After a fast drag of the scrollbar Firefox shows the page with its top or its
// bottom still blank, for 25 to 80 ms (#3037): the rest may match at a wrong
// place, and at the right one the blank would be painted. A page that really is
// blank there looks the same, unless the last placed frame, or one that waited
// long enough, shows that blank beside the same rows.
bool ScrollTracker::looksHalfDrawn(const Signature& cur) {
  bool looks = false;
  for (const bool bottom : {false, true}) {
    Blank& b = waitingBlank_[bottom] = blankAt(cur, *last_, bottom);
    const auto isNew = [&](const Signature& view) {
      const int known = blankSeen(view, cur, b, bottom).rows;
      return known < opts_.halfDrawnRows && b.rows - known >= opts_.halfDrawnRows;
    };
    if (b.rows >= opts_.halfDrawnRows && isNew(*last_) && (!waitingOffered_ || isNew(*waitingSig_)))
      looks = true;
    else
      b.rows = 0;
  }
  return looks;
}

// Whether a frame shows the blank part of the one that waits beside the same
// rows elsewhere: it moves with the page, so it is the page's. Where the view
// ends in it, half as many rows do. The space between two paragraphs is less.
bool ScrollTracker::showsWaitingBlank(const Signature& cur) const {
  bool shows = false;
  for (const bool bottom : {false, true}) {
    if (!waitingBlank_[bottom].rows) continue;
    const BlankSeen seen = blankSeen(cur, *waitingSig_, waitingBlank_[bottom], bottom);
    if (seen.sameRow || seen.rows < opts_.halfDrawnRows / (seen.cut ? 2 : 1)) return false;
    shows = true;
  }
  return shows;
}

TrackResult ScrollTracker::addFrame(const FrameView& frame, TrackerHint hint, long long atMs) {
  bool pagesBlank = false;
  if (!waiting_.empty() && atMs - waitingSince_ >= opts_.halfDrawnMs) placeWaiting(waitingSince_ + opts_.halfDrawnMs);
  if (!waiting_.empty() && frame.data && frame.width == width_ && frame.height == height_) {
    // On the columns of the one that waits.
    Signature cur;
    std::vector<uint8_t> sided;
    computeSignature(side_.by ? toSide(frame, side_, sided) : frame, opts_.cellPx, bandLo_, opts_.cellTexture, opts_.bandTexture, cur);
    // It may have nothing else to be placed by than the one that waits.
    pagesBlank = showsWaitingBlank(cur);
    if (pagesBlank) {
      placeWaiting(atMs);
    } else {
      // The same view again says nothing about the one that waits. Neither does
      // one without anything drawn, but for a header that stays.
      const Blank& b = waitingBlank_[waitingBlank_[1].rows > 0];
      int y = 0;
      while (y < height_ && (blankRow(cur, y, b) || rowStays(cur, *waitingSig_, y))) ++y;
      if (y == height_) {
        TrackResult r;
        r.reason = SkipReason::HalfDrawn;
        r.position = lastPos_;
        r.state = state_;
        return r;
      }
    }
  }
  if (!waiting_.empty()) {
    // Dropped: the page may have moved in it too.
    waiting_ = {};
    ++framesSincePlaced_;
    hintKnown_ = false;
  }
  const TrackResult r = place(frame, hint, atMs, !pagesBlank && !hint.known && !hint.driven && atMs >= 0);
  if (!r.passing) {
    passingAt_ = -1;
    passingSettled_ = false;
  }
  if (r.reason == SkipReason::HalfDrawn) {
    waiting_.resize(size_t(width_) * height_ * 4);
    for (int y = 0; y < height_; ++y) std::memcpy(&waiting_[size_t(y) * width_ * 4], frame.row(y), size_t(width_) * 4);
    if (waitingSince_ < 0) waitingSince_ = atMs;
  } else {
    waitingSince_ = -1;
  }
  return r;
}

void ScrollTracker::placeWaiting(long long atMs) {
  if (waiting_.empty()) return;
  const auto frame = std::exchange(waiting_, {});
  waitingSince_ = -1;
  waitingOffered_ = true;
  waited_ = place({frame.data(), width_, height_, std::ptrdiff_t(width_) * 4}, {}, atMs, false);
}

}  // namespace putgd::scroll

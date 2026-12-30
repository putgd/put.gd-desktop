// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollTracker.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <string_view>
#include <utility>

namespace putgd::scroll {

// #3674. A camera pan can move even a whole screen exactly like scrolling.
// Look instead for a growing strip at the foot, with something changing
// independently above it. Never infer a distance through the video itself.
int ScrollTracker::pageBelowVideo(const FrameView& frame, bool driven) {
  const int h = frame.height;
  // Use the same columns as the tracker. A scrollbar moves separately.
  const int left = cellLo_ * opts_.cellPx;
  const size_t bytes = size_t(std::min(frame.width, cellHi_ * opts_.cellPx) - left) * 4;
  const auto row = [&](int y) { return frame.row(y) + size_t(left) * 4; };
  auto& edge = videoEdge_;
  const auto before = std::move(edge.rows);
  edge.rows.resize(size_t(h));
  for (int y = 0; y < h; ++y)
    edge.rows[size_t(y)] = std::hash<std::string_view>{}({reinterpret_cast<const char*>(row(y)), bytes});
  const auto refuse = [&] {
    edge.below = edge.moves = edge.lastSeen = 0;
    return 0;
  };
  if (before.empty() || before == edge.rows) return 0;

  // Every row of the previous strip must recur, all the way across, at
  // exactly one offset. A short or uniform tail cannot establish a step.
  const int need = std::max({32, h / 10, edge.below});
  if (need >= h) return refuse();
  int changes = 0;
  for (int y = h - need + 1; y < h; ++y) changes += before[size_t(y)] != before[size_t(y - 1)];
  if (changes < 8) return refuse();
  int step = -1;
  for (int d = 0; d <= h - need; ++d) {
    if (!std::equal(before.end() - need, before.end(), edge.rows.end() - need - d)) continue;
    if (step >= 0 || d > h / 3) return refuse();
    step = d;
  }
  if (step < 0) return refuse();

  int same = need;
  while (same < h - step && before[size_t(h - same - 1)] == edge.rows[size_t(h - same - step - 1)]) ++same;
  // While the video holds a frame, carry the known boundary forward.
  // During auto-scroll's forward steps, part of the video can hold too.
  // Keep only the known page rows. Neither case confirms an advance.
  if (same == h - step || (driven && edge.below && same > edge.below)) {
    if (!edge.below) return refuse();
    edge.below += step;
    return 0;
  }
  if (edge.below ? same != edge.below : same > h / 2) return refuse();
  edge.below = same + step;
  if (edge.lastSeen ? edge.below > edge.lastSeen : step > 0) ++edge.moves;
  edge.lastSeen = edge.below;
  if (edge.moves < 3 || edge.below < 2 * h / 3) return 0;
  // If the opening already showed this page below a shorter video, an
  // append would repeat text. Leave that overlap to ordinary tracking.
  if (start_.pixels.empty()) return refuse();
  // A plain border shared with the page background proves nothing. Look
  // for the start of the strip, including ink, at the end of the opening.
  const int top = h - edge.below;
  int plain = 0;
  if (std::memcmp(row(top), row(top) + 4, bytes - 4) == 0) {
    while (plain < edge.below && edge.rows[size_t(top + plain)] == edge.rows[size_t(top)]) ++plain;
  }
  const size_t stride = size_t(frame.width) * 4;
  for (int n = plain + 1; n <= edge.below; ++n) {
    const auto* start = start_.pixels.data() + size_t(h - n) * stride + size_t(left) * 4;
    int i = 0;
    while (i < n && std::memcmp(start + size_t(i) * stride, row(top + i), bytes) == 0) ++i;
    if (i == n) return refuse();
  }
  return edge.below;
}

}  // namespace putgd::scroll

#pragma once
// A page drawn one pixel further to the side (#4091). At a fractional display scale
// Okular rounds the page's left edge anew for every place it scrolls to, so the whole
// page can be a pixel further left or right than before. No row of it is then what it
// was, and no vertical step fits.
#include <cstdint>
#include <optional>
#include <vector>
#include "UnevenLines.h"

namespace putgd::scroll {

// Whether some step up or down explains `cur`, be it only in part of its rows.
bool stepFits(const CellRows& cur, const CellRows& before, int lo, int hi);

struct SideStep {
  int offset = 0;               // how far the page moved up
  std::vector<uint8_t> stands;  // per cell column: it stands still, as a scroll bar does
};

// Whether the frame moved back a pixel to the side (`back`) is the page of `before`
// moved up or down by one offset, nearly to the last cell. `cur` is the frame as it
// came. Cells [lo, hi) are compared, but for the blocks of blockRows rows by one cell
// that are marked in `excluded`.
std::optional<SideStep> sideStep(const CellRows& back, const CellRows& cur, const CellRows& before, int lo, int hi,
                                 const std::vector<uint8_t>& excluded, int blockRows);

}  // namespace putgd::scroll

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

// The rows of the frame before, to look up those of the next one in. Every frame is
// asked whether a step fits, so that has to cost next to nothing.
class RowTable {
 public:
  // Of the cells [lo, hi) of each row. `before` has to outlive the table.
  RowTable(const CellRows& before, int lo, int hi);

  // Whether some step up or down explains `cur`, be it only in part of its rows, or
  // most of it stands still.
  // Where none does, `few` are some of its rows that show something.
  bool stepFits(const CellRows& cur, std::vector<int>& few) const;

  // Whether rows `few` of a frame, which are all `cur` has, are here one step up or down.
  bool has(const CellRows& cur, const std::vector<int>& few) const;

  const CellRows& frame() const { return before_; }
  int lo() const { return lo_; }
  int hi() const { return hi_; }
  // The step that puts the most rows of `cur` on the same ones here, or none.
  std::optional<int> step(const CellRows& cur) const;

 private:
  struct Entry {
    uint64_t key = 0;  // of a piece of a row, 0 in an empty entry
    int count = 0;     // so many rows have it
    int row[4] = {};   // the first of them
  };
  size_t find(uint64_t key) const;  // its entry, or the empty one where it would be

  CellRows before_;
  int lo_, hi_;
  std::vector<Entry> entries_;
};

struct SideStep {
  int offset = 0;               // how far the page moved up
  std::vector<uint8_t> stands;  // per cell column: it stands still, as a scroll bar does
};

// Whether the frame moved back a pixel to the side (`back`) is the page of `before`
// moved up or down by one offset, nearly to the last cell. `cur` is the frame as it
// came. The table's cells are compared, but for the blocks of blockRows rows by one
// cell that are marked in `excluded`.
std::optional<SideStep> sideStep(const CellRows& back, const CellRows& cur, const RowTable& before,
                                 const std::vector<uint8_t>& excluded, int blockRows);

}  // namespace putgd::scroll

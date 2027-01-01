// Text whose lines did not all move by the same number of rows (#2832).
//
// At a fractional display scale a line of text can be 22.5 rows high. Kate and
// Konsole draw every line on whole rows, so after an odd number of lines half
// of the lines moved a row further than the others, and no single offset fits
// the two frames. A place an even number of lines away, where the rounding is
// the same again, then fits better than the right one.
//
// This finds the two neighbouring offsets that explain the frame together and
// puts its lines back on the rows they have in the frame before: a row between
// two lines is repeated or left out. The rest of the tracker sees a frame that
// moved by one offset. The frame before was put on the same rows itself, so the
// halves never add up over a long page.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace putgd::scroll {

// What the comparison needs of a frame: a value for each cell (a few columns of
// one row) and whether the cell has texture. rows * cells of each.
struct CellRows {
  const uint16_t* cell = nullptr;
  const uint16_t* texture = nullptr;
  int rows = 0;
  int cells = 0;
  const uint16_t* row(int y) const { return cell + size_t(y) * size_t(cells); }
  const uint16_t* textureRow(int y) const { return texture + size_t(y) * size_t(cells); }
};

struct LineShift {
  int offset = 0;             // how far the straightened frame moved, down when positive
  std::vector<int8_t> from;   // row y of the straightened frame is row y + from[y] of the given one
  int gone = -1;              // the row of it, at one end, that the given frame doesn't show any more: only the one before does
  std::vector<uint8_t> stays;  // rows * cells: 1 where the frame shows what stands still and is not to be moved
  // Where the columns of a list moved unevenly each on its own (#2708), the pixel each
  // begins at. `from` then has the rows of one after those of the other, and `gone` is
  // only gone from those marked in `lacks`.
  std::vector<int> columns = {0};
  std::vector<uint8_t> lacks = {1};
  size_t columnAt(int x) const { return size_t(std::upper_bound(columns.begin() + 1, columns.end(), x) - columns.begin() - 1); }
  bool goneAt(int y, size_t column) const { return y == gone && lacks[column]; }
  int fromAt(int y, size_t column) const {
    const int H = int(from.size() / columns.size());
    return std::clamp(y + from[column * size_t(H) + size_t(y)], 0, H - 1);
  }
};

// What the frames so far say about the columns of a page: whether they round each on
// their own. They do once lines of one took turns, or once two columns that show the
// same lines were a row apart in two places.
struct ColumnRounding {
  bool proved = false;
  int after = 0, upTo = 1 << 30;  // the one place so far: right of pixel `after`, up to `upTo`
  void changes(int left, int right) {
    after = std::max(after, left);
    upTo = std::min(upTo, right);
    proved |= after >= upTo;
  }
};

struct LineFrames {
  CellRows given;                       // the new frame
  CellRows before;                      // the last one the tracker placed, as it took it: straightened itself
  const uint16_t* beforeGiven = nullptr;  // the cells of that one as it came
  const uint16_t* onScreen = nullptr;   // the cells of the last frame as it came: what is the same there may stand still
  const uint8_t* pixels = nullptr;     // of the new frame, four bytes each, rows `stride` apart
  std::ptrdiff_t stride = 0;
  int width = 0, cellPx = 8;
  ColumnRounding* rounding = nullptr;  // without it every line is one column
};

struct LineSplit {
  int change = 0;  // Increase in the gap between the two stretches, in rows.
  int row = -1, lo = 0, hi = 0;  // When present, rule out a bar that just stuck here.
};

// Cells [lo, hi) are compared. `excluded` and `pinned` mark, for every block of
// blockRows rows by one cell, row by row, those that never are, in either frame. An
// excluded one stays where it is, a pinned one where it shows what it showed before.
// Nothing where one offset explains the frame, no two do, or the two don't take
// turns line by line. Independently, split reports two successive stretches
// of text that moved apart or together by several lines.
std::optional<LineShift> unevenLines(const LineFrames& frames, int lo, int hi, const std::vector<uint8_t>& excluded,
                                     const std::vector<uint8_t>& pinned, int blockRows, LineSplit* split = nullptr);

}  // namespace putgd::scroll

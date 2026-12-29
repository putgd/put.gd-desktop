#include "SideStep.h"
#include <algorithm>
#include <bit>
#include <cstring>
#include <iterator>

namespace putgd::scroll {

namespace {

// A step fits when it explains more than this share of the rows that show something.
// Standing still takes more: put.gd's own bar does that over a moving page.
constexpr double kFits = 0.10;
constexpr double kStays = 0.50;
// All that is compared has to fit, but for a caret or a moving scroll bar.
constexpr double kFitsAll = 0.98;
// So many rows and cells have to show something.
constexpr int kRowsNeeded = 48;
constexpr int kCellsNeeded = 500;
// A row is looked up in as many pieces, and not where it is one of many alike.
constexpr int kPieces = 4;
constexpr int kAlike = 4;

// Of a frame that no step fits, so many rows are tried moved to the side first, and
// so many of them have to be found one step away before all of it is looked at.
constexpr int kFew = 32;
constexpr int kFewNeeded = 2;

// Piece k of row y, 0 where it shows nothing. Next to a line of text there is a
// blank row that has texture, and it is like every other.
uint64_t piece(const CellRows& f, int y, int k, int lo, int hi) {
  const int from = lo + k * (hi - lo) / kPieces, to = lo + (k + 1) * (hi - lo) / kPieces;
  const uint16_t *cell = f.row(y), *texture = f.textureRow(y);
  if (to - from < 2 || !std::memcmp(cell + from, cell + from + 1, size_t(to - from - 1) * sizeof *cell)) return 0;
  int c = from;
  while (c < to && !(texture[c] && cell[c] != cell[c > from ? c - 1 : c + 1])) ++c;
  if (c == to) return 0;
  uint64_t h = 1469598103934665603ull + 2 * uint64_t(k);
  for (c = from; c < to; c += 4) {
    uint64_t four = 0;
    std::memcpy(&four, cell + c, size_t(std::min(4, to - c)) * sizeof *cell);
    h = (h ^ four) * 0x9e3779b97f4a7c15ull;
    h ^= h >> 32;
  }
  return h | 1;
}

// Rows by the step they moved.
struct Votes {
  std::vector<int> rows, last;
  int H;
  explicit Votes(int rowCount, int span) : rows(size_t(rowCount + span), 0), last(rows.size(), -1), H(rowCount) {}
  // Row y is row `from` of the frame before. How many moved as far, y counted once.
  int add(int y, int from) {
    const size_t d = size_t(from - y + H);
    if (last[d] == y) return 0;
    last[d] = y;
    return ++rows[d];
  }
};

}  // namespace

RowTable::RowTable(const CellRows& before, int lo, int hi) : before_(before), lo_(lo), hi_(hi) {
  static_assert(std::size(Entry{}.row) == kAlike);
  entries_.resize(std::bit_ceil(size_t(before.rows) * kPieces * 2));
  for (int y = 0; y < before.rows; ++y)
    for (int k = 0; k < kPieces; ++k) {
      const uint64_t key = piece(before, y, k, lo, hi);
      if (!key) continue;
      Entry& e = entries_[find(key)];
      e.key = key;
      if (e.count < kAlike) e.row[e.count] = y;
      ++e.count;
    }
}

size_t RowTable::find(uint64_t key) const {
  const size_t mask = entries_.size() - 1;
  size_t i = size_t(key >> 20) & mask;
  while (entries_[i].key && entries_[i].key != key) i = (i + 1) & mask;
  return i;
}

bool RowTable::stepFits(const CellRows& cur, std::vector<int>& few) const {
  Votes votes(cur.rows, before_.rows);
  // Of all rows, so of those that show something too.
  const int enough = int(kFits * cur.rows) + 1, enoughStay = int(kStays * cur.rows) + 1;
  int most = 0, stay = 0;
  few.clear();
  for (int y = 0; y < cur.rows; ++y) {
    bool shows = false;
    for (int k = 0; k < kPieces; ++k) {
      const uint64_t key = piece(cur, y, k, lo_, hi_);
      if (!key) continue;
      shows = true;
      const Entry& e = entries_[find(key)];
      for (int i = 0; e.count <= kAlike && i < e.count; ++i)
        if (e.row[i] != y) most = std::max(most, votes.add(y, e.row[i]));
    }
    if (shows) few.push_back(y);
    stay += shows && !std::memcmp(cur.row(y) + lo_, before_.row(y) + lo_, size_t(hi_ - lo_) * sizeof *cur.row(y));
    if (most >= enough || stay >= enoughStay) return true;
  }
  const int shown = int(few.size());
  if (shown < kRowsNeeded || most > kFits * shown || stay > kStays * shown) return true;
  // From the first to the last: with a long step only one end is on both frames.
  for (int i = 0; i < kFew; ++i) few[size_t(i)] = few[size_t(i) * size_t(shown - 1) / (kFew - 1)];
  few.resize(kFew);
  return false;
}

bool RowTable::has(const CellRows& cur, const std::vector<int>& few) const {
  const int H = before_.rows;
  Votes votes(H, H);
  for (size_t n = 0; n < few.size(); ++n)
    for (int k = 0; k < kPieces; ++k) {
      const uint64_t key = piece(cur, int(n), k, lo_, hi_);
      if (!key) continue;
      const Entry& e = entries_[find(key)];
      for (int i = 0; e.count <= kAlike && i < e.count; ++i)
        if (e.row[i] != few[n] && votes.add(few[n], e.row[i]) >= kFewNeeded) return true;
    }
  return false;
}

std::optional<int> RowTable::step(const CellRows& cur) const {
  Votes votes(cur.rows, before_.rows);
  for (int y = 0; y < cur.rows; ++y)
    for (int k = 0; k < kPieces; ++k) {
      const uint64_t key = piece(cur, y, k, lo_, hi_);
      if (!key) continue;
      const Entry& e = entries_[find(key)];
      for (int i = 0; e.count <= kAlike && i < e.count; ++i) votes.add(y, e.row[i]);
    }
  const auto most = std::max_element(votes.rows.begin(), votes.rows.end());
  if (!*most) return {};
  return int(most - votes.rows.begin()) - cur.rows;
}

std::optional<SideStep> sideStep(const CellRows& back, const CellRows& cur, const RowTable& table,
                                 const std::vector<uint8_t>& excluded, int blockRows) {
  const CellRows& before = table.frame();
  const int H = back.rows, C = back.cells;
  const std::optional<int> step = table.step(back);
  SideStep out;
  const int d = out.offset = step.value_or(0), y0 = std::max(0, -d), y1 = std::min(H, H - d);
  // A page that only moved to the side is no scrolled one.
  if (!d || y1 - y0 < kRowsNeeded) return {};
  const auto hidden = [&](int y, int c) { return excluded[size_t(y / blockRows) * size_t(C) + size_t(c)] != 0; };
  out.stands.assign(size_t(C), 0);
  for (int c = 0; c < C; ++c) {
    int moved = 0, stayed = 0;
    for (int y = y0; y < y1; ++y) {
      if (hidden(y, c) || hidden(y + d, c)) continue;
      moved += back.row(y)[c] == before.row(y + d)[c];
      stayed += cur.row(y)[c] == before.row(y)[c];
    }
    // A line at the window's edge is no reason: nothing else may be in the column yet.
    out.stands[size_t(c)] = stayed - moved >= kRowsNeeded;
  }
  int cells = 0, same = 0, rows = 0;
  for (int y = y0; y < y1; ++y) {
    const uint16_t *a = back.row(y), *b = before.row(y + d), *ta = back.textureRow(y), *tb = before.textureRow(y + d);
    int n = 0;
    for (int c = table.lo(); c < table.hi(); ++c) {
      if (!(ta[c] | tb[c]) || out.stands[size_t(c)] || hidden(y, c) || hidden(y + d, c)) continue;
      ++n;
      same += a[c] == b[c];
    }
    cells += n;
    rows += n > 0;
  }
  if (rows < kRowsNeeded || cells < kCellsNeeded || same < kFitsAll * cells) return {};
  return out;
}

}  // namespace putgd::scroll

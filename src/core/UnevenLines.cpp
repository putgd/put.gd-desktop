#include "UnevenLines.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace putgd::scroll {
namespace {

// Pieces of a row that vote for an offset each, and how often a piece may occur
// in the other frame before it says nothing.
constexpr int kPieces = 16;
constexpr int kSameMax = 16;
// Offsets that get a closer look: so many, with this share of the best one's votes.
constexpr size_t kLooks = 6;
constexpr double kLookVotes = 0.125;
// A row fits an offset when this share of its textured cells is the same.
constexpr double kRowFits = 0.90;
// One offset explains the frame from here on.
constexpr double kOneOffset = 0.95;
// The two offsets together must explain this share of the rows that show
// something, each of them alone at least kEach and kEachRows of them ...
constexpr double kBoth = 0.90;
constexpr double kEach = 0.05;
constexpr int kEachRows = 8;
// ... in an overlap of at least so many rows, and no other place comes near.
// When the two offsets explain nearly every shown row (kExact), a rival at a
// repeating row pitch (e.g. identical icons filling most of every row while
// unique names fill less than kClear, #3447) still stands apart if it leaves at
// least kEach and kEachRows rows unexplained. Non-zero steps under kLineRows
// need the same kExact bar.
constexpr int kRowsNeeded = 48;
constexpr double kClear = 0.15;
constexpr double kExact = 0.99;
// Lines take turns: from one offset to the other and back at least so often. A
// single band that moved a row further is a redraw caught half way.
constexpr int kTurns = 3;
// No line of text is lower than this; a shorter way is no line's.
constexpr int kLineRows = 8;
// What it costs to change from one offset to the other between two blank rows,
// between two that show the same (the middle of a letter), and elsewhere; a row
// that doesn't fit costs 1.
constexpr double kChange = 0.6;
constexpr double kInside = 3.0;
constexpr double kCut = 6.0;
// A row of a header is the same when its cells are no further apart than this
// (TrackerOptions::cellTolerance): a shade more or less is no movement.
constexpr int kSameCell = 480;
// The highlight under a resting pointer goes from line to line while the page
// moves (#4090): the same letters on another background. The backgrounds differ
// by kLitLeast to kLitMost, and a letter's cell from the one beside it by at least
// kLitLetter times as much. It is a band of at least kLitRows such rows, all with
// the same two backgrounds: a shadow at an edge fades from row to row. There are
// two at most: where it was and where it is.
constexpr int kLitLeast = 192;  // 3 grey levels
constexpr int kLitMost = 1536;  // 24 grey levels
constexpr int kLitLetter = 3;
constexpr int kLitRows = 6;
constexpr int kLitGap = 12;  // rows without a letter inside a line
constexpr int kLitBands = 2;
// Between two columns of a list no more than kGap of the rows show anything that
// moves. Of all columns together kColumnsExact of the rows must fit to the last cell
// (not the ticks of a tree line, or a line that came in at the edge a row off), and
// half of each.
constexpr double kGap = 0.02;
constexpr double kColumnsExact = 0.98;
// Lines that take turns do so in at least this share of a column's rows. A few that
// differ are something else.
constexpr double kTakesTurns = 0.15;
constexpr size_t kColumns = 8;  // in running text every word would be a column
// A cell stands still when this many of the five around it in its column do.
constexpr int kStillRows = 3;

struct Rows {
  const CellRows& cur;
  const CellRows& ref;
  const uint16_t* refGiven;
  int lo, hi;
  const std::vector<uint8_t>& skip;
  int blockRows;
  int top, bottom;  // the rows between a header and a footer that stand still
  // Whether the cell is there `d` or `d` + 1 rows further down in the frame
  // before, straightened or as it came. A straightened cell alone would keep a
  // mistake alive: where every line begins with the same digit, what was once
  // left on its row looks as if it stood still for good.
  bool moved(int y, int c, int d) const {
    const uint16_t a = cur.row(y)[c];
    const size_t at = size_t(y + d) * size_t(cur.cells) + size_t(c), below = at + size_t(cur.cells);
    return a == ref.cell[at] || a == ref.cell[below] || a == refGiven[at] || a == refGiven[below];
  }
  const uint8_t* skipRow(int y) const { return &skip[size_t(y / blockRows) * size_t(cur.cells)]; }
};

uint64_t mix(uint64_t h, uint64_t v) {
  h ^= v;
  h *= 0x9E3779B97F4A7C15ull;
  return h ^ (h >> 29);
}

// The rows between a header and a footer: from both ends of the frame the rows
// that stayed, as far as they show something that is nowhere else on it. A
// blank row that stayed is the page's.
std::pair<int, int> betweenBars(const CellRows& f, const uint16_t* onScreen) {
  const int H = f.rows, C = f.cells;
  std::vector<uint64_t> row(static_cast<size_t>(H));
  for (int y = 0; y < H; ++y) {
    uint64_t h = 1;
    for (int c = 0; c < C; ++c) h = mix(h, f.row(y)[c]);
    row[size_t(y)] = h;
  }
  const auto stayed = [&](int y) {
    return std::equal(f.row(y), f.row(y) + C, onScreen + size_t(y) * size_t(C),
                      [](uint16_t a, uint16_t b) { return std::abs(int(a) - int(b)) <= kSameCell; });
  };
  int a = 0, b = H;
  while (a < H && stayed(a)) ++a;
  while (b > a && stayed(b - 1)) --b;
  const auto page = [&](int y) { return std::find(row.begin() + a, row.begin() + b, row[size_t(y)]) != row.begin() + b; };
  while (a > 0 && page(a - 1)) --a;
  while (b < H && page(b)) ++b;
  return {a, b};
}

// The pieces of every row, 0 where one shows nothing or is skipped.
std::vector<uint64_t> pieces(const CellRows& f, const Rows& r, bool withSkip) {
  std::vector<uint64_t> out(size_t(f.rows) * kPieces, 0);
  const int n = r.hi - r.lo;
  for (int y = 0; y < f.rows; ++y) {
    const uint16_t *cell = f.row(y), *tex = f.textureRow(y);
    const uint8_t* skip = withSkip ? r.skipRow(y) : nullptr;
    for (int k = 0; k < kPieces; ++k) {
      const int a = r.lo + n * k / kPieces, b = r.lo + n * (k + 1) / kPieces;
      uint64_t h = uint64_t(k) + 1;
      bool shows = false, hidden = false;
      for (int c = a; c < b; ++c) {
        h = mix(h, cell[c]);
        shows |= tex[c] != 0;
        hidden |= skip && skip[c];
      }
      if (shows && !hidden) out[size_t(y) * kPieces + size_t(k)] = h ? h : 1;
    }
  }
  return out;
}

// #3659: an insert changes the distance between paragraphs. Measure each
// column separately so a scrolling rail beside the article cannot bridge it.
constexpr int kParagraphRows = 24;  // More than a single line of small text.
constexpr int kParagraphGap = 96;   // Allow blank space between paragraphs.
struct Stretch {
  int first = -1, last = -1, rows = 0;
  bool enough() const { return rows >= kEachRows && last - first >= kParagraphRows; }
};

struct Motion {
  int count = 0;
  std::vector<Stretch> columns;

  void add(int row, int piece) {
    if (columns.empty()) columns.resize(kPieces);
    ++count;
    Stretch& s = columns[size_t(piece)];
    if (!s.rows) s.first = row;
    ++s.rows;
    s.last = row;
  }
};

LineSplit splitArticle(const std::vector<Motion>& spans, const Rows& r) {
  const auto main = std::max_element(spans.begin(), spans.end(),
                                     [](const Motion& a, const Motion& b) { return a.count < b.count; });
  if (!main->count) return {};
  const auto zero = spans.begin() + r.cur.rows;
  for (auto it = spans.begin(); it != spans.end(); ++it) {
    if (!it->count || std::abs(it - main) < kParagraphRows) continue;
    int above = 0, below = 0;
    for (int k = 0; k < kPieces; ++k) {
      const Stretch &a = main->columns[size_t(k)], &b = it->columns[size_t(k)];
      if (!a.enough() || !b.enough()) continue;
      const bool first = a.first < b.first;
      const Stretch &upper = first ? a : b, &lower = first ? b : a;
      const int up = int((first ? main : it) - zero), down = int((first ? it : main) - zero);
      // They must stay in order in both frames and meet in one.
      const int closer = lower.first - upper.last + std::min(0, down - up);
      if (closer <= 0 || closer > kParagraphGap) continue;
      // A bar coming loose at the top or bottom can open a gap on
      // the very first step, before the tracker knows it was pinned.
      const int edge = r.cur.rows / 6;
      if (up > down && ((up < 0 && upper.last + up < edge) ||
                        (down > 0 && lower.first + down >= r.cur.rows - edge))) continue;
      int& agreeing = first ? above : below;
      if (++agreeing < 2) continue;
      // A header or footer catching at an edge also closes a gap.
      // Keep a textured piece of the slower stretch to check on the next step.
      if (down > up && (up > 0 || down < 0)) {
        const int n = r.hi - r.lo;
        return {up - down, up > 0 ? upper.first : lower.last, r.lo + n * k / kPieces, r.lo + n * (k + 1) / kPieces};
      }
      return {up - down};
    }
  }
  return {};
}

// How many pieces of rows of the frame lie `d` rows further down in the other
// one, for every d (index d + rows). Pieces that stood still don't count.
std::vector<int> votes(const Rows& r, const uint16_t* onScreen, LineSplit* split) {
  const int H = r.cur.rows;
  const std::vector<uint64_t> a = pieces(r.cur, r, true), b = pieces(r.ref, r, false);
  const int n0 = r.hi - r.lo;
  size_t size = 1;
  while (size < 2 * b.size()) size *= 2;
  std::vector<int32_t> head(size, -1), next(b.size(), -1);
  for (size_t i = b.size(); i-- > 0;) {
    if (!b[i]) continue;
    int32_t& h = head[size_t(b[i]) & (size - 1)];
    next[i] = h;
    h = int32_t(i);
  }
  std::vector<int> out(size_t(2 * H) + 1, 0);
  std::vector<Motion> spans(split ? out.size() : 0);
  int rows[kSameMax];
  for (size_t i = size_t(r.top) * kPieces; i < size_t(r.bottom) * kPieces; ++i) {
    if (!a[i]) continue;
    const int y = int(i / kPieces), k0 = int(i % kPieces);
    const int from = r.lo + n0 * k0 / kPieces, to = r.lo + n0 * (k0 + 1) / kPieces;
    const uint16_t* now = r.cur.row(y);
    if (std::equal(now + from, now + to, onScreen + size_t(y) * size_t(r.cur.cells) + from)) continue;
    int n = 0;
    for (int32_t j = head[size_t(a[i]) & (size - 1)]; j >= 0; j = next[size_t(j)]) {
      if (b[size_t(j)] != a[i]) continue;
      if (n == kSameMax) {
        n = 0;
        break;
      }
      rows[n++] = int(size_t(j) / kPieces);
    }
    if (split && n == 1 && rows[0] != y) {
      const uint8_t* skip = r.skipRow(rows[0]);
      if (std::all_of(skip + from, skip + to, [](uint8_t v) { return !v; }))
        spans[size_t(rows[0] - y + H)].add(y, k0);
    }
    for (int k = 0; k < n; ++k) ++out[size_t(rows[k] - y + H)];
  }
  if (split) *split = splitArticle(spans, r);
  return out;
}

// Which rows fit the offsets d and d + 1.
struct Fit {
  int d = 0;
  int lo = 0, hi = 0;            // the frame's rows that both offsets have in the other one
  std::vector<uint8_t> row;      // per row: bit 0 fits d, bit 1 fits d + 1; 4 shows nothing, 8 is highlighted and not counted
  std::vector<uint8_t> stays;    // per cell column
  int shown = 0, explained = 0;  // rows, and those that fit either offset
  int lit = 0;                   // the highlighted ones, in neither of the two
  int first = 0, second = 0, only[2] = {0, 0};  // all that fit d, d + 1, and just one of them
  double one() const { return all() ? double(std::max(first, second)) / all() : 0; }
  double both() const { return shown ? double(explained) / shown : 0; }
  int all() const { return shown + lit; }
  // How much speaks for this step next to another: the highlighted rows too.
  double withLit() const { return all() ? double(explained + lit) / all() : 0; }
};

// The value most of the cells [lo, hi) of a row have, or -1 where fewer than half do.
int plain(const uint16_t* row, const Rows& r) {
  int value = -1, lead = 0, n = 0;
  for (int c = r.lo; c < r.hi; ++c) {
    if (!lead) value = row[c];
    lead += row[c] == value ? 1 : -1;
  }
  for (int c = r.lo; c < r.hi; ++c) n += row[c] == value;
  return 2 * n > r.hi - r.lo ? value : -1;
}

struct Backgrounds {
  int before = -1, now = -1;
  bool operator==(const Backgrounds&) const = default;
};

// The two backgrounds, if row y shows the letters of row `to` of the frame before
// on another one. A cell a letter covers in part changes by less than a plain one.
std::optional<Backgrounds> lit(const Rows& r, const Fit& f, int y, int to) {
  const uint16_t *a = r.cur.row(y), *b = r.ref.row(to), *ta = r.cur.textureRow(y), *tb = r.ref.textureRow(to);
  const int now = plain(a, r), before = plain(b, r), change = now - before;
  if (now < 0 || before < 0 || std::abs(change) < kLitLeast || std::abs(change) > kLitMost) return {};
  const uint8_t *skip = r.skipRow(y), *there = r.skipRow(to);
  int n = 0, same = 0, letters = 0;
  for (int c = r.lo; c < r.hi; ++c) {
    if (!(ta[c] | tb[c]) || f.stays[size_t(c)] || skip[c] || there[c]) continue;
    const int by = int(a[c]) - int(b[c]);
    const bool fits = by >= std::min(0, change) && by <= std::max(0, change);
    ++n;
    same += fits;
    letters += fits && std::abs(int(b[c]) - before) >= kLitLetter * std::abs(change);
  }
  if (!letters || same < kRowFits * n) return {};
  return Backgrounds{before, now};
}

// Takes the highlighted rows out of the count of those that have to fit. Whether
// the lines moved by one offset or by two, they still say.
void leaveOutHighlight(const Rows& r, Fit& f) {
  struct Band {
    int first, last, rows;
    Backgrounds colours;
  };
  std::vector<Band> bands;
  std::vector<uint8_t> fits(f.row.size(), 0);
  for (int y = f.lo; y < f.hi; ++y) {
    if (f.row[size_t(y)]) continue;
    const auto first = lit(r, f, y, y + f.d), second = lit(r, f, y, y + f.d + 1);
    if (!first && !second) continue;
    const Backgrounds colours = first ? *first : *second;
    fits[size_t(y)] = uint8_t(int(first.has_value()) | int(second.has_value()) << 1 | 8);
    if (bands.empty() || y - bands.back().last > kLitGap || !(bands.back().colours == colours))
      bands.push_back({y, y, 0, colours});
    bands.back().last = y;
    ++bands.back().rows;
  }
  std::erase_if(bands, [](const Band& b) { return b.rows < kLitRows; });
  if (int(bands.size()) > kLitBands) return;
  for (const Band& b : bands)
    for (int y = b.first; y <= b.last; ++y)
      if (fits[size_t(y)]) {
        f.row[size_t(y)] = fits[size_t(y)];
        --f.shown;
        ++f.lit;
        const int k = fits[size_t(y)] & 3;
        f.first += k & 1;
        f.second += k >> 1;
        if (k == 1 || k == 2) ++f.only[k - 1];
      }
}

// Of a column, `stays` is only for its own cells.
Fit fit(const Rows& r, const uint16_t* onScreen, int d, bool column = false) {
  const int H = r.cur.rows, C = r.cur.cells;
  Fit f;
  f.d = d;
  f.lo = std::max(r.top, r.top - d);
  f.hi = std::min(r.bottom, r.bottom - d - 1);
  f.row.assign(size_t(H), 4);
  f.stays.assign(size_t(C), 0);
  if (f.hi - f.lo < kRowsNeeded) return f;
  // Columns that stand still (a side bar, a scroll bar) say nothing here. What
  // every line begins with (a 0, a bracket) looks the same in place and moved.
  std::vector<int> still(size_t(C), 0), moved(size_t(C), 0);
  const int from = column ? r.lo : 0, to = column ? r.hi : C;
  for (int y = f.lo; y < f.hi; ++y) {
    const uint16_t *a = r.cur.row(y), *ta = r.cur.textureRow(y), *g = onScreen + size_t(y) * size_t(C);
    const uint8_t* skip = r.skipRow(y);
    for (int c = from; c < to; ++c) {
      if (!ta[c] || skip[c]) continue;
      still[size_t(c)] += a[c] == g[c];
      moved[size_t(c)] += r.moved(y, c, d);
    }
  }
  for (size_t c = 0; c < size_t(C); ++c) f.stays[c] = still[c] > 2 * moved[c];
  for (int y = f.lo; y < f.hi; ++y) {
    const uint16_t *a = r.cur.row(y), *ta = r.cur.textureRow(y);
    const uint8_t* skip = r.skipRow(y);
    int fits = 0, shown = 0;
    for (int k = 0; k < 2; ++k) {
      const uint16_t *b = r.ref.row(y + d + k), *tb = r.ref.textureRow(y + d + k);
      const uint8_t* there = r.skipRow(y + d + k);
      int n = 0, same = 0;
      for (int c = r.lo; c < r.hi; ++c) {
        const int in = ((ta[c] | tb[c]) != 0) & !f.stays[size_t(c)] & !skip[c] & !there[c];
        n += in;
        same += in & (a[c] == b[c]);
      }
      shown = std::max(shown, n);
      if (same >= (column ? 1 : kRowFits) * n) fits |= 1 << k;
    }
    if (!shown) continue;
    f.row[size_t(y)] = uint8_t(fits);
    ++f.shown;
    f.explained += fits != 0;
    f.first += fits & 1;
    f.second += fits >> 1;
    if (fits == 1 || fits == 2) ++f.only[fits - 1];
  }
  leaveOutHighlight(r, f);
  return f;
}

// After how many rows the lines are rounded the same way again: 45 for lines of
// 22.5. 0 where the rows that are known don't say.
int period(const Fit& f) {
  // All rounded the same way (e.g. a single-offset column in unevenColumns):
  // every row says so, so uncompared rows keep the majority offset.
  if (const auto [less, more] = std::minmax(f.only[0], f.only[1]); more && less <= kEach * more) return 1;
  const int n = f.hi - f.lo, all = f.only[0] + f.only[1];
  std::vector<int> a, b;
  int from = 0, to = 0;
  long long bestNum = 0, bestDen = 1;
  for (int p = 2 * kLineRows; 3 * p <= 2 * n; ++p) {
    a.assign(size_t(p), 0);
    b.assign(size_t(p), 0);
    for (int y = f.lo; y < f.hi; ++y) {
      const uint8_t v = f.row[size_t(y)] & 3;
      if (v == 1) ++a[size_t(y % p)];
      if (v == 2) ++b[size_t(y % p)];
    }
    int off = 0;
    for (size_t k = 0; k < size_t(p); ++k) off += std::min(a[k], b[k]);
    int same[2] = {0, 0}, tested = 0;
    for (int y = f.lo; y + p < f.hi; ++y) {
      const uint8_t u = f.row[size_t(y)] & 3, w = f.row[size_t(y + p)] & 3;
      const bool u1 = u == 1 || u == 2, w1 = w == 1 || w == 2;
      if (!u1 && !w1) continue;
      ++tested;
      if (u == w) ++same[u - 1];
    }
    const int matched = same[0] + same[1];
    // The first stretch of periods that fit modulo p and actually repeat both
    // offsets across lag p; pick the sharpest alignment peak inside it (#4483).
    if (off > all / 50 || !same[0] || !same[1] || matched < 2 * kEachRows || 3 * matched < tested) {
      if (from) break;
      continue;
    }
    const long long num = matched - off;
    const long long lhs = num * bestDen, rhs = bestNum * tested;
    if (!from || lhs > rhs) {
      from = to = p;
      bestNum = num;
      bestDen = tested;
    } else if (lhs == rhs) {
      to = p;
    }
  }
  return from && to - from <= 4 ? (from + to) / 2 : 0;
}

// Which of the two offsets each row of the frame has: 0 or 1. Of the cells [from, to)
// where the lines are told apart.
std::vector<uint8_t> lines(const Rows& rows, const Fit& pick, int from, int to) {
  const CellRows& cur = rows.cur;
  const int H = cur.rows;
  // Every row of the frame gets one of the two offsets: where the rows are
  // known by what fits, elsewhere by the rounding coming round again.
  std::vector<double> cost(size_t(2 * H), 0);
  const int p = period(pick);
  std::vector<int> a(size_t(std::max(p, 1)), 0), b = a;
  if (p)
    for (int y = pick.lo; y < pick.hi; ++y) {
      a[size_t(y % p)] += (pick.row[size_t(y)] & 3) == 1;
      b[size_t(y % p)] += (pick.row[size_t(y)] & 3) == 2;
    }
  for (int y = 0; y < H; ++y) {
    if (y >= pick.lo && y < pick.hi) {
      const uint8_t fits = pick.row[size_t(y)] & 3;
      if (fits != 1 && fits != 2) continue;
      cost[size_t(2 * y) + (fits == 1)] = 1;
    } else if (p && a[size_t(y % p)] != b[size_t(y % p)]) {
      cost[size_t(2 * y) + (a[size_t(y % p)] > b[size_t(y % p)])] = 1;
    }
  }
  // The cheapest way through, changing between two rows that show the same.
  std::vector<double> sum(size_t(2 * H), 0);
  std::vector<uint8_t> change(size_t(2 * H), 0);
  for (size_t k = 0; k < 2; ++k) sum[k] = cost[k];
  for (int y = 1; y < H; ++y) {
    bool same = true, blank = true;
    const uint16_t *r0 = cur.row(y - 1), *r1 = cur.row(y), *t = cur.textureRow(y);
    const uint8_t *skip0 = rows.skipRow(y - 1), *skip1 = rows.skipRow(y);
    for (int c = from; c < to && same; ++c) {
      if (pick.stays[size_t(c)] || skip0[c] || skip1[c]) continue;
      same = r0[c] == r1[c];
      blank &= t[c] == 0;
    }
    const double turn = !same ? kCut : blank ? kChange : kInside;
    for (size_t k = 0; k < 2; ++k) {
      const double stay = sum[size_t(2 * y - 2) + k], other_ = sum[size_t(2 * y - 2) + 1 - k] + turn;
      change[size_t(2 * y) + k] = other_ < stay;
      sum[size_t(2 * y) + k] = std::min(stay, other_) + cost[size_t(2 * y) + k];
    }
  }
  std::vector<uint8_t> second(static_cast<size_t>(H));
  size_t k = sum[size_t(2 * H - 1)] < sum[size_t(2 * H - 2)];
  for (int y = H - 1; y >= 0; --y) {
    second[size_t(y)] = uint8_t(k);
    if (change[size_t(2 * y) + k]) k = 1 - k;
  }
  return second;
}

// Where row y of the frame with its lines put back comes from, as LineShift::from.
// Returns the row that the frame doesn't show any more, or -1: at the end where lines
// leave it. A column can also lack one where they come in.
int putBack(const Rows& rows, const std::vector<uint8_t>& second, int base, bool down, int8_t* from) {
  const int top = rows.top, bottom = rows.bottom;
  int gone = -1;
  std::vector<uint8_t> have(second.size(), 0);
  for (int y = top; y < bottom; ++y) {
    const int to = y + second[size_t(y)] - base;
    if (to < top || to >= bottom) continue;
    from[to] = int8_t(y - to);
    have[size_t(to)] = 1;
  }
  // Between two lines the row above is repeated. At the frame's edge the row
  // isn't on it any more.
  for (int y = top; y < bottom; ++y)
    if (!have[size_t(y)]) {
      if (y == (down ? top : bottom - 1)) gone = y;
      if (y > top) from[y] = int8_t(from[y - 1] - 1);
    }
  return gone;
}

// LineShift::stays, for the offset of `pick`.
std::vector<uint8_t> standing(const Rows& rows, const uint16_t* onScreen, const Fit& pick, const std::vector<uint8_t>& excluded,
                              const std::vector<uint8_t>& pinned) {
  const CellRows& cur = rows.cur;
  const int H = cur.rows, C = cur.cells, blockRows = rows.blockRows;
  std::vector<uint8_t> out(size_t(H) * size_t(C));
  const auto same = [&](int y, int c) { return cur.row(y)[c] == onScreen[size_t(y) * size_t(C) + size_t(c)]; };
  const auto any = [&](const CellRows& frame, int y, const auto& counts) {
    const uint8_t* skip = rows.skipRow(y);
    for (int c = 0; c < C; ++c)
      if (frame.textureRow(y)[c] && !skip[c] && !pick.stays[size_t(c)] && counts(c)) return true;
    return false;
  };
  const auto changed = [&](int y) { return any(cur, y, [&](int c) { return !same(y, c); }); };
  // Beside a bar a blank row has the bar's edge for texture, so it is compared with the next row further in.
  const auto blank = [&](int y, int in) {
    return !any(rows.ref, y, [&](int c) { return !rows.skipRow(in)[c] && std::abs(int(rows.ref.row(y)[c]) - int(rows.ref.row(in)[c])) > kSameCell; });
  };
  // A terminal draws no line that doesn't fit whole: the rows under its last one are
  // blank. What a line begins with, and the one before it here began with too, isn't
  // missing there because it stood still (#3790).
  int first = rows.top, last = rows.bottom;
  while (last > first + 1 && blank(last - 1, last - 2)) --last;
  while (first < last - 1 && blank(first, first + 1)) ++first;
  std::vector<uint8_t> tells(size_t(H), 0);
  for (int y = std::max(0, pick.lo); y < std::min(H, pick.hi); ++y)
    tells[size_t(y)] = (y + pick.d + 1 >= first && y + pick.d < last) || !changed(y);
  const auto known = [&](int y) { return y >= pick.lo && y < pick.hi; };
  const auto stands = [&](int y, int c) {
    return known(y) && tells[size_t(y)] && cur.textureRow(y)[c] && same(y, c) && !rows.moved(y, c, pick.d);
  };
  for (int c = 0; c < C; ++c)
    for (int y = 0, n = stands(0, c) + stands(1, c); y < H; ++y) {
      n += stands(y + 2, c) - stands(y - 3, c);
      out[size_t(y) * size_t(C) + size_t(c)] =
          pick.stays[size_t(c)] | (n >= kStillRows) | excluded[size_t(y / blockRows) * size_t(C) + size_t(c)];
    }
  // A pinned block that shows what it showed before, and not only what moved there.
  for (int y0 = 0; y0 < H; y0 += blockRows)
    for (int c = 0; c < C; ++c) {
      if (!pinned[size_t(y0 / blockRows) * size_t(C) + size_t(c)]) continue;
      const int y1 = std::min(y0 + blockRows, H);
      bool stay = true, moves = false;
      for (int y = y0; y < y1 && stay; ++y) {
        stay = same(y, c);
        moves |= known(y) && cur.textureRow(y)[c] && rows.moved(y, c, pick.d);
      }
      for (int y = y0; y < y1 && stay && !moves; ++y) out[size_t(y) * size_t(C) + size_t(c)] = 1;
    }
  return out;
}

int turnsOf(const std::vector<uint8_t>& second, const Fit& pick) {
  int turns = 0;
  for (int y = pick.lo + 1; y < pick.hi; ++y) turns += second[size_t(y)] != second[size_t(y - 1)];
  return turns;
}

// A column of a list, from pixel x on to the next one. Cells [lo, hi) are all its own.
struct Column {
  int x, lo, hi, gap;  // the pixels that are empty before it
  Fit fit = {};
  std::vector<uint8_t> second = {};
};

// Whether two columns show the same lines of a list: together they have as many as
// alone, where a narrow piece can break its letters in two. The lines of a side bar
// close gaps between those of the page.
bool sameLines(const Fit& a, const Fit& b) {
  int n[3] = {0, 0, 0}, was = 0;
  for (size_t y = size_t(a.lo); y < size_t(a.hi); ++y) {
    const int left = !(a.row[y] & 4), right = !(b.row[y] & 4), now = left | right << 1 | (left | right) << 2;
    for (int k = 0; k < 3; ++k) n[k] += (now & ~was) >> k & 1;
    was = now;
  }
  const int alone = std::min(n[0], n[1]);
  return alone >= kTurns && 5 * std::abs(n[2] - alone) <= alone;
}

// The gaps between columns can be narrower than a cell.
std::vector<Column> columns(const Rows& r, const LineFrames& f) {
  const int W = f.width, P = f.cellPx, C = r.cur.cells;
  std::vector<int> other(size_t(W), 0), still(size_t(W), 0);
  int rows = 0;
  for (int y = r.top; y < r.bottom; ++y) {
    const int ground = plain(r.cur.row(y), r);
    if (ground < 0) continue;
    const uint8_t* row = f.pixels + y * f.stride;
    const uint16_t *a = r.cur.row(y), *g = f.onScreen + size_t(y) * size_t(C);
    const auto at = [&](int x) {
      uint32_t v;
      std::memcpy(&v, row + size_t(x) * 4, 4);
      return v & 0xFFFFFFu;
    };
    const uint32_t colour = at(int(std::find(a + r.lo, a + r.hi, ground) - a) * P);
    ++rows;
    for (int x = 0; x < W; ++x)
      if (at(x) != colour) {
        const int c = std::min(x / P, C - 1);
        ++(a[c] == g[c] || r.skipRow(y)[c] ? still : other)[size_t(x)];
      }
  }
  std::vector<Column> out;
  if (rows < kRowsNeeded) return out;
  int gap = 0, from = 0, to = 0;  // pixels in the gap, and the last stretch of it that is empty in every row
  for (int x = 0; x < W; ++x) {
    const int moves = rows - still[size_t(x)];
    if (2 * moves >= rows && other[size_t(x)] <= kGap * moves) {
      if (!gap++) from = to = x;
      if (!other[size_t(x)]) {
        if (to < x) from = x;
        to = x + 1;
      }
      continue;
    }
    if (gap || !x) {
      // What starts a pixel early in a few lines is still the column's. Between two
      // cells, if the empty stretch reaches one.
      const int start = to > from ? to : x, begin = out.empty() ? 0 : start - start % P >= from ? start - start % P : start;
      if (!out.empty()) out.back().hi = begin / P;
      // A thin letter without a cell of its own goes with the letter that is nearer.
      const bool thin = !out.empty() && out.back().lo >= out.back().hi;
      if (thin && (out.size() == 1 || out.back().gap > gap)) {
        out.back().hi = C;
      } else {
        if (thin) {
          out.pop_back();
          out.back().hi = begin / P;
        }
        out.push_back({begin, (begin + P - 1) / P, C, gap});
      }
    }
    gap = 0;
  }
  return out;
}

// Dolphin puts the name, the size and the date of a file on whole rows each on its
// own (#2708): every one of them moved by one of the two offsets, but not the same.
// Only where that explains the frame to the last cell of nearly every row.
std::optional<LineShift> unevenColumns(const Rows& rows, const LineFrames& frames, const std::vector<int>& looks,
                                       const std::vector<uint8_t>& excluded, const std::vector<uint8_t>& pinned) {
  const int H = rows.cur.rows;
  const uint16_t* onScreen = frames.onScreen;
  std::vector<Column> list = columns(rows, frames);
  if (list.size() < 2) return {};
  struct Sum {
    int d = 0, shown = 0, explained = 0, lit = 0, only[2] = {0, 0};
    double share() const { return shown + lit ? double(explained + lit) / (shown + lit) : 0; }
  };
  const auto within = [&](const Column& c) { return c.lo < rows.hi && c.hi > rows.lo; };
  const auto fitColumn = [&](Column& c, int d) {
    c.fit = fit({rows.cur, rows.ref, rows.refGiven, c.lo, c.hi, rows.skip, rows.blockRows, rows.top, rows.bottom}, onScreen, d, true);
  };
  const auto total = [&](const std::vector<Column>& all, int d) {
    Sum s;
    s.d = d;
    for (const Column& c : all) {
      if (!within(c)) continue;
      s.shown += c.fit.shown;
      s.explained += c.fit.explained;
      s.lit += c.fit.lit;
      for (int k = 0; k < 2; ++k) s.only[k] += c.fit.only[k];
    }
    return s;
  };
  std::vector<Sum> sums;
  size_t most = 0;
  std::vector<Column> pieces;
  for (int d : looks) {
    if (std::any_of(sums.begin(), sums.end(), [&](const Sum& s) { return s.d == d; })) continue;
    for (Column& c : list) fitColumn(c, d);
    sums.push_back(total(list, d));
    if (sums.size() > 1 && sums.back().explained + sums.back().lit <= sums[most].explained + sums[most].lit) continue;
    most = sums.size() - 1;
    pieces = list;
  }
  const int d = sums[most].d;
  if (d == 0 || d == -1 || 4 * std::abs(d) > 3 * H || sums[most].explained < kColumnsExact * sums[most].shown) return {};
  for (const Sum& s : sums)
    if (std::abs(s.d - d) > 1 && 2 * s.shown >= sums[most].shown &&
        (s.share() > sums[most].share() - kEach || s.shown - s.explained < kEachRows))
      return {};
  // Two pieces are one column unless a line tells them apart: the end of the longest
  // name has too few lines to say how it moved. A piece that fits worse stays alone.
  std::vector<Column> pick;
  for (const Column& c : pieces) {
    const auto apart = [&] {
      int worse = 0, left = 0, right = 0;  // of the line so far: the offsets that alone fit a row
      for (int y = c.fit.lo; y < c.fit.hi; ++y) {
        const int a = pick.back().fit.row[size_t(y)], b = c.fit.row[size_t(y)];
        if (a & b & 4) left = right = 0;
        if (int k = a & 3; k != 3) left |= k;
        if (int k = b & 3; k != 3) right |= k;
        if (left && right && (left | right) == 3) return true;
        worse += !((a | b) & 4) && !a != !b;
      }
      return worse >= kEachRows;
    };
    if (!pick.empty() && !apart()) {
      Column both = pick.back();
      both.hi = c.hi;
      fitColumn(both, d);
      // Nor are they one where a row that fits in each doesn't fit in both, so together
      // they leave no more rows unexplained than the pieces did.
      const auto was = [&](int y) { return (pick.back().fit.row[size_t(y)] & 7) && (c.fit.row[size_t(y)] & 7); };
      bool one = true;
      for (int y = c.fit.lo; y < c.fit.hi && one; ++y) one = both.fit.row[size_t(y)] || !was(y);
      if (one) {
        pick.back() = both;
        continue;
      }
    }
    pick.push_back(c);
  }
  const Sum best = total(pick, d);
  if (pick.size() < 2 || pick.size() > kColumns || best.shown < 2 * kRowsNeeded ||
      std::min(best.only[0], best.only[1]) < std::max<double>(kEachRows, kEach * best.shown) ||
      std::any_of(pick.begin(), pick.end(), [](const Column& c) { return 2 * c.fit.explained < c.fit.shown; }))
    return {};
  const auto sound = [&](const Column& c) { return within(c) && c.fit.explained >= kOneOffset * c.fit.shown; };
  const bool down = best.d > 0;
  int base = down ? 1 : 0, cut = 0, side = -1;
  ColumnRounding seen = *frames.rounding;
  for (Column& c : pick) {
    c.second = lines(rows, c.fit, c.lo, c.hi);
    const uint8_t edge = c.second[size_t(down ? rows.bottom - 1 : rows.top)];
    base = down ? std::min<int>(base, edge) : std::max<int>(base, edge);
    for (int y = c.fit.lo; y < c.fit.hi && within(c); ++y) {
      const uint8_t fits = c.fit.row[size_t(y)];
      cut += (fits & 3) && !(fits >> c.second[size_t(y)] & 1);
    }
    const int less = std::min(c.fit.only[0], c.fit.only[1]);
    if (sound(c) && less >= std::max<double>(kEachRows, kTakesTurns * c.fit.all()) && turnsOf(c.second, c.fit) >= kTurns) seen.proved = true;
  }
  // Only pieces that most lines have: one letter can fit anywhere.
  int longest = 0;
  const Column* left = nullptr;
  for (const Column& c : pieces) longest = std::max(longest, within(c) ? c.fit.shown : 0);
  for (const Column& c : pieces) {
    const auto [less, more] = std::minmax(c.fit.only[0], c.fit.only[1]);
    if (!sound(c) || 2 * c.fit.shown < longest || more < kEachRows || less > kEach * more) continue;
    const int now = c.fit.only[1] > c.fit.only[0];
    if (left && now != side && sameLines(left->fit, c.fit)) seen.changes(left->x, c.x);
    side = now;
    left = &c;
  }
  if (cut > (1 - kExact) * best.shown) return {};
  // A side bar that moves a row further than the page beside it looks the same, but
  // only ever from one place on, in all of its lines, and those aren't the page's.
  *frames.rounding = seen;
  if (!seen.proved) return {};
  LineShift out;
  out.offset = best.d + base;
  out.stays = standing(rows, onScreen, fit(rows, onScreen, best.d), excluded, pinned);
  out.from.assign(pick.size() * size_t(H), 0);
  out.columns.clear();
  out.lacks.clear();
  for (size_t i = 0; i < pick.size(); ++i) {
    out.columns.push_back(pick[i].x);
    const int gone = putBack(rows, pick[i].second, base, down, &out.from[i * size_t(H)]);
    out.lacks.push_back(gone >= 0);
    if (gone >= 0) out.gone = gone;
  }
  return out;
}

}  // namespace

std::optional<LineShift> unevenLines(const LineFrames& frames, int lo, int hi, const std::vector<uint8_t>& excluded,
                                     const std::vector<uint8_t>& pinned, int blockRows, LineSplit* split) {
  const CellRows &cur = frames.given, &ref = frames.before;
  const uint16_t* onScreen = frames.onScreen;
  const int H = cur.rows, C = cur.cells;
  std::vector<uint8_t> skip = excluded;
  for (size_t i = 0; i < skip.size(); ++i) skip[i] |= pinned[i];
  const auto [top, bottom] = betweenBars(cur, onScreen);
  const Rows rows{cur, ref, frames.beforeGiven, lo, hi, skip, blockRows, top, bottom};
  const std::vector<int> v = votes(rows, onScreen, split);
  const auto at = [&](int d) { return std::abs(d) < H ? v[size_t(d + H)] : 0; };
  std::vector<int> looks;
  std::vector<uint8_t> taken(v.size() + 2, 0);
  int first = 0;
  while (looks.size() < kLooks) {
    int d = 0, most = 0;
    for (int e = 1 - H; e < H - 1; ++e)
      if (!taken[size_t(e + H)] && at(e) + at(e + 1) > most) {
        most = at(e) + at(e + 1);
        d = e;
      }
    first = std::max(first, most);
    if (!most || most < kLookVotes * first) break;
    looks.push_back(d);
    for (int e = d - 1; e <= d + 1; ++e) taken[size_t(e + H)] = 1;
  }
  // The usual case: nowhere do both of two neighbours have a share of the votes.
  const auto shared = [&](int d) { return std::min(at(d), at(d + 1)) >= kEach / 2 * (at(d) + at(d + 1)); };
  // Of a column that is narrow few pieces vote, so on both sides of the one that leads.
  const auto byColumn = [&]() -> std::optional<LineShift> {
    if (!frames.rounding) return {};
    std::vector<int> each;
    for (int d : looks) {
      const int lead = at(d) >= at(d + 1) ? d : d + 1;
      each.insert(each.end(), {lead - 1, lead});
    }
    return unevenColumns(rows, frames, each, excluded, pinned);
  };
  // Whole rows would hide an icon that moved unlike the long name beside it.
  const bool columnsFirst = frames.rounding && frames.rounding->proved && !looks.empty();
  if (columnsFirst)
    if (auto shift = byColumn()) return shift;
  if (std::none_of(looks.begin(), looks.end(), shared)) {
    if (columnsFirst || looks.empty() || fit(rows, onScreen, looks.front()).one() >= kOneOffset) return {};
    return byColumn();
  }
  std::vector<Fit> fits;
  size_t most = 0;
  for (int d : looks) {
    fits.push_back(fit(rows, onScreen, d));
    if (fits.back().explained + fits.back().lit > fits[most].explained + fits[most].lit) most = fits.size() - 1;
  }
  const Fit& pick = fits[most];
  const bool exact = pick.both() >= kExact;
  const bool nonZero = pick.d != 0 && pick.d != -1;
  const bool rival = std::any_of(fits.begin(), fits.end(), [&](const Fit& f) {
    if (&f == &pick || f.all() < kRowsNeeded || 2 * f.all() < pick.all()) return false;
    if (f.withLit() <= pick.both() - kClear) return false;
    return !(exact && f.withLit() <= pick.both() - kEach && f.shown - f.explained >= kEachRows);
  });
  if (!nonZero || (std::abs(pick.d) < kLineRows && !exact) || pick.shown < kRowsNeeded || pick.both() < kBoth ||
      pick.one() >= kOneOffset || rival ||
      std::min(pick.only[0], pick.only[1]) < std::max<double>(kEachRows, kEach * pick.all()))
    return !columnsFirst && pick.one() < kOneOffset ? byColumn() : std::nullopt;
  const std::vector<uint8_t> second = lines(rows, pick, 0, C);
  if (turnsOf(second, pick) < kTurns) return {};
  // As one offset: that of the rows at the end where new ones come in, so that
  // all of those are there. A row that falls out at the other end is known.
  LineShift out;
  out.stays = standing(rows, onScreen, pick, excluded, pinned);
  const int base = second[size_t(pick.d > 0 ? bottom - 1 : top)];
  out.offset = pick.d + base;
  out.from.assign(size_t(H), 0);
  out.gone = putBack(rows, second, base, pick.d > 0, out.from.data());
  return out;
}

}  // namespace putgd::scroll

#include "SideStep.h"
#include <algorithm>
#include <cstdlib>
#include <unordered_map>

namespace putgd::scroll {

namespace {

// A step fits when it explains more than this share of the rows that show something.
constexpr double kFits = 0.10;
// All that is compared has to fit, but for a caret or a moving scroll bar.
constexpr double kFitsAll = 0.98;
// So many rows and cells have to show something.
constexpr int kRowsNeeded = 48;
constexpr int kCellsNeeded = 500;
// A row is looked up in as many pieces, and not where it is one of many alike.
constexpr int kPieces = 4;
constexpr int kAlike = 4;

// The pieces of every row, 0 where one shows nothing. Next to a line of text there is
// a blank row that has texture, and it is like every other.
std::vector<uint64_t> pieces(const CellRows& f, int lo, int hi) {
  std::vector<uint64_t> out(size_t(f.rows) * kPieces, 0);
  for (int y = 0; y < f.rows; ++y)
    for (int k = 0; k < kPieces; ++k) {
      uint64_t h = 1469598103934665603ull;
      bool shows = false;
      const int from = lo + k * (hi - lo) / kPieces, to = lo + (k + 1) * (hi - lo) / kPieces;
      for (int c = from; c < to; ++c) {
        h = (h ^ f.row(y)[c]) * 1099511628211ull;
        shows |= f.textureRow(y)[c] && f.row(y)[c] != f.row(y)[c > from ? c - 1 : c + 1];
      }
      if (shows) out[size_t(y) * kPieces + size_t(k)] = h | 1;
    }
  return out;
}

struct Votes {
  int offset = 0;  // the one with the most rows
  int rows = 0, shown = 0;
};

// How many rows of `cur` show in some piece what `before` has `offset` rows further down.
Votes vote(const CellRows& cur, const CellRows& before, int lo, int hi) {
  const std::vector<uint64_t> now = pieces(cur, lo, hi), was = pieces(before, lo, hi);
  std::unordered_map<uint64_t, std::vector<int>> at;
  const auto key = [](uint64_t h, size_t k) { return h + 2 * k; };
  for (size_t i = 0; i < was.size(); ++i)
    if (was[i]) at[key(was[i], i % kPieces)].push_back(int(i / kPieces));
  const int H = cur.rows;
  std::vector<int> votes(size_t(2 * H), 0), last(size_t(2 * H), -1);
  Votes out;
  for (int y = 0; y < H; ++y) {
    bool shows = false;
    for (size_t k = 0; k < kPieces; ++k) {
      const uint64_t h = now[size_t(y) * kPieces + k];
      shows |= h != 0;
      const auto same = h ? at.find(key(h, k)) : at.end();
      if (same == at.end() || same->second.size() > kAlike) continue;
      for (int from : same->second) {
        const size_t d = size_t(from - y + H);
        votes[d] += last[d] != y;  // a row counts once
        last[d] = y;
      }
    }
    out.shown += shows;
  }
  const auto most = std::max_element(votes.begin(), votes.end());
  out.offset = int(most - votes.begin()) - H;
  out.rows = *most;
  return out;
}

}  // namespace

bool stepFits(const CellRows& cur, const CellRows& before, int lo, int hi) {
  const Votes v = vote(cur, before, lo, hi);
  return v.shown < kRowsNeeded || v.rows > kFits * v.shown;
}

std::optional<SideStep> sideStep(const CellRows& back, const CellRows& cur, const CellRows& before, int lo, int hi,
                                 const std::vector<uint8_t>& excluded, int blockRows) {
  const int H = back.rows, C = back.cells;
  const Votes v = vote(back, before, lo, hi);
  SideStep out;
  out.offset = v.offset;
  const int d = v.offset, y0 = std::max(0, -d), y1 = std::min(H, H - d);
  // A page that only moved to the side is no scrolled one.
  if (!v.rows || !d || y1 - y0 < kRowsNeeded) return {};
  const auto hidden = [&](int y, int c) { return excluded[size_t(y / blockRows) * size_t(C) + size_t(c)] != 0; };
  out.stands.assign(size_t(C), 0);
  for (int c = 0; c < C; ++c) {
    int moved = 0, stayed = 0;
    for (int y = y0; y < y1; ++y) {
      if (hidden(y, c) || hidden(y + d, c)) continue;
      moved += back.row(y)[c] == before.row(y + d)[c];
      stayed += cur.row(y)[c] == before.row(y)[c];
    }
    out.stands[size_t(c)] = stayed > moved;
  }
  int cells = 0, same = 0, rows = 0;
  for (int y = y0; y < y1; ++y) {
    const uint16_t *a = back.row(y), *b = before.row(y + d), *ta = back.textureRow(y), *tb = before.textureRow(y + d);
    int n = 0;
    for (int c = lo; c < hi; ++c) {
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

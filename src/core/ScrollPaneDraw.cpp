// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollFrame.h"
#include "ScrollStore.h"

#include <algorithm>
#include <cstring>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace putgd::scroll {

namespace {
// Placed pairs before any column is taken as static.
constexpr int kStaticMinPairs = 3;
// A static pane stretches where its longest run of plain rows is a real gap:
// this many rows, or a twelfth of the frame (the empty rest of a pane between
// its list and what is pinned at its foot, not the space between two entries
// or two sections of the list).
constexpr int kStaticGap = 48;
// Without such a gap, what lies under the pane's lowest plain rows still goes
// to the image's end when it is this thin (a border, the window's edge). More
// than that stays at the top with the rest: the last entries of a list that
// runs to the pane's foot are not a foot.
constexpr int kStaticTail = 8;
// A pinned part has a ground of its own where, in this many pixel rows of one
// of its 8-row blocks, the same stretch a cell wide shows no pixel of the
// pane's plain row. (A rule under a heading is a row or two; a line of text
// has no such stretch.)
constexpr int kStaticGroundRows = 3;
}  // namespace

// The static columns, drawn over whatever the votes and the fills left in
// them, run by run of neighbouring columns (a pane). The pane's plain row is
// each pixel column's commonest colour over the rows the page moves through,
// in the topmost and the bottommost frame (a border down the pane's side is
// its own column's colour; a column with no colour in most of its rows, a
// picture's, takes the pane's). The seam is where the pane's longest run of
// plain rows ends: what is above it is drawn at the image's top as the topmost
// frame shows it, what is under it (a widget pinned at the pane's foot, the
// window's edge) at the image's end as the bottommost frame shows it, and the
// plain row between. A pane with no such gap (a list down its whole height) is
// at the top, as the first screen shows it, over its plain row; only what is
// thin at its foot goes to the end.
void ScrollTracker::drawStaticColumns(const std::vector<uint8_t>& anchored, const std::vector<uint64_t>& fromFrames,
                                      const std::vector<uint64_t>& gaps, std::vector<uint8_t>* drawnCols) {
  const int C = cells_, R = blockRowCount_, P = opts_.cellPx, BR = opts_.blockRows, H = height_, W = width_;
  if (staticOff_ || watchCols_.empty() || int(watchCols_.size()) == C || staticPairs_ < kStaticMinPairs) return;
  const FrameCopy& top = topCopy_;
  const FrameCopy& bot = bottomCopy_;
  if (!top.syncedAt || !bot.syncedAt || bot.pos <= top.pos) return;
  // The columns the page was proved to move in (never static, whatever their
  // cells did), and the rows of the screen it moves through: those in which
  // a pair proved it in two such columns or more. (learn's votes never reach
  // the rows a step away from the frame's far edge; compose's proofs mark
  // both ends of a move.)
  int g0 = R, g1 = -1;
  std::vector<uint8_t> pageCol(static_cast<size_t>(C), 0);
  for (int i = 0; i < R * C; ++i)
    if (pageMoved_[size_t(i)]) pageCol[size_t(i % C)] = 1;
  for (int r = 0; r < R; ++r) {
    int proved = 0;
    for (int c = 0; c < C; ++c) proved += pageCol[size_t(c)] && (proofAt_[size_t(r) * C + c] || pageMoved_[size_t(r) * C + c]);
    if (proved < 2) continue;
    g0 = std::min(g0, r);
    g1 = std::max(g1, r);
  }
  if (g1 < 0) return;
  const int y0 = g0 * BR;
  const int gap = std::max(kStaticGap, H / 12);
  const auto at = [&](const FrameCopy& copy, int x, int y) { return px(&copy.px[(size_t(y) * W + size_t(x)) * 4]); };
  // Not what the excluded rectangle covered in that frame (put.gd's own bar).
  const auto hid = [&](const FrameCopy& copy, int x, int y) {
    return copy.excl[size_t(std::min(y / BR, R - 1)) * C + size_t(x / P)] != 0;
  };
  // A page that repeats at every step it made (a table of equal rows scrolled
  // by whole rows) changes at no place of the screen either. It is told from a
  // pane by looking like itself a step away: a pixel column repeats when, at
  // every step, most of its pixels that differ from the one above or below
  // show the same a step further down, there too beside one that differs. A
  // pane's text does not look like the text a step under it; a plain column
  // says nothing and does not count.
  const auto marked = [&](int x, int y) {
    const uint32_t v = at(top, x, y);
    return (y > 0 && at(top, x, y - 1) != v) || (y + 1 < H && at(top, x, y + 1) != v);
  };
  const auto repeats = [&](int x) {
    bool any = false;
    for (int y = 0; y < H && !any; ++y) any = !hid(top, x, y) && marked(x, y);
    if (!any) return false;  // a plain column
    any = false;
    for (const int step : stepsSeen_) {
      if (step >= H) continue;
      long long same = 0, apart = 0;
      for (int y = 0; y + step < H; ++y) {
        if (hid(top, x, y) || hid(top, x, y + step) || !marked(x, y)) continue;
        ++(at(top, x, y) == at(top, x, y + step) && marked(x, y + step) ? same : apart);
      }
      if (same + apart == 0) continue;
      if (same <= apart) return false;
      any = true;
    }
    return any;
  };
  // A pane's column: static, not one the page was proved to move in, and with
  // no pixel column that repeats (a dashed rule one pixel wide down a table is
  // the page's too). The proofs go by brightness, and in a pane's list two
  // entries a step apart can look alike in one cell: a static column or two
  // the page was "proved" to move in, with a pane's column on either side, is
  // the pane's all the same (a pane cut there gets two seams), as long as no
  // cell of it ever changed where the pane's column beside it did not change
  // in the same row: what crosses the pane (a status line) changes them all,
  // something of the page's alone in that column (a mark in a gutter between
  // empty margins) changes only its own.
  enum : uint8_t { kNoPane, kPane, kProved };
  std::vector<uint8_t> kind(static_cast<size_t>(C), kNoPane);
  // A non-static watched column (nothing ever arrived by the page's step, and
  // the page was never proved to move in it) still belongs to a persistent
  // non-page side pane (such as an independent comments drawer that refreshes
  // its list when the main feed advances) when it carries pinned chrome and
  // either has its own non-page ground colour or textured content in both the
  // topmost and bottommost frames (excluding dismissed frame-0 notices over an
  // empty page margin) (#2510).
  const auto persistentPaneCol = [&](int c) {
    int pinnedBlocks = 0, movedBlocks = 0;
    for (int r = 0; r < R; ++r) {
      pinnedBlocks += closed_[size_t(r) * C + size_t(c)] != 0;
      movedBlocks += pageMoved_[size_t(r) * C + size_t(c)] != 0;
    }
    if (pinnedBlocks == 0 || movedBlocks > 3 || colArrived_[size_t(c)] > 4) return false;
    const int cx0 = c * P, cx1 = std::min(W, (c + 1) * P);
    const auto modalBg = [&](const FrameCopy& copy, int& bestCount) {
      std::unordered_map<uint32_t, int> counts;
      for (int y = y0; y < H; y += 2)
        for (int x = cx0; x < cx1; x += 2)
          if (!hid(copy, x, y)) ++counts[at(copy, x, y)];
      uint32_t bgCol = pageColour_;
      bestCount = 0;
      for (const auto& [colour, count] : counts)
        if (count > bestCount || (count == bestCount && colour < bgCol)) {
          bestCount = count;
          bgCol = colour;
        }
      return bgCol;
    };
    int topBest = 0, botBest = 0;
    const uint32_t topBg = modalBg(top, topBest);
    const uint32_t botBg = modalBg(bot, botBest);
    if (topBest == 0 || botBest == 0 || !sameColour(topBg, botBg)) return false;
    if (!sameColour(topBg, pageColour_)) return true;
    if (pageCol[size_t(c)] || colArrived_[size_t(c)] > 0) return false;
    int topTex = 0, botTex = 0;
    for (int y = y0; y < H && (topTex < 8 || botTex < 8); ++y) {
      bool tDiff = false, bDiff = false;
      for (int x = cx0; x < cx1; ++x) {
        if (!tDiff && !hid(top, x, y) && !sameColour(at(top, x, y), topBg)) tDiff = true;
        if (!bDiff && !hid(bot, x, y) && !sameColour(at(bot, x, y), botBg)) bDiff = true;
      }
      topTex += tDiff;
      botTex += bDiff;
    }
    return topTex >= 8 && botTex >= 8;
  };
  for (const int c : watchCols_) {
    bool repeating = false;
    for (int x = c * P; !repeating && x < std::min(W, (c + 1) * P); ++x) repeating = repeats(x);
    if (repeating) continue;
    if (isStatic_[size_t(c)]) {
      kind[size_t(c)] = pageCol[size_t(c)] ? kProved : kPane;
    } else if (persistentPaneCol(c)) {
      kind[size_t(c)] = kPane;
    }
  }
  for (int c = 1; c < C;) {
    if (kind[size_t(c)] != kProved) {
      ++c;
      continue;
    }
    int e = c;
    while (e < C && kind[size_t(e)] == kProved) ++e;
    bool heal = e - c <= 2 && e < C && kind[size_t(c - 1)] == kPane && kind[size_t(e)] == kPane;
    for (int y = 0; heal && y < H; ++y) {
      const uint8_t* ever = &everChanged_[size_t(y) * C];
      for (int k = c; heal && k < e; ++k) heal = !ever[k] || ever[c - 1] || ever[e];
    }
    if (heal) std::fill(kind.begin() + c, kind.begin() + e, uint8_t(kPane));
    c = e;
  }
  // Each pane's own measures first. A part pinned at the image's end can lie
  // across two panes with only a column or two between them, cut there by a
  // column the page moves in (a box that floats over a list, with what stands
  // beside its end): such panes take the part's foot together, so that the
  // part stays in one piece. Otherwise every pane has its own seam.
  struct Pane {
    int c0 = 0, c1 = 0, x0 = 0, x1 = 0;
    std::vector<uint32_t> bg;              // its plain row, per pixel column
    std::vector<uint8_t> plain, plainBot;  // per screen row
    int foot = -1;                         // the first row of a pinned part's filled surface in it, or -1
    int seam = 0;                          // by its plain rows at first, then with the foot
  };
  std::vector<Pane> panes;
  std::vector<uint32_t> column;
  std::vector<uint8_t> sure;
  for (int k = 0; k < C;) {
    if (kind[size_t(k)] != kPane) {
      ++k;
      continue;
    }
    int e = k;
    while (e < C && kind[size_t(e)] == kPane) ++e;
    const int c0 = k, c1 = e;
    k = e;
    Pane pane;
    // The pane's own edge, inside the cell beside the run (the last pixels of
    // a pane and the border down its side): the pixel columns there, from the
    // run outwards, in which no pixel changed in any placed frame and which do
    // not repeat. That cell was watched all along: it was in a run itself
    // until it left.
    int x0 = c0 * P, x1 = std::min(W, c1 * P);
    const auto edge = [&](int x) { return !pxChanged_[size_t(x)] && !repeats(x); };
    for (int x = c0 * P - 1; c0 > 0 && x >= (c0 - 1) * P && edge(x); --x) x0 = x;
    for (int x = c1 * P; c1 < C && x < std::min(W, (c1 + 1) * P) && edge(x); ++x) x1 = x + 1;
    const int n = x1 - x0;
    // The pane's plain row.
    std::vector<uint32_t>& bg = pane.bg;
    bg.assign(static_cast<size_t>(n), 0);
    sure.assign(static_cast<size_t>(n), 0);
    std::unordered_map<uint32_t, std::pair<long long, int>> paneCount;  // rows, and columns
    int unsure = 0;
    for (int x = x0; x < x1; ++x) {
      column.clear();
      for (int y = y0; y < H; ++y) {
        if (!hid(top, x, y)) column.push_back(at(top, x, y));
        if (!hid(bot, x, y)) column.push_back(at(bot, x, y));
      }
      if (column.empty()) continue;
      std::sort(column.begin(), column.end());
      size_t best = 0, run = 0;
      for (size_t i = 0; i < column.size();) {
        size_t j = i;
        while (j < column.size() && column[j] == column[i]) ++j;
        if (j - i > run) {
          run = j - i;
          best = i;
        }
        i = j;
      }
      bg[size_t(x - x0)] = column[best];
      sure[size_t(x - x0)] = 2 * run >= column.size();
      if (sure[size_t(x - x0)]) {
        paneCount[column[best]].first += static_cast<long long>(run);
        ++paneCount[column[best]].second;
      } else {
        ++unsure;
      }
    }
    // Its ground, for the columns with no colour of their own. A line down the
    // pane's edge does not speak for them: only a colour in more of the pane's
    // columns than may differ in a plain row below (#4679: a terminal that lets
    // the wallpaper through, beside one column of put.gd's own frame).
    const int allowed = std::min(std::max(2, n / 50), n / 8);
    uint32_t ground = pageColour_;
    long long paneBest = 0;
    for (const auto& [colour, seen] : paneCount)
      if ((!unsure || seen.second > allowed) && (seen.first > paneBest || (seen.first == paneBest && colour < ground))) {
        paneBest = seen.first;
        ground = colour;
      }
    // A pane with no colour of its own in any column (a picture down its
    // whole height) is left as it was drawn.
    if (paneBest == 0) continue;
    for (int i = 0; i < n; ++i)
      if (!sure[size_t(i)]) bg[size_t(i)] = ground;
    // Its plain rows: the plain row itself in both frames, but for two pixels
    // in a hundred (the desktop beside the window, a pixel or two wide; none
    // in a pane only a few pixels wide). A row the excluded rectangle hid in
    // both frames over half the pane or more shows too little to be plain.
    // (plainBot: the same of the bottommost frame alone, 1 plain, 0 not plain,
    // 2 too little of the row shown in that frame to tell.)
    std::vector<uint8_t>& plain = pane.plain;
    std::vector<uint8_t>& plainBot = pane.plainBot;
    plain.assign(static_cast<size_t>(H), 0);
    plainBot.assign(static_cast<size_t>(H), 0);
    for (int y = y0; y < H; ++y) {
      int off = 0, seen = 0, offBot = 0, seenBot = 0;
      for (int x = x0; x < x1 && (off <= allowed || offBot <= allowed); ++x) {
        const bool t = !hid(top, x, y), b = !hid(bot, x, y);
        const bool lower = b && !sameColour(at(bot, x, y), bg[size_t(x - x0)]);
        seen += t || b;
        seenBot += b;
        off += (t && !sameColour(at(top, x, y), bg[size_t(x - x0)])) || lower;
        offBot += lower;
      }
      plain[size_t(y)] = off <= allowed && 2 * seen >= n;
      plainBot[size_t(y)] = offBot > allowed ? 0 : 2 * seenBot >= n ? 1 : 2;
    }
    // But what the rules for pinned parts already draw at the image's end in
    // these columns (a box floating over the pane's foot, a widget there, the
    // window's edge) goes there here too, whole: the seam is the top of the
    // highest such part, moved up over what is not plain right above it (the
    // widget's own plain top, a box's shadow) where plain rows are near. Plain
    // in the bottommost frame, which the part is drawn from: what the topmost
    // frame shows above it (the last entries of a list, something that lay
    // over them when the capture began) is not the part's. A
    // part counts from the row where it lies in two of the pane's columns and
    // an eighth of them or more (in a pane one column wide, in that one): the
    // block-wide rim of a part beside the pane is not in it.
    // And only a part with a ground of its own is a foot: one of its 8-row
    // blocks holds a filled surface in the bottommost frame. That is a
    // stretch of the part's cells a cell wide (8 neighbouring pixel columns)
    // that shows something other than the pane's plain row in every pixel, in
    // at least three pixel rows of the block (a box, a picture, a widget on
    // another colour, also one a few rows high across two blocks, and the end
    // of a box with its shadow and other things beside it). An entry of the
    // pane's own list is text on the pane's ground: the plain row shows
    // between and inside its letters, a letter's stem is narrower than a
    // cell, and it stays with the list above it, whichever of the entries
    // the rules for pinned parts happened to take as pinned at the end. The
    // seam goes to the first row of such a surface.
    {
      const int need = std::min(c1 - c0, std::max(2, (c1 - c0) / 8));
      std::vector<uint8_t> part(static_cast<size_t>(n));
      std::vector<int> filled(static_cast<size_t>(n)), firstRow(static_cast<size_t>(n));
      // The first row of a filled surface in the part's block row r, or -1.
      const auto groundTop = [&](int r) {
        const int ya = r * BR, yb = std::min(H, (r + 1) * BR);
        std::fill(part.begin(), part.end(), 0);
        for (int c = c0; c < c1; ++c)
          if (anchored[size_t(r) * C + c] == 2) std::fill(part.begin() + (c * P - x0), part.begin() + (std::min(W, (c + 1) * P) - x0), 1);
        // Per pixel column: the rows in which it ends 8 such pixels in a row, and the first of them.
        std::fill(filled.begin(), filled.end(), 0);
        for (int y = ya; y < yb; ++y) {
          int run = 0;
          for (int i = 0; i < n; ++i) {
            const int x = x0 + i;
            run = part[size_t(i)] && !hid(bot, x, y) && !sameColour(at(bot, x, y), bg[size_t(i)]) ? run + 1 : 0;
            if (run < P) continue;
            if (filled[size_t(i)]++ == 0) firstRow[size_t(i)] = y;
          }
        }
        int first = -1;
        for (int i = 0; i < n; ++i)
          if (filled[size_t(i)] >= kStaticGroundRows && (first < 0 || firstRow[size_t(i)] < first)) first = firstRow[size_t(i)];
        return first;
      };
      for (int r = 0; r < R && pane.foot < 0; ++r) {
        int feet = 0;
        for (int c = c0; c < c1; ++c) feet += anchored[size_t(r) * C + c] == 2;
        if (feet >= need) pane.foot = groundTop(r);
      }
      // A floating pane whose bottom ends with a solid page-background outer
      // margin touching the frame's bottom edge (e.g. a rounded sidebar card
      // over the page ground) has its foot at the top of that margin (#2510).
      if (pane.foot < 0) {
        int marginTop = H;
        for (int y = H - 1; y > y0 && H - y <= H / 8; --y) {
          int seenT = 0, offT = 0, seenB = 0, offB = 0;
          for (int i = 0; i < n; ++i) {
            if (sameColour(bg[size_t(i)], pageColour_)) continue;
            const int x = x0 + i;
            if (!hid(top, x, y)) {
              ++seenT;
              offT += sameColour(at(top, x, y), pageColour_);
            }
            if (!hid(bot, x, y)) {
              ++seenB;
              offB += sameColour(at(bot, x, y), pageColour_);
            }
          }
          if (seenT >= P && seenB >= P && 4 * offT >= 3 * seenT && 4 * offB >= 3 * seenB) marginTop = y;
          else break;
        }
        if (H - marginTop >= kStaticGroundRows && marginTop > y0) {
          pane.foot = marginTop;
          // If a pinned bottom widget (e.g. a composer input on the pane's own
          // ground, above a thin padding strip) sits directly above the outer
          // margin, start the foot at its top so the composer renders once at
          // the bottom of the taller pane (#2510).
          const int maxPad = std::max(2 * BR, H / 32);
          int pad = 0, y = marginTop - 1;
          while (y > y0 && pad < maxPad && pane.plainBot[size_t(y)] == 1) {
            --y;
            ++pad;
          }
          if (y > y0 && pane.plainBot[size_t(y)] == 0) {
            const int r = y / BR;
            int feet = 0;
            for (int c = c0; c < c1; ++c) feet += anchored[size_t(r) * C + c] == 2;
            if (feet >= need) {
              const int maxWidget = std::max(6 * BR, H / 8);
              int wTop = y;
              while (wTop > y0 && marginTop - wTop < maxWidget && pane.plainBot[size_t(wTop - 1)] == 0) --wTop;
              if (wTop > y0 && pane.plainBot[size_t(wTop - 1)] == 1) pane.foot = wTop;
            }
          }
        }
      }
    }
    pane.c0 = c0;
    pane.c1 = c1;
    pane.x0 = x0;
    pane.x1 = x1;
    panes.push_back(std::move(pane));
  }
  // Each pane's seam by its own plain rows.
  for (Pane& pane : panes) {
    const std::vector<uint8_t>& plain = pane.plain;
    // The seam: the end of the pane's longest run of plain rows when that is
    // a real gap (the lowest of equals). Else the end of its lowest plain rows
    // when what lies under them is thin. Else the frame's end: the whole pane
    // at the top, once.
    int seam = H;
    int best = 0, bestEnd = H, lowestEnd = -1;
    for (int y = y0; y < H;) {
      if (!plain[size_t(y)]) {
        ++y;
        continue;
      }
      int e2 = y;
      while (e2 < H && plain[size_t(e2)]) ++e2;
      if (e2 - y >= best) {
        best = e2 - y;
        bestEnd = e2;
      }
      lowestEnd = e2;
      y = e2;
    }
    if (best >= gap) seam = bestEnd;
    else if (lowestEnd >= 0 && H - lowestEnd <= kStaticTail) seam = lowestEnd;
    pane.seam = seam;
  }
  // Then the foot, for a pane alone or for the panes one pinned part lies
  // across: no more than two columns between them, and in some block row the
  // rules for pinned parts draw at the image's end in the last column of the
  // one, the first of the next and every column between. The highest of
  // their feet below the top of the page's rows is the foot of all of them,
  // and the climb goes by the rows that are not plain in any of them.
  const auto crossed = [&](const Pane& left, const Pane& right) {
    if (right.c0 - left.c1 > 2) return false;
    for (int r = 0; r < R; ++r) {
      bool all = true;
      for (int c = left.c1 - 1; all && c <= right.c0; ++c) all = anchored[size_t(r) * C + c] == 2;
      if (all) return true;
    }
    return false;
  };
  std::vector<uint8_t> plainBot(static_cast<size_t>(H));
  for (size_t first = 0; first < panes.size();) {
    size_t past = first + 1;
    while (past < panes.size() && crossed(panes[past - 1], panes[past])) ++past;
    int foot = -1;
    for (size_t i = first; i < past; ++i)
      if (panes[i].foot > y0 && (foot < 0 || panes[i].foot < foot)) foot = panes[i].foot;
    if (foot > y0) {
      for (int y = y0; y < H; ++y) {
        uint8_t lower = 1;
        for (size_t i = first; i < past; ++i) {
          const uint8_t v = panes[i].plainBot[size_t(y)];
          if (v == 0) lower = 0;
          else if (v == 2 && lower != 0) lower = 2;
        }
        plainBot[size_t(y)] = lower;
      }
      int seam = foot;
      // Up over rows that are not plain; a row the frame shows too little of stops it.
      int up = seam;
      const int reach = std::max(2 * BR, H / 16);
      while (up > y0 && seam - up < reach && plainBot[size_t(up - 1)] == 0) --up;
      if (up > y0 && plainBot[size_t(up - 1)] == 1) seam = up;
      for (size_t i = first; i < past; ++i) panes[i].seam = seam;
    }
    first = past;
  }
  // The cells a pane shares with the page (its edge falls inside them): the
  // pixel columns [from, to) of the cell are the page's, `beside` the page's
  // pixel column next to them.
  struct Shared {
    int cell, from, to, beside;
    bool allowSmear = true;
    std::set<uint32_t> marginColours{};
  };
  std::vector<Shared> shared;
  const auto isPane = [&](int c) { return kind[size_t(c)] == kPane; };
  std::vector<uint8_t> bgRow, buf;
  for (const Pane& pane : panes) {
    const int c0 = pane.c0, c1 = pane.c1, x0 = pane.x0, x1 = pane.x1, n = x1 - x0, seam = pane.seam;
    const std::vector<uint32_t>& bg = pane.bg;
    // A cell that changed in the last moving pair where the step had just
    // uncovered it may be the page's, seen once (a label in an empty margin
    // that only the last frame showed): the frames' own painting has it at its
    // page row. Where this pass would draw something else there, the pane is
    // left as the other rules drew it. (A mark that went from the pane in
    // that frame leaves what the pass draws anyway.)
    {
      // What the pass draws at page row p, pixel column x.
      const auto drawn = [&](long long p, int x) {
        const long long yt = p - top.pos, yb = p - bot.pos;
        const FrameCopy* from = yt < seam ? &top : yb >= seam ? &bot : nullptr;
        const long long y = from == &top ? yt : yb;
        if (!from || y < 0 || y >= H || hid(*from, x, int(y))) return bg[size_t(x - x0)];
        return at(*from, x, int(y));
      };
      bool lost = false;
      for (const auto& [y, c] : freshCells_) {
        if (c < c0 || c >= c1) continue;
        for (int x = c * P; !lost && x < std::min(W, (c + 1) * P); ++x)
          lost = px(&staticPx_[(size_t(y) * W + size_t(x)) * 4]) != drawn(lastPos_ + y, x);
        if (lost) break;
      }
      if (lost) continue;
    }
    if (drawnCols && drawnCols->size() == size_t(C)) {
      const int colLo = x1 > x0 ? std::min(c0, x0 / P) : c0;
      const int colHi = x1 > x0 ? std::max(c1, std::min(C, (x1 + P - 1) / P)) : c1;
      for (int c = colLo; c < colHi; ++c) (*drawnCols)[size_t(c)] = 1;
    }
    // The cell at each side that the pane's edge falls in. (A pane that ends
    // on a cell's edge leaves the cell beside it whole to the page.) Not in
    // the side margins: what is static there is a scroll bar's track, and the
    // cell beside it holds the thumb in whichever frame is copied.
    // And only where the pane's last pixel column there is a pane's to the
    // eye: not the page's colour in most of its rows (a border, the pane's
    // own ground). An empty margin runs on into the cell where the page's
    // text begins as far as nothing ever changed; that is the page's margin,
    // and the cell is the page's.
    const auto compared = [&](int c) { return c >= cellLo_ && c < cellHi_; };
    const auto ownEdge = [&](int x) {
      int rows = 0, page = 0;
      for (int y = 0; y < H; ++y)
        for (const FrameCopy* copy : {&top, &bot}) {
          if (hid(*copy, x, y)) continue;
          ++rows;
          page += sameColour(at(*copy, x, y), pageColour_);
        }
      return rows > 0 && 2 * page < rows;
    };
    if (x1 % P != 0 && x1 < W) {
      const int cell = x1 / P, end = std::min(W, (cell + 1) * P);
      if (end < W && compared(cell) && !isPane(cell) && !isPane(cell + 1) && ownEdge(x1 - 1)) shared.push_back({cell, x1, end, end});
    }
    if (x0 % P != 0) {
      const int cell = x0 / P;
      if (cell > 0 && compared(cell) && !isPane(cell) && !isPane(cell - 1) && ownEdge(x0))
        shared.push_back({cell, cell * P, x0, cell * P - 1});
    }
    bgRow.resize(size_t(n) * 4);
    buf.resize(size_t(n) * 4);
    for (int i = 0; i < n; ++i) std::memcpy(&bgRow[size_t(i) * 4], &bg[size_t(i)], 4);
    for (long long p = top_; p < bottom_; ++p) {
      const long long yt = p - top.pos, yb = p - bot.pos;
      const FrameCopy* from = yt < seam ? &top : yb >= seam ? &bot : nullptr;
      const long long y = from == &top ? yt : yb;
      if (!from || y < 0 || y >= H) {
        canvas_.writeSpan(p, x0, x1, bgRow.data());
        // A pane may end partway through a cell shared with the page.
        // Its plain fill must not erase the fixed border under the numbers.
        if (x1 % P && yb >= 0 && yb < H && yb > lastChange_ && fixedEdgeRow(int(yb)) && !hid(bot, x1 - 1, int(yb))) {
          const int start = std::max(x0, x1 - x1 % P);
          canvas_.writeSpan(p, start, x1, &bot.px[(size_t(yb) * W + start) * 4]);
        }
        continue;
      }
      std::memcpy(buf.data(), &from->px[(size_t(y) * W + size_t(x0)) * 4], size_t(n) * 4);
      // Not what the excluded rectangle covered in that frame.
      for (int c = x0 / P; c <= (x1 - 1) / P; ++c)
        if (from->excl[size_t(std::min(int(y) / BR, R - 1)) * C + size_t(c)]) {
          const int a = std::max(x0, c * P) - x0, b = std::min(x1, (c + 1) * P) - x0;
          std::memcpy(&buf[size_t(a) * 4], &bgRow[size_t(a) * 4], size_t(b - a) * 4);
        }
      canvas_.writeSpan(p, x0, x1, buf.data());
    }
  }
  // A cell that a pane shares with the page is held back with the pane in
  // every frame (the block beside what stays on the screen is not offered),
  // so no frame ever wrote the page's few pixels in it, and the plain fill
  // drew them in the colour of whatever lay above. They continue the page's
  // row beside them: its background, a band or a rule across it. Not where a
  // frame did write the cell.
  // Where the topmost or the bottommost frame shows the row itself (what is
  // above the page and the page on the first screen, the page and what is
  // under it on the last), the cell is drawn as that screen shows it.
  if (shared.empty() || fromFrames.empty()) return;
  const int words = store_->words;
  // Only a cell no frame wrote in nine rows of ten gets fallback smearing
  // from its neighbour; keep a shared cell that has verified sub-cell pixels
  // so real scrolling content inside [s.from, s.to) is still restored.
  std::erase_if(shared, [&](Shared& s) {
    long long wrote = 0;
    for (long long p = top_; p < bottom_; ++p)
      wrote += (fromFrames[size_t(p - top_) * size_t(words) + size_t(s.cell >> 6)] >> (s.cell & 63)) & 1ull;
    s.allowSmear = 10 * wrote <= bottom_ - top_;
    return !s.allowSmear && edgeStripFor(s.cell, false) == nullptr;
  });
  if (shared.empty()) return;
  // The rows of the screen the page moves through, first to last (pageRows_).
  int pageRow0 = 0, pageRow1 = R - 1;
  while (pageRow0 < R && !pageRows_[size_t(pageRow0)]) ++pageRow0;
  while (pageRow1 >= 0 && !pageRows_[size_t(pageRow1)]) --pageRow1;
  if (pageRow0 > pageRow1) return;
  const auto markedCell = [&](const std::vector<uint64_t>& bits, long long p, int c) {
    return (bits[size_t(p - top_) * size_t(words) + size_t(c >> 6)] >> (c & 63)) & 1ull;
  };
  std::vector<uint8_t> row(size_t(W) * 4), run;
  // The first whole cell beside the pane can be held back too. Look
  // for a flat margin through the next pixel, with more than one colour
  // down it. Only the shared cell is always kept beside a watched run.
  // Beyond it use the page's settled pixels if the copy is out of date.
  for (Shared& s : shared) {
    const int next = s.beside + (s.beside > s.from ? P : -P);
    if (next < 0 || next >= W || isPane(next / P)) continue;
    bool flat = true;
    for (const FrameCopy* copy : {&top, &bot}) {
      for (int y = (pageRow0 + 1) * BR; flat && y < pageRow1 * BR; ++y) {
        if (hid(*copy, s.from, y) || hid(*copy, s.beside, y) || hid(*copy, next, y)) continue;
        const long long p = copy->pos + y;
        if (p < top_ || p >= bottom_) continue;
        const int c = s.beside / P;
        const auto current = [&](int cell) { return copy->tag[size_t(y / BR) * C + cell] == copy->serial; };
        const bool savedCell = current(c), savedNext = current(next / P);
        const bool pageCell = !savedCell && markedCell(fromFrames, p, c);
        if (!savedNext && !markedCell(fromFrames, p, next / P)) continue;
        if ((!savedNext || pageCell) && !canvas_.readRow(p, row.data())) continue;
        const uint32_t colour = savedNext ? at(*copy, next, y) : px(&row[size_t(next) * 4]);
        for (int x = s.from; x < s.to; ++x)
          if (at(*copy, x, y) != colour) flat = false;
        if (savedCell || pageCell)
          for (int x = c * P; x < (c + 1) * P; ++x)
            if ((savedCell ? at(*copy, x, y) : px(&row[size_t(x) * 4])) != colour) flat = false;
        s.marginColours.insert(colour);
      }
    }
    if (!flat || s.marginColours.size() < 2) s.marginColours.clear();
  }
  for (long long p = top_; p < bottom_; ++p) {
    if (!store_->has(p)) continue;
    const long long yt = p - top.pos, yb = p - bot.pos;
    // Not in the page's first and last block rows of the screen: a bar's
    // first or last rows may share them with the page.
    const FrameCopy* screen = yt >= 0 && yt < pageRow1 * BR ? &top : yb >= (pageRow0 + 1) * BR && yb < H ? &bot : nullptr;
    bool read = false;
    for (const Shared& s : shared) {
      if (markedCell(fromFrames, p, s.cell)) continue;
      const int c = s.beside / P;
      const bool gap = !s.marginColours.empty() && markedCell(gaps, p, c) && !store_->hidden(p, c);
      const int y = screen == &top ? int(yt) : int(yb);
      const bool screenOk = screen && !hid(*screen, s.from, y);
      if (screenOk) {
        canvas_.writeSpan(p, s.from, s.to, &screen->px[(size_t(y) * W + size_t(s.from)) * 4]);
        if (!gap || hid(*screen, s.beside, y)) continue;
      }
      const uint8_t* saved = !screenOk ? edgePixelAt(s.cell, p) : nullptr;
      if (saved) {
        canvas_.writeSpan(p, s.from, s.to, saved + size_t(s.from - s.cell * P) * 4);
        if (!gap) continue;
      }
      if (!s.allowSmear && !gap) continue;
      if (!read && !canvas_.readRow(p, row.data())) break;
      read = true;
      int from = s.from, to = s.to, beside = s.beside;
      const bool haveShared = screenOk || saved != nullptr;
      // Continue only a known background, never the next cell's ink.
      // Where the shared cell came from a screen or saved strip, keep it as drawn.
      if (gap) {
        const int next = beside + (beside > from ? P : -P);
        const uint32_t colour = px(&row[size_t(next) * 4]);
        if (markedCell(fromFrames, p, next / P) && s.marginColours.contains(colour) &&
            (!screenOk || at(*screen, s.from, y) == colour) &&
            (!saved || px(saved + size_t(s.from - s.cell * P) * 4) == colour)) {
          from = haveShared ? c * P : std::min(from, c * P);
          to = haveShared ? (c + 1) * P : std::max(to, (c + 1) * P);
          beside = next;
        } else if (haveShared || !s.allowSmear) {
          continue;
        }
      } else if (haveShared || !s.allowSmear) {
        continue;
      }
      run.resize(size_t(to - from) * 4);
      for (int x = from; x < to; ++x) std::memcpy(&run[size_t(x - from) * 4], &row[size_t(beside) * 4], 4);
      canvas_.writeSpan(p, from, to, run.data());
    }
  }
}

// Viewport-fixed columns that keep changing in place (such as a live chat
// panel) are told from the scrolling page by their step motion alone (#3759):
// across moving steps they stand still or change independently rather than
// moving with the page on consecutive steps. Restore each such narrow panel
// whole from the opening frame once, with its modal background below.
void ScrollTracker::finishChangingPanes(const FrameView* screen, std::vector<uint8_t>& staticCols,
                                        const std::vector<int>& coveredRow) {
  const int W = width_, H = height_, P = opts_.cellPx, BR = opts_.blockRows, C = cells_, R = blockRowCount_;
  const auto& first = topCopy_;
  if (staticOff_ || viewMoved_ || staticPairs_ < kStaticMinPairs || learnedSteps_ < 4 ||
      !first.syncedAt || first.pos != top_ || bottom_ - top_ <= H || first.px.empty())
    return;
  const auto hasExcl = [&](int c) {
    for (int r = 0; r < R; ++r)
      if (first.excl[size_t(r) * C + size_t(c)] || excl_[size_t(r) * C + size_t(c)]) return true;
    return false;
  };
  const auto topUnexcludedValid = [&](int c) {
    if (size_t(c) < coveredRow.size() && coveredRow[size_t(c)] >= 0) return false;
    int kept = 0;
    for (int r = 0; r < R; ++r) {
      const size_t i = size_t(r) * C + size_t(c);
      if (first.excl[i] || excl_[i]) continue;
      if (first.tag[i] != first.serial) return false;
      ++kept;
    }
    return kept > 0;
  };
  const auto nonScrolling = [](const ColMotion& m) {
    return !m.movedTwice && !m.movedThisStep && m.stay + m.change >= 4 * m.move;
  };
  const auto modalOf = [&](const uint8_t* data, std::ptrdiff_t stride, int x0, int x1, int y0, int y1, int& best,
                           int& total, bool skipExcl = false) {
    std::unordered_map<uint32_t, int> counts;
    total = 0;
    for (int y = y0; y < y1; y += 2) {
      const uint8_t* row = data + std::ptrdiff_t(y) * stride;
      const int br = std::min(y / BR, R - 1);
      for (int x = x0; x < x1; x += 2) {
        if (skipExcl) {
          const size_t i = size_t(br) * C + size_t(x / P);
          if (first.excl[i] || excl_[i]) continue;
        }
        ++counts[px(row + size_t(x) * 4)];
        ++total;
      }
    }
    uint32_t bg = pageColour_;
    best = 0;
    for (const auto& [col, n] : counts)
      if (n > best || (n == best && col < bg)) {
        best = n;
        bg = col;
      }
    return bg;
  };
  // 1. Core columns whose motion across steps is clearly viewport-fixed and changing.
  std::vector<uint8_t> core(size_t(C), 0);
  for (int c = 0; c < C; ++c) {
    const ColMotion& m = colMotion_[size_t(c)];
    if (m.fixedChange < 1 || (m.stay < 2 && m.fixedChange < 2) || !nonScrolling(m)) continue;
    if (topUnexcludedValid(c)) core[size_t(c)] = 1;
  }
  // Bridge 1-2 cell interior gaps (margins/gutters between badges and names) that never scrolled.
  std::vector<uint8_t> span = core;
  for (int c = 0, last = -1; c < C; ++c) {
    if (!core[size_t(c)]) continue;
    if (last >= 0 && c - last > 1 && c - last - 1 <= 2) {
      bool ok = true;
      for (int k = last + 1; k < c && ok; ++k) ok = nonScrolling(colMotion_[size_t(k)]) && topUnexcludedValid(k);
      for (int k = last + 1; ok && k < c; ++k) span[size_t(k)] = 1;
    }
    last = c;
  }
  const auto hasPinned = [&](int c) {
    for (int r = 0; r < R; ++r)
      if (pinned_[size_t(r) * C + size_t(c)] || closed_[size_t(r) * C + size_t(c)]) return true;
    return false;
  };
  const int topEdge = std::min(std::max(1, H / 12), 40);
  const int botEdge = std::min(std::max(1, H / 10), 64);
  // 2. Restore each qualifying narrow fixed-changing pane once from topCopy_.
  for (int k = 0; k < C;) {
    if (!span[size_t(k)]) {
      ++k;
      continue;
    }
    int e = k, coreCount = 0;
    while (e < C && span[size_t(e)]) {
      coreCount += core[size_t(e)];
      ++e;
    }
    int c0 = k, c1 = e;
    k = e;
    if (coreCount < 3) continue;
    int best = 0, total = 0;
    const uint32_t ground =
        modalOf(first.px.data(), std::ptrdiff_t(W) * 4, c0 * P, std::min(W, c1 * P), 0, H, best, total, true);
    if (total == 0 || best * 4 < total) continue;
    const bool pageGround = sameColour(ground, pageColour_);
    const auto samePaneEdge = [&](int c, int dist, int dir) {
      if (c < 0 || c >= C || !topUnexcludedValid(c)) return false;
      const ColMotion& m = colMotion_[size_t(c)];
      const bool nonScroll = nonScrolling(m);
      // A narrow repeating column inside a non-page-ground pane (such as cycling
      // chat badges) can hit coincident matches while keeping both fixed edges
      // and the pane's own background at both ends.
      const bool badgeLike =
          !pageGround && ((!m.movedTwice && m.stay + m.change >= 2 * m.move) ||
                          (dist <= 3 && m.edgeStayMidMove && m.stay + m.change >= m.move));
      if (!nonScroll && !badgeLike) return false;
      const bool pinnedNear = dist <= 3 && hasPinned(c);
      if (!staticCols[size_t(c)] && m.stay < 2 && m.change == 0 && !pinnedNear) return false;
      int cb = 0, ct = 0;
      const uint32_t bg =
          modalOf(first.px.data(), std::ptrdiff_t(W) * 4, c * P, std::min(W, (c + 1) * P), 0, H, cb, ct, true);
      if (ct == 0 || !sameColour(bg, ground)) return false;
      if (pageGround) {
        if (!staticCols[size_t(c)] && !pinnedNear) return false;
        if (cb == ct) {
          // Bridge a narrow (<= 4 cell) blank interior gutter inside a same-ground
          // chat only when a non-blank static column of the same pane follows it.
          if (!staticCols[size_t(c)] || !nonScroll) return false;
          bool bridged = false;
          for (int g = 1; g <= 4; ++g) {
            const int nc = c + g * dir;
            if (nc < 0 || nc >= C || !topUnexcludedValid(nc) || !staticCols[size_t(nc)] ||
                !nonScrolling(colMotion_[size_t(nc)]))
              break;
            int nb = 0, nt = 0;
            const uint32_t nbg =
                modalOf(first.px.data(), std::ptrdiff_t(W) * 4, nc * P, std::min(W, (nc + 1) * P), 0, H, nb, nt, true);
            if (nt == 0 || !sameColour(nbg, ground)) break;
            if (nb < nt) {
              bridged = true;
              break;
            }
          }
          if (!bridged) return false;
        }
      }
      if (!nonScroll && screen && screen->data && screen->width == W && screen->height == H) {
        int sb = 0, st = 0;
        const uint32_t sbg = modalOf(screen->data, screen->stride, c * P, std::min(W, (c + 1) * P), 0, H, sb, st, true);
        if (st == 0 || !sameColour(sbg, ground)) return false;
      }
      return true;
    };
    for (int dist = 1; samePaneEdge(c0 - 1, dist, -1); ++dist) --c0;
    for (int dist = 1; samePaneEdge(c1, dist, 1); ++dist) ++c1;
    if (c1 - c0 < 4 || (c1 - c0) * 2 > C) continue;
    int x0 = c0 * P, x1 = std::min(W, c1 * P);
    const auto subEdge = [&](int x) {
      if (pxChanged_[size_t(x)] || columnRepeats(x) || pageGround) return false;
      int rows = 0, page = 0;
      for (int y = 0; y < H; ++y) {
        ++rows;
        page += sameColour(px(&first.px[(size_t(y) * W + size_t(x)) * 4]), pageColour_);
      }
      return rows > 0 && 2 * page < rows;
    };
    for (int x = x0 - 1; c0 > 0 && x >= (c0 - 1) * P && subEdge(x); --x) x0 = x;
    for (int x = x1; c1 < C && x < std::min(W, (c1 + 1) * P) && subEdge(x); ++x) x1 = x + 1;
    // Check whether put.gd's own bar overlaps this pane (or an adjacent column
    // of the same pane). When it does, leave the whole pane alone and warn.
    bool anyExcl = false;
    bool paneTopChrome = false, paneBotChrome = false;
    for (int c = c0; c < c1; ++c) {
      anyExcl |= hasExcl(c);
      paneTopChrome |= colMotion_[size_t(c)].topFixedChrome;
      paneBotChrome |= colMotion_[size_t(c)].botFixedChrome;
    }
    const auto excludedSamePane = [&](int c) {
      if (c < 0 || c >= C || !hasExcl(c)) return false;
      int eb = 0, et = 0;
      const uint32_t bg =
          modalOf(first.px.data(), std::ptrdiff_t(W) * 4, c * P, std::min(W, (c + 1) * P), 0, H, eb, et, true);
      return et == 0 || sameColour(bg, ground);
    };
    anyExcl |= excludedSamePane(c0 - 1) || excludedSamePane(c1);
    if (!paneTopChrome || (!anyExcl && !paneBotChrome)) continue;
    // Require content in both halves of the opening frame so a sticky header
    // button or floating corner button over an empty margin is never restored.
    {
      int tb = 0, tt = 0, bb = 0, bt = 0;
      const uint32_t ft = modalOf(first.px.data(), std::ptrdiff_t(W) * 4, x0, x1, 0, H / 2, tb, tt, true);
      const uint32_t fb = modalOf(first.px.data(), std::ptrdiff_t(W) * 4, x0, x1, H / 2, H, bb, bt, true);
      if ((sameColour(ft, ground) && tt - tb < 16) || (sameColour(fb, ground) && bt - bb < 16)) continue;
    }
    // Require real fixed chrome matching between opening and closing screens
    // across the pane's top and bottom bands (not necessarily in the same column).
    const auto edgeChromeMatches = [&](int y0, int y1) {
      int matched = 0;
      const bool haveScreen = screen && screen->data && screen->width == W && screen->height == H;
      for (int y = y0; y < y1; y += 2) {
        const int br = std::min(y / BR, R - 1);
        const uint8_t* fRow = &first.px[size_t(y) * W * 4];
        const uint8_t* sRow = haveScreen ? screen->row(y) : nullptr;
        for (int x = x0; x < x1; ++x) {
          const size_t i = size_t(br) * C + size_t(x / P);
          if (first.excl[i] || excl_[i]) continue;
          const uint32_t fv = px(fRow + size_t(x) * 4);
          if (sameColour(fv, ground)) continue;
          if (!sRow || sameColour(fv, px(sRow + size_t(x) * 4))) ++matched;
        }
      }
      return matched >= 16;
    };
    const int botCheck0 = anyExcl ? std::max(H / 2, H - 3 * botEdge) : H - botEdge;
    if (!edgeChromeMatches(0, topEdge) || !edgeChromeMatches(botCheck0, H)) continue;
    if (screen && screen->data && screen->width == W && screen->height == H) {
      int tb = 0, tt = 0, bb = 0, bt = 0;
      const uint32_t endTop = modalOf(screen->data, screen->stride, x0, x1, 0, H / 2, tb, tt, true);
      const uint32_t endBot = modalOf(screen->data, screen->stride, x0, x1, H / 2, H, bb, bt, true);
      if (tt == 0 || bt == 0 || !sameColour(ground, endTop) || !sameColour(ground, endBot)) continue;
    }
    if (anyExcl) {
      if (!totals_.mismatched) ++totals_.mismatched;
      k = std::max(k, c1);
      continue;
    }
    const int n = x1 - x0;
    std::vector<uint32_t> bgRow(size_t(n), ground | 0xff000000u);
    for (int x = x0; x < x1; ++x) {
      if (pxChanged_[size_t(x)]) continue;
      int bestN = 0, colT = 0;
      const uint32_t colBest = modalOf(first.px.data(), std::ptrdiff_t(W) * 4, x, x + 1, 0, H, bestN, colT);
      if (colT > 0 && bestN * 5 >= colT * 4) bgRow[size_t(x - x0)] = colBest | 0xff000000u;
    }
    for (int y = 0; y < H; ++y) canvas_.writeSpan(top_ + y, x0, x1, &first.px[(size_t(y) * W + size_t(x0)) * 4]);
    const auto* fillBytes = reinterpret_cast<const uint8_t*>(bgRow.data());
    for (long long p = top_ + H; p < bottom_; ++p) canvas_.writeSpan(p, x0, x1, fillBytes);
    std::fill(staticCols.begin() + c0, staticCols.begin() + c1, 1);
    k = std::max(k, c1);
  }
  // 3. Warn if a narrow unrestored column stood still on most steps but had a
  // middle move while both top and bottom edges stayed fixed (e.g. a chat jump
  // matching the wheel step, including on the final step or twice in a row).
  if (!totals_.mismatched && bottom_ - top_ >= H + H / 2) {
    int run = 0;
    for (int c = 0; c < C; ++c) {
      const ColMotion& m = colMotion_[size_t(c)];
      if (!staticCols[size_t(c)] && m.edgeStayMidMove && m.midStay >= 4 && m.move <= 2 && m.stay >= 2 * m.move) {
        if (++run >= 4) {
          ++totals_.mismatched;
          break;
        }
      } else {
        run = 0;
      }
    }
  }
}

}  // namespace putgd::scroll

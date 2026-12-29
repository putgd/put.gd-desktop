// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollScores.h"

#include <algorithm>
#include <cmath>

namespace putgd::scroll {

// Per row of tiles: 0 where no cell was compared, 1 where every compared cell
// agreed, 2 where one disagreed.
std::vector<uint8_t> ScrollTracker::rowVerdicts(const Tally& cells) {
  const size_t B = size_t(std::max(1, cells.bands));
  std::vector<uint8_t> rows(cells.inf.size() / B, 0);
  for (size_t i = 0; i < cells.inf.size(); ++i)
    if (cells.inf[i]) rows[i / B] = std::max<uint8_t>(rows[i / B], cells.agree[i] < cells.inf[i] ? 2 : 1);
  return rows;
}

// Whether a verdict disagreed in most rows of tiles where it compared
// something: another part
// of a page that repeats differs in every row's number, nearly everywhere,
// while one place that changed (a caret, a spinner) is in a row or two.
bool ScrollTracker::disagreesInMostRows(const std::vector<uint8_t>& rows) {
  int compared = 0, disagreed = 0;
  for (size_t tr = 0; tr < rows.size(); ++tr) {
    if (!rows[tr]) continue;
    ++compared;
    disagreed += rows[tr] == 2;
  }
  return compared >= 2 && 2 * disagreed > compared;
}

// The decision among the candidates: the best by cells; equal ones (content
// that repeats) are decided by the expected offset only when it singles one
// out, otherwise the frame is skipped. Returns the index, or -1.
int ScrollTracker::choose(std::vector<Candidate>& cands, int expected, int uncertainty, bool hinted,
                          bool* byExpectation, SkipReason* why, int* unexplainedPick,
                          bool rejectEdgePhantom) const {
  *byExpectation = false;
  if (unexplainedPick) *unexplainedPick = -1;
  std::vector<int> ok;
  constexpr double kEdgeConfirmed = 0.75;
  int maxInf = 0;
  for (size_t i = 0; i < cands.size(); ++i) {
    maxInf = std::max(maxInf, cands[i].informative);
    if (cands[i].accepted) ok.push_back(int(i));
  }
  // The last-lines fallback below is for a nearly full frame whose page
  // content runs out, not for a wheel step that leaves less than half a frame
  // in common. If the exact hinted sliver has too few informative rows, an
  // accepted stripe alias farther from the hint must not turn that absence of
  // evidence into a placement (#2708, consolidated #2720).
  if (hinted) {
    const auto nearHint = [&](const Candidate& c) { return std::abs(c.d - expected) <= uncertainty; };
    const bool acceptedNear =
        std::any_of(ok.begin(), ok.end(), [&](int i) { return nearHint(cands[size_t(i)]); });
    const bool acceptedFar =
        std::any_of(ok.begin(), ok.end(), [&](int i) { return !nearHint(cands[size_t(i)]); });
    const bool confirmedFar = std::any_of(ok.begin(), ok.end(), [&](int i) {
      const Candidate& c = cands[size_t(i)];
      return !nearHint(c) && c.edgeKept >= kEdgeConfirmed && c.cellsKept >= opts_.recoverCells &&
             c.coverage >= opts_.minRowCoverage;
    });
    const bool insufficientNear = std::any_of(cands.begin(), cands.end(), [&](const Candidate& c) {
      return !c.accepted && c.fewRows && nearHint(c) && 2 * std::abs(c.d) > height_;
    });
    // The #2708/#2720 failure has a weak accepted stripe alias away from the
    // hint. Do not suppress a lone final-lines match, or a separately confirmed
    // full-frame match when the source ran ahead of an imprecise wheel hint.
    if (!acceptedNear && acceptedFar && !confirmedFar && insufficientNear) {
      *why = SkipReason::NoMatch;
      return -1;
    }
  }
  // The page's last lines above a blank tail: as the page scrolls on, fewer
  // rows of it are left to compare, and a match that agrees in every lane
  // can fall short of minEvidenceRows only by its rows (13 of 16 at seed 51
  // under a header and a footer: every later frame went unmatched and the
  // capture lost the page where it simply ended, #1543's review). With at
  // least half the rows it is taken where the hint says the page is and it
  // is the only one there: the content and the driver's step agree.
  if (ok.empty() && hinted) {
    int only = -1, near = 0;
    for (size_t i = 0; i < cands.size(); ++i)
      if (cands[i].fewRows && std::abs(cands[i].d - expected) <= uncertainty) {
        only = int(i);
        ++near;
      }
    if (near == 1) {
      ok.push_back(only);
      *byExpectation = true;
    }
  }
  if (ok.empty()) {
    *why = maxInf < 4 * opts_.minEvidenceRows ? SkipReason::NoEvidence : SkipReason::NoMatch;
    return -1;
  }
  // A candidate whose kept moving bands agree mainly on one-sided textured
  // lanes whose disagreeing vertical neighbour was masked out by inclusion
  // (e.g. alternating horizontal stripes aligned against a flat interior) must
  // not outvote or tie with an edge-confirmed candidate (#2704, #2705). When
  // the frame is not mostly still (rejectEdgePhantom), also refuse phantom-only
  // picks across all decide() callers and drop weak stripe-period aliases that
  // were accepted only through the acceptBandsWithCells fallback when a strong
  // phantom was present.
  constexpr double kEdgePhantom = 0.50;
  const bool hasEdgeConfirmed = std::any_of(ok.begin(), ok.end(), [&](int i) {
    return cands[size_t(i)].edgeKept >= kEdgeConfirmed;
  });
  const bool hasStrongPhantom = std::any_of(ok.begin(), ok.end(), [&](int i) {
    const Candidate& c = cands[size_t(i)];
    return c.edgeKept < kEdgePhantom && c.bandsKept >= opts_.acceptBands && c.area >= opts_.minArea;
  });
  if (hasEdgeConfirmed || rejectEdgePhantom) {
    std::erase_if(ok, [&](int i) {
      Candidate& c = cands[size_t(i)];
      const bool drop =
          c.edgeKept < kEdgePhantom || (rejectEdgePhantom && hasStrongPhantom && c.bandsKept < opts_.acceptBands);
      if (drop) c.accepted = false;
      return drop;
    });
    if (ok.empty()) {
      *why = SkipReason::NoMatch;
      return -1;
    }
  }
  const int B = int(bandLo_.size()) - 1;
  // An exact moving-layer match covering at least half the overlap's shown
  // tiles with little else moving (area >= 0.50, other < secondLayer,
  // bandsKept >= 0.99, cellsKept >= 0.99) must not lose a clamped
  // column-rounding vote to a clearly weaker stripe alias in the same columns
  // whose whole-overlap cell agreement is no higher (c.cells <= ex.cells),
  // even when a still side column or small animated box lowers whole-overlap
  // area/cells without dropping below the rival. When a candidate also agrees
  // with the driver's scroll hint (|d - expected| <= uncertainty), an animated
  // box straddling text-column tile borders can nudge kept agreement slightly
  // below 0.99 and dilute whole-overlap cells more on a shorter overlap than on
  // a longer opposite-sign alias (#2734); allow 0.975/0.975 on-hint matches to
  // prune only off-hint same-column rivals that are > 5 pp weaker on kept
  // cells or bands, without letting an on-hint side pane prune another on-hint
  // candidate. Requiring other < secondLayer prevents a dense independent side
  // pane from pruning a slightly redrawn main page.
  std::vector<int> exactIdx;
  const auto onHint = [&](int d) { return hinted && std::abs(d - expected) <= uncertainty; };
  for (int i : ok) {
    const Candidate& c = cands[size_t(i)];
    const double minExact = onHint(c.d) ? 0.975 : 0.99;
    if (c.area >= 0.50 && c.other < opts_.secondLayer && c.bandsKept >= minExact && c.cellsKept >= minExact)
      exactIdx.push_back(i);
  }
  if (!exactIdx.empty()) {
    const auto sameCols = [&](const Candidate& a, const Candidate& b) {
      int both = 0, inA = 0, inB = 0;
      for (int k = 0; k < B; ++k) {
        bool ca = false, cb = false;
        for (size_t t = size_t(k); t < a.moving.size() && !ca; t += size_t(B)) ca = a.moving[t] == 1;
        for (size_t t = size_t(k); t < b.moving.size() && !cb; t += size_t(B)) cb = b.moving[t] == 1;
        both += ca && cb;
        inA += ca;
        inB += cb;
      }
      return inA > 0 && inB > 0 && 2 * both >= std::min(inA, inB);
    };
    std::vector<uint8_t> drop(cands.size(), 0);
    for (int i : ok) {
      Candidate& c = cands[size_t(i)];
      for (int eIdx : exactIdx) {
        if (eIdx == i) continue;
        const Candidate& ex = cands[size_t(eIdx)];
        const bool strictExact = ex.bandsKept >= 0.99 && ex.cellsKept >= 0.99;
        const bool hintBeatsOffHint = onHint(ex.d) && !onHint(c.d);
        if (((strictExact && c.cells <= ex.cells) || hintBeatsOffHint) &&
            (c.cellsKept < ex.cellsKept - 0.05 || c.bandsKept < ex.bandsKept - 0.05) && sameCols(ex, c)) {
          drop[size_t(i)] = 1;
          c.accepted = false;
          break;
        }
      }
    }
    std::erase_if(ok, [&](int i) { return drop[size_t(i)] != 0; });
  }
  // Which layer is the page. Another layer may move too: an inner scroll
  // area, a strip at a pace of its own, a header and side bars on their way
  // into place while the page scrolls.
  // 1. Layers: candidates that move mostly the same tiles are one layer at
  //    offsets that repeat its content.
  std::vector<int> layerOf(cands.size(), -1);
  int layers = 0;
  for (int i : ok) {
    for (int j : ok) {
      if (layerOf[size_t(j)] < 0 || j == i) continue;
      const std::vector<uint8_t>& a = cands[size_t(i)].moving;
      const std::vector<uint8_t>& b = cands[size_t(j)].moving;
      int both = 0;
      for (size_t t = 0; t < a.size() && t < b.size(); ++t) both += a[t] == 1 && b[t] == 1;
      if (2 * both >= std::min(cands[size_t(i)].movingTiles, cands[size_t(j)].movingTiles)) {
        layerOf[size_t(i)] = layerOf[size_t(j)];
        break;
      }
    }
    if (layerOf[size_t(i)] < 0) layerOf[size_t(i)] = layers++;
  }
  // 2. Per column (band), the layer whose tiles span the most of the
  //    column's height (from the first moving tile to the last, as a share
  //    of the overlap) holds it: the page reaches above and below an inner
  //    box however sparse it is there, side bars are narrower than the page,
  //    a header that moves is a row or two of each column. The page is the
  //    layer that holds the most columns; ties go to the larger area.
  std::vector<int> held(size_t(layers), 0);
  std::vector<double> area(static_cast<size_t>(layers), 0.0), extent(static_cast<size_t>(layers));
  std::vector<uint8_t> spans(size_t(layers) * size_t(B), 0);  // per layer and column: over a quarter of its height
  for (int i : ok) area[size_t(layerOf[size_t(i)])] = std::max(area[size_t(layerOf[size_t(i)])], cands[size_t(i)].area);
  for (int k = 0; k < B; ++k) {
    std::fill(extent.begin(), extent.end(), 0.0);
    for (int i : ok) {
      // Segments of the column between tiles that disagree with the layer
      // (they show something that does not move with it): within each, the
      // rows from the first moving tile to the last; blank tiles neither
      // count nor interrupt, a single moving tile is no segment.
      const std::vector<uint8_t>& m = cands[size_t(i)].moving;
      int span = 0, first = -1, last = -1, count = 0;
      const auto close = [&] {
        if (count >= 2) span += last - first + 1;
        first = last = -1;
        count = 0;
      };
      for (size_t t = size_t(k), r = 0; t < m.size(); t += size_t(B), ++r) {
        if (m[t] == 2) {
          close();
        } else if (m[t] == 1) {
          if (first < 0) first = int(r);
          last = int(r);
          ++count;
        }
      }
      close();
      const int overlapRows = std::max(1, (height_ - std::abs(cands[size_t(i)].d)) / kTileRows);
      const double share = std::min(1.0, double(span) / overlapRows);
      double& e = extent[size_t(layerOf[size_t(i)])];
      e = std::max(e, share >= 0.25 ? share : 0.0);
    }
    for (int l = 0; l < layers; ++l) spans[size_t(l) * size_t(B) + size_t(k)] = extent[size_t(l)] > 0;
    const double most = *std::max_element(extent.begin(), extent.end());
    if (most > 0)
      for (int l = 0; l < layers; ++l) held[size_t(l)] += extent[size_t(l)] >= most;
  }
  int page = 0;
  for (int l = 1; l < layers; ++l)
    if (held[size_t(l)] > held[size_t(page)] || (held[size_t(l)] == held[size_t(page)] && area[size_t(l)] > area[size_t(page)]))
      page = l;
  // The page keeps the pace it had: when exactly one layer continues the
  // last movement and the columns' layer does not come near it, the one that
  // continues is the page, whatever the columns say (an inner box as wide as
  // the article, with sparse text above and below it, or a code block that
  // scrolled on its own and then with the page). A smooth scroll changes
  // pace by half from frame to frame; a side bar on its way into place moves
  // by part of the page's step, which may happen to be near the last one.
  if (layers > 1 && lastMove_ != 0) {
    const int near = std::max(8, std::abs(lastMove_) / 5), far = std::max(8, std::abs(lastMove_) / 2);
    int consistent = -1, count = 0;
    bool columnsNear = false;
    std::vector<uint8_t> seen(size_t(layers), 0);
    for (int i : ok) {
      const int l = layerOf[size_t(i)];
      if (l == page && std::abs(cands[size_t(i)].d - lastMove_) <= far) columnsNear = true;
      if (seen[size_t(l)] || std::abs(cands[size_t(i)].d - lastMove_) > near) continue;
      seen[size_t(l)] = 1;
      consistent = l;
      ++count;
    }
    if (count == 1 && !columnsNear) page = consistent;
  }
  // Something that sticks stops short of the page's step in the frame in which
  // it reaches its place. So a layer that moved further the same way is the
  // page, where it is the wider one and the layer taken does not span most of
  // its columns too (a header is in them, but only a little of their height;
  // a page around or beside an inner box spans them). A header and side bars
  // run the whole height, so they can hold more columns than an article with
  // a blank stretch, and their step may lie nearer to the last one (MDN: 11
  // columns against 10, #2819).
  if (layers > 1) {
    const auto top = [&](int l) {
      int t = -1;
      for (int i : ok)
        if (layerOf[size_t(i)] == l && (t < 0 || cands[size_t(i)].cells > cands[size_t(t)].cells)) t = i;
      return t;
    };
    const auto movedTiles = [&](const Candidate& c, int k) {
      int n = 0;
      for (size_t t = size_t(k); t < c.moving.size(); t += size_t(B)) n += c.moving[t] == 1;
      return n;
    };
    const Candidate& taken = cands[size_t(top(page))];
    int further = -1;
    for (int l = 0; l < layers; ++l) {
      // Content that repeats fits at several offsets: all must be further.
      if (l == page || taken.d == 0 || std::any_of(ok.begin(), ok.end(), [&](int i) {
            const int d = cands[size_t(i)].d;
            return layerOf[size_t(i)] == l && ((d > 0) != (taken.d > 0) || std::abs(d) <= std::abs(taken.d));
          }))
        continue;
      const Candidate& c = cands[size_t(top(l))];
      int wider = 0, columns = 0, shared = 0;
      for (int k = 0; k < B; ++k) {
        const int moved = movedTiles(c, k), takenMoved = movedTiles(taken, k);
        wider += (moved > takenMoved) - (takenMoved > moved);
        columns += moved > 1;
        shared += moved > 1 && spans[size_t(page) * size_t(B) + size_t(k)];
      }
      if (wider > 0 && 2 * shared < columns && (further < 0 || area[size_t(l)] > area[size_t(further)])) further = l;
    }
    if (further >= 0) page = further;
  }
  // The page's layer must explain the frame: tiles that neither move with
  // any layer found nor stood still (a page further away than the frame is
  // tall shows nothing of the last one; a column that sticks may still match)
  // must not outnumber its own moving tiles.
  {
    int best = -1;
    for (int i : ok)
      if (layerOf[size_t(i)] == page && (best < 0 || cands[size_t(i)].movingTiles > cands[size_t(best)].movingTiles)) best = i;
    const std::vector<uint8_t>& m = cands[size_t(best)].moving;
    int shown = 0, unexplained = 0;
    for (size_t t = 0; t < m.size(); ++t) {
      if (m[t] == 0) continue;
      ++shown;
      if (m[t] != 2 || stillTile(t)) continue;
      bool explained = false;
      for (int i : ok) explained |= t < cands[size_t(i)].moving.size() && cands[size_t(i)].moving[t] == 1;
      unexplained += !explained;
    }
    if (unexplained > cands[size_t(best)].movingTiles && 5 * unexplained >= 2 * shown) {
      // Boundary 32-row tiles containing both static text and a playing video
      // edge can lower cellsKept below recoverCells (0.95) even when every
      // static row matches exactly; 0.80 still rejects weak matches (#1537).
      if (unexplainedPick && cands[size_t(best)].cellsKept >= 0.80 &&
          cands[size_t(best)].coverage >= opts_.minRowCoverage) {
        // Report only if there is no tied rival offset in the page's layer.
        bool rival = false;
        for (int i : ok)
          if (i != best && layerOf[size_t(i)] == page && std::abs(cands[size_t(i)].d - cands[size_t(best)].d) >= kSamePlaceRows &&
              cands[size_t(i)].cells >= cands[size_t(best)].cells - opts_.tieCells)
            rival = true;
        if (!rival) *unexplainedPick = best;
      }
      *why = SkipReason::NoMatch;
      return -1;
    }
  }
  // 3. Within the page's layer, cells decide; then the expected offset.
  std::erase_if(ok, [&](int i) { return layerOf[size_t(i)] != page; });
  std::sort(ok.begin(), ok.end(), [&](int a, int b) { return cands[size_t(a)].cells > cands[size_t(b)].cells; });
  const double best = cands[size_t(ok[0])].cells;
  std::vector<int> tied;
  for (int i : ok)
    if (cands[size_t(i)].cells >= best - opts_.tieCells) tied.push_back(i);
  if (tied.size() == 1) return tied[0];
  // Content repeats: the nearest to the expected offset, if no other is near it.
  std::sort(tied.begin(), tied.end(), [&](int a, int b) {
    return std::abs(cands[size_t(a)].d - expected) < std::abs(cands[size_t(b)].d - expected);
  });
  const int first = std::abs(cands[size_t(tied[0])].d - expected);
  const int second = std::abs(cands[size_t(tied[1])].d - expected);
  // Without the driver's hint the expectation is the last movement, which
  // says something only about the very next frame.
  const bool expectation = hinted || framesSincePlaced_ == 1;
  if (expectation && first <= uncertainty && second > uncertainty && second > 2 * first) {
    // The expected offset chooses among equals only. On a page that repeats
    // (rows alike but for their numbers) a place a period away disagrees in
    // just the few cells that tell the rows apart and ties with the page's
    // place under tieCells, and a hint late by the browser's start, or ahead
    // of it, lies nearer the look-alike: repeat.html in Firefox at 100% put
    // a frame 400 rows off at 0.993 of its cells while the true place agreed
    // in all (#2708). Such a look-alike disagrees in most rows it compares
    // (in each row's number); the page's own place under something that
    // changes (a spinner, a caret) disagrees only there, and stays the
    // nearest's to take. So the nearest is not taken when it disagrees in
    // most rows and a tied place agrees in every cell. After skipped frames
    // only a place that agrees in every cell is taken: the page may have gone
    // past what the image holds, where every place is a look-alike and some
    // differ in only a few rows (a frame 1,584 rows on was found again 1,200
    // rows short at 0.986, another 2,400 short at 0.998). The frame is
    // refused; the exact one is not taken instead either, as the hint did
    // not choose it.
    const Candidate& nearest = cands[size_t(tied[0])];
    if (nearest.cells < 1.0 &&
        (skipRun_ > 0 || (disagreesInMostRows(nearest.rowVerdicts) &&
                          std::any_of(tied.begin(), tied.end(), [&](int i) { return cands[size_t(i)].cells >= 1.0; })))) {
      *why = SkipReason::Ambiguous;
      return -1;
    }
    *byExpectation = true;
    return tied[0];
  }
  *why = SkipReason::Ambiguous;
  return -1;
}

}  // namespace putgd::scroll

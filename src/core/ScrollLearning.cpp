// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollFrame.h"
#include "ScrollStore.h"

#include <algorithm>
#include <array>
#include <cstdlib>

namespace putgd::scroll {

namespace {

// The pinned mask's votes for one row: stay where the textured lane is
// strictly where it was (a pinned part is drawn again the same; a photo's
// smooth cells only look alike) and not where the page moved it; move where
// it is where the page moved it and not where it was. bd: ref's row y + d,
// ad: cur's row y - d (null outside the frame); xd, xa: 1 where those rows
// are under the excluded rectangle, where neither test can tell anything.
void votes(const uint16_t* a, const uint16_t* b, const uint16_t* ta, const uint16_t* tb, const uint16_t* bd,
           const uint16_t* ad, const uint16_t* xd, const uint16_t* xa, int n, unsigned tol, unsigned strict, unsigned page,
           uint16_t* stay, uint16_t* stayFlat, uint16_t* move, uint16_t* astray) {
  int k = 0;
#if defined(__SSE2__)
  const __m128i t = _mm_set1_epi16(short(tol)), ts = _mm_set1_epi16(short(strict)), one = _mm_set1_epi16(1),
                zero = _mm_setzero_si128();
  for (; k + 8 <= n; k += 8) {
    const __m128i va = ld(a + k), vb = ld(b + k);
    const __m128i diff = absd(va, vb);
    const __m128i same = le(diff, t), exact = le(diff, ts);
    const __m128i okD = bd ? _mm_cmpeq_epi16(ld(xd + k), zero) : zero, okA = ad ? _mm_cmpeq_epi16(ld(xa + k), zero) : zero;
    const __m128i here = bd ? _mm_and_si128(okD, le(absd(va, ld(bd + k)), t)) : zero;
    const __m128i there = ad ? _mm_and_si128(okA, le(absd(vb, ld(ad + k)), t)) : zero;
    const __m128i tex = _mm_cmpeq_epi16(_mm_or_si128(ld(ta + k), ld(tb + k)), one);
    // A flat cell votes too, apart, when it is not the page's own background
    // (the flat inside of a cookie banner, a side bar's colour): blank rows
    // of the page that line up by chance must not, and two grey code
    // blocks that do count toward pinning only, not toward this pair.
    const __m128i coloured = _mm_andnot_si128(le(absd(va, _mm_set1_epi16(short(page))), t), _mm_cmpeq_epi16(zero, zero));
    const __m128i away = _mm_and_si128(_mm_andnot_si128(_mm_or_si128(here, there), exact), _mm_or_si128(okD, okA));
    // Stays only where both frames show something: a blank cell beside a
    // line of text over a blank part of the frame before stood nowhere.
    const __m128i both = _mm_cmpeq_epi16(_mm_and_si128(ld(ta + k), ld(tb + k)), one);
    const __m128i s = _mm_and_si128(away, both);
    const __m128i sf = _mm_andnot_si128(tex, _mm_and_si128(away, coloured));
    const __m128i m = _mm_andnot_si128(same, _mm_and_si128(here, _mm_cmpeq_epi16(ld(ta + k), one)));
    // Neither where it was nor where the page moved it, where that can be
    // told: something that changes at its own place.
    const __m128i x = bd ? _mm_and_si128(okD, _mm_andnot_si128(_mm_or_si128(_mm_or_si128(here, there), same), tex)) : zero;
    st(stay + k, _mm_sub_epi16(ld(stay + k), s));
    st(stayFlat + k, _mm_sub_epi16(ld(stayFlat + k), sf));
    st(move + k, _mm_sub_epi16(ld(move + k), m));
    st(astray + k, _mm_sub_epi16(ld(astray + k), x));
  }
#endif
  for (; k < n; ++k) {
    const unsigned diff = absDiff(a[k], b[k]);
    const bool tex = ta[k] | tb[k];
    const bool coloured = absDiff(a[k], page) > tol;
    const bool okD = bd && !xd[k], okA = ad && !xa[k];
    const bool here = okD && absDiff(a[k], bd[k]) <= tol;
    const bool there = okA && absDiff(b[k], ad[k]) <= tol;
    const bool away = diff <= strict && !here && !there && (okD || okA);
    if (away && (ta[k] & tb[k])) ++stay[k];
    else if (away && !tex && coloured) ++stayFlat[k];
    else if (diff > tol && here && ta[k]) ++move[k];
    else if (okD && tex && diff > tol && !here && !there) ++astray[k];
  }
}

}  // namespace

// The pinned mask learns from a step that moved: per block, cells that
// stayed where they were while textured (and are not where the page moved
// them) vote for "stayed", cells that are where the page moved them and not
// where they were vote for "moved".
void ScrollTracker::learn(const Signature& cur, const Signature& ref, int d) {
  const int H = cur.h, C = cur.cells, R = opts_.blockRows;
  if (std::abs(d) < opts_.learnMinStep) {
    // Too small a step to learn from: what the last step held back stays held
    // back (a banner's flat inside does not become the page between steps).
    return;
  }
  std::fill(stillNow_.begin(), stillNow_.end(), 0);
  std::fill(stationaryForComposition_.begin(), stationaryForComposition_.end(), 0);
  ++learnedSteps_;
  using Votes = std::vector<uint16_t>;
  const size_t blocks = size_t(blockRowCount_) * C;
  Votes stay(blocks, 0), stayFlat(blocks, 0), move(blocks, 0), astray(blocks, 0);
  const unsigned tol = unsigned(opts_.cellTolerance);
  // After a step over half the page's height, the page's middle rows land only
  // on what lies above and under the page (a tool bar, a status bar), which
  // looks different either way: letters that met the same letter there would
  // count as standing still, a whole column of them where every line has the
  // same word (#3263). Their votes are counted apart.
  std::vector<uint8_t> beyond;
  strictRows(beyond, nullptr, nullptr);
  const auto onPage = [&](int y) { return y >= 0 && y < H && !beyond[size_t(std::min(y / R, blockRowCount_ - 1))]; };
  std::array<Votes, 4> apart;
  const unsigned bgCellStart = pageSwitched_ ? activeBgCell_ : pageCell_;
  for (int y = 0; y < H; ++y) {
    const bool fwd = y + d >= 0 && y + d < H, back = y - d >= 0 && y - d < H;
    // Where neither frame shows where the page moved this row, a cell that
    // looks the same at the same place is a coincidence, not evidence.
    if (!fwd && !back) continue;
    const bool page = onPage(y);
    const bool middle = page && !onPage(y + d) && !onPage(y - d);
    // An on-page row whose moved counterpart falls on pinned chrome outside the
    // page must not compare against that chrome as if it were the page (#4674).
    const bool useFwd = fwd && (!page || middle || onPage(y + d));
    const bool useBack = back && (!page || middle || onPage(y - d));
    if (middle && apart[0].empty()) apart.fill(Votes(blocks, 0));
    const size_t base = size_t(std::min(y / R, blockRowCount_ - 1)) * C;
    const auto exclAt = [&](int yy) { return &exclLane16_[size_t(std::min(yy / R, blockRowCount_ - 1)) * C]; };
    votes(cur.cellRow(y), ref.cellRow(y), cur.cellTexRow(y), ref.cellTexRow(y), useFwd ? ref.cellRow(y + d) : nullptr,
          useBack ? cur.cellRow(y - d) : nullptr, useFwd ? exclAt(y + d) : nullptr, useBack ? exclAt(y - d) : nullptr, C, tol,
          tol / 8, bgCellStart, &(middle ? apart[0] : stay)[base], &(middle ? apart[1] : stayFlat)[base],
          &(middle ? apart[2] : move)[base], &(middle ? apart[3] : astray)[base]);
  }
  // They count in the columns whose other rows do not show text moving with
  // the page: there something may stand still in those rows only.
  if (!apart[0].empty()) {
    std::vector<int> moved(size_t(C), 0);
    for (int y = 0; y < H; ++y) {
      if (!onPage(y) || !onPage(y + d)) continue;
      const uint16_t *a = cur.cellRow(y), *b = ref.cellRow(y + d), *tex = cur.cellTexRow(y);
      for (int c = 0; c < C; ++c) moved[size_t(c)] += tex[c] && absDiff(a[c], b[c]) <= tol;
    }
    for (size_t i = 0; i < blocks; ++i)
      if (!beyond[i / size_t(C)]) moved[i % size_t(C)] -= stay[i];
    const std::array<Votes*, 4> all{&stay, &stayFlat, &move, &astray};
    for (size_t i = 0; i < blocks; ++i)
      for (size_t k = 0; k < all.size() && moved[i % size_t(C)] <= 0; ++k) (*all[k])[i] += apart[k][i];
  }
  bool changed = false;
  // Record textured page motion first so this step's moving text also
  // establishes confirmed page columns immediately (#1537). Requiring `move`
  // to dominate both staying and astray rows prevents random coincidences in
  // an animated sticky ad from counting as scrolling page motion.
  for (size_t i = 0; i < stay.size(); ++i) {
    if (excl_[i] || ghost_[i]) continue;
    const unsigned all = stay[i] + stayFlat[i];
    if (move[i] >= 3 && move[i] >= 3 * (all + astray[i])) {
      pageMoved_[i] = 1;
      if (pinned_[i] || closed_[i]) pinnedMovedPos_[i] = lastPos_ + d;
    }
  }
  auto isWand = [&](size_t idx) {
    return !excl_[idx] && !ghost_[idx] && !pinned_[idx] && !closed_[idx] &&
           (wandering_[idx] > 0 || (astray[idx] >= 1 && move[idx] == 0 && stay[idx] < astray[idx]));
  };
  // Confirmed page membership carried across changing in-page videos (#1537):
  // down each column, any segment between pinned/excluded/loose parts that has
  // at least two non-wandering blocks with textured motion (`pageMoved_`)
  // belongs to the scrolling page. Transient `stillNow_` does not split the
  // segment, and membership does not expire after kAreaFrames while scrolling
  // back and forth.
  std::vector<uint8_t> confirmedPage(stay.size(), 0);
  std::vector<uint8_t> boxedByPinned(stay.size(), 0);
  for (int c = 0; c < C; ++c)
    for (int r = 0; r < blockRowCount_;) {
      const auto stuck = [&](int rr) {
        const size_t idx = size_t(rr) * C + c;
        return pinned_[idx] || closed_[idx] || ghost_[idx] || excl_[idx];
      };
      if (stuck(r)) {
        ++r;
        continue;
      }
      int e = r;
      int movedBlocks = 0;
      bool anyMoved = false;
      for (; e < blockRowCount_ && !stuck(e); ++e) {
        const size_t idx = size_t(e) * C + c;
        if (pageMoved_[idx] != 0) anyMoved = true;
        movedBlocks += pageMoved_[idx] != 0 && !isWand(idx);
      }
      if (!anyMoved && r > 0 && pinned_[size_t(r - 1) * C + c] && e < blockRowCount_ && pinned_[size_t(e) * C + c])
        for (int k = r; k < e; ++k) boxedByPinned[size_t(k) * C + c] = 1;
      if (movedBlocks >= 2)
        for (int k = r; k < e; ++k) confirmedPage[size_t(k) * C + c] = 1;
      r = e;
    }
  // Detect fixed/floating animated overlays sitting over the moving page:
  // an in-page video's boundary can only remain at the same viewport block
  // row while the page stays within ~2 block rows of where that boundary first
  // appeared there, whereas a viewport-fixed animated player or bottom ad
  // keeps the same boundary block row beside cleanly moving text (even across
  // plain padding blocks) across >= 3 block rows of net page movement (#1537).
  const auto hasMovingAcrossPlain = [&](int br0, int c, int dir) {
    constexpr int kMaxPlainPadBlocks = 6;
    for (int step = 1; step <= kMaxPlainPadBlocks; ++step) {
      const int nbr = br0 + dir * step;
      if (nbr < 0 || nbr >= blockRowCount_) return false;
      const size_t ni = size_t(nbr) * C + size_t(c);
      if (pinned_[ni] || closed_[ni] || ghost_[ni] || excl_[ni]) return false;
      if (astray[ni] != 0) return false;
      if (move[ni] >= 3) return true;
      if (stay[ni] != 0) return false;
    }
    return false;
  };
  const long long newPos = lastPos_ + d;
  for (size_t i = 0; i < stay.size(); ++i) {
    if (excl_[i] || ghost_[i]) {
      wanderingEdge_[i] = 0;
      wanderingEdgePos_[i] = 0;
      continue;
    }
    const unsigned s = stay[i], m = move[i], x = astray[i];
    if (x >= 3 && m == 0 && s < x) {
      const int br = int(i) / C, c = int(i) % C;
      if (hasMovingAcrossPlain(br, c, -1) || hasMovingAcrossPlain(br, c, 1)) {
        if (wanderingEdge_[i] == 0) wanderingEdgePos_[i] = lastPos_;
        wanderingEdge_[i] = uint8_t(std::min(255, int(wanderingEdge_[i]) + 1));
      } else {
        wanderingEdge_[i] = 0;
        wanderingEdgePos_[i] = 0;
      }
    } else if (m >= 3 || x == 0) {
      wanderingEdge_[i] = 0;
      wanderingEdgePos_[i] = 0;
    }
  }
  // Mark any 4-connected wandering component with >= 2 stationary-edge blocks
  // whose edge stayed fixed across >= 3 block rows of page travel as a fixed
  // overlay so it does not inherit scrolling-page membership.
  std::vector<uint8_t> fixedOverlay(stay.size(), 0);
  std::vector<uint8_t> compactWand(stay.size(), 0);
  {
    const long long minFixedTravel = 3LL * opts_.blockRows;
    std::vector<uint8_t> seenW(stay.size(), 0);
    std::vector<size_t> comp;
    for (size_t start = 0; start < stay.size(); ++start) {
      if (seenW[start] || !isWand(start)) continue;
      seenW[start] = 1;
      comp.clear();
      comp.push_back(start);
      int fixedEdges = 0;
      int minBr = int(start) / C, maxBr = minBr;
      for (size_t head = 0; head < comp.size(); ++head) {
        const size_t curI = comp[head];
        fixedEdges += wanderingEdge_[curI] >= 2 && std::llabs(newPos - wanderingEdgePos_[curI]) >= minFixedTravel;
        const int br = int(curI) / C, c = int(curI) % C;
        minBr = std::min(minBr, br);
        maxBr = std::max(maxBr, br);
        const auto visit = [&](int nbr, int nc) {
          if (nbr < 0 || nbr >= blockRowCount_ || nc < 0 || nc >= C) return;
          const size_t ni = size_t(nbr) * C + size_t(nc);
          if (seenW[ni] || !isWand(ni)) return;
          seenW[ni] = 1;
          comp.push_back(ni);
        };
        visit(br - 1, c);
        visit(br + 1, c);
        visit(br, c - 1);
        visit(br, c + 1);
      }
      if (fixedEdges >= 2)
        for (size_t idx : comp) fixedOverlay[idx] = 1;
      if (2 * (maxBr - minBr + 1) * opts_.blockRows < height_)
        for (size_t idx : comp) compactWand[idx] = 1;
    }
  }
  // Carry confirmed page membership across the same 4-connected wandering
  // object (a full-width in-page playing video extending past text margins),
  // without leaking into a separate sticky rail or a fixed-edge floating
  // overlay over the article (#1537).
  std::vector<size_t> wandQ;
  for (size_t i = 0; i < stay.size(); ++i)
    if (confirmedPage[i] && isWand(i) && !fixedOverlay[i]) wandQ.push_back(i);
  for (size_t head = 0; head < wandQ.size(); ++head) {
    const size_t i = wandQ[head];
    const int br = int(i) / C, c = int(i) % C;
    const auto visit = [&](int nbr, int nc) {
      if (nbr < 0 || nbr >= blockRowCount_ || nc < 0 || nc >= C) return;
      const size_t ni = size_t(nbr) * C + size_t(nc);
      if (confirmedPage[ni] || fixedOverlay[ni] || !isWand(ni)) return;
      confirmedPage[ni] = 1;
      wandQ.push_back(ni);
    };
    visit(br - 1, c);
    visit(br + 1, c);
    visit(br, c - 1);
    visit(br, c + 1);
  }
  std::vector<int> bandOfCell(static_cast<size_t>(C), -1);
  if (hasDyn_) {
    const int B = int(bandLo_.size()) - 1;
    for (int k = 0; k < B; ++k)
      for (int c = k == 0 ? 0 : bandLo_[size_t(k)]; c < (k == B - 1 ? C : bandLo_[size_t(k) + 1]); ++c)
        bandOfCell[size_t(c)] = k;
  }
  const auto blockOnDynPage = [&](size_t idx) {
    if (!hasDyn_) return false;
    const int br = int(idx) / C, c = int(idx) % C;
    const int k = bandOfCell[size_t(c)];
    if (k < 0) return false;
    int dynRows = 0, totalRows = 0;
    for (int y = br * R; y < std::min(H, (br + 1) * R); ++y) {
      ++totalRows;
      const long long p = newPos + y;
      dynRows += store_->has(p) && store_->isDyn(p, k);
    }
    return totalRows > 0 && 2 * dynRows >= totalRows;
  };
  // A chat may update only between some steps. Count per-column motion by
  // step (not raw pixels in one frame), excluding video that belongs to the
  // scrolling page and our own bar (#3844, #3759).
  const int edge = std::max(1, H / 12);
  const int topEdge = std::min(edge, 40), botEdge = std::min(std::max(1, H / 10), 64);
  const int midR0 = (edge - 1) / R + 1, midR1 = (H - edge) / R;
  for (int c = 0; !viewMoved_ && c < C; ++c) {
    int independent = 0, rawAstray = 0, scrolling = 0, stayTex = 0, midStayTex = 0, stayAll = 0;
    for (int r = 0; r < blockRowCount_; ++r) {
      const size_t i = size_t(r) * C + c;
      if (excl_[i] || exclRef_[i] || ghost_[i]) continue;
      scrolling += move[i];
      stayTex += stay[i];
      if (r >= midR0 && r < midR1) midStayTex += stay[i];
      stayAll += stay[i] + stayFlat[i];
      if (astray[i] && !blockOnDynPage(i)) {
        rawAstray += astray[i];
        if (!confirmedPage[i] || fixedOverlay[i]) independent += astray[i];
      }
    }
    const bool movedTex =
        (scrolling >= 16 && scrolling > rawAstray) || (scrolling >= 6 && scrolling > stayTex + rawAstray);
    int flatMove = 0;
    if (!movedTex && rawAstray == 0) {
      // Flat coloured bands and plain footers have no horizontal texture, so
      // move[i] misses them; count rows that changed here and match ref[y + d].
      for (int y = 0; y < H && flatMove < 16; ++y) {
        const int ry = y + d;
        if (ry < 0 || ry >= H) continue;
        const size_t i = size_t(std::min(y / R, blockRowCount_ - 1)) * C + c;
        if (excl_[i] || exclRef_[i] || ghost_[i]) continue;
        const auto cv = cur.cellRow(y)[c];
        if (absDiff(cv, ref.cellRow(y)[c]) > tol && absDiff(cv, ref.cellRow(ry)[c]) <= tol) ++flatMove;
      }
    }
    const auto fixed = [&](int first, int len) {
      int visible = 0;
      for (int y = first; y < first + len; ++y) {
        const size_t i = size_t(std::min(y / R, blockRowCount_ - 1)) * C + c;
        if (excl_[i] || exclRef_[i]) continue;
        if (absDiff(cur.cellRow(y)[c], ref.cellRow(y)[c]) > tol) return false;
        ++visible;
      }
      return visible > 0;
    };
    const auto fixedChrome = [&](int first, int len) {
      if (!fixed(first, len)) return false;
      for (int y = first; y < first + len; ++y) {
        const size_t i = size_t(std::min(y / R, blockRowCount_ - 1)) * C + c;
        if (excl_[i] || exclRef_[i] || ghost_[i]) continue;
        if (cur.cellTexRow(y)[c] || absDiff(cur.cellRow(y)[c], bgCellStart) > tol) return true;
      }
      return false;
    };
    const auto fixedTex = [&](int first) {
      int tex = 0;
      for (int r = first / R; r <= std::min((first + edge - 1) / R, blockRowCount_ - 1); ++r) {
        const size_t i = size_t(r) * C + c;
        if (!excl_[i] && !exclRef_[i] && !ghost_[i]) tex += stay[i];
      }
      return tex > 0;
    };
    const auto botFixed = [&]() {
      int visible = 0;
      for (int y = H - botEdge; y < H; ++y) {
        const size_t i = size_t(std::min(y / R, blockRowCount_ - 1)) * C + c;
        if (excl_[i] || exclRef_[i]) continue;
        if (absDiff(cur.cellRow(y)[c], ref.cellRow(y)[c]) > tol) return false;
        ++visible;
      }
      if (visible > 0) return true;
      const int above0 = std::max(H / 2, H - 3 * botEdge);
      return fixed(above0, H - botEdge - above0);
    };
    const bool hasFixedEdge = rawAstray >= 6 && (fixed(0, edge) || fixed(H - edge, edge));
    const bool hasBothEdges = rawAstray >= 6 && fixed(0, topEdge) && botFixed();
    if (liveSteps_[size_t(c)] < kLivePanelUpdates && independent >= 6 && independent > scrolling &&
        (independent >= H / 4 || hasFixedEdge))
      ++liveSteps_[size_t(c)];
    ColMotion& m = colMotion_[size_t(c)];
    m.movedThisStep = false;
    m.restChanged = false;
    if (movedTex || (rawAstray == 0 && flatMove >= 16)) {
      ++m.move;
      if (m.movedLast) m.movedTwice = true;
      m.movedLast = true;
      m.movedThisStep = true;
      if (scrolling >= 6 && fixed(0, edge) && fixed(H - edge, edge) && fixedTex(0) && fixedTex(H - edge))
        m.edgeStayMidMove = true;
    } else if (rawAstray >= 6 && rawAstray > scrolling && (rawAstray >= H / 12 || hasFixedEdge)) {
      ++m.change;
      if (hasBothEdges) {
        ++m.fixedChange;
        m.topFixedChrome |= fixedChrome(0, topEdge);
        m.botFixedChrome |= fixedChrome(H - botEdge, botEdge);
      }
      m.movedLast = false;
    } else if ((stayTex >= 6 || (stayAll >= 6 && stayTex >= 3)) && stayTex > scrolling + rawAstray) {
      ++m.stay;
      if (midStayTex >= 6) ++m.midStay;
      if (fixed(0, topEdge) && fixed(H - botEdge, botEdge)) {
        m.topFixedChrome |= fixedChrome(0, topEdge);
        m.botFixedChrome |= fixedChrome(H - botEdge, botEdge);
      }
      m.movedLast = false;
    }
  }
  std::vector<uint8_t> weak(stay.size(), 0);
  for (size_t i = 0; i < stay.size(); ++i) {
    if (excl_[i] || ghost_[i]) {  // the excluded rectangle and a loose part learn nothing
      stayed_[i] = thinStayed_[i] = wandering_[i] = wanderingPage_[i] = wanderingEdge_[i] = 0;
      if (excl_[i]) everWandering_[i] = 0;
      wanderingMinPos_[i] = wanderingMaxPos_[i] = wanderingEdgePos_[i] = 0;
      continue;
    }
    const unsigned s = stay[i], m = move[i], x = astray[i];
    // A block that keeps changing at its own place while the page moves (an
    // animated advertisement in a column that sticks or a floating player) is
    // not the page either. Inside the confirmed scrolling page, an in-page
    // playing video (or stacked full-height video feed such as YouTube Shorts)
    // must never pin unless a stationary boundary against moving text proves a
    // fixed floating overlay (#1537, #2510).
    if (x >= 3 && m == 0 && s < x && (fixedOverlay[i] || boxedByPinned[i] || !blockOnDynPage(i))) {
      if (fixedOverlay[i] || boxedByPinned[i]) {
        wanderingPage_[i] = 0;
      } else if (wandering_[i] == 0) {
        wanderingPage_[i] = confirmedPage[i];
      } else {
        wanderingPage_[i] |= confirmedPage[i];
      }
      if (wandering_[i] == 0) {
        wanderingMinPos_[i] = std::min(lastPos_, newPos);
        wanderingMaxPos_[i] = std::max(lastPos_, newPos);
      } else {
        wanderingMinPos_[i] = std::min({wanderingMinPos_[i], lastPos_, newPos});
        wanderingMaxPos_[i] = std::max({wanderingMaxPos_[i], lastPos_, newPos});
      }
      wandering_[i] = uint8_t(std::min(255, wandering_[i] + 1));
      wanderingAt_[i] = frameSerial_ + 1;
      if (wandering_[i] >= 2 && !wanderingPage_[i]) everWandering_[i] = 1;
      const long long span = wanderingMaxPos_[i] - wanderingMinPos_[i];
      if (wandering_[i] >= 3 && (!wanderingPage_[i] || (compactWand[i] && span >= height_)) && !pinned_[i]) {
        pinned_[i] = 1;
        changed = true;
      }
    } else if (m >= 3 || (!fixedOverlay[i] && !boxedByPinned[i] && blockOnDynPage(i))) {
      wandering_[i] = wanderingPage_[i] = wanderingEdge_[i] = 0;
      wanderingMinPos_[i] = wanderingMaxPos_[i] = wanderingEdgePos_[i] = 0;
    }
    const unsigned all = s + stayFlat[i];
    if (all >= 3 && all >= 3 * m) {
      stationaryForComposition_[i] = 1;
      stayed_[i] = uint8_t(std::min(255, stayed_[i] + 1));
      // A block that stays only flat (the plain inside of a banner) pins
      // after twice the steps: two plain boxes of a page that meet at one
      // place by chance do so for a step or two, a banner for every step.
      const int need = s >= 3 ? opts_.pinAfterSteps : 2 * opts_.pinAfterSteps;
      if (stayed_[i] >= need && !pinned_[i]) {
        pinned_[i] = 1;
        changed = true;
      }
      if (s >= 3 && s >= 3 * m) stillNow_[i] = 1;
      else if (s >= 2 && s > m) stillNow_[i] = 1;
    } else if (m >= 3 && m >= 3 * all) {
      stayed_[i] = 0;
      if (pinned_[i]) {
        pinned_[i] = 0;
        picAt_[i] = 0;
        changed = true;
      }
    } else {
      // Stays count in consecutive moving steps: look-alike parts of a page
      // that happen to meet at one place now and then (rows only the frame
      // before can test, where that test lands on a header) never add up.
      if (!pinned_[i]) stayed_[i] = 0;
      if (s >= 2 && s > m) stillNow_[i] = 1;
    }
    // A block whose only votes are rows that stayed, however few (a header's
    // bottom border, one row under its plain inside): the page is always
    // where it moved, so it stood still in this pair, where it is the edge
    // of something pinned or still (below). Held back as it is, not grown
    // into a region.
    if (!stillNow_[i] && m == 0 && x == 0 && all >= 1) weak[i] = 1;
    // Count consecutive moving steps a 1-2 px horizontal rule stays put without
    // touching stayed_/pinned_, so alignment and close() stay unchanged (#3862).
    thinStayed_[i] = (s >= 1 && m == 0 && x == 0) ? uint8_t(std::min(255, int(thinStayed_[i]) + 1)) : 0;
  }
  if (changed) closeMask();
  // Promote stationary 1-2 px horizontal rules outside the viewport's top and
  // bottom edge rows once they hold for pinAfterSteps consecutive moving steps.
  weakHold_.assign(weak.size(), 0);
  for (size_t i = 0; i < weak.size(); ++i) {
    const int br = int(i) / C;
    if (br > 0 && br + 1 < blockRowCount_ && weak[i] && stay[i] >= 1 && thinStayed_[i] >= opts_.pinAfterSteps)
      weakHold_[i] = 1;
  }
  // Bridge interior gaps (up to 16 cells) along a confirmed thin rule where a
  // sticky heading one step away masked `stay`, keeping only unbroken still cells.
  const std::vector<uint8_t> holdCore = weakHold_;
  for (int br = 1; br + 1 < blockRowCount_; ++br) {
    for (int prev = -1, c = 0; c < C; ++c) {
      if (!holdCore[size_t(br) * C + size_t(c)]) continue;
      if (prev >= 0 && c - prev > 1 && c - prev - 1 <= 16) {
        bool ok = true;
        for (int k = prev + 1; k < c && ok; ++k) {
          const size_t idx = size_t(br) * C + size_t(k);
          bool stillTex = false;
          for (int y = br * R; !stillTex && y < std::min(H, (br + 1) * R); ++y)
            stillTex = cur.cellTexRow(y)[k] && ref.cellTexRow(y)[k] && absDiff(cur.cellRow(y)[k], ref.cellRow(y)[k]) <= tol / 8;
          ok = !excl_[idx] && !ghost_[idx] && move[idx] == 0 && astray[idx] == 0 && stillTex;
        }
        for (int k = prev + 1; ok && k < c; ++k) weak[size_t(br) * C + size_t(k)] = weakHold_[size_t(br) * C + size_t(k)] = 1;
      }
      prev = c;
    }
  }
  // Keep 1-cell horizontal neighbours (such as rounded card corners) that also
  // had a weak stationary vote beside a confirmed thin rule.
  for (size_t i = 0; i < weak.size(); ++i) {
    if (!weak[i] || weakHold_[i]) continue;
    const int br = int(i) / C, c = int(i) % C;
    if ((c > 0 && holdCore[i - 1]) || (c + 1 < C && holdCore[i + 1])) {
      weakHold_[i] = 1;
      continue;
    }
    const bool above = br > 0 && (closed_[i - size_t(C)] || stillNow_[i - size_t(C)]);
    const bool below = br + 1 < blockRowCount_ && (closed_[i + size_t(C)] || stillNow_[i + size_t(C)]);
    if (!above && !below) weak[i] = 0;
  }
  const PinVotes evidence{stay, stayFlat, move, astray, beyond, apart};
  learnGround(cur, ref, d, evidence);
  finishPinMask(cur, ref, d, evidence, weak);
  // Record textured page motion seen between two narrow pinned runs in the
  // same column while both are pinned, so finish()'s far-apart list grouping
  // skips floating overlays without splitting sticky sidebars that scrolled
  // into place or released ahead of a tall footer (#4484).
  std::vector<uint8_t> narrowPin(blocks, 0);
  for (int r = 0; r < blockRowCount_; ++r)
    for (int c = 0; c < C;) {
      if (!pinned_[size_t(r) * C + size_t(c)]) {
        ++c;
        continue;
      }
      int e = c;
      while (e < C && pinned_[size_t(r) * C + size_t(e)]) ++e;
      if ((e - c) * 3 < C)
        for (int k = c; k < e; ++k) narrowPin[size_t(r) * C + size_t(k)] = 1;
      c = e;
    }
  for (int c = 0; c < C; ++c) {
    int firstPin = blockRowCount_, lastPin = -1;
    for (int r = 0; r < blockRowCount_; ++r)
      if (narrowPin[size_t(r) * C + size_t(c)]) {
        firstPin = std::min(firstPin, r);
        lastPin = r;
      }
    for (int r = firstPin + 1; r < lastPin; ++r) {
      const size_t idx = size_t(r) * C + size_t(c);
      if (excl_[idx] || ghost_[idx] || pinned_[idx] || closed_[idx]) continue;
      const unsigned all = stay[idx] + stayFlat[idx];
      if (move[idx] >= 3 && move[idx] >= 3 * (all + astray[idx])) pageMovedBetweenPinned_[idx] = 1;
    }
  }
}

// Observe in-place textured changes while the page stands still (NoMovement),
// right before last_ swaps to cur, so a live chat updating between wheel bursts
// is recorded directly without mistaking scroll-end footer motion for rest ticks (#3759).
void ScrollTracker::observeRestChange(const Signature& cur, const Signature& ref) {
  if (cur.cell == ref.cell || colMotion_.empty()) return;
  const int H = height_, C = cells_, R = opts_.blockRows;
  const unsigned tol = unsigned(opts_.cellTolerance);
  const unsigned bgCell = pageSwitched_ ? activeBgCell_ : pageCell_;
  const int topEdge = std::min(std::max(1, H / 12), 40);
  const int botEdge = std::min(std::max(1, H / 10), 64);
  std::vector<int> bandOfCell;
  if (hasDyn_) {
    bandOfCell.assign(static_cast<size_t>(C), -1);
    const int B = int(bandLo_.size()) - 1;
    for (int k = 0; k < B; ++k)
      for (int c = k == 0 ? 0 : bandLo_[size_t(k)]; c < (k == B - 1 ? C : bandLo_[size_t(k) + 1]); ++c)
        bandOfCell[size_t(c)] = k;
  }
  std::vector<int> changedTex(size_t(C), 0);
  std::vector<int> topVis(size_t(C), 0), botVis(size_t(C), 0), botAboveVis(size_t(C), 0);
  std::vector<uint8_t> topDiff(size_t(C), 0), botDiff(size_t(C), 0), botAboveDiff(size_t(C), 0);
  std::vector<uint8_t> topChrome(size_t(C), 0), botChrome(size_t(C), 0);
  const int botAbove0 = std::max(H / 2, H - 3 * botEdge);
  for (int y = 0; y < H; ++y) {
    const int br = std::min(y / R, blockRowCount_ - 1);
    const size_t rowBase = size_t(br) * C;
    const uint16_t* cc = cur.cellRow(y);
    const uint16_t* rc = ref.cellRow(y);
    const uint16_t* ct = cur.cellTexRow(y);
    const uint16_t* rt = ref.cellTexRow(y);
    const bool inTop = y < topEdge, inBot = y >= H - botEdge, inBotAbove = y >= botAbove0 && y < H - botEdge;
    const long long p = lastPos_ + y;
    const bool hasRow = hasDyn_ && store_->has(p);
    for (int c = 0; c < C; ++c) {
      const size_t i = rowBase + size_t(c);
      if (excl_[i] || exclRef_[i]) continue;
      const bool diff = absDiff(cc[c], rc[c]) > tol;
      if (inTop) {
        ++topVis[size_t(c)];
        topDiff[size_t(c)] |= uint8_t(diff);
        if (!ghost_[i] && (ct[c] || absDiff(cc[c], bgCell) > tol)) topChrome[size_t(c)] = 1;
      }
      if (inBot) {
        ++botVis[size_t(c)];
        botDiff[size_t(c)] |= uint8_t(diff);
        if (!ghost_[i] && (ct[c] || absDiff(cc[c], bgCell) > tol)) botChrome[size_t(c)] = 1;
      }
      if (inBotAbove) {
        ++botAboveVis[size_t(c)];
        botAboveDiff[size_t(c)] |= uint8_t(diff);
      }
      if (ghost_[i] || (!ct[c] && !rt[c])) continue;
      if (diff && (!hasRow || bandOfCell[size_t(c)] < 0 || !store_->isDyn(p, bandOfCell[size_t(c)])))
        ++changedTex[size_t(c)];
    }
  }
  for (int c = 0; c < C; ++c) {
    const int ch = changedTex[size_t(c)];
    if (ch < 6) continue;
    const bool botOk = botVis[size_t(c)] > 0 ? !botDiff[size_t(c)]
                                             : (botAboveVis[size_t(c)] > 0 && !botAboveDiff[size_t(c)]);
    const bool bothEdges = topVis[size_t(c)] > 0 && !topDiff[size_t(c)] && botOk;
    if (ch < H / 12 && !bothEdges) continue;
    ColMotion& m = colMotion_[size_t(c)];
    if (bothEdges) {
      m.topFixedChrome |= topChrome[size_t(c)] != 0;
      m.botFixedChrome |= botChrome[size_t(c)] != 0;
    }
    if (!m.restChanged) {
      ++m.change;
      if (bothEdges) ++m.fixedChange;
      m.restChanged = true;
    }
  }
}

}  // namespace putgd::scroll

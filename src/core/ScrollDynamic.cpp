// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollScores.h"
#include "ScrollStore.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace putgd::scroll {

// Records page bands that keep changing between consecutive frames while the
// rest of the frame agrees (#1537: a playing video, an animated banner).
// Returns true when at least one new page band becomes dynamic.
bool ScrollTracker::observeDynamic(const Signature& cur, const Signature& other, long long curPos, long long otherPos,
                                   const std::vector<Candidate>* cands, int pick, bool verifyAgreement) {
  // Two observed changes at a page band mark it dynamic (or one change between
  // other and cur when both already disagree with what store_ saved: three
  // distinct pictures of the same page band).
  constexpr int kDynHits = 2;
  constexpr int kDynTileRows = 3;
  const long long dpLL = curPos - otherPos;
  if (std::llabs(dpLL) >= height_) return false;
  const int dp = int(dpLL);
  const int H = cur.h, B = cur.bands, R = opts_.blockRows;
  const int y0 = std::max(0, -dp), y1 = std::min(H, H - dp);
  if (y1 - y0 < sliverRows(opts_, H)) return false;

  const unsigned bTol = unsigned(bandTol_), cTol = unsigned(opts_.cellTolerance);
  const int tileRows = (H + kTileRows - 1) / kTileRows;
  const size_t tiles = size_t(tileRows) * size_t(B);
  std::vector<uint16_t> tileChanged(tiles, 0), tileAgreed(tiles, 0), tileInf(tiles, 0);
  std::vector<uint16_t> tileCellA(tiles, 0), tileCellI(tiles, 0);
  // Per row and band: 1 where the page changed, 2 where its text agrees.
  std::vector<uint8_t> rowChanged(size_t(H) * size_t(B), 0);
  int agreeRows = 0;

  // At rest (dp == 0) with verifyAgreement: require that the agreeing pixels in
  // the last placed frame were themselves proved to move with the page on that
  // placement (`proofAt_ == frameSerial_`, with `frameSerial_ >= 2`). Checking
  // `!= 0` is not enough because late sticky chrome can appear over screen
  // blocks that showed the page on an earlier step (#1537).
  const int C = cells_;
  // On moving steps (dp != 0), a side column that has never shown page motion
  // while holding interior pinned and wandering blocks (not full-width
  // top/bottom bars, and not a static sidebar) is a fixed changing column such
  // as a sticky slideshow: never mark its page rows dynamic so it cannot paint
  // over already-saved rows (#3658).
  std::vector<uint8_t> skipBand(size_t(B), 0), pinSideBand(size_t(B), 0);
  std::vector<uint8_t> stillBand, wandBand;
  if (dp != 0 && blockRowCount_ > 0) {
    stillBand.assign(size_t(blockRowCount_) * size_t(B), 0);
    wandBand.assign(size_t(blockRowCount_) * size_t(B), 0);
    std::vector<uint8_t> wideBarRow(size_t(blockRowCount_), 0);
    for (int rr = 0; rr < blockRowCount_; ++rr) {
      int pinC = 0;
      for (int c = 0; c < C; ++c) pinC += pinned_[size_t(rr) * size_t(C) + size_t(c)] != 0;
      if (pinC * 3 >= 2 * C) wideBarRow[size_t(rr)] = 1;
    }
    const bool hasStill = !stillNow_.empty();
    const bool hasWand = !wandering_.empty();
    for (int k = 0; k < B; ++k) {
      const int c0 = cur.bandLo[size_t(k)], c1 = cur.bandLo[size_t(k) + 1], bw = c1 - c0;
      int moved = 0, sidePin = 0, sideWand = 0;
      for (int rr = 0; rr < blockRowCount_; ++rr) {
        const size_t rbase = size_t(rr) * size_t(C);
        int stillC = 0;
        bool wandC = false;
        for (int c = c0; c < c1; ++c) {
          const size_t bi = rbase + size_t(c);
          moved += pageMoved_[bi] != 0;
          if (!wideBarRow[size_t(rr)]) {
            sidePin += pinned_[bi] != 0;
            sideWand += wandering_[bi] != 0 || everWandering_[bi] != 0;
          }
          if (hasStill) stillC += stillNow_[bi] != 0;
          if (hasWand && wandering_[bi] != 0) wandC = true;
        }
        if (2 * stillC >= bw) stillBand[size_t(rr) * size_t(B) + size_t(k)] = 1;
        if (wandC) wandBand[size_t(rr) * size_t(B) + size_t(k)] = 1;
      }
      if (sidePin >= bw) pinSideBand[size_t(k)] = 1;
      if (moved <= 1 && sidePin >= 2 * bw && sideWand >= bw) skipBand[size_t(k)] = 1;
    }
  }
  const auto bandAlreadySaved = [&](long long p, int k) {
    if (!store_->has(p)) return false;
    const int c0 = cur.bandLo[size_t(k)], c1 = cur.bandLo[size_t(k) + 1];
    int saved = 0;
    for (int c = c0; c < c1; ++c) saved += store_->level(p, c) >= 2 || store_->lead(p, c) >= 2;
    return 2 * saved >= (c1 - c0);
  };
  bool useProof = false;
  if (dp == 0 && verifyAgreement) {
    if (frameSerial_ < 2) return false;
    for (uint32_t at : proofAt_)
      if (at == frameSerial_) {
        useProof = true;
        break;
      }
    if (!useProof) return false;
  }
  const auto bandInPageArea = [&](int brow, int k) {
    if (!useProof) return true;
    const uint32_t* pr = &proofAt_[size_t(brow) * size_t(C)];
    for (int c = cur.bandLo[size_t(k)]; c < cur.bandLo[size_t(k) + 1]; ++c)
      if (pr[c] == frameSerial_) return true;
    return false;
  };

  auto otherLayerTile = [&](size_t t) {
    if (!cands) return false;
    for (size_t i = 0; i < cands->size(); ++i) {
      if (int(i) == pick || !(*cands)[i].accepted) continue;
      if (t < (*cands)[i].moving.size() && (*cands)[i].moving[t] == 1) return true;
    }
    return false;
  };

  for (int y = y0; y < y1; ++y) {
    const int yo = y + dp;
    const long long p = curPos + y;
    const int brow = std::min(y / R, blockRowCount_ - 1);
    const int boref = std::min(yo / R, blockRowCount_ - 1);
    const uint16_t* pa = &bandPinned16_[size_t(brow) * B];
    const uint16_t* pb = &bandPinned16_[size_t(boref) * B];
    const uint16_t* ba = cur.bandRow(y);
    const uint16_t* bb = other.bandRow(yo);
    const uint16_t* bs = other.bandRow(y);
    const uint16_t* ta = cur.bandTexRow(y);
    const uint16_t* tb = other.bandTexRow(yo);
    const uint16_t* ca = cur.cellRow(y);
    const uint16_t* cb = other.cellRow(yo);
    const uint16_t* cta = cur.cellTexRow(y);
    const uint16_t* ctb = other.cellTexRow(yo);
    const size_t tileBase = size_t(y / kTileRows) * size_t(B);
    const uint8_t* sd = store_->has(p) ? store_->dynRow(p) : nullptr;
    int rowAg = 0;
    for (int k = 0; k < B; ++k) {
      if (pa[k] || pb[k] || skipBand[size_t(k)] || (sd && sd[k])) continue;
      const bool tex = (ta[k] | tb[k]) != 0;
      const bool bandOk = absDiff(ba[k], bb[k]) <= bTol;
      if (!tex && bandOk) continue;
      if (dp != 0 && absDiff(ba[k], bs[k]) <= bTol) continue;
      if (!stillBand.empty() &&
          (stillBand[size_t(brow) * size_t(B) + size_t(k)] || stillBand[size_t(boref) * size_t(B) + size_t(k)]) &&
          bandAlreadySaved(p, k))
        continue;
      const size_t t = tileBase + size_t(k);
      if (tex && bandOk && !verifyAgreement) {
        ++tileInf[t];
        ++tileAgreed[t];
        ++rowAg;
        rowChanged[size_t(y) * size_t(B) + size_t(k)] = 2;
        continue;
      }
      unsigned cellA = 0, cellI = 0, allC = 0, allDiff = 0;
      for (int c = cur.bandLo[size_t(k)]; c < cur.bandLo[size_t(k) + 1]; ++c) {
        const bool ok = absDiff(ca[c], cb[c]) <= cTol;
        ++allC;
        allDiff += !ok;
        if (!(cta[c] | ctb[c])) continue;
        ++cellI;
        cellA += ok;
      }
      if (tex) {
        ++tileInf[t];
        tileCellA[t] = uint16_t(tileCellA[t] + cellA);
        tileCellI[t] = uint16_t(tileCellI[t] + cellI);
      }
      const bool cellsChanged = (cellI > 0 && 2 * (cellI - cellA) >= cellI) || (allC > 0 && 2 * allDiff >= allC);
      if (tex && bandOk && !cellsChanged) {
        if (bandInPageArea(brow, k)) {
          ++tileAgreed[t];
          ++rowAg;
          rowChanged[size_t(y) * size_t(B) + size_t(k)] = 2;
        }
      } else if ((!bandOk || (verifyAgreement && tex)) && cellsChanged) {
        ++tileChanged[t];
        rowChanged[size_t(y) * size_t(B) + size_t(k)] = 1;
      }
    }
    agreeRows += rowAg >= 2;
  }

  bool allowFastStoreDiff = true;
  if (verifyAgreement) {
    int agreedTiles = 0, shownTiles = 0;
    unsigned ka = 0, ki = 0, caSum = 0, ciSum = 0;
    for (size_t t = 0; t < tiles; ++t) {
      if (tileInf[t] < 2 && tileChanged[t] < kDynTileRows) continue;
      ++shownTiles;
      if (tileInf[t] >= 2 && 2 * tileAgreed[t] >= tileInf[t]) {
        ++agreedTiles;
        ka += tileAgreed[t];
        ki += tileInf[t];
        caSum += tileCellA[t];
        ciSum += tileCellI[t];
      }
    }
    if (agreeRows < opts_.minEvidenceRows || shownTiles == 0) return false;
    const double area = double(agreedTiles) / shownTiles;
    const double bandsKept = ki ? double(ka) / ki : 0.0;
    const double cellsKept = ciSum ? double(caSum) / ciSum : 0.0;
    const double minCells = dp == 0 ? opts_.recoverCells : 0.80;
    // A full-card playing video (Shorts / TikTok / Reels) can cover 80-90% of
    // the moving viewport while its static captions, borders and UI agree
    // strongly across consecutive frames (#2510).
    const double minArea =
        (bandsKept >= 0.90 && cellsKept >= (dp == 0 ? opts_.recoverCells : 0.85))
            ? std::min(opts_.minArea, dp == 0 ? 0.08 : 0.10)
            : opts_.minArea;
    if (area < minArea || bandsKept < opts_.acceptBands || cellsKept < minCells) return false;
    allowFastStoreDiff = area >= opts_.minArea;
  }

  watchVeils(rowChanged, curPos, dp);
  const int retTop = std::max(returningTopBarRows(cur, curPos), returningTopBarRows(other, otherPos));
  bool anyMarked = false;
  std::vector<uint8_t> hitDone(size_t(H) * size_t(B), 0);
  const auto count = [&](long long p, int k, int step) {
    if (!store_->has(p) || store_->isDyn(p, k)) return;
    uint8_t& hits = store_->dynHitsRow(p)[k];
    hits = uint8_t(std::min(255, int(hits) + step));
    if (hits >= kDynHits) anyMarked |= store_->markDyn(p, k);
  };
  const auto recordHit = [&](int y, int k) {
    const size_t idx = size_t(y) * size_t(B) + size_t(k);
    if (hitDone[idx] || rowChanged[idx] != 1) return;
    hitDone[idx] = 1;
    const long long p = curPos + y;
    if (!store_->has(p) || store_->isDyn(p, k)) return;
    if (retTop > 0 && std::min(y, y + dp) < retTop && bandAlreadySaved(p, k)) return;
    const Veiled veiled = underVeil(k, std::min(y, y + dp), std::max(y, y + dp));
    if (veiled == Veiled::Yes && bandAlreadySaved(p, k)) return;
    const int brow = std::min(y / R, blockRowCount_ - 1);
    const int boref = std::min((y + dp) / R, blockRowCount_ - 1);
    const bool wandHere = !wandBand.empty() && pinSideBand[size_t(k)] &&
                          (wandBand[size_t(brow) * size_t(B) + size_t(k)] ||
                           wandBand[size_t(boref) * size_t(B) + size_t(k)]);
    const bool storeDiff = allowFastStoreDiff && !wandHere && store_->validRow(p)[k] &&
                           absDiff(cur.bandRow(y)[k], store_->bandRow(p)[k]) > bTol &&
                           absDiff(other.bandRow(y + dp)[k], store_->bandRow(p)[k]) > bTol;
    const int step = storeDiff ? kDynHits : 1;
    if (veiled == Veiled::Perhaps && bandAlreadySaved(p, k)) {
      const Bar& top = bars_[size_t(k) * 2];
      heldHits_[{p, k, !(top.hi > 0 && !top.sure && std::min(y, y + dp) < top.hi)}] += step;
      return;
    }
    count(p, k, step);
  };
  // What waited until a bar was told from the page.
  std::erase_if(heldHits_, [&](const auto& held) {
    const auto& [p, k, atFoot] = held.first;
    const Bar& bar = bars_[size_t(k) * 2 + size_t(atFoot)];
    if (p < curPos - H || p >= curPos + 2 * H) return true;
    if (bar.hi > 0) return bar.sure;
    count(p, k, held.second);
    return true;
  });
  for (int tr = y0 / kTileRows; tr <= (y1 - 1) / kTileRows; ++tr) {
    const int rStart = std::max(y0, tr * kTileRows);
    const int rEnd = std::min(y1, (tr + 1) * kTileRows);
    for (int k = 0; k < B; ++k) {
      const size_t t = size_t(tr) * size_t(B) + size_t(k);
      if (tileChanged[t] < kDynTileRows || tileChanged[t] <= tileAgreed[t] || otherLayerTile(t)) continue;
      for (int y = rStart; y < rEnd; ++y)
        if (rowChanged[size_t(y) * size_t(B) + size_t(k)] == 1) recordHit(y, k);
      // Extend across the tile boundary while contiguous changed rows belong
      // to the same video whose top/bottom edge falls mid-tile (#1537).
      for (int y = rStart - 1; y >= std::max(y0, rStart - kTileRows); --y) {
        if (rowChanged[size_t(y) * size_t(B) + size_t(k)] != 1) break;
        if (otherLayerTile(size_t(y / kTileRows) * size_t(B) + size_t(k))) break;
        recordHit(y, k);
      }
      for (int y = rEnd; y < std::min(y1, rEnd + kTileRows); ++y) {
        if (rowChanged[size_t(y) * size_t(B) + size_t(k)] != 1) break;
        if (otherLayerTile(size_t(y / kTileRows) * size_t(B) + size_t(k))) break;
        recordHit(y, k);
      }
    }
  }
  hasDyn_ |= anyMarked;
  return anyMarked;
}

// Writes each dynamic page region (a playing video, an animated banner) from
// a single placed frame so its pixels are never mixed across frames (#1537).
// When a placed frame shows strictly more unblocked rows of a dynamic region
// than any earlier snapshot, it replaces the region's pixels cleanly; when a
// dynamic region is taller than the viewport, later frames only fill rows not
// yet written.
void ScrollTracker::snapshotDynamic(const FrameView& frame, long long pos, const Signature& cur, const Signature& ref,
                                    int d) {
  if (!hasDyn_ || !store_) return;
  const int H = height_, B = int(bandLo_.size()) - 1, P = opts_.cellPx;
  const int words = store_->words;
  const long long winLo = std::max({allowLo_, top_, pos - H});
  const long long winHi = std::min({allowHi_, bottom_, pos + 2LL * H});
  if (winHi <= winLo) return;
  const int nRows = int(winHi - winLo);
  // Close small vertical gaps (<= 16 rows) within a dynamic band so a single
  // momentarily matching row inside a video stays part of the same component.
  for (int k = 0; k < B; ++k) {
    int lastDyn = -1;
    for (int r = 0; r < nRows; ++r) {
      const long long p = winLo + r;
      if (!store_->has(p) || !store_->isDyn(p, k)) continue;
      if (lastDyn >= 0 && r - lastDyn > 1 && r - lastDyn - 1 <= 16)
        for (int g = lastDyn + 1; g < r; ++g) store_->markDyn(winLo + g, k);
      lastDyn = r;
    }
  }
  std::vector<uint8_t> seen(size_t(nRows) * size_t(B), 0);
  std::vector<std::pair<int, int>> stack;
  std::vector<uint64_t> blocked;
  std::vector<uint64_t> area;
  bool haveBlocked = false;
  bool haveArea = false;
  int pageRow0 = 0, pageRow1 = blockRowCount_ - 1;
  while (pageRow0 < blockRowCount_ && !pageRows_[size_t(pageRow0)]) ++pageRow0;
  while (pageRow1 >= 0 && !pageRows_[size_t(pageRow1)]) --pageRow1;
  const bool havePageBand = pageRow0 <= pageRow1;
  for (int r0 = 0; r0 < nRows; ++r0) {
    const long long pr0 = winLo + r0;
    if (!store_->has(pr0)) continue;
    for (int k0 = 0; k0 < B; ++k0) {
      const size_t idx0 = size_t(r0) * size_t(B) + size_t(k0);
      if (seen[idx0] || !store_->isDyn(pr0, k0)) continue;
      int minR = r0, maxR = r0, minK = k0, maxK = k0;
      seen[idx0] = 1;
      stack.clear();
      stack.push_back({r0, k0});
      while (!stack.empty()) {
        const auto [r, k] = stack.back();
        stack.pop_back();
        minR = std::min(minR, r);
        maxR = std::max(maxR, r);
        minK = std::min(minK, k);
        maxK = std::max(maxK, k);
        const int nb[4][2] = {{r - 1, k}, {r + 1, k}, {r, k - 1}, {r, k + 1}};
        for (const auto& q : nb) {
          if (q[0] < 0 || q[0] >= nRows || q[1] < 0 || q[1] >= B) continue;
          const size_t ni = size_t(q[0]) * size_t(B) + size_t(q[1]);
          if (seen[ni]) continue;
          const long long np = winLo + q[0];
          if (!store_->has(np) || !store_->isDyn(np, q[1])) continue;
          seen[ni] = 1;
          stack.push_back({q[0], q[1]});
        }
      }
      const long long p0 = winLo + minR, p1 = winLo + maxR + 1;
      const long long c0 = std::max({p0, pos, allowLo_}), c1 = std::min({p1, pos + H, allowHi_});
      if (c1 <= c0) continue;
      if (!haveBlocked) {
        compositionBlockedWords(blocked, cur);
        pageArea(area);
        for (uint64_t w : area)
          if (w) {
            haveArea = true;
            break;
          }
        haveBlocked = true;
      }
      const int C = cells_;
      const auto chromeBlocked = [&](int brow, int c) {
        if (!havePageBand) return false;
        if (brow < pageRow0 || brow > pageRow1) return true;
        if ((pageRow0 > 0 && brow == pageRow0) || (pageRow1 < blockRowCount_ - 1 && brow == pageRow1)) {
          if (haveArea && !((area[size_t(brow) * size_t(words) + size_t(c >> 6)] >> (c & 63)) & 1ull)) return true;
        }
        return false;
      };
      const int bandColLo = bandLo_[size_t(minK)], bandColHi = bandLo_[size_t(maxK + 1)];
      const int writeLo = minK == 0 ? 0 : bandColLo;
      const int writeHi = maxK == B - 1 ? C : bandColHi;
      // Score each candidate frame by the exact number of unblocked cells it
      // can write across [writeLo, writeHi) over the confirmed dynamic rows
      // [p0, p1), so clearing an exclusion in an outer margin or widening the
      // dynamic region replaces an earlier partial snapshot without letting a
      // permanently pinned scrollbar zero out the score (#1537).
      const int retBr = returningTopRows_ > 0
                            ? std::min(blockRowCount_, (returningTopRows_ + opts_.blockRows - 1) / opts_.blockRows)
                            : 0;
      long long frameCovered = 0;
      for (long long p = c0; p < c1; ++p) {
        const int y = int(p - pos);
        const int brow = std::min(y / opts_.blockRows, blockRowCount_ - 1);
        if (brow < retBr) continue;
        const uint64_t* blk = &blocked[size_t(brow) * size_t(words)];
        for (int c = writeLo; c < writeHi; ++c)
          if (!((blk[c >> 6] >> (c & 63)) & 1ull) && !chromeBlocked(brow, c)) ++frameCovered;
      }
      // Also consider the retained topmost (`topCopy_`) and bottommost
      // (`bottomCopy_`) frames over the confirmed dynamic rows [p0, p1) so a
      // video that started leaving the top or bottom of the viewport before
      // being marked dynamic is still written cleanly from one frame (#1537).
      const auto scoreCopy = [&](const FrameCopy& copy, long long r0, long long r1) {
        long long cov = 0;
        for (long long p = r0; p < r1; ++p) {
          const int y = int(p - copy.pos);
          const int brow = std::min(y / opts_.blockRows, blockRowCount_ - 1);
          for (int c = writeLo; c < writeHi; ++c) {
            const size_t bi = size_t(brow) * size_t(C) + size_t(c);
            if (copy.tag[bi] == copy.serial && !closed_[bi] && !excl_[bi] && !ghost_[bi] && !chromeBlocked(brow, c)) ++cov;
          }
        }
        return cov;
      };
      long long topCovered = 0, botCovered = 0;
      long long tc0 = 0, tc1 = 0, bc0 = 0, bc1 = 0;
      if (!topCopy_.tag.empty() && topCopy_.pos < pos) {
        tc0 = std::max({p0, topCopy_.pos, allowLo_});
        tc1 = std::min({p1, topCopy_.pos + H, allowHi_});
        if (tc1 > tc0) topCovered = scoreCopy(topCopy_, tc0, tc1);
      }
      if (!bottomCopy_.tag.empty() && bottomCopy_.pos > pos) {
        bc0 = std::max({p0, bottomCopy_.pos, allowLo_});
        bc1 = std::min({p1, bottomCopy_.pos + H, allowHi_});
        if (bc1 > bc0) botCovered = scoreCopy(bottomCopy_, bc0, bc1);
      }
      const FrameCopy* chosenCopy = nullptr;
      long long unblockedCells = frameCovered;
      long long w0 = c0, w1 = c1;
      if (topCovered > 0 && topCovered >= unblockedCells) {
        chosenCopy = &topCopy_;
        unblockedCells = topCovered;
        w0 = tc0;
        w1 = tc1;
      }
      if (botCovered > 0 && botCovered >= unblockedCells && (!chosenCopy || botCovered > unblockedCells)) {
        chosenCopy = &bottomCopy_;
        unblockedCells = botCovered;
        w0 = bc0;
        w1 = bc1;
      }
      if (unblockedCells <= 0) continue;
      long long prevBest = 0;
      DynSnap* prevSnap = nullptr;
      for (DynSnap& s : dynSnaps_)
        if (s.p0 < p1 && s.p1 > p0 && s.k0 <= maxK && s.k1 >= minK) {
          if (s.coveredCells > prevBest) {
            prevBest = s.coveredCells;
            prevSnap = &s;
          }
        }
      bool replace = unblockedCells > prevBest;
      // If a transient change (e.g. a lazy-loaded image fading in or a hover
      // popup dismissing) stops changing across 2 consecutive placed frames at
      // full coverage and differs from the saved snapshot, replace the saved
      // snapshot with the newly settled frame (#1537).
      if (!replace && prevSnap && !prevSnap->bands.empty() && d != 0 && frameCovered == prevBest && frameCovered > 0) {
        const int bTol = bandTol_;
        const int prevW = prevSnap->k1 - prevSnap->k0 + 1;
        int agreed = 0, total = 0, snapAgreed = 0, snapTotal = 0;
        for (long long p = c0; p < c1; ++p) {
          const int y = int(p - pos);
          const int oy = y + d;
          if (oy < 0 || oy >= H) continue;
          const uint16_t* ba = cur.bandRow(y);
          const uint16_t* bb = ref.bandRow(oy);
          const uint16_t* sb = (p >= prevSnap->p0 && p < prevSnap->p1)
                                   ? &prevSnap->bands[size_t(p - prevSnap->p0) * size_t(prevW)]
                                   : nullptr;
          for (int k = minK; k <= maxK; ++k) {
            ++total;
            if (absDiff(ba[k], bb[k]) <= unsigned(bTol)) ++agreed;
            if (sb && k >= prevSnap->k0 && k <= prevSnap->k1) {
              ++snapTotal;
              if (absDiff(ba[k], sb[k - prevSnap->k0]) <= unsigned(bTol)) ++snapAgreed;
            }
          }
        }
        const bool stable = total >= 8 && agreed * 100 >= total * 95;
        const bool differsFromSnap = snapTotal >= 8 && snapAgreed * 100 < snapTotal * 95;
        if (stable && differsFromSnap) {
          prevSnap->settledCount = uint8_t(std::min(255, int(prevSnap->settledCount) + 1));
          if (prevSnap->settledCount >= 2) {
            chosenCopy = nullptr;
            w0 = c0;
            w1 = c1;
            unblockedCells = frameCovered;
            replace = true;
          }
        } else {
          prevSnap->settledCount = 0;
        }
      }
      // When replacing from a retained copy (`topCopy_` / `bottomCopy_`), also
      // include contiguous boundary rows just outside [p0, p1) that were
      // already observed changing (`dynHits >= 1` across at least half the
      // dynamic bands) before scrolling off the viewport edge, stopping at any
      // static or zero-hit row and never locking them as verified (#1537).
      long long extW0 = w0, extW1 = w1;
      if (replace && chosenCopy) {
        const auto rowIsStatic = [&](long long p) {
          if (!store_->has(p)) return true;
          const size_t at = size_t(p - store_->origin) * size_t(words);
          const uint8_t* votes = &store_->plainVotes[size_t(p - store_->origin) * size_t(C)];
          int verCells = 0, plainConfirmed = 0;
          for (int c = bandColLo; c < bandColHi; ++c) {
            if ((store_->ver[at + size_t(c >> 6)] >> (c & 63)) & 1ull) ++verCells;
            if ((votes[c] & 0x7F) >= 2) ++plainConfirmed;
          }
          return verCells * 4 >= (bandColHi - bandColLo) || plainConfirmed * 2 >= (bandColHi - bandColLo);
        };
        const auto rowDynHits = [&](long long p) {
          const uint8_t* dh = store_->dynHitsRow(p);
          int hitBands = 0;
          for (int k = minK; k <= maxK; ++k) hitBands += dh[k] > 0;
          return hitBands;
        };
        if (chosenCopy == &topCopy_ && p0 <= pos + 8 && w0 > topCopy_.pos) {
          const long long limit = std::max({topCopy_.pos, allowLo_, p0 - 64});
          for (long long p = w0 - 1; p >= limit && !rowIsStatic(p); --p) {
            const int hits = rowDynHits(p);
            if (hits == 0) break;
            if (hits * 2 >= (maxK - minK + 1)) extW0 = p;
          }
        } else if (chosenCopy == &bottomCopy_ && p1 >= pos + H - 8 && w1 < bottomCopy_.pos + H) {
          const long long limit = std::min({bottomCopy_.pos + H, allowHi_, p1 + 64});
          for (long long p = w1; p < limit && !rowIsStatic(p); ++p) {
            const int hits = rowDynHits(p);
            if (hits == 0) break;
            if (hits * 2 >= (maxK - minK + 1)) extW1 = p + 1;
          }
        }
      }
      const long long srcPos = chosenCopy ? chosenCopy->pos : pos;
      for (long long p = extW0; p < extW1; ++p) {
        if (!store_->has(p)) continue;
        const bool confirmedRow = p >= p0 && p < p1;
        const int y = int(p - srcPos);
        const int brow = std::min(y / opts_.blockRows, blockRowCount_ - 1);
        const uint64_t* blk = &blocked[size_t(brow) * size_t(words)];
        const size_t at = size_t(p - store_->origin) * size_t(words);
        const uint8_t* row = chosenCopy ? &chosenCopy->px[size_t(y) * size_t(width_) * 4] : frame.row(y);
        int spanStart = -1;
        const auto flushSpan = [&](int endC) {
          if (spanStart < 0) return;
          const int x0 = spanStart * P, x1 = std::min(width_, endC * P);
          canvas_.writeSpan(p, x0, x1, row + size_t(x0) * 4);
          spanStart = -1;
        };
        for (int c = writeLo; c < writeHi; ++c) {
          const int w = c >> 6;
          const uint64_t bit = 1ull << (c & 63);
          const size_t bi = size_t(brow) * size_t(C) + size_t(c);
          const bool cellBlocked =
              chromeBlocked(brow, c) ||
              (chosenCopy ? (chosenCopy->tag[bi] != chosenCopy->serial || closed_[bi] || excl_[bi] || ghost_[bi])
                          : (brow < retBr || (blk[w] & bit) != 0));
          const bool skip = cellBlocked || (!replace && (store_->prov[at + size_t(w)] & bit) != 0);
          if (skip) {
            flushSpan(c);
            continue;
          }
          store_->prov[at + size_t(w)] |= bit;
          if (confirmedRow)
            store_->ver[at + size_t(w)] |= bit;
          else
            store_->ver[at + size_t(w)] &= ~bit;
          if (spanStart < 0) spanStart = c;
        }
        flushSpan(writeHi);
      }
      if (replace) {
        std::vector<uint16_t> snapBands;
        const bool haveCopyBands = chosenCopy && chosenCopy->bands.size() == size_t(H) * size_t(B);
        if ((!chosenCopy || haveCopyBands) && w1 > w0) {
          const int bandW = maxK - minK + 1;
          snapBands.resize(size_t(w1 - w0) * size_t(bandW));
          for (long long p = w0; p < w1; ++p) {
            const int y = int(p - srcPos);
            const uint16_t* ba = chosenCopy ? &chosenCopy->bands[size_t(y) * size_t(B)] : cur.bandRow(y);
            std::memcpy(&snapBands[size_t(p - w0) * size_t(bandW)], ba + minK, size_t(bandW) * sizeof(uint16_t));
          }
        }
        std::erase_if(dynSnaps_, [&](const DynSnap& s) {
          return s.p0 < p1 && s.p1 > p0 && s.k0 <= maxK && s.k1 >= minK;
        });
        dynSnaps_.push_back({w0, w1, minK, maxK, unblockedCells, 0, std::move(snapBands)});
      }
    }
  }
}

}  // namespace putgd::scroll

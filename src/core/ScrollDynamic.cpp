// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollScores.h"
#include "ScrollStore.h"

#include <algorithm>
#include <cstdlib>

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

}  // namespace putgd::scroll

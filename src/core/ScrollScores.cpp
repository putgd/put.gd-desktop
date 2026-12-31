// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollScores.h"
#include "ScrollStore.h"

#include <algorithm>

namespace putgd::scroll {

namespace {

// out = 1 where the lane votes: not pinned, and not where it was.
void inclusion(const uint16_t* a, const uint16_t* b, const uint16_t* pin, int n, unsigned tol, uint16_t* out) {
  int k = 0;
#if defined(__SSE2__)
  const __m128i t = _mm_set1_epi16(short(tol)), one = _mm_set1_epi16(1);
  for (; k + 8 <= n; k += 8) {
    const __m128i still = _mm_and_si128(le(absd(ld(a + k), ld(b + k)), t), one);
    st(out + k, _mm_andnot_si128(_mm_or_si128(still, ld(pin + k)), one));
  }
#endif
  for (; k < n; ++k) out[k] = uint16_t(!pin[k] && absDiff(a[k], b[k]) > tol);
}

// accA += agreeing lanes, accI += informative lanes (textured on either side,
// voting on both); returns the agreeing lanes.
unsigned accumulate(const uint16_t* a, const uint16_t* b, const uint16_t* ta, const uint16_t* tb, const uint16_t* ia,
                    const uint16_t* ib, int n, unsigned tol, uint16_t* accA, uint16_t* accI) {
  unsigned total = 0;
  int k = 0;
#if defined(__SSE2__)
  const __m128i t = _mm_set1_epi16(short(tol));
  __m128i sum = _mm_setzero_si128();
  for (; k + 8 <= n; k += 8) {
    const __m128i use = _mm_and_si128(_mm_and_si128(_mm_or_si128(ld(ta + k), ld(tb + k)), ld(ia + k)), ld(ib + k));
    const __m128i ok = _mm_and_si128(use, le(absd(ld(a + k), ld(b + k)), t));
    st(accA + k, _mm_add_epi16(ld(accA + k), ok));
    st(accI + k, _mm_add_epi16(ld(accI + k), use));
    sum = _mm_add_epi16(sum, ok);
  }
  total = hsum(sum);
#endif
  for (; k < n; ++k) {
    const unsigned use = unsigned(ta[k] | tb[k]) & ia[k] & ib[k];
    const unsigned ok = use & unsigned(absDiff(a[k], b[k]) <= tol);
    accA[k] = uint16_t(accA[k] + ok);
    accI[k] = uint16_t(accI[k] + use);
    total += ok;
  }
  return total;
}

// Cells that show something outside what is pinned (open), and those of
// them strictly where they were and showing something there too (a blank
// cell beside a line of text counts as showing something; over a blank part
// of the frame before it, it is not a sign that anything stood still).
void strictStill(const uint16_t* a, const uint16_t* b, const uint16_t* tex, const uint16_t* texB, const uint16_t* pin, int n,
                 unsigned strict, uint16_t* open, uint16_t* still, uint16_t* openSum, uint16_t* stillSum) {
  int k = 0;
#if defined(__SSE2__)
  const __m128i t = _mm_set1_epi16(short(strict)), one = _mm_set1_epi16(1);
  for (; k + 8 <= n; k += 8) {
    const __m128i o = _mm_andnot_si128(ld(pin + k), ld(tex + k));
    const __m128i s = _mm_and_si128(_mm_and_si128(o, ld(texB + k)), _mm_and_si128(le(absd(ld(a + k), ld(b + k)), t), one));
    st(open + k, o);
    st(still + k, s);
    st(openSum + k, _mm_add_epi16(ld(openSum + k), o));
    st(stillSum + k, _mm_add_epi16(ld(stillSum + k), s));
  }
#endif
  for (; k < n; ++k) {
    open[k] = uint16_t(tex[k] & !pin[k]);
    still[k] = uint16_t(open[k] & texB[k] & (absDiff(a[k], b[k]) <= strict));
    openSum[k] = uint16_t(openSum[k] + open[k]);
    stillSum[k] = uint16_t(stillSum[k] + still[k]);
  }
}

}  // namespace

// The incoming frame's lanes that do not vote, at band and at cell level:
// pinned blocks, and whatever stood still since the reference frame (a
// pinned part not yet learned, the flat inside of a header lying over text
// the page moved under it, or a coincidence). The same for the reference
// frame's rows, since the mask is in the frame's coordinates. Called only
// for a frame that moved: a frame that did not is all still.
void ScrollTracker::computeExcluded(const Signature& cur, const Signature& ref, long long refPos) {
  const int B = cur.bands, C = cur.cells, H = cur.h;
  for (std::vector<uint8_t>& rows : front_) rows.clear();
  bandIncl_.resize(size_t(H) * B);
  cellIncl_.resize(size_t(H) * C);
  texturedRows_.assign(size_t(H) + 1, 0);
  std::vector<uint16_t> openRow(static_cast<size_t>(C)), stillRow(static_cast<size_t>(C)),
      openSum(static_cast<size_t>(C), 0), stillSum(static_cast<size_t>(C), 0);
  texTile_.assign(size_t((H + kTileRows - 1) / kTileRows) * B, 0);
  stillTile_.assign(texTile_.size(), 0);
  texCellTile_.assign(texTile_.size(), 0);
  for (int y = 0; y < H; ++y) {
    const int brow = std::min(y / opts_.blockRows, blockRowCount_ - 1);
    const uint16_t* tex = cur.bandTexRow(y);
    const uint16_t* pin = &bandPinned16_[size_t(brow) * B];
    const long long pRef = refPos + y;
    const uint8_t* sd = store_->has(pRef) ? store_->dynRow(pRef) : nullptr;
    const unsigned textured = countAndNot(tex, pin, B);
    texturedRows_[size_t(y) + 1] = texturedRows_[size_t(y)] + (textured >= 2);
    uint16_t* tt = &texTile_[size_t(y / kTileRows) * B];
    for (int k = 0; k < B; ++k) tt[k] = uint16_t(tt[k] + (tex[k] & !pin[k] & !(sd && sd[k])));
    // Cells that stood still, strictly (what is pinned is drawn again the
    // same; lines of text that only look alike are not): per tile and band.
    // Per cell over the tile's rows, then per band once a tile row ends.
    strictStill(cur.cellRow(y), ref.cellRow(y), cur.cellTexRow(y), ref.cellTexRow(y), &closed16_[size_t(brow) * C], C,
                unsigned(opts_.cellTolerance) / 8, openRow.data(), stillRow.data(), openSum.data(), stillSum.data());
    if (sd)
      for (int k = 0; k < B; ++k)
        if (sd[k])
          for (int c = cur.bandLo[size_t(k)]; c < cur.bandLo[size_t(k) + 1]; ++c) {
            openSum[size_t(c)] = uint16_t(openSum[size_t(c)] - openRow[size_t(c)]);
            stillSum[size_t(c)] = uint16_t(stillSum[size_t(c)] - stillRow[size_t(c)]);
          }
    if ((y + 1) % kTileRows == 0 || y + 1 == H) {
      uint16_t* ts = &stillTile_[size_t(y / kTileRows) * B];
      uint16_t* tc = &texCellTile_[size_t(y / kTileRows) * B];
      for (int k = 0; k < B; ++k) {
        unsigned n = 0, t = 0;
        for (int c = cur.bandLo[k]; c < cur.bandLo[k + 1]; ++c) {
          t += openSum[size_t(c)];
          n += stillSum[size_t(c)];
        }
        ts[k] = uint16_t(n);
        tc[k] = uint16_t(t);
      }
      std::fill(openSum.begin(), openSum.end(), 0);
      std::fill(stillSum.begin(), stillSum.end(), 0);
    }
    inclusion(cur.cellRow(y), ref.cellRow(y), &closed16_[size_t(brow) * C], C, unsigned(opts_.cellTolerance),
              &cellIncl_[size_t(y) * C]);
    inclusion(cur.bandRow(y), ref.bandRow(y), &bandPinned16_[size_t(brow) * B], B, unsigned(bandTol_),
              &bandIncl_[size_t(y) * B]);
  }
  // The coarse look's rows: rows of this frame that show something, spread
  // over its height (every k-th row would alias with the lines of a text).
  std::vector<int> rich;
  for (int y = 0; y < H; ++y)
    if (texturedRows_[size_t(y) + 1] > texturedRows_[size_t(y)]) rich.push_back(y);
  anchors_.clear();
  rowStepOf_ = nullptr;
  const size_t n = rich.size();
  if (n > 0) {
    const size_t step = std::max<size_t>(1, size_t(double(n) * 0.6180339887));
    size_t at = 0;
    std::vector<uint8_t> used(n, 0);
    for (size_t i = 0; i < n && anchors_.size() < 64; ++i) {
      while (used[at]) at = (at + 1) % n;
      used[at] = 1;
      anchors_.push_back(rich[at]);
      at = (at + step) % n;
    }
  }
  refreshRefIncl(refPos);
}

void ScrollTracker::refreshRefIncl(long long refPos) {
  const int H = height_, B = int(bandLo_.size()) - 1, C = cells_;
  refBandIncl_ = bandIncl_;
  refCellIncl_ = cellIncl_;
  for (int y = 0; y < H; ++y) {
    const long long p = refPos + y;
    if (!store_->has(p)) continue;
    const uint8_t* sd = store_->dynRow(p);
    uint16_t* rb = &refBandIncl_[size_t(y) * B];
    uint16_t* rc = &refCellIncl_[size_t(y) * C];
    for (int k = 0; k < B; ++k) {
      if (!sd[k]) continue;
      rb[k] = 0;
      for (int c = bandLo_[size_t(k)]; c < bandLo_[size_t(k) + 1]; ++c) rc[c] = 0;
    }
  }
}

void ScrollTracker::Tally::clear(int bandCount, int height) {
  bands = bandCount;
  const size_t tiles = size_t((height + kTileRows - 1) / kTileRows) * size_t(bandCount);
  agree.assign(tiles, 0);
  inf.assign(tiles, 0);
  edgeAgree.assign(tiles, 0);
  agreeSum = infSum = 0;
  rows = texturedRows = 0;
}

void ScrollTracker::Tally::total() {
  agreeSum = infSum = 0;
  for (size_t i = 0; i < agree.size(); ++i) {
    agreeSum += agree[i];
    infSum += inf[i];
  }
}

// Bands of cur row y against ref row y + d (cur row y shows what ref row
// y + d showed), over every row of the overlap, per tile.
void ScrollTracker::bandTally(const Signature& cur, const Signature& ref, int d, Tally& t) const {
  const int H = cur.h, B = cur.bands;
  const int y0 = std::max(0, -d), y1 = std::min(H, H - d);
  t.clear(B, H);
  const unsigned tol = unsigned(bandTol_);
  for (int y = y0; y < y1; ++y) {
    const size_t tile = size_t(y / kTileRows) * B;
    const uint16_t* a = cur.bandRow(y);
    const uint16_t* b = ref.bandRow(y + d);
    const uint16_t* ta = cur.bandTexRow(y);
    const uint16_t* tb = ref.bandTexRow(y + d);
    const uint16_t* ia = &bandIncl_[size_t(y) * B];
    const uint16_t* ib = &refBandIncl_[size_t(y + d) * B];
    const unsigned agreeing = accumulate(a, b, ta, tb, ia, ib, B, tol, &t.agree[tile], &t.inf[tile]);
    t.rows += agreeing >= 2;
    if (agreeing == 0) continue;
    const bool hasUp = y > y0;
    const bool hasDn = y + 1 < y1;
    const uint16_t* aUp = hasUp ? cur.bandRow(y - 1) : nullptr;
    const uint16_t* bUp = hasUp ? ref.bandRow(y - 1 + d) : nullptr;
    const uint16_t* iaUp = hasUp ? &bandIncl_[size_t(y - 1) * B] : nullptr;
    const uint16_t* ibUp = hasUp ? &refBandIncl_[size_t(y - 1 + d) * B] : nullptr;
    const uint16_t* aDn = hasDn ? cur.bandRow(y + 1) : nullptr;
    const uint16_t* bDn = hasDn ? ref.bandRow(y + 1 + d) : nullptr;
    const uint16_t* iaDn = hasDn ? &bandIncl_[size_t(y + 1) * B] : nullptr;
    const uint16_t* ibDn = hasDn ? &refBandIncl_[size_t(y + 1 + d) * B] : nullptr;
    uint16_t* tE = &t.edgeAgree[tile];
    for (int k = 0; k < B; ++k) {
      if (!((unsigned(ta[k] | tb[k]) & ia[k] & ib[k]) && absDiff(a[k], b[k]) <= tol)) continue;
      bool edgeOk = (ta[k] & tb[k]) != 0;
      if (!edgeOk) {
        const bool upBad = hasUp && !(iaUp[k] & ibUp[k]) && absDiff(aUp[k], bUp[k]) > tol;
        const bool dnBad = hasDn && !(iaDn[k] & ibDn[k]) && absDiff(aDn[k], bDn[k]) > tol;
        edgeOk = !(upBad || dnBad);
      }
      tE[k] = uint16_t(tE[k] + unsigned(edgeOk));
    }
  }
  if (y0 < y1) t.texturedRows = texturedRows_[size_t(y1)] - texturedRows_[size_t(y0)];
  t.total();
}

// The same for cells, on every second row (or `every`), per tile of bands: the finer
// check that decides between neighbouring offsets and between lines of text
// that differ in a few characters.
void ScrollTracker::cellTally(const Signature& cur, const Signature& ref, int d, Tally& t, int every) const {
  const int H = cur.h, B = cur.bands, C = cur.cells;
  const int y0 = std::max(0, -d), y1 = std::min(H, H - d);
  t.clear(B, H);
  const unsigned tol = unsigned(opts_.cellTolerance);
  std::vector<uint16_t> ca(static_cast<size_t>(C)), ci(static_cast<size_t>(C));
  const auto fold = [&](int tileRow) {
    for (int k = 0; k < B; ++k) {
      unsigned a = 0, i = 0;
      for (int c = cur.bandLo[k]; c < cur.bandLo[k + 1]; ++c) {
        a += ca[size_t(c)];
        i += ci[size_t(c)];
      }
      t.agree[size_t(tileRow) * B + k] = uint16_t(t.agree[size_t(tileRow) * B + k] + a);
      t.inf[size_t(tileRow) * B + k] = uint16_t(t.inf[size_t(tileRow) * B + k] + i);
    }
    std::fill(ca.begin(), ca.end(), 0);
    std::fill(ci.begin(), ci.end(), 0);
  };
  int tileRow = y0 / kTileRows;
  for (int y = y0; y < y1; y += every) {
    if (y / kTileRows != tileRow) {
      fold(tileRow);
      tileRow = y / kTileRows;
    }
    accumulate(cur.cellRow(y), ref.cellRow(y + d), cur.cellTexRow(y), ref.cellTexRow(y + d), &cellIncl_[size_t(y) * C],
               &refCellIncl_[size_t(y + d) * C], C, tol, ca.data(), ci.data());
  }
  if (y0 < y1) fold(tileRow);
  t.total();
}

// Scores a candidate fully: bands and cells over every row, and whether it
// is acceptable as the page's movement.
// A tile stood still when at least two of its textured cells, and half of
// them, are strictly where they were (what is pinned is drawn again the
// same; photo-like noise only sometimes looks alike).
// Whether what moves with a candidate is a box: in its rows of tiles, at
// least a quarter of the tiles do not move with it (they show something
// else, stood still, or are pinned: an inner scroll area beside text or
// between side bars). A page between a header and a cookie banner that
// nothing has pinned yet moves across the width.
bool ScrollTracker::boxed(const Candidate& c) const {
  const int B = int(bandLo_.size()) - 1, tileBlocks = std::max(1, kTileRows / opts_.blockRows);
  int moving = 0, other = 0;
  for (size_t r = 0; r * size_t(B) < c.moving.size(); ++r) {
    int m = 0, o = 0;
    for (int k = 0; k < B; ++k) {
      const uint8_t v = c.moving[r * size_t(B) + size_t(k)];
      bool pinned = false;
      for (int br = int(r) * tileBlocks; br < std::min(blockRowCount_, (int(r) + 1) * tileBlocks); ++br)
        pinned |= bandPinned16_[size_t(br) * B + size_t(k)] != 0;
      m += v == 1;
      o += v == 2 || (v == 0 && pinned);
    }
    if (m == 0) continue;
    moving += m;
    other += o;
  }
  return 4 * other >= moving + other;
}

// Whether lines of the page stand still both above and below what moves with a
// candidate, in the same columns. Over the whole frame, not the overlap alone: a
// page that moved shows other lines at its foot. A line is the page's where the
// page moved before: a header and a footer never did, pinned yet or not. Where
// both have only just begun to stick, they are lower together than kBars.
// A box that reaches past the area's edge has them on one side alone: there
// they take a third of the area, more than any bar that begins to stick (#4583).
bool ScrollTracker::betweenStillLines(const Candidate& c) const {
  constexpr int kBars = 192 / kTileRows;
  const size_t B = bandLo_.size() - 1, rows = c.moving.size() / B;
  const auto pageLine = [&](size_t r, size_t k) {
    bool moved = false;
    for (int b = int(r) * kTileRows / opts_.blockRows; b < std::min(blockRowCount_, int(r + 1) * kTileRows / opts_.blockRows); ++b)
      for (int x = bandLo_[k]; x < bandLo_[k + 1]; ++x) {
        const size_t i = size_t(b) * cells_ + x;
        if (stayed_[i] || thinStayed_[i] || weakHold_[i]) return false;
        moved |= pageMoved_[i] != 0;
      }
    return moved;
  };
  std::vector<int> moves(B, 0);
  for (size_t i = 0; i < c.moving.size(); ++i) moves[i % B] += c.moving[i] == 1;
  int above = 0, below = 0;
  bool moved = false;
  for (size_t r = 0; r < rows; ++r) {
    int m = 0, still = 0;
    for (size_t k = 0; k < B; ++k) {
      if (moves[k] < 2) continue;
      if (c.moving[r * B + k] == 1) ++m;
      else still += stillTile(r * B + k) && pageLine(r, k);
    }
    if (m > still) moved = true, below = 0;
    else if (still >= 2) ++(moved ? below : above);
  }
  return above + below > kBars && ((above > 0 && below > 0) || 3 * size_t(std::max(above, below)) > rows);
}

// Whether a box moves with a candidate and not the page, where another one was
// scrolled before: that one disagrees with REF but stands as in PREV, a later
// look at the page in the same place. It counts with what stood still, as in
// `coverage`, where lines of the page stand between the two. A banner that
// opened over the page has none there: the page moves up to its edge.
bool ScrollTracker::boxAfterChange(const Candidate& c, const Signature& cur, const Signature& prev) const {
  const size_t B = bandLo_.size() - 1, rows = c.moving.size() / B;
  std::vector<uint16_t> agree(c.moving.size(), 0), inf(c.moving.size(), 0);
  for (int y = 0; y < height_; ++y) {
    const uint16_t* pin = &closed16_[size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * cells_];
    for (size_t k = 0; k < B; ++k)
      for (int x = bandLo_[k]; x < bandLo_[k + 1]; ++x) {
        if (pin[x] || !(cur.cellTexRow(y)[x] | prev.cellTexRow(y)[x])) continue;
        const size_t i = size_t(y / kTileRows) * B + k;
        ++inf[i];
        agree[i] += cur.cellRow(y)[x] == prev.cellRow(y)[x];
      }
  }
  const auto rests = [&](size_t i) { return inf[i] >= 2 && 10 * agree[i] >= 9 * inf[i]; };
  std::vector<int> moves(B, 0);
  int moving = 0, resting = 0;
  for (size_t i = 0; i < c.moving.size(); ++i) {
    if (c.moving[i] != 1) continue;
    ++moves[i % B];
    ++moving;
    resting += rests(i);
  }
  if (2 * resting > moving) return false;  // the page moved before PREV, or nothing did
  // A line of the page that stands: as REF has it there, and not only because lines repeat at the step.
  const Signature& ref = *last_;
  const auto stands = [&](int y) {
    const uint16_t* pin = &closed16_[size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * cells_];
    const int from = y + c.d;
    int n = 0, same = 0, shifted = 0;
    for (size_t k = 0; k < B; ++k) {
      if (moves[k] < 2) continue;
      for (int x = bandLo_[k]; x < bandLo_[k + 1]; ++x) {
        if (pin[x] || !(cur.cellTexRow(y)[x] | ref.cellTexRow(y)[x])) continue;
        ++n;
        same += cur.cellRow(y)[x] == ref.cellRow(y)[x];
        shifted += (from < height_ && cur.cellRow(y)[x] == ref.cellRow(from)[x]) || (y >= c.d && cur.cellRow(y - c.d)[x] == ref.cellRow(y)[x]);
      }
    }
    return n >= 2 && 10 * same >= 9 * n && 2 * shifted <= n;
  };
  int movedRows = 0, stillRows = 0, lastRow = -1;
  bool lastMoved = false, apart = false;
  for (size_t r = 0; r < rows; ++r) {
    int m = 0, still = 0, changed = 0;
    for (size_t k = 0; k < B; ++k) {
      const size_t i = r * B + k;
      if (moves[k] < 2) continue;
      if (stillTile(i) && c.moving[i] != 1) ++still;
      else if (!stillTile(i) && rests(i)) ++changed;
      else m += c.moving[i] == 1;
    }
    const bool nowMoved = m > still + changed;
    movedRows += nowMoved;
    stillRows += still + changed > m;
    if (!nowMoved && changed <= m + still) continue;
    if (lastRow >= 0 && nowMoved != lastMoved) {
      int lines = 0;
      for (int y = lastRow * kTileRows; y < std::min(height_, int(r + 1) * kTileRows); ++y) lines += stands(y);
      apart |= lines >= 4;
    }
    lastRow = int(r);
    lastMoved = nowMoved;
  }
  return apart && movedRows < opts_.stillCoverage * (movedRows + stillRows);
}

// Rows of a frame that show something outside what is pinned or excluded
// (two textured bands or more).
int ScrollTracker::texturedRowCount(const Signature& sig) const {
  const int B = sig.bands;
  int n = 0;
  for (int y = 0; y < sig.h; ++y) {
    const uint16_t* pin = &bandPinned16_[size_t(std::min(y / opts_.blockRows, blockRowCount_ - 1)) * B];
    n += countAndNot(sig.bandTexRow(y), pin, B) >= 2;
  }
  return n;
}

bool ScrollTracker::stillTile(size_t i) const { return stillTile_[i] >= 2 && 2 * stillTile_[i] >= texCellTile_[i]; }

void ScrollTracker::judge(Candidate& c, const Tally& bands, const Tally& cells, int y0, int y1,
                          bool allowAllMovingCols, int minOverlapOverride) const {
  const int B = bands.bands;
  const size_t tiles = bands.inf.size();
  unsigned ka = 0, ki = 0, ke = 0, ca = 0, ci = 0;
  for (size_t i = 0; i < tiles; ++i) {
    if (!bands.keptTile(i)) continue;
    ka += bands.agree[i];
    ki += bands.inf[i];
    ke += bands.edgeAgree[i];
    ca += cells.agree[i];
    ci += cells.inf[i];
  }
  // The layer that moved by d, by area: the tiles that move with it, of the
  // tiles of the overlap that show something (that moves, or that stood
  // still). Dense text in a small box must not outweigh a sparser page.
  const int tr0 = y0 / kTileRows, tr1 = (std::max(y0, y1 - 1)) / kTileRows;
  c.moving.assign(tiles, 0);
  int moving = 0, shown = 0, other = 0;
  for (int tr = tr0; tr <= tr1; ++tr)
    for (int k = 0; k < B; ++k) {
      const size_t i = size_t(tr) * B + k;
      const bool m = bands.inf[i] >= 2 && 2 * bands.agree[i] >= bands.inf[i];
      const bool still = stillTile(i);
      c.moving[i] = m ? 1 : (bands.inf[i] >= 2 || still) ? 2 : 0;
      moving += m;
      shown += m || bands.inf[i] >= 2 || still;
      other += !m && !still && bands.inf[i] >= 2;
    }
  // And whether it moved over the frame's height in its columns: per row of
  // tiles in the columns that mostly agree, moving tiles against tiles that
  // stood still. An inner scroll area (a page's own example box under the
  // pointer) moves in a few rows while the text above and below it in the
  // same columns stands still; a page moves everywhere but under a header.
  std::vector<unsigned> colA(size_t(B), 0), colI(size_t(B), 0);
  for (size_t i = 0; i < tiles; ++i) {
    colA[i % size_t(B)] += bands.agree[i];
    colI[i % size_t(B)] += bands.inf[i];
  }
  int movedRows = 0, stillRows = 0;
  auto countCoverage = [&](bool allMovingCols) {
    movedRows = stillRows = 0;
    for (int tr = tr0; tr <= tr1; ++tr) {
      int m = 0, st = 0;
      for (int k = 0; k < B; ++k) {
        if (colI[size_t(k)] == 0) continue;
        if (allMovingCols ? (colA[size_t(k)] == 0) : (2 * colA[size_t(k)] < colI[size_t(k)])) continue;
        const size_t i = size_t(tr) * B + k;
        if (c.moving[i] == 1) ++m;
        else if (stillTile(i)) ++st;
      }
      movedRows += m > st;
      stillRows += st > m;
    }
  };
  countCoverage(false);
  // When dynamic bands exist or during the low-floor dynamic retry, a large
  // full-width playing video (>50% of viewport height) can drop every column
  // below 50% agreement even though the surrounding page moves cleanly and
  // nothing stands still; fall back to columns with agreeing bands (#1537).
  if (movedRows + stillRows == 0 && (hasDyn_ || allowAllMovingCols)) countCoverage(true);
  c.bands = bands.share();
  c.cells = cells.share();
  c.tileAgree = cells.agree;
  c.tileInf = cells.inf;
  c.rowVerdicts = rowVerdicts(cells);
  c.area = shown ? double(moving) / shown : 0.0;
  c.other = shown ? double(other) / shown : 0.0;
  c.movingTiles = moving;
  c.bandsKept = ki ? double(ka) / ki : 0.0;
  c.edgeKept = ka ? double(ke) / ka : 1.0;
  c.cellsKept = ci ? double(ca) / ci : 0.0;
  c.informative = int(bands.infSum);
  c.rows = bands.rows;
  c.coverage = movedRows + stillRows ? double(movedRows) / (movedRows + stillRows) : 0.0;
  const bool agree = (c.bandsKept >= opts_.acceptBands && c.cellsKept >= opts_.acceptCells) ||
                     (c.bandsKept >= opts_.acceptBandsWithCells && c.cellsKept >= opts_.acceptCellsStrong);
  const int minOverlap = minOverlapOverride > 0 ? minOverlapOverride : sliverRows(opts_, height_);
  // During the low-floor dynamic retry (allowAllMovingCols), a playing video
  // occupying up to 90% of the moving column can leave area between 0.08 and
  // minArea while the remaining static captions/edges agree strongly (#2510).
  const double minArea =
      (allowAllMovingCols && c.bandsKept >= 0.90 && c.cellsKept >= 0.85) ? std::min(opts_.minArea, 0.08) : opts_.minArea;
  const bool base = c.area >= minArea && int(ki) >= 4 * opts_.minEvidenceRows && y1 - y0 >= minOverlap;
  c.accepted = base && agree && c.coverage >= opts_.minRowCoverage && c.rows >= opts_.minEvidenceRows;
  // For decide's last lines of a page: at least half the rows of evidence,
  // and either acceptable but for its rows, or agreeing strongly whatever its
  // row coverage. Under a header and a footer the page's last lines fill one
  // row of tiles, while the edges of their text the pinned mask does not
  // quite cover stand still in two (seed 51: 3 px agreeing in every lane,
  // coverage 0.33).
  const bool strong = c.bandsKept >= 0.95 && c.cellsKept >= opts_.acceptCellsStrong;
  c.fewRows = base && !c.accepted && 2 * c.rows >= opts_.minEvidenceRows &&
              ((agree && c.coverage >= opts_.minRowCoverage) || strong);
}

}  // namespace putgd::scroll

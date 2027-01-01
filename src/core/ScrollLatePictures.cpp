// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollScores.h"
#include "ScrollStore.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace putgd::scroll {

std::vector<ScrollTracker::LatePicture> ScrollTracker::findPlaceholders(
    const Signature& cur, const Signature& ref, int d, long long pos, const std::vector<uint64_t>* blockedPtr,
    const std::vector<LatePicture>* skipA, const std::vector<LatePicture>* skipB) const {
  const int C = cells_, H = height_, B = cur.bands, words = store_->words;
  const int first = std::max(0, -d), end = std::min(H, H - d);
  std::vector<uint64_t> localBlocked, veil;
  const auto clear = [&](int y, int c) {
    const auto& blk = blockedPtr ? *blockedPtr
                                 : (localBlocked.empty() ? (compositionBlockedWords(localBlocked, cur), localBlocked)
                                                         : localBlocked);
    const int br = y / opts_.blockRows;
    return y >= returningTopRows_ && !exclRef_[size_t(br) * C + c] &&
           !(blk[size_t(br) * words + (c >> 6)] & (1ull << (c & 63)));
  };
  // Sample across the overlap. Bound each change by unchanged margins and a
  // flat, light rectangle (2-level tolerance catches a gentle ease-in-out
  // opening frame, #4078). Skip regions already marked dynamic.
  const int minWidth = std::max(8, std::min(C / 4, 256 / opts_.cellPx));
  const int minHeight = std::max(kTileRows, H / 12);
  const auto changed = [&](int y, int c) {
    return cur.cellRow(y)[c] != ref.cellRow(y + d)[c] || cur.sampleRow(y)[c] != ref.sampleRow(y + d)[c];
  };
  const auto flatLike = [](uint16_t a, uint32_t sa, uint16_t b, uint32_t sb) {
    return absDiff(a, b) <= 128u && sameColour(sa, sb);
  };
  std::vector<LatePicture> out;
  for (int probe = minWidth / 2; probe < C; probe += minWidth / 2) {
    for (int y = first; y + minHeight <= end; ++y) {
      const auto* old = ref.cellRow(y + d);
      if (old[probe] < 160 * 64 || !changed(y, probe) ||
          !flatLike(old[probe], ref.sampleRow(y + d)[probe], ref.cellRow(y + d + minHeight - 1)[probe],
                    ref.sampleRow(y + d + minHeight - 1)[probe]))
        continue;
      const auto known = [&](const std::vector<LatePicture>* boxes, long long base) {
        if (!boxes) return false;
        const long long p = base + y;
        for (const auto& b : *boxes)
          if (probe >= b.left && probe < b.right && p >= b.top && p < b.bottom) {
            y = int(std::min<long long>(end, b.bottom - base) - 1);
            return true;
          }
        return false;
      };
      if (known(skipA, pos) || known(skipB, pos) || known(&out, 0)) continue;
      int left = probe, right = probe + 1;
      while (left && changed(y, left - 1)) --left;
      while (right < C && changed(y, right)) ++right;
      if (!left || right == C || right - left < minWidth || probe == left) continue;
      uint16_t blankCell = old[probe];
      uint32_t blank = ref.sampleRow(y + d)[probe];
      const long long probeP = pos + y + 1;
      if (probeP < bottom_ && store_->has(probeP) && (store_->level(probeP, probe) || store_->plain(probeP, probe))) {
        std::vector<uint8_t> savedRow(size_t(width_) * 4);
        if (canvas_.readRow(probeP, savedRow.data())) {
          const uint32_t saved = cellSample(savedRow.data(), probe, opts_.cellPx, width_);
          if (sameColour(saved, blank)) {
            blank = saved;
            blankCell = uint16_t(((saved & 0xFFu) + 2u * ((saved >> 8) & 0xFFu) + ((saved >> 16) & 0xFFu)) * 16u);
          }
        }
      }
      int k0 = B, k1 = -1;
      if (hasDyn_)
        for (int k = 0; k < B; ++k)
          if (bandLo_[size_t(k)] < right && bandLo_[size_t(k + 1)] > left) {
            k0 = std::min(k0, k);
            k1 = std::max(k1, k);
          }
      int bottom = y, changedRows = 0;
      for (; bottom < end; ++bottom) {
        const long long p = pos + bottom;
        if (veiledCells(bottom, veil)) {
          bool veiled = false;
          for (int c = left; c < right; ++c) veiled |= ((veil[size_t(c >> 6)] >> (c & 63)) & 1ull) != 0;
          if (veiled) break;
        }
        if (hasDyn_ && k0 <= k1 && store_->has(p)) {
          bool dyn = false;
          for (int k = k0; k <= k1; ++k) dyn |= store_->isDyn(p, k);
          if (dyn) break;
        }
        const auto *was = ref.cellRow(bottom + d), *row = cur.cellRow(bottom);
        int different = 0, any = 0;
        bool flat = true;
        for (int c = left; c < right; ++c) {
          const bool edge = c == left || c == right - 1;
          if (!clear(bottom, c) || !clear(bottom + d, c) ||
              !flatLike(was[c], ref.sampleRow(bottom + d)[c], edge ? old[c] : blankCell,
                        edge ? ref.sampleRow(y + d)[c] : blank)) {
            flat = false;
            break;
          }
          different += absDiff(edge ? was[c] : blankCell, row[c]) > 128u ||
                       !sameColour(cur.sampleRow(bottom)[c], edge ? ref.sampleRow(bottom + d)[c] : blank);
          any += changed(bottom, c);
        }
        if (!flat || (2 * different < right - left && 2 * any < right - left)) break;
        changedRows += 2 * different >= right - left;
      }
      const auto overlaps = [&](const std::vector<LatePicture>* boxes, long long base) {
        if (!boxes) return false;
        const long long t = base + y, b = base + bottom;
        for (const auto& o : *boxes)
          if (left < o.right && right > o.left && t < o.bottom && b > o.top) return true;
        return false;
      };
      if (bottom - y >= minHeight && changedRows >= minHeight && !overlaps(skipA, pos) && !overlaps(skipB, pos) &&
          !overlaps(&out, 0)) {
        LatePicture box{};
        box.left = left;
        box.right = right;
        box.top = y;
        box.bottom = bottom;
        box.changedFrame = totals_.frames;
        box.blank = blank;
        out.push_back(std::move(box));
      }
      if (bottom > y) y = bottom - 1;
    }
  }
  return out;
}

// Recover after a late picture replaces a flat placeholder mid-scroll (#4092):
// require two moving frames that agree rigidly with each other, exactly one
// flat placeholder box from #4083's test, and full strict agreement with
// distinct text and zero conflicts outside that box.
bool ScrollTracker::placeholderRecovery(const Signature& cur, const Signature& ref, long long pos,
                                        const Candidate& cand, bool hadRecovery) {
  const int H = height_, C = cells_, B = cur.bands;
  const int d = int(pos - lastPos_);
  if (std::abs(d) >= H) return false;
  const Signature* prev = hadRecovery ? prev_.get() : prevSig();
  if (!prev || (!hadRecovery && !prevPlaceKnown_) || pos == prevPos_ || std::abs(pos - prevPos_) >= H) return false;
  const long long inside = std::min(bottom_, pos + H) - std::max(top_, pos);
  if (3 * inside < H || contradicted(cur, pos, std::max(opts_.keepShare, opts_.recoverKeepShare * cand.area)))
    return false;
  computeExcluded(cur, *prev, prevPos_);
  auto pair = searchPair(cur, *prev, 0);
  bool byExp = false;
  SkipReason why = SkipReason::None;
  double prevShare = 0;
  stillFrame(cur, *prev, prevPos_, &prevShare);
  const int pi = decide(pair, 0, 0, false, &byExp, &why, nullptr, prevShare < opts_.stillFallback);
  const bool movingOk = pi >= 0 && !byExp && pair[size_t(pi)].cells >= opts_.recoverCells &&
                        pair[size_t(pi)].d != 0 && prevPos_ + pair[size_t(pi)].d == pos &&
                        !overlapRepeats(cur, *prev, pair[size_t(pi)].d) &&
                        !lacksDistinctiveRows(cur, *prev, pair[size_t(pi)]);
  const int step = movingOk ? pair[size_t(pi)].d : 0;
  computeExcluded(cur, ref, lastPos_);
  if (!movingOk) return false;
  std::vector<uint64_t> blocked;
  compositionBlockedWords(blocked, cur);
  const std::vector<LatePicture> boxes = findPlaceholders(cur, ref, d, pos, &blocked);
  if (boxes.size() != 1) return false;
  const LatePicture& box = boxes[0];
  std::vector<uint16_t> sigs;
  std::vector<uint8_t> have;
  storeCellSigs(pos, H, sigs, have);
  const unsigned tol = unsigned(opts_.cellTolerance);
  unsigned agree = 0, inf = 0;
  int rowsAbove = 0, rowsBelow = 0;
  for (int y = 0; y < H; ++y) {
    const long long p = pos + y;
    if (!have[size_t(y)]) continue;
    const uint16_t* sig = &sigs[size_t(y) * C];
    const uint16_t* a = cur.cellRow(y);
    const uint16_t* ta = cur.cellTexRow(y);
    const uint16_t* inc = &cellIncl_[size_t(y) * C];
    const uint8_t* sd = store_->has(p) ? store_->dynRow(p) : nullptr;
    unsigned rowAgree = 0;
    for (int k = 0; k < B; ++k) {
      if (sd && sd[k]) continue;
      for (int c = cur.bandLo[size_t(k)]; c < cur.bandLo[size_t(k) + 1]; ++c) {
        if (y >= box.top && y < box.bottom && c >= box.left && c < box.right) continue;
        if (store_->level(p, c) == 0 || !inc[c] || !ta[c]) continue;
        ++inf;
        const bool ok = absDiff(a[c], sig[size_t(c)]) <= tol;
        agree += ok;
        rowAgree += ok;
      }
    }
    if (rowAgree >= 2) {
      if (y < box.top) ++rowsAbove;
      else if (y >= box.bottom) ++rowsBelow;
    }
  }
  if (inf < unsigned(4 * opts_.minEvidenceRows) || double(agree) < opts_.recoverCells * double(inf)) return false;
  const bool bothSides = rowsAbove >= 4 && rowsBelow >= 4 && rowsAbove + rowsBelow >= opts_.minEvidenceRows;
  const bool oneSide = std::max(rowsAbove, rowsBelow) >= opts_.minEvidenceRows;
  if (!bothSides && !oneSide) return false;
  const int y0 = std::max(0, -d), y1 = std::min(H, H - d);
  if (std::max(selfRepeat(cur, y0, y1, pos), selfRepeat(ref, y0 + d, y1 + d, lastPos_)) >= cand.bands - kRepeatMargin)
    return false;
  if (repeatingMatch(cur, cand) || lacksDistinctiveRows(cur, ref, cand) || overlapRepeats(cur, ref, d)) return false;
  if (recoveryConflict(cur, pos, prev, step, &box) || recoveryConflict(cur, pos, nullptr, 0, &box)) return false;
  return true;
}

// A single change cannot establish a playing video. But voting separately
// for every plain cell mixes a late player or picture with its placeholder
// (#3944), and a fade leaves placeholder grey at boundary bands (#4078).
// Track each replacement in page rows until it stands still; warn if it
// leaves unfinished or keeps playing after ~2 s.
void ScrollTracker::latePictures(const FrameView& frame, const Signature& cur, const Signature& ref, int d,
                                 long long pos, const std::vector<uint64_t>* blockedPtr, bool done) {
  constexpr long long kSettleMs = 80, kPauseMs = 500, kPlayingMs = 2000;
  constexpr int kPlayingChanges = 45;
  const int C = cells_, H = height_, B = cur.bands, words = store_->words;
  const int first = std::max(0, -d), end = std::min(H, H - d);
  const size_t stride = size_t(width_) * 4;
  std::vector<uint64_t> localBlocked, veil;
  const auto clear = [&](int y, int c) {
    const auto& blk = blockedPtr ? *blockedPtr
                                 : (localBlocked.empty() ? (compositionBlockedWords(localBlocked, cur), localBlocked)
                                                         : localBlocked);
    const int br = y / opts_.blockRows;
    return y >= returningTopRows_ && !exclRef_[size_t(br) * C + c] &&
           !(blk[size_t(br) * words + (c >> 6)] & (1ull << (c & 63)));
  };
  const auto rowVeiled = [&](int y, int left, int right) {
    if (!veiledCells(y, veil)) return false;
    for (int c = left; c < right; ++c)
      if ((veil[size_t(c >> 6)] >> (c & 63)) & 1ull) return true;
    return false;
  };
  const auto capture = [&](LatePicture& box, long long loP, long long hiP, bool full) {
    const size_t x = size_t(box.left) * opts_.cellPx * 4;
    const size_t bytes = std::min(stride - x, size_t(box.right - box.left) * opts_.cellPx * 4);
    const size_t rows = size_t(box.bottom - box.top);
    box.pixels.resize(rows * bytes);
    for (long long p = loP; p < hiP; ++p)
      std::memcpy(&box.pixels[size_t(p - box.top) * bytes], frame.row(int(p - pos)) + x, bytes);
    box.capLo = loP;
    box.capHi = hiP;
    box.complete = full;
    if (!full) return;
    box.bands.resize(rows * size_t(B));
    box.bandTex.resize(rows * size_t(B));
    for (long long p = box.top; p < box.bottom; ++p) {
      const int y = int(p - pos);
      std::memcpy(&box.bands[size_t(p - box.top) * size_t(B)], cur.bandRow(y), size_t(B) * sizeof(uint16_t));
      std::memcpy(&box.bandTex[size_t(p - box.top) * size_t(B)], cur.bandTexRow(y), size_t(B) * sizeof(uint16_t));
    }
  };
  const auto rangeClear = [&](const LatePicture& box, long long p0, long long p1) {
    if (p0 < pos || p1 > pos + H) return false;
    for (long long p = p0; p < p1; ++p) {
      const int y = int(p - pos);
      if (rowVeiled(y, box.left, box.right)) return false;
      for (int c = box.left; c < box.right; ++c)
        if (!clear(y, c)) return false;
    }
    return true;
  };

  std::vector<LatePicture> keep, handled;
  const auto retire = [&](LatePicture& box, bool warn) {
    if (warn) ++totals_.mismatched;
    handled.push_back(std::move(box));
  };
  for (auto& box : late_) {
    const size_t x = size_t(box.left) * opts_.cellPx * 4;
    const size_t bytes = std::min(stride - x, size_t(box.right - box.left) * opts_.cellPx * 4);
    const long long v0 = std::max(pos, box.top), v1 = std::min(pos + H, box.bottom);
    const int lo = std::max(first, int(v0 - pos)), hi = std::min(end, int(v1 - pos));
    if (!done && (d ? hi - lo < kTileRows : v1 <= v0)) { retire(box, true); continue; }
    bool pixelChanged = false;
    for (long long p = std::max(v0, box.capLo); !pixelChanged && p < std::min(v1, box.capHi); ++p) {
      const uint8_t *now = frame.row(int(p - pos)) + x, *kept = &box.pixels[size_t(p - box.top) * bytes];
      for (size_t i = 0; i < bytes; i += 4)
        if (std::memcmp(now + i, kept + i, 3)) { pixelChanged = true; break; }
    }
    if (pixelChanged) {
      if (done) { retire(box, true); continue; }
      if ((box.stableSteps || box.stableRest) && frameAt_ >= 0 && box.changedAt >= 0 &&
          frameAt_ - box.changedAt >= kPauseMs) {
        box.firstAt = frameAt_;
        box.changes = 0;
      }
      ++box.changes;
      box.changedAt = frameAt_;
      box.changedFrame = totals_.frames;
      box.stableSteps = box.stableRest = 0;
      const bool playing = box.changes >= 6 &&
                           (frameAt_ >= 0 && box.firstAt >= 0 ? frameAt_ - box.firstAt >= kPlayingMs
                                                              : box.changes >= kPlayingChanges);
      if (playing) { retire(box, true); continue; }
      const bool full = !box.clipped && rangeClear(box, box.top, box.bottom);
      capture(box, full ? box.top : v0, full ? box.bottom : v1, full);
      keep.push_back(std::move(box));
      continue;
    }
    if (!box.complete && !box.clipped && rangeClear(box, box.top, box.bottom)) {
      capture(box, box.top, box.bottom, true);
      box.changedAt = frameAt_;
      box.changedFrame = totals_.frames;
      box.stableSteps = box.stableRest = 0;
      if (done) retire(box, true); else keep.push_back(std::move(box));
      continue;
    }
    if (!d && !done) { ++box.stableRest; keep.push_back(std::move(box)); continue; }
    bool fits = true, moves = done;
    for (int y = lo; fits && y < hi; ++y) {
      fits = !rowVeiled(y, box.left, box.right);
      int moved = 0;
      for (int c = box.left; fits && c < box.right; ++c) {
        if (!clear(y, c) || (d && !clear(y + d, c))) { fits = false; break; }
        moved += absDiff(cur.cellRow(y)[c], ref.cellRow(y)[c]) > unsigned(opts_.cellTolerance) ||
                 !plainSameColour(cur.sampleRow(y)[c], ref.sampleRow(y)[c]);
      }
      moves |= 2 * moved >= box.right - box.left;
    }
    if (!fits) { retire(box, true); continue; }
    if (d && moves) ++box.stableSteps;
    const bool aged = frameAt_ >= 0 && box.changedAt >= 0 && frameAt_ - box.changedAt >= kSettleMs;
    const bool settled = done ? (box.changedFrame < totals_.frames &&
                                 (box.changes == 1 || aged || box.stableSteps >= 1 || box.stableRest >= 1))
                              : (moves && (box.changes == 1 ? box.stableSteps >= 1
                                                            : (box.stableSteps >= 2 || (box.stableSteps >= 1 && aged))));
    if (!settled || !box.complete) {
      if (done) retire(box, true); else keep.push_back(std::move(box));
      continue;
    }
    for (long long p = box.top; fits && p < box.bottom; ++p)
      fits = store_->has(p) && p >= top_ && p < bottom_ && p >= allowLo_ && p < allowHi_;
    if (!fits) { retire(box, true); continue; }
    {
      int k0 = B, k1 = -1;
      for (int k = 0; k < B; ++k)
        if (bandLo_[size_t(k)] < box.right && bandLo_[size_t(k + 1)] > box.left) {
          k0 = std::min(k0, k);
          k1 = std::max(k1, k);
        }
      if (k0 <= k1) {
        for (long long p = box.top; p < box.bottom; ++p) {
          const size_t base = size_t(p - store_->origin) * size_t(B);
          for (int k = k0; k <= k1; ++k) store_->dyn[base + size_t(k)] = store_->dynHitsRow(p)[k] = store_->validRow(p)[k] = 0;
        }
        if (hasDyn_)
          std::erase_if(dynSnaps_, [&](const DynSnap& s) {
            return s.p0 < box.bottom && s.p1 > box.top && s.k0 <= k1 && s.k1 >= k0;
          });
      }
    }
    std::vector<uint64_t> mask(size_t(words), 0), outside(size_t(words), 0);
    for (int c = box.left; c < box.right; ++c) mask[size_t(c >> 6)] |= 1ull << (c & 63);
    for (int w = 0; w < words; ++w) outside[size_t(w)] = ~mask[size_t(w)];
    std::vector<uint8_t> rowBuf(stride, 0);
    for (long long p = box.top; p < box.bottom; ++p) {
      const size_t i = size_t(p - box.top);
      std::memcpy(rowBuf.data() + x, &box.pixels[i * bytes], bytes);
      writeCells(p, rowBuf.data(), &box.bands[i * size_t(B)], &box.bandTex[i * size_t(B)], mask.data(), 2,
                 outside.data());
      if (done && p >= lastPos_ && p < lastPos_ + H && lastCopy_.pos == lastPos_ && !lastCopy_.px.empty())
        std::memcpy(&lastCopy_.px[size_t(p - lastPos_) * stride + x], &box.pixels[i * bytes], bytes);
      for (int w = 0; w < words; ++w) store_->again[size_t(p - store_->origin) * words + w] &= ~mask[size_t(w)];
    }
    retire(box, false);
  }
  late_.swap(keep);
  if (done) return;

  const long long savedLo = d ? extentLo0_ : top_, savedHi = d ? extentHi0_ : bottom_;
  const auto savedBlank = [&](long long p, const LatePicture& box, std::vector<uint8_t>& rowBuf) {
    if (!store_->has(p) || !canvas_.readRow(p, rowBuf.data())) return false;
    int sameBg = 0;
    for (int c = box.left + 1; c < box.right - 1; ++c)
      sameBg += (store_->level(p, c) || store_->plain(p, c)) &&
                sameColour(cellSample(rowBuf.data(), c, opts_.cellPx, width_), box.blank);
    return 2 * sameBg >= box.right - box.left - 2;
  };
  for (LatePicture& found : findPlaceholders(cur, ref, d, pos, blockedPtr, &handled, &late_)) {
    if (!d && pos + found.top < top_ + H) {
      if (!totals_.mismatched) ++totals_.mismatched;
      continue;
    }
    const long long y0 = found.top, y1 = found.bottom;
    long long pTop = pos + y0, pBot = pos + y1;
    const bool pageBg = pageBackgroundColour(found.blank);
    const bool hitTop = y0 == first && pTop > savedLo;
    const bool hitBot = y1 == end && pBot < savedHi;
    if (!pageBg && (hitTop || hitBot)) {
      std::vector<uint8_t> rowBuf(stride);
      if (hitTop) while (pTop > savedLo && savedBlank(pTop - 1, found, rowBuf)) --pTop;
      if (hitBot) while (pBot < savedHi && savedBlank(pBot, found, rowBuf)) ++pBot;
    }
    found.clipped = pageBg && (hitTop || hitBot);
    found.top = pTop;
    found.bottom = pBot;
    found.firstAt = found.changedAt = frameAt_;
    capture(found, pos + y0, pos + y1, !found.clipped && pTop == pos + y0 && pBot == pos + y1);
    late_.push_back(std::move(found));
  }
}

}  // namespace putgd::scroll

// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#include "ScrollFrame.h"

#include <algorithm>
#include <array>
#include <cstdlib>

namespace putgd::scroll {

void ScrollTracker::learnGround(const Signature& cur, const Signature& ref, int d, const PinVotes& evidence) {
  const int H = cur.h, C = cur.cells, R = opts_.blockRows;
  const unsigned tol = unsigned(opts_.cellTolerance);
  const auto& stay = evidence.stay;
  const auto& stayFlat = evidence.stayFlat;
  const auto& move = evidence.move;
  const auto& astray = evidence.astray;
  const auto& beyond = evidence.beyond;
  // The flat inside of something that stood still or is pinned (a cookie
  // banner's plain colour beside its text): a flat cell looks the same at
  // its place and where the page moved it, so no vote can tell it from the
  // page's background, and two frames always agree on it. From each region
  // that stood still or is pinned, blocks of its own background colour (the
  // most common flat cell in it) that are flat in both frames, strictly
  // where they were and not the page's colour are held back with it; a flat
  // part of the page beside a side bar has another colour and stays.
  {
    const int Rb = blockRowCount_, strict = int(tol / 8);
    // The page's colour: the first screen's most common one, and any colour
    // behind the text that moved with the page in this pair (an eighth of
    // it or more). A first screen can be mostly something else: a footer
    // where a capture starts at the end, a picture at the top. Counted when
    // first needed.
    std::array<uint8_t, 256> pageBin{};
    const int reach = int(tol / 64);
    {
      std::array<int, 256> behind{};
      int behindAll = 0;
      for (int br = 0; br < Rb; ++br)
        for (int c = 0; c < C; ++c) {
          const size_t i = size_t(br) * C + c;
          if (move[i] < 3 || move[i] < 3u * (stay[i] + stayFlat[i])) continue;
          for (int y = br * R; y < std::min(H, (br + 1) * R); y += 2)  // every other row is enough
            if (!cur.cellTexRow(y)[c]) {
              ++behind[size_t(std::min(255, cur.cellRow(y)[c] / 64))];
              ++behindAll;
              // And as a colour, every fourth row.
              if (((y - br * R) & 3) == 0)
                noteBehindColour(cur.sampleRow(y)[c]);
            }
        }
      for (int b = 0; b < 256; ++b) {
        int n = 0;
        for (int k = std::max(0, b - reach); k <= std::min(255, b + reach); ++k) n += behind[size_t(k)];
        pageBin[size_t(b)] = behindAll > 0 && 8 * n >= behindAll;
        behindSeen_[size_t(b)] += uint64_t(behind[size_t(b)]);
      }
    }
    const auto nearBgColour = [&](uint32_t a, uint32_t b) { return nearRgb(a, b, 12); };
    const auto rgbBright = [](uint32_t col) {
      return ((col & 0xFFu) + 2u * ((col >> 8) & 0xFFu) + ((col >> 16) & 0xFFu)) * 16u;
    };
    const auto isActiveBg = [&](int colour, uint32_t rgb, bool hasRgb) {
      if (hasRgb)
        return nearRgb(rgb, activeBgColour_, 12) &&
               absDiff(uint16_t(colour), uint16_t(activeBgCell_)) <= std::max(tol, 768u);
      const int bin = std::min(255, colour / 64);
      return absDiff(uint16_t(bin * 64 + 32), uint16_t(activeBgCell_)) <= tol;
    };
    const auto pageLike = [&](int colour, uint32_t rgb, bool hasRgb) {
      const int bin = std::min(255, colour / 64);
      if (pageSwitched_) {
        if (isActiveBg(colour, rgb, hasRgb)) return true;
        return pageBin[size_t(bin)] != 0;
      }
      if (absDiff(uint16_t(bin * 64 + 32), pageCell_) <= tol) return true;
      return pageBin[size_t(bin)] != 0;
    };
    // The page's own background so far (#1538): the colour most often behind
    // the text that moved with the page, over every pair learned from.
    int pageBg = -1;
    {
      uint64_t best = 0;
      for (int b = 0; b < 256; ++b) {
        uint64_t n = 0;
        for (int k = std::max(0, b - reach); k <= std::min(255, b + reach); ++k) n += behindSeen_[size_t(k)];
        if (n > best) {
          best = n;
          pageBg = b;
        }
      }
      pageBgBin_ = pageBg;
    }
    const auto pageBackground = [&](int colour, uint32_t rgb, bool hasRgb) {
      if (pageSwitched_) return isActiveBg(colour, rgb, hasRgb);
      const int bin = std::min(255, colour / 64);
      return absDiff(uint16_t(bin * 64 + 32), pageCell_) <= tol || (pageBg >= 0 && std::abs(bin - pageBg) <= reach);
    };
    // A block's flat colour: every cell of its rows one colour in both frames,
    // strictly where it was, not the active page background;
    // else -1 (flatRaw). flatAt: and no colour of the page's in this pair
    // either. Found when first asked (the flood looks only around what stood
    // still).
    std::vector<int> flatColour(stillNow_.size(), -2);
    std::vector<uint32_t> flatRgb(stillNow_.size(), 0);
    const auto flatRaw = [&](size_t i) {
      int& out = flatColour[i];
      if (out != -2) return out;
      out = -1;
      const int br = int(i) / C, c = int(i) % C;
      if (excl_[i]) return out;
      int colour = -1;
      bool ok = true;
      // One colour down all its rows, in both frames: also the first block
      // of a banner, whose top row differs from the page above it (#1538).
      for (int y = br * R; ok && y < std::min(H, (br + 1) * R); ++y) {
        const uint16_t a = cur.cellRow(y)[c], b = ref.cellRow(y)[c];
        ok = int(absDiff(a, b)) <= strict && (colour < 0 || int(absDiff(a, uint16_t(colour))) <= strict);
        if (colour < 0) colour = a;
      }
      if (ok) {
        const uint32_t rgb = cur.sampleRow(std::min(H - 1, br * R + R / 2))[c];
        const bool isPage =
            pageSwitched_ ? isActiveBg(colour, rgb, true) : absDiff(uint16_t(colour), pageCell_) <= tol;
        if (!isPage) {
          out = colour;
          flatRgb[i] = rgb;
        }
      }
      return out;
    };
    const auto flatAt = [&](size_t i) {
      const int colour = flatRaw(i);
      return colour >= 0 && !pageLike(colour, flatRgb[i], true) ? colour : -1;
    };

    // Blocks whose text moved with the page in this pair and nothing in them
    // stayed, and the plain colour that text stands on: the same right above
    // and right below it, because a block across a banner's edge has the
    // page's colour on one side of its text and the banner's on the other.
    // Kept for some frames, as the page's proofs are: a step over half the
    // page's height shows no text twice in the middle rows (#3263).
    // A move of the whole view takes the bars' own text along: it tells nothing.
    constexpr int kBgCap = 1 << 24;
    const auto capAdd = [&](int a, int b) { return a >= kBgCap - b ? kBgCap : a + b; };
    std::array<MissedBg, 16> stepBg{};
    int stepBgAll = 0;
    const auto noteBg = [&](std::array<MissedBg, 16>& table, uint32_t col, int add) {
      size_t rarest = 0;
      for (size_t k = 0; k < table.size(); ++k) {
        if (table[k].count && nearBgColour(table[k].colour, col)) {
          table[k].count = capAdd(table[k].count, add);
          if (table[k].colour == col) {
            table[k].modeCount = capAdd(table[k].modeCount, add);
          } else if (add >= table[k].modeCount) {
            table[k].colour = col;
            table[k].modeCount = add - table[k].modeCount;
          } else {
            table[k].modeCount -= add;
          }
          return;
        }
        if (table[k].count < table[rarest].count) rarest = k;
      }
      table[rarest].colour = col;
      table[rarest].count = std::min(kBgCap, add);
      table[rarest].modeCount = std::min(kBgCap, add);
    };
    if (viewMoved_) std::fill(textAt_.begin(), textAt_.end(), 0);
    for (size_t i = 0; i < move.size() && !viewMoved_; ++i) {
      if (move[i] <= stay[i] + stayFlat[i] + astray[i] || stillNow_[i] || closed_[i] || excl_[i] || ghost_[i]) continue;
      const int c = int(i) % C, top = int(i) / C * R, end = std::min(H, top + R);
      int y0 = top, y1 = end - 1;
      while (y0 < end && !cur.cellTexRow(y0)[c]) ++y0;
      while (y1 > y0 && !cur.cellTexRow(y1)[c]) --y1;
      if (y0 == end) continue;
      // Plain is two rows alike: a letter's soft edge shows no texture either.
      const auto plain = [&](int y, int next) {
        return !cur.cellTexRow(y)[c] && !cur.cellTexRow(next)[c] &&
               int(absDiff(cur.cellRow(y)[c], cur.cellRow(next)[c])) <= strict;
      };
      const int lo = std::max(1, y0 - 2 * R), hi = std::min(H - 2, y1 + 2 * R);
      while (y0 > lo && !plain(y0, y0 - 1)) --y0;
      while (y1 < hi && !plain(y1, y1 + 1)) ++y1;
      if (!plain(y0, y0 - 1) || !plain(y1, y1 + 1) || int(absDiff(cur.cellRow(y0)[c], cur.cellRow(y1)[c])) > strict) continue;
      textOn_[i] = cur.cellRow(y0)[c];
      textAt_[i] = frameSerial_;
      const uint32_t rgb0 = cur.sampleRow(y0)[c], rgb1 = cur.sampleRow(y1)[c];
      if (nearBgColour(rgb0, rgb1) && int(absDiff(cur.cellRow(y0)[c], uint16_t(rgbBright(rgb0)))) <= strict &&
          int(absDiff(cur.cellRow(y1)[c], uint16_t(rgbBright(rgb1)))) <= strict) {
        noteBg(stepBg, rgb0, 1);
        ++stepBgAll;
      }
      // And where it came from: after a long step only the frame before
      // shows text of the page in the rows the step brought in.
      const int from = (top + end) / 2 + d;
      if (from < 0 || from >= H) continue;
      const size_t was = size_t(std::min(from / R, blockRowCount_ - 1)) * C + c;
      textOn_[was] = cur.cellRow(y0)[c];
      textAt_[was] = frameSerial_;
    }
    if (!viewMoved_ && stepBgAll >= 16) {
      int stepActive = 0;
      for (const MissedBg& s : stepBg)
        if (s.count && nearBgColour(s.colour, activeBgColour_)) stepActive += s.count;
      // Plain background across rows that actually move (outside pinned bars
      // and side margins): a boxed card or tall code block leaves the page's
      // own colour in the margins beside it, whereas a full-width colour turn
      // clears it from both text and moving rows' margins (#3657).
      std::vector<uint8_t> rowMoved(size_t(Rb), 0);
      for (int br = 0; br < Rb; ++br)
        for (int c = cellLo_; c < cellHi_; ++c) {
          const size_t idx = size_t(br) * C + size_t(c);
          if (move[idx] >= 3 && move[idx] >= 3u * (stay[idx] + stayFlat[idx]) &&
              !stillNow_[idx] && !closed_[idx] && !excl_[idx] && !ghost_[idx]) {
            rowMoved[size_t(br)] = 1;
            break;
          }
        }
      std::array<MissedBg, 16> stepEdge{};
      int rowPlainAll = 0, rowPlainActive = 0, rowEdgeAll = 0, rowEdgeActive = 0;
      const int minEdgeSpan = std::max(8, (cellHi_ - cellLo_) / 2);
      for (int br = 0; br < Rb; ++br) {
        if (!rowMoved[size_t(br)]) continue;
        const int y = std::min(H - 2, br * R + R / 2);
        if (y < 0) continue;
        const uint16_t* cRow0 = cur.cellRow(y);
        const uint16_t* cRow1 = cur.cellRow(y + 1);
        const uint16_t* tRow0 = cur.cellTexRow(y);
        const uint16_t* tRow1 = cur.cellTexRow(y + 1);
        const uint32_t* sRow0 = cur.sampleRow(y);
        const auto plainRgb = [&](int c, uint32_t& outRgb) {
          const size_t idx = size_t(br) * C + size_t(c);
          if (stillNow_[idx] || closed_[idx] || excl_[idx] || ghost_[idx]) return false;
          if (tRow0[c] || tRow1[c] || int(absDiff(cRow0[c], cRow1[c])) > strict) return false;
          const uint32_t rgb = sRow0[c];
          if (int(absDiff(cRow0[c], uint16_t(rgbBright(rgb)))) > strict) return false;
          outRgb = rgb;
          return true;
        };
        int leftC = -1, rightC = -1;
        for (int c = cellLo_; c < cellHi_; ++c) {
          const size_t idx = size_t(br) * C + size_t(c);
          if (stillNow_[idx] || closed_[idx] || excl_[idx] || ghost_[idx]) continue;
          if (leftC < 0) leftC = c;
          rightC = c;
          uint32_t rgb = 0;
          if (plainRgb(c, rgb)) {
            ++rowPlainAll;
            if (nearBgColour(rgb, activeBgColour_)) ++rowPlainActive;
          }
        }
        // A new page colour must reach both side edges of the scrolling area
        // on moving rows so centered cards, panels and code blocks never take
        // over as the page's background (#3657).
        if (leftC >= 0 && rightC - leftC + 1 >= minEdgeSpan) {
          uint32_t colL = 0, colR = 0;
          bool hasL = false, hasR = false;
          for (int c = leftC; c <= std::min(rightC, leftC + 2); ++c)
            if (plainRgb(c, colL)) {
              hasL = true;
              break;
            }
          for (int c = rightC; c >= std::max(leftC, rightC - 2); --c)
            if (plainRgb(c, colR)) {
              hasR = true;
              break;
            }
          if (hasL && hasR && nearBgColour(colL, colR)) {
            noteBg(stepEdge, colL, 1);
            ++rowEdgeAll;
            if (nearBgColour(colL, activeBgColour_)) ++rowEdgeActive;
          }
        }
      }
      // When moving rows' outer edges already left the active colour, require
      // half of moving-text background samples (not 1/16) to match it so thick
      // white letter strokes or bright photo details cannot veto a full-width
      // colour turn while a boxed content column still keeps its colour (#3657).
      const bool stepHasActive =
          rowEdgeAll >= 4 ? 2 * stepActive >= stepBgAll : 16 * stepActive >= stepBgAll;
      if (stepHasActive || (rowPlainAll >= 32 && 8 * rowPlainActive >= rowPlainAll) ||
          (rowEdgeAll >= 4 && 4 * rowEdgeActive >= rowEdgeAll)) {
        activeBgMissRows_ = 0;
        missBg_ = {};
        missBgAll_ = 0;
        missEdge_ = {};
        missEdgeAll_ = 0;
      } else {
        activeBgMissRows_ = capAdd(activeBgMissRows_, std::abs(d));
        for (const MissedBg& s : stepBg)
          if (s.count) noteBg(missBg_, s.colour, s.count);
        missBgAll_ = capAdd(missBgAll_, stepBgAll);
        for (const MissedBg& s : stepEdge)
          if (s.count) noteBg(missEdge_, s.colour, s.count);
        missEdgeAll_ = capAdd(missEdgeAll_, rowEdgeAll);
        if (activeBgMissRows_ >= std::max(1, H / 6) && missBgAll_ >= 32 && missEdgeAll_ >= 8) {
          uint32_t bestCol = 0;
          int bestEdge = 0, bestText = -1;
          for (const MissedBg& s : missEdge_) {
            if (!s.count || nearBgColour(s.colour, activeBgColour_)) continue;
            int edgeTotal = 0;
            for (const MissedBg& t : missEdge_)
              if (t.count && nearBgColour(t.colour, s.colour)) edgeTotal = capAdd(edgeTotal, t.count);
            if (2 * edgeTotal < missEdgeAll_) continue;
            int textTotal = 0;
            for (const MissedBg& t : missBg_)
              if (t.count && nearBgColour(t.colour, s.colour)) textTotal = capAdd(textTotal, t.count);
            // The new colour must also sit behind a meaningful share of moving
            // text, so scrolling side gutters around a boxed content column
            // cannot take over as the page background (#3657).
            if (textTotal <= 0 || 4 * textTotal < missBgAll_) continue;
            if (edgeTotal > bestEdge || (edgeTotal == bestEdge && textTotal > bestText)) {
              bestEdge = edgeTotal;
              bestText = textTotal;
              bestCol = s.colour;
            }
          }
          if (bestEdge > 0) {
            activeBgColour_ = bestCol;
            activeBgCell_ = rgbBright(bestCol);
            // Keep pageSwitched_ set even if the page later returns to
            // pageColour_: behindSeen_ and behindColours_ accumulated every
            // earlier section, so falling back to them would still treat the
            // previous section's colour as the page background.
            pageSwitched_ = true;
            activeBgMissRows_ = 0;
            missBg_ = {};
            missBgAll_ = 0;
            missEdge_ = {};
            missEdgeAll_ = 0;
          }
        }
      }
    }
    // Not in a column where something stood still among the page's rows: what
    // moves there may be that part, come loose (a side menu at the page's end).
    std::vector<uint8_t> stood(size_t(C), 0);
    for (size_t k = 0; k < pinned_.size(); ++k)
      if ((pinned_[k] || released_[k]) && !beyond[k / size_t(C)]) stood[k % size_t(C)] = 1;
    std::vector<size_t> texts;
    for (size_t k = 0; k < textAt_.size(); ++k)
      if (textAt_[k] && frameSerial_ - textAt_[k] <= kAreaFrames && !stood[k % size_t(C)] && !excl_[k] && !ghost_[k]) texts.push_back(k);

    std::vector<uint8_t> flooded(stillNow_.size(), 0);
    std::vector<int> floodId(stillNow_.size(), -1), pageId(stillNow_.size(), -1);
    int regions = 0;
    std::vector<uint8_t> seed(stillNow_.size(), 0), seen(stillNow_.size(), 0);
    for (size_t i = 0; i < seed.size(); ++i) seed[i] = stillNow_[i] || closed_[i];
    std::vector<int> part, stack;
    std::array<int, 256> count{};
    std::array<uint32_t, 256> partRgb{};
    std::array<int, 256> partRgbCount{};
    for (size_t s0 = 0; s0 < seed.size(); ++s0) {
      if (!seed[s0] || seen[s0]) continue;
      // One region that stood still or is pinned, and its background colour.
      part.clear();
      count.fill(0);
      if (pageSwitched_) {
        partRgb.fill(0);
        partRgbCount.fill(0);
      }
      stack.assign(1, int(s0));
      seen[s0] = 1;
      while (!stack.empty()) {
        const int i = stack.back();
        stack.pop_back();
        part.push_back(i);
        const int br = i / C, c = i % C;
        for (int y = br * R; y < std::min(H, (br + 1) * R); y += 2)  // every other row is enough
          if (!cur.cellTexRow(y)[c]) {
            const size_t bin = size_t(std::min(255, cur.cellRow(y)[c] / 64));
            ++count[bin];
            if (pageSwitched_) {
              const uint32_t rgb = cur.sampleRow(y)[c];
              if (int(absDiff(cur.cellRow(y)[c], uint16_t(rgbBright(rgb)))) <= strict) {
                if (partRgbCount[bin] == 0) {
                  partRgb[bin] = rgb;
                  partRgbCount[bin] = 1;
                } else if (nearRgb(partRgb[bin], rgb, 12)) {
                  ++partRgbCount[bin];
                } else if (--partRgbCount[bin] == 0) {
                  partRgb[bin] = rgb;
                  partRgbCount[bin] = 1;
                }
              }
            }
          }
        const int nb[4] = {br > 0 ? i - C : -1, br + 1 < Rb ? i + C : -1, c > 0 ? i - 1 : -1, c + 1 < C ? i + 1 : -1};
        for (int k : nb)
          if (k >= 0 && seed[size_t(k)] && !seen[size_t(k)]) {
            seen[size_t(k)] = 1;
            stack.push_back(k);
          }
      }
      int bg = -1, best = 0;
      uint32_t bgRgb = 0;
      bool hasBgRgb = false;
      for (int v = 0; v < 256; ++v)
        if (count[size_t(v)] > best) {
          best = count[size_t(v)];
          bg = v * 64 + 32;
          bgRgb = partRgb[size_t(v)];
          hasBgRgb = partRgbCount[size_t(v)] > 0;
        }
      // A pinned part's own plain colour (#1538: a cookie banner's sides out
      // to the frame's edges over a page's empty margins) is held back with
      // it unless it is the page's own background so far, also where
      // something of that colour moves with the page in this pair (a dark
      // photo, an advertisement in the banner's colour).
      if (bg < 0 || pageBackground(bg, bgRgb, hasBgRgb)) continue;
      const auto flatOf = [&](size_t i) {
        const int colour = flatRaw(i);
        return colour >= 0 && !pageBackground(colour, flatRgb[i], true) ? colour : -1;
      };
      const int id = regions++;
      // Its own blocks of that colour are where its edge is looked for.
      for (int i : part)
        if (flatOf(size_t(i)) >= 0 && absDiff(uint16_t(flatOf(size_t(i))), uint16_t(bg)) <= tol &&
            (!pageSwitched_ || !hasBgRgb || nearRgb(flatRgb[size_t(i)], bgRgb, 12))) {
          flooded[size_t(i)] = 1;
          floodId[size_t(i)] = id;
        }
      // Its flat blocks of that colour, joined to it. Text on the same colour
      // that moved with the page takes the blocks nearer to it (#3263): Kate's
      // line numbers stand on the grey of the tool bar beside them, and the
      // whole column was held back with that bar.
      // Text seen moving there before counts only in columns where such text
      // moves in this pair too: an advertisement moves with the page until it
      // sticks.
      std::vector<int> page, next;
      std::vector<uint8_t> moves(size_t(C), 0);
      const auto onBg = [&](size_t k) { return absDiff(textOn_[k], uint16_t(bg)) <= tol; };
      for (size_t k : texts)
        if (textAt_[k] == frameSerial_ && onBg(k)) moves[k % size_t(C)] = 1;
      for (size_t k : texts)
        if (moves[k % size_t(C)] && onBg(k) && !stillNow_[k] && !closed_[k]) {
          pageId[k] = id;
          page.push_back(int(k));
        }
      const auto grow = [&](std::vector<int>& from, bool toPage) {
        next.clear();
        for (int i : from) {
          const int br = i / C, c = i % C;
          const int nb[4] = {br > 0 ? i - C : -1, br + 1 < Rb ? i + C : -1, c > 0 ? i - 1 : -1, c + 1 < C ? i + 1 : -1};
          for (int k : nb) {
            if (k < 0 || seed[size_t(k)] || stillNow_[size_t(k)] || pageId[size_t(k)] == id) continue;
            const int fc = flatOf(size_t(k));
            if (fc < 0 || absDiff(uint16_t(fc), uint16_t(bg)) > tol) continue;
            if (pageSwitched_ && hasBgRgb && !nearRgb(flatRgb[size_t(k)], bgRgb, 12)) continue;
            if (toPage) {
              pageId[size_t(k)] = id;
            } else {
              stillNow_[size_t(k)] = 1;
              flooded[size_t(k)] = 1;
              floodId[size_t(k)] = id;
            }
            next.push_back(k);
          }
        }
        from.swap(next);
      };
      for (stack = part; !stack.empty(); grow(stack, false)) grow(page, true);
    }
    // And its edge: a flat block beside a block of its background, of
    // another colour (the banner's border or shadow, half in a cell), one
    // block deep. Not beside a side bar's own edge: the page next to it is
    // the page.
    for (size_t i = 0; i < flooded.size(); ++i) {
      if (!flooded[i]) continue;
      const int br = int(i) / C, c = int(i) % C;
      const int nb[4] = {br > 0 ? int(i) - C : -1, br + 1 < Rb ? int(i) + C : -1, c > 0 ? int(i) - 1 : -1, c + 1 < C ? int(i) + 1 : -1};
      for (int k : nb)
        if (k >= 0 && !stillNow_[size_t(k)] && pageId[size_t(k)] < 0 && flatAt(size_t(k)) >= 0) stillNow_[size_t(k)] = 1;
    }
    // And what its flat inside surrounds (a white button on a dark banner,
    // of the page's own colour, which nothing votes on): what lies between
    // two of its blocks in a block row, up to 32 cells, or in a column, up
    // to 8 blocks.
    if (regions > 0) {
      for (int br = 0; br < Rb; ++br) {
        int lastC = -1, lastId = -1;
        for (int c = 0; c < C; ++c) {
          const int id = floodId[size_t(br) * C + c];
          if (id < 0) continue;
          if (id == lastId && c - lastC > 1 && c - lastC - 1 <= 32)
            for (int k = lastC + 1; k < c; ++k)
              if (pageId[size_t(br) * C + k] < 0) stillNow_[size_t(br) * C + k] = 1;
          lastC = c;
          lastId = id;
        }
      }
      for (int c = 0; c < C; ++c) {
        int lastR = -1, lastId = -1;
        for (int br = 0; br < Rb; ++br) {
          const int id = floodId[size_t(br) * C + c];
          if (id < 0) continue;
          if (id == lastId && br - lastR > 1 && br - lastR - 1 <= 8)
            for (int k = lastR + 1; k < br; ++k)
              if (pageId[size_t(k) * C + c] < 0) stillNow_[size_t(k) * C + c] = 1;
          lastR = br;
          lastId = id;
        }
      }
    }
  }
}

}  // namespace putgd::scroll

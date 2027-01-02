// Bounded ScrollTracker + MemoryCanvas memory-safety workload for ASan/UBSan.
// Exercises forward scrolling, excluded regions, scroll-back, static frames,
// invalid inputs, height caps, and finish() composition without synthetic matrices.
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <QFile>
#include <QFileInfo>

#include "core/ScrollTracker.h"
#include "record/ScrollSession.h"

using namespace putgd::scroll;

namespace {

int g_fail = 0;

void check(const char* name, bool ok) {
  if (!ok) {
    ++g_fail;
    std::fprintf(stderr, "FAIL: %s\n", name);
  }
}

struct Buf {
  int w = 0, h = 0;
  std::vector<uint8_t> px;
  FrameView view() const { return {px.data(), w, h, std::ptrdiff_t(w) * 4}; }
};

// Deterministic high-texture page (width x pageH, BGRx) with distinct row bands.
Buf makePage(int w, int pageH) {
  Buf b{w, pageH, std::vector<uint8_t>(size_t(w) * size_t(pageH) * 4, 240)};
  for (int y = 0; y < pageH; ++y) {
    uint8_t* row = b.px.data() + size_t(y) * size_t(w) * 4;
    const uint32_t rowHash = uint32_t(y / 6) * 2654435761u;
    for (int x = 0; x < w; ++x) {
      // Vary texture across columns and rows so every row band is unique.
      const uint32_t h = rowHash ^ (uint32_t(x / 4) * 2246822519u) ^ (uint32_t(y) * 3266489917u);
      const bool ink = ((y % 18) < 10) && ((h >> 17) & 3) == 0;
      const uint8_t v = ink ? uint8_t(30 + (h & 63)) : uint8_t(230 + ((y + x) & 15));
      row[x * 4 + 0] = v;
      row[x * 4 + 1] = ink ? uint8_t(20 + ((h >> 8) & 79)) : uint8_t(235);
      row[x * 4 + 2] = ink ? uint8_t(40 + ((h >> 16) & 95)) : uint8_t(240);
      row[x * 4 + 3] = 255;
    }
  }
  return b;
}

Buf cropFrame(const Buf& page, int y0, int h, int stickyH = 0) {
  Buf f{page.w, h, std::vector<uint8_t>(size_t(page.w) * size_t(h) * 4)};
  for (int y = 0; y < h; ++y) {
    const int srcY = y < stickyH ? y : y0 + y;
    std::memcpy(f.px.data() + size_t(y) * size_t(page.w) * 4,
                page.px.data() + size_t(srcY) * size_t(page.w) * 4,
                size_t(page.w) * 4);
  }
  return f;
}

// A compositor-scale frame whose source starts between physical rows. GTK 4
// rerasterizes a fractional logical scroll at 125%, so the content moves by a
// non-integer number of stream pixels and every horizontal edge changes phase.
Buf cropFrameFractional(const Buf& page, double y0, int h) {
  Buf f{page.w, h, std::vector<uint8_t>(size_t(page.w) * size_t(h) * 4)};
  const int whole = int(std::floor(y0));
  const double fraction = y0 - whole;
  for (int y = 0; y < h; ++y) {
    const int a = std::clamp(whole + y, 0, page.h - 1);
    const int b = std::clamp(a + 1, 0, page.h - 1);
    const uint8_t* pa = page.px.data() + size_t(a) * size_t(page.w) * 4;
    const uint8_t* pb = page.px.data() + size_t(b) * size_t(page.w) * 4;
    uint8_t* dst = f.px.data() + size_t(y) * size_t(page.w) * 4;
    if (fraction == 0.0) {
      std::memcpy(dst, pa, size_t(page.w) * 4);
      continue;
    }
    const int wb = int(std::lround(fraction * 256.0)), wa = 256 - wb;
    for (int x = 0; x < page.w * 4; ++x) dst[x] = uint8_t((wa * pa[x] + wb * pb[x] + 128) >> 8);
  }
  return f;
}

void testForwardAndStaticAndScrollBack() {
  const int w = 320, h = 240;
  const Buf page = makePage(w, 1200);
  MemoryCanvas canvas(w);
  ScrollTracker tracker(canvas);

  const std::vector<int> steps = {0, 60, 60, 120, 200, 280, 340, 280, 420};
  int placed = 0;
  for (size_t i = 0; i < steps.size(); ++i) {
    Buf f = cropFrame(page, steps[i], h);
    const TrackResult r = tracker.addFrame(f.view(), {}, static_cast<long long>(i) * 33);
    if (i == 2) {
      check("static frame reports NoMovement", r.status == TrackStatus::NoMovement);
    } else {
      check("scrolling frame placed", r.status == TrackStatus::Placed);
      if (r.status == TrackStatus::Placed) {
        ++placed;
        check("placed position matches scroll offset", r.position == steps[i]);
      }
    }
  }
  const TrackTotals totals = tracker.finish();
  check("placed count", placed == 8);
  check("extent covers final frame", totals.top == 0 && totals.bottom == 420 + h);
  const auto img = canvas.image(totals.top, totals.bottom);
  check("canvas image byte size", img.size() == size_t(w) * size_t(totals.bottom - totals.top) * 4);
}

void testInvalidInputsAndHeightCap() {
  const int w = 240, h = 200;
  const Buf page = makePage(w, 900);
  MemoryCanvas canvas(w);
  TrackerOptions opts;
  opts.maxOutputRows = 320;
  ScrollTracker tracker(canvas, opts);

  check("null frame rejected", tracker.addFrame(FrameView{}).status == TrackStatus::Invalid);
  Buf tiny{8, 8, std::vector<uint8_t>(8 * 8 * 4, 0)};
  check("undersized frame rejected", tracker.addFrame(tiny.view()).status == TrackStatus::Invalid);

  Buf first = cropFrame(page, 0, h);
  check("first valid frame placed", tracker.addFrame(first.view()).status == TrackStatus::Placed);

  Buf wrongSize = makePage(w + 16, h);
  check("mismatched width rejected", tracker.addFrame(wrongSize.view()).status == TrackStatus::Invalid);

  bool hitCap = false;
  for (int y = 60; y <= 360; y += 60) {
    Buf f = cropFrame(page, y, h);
    const TrackResult r = tracker.addFrame(f.view());
    if (r.status == TrackStatus::CapReached || tracker.state() == TrackState::Capped) {
      hitCap = true;
      break;
    }
  }
  const TrackTotals totals = tracker.finish();
  check("height cap reached", hitCap && totals.capReached);
  check("output bounded by maxOutputRows", totals.bottom - totals.top <= opts.maxOutputRows);
}

Buf repeatedPage(int period, int height) {
  Buf page = makePage(640, height);
  const int stride = page.w * 4;
  for (int y = period; y < height; ++y)
    std::memcpy(page.px.data() + y * stride, page.px.data() + (y % period) * stride, stride);
  return page;
}

// #1547: a page may look still in over 99.5% of its textured cells.
// The small mark must actually travel with the repeating background.
void testSmallMark() {
  Buf page = repeatedPage(68, 600);
  for (int y = 240; y < 252; ++y)
    std::memset(page.px.data() + (y * page.w + 320) * 4, 0, 16 * 4);
  for (int step : {68, -68, 0}) {
    MemoryCanvas canvas(page.w);
    ScrollTracker tracker(canvas);
    const Buf before = cropFrame(page, 68, 400);
    tracker.addFrame(before.view());
    Buf after = cropFrame(page, 68 + step, 400);
    if (!step) std::memset(after.px.data() + (172 * page.w + 320) * 4, 255, 16 * 4);
    const auto result = tracker.addFrame(after.view());
    check("tiny mark follows a full period only when it moves", result.position == step);
    check("same picture stays put", tracker.addFrame(after.view()).status == TrackStatus::NoMovement);
  }
  for (TrackerHint hint : {TrackerHint{true, 68, 4}, TrackerHint{true, 0, 4, 68, 1}, TrackerHint{true, 0, 4}}) {
    MemoryCanvas canvas(page.w);
    ScrollTracker tracker(canvas);
    tracker.addFrame(cropFrame(page, 0, 400).view());
    const auto moved = tracker.addFrame(cropFrame(page, 68, 400).view(), hint);
    check("mark needs a matching estimate or a sent notch", moved.position == (hint.offset || hint.sentNotches ? 68 : 0));
  }
  // Either direction fits when the two halves exchange places.
  Buf halves = repeatedPage(200, 600);
  for (int y = 240; y < 252; ++y)
    std::memset(halves.px.data() + (y * halves.w + 320) * 4, 0, 16 * 4);
  MemoryCanvas canvas(halves.w);
  ScrollTracker tracker(canvas);
  tracker.addFrame(cropFrame(halves, 0, 400).view());
  check("ambiguous direction stays put", tracker.addFrame(cropFrame(halves, 200, 400).view()).position == 0);
}

// #1847: the first plausible overlap after losing the page may belong
// to another copy of the same table. It must not extend the canvas.
void testLostOverlap() {
  const Buf page = makePage(640, 3200);
  MemoryCanvas canvas(page.w);
  ScrollTracker tracker(canvas);
  auto feed = [&](int y) { return tracker.addFrame(cropFrame(page, y, 400).view()); };
  feed(0);
  feed(1200);
  check("lost after missing the overlap", feed(1800).state == TrackState::Lost);
  Buf lookalike = cropFrame(page, 2500, 400);
  std::memcpy(lookalike.px.data(), page.px.data(), 224 * page.w * 4);
  check("partial stillness cannot reset loss", tracker.addFrame(lookalike.view()).state == TrackState::Lost);
  std::memcpy(lookalike.px.data(), page.px.data() + 240 * page.w * 4, 160 * page.w * 4);
  const auto first = tracker.addFrame(lookalike.view());
  check("one plausible edge stays provisional", first.state == TrackState::Lost && tracker.height() == 400);
  check("a duplicate does not confirm", tracker.addFrame(lookalike.view()).state == TrackState::Lost);
  check("unrelated frame breaks confirmation", feed(1800).state == TrackState::Lost);
  check("old candidate expired", feed(220).state == TrackState::Lost && tracker.height() == 400);
  const auto confirmed = feed(180);
  check("second independent overlap recovers", confirmed.recovered && confirmed.position == 180 && tracker.height() == 580);
  feed(200);
  feed(220);
  feed(240);
  feed(320);
  check("large step has a pending tail", feed(580).position == 580 && tracker.height() == 980);
  feed(1800);
  check("lost after a large step", feed(1800).state == TrackState::Lost);
  // The last step extended the image to 980, but the last 260 rows
  // still await another observation. Only the written rows match.
  Buf tail = cropFrame(page, 2500, 400);
  std::memcpy(tail.px.data(), page.px.data() + 560 * page.w * 4, 160 * page.w * 4);
  check("unwritten tail needs confirmation", tracker.addFrame(tail.view()).state == TrackState::Lost);
  check("return inside the written image", feed(60).position == 60 && tracker.state() == TrackState::Following);
}

// #2703: section headers distinguish the right overlap from a repeated one.
void testFollowingRepeatingTable() {
  constexpr int w = 760, h = 800, rowH = 40;
  auto makeTable = [&](int numRows, bool withHeaders, bool allBandsVary, int extraHeaderRow = -1,
                       bool uniqueRowNumbers = false) {
    Buf page{w, numRows * rowH, std::vector<uint8_t>(size_t(w) * size_t(numRows * rowH) * 4, 255)};
    auto fillRect = [&](int x0, int y0, int x1, int y1, uint8_t r, uint8_t g, uint8_t b) {
      x0 = std::max(0, x0);
      x1 = std::min(w, x1);
      y0 = std::max(0, y0);
      y1 = std::min(page.h, y1);
      for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
          uint8_t* p = &page.px[size_t(y * w + x) * 4];
          p[0] = b;
          p[1] = g;
          p[2] = r;
          p[3] = 255;
        }
    };
    auto drawGlyphs = [&](int x0, int y0, int count, uint32_t seed, uint8_t r, uint8_t g, uint8_t b) {
      for (int i = 0; i < count; ++i) {
        uint32_t v = (seed + uint32_t(i) * 2654435761u) ^ (uint32_t(i) * 2246822519u);
        v = (v ^ (v >> 16)) * 3266489917u;
        for (int dy = 0; dy < 14; ++dy)
          for (int dx = 0; dx < 6; ++dx)
            if ((v >> ((dx + dy * 3) & 31)) & 1u) {
              const int x = x0 + i * 9 + dx, y = y0 + dy;
              if (x >= 0 && x < w && y >= 0 && y < page.h) {
                uint8_t* p = &page.px[size_t(y * w + x) * 4];
                p[0] = b;
                p[1] = g;
                p[2] = r;
                p[3] = 255;
              }
            }
      }
    };
    for (int r = 0; r < numRows; ++r) {
      const int y = r * rowH;
      const bool sep = (withHeaders && ((r <= 55 && r % 10 == 0) || (r > 55 && (r - 55) % 35 == 0))) ||
                       r == extraHeaderRow;
      if (sep) {
        const uint8_t cr = uint8_t(28 + (r * 7) % 60);
        const uint8_t cg = uint8_t(52 + (r * 5) % 50);
        const uint8_t cb = uint8_t(84 + (r * 3) % 60);
        fillRect(0, y, w, y + rowH, cr, cg, cb);
        drawGlyphs(24, y + 12, 48, uint32_t(r + 1) * 7919u, 255, 255, 255);
        for (int bit = 0; bit < 12; ++bit)
          if (((r + 1) >> bit) & 1) fillRect(w - 160 + bit * 12, y + 8, w - 152 + bit * 12, y + 30, 245, 205, 60);
      } else {
        const uint8_t br = (r % 2 == 0) ? 244 : 255;
        const uint8_t bg = (r % 2 == 0) ? 247 : 255;
        const uint8_t bb = (r % 2 == 0) ? 251 : 255;
        fillRect(0, y, w, y + rowH, br, bg, bb);
        fillRect(0, y + rowH - 1, w, y + rowH, 212, 220, 230);
        for (int x : {276, 396, 526}) fillRect(x, y, x + 1, y + rowH, 224, 230, 238);
        const int tpl = r % 5;
        if (allBandsVary) {
          drawGlyphs(20, y + 12, 76, uint32_t(tpl + 11) * 2654435761u, 24, 32, 44);
        } else {
          // Matches sparse_1847_v2: shared row structure + 5-row repeating text
          // across columns, combined with 2-row alternating shading (400 px period).
          drawGlyphs(20, y + 12, 10, 0x51A7u, 24, 32, 44);
          drawGlyphs(110, y + 12, 12, uint32_t(tpl + 1) * 9973u, 24, 32, 44);
          drawGlyphs(290, y + 12, 6, tpl == 1 ? 0x201u : 0x200u, 24, 32, 44);
          drawGlyphs(410, y + 12, 3, uint32_t(tpl + 7) * 3571u, 24, 32, 44);
          drawGlyphs(440, y + 12, 4, 0x4B69u, 24, 32, 44);
          drawGlyphs(540, y + 12, 3, uint32_t(tpl + 19) * 1999u, 24, 32, 44);
          drawGlyphs(570, y + 12, 3, 0x6D73u, 24, 32, 44);
        }
        if (uniqueRowNumbers) {
          for (int bit = 0; bit < 8; ++bit)
            if (((r + 1) >> bit) & 1) fillRect(620 + bit * 8, y + 10, 626 + bit * 8, y + 28, 24, 32, 44);
        }
      }
    }
    return page;
  };
  auto exactImage = [&](const MemoryCanvas& canvas, const Buf& page, long long top, long long bottom) {
    const auto img = canvas.image(top, bottom);
    if (img.size() != size_t(bottom - top) * size_t(w) * 4) return false;
    for (long long y = top; y < bottom; ++y)
      for (int x = 0; x < w; ++x)
        if (std::memcmp(&img[size_t((y - top) * w + x) * 4], &page.px[size_t(y * w + x) * 4], 3) != 0) return false;
    return true;
  };
  auto runExact = [&](const char* label, const Buf& page, const std::vector<int>& ys, long long expectedH, int unsure = 0) {
    MemoryCanvas canvas(w);
    ScrollTracker tracker(canvas);
    bool ok = true;
    for (int y : ys) {
      const auto r = tracker.addFrame(cropFrame(page, y, h).view());
      if (r.status != TrackStatus::Placed || r.state != TrackState::Following || r.position != y) {
        ok = false;
        break;
      }
    }
    const auto totals = tracker.finish();
    check(label, ok && totals.skipped == 0 && totals.top == 0 && totals.bottom == expectedH &&
                     exactImage(canvas, page, totals.top, totals.bottom));
    check((std::string(label) + ": the warning about the order").c_str(), totals.orderUnsure == unsure);
  };

  const Buf tablePage = makeTable(280, true, false);
  runExact("min3 [0,80,160] places exact 960 px page", tablePage, {0, 80, 160}, 960);
  {
    const Buf anchoredNarrow = makeTable(50, true, false, /*extraHeaderRow=*/18);
    // The step is right, and yet the order is called unsure (#2804): +300 fits every
    // row outside these 100, as the page's own step does where a strip appears again.
    runExact("repeating table +700 narrow jump anchored by unique header placed", anchoredNarrow, {0, 700}, 1500, 1);
  }
}

// Draw sparse 5x7-like glyph strokes (thin horizontal/vertical strokes with
// character spacing) so text-column texture density matches real UI fonts
// rather than dense pixel noise.
void drawSparseText(uint8_t* dst, int w, int ry, int yTop, int xStart, int xEnd, uint32_t seed,
                    uint8_t b, uint8_t g, uint8_t r) {
  const int ly = ry - yTop;
  if (ly < 0 || ly >= 7) return;
  for (int x = xStart; x < std::min(w, xEnd); ++x) {
    const int ch = (x - xStart) / 8;
    const int lx = (x - xStart) % 8;
    if (lx >= 5) continue;  // 3 px character gap
    const uint32_t h = seed ^ (uint32_t(ch) * 2246822519u);
    if ((h & 3u) == 0) continue;  // word space
    const bool stroke = (ly == 1 || ly == 5) ? (((h >> (lx + 3)) & 1u) != 0)
                                             : (lx == 1 && ((h >> (ly + 10)) & 1u));
    if (stroke) {
      dst[4 * x + 0] = b;
      dst[4 * x + 1] = g;
      dst[4 * x + 2] = r;
    }
  }
}

// Lines of sparse text over [x0, x1), one every `pitch` rows, none in rows blank0 to blank1.
void drawLines(Buf& page, int x0, int x1, int y0, int y1, int pitch, int blank0, int blank1, uint32_t seed) {
  for (int y = y0; y < y1; ++y) {
    const int line = (y - y0) / pitch, ly = (y - y0) % pitch;
    if (ly >= 14 || (y >= blank0 && y < blank1)) continue;
    drawSparseText(&page.px[size_t(y) * size_t(page.w) * 4], page.w, ly / 2, 0, x0, x1,
                   seed ^ (uint32_t(line + 1) * 2654435761u), 40, 30, 20);
  }
}

// The numbered GTK page of #2828 and #2819: rows of 40 pixels on two
// backgrounds in turn, a label, the number as ten bars and nineteen blocks of
// colour, all as in the recorded frames. A step of 80 pixels leaves more than
// half of the screen looking the same.
Buf makeStripedRows(int w, int rows) {
  constexpr int rowH = 40;
  Buf page{w, rows * rowH, std::vector<uint8_t>(size_t(w) * size_t(rows * rowH) * 4, 255)};
  for (int n = 0; n < rows; ++n) {
    char label[32];
    std::snprintf(label, sizeof label, "Synthetic row %03d", n);
    const int letters = int(std::strlen(label));
    for (int y = 0; y < rowH; ++y)
      for (int x = 0; x < w; ++x) {
        int r = n % 2 ? 235 : 194, g = 212, b = 248;
        const int letter = (x - 24) / 11, lx = (x - 24) % 11, ly = y - 12;
        const int bit = (x - 360) / 56, column = (x - 965) / 16;
        if (x >= 965 && column < 19) {
          const int v = (n * 571 + column * 941 + n * column * 47) % 997;
          r = v * 255 / 996;
          g = 255 - r;
          b = 79;
        } else if (x >= 360 && bit < 10 && (x - 360) % 56 < 52 && y >= 3 && y < 37) {
          r = g = b = n >> bit & 1 ? 20 : 248;
        } else if (x >= 24 && letter < letters && label[letter] != ' ' && lx < 9 && ly >= 0 && ly < 16) {
          uint32_t dots = (uint32_t(uint8_t(label[letter])) * 16 + uint32_t(ly / 4)) * 2654435761u;
          dots = (dots ^ (dots >> 15)) * 2246822519u;
          if ((dots >> (20 + lx / 3)) & 1u) r = 10, g = 15, b = 28;
        }
        uint8_t* px = &page.px[(size_t(n * rowH + y) * size_t(w) + size_t(x)) * 4];
        px[0] = uint8_t(b);
        px[1] = uint8_t(g);
        px[2] = uint8_t(r);
      }
  }
  return page;
}

void fillRect(Buf& f, int x0, int y0, int x1, int y1, int r, int g, int b) {
  for (int y = std::max(0, y0); y < std::min(f.h, y1); ++y)
    for (int x = std::max(0, x0); x < std::min(f.w, x1); ++x) {
      uint8_t* px = &f.px[(size_t(y) * size_t(f.w) + size_t(x)) * 4];
      px[0] = uint8_t(b);
      px[1] = uint8_t(g);
      px[2] = uint8_t(r);
    }
}

// Pixels of its own at every spot, another picture for each number.
void fillNoise(Buf& f, int x0, int y0, int x1, int y1, uint32_t picture) {
  for (int y = std::max(0, y0); y < std::min(f.h, y1); ++y)
    for (int x = std::max(0, x0); x < std::min(f.w, x1); ++x) {
      uint32_t v = (uint32_t(x / 8) * 2654435761u) ^ (uint32_t(y / 3) * 2246822519u) ^ (picture * 3266489917u);
      v = (v ^ (v >> 15)) * 2654435761u;
      uint8_t* px = &f.px[(size_t(y) * size_t(f.w) + size_t(x)) * 4];
      px[0] = uint8_t(v >> 8);
      px[1] = uint8_t(v >> 16);
      px[2] = uint8_t(v >> 24);
    }
}

// A file manager's list (#2822): rows of 52 px on two shades in turn, all with
// one icon, one size and one type, told apart by the number in the name only,
// or by nothing.
constexpr int kFileRow = 52;
Buf makeFileList(int w, int rows, bool numbered = true) {
  Buf page{w, rows * kFileRow, std::vector<uint8_t>(size_t(w) * size_t(rows * kFileRow) * 4, 255)};
  const auto word = [&](int x0, int y0, int letters, uint32_t seed) {
    for (int i = 0; i < letters; ++i)
      for (int part = 0; part < 12; ++part)
        if (((seed + uint32_t(i) * 7u) * 2654435761u >> (part + 8)) & 1)
          fillRect(page, x0 + i * 8 + part % 3 * 2, y0 + part / 3 * 3, x0 + i * 8 + part % 3 * 2 + 2, y0 + part / 3 * 3 + 3, 230, 230, 230);
  };
  // A seven-segment digit, 7 by 13.
  const auto digit = [&](int x, int y, int value) {
    constexpr int lit[] = {0x77, 0x24, 0x5d, 0x6d, 0x2e, 0x6b, 0x7b, 0x25, 0x7f, 0x6f};
    constexpr int box[][4] = {{0, 0, 7, 2}, {0, 0, 2, 7}, {5, 0, 7, 7}, {0, 5, 7, 7}, {0, 6, 2, 13}, {5, 6, 7, 13}, {0, 11, 7, 13}};
    for (int k = 0; k < 7; ++k)
      if ((lit[value] >> k) & 1) fillRect(page, x + box[k][0], y + box[k][1], x + box[k][2], y + box[k][3], 230, 230, 230);
  };
  for (int r = 0; r < rows; ++r) {
    const int y = r * kFileRow, shade = r % 2 ? 30 : 22;
    fillRect(page, 0, y, w, y + kFileRow, shade, shade + 1, shade + 3);
    fillRect(page, 72, y + 4, 106, y + 48, 236, 236, 236);
    for (int line = 0; line < 6; ++line) fillRect(page, 80, y + 18 + line * 4, 96 - line % 3 * 3, y + 19 + line * 4, 140, 140, 140);
    int n = numbered ? r + 1 : 0;
    for (int place = 0; place < 4; ++place, n /= 10) digit(118 + (3 - place) * 9, y + 20, n % 10);
    word(160, y + 20, 13, 5);
    word(w - 300, y + 20, 6, 77);
    word(w - 170, y + 20, 14, 901);
  }
  return page;
}

// #3473: a hand jumps past all that the list last showed. The rows there are as
// alike as before, so several places agree in 0.95 of the cells and more, but for
// each row's number. The frame is refused at all of them, and so are the next.
void testJumpInNumberedFiles() {
  constexpr int w = 760, h = 860;
  const Buf files = makeFileList(w, 140);
  {
    constexpr int rows = 25, more = 9;
    MemoryCanvas canvas(w);
    ScrollTracker tracker(canvas);
    int placed = 0, wrong = 0;
    const int far = 84 + rows * kFileRow + more;
    for (int y : {0, 8, 32, 84, far, far + 24, far + 65}) {
      const auto r = tracker.addFrame(cropFrame(files, y, h).view());
      if (r.status == TrackStatus::Skipped) continue;
      if (r.position == y) ++placed; else ++wrong;
    }
    check("a jump past the numbered rows on screen joins none of them", placed == 4 && !wrong);
  }
}

struct Captured {
  TrackTotals totals;
  std::vector<TrackResult> results;
};

// firstLate: the first frame's time is that much later than its turn.
Captured captureAll(const std::vector<Buf>& frames, const std::vector<TrackerHint>& hints = {}, TrackerRect excluded = {}, bool atRest = true,
                    long long firstLate = 0) {
  MemoryCanvas canvas(frames.front().w);
  ScrollTracker tracker(canvas);
  tracker.setExcluded(excluded);
  Captured c;
  long long at = 0;
  for (size_t i = 0; i < frames.size(); ++i)
    c.results.push_back(tracker.addFrame(frames[i].view(), i < hints.size() ? hints[i] : TrackerHint{}, (at += 100) + (i ? 0 : firstLate)));
  // Done takes the screen once more, a second later.
  if (atRest) c.results.push_back(tracker.addFrame(frames.back().view(), {}, at + 1000));
  c.totals = tracker.finish();
  return c;
}

void checkNoMismatch(const char* name, const Captured& c, int placedAtLeast) {
  check(name, c.totals.mismatched == 0);
  if (c.totals.mismatched) std::fprintf(stderr, "  mismatched %d\n", c.totals.mismatched);
  // The control says nothing when the frames were not followed.
  const auto last = c.results.back().status;
  check((std::string(name) + ": followed").c_str(),
        c.totals.placed >= placedAtLeast && (last == TrackStatus::Placed || last == TrackStatus::NoMovement));
}

void testImageMismatch() {
  {
    // #2828: a notification card over the page's corner, steps of 80 pixels.
    // Every frame looks half still, so none is placed, and the image keeps
    // the first screen only.
    const Buf page = makeStripedRows(1280, 40);
    std::vector<Buf> frames;
    for (int y = 0; y <= 800; y += 80) {
      frames.push_back(cropFrame(page, y, 800));
      fillRect(frames.back(), 975, 0, 1280, 92, 24, 24, 37);
      fillNoise(frames.back(), 990, 20, 1270, 60, 7);
    }
    const Captured c = captureAll(frames);
    check("#2828 the image kept its first screen", c.totals.bottom - c.totals.top == 800);
    check("#2828 the last screen is not in the image", c.totals.mismatched >= 1);
    // A live capture gives its first frame the time at which it starts to
    // follow; the second can have come before that.
    const Captured early = captureAll({frames[0], frames[1]}, {}, {}, true, 400);
    check("one step taken for standing still", early.totals.bottom - early.totals.top == 800);
    check("a first frame with a later time than the second hides nothing", early.totals.mismatched >= 1);
  }
  {
    // #2819: the same rows between a header and a footer that stay.
    const Buf page = makeStripedRows(1280, 40);
    std::vector<Buf> frames;
    for (int y : {0, 80, 160, 240, 320, 240, 160, 240, 320, 400, 480, 560, 640, 720, 800, 880}) {
      Buf f = cropFrame(page, y, 720);
      const Buf body = cropFrame(page, y, 640);
      std::memcpy(&f.px[size_t(40) * size_t(f.w) * 4], body.px.data(), body.px.size());
      fillRect(f, 0, 0, f.w, 40, 41, 64, 99);
      fillRect(f, 0, 680, f.w, 720, 43, 99, 64);
      fillNoise(f, 24, 10, 180, 30, 1);
      fillNoise(f, 24, 690, 180, 710, 2);
      frames.push_back(std::move(f));
    }
    MemoryCanvas canvas(page.w);
    ScrollTracker tracker(canvas);
    long long at = 0;
    for (const auto& f : frames) tracker.addFrame(f.view(), {}, at += 100);
    const auto rest = tracker.addFrame(frames.back().view(), {}, at + 1000);
    check("#2819 stops at the last row", rest.status == TrackStatus::NoMovement && rest.position == 880);
    const auto t = tracker.finish();
    check("#2819 reversal keeps the whole page", t.top == 0 && t.bottom == 1600 && !t.mismatched);
    auto expected = frames.front().px;
    expected.resize(size_t(40) * page.w * 4);
    expected.insert(expected.end(), page.px.begin(), page.px.begin() + 1520 * page.w * 4);
    expected.insert(expected.end(), frames.back().px.end() - 40 * page.w * 4, frames.back().px.end());
    check("#2819 reversal keeps the bars and rows in order", canvas.image(t.top, t.bottom) == expected);

    // Stop on the reversal with a hover highlight over the newly exposed
    // strip. The earlier downward steps already verified these pixels.
    MemoryCanvas reversed(page.w);
    ScrollTracker back(reversed);
    fillRect(frames[5], 400, 56, 440, 72, 255, 0, 0);
    TrackResult last;
    for (int i = 0; i <= 5; ++i) last = back.addFrame(frames[size_t(i)].view(), {}, i * 100);
    const auto end = back.finish();
    check("#2819 follows the return step", end.bottom == 1040 && last.position == 240);
    const auto image = reversed.image(end.top, end.bottom);
    check("#2819 a highlight on return does not replace verified rows",
          image.size() == size_t(1040 * page.w * 4) &&
              std::equal(image.begin(), image.begin() + 1000 * page.w * 4, expected.begin()));
  }
}

// Text at a fractional display scale (#2832): a line is 22.5 rows high, and the
// editor draws every line on whole rows. After an odd number of lines half of
// the lines on the screen moved a row further than the others.
struct UnevenText {
  double pitch = 22.5;
  int w = 900, h = 600;
  int header = 0, side = 0;  // rows and columns that stand still
  int footer = 0;            // rows at the bottom that do too, with short lines close together
  TrackerRect bar;           // put.gd's own bar over the page
  bool shade = false;        // the header is a shade lighter in every other frame
  bool terminal = false;     // every line begins with the same digit, beside a mark that comes and goes
  int markW = 4;             // width in pixels of the left-edge terminal scroll mark
  int prefix = 0;            // repeated timestamp/log prefix width beyond the first digit
  bool whole = false;        // a line that doesn't fit whole at the bottom isn't drawn
  std::function<int(int)> mark;  // how many rows from the bottom the mark takes, by the first line
  bool dense = false;        // no empty lines
  int lines = 400;
  // The text from its first line on, with line `first` at the top of `rows` rows.
  Buf at(int first, int rows) const {
    Buf f{w, rows, std::vector<uint8_t>(size_t(w) * size_t(rows) * 4, 255)};
    for (int i = first; i < lines; ++i) {
      const int y = int(std::lround((i - first) * pitch));
      if (y >= rows || (whole && (i - first + 1) * pitch > rows - footer)) break;
      if (i % 7 == 5 && !dense) continue;  // an empty line
      const uint32_t seed = uint32_t(i + 1) * 2654435761u;
      const int charStart = side + markW + 1;
      const int bodyStart = charStart + std::max(9, prefix);
      for (int k = 0; k < 14 && y + 4 + k < rows; ++k) {
        uint8_t* row = &f.px[size_t(y + 4 + k) * size_t(w) * 4];
        if (terminal) drawSparseText(row, w, k / 2, 0, charStart, bodyStart - 1, 0xFFFFFFFFu, 40, 30, 20);
        drawSparseText(row, w, k / 2, 0, bodyStart, bodyStart + 186 + int(seed >> 23), seed, 40, 30, 20);
      }
    }
    return f;
  }
  Buf screen(int first) const {
    Buf f{w, h, std::vector<uint8_t>(size_t(w) * size_t(h) * 4, 255)};
    const Buf text = at(first, h - header);
    std::memcpy(&f.px[size_t(header) * size_t(w) * 4], text.px.data(), text.px.size());
    if (header) std::memset(f.px.data(), 225 + (shade ? first % 2 : 0), size_t(header) * size_t(w) * 4);
    drawLines(f, 12, 500, 8, header - 8, 26, 0, 0, 77u);
    for (int y = header; y < h && side; ++y) std::memset(&f.px[size_t(y) * size_t(w) * 4], 240, size_t(side) * 4);
    drawLines(f, 12, side - 12, header + 6, header + 300, 31, 0, 0, 91u);
    for (int y = h - (mark ? mark(first) : (first % 4 + 3) * 60); y < h && terminal; ++y)
      std::memset(&f.px[(size_t(y) * size_t(w) + size_t(side)) * 4], 120, size_t(markW) * 4);
    for (int y = h - footer; y < h; ++y) std::memset(&f.px[size_t(y) * size_t(w) * 4], 235, size_t(w) * 4);
    drawLines(f, 12, 120, h - footer + 6, h, 16, 0, 0, 55u);
    for (int y = bar.y; y < bar.y + bar.h; ++y)  // no two of its rows are the same
      std::memset(&f.px[(size_t(y) * size_t(w) + size_t(bar.x)) * 4], 60 + y % 16 * 9, size_t(bar.w) * 4);
    return f;
  }
};

// Every line once and whole, on the rows its number gives it: compared pixel by
// pixel with the text drawn in one piece.
void checkUnevenText(const char* name, const UnevenText& text, const std::vector<int>& firstLines) {
  MemoryCanvas canvas(text.w);
  ScrollTracker tracker(canvas);
  tracker.setExcluded(text.bar);
  int most = 0, placed = 0;
  long long at = 0, last = 0;
  Buf screen;
  for (int first : firstLines) {
    screen = text.screen(first);
    placed += tracker.addFrame(screen.view(), {}, at += 100).status != TrackStatus::Skipped;
    last = tracker.addFrame(screen.view(), {}, at += 100).position;  // the screen at rest
    most = std::max(most, first);
  }
  const FrameView shown = screen.view();
  const TrackTotals totals = tracker.finish(&shown);
  const long long rows = std::lround(most * text.pitch) + text.h;
  check((std::string(name) + ": every step is followed").c_str(), placed == int(firstLines.size()));
  // A row off is the rounding; it must not add up.
  check((std::string(name) + ": the place doesn't drift").c_str(), std::llabs(last - std::lround(firstLines.back() * text.pitch)) <= 1);
  check((std::string(name) + ": nothing is reported as doubtful").c_str(), totals.mismatched == 0);
  const std::vector<uint8_t> got = canvas.image(0, rows);
  const Buf want = text.at(0, int(rows) - text.header);
  const auto hidden = [&](long long y, int x) {  // by the bar on the last screen
    y -= rows - text.h;
    return y >= text.bar.y && y < text.bar.y + text.bar.h && x >= text.bar.x && x < text.bar.x + text.bar.w;
  };
  long long wrong = 0;
  for (int y = text.header; y < rows - text.footer; ++y)
    for (int x = text.side + (text.terminal ? text.markW : 0); x < text.w; ++x)
      wrong += !hidden(y, x) && std::memcmp(&got[(size_t(y) * size_t(text.w) + size_t(x)) * 4],
                                            &want.px[(size_t(y - text.header) * size_t(text.w) + size_t(x)) * 4], 3) != 0;
  check((std::string(name) + ": every line is there once and whole").c_str(), wrong == 0 && totals.bottom == rows);
  if (wrong != 0 || totals.bottom != rows)
    std::fprintf(stderr, "  %lld pixels differ, %lld rows instead of %lld\n", wrong, totals.bottom, rows);
}

void testRepeatedStrip() {
  constexpr int w = 400, h = 800;
  const Buf page = makePage(w, 2200);
  Buf rows{w, 2200, std::vector<uint8_t>(size_t(w) * 2200 * 4)};  // every 400 rows alike but for the first 120 of each
  for (int y = 0; y < rows.h; ++y)
    std::memcpy(&rows.px[size_t(y) * w * 4], &page.px[size_t(y % 400 < 120 ? y : y % 400) * w * 4], size_t(w) * 4);
  struct Case {
    const char* name;
    const Buf* page;
    double from, to;
    int strip;  // rows that both screens' far ends show
    TrackerHint hint;
    int placed;  // zero means ambiguous
    int decoration = 0;  // excluded bar or scrollbar outside the voting columns
  };
  const TrackerHint none;
  const std::vector<Case> cases = {
      {"down with an excluded bar", &page, 400, 486, 100, none, 86, 1},
      {"down by a part of a row", &page, 400, 507.5, 80, none, 0},
      {"down for real on a page that repeats", &rows, 100, 600, 0, none, 500},
  };
  for (const Case& c : cases) {
    Buf first = cropFrameFractional(*c.page, c.from, h);
    Buf second = cropFrameFractional(*c.page, c.to, h);
    const size_t row = size_t(w) * 4;
    const bool down = c.to > c.from;
    if (c.strip)
      std::memcpy(&second.px[down ? size_t(h - c.strip) * row : 0], &first.px[down ? 0 : size_t(h - c.strip) * row], size_t(c.strip) * row);
    MemoryCanvas canvas(w);
    ScrollTracker tracker(canvas);
    if (c.decoration) {
      const int x = c.decoration == 1 ? w - 80 : w - 8;
      const int width = c.decoration == 1 ? 72 : 8;
      const int top = c.decoration == 1 ? 400 : 0;
      const int rows = c.decoration == 1 ? 28 : h;
      if (c.decoration == 1) tracker.setExcluded({x, top, width, rows});
      for (int y = top; y < top + rows; ++y) {
        std::fill_n(first.px.data() + (size_t(y) * w + x) * 4, width * 4, uint8_t(235));
        std::fill_n(second.px.data() + (size_t(y) * w + x) * 4, width * 4, uint8_t(40));
      }
    }
    tracker.addFrame(first.view(), {}, 0);
    const TrackResult r = tracker.addFrame(second.view(), c.hint, 100);
    if (!c.placed) {
      check("fractional repeat stays ambiguous", r.status == TrackStatus::Skipped && r.reason == SkipReason::Ambiguous);
      check("persistent ambiguity loses tracking", tracker.addFrame(second.view(), c.hint, 200).state == TrackState::Lost);
    }
    const TrackTotals totals = tracker.finish();
    const auto named = [&](const char* what) { return std::string("a strip shown again, ") + c.name + ": " + what; };
    if (c.placed)
      check(named("correct step").c_str(), r.status == TrackStatus::Placed && r.offset == c.placed && !totals.skipped);
    check(named("correct extent").c_str(), totals.top == std::min(0, c.placed) && totals.bottom == h + std::max(0, c.placed));
    check(named("no reversed join").c_str(), !totals.orderUnsure);
  }
}

// #2706: the page has two backgrounds, and both the left rail and the
// footer cut through a cell. Compare against the unoccluded page, including
// the narrow edges where the row numbers alone would miss a strip of bar.
void testPinnedPane(int step) {
  constexpr int w = 1620, h = 892, left = 225, header = 56, footer = 62, view = h - header - footer;
  constexpr int rows = 60 * 40, stride = w * 4;
  Buf frame{w, h, std::vector<uint8_t>(h * stride, 255)};
  const auto paint = [](uint8_t* row, int x0, int x1, uint32_t colour) {
    for (int x = x0; x < x1; ++x) std::memcpy(row + x * 4, &colour, 4);
  };
  for (int y = 0; y < h; ++y) paint(frame.px.data() + y * stride, 0, w, 0xff161b26u);
  for (int y : {20, h - 42})
    for (int k = 0; k < 14; ++k)
      drawSparseText(frame.px.data() + (y + k) * stride, w, k / 2, 0, left + 12, left + 390, 77, 240, 240, 240);
  Buf body{w, rows, std::vector<uint8_t>(rows * stride)};
  for (int y = 0; y < rows; ++y) {
    auto* row = body.px.data() + y * stride;
    paint(row, 0, w, 0xff161b26u);
    paint(row, left, w - 170, 0xff232730u);
    paint(row, left, left + 600, y % 40 ? 0xffffffffu : 0xff000000u);
    const unsigned id = unsigned(y / 40);
    for (int bit = 0; bit < 16; ++bit)
      if ((id >> bit) & 1u) paint(row, left + 10 + 12 * bit, left + 19 + 12 * bit, 0xff000000u);
    drawSparseText(row, w, (y % 40) / 2, 6, left + 240, left + 340, id * 2654435761u, 0, 0, 0);
  }
  MemoryCanvas canvas(w);
  ScrollTracker tracker(canvas);
  long long time = 0;
  for (int pos = 0;; pos = std::min(pos + step, rows - view)) {
    std::memcpy(frame.px.data() + header * stride, body.px.data() + pos * stride, view * stride);
    const auto result = tracker.addFrame(frame.view(), {}, time += 100);
    check("pane follows every row", result.position == pos);
    if (pos == rows - view) break;
  }
  const auto totals = tracker.finish();
  check("pane height and tracking", totals.top == 0 && totals.bottom == header + rows + footer &&
        !totals.skipped && !totals.recovered && !totals.mismatched && !totals.orderUnsure);
  const auto got = canvas.image(0, header + rows + footer);
  const auto equal = [](const uint8_t* a, const uint8_t* b, int pixels) {
    for (int i = 0; i < pixels; ++i)
      if (std::memcmp(a + 4 * i, b + 4 * i, 3)) {
        std::fprintf(stderr, "diff %d,%d got %d want %d\n", i % w, i / w, a[4 * i], b[4 * i]);
        return false;
      }
    return true;
  };
  check("pane header appears once", equal(got.data(), frame.px.data(), header * w));
  check("pane footer appears once", equal(got.data() + (header + rows) * stride, frame.px.data() + (h - footer) * stride, footer * w));
  check("pane body matches every source pixel", equal(got.data() + header * stride, body.px.data(), rows * w));
}

// A document at 150% (#4091): Okular rounds the page's left edge for every place it
// scrolls to, so the whole page can be drawn a pixel further to the side than before.
struct SidePage {
  static constexpr int w = 1000, h = 700, pitch = 30, rows = 5000;
  int scrollBar = 0;  // columns at the right that stand still, with a thumb that moves
  TrackerRect bar;    // put.gd's own bar over the page
  int border = 0;     // rows at the top that stand still
  int wide = rows;    // from this line on they are longer than any before
  // Rows [y0, y0 + height) of the document, drawn `side` pixels further to the right.
  Buf at(int y0, int height, int side) const {
    Buf f{w, height, std::vector<uint8_t>(size_t(w) * size_t(height) * 4, 255)};
    for (int y = 0; y < height; ++y) {
      uint8_t* row = &f.px[size_t(y) * size_t(w) * 4];
      const int line = (y0 + y) / pitch, ly = (y0 + y) % pitch;
      const uint32_t seed = uint32_t(line + 1) * 2654435761u;
      for (int x = 0; x < 560 + int(seed >> 24) / (line < wide ? 4 : 1) + (line < wide ? 0 : 60) && line % 9 != 8 && ly < 18; ++x) {  // strokes three pixels wide
        const uint32_t h = (seed ^ uint32_t(x / 3) * 2246822519u ^ uint32_t(ly) * 3266489917u) * 2654435761u;
        if (h >> 30 == 0) std::memset(row + (60 + side + x) * 4, 30, 4);
      }
      for (int x : {30 + side, w - 60 + side})  // the page's edges
        if (x >= 0 && x < w) std::memset(row + x * 4, 90, 4);
      for (int x = w - scrollBar; x < w; ++x) {
        const int thumb = y0 / 10;
        std::memset(row + x * 4, y >= thumb && y < thumb + 90 ? 120 : 225, 4);
      }
      if (y < border) std::memset(row, 120, size_t(w) * 4);
      for (int x = bar.x; x < bar.x + bar.w && y >= bar.y && y < bar.y + bar.h; ++x) std::memset(row + x * 4, 60 + (x / 9 * 31 + y * 7) % 180, 4);
    }
    return f;
  }
};

// Where the page is and how far to the side, frame by frame. `follows` of them are; from
// the next one on the page is lost.
void checkSidePage(const char* name, const SidePage& page, const std::vector<std::pair<int, int>>& frames, size_t follows) {
  MemoryCanvas canvas(SidePage::w);
  ScrollTracker tracker(canvas);
  tracker.setExcluded(page.bar);
  long long time = 0;
  int bottom = 0;
  bool right = true, lost = false;
  Buf now;
  for (size_t i = 0; i < frames.size(); ++i) {
    now = page.at(frames[i].first, SidePage::h, frames[i].second);
    const TrackResult r = tracker.addFrame(now.view(), {}, time += 100);
    if (i < follows) {
      right &= r.status == TrackStatus::Placed && r.position == frames[i].first;
      bottom = std::max(bottom, frames[i].first + SidePage::h);
    } else {
      right &= r.status != TrackStatus::Placed;
    }
    lost = tracker.addFrame(now.view(), {}, time += 100).state == TrackState::Lost;
  }
  const FrameView shown = now.view();
  const TrackTotals totals = tracker.finish(follows == frames.size() ? &shown : nullptr);
  check((std::string(name) + (follows == frames.size() ? ": every step is followed" : ": it is refused")).c_str(),
        right && lost == (follows < frames.size()));
  check((std::string(name) + ": the height is right").c_str(), totals.top == 0 && totals.bottom == bottom && !totals.mismatched);
  // Pixel by pixel the document in one piece, on the columns of the first frame. The
  // last screen's bar hides what is under it.
  const std::vector<uint8_t> got = canvas.image(0, bottom);
  SidePage all = page;
  all.scrollBar = 0;
  all.bar = {};
  const Buf want = all.at(0, bottom, frames[0].second);
  int differ = 0;
  for (int y = 0; y < bottom; ++y)
    for (int x = 0; x < SidePage::w - 40; ++x) {
      const int sy = y - frames.back().first;
      if (sy >= page.bar.y && sy < page.bar.y + page.bar.h && x >= page.bar.x - 8 && x < page.bar.x + page.bar.w + 8) continue;
      const size_t at = (size_t(y) * size_t(SidePage::w) + size_t(x)) * 4;
      if (std::memcmp(&got[at], &want.px[at], 3) && !differ++)
        std::fprintf(stderr, "  %s: first at %d,%d\n", name, x, y);
    }
  check((std::string(name) + ": no step to the side in the picture").c_str(), differ == 0);
  if (differ) std::fprintf(stderr, "  %s: %d pixels differ\n", name, differ);
}

void testSidePage() {
  const std::vector<std::pair<int, int>> steps = {{0, 0},    {90, 1},   {180, 0},  {450, 1},  {720, 1}, {600, 0},
                                                  {870, 1},  {960, 1},  {1230, 0}, {1500, 0}, {1590, 1}};
  std::vector<std::pair<int, int>> far;
  for (int i = 0; i < 4; ++i) far.push_back({i * 90, i * 40 - 60});
  SidePage plain;
  checkSidePage("a page a pixel to the right in some places", plain, steps, steps.size());
  checkSidePage("a page that moves far to the side", plain, far, 1);
  const Buf first = plain.at(0, SidePage::h, 0), second = plain.at(0, SidePage::h, 1);
  MemoryCanvas canvas(SidePage::w);
  ScrollTracker tracker(canvas);
  tracker.addFrame(first.view(), {}, 0);
  check("a page that only moves to the side is not scrolled", tracker.addFrame(second.view(), {}, 100).status != TrackStatus::Placed);
  check("a page that only moves to the side adds nothing", tracker.finish().bottom == SidePage::h);
}

void testUnevenLines() {
  testPinnedPane(198);
  const std::vector<int> back = {0, 3, 6, 9, 14, 19, 16, 13, 8, 3, 0, 5, 12, 19, 26};
  UnevenText plain;
  checkUnevenText("lines of 22.5 rows, down and up", plain, back);
}

// #3659: a box opens between paragraphs. The part below it moves by a
// different amount, even when the wheel predicts the upper part exactly.
void testArticleInsert() {
  constexpr int W = 640, H = 892, box = 130;
  const Buf page = makePage(W, 2400);
  {
    constexpr int at = 1250;
    Buf expanded = page;
    expanded.px.insert(expanded.px.begin() + at * W * 4, box * W * 4, 190);
    expanded.h += box;
    for (bool opening : {false, true}) {
      const int changeAt = opening ? 800 : 1000;  // See below the box before it closes.
      std::vector<Buf> frames;
      for (int y = 0; y <= 1400; y += 100)
        frames.push_back(cropFrame((y >= changeAt) == opening ? expanded : page, y, H));
      for (bool automatic : {false, true}) {
        std::vector<TrackerHint> hints(frames.size());
        if (automatic) std::fill(hints.begin() + 1, hints.end(), TrackerHint{true, 100, 20, 100, 1, true});
        const Captured c = captureAll(frames, hints);
        check("#3659 warn when an insert moves the lower lines separately", c.totals.mismatched > 0);
      }
      // The right column scrolls with the page, unaffected by the insert.
      if (opening) {
        for (size_t i = 8; i < frames.size(); ++i)
          for (int row = 0; row < H; ++row) {
            const size_t p = size_t((row + 1) * W - 150) * 4;
            std::memcpy(frames[i].px.data() + p, page.px.data() + i * 100 * W * 4 + p, 150 * 4);
          }
        check("#3659 insert beside a scrolling column", captureAll(frames).totals.mismatched > 0);
      }
    }
  }
  // A late picture fills an existing space. No lines moved apart.
  std::vector<Buf> frames;
  for (int y = 0; y <= 1400; y += 100) {
    Buf f = cropFrame(page, y, H, 52);
    if (y < 800) fillRect(f, 0, 1250 - y, W, 1380 - y, 190, 190, 190);
    frames.push_back(std::move(f));
  }
  checkNoMismatch("#3659 late picture under a fixed header", captureAll(frames), 14);

  // The header at 740 moves only 40 px on the step from 700 to 800.
  frames.clear();
  for (int y = 0; y <= 1400; y += 100) {
    Buf f = cropFrame(page, y, H);
    if (y > 740) std::memcpy(f.px.data(), page.px.data() + 740 * W * 4, 60 * W * 4);
    frames.push_back(std::move(f));
  }
  checkNoMismatch("#3659 header sticks partway through a step", captureAll(frames), 15);
  frames.resize(9);
  std::reverse(frames.begin(), frames.end());
  checkNoMismatch("#3659 header comes loose on the first step", captureAll(frames), 9);

  // A partial redraw shows two strips at different offsets. Neither
  // strip makes it into the image when the tracker rejects the frame.
  frames.clear();
  for (int y = 0; y <= 1400; y += 100) {
    if (y == 800) {
      Buf partial = cropFrame(page, y, H);
      fillNoise(partial, 0, 0, W, H, 5);
      for (int row : {260, 340})
        std::memcpy(partial.px.data() + (row == 260 ? row : row + box) * W * 4,
                    page.px.data() + (y + row) * W * 4, 80 * W * 4);
      frames.push_back(std::move(partial));
    }
    frames.push_back(cropFrame(page, y, H));
  }
  const Captured c = captureAll(frames);
  check("#3659 partial redraw skipped", c.results[8].status == TrackStatus::Skipped);
  checkNoMismatch("#3659 rejected insert", c, 15);
  std::vector<TrackerHint> hints(frames.size(), TrackerHint{true, 100, 20, 100, 1, true});
  hints[9] = {true, 0, 0, 100, 0, true};
  const Captured automatic = captureAll(frames, hints);
  check("#3659 auto-scroll skips partial redraw", automatic.results[8].status == TrackStatus::Skipped);
  checkNoMismatch("#3659 next placement agrees with the wheel", automatic, 15);
}

void fillBox(Buf& b, int x0, int y0, int x1, int y1, uint32_t rgb) {
  for (int y = std::max(0, y0); y < std::min(b.h, y1); ++y)
    for (int x = x0; x < x1; ++x)
      for (int c = 0; c < 3; ++c) b.px[(size_t(y) * size_t(b.w) + size_t(x)) * 4 + size_t(c)] = uint8_t(rgb >> (8 * c));
}

// Made-up letters, each the same wherever it stands: rows of three dots.
void drawLetters(Buf& b, int x, int y, const std::string& what, uint32_t rgb, int letter, int letterRows) {
  const int dot = letter / 4;
  for (size_t k = 0; k < what.size(); ++k)
    for (int row = 0; what[k] != ' ' && row < letterRows; row += 2)
      for (int column = 0; column < 3; ++column) {
        uint32_t bits = (uint32_t(uint8_t(what[k])) * 16u + uint32_t(row / 2)) * 2654435761u;
        bits = (bits ^ (bits >> 15)) * 2246822519u;
        const int left = x + int(k) * letter + column * dot;
        if ((bits >> (20 + column)) & 1u) fillBox(b, left, y + row, left + dot, y + row + 2, rgb);
      }
}

// A terminal that lets the wallpaper through, with text in its left part only:
// nothing moves beside the text, and no column there has one colour. A line at
// the edge, one pixel wide, must not colour all of it (#4679).
void testWallpaperBesideText() {
  constexpr int W = 901, H = 640, kText = 480, kStep = 120, kFrames = 12;
  constexpr uint32_t kGround = 0x1B1B26u, kLine = 0x333333u;
  const int pageH = (kFrames - 1) * kStep + H;
  // Four shades a step apart, none of them in more than a third of a column.
  const auto wallpaper = [](int x, int y) { return kGround + 0x010101u * uint32_t((x / 40 + y / 37) % 4); };
  Buf page{W, pageH, std::vector<uint8_t>(size_t(W) * size_t(pageH) * 4, 255)};
  fillBox(page, 0, 0, W, pageH, kGround);
  for (int y = 6, k = 1; y + 14 < pageH; y += 24, ++k) drawLetters(page, 12, y, std::to_string(uint32_t(k) * 2654435761u) + " made up line of text", 0xA9B1D6u, 12, 14);
  MemoryCanvas canvas(W);
  ScrollTracker tracker(canvas);
  bool followed = true;
  for (int k = 0; k < kFrames; ++k) {
    Buf f = cropFrame(page, k * kStep, H);
    for (int y = 0; y < H; ++y)
      for (int x = 0; x < W; ++x)
        if (x == W - 1) fillBox(f, x, y, x + 1, y + 1, kLine);
        else if (!std::memcmp(&f.px[(size_t(y) * W + size_t(x)) * 4], &kGround, 3)) fillBox(f, x, y, x + 1, y + 1, wallpaper(x, y));
    const TrackResult r = tracker.addFrame(f.view(), {}, static_cast<long long>(k) * 100);
    followed &= r.status == TrackStatus::Placed && r.position == k * kStep;
  }
  const TrackTotals t = tracker.finish();
  check("the text over the wallpaper is followed", followed && t.top == 0 && t.bottom == pageH);
  if (t.bottom - t.top != pageH) return;
  const auto image = canvas.image(t.top, t.bottom);
  int grey = 0;
  for (int y = 0; y < pageH; ++y)
    for (int x = kText; x < W - 1; ++x) grey += !std::memcmp(&image[(size_t(y) * W + size_t(x)) * 4], &kLine, 3);
  check("a line at the edge doesn't colour the wallpaper beside the text (#4679)", grey == 0);
  if (grey) std::fprintf(stderr, "  %d pixels have the line's colour\n", grey);
}

// #3759: a new message moves the list between two wheel turns. The heading
// and input stay put. Neither may be separated from the messages.
void testLiveChatSnapshot() {
  constexpr int W = 960, left = 640;
  const auto chat = [](Buf& f, int H, int offset) {
    fillBox(f, left, 0, W, f.h, 0x1b1b21);
    fillBox(f, left, 0, W, 40, 0x2b2b31);
    fillBox(f, left + 12, H - 54, W - 12, H - 12, 0x37373f);
    for (int j = 0; j < (H - 112) / 32; ++j) {
      const int y = 56 + j * 32;
      const unsigned id = unsigned(j + offset);
      fillBox(f, left + 12, y, left + 28, y + 16, id % 2 ? 0x9147ff : 0x50cd88);
      drawLetters(f, left + 40, y, std::to_string(2654435761u * (id + 1)), 0xeeeeee, 16, 16);
    }
  };
  struct Case { int height, stride, jump, mode; };
  // mode: 0 = single jump at step 6, 1 = coincide step 4 + distinct step 8,
  // 2 = jump at rest, 3 = jump on final step, 4 = two consecutive matching jumps,
  // 5 = excluded bar covering right half of chat, 6 = bar covering 90% of chat.
  constexpr Case cases[] = {
      {560, 61, 1, 0}, {560, 64, 2, 0}, {560, 61, 17, 0}, {560, 64, 1, 1},
      {560, 61, 1, 2}, {560, 64, 2, 3}, {560, 64, 2, 4},  {560, 61, 1, 5},
      {560, 61, 1, 6},
  };
  for (const auto& [H, stride, jump, mode] : cases) {
    constexpr int steps = 12;
    const Buf page = makePage(W, H + steps * stride);
    MemoryCanvas canvas(W);
    ScrollTracker tracker(canvas);
    if (mode == 5) tracker.setExcluded({left + 160, H - 64, W - left - 160, 64});
    if (mode == 6) tracker.setExcluded({left + 24, H - 52, W - left - 32, 40});
    Buf frame;
    for (int k = 0; k <= steps; ++k) {
      if (mode == 2 && k == 6) {
        // Chat ticks while the page stands still between wheel bursts.
        frame = cropFrame(page, (k - 1) * stride, H);
        chat(frame, H, jump);
        tracker.addFrame(frame.view(), {}, k * 200 - 100);
      }
      frame = cropFrame(page, k * stride, H);
      int off = 0;
      if (mode == 1) off = k < 4 ? 0 : k < 8 ? 2 : 3;  // step 4 matches stride (64px); step 8 does not (32px)
      else if (mode == 3) off = k < steps ? 0 : jump;
      else if (mode == 4) off = k < 6 ? 0 : k < 7 ? jump : 2 * jump;
      else off = k < 6 ? 0 : jump;
      chat(frame, H, off);
      const auto result = tracker.addFrame(frame.view(), {}, k * 200);
      check("live chat follows the article", result.status == TrackStatus::Placed && result.position == k * stride);
    }
    const auto screen = frame.view();
    const auto t = tracker.finish(&screen);
    if (jump == 2 || mode == 5 || mode == 6) {
      check("ambiguous or bar-covered live chat warns", t.mismatched > 0);
    } else {
      Buf expected = page;
      chat(expected, H, 0);
      check("live chat keeps one snapshot and its own background", canvas.image(t.top, t.bottom) == expected.px);
      check("restored chat stays quiet", !t.mismatched);
    }
  }
  // Same-ground chat whose centered header title and left/right bottom controls
  // never share the same 8px column must still be restored whole (#3759).
  {
    constexpr int H = 560, stride = 61, steps = 12;
    const auto sameGroundChat = [](Buf& f, int h, int offset) {
      fillBox(f, left, 0, W, f.h, 0xffffff);
      fillBox(f, left, 0, left + 2, f.h, 0xd4d4d8);
      drawLetters(f, left + 124, 12, "CHAT", 0x18181b, 16, 16);
      fillBox(f, left + 8, h - 42, left + 72, h - 14, 0x3f3f46);
      fillBox(f, W - 88, h - 42, W - 16, h - 14, 0x9147ff);
      for (int j = 0; j < (h - 112) / 32; ++j) {
        const int y = 56 + j * 32;
        const unsigned id = unsigned(j + offset);
        fillBox(f, left + 8, y, left + 24, y + 16, id % 2 ? 0x9147ff : 0x50cd88);
        drawLetters(f, left + 36, y, std::to_string(2654435761u * (id + 1)), 0x18181b, 16, 16);
      }
    };
    const Buf page = makePage(W, H + steps * stride);
    MemoryCanvas canvas(W);
    ScrollTracker tracker(canvas);
    Buf frame;
    for (int k = 0; k <= steps; ++k) {
      frame = cropFrame(page, k * stride, H);
      sameGroundChat(frame, H, k < 6 ? 0 : 1);
      tracker.addFrame(frame.view(), {}, k * 200);
    }
    const auto screen = frame.view();
    const auto t = tracker.finish(&screen);
    Buf expected = page;
    sameGroundChat(expected, H, 0);
    const auto out = canvas.image(t.top, t.bottom);
    bool rgbMatch = out.size() == expected.px.size();
    for (size_t i = 0; rgbMatch && i < out.size(); i += 4)
      rgbMatch = out[i] == expected.px[i] && out[i + 1] == expected.px[i + 1] && out[i + 2] == expected.px[i + 2];
    check("same-ground chat with split header/footer chrome stays whole", rgbMatch && !t.mismatched);
  }
  // A sticky header button (alone or paired with a floating corner button) over
  // a plain margin with coloured bands or a flat/textured footer arriving in one
  // large step must not be misread as a changing full-height pane (#3759).
  struct PlainMarginCase { int stride, steps; bool bothEnds, hasBand, texFooter; };
  constexpr PlainMarginCase marginCases[] = {
      {60, 10, false, true, false}, {60, 10, true, true, false}, {120, 6, true, false, true},
  };
  for (const auto& [stride, steps, bothEnds, hasBand, texFooter] : marginCases) {
    constexpr int H = 560;
    const int total = H + steps * stride;
    Buf page = makePage(W, total);
    fillBox(page, left, 0, W, total, 0xffffff);
    if (hasBand) fillBox(page, left, 420, W, 560, 0xdbeafe);
    fillBox(page, left, total - 110, W, total, 0x1e2430);
    if (texFooter)
      for (int fy = total - 104; fy < total - 12; fy += 20)
        drawLetters(page, left + 16, fy, "FOOTERLINK", 0xf8fafc, 16, 16);
    MemoryCanvas canvas(W);
    ScrollTracker tracker(canvas);
    Buf frame;
    for (int k = 0; k <= steps; ++k) {
      frame = cropFrame(page, k * stride, H);
      fillBox(frame, left + 24, 8, left + 168, 40, 0x2563eb);
      drawLetters(frame, left + 36, 16, "SIGNUP", 0xffffff, 16, 16);
      if (bothEnds) {
        fillBox(frame, left + 24, H - 48, left + 168, H - 16, 0x2563eb);
        drawLetters(frame, left + 36, H - 40, "HELP", 0xffffff, 16, 16);
      }
      tracker.addFrame(frame.view(), {}, k * 200);
    }
    const auto screen = frame.view();
    const auto t = tracker.finish(&screen);
    const auto out = canvas.image(t.top, t.bottom);
    check("sticky header button keeps plain footer intact",
          out[(size_t(total - 80) * W + size_t(left + 80)) * 4 + 2] == 0x1e ||
              out[(size_t(total - 80) * W + size_t(left + 80)) * 4 + 2] == 0xf8);
    if (hasBand)
      check("sticky header button keeps plain band intact",
            out[(size_t(490) * W + size_t(left + 80)) * 4 + 2] == 0xdb);
  }
  // A sticky header button (alone or with a bottom corner button) above a short
  // right rail that scrolls away leaving blank margin must not trigger the
  // ambiguous-chat warning (#3759).
  for (const bool bothEnds : {false, true}) {
    constexpr int H = 560, steps = 8;
    const int stride = bothEnds ? 224 : 60, total = H + steps * stride;
    Buf page = makePage(W, total);
    fillBox(page, left, 0, W, total, 0xffffff);
    const int railY = bothEnds ? 320 : 60;
    for (int j = 0; j < 5; ++j)
      drawLetters(page, left + 24, railY + j * 32, "RAIL" + std::to_string(j), 0x222222, 16, 16);
    MemoryCanvas canvas(W);
    ScrollTracker tracker(canvas);
    Buf frame;
    for (int k = 0; k <= steps; ++k) {
      frame = cropFrame(page, k * stride, H);
      fillBox(frame, left + 24, 8, left + 168, 40, 0x2563eb);
      drawLetters(frame, left + 36, 16, "SIGNUP", 0xffffff, 16, 16);
      if (bothEnds) {
        fillBox(frame, left + 24, H - 48, left + 168, H - 16, 0x2563eb);
        drawLetters(frame, left + 36, H - 40, "HELP", 0xffffff, 16, 16);
      }
      tracker.addFrame(frame.view(), {}, k * 200);
    }
    const auto screen = frame.view();
    const auto t = tracker.finish(&screen);
    check("scrolling rail under sticky header stays quiet", !t.mismatched);
  }
}


// #4430: a chat beside the article gets a message in the frame the first step
// shows. Real first steps of 41 and 3 px on X11 and 1 px on Wayland, counted
// as 58, 20 and 22. The made-up page and the chat are stored as grey bytes.
void testFirstStepBesideChat() {
  QFile file(QFileInfo(QString::fromUtf8(__FILE__)).path() + "/../fixtures/scroll-chat-first-step.qz");
  const QByteArray bytes = file.open(QIODevice::ReadOnly) ? qUncompress(file.readAll()) : QByteArray{};
  constexpr int w = 1620, h = 892, article = 1256, chat = w - article, x11Rows = h + 41;
  constexpr int x11Size = x11Rows * article + 3 * h * chat;
  constexpr int size = x11Size + (h + 1) * article + 2 * h * chat;
  check("the article and chat frames loaded", bytes.size() == size);
  if (bytes.size() != size) return;
  const auto* x11 = reinterpret_cast<const uint8_t*>(bytes.constData());
  const auto* wayland = x11 + x11Size;
  struct Step { const uint8_t* page; int rows, chat, d, ms; };
  const Step steps[] = {{x11, x11Rows, 0, 41, 1275}, {x11, x11Rows, 1, 3, 2094}, {wayland, h + 1, 0, 1, 861}};
  for (const auto& s : steps) {
    for (const bool message : {true, false}) {
      const auto frame = [&](int top, int state) {
        Buf f{w, h, std::vector<uint8_t>(size_t(w) * h * 4)};
        for (int y = 0; y < h; ++y)
          for (int x = 0; x < w; ++x) {
            const uint8_t v = x < article ? s.page[(top + y) * article + x]
                                          : s.page[s.rows * article + (state * h + y) * chat + x - article];
            std::fill_n(&f.px[(size_t(y) * w + x) * 4], 3, v);
          }
        return f;
      };
      const Buf from = frame(0, s.chat), to = frame(s.d, s.chat + message);
      MemoryCanvas canvas(w);
      ScrollTracker tracker(canvas);
      tracker.addFrame(from.view(), {}, 0);
      const auto step = tracker.addFrame(to.view(), {}, s.ms);
      check(message ? "a new chat message does not change the first step" : "the first step beside a chat at rest",
            step.status == TrackStatus::Placed && step.offset == s.d);
      const auto screen = to.view();
      const auto t = tracker.finish(&screen, true);
      check("the first lines beside a chat are saved once", t.top == 0 && t.bottom == h + s.d);
    }
  }
}

void testVideoBesideRepeatingLines() {
  QFile file(QFileInfo(QString::fromUtf8(__FILE__)).path() + "/../fixtures/scroll-video-step.qz");
  const QByteArray bytes = file.open(QIODevice::ReadOnly) ? qUncompress(file.readAll()) : QByteArray{};
  constexpr int w = 1000, h = 720, pageRows = 1009, videoWidth = 472;
  struct Step { int from, to, hint, uncertainty; };
  constexpr Step steps[] = {{114, 131, 95, 63}, {248, 287, 11, 8}, {250, 289, 7, 6}, {114, 123, 97, 58}};
  int size = pageRows * w * 4;
  for (auto s : steps) size += (800 - s.from - s.to) * videoWidth * 4;
  constexpr int uncertain[] = {114, 117, 144};
  for (int y : uncertain) size += (400 - y) * videoWidth * 4;
  check("the video and list frames loaded", bytes.size() == size);
  if (bytes.size() != size) return;
  const auto* page = reinterpret_cast<const uint8_t*>(bytes.constData());
  const auto* video = page + pageRows * w * 4;
  Buf buf{w, h, std::vector<uint8_t>(w * h * 4)};
  const auto frame = [&](int top) {
    std::memcpy(buf.px.data(), page + top * w * 4, buf.px.size());
    for (int y = 0; y < 400 - top; ++y) {
      std::memcpy(buf.px.data() + (y * w + w - videoWidth) * 4, video, videoWidth * 4);
      video += videoWidth * 4;
    }
    return buf.view();
  };
  for (auto s : steps) {
    MemoryCanvas canvas(w);
    ScrollTracker tracker(canvas);
    tracker.addFrame(frame(s.from), {}, 0);
    const auto step = tracker.addFrame(frame(s.to), TrackerHint{true, s.hint, s.uncertainty, 0, 0, true}, 17);
    check("auto-scroll does not repeat four lines beside a video",
          step.status == TrackStatus::Placed && step.offset == s.to - s.from);
  }

  // At three pixels the changing video makes a jump of 163 look better.
  // Wait for more movement, then measure from the last good frame.
  MemoryCanvas canvas(w);
  ScrollTracker tracker(canvas);
  tracker.addFrame(frame(uncertain[0]), {}, 0);
  const auto first = tracker.addFrame(frame(uncertain[1]), {true, 89, 47, 114, 2, true}, 21);
  const auto next = tracker.addFrame(frame(uncertain[2]), {true, 5, 6, 0, 0, true}, 35);
  check("auto-scroll waits rather than repeating four lines on a small step",
        first.status == TrackStatus::Skipped && first.reason == SkipReason::Ambiguous &&
        next.status == TrackStatus::Placed && next.recovered && next.offset == 30 && next.position == 30);
}

// #3995: finished by hand, the image ends at the last row the screen shows. Only the
// end decides: until then every row stays, for a person who scrolls down again.
void testEndsWhereThePageIs() {
  constexpr int w = 640, h = 400;
  const Buf page = makePage(w, 3600);
  struct Shot {
    long long top = 0, bottom = 0, before = 0, all = 0;
    std::vector<uint8_t> px;
  };
  // The page's places in turn, `step` rows at a time, from the first of them.
  const auto capture = [&](const std::vector<int>& places, bool here = true, int step = 60, int jump = 0) {
    MemoryCanvas canvas(w);
    ScrollTracker tracker(canvas);
    int at = places.front();
    bool placed = true;
    const auto show = [&] {
      const Buf f = cropFrame(page, at, h);
      const auto r = tracker.addFrame(f.view());
      placed &= r.status == TrackStatus::Placed && r.position == at - places.front();
    };
    show();
    for (size_t i = 1; i < places.size(); ++i)
      while (at != places[i]) {
        at += std::clamp(places[i] - at, -step, step);
        show();
      }
    check("every frame of the way is placed", placed);
    // At rest there for 0.4 s, 40 ms a frame: the time the hand takes to Done.
    for (int i = 0; jump && i < 10; ++i) tracker.addFrame(cropFrame(page, jump, h).view());
    if (jump) tracker.expire(LLONG_MAX);
    const bool lost = tracker.state() == TrackState::Lost;
    Shot shot;
    shot.before = tracker.heightHere();
    shot.all = tracker.height();
    const auto totals = tracker.finish(nullptr, here);
    shot.top = totals.top + places.front();
    shot.bottom = totals.bottom + places.front();
    shot.px = canvas.image(totals.top, totals.bottom);
    check("a warning only where the page was lost or did not match", bool(jump) == (lost || totals.mismatched > 0));
    if (jump) std::printf("  jump to %d: lost %d, mismatched %d, rows %lld to %lld, said %lld\n", jump, lost, totals.mismatched, totals.top, totals.bottom, shot.before);
    return shot;
  };
  const auto shows = [&](const char* name, const Shot& shot, int top, int bottom) {
    const bool rows = shot.top == top && shot.bottom == bottom;
    check(name, rows && shot.px == cropFrame(page, top, bottom - top).px);
    check("the height said before the end is the picture's", shot.before == bottom - top);
    if (!rows) std::fprintf(stderr, "  %s: rows %lld to %lld, not %d to %d\n", name, shot.top, shot.bottom, top, bottom);
  };
  shows("too far and back up ends on the row at the bottom edge", capture({0, 1200, 640}), 0, 1040);
  check("nothing is thrown away before the end", capture({0, 1200, 640}).all == 1600);
  shows("rows added above the start stay when it ends below it", capture({900, 500, 1800, 1200}), 500, 1600);
  const Shot gone = capture({0, 1200, 640}, true, 60, 2376);
  check("nothing is cut where the page was lost", gone.top == 0 && gone.bottom == 1600 && gone.before == 1600 &&
                                                      gone.px == cropFrame(page, 0, 1600).px);
  // A jump to lines that lie at the same places of the screen is taken for a page that stands still.
  // The last frame does not match the image there, so where the page is is not known either.
  const Shot alike = capture({0, 1200, 640}, true, 60, 3000);
  check("nor where the last screen does not match the image", alike.top == 0 && alike.bottom == 1600 && alike.px == cropFrame(page, 0, 1600).px);
  const Shot whole = capture({0, 1200, 640}, false);
  check("only an end by hand cuts", whole.bottom == 1600 && whole.px == cropFrame(page, 0, 1600).px);
}

// #3995 through the session: what the bar says, who scrolled, and how it ended.
namespace session_end {
using namespace putgd::record;
constexpr int height = 480;
struct Page : RunFrames, RunClock, RunInjector, SessionCanvas {
  Buf page = makePage(320, 5000), shot;
  MemoryCanvas canvas{320};
  std::vector<uint8_t> sent;
  std::function<void()> tick;
  std::function<void()> drawOver;  // what the screen shows over the page
  std::atomic<bool> stop{false};
  int64_t time = 0;
  int at = 0;
  bool elsewhere = false;
  int64_t nowMs() override { return time; }
  void sleepMs(int ms) override { time += ms; }
  bool movePointer(int, int) override { return true; }
  void take() {
    shot = cropFrame(page, at, height);
    for (int y = 0; elsewhere && y < height; ++y)  // squares that lie nowhere as the page's lines do
      for (int x = 0; x < 320; ++x) std::memset(&shot.px[(size_t(y) * 320 + x) * 4], (x / 10 * 37 + y / 14 * 91 + x / 10 * (y / 14) * 53) % 256, 3);
    if (drawOver) drawOver();
  }
  void turn(int by) { at = std::clamp(at + by, 0, page.h - height); }
  bool scroll(int n) override {
    turn(100 * n);
    return true;
  }
  std::optional<RunFrame> nextFrame(int ms) override {
    time += std::min(ms, 20);
    if (time > 120000) stop = true;
    if (tick) tick();
    take();
    if (shot.px == sent) return {};
    sent = shot.px;
    return RunFrame{shot.view(), time};
  }
  std::optional<RunFrame> freshFrame(int) override {
    time += 20;
    take();
    return RunFrame{shot.view(), time};
  }
  void clear() override { canvas = MemoryCanvas(320); }
  long long top() const override { return canvas.top(); }
  long long bottom() const override { return canvas.bottom(); }
  bool readRow(long long y, uint8_t* p) const override { return canvas.readRow(y, p); }
  void writeSpan(long long y, int a, int b, const uint8_t* p) override { canvas.writeSpan(y, a, b, p); }
};
// #4421: put.gd's bar inside the captured area, over the page's last rows.
struct BarPage : Page {
  enum class Goes { AtOnce, Fades, Never, PageMovesOn, PageRedraws };
  putgd::scroll::TrackerRect bar{100, 424, 204, 44}, around{76, 400, 244, 80};  // with its shadow
  bool menu = false;  // a list beside the text that stays where it is until the page's end covers it
  static constexpr int menuLeft = 200, menuEnd = 1850;
  int step = 60;
  Goes goes = Goes::AtOnce;
  int64_t away = -1, back = -1;
  std::atomic<bool> discard{false};
  // How much of the bar and its shadow is on the screen.
  double shown() const {
    if (away < 0 || goes == Goes::Never) return 1;
    const int64_t t = time - away - 40;
    if (t < 0) return 1;
    if (goes == Goes::Fades) return std::max(0.0, 1 - double(t) / 180);
    return 0;
  }
  RunFrame barred() {
    if (away >= 0 && time - away >= 40) {
      if (goes == Goes::PageMovesOn) at = 1200;
      if (goes == Goes::PageRedraws) elsewhere = true;
    }
    take();
    for (int y = 0; menu && y < height && at + y < menuEnd; ++y)
      for (int x = menuLeft; x < 304; ++x) {
        const bool ink = y > 40 && y < 160 && y % 20 < 9 && (x * 7 + y / 20 * 13) % 11 < 4 && x > 210 && x < 280;
        std::memset(&shot.px[(size_t(y) * 320 + size_t(x)) * 4], ink ? 60 : 250, 3);
      }
    const double part = shown();
    for (int y = around.y; part > 0 && y < around.y + around.h; ++y)
      for (int x = around.x; x < around.x + around.w; ++x) {
        const bool inside = x >= bar.x && x < bar.x + bar.w && y >= bar.y && y < bar.y + bar.h;
        const int own = (x / 7 + y / 9) % 5 == 0 ? 235 : 40;
        uint8_t* q = &shot.px[(size_t(y) * 320 + size_t(x)) * 4];
        for (int k = 0; k < 3; ++k) q[k] = uint8_t(std::lround(inside ? own * part + q[k] * (1 - part) : q[k] * (1 - 0.3 * part)));
      }
    return {shot.view(), time};
  }
  std::optional<RunFrame> nextFrame(int ms) override {
    time += std::min(ms, 16);
    if (tick) tick();
    const RunFrame frame = barred();
    if (shot.px == sent) return {};
    sent = shot.px;
    return frame;
  }
  std::optional<RunFrame> freshFrame(int) override {
    time += 20;
    return barred();
  }
};

void testPageUnderBar() {
  using Goes = BarPage::Goes;
  const auto capture = [](BarPage& page) {
    // Down a step a frame, a rest, then Done.
    int64_t rest = -1;
    page.tick = [&] {
      if (page.sent.empty() || page.stop) return;
      if (page.at < 1500) page.turn(page.step), rest = page.time;
      else if (page.time - rest >= 300) page.stop = true;
    };
    SessionOptions opts;
    opts.excluded = page.around;
    opts.bar = page.bar;
    opts.uncover = [&](bool away) { (away ? page.away : page.back) = page.time; };
    ScrollSession session(page, page, page, page, opts);
    session.run(page.stop, page.discard);
    return session.stats();
  };
  const auto whole = [](const BarPage& page, const SessionStats& s) {
    return s.top == 0 && s.bottom == 1980 && page.canvas.image(0, 1980) == cropFrame(page.page, 0, 1980).px;
  };
  {
    BarPage page;
    page.goes = Goes::Fades;
    const SessionStats s = capture(page);
    const bool exact = whole(page, s);
    check("the page under the bar is in the image, nothing of the bar", exact && s.uncovered);
    check("and nothing is said to be missing", s.mismatched == 0 && s.hiddenCells == 0);
  }
  BarPage before;
  before.goes = Goes::Never;
  const SessionStats covered = capture(before);
  const auto plain = before.canvas.image(0, 1980);
  check("a bar that stays is not in the image, and the gap is said", !covered.uncovered && covered.hiddenCells > 0 && covered.mismatched == 1 && covered.bottom == 1980);
  for (const Goes goes : {Goes::PageMovesOn, Goes::PageRedraws}) {
    BarPage page;
    page.goes = goes;
    const SessionStats s = capture(page);
    check("a page that moved on or changed leaves the image as it was", !s.uncovered && s.bottom == 1980 && page.canvas.image(0, 1980) == plain);
  }
  // Rows that passed under the bar's lower edge were seen once, beside a list that stays: no proof of the page.
  {
    constexpr int raised = 56, step = 60;
    BarPage beside;
    beside.step = step;
    beside.menu = true;
    beside.bar.y -= raised;
    beside.around.y -= raised;
    const SessionStats s = capture(beside);
    // The page's end that the bar covered on the last screen: its ink (a cell may be drawn in one of the paper's shades).
    const int from = std::max(BarPage::menuEnd + 10, 1500 + beside.around.y), to = 1500 + beside.around.y + beside.around.h;
    const auto end = beside.canvas.image(from, to), want = cropFrame(beside.page, from, to - from).px;
    size_t wrong = 0;
    for (size_t i = 0; i < std::min(end.size(), want.size()); i += 4)
      if (int(i / 4 % 320) >= beside.around.x) wrong += std::abs(int(end[i]) - int(want[i])) > 40;
    std::printf("  the bar %d rows up beside a list, steps of %d: page shown %d, %zu wrong pixels under it\n", raised, step, s.uncovered, wrong);
    check("what passed under the bar's edge once is in the image too", end.size() == want.size() && wrong == 0);
  }
}

// #4650: Calc at 125%. A notch of the wheel moves the sheet by three rows of 21.25 pixels, and
// a row is drawn in the shades of its place on the screen: it looks the same again after four.
void testSheetThatFitsEveryFourthNotch() {
  Page page;
  page.page = makePage(320, 44 * 100 + height);
  const Buf rows = makePage(320, 9000);
  page.drawOver = [&] {
    for (int y = 0; y < height; ++y) {
      const int line = int(y / 21.25), within = y - int(std::ceil(line * 21.25)), part = line % 4;
      const uint8_t *now = &rows.px[size_t((page.at / 100 * 3 + line) * 21 + within) * 320 * 4], *next = now + 320 * 4;
      for (int x = 0; x < 320; ++x) {
        const bool grid = !within || x % 24 == 0, letters = within > 3 && within < 18 && x > 24 && x < 88;
        for (int k = 0; k < 3; ++k)
          page.shot.px[(size_t(y) * 320 + size_t(x)) * 4 + size_t(k)] = grid ? 200 : letters ? uint8_t((now[4 * x + k] * (8 - part) + next[4 * x + k] * part) / 8) : 255;
      }
    }
  };
  std::atomic<bool> discard{false};
  SessionOptions opts;
  opts.autoScroll = opts.pointer = true;
  opts.away = {16, -34};
  ScrollSession session(page, page, page, page, opts);
  session.run(page.stop, discard);
  const auto stats = session.stats();
  check("the session keeps the page", !stats.endedLost && !stats.mismatched);
  check("a sheet that fits only after every fourth notch is followed to its end",
        page.at == 4400 && stats.bottom - stats.top == 44 * 255 / 4 + height);
}

// #4624: a smooth-gliding Auto-scroll step is held until the page rests, while
// mid-glide frames still feed learn() once the settled step places.
void testHeldSmoothGlideLearns() {
  struct GlidePage : Page {
    int target = 0;
    bool tinyStart = false;
    bool scroll(int n) override {
      target = std::clamp(target + 45 * n, 0, page.h - height);
      tinyStart = true;
      return true;
    }
  };
  GlidePage page;
  page.page = makePage(320, 2200);
  page.tick = [&] {
    if (page.at < page.target) {
      // Begin each glide with a 2 px tick so learnHeld() also exercises
      // rejecting an out-of-range (< learnMinStep) held frame (S10).
      const int step = page.tinyStart ? 2 : std::max(12, (page.target - page.at + 2) / 3);
      page.tinyStart = false;
      page.at = std::min(page.target, page.at + step);
    } else if (page.at > page.target) {
      page.at = std::max(page.target, page.at - std::max(12, (page.at - page.target + 2) / 3));
    }
  };
  auto paintHeader = [](std::vector<uint8_t>& px) {
    for (int y = 0; y < 40; ++y)
      for (int x = 0; x < 320; ++x)
        std::memset(&px[(size_t(y) * 320 + size_t(x)) * 4], (x / 16 + y / 8) % 2 ? 220 : 60, 3);
  };
  // Sticky header so learn() / learnGround() runs on held mid-glide frames.
  page.drawOver = [&] { paintHeader(page.shot.px); };
  std::atomic<bool> discard{false};
  SessionOptions opts;
  opts.autoScroll = opts.pointer = true;
  opts.away = {16, -34};
  ScrollSession session(page, page, page, page, opts);
  session.run(page.stop, discard);
  const auto stats = session.stats();
  std::vector<uint8_t> expected = page.page.px;
  paintHeader(expected);
  check("held smooth-glide steps keep the page without warnings", !stats.endedLost && !stats.mismatched);
  check("held smooth-glide steps reach the bottom at the exact height",
        page.at == page.page.h - height && stats.bottom - stats.top == page.page.h);
  check("held smooth-glide image matches the page with the sticky header drawn once",
        page.canvas.image(stats.top, stats.bottom) == expected);
}

// #4556: whole-screen (bar-inside) captures start in the usable work area's right
// margin instead of the centre, jump straight to the centre after one dead step
// (unmaximized window / gap), and keep a working opposite margin instead of
// snapping back to the centre onto a scrolling box.
void testInsideMarginAvoidsCenteredBoxes() {
  struct MarginPage : Page {
    RunPoint pointer{};
    int dockWidth = 0, winLeft = 0, winRight = 320, boxLeft = 60, boxRight = 260, stickyAt = 1 << 20;
    int boxScroll = 0, dockHits = 0, startSteps = 0, centreSteps = 0, otherSteps = 0;
    bool movePointer(int x, int y) override { pointer = {x, y}; return true; }
    bool scroll(int n) override {
      if (pointer.x < dockWidth) { ++dockHits; return true; }
      if (pointer.x < winLeft || pointer.x >= winRight) return true;
      if (pointer.x >= boxRight && at >= stickyAt) return true;
      if (pointer.x >= boxLeft && pointer.x < boxRight) { boxScroll += 80 * n; return true; }
      at = std::clamp(at + 80 * n, 0, page.h - height);
      return true;
    }
  };
  auto runCase = [](MarginPage& p, int lo, int hi) {
    p.page = makePage(320, 1400);
    std::atomic<bool> discard{false};
    SessionOptions opts;
    opts.autoScroll = opts.pointer = true;
    opts.away = {240, height - 30};  // bar inside bottom-right corner
    opts.insideMarginLo = lo;
    opts.insideMarginHi = hi;
    opts.onStep = [&](int, RunPoint pt) {
      if (pt.x == hi - 1 - insideEdgeInsetPx) ++p.startSteps;
      else if (pt.x == lo + insideEdgeInsetPx) ++p.otherSteps;
      else if (pt.x == 160) ++p.centreSteps;
    };
    ScrollSession session(p, p, p, p, opts);
    const SessionEnd end = session.run(p.stop, discard);
    return std::pair{end, session.stats()};
  };
  // 1) Bar inside with dock/sidebar on the left (lo=40) and centered scrolling box: never hits dock or box.
  {
    MarginPage p;
    p.dockWidth = 40;
    p.boxLeft = 80;
    p.boxRight = 240;
    const auto [end, st] = runCase(p, 40, 320);
    check("bar-inside margin avoids dock and centered box",
          end == SessionEnd::PageEnd && p.dockHits == 0 && p.boxScroll == 0 &&
          p.at == p.page.h - height && st.bottom - st.top == p.page.h);
  }
  // 2) Unmaximized window (x=80..240): one dead step in margin jumps straight to centre.
  {
    MarginPage p;
    p.winLeft = 80;
    p.winRight = 240;
    p.boxLeft = p.boxRight = 0;
    const auto [end, st] = runCase(p, 0, 320);
    check("unmaximized window leaves dead margin after one step and finishes at centre",
          end == SessionEnd::PageEnd && p.startSteps == 1 && p.centreSteps > 0 &&
          p.at == p.page.h - height && st.bottom - st.top == p.page.h);
  }
  // 3) Right margin sticks partway down, opposite margin moves page: stays in left margin, never hits box.
  {
    MarginPage p;
    p.stickyAt = 320;
    const auto [end, st] = runCase(p, 0, 320);
    check("working opposite margin stays out of centre box",
          end == SessionEnd::PageEnd && p.otherSteps > 0 && p.centreSteps == 0 &&
          p.boxScroll == 0 && p.at == p.page.h - height && st.bottom - st.top == p.page.h);
  }
  // 4) 30% scrollable right pane: step 1 moves only the right pane (centre unchanged),
  // so session ignores that frame, jumps straight to centre, and stitches zero pane rows.
  {
    struct RightPanePage : Page {
      Buf pane = makePage(96, 1400);
      RunPoint pointer{};
      int paneAt = 0, startSteps = 0, centreSteps = 0;
      bool movePointer(int x, int y) override {
        pointer = {x, y};
        // Simulate a frame arriving during the centre approach before step 2 scrolls the main page.
        if (x == 160 && paneAt > 0 && at == 0) sent.clear();
        return true;
      }
      bool scroll(int n) override {
        if (pointer.x >= 224) paneAt = std::clamp(paneAt + 80 * n, 0, pane.h - height);
        else at = std::clamp(at + 80 * n, 0, page.h - height);
        return true;
      }
      RightPanePage() {
        page = makePage(320, 1400);
        drawOver = [&] {
          for (int y = 0; y < height; ++y)
            std::memcpy(&shot.px[(size_t(y) * 320 + 224) * 4],
                        &pane.px[size_t(paneAt + y) * 96 * 4], 96 * 4);
        };
      }
    };
    RightPanePage p;
    std::atomic<bool> discard{false};
    SessionOptions opts;
    opts.autoScroll = opts.pointer = true;
    opts.away = {240, height - 30};
    opts.insideMarginLo = 0;
    opts.insideMarginHi = 320;
    opts.onStep = [&](int, RunPoint pt) {
      if (pt.x == 320 - 1 - insideEdgeInsetPx) ++p.startSteps;
      else if (pt.x == 160) ++p.centreSteps;
    };
    ScrollSession session(p, p, p, p, opts);
    const SessionEnd end = session.run(p.stop, discard);
    const auto st = session.stats();
    check("30% right pane leaves margin after one step and captures main page cleanly",
          end == SessionEnd::PageEnd && p.startSteps == 1 && p.centreSteps > 0 &&
          p.at == p.page.h - height && st.bottom - st.top == p.page.h);
  }
  // 5) Narrow left-aligned text page (content only in x=0..85, completely left of
  // band 4 at x=86, solid white across centre and right): step 1 in the right margin
  // moves the real page and must NOT be misclassified as a right pane or drop top rows.
  {
    Page p;
    p.page = makePage(320, 1400);
    // Keep high-contrast content strictly left of band 4 (x=86) and blank x=86..320.
    for (int y = 0; y < p.page.h; ++y) {
      std::memset(&p.page.px[(size_t(y) * 320 + 86) * 4], 0xff, (320 - 86) * 4);
      for (int x = 0; x < 86; ++x) {
        const uint32_t h = uint32_t(y / 4) * 2654435761u ^ uint32_t(x / 4) * 2246822519u;
        const bool dark = ((h >> 16) & 1) == 0;
        uint8_t* dst = &p.page.px[(size_t(y) * 320 + size_t(x)) * 4];
        dst[0] = dark ? uint8_t(30 + (h & 47)) : uint8_t(210 + (h & 31));
        dst[1] = dark ? uint8_t(40 + ((h >> 8) & 47)) : uint8_t(215 + ((h >> 8) & 31));
        dst[2] = dark ? uint8_t(50 + ((h >> 12) & 47)) : uint8_t(220 + ((h >> 12) & 31));
        dst[3] = 255;
      }
    }
    std::atomic<bool> discard{false};
    SessionOptions opts;
    opts.autoScroll = opts.pointer = true;
    opts.away = {240, height - 30};
    opts.insideMarginLo = 0;
    opts.insideMarginHi = 320;
    int startSteps = 0, centreSteps = 0;
    opts.onStep = [&](int, RunPoint pt) {
      if (pt.x == 320 - 1 - insideEdgeInsetPx) ++startSteps;
      else if (pt.x == 160) ++centreSteps;
    };
    ScrollSession session(p, p, p, p, opts);
    const SessionEnd end = session.run(p.stop, discard);
    const auto st = session.stats();
    const auto out = p.canvas.image(st.top, st.bottom);
    bool rgbMatch = out.size() == p.page.px.size();
    for (size_t i = 0; rgbMatch && i < out.size(); i += 4)
      rgbMatch = out[i] == p.page.px[i] && out[i + 1] == p.page.px[i + 1] && out[i + 2] == p.page.px[i + 2];
    check("narrow left-aligned page keeps top rows and stays in right margin",
          end == SessionEnd::PageEnd && startSteps > 1 && centreSteps == 0 &&
          p.at == p.page.h - height && st.bottom - st.top == p.page.h && rgbMatch);
  }
}

// #4782: outside-bar captures starting in the left margin skip a scrollable left sidebar
// and jump straight to centre, while keeping narrow left-aligned pages (even with a fixed
// top header) and sidebar-only selections in the left margin with zero dropped top rows.
void testOutsideMarginSidePane() {
  // 1) Left TOC sidebar (25%) + right article: bar outside left -> jumps to centre, captures article.
  {
    struct LeftSidebarPage : Page {
      Buf sidebar = makePage(80, 1400);
      RunPoint pointer{};
      int sideAt = 0, startSteps = 0, centreSteps = 0;
      bool movePointer(int x, int y) override { pointer = {x, y}; return true; }
      bool scroll(int n) override {
        if (pointer.x < 80) sideAt = std::clamp(sideAt + 60 * n, 0, sidebar.h - height);
        else at = std::clamp(at + 80 * n, 0, page.h - height);
        return true;
      }
      LeftSidebarPage() {
        page = makePage(320, 1400);
        drawOver = [&] {
          for (int y = 0; y < height; ++y)
            std::memcpy(&shot.px[size_t(y) * 320 * 4], &sidebar.px[size_t(sideAt + y) * 80 * 4], 80 * 4);
        };
      }
    };
    LeftSidebarPage p;
    std::atomic<bool> discard{false};
    SessionOptions opts;
    opts.autoScroll = opts.pointer = true;
    opts.away = {16, height + 24};  // bar outside below, left-aligned -> entryPoint x=5
    opts.onStep = [&](int, RunPoint pt) {
      if (pt.x == edgeInsetPx) ++p.startSteps;
      else if (pt.x == 160) ++p.centreSteps;
    };
    ScrollSession session(p, p, p, p, opts);
    const SessionEnd end = session.run(p.stop, discard);
    const auto st = session.stats();
    check("outside-bar left sidebar leaves margin after one step and captures article",
          end == SessionEnd::PageEnd && p.startSteps == 1 && p.centreSteps > 0 &&
          p.at == p.page.h - height && st.bottom - st.top == p.page.h);
  }
  // 2) Narrow left-aligned article (x=0..85) with blank right + fixed 40 px textured top header:
  // stationary texture outside middle 60% must not trigger sidePaneStep_.
  {
    Page p;
    p.page = makePage(320, 1400);
    for (int y = 0; y < p.page.h; ++y) std::memset(&p.page.px[(size_t(y) * 320 + 86) * 4], 0xff, (320 - 86) * 4);
    Buf header = makePage(320, 40);
    p.drawOver = [&] { std::memcpy(p.shot.px.data(), header.px.data(), header.px.size()); };
    std::atomic<bool> discard{false};
    SessionOptions opts;
    opts.autoScroll = opts.pointer = true;
    opts.away = {16, height + 24};
    int startSteps = 0, centreSteps = 0;
    opts.onStep = [&](int, RunPoint pt) {
      if (pt.x == edgeInsetPx) ++startSteps;
      else if (pt.x == 160) ++centreSteps;
    };
    ScrollSession session(p, p, p, p, opts);
    const SessionEnd end = session.run(p.stop, discard);
    const auto st = session.stats();
    check("outside-bar narrow left-aligned page with header stays in left margin",
          end == SessionEnd::PageEnd && startSteps > 1 && centreSteps == 0 &&
          p.at == p.page.h - height && st.bottom - st.top == p.page.h);
  }
  // 3) Hand-scroll first before Auto-scroll: approach frame showing shifted sidebar must not
  // stitch a sidebar notch onto the article (S1).
  {
    struct HandThenAutoPage : Page {
      Buf sidebar = makePage(80, 1400);
      RunPoint pointer{};
      int sideAt = 0, autoOn = 0;
      bool movePointer(int x, int y) override {
        pointer = {x, y};
        if (x == 160 && sideAt > 0 && at == 160) sent.clear();  // approach frame before centre scroll
        return true;
      }
      bool scroll(int n) override {
        if (pointer.x < 80) sideAt = std::clamp(sideAt + 60 * n, 0, sidebar.h - height);
        else at = std::clamp(at + 80 * n, 0, page.h - height);
        return true;
      }
      HandThenAutoPage() {
        page = makePage(320, 1400);
        drawOver = [&] {
          for (int y = 0; y < height; ++y)
            std::memcpy(&shot.px[size_t(y) * 320 * 4], &sidebar.px[size_t(sideAt + y) * 80 * 4], 80 * 4);
        };
      }
    };
    HandThenAutoPage p;
    std::atomic<bool> discard{false};
    int handSteps = 0;
    p.tick = [&] {
      if (handSteps < 2 && p.time >= (handSteps + 1) * 120) {
        ++handSteps;
        p.at += 80;
      } else if (handSteps == 2 && p.autoOn == 0 && p.time >= 400) {
        p.autoOn = 1;
      }
    };
    SessionOptions opts;
    opts.autoScroll = false;
    opts.pointer = true;
    opts.away = {16, height + 24};
    opts.request = [&] { return std::pair<unsigned, bool>(unsigned(p.autoOn), p.autoOn > 0); };
    ScrollSession session(p, p, p, p, opts);
    const SessionEnd end = session.run(p.stop, discard);
    const auto st = session.stats();
    check("hand-scroll then auto-scroll skips left sidebar without stitching a bad join",
          end == SessionEnd::PageEnd && !st.mismatched && p.at == p.page.h - height && st.bottom - st.top == p.page.h);
  }
  // 3b) Hand-scroll already at bottom of article, then Auto-scroll -> hand-back + Done
  // must not stitch the shifted sidebar notch (Finding 3).
  {
    struct BottomThenAutoPage : Page {
      Buf sidebar = makePage(80, 1400);
      RunPoint pointer{};
      int sideAt = 0, autoOn = 0;
      bool movePointer(int x, int y) override { pointer = {x, y}; return true; }
      bool scroll(int n) override {
        if (pointer.x < 80) sideAt = std::clamp(sideAt + 60 * n, 0, sidebar.h - height);
        else at = std::clamp(at + 80 * n, 0, page.h - height);
        return true;
      }
      BottomThenAutoPage() {
        page = makePage(320, height + 160);
        drawOver = [&] {
          for (int y = 0; y < height; ++y)
            std::memcpy(&shot.px[size_t(y) * 320 * 4], &sidebar.px[size_t(sideAt + y) * 80 * 4], 80 * 4);
        };
      }
    };
    BottomThenAutoPage p;
    std::atomic<bool> discard{false};
    int handSteps = 0;
    p.tick = [&] {
      if (handSteps < 2 && p.time >= (handSteps + 1) * 120) { ++handSteps; p.at += 80; }
      else if (handSteps == 2 && p.autoOn == 0 && p.time >= 400) p.autoOn = 1;
      else if (p.autoOn > 0 && p.time >= 6000) p.stop = true;
    };
    SessionOptions opts;
    opts.autoScroll = false;
    opts.pointer = true;
    opts.away = {16, height + 24};
    opts.request = [&] { return std::pair<unsigned, bool>(unsigned(p.autoOn), p.autoOn > 0); };
    ScrollSession session(p, p, p, p, opts);
    const SessionEnd end = session.run(p.stop, discard);
    const auto st = session.stats();
    check("hand-scroll at article bottom does not stitch shifted sidebar at Done",
          end == SessionEnd::Finished && !st.mismatched && st.bottom - st.top == p.page.h);
  }
  // 4) Window where only the left list scrolls (short right message fits on one screen):
  // falls back to the left list after all centre points stand still, turns the list back up
  // one notch before re-anchoring so the top rows are kept, and ends cleanly at PageEnd even
  // on exact whole-notch or sub-notch lists (S2).
  for (const int listHeight : {height + 800, height + 40}) {
    struct OnlySidebarScrolls : Page {
      Buf sidebar;
      RunPoint pointer{};
      int sideAt = 0, sideGoal = 0, centreSteps = 0;
      bool rolledBackToTop = false;
      bool movePointer(int x, int y) override { pointer = {x, y}; return true; }
      bool scroll(int n) override {
        if (pointer.x < 112) {
          sideGoal = std::clamp(sideGoal + 80 * n, 0, sidebar.h - height);
          if (n < 0 && centreSteps > 0 && sideGoal == 0) rolledBackToTop = true;
        }
        return true;
      }
      explicit OnlySidebarScrolls(int sh) : sidebar(makePage(112, sh)) {
        page = makePage(320, height);
        for (int y = 180; y < height; ++y)
          std::memset(&page.px[(size_t(y) * 320 + 112) * 4], 0xff, (320 - 112) * 4);
        // Smooth-scroll in small initial increments (like a browser) so ScrollTracker pins
        // the stationary right pane on the opening notch without losing a whole notch.
        tick = [&] {
          if (sideAt == sideGoal) return;
          const int rem = sideGoal - sideAt;
          const int step = sideAt == 0 && rem > 0 ? 4 : std::min(std::abs(rem), 36);
          sideAt += rem > 0 ? step : -step;
        };
        drawOver = [&] {
          for (int y = 0; y < height; ++y)
            std::memcpy(&shot.px[size_t(y) * 320 * 4], &sidebar.px[size_t(sideAt + y) * 112 * 4], 112 * 4);
        };
      }
    };
    OnlySidebarScrolls p(listHeight);
    std::atomic<bool> discard{false};
    SessionOptions opts;
    opts.autoScroll = opts.pointer = true;
    opts.away = {16, height + 24};
    opts.onStep = [&](int, RunPoint pt) { if (pt.x == 160) ++p.centreSteps; };
    ScrollSession session(p, p, p, p, opts);
    const SessionEnd end = session.run(p.stop, discard);
    const auto st = session.stats();
    check("window where only left list scrolls rolls back top notch and ends at PageEnd",
          end == SessionEnd::PageEnd && !st.mismatched && p.centreSteps > 0 &&
          p.rolledBackToTop && p.sideAt == p.sidebar.h - height &&
          st.bottom - st.top >= p.sidebar.h - 8);
  }
  // 5) fromTop enabled while the left sidebar starts scrolled partway down (S3):
  // ToTop moves the sidebar up at x=5, and downward step 1 still re-checks in the margin.
  {
    struct FromTopSidebarPage : Page {
      Buf sidebar = makePage(80, 1400);
      RunPoint pointer{};
      int sideAt = 240;
      bool movePointer(int x, int y) override { pointer = {x, y}; return true; }
      bool scroll(int n) override {
        if (pointer.x < 80) sideAt = std::clamp(sideAt + 60 * n, 0, sidebar.h - height);
        else at = std::clamp(at + 80 * n, 0, page.h - height);
        return true;
      }
      FromTopSidebarPage() {
        page = makePage(320, 1400);
        drawOver = [&] {
          for (int y = 0; y < height; ++y)
            std::memcpy(&shot.px[size_t(y) * 320 * 4], &sidebar.px[size_t(sideAt + y) * 80 * 4], 80 * 4);
        };
      }
    };
    FromTopSidebarPage p;
    std::atomic<bool> discard{false};
    SessionOptions opts;
    opts.autoScroll = opts.pointer = opts.fromTop = true;
    opts.away = {16, height + 24};
    ScrollSession session(p, p, p, p, opts);
    const SessionEnd end = session.run(p.stop, discard);
    const auto st = session.stats();
    check("fromTop with scrolled left sidebar still re-checks margin and captures article",
          end == SessionEnd::PageEnd && p.at == p.page.h - height && st.bottom - st.top == p.page.h);
  }
}

}  // namespace session_end

void testMovingScreenOpeningVideo() {
  // #3674: opening video above a cookie banner (~29% box) with a brief still
  // beat before look 5 is recognized; a stopped animation or pause-then-slow-
  // scroll after Lost is not.
  constexpr int W = 480, H = 320;
  auto boxFrame = [&](int x0, int y0, int bw, int bh, int tick) {
    std::vector<uint8_t> px(size_t(W) * H * 4, 240);
    for (int y = y0; y < y0 + bh; ++y) {
      uint8_t* row = px.data() + size_t(y) * W * 4;
      for (int x = x0; x < x0 + bw; ++x)
        row[4 * x + 0] = row[4 * x + 1] = row[4 * x + 2] = uint8_t(40 + ((x + y + tick * 3) % 160));
    }
    return px;
  };
  MovingScreen msHero;  // 7x4 = 28/96 (29.2% < old 40%), still beat at look 2
  for (int i = 0; i < 8; ++i) {
    auto f = boxFrame(100, 40, 260, 150, i == 2 ? 1 : i);
    msHero.frame(FrameView{f.data(), W, H, std::ptrdiff_t(W) * 4}, i * 200LL, i >= 1);
  }
  check("opening video above a cookie banner with a brief beat is recognized", msHero.seen());
  MovingScreen msInline;  // 58% inline video still playing past 2 s, then Lost
  for (int i = 0; i < 16; ++i) {
    auto f = boxFrame(60, 20, 340, 210, i);
    msInline.frame(FrameView{f.data(), W, H, std::ptrdiff_t(W) * 4}, i * 200LL, i >= 12);
  }
  check("still-playing inline video followed by later loss is not called full-screen", !msInline.seen());
  MovingScreen msSlowBack;  // Lost, quiet pause (>400 ms), then slow scroll back
  for (int i = 0; i < 8; ++i) {
    auto f = boxFrame(0, 0, W, H, i);
    msSlowBack.frame(FrameView{f.data(), W, H, std::ptrdiff_t(W) * 4}, i < 2 ? i * 200LL : 1000LL + i * 200LL, true);
  }
  check("pause then slow scrolling after loss is not called a video", !msSlowBack.seen());
}

void testLoss() {
  testForwardAndStaticAndScrollBack();
  testInvalidInputsAndHeightCap();
  testSmallMark();
  testLostOverlap();
  testJumpInNumberedFiles();
  testFollowingRepeatingTable();
  testRepeatedStrip();
  testImageMismatch();
  testMovingScreenOpeningVideo();
}

void testRedraw() {
  testWallpaperBesideText();
  testLiveChatSnapshot();
  testFirstStepBesideChat();
  testVideoBesideRepeatingLines();
  testArticleInsert();
  testSidePage();
  testUnevenLines();
}

void testFloatingBarNotJoinedToHeader() {
  // Narrow top-left header label + bottom-left floating bar separated by
  // scrolling page rows must not merge into one top-anchored group (#4484).
  const int w = 640, h = 320, pageH = 1600;
  const Buf page = makePage(w, pageH);
  auto drawOverlay = [&](std::vector<uint8_t>& px, int yBase, bool drawHdr, bool drawPill) {
    if (drawHdr) {
      for (int y = 0; y < 24; ++y)
        for (int x = 16; x < 96; ++x) {
          uint8_t* q = &px[(size_t(yBase + y) * size_t(w) + size_t(x)) * 4];
          const uint8_t v = ((x / 4 + y / 4) & 1) ? 45 : 220;
          q[0] = q[1] = q[2] = v;
          q[3] = 255;
        }
    }
    if (drawPill) {
      for (int y = h - 32; y < h; ++y)
        for (int x = 0; x < 160; ++x) {
          uint8_t* q = &px[(size_t(yBase + y) * size_t(w) + size_t(x)) * 4];
          const bool text = y >= h - 22 && y < h - 10 && x >= 12 && x < 144 && ((x / 4 + y / 3) & 1);
          const uint8_t v = text ? 40 : 210;
          q[0] = q[1] = q[2] = v;
          q[3] = 255;
        }
    }
  };
  MemoryCanvas canvas(w);
  ScrollTracker tracker(canvas);
  for (int i = 0, pos = 0; pos <= pageH - h; ++i, pos += 80) {
    Buf f = cropFrame(page, pos, h);
    drawOverlay(f.px, 0, true, true);
    const TrackResult r = tracker.addFrame(f.view(), {}, static_cast<long long>(i) * 50);
    check("floating bar step placed", r.status == TrackStatus::Placed);
  }
  const TrackTotals totals = tracker.finish();
  const std::vector<uint8_t> out = canvas.image(totals.top, totals.bottom);
  check("floating bar capture has no unfilled holes", totals.filledCells == 0);
  int topPillDiff = 0;
  for (int y = h - 32; y < h; ++y)
    for (int x = 0; x < 160; ++x) {
      const size_t idx = (size_t(y) * size_t(w) + size_t(x)) * 4;
      topPillDiff += std::memcmp(&out[idx], &page.px[idx], 3) != 0;
    }
  check("bottom-left floating bar is not stamped over first-screen page rows", topPillDiff == 0);
  std::vector<uint8_t> wantBot(size_t(w) * size_t(h) * 4, 0);
  drawOverlay(wantBot, 0, false, true);
  int botPillDiff = 0;
  for (int y = h - 32; y < h; ++y)
    for (int x = 0; x < 160; ++x) {
      const size_t outIdx = (size_t(pageH - h + y) * size_t(w) + size_t(x)) * 4;
      const size_t refIdx = (size_t(y) * size_t(w) + size_t(x)) * 4;
      botPillDiff += std::memcmp(&out[outIdx], &wantBot[refIdx], 3) != 0;
    }
  check("bottom-left floating bar is drawn once at the bottom", botPillDiff == 0);
}

void testEnd() {
  testEndsWhereThePageIs();
  testFloatingBarNotJoinedToHeader();
  session_end::testPageUnderBar();
  session_end::testSheetThatFitsEveryFourthNotch();
  session_end::testHeldSmoothGlideLearns();
  session_end::testInsideMarginAvoidsCenteredBoxes();
  session_end::testOutsideMarginSidePane();
}

struct Group {
  const char* name;
  void (*run)();
};

constexpr Group groups[] = {
    {"loss", testLoss},
    {"redraw", testRedraw},
    {"end", testEnd},
};
}  // namespace

int main(int argc, char** argv) {
  // Running the executable directly still exercises the complete workload.
  bool ran = false;
  for (const auto& group : groups) {
    if (argc == 1 || (argc == 2 && std::strcmp(argv[1], group.name) == 0)) {
      group.run();
      ran = true;
    }
  }
  if (!ran) return 2;
  if (g_fail) return 1;
  std::puts("PASS scroll_tracker_contract (bounded memory-safety workload)");
  return 0;
}

// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#pragma once

#include "ScrollFrame.h"

#include <cmath>

namespace putgd::scroll {

// Rows of a tile: what may disagree as one piece (a sticky header strip that
// moved by its own distance, a box, a side bar) without the page around it
// failing the acceptance.
inline constexpr int kTileRows = 32;

// A tile counts as explained where at least this many cells were compared.
inline constexpr unsigned kTileCells = 4;

inline constexpr int kWalk = 32;

// A candidate explains a frame better than another one where, of the tiles
// both could explain, it alone explains this many, and this many times those
// the other alone does (betterStep).
inline constexpr int kBetterTiles = 2;
inline constexpr int kBetterTimes = 8;
// And this many times where the driver expects the one and not the other.
inline constexpr int kBetterTimesExpected = 2;
// An exact step that agrees in this many times more cells than a rival is not
// outvoted by the rival's share (choose). Where the rival is right, the exact
// one had at most 2 times as many; beside a changing chat it had 10 to 15 (#4430).
inline constexpr int kExactTimes = 4;
// Offsets closer than this are the same place.
inline constexpr int kSamePlaceRows = 8;
// A frame that repeats itself within this share of bands of how well the
// pair matches cannot be placed by the pair after skipped frames.
inline constexpr double kRepeatMargin = 0.05;

// A movement whose candidate agrees in kWholeCells of its cells and bands,
// and the whole overlap in kWholeShare, leaving at most half the disagreement
// that standing still leaves, is the page's though it covers too little to be
// accepted (content repeating at the step's distance; a sticky header not
// quite all pinned leaves the whole overlap at 0.95).
inline constexpr double kWholeCells = 0.99;
inline constexpr double kWholeShare = 0.90;

// A browser can draw a page's text anew while it rests: Chrome turns greyscale
// antialiasing into subpixel (LCD) antialiasing some time after scrolling
// stopped, and keeps drawing it so (#1537's A-first row: 16% of the textured
// cells changed in place, every later frame in the new look). Each cell moves
// a little: within twice the cell tolerance nearly all agree where they were,
// where a page moved by even a pixel or a playing video agrees on far fewer.
inline constexpr unsigned kRedrawTolerance = 2;

// fitsBetweenRows: the share of cells that lie between two rows, and that at most
// may agree with one of them; how many times the strip's rows are compared at
// least; and how many steps are looked at by cells.
inline constexpr double kBetweenRows = 0.92;
inline constexpr double kOnOneRow = 0.80;
inline constexpr int kWiderTimes = 2;
inline constexpr size_t kBetweenLooks = 4;

inline int sliverRows(const TrackerOptions& o, int h) {
  return std::max(o.minOverlapRows, int(std::ceil(o.minOverlapFraction * h)));
}

// Lanes where x is set and y is not.
inline unsigned countAndNot(const uint16_t* x, const uint16_t* y, int n) {
  unsigned total = 0;
  int k = 0;
#if defined(__SSE2__)
  __m128i sum = _mm_setzero_si128();
  for (; k + 8 <= n; k += 8) sum = _mm_add_epi16(sum, _mm_andnot_si128(ld(y + k), ld(x + k)));
  total = hsum(sum);
#endif
  for (; k < n; ++k) total += unsigned(x[k]) & unsigned(!y[k]);
  return total;
}

// One pair of rows: agreeing and informative lanes (all lanes 16 bits; the
// texture and inclusion lanes are 0 or 1). Eight lanes at a time with SSE2.
inline void lanes(const uint16_t* a, const uint16_t* b, const uint16_t* ta, const uint16_t* tb,
                  const uint16_t* ia, const uint16_t* ib, int n, unsigned tol, unsigned& agree, unsigned& inf) {
  unsigned A = 0, I = 0;
  int k = 0;
#if defined(__SSE2__)
  {
    const __m128i vtol = _mm_set1_epi16(short(std::min(tol, 0x7FFFu)));
    const __m128i zero = _mm_setzero_si128();
    __m128i accA = zero, accI = zero;
    for (; k + 8 <= n; k += 8) {
      const __m128i va = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + k));
      const __m128i vb = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + k));
      const __m128i d = _mm_or_si128(_mm_subs_epu16(va, vb), _mm_subs_epu16(vb, va));
      const __m128i ok = _mm_cmpeq_epi16(_mm_subs_epu16(d, vtol), zero);
      const __m128i tex = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ta + k)),
                                       _mm_loadu_si128(reinterpret_cast<const __m128i*>(tb + k)));
      const __m128i use = _mm_and_si128(_mm_and_si128(tex, _mm_loadu_si128(reinterpret_cast<const __m128i*>(ia + k))),
                                        _mm_loadu_si128(reinterpret_cast<const __m128i*>(ib + k)));
      accI = _mm_add_epi16(accI, use);
      accA = _mm_add_epi16(accA, _mm_and_si128(use, ok));
    }
    alignas(16) uint16_t va[8], vi[8];
    _mm_store_si128(reinterpret_cast<__m128i*>(va), accA);
    _mm_store_si128(reinterpret_cast<__m128i*>(vi), accI);
    for (int j = 0; j < 8; ++j) {
      A += va[j];
      I += vi[j];
    }
  }
#endif
  for (; k < n; ++k) {
    const unsigned d = absDiff(a[k], b[k]);
    const unsigned use = unsigned(ta[k] | tb[k]) & ia[k] & ib[k];
    I += use;
    A += use & unsigned(d <= tol);
  }
  agree += A;
  inf += I;
}

}  // namespace putgd::scroll

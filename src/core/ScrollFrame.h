// Scrolling capture's matching engine (#1515). See ScrollTracker.h for what it
// does, and for the MIT notice of wayscrollshot and mark-shot, whose band
// matcher (src/stitch/band, crates/shot-stitch) this file ports:
//
//   wayscrollshot, https://github.com/jswysnemc/wayscrollshot
//     commit 703474ad7b94a504306d7a93d21668ee162ebf1c, Copyright (c) 2025
//   mark-shot, https://github.com/jswysnemc/mark-shot
//     commit 4cf891014f584e9199e41a182c13f6f478435115, Copyright (c) 2026 Dhahbi Fadi
//
//   Permission is hereby granted, free of charge, to any person obtaining a copy
//   of this software and associated documentation files (the "Software"), to deal
//   in the Software without restriction, including without limitation the rights
//   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
//   copies of the Software, and to permit persons to whom the Software is
//   furnished to do so, subject to the following conditions:
//
//   The above copyright notice and this permission notice shall be included in all
//   copies or substantial portions of the Software.
//
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
//   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
//   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
//   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
//   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
//   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
//   SOFTWARE.
#pragma once

#include "ScrollTracker.h"

#include <algorithm>
#include <cstring>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace putgd::scroll {

// Per frame: the mean of R+2G+B over each cell (cellPx columns of one row) and
// each voting band, in sixteenths (0..16320), and whether it is textured.
struct ScrollTracker::Signature {
  int h = 0, cells = 0, bands = 0;
  std::vector<uint16_t> cell, cellTex;  // h * cells
  std::vector<uint16_t> band, bandTex;  // h * bands
  std::vector<int> bandLo;              // bands + 1 cell boundaries
  // h * cells: each cell's middle pixel, its colour where its brightness says
  // too little (plain cells; see cellSample). Read while the row is at hand.
  std::vector<uint32_t> sample;
  const uint32_t* sampleRow(int y) const { return &sample[size_t(y) * cells]; }
  const uint16_t* cellRow(int y) const { return &cell[size_t(y) * cells]; }
  const uint16_t* cellTexRow(int y) const { return &cellTex[size_t(y) * cells]; }
  const uint16_t* bandRow(int y) const { return &band[size_t(y) * bands]; }
  const uint16_t* bandTexRow(int y) const { return &bandTex[size_t(y) * bands]; }
  bool sameRow(int y, const Signature& other, int r) const {
    return std::equal(cellRow(y), cellRow(y) + cells, other.cellRow(r)) &&
           std::equal(sampleRow(y), sampleRow(y) + cells, other.sampleRow(r));
  }
};

inline unsigned absDiff(unsigned a, unsigned b) { return a > b ? a - b : b - a; }

inline uint32_t px(const uint8_t* p) {
  uint32_t v;
  std::memcpy(&v, p, 4);
  return v & 0x00FFFFFFu;
}

// A cell's colour where its brightness says too little: its middle pixel. A
// plain cell (one that does not differ from the rows above and below it) is
// nearly always one colour across, and where it is not (a border down it) its
// brightness, the mean of all its pixels, is compared as well.
inline uint32_t cellSample(const uint8_t* row, int c, int cellPx, int width) {
  return px(row + size_t(std::min(width - 1, c * cellPx + cellPx / 2)) * 4);
}

// The loops over a row's lanes, eight at a time with SSE2 and one at a time
// without. Lanes are 16 bits; masks are 0 or 1.
#if defined(__SSE2__)
inline __m128i ld(const uint16_t* p) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); }
inline void st(uint16_t* p, __m128i v) { _mm_storeu_si128(reinterpret_cast<__m128i*>(p), v); }
inline __m128i absd(__m128i a, __m128i b) { return _mm_or_si128(_mm_subs_epu16(a, b), _mm_subs_epu16(b, a)); }
// 0xFFFF where a <= t
inline __m128i le(__m128i a, __m128i t) { return _mm_cmpeq_epi16(_mm_subs_epu16(a, t), _mm_setzero_si128()); }
inline unsigned hsum(__m128i v) {
  alignas(16) uint16_t x[8];
  _mm_store_si128(reinterpret_cast<__m128i*>(x), v);
  return unsigned(x[0]) + x[1] + x[2] + x[3] + x[4] + x[5] + x[6] + x[7];
}
#endif

#if defined(__SSE2__)
void cellSums8(const uint8_t* p, int cells, uint16_t* out);
#endif

void computeSignature(const FrameView& f, int cellPx, const std::vector<int>& bandLo, int cellTexture,
                      int bandTexture, ScrollTracker::Signature& s);

}  // namespace putgd::scroll

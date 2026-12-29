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
//
// What was taken, and where it went:
// - profile.rs: brightness per row in column bands from 4% to 96% of the
//   width (Signature, bandOf); here the mean of R+2G+B over every pixel of a
//   band rather than of up to nine sampled columns, and in sixteenths.
#include "ScrollFrame.h"

namespace putgd::scroll {
namespace {

// out = 1 where the cell differs from the row above or below by thr or more.
void textureMask(const uint16_t* r, const uint16_t* up, const uint16_t* dn, int n, unsigned thr, uint16_t* out) {
  int k = 0;
#if defined(__SSE2__)
  const __m128i t = _mm_set1_epi16(short(thr - 1)), one = _mm_set1_epi16(1);
  for (; k + 8 <= n; k += 8) {
    const __m128i v = ld(r + k);
    const __m128i flat = _mm_and_si128(le(absd(v, ld(up + k)), t), le(absd(v, ld(dn + k)), t));
    st(out + k, _mm_andnot_si128(flat, one));
  }
#endif
  for (; k < n; ++k) out[k] = uint16_t(absDiff(r[k], up[k]) >= thr || absDiff(r[k], dn[k]) >= thr);
}

}  // namespace

#if defined(__SSE2__)
// R+2G+B over each 8-pixel cell of a row, times two (sixteenths of the mean).
void cellSums8(const uint8_t* p, int cells, uint16_t* out) {
  const __m128i bgr = _mm_set1_epi32(0x00FFFFFF), green = _mm_set1_epi32(0x0000FF00), zero = _mm_setzero_si128();
  int c = 0;
  for (; c + 2 <= cells; c += 2) {
    const uint8_t* q = p + size_t(c) * 32;
    const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q));
    const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 16));
    const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 32));
    const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 48));
    // Each SAD gives two 64-bit sums; green is added once more.
    const __m128i s0 = _mm_add_epi64(_mm_add_epi64(_mm_sad_epu8(_mm_and_si128(v0, bgr), zero), _mm_sad_epu8(_mm_and_si128(v1, bgr), zero)),
                                     _mm_add_epi64(_mm_sad_epu8(_mm_and_si128(v0, green), zero), _mm_sad_epu8(_mm_and_si128(v1, green), zero)));
    const __m128i s1 = _mm_add_epi64(_mm_add_epi64(_mm_sad_epu8(_mm_and_si128(v2, bgr), zero), _mm_sad_epu8(_mm_and_si128(v3, bgr), zero)),
                                     _mm_add_epi64(_mm_sad_epu8(_mm_and_si128(v2, green), zero), _mm_sad_epu8(_mm_and_si128(v3, green), zero)));
    // [s0.lo + s0.hi, s1.lo + s1.hi] in the two 64-bit lanes.
    const __m128i both = _mm_add_epi64(_mm_unpacklo_epi64(s0, s1), _mm_unpackhi_epi64(s0, s1));
    out[c] = uint16_t(unsigned(_mm_cvtsi128_si32(both)) * 2u);
    out[c + 1] = uint16_t(unsigned(_mm_cvtsi128_si32(_mm_srli_si128(both, 8))) * 2u);
  }
  for (; c < cells; ++c) {
    const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + size_t(c) * 32));
    const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + size_t(c) * 32 + 16));
    __m128i sum = _mm_add_epi64(_mm_sad_epu8(_mm_and_si128(v0, bgr), zero), _mm_sad_epu8(_mm_and_si128(v1, bgr), zero));
    sum = _mm_add_epi64(sum, _mm_add_epi64(_mm_sad_epu8(_mm_and_si128(v0, green), zero),
                                           _mm_sad_epu8(_mm_and_si128(v1, green), zero)));
    const unsigned total = unsigned(_mm_cvtsi128_si32(sum)) + unsigned(_mm_cvtsi128_si32(_mm_srli_si128(sum, 8)));
    out[c] = uint16_t(total * 2u);
  }
}
#endif

void computeSignature(const FrameView& f, int cellPx, const std::vector<int>& bandLo, int cellTexture,
                      int bandTexture, ScrollTracker::Signature& s) {
  const int w = f.width, h = f.height, cells = (w + cellPx - 1) / cellPx, bands = int(bandLo.size()) - 1;
  s.h = h;
  s.cells = cells;
  s.bands = bands;
  s.bandLo = bandLo;
  s.cell.resize(size_t(h) * cells);
  s.cellTex.resize(size_t(h) * cells);
  s.band.resize(size_t(h) * bands);
  s.bandTex.resize(size_t(h) * bands);
  s.sample.resize(size_t(h) * cells);

  const int full = w / cellPx;
  // The mean of a band's cells by a multiplication (2^32 / cells, rounded up).
  std::vector<uint64_t> recip(static_cast<size_t>(bands));
  for (int b = 0; b < bands; ++b) {
    const uint64_t n = uint64_t(bandLo[b + 1] - bandLo[b]);
    recip[size_t(b)] = ((uint64_t(1) << 32) + n - 1) / n;
  }
  for (int y = 0; y < h; ++y) {
    const uint8_t* p = f.row(y);
    uint16_t* out = &s.cell[size_t(y) * cells];
    // R+2G+B over a cell from 32-bit loads: blue and red add up in two
    // 16-bit halves at once, green beside them.
    int c0 = 0;
#if defined(__SSE2__)
    if (cellPx == 8) {
      cellSums8(p, full, out);
      c0 = full;
    }
#endif
    for (int c = c0; c < full; ++c) {
      const uint8_t* q = p + size_t(c) * cellPx * 4;
      uint32_t br = 0, g = 0;
      for (int x = 0; x < cellPx; ++x) {
        uint32_t v;
        std::memcpy(&v, q + 4 * x, 4);
        br += v & 0x00FF00FFu;
        g += (v >> 8) & 0xFFu;
      }
      out[c] = uint16_t(((br & 0xFFFFu) + (br >> 16) + 2u * g) * 16u / unsigned(cellPx));
    }
    if (full < cells) {
      unsigned sum = 0;
      const int n = w - full * cellPx;
      for (int x = full * cellPx; x < w; ++x) sum += unsigned(p[4 * x]) + 2u * p[4 * x + 1] + p[4 * x + 2];
      out[full] = uint16_t(sum * 16u / unsigned(n));
    }
    uint16_t* bo = &s.band[size_t(y) * bands];
    for (int b = 0; b < bands; ++b) {
      unsigned sum = 0;
      for (int c = bandLo[b]; c < bandLo[b + 1]; ++c) sum += out[c];
      bo[b] = uint16_t((uint64_t(sum) * recip[size_t(b)]) >> 32);
    }
    uint32_t* so = &s.sample[size_t(y) * cells];
    for (int c = 0; c < cells; ++c) so[c] = cellSample(p, c, cellPx, w);
  }
  for (int y = 0; y < h; ++y) {
    const uint16_t* r = s.cellRow(y);
    const uint16_t* up = y > 0 ? s.cellRow(y - 1) : r;
    const uint16_t* dn = y + 1 < h ? s.cellRow(y + 1) : r;
    textureMask(r, up, dn, cells, unsigned(cellTexture), &s.cellTex[size_t(y) * cells]);
    const uint16_t* br = s.bandRow(y);
    const uint16_t* bu = y > 0 ? s.bandRow(y - 1) : br;
    const uint16_t* bd = y + 1 < h ? s.bandRow(y + 1) : br;
    textureMask(br, bu, bd, bands, unsigned(bandTexture), &s.bandTex[size_t(y) * bands]);

  }
}

}  // namespace putgd::scroll

// The scrolling capture band matcher (#1515) builds on wayscrollshot and mark-shot.
// See ScrollTracker.h for the original copyrights and full MIT license.
#pragma once

#include "ScrollTracker.h"

#include <algorithm>
#include <cstring>

namespace putgd::scroll {

// Per page row: which cells are written (provisional: seen once; verified:
// two frames agreed), and the row's band signature where it is known.
struct ScrollTracker::Store {
  int cells = 0, bands = 0, words = 0;
  long long origin = 0, count = 0;  // rows [origin, origin + count)
  std::vector<uint64_t> prov, ver;  // count * words
  std::vector<uint64_t> once;       // count * words: in seenOnce_, its pixels in the image
  std::vector<uint64_t> again;      // count * words: verified, but a clear look replaces it (doubt())
  // count * cells: plain cells, by vote (see flushPending): the colour most
  // placed frames showed (R+2G+B over 4, in its 256 steps) and its lead
  // (up to 127, and the top bit where it was seen in the page's area).
  std::vector<uint8_t> plainVal, plainVotes;
  // count * cells: the leading colour's middle pixel. Two plain cells are one
  // colour only when that agrees too, not on brightness alone.
  std::vector<uint32_t> plainRgb;
  std::vector<uint64_t> hid;         // count * words: under the excluded rectangle in some placed frame
  std::vector<uint64_t> vis;         // count * words: outside it in some placed frame
  std::vector<uint16_t> band, valid, tex;  // count * bands
  // Page bands observed changing in place while the rest of the frame agreed
  // (#1537: a playing video, an animated banner): dynHits counts changes, dyn
  // marks the band dynamic once it has changed repeatedly (its valid bit is
  // cleared so store comparisons ignore it, while canvas keeps its pixels).
  std::vector<uint8_t> dynHits, dyn;       // count * bands
  std::vector<uint8_t> shown;              // count: a placed frame covered the row

  void init(int c, int b) {
    cells = c;
    bands = b;
    words = (c + 63) / 64;
  }
  bool has(long long r) const { return r >= origin && r < origin + count; }
  void ensure(long long lo, long long hi) {  // rows [lo, hi)
    if (count > 0 && lo >= origin && hi <= origin + count) return;
    long long nlo = count > 0 ? std::min(lo, origin) : lo, nhi = count > 0 ? std::max(hi, origin + count) : hi;
    const long long slack = std::max<long long>(512, (nhi - nlo) / 2);
    if (count > 0 && nlo < origin) nlo -= slack;
    if (count == 0 || nhi > origin + count) nhi += slack;
    const long long n = nhi - nlo;
    std::vector<uint64_t> p(size_t(n) * words, 0), v(size_t(n) * words, 0), h(size_t(n) * words, 0),
        o(size_t(n) * words, 0), on(size_t(n) * words, 0), ag(size_t(n) * words, 0);
    std::vector<uint8_t> pv(size_t(n) * cells, 0), pc(size_t(n) * cells, 0);
    std::vector<uint32_t> pr(size_t(n) * cells, 0);
    std::vector<uint16_t> bd(size_t(n) * bands, 0), vd(size_t(n) * bands, 0), td(size_t(n) * bands, 0);
    std::vector<uint8_t> dh(size_t(n) * bands, 0), dy(size_t(n) * bands, 0);
    std::vector<uint8_t> sh(size_t(n), 0);

    if (count > 0) {
      const size_t at = size_t(origin - nlo);
      std::memcpy(&p[at * words], prov.data(), prov.size() * 8);
      std::memcpy(&v[at * words], ver.data(), ver.size() * 8);
      std::memcpy(&on[at * words], once.data(), once.size() * 8);
      std::memcpy(&ag[at * words], again.data(), again.size() * 8);
      std::memcpy(&pv[at * cells], plainVal.data(), plainVal.size());
      std::memcpy(&pc[at * cells], plainVotes.data(), plainVotes.size());
      std::memcpy(&pr[at * cells], plainRgb.data(), plainRgb.size() * 4);
      std::memcpy(&h[at * words], hid.data(), hid.size() * 8);
      std::memcpy(&o[at * words], vis.data(), vis.size() * 8);
      std::memcpy(&bd[at * bands], band.data(), band.size() * 2);
      std::memcpy(&vd[at * bands], valid.data(), valid.size() * 2);
      std::memcpy(&td[at * bands], tex.data(), tex.size() * 2);
      std::memcpy(&dh[at * bands], dynHits.data(), dynHits.size());
      std::memcpy(&dy[at * bands], dyn.data(), dyn.size());
      std::memcpy(&sh[at], shown.data(), shown.size());
    }
    prov.swap(p);
    ver.swap(v);
    once.swap(on);
    again.swap(ag);
    plainVal.swap(pv);
    plainVotes.swap(pc);
    plainRgb.swap(pr);
    hid.swap(h);
    vis.swap(o);
    band.swap(bd);
    valid.swap(vd);
    tex.swap(td);
    dynHits.swap(dh);
    dyn.swap(dy);
    shown.swap(sh);
    origin = nlo;
    count = n;
  }
  bool seenOnce(long long r, int c) const { return has(r) && ((once[size_t(r - origin) * words + size_t(c >> 6)] >> (c & 63)) & 1); }
  // A plain cell's colour by vote, where no frame wrote more (see flushPending).
  bool plain(long long r, int c) const { return has(r) && plainVotes[size_t(r - origin) * cells + size_t(c)] != 0; }
  // The lead of the colour voted at a plain cell (0 where none).
  int lead(long long r, int c) const { return has(r) ? plainVotes[size_t(r - origin) * cells + size_t(c)] & 0x7F : 0; }
  // Whether that colour was seen where the screen showed the page (its pixels are the frame's own).
  bool leadFromArea(long long r, int c) const { return has(r) && (plainVotes[size_t(r - origin) * cells + size_t(c)] & 0x80) != 0; }
  int level(long long r, int c) const {
    if (!has(r)) return 0;
    const size_t i = size_t(r - origin) * words + size_t(c >> 6);
    const uint64_t bit = 1ull << (c & 63);
    return (ver[i] & bit) ? 2 : (prov[i] & bit) ? 1 : 0;
  }
  void set(long long r, int c, int lvl) {
    const size_t i = size_t(r - origin) * words + size_t(c >> 6);
    const uint64_t bit = 1ull << (c & 63);
    if (lvl >= 1) prov[i] |= bit;
    if (lvl >= 2) ver[i] |= bit;
  }
  // Nothing written, voted or seen there.
  void clear(long long r, int c) {
    const size_t i = size_t(r - origin) * words + size_t(c >> 6);
    const uint64_t bit = 1ull << (c & 63);
    for (auto* bits : {&prov, &ver, &once, &again}) (*bits)[i] &= ~bit;
    plainVotes[size_t(r - origin) * cells + size_t(c)] = 0;
  }
  // Under the excluded rectangle in a placed frame and never outside it:
  // only the rectangle kept it from being seen.
  bool hidden(long long r, int c) const {
    if (!has(r)) return false;
    const size_t i = size_t(r - origin) * words + size_t(c >> 6);
    return ((hid[i] & ~vis[i]) >> (c & 63)) & 1;
  }
  uint16_t* bandRow(long long r) { return &band[size_t(r - origin) * bands]; }
  uint16_t* validRow(long long r) { return &valid[size_t(r - origin) * bands]; }
  const uint16_t* bandRow(long long r) const { return &band[size_t(r - origin) * bands]; }
  const uint16_t* validRow(long long r) const { return &valid[size_t(r - origin) * bands]; }
  uint16_t* texRow(long long r) { return &tex[size_t(r - origin) * bands]; }
  const uint16_t* texRow(long long r) const { return &tex[size_t(r - origin) * bands]; }
  uint8_t* dynHitsRow(long long r) { return &dynHits[size_t(r - origin) * bands]; }
  const uint8_t* dynRow(long long r) const { return &dyn[size_t(r - origin) * bands]; }
  bool isDyn(long long r, int k) const { return has(r) && dyn[size_t(r - origin) * bands + size_t(k)] != 0; }
  bool markDyn(long long r, int k) {
    if (!has(r)) return false;
    const size_t i = size_t(r - origin) * bands + size_t(k);
    const bool added = dyn[i] == 0;
    dyn[i] = 1;
    valid[i] = 0;
    return added;
  }
};

}  // namespace putgd::scroll

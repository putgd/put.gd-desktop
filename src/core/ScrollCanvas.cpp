#include "ScrollTracker.h"

#include <algorithm>
#include <cstring>

namespace putgd::scroll {

uint8_t* MemoryCanvas::rowPtr(long long row, bool create) {
  const long long chunk = row >= 0 ? row / kChunkRows : -((-row + kChunkRows - 1) / kChunkRows);
  if (!cached_ || chunk != cachedChunk_) {
    auto it = chunks_.find(chunk);
    if (it == chunks_.end()) {
      if (!create) return nullptr;
      it = chunks_.emplace(chunk, std::vector<uint8_t>(size_t(kChunkRows) * width_ * 4, 0)).first;
    }
    cached_ = it->second.data();
    cachedChunk_ = chunk;
  }
  return cached_ + size_t(row - chunk * kChunkRows) * width_ * 4;
}

void MemoryCanvas::writeSpan(long long row, int x0, int x1, const uint8_t* bgrx) {
  x0 = std::max(0, x0);
  x1 = std::min(width_, x1);
  if (x1 <= x0) return;
  std::memcpy(rowPtr(row, true) + size_t(x0) * 4, bgrx, size_t(x1 - x0) * 4);
  if (rows_ == 0) {
    top_ = row;
    rows_ = 1;
  } else if (row < top_) {
    rows_ += top_ - row;
    top_ = row;
  } else if (row >= top_ + rows_) {
    rows_ = row + 1 - top_;
  }
}

bool MemoryCanvas::readRow(long long row, uint8_t* bgrx) const {
  if (rows_ == 0 || row < top_ || row >= top_ + rows_) return false;
  const uint8_t* src = const_cast<MemoryCanvas*>(this)->rowPtr(row, false);
  if (src) std::memcpy(bgrx, src, size_t(width_) * 4);
  else std::memset(bgrx, 0, size_t(width_) * 4);
  return true;
}

std::vector<uint8_t> MemoryCanvas::image(long long from, long long to) const {
  std::vector<uint8_t> out;
  if (to <= from) return out;
  out.assign(size_t(to - from) * width_ * 4, 0);
  for (long long r = from; r < to; ++r) readRow(r, &out[size_t(r - from) * width_ * 4]);
  return out;
}

}  // namespace putgd::scroll

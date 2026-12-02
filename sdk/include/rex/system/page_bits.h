/**
 * Port 474 (2026-12-01; the idea from naruto-rise-of-a-ninja-nx's heap_free_bitmap, its commit 25159ed):
 * a guest heap's pages as bits, one per page, set while the page's state is not 0 (reserved or committed),
 * and the searches BaseHeap::AllocRange makes over them a 64-bit word at a time.
 */
#pragma once

#include <algorithm>
#include <bit>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace rex::memory::page_bits {

constexpr uint32_t kNone = UINT32_MAX;
constexpr uint32_t kScan = UINT32_MAX - 1;

inline bool Used(const std::vector<uint64_t>& bits, uint32_t page) {
  const size_t word = page >> 6;
  return word >= bits.size() || ((bits[word] >> (page & 63)) & 1u);
}

inline void Mark(std::vector<uint64_t>& bits, uint32_t first, uint32_t count, bool used) {
  if (!count || bits.empty()) {
    return;
  }
  uint64_t end = uint64_t(first) + count;
  const uint64_t limit = uint64_t(bits.size()) * 64;
  if (first >= limit) {
    return;
  }
  if (end > limit) {
    end = limit;
  }
  uint64_t page = first;
  while (page < end) {
    const size_t word = size_t(page >> 6);
    const uint32_t lo = uint32_t(page & 63);
    const uint32_t n = uint32_t(std::min<uint64_t>(64 - lo, end - page));
    const uint64_t mask = (n == 64 ? ~0ull : ((1ull << n) - 1)) << lo;
    bits[word] = used ? (bits[word] | mask) : (bits[word] & ~mask);
    page += n;
  }
}

inline uint32_t FirstUsed(const std::vector<uint64_t>& bits, uint32_t first, uint32_t last) {
  if (first > last) {
    return kNone;
  }
  size_t word = first >> 6;
  const size_t last_word = last >> 6;
  if (word >= bits.size()) {
    return first;
  }
  uint64_t w = bits[word] & (~0ull << (first & 63));
  while (true) {
    if (word == last_word) {
      const uint32_t hi = last & 63;
      w &= hi == 63 ? ~0ull : ((1ull << (hi + 1)) - 1);
    }
    if (w) {
      return uint32_t(word * 64 + uint32_t(std::countr_zero(w)));
    }
    if (word == last_word) {
      return kNone;
    }
    ++word;
    if (word >= bits.size()) {
      return uint32_t(word * 64);
    }
    w = bits[word];
  }
}

inline uint32_t LastUsed(const std::vector<uint64_t>& bits, uint32_t first, uint32_t last) {
  if (first > last) {
    return kNone;
  }
  if ((size_t(last) >> 6) >= bits.size()) {
    return last;
  }
  size_t word = last >> 6;
  const size_t first_word = first >> 6;
  const uint32_t hi = last & 63;
  uint64_t w = bits[word] & (hi == 63 ? ~0ull : ((1ull << (hi + 1)) - 1));
  while (true) {
    if (word == first_word) {
      w &= ~0ull << (first & 63);
    }
    if (w) {
      return uint32_t(word * 64 + 63 - uint32_t(std::countl_zero(w)));
    }
    if (word == first_word) {
      return kNone;
    }
    --word;
    w = bits[word];
  }
}

inline uint32_t FindFreeRun(const std::vector<uint64_t>& bits, uint32_t low, uint32_t high, uint32_t count,
                            uint32_t stride, bool top_down) {
  if (!count || !stride || high < low || uint64_t(count) > uint64_t(high) - low + 1) {
    return kNone;
  }
  const uint32_t max_base = high + 1 - count;
  if (top_down) {
    int64_t base = int64_t(max_base) - int64_t(max_base % stride);
    while (base >= int64_t(low)) {
      const uint32_t p = FirstUsed(bits, uint32_t(base), uint32_t(base) + count - 1);
      if (p == kNone) {
        return uint32_t(base);
      }
      if (p < count) {
        return kNone;
      }
      int64_t next = int64_t(p) - int64_t(count);
      next -= next % stride;
      base = next;
    }
    return kNone;
  }
  if (low % stride) {
    return kScan;
  }
  uint64_t base = low;
  while (base <= max_base) {
    const uint32_t p = LastUsed(bits, uint32_t(base), uint32_t(base) + count - 1);
    if (p == kNone) {
      return uint32_t(base);
    }
    const uint64_t next = (uint64_t(p) + 1 + stride - 1) / stride * stride;
    base = next;
  }
  return kNone;
}

}  // namespace rex::memory::page_bits

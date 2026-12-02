// SPDX-License-Identifier: Apache-2.0
#include "runtime_filter.h"
#include <algorithm>
#include <bit>
#include <cstring>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace quixote::detail {
RuntimeFilter::RuntimeFilter(int64_t lo, int64_t hi, size_t rows, size_t max_bytes,
    std::pmr::memory_resource* resource, bool ordered_probe)
    : RuntimeFilter(lo, hi, rows, max_bytes, resource, ordered_probe, {}) {}

RuntimeFilter::RuntimeFilter(std::span<const int64_t> sample, size_t rows, size_t max_bytes,
    std::pmr::memory_resource* resource)
    : RuntimeFilter(INT64_MIN, INT64_MAX, rows, max_bytes, resource, false, sample) {}

RuntimeFilter::RuntimeFilter(int64_t lo, int64_t hi, size_t rows, size_t max_bytes,
    std::pmr::memory_resource* resource, bool ordered_probe, std::span<const int64_t> sample)
    : low(lo), high(hi), words_(resource), pruning_keys_(resource) {
  const auto cap = std::bit_floor(max_bytes / sizeof(uint64_t));
  if (empty() || !cap) return;
  const uint64_t distance = uint64_t(high) - uint64_t(low);
  const uint64_t required = distance / 64 + 1;
  // Small exact maps fit in L1. Avoid a large sparse map for a few keys.
  dense_ = required <= cap && (ordered_probe || required <= 4096 || required <= rows / 2 + 1);
  // Fold up to four segments of the estimated range onto one map. A scan
  // over ordered keys can walk a larger map with sequential word accesses.
  const auto span = sample.empty() ? distance : uint64_t(sample.back()) - uint64_t(sample.front());
  const auto folded_words = std::bit_ceil(span / 256 + 1);
  const auto folded_cap = sample.empty() ? std::min<size_t>(cap, 1 << 17) : cap;
  folded_ = !dense_ && folded_words <= std::min(folded_cap, rows);
  if (folded_) {
    words_.resize(size_t(folded_words));
    if (!sample.empty()) fold_shift_ = std::countr_zero(folded_words) + 6;
    return;
  }
  // Aim for sixteen bits per input row in the hashed representation.
  words_.resize(std::bit_ceil(dense_ ? size_t(required) : std::min(cap, rows / 4 + 1)));
}

namespace {
struct Location { size_t word; uint64_t bits; };
Location Locate(const RuntimeFilter& f, int64_t key) {
  uint64_t x = uint64_t(key) - uint64_t(f.low);
  if (f.bitmap()) {
    const auto word = size_t(x >> 6) & (f.words().size() - 1);
    if (f.fold_shift()) x ^= (x >> f.fold_shift()) * RuntimeFilter::kFoldStride;
    return {word, UINT64_C(1) << (x & 63)};
  }
  x = uint32_t(x ^ (x >> 32)) * UINT64_C(0x9e3779b1);
  x ^= x >> 31;
  return {size_t(x >> 12) & (f.words().size() - 1),
          (UINT64_C(1) << (x & 63)) | (UINT64_C(1) << ((x >> 6) & 63))};
}
}

void RuntimeFilter::Insert(int64_t key) {
  if (words_.empty()) return;
  const auto [word, bits] = Locate(*this, key);
  distinct_ += dense_ && !(words_[word] & bits);
  words_[word] |= bits;
}

bool RuntimeFilter::Contains(int64_t key) const {
  if (key < low || key > high) return false;
  if (words_.empty()) return true;
  const auto [word, bits] = Locate(*this, key);
  return (words_[word] & bits) == bits;
}

void RuntimeFilter::SetPruningKeys(std::span<const int64_t> complete_keys) {
  // For small builds, file and page bounds can also prune gaps inside [low, high].
  // Bound the extra index to 512 bytes. Contiguous domains only need the endpoints.
  if (complete_keys.size() < 2 || complete_keys.size() > 64 ||
      uint64_t(high) - uint64_t(low) <= 1) return;
  pruning_keys_.assign(complete_keys.begin(), complete_keys.end());
  std::ranges::sort(pruning_keys_);
  pruning_keys_.erase(std::unique(pruning_keys_.begin(), pruning_keys_.end()), pruning_keys_.end());
}

bool RuntimeFilter::MayMatchRange(int64_t first, int64_t last) const {
  if (last < low || first > high) return false;
  if (pruning_keys_.empty()) return true;
  const auto key = std::ranges::lower_bound(pruning_keys_, first);
  return key != pruning_keys_.end() && *key <= last;
}

bool RuntimeFilter::covers(int64_t first, int64_t last) const {
  return first >= low && last <= high && !empty() &&
      (words_.empty() || (dense_ && distinct_ - 1 == uint64_t(high) - uint64_t(low)));
}

uint64_t RuntimeMaskScalar(const RuntimeFilter& f, const std::byte* p, unsigned width, unsigned count) {
  uint64_t result = 0;
  for (unsigned i = 0; i < count; ++i, p += width) {
    int64_t value;
    if (width == 8) std::memcpy(&value, p, 8);
    else { int32_t v; std::memcpy(&v, p, 4); value = v; }
    result |= uint64_t(f.Contains(value)) << i;
  }
  return result;
}

uint64_t RuntimeFilter::Mask(const std::byte* p, unsigned width, unsigned count) const {
  if (empty()) return 0;
#if defined(QUIXOTE_HAS_RUNTIME_FILTER_AVX2)
  if (__builtin_cpu_supports("avx2")) return RuntimeMaskAvx2(*this, p, width, count);
#elif defined(__aarch64__)
  const auto extent = vdupq_n_u64(words_.size() * 64 - 1);
  unsigned i = 0;
  uint64_t result = 0;
  for (; i + 2 <= count; i += 2, p += 2 * width) {
    const auto key = width == 8 ? vreinterpretq_s64_u8(vld1q_u8(reinterpret_cast<const uint8_t*>(p))) :
        vmovl_s32(vreinterpret_s32_u8(vld1_u8(reinterpret_cast<const uint8_t*>(p))));
    auto x = vreinterpretq_u64_s64(vsubq_s64(key, vdupq_n_s64(low)));
    uint64x2_t match;
    if (bitmap()) {
      const auto within = vcleq_u64(x, vdupq_n_u64(uint64_t(high) - uint64_t(low)));
      const auto idx = vshrq_n_u64(vandq_u64(x, extent), 6);
      const uint64x2_t words{words_[vgetq_lane_u64(idx, 0)], words_[vgetq_lane_u64(idx, 1)]};
      if (fold_shift_) {
        const auto segment = vshlq_u64(x, vdupq_n_s64(-int64_t(fold_shift_)));
        x = veorq_u64(x, vmull_n_u32(vmovn_u64(segment), kFoldStride));
      }
      const auto shift = vbicq_u64(vdupq_n_u64(63), x);
      match = vandq_u64(within, vshlq_u64(words, vreinterpretq_s64_u64(shift)));
    } else {
      match = vandq_u64(vcgeq_s64(key, vdupq_n_s64(low)), vcleq_s64(key, vdupq_n_s64(high)));
      if (!words_.empty()) {
        x = vmull_n_u32(vmovn_u64(veorq_u64(x, vshrq_n_u64(x, 32))), 0x9e3779b1u);
        x = veorq_u64(x, vshrq_n_u64(x, 31));
        const auto idx = vandq_u64(vshrq_n_u64(x, 12), vdupq_n_u64(words_.size() - 1));
        const uint64x2_t words{words_[vgetq_lane_u64(idx, 0)], words_[vgetq_lane_u64(idx, 1)]};
        auto bit = [](uint64x2_t v) {
          return vshlq_u64(vdupq_n_u64(1), vreinterpretq_s64_u64(vandq_u64(v, vdupq_n_u64(63))));
        };
        const auto bits = vorrq_u64(bit(x), bit(vshrq_n_u64(x, 6)));
        match = vandq_u64(match, vceqq_u64(vandq_u64(words, bits), bits));
      }
    }
    result |= ((vgetq_lane_u64(match, 0) >> 63) | ((vgetq_lane_u64(match, 1) >> 63) << 1)) << i;
  }
  return i == count ? result : result | (RuntimeMaskScalar(*this, p, width, count - i) << i);
#endif
  return RuntimeMaskScalar(*this, p, width, count);
}
}  // namespace quixote::detail

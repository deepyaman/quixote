// SPDX-License-Identifier: Apache-2.0
#include "group_hash.h"
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace quixote::detail {
#if defined(QUIXOTE_HAS_GROUP_HASH_AVX2) && !defined(QUIXOTE_MASKS_PORTABLE)
size_t HashGroupKeysAvx2(const int64_t*, size_t, uint32_t*);
#endif
void HashGroupKeys(const int64_t* values, size_t count, uint32_t* hashes) {
  size_t i = 0;
#if defined(QUIXOTE_HAS_GROUP_HASH_AVX2) && !defined(QUIXOTE_MASKS_PORTABLE)
  if (__builtin_cpu_supports("avx2")) i = HashGroupKeysAvx2(values, count, hashes);
#elif defined(__aarch64__) && defined(__ARM_NEON) && !defined(QUIXOTE_MASKS_PORTABLE)
  constexpr uint64_t prime = 11400714785074694791ULL;
  for (; i + 4 <= count; i += 4) {
    const auto a = vreinterpretq_u64_s64(vld1q_s64(values + i));
    const auto b = vreinterpretq_u64_s64(vld1q_s64(values + i+2));
    const auto lo = vcombine_u32(vmovn_u64(a), vmovn_u64(b));
    const auto hi = vcombine_u32(vshrn_n_u64(a, 32), vshrn_n_u64(b, 32));
    const auto cross = vmlaq_n_u32(vmulq_n_u32(lo, prime >> 32), hi, uint32_t(prime));
    const auto carry = vcombine_u32(vshrn_n_u64(vmull_n_u32(vget_low_u32(lo), uint32_t(prime)), 32),
                                    vshrn_n_u64(vmull_n_u32(vget_high_u32(lo), uint32_t(prime)), 32));
    vst1q_u32(hashes + i, vreinterpretq_u32_u8(vrev32q_u8(vreinterpretq_u8_u32(vaddq_u32(cross, carry)))));
  }
#endif
  for (; i < count; ++i) hashes[i] = HashNumericGroupKey(values[i], true);
}
}

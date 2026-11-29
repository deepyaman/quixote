// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.

// Adapted from Apache Arrow compute/key_map_internal_avx2.cc at 9b34c4a6.

#include "swiss_table.h"

#include <immintrin.h>

namespace quixote::detail {

// This is more or less translation of equivalent scalar code, adjusted for a
// different instruction set (e.g. missing leading zero count instruction).
//
// Returns the number of hashes actually processed, which may be less than
// requested due to alignment required by SIMD.
//
template<bool ExtractIds>
static int FilterBlocks(int num_hashes, const uint32_t* hashes, uint8_t* out_match_bitvector,
                        uint8_t* out_local_slots, uint32_t* ids, const uint8_t* blocks,
                        int num_block_bytes, int id_bytes, int hash_shift, int block_shift) {
  constexpr int unroll = 8;
  const __m256i* vhash_ptr = reinterpret_cast<const __m256i*>(hashes);
  const __m256i vstamp_mask = _mm256_set1_epi32(0x7f);

  for (int i = 0; i < num_hashes / unroll; ++i) {
    constexpr uint64_t kEachByteIs8 = 0x0808080808080808ULL;
    constexpr uint64_t kByteSequenceOfPowersOf2 = 0x8040201008040201ULL;

    // Calculate block index and hash stamp for a byte in a block
    //
    __m256i vhash = _mm256_loadu_si256(vhash_ptr + i);
    __m256i vblock_id = _mm256_srli_epi32(vhash, hash_shift);
    __m256i vstamp = _mm256_and_si256(vblock_id, vstamp_mask);
    vblock_id = _mm256_srli_epi32(vblock_id, block_shift);

    // We now split inputs and process 4 at a time,
    // in order to process 64-bit blocks
    // Block offsets are computed in 64 bits, as they may not fit in 32 bits.
    //
    __m256i voffset_A = _mm256_mul_epu32(vblock_id, _mm256_set1_epi32(num_block_bytes));
    __m256i vstamp_A = _mm256_and_si256(vstamp, _mm256_set1_epi64x(0xffffffff));
    __m256i voffset_B = _mm256_mul_epu32(_mm256_srli_epi64(vblock_id, 32),
                                         _mm256_set1_epi32(num_block_bytes));
    __m256i vstamp_B = _mm256_srli_epi64(vstamp, 32);

    const auto* blocks_i64 = reinterpret_cast<const long long*>(blocks);
    auto vblock_A = _mm256_i64gather_epi64(blocks_i64, voffset_A, 1);
    auto vblock_B = _mm256_i64gather_epi64(blocks_i64, voffset_B, 1);
    __m256i vblock_highbits_A =
        _mm256_cmpeq_epi8(vblock_A, _mm256_set1_epi8(static_cast<unsigned char>(0x80)));
    __m256i vblock_highbits_B =
        _mm256_cmpeq_epi8(vblock_B, _mm256_set1_epi8(static_cast<unsigned char>(0x80)));
    __m256i vbyte_repeat_pattern =
        _mm256_setr_epi64x(0ULL, kEachByteIs8, 0ULL, kEachByteIs8);
    vstamp_A = _mm256_shuffle_epi8(
        vstamp_A, _mm256_or_si256(vbyte_repeat_pattern, vblock_highbits_A));
    vstamp_B = _mm256_shuffle_epi8(
        vstamp_B, _mm256_or_si256(vbyte_repeat_pattern, vblock_highbits_B));
    __m256i vmatches_A = _mm256_cmpeq_epi8(vblock_A, vstamp_A);
    __m256i vmatches_B = _mm256_cmpeq_epi8(vblock_B, vstamp_B);

    // In case when there are no matches in slots and the block is full (no empty slots),
    // pretend that there is a match in the last slot.
    //
    vmatches_A = _mm256_or_si256(
        vmatches_A, _mm256_andnot_si256(vblock_highbits_A, _mm256_set1_epi64x(0xff)));
    vmatches_B = _mm256_or_si256(
        vmatches_B, _mm256_andnot_si256(vblock_highbits_B, _mm256_set1_epi64x(0xff)));

    __m256i vmatch_found = _mm256_andnot_si256(
        _mm256_blend_epi32(_mm256_cmpeq_epi64(vmatches_A, _mm256_setzero_si256()),
                           _mm256_cmpeq_epi64(vmatches_B, _mm256_setzero_si256()),
                           0xaa),  // 0b10101010
        _mm256_set1_epi8(static_cast<unsigned char>(0xff)));
    vmatches_A =
        _mm256_sad_epu8(_mm256_and_si256(_mm256_or_si256(vmatches_A, vblock_highbits_A),
                                         _mm256_set1_epi64x(kByteSequenceOfPowersOf2)),
                        _mm256_setzero_si256());
    vmatches_B =
        _mm256_sad_epu8(_mm256_and_si256(_mm256_or_si256(vmatches_B, vblock_highbits_B),
                                         _mm256_set1_epi64x(kByteSequenceOfPowersOf2)),
                        _mm256_setzero_si256());
    __m256i vmatches = _mm256_or_si256(vmatches_A, _mm256_slli_epi64(vmatches_B, 32));

    // We are now back to processing 8 at a time.
    // Each lane contains 8-bit bit vector marking slots that are matches.
    // We need to find leading zeroes count for all slots.
    //
    // Emulating lzcnt in lowest bytes of 32-bit elements
    __m256i vgt = _mm256_cmpgt_epi32(_mm256_set1_epi32(16), vmatches);
    __m256i vlocal_slot =
        _mm256_blendv_epi8(_mm256_srli_epi32(vmatches, 4),
                           _mm256_and_si256(vmatches, _mm256_set1_epi32(0x0f)), vgt);
    vlocal_slot = _mm256_shuffle_epi8(
        _mm256_setr_epi8(4, 3, 2, 2, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 4, 3, 2, 2, 1, 1,
                         1, 1, 0, 0, 0, 0, 0, 0, 0, 0),
        vlocal_slot);
    vlocal_slot = _mm256_add_epi32(_mm256_and_si256(vlocal_slot, _mm256_set1_epi32(0xff)),
                                   _mm256_and_si256(vgt, _mm256_set1_epi32(4)));

    if constexpr (ExtractIds) {
      // The caller bounds signed gather offsets. SwissTable pads its last block
      // so an unaligned four-byte load can extract even the final compact ID.
      const auto offsets = _mm256_add_epi32(
          _mm256_mullo_epi32(vblock_id, _mm256_set1_epi32(num_block_bytes)),
          _mm256_mullo_epi32(vlocal_slot, _mm256_set1_epi32(id_bytes)));
      const auto packed = _mm256_i32gather_epi32(reinterpret_cast<const int*>(blocks + 8), offsets, 1);
      const auto mask = _mm256_set1_epi32(UINT32_MAX >> (32 - 8 * id_bytes));
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(ids + i * unroll), _mm256_and_si256(packed, mask));
    }

    // Pack the eight block-local slots into eight consecutive bytes.
    uint64_t local_slot = _mm256_extract_epi64(
        _mm256_permutevar8x32_epi32(
            _mm256_shuffle_epi8(
                vlocal_slot, _mm256_setr_epi32(0x0c080400, 0, 0, 0, 0x0c080400, 0, 0, 0)),
            _mm256_setr_epi32(0, 4, 0, 0, 0, 0, 0, 0)),
        0);
    swiss_util::SafeStore(out_local_slots + i * unroll, local_slot);

    // Each 32-bit lane is all zeros or all ones. Its sign bit is sufficient.
    out_match_bitvector[i] = _mm256_movemask_ps(_mm256_castsi256_ps(vmatch_found));
  }

  return num_hashes - (num_hashes % unroll);
}

int SwissTable::early_filter_imp_avx2_x8(int n, const uint32_t* hashes, uint8_t* matches,
                                         uint8_t* slots) const {
  const auto width = num_groupid_bits_from_log_blocks(log_blocks_);
  return FilterBlocks<false>(n, hashes, matches, slots, nullptr,
      reinterpret_cast<const uint8_t*>(blocks_.data()), num_block_bytes_from_num_groupid_bits(width),
      width / 8, bits_shift_for_block_and_stamp_, bits_shift_for_block_);
}

int FilterGroupIdsAvx2(int n, const uint32_t* hashes, uint8_t* matches, uint8_t* slots,
                       uint32_t* ids, const uint8_t* blocks, int stride, int id_bytes,
                       int hash_shift, int block_shift) {
  return FilterBlocks<true>(n, hashes, matches, slots, ids, blocks, stride, id_bytes,
                            hash_shift, block_shift);
}

}  // namespace quixote::detail

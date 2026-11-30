// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <array>
#include <cstdint>
#include <memory_resource>
#include <span>
#include <vector>

namespace quixote::detail::parquet_gzip {
// The page buffers outlive every Advance call. Back-references use the decoded
// page as the history window, limited to bytes from the current Gzip member.
class Decoder {
 public:
  void Begin(std::span<const std::byte> input, std::span<std::byte> output);
  bool Advance(size_t& quantum);

 private:
  struct Tree {
    std::array<uint16_t, 16> counts;
    std::array<uint16_t, 288> symbols;
    unsigned max_bits;
    void Build(std::span<const uint8_t> lengths, bool code_lengths = false);
  };
  unsigned Bits(unsigned count);
  unsigned Symbol(const Tree& tree);
  void MemberHeader();
  void BlockHeader();
  void DynamicTrees();
  void EndBlock();
  void Token();
  void Copy(size_t count);

  enum class Phase { Member, NameComment, Block, Stored, Codes, Trailer, Done };
  Phase phase_;
  std::span<const std::byte> input_;
  std::span<std::byte> output_;
  size_t produced_, member_start_, remaining_, distance_;
  unsigned flags_, bits_, bit_count_;
  bool final_;
  uint32_t crc_, header_crc_;
  Tree literals_, distances_;
};

void Encode(std::span<const std::byte> input, std::pmr::vector<uint32_t>& table,
            std::pmr::vector<std::byte>& output);
}  // namespace quixote::detail::parquet_gzip

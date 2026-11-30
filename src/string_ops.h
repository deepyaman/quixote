// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace quixote::detail {
void GatherStringOffsets(const std::byte* offsets, std::span<const uint32_t> selection, int32_t* ends);
using ByteSearch = size_t (*)(std::string_view, char);
size_t FindByteScalar(std::string_view text, char byte);
size_t FindByteAvx2(std::string_view text, char byte);
ByteSearch NativeByteSearch();
bool ContainsString(std::string_view text, std::string_view needle, ByteSearch search);
bool LikeString(std::string_view text, std::string_view pattern, ByteSearch search);
std::string_view Substring(std::string_view text, int64_t start, int64_t length);
}

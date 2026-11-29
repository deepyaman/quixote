// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
#include <string_view>

namespace quixote::detail {
using ByteSearch = size_t (*)(std::string_view, char);
size_t FindByteScalar(std::string_view text, char byte);
size_t FindByteAvx2(std::string_view text, char byte);
ByteSearch NativeByteSearch();
bool ContainsString(std::string_view text, std::string_view needle, ByteSearch search);
bool LikeString(std::string_view text, std::string_view pattern, ByteSearch search);
std::string_view Substring(std::string_view text, int64_t start, int64_t length);
}

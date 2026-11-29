// SPDX-License-Identifier: Apache-2.0
#include "string_ops.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace quixote::detail {
// Returning the input length for a miss also composes with scalar tail scans.
size_t FindByteScalar(std::string_view text, char byte) {
  for (size_t i = 0; i < text.size(); ++i) if (text[i] == byte) return i;
  return text.size();
}

#if defined(__aarch64__)
static size_t FindByteNeon(std::string_view text, char byte) {
  const auto needle = vdupq_n_u8(static_cast<uint8_t>(byte));
  size_t i = 0;
  for (; text.size() - i >= 16; i += 16) {
    const auto block = vld1q_u8(reinterpret_cast<const uint8_t*>(text.data() + i));
    if (vmaxvq_u8(vceqq_u8(needle, block))) break;
  }
  return i + FindByteScalar(text.substr(i), byte);
}
#endif

ByteSearch NativeByteSearch() {
#if defined(QUIXOTE_HAS_STRING_AVX2)
  return __builtin_cpu_supports("avx2") ? FindByteAvx2 : FindByteScalar;
#elif defined(__aarch64__)
  return FindByteNeon;
#else
  return FindByteScalar;
#endif
}

bool ContainsString(std::string_view text, std::string_view needle, ByteSearch search) {
  if (needle.empty()) return true;
  while (text.size() >= needle.size()) {
    const auto candidates = text.substr(0, text.size() - needle.size() + 1);
    auto i = search(candidates, needle.front());
    if (i == candidates.size()) return false;
    text.remove_prefix(i);
    if (text.starts_with(needle)) return true;
    text.remove_prefix(1);
  }
  return false;
}

static size_t NextCharacter(std::string_view text, size_t pos) {
  ++pos;
  while (pos < text.size() && (static_cast<unsigned char>(text[pos]) & 0xc0) == 0x80) ++pos;
  return pos;
}

bool LikeString(std::string_view text, std::string_view pattern, ByteSearch search) {
  size_t pos = 0, token = 0, retry = 0, after_percent = pattern.npos;
  while (pos < text.size()) {
    if (token < pattern.size() && pattern[token] == '%') {
      after_percent = ++token;
      retry = pos;
      if (token == pattern.size()) return true;
    } else if (token < pattern.size() && pattern[token] == '_') {
      pos = NextCharacter(text, pos);
      ++token;
    } else if (token < pattern.size() && text[pos] == pattern[token]) {
      ++pos;
      ++token;
    } else if (after_percent != pattern.npos && retry < text.size()) {
      retry = NextCharacter(text, retry);
      token = after_percent;
      if (pattern[token] != '_' && pattern[token] != '%')
        retry += search(text.substr(retry), pattern[token]);
      pos = retry;
    } else return false;
  }
  while (token < pattern.size() && pattern[token] == '%') ++token;
  return token == pattern.size();
}

std::string_view Substring(std::string_view text, int64_t start, int64_t length) {
  // SQL intersects the requested one-based interval with the string.
  if (start <= 0) {
    if (start <= 1 - length) return {};
    length -= 1 - start;
    start = 1;
  }
  size_t pos = 0;
  while (pos < text.size() && --start > 0) pos = NextCharacter(text, pos);
  const auto begin = pos;
  while (pos < text.size() && length-- > 0) pos = NextCharacter(text, pos);
  return text.substr(begin, pos - begin);
}
}

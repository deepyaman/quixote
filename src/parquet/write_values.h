// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "write_metadata.h"
#include <map>
#include <string_view>

namespace quixote::detail::parquet_write {
// Keys borrow their row group's batch leases. Dictionary ids follow wire order.
using WriteDictionary = std::pmr::map<std::string_view, uint32_t>;
ValueEncoding EncodePageValues(Type type, std::span<const std::string_view> values, bool first_page,
                               WriteDictionary& dictionary, Bytes& dictionary_page, Bytes& output,
                               int64_t& byte_array_data_bytes);
}  // namespace quixote::detail::parquet_write

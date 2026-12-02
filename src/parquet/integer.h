// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "quixote/batch.h"
#include "vendor/parquet/parquet_types.h"

namespace quixote::detail {
// Parquet writes 8- and 16-bit values in a four-byte signed physical lane.
struct ParquetInteger {
  Type type;
  parquet_format::ConvertedType::type converted;
};
inline constinit const ParquetInteger parquet_integers[] = {
    {Type::Int8, parquet_format::ConvertedType::INT_8},
    {Type::Int16, parquet_format::ConvertedType::INT_16},
    {Type::Int32, parquet_format::ConvertedType::INT_32},
    {Type::Int64, parquet_format::ConvertedType::INT_64},
    {Type::UInt8, parquet_format::ConvertedType::UINT_8},
    {Type::UInt16, parquet_format::ConvertedType::UINT_16},
    {Type::UInt32, parquet_format::ConvertedType::UINT_32},
    {Type::UInt64, parquet_format::ConvertedType::UINT_64},
};
inline bool NeedsIntegerAnnotation(Type type) {
  return type.integer_bits() && type != Type::Int32 && type != Type::Int64;
}
}

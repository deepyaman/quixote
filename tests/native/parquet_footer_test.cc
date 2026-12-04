// SPDX-License-Identifier: Apache-2.0
// The footer's row groups are decoded in place. These checks compare that
// decoder with the generated Thrift reader on real and damaged footers.
#include "quixote/parquet.h"
#include "quixote/error.h"
#include "array_fixture.h"
#include "check.h"
#include "runtime_factory.h"
#include "parquet/file.h"
#include "parquet/file_metadata.h"
#include "vendor/parquet/parquet_types.h"
#include "vendor/thrift/protocol/TCompactProtocol.h"
#include "vendor/thrift/transport/TBufferTransports.h"
#include <cstring>
#include <filesystem>
#include <iostream>
#include <optional>
#include <random>
#include <unistd.h>

namespace {
using namespace quixote;
using namespace quixote::detail::parquet_scan;
namespace format = quixote::detail::parquet_format;

class MemoryFile final : public File {
 public:
  explicit MemoryFile(std::vector<std::byte> bytes) : bytes_(std::move(bytes)) {}
  int64_t size() const override { return static_cast<int64_t>(bytes_.size()); }
  bool CanReadAvailable() const noexcept override { return false; }
  std::size_t ReadAvailable(int64_t, std::span<std::byte>) const override { return 0; }
  void Read(int64_t offset, std::span<std::byte> out) const override {
    CHECK(offset >= 0 && static_cast<size_t>(offset) <= bytes_.size() && out.size() <= bytes_.size() - offset);
    std::memcpy(out.data(), bytes_.data() + offset, out.size());
  }
 private:
  std::vector<std::byte> bytes_;
};

std::vector<std::byte> ReadAll(const std::string& path) {
  const auto file = OpenFile(path);
  std::vector<std::byte> bytes(file->size());
  file->Read(0, bytes);
  return bytes;
}

uint32_t FooterLength(const std::vector<std::byte>& file) {
  uint32_t length = 0;
  std::memcpy(&length, file.data() + file.size() - 8, 4);
  return length;
}

// The whole footer through the generated reader, or nothing if it rejects it.
std::optional<format::FileMetaData> Reference(const std::vector<std::byte>& file) {
  using Transport = quixote_thrift::thrift::transport::TMemoryBuffer;
  const auto length = FooterLength(file);
  auto* start = reinterpret_cast<uint8_t*>(const_cast<std::byte*>(file.data())) + file.size() - 8 - length;
  format::FileMetaData parsed;
  try {
    auto input = std::make_shared<Transport>(start, length, Transport::OBSERVE);
    quixote_thrift::thrift::protocol::TCompactProtocolT<Transport> protocol(input);
    parsed.read(&protocol);
    if (input->available_read()) return {};
  } catch (const quixote_thrift::thrift::TException&) {
    return {};
  }
  return parsed;
}

// Every field is a single column, so field `i` is leaf `i`. A repeated leaf is a list.
bool Flat(const format::FileMetaData& ref) {
  if (ref.schema.empty()) return false;
  for (size_t i = 1; i < ref.schema.size(); ++i)
    if (!ref.schema[i].__isset.type || ref.schema[i].repetition_type == format::FieldRepetitionType::REPEATED)
      return false;
  return true;
}

bool Encrypted(const format::FileMetaData& ref) {
  for (const auto& group : ref.row_groups)
    for (const auto& chunk : group.columns)
      if (chunk.__isset.crypto_metadata || chunk.__isset.encrypted_column_metadata) return true;
  return false;
}

// `leaves[c]` is the schema leaf behind selected column `c`.
void Compare(const FileMetadata& got, const format::FileMetaData& ref, const std::vector<size_t>& leaves) {
  CHECK(got.groups.size() == ref.row_groups.size());
  int64_t rows = 0;
  for (size_t g = 0; g < got.groups.size(); ++g) {
    const auto& group = got.groups[g];
    const auto& wire = ref.row_groups[g];
    CHECK(group.rows == wire.num_rows && group.ordinal == static_cast<uint64_t>(rows));
    CHECK(group.columns.size() == leaves.size());
    for (size_t c = 0; c < leaves.size(); ++c) {
      const auto& range = group.columns[c];
      const auto& chunk = wire.columns[leaves[c]];
      const auto& column = chunk.meta_data;
      auto offset = column.data_page_offset;
      if (column.__isset.dictionary_page_offset) offset = std::min(offset, column.dictionary_page_offset);
      if (column.__isset.index_page_offset) offset = std::min(offset, column.index_page_offset);
      CHECK(range.offset == offset && range.length == column.total_compressed_size);
      CHECK(range.values == column.num_values && range.uncompressed_bytes == column.total_uncompressed_size);
      CHECK(range.external == !chunk.file_path.empty());
      const bool indexed = chunk.__isset.offset_index_offset && chunk.__isset.offset_index_length;
      if (indexed) {
        CHECK(group.indexes.size() == leaves.size());
        CHECK(group.indexes[c].offsets.offset == chunk.offset_index_offset &&
              group.indexes[c].offsets.length == chunk.offset_index_length);
        CHECK(group.indexes[c].data_offset == column.data_page_offset);
      }
      const bool usable = column.__isset.statistics && column.num_values == wire.num_rows;
      const auto& stats = column.statistics;
      const bool counted = usable && stats.__isset.null_count && stats.null_count >= 0 &&
                           stats.null_count <= wire.num_rows;
      CHECK(range.null_count == (counted ? stats.null_count : -1));
      const bool type_order = ref.column_orders.size() == wire.columns.size() &&
          ref.column_orders[leaves[c]].__isset.TYPE_ORDER &&
          !ref.column_orders[leaves[c]].__isset.IEEE_754_TOTAL_ORDER &&
          !ref.column_orders[leaves[c]].__isset.INT96_TIMESTAMP_ORDER;
      if (usable && type_order && (stats.__isset.min_value || stats.__isset.max_value) &&
          column.type != format::Type::BOOLEAN) {
        CHECK(range.lower.has_value() == stats.__isset.min_value && range.upper.has_value() == stats.__isset.max_value);
        if (range.lower) CHECK(*range.lower == stats.min_value);
        if (range.upper) CHECK(*range.upper == stats.max_value);
      }
    }
    rows += group.rows;
  }
}

std::vector<size_t> AllLeaves(const format::FileMetaData& ref) {
  std::vector<size_t> leaves(ref.schema.size() - 1);
  for (size_t i = 0; i < leaves.size(); ++i) leaves[i] = i;
  return leaves;
}

// Undamaged files: every column, then a reordered subset.
void MatchesGeneratedReader(const std::vector<std::byte>& bytes) {
  const auto ref = Reference(bytes);
  CHECK(ref && Flat(*ref));
  const MemoryFile file(bytes);
  Compare(ReadMetadata(file, {}), *ref, AllLeaves(*ref));
  const auto fields = ref->schema.size() - 1;
  if (fields < 2) return;
  std::vector<std::string> names{ref->schema[fields].name, ref->schema[1].name};
  const auto subset = ReadMetadata(file, names);
  CHECK(subset.schema.fields.size() == 2 && subset.schema.fields[0].name == names[0]);
  Compare(subset, *ref, {fields - 1, 0});
}

// True for the errors raised while decoding Thrift bytes, as opposed to checking what they say.
bool Undecodable(std::string_view message) {
  for (std::string_view part : {" in Parquet metadata", "Parquet metadata ends", "Parquet metadata lacks",
                                "Parquet metadata is nested"})
    if (message.find(part) != message.npos) return true;
  return false;
}

// Damaged footers must be rejected or decoded within bounds. When both
// readers accept one, they must still agree.
void SurvivesDamage(const std::vector<std::byte>& original, std::mt19937& random, int rounds,
                    int& accepted, int& rejected) {
  const auto length = FooterLength(original);
  const auto start = original.size() - 8 - length;
  for (int round = 0; round < rounds; ++round) {
    auto bytes = original;
    const auto at = start + random() % length;
    switch (random() % 3) {
      case 0: bytes[at] = static_cast<std::byte>(random()); break;
      case 1: bytes[at] ^= static_cast<std::byte>(1u << (random() % 8)); break;
      default: {
        // Drop bytes from the middle of the footer and correct its length.
        const auto drop = std::min<size_t>(1 + random() % 4, original.size() - 8 - at);
        bytes.erase(bytes.begin() + at, bytes.begin() + at + drop);
        const auto shorter = static_cast<uint32_t>(length - drop);
        std::memcpy(bytes.data() + bytes.size() - 8, &shorter, 4);
      }
    }
    if (FooterLength(bytes) == 0) continue;
    const auto ref = Reference(bytes);
    std::optional<FileMetadata> got;
    try {
      got = ReadMetadata(MemoryFile(bytes), {});
    } catch (const EngineError& error) {
      CHECK(error.code() == ErrorCode::Invalid || error.code() == ErrorCode::NotImplemented);
      // Only the file's meaning may be rejected once the generated reader has decoded it.
      CHECK(!ref || !Undecodable(error.what()));
      ++rejected;
      continue;
    }
    ++accepted;
    if (ref && Flat(*ref) && !Encrypted(*ref)) Compare(*got, *ref, AllLeaves(*ref));
  }
}

std::vector<std::byte> ManyGroups(const std::string& dir) {
  const auto path = (std::filesystem::path(dir) / "groups.parquet").string();
  const Schema schema{{{"k", Type::Int64, true, {}}, {"v", Type::Int64, false, {}}, {"w", Type::Int64, true, {}}}, {}};
  std::vector<Cell> keys, values, sparse;
  for (int i = 0; i < 2000; ++i) {
    keys.emplace_back(i % 7 == 0 ? Cell{} : Cell{i});
    values.emplace_back(1000 - i);
    sparse.emplace_back(i >= 256 && i < 512 ? Cell{} : Cell{i * 3});
  }
  auto runtime = MakeTestRuntime({1, 1, 16 << 20});
  Session session(runtime, 8 << 20);
  WriteParquet(session.FromTable(Table::FromBatches(schema, {FixtureBatch(schema, {keys, values, sparse})})),
               path, {.row_group_rows = 128, .page_rows = 16});
  return ReadAll(path);
}
}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  char scratch[] = "/tmp/quixote-footer-XXXXXX";
  CHECK(mkdtemp(scratch));
  std::vector<std::vector<std::byte>> files;
  files.push_back(ManyGroups(scratch));
  std::filesystem::remove_all(scratch);
  const auto groups = Reference(files.front());
  CHECK(groups && groups->row_groups.size() == 16);
  for (const auto& entry : std::filesystem::directory_iterator(argv[1])) {
    if (entry.path().extension() != ".parquet") continue;
    auto bytes = ReadAll(entry.path().string());
    const auto ref = Reference(bytes);
    if (ref && Flat(*ref)) files.push_back(std::move(bytes));
  }
  CHECK(files.size() > 8);
  int accepted = 0, rejected = 0;
  std::mt19937 random(20261204);
  for (const auto& bytes : files) {
    bool readable = true;
    try { ReadMetadata(MemoryFile(bytes), {}); }
    catch (const EngineError&) { readable = false; }  // Fixtures of invalid or unsupported files.
    if (readable) MatchesGeneratedReader(bytes);
    SurvivesDamage(bytes, random, 1500, accepted, rejected);
  }
  CHECK(accepted > 1000 && rejected > 1000);
  std::cout << "footers=" << files.size() << " accepted=" << accepted << " rejected=" << rejected << "\n";
  return 0;
}

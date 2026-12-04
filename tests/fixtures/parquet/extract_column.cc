// SPDX-License-Identifier: MIT
// Fixture tool: retain original page bytes, reduce only the footer to one leaf.
#include "vendor/parquet/parquet_types.h"
#include "vendor/thrift/protocol/TCompactProtocol.h"
#include "vendor/thrift/transport/TBufferTransports.h"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <stdexcept>

int main(int argc, char** argv) {
  if (argc != 4) throw std::runtime_error("expected INPUT COLUMN OUTPUT");
  namespace format = quixote::detail::parquet_format;
  namespace thrift = quixote_thrift::thrift;
  using Transport = thrift::transport::TMemoryBuffer;
  using Protocol = thrift::protocol::TCompactProtocolT<Transport>;
  std::ifstream source(argv[1], std::ios::binary);
  std::string bytes{std::istreambuf_iterator<char>(source), {}};
  if (bytes.size() < 12) throw std::runtime_error("short input");
  uint32_t size = 0;
  for (int i = 0; i < 4; ++i) size |= uint32_t(uint8_t(bytes[bytes.size() - 8 + i])) << (8 * i);
  if (size > bytes.size() - 12) throw std::runtime_error("invalid footer size");
  const auto start = bytes.size() - 8 - size;
  auto input = std::make_shared<Transport>(reinterpret_cast<uint8_t*>(bytes.data() + start), size, Transport::OBSERVE);
  Protocol decoder(input);
  format::FileMetaData metadata;
  metadata.read(&decoder);
  auto leaf = std::find_if(metadata.schema.begin() + 1, metadata.schema.end(), [&](const auto& f) {
    return f.name == argv[2];
  });
  if (leaf == metadata.schema.end() || !leaf->__isset.type || leaf->type != format::Type::INT64)
    throw std::runtime_error("expected an int64 leaf");
  const auto field = *leaf;
  metadata.schema.resize(1);
  metadata.schema[0].__set_num_children(1);
  metadata.schema.push_back(field);
  metadata.__isset.key_value_metadata = false;
  metadata.__isset.column_orders = false;
  for (auto& group : metadata.row_groups) {
    auto column = std::find_if(group.columns.begin(), group.columns.end(), [&](const auto& c) {
      return c.meta_data.path_in_schema == std::vector<std::string>{argv[2]};
    });
    if (column == group.columns.end()) throw std::runtime_error("expected a flat column");
    const auto chunk = *column;
    group.columns = {chunk};
    group.total_byte_size = chunk.meta_data.total_uncompressed_size;
    group.__set_total_compressed_size(chunk.meta_data.total_compressed_size);
  }
  auto encoded = std::make_shared<Transport>();
  Protocol encoder(encoded);
  metadata.write(&encoder);
  uint8_t* footer;
  encoded->getBuffer(&footer, &size);
  std::ofstream output(argv[3], std::ios::binary);
  output.write(bytes.data(), start);
  output.write(reinterpret_cast<char*>(footer), size);
  for (int i = 0; i < 4; ++i) output.put(char(size >> (8 * i)));
  output.write("PAR1", 4);
  if (!output) throw std::runtime_error("fixture write failed");
}

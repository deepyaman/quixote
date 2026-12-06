// SPDX-License-Identifier: MIT
// E3 probe: top-K over a wide table, eager or late-materialized, from Parquet
// or Vortex. Ranks by l_extendedprice DESC, row_id ASC (deterministic ties).
//   eager: scan every column, sort, limit.
//   late:  top-K over (l_extendedprice, row_id) only, then fetch the K rows'
//          payload by position (Vortex take scan, or Parquet row_id IN list)
//          and restore rank order.
// The checksum covers every value of the K rows in rank order and must agree
// across all four combinations.
#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "batch.h"
#include "pipeline.h"
#include "query.h"
#include "quixote/parquet.h"
#include "quixote/vortex.h"
#include "utf8.h"
#include "vortex/scan_plan.h"

namespace {
using namespace quixote;
using Clock = std::chrono::steady_clock;
namespace vx = quixote::detail::vortex;

std::map<std::string, std::string> Args(int argc, char** argv) {
  std::map<std::string, std::string> args;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg.rfind("--", 0) != 0 || arg.find('=') == std::string::npos)
      throw std::runtime_error("expected --name=value, got " + arg);
    args[arg.substr(2, arg.find('=') - 2)] = arg.substr(arg.find('=') + 1);
  }
  return args;
}

std::string Need(const std::map<std::string, std::string>& args, const std::string& name) {
  const auto it = args.find(name);
  if (it == args.end()) throw std::runtime_error("missing --" + name);
  return it->second;
}

double CpuSeconds() {
  rusage usage{};
  getrusage(RUSAGE_SELF, &usage);
  return usage.ru_utime.tv_sec + usage.ru_stime.tv_sec + (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
}

uint64_t Mix(uint64_t hash, uint64_t value) { return hash ^ (value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2)); }

uint64_t Bytes(const void* data, std::size_t size) {
  uint64_t hash = 1469598103934665603ULL;
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (std::size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 1099511628211ULL;
  return hash;
}

// Hash of one row's values, in schema order.
uint64_t RowHash(const Batch& batch, uint64_t r) {
  uint64_t hash = 0;
  const auto columns = detail::Columns(batch);
  for (std::size_t c = 0; c < columns.size(); ++c) {
    const auto& column = columns[c];
    const auto& type = batch.schema().fields[c].type;
    const uint64_t i = column.offset + r;
    const bool valid = !column.validity.size() ||
        (std::to_integer<unsigned>(column.validity.data()[i / 8]) >> (i % 8)) & 1;
    if (!valid) { hash = Mix(hash, 0xdeadbeef); continue; }
    if (type.is_text() || type.is_binary()) {
      const auto value = detail::StringAt(column, r);
      hash = Mix(hash, Bytes(value->data(), value->size()));
    } else if (type == Type::Boolean) {
      hash = Mix(hash, (std::to_integer<unsigned>(column.values.data()[i / 8]) >> (i % 8)) & 1);
    } else {
      const std::size_t width = detail::ValueBitWidth(type) / 8;
      hash = Mix(hash, Bytes(column.values.data() + i * width, width));
    }
  }
  return hash;
}

std::size_t Index(const Schema& schema, const std::string& name) {
  for (std::size_t i = 0; i < schema.fields.size(); ++i)
    if (schema.fields[i].name == name) return i;
  throw std::runtime_error("missing column " + name);
}

int64_t Int64At(const Batch& batch, std::size_t column, uint64_t r) {
  const auto& data = detail::Columns(batch)[column];
  int64_t value;
  std::memcpy(&value, data.values.data() + (data.offset + r) * 8, 8);
  return value;
}

const std::vector<SortKey> kOrder{{"l_extendedprice", true, false}, {"row_id", false, false}};

// Rank-ordered hash of an already ranked table.
uint64_t RankedChecksum(const Table& table) {
  uint64_t hash = 0;
  for (const auto& batch : table.batches())
    for (uint64_t r = 0; r < batch.num_rows(); ++r) hash = Mix(hash, RowHash(batch, r));
  return hash;
}
}  // namespace

int main(int argc, char** argv) {
  try {
    const auto args = Args(argc, argv);
    const std::string format = Need(args, "format"), file = Need(args, "file"), strategy = Need(args, "strategy");
    const uint64_t k = std::stoull(Need(args, "k")), repeat = std::stoull(Need(args, "repeat"));
    const std::size_t cpu = std::stoul(Need(args, "cpu")), io = std::stoul(Need(args, "io"));
    if (format != "vortex" && format != "parquet") throw std::runtime_error("format must be vortex or parquet");
    if (strategy != "eager" && strategy != "late") throw std::runtime_error("strategy must be eager or late");

    auto runtime = Runtime::Make({cpu, io, uint64_t(8) << 30});
    Session session(runtime, uint64_t(4) << 30);
    // Plans that only read metadata are built once, as a server would.
    const auto all = format == "vortex" ? ScanVortex(session, file) : ScanParquet(session, file);
    const std::vector<std::string> narrow_columns{"l_extendedprice", "row_id"};
    const auto narrow = format == "vortex" ? ScanVortex(session, file, narrow_columns)
                                           : ScanParquet(session, file, narrow_columns);
    std::shared_ptr<const vx::VortexFiles> files;
    if (format == "vortex") files = vx::OpenVortexFiles({file}, std::nullopt);

    uint64_t checksum = 0, rows = 0;
    const double cpu_before = CpuSeconds();
    const auto begin = Clock::now();
    for (uint64_t iteration = 0; iteration < repeat; ++iteration) {
      if (strategy == "eager") {
        const auto table = all.Sort(kOrder).Limit(k).Collect();
        checksum = Mix(checksum, RankedChecksum(table));
        rows += table.num_rows();
        continue;
      }
      // Pass 1: rank on the narrow key and row identity.
      const auto ranked = narrow.Sort(kOrder).Limit(k).Collect();
      std::vector<uint64_t> by_rank;
      for (const auto& batch : ranked.batches())
        for (uint64_t r = 0; r < batch.num_rows(); ++r)
          by_rank.push_back(static_cast<uint64_t>(Int64At(batch, 1, r)));
      std::vector<uint64_t> positions = by_rank;
      std::sort(positions.begin(), positions.end());
      // Pass 2: fetch the payload of those rows, in position order.
      const Table payload = [&] {
        if (format == "vortex") {
          auto plan = vx::MakeVortexTake(files, positions);
          return detail::QueryAccess::Make(session, std::make_shared<detail::Input>(std::move(plan))).Collect();
        }
        std::vector<InValue> in(positions.begin(), positions.end());
        return all.Filter(Col("row_id").IsIn(std::move(in))).Collect();
      }();
      // Restore rank order without copying rows.
      std::unordered_map<uint64_t, std::pair<std::size_t, uint64_t>> where;
      const std::size_t id = Index(payload.schema(), "row_id");
      for (std::size_t b = 0; b < payload.batches().size(); ++b)
        for (uint64_t r = 0; r < payload.batches()[b].num_rows(); ++r)
          where[static_cast<uint64_t>(Int64At(payload.batches()[b], id, r))] = {b, r};
      uint64_t hash = 0;
      for (const auto position : by_rank) {
        const auto [b, r] = where.at(position);
        hash = Mix(hash, RowHash(payload.batches()[b], r));
      }
      checksum = Mix(checksum, hash);
      rows += by_rank.size();
    }
    const double wall = std::chrono::duration<double>(Clock::now() - begin).count();
    std::printf("{\"format\":\"%s\",\"strategy\":\"%s\",\"k\":%llu,\"repeat\":%llu,\"rows\":%llu,"
                "\"checksum\":\"%016llx\",\"cpu_s\":%.6f,\"long_elapsed_s\":%.6f,\"held_bytes\":0}\n",
                format.c_str(), strategy.c_str(), (unsigned long long)k, (unsigned long long)repeat,
                (unsigned long long)rows, (unsigned long long)checksum, CpuSeconds() - cpu_before, wall);
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "topk_probe: %s\n", e.what());
    return 1;
  }
}

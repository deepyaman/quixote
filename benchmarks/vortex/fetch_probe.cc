// SPDX-License-Identifier: MIT
// E1 probe: fetch k rows by position, many times, through the engine, from
// Vortex (take scan) or Parquet (row_id IN list with page-index pruning).
// Prints one JSON object. Every fetched value feeds a checksum, so neither
// format can skip decoding; the checksum must agree across formats.
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <set>
#include <string>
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

// From /proc/self/io: bytes read through read calls (rchar), read calls
// (syscr), and bytes fetched from the device (read_bytes). Zero elsewhere.
struct ReadCounts {
  uint64_t bytes = 0, calls = 0, device = 0;
};
ReadCounts ReadCounters() {
  std::ifstream io("/proc/self/io");
  ReadCounts counts;
  std::string key;
  uint64_t value;
  while (io >> key >> value) {
    if (key == "rchar:") counts.bytes = value;
    if (key == "syscr:") counts.calls = value;
    if (key == "read_bytes:") counts.device = value;
  }
  return counts;
}

uint64_t Mix(uint64_t hash, uint64_t value) {
  hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
  return hash;
}

uint64_t Bytes(const std::byte* data, std::size_t size) {
  uint64_t hash = 1469598103934665603ULL;
  for (std::size_t i = 0; i < size; ++i) hash = (hash ^ std::to_integer<uint8_t>(data[i])) * 1099511628211ULL;
  return hash;
}

// Order-sensitive hash of every value and null in the table.
uint64_t Checksum(const Table& table) {
  uint64_t hash = 0;
  for (const auto& batch : table.batches()) {
    const auto columns = detail::Columns(batch);
    for (uint64_t r = 0; r < batch.num_rows(); ++r) {
      for (std::size_t c = 0; c < columns.size(); ++c) {
        const auto& column = columns[c];
        const auto& type = batch.schema().fields[c].type;
        const uint64_t i = column.offset + r;
        const bool valid = !column.validity.size() ||
            (std::to_integer<unsigned>(column.validity.data()[i / 8]) >> (i % 8)) & 1;
        if (!valid) { hash = Mix(hash, 0xdeadbeef); continue; }
        if (type.is_text() || type.is_binary()) {
          const auto value = detail::StringAt(column, r);
          hash = Mix(hash, Bytes(reinterpret_cast<const std::byte*>(value->data()), value->size()));
        } else if (type == Type::Boolean) {
          hash = Mix(hash, (std::to_integer<unsigned>(column.values.data()[i / 8]) >> (i % 8)) & 1);
        } else {
          const std::size_t width = detail::ValueBitWidth(type) / 8;
          hash = Mix(hash, Bytes(column.values.data() + i * width, width));
        }
      }
    }
  }
  return hash;
}

uint64_t FileRows(const Session& session, const std::string& format, const std::string& file) {
  const auto empty = std::vector<std::string>{};
  const auto query = format == "vortex" ? ScanVortex(session, file, empty) : ScanParquet(session, file, empty);
  const auto table = query.Select({CountRows().Alias("n")}).Collect();
  int64_t n;
  std::memcpy(&n, detail::Columns(table.batches()[0])[0].values.data(), 8);
  return static_cast<uint64_t>(n);
}

// Drops the file's clean pages from the page cache, so the next request reads
// from the device. Runs outside the timed region.
void Evict(const std::string& path) {
#if defined(__APPLE__)
  // macOS has no unprivileged way to drop one file's cached pages.
  (void)path;
  throw std::runtime_error("cold reads are not supported on macOS");
#else
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) throw std::runtime_error("cannot open " + path + " to evict it");
  const int error = ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
  ::close(fd);
  if (error) throw std::runtime_error("posix_fadvise failed for " + path);
#endif
}

// std::uniform_int_distribution differs between standard libraries, so
// positions come straight from mt19937_64, whose output the standard fixes;
// every platform then fetches the same rows. The modulo bias is negligible.
uint64_t Below(std::mt19937_64& random, uint64_t bound) { return random() % bound; }

std::vector<uint64_t> Positions(std::mt19937_64& random, const std::string& mode, uint64_t k, uint64_t rows) {
  std::vector<uint64_t> positions;
  if (mode == "clustered") {
    const uint64_t start = Below(random, rows - k + 1);
    for (uint64_t i = 0; i < k; ++i) positions.push_back(start + i);
  } else if (mode == "scattered") {
    std::set<uint64_t> chosen;
    while (chosen.size() < k) chosen.insert(Below(random, rows));
    positions.assign(chosen.begin(), chosen.end());
  } else {
    throw std::runtime_error("mode must be clustered or scattered");
  }
  return positions;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const auto args = Args(argc, argv);
    const std::string format = Need(args, "format"), file = Need(args, "file"), mode = Need(args, "mode"),
                      open = Need(args, "open");
    const bool cold = args.count("cache") && args.at("cache") == "cold";
    if (args.count("cache") && args.at("cache") != "cold" && args.at("cache") != "warm")
      throw std::runtime_error("cache must be warm or cold");
    const uint64_t k = std::stoull(Need(args, "k")), requests = std::stoull(Need(args, "requests")),
                   seed = std::stoull(Need(args, "seed"));
    const std::size_t cpu = std::stoul(Need(args, "cpu")), io = std::stoul(Need(args, "io"));
    if (format != "vortex" && format != "parquet") throw std::runtime_error("format must be vortex or parquet");
    if (open != "reuse" && open != "fresh") throw std::runtime_error("open must be reuse or fresh");

    auto runtime = Runtime::Make({cpu, io, uint64_t(4) << 30});
    Session session(runtime, uint64_t(2) << 30);
    const uint64_t rows = FileRows(session, format, file);
    if (k == 0 || k > rows) throw std::runtime_error("k must be in [1, rows]");

    std::shared_ptr<const vx::VortexFiles> vortex_files;
    std::optional<Query> parquet_scan;
    if (open == "reuse") {
      if (format == "vortex") vortex_files = vx::OpenVortexFiles({file}, std::nullopt);
      else parquet_scan = ScanParquet(session, file);
    }

    std::mt19937_64 random(seed);
    std::vector<double> latencies;
    uint64_t fetched = 0, checksum = 0;
    const auto before = ReadCounters();
    const double cpu_before = CpuSeconds();
    double timed = 0;
    for (uint64_t request = 0; request < requests; ++request) {
      auto positions = Positions(random, mode, k, rows);
      if (cold) Evict(file);
      const auto start = Clock::now();
      Table table = [&] {
        if (format == "vortex") {
          auto files = vortex_files ? vortex_files : vx::OpenVortexFiles({file}, std::nullopt);
          auto plan = vx::MakeVortexTake(std::move(files), std::move(positions));
          return detail::QueryAccess::Make(session, std::make_shared<detail::Input>(std::move(plan))).Collect();
        }
        std::vector<InValue> in(positions.begin(), positions.end());
        const auto scan = parquet_scan ? *parquet_scan : ScanParquet(session, file);
        return scan.Filter(Col("row_id").IsIn(std::move(in))).Collect();
      }();
      checksum = Mix(checksum, Checksum(table));
      const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
      timed += elapsed;
      latencies.push_back(elapsed * 1e6);
      fetched += table.num_rows();
    }
    const double wall = timed;  // Request time only; eviction is excluded.
    const double cpu_s = CpuSeconds() - cpu_before;
    const auto after = ReadCounters();
    std::sort(latencies.begin(), latencies.end());
    auto percentile = [&](double p) { return latencies[std::min(latencies.size() - 1, std::size_t(p * latencies.size()))]; };
    std::printf(
        "{\"format\":\"%s\",\"cache\":\"%s\",\"mode\":\"%s\",\"open\":\"%s\",\"k\":%llu,\"requests\":%llu,\"rows\":%llu,"
        "\"checksum\":\"%016llx\",\"cpu_s\":%.6f,\"long_elapsed_s\":%.6f,\"p50_us\":%.1f,\"p95_us\":%.1f,"
        "\"read_bytes\":%llu,\"read_calls\":%llu,\"device_bytes\":%llu,\"held_bytes\":0}\n",
        format.c_str(), cold ? "cold" : "warm", mode.c_str(), open.c_str(), (unsigned long long)k, (unsigned long long)requests,
        (unsigned long long)fetched, (unsigned long long)checksum, cpu_s, wall, percentile(0.5), percentile(0.95),
        (unsigned long long)(after.bytes - before.bytes), (unsigned long long)(after.calls - before.calls),
        (unsigned long long)(after.device - before.device));
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "fetch_probe: %s\n", e.what());
    return 1;
  }
}

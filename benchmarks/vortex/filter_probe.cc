// SPDX-License-Identifier: MIT
// E2 probe: string filters over ClickBench columns through the engine, from
// Parquet or Vortex, with Vortex pushdown on or off. Repeats one query and
// prints one JSON object; the checksum covers every result value and must
// agree across formats and pushdown settings.
#include <sys/resource.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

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

// Order-sensitive hash of an int64 count or UTF-8 column, and the string bytes seen.
std::pair<uint64_t, uint64_t> Checksum(const Table& table) {
  uint64_t hash = 0, bytes = 0;
  for (const auto& batch : table.batches()) {
    const auto& column = detail::Columns(batch)[0];
    const bool text = batch.schema().fields[0].type.is_text();
    for (uint64_t r = 0; r < batch.num_rows(); ++r) {
      if (text) {
        const auto value = detail::StringAt(column, r);
        uint64_t h = 1469598103934665603ULL;
        if (value) {
          for (const char c : *value) h = (h ^ static_cast<uint8_t>(c)) * 1099511628211ULL;
          bytes += value->size();
        }
        hash = Mix(hash, value ? h : 0xdeadbeef);
      } else {
        int64_t count;
        std::memcpy(&count, column.values.data() + (column.offset + r) * 8, 8);
        hash = Mix(hash, static_cast<uint64_t>(count));
      }
    }
  }
  return {hash, bytes};
}

Query Build(const Query& scan, const std::string& name) {
  const auto count = [](const Query& q) { return q.Select({CountRows().Alias("n")}); };
  if (name == "url-like") return count(scan.Filter(Col("URL").Like("%google%")));
  if (name == "url-like-project") return scan.Filter(Col("URL").Like("%google%")).Select({Col("URL")});
  if (name == "url-eq")
    return count(scan.Filter(Col("URL").Equal(LitUtf8("http://irr.ru/index.php?showalbum/login-leniya7777294,938303130"))));
  if (name == "title-like") return count(scan.Filter(Col("Title").Like("%Google%")));
  if (name == "search-like") return count(scan.Filter(Col("SearchPhrase").Like("%google%")));
  throw std::runtime_error("unknown query " + name);
}
}  // namespace

int main(int argc, char** argv) {
  try {
    const auto args = Args(argc, argv);
    const std::string format = Need(args, "format"), file = Need(args, "file"), query = Need(args, "query"),
                      pushdown = Need(args, "pushdown");
    const uint64_t repeat = std::stoull(Need(args, "repeat"));
    const std::size_t cpu = std::stoul(Need(args, "cpu")), io = std::stoul(Need(args, "io"));
    if (format != "vortex" && format != "parquet") throw std::runtime_error("format must be vortex or parquet");
    if (pushdown != "on" && pushdown != "off") throw std::runtime_error("pushdown must be on or off");
    if (format == "parquet" && pushdown == "on") throw std::runtime_error("pushdown applies to vortex only");

    auto runtime = Runtime::Make({cpu, io, uint64_t(4) << 30});
    Session session(runtime, uint64_t(2) << 30);
    const auto scan = [&] {
      if (format == "parquet") return ScanParquet(session, file);
      auto plan = detail::vortex::MakeVortexScan({file}, std::nullopt, 65536, pushdown == "on");
      return detail::QueryAccess::Make(session, std::make_shared<detail::Input>(std::move(plan)));
    }();
    uint64_t checksum = 0, rows = 0, bytes = 0;
    const double cpu_before = CpuSeconds();
    const auto begin = Clock::now();
    for (uint64_t i = 0; i < repeat; ++i) {
      const auto table = Build(scan, query).Collect();
      const auto [hash, seen] = Checksum(table);
      checksum = Mix(checksum, hash);
      rows += table.num_rows();
      bytes += seen;
    }
    const double wall = std::chrono::duration<double>(Clock::now() - begin).count();
    std::printf("{\"format\":\"%s\",\"pushdown\":\"%s\",\"query\":\"%s\",\"repeat\":%llu,\"rows\":%llu,"
                "\"string_bytes\":%llu,\"checksum\":\"%016llx\",\"cpu_s\":%.6f,\"long_elapsed_s\":%.6f,"
                "\"held_bytes\":0}\n",
                format.c_str(), pushdown.c_str(), query.c_str(), (unsigned long long)repeat,
                (unsigned long long)rows, (unsigned long long)bytes, (unsigned long long)checksum,
                CpuSeconds() - cpu_before, wall);
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "filter_probe: %s\n", e.what());
    return 1;
  }
}

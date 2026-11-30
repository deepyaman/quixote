// SPDX-License-Identifier: Apache-2.0
#include <arrow/api.h>
#include <arrow/acero/exec_plan.h>
#include <arrow/acero/options.h>
#include <arrow/compute/initialize.h>
#include <arrow/util/thread_pool.h>
#include <quixote/arrow.h>
#include <quixote/tbb.h>
#include "grouping.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <dlfcn.h>
#include <filesystem>
#include <functional>
#include <iostream>
#include <iomanip>
#include <sys/resource.h>

namespace qe = quixote;
using Clock = std::chrono::steady_clock;
template<class T> T Take(arrow::Result<T> r) {
  if (!r.ok()) throw std::runtime_error(r.status().ToString());
  return std::move(r).ValueUnsafe();
}
double Seconds(Clock::time_point start) { return std::chrono::duration<double>(Clock::now() - start).count(); }
double Cpu() {
  rusage r{};
  if (getrusage(RUSAGE_SELF, &r)) throw std::runtime_error("getrusage failed");
  return r.ru_utime.tv_sec + r.ru_stime.tv_sec + (r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e6;
}
void Require(bool value) { if (!value) throw std::runtime_error("group result differs from scalar oracle"); }

void Validate(const arrow::Table& result, const std::vector<uint64_t>& expected) {
  std::vector<bool> seen(expected.size());
  arrow::TableBatchReader reader(result);
  while (auto batch = Take(reader.Next())) {
    Require(batch->ValidateFull().ok());
    const auto& key = static_cast<const arrow::Int64Array&>(*batch->GetColumnByName("key"));
    const auto& sum = static_cast<const arrow::Int64Array&>(*batch->GetColumnByName("sum"));
    const auto& count = static_cast<const arrow::Int64Array&>(*batch->GetColumnByName("count"));
    for (int64_t r = 0; r < batch->num_rows(); ++r) {
      Require(!key.IsNull(r) && !sum.IsNull(r) && !count.IsNull(r));
      const auto k = key.Value(r);
      Require(k >= 0 && uint64_t(k) < expected.size() && !seen[k] && expected[k]);
      Require(uint64_t(sum.Value(r)) == expected[k] && uint64_t(count.Value(r)) == expected[k]);
      seen[k] = true;
    }
  }
  for (std::size_t i = 0; i < expected.size(); ++i) Require(seen[i] == (expected[i] != 0));
}

int main(int argc, char** argv) {
  try {
    if (argc != 8) throw std::runtime_error("expected ENGINE ROWS CARDINALITY WORKERS CONTEXTS ITERATIONS SKEW");
    const std::string engine(argv[1]);
    const auto rows = std::stoull(argv[2]), cardinality = std::stoull(argv[3]);
    const auto workers = std::stoull(argv[4]), contexts = std::stoull(argv[5]), iterations = std::stoull(argv[6]);
    const bool skew = std::stoi(argv[7]) != 0;
    if ((engine != "plain" && engine != "tbb" && engine != "acero" && engine != "kernels") ||
        !cardinality || !workers || !contexts || !iterations || rows > INT32_MAX || cardinality > INT32_MAX)
      throw std::runtime_error("invalid group probe arguments");
    Require(arrow::compute::Initialize().ok());
    arrow::Int64Builder keys, values;
    Require(keys.Reserve(rows).ok() && values.Reserve(rows).ok());
    std::vector<uint64_t> expected(cardinality);
    for (uint64_t r = 0; r < rows; ++r) {
      const auto key = skew && r % 10 ? 0 : r % cardinality;
      keys.UnsafeAppend(key); values.UnsafeAppend(1); ++expected[key];
    }
    auto input = arrow::Table::Make(arrow::schema({arrow::field("key", arrow::int64(), false),
        arrow::field("value", arrow::int64(), false)}), {Take(keys.Finish()), Take(values.Finish())});
    std::vector<qe::Batch> batches;
    arrow::TableBatchReader reader(*input); reader.set_chunksize(32768);
    while (auto batch = Take(reader.Next())) batches.push_back(qe::FromArrow(batch));
    const qe::Schema schema{{{"key", qe::Type::Int64, false, {}}, {"value", qe::Type::Int64, false, {}}}, {}};
    auto native = qe::Table::FromBatches(schema, batches);
    const std::vector<qe::Expr> key_expr{qe::Col("key")};
    const std::vector<qe::Expr> agg_expr{qe::Col("value").Sum().Alias("sum"), qe::CountRows().Alias("count")};
    double ingest_s = 0, merge_s = 0, elapsed_s = 0, ingest_cpu = 0, merge_cpu = 0;
    uint64_t ingest_live = 0, merge_live = 0, local_groups = 0;
    std::shared_ptr<qe::Runtime> runtime;
    std::unique_ptr<qe::Session> session;
    std::shared_ptr<arrow::internal::ThreadPool> pool;
    std::function<std::shared_ptr<arrow::Table>()> execute;
    if (engine == "plain" || engine == "tbb") {
      qe::RuntimeOptions options{workers, 1, 1024ULL << 20};
      runtime = engine == "tbb" ? qe::MakeTbbRuntime(options) : qe::Runtime::Make(options);
      session = std::make_unique<qe::Session>(runtime, 512ULL << 20);
      execute = [&] {
        auto result = session->FromTable(native).GroupBy(key_expr, agg_expr).Collect({{}, contexts});
        std::vector<std::shared_ptr<arrow::RecordBatch>> output;
        for (const auto& batch : result.batches()) output.push_back(qe::ToArrow(batch));
        return Take(arrow::Table::FromRecordBatches(
            arrow::schema({arrow::field("key", arrow::int64(), false), arrow::field("sum", arrow::int64()),
                           arrow::field("count", arrow::int64(), false)}), output));
      };
    } else if (engine == "acero") {
      pool = Take(arrow::internal::ThreadPool::Make(workers));
      execute = [&] {
        using namespace arrow::acero;
        Declaration source{"table_source", TableSourceNodeOptions(input, 32768)};
        Declaration aggregate{"aggregate", {std::move(source)}, AggregateNodeOptions(
            {arrow::compute::Aggregate("hash_sum", arrow::FieldRef("value"), "sum"),
             arrow::compute::Aggregate("hash_count_all", "count")},
            {arrow::FieldRef("key")})};
        arrow::compute::ExecContext context(arrow::system_memory_pool(), pool.get());
        return Take(DeclarationToTableAsync(std::move(aggregate), context).result());
      };
    }
    if (execute) Validate(*execute(), expected);
    void (*stop_profile)() = nullptr;
    if (const char* profile = std::getenv("QUIXOTE_GROUP_PROFILE")) {
      auto start = reinterpret_cast<int (*)(const char*)>(dlsym(RTLD_DEFAULT, "ProfilerStart"));
      stop_profile = reinterpret_cast<void (*)()>(dlsym(RTLD_DEFAULT, "ProfilerStop"));
      if (!start || !stop_profile || !std::filesystem::path(profile).is_absolute() ||
          std::filesystem::exists(profile) || !start(profile)) throw std::runtime_error("cannot start profile");
    }
    const double cpu_start = Cpu();
    std::shared_ptr<arrow::Table> result;
    if (execute) {
      const auto start = Clock::now();
      for (uint64_t iteration = 0; iteration < iterations; ++iteration) {
        result.reset(); result = execute();
      }
      elapsed_s = Seconds(start);
    } else {
      using namespace qe::detail;
      auto bound = BindGroupBy(BindInput(schema), key_expr, agg_expr);
      for (uint64_t iteration = 0; iteration < iterations; ++iteration) {
        auto ledger = std::make_shared<MemoryLedger>();
        auto budget = std::make_shared<QueryBudget>(ledger, 512ULL << 20);
        BudgetResource resource(budget);
        std::vector<GroupState> groups;
        std::vector<KernelScratch> scratch;
        for (std::size_t c = 0; c < contexts; ++c) {
          groups.emplace_back(&resource, bound, &resource);
          scratch.emplace_back(&resource);
        }
        auto phase_cpu = Cpu();
        auto start = Clock::now();
        for (std::size_t b = 0; b < batches.size(); ++b)
          AccumulateGroups(scratch[b % contexts], bound, Columns(batches[b]), 0, batches[b].num_rows(), {}, groups[b % contexts]);
        ingest_s += Seconds(start);
        ingest_cpu += Cpu() - phase_cpu;
        ingest_live = ledger->stats().working_live_bytes;
        local_groups = 0;
        std::size_t largest = 0;
        for (std::size_t c = 0; c < contexts; ++c) {
          local_groups += groups[c].size();
          if (groups[c].size() > groups[largest].size()) largest = c;
        }
        phase_cpu = Cpu();
        start = Clock::now();
        auto& target = groups[largest];
        for (std::size_t c = 0; c < contexts; ++c) {
          if (c == largest) continue;
          for (std::size_t begin = 0; begin < groups[c].size(); begin += 32768)
            target.Merge(groups[c], begin, std::min<std::size_t>(32768, groups[c].size() - begin));
          groups[c].Reset();
        }
        merge_s += Seconds(start);
        merge_cpu += Cpu() - phase_cpu;
        merge_live = ledger->stats().working_live_bytes;
        std::vector<bool> seen(cardinality);
        for (std::size_t id = 0; id < target.size(); ++id) {
          const auto key = target.Key(id)[0];
          Require(target.Valid(id)[0] && key >= 0 && uint64_t(key) < cardinality && !seen[key] && expected[key]);
          Require(target.accumulators()[id * 2].sum == expected[key] && target.accumulators()[id * 2 + 1].count == expected[key]);
          seen[key] = true;
        }
        for (std::size_t k = 0; k < cardinality; ++k) Require(seen[k] == (expected[k] != 0));
      }
      elapsed_s = ingest_s + merge_s;
    }
    const double cpu_s = execute ? Cpu() - cpu_start : ingest_cpu + merge_cpu;
    if (stop_profile) stop_profile();
    if (result) Validate(*result, expected);
    const auto distinct = std::count_if(expected.begin(), expected.end(), [](auto n) { return n != 0; });
    std::cout << std::setprecision(10) << "{\"engine\":\"" << engine << "\",\"rows\":" << rows
      << ",\"cardinality\":" << cardinality << ",\"groups\":" << distinct << ",\"workers\":" << workers
      << ",\"contexts\":" << contexts << ",\"iterations\":" << iterations << ",\"skew\":" << skew
      << ",\"elapsed_s\":" << elapsed_s << ",\"cpu_s\":" << cpu_s
      << ",\"ingest_s\":" << ingest_s << ",\"merge_s\":" << merge_s
      << ",\"ingest_cpu_s\":" << ingest_cpu << ",\"merge_cpu_s\":" << merge_cpu
      << ",\"local_groups\":" << local_groups << ",\"ingest_live_bytes\":" << ingest_live
      << ",\"merge_live_bytes\":" << merge_live << "}\n";
  } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}

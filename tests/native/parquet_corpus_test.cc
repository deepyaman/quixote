// SPDX-License-Identifier: Apache-2.0
#include "quixote/parquet.h"
#include "quixote/error.h"
#include "array_fixture.h"
#include "runtime_factory.h"
#include "parquet/file.h"
#include "pipeline.h"
#include "query.h"
#include <filesystem>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>

namespace {
// Cancellation arrives after the first blocking read or available cached prefix.
class CancelAfterReadFile final : public quixote::detail::parquet_scan::File {
 public:
  CancelAfterReadFile(const std::string& path, quixote::Session& session, bool cached)
      : file_(quixote::detail::parquet_scan::OpenFile(path)), session_(session) {
    if (cached) {
      cached_.resize(file_->size());
      file_->Read(0, cached_);
    }
  }
  int64_t size() const override { return file_->size(); }
  bool CanReadAvailable() const noexcept override { return !cached_.empty(); }
  std::size_t ReadAvailable(int64_t offset, std::span<std::byte> bytes) const override {
    if (cached_.empty()) return 0;
    CHECK(offset >= 0 && offset <= cached_.size() && bytes.size() <= cached_.size() - offset);
    std::memcpy(bytes.data(), cached_.data() + offset, bytes.size());
    if (armed && ++reads == 1) session_.Cancel();
    return bytes.size();
  }
  void Read(int64_t offset, std::span<std::byte> bytes) const override {
    file_->Read(offset, bytes);
    if (armed && ++reads == 1) session_.Cancel();
  }
  bool armed = false;
  mutable int reads = 0;
 private:
  std::shared_ptr<quixote::detail::parquet_scan::File> file_;
  quixote::Session& session_;
  std::vector<std::byte> cached_;
};

void CancelBetweenColumnReads(const std::string& path,
                             const std::vector<std::vector<Cell>>& expected) {
  using namespace quixote;
  using namespace quixote::detail;
  for (bool cached : {false, true}) for (bool streaming : {false, true}) {
    auto runtime = MakeTestRuntime({1, 1, 8 << 20});
    Session session(runtime, 2 << 20);
    auto file = std::make_shared<CancelAfterReadFile>(path, session, cached);
    auto plan = parquet_scan::MakeScan(file, RuntimeAccess::Ledger(RuntimeAccess::Bind(session)));
    auto query = QueryAccess::Make(session, std::make_shared<Input>(plan));
    file->armed = true;
    bool cancelled = false;
    try {
      if (streaming) { auto stream = query.Stream({{}, 1}); (void)stream.Next(); }
      else (void)query.Collect({{}, 1});
    } catch (const EngineError& error) { cancelled = error.code() == ErrorCode::Cancelled; }
    CHECK(cancelled);
    CHECK(file->reads == 1);
    CHECK(runtime->stats().working_live_bytes == 0 && runtime->stats().active_reserved_bytes == 0);
    file->armed = false;
    auto retry = query.Collect({{}, 1});
    for (std::size_t c = 0; c < expected.size(); ++c) CHECK(Values(retry, c) == expected[c]);
  }
}
}  // namespace

int main(int argc, char** argv) {
  using namespace quixote;
  CHECK(argc == 2);
  const std::filesystem::path root(argv[1]);
  {
    auto runtime = MakeTestRuntime({1, 1, 16 << 20});
    Session session(runtime, 8 << 20);
    auto scan = ScanParquet(session, (root.parent_path() / "tpch_q6.parquet").string());
    auto result = scan.Filter(Col("l_comment").Equal(LitUtf8("synthetic Q6 boundary fixture")))
                      .GroupBy({Col("l_returnflag"), Col("l_linestatus")}, {CountRows()}).Collect();
    CHECK(Values(result, 2) == (std::vector<Cell>{11}));
  }
  std::ifstream cases(root / "cases.txt");
  CHECK(cases.good());
  std::string name, outcome;
  while (cases >> name >> outcome) {
    std::cout << name << std::endl;
    std::vector<std::vector<Cell>> expected;
    std::optional<Table> retained;
    {
      auto runtime = MakeTestRuntime({1, 1, 8 << 20});
      Session session(runtime, 2 << 20);
      const auto path = (root / (name + ".parquet")).string();
      if (outcome != "values") {
        for (bool streaming : {false, true}) {
          bool rejected = false;
          try {
            auto query = ScanParquet(session, path);
            if (streaming) {
              auto stream = query.Stream({{}, 1});
              while (stream.Next()) {}
            } else query.Collect({{}, 1});
          } catch (const EngineError& e) {
            CHECK(e.code() == (outcome == "invalid" ? ErrorCode::Invalid : ErrorCode::NotImplemented));
            rejected = true;
          }
          CHECK(rejected);
        }
      } else {
        std::ifstream csv(root / (name + ".csv"));
        CHECK(csv.good());
        std::string row, cell;
        std::getline(csv, row);
        std::istringstream header(row);
        std::vector<std::string> names;
        while (std::getline(header, cell, ',')) names.push_back(cell);
        expected.resize(names.size());
        while (std::getline(csv, row)) {
          std::istringstream fields(row);
          for (auto& column : expected) {
            CHECK(bool(std::getline(fields, cell, ',')));
            column.push_back(cell == "null" ? Cell{} : Cell{std::stoll(cell)});
          }
        }
        if (name == "arrow-v2-zstd") CancelBetweenColumnReads(path, expected);
        auto query = ScanParquet(session, path);
        auto collected = query.Collect({{}, 1});
        for (std::size_t c = 0; c < names.size(); ++c) CHECK(Values(collected, c) == expected[c]);
        auto stream = query.Stream({{}, 3});
        std::vector<Batch> batches;
        while (auto batch = stream.Next()) batches.push_back(*batch);
        retained = Table::FromBatches(stream.schema(), std::move(batches));
        auto filtered = query.Filter(Col(names[0]).Less(Lit(int64_t{5}))).Collect({{}, 3});
        for (std::size_t c = 0; c < names.size(); ++c) {
          std::vector<Cell> selected;
          for (std::size_t r = 0; r < expected[0].size(); ++r)
            if (expected[0][r] && *expected[0][r] < 5) selected.push_back(expected[c][r]);
          CHECK(Values(filtered, c) == selected);
        }
      }
      CHECK(runtime->stats().working_live_bytes == 0);
      CHECK(runtime->stats().active_reserved_bytes == 0);
    }
    if (retained)
      for (std::size_t c = 0; c < expected.size(); ++c) CHECK(Values(*retained, c) == expected[c]);
  }
}

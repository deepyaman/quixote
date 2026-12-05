// SPDX-License-Identifier: MIT
// The take scan returns exactly the requested file positions, in order,
// through the engine, and reuses one opened file across plans.
#include "quixote/vortex.h"
#include "vortex/scan_plan.h"
#include "query.h"
#include "pipeline.h"
#include "runtime_factory.h"
#include "vortex_fixture.h"
#include <iostream>

namespace {
using namespace quixote;
using namespace vortex_test;
namespace vx = quixote::detail::vortex;

Query Take(const Session& s, std::shared_ptr<const vx::VortexFiles> files, std::vector<uint64_t> positions,
           uint64_t granule_rows = 65536) {
  auto plan = vx::MakeVortexTake(std::move(files), std::move(positions), granule_rows);
  return detail::QueryAccess::Make(s, std::make_shared<detail::Input>(std::move(plan)));
}

void TakeReturnsPositionsInOrder(const Session& s, const std::string& path) {
  auto files = vx::OpenVortexFiles({path}, std::nullopt);
  const std::vector<uint64_t> positions{3, 4, 5, 999, 4096, 65535, 65536, 70000, 99999};
  for (std::size_t contexts : {std::size_t{1}, std::size_t{4}}) {
    for (uint64_t granule : {uint64_t{2}, uint64_t{65536}}) {
      const auto table = Take(s, files, positions, granule).Collect({.max_contexts = contexts});
      CHECK(Int64s(table, 0) == (std::vector<Cell>{3, 4, 5, 999, 4096, 65535, 65536, 70000, 99999}));
      const auto text = Strings(table, 1);
      CHECK(text.front() == std::optional<std::string>{"3"} && text.back() == std::optional<std::string>{"99999"});
    }
  }
}

void TakeEmpty(const Session& s, const std::string& path) {
  auto files = vx::OpenVortexFiles({path}, std::nullopt);
  CHECK(Take(s, files, {}).Collect().num_rows() == 0);
}

void TakeRejectsBadPositions(const std::string& path) {
  auto files = vx::OpenVortexFiles({path}, std::nullopt);
  ExpectThrows([&] { (void)vx::MakeVortexTake(files, {5, 3}); }, ErrorCode::Invalid, "increasing");
  ExpectThrows([&] { (void)vx::MakeVortexTake(files, {7, 7}); }, ErrorCode::Invalid, "increasing");
  ExpectThrows([&] { (void)vx::MakeVortexTake(files, {100000}); }, ErrorCode::Invalid, "outside");
}

void TakeReusesOpenFile(const Session& s, const std::string& path) {
  auto files = vx::OpenVortexFiles({path}, std::vector<std::string>{"id"});
  CHECK(Int64s(Take(s, files, {1, 2}).Collect(), 0) == (std::vector<Cell>{1, 2}));
  CHECK(Int64s(Take(s, files, {50000}).Collect(), 0) == (std::vector<Cell>{50000}));
}

void TakeColumnSubsetAndCount(const Session& s, const std::string& path) {
  auto files = vx::OpenVortexFiles({path}, std::vector<std::string>{"text"});
  const auto table = Take(s, files, {10, 20}).Collect();
  CHECK(table.schema().fields.size() == 1);
  CHECK(Strings(table, 0) == (std::vector<std::optional<std::string>>{"10", "20"}));
  auto none = vx::OpenVortexFiles({path}, std::vector<std::string>{});
  CHECK(CountRows(Take(s, none, {1, 2, 3})) == 3);
}

void TakeRequiresOneFile(const std::string& path) {
  auto files = vx::OpenVortexFiles({path, path}, std::nullopt);
  ExpectThrows([&] { (void)vx::MakeVortexTake(files, {1}); }, ErrorCode::Invalid, "one file");
}
}  // namespace

int main() {
  auto runtime = MakeTestRuntime({4, 2, 256 << 20});
  Session session(runtime, 64 << 20);
  TempDir dir;
  const auto path = dir.File("take.vortex");
  WriteVortex(Ids(session, 100000).Select({Col("id"), Col("id").Cast(Type::Utf8).Alias("text")}), path);
  TakeReturnsPositionsInOrder(session, path);
  TakeEmpty(session, path);
  TakeRejectsBadPositions(path);
  TakeReusesOpenFile(session, path);
  TakeColumnSubsetAndCount(session, path);
  TakeRequiresOneFile(path);
  std::cout << "vortex take tests passed\n";
}

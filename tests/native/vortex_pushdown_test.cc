// SPDX-License-Identifier: MIT
// Differential check of Vortex filter pushdown: every predicate must select the
// same rows, in the same order, with pushdown on, with it off, and on the same
// data held in memory. Includes nulls, untranslatable predicates and counts.
#include "quixote/vortex.h"
#include "vortex/scan_plan.h"
#include "query.h"
#include "pipeline.h"
#include "runtime_factory.h"
#include "vortex_fixture.h"
#include <functional>
#include <iostream>

namespace {
using namespace quixote;
using namespace vortex_test;
namespace vx = quixote::detail::vortex;

Query Scan(const Session& s, const std::string& path, uint64_t granule, bool pushdown) {
  auto plan = vx::MakeVortexScan({path}, std::nullopt, granule, pushdown);
  return detail::QueryAccess::Make(s, std::make_shared<detail::Input>(std::move(plan)));
}

Query Source(const Session& s) {
  const auto id = Col("id");
  const auto site = id.Modulo(Lit(int64_t{300})).Cast(Type::Utf8);
  const auto page = id.Modulo(Lit(int64_t{50})).Cast(Type::Utf8);
  const auto host = IfElse(id.Modulo(Lit(int64_t{97})).Equal(Lit(int64_t{0})), LitUtf8("http://www.google.com/"),
                           LitUtf8("http://site"));
  // Null every seventh row; strings with recurring substrings, like URLs.
  auto url = IfElse(id.Modulo(Lit(int64_t{7})).Equal(Lit(int64_t{0})), LitNull(Type::Utf8),
                    host.Concat(site).Concat(LitUtf8(".com/page")).Concat(page));
  return Ids(s, 50000).Select({id, id.Modulo(Lit(int64_t{1000})).Alias("bucket"), url.Alias("url")});
}

std::vector<Cell> Ids(const Query& query) {
  return Int64s(query.Select({Col("id")}).Collect(), 0);
}

void Check(const Session& s, const std::string& path, const Query& memory, const std::string& name,
           const std::function<Expr()>& predicate) {
  const auto expected = Ids(memory.Filter(predicate()));
  const auto expected_count = CountRows(memory.Filter(predicate()));
  for (uint64_t granule : {uint64_t{1000}, uint64_t{65536}}) {
    for (bool pushdown : {true, false}) {
      for (std::size_t contexts : {std::size_t{1}, std::size_t{4}}) {
        const auto filtered = Scan(s, path, granule, pushdown).Filter(predicate());
        const auto ids = Int64s(filtered.Select({Col("id")}).Collect({.max_contexts = contexts}), 0);
        if (ids != expected)
          throw std::runtime_error(name + ": rows differ (pushdown " + std::to_string(pushdown) + ", granule " +
                                   std::to_string(granule) + ", contexts " + std::to_string(contexts) + ")");
        if (CountRows(filtered) != expected_count) throw std::runtime_error(name + ": count differs");
      }
    }
  }
}
}  // namespace

int main() {
  auto runtime = MakeTestRuntime({4, 2, 512 << 20});
  Session s(runtime, 256 << 20);
  TempDir dir;
  const auto path = dir.File("pushdown.vortex");
  const auto memory = s.FromTable(Source(s).Collect());
  WriteVortex(memory, path);
  const auto url = [] { return Col("url"); };
  Check(s, path, memory, "equal", [&] { return url().Equal(LitUtf8("http://site17.com/page17")); });
  Check(s, path, memory, "equal-miss", [&] { return url().Equal(LitUtf8("nothing")); });
  Check(s, path, memory, "not-equal", [&] { return url().NotEqual(LitUtf8("http://site1.com/page1")); });
  Check(s, path, memory, "id-less", [&] { return Col("id").Less(Lit(int64_t{1234})); });
  Check(s, path, memory, "id-greater-equal", [&] { return Col("id").GreaterEqual(Lit(int64_t{48000})); });
  Check(s, path, memory, "and", [&] {
    return Col("id").LessEqual(Lit(int64_t{30000})).And(url().NotEqual(LitUtf8("http://site3.com/page3")));
  });
  Check(s, path, memory, "like-contains", [&] { return url().Like("%google%"); });
  Check(s, path, memory, "like-underscore", [&] { return url().Like("http://site_.com/page_"); });
  Check(s, path, memory, "like-backslash", [&] { return url().Like("%\\%"); });
  Check(s, path, memory, "contains", [&] { return url().Contains("google"); });
  Check(s, path, memory, "starts-with", [&] { return url().StartsWith("http://site29"); });
  Check(s, path, memory, "ends-with", [&] { return url().EndsWith("page7"); });
  Check(s, path, memory, "or-not-pushed", [&] {
    return Col("id").Less(Lit(int64_t{10})).Or(url().Equal(LitUtf8("http://site5.com/page5")));
  });
  Check(s, path, memory, "is-null-not-pushed", [&] { return url().IsNull(); });
  std::cout << "vortex pushdown tests passed\n";
}

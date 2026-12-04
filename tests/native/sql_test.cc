// SPDX-License-Identifier: Apache-2.0
#include "runtime_factory.h"
#include "array_fixture.h"
#include "utf8.h"
#include "quixote/error.h"
#include "quixote/query.h"
#include "quixote/sql.h"
#include "sql/catalog.h"
#ifdef QUIXOTE_TEST_PARQUET
#include "quixote/parquet.h"
#endif

#include <cmath>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <vector>
#include <atomic>
#include <thread>
#include "failing_new.h"

using namespace quixote;

namespace {

Table IntTable(const std::string& c0, std::vector<std::optional<int64_t>> v0) {
  Schema s{{{c0, Type::Int64, true, {}}}, {}};
  return Table::FromBatches(s, {FixtureBatch(s, {std::move(v0)})});
}

Table TwoIntTable(const std::string& c0, const std::string& c1,
                  std::vector<std::optional<int64_t>> v0,
                  std::vector<std::optional<int64_t>> v1) {
  Schema s{{{c0, Type::Int64, true, {}}, {c1, Type::Int64, true, {}}}, {}};
  return Table::FromBatches(s, {FixtureBatch(s, {std::move(v0), std::move(v1)})});
}

Table IntUtf8Table(const std::string& c0, const std::string& c1,
                   std::vector<std::optional<int64_t>> v0,
                   std::vector<std::optional<std::string>> v1) {
  using namespace quixote::detail;
  Schema ints{{{c0, Type::Int64, true, {}}}, {}};
  auto int_batch = FixtureBatch(ints, {std::move(v0)});
  auto ledger = std::make_shared<MemoryLedger>();
  auto budget = std::make_shared<QueryBudget>(ledger, 1024 * 1024);
  Schema s{{{c0, Type::Int64, true, {}}, {c1, Type::Utf8, true, {}}}, {}};
  std::vector<Column> columns{Columns(int_batch)[0],
      MakeStrings(budget, v1.size(), 4, [&](size_t i) -> StringValue {
        if (!v1[i]) return std::nullopt;
        return std::string_view(*v1[i]);
      })};
  return Table::FromBatches(s, {MakeBatch(budget, s, v1.size(), columns)});
}

bool IsValid(const detail::Column& data, uint64_t index) {
  return !data.validity.size() ||
         (std::to_integer<unsigned>(data.validity.data()[index / 8]) & (1U << (index % 8))) != 0;
}

template <class T>
T Load(const detail::Column& data, uint64_t index) {
  T value;
  std::memcpy(&value, data.values.data() + index * sizeof(T), sizeof(T));
  return value;
}

std::vector<std::optional<int64_t>> IntValues(const Table& table, std::size_t column) {
  std::vector<std::optional<int64_t>> out;
  const auto id = table.schema().fields[column].type.id();
  for (const auto& batch : table.batches()) {
    const auto& data = detail::Columns(batch)[column];
    for (uint64_t r = 0; r < batch.num_rows(); ++r) {
      const auto i = data.offset + r;
      if (!IsValid(data, i)) {
        out.push_back(std::nullopt);
        continue;
      }
      switch (id) {
        case TypeId::Int8: out.push_back(Load<int8_t>(data, i)); break;
        case TypeId::Int16: out.push_back(Load<int16_t>(data, i)); break;
        case TypeId::Int32: case TypeId::Date32: out.push_back(Load<int32_t>(data, i)); break;
        case TypeId::Int64: case TypeId::Timestamp: out.push_back(Load<int64_t>(data, i)); break;
        case TypeId::UInt8: out.push_back(Load<uint8_t>(data, i)); break;
        case TypeId::UInt16: out.push_back(Load<uint16_t>(data, i)); break;
        case TypeId::UInt32: out.push_back(Load<uint32_t>(data, i)); break;
        case TypeId::UInt64: out.push_back(static_cast<int64_t>(Load<uint64_t>(data, i))); break;
        case TypeId::Decimal128: {
          const auto value = Load<__int128_t>(data, i);
          CHECK(value >= INT64_MIN && value <= INT64_MAX);
          out.push_back(static_cast<int64_t>(value));
          break;
        }
        default: CHECK(false);
      }
    }
  }
  return out;
}

std::vector<std::optional<bool>> BoolValues(const Table& table, std::size_t column) {
  CHECK(table.schema().fields[column].type == Type::Boolean);
  std::vector<std::optional<bool>> out;
  for (const auto& batch : table.batches()) {
    const auto& data = detail::Columns(batch)[column];
    for (uint64_t r = 0; r < batch.num_rows(); ++r) {
      const auto i = data.offset + r;
      if (!IsValid(data, i)) out.push_back(std::nullopt);
      else out.push_back(((std::to_integer<unsigned>(data.values.data()[i / 8]) >> (i % 8)) & 1) != 0);
    }
  }
  return out;
}

std::vector<std::optional<std::string>> StringValues(const Table& table, std::size_t column) {
  const auto id = table.schema().fields[column].type.id();
  CHECK(id == TypeId::Utf8 || id == TypeId::kLargeUtf8);
  std::vector<std::optional<std::string>> out;
  for (const auto& batch : table.batches()) {
    const auto& data = detail::Columns(batch)[column];
    for (uint64_t r = 0; r < batch.num_rows(); ++r) {
      auto value = detail::StringAt(data, r);
      if (value) out.emplace_back(std::string(*value));
      else out.push_back(std::nullopt);
    }
  }
  return out;
}

template <class Fn>
void ExpectThrows(Fn&& fn, ErrorCode expected, std::string_view substr = "") {
  try {
    fn();
    CHECK(false);
  } catch (const EngineError& e) {
    CHECK(e.code() == expected);
    if (!substr.empty()) {
      CHECK(std::string_view(e.what()).find(substr) != std::string_view::npos);
    }
  }
}


// A source whose destructor calls back into the session that owned it.
struct ReentrantSource : BatchSource {
  ReentrantSource(Session* owner, Schema s) : owner(owner), s(std::move(s)) {}
  ~ReentrantSource() override {
    try { (void)owner->Unregister("anything"); } catch (const EngineError&) { reentered_after_close = true; }
  }
  const Schema& schema() const override { return s; }
  std::optional<Batch> Next() override { return std::nullopt; }
  void RequestCancel() noexcept override {}
  Session* owner;
  Schema s;
  static inline bool reentered_after_close = false;
};

// A source whose destructor lists the session's tables (re-entering the catalog).
struct ListingSource : BatchSource {
  ListingSource(Session* owner, Schema s) : owner(owner), s(std::move(s)) {}
  ~ListingSource() override {
    FailNewAfter(-1);
    (void)owner->ListTables();
    released = true;
  }
  const Schema& schema() const override { return s; }
  std::optional<Batch> Next() override { return std::nullopt; }
  void RequestCancel() noexcept override {}
  Session* owner;
  Schema s;
  static inline bool released = false;
};

void FailedRegistrationTests() {
  auto rt = MakeTestRuntime({1, 1, 16 << 20});
  Session s(rt, 4 << 20);
  // A registration that fails at any allocation leaves the previous object readable.
  s.RegisterTable("r", IntTable("k", {1}));
  for (int n = 0; n < 12; ++n) {
    auto replacement = s.FromTable(IntTable("k", {2}));
    bool failed = false;
    FailNewAfter(n);
    try { s.RegisterQuery("r", std::move(replacement)); } catch (const std::bad_alloc&) { failed = true; }
    FailNewAfter(-1);
    size_t listed = 0;
    for (const auto& e : s.ListTables()) listed += e.name == "r";
    CHECK(listed == 1);
    const auto value = IntValues(s.Sql("SELECT k FROM r").Collect(), 0);
    CHECK(value == (std::vector<std::optional<int64_t>>{failed ? 1 : 2}));
    if (!failed) break;
    s.RegisterTable("r", IntTable("k", {1}));
  }
  // A rejected registration releases its object after the catalog lock, so a
  // destructor that re-enters the catalog cannot deadlock.
  Schema schema{{{"x", Type::Int64, true, {}}}, {}};
  auto query = s.FromSource(std::make_shared<ListingSource>(&s, schema));
  bool failed = false;
  FailNewAfter(0);
  try { s.RegisterQuery("listing", std::move(query)); } catch (const std::bad_alloc&) { failed = true; }
  FailNewAfter(-1);
  CHECK(failed && ListingSource::released);

  // IF NOT EXISTS is decided at publication: a name created meanwhile is kept.
  s.RegisterTable("r", IntTable("k", {1}));
  auto catalog = detail::CatalogAccess::Get(s);
  CHECK(!catalog->PutObject(false, "r", detail::TableCatalogEntry{IntTable("k", {9})},
                            detail::SessionCatalog::Existing::Skip));
  CHECK(IntValues(s.Sql("SELECT k FROM r").Collect(), 0) == (std::vector<std::optional<int64_t>>{1}));
  s.Close();
}

void CatalogConsistencyTests() {
  auto rt = MakeTestRuntime({2, 1, 16 << 20});
  auto shared_db = std::make_shared<detail::DatabaseCatalog>();
  auto a = detail::CatalogAccess::MakeSession(rt, 4 << 20, shared_db);
  auto b = detail::CatalogAccess::MakeSession(rt, 4 << 20, shared_db);

  // Readers never see a name vanish or appear twice while a writer replaces it with
  // another kind (a session-owned database, where registration replaces both schemas).
  {
    Session own(rt, 4 << 20);
    own.RegisterTable("r", IntTable("k", {1}));
    std::atomic<bool> done{false};
    std::thread writer([&] {
      for (int i = 0; i < 200; ++i) {
        if (i % 2) own.RegisterTable("r", IntTable("k", {1}));
        else own.RegisterQuery("r", own.FromTable(IntTable("k", {1})));
      }
      done = true;
    });
    int reads = 0;
    while (!done || reads < 50) {
      (void)own.Sql("SELECT k FROM r");
      size_t listed = 0;
      for (const auto& e : own.ListTables()) listed += e.name == "r";
      CHECK(listed == 1);
      ++reads;
    }
    writer.join();
    own.Close();
  }

  // One statement reads one version of a shared table.
  {
    a.RegisterTable("r", IntTable("k", {1}));
    std::atomic<bool> done{false};
    std::thread writer([&] {
      for (int i = 0; i < 200; ++i) a.RegisterTable("r", IntTable("k", {i % 2 + 1}));
      done = true;
    });
    int reads = 0;
    while (!done || reads < 50) {
      CHECK(b.Sql("SELECT l.k, r.k FROM r AS l CROSS JOIN r WHERE l.k <> r.k").Collect().num_rows() == 0);
      ++reads;
    }
    writer.join();
    CHECK(a.Unregister("r"));
  }

  // Unregister removes only the visible temporary name, not the shared object it shadows.
  b.Execute("CREATE VIEW shadowed AS SELECT 7 AS v");
  a.RegisterQuery("shadowed", a.FromTable(IntTable("v", {8})));
  CHECK(IntValues(a.Sql("SELECT v FROM shadowed").Collect(), 0) == (std::vector<std::optional<int64_t>>{8}));
  CHECK(a.Unregister("shadowed"));
  CHECK(IntValues(b.Sql("SELECT v FROM shadowed").Collect(), 0) == (std::vector<std::optional<int64_t>>{7}));
  CHECK(IntValues(a.Sql("SELECT v FROM shadowed").Collect(), 0) == (std::vector<std::optional<int64_t>>{7}));

  // Close detaches every session-owned entry without allocating.
  {
    Session owned(rt, 4 << 20);
    owned.RegisterTable("t", IntTable("x", {1}));
    owned.RegisterQuery("q", owned.FromTable(IntTable("x", {2})));
    auto catalog = detail::CatalogAccess::Get(owned);
    FailNewAfter(0);
    catalog->Close();
    FailNewAfter(-1);
    CHECK(catalog->temp->Current()->empty() && catalog->database->Current()->empty());
    owned.Close();
  }
  // Objects released by Close may call back into the closed session without deadlock.
  {
    Session owned(rt, 4 << 20);
    Schema schema{{{"x", Type::Int64, true, {}}}, {}};
    owned.RegisterQuery("q", owned.FromSource(std::make_shared<ReentrantSource>(&owned, schema)));
    owned.Close();
    CHECK(ReentrantSource::reentered_after_close);
  }
}

void ParserAndDepthTests() {
  auto rt = MakeTestRuntime({1, 1, 8 << 20});
  Session s(rt, 2 << 20);

  // Line/column error diagnostics
  ExpectThrows([&] { (void)s.Sql("SELECT\n  FROM t"); }, ErrorCode::Invalid, "line 2");
  // Unterminated nested block comment
  ExpectThrows([&] { (void)s.Sql("SELECT /* outer /* inner */ 1"); }, ErrorCode::Invalid, "unterminated block comment");
  // Nested block comment succeeds
  auto t = s.Sql("SELECT /* a /* b */ c */ 42 AS v").Collect();
  CHECK(IntValues(t, 0) == (std::vector<std::optional<int64_t>>{42}));

  // Recursion depth cap (>128 nested parens)
  std::string deep(150, '(');
  deep += "1";
  deep += std::string(150, ')');
  ExpectThrows([&] { (void)s.Sql("SELECT " + deep); }, ErrorCode::Invalid, "depth");

  // Mixing ? and $1 rejected
  ExpectThrows([&] { (void)s.Sql("SELECT ? + $1"); }, ErrorCode::Invalid, "cannot mix");
}

void ExpressionsAndTypedNullTests() {
  auto rt = MakeTestRuntime({1, 1, 8 << 20});
  Session s(rt, 2 << 20);

  // SELECT without FROM, VALUES, CAST / ::, CASE, TypedNull
  auto t1 = s.Sql("SELECT 1 + 2 AS a, 'hi'::varchar AS b, lower(NULL) AS c, coalesce(NULL, 'ok') AS d").Collect();
  CHECK(t1.num_rows() == 1);
  CHECK(IntValues(t1, 0) == (std::vector<std::optional<int64_t>>{3}));
  CHECK(StringValues(t1, 1) == (std::vector<std::optional<std::string>>{"hi"}));
  CHECK(StringValues(t1, 2) == (std::vector<std::optional<std::string>>{std::nullopt}));
  CHECK(StringValues(t1, 3) == (std::vector<std::optional<std::string>>{"ok"}));

  // CAST(NULL AS VARCHAR) with GROUP BY NULL
  auto t2 = s.Sql("SELECT CAST(NULL AS VARCHAR) AS k, COUNT(*) AS n FROM (VALUES (1), (2)) AS v(x) GROUP BY NULL").Collect();
  CHECK(t2.num_rows() == 1);
  CHECK(StringValues(t2, 0) == (std::vector<std::optional<std::string>>{std::nullopt}));
  CHECK(IntValues(t2, 1) == (std::vector<std::optional<int64_t>>{2}));

  // Implicit global grouping with HAVING and no aggregates on empty input
  s.RegisterTable("empty_t", IntTable("x", {}));
  auto t3 = s.Sql("SELECT 1 AS a FROM empty_t HAVING 1 = 1").Collect();
  CHECK(IntValues(t3, 0) == (std::vector<std::optional<int64_t>>{1}));
  auto t4 = s.Sql("SELECT 1 AS a FROM empty_t HAVING 1 = 2").Collect();
  CHECK(t4.num_rows() == 0);

  // BETWEEN (normal, SYMMETRIC, NOT, 3VL) and IN (list & expressions)
  s.RegisterTable("nums", IntTable("x", {1, 5, 10, std::nullopt}));
  auto tb = s.Sql(
      "SELECT x, x BETWEEN 1 AND 5 AS b1, x BETWEEN SYMMETRIC 5 AND 1 AS b2, "
      "x BETWEEN NULL AND 5 AS b3, x IN (1, x + 4) AS i1, x NOT IN (1, NULL) AS i2 "
      "FROM nums ORDER BY x").Collect();
  CHECK(IntValues(tb, 0) == (std::vector<std::optional<int64_t>>{1, 5, 10, std::nullopt}));
  CHECK(BoolValues(tb, 1) == (std::vector<std::optional<bool>>{true, true, false, std::nullopt}));
  CHECK(BoolValues(tb, 2) == (std::vector<std::optional<bool>>{true, true, false, std::nullopt}));
  // 10 BETWEEN NULL AND 5 -> NULL AND FALSE -> FALSE! 1 BETWEEN NULL AND 5 -> NULL AND TRUE -> NULL!
  CHECK(BoolValues(tb, 3) == (std::vector<std::optional<bool>>{std::nullopt, std::nullopt, false, std::nullopt}));
  // x IN (1, x + 4): for 1 -> true, 5 -> false, 10 -> false, NULL -> NULL
  CHECK(BoolValues(tb, 4) == (std::vector<std::optional<bool>>{true, false, false, std::nullopt}));
  // x NOT IN (1, NULL): for 1 -> false, 5 -> NULL, 10 -> NULL, NULL -> NULL
  CHECK(BoolValues(tb, 5) == (std::vector<std::optional<bool>>{false, std::nullopt, std::nullopt, std::nullopt}));

  // 28x nested CASE + BETWEEN does not blow up AST/expression tree size!
  std::string expr = "x";
  for (int i = 0; i < 28; ++i) {
    expr = "CASE WHEN (" + expr + ") BETWEEN 0 AND 100 THEN 1 ELSE 0 END";
  }
  auto t_deep = s.Sql("SELECT " + expr + " AS v FROM nums WHERE x = 5").Collect();
  CHECK(IntValues(t_deep, 0) == (std::vector<std::optional<int64_t>>{1}));

  // CONCAT ignores NULL while || propagates NULL
  auto tc = s.Sql("SELECT concat('a', NULL, 'b') AS c1, 'a' || NULL || 'b' AS c2").Collect();
  CHECK(StringValues(tc, 0) == (std::vector<std::optional<std::string>>{"ab"}));
  CHECK(StringValues(tc, 1) == (std::vector<std::optional<std::string>>{std::nullopt}));

  // LIKE with ESCAPE and ILIKE
  s.RegisterTable("strs", IntUtf8Table("id", "s", {1, 2, 3}, {"100%", "1000", "AbC"}));
  auto tl = s.Sql("SELECT id FROM strs WHERE s LIKE '100!%' ESCAPE '!' OR s ILIKE 'abc' ORDER BY id").Collect();
  CHECK(IntValues(tl, 0) == (std::vector<std::optional<int64_t>>{1, 3}));

  // Case-colliding columns A and a rejected as ambiguous unqualified
  Schema collide{{{"A", Type::Int64, true, {}}, {"a", Type::Int64, true, {}}}, {}};
  s.RegisterTable("col_t", Table::FromBatches(collide, {FixtureBatch(collide, {{1}, {2}})}));
  ExpectThrows([&] { (void)s.Sql("SELECT a FROM col_t"); }, ErrorCode::Invalid, "ambiguous");
}

void DecorrelationEdgeCaseTests() {
  auto rt = MakeTestRuntime({2, 1, 16 << 20});
  Session s(rt, 4 << 20);

  s.RegisterTable("users", IntTable("id", {1, 2, 3, std::nullopt}));
  s.RegisterTable("items", TwoIntTable("uid", "val", {1, 1, 2}, {10, 20, 5}));
  s.RegisterTable("empty_sub", IntTable("y", {}));
  s.RegisterTable("null_sub", IntTable("y", {1, std::nullopt}));
  s.RegisterTable("clean_sub", IntTable("y", {1, 2}));

  // 1. Uncorrelated NOT IN:
  // (a) Empty inner: NULL NOT IN (empty) MUST be TRUE (all 4 rows survive!)
  auto ni_empty = s.Sql("SELECT id FROM users WHERE id NOT IN (SELECT y FROM empty_sub) ORDER BY id").Collect();
  CHECK(IntValues(ni_empty, 0) == (std::vector<std::optional<int64_t>>{1, 2, 3, std::nullopt}));

  // (b) Inner containing NULL: 0 rows survive!
  auto ni_null = s.Sql("SELECT id FROM users WHERE id NOT IN (SELECT y FROM null_sub)").Collect();
  CHECK(ni_null.num_rows() == 0);

  // (c) Clean non-empty inner {1, 2}: only 3 survives (NULL probe dropped!)
  auto ni_clean = s.Sql("SELECT id FROM users WHERE id NOT IN (SELECT y FROM clean_sub) ORDER BY id").Collect();
  CHECK(IntValues(ni_clean, 0) == (std::vector<std::optional<int64_t>>{3}));

  // 2. Correlated NOT IN with empty group, NULL-bearing group, and normal group!
  // outer: (g=1, x=NULL), (g=2, x=9), (g=3, x=9), (g=3, x=1), (g=3, x=NULL)
  // inner: (g=2, y=NULL), (g=3, y=1)
  // Expected:
  //   g=1: group is empty -> (1, NULL) SURVIVES!
  //   g=2: group has NULL -> (2, 9) DROPPED!
  //   g=3: group is {1} -> (3, 9) SURVIVES, (3, 1) DROPPED, (3, NULL) DROPPED!
  s.RegisterTable("c_outer", TwoIntTable("g", "x", {1, 2, 3, 3, 3}, {std::nullopt, 9, 9, 1, std::nullopt}));
  s.RegisterTable("c_inner", TwoIntTable("g", "y", {2, 3}, {std::nullopt, 1}));
  auto cni = s.Sql(
      "SELECT g, x FROM c_outer o WHERE o.x NOT IN (SELECT i.y FROM c_inner i WHERE i.g = o.g) ORDER BY g, x").Collect();
  CHECK(IntValues(cni, 0) == (std::vector<std::optional<int64_t>>{1, 3}));
  CHECK(IntValues(cni, 1) == (std::vector<std::optional<int64_t>>{std::nullopt, 9}));

  // 3. Correlated scalar aggregate COUNT bug:
  // COUNT(*) + 1 for absent user 3 & NULL user MUST be 1; COALESCE(SUM(val), 7) MUST be 7!
  auto cagg = s.Sql(
      "SELECT id, "
      "  (SELECT COUNT(*) + 1 FROM items WHERE items.uid = users.id) AS c1, "
      "  (SELECT COALESCE(SUM(val), 7) FROM items WHERE items.uid = users.id) AS s1 "
      "FROM users ORDER BY id").Collect();
  CHECK(IntValues(cagg, 0) == (std::vector<std::optional<int64_t>>{1, 2, 3, std::nullopt}));
  CHECK(IntValues(cagg, 1) == (std::vector<std::optional<int64_t>>{3, 2, 1, 1}));
  CHECK(IntValues(cagg, 2) == (std::vector<std::optional<int64_t>>{30, 5, 7, 7}));

  // 4. Correlated scalar aggregate with HAVING:
  // HAVING COUNT(*) > 1 -> uid=1 has 2 rows (30), uid=2 has 1 row (NULL), uid=3 absent (NULL)
  auto chav = s.Sql(
      "SELECT id, (SELECT SUM(val) FROM items WHERE items.uid = users.id HAVING COUNT(*) > 1) AS s "
      "FROM users ORDER BY id").Collect();
  CHECK(IntValues(chav, 1) == (std::vector<std::optional<int64_t>>{30, std::nullopt, std::nullopt, std::nullopt}));

  // 5. Correlated non-aggregate scalar subquery:
  // items has duplicate uid=1 (2 rows), unique uid=2 (1 row), missing uid=3 (0 rows).
  // Querying only users with id >= 2 MUST SUCCEED (unrequested uid=1 duplicate does not throw!).
  auto cscalar_ok = s.Sql(
      "SELECT id, (SELECT val FROM items WHERE items.uid = users.id) AS v "
      "FROM users WHERE id >= 2 ORDER BY id").Collect();
  CHECK(IntValues(cscalar_ok, 0) == (std::vector<std::optional<int64_t>>{2, 3}));
  CHECK(IntValues(cscalar_ok, 1) == (std::vector<std::optional<int64_t>>{5, std::nullopt}));

  // Querying uid=1 (which has 2 matching rows) MUST throw runtime error!
  ExpectThrows([&] {
    (void)s.Sql("SELECT id, (SELECT val FROM items WHERE items.uid = users.id) AS v FROM users WHERE id = 1").Collect();
  }, ErrorCode::Invalid, "more than one row");

  // 6. Uncorrelated scalar subquery: 0 rows -> NULL, 2 rows -> runtime error
  auto usq0 = s.Sql("SELECT (SELECT y FROM empty_sub) AS v").Collect();
  CHECK(IntValues(usq0, 0) == (std::vector<std::optional<int64_t>>{std::nullopt}));
  ExpectThrows([&] {
    (void)s.Sql("SELECT (SELECT y FROM clean_sub) AS v").Collect();
  }, ErrorCode::Invalid, "more than one row");

  // 7. Subquery inside OR / CASE rejected cleanly with NotImplemented
  ExpectThrows([&] {
    (void)s.Sql("SELECT id FROM users WHERE id = 1 OR EXISTS (SELECT 1 FROM items WHERE items.uid = users.id)");
  }, ErrorCode::NotImplemented);
}

void JoinsPushdownAndCteTests() {
  auto rt = MakeTestRuntime({2, 1, 16 << 20});
  Session s(rt, 4 << 20);

  s.RegisterTable("a", TwoIntTable("k", "av", {1, 2, 3}, {10, 20, 30}));
  s.RegisterTable("b", TwoIntTable("k", "bv", {1, 2, 4}, {100, -5, 400}));

  // LEFT JOIN with RHS-only ON predicate (TPC-H Q13 pattern): k=2 has bv=-5 so filtered out of RHS, k=2 preserved with NULL!
  auto lj = s.Sql("SELECT a.k, b.bv FROM a LEFT JOIN b ON a.k = b.k AND b.bv > 0 ORDER BY a.k").Collect();
  CHECK(IntValues(lj, 0) == (std::vector<std::optional<int64_t>>{1, 2, 3}));
  CHECK(IntValues(lj, 1) == (std::vector<std::optional<int64_t>>{100, std::nullopt, std::nullopt}));

  // LEFT JOIN with WHERE b.k IS NULL MUST NOT push WHERE below LEFT JOIN!
  auto lanti = s.Sql("SELECT a.k FROM a LEFT JOIN b ON a.k = b.k WHERE b.k IS NULL ORDER BY a.k").Collect();
  CHECK(IntValues(lanti, 0) == (std::vector<std::optional<int64_t>>{3}));

  // FULL OUTER JOIN USING (k): coalesces k and returns (k, av, bv) for SELECT *
  auto fj = s.Sql("SELECT * FROM a FULL OUTER JOIN b USING (k) ORDER BY k").Collect();
  CHECK(fj.schema().fields.size() == 3);
  CHECK(fj.schema().fields[0].name == "k");
  CHECK(IntValues(fj, 0) == (std::vector<std::optional<int64_t>>{1, 2, 3, 4}));
  CHECK(IntValues(fj, 1) == (std::vector<std::optional<int64_t>>{10, 20, 30, std::nullopt}));
  CHECK(IntValues(fj, 2) == (std::vector<std::optional<int64_t>>{100, -5, std::nullopt, 400}));

  // Q19 common-equality extraction across OR arms: plan MUST use keyed Inner join, NOT Cross!
  auto q19_like = s.Sql(
      "SELECT a.k, b.bv FROM a, b "
      "WHERE (a.k = b.k AND a.av = 10) OR (a.k = b.k AND a.av = 20) ORDER BY a.k");
  const std::string plan_text = q19_like.Explain();
  CHECK(plan_text.find("cross join") == std::string::npos);
  CHECK(plan_text.find("inner join") != std::string::npos);
  auto q19_res = q19_like.Collect();
  CHECK(IntValues(q19_res, 0) == (std::vector<std::optional<int64_t>>{1, 2}));

  // Q15 CTE sharing + GROUP BY SELECT alias
  auto q15_like = s.Sql(
      "WITH rev AS (SELECT k AS grp, SUM(av) AS total FROM a GROUP BY grp) "
      "SELECT grp, total FROM rev WHERE total = (SELECT MAX(total) FROM rev)").Collect();
  CHECK(IntValues(q15_like, 0) == (std::vector<std::optional<int64_t>>{3}));
  CHECK(IntValues(q15_like, 1) == (std::vector<std::optional<int64_t>>{30}));

  // ORDER BY NULLS LAST default for both ASC and DESC, explicit NULLS FIRST overrides
  s.RegisterTable("ord_t", IntTable("x", {2, std::nullopt, 1}));
  CHECK(IntValues(s.Sql("SELECT x FROM ord_t ORDER BY x ASC").Collect(), 0) ==
        (std::vector<std::optional<int64_t>>{1, 2, std::nullopt}));
  CHECK(IntValues(s.Sql("SELECT x FROM ord_t ORDER BY x DESC").Collect(), 0) ==
        (std::vector<std::optional<int64_t>>{2, 1, std::nullopt}));
  CHECK(IntValues(s.Sql("SELECT x FROM ord_t ORDER BY x DESC NULLS FIRST").Collect(), 0) ==
        (std::vector<std::optional<int64_t>>{std::nullopt, 2, 1}));

  // Window functions + FILTER (WHERE ...) + Set operations
  auto win = s.Sql(
      "SELECT k, av, ROW_NUMBER() OVER (ORDER BY av DESC) AS rn, "
      "LAG(av, 1, 0) OVER (ORDER BY k) AS prev_av FROM a ORDER BY k").Collect();
  CHECK(IntValues(win, 2) == (std::vector<std::optional<int64_t>>{3, 2, 1}));
  CHECK(IntValues(win, 3) == (std::vector<std::optional<int64_t>>{0, 10, 20}));

  auto flt = s.Sql(
      "SELECT COUNT(*) FILTER (WHERE av >= 20) AS hi, SUM(av) FILTER (WHERE av < 30) AS lo FROM a").Collect();
  CHECK(IntValues(flt, 0) == (std::vector<std::optional<int64_t>>{2}));
  CHECK(IntValues(flt, 1) == (std::vector<std::optional<int64_t>>{30}));

  auto uni = s.Sql("SELECT k FROM a UNION SELECT k FROM b ORDER BY k").Collect();
  CHECK(IntValues(uni, 0) == (std::vector<std::optional<int64_t>>{1, 2, 3, 4}));
  auto inter = s.Sql("SELECT k FROM a INTERSECT SELECT k FROM b ORDER BY k").Collect();
  CHECK(IntValues(inter, 0) == (std::vector<std::optional<int64_t>>{1, 2}));
  auto exc = s.Sql("SELECT k FROM a EXCEPT SELECT k FROM b ORDER BY k").Collect();
  CHECK(IntValues(exc, 0) == (std::vector<std::optional<int64_t>>{3}));
}

void SharedCatalogAndDdlTests() {
  auto rt = MakeTestRuntime({2, 1, 16 << 20});
  auto shared_db = std::make_shared<detail::DatabaseCatalog>();

  // Session 1 creates persistent table + view, registers a session-local Query, then closes and dies.
  {
    auto s1 = detail::CatalogAccess::MakeSession(rt, 4 << 20, shared_db);
    s1.RegisterTable("base", TwoIntTable("id", "v", {1, 2, 3}, {10, 20, 30}));
    s1.RegisterQuery("local_only", s1.Sql("SELECT id FROM base WHERE id > 1"));
    CHECK(s1.Sql("SELECT COUNT(*) FROM local_only").Collect().num_rows() == 1);
    auto r1 = s1.Execute("CREATE VIEW doubled AS SELECT id, v * 2 AS dv FROM base");
    CHECK(!r1.table.has_value() && r1.rows_affected == 0);
    auto r2 = s1.Execute("CREATE TABLE mat AS SELECT id, dv FROM doubled WHERE id >= 2");
    CHECK(r2.rows_affected == 2);
    s1.Close();
  }

  // A closed session cannot change the shared catalog that other sessions still use.
  {
    auto closed = detail::CatalogAccess::MakeSession(rt, 4 << 20, shared_db);
    auto live = detail::CatalogAccess::MakeSession(rt, 4 << 20, shared_db);
    closed.Close();
    live.Execute("CREATE TABLE live_t AS SELECT 1 AS x");
    ExpectThrows([&] { (void)closed.Unregister("live_t"); }, ErrorCode::Invalid, "closed");
    ExpectThrows([&] { closed.RegisterTable("other", IntTable("x", {1})); }, ErrorCode::Invalid, "closed");
    CHECK(live.Sql("SELECT x FROM live_t").Collect().num_rows() == 1);
    live.Execute("DROP TABLE live_t");
  }

  // Session 2 shares the same DatabaseCatalog: sees base, doubled, mat, NOT local_only!
  auto s2 = detail::CatalogAccess::MakeSession(rt, 4 << 20, shared_db);
  ExpectThrows([&] { (void)s2.Sql("SELECT * FROM local_only"); }, ErrorCode::Invalid, "unknown table");
  auto vres = s2.Sql("SELECT id, dv FROM doubled ORDER BY id").Collect();
  CHECK(IntValues(vres, 1) == (std::vector<std::optional<int64_t>>{20, 40, 60}));

  // Per-call table override CANNOT hijack persistent view expansion!
  auto poisoned = s2.FromTable(TwoIntTable("id", "v", {99}, {999}));
  auto safe_res = s2.Sql("SELECT id, dv FROM doubled ORDER BY id", {{"base", poisoned}}).Collect();
  CHECK(IntValues(safe_res, 0) == (std::vector<std::optional<int64_t>>{1, 2, 3}));

  // Cyclic view detection
  s2.Execute("CREATE VIEW v1 AS SELECT id FROM base");
  s2.Execute("CREATE VIEW v2 AS SELECT id FROM v1");
  s2.Execute("CREATE OR REPLACE VIEW v1 AS SELECT id FROM v2");
  ExpectThrows([&] { (void)s2.Sql("SELECT * FROM v1"); }, ErrorCode::Invalid, "cyclic view");

  // SHOW TABLES, DESCRIBE, EXPLAIN, EXPLAIN ANALYZE, DROP VIEW/TABLE
  auto shown = s2.Sql("SHOW TABLES").Collect();
  CHECK(shown.num_rows() >= 3);
  auto desc = s2.Sql("DESCRIBE mat").Collect();
  CHECK(StringValues(desc, 0) == (std::vector<std::optional<std::string>>{"id", "dv"}));
  auto exp = s2.Sql("EXPLAIN SELECT * FROM mat").Collect();
  CHECK(!StringValues(exp, 0)[0]->empty());
  auto expa = s2.Execute("EXPLAIN ANALYZE SELECT * FROM mat");
  CHECK(expa.table.has_value());
  CHECK(StringValues(*expa.table, 0)[0]->find("Execution Profile") != std::string::npos);

  s2.Execute("DROP VIEW v1; DROP VIEW v2; DROP VIEW doubled; DROP TABLE mat");
  ExpectThrows([&] { (void)s2.Sql("SELECT * FROM mat"); }, ErrorCode::Invalid, "unknown table");
}

#ifdef QUIXOTE_TEST_PARQUET
void ParquetSqlTests() {
  auto rt = MakeTestRuntime({2, 1, 16 << 20});
  Session s(rt, 4 << 20);
  const auto tmp = std::filesystem::temp_directory_path() / "quixote_sql_parquet_test.parquet";
  std::filesystem::remove(tmp);

  // Without EnableParquetSql, read_parquet and COPY fail cleanly with NotImplemented
  ExpectThrows([&] { (void)s.Sql("SELECT * FROM read_parquet('" + tmp.string() + "')"); }, ErrorCode::NotImplemented);

  EnableParquetSql(s);
  s.RegisterTable("src", TwoIntTable("id", "v", {1, 2, 3}, {10, 20, 30}));
  s.Execute("COPY (SELECT id, v FROM src ORDER BY id) TO '" + tmp.string() + "' (FORMAT PARQUET)");

  // read_parquet table function
  auto r1 = s.Sql("SELECT SUM(v) AS total FROM read_parquet('" + tmp.string() + "')").Collect();
  CHECK(IntValues(r1, 0) == (std::vector<std::optional<int64_t>>{60}));

  // RegisterParquet catalog entry
  RegisterParquet(s, "pq_tbl", tmp.string());
  auto r2 = s.Sql("SELECT id FROM pq_tbl WHERE v >= 20 ORDER BY id").Collect();
  CHECK(IntValues(r2, 0) == (std::vector<std::optional<int64_t>>{2, 3}));

  std::filesystem::remove(tmp);
}
#endif

}  // namespace

int main() {
  ParserAndDepthTests();
  ExpressionsAndTypedNullTests();
  DecorrelationEdgeCaseTests();
  JoinsPushdownAndCteTests();
  SharedCatalogAndDdlTests();
  CatalogConsistencyTests();
  FailedRegistrationTests();
#ifdef QUIXOTE_TEST_PARQUET
  ParquetSqlTests();
#endif
  std::cout << "sql_test passed\n";
  return 0;
}

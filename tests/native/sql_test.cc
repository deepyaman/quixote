// SPDX-License-Identifier: Apache-2.0
#include "quixote/sql.h"
#include "quixote/error.h"
#include "check.h"

int main() {
  using namespace quixote;
  auto runtime = Runtime::Make();
  Session session(runtime);
  auto empty = session.FromTable(Table::FromBatches({{{"x", Type::Int64}}}, {}));
  auto query = session.Sql("SELECT count(*) AS n FROM items", {{"items", empty}});
  CHECK(query.schema().fields.at(0).name == "n");
  CHECK(query.Filter(Col("n").Equal(Lit(int64_t{0}))).Collect().num_rows() == 1);
  auto implicit = session.Sql("SELECT 1 AS x FROM items HAVING TRUE", {{"items", empty}});
  CHECK(implicit.Collect().num_rows() == 1);
  auto grouped = session.Sql("SELECT CAST(NULL AS VARCHAR) AS s FROM items GROUP BY NULL",
                             {{"items", empty}});
  CHECK(grouped.schema().fields.at(0).type == Type::Utf8);
  CHECK(grouped.Collect().num_rows() == 0);
  auto mixed = session.Sql("SELECT c.id FROM items a, (SELECT 1 AS id) b "
                           "RIGHT JOIN (SELECT 2 AS id) c ON b.id=c.id", {{"items", empty}});
  CHECK(mixed.Collect().num_rows() == 0);
  auto defaults = session.Sql(
      "SELECT lag(CAST(1 AS DOUBLE), 1, 0) OVER () AS f, "
      "lead(CAST(1 AS DECIMAL(5,1)), 1, -1.25) OVER () AS d");
  CHECK(defaults.Filter(Col("f").Equal(Lit(0.0)).And(Col("d").Equal(LitDecimal("-1.3"))))
            .Collect().num_rows() == 1);
  std::string nested = "x";
  for (int i = 0; i < 28; ++i) nested = "COALESCE(" + nested + ", 7)";
  auto coalesced = session.Sql("SELECT " + nested + " AS n FROM (SELECT NULL AS x)");
  CHECK(coalesced.Filter(Col("n").Cast(Type::Int64).Equal(Lit(int64_t{7}))).Collect().num_rows() == 1);
  auto cte = session.Sql(
      "WITH items AS (SELECT 7 AS x) "
      "SELECT a.x * b.x AS square FROM items a JOIN items b ON a.x=b.x");
  auto stream = cte.Filter(Col("square").Cast(Type::Int64).Equal(Lit(int64_t{49}))).Stream();
  CHECK(stream.Next()->num_rows() == 1);
  CHECK(!stream.Next());
  Session other(runtime);
  try {
    other.Sql("SELECT x FROM t", {{"t", empty}});
    CHECK(false);
  } catch (const EngineError& e) {
    CHECK(e.code() == ErrorCode::Invalid);
  }
}

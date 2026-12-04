// SPDX-License-Identifier: Apache-2.0
#include "quixote/error.h"
#include "quixote/query.h"
#include "quixote/sql.h"
#ifdef QUIXOTE_CONSUMER_PARQUET
#include "quixote/parquet.h"
#endif

#include <iostream>
#include <stdexcept>
#include <string>

#define CHECK(cond) do { if (!(cond)) { std::cerr << "FAIL: " #cond " at line " << __LINE__ << "\n"; return 1; } } while (0)

int main(int argc, char** argv) {
  auto runtime = quixote::Runtime::Make({1, 1, 8 << 20});
  quixote::Session session(runtime, 4 << 20);

  auto t = session.Sql("SELECT x, x * 2 AS y FROM (VALUES (1), (2), (3)) AS v(x) ORDER BY x").Collect();
  CHECK(t.num_rows() == 3);
  CHECK(t.schema().fields.size() == 2);
  CHECK(t.schema().fields[0].name == "x");
  CHECK(t.schema().fields[1].name == "y");

  session.Execute("CREATE VIEW v_sum AS SELECT SUM(x) AS total FROM (VALUES (10), (20)) AS t(x)");
  auto v = session.Sql("SELECT total FROM v_sum").Collect();
  CHECK(v.num_rows() == 1);

#ifdef QUIXOTE_CONSUMER_PARQUET
  if (argc > 1) {
    quixote::EnableParquetSql(session);
    quixote::RegisterParquet(session, "pq", argv[1]);
    auto pq = session.Sql("SELECT COUNT(*) AS n FROM pq").Collect();
    CHECK(pq.num_rows() == 1);
  }
#else
  (void)argc;
  (void)argv;
#endif
  return 0;
}

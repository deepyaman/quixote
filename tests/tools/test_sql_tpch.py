"""Run the DuckDB 2.0.1 SQL fixtures against a generated TPC-H dataset."""
import json
import os
from pathlib import Path

import pytest


@pytest.mark.parametrize("qid", [1, 3, 5, 6, 10, 12, 14, 19])
def test_tpch_sql(qid):
    data = os.environ.get("QUIXOTE_SQL_TPCH_DATA")
    if not data:
        pytest.skip("set QUIXOTE_SQL_TPCH_DATA to a generated TPC-H dataset")
    import duckdb
    import pyarrow as pa
    import pyarrow.parquet as pq
    import quixote as qe

    root = Path(data)
    assert json.loads((root / "manifest.json").read_text())["duckdb_package"] == duckdb.__version__
    sources = {p.stem: p for p in (root / "tables").glob("*.parquet")}
    sql = (Path(__file__).parent.parent / "fixtures" / "sql" / f"q{qid:02}.sql").read_text()
    executor = os.environ.get("QUIXOTE_TEST_CPU_EXECUTOR", "thread_pool")
    with (
        qe.Runtime(cpu_executor=executor, memory_limit="3 GiB") as rt,
        qe.Session(rt, query_memory_limit="2 GiB") as session,
    ):
        result = pa.table(session.sql(sql, tables=sources).collect())
        expected = pq.read_table(root / "golden" / f"q{qid:02}.parquet")
        assert result.column_names == expected.column_names
        assert result.to_pylist() == expected.to_pylist()
        with duckdb.connect(config={"threads": 1}) as db:
            for name, path in sources.items():
                db.read_parquet(str(path)).create_view(name)
            direct = db.sql(sql).to_arrow_table()
            assert result.schema.types == direct.schema.types
            assert result.to_pylist() == direct.to_pylist()

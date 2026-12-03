# /// script
# requires-python = ">=3.11"
# dependencies = [
#   "datafusion==55.0.0",
#   "duckdb==2.0.1",
#   "pyarrow==26.0.0",
# ]
# ///
"""Benchmark Apache DataFusion on Quixote's generated TPC-H Parquet datasets.

Usage:
  TOKIO_WORKER_THREADS=8 uv run --no-project benchmarks/tpch/bench_datafusion.py \\
    --data-dir build/tpch-data/sf1.0 --runs 5 --threads 8 --out build/tpch-data/linux-datafusion55-sf1.0-8t.json

Executes the exact same TPC-H Q01-Q22 SQL queries and Parquet files used for
DuckDB reference timings, verifies every query against the dataset's golden
Parquet outputs, and records median/min elapsed milliseconds per query.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import platform
import statistics
import sys
import time

import datafusion
import duckdb
import pyarrow as pa
import pyarrow.parquet as pq

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from benchmarks.tpch.compare import compare_tables
from benchmarks.tpch.spec import TPCH_SPECS, TPCH_TABLES


def _load_tpch_queries() -> dict[int, str]:
    with duckdb.connect(":memory:") as con:
        con.install_extension("tpch")
        con.load_extension("tpch")
        return dict(
            con.execute("SELECT query_nr, query FROM tpch_queries() ORDER BY query_nr").fetchall()
        )


def _normalize_for_compare(actual: pa.Table, expected: pa.Table) -> pa.Table:
    """Normalize DataFusion Utf8View and unnamed aggregate columns after timing."""
    cols = []
    names = []
    for i in range(actual.num_columns):
        col = actual.column(i)
        exp_field = expected.schema.field(i)
        if pa.types.is_string_view(col.type):
            col = col.cast(pa.string())
        elif (pa.types.is_decimal(col.type) or pa.types.is_integer(col.type)) and pa.types.is_floating(exp_field.type):
            col = col.cast(exp_field.type)
        cols.append(col)
        # Match unnamed aggregate alias differences such as sum(lineitem.l_quantity) vs sum(l_quantity).
        name = actual.schema.field(i).name
        if name != exp_field.name and "(" in name and "(" in exp_field.name:
            name = exp_field.name
        names.append(name)
    return pa.table(cols, names=names)


def _execute_query(ctx: datafusion.SessionContext, stmts: list[str]) -> pa.Table:
    if len(stmts) == 1:
        return ctx.sql(stmts[0]).to_arrow_table()
    result: pa.Table | None = None
    for stmt in stmts:
        upper = stmt.upper()
        if upper.startswith("CREATE VIEW") or upper.startswith("DROP VIEW"):
            ctx.sql(stmt).collect()
        else:
            result = ctx.sql(stmt).to_arrow_table()
    if result is None:
        raise RuntimeError("multi-statement query produced no result")
    return result


def benchmark_dataset(
    data_dir: Path,
    *,
    threads: int,
    runs: int,
    pushdown_filters: bool,
) -> dict:
    data_dir = data_dir.resolve()
    manifest = json.loads((data_dir / "manifest.json").read_text())
    queries = _load_tpch_queries()

    cfg = datafusion.SessionConfig().with_target_partitions(threads)
    if pushdown_filters:
        cfg = cfg.set("datafusion.execution.parquet.pushdown_filters", "true")
        cfg = cfg.set("datafusion.execution.parquet.reorder_filters", "true")
    ctx = datafusion.SessionContext(cfg)
    for table in TPCH_TABLES:
        ctx.register_parquet(table, str(data_dir / "tables" / f"{table}.parquet"))

    records: list[dict] = []
    for qid in sorted(TPCH_SPECS):
        qname = f"Q{qid:02d}"
        stmts = [s.strip() for s in queries[qid].strip().split(";") if s.strip()]
        warm = _execute_query(ctx, stmts)
        golden = pq.read_table(data_dir / "golden" / f"q{qid:02d}.parquet")
        cmp = compare_tables(
            _normalize_for_compare(warm, golden),
            golden,
            TPCH_SPECS[qid],
            rel_tol=1e-5,
            abs_tol=1e-5,
        )
        if not cmp.ok:
            raise RuntimeError(f"{qname} mismatch against golden output: {cmp}")

        samples_ms: list[float] = []
        for _ in range(runs):
            t0 = time.perf_counter()
            _execute_query(ctx, stmts)
            samples_ms.append((time.perf_counter() - t0) * 1000.0)

        med = round(statistics.median(samples_ms), 3)
        mn = round(min(samples_ms), 3)
        records.append(
            {
                "query": qname,
                "status": "pass",
                "rows": warm.num_rows,
                "median_ms": med,
                "min_ms": mn,
                "samples_ms": [round(s, 3) for s in samples_ms],
            }
        )
        print(f"{qname}: median={med:8.1f} ms  min={mn:8.1f} ms  rows={warm.num_rows}", flush=True)

    total_ms = round(sum(r["median_ms"] for r in records), 3)
    return {
        "engine": "datafusion",
        "datafusion_version": datafusion.__version__,
        "scale": manifest["scale"],
        "threads": threads,
        "runs": runs,
        "pushdown_filters": pushdown_filters,
        "platform": platform.platform(),
        "machine": platform.machine(),
        "total_median_ms": total_ms,
        "summary": {
            "passed": len(records),
            "failed": 0,
            "total": len(records),
        },
        "queries": records,
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--data-dir", type=Path, required=True)
    parser.add_argument("--threads", type=int, default=8)
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--pushdown-filters", action="store_true")
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()

    report = benchmark_dataset(
        args.data_dir,
        threads=args.threads,
        runs=args.runs,
        pushdown_filters=args.pushdown_filters,
    )
    print(
        f"DataFusion {report['datafusion_version']} SF={report['scale']} "
        f"({args.threads}t, pushdown={args.pushdown_filters}): "
        f"{report['summary']['passed']}/22 passed, total={report['total_median_ms']:.1f} ms"
    )
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps(report, indent=2) + "\n")


if __name__ == "__main__":
    main()

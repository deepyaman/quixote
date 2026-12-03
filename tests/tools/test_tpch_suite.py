"""Behavior of the shared TPC-H runner harness and suite core selection."""
from decimal import Decimal
import json
from pathlib import Path
import sys

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

pa = pytest.importorskip("pyarrow")
pq = pytest.importorskip("pyarrow.parquet")

from benchmarks.tpch import cpus, harness  # noqa: E402


def _dataset(tmp_path: Path, golden: "pa.Table") -> Path:
    (tmp_path / "golden").mkdir()
    pq.write_table(golden, tmp_path / "golden" / "q06.parquet")
    (tmp_path / "manifest.json").write_text(json.dumps({"scale": "fixture"}))
    return tmp_path


def _revenue(value: str) -> "pa.Table":
    return pa.table({"revenue": pa.array([Decimal(value)], pa.decimal128(38, 4))})


def test_time_queries_times_only_verified_results(tmp_path: Path):
    data_dir = _dataset(tmp_path, _revenue("123.4500"))
    calls = []

    def execute(qid: int):
        calls.append(qid)
        return _revenue("123.45")

    records = harness.time_queries(data_dir, execute, runs=3, queries=[6])
    assert calls == [6, 6, 6, 6]  # one verified warmup plus three timed runs
    assert records[0]["query"] == "Q06"
    assert len(records[0]["samples_ms"]) == 3
    report = harness.build_report(engine="e", version="1", data_dir=data_dir, threads=2, runs=3, records=records)
    assert report["summary"] == {"passed": 1, "failed": 0, "total": 1}


def test_time_queries_rejects_wrong_answer_before_timing(tmp_path: Path):
    data_dir = _dataset(tmp_path, _revenue("123.4500"))
    calls = []

    def execute(qid: int):
        calls.append(qid)
        return _revenue("123.46")

    with pytest.raises(RuntimeError, match="Q06 mismatch"):
        harness.time_queries(data_dir, execute, runs=3, queries=[6])
    assert calls == [6]


def test_normalize_sql_result_matches_golden_float_counts():
    expected = pa.table({"l_shipmode": ["MAIL"], "high_line_count": pa.array([6202.0])})
    hugeint = pa.table({"l_shipmode": ["MAIL"], "high_line_count": pa.array([Decimal(6202)], pa.decimal128(38, 0))})
    normalized = harness.normalize_sql_result(hugeint, expected)
    assert normalized.schema == expected.schema
    assert normalized.equals(expected)


def test_physical_cores_takes_one_cpu_per_core_on_the_node(tmp_path: Path, monkeypatch):
    # Node 0 holds cores 0-1 with SMT siblings 4-5; node 1 holds cores 2-3 with 6-7.
    nodes = {0: "0-1,4-5", 1: "2-3,6-7"}
    for node, cpu_list in nodes.items():
        path = tmp_path / "node" / f"node{node}"
        path.mkdir(parents=True)
        (path / "cpulist").write_text(cpu_list + "\n")
    for cpu in range(8):
        topo = tmp_path / "cpu" / f"cpu{cpu}" / "topology"
        topo.mkdir(parents=True)
        core = cpu % 4
        (topo / "thread_siblings_list").write_text(f"{core},{core + 4}\n")
    monkeypatch.setattr(cpus, "SYSFS", tmp_path)
    assert cpus.physical_cores(0) == [0, 1]
    assert cpus.physical_cores(1) == [2, 3]


def test_default_thread_counts_halve_down_from_the_core_count():
    assert cpus.default_thread_counts(64) == [64, 32, 16, 8, 4, 2, 1]
    assert cpus.default_thread_counts(10) == [10, 8, 4, 2, 1]
    assert cpus.default_thread_counts(1) == [1]


def test_summary_lists_each_engine_total_by_thread_count(tmp_path: Path):
    from benchmarks.tpch import run

    suite_info = {"data_scale": "1", "timed_runs": 1, "pin": "none",
                  "source": {"commit": "0123456789abcdef", "dirty": False},
                  "host": {"cpu_model": "Test CPU"}}
    (tmp_path / "suite.json").write_text(json.dumps(suite_info))
    for engine, threads, ms in [("quixote", 2, 500.0), ("quixote", 1, 900.0), ("duckdb", 2, 800.0)]:
        report = {"engine": engine, "threads": threads, "total_median_ms": ms}
        (tmp_path / f"{engine}-{threads}t.json").write_text(json.dumps(report))
    lines = run.summarize(tmp_path).splitlines()
    assert "| Threads | Quixote | DuckDB |" in lines
    assert "| 2 | 0.50 | 0.80 |" in lines
    assert "| 1 | 0.90 |  |" in lines
    assert "1 timed run per query" in lines[2]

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
    monkeypatch.setattr(cpus, "_allowed_cpus", lambda: set(range(8)))
    assert cpus.physical_cores(0) == [0, 1]
    assert cpus.physical_cores(1) == [2, 3]

    # When a cpuset excludes CPU 0, core 0 falls back to its allowed sibling 4.
    monkeypatch.setattr(cpus, "_allowed_cpus", lambda: {1, 4, 5})
    assert cpus.physical_cores(0) == [1, 4]
    assert cpus.physical_cores(1) == []


def test_suite_is_complete_report_rejects_failed_or_unnormalized(tmp_path: Path):
    from benchmarks.tpch import suite

    valid = tmp_path / "quixote-8t.json"
    valid.write_text(json.dumps({
        "engine": "quixote",
        "version": "0.1.0a1",
        "threads": 8,
        "total_median_ms": 46191.4,
        "summary": {"passed": 22, "failed": 0, "total": 22, "simd_ok": True},
    }))
    assert suite.is_complete_report(valid, "quixote", 8)
    assert not suite.is_complete_report(valid, "quixote", 16)

    failed_simd = tmp_path / "quixote-simd-fail.json"
    failed_simd.write_text(json.dumps({
        "engine": "quixote",
        "version": "0.1.0a1",
        "threads": 8,
        "total_median_ms": 46191.4,
        "summary": {"passed": 22, "failed": 0, "total": 22, "simd_ok": False},
    }))
    assert not suite.is_complete_report(failed_simd, "quixote", 8)

    raw_eval = tmp_path / "quixote-raw.json"
    raw_eval.write_text(json.dumps({
        "threads": 8,
        "summary": {"passed": 21, "failed": 1, "total": 22, "simd_ok": True},
    }))
    assert not suite.is_complete_report(raw_eval, "quixote", 8)


def test_suite_validate_resume_manifest_rejects_mixed_provenance():
    from benchmarks.tpch import suite

    base = {
        "data_scale": "100",
        "dataset_sha256": suite.dataset_fingerprint({"scale": "100", "tables": {"lineitem": {"sha256": "111"}}}),
        "source": {"commit": "aaaa", "dirty": False},
        "host": {"cpu_model": "Test CPU"},
        "pin": "physical",
        "numa_node": 0,
        "timed_runs": 3,
        "io_threads": 8,
        "memory_limit": "16 GiB",
        "query_memory_limit": "8 GiB",
        "runs": [{"engine": "quixote", "threads": 64}],
    }
    suite.validate_resume_manifest(base, {k: v for k, v in base.items() if k != "runs"})

    for field, new_val in [
        ("source", {"commit": "bbbb", "dirty": False}),
        ("data_scale", "10"),
        ("dataset_sha256", suite.dataset_fingerprint({"scale": "100", "tables": {"lineitem": {"sha256": "222"}}})),
        ("io_threads", 2),
        ("memory_limit", "32 GiB"),
        ("query_memory_limit", "4 GiB"),
    ]:
        changed = {**base, field: new_val}
        with pytest.raises(ValueError, match=field):
            suite.validate_resume_manifest(base, {k: v for k, v in changed.items() if k != "runs"})


def test_render_scaling_svg_handles_single_thread_count():
    sys.path.insert(0, str(REPO_ROOT / "scripts"))
    import render_benchmark_charts as charts

    data = {
        "suite": {
            "source": {"commit": "0123456789abcdef", "dirty": False},
            "host": {"cpu_model": "Test CPU"},
            "pin": "none",
        },
        "totals": {"quixote": {8: 46.2}, "duckdb": {8: 77.8}},
        "versions": {"quixote": "0.1.0a1", "duckdb": "2.0.1"},
    }
    svg = charts.render_scaling_svg(data, "light")
    assert svg.startswith("<svg ") and "Quixote" in svg and "46.2s" in svg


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


def test_run_resolves_relative_paths_from_caller_cwd(tmp_path: Path, monkeypatch):
    from benchmarks.tpch import run

    sub = tmp_path / "subdir"
    sub.mkdir()
    monkeypatch.chdir(sub)
    commands: list[list[str]] = []

    def fake_run(cmd: list[str]) -> None:
        commands.append(cmd)
        if any("suite.py" in arg for arg in cmd):
            out_dir = Path(cmd[cmd.index("--out-dir") + 1])
            out_dir.mkdir(parents=True, exist_ok=True)
            (out_dir / "suite.json").write_text(json.dumps({
                "data_scale": "1",
                "timed_runs": 1,
                "pin": "none",
                "source": {"commit": "0123456789abcdef", "dirty": False},
                "host": {"cpu_model": "Test CPU"},
            }))
            (out_dir / "quixote-1t.json").write_text(json.dumps({
                "engine": "quixote",
                "threads": 1,
                "total_median_ms": 100.0,
            }))

    monkeypatch.setattr(run, "run", fake_run)
    monkeypatch.setattr(run, "core_count", lambda: 1)
    monkeypatch.setattr(sys, "argv", [
        "run.py", "--skip-build", "--scale", "1", "--threads", "1", "--engines", "quixote",
        "--runs", "1", "--data-dir", "rel-data", "--out-dir", "rel-out",
    ])
    run.main()

    expected_data = (sub / "rel-data").resolve()
    expected_out = (sub / "rel-out").resolve()
    assert commands[0][commands[0].index("benchmarks/tpch/generate.py") + 1] == str(expected_data)
    assert commands[1][commands[1].index("--data-dir") + 1] == str(expected_data)
    assert commands[1][commands[1].index("--out-dir") + 1] == str(expected_out)
    assert (expected_out / "summary.md").exists()


def test_run_passes_explicit_build_dir_to_pip_and_suite(tmp_path: Path, monkeypatch):
    from benchmarks.tpch import run

    monkeypatch.chdir(tmp_path)
    commands: list[list[str]] = []

    def fake_run(cmd: list[str]) -> None:
        commands.append(cmd)
        if any("suite.py" in arg for arg in cmd):
            out_dir = Path(cmd[cmd.index("--out-dir") + 1])
            out_dir.mkdir(parents=True, exist_ok=True)
            (out_dir / "suite.json").write_text(json.dumps({
                "data_scale": "1",
                "timed_runs": 1,
                "pin": "none",
                "source": {"commit": "0123456789abcdef", "dirty": False},
                "host": {"cpu_model": "Test CPU"},
            }))
            (out_dir / "quixote-1t.json").write_text(json.dumps({
                "engine": "quixote",
                "threads": 1,
                "total_median_ms": 100.0,
            }))

    monkeypatch.setattr(run, "run", fake_run)
    monkeypatch.setattr(run, "check_tools", lambda: [])
    monkeypatch.setattr(run, "core_count", lambda: 1)
    monkeypatch.setattr(sys, "argv", [
        "run.py", "--scale", "1", "--threads", "1", "--engines", "quixote",
        "--runs", "1", "--data-dir", "data", "--out-dir", "out",
    ])
    run.main()

    expected_build = (run.REPO_ROOT / "build" / "wheel" / "tpch-bench").resolve()
    pip_cmd = next(c for c in commands if c[:2] == ["uv", "pip"])
    suite_cmd = next(c for c in commands if any("suite.py" in arg for arg in c))
    assert f"build-dir={expected_build}" in pip_cmd
    assert suite_cmd[suite_cmd.index("--build-dir") + 1] == str(expected_build)
